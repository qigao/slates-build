#include "module.h"

#include <limits.h>
#include <string.h>

static const char *revision_command(Project *p, const char *git,
                                     const char *const *args) {
  const char *value = NULL;
  const char *problem = probe_program(git, args, p->root, false, &value);
  if (problem)
    fail(problem);
  return value;
}

static const char *source_revision(Project *p) {
  if (p->source_revision)
    return p->source_revision;
  const char *declared = optional_string(get(&p->fields, "sourceRevision"),
                                          "sourceRevision");
  if (declared) {
    const char *problem = NULL;
    p->source_revision = expand_env(p, declared, "sourceRevision", &problem, true);
    if (!p->source_revision)
      fail(problem);
  } else {
    const char *git = find_program(p->root, "git");
    if (!git)
      fail("source revision requires Git or an explicit sourceRevision");
    p->source_revision = revision_command(p, git,
        (const char *const[]){"rev-parse", "--verify", "HEAD", NULL});
    const char *head = revision_command(p, git,
        (const char *const[]){"rev-parse", "--git-path", "HEAD", NULL});
    unique(&p->inputs, path(p->root, head));
    const char *ref = revision_command(p, git,
        (const char *const[]){"rev-parse", "--symbolic-full-name", "HEAD", NULL});
    const char *ref_path = path(p->root, revision_command(p, git,
        (const char *const[]){"rev-parse", "--git-path", ref, NULL}));
    if (is_file(ref_path))
      unique(&p->inputs, ref_path);
    const char *packed = path(p->root, revision_command(p, git,
        (const char *const[]){"rev-parse", "--git-path", "packed-refs", NULL}));
    if (is_file(packed))
      unique(&p->inputs, packed);
  }
  size_t length = strlen(p->source_revision);
  if ((length != 40 && length != 64) ||
      p->source_revision[strspn(p->source_revision, "0123456789abcdefABCDEF")])
    fail("sourceRevision must be a full hexadecimal Git object ID");
  return p->source_revision;
}

const char *module_text(Project *p, const Module *m, const char *text) {
  const char *problem = NULL;
  const char *expanded = expand_env(p, text, m->manifest, &problem, true);
  if (!expanded)
    fail(problem);
  Text value = {0};
  for (const char *c = expanded; *c;) {
    if (starts(c, "${source:revision}")) {
      append(&value, source_revision(p));
      c += strlen("${source:revision}");
    } else if (starts(c, "$root") && (!c[5] || c[5] == '/')) {
      append(&value, p->root);
      c += 5;
    } else if (starts(c, "$moduledir") && (!c[10] || c[10] == '/')) {
      append(&value, m->directory);
      c += 10;
    } else if (starts(c, "$builddir") && (!c[9] || c[9] == '/')) {
      append(&value, p->build_dir);
      c += 9;
    } else if (starts(c, "$target") && (!c[7] || c[7] == '/')) {
      if (!m->artifact)
        failf("{}: $target requires a module artifact", m->name);
      append(&value, m->artifact);
      c += 7;
    } else if ((starts(c, "$vcpkg") && (!c[6] || c[6] == '/')) ||
               (starts(c, "$vcpkgConfig") && (!c[12] || c[12] == '/'))) {
      const bool configured = c[6] == 'C';
      append(&value, vcpkg_tree(p, m, configured));
      c += configured ? 12 : 6;
    } else {
      append_n(&value, c++, 1);
    }
  }
  return contents(&value);
}

const char *module_path(Project *p, const Module *m, const char *name) {
  return path(m->directory, module_text(p, m, name));
}

void read_module_paths(Project *p, const Module *m, Strings *list,
                       const Json *value) {
  Strings names = {0};
  read_strings(&names, value, m->manifest);
  for (size_t i = 0; i < names.count; ++i)
    unique(list, module_path(p, m, names.items[i]));
}

