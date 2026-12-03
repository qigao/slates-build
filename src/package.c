#include "module.h"

#include <string.h>

const char *vcpkg_tree(Project *p, const Module *m, bool configured) {
  const Toolchain *tools = m->tools;
  if (!tools->triplet || !tools->vcpkg_root)
    failf("{}: vcpkg requires vcpkgTriplet and vcpkgRoot on {}", m->name,
          tools->id);
  const char *problem = NULL;
  const char *root = expand_env(p, tools->vcpkg_root, tools->id, &problem, true);
  if (!root)
    fail(problem);
  const char *prefix = path(path(p->root, root), tools->triplet);
  if (configured && same(p->config, "debug"))
    prefix = path(prefix, "debug");
  if (!is_dir(prefix))
    failf("{}: missing vcpkg tree for {} at {}", m->name, tools->id, prefix);
  return prefix;
}

static void map_sdk_dev_files(Module *m, const char *directory, const Usage *usage) {
  // Use only the install layout that emit_sdk writes.
  const char *slate_dir = parent(directory);
  const char *share = parent(slate_dir);
  if (!same(filename(slate_dir), SLATE_NAME) ||
      !same(filename(share), "share"))
    return;
  const char *prefix = parent(share);
  const size_t prefix_len = strlen(prefix);
  const Strings *paths[] = {&usage->includes, &usage->lib_dirs, &usage->libs};
  for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
    for (size_t j = 0; j < paths[i]->count; ++j) {
      const char *source = paths[i]->items[j];
      if (!inside(prefix, source) || strlen(source) == prefix_len ||
          strpbrk(source, "*?[]\r\n"))
        continue;
      const char *directory = paths[i] == &usage->libs ? parent(source) : source;
      const char *relative = directory + prefix_len;
      if (*relative == '/')
        ++relative;
      add_install_mapping(m, INSTALL_DEV, source, *relative ? relative : ".",
                          m->manifest);
    }
  }
}

static void import_sdk(Graph *g, Module *m, const char *file,
                       const Json *sdk) {
  Project *p = g->project;
  check_fields(sdk, file,
               " kind name version os arch abi config public runtimeBins ");
  const char *legacy_kind = optional_string(member(sdk, "kind"), file);
  if (legacy_kind && !same(legacy_kind, "prebuilt"))
    failf("{}: invalid SDK metadata kind '{}'", file, legacy_kind);
  const char *exported_name = string(member(sdk, "name"), file);
  if (!identifier(exported_name))
    failf("{}: invalid exported SDK name '{}'", file, exported_name);
  const Module *custom = find_module(g, exported_name);
  if (custom && member(custom->provider, "root"))
    failf("{}: library '{}' is both declared manually in '{}' and imported from '{}'",
          m->name, exported_name, custom->manifest, file);
  if (!same(json_get_string(sdk, "os"), m->tools->os) ||
      !same(json_get_string(sdk, "arch"), m->tools->arch) ||
      !same(json_get_string(sdk, "abi"), package_abi(m->tools)) ||
      (m->tools->msvc && (same(p->config, "debug") !=
                          same(json_get_string(sdk, "config"), "debug"))))
    failf("{}: SDK '{}' is incompatible with {}/{} ({})", m->name, file,
          m->tools->os, m->tools->arch, package_abi(m->tools));
  unique(&p->inputs, file);
  Module context = {.directory = parent(file),
                    .manifest = file,
                    .name = m->name,
                    .tools = m->tools};
  Strings deps = {0};
  read_usage(p, &context, &m->public_usage, &deps, member(sdk, "public"), file);
  if (deps.count)
    failf("{}: SDK usage must be self-contained", file);
  map_sdk_dev_files(m, context.directory, &m->public_usage);
  Strings bins = {0};
  read_strings(&bins, member(sdk, "runtimeBins"), file);
  for (size_t i = 0; i < bins.count; ++i)
    unique(&m->runtime_bins, module_path(p, &context, bins.items[i]));
}

