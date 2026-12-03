#include "module.h"

#include <string.h>

void merge_package_usage(Usage *target, const Usage *source) {
  const Strings *from[] = {&source->includes, &source->lib_dirs, &source->libs,
                           &source->flags};
  Strings *to[] = {&target->includes, &target->lib_dirs, &target->libs,
                   &target->flags};
  for (size_t i = 0; i < sizeof(from) / sizeof(*from); ++i)
    for (size_t j = 0; j < from[i]->count; ++j)
      unique(to[i], from[i]->items[j]);
  // Link options may span multiple arguments, such as -framework <name>.
  for (size_t i = 0; i < source->link_flags.count; ++i)
    push(&target->link_flags, source->link_flags.items[i]);
  for (size_t i = 0; i < source->defines.count; ++i) {
    const Setting *value = &source->defines.items[i];
    if (!setting(&target->defines, value->name))
      put(&target->defines, value->name, value->value, value->origin);
  }
}

static void map_sdk_dev_files(Module *m, const char *file,
                              const Usage *usage) {
  // Use only the install layout that emit_sdk writes.
  const char *slate_dir = parent(parent(file));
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
                       const Json *sdk, const char *remote_root) {
  Project *p = g->project;
  check_fields(
      sdk, file,
      " name kind version os arch abi config public private runtimeBins "
      " runtimeDeps dependencyVersions linkage ");
  const char *legacy = optional_string(member(sdk, "kind"), file);
  if (legacy && !same(legacy, "prebuilt"))
    failf("{}: invalid SDK metadata kind '{}'", file, legacy);
  const char *name = string(member(sdk, "name"), file);
  if (!identifier(name))
    failf("{}: invalid exported SDK name '{}'", file, name);
  const Module *custom = find_module(g, name);
  if (custom && member(custom->provider, "root"))
    failf("{}: library '{}' is both declared manually in '{}' and imported from '{}'",
          m->name, name, custom->manifest, file);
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
  Usage usage = {0};
  read_usage(p, &context, &usage, &m->public_deps, member(sdk, "public"), file);
  const Json *private_usage = member(sdk, "private");
  if (private_usage) {
    check_fields(private_usage, file, " deps ");
    read_strings(&m->private_deps, member(private_usage, "deps"), file);
  }
  read_strings(&m->runtime_deps, member(sdk, "runtimeDeps"), file);
  m->sdk_name = name;
  m->sdk_version = optional_string(member(sdk, "version"), file);
  const char *linkage = optional_string(member(sdk, "linkage"), file);
  if (linkage && !same(linkage, "shared"))
    failf("{}: unsupported SDK linkage '{}'", file, linkage);
  m->sdk_shared = linkage != NULL;
  m->dependency_versions = member(sdk, "dependencyVersions");
  if (m->dependency_versions)
    object(m->dependency_versions, file);
  const Json *package_edges[] = {member(member(sdk, "public"), "deps"),
                                 member(private_usage, "deps"),
                                 member(sdk, "runtimeDeps")};
  for (size_t i = 0; i < sizeof(package_edges) / sizeof(*package_edges); ++i) {
    Strings names = {0};
    read_strings(&names, package_edges[i], file);
    for (size_t j = 0; j < names.count; ++j) {
      const char *name = names.items[j];
      const char *version =
          optional_string(member(m->dependency_versions, name), file);
      if (!identifier(name) || !version || !identifier(version))
        failf("{}: SDK dependency {} must declare an exact version", file,
              name);
    }
  }
  if (remote_root) {
    const Strings *paths[] = {&usage.includes, &usage.lib_dirs, &usage.libs};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i)
      for (size_t j = 0; j < paths[i]->count; ++j) {
        const char *source = paths[i]->items[j];
        if ((i != 2 || strpbrk(source, "/\\")) && !inside(remote_root, source))
          failf("{}: SDK path escapes its archive: '{}'", m->name, source);
      }
  }
  bool explicit_dev = false;
  for (size_t i = 0; i < m->install_count; ++i)
    explicit_dev |= m->install[i].component == INSTALL_DEV;
  if (!explicit_dev)
    map_sdk_dev_files(m, file, &usage);
  merge_package_usage(&m->public_usage, &usage);
  Strings bins = {0};
  read_strings(&bins, member(sdk, "runtimeBins"), file);
  for (size_t i = 0; i < bins.count; ++i) {
    const char *runtime = module_path(p, &context, bins.items[i]);
    if (remote_root && !inside(remote_root, runtime))
      failf("{}: SDK path escapes its archive: '{}'", m->name, runtime);
    unique(&m->runtime_bins, runtime);
  }
}

const char *package_abi(const Toolchain *tools) {
  return !same(tools->os, "windows") ? tools->os
         : tools->msvc               ? "msvc"
                                     : "mingw";
}

void resolve_package(Graph *g, Module *m) {
  if (m->direct_sdk) {
    import_sdk(g, m, m->manifest, m->data, NULL);
    return;
  }
  if (member(m->provider, "port")) {
    resolve_vcpkg(g->project, m, m->provider);
    return;
  }
  const char *root = NULL;
  const char *file = m->provider_path;
  if (!file)
    file = resolve_remote_package(g->project, m, m->provider, &root);
  import_sdk(g, m, file, load_json(file), root);
}