void read_usage(Project *p, const Module *m, Usage *u, Strings *deps,
                const Json *value, const char *origin) {
  if (!value)
    return;
  check_fields(value, origin,
               " includeDirs requiredIncludeDirs libDirs defines libs flags "
               "linkFlags deps ");
  read_module_paths(p, m, &u->includes, member(value, "includeDirs"));
  Strings required = {0};
  read_module_paths(p, m, &required, member(value, "requiredIncludeDirs"));
  for (size_t i = 0; i < required.count; ++i) {
    const char *directory = required.items[i];
    if (!is_dir(directory))
      failf("{}.requiredIncludeDirs: directory not found '{}'", origin,
            directory);
    unique(&u->includes, directory);
  }
  read_module_paths(p, m, &u->lib_dirs, member(value, "libDirs"));
  Strings libs = {0};
  read_strings(&libs, member(value, "libs"), origin);
  for (size_t i = 0; i < libs.count; ++i) {
    const char *lib = libs.items[i];
    const char *item = module_text(p, m, lib);
    if (strchr(item, '/') || strchr(item, '\\'))
      item = path(m->directory, item);
    unique(&u->libs, item);
  }
  const Json *defines = member(value, "defines");
  if (defines) {
    object(defines, origin);
    for (size_t i = 0; i < json_object_size(defines); ++i) {
      const Json *definition = json_object_value(defines, i);
      if (json_type(definition) != JSON_NULL) {
        const char *raw = string(definition, origin);
        const char *expanded = module_text(p, m, raw);
        if (!same(raw, expanded))
          definition = own(json_create_string(expanded));
      }
      put(&u->defines, json_object_key(defines, i), definition, origin);
    }
  }
  read_strings(&u->flags, member(value, "flags"), origin);
  read_strings(&u->link_flags, member(value, "linkFlags"), origin);
  read_strings(deps, member(value, "deps"), origin);
}

static void add_tasks(Graph *g, Module *m, const Json *value) {
  if (!value)
    return;
  array(value, m->manifest);
  for (size_t i = 0; i < json_array_size(value); ++i) {
    const Json *data = json_array_get(value, i);
    check_fields(
        data, m->manifest,
        " name builtin template data inputs outputs restat tool program args ");
    Task *task = take(sizeof(*task));
    task->owner = m;
    task->name = string(member(data, "name"), m->manifest);
    if (!identifier(task->name))
      failf("{}: invalid task name '{}'", m->name, task->name);
    for (size_t j = 0; j < g->task_count; ++j)
      if (g->tasks[j]->owner == m && same(g->tasks[j]->name, task->name))
        failf("{}: duplicate task '{}'", m->name, task->name);
    task->engine = optional_string(member(data, "builtin"), task->name);
    task->tool = optional_string(member(data, "tool"), task->name);
    task->program = optional_string(member(data, "program"), task->name);
    const char *template =
        optional_string(member(data, "template"), task->name);
    const char *context = optional_string(member(data, "data"), task->name);
    if (template)
      task->template = module_path(g->project, m, template);
    if (context)
      task->data = module_path(g->project, m, context);
    if ((task->engine != NULL) + (task->tool != NULL) +
            (task->program != NULL) !=
        1)
      failf("{}/{}: requires exactly one of builtin, tool or program", m->name,
            task->name);
    const bool mustache = same(task->engine, "mustache");
    const bool copy_task =
        same(task->engine, "copy") || same(task->engine, "copy_if_different");
    if (task->engine && !mustache && !copy_task)
      failf("{}/{}: unsupported builtin '{}'", m->name, task->name,
            task->engine);
    if (mustache != (task->template != NULL) || (!mustache && task->data))
      failf("{}/{}: Mustache requires template and accepts optional data",
            m->name, task->name);
    task->input_paths = member(data, "inputs");
    read_module_paths(g->project, m, &task->outputs, member(data, "outputs"));
    if (!task->outputs.count || (task->engine && task->outputs.count != 1))
      failf("{}/{}: expected declared outputs (one for a builtin)", m->name,
            task->name);
    for (size_t j = 0; j < task->outputs.count; ++j)
      if (!inside(g->project->build_dir, task->outputs.items[j]) ||
          same(g->project->build_dir, task->outputs.items[j]))
        failf("{}/{}: outputs must be inside buildDir", m->name, task->name);
    read_strings(&task->args, member(data, "args"), task->name);
    g->tasks = reserve(g->tasks, g->task_count + 1, &g->task_capacity,
                       sizeof(*g->tasks));
    g->tasks[g->task_count++] = task;
  }
}

