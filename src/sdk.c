#include "template.h"

#include <ctype.h>
#include <string.h>

Struct(SdkContext, (vstr, name), (vstr, version), (vstr, os), (vstr, arch),
       (vstr, abi), (vstr, config), (vstr, usage), (vstr, runtime),
       (vstr, private_usage), (vstr, runtime_deps), (vstr, dependency_versions),
       (vstr, requires), (vstr, requires_private), (vstr, linkage), (vstr, cflags),
       (vstr, libs));

static const char *join_relative(const char *dir, const char *name) {
  return *name ? format_string("{}/{}", dir, name) : dir;
}

static const char *mapped_path(const Graph *g, const Module *m,
                               const char *source, bool directory) {
  for (size_t i = 0; i < g->count; ++i) {
    const Module *dep = g->modules[i];
    if (!dep->selected || dep->tools != m->tools || dep->test_only)
      continue;
    if (!directory &&
        (same(dep->artifact, source) || same(dep->import_lib, source)))
      return join_relative(artifact_install_dir(g, source), filename(source));
    for (size_t j = 0; j < dep->install_count; ++j) {
      const InstallMapping *map = &dep->install[j];
      if (map->component != INSTALL_DEV)
        continue;
      const char *from = map->from;
      if (map->directory_reference) {
        if (directory && same(from, source))
          return map->to;
        continue;
      }
      const bool wildcard = strchr(from, '*') != NULL;
      const bool file = is_file(from) || producer(g, from);
      if (wildcard || file) {
        if (!same(parent(from), directory ? source : parent(source)))
          continue;
        if (directory)
          return map->to;
        if (same(from, source) ||
            (wildcard && filename_matches(filename(from), filename(source))))
          return join_relative(map->to, filename(source));
      } else if (inside(from, source)) {
        const char *tail = source + strlen(from);
        return join_relative(map->to, *tail == '/' ? tail + 1 : tail);
      }
    }
  }
  failf("{}: SDK export has no install mapping for '{}'", m->name, source);
}

static void pc_arg(Text *text, const char *name, const char *relative,
                   const Module *m) {
  if (strpbrk(name, "\r\n") || (relative && strpbrk(relative, "\r\n")))
    failf("{}: newline in SDK export argument", m->name);
  if (text->length)
    append(text, " ");
  if (!relative)
    append(text, "\"");
  const char *parts[] = {name, relative ? "${prefix}/" : "",
                         relative ? relative : ""};
  for (size_t i = 0; i < sizeof(parts) / sizeof(*parts); ++i)
    for (const char *c = parts[i]; *c; ++c) {
      if (*c == '\\' || *c == '"' ||
          (relative && (isspace((unsigned char)*c) || *c == '\'' || *c == '#')))
        append(text, "\\");
      append_n(text, c, 1);
    }
  if (!relative)
    append(text, "\"");
}

static const char *encode_json(const Json *json) {
  size_t size;
  char *encoded = json_serialize(json, &size);
  if (!encoded)
    fail("cannot serialize SDK metadata");
  const char *value = slice(encoded, size);
  json_serialize_free(encoded);
  return value;
}

static void pkg_path(Json *items, const char *relative) {
  json_add(items, json_create_string(format_string("../../../{}", relative)));
}