const char *package_abi(const Toolchain *tools) {
  return !same(tools->os, "windows") ? tools->os
         : tools->msvc               ? "msvc"
                                     : "mingw";
}

static void find_sdk_manifests(const char *directory, Strings *files) {
  Strings entries = {0};
  list_dir(directory, &entries);
  for (size_t i = 0; i < entries.count && files->count < 2; ++i) {
    const char *file = path(directory, entries.items[i]);
    if (is_dir(file))
      find_sdk_manifests(file, files);
    else if (same(entries.items[i], "pkg.json") && is_file(file))
      push(files, file);
  }
}

static const char *restore_sdk(const char *curl, const char *url,
                               const char *digest, const char *work,
                               const char *entry) {
  const char *download[] = {"--disable", "--fail", "--silent", "--show-error",
                            "--location", "--proto", "=http,https", "--proto-redir",
                            "=http,https", "--connect-timeout", "60",
                            "--speed-limit", "1", "--speed-time", "60", "--globoff",
                            "--output", "download", "--", url, NULL};
  if (run_child("SDK download", curl, download, work))
    return "SDK download failed";
  const char *archive = path(work, "download");
  char actual[65];
  sha256_file_hex(archive, actual);
  if (!same(actual, digest))
    return format_string("SDK SHA-256 mismatch: expected {}, got {}", digest, actual);

  const char *staging = path(work, "entry");
  const char *root = path(staging, "sdk");
  const char *unpack[] = {"fs", "unpack", archive, root, NULL};
  if (run_child("SDK unpack", executable_path(), unpack, work))
    return "SDK unpack failed";
  Strings manifests = {0};
  find_sdk_manifests(root, &manifests);
  if (manifests.count != 1)
    return "SDK archive must contain exactly one pkg.json";
  const char *relative = manifests.items[0] + strlen(root) + 1;
  write_file(path(staging, "manifest-path"), relative, strlen(relative));

  int rc = try_rename_path(staging, entry);
  if (rc && !is_file(path(entry, "manifest-path")))
    return format_string("cannot publish SDK cache entry '{}' ({})", entry, rc);
  return NULL;
}

static const char *remote_sdk(Project *p, Module *m) {
  const char *url = string(member(m->provider, "url"), m->name);
  const char *digest = string(member(m->provider, "sha256"), m->name);
  if (!(starts(url, "https://") || starts(url, "http://")))
    failf("{}: provider.url requires an HTTP or HTTPS URL", m->name);
  if (strlen(digest) != 64 || digest[strspn(digest, "0123456789abcdef")])
    failf("{}: provider.sha256 requires 64 lowercase hex digits", m->name);
  const char *cache = path(p->build_dir, "sdk-cache");
  const char *entry = path(cache, digest);
  const char *index = path(entry, "manifest-path");
  if (!is_file(index)) {
    const char *curl = find_program(p->root, "curl");
    if (!curl)
      failf("{}: curl is required to download the remote SDK", m->name);
    mkdirs(cache);
    const char *work = make_temp_directory(entry);
    const char *problem = restore_sdk(curl, url, digest, work, entry);
    remove_tree(work);
    if (problem)
      failf("{}: {}", m->name, problem);
  }
  size_t size;
  const char *root = path(entry, "sdk");
  const char *file = path(root, read_file(index, &size));
  if (!inside(root, file) || !is_file(file))
    failf("{}: invalid SDK cache entry '{}'", m->name, entry);
  unique(&p->inputs, index);
  return file;
}

void resolve_package(Graph *g, Module *m) {
  if (m->direct_sdk) {
    import_sdk(g, m, m->manifest, m->data);
    return;
  }
  const char *file = m->provider_path;
  if (!file)
    file = remote_sdk(g->project, m);
  import_sdk(g, m, file, load_json(file));
}