static bool matches(const Module *m, const Project *p, const Json *when) {
  check_fields(when, m->manifest, " os arch driver config native features feature ");
  for (size_t i = 0; i < json_object_size(when); ++i) {
    const char *field = json_object_key(when, i);
    const Json *expected = json_object_value(when, i);
    if (same(field, "native")) {
      if (json_type(expected) != JSON_BOOL)
        failf("{}: when.native must be a boolean", m->manifest);
      if (json_bool(expected) != (m->tools == &p->host || p->native))
        return false;
      continue;
    }
    if (same(field, "features") || same(field, "feature")) {
      Strings required = {0};
      if (json_type(expected) == JSON_ARRAY)
        read_strings(&required, expected, m->manifest);
      else
        push(&required, string(expected, m->manifest));
      for (size_t j = 0; j < required.count; ++j)
        if (!identifier(required.items[j]))
          failf("{}: invalid feature '{}'", m->manifest, required.items[j]);
      for (size_t j = 0; j < required.count; ++j)
        if (!contains(&p->features, required.items[j]))
          return false;
      continue;
    }
    const char *actual = same(field, "os")       ? m->tools->os
                         : same(field, "arch")   ? m->tools->arch
                         : same(field, "driver") ? m->tools->driver
                                                 : p->config;
    if (json_type(expected) == JSON_ARRAY) {
      Strings candidates = {0};
      read_strings(&candidates, expected, m->manifest);
      if (!contains(&candidates, actual))
        return false;
    } else if (!same(actual, string(expected, m->manifest))) {
      return false;
    }
  }
  return true;
}

static void apply_module_fields(Graph *g, Module *m, const Module *usage_context,
                                const Json *value, Strings *exclusions,
                                const char *origin) {
  Project *p = g->project;
  const Json *sources = member(value, "sources");
  if (sources) {
    check_fields(sources, origin, " files exclude objc ");
    read_module_paths(p, m, &m->sources, member(sources, "files"));
    read_module_paths(p, m, exclusions, member(sources, "exclude"));
    read_module_paths(p, m, &m->objc_sources, member(sources, "objc"));
  }
  read_usage(p, usage_context, &m->public_usage, &m->public_deps,
             member(value, "public"), origin);
  read_usage(p, usage_context, &m->private_usage, &m->private_deps,
             member(value, "private"), origin);
  overlay(&m->options, member(value, "options"), origin);
  const Json *rules = member(value, "ninjaRules");
  if (rules) {
    const char *where = format_string("{}.ninjaRules", origin);
    check_fields(rules, where, " compile archive link task ");
    for (size_t i = 0; i < json_object_size(rules); ++i) {
      const char *key = json_object_key(rules, i);
      const Json *rule = json_object_value(rules, i);
      const char *name = string(rule, where);
      if (!identifier(name))
        failf("{}: invalid Ninja rule name '{}'", where, name);
      put(&m->ninja_rules, key, rule, where);
    }
  }
  read_strings(&m->runtime_deps, member(value, "runtimeDeps"), origin);
  read_module_paths(p, usage_context, &m->runtime_bins, member(value, "runtimeBins"));
  const Json *install = member(value, "install");
  if (install) {
    const char *where = format_string("{}.install", origin);
    check_fields(install, where, " headers assets version packageDeps ");
    m->export_target = m->kind != MODULE_EXECUTABLE &&
                       !same(json_get_string(m->data, "kind"), "cmeta_plugin");
    const char *version = optional_string(member(install, "version"), where);
    if (version) {
      if (!identifier(version))
        failf("{}: invalid SDK version '{}'", where, version);
      m->export_version = version;
    }
    const Json *package_deps = member(install, "packageDeps");
    if (package_deps) {
      if (!m->export_target || json_type(package_deps) != JSON_BOOL)
        failf("{}: packageDeps requires a library export and a boolean", where);
      m->export_package_deps = json_bool(package_deps);
    }
    const char *fields[] = {"assets", "headers"};
    for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
      const Json *mappings = member(install, fields[i]);
      if (!mappings)
        continue;
      array(mappings, where);
      for (size_t j = 0; j < json_array_size(mappings); ++j) {
        const Json *mapping = json_array_get(mappings, j);
        check_fields(mapping, where, " from to ");
        const char *from = string(member(mapping, "from"), where);
        const char *to = string(member(mapping, "to"), where);
        if (!*from)
          failf("{}: install source cannot be empty", where);
        add_install_mapping(m, i ? INSTALL_DEV : INSTALL_RUNTIME,
                            module_path(p, m, from), to, where);
      }
    }
  }
  add_tasks(g, m, member(value, "preTasks"));
}