static void sdk_link_usage(const Graph *g, const Module *m, const Usage *usage,
                           Json *dirs, Json *libs, Json *flags, Text *pc_dirs,
                           Text *pc_libs) {
  for (size_t i = 0; i < usage->lib_dirs.count; ++i) {
    const char *dir = mapped_path(g, m, usage->lib_dirs.items[i], true);
    pkg_path(dirs, dir);
    pc_arg(pc_dirs, "-L", dir, m);
  }
  for (size_t i = 0; i < usage->libs.count; ++i) {
    const char *lib = usage->libs.items[i];
    if (strchr(lib, '/') || strchr(lib, '\\')) {
      const char *file = mapped_path(g, m, lib, false);
      pkg_path(libs, file);
      pc_arg(pc_libs, "", file, m);
    } else {
      json_add(libs, json_create_string(lib));
      pc_arg(pc_libs,
             starts(lib, "-") || ends(lib, ".lib") ? lib
                                                   : format_string("-l{}", lib),
             NULL, m);
    }
  }
  for (size_t i = 0; i < usage->link_flags.count; ++i) {
    const char *flag = usage->link_flags.items[i];
    if (strstr(flag, g->project->root))
      failf("{}: SDK link flag includes a project path: '{}'", m->name, flag);
    json_add(flags, json_create_string(flag));
    pc_arg(pc_libs, flag, NULL, m);
  }
}

static void sdk_compile_usage(const Graph *g, const Module *m, Usage *usage,
                              Strings *packages, Strings *visited) {
  if (contains(visited, m->name))
    return;
  push(visited, m->name);
  for (size_t i = 0; i < m->public_deps.count; ++i) {
    const Module *dep = find_module(g, m->public_deps.items[i]);
    if (dep->sdk_name)
      unique(packages, dep->name);
    else
      sdk_compile_usage(g, dep, usage, packages, visited);
  }
  merge_compile_usage(usage, &m->declared_public_usage);
}

static void sdk_runtime(const Graph *g, const Module *m, Strings *visited,
                        Strings *files, Strings *packages) {
  if (contains(visited, m->name) || m->test_only)
    return;
  push(visited, m->name);
  if (packages && m->sdk_name) {
    unique(packages, m->name);
    return;
  }
  if (m->kind == MODULE_SHARED)
    unique(files, join_relative(artifact_install_dir(g, m->artifact),
                                filename(m->artifact)));
  if (m->kind == MODULE_EXECUTABLE)
    return;
  const char *directory = same(m->tools->os, "windows") ? "bin" : "lib";
  const Strings *bins = packages ? &m->sdk_runtime_bins : &m->runtime_bins;
  for (size_t i = 0; i < bins->count; ++i)
    unique(files, join_relative(directory, filename(bins->items[i])));
  const Strings *deps[] = {&m->public_deps, &m->private_deps, &m->runtime_deps};
  for (size_t j = 0; j < sizeof(deps) / sizeof(*deps); ++j)
    for (size_t i = 0; i < deps[j]->count; ++i)
      sdk_runtime(g, find_module(g, deps[j]->items[i]), visited, files,
                  packages);
}

static void package_references(const Graph *g, const Module *m,
                               const Strings *packages, Json *names,
                               Json *versions, Text *requires) {
  for (size_t i = 0; i < packages->count; ++i) {
    const Module *dep = find_module(g, packages->items[i]);
    if (!identifier(dep->sdk_name) || !dep->sdk_version ||
        !identifier(dep->sdk_version))
      failf("{}: SDK dependency {} requires its published name and version",
            m->name, dep->name);
    const char *previous = json_get_string(versions, dep->sdk_name);
    if (previous) {
      if (!same(previous, dep->sdk_version))
        failf("{}: conflicting SDK versions for {}", m->name, dep->sdk_name);
      continue;
    }
    json_add(names, json_create_string(dep->sdk_name));
    json_set(versions, dep->sdk_name, json_create_string(dep->sdk_version));
    if (requires) {
      if (requires->length)
        append(requires, ", ");
      append_format(requires, "{} = {}", dep->sdk_name, dep->sdk_version);
    }
  }
}

