#include "module.h"

#include <ctype.h>
#include <string.h>

static const char *archive_digest(const Module *m, const Json *package) {
  const char *value = string(member(package, "sha256"), m->name);
  if (strlen(value) != 64)
    failf("{}: remote package sha256 must contain 64 hex digits", m->name);
  char *digest = copy(value);
  for (size_t i = 0; digest[i]; ++i) {
    unsigned char ch = (unsigned char)digest[i];
    if (!isxdigit(ch))
      failf("{}: remote package sha256 must contain 64 hex digits", m->name);
    digest[i] = (char)tolower(ch);
  }
  return digest;
}

static _Noreturn void restore_failed(const Module *m, const char *temp,
                                     const char *reason) {
  remove_tree(temp);
  failf("{}: {}", m->name, reason);
}

static void find_manifests(const char *directory, Strings *matches) {
  Strings entries = {0};
  list_dir(directory, &entries);
  for (size_t i = 0; i < entries.count && matches->count < 2; ++i) {
    const char *file = path(directory, entries.items[i]);
    if (is_link(file))
      continue;
    if (is_dir(file))
      find_manifests(file, matches);
    else if (same(entries.items[i], "pkg.json") && is_file(file))
      push(matches, file);
  }
}

static const char *archive_manifest(const char *root, const char *relative) {
  if (relative) {
    const char *file = path(root, relative);
    return is_file(file) ? file : NULL;
  }
  Strings matches = {0};
  find_manifests(root, &matches);
  return matches.count == 1 ? matches.items[0] : NULL;
}

static void restore_archive(Project *p, const Module *m, const char *url,
                            const char *digest, const char *root,
                            const char *relative) {
  const char *curl = find_program(p->root, "curl");
  if (!curl)
    failf("{}: curl is required to restore a remote package", m->name);
  const char *temp = make_temp_dir(root);
  const char *archive = path(temp, "archive");
  const char *payload = path(temp, "payload");
  const char *download[] = {"-q",
                            "--fail",
                            "--silent",
                            "--show-error",
                            "--location",
                            "--connect-timeout", "60",
                            "--speed-time", "60", "--speed-limit", "1",
                            "--globoff",
                            "--proto",
                            "=http,https",
                            "--proto-redir",
                            starts(url, "https://") ? "=https" : "=http,https",
                            "--output",
                            archive,
                            "--",
                            url,
                            NULL};
  int status = run_child("remote SDK download", curl, download, p->root);
  if (status)
    restore_failed(m, temp,
                   format_string("remote SDK download failed ({})", status));

  char actual[65];
  sha256_file_hex(archive, actual);
  if (!same(actual, digest))
    restore_failed(
        m, temp,
        format_string("remote SDK SHA-256 mismatch (expected {}, got {})",
                      digest, actual));

  const char *unpack[] = {"fs", "unpack", archive, payload, NULL};
  status =
      run_child("remote SDK extraction", executable_path(), unpack, p->root);
  if (status)
    restore_failed(m, temp,
                   format_string("remote SDK extraction failed ({})", status));
  if (!archive_manifest(payload, relative))
    restore_failed(m, temp,
                   relative ? format_string("remote SDK archive has no '{}'", relative)
                            : "SDK archive must contain exactly one pkg.json");

  // Only publish a complete, verified payload. A concurrent restore may have
  // already published the same digest in this build directory.
  int rc = try_rename_path(payload, root);
  if (rc && (!is_dir(root) || is_link(root) || !archive_manifest(root, relative)))
    restore_failed(
        m, temp,
        format_string("cannot publish remote SDK '{}' ({})", root, rc));
  remove_tree(temp);
}

const char *resolve_remote_package(Project *p, Module *m, const Json *package,
                                   const char **root) {
  const char *digest = archive_digest(m, package);
  const char *url = module_text(p, m, string(member(package, "url"), m->name));
  if ((!starts(url, "https://") && !starts(url, "http://")) ||
      strpbrk(url, "\r\n"))
    failf("{}: remote package url must be an HTTP or HTTPS URL", m->name);
  const char *relative = optional_string(member(package, "file"), m->name);
  *root = path(path(p->build_dir, "sdk-cache"), digest);
  if (relative) {
    if (!*relative || relative[0] == '/' || strpbrk(relative, "\\:*?[]\r\n") ||
        !inside(*root, path(*root, relative)) || same(*root, path(*root, relative)))
      failf("{}: remote package file must be relative to the archive", m->name);
  }
  if (!path_exists(*root))
    restore_archive(p, m, url, digest, *root, relative);
  const char *file = is_dir(*root) && !is_link(*root)
                         ? archive_manifest(*root, relative)
                         : NULL;
  if (!file)
    failf("{}: missing or ambiguous manifest in SDK cache '{}'", m->name, *root);
  return file;
}