static ModuleKind kind(const char *name, const char *label) {
  if (same(name, "executable") || same(name, "exec"))
    return MODULE_EXECUTABLE;
  if (same(name, "static") || same(name, "static_lib"))
    return MODULE_STATIC;
  if (same(name, "shared") || same(name, "shared_lib") ||
      same(name, "cmeta_plugin"))
    return MODULE_SHARED;
  if (same(name, "header_only"))
    return MODULE_HEADER_ONLY;
  failf("{}: module kind '{}' is not implemented", label, name);
}

static void init_artifact(Project *p, Module *m, const char *name,
                          const char *prefix, bool plugin) {
  bool windows = same(m->tools->os, "windows");
  const ArtifactNames *names = &m->tools->artifacts;
  const char *base =
      m->tools == &p->host ? path(p->build_dir, "host") : p->build_dir;
  if (m->kind == MODULE_EXECUTABLE)
    m->artifact =
        path(base, format_string("bin/{}{}", name, names->executable_suffix));
  else if (m->kind == MODULE_STATIC)
    m->artifact =
        path(base, format_string("lib/{}{}{}", names->static_prefix, name,
                                 names->static_suffix));
  else if (m->kind == MODULE_SHARED) {
    const char *directory = plugin ? "plugins" : windows ? "bin" : "lib";
    if (!prefix)
      prefix = names->shared_prefix;
    m->artifact = path(base, format_string("{}/{}{}{}", directory, prefix, name,
                                           names->shared_suffix));
    if (windows && !plugin)
      m->import_lib =
          path(base, format_string("lib/{}{}{}", names->import_prefix, name,
                                   names->import_suffix));
  }
}

static const char *declare_target(Settings *declared, const char *file,
                                  const Json *data, const char *default_name) {
  const Json *field = member(data, "name");
  const char *name = default_name ? optional_string(field, file)
                                  : string(field, file);
  if (!name)
    name = default_name;
  if (!identifier(name))
    failf("{}: invalid target name '{}'", file, name);
  const Setting *other = setting(declared, name);
  if (other)
    failf("duplicate target name '{}' in '{}' and '{}'", name, other->origin,
          file);
  put(declared, name, data, file);
  return name;
}

static void append_module(Graph *g, Module *m) {
  g->modules =
      reserve(g->modules, g->count + 1, &g->capacity, sizeof(*g->modules));
  g->modules[g->count++] = m;
}

#define TEST_FIELDS " name namePrefix program tool args timeout workingDirectory environment labels "

static void check_provider_forms(const Json *data, const char *name) {
  const Json *variants = member(data, "variants");
  if (variants)
    array(variants, name);
  const size_t count = variants ? json_array_size(variants) : 0;
  const Json *first = NULL;
  for (size_t i = 0; i <= count; ++i) {
    const Json *layer = i ? json_array_get(variants, i - 1) : data;
    const Json *provider = member(layer, "provider");
    if (!provider)
      continue;
    if (member(data, "kind"))
      failf("{}: specify exactly one of kind or provider", name);
    const char *origin = i ? format_string("{}.variants[{}].provider", name, i - 1)
                           : format_string("{}.provider", name);
    const Json *root = member(provider, "root");
    const Json *path_value = member(provider, "path");
    if (root || path_value) {
      if (root && member(provider, "port")) {
        check_fields(provider, origin, " root port pc static ");
        if (!same(string(root, origin), "$vcpkg"))
          failf("{}: port requires the $vcpkg root", origin);
      } else {
        check_fields(provider, origin, root ? " root " : " path ");
      }
      if (!*string(root ? root : path_value, origin))
        failf("{}: expected a nonempty path", origin);
    } else {
      check_fields(provider, origin, " url sha256 file ");
      if (!member(provider, "url") || !member(provider, "sha256"))
        failf("{}: remote provider requires url and sha256", origin);
      string(member(provider, "url"), origin);
      string(member(provider, "sha256"), origin);
    }
    if (first && (member(first, "root") != NULL) != (root != NULL))
      failf("{}: one library cannot mix custom usage and SDK imports", name);
    first = provider;
  }
  if (!first || member(first, "root"))
    return;
  check_fields(data, name,
               " $schema include modules targets tests forEach name visibility "
               "toolchainRole testOnly when variants provider install ");
  if (member(data, "install"))
    check_fields(member(data, "install"), name, " ");
  for (size_t i = 0; i < count; ++i)
    check_fields(json_array_get(variants, i), format_string("{}.variants[{}]", name, i),
                 " when provider ");
}