void emit_sdk(const Graph *g, const Module *m, const BuildTemplate *json,
              const BuildTemplate *pc, const char *manifest,
              const char *pkgconfig) {
  Json *usage = own(json_create_object());
  Json *includes = json_create_array(), *defs = json_create_object();
  Json *cflags = json_create_array(), *dirs = json_create_array();
  Json *libs = json_create_array(), *link_flags = json_create_array();
  Json *runtime = own(json_create_array());
  Json *versions = own(json_create_object());
  Json *private_usage = own(json_create_object());
  Json *runtime_deps = own(json_create_array());
  json_set(usage, "includeDirs", includes);
  json_set(usage, "defines", defs);
  json_set(usage, "flags", cflags);
  json_set(usage, "libDirs", dirs);
  json_set(usage, "libs", libs);
  json_set(usage, "linkFlags", link_flags);
  Text pc_cflags = {0}, pc_dirs = {0}, pc_libs = {0};
  Text requires = {0}, requires_private = {0};
  Strings public_packages = {0}, link_packages = {0}, runtime_packages = {0};
  Usage own_usage = {0};
  const Usage *u = &m->public_usage;
  if (m->export_package_deps) {
    if (m->sdk_name)
      failf("{}: packageDeps requires a library built by this project",
            m->name);
    Strings visited = {0};
    sdk_compile_usage(g, m, &own_usage, &public_packages, &visited);
    u = &own_usage;
  }
  for (size_t i = 0; i < u->includes.count; ++i) {
    const char *dir = mapped_path(g, m, u->includes.items[i], true);
    pkg_path(includes, dir);
    pc_arg(&pc_cflags, "-I", dir, m);
  }
  for (size_t i = 0; i < u->defines.count; ++i) {
    const Setting *d = &u->defines.items[i];
    const char *value =
        json_type(d->value) == JSON_NULL ? NULL : string(d->value, d->origin);
    json_set(defs, d->name,
             value ? json_create_string(value) : json_create_null());
    pc_arg(&pc_cflags,
           value ? format_string("-D{}={}", d->name, value)
                 : format_string("-D{}", d->name),
           NULL, m);
  }
  for (size_t i = 0; i < u->flags.count; ++i) {
    const char *flag = u->flags.items[i];
    if (strstr(flag, g->project->root))
      failf("{}: SDK compile flag includes a project path: '{}'", m->name,
            flag);
    json_add(cflags, json_create_string(flag));
    pc_arg(&pc_cflags, flag, NULL, m);
  }
  Strings closure = {0}, visited = {0}, files = {0};
  push(&closure, m->name);
  if (m->kind != MODULE_SHARED)
    ordered_link_modules(g, m, &closure, m->export_package_deps);
  for (size_t i = 0; i < closure.count; ++i) {
    const Module *dep = find_module(g, closure.items[i]);
    if (dep != m && m->export_package_deps && dep->sdk_name) {
      if (!contains(&public_packages, dep->name))
        unique(&link_packages, dep->name);
      continue;
    }
    const char *artifact = dep->import_lib ? dep->import_lib : dep->artifact;
    if (artifact) {
      const char *file = mapped_path(g, m, artifact, false);
      pkg_path(libs, file);
      pc_arg(&pc_libs, "", file, m);
    }
    sdk_link_usage(g, m, &dep->public_usage, dirs, libs, link_flags, &pc_dirs,
                   &pc_libs);
    if (dep->kind == MODULE_STATIC || dep->kind == MODULE_PROVIDER)
      sdk_link_usage(g, m, &dep->private_usage, dirs, libs, link_flags,
                     &pc_dirs, &pc_libs);
  }
  sdk_runtime(g, m, &visited, &files,
              m->export_package_deps ? &runtime_packages : NULL);
  if (public_packages.count) {
    Json *deps = json_create_array();
    package_references(g, m, &public_packages, deps, versions,
                       m->kind == MODULE_SHARED ? &requires_private : &requires);
    json_set(usage, "deps", deps);
  }
  if (link_packages.count) {
    Json *deps = json_create_array();
    package_references(g, m, &link_packages, deps, versions, &requires_private);
    json_set(private_usage, "deps", deps);
  }
  Strings runtime_only = {0};
  for (size_t i = 0; i < runtime_packages.count; ++i) {
    const char *name = runtime_packages.items[i];
    if (!contains(&public_packages, name) && !contains(&link_packages, name))
      push(&runtime_only, name);
  }
  package_references(g, m, &runtime_only, runtime_deps, versions, NULL);
  for (size_t i = 0; i < files.count; ++i)
    pkg_path(runtime, files.items[i]);
  const SdkContext context = {
      .name = vstr_from_cstr(m->name),
      .version =
          vstr_from_cstr(m->export_version ? m->export_version : "0.0.0"),
      .os = vstr_from_cstr(m->tools->os),
      .arch = vstr_from_cstr(m->tools->arch),
      .abi = vstr_from_cstr(package_abi(m->tools)),
      .config = vstr_from_cstr(g->project->config),
      .usage = vstr_from_cstr(encode_json(usage)),
      .runtime = vstr_from_cstr(encode_json(runtime)),
      .private_usage =
          vstr_from_cstr(link_packages.count ? encode_json(private_usage) : ""),
      .runtime_deps =
          vstr_from_cstr(runtime_only.count ? encode_json(runtime_deps) : ""),
      .dependency_versions = vstr_from_cstr(
          json_object_size(versions) ? encode_json(versions) : ""),
      .requires = vstr_from_cstr(contents(&requires)),
      .requires_private = vstr_from_cstr(contents(&requires_private)),
      .linkage = vstr_from_cstr(m->export_package_deps && m->kind == MODULE_SHARED
                                   ? "shared" : ""),
      .cflags = vstr_from_cstr(contents(&pc_cflags)),
      .libs = vstr_from_cstr(format_string(
          "{}{}{}", contents(&pc_dirs),
          pc_dirs.length && pc_libs.length ? " " : "", contents(&pc_libs))),
  };
  static const cmeta_type_identity identity =
      CMETA_TYPE_ID_ATOM_INIT("slate.sdk.context");
  static const cmeta_type_desc storage = {.name = "SdkContext",
                                          .size = sizeof(SdkContext),
                                          .align = _Alignof(SdkContext),
                                          .kind = CMETA_T_OBJECT,
                                          .identity = &identity};
  const cmeta_data_desc *str = jinja_cmeta_vstr_data();
#define SDK_FIELD(field)                                                       \
  {                                                                            \
    "slate.sdk.context." #field, #field, offsetof(SdkContext, field),    \
        str                                                                    \
  }
  const cmeta_data_field_desc fields[] = {SDK_FIELD(name),
                                          SDK_FIELD(version),
                                          SDK_FIELD(os),
                                          SDK_FIELD(arch),
                                          SDK_FIELD(abi),
                                          SDK_FIELD(config),
                                          SDK_FIELD(usage),
                                          SDK_FIELD(runtime),
                                          SDK_FIELD(private_usage),
                                          SDK_FIELD(runtime_deps),
                                          SDK_FIELD(dependency_versions),
                                          SDK_FIELD(requires),
                                          SDK_FIELD(requires_private),
                                          SDK_FIELD(linkage),
                                          SDK_FIELD(cflags),
                                          SDK_FIELD(libs)};
#undef SDK_FIELD
  const cmeta_data_struct_shape shape = {StructMeta(SdkContext), fields,
                                         sizeof(fields) / sizeof(*fields)};
  const cmeta_data_desc descriptor = {
      .struct_size = sizeof(descriptor),
      .abi_version = CMETA_DATA_DESC_ABI_VERSION,
      .stable_id = "slate.sdk.context.data",
      .display_name = "SdkContext",
      .kind = CMETA_DATA_STRUCT,
      .storage_type = &storage,
      .shape = &shape};
  const Text pkg = render_template(json, &descriptor, &context, NULL);
  const Text metadata = render_template(pc, &descriptor, &context, NULL);
  write_file(manifest, contents(&pkg), pkg.length);
  write_file(pkgconfig, contents(&metadata), metadata.length);
}