static void add_module(Graph *g, Settings *declared, const char *file,
                       const char *default_name, const Json *data,
                       const char *matched_source, bool direct) {
  check_fields(
      data, file,
      " $schema include modules name kind visibility toolchainRole extends sources "
      "private public options variants runtimeDeps runtimeBins preTasks targets test "
      "outputPrefix forEach tests when testOnly ninjaRules install provider ");
  if (!direct && (member(data, "name") || member(data, "include") ||
                  member(data, "modules") || member(data, "tests")))
    failf("{}: name, include, modules and tests belong at the top level of the manifest",
          file);
  const char *name = declare_target(declared, file, data, default_name);
  check_provider_forms(data, name);
  Project *p = g->project;
  const Json *test_only = member(data, "testOnly");
  if (test_only && json_type(test_only) != JSON_BOOL)
    failf("{}: testOnly must be a boolean", name);
  if (!p->tests &&
      (test_only ? json_bool(test_only) : member(data, "test") != NULL))
    return;
  Module *m = take(sizeof(*m));
  m->manifest = file;
  m->directory = parent(file);
  m->name = name;
  m->data = data;
  m->export_version = p->version;
  m->test_only = test_only ? json_bool(test_only) : member(data, "test") != NULL;
  const char *type = optional_string(member(data, "kind"), name);
  m->kind = type ? kind(type, name) : MODULE_PROVIDER;
  const char *prefix = optional_string(member(data, "outputPrefix"), name);
  if (prefix && (m->kind != MODULE_SHARED || (*prefix && !identifier(prefix))))
    failf("{}: outputPrefix requires a shared library and a valid filename "
          "prefix",
          name);
  const char *role = optional_string(member(data, "toolchainRole"), name);
  if (role && !same(role, "host") && !same(role, "target"))
    failf("{}: invalid toolchainRole '{}'", name, role);
  m->tools = same(role, "host") ? &p->host : &p->target;
  const Json *when = member(data, "when");
  if (when && !matches(m, p, when))
    return;
  init_artifact(p, m, name, prefix, same(type, "cmeta_plugin"));
  const Json *test = p->tests ? member(data, "test") : NULL;
  if (test) {
    check_fields(test, name, TEST_FIELDS);
    m->test_name = optional_string(member(test, "name"), name);
    const char *test_prefix =
        optional_string(member(test, "namePrefix"), name);
    if (m->test_name && test_prefix)
      failf("{}: test.name and test.namePrefix are mutually exclusive", name);
    if (!m->test_name)
      m->test_name =
          test_prefix ? format_string("{}{}", test_prefix, name) : name;
    m->test_program = optional_string(member(test, "program"), name);
    m->test_tool = optional_string(member(test, "tool"), name);
    if (m->test_program && m->test_tool)
      failf("{}: test.program and test.tool are mutually exclusive", name);
    if ((m->kind != MODULE_EXECUTABLE &&
         (m->kind != MODULE_HEADER_ONLY || (!m->test_program && !m->test_tool))) ||
        !*m->test_name ||
        strpbrk(m->test_name, "\r\n"))
      failf("{}: test requires an executable or a header_only runner with "
            "test.program/test.tool and a valid test.name", name);
    read_strings(&m->test_args, member(test, "args"), name);
    const char *directory =
        optional_string(member(test, "workingDirectory"), name);
    if (directory)
      m->test_directory = module_path(p, m, directory);
    Strings environment = {0};
    read_strings(&environment, get(&p->fields, "testEnvironment"), name);
    read_strings(&environment, member(test, "environment"), name);
    for (size_t i = 0; i < environment.count; ++i) {
      const char *entry = environment.items[i];
      const char *equal = strchr(entry, '=');
      if (!equal || equal == entry)
        failf("{}: test environment requires NAME=value", name);
      size_t key_length = (size_t)(equal - entry) + 1;
      size_t j = 0;
      while (j < m->test_environment.count &&
             strncmp(m->test_environment.items[j], entry, key_length))
        ++j;
      if (j == m->test_environment.count)
        push(&m->test_environment, entry);
      else
        m->test_environment.items[j] = entry;
    }
    read_strings(&m->test_labels, member(test, "labels"), name);
    const Json *timeout = member(test, "timeout");
    if (timeout) {
      double seconds =
          json_type(timeout) == JSON_NUMBER ? json_number(timeout) : 0;
      if (!(seconds >= 1 && seconds <= UINT_MAX) ||
          seconds != (unsigned)seconds)
        failf("{}: test.timeout must be a positive whole number of seconds",
              name);
      m->test_timeout = (unsigned)seconds;
    }
  }
  const char *standards[] = {"cStd", "cxxStd"};
  for (size_t i = 0; i < sizeof(standards) / sizeof(*standards); ++i) {
    const Setting *entry = setting(&p->fields, standards[i]);
    if (entry)
      put(&m->options, entry->name, entry->value, entry->origin);
  }
  for (size_t i = 0; i < p->options.count; ++i) {
    Setting entry = p->options.items[i];
    put(&m->options, entry.name, entry.value, entry.origin);
  }
  for (size_t i = 0; i < p->definitions.count; ++i) {
    Setting entry = p->definitions.items[i];
    put(&m->compile_usage.defines, entry.name, entry.value, entry.origin);
  }
  read_strings(&m->compile_usage.flags, get(&p->fields, "flags"), p->name);
  Strings styles = {0}, stack = {0}, exclusions = {0};
  read_strings(&styles, member(data, "extends"), name);
  for (size_t i = 0; i < p->preset_styles.count; ++i)
    apply_style(p, p->preset_styles.items[i], &m->options, &m->compile_usage,
                &stack);
  for (size_t i = 0; i < styles.count; ++i)
    apply_style(p, styles.items[i], &m->options, &m->compile_usage, &stack);
  const Json *variants = member(data, "variants");
  Settings layers = {0};
  put(&layers, name, data, name);
  const Json *provider = member(data, "provider");
  if (variants) {
    array(variants, name);
    for (size_t i = 0; i < json_array_size(variants); ++i) {
      const Json *variant = json_array_get(variants, i);
      const char *origin = format_string("{}.variants[{}]", name, i);
      check_fields(variant, origin,
                   " when sources public private options runtimeDeps "
                   "runtimeBins preTasks ninjaRules install provider ");
      if (matches(m, p, member(variant, "when"))) {
        put(&layers, origin, variant, origin);
        if (member(variant, "provider"))
          provider = member(variant, "provider");
      }
    }
  }
  if ((type != NULL) == (provider != NULL))
    failf("{}: specify exactly one of kind or provider", name);
  m->provider = provider;
  Module usage_context = *m;
  if (provider) {
    const char *root = optional_string(member(provider, "root"), name);
    const char *local = optional_string(member(provider, "path"), name);
    if (root) {
      usage_context.directory = module_path(p, m, root);
      if (!is_dir(usage_context.directory))
        failf("{}: provider.root requires an SDK directory: '{}'", name, usage_context.directory);
    } else if (local) {
      m->provider_path = module_path(p, m, local);
      if (is_dir(m->provider_path))
        failf("{}: provider.path requires an exported SDK file: '{}'", name, m->provider_path);
    }
  }
  for (size_t i = 0; i < layers.count; ++i)
    apply_module_fields(g, m, &usage_context, layers.items[i].value,
                        &exclusions, layers.items[i].origin);
  m->declared_public_includes = m->public_usage.includes;
  if (m->export_target && (same(name, ".") || same(name, "..")))
    failf("{}: invalid SDK export name '{}'", m->name, name);
  size_t used = 0;
  for (size_t i = 0; i < m->sources.count; ++i)
    if (!contains(&exclusions, m->sources.items[i]))
      m->sources.items[used++] = m->sources.items[i];
  m->sources.count = used;
  if (matched_source)
    unique(&m->sources, matched_source);
  append_module(g, m);
}

static void add_test(Graph *g, Settings *declared, const char *file,
                     const char *name, const Json *data,
                     const char *matched_source) {
  const char *where = format_string("{}.tests.{}", file, name);
  check_fields(data, where,
               TEST_FIELDS "when toolchainRole extends sources private options "
                           "variants runtimeDeps runtimeBins preTasks ninjaRules ");
  const Json *program = member(data, "program");
  const Json *tool = member(data, "tool");
  const bool native = matched_source || member(data, "sources");
  const bool runner = program || tool;
  if (program && tool)
    failf("{}: program and tool are mutually exclusive", where);
  if (native == runner)
    failf("{}: declare either sources or a program/tool", where);

  // Keep test entries independent of declared targets in the manifest.
  // Use the existing graph node and runner for dependency resolution.
  Json *node = own(json_create_object());
  Json *test = json_create_object();
  json_set(node, "test", test);
  json_set(node, "kind", json_create_string(native ? "executable" : "header_only"));
  for (size_t i = 0; i < json_object_size(data); ++i) {
    const char *key = json_object_key(data, i);
    const bool test_field = strstr(TEST_FIELDS, format_string(" {} ", key)) != NULL;
    json_set(test_field ? test : node, key, json_clone(json_object_value(data, i)));
  }
  add_module(g, declared, file, name, node, matched_source, false);
}

static bool matches_files(const Strings *patterns, const char *name) {
  for (size_t i = 0; i < patterns->count; ++i)
    if (filename_matches(patterns->items[i], name))
      return true;
  return false;
}

static void read_file_patterns(Strings *patterns, const Json *value,
                               const char *file) {
  read_strings(patterns, value, file);
  for (size_t i = 0; i < patterns->count; ++i) {
    const char *pattern = patterns->items[i];
    if (!*pattern || pattern[0] == '.' || strpbrk(pattern, "/\\:?[]"))
      failf("{}: forEach requires a filename or a local '*' pattern: '{}'",
            file, pattern);
  }
}

static void add_matching_targets(Graph *g, Settings *declared, const char *file,
                                 const Json *groups) {
  array(groups, file);
  const char *dir = parent(file);
  unique(&g->project->inputs, dir);
  Strings entries = {0}, files = {0};
  list_dir(dir, &entries);
  for (size_t i = 0; i < entries.count; ++i) {
    const char *name = entries.items[i];
    if (name[0] != '.' && is_file(path(dir, name)))
      push(&files, name);
  }
  for (size_t i = 0; i < json_array_size(groups); ++i) {
    const Json *group = json_array_get(groups, i);
    check_fields(group, file, " files exclude namePrefix target test ");
    Strings patterns = {0}, excluded = {0};
    read_file_patterns(&patterns, member(group, "files"), file);
    read_file_patterns(&excluded, member(group, "exclude"), file);
    if (!patterns.count)
      failf("{}: forEach.files requires at least one filename or pattern", file);
    for (size_t j = 0; j < patterns.count; ++j) {
      const char *pattern = patterns.items[j];
      if (!strchr(pattern, '*') && !contains(&files, pattern))
        failf("{}: forEach source does not exist: {}", file, pattern);
    }
    const char *prefix = optional_string(member(group, "namePrefix"), file);
    const Json *test = member(group, "test");
    const Json *target = member(group, "target");
    if ((target != NULL) == (test != NULL))
      failf("{}: forEach requires exactly one of target or test", file);
    if (test)
      target = test;
    object(target, file);
    if (member(target, "name") || member(target, "targets") ||
        member(target, "forEach") || member(target, "tests") ||
        member(target, "include") || member(target, "modules"))
      failf("{}: forEach.{} declares a single entry with a derived name", file,
            test ? "test" : "target");
    for (size_t j = 0; j < files.count; ++j) {
      const char *name = files.items[j];
      if (!matches_files(&patterns, name) || matches_files(&excluded, name))
        continue;
      const char *extension = strrchr(name, '.');
      const char *stem =
          extension ? slice(name, (size_t)(extension - name)) : name;
      const char *target_name =
          prefix ? format_string("{}{}", prefix, stem) : stem;
      if (!identifier(target_name))
        failf("{}: invalid forEach target name '{}' from '{}'", file,
              target_name, name);
      if (test)
        add_test(g, declared, file, target_name, test, path(dir, name));
      else
        add_module(g, declared, file, target_name, target, path(dir, name),
                   false);
    }
  }
}

static const char *module_file(const char *base, const char *directory,
                               const char *from) {
  if (!*directory)
    failf("{}: modules contains an empty directory path; use '.' for the current "
          "directory", from);
  return path(path(base, directory), "module.json");
}

static bool has_sdk_metadata(const Json *data) {
  return member(data, "abi") || member(data, "version");
}

static void collect_manifest(Project *p, Settings *loaded, Strings *stack,
                             const char *file, const char *from, bool library) {
  if (contains(stack, file))
    failf("{}: module include cycle at '{}'", from, file);
  if (setting(loaded, file))
    return;
  if ((!library && !inside(p->root, file)) || !is_file(file))
    failf("{}: '{}' must be {}", from, file,
          library ? "a library manifest file"
                  : "a module manifest file in the repository");
  if (stack->count >= 128)
    failf("{}: module includes are too deep", file);
  const Json *data = load_json(file);
  // Only library manifests can register an installed SDK directly.
  put(loaded, file, data, library ? from : NULL);
  unique(&p->inputs, file);
  if (library && has_sdk_metadata(data))
    return;
  Strings includes = {0}, directories = {0};
  read_strings(&includes, member(data, "include"), file);
  read_strings(&directories, member(data, "modules"), file);
  const char *dir = parent(file);
  push(stack, file);
  for (size_t i = 0; i < includes.count; ++i)
    collect_manifest(p, loaded, stack, path(dir, includes.items[i]), file,
                     library);
  for (size_t i = 0; i < directories.count; ++i)
    collect_manifest(p, loaded, stack,
                     module_file(dir, directories.items[i], file), file,
                     library);
  --stack->count;
}

void load_modules(Graph *g) {
  Project *p = g->project;
  Settings loaded = {0};
  Strings directories = {0}, entries = {0}, stack = {0};
  read_strings(&directories, member(p->manifest, "modules"), "modules");
  for (size_t i = 0; i < directories.count; ++i)
    collect_manifest(p, &loaded, &stack,
                     module_file(p->root, directories.items[i], "slate.json"),
                     "modules", false);
  read_strings(&entries, member(p->manifest, "moduleFiles"), "moduleFiles");
  for (size_t i = 0; i < entries.count; ++i)
    collect_manifest(p, &loaded, &stack, path(p->root, entries.items[i]),
                     "moduleFiles", false);
  for (size_t i = 0; i < p->library_count; ++i) {
    const LibraryPath *library = &p->libraries[i];
    const char *where = format_string("{}.libraries", library->fragment);
    const char *problem = NULL;
    const char *value = expand_env(p, library->path, where, &problem, true);
    if (!value)
      fail(problem);
    collect_manifest(p, &loaded, &stack, path(parent(library->fragment), value),
                     where, true);
  }
  Strings manifests = {0};
  for (size_t i = 0; i < loaded.count; ++i)
    push(&manifests, loaded.items[i].name);
  sort_strings(&manifests);
  Settings declared = {0};
  for (size_t i = 0; i < manifests.count; ++i) {
    const char *file = manifests.items[i];
    const Setting *manifest = setting(&loaded, file);
    const Json *data = manifest->value;
    if (manifest->origin && has_sdk_metadata(data)) {
      Module *m = take(sizeof(*m));
      m->name = declare_target(&declared, file, data, NULL);
      m->directory = parent(file);
      m->manifest = file;
      m->data = data;
      m->kind = MODULE_PROVIDER;
      m->tools = &p->target;
      m->direct_sdk = true;
      append_module(g, m);
      continue;
    }
    const Json *targets = member(data, "targets");
    const Json *tests = member(data, "tests");
    const Json *for_each = member(data, "forEach");
    if (member(data, "kind") || member(data, "provider") || member(data, "variants"))
      add_module(g, &declared, file, filename(parent(file)), data, NULL, true);
    else
      check_fields(data, file, " $schema include modules targets tests forEach ");
    if (targets) {
      object(targets, file);
      for (size_t j = 0; j < json_object_size(targets); ++j) {
        const char *name = json_object_key(targets, j);
        if (!identifier(name))
          failf("{}: invalid subtarget name '{}'", file, name);
        add_module(g, &declared, file, name, json_object_value(targets, j),
                   NULL, false);
      }
    }
    if (tests) {
      object(tests, file);
      for (size_t j = 0; j < json_object_size(tests); ++j)
        add_test(g, &declared, file, json_object_key(tests, j),
                 json_object_value(tests, j), NULL);
    }
    if (for_each)
      add_matching_targets(g, &declared, file, for_each);
  }
}
