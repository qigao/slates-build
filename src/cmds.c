#include "build.h"
#include "module.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static char path_list_separator(void) {
#ifdef _WIN32
  return ';';
#else
  return ':';
#endif
}

bool env_key_equal(const char *a, const char *b, size_t length) {
#ifdef _WIN32
  for (size_t i = 0; i < length; ++i)
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
      return false;
  return true;
#else
  return strncmp(a, b, length) == 0;
#endif
}

static size_t find_env_key(const Strings *entries, const char *key,
                           size_t key_len) {
  for (size_t i = 0; i < entries->count; ++i) {
    const char *item = entries->items[i];
    const char *eq = strchr(item, '=');
    if (eq && (size_t)(eq - item) == key_len && env_key_equal(item, key, key_len))
      return i;
  }
  return entries->count;
}

static const char *lookup_env_value(const Strings *entries, const char *key,
                                    const char *fallback_existing) {
  const size_t key_len = strlen(key);
  const size_t idx = find_env_key(entries, key, key_len);
  if (idx < entries->count)
    return entries->items[idx] + key_len + 1;
  return fallback_existing;
}

void apply_env_entry(Strings *entries, const char *entry) {
  const char *eq = strchr(entry, '=');
  if (!eq || eq == entry)
    failf("environment entry requires NAME=VALUE: '{}'", entry);
  const size_t key_len = (size_t)(eq - entry);
  const size_t idx = find_env_key(entries, entry, key_len);
  if (idx == entries->count)
    push(entries, entry);
  else
    entries->items[idx] = entry;
}

static void remove_env_key(Strings *entries, const char *key) {
  const size_t key_len = strlen(key);
  if (!key_len || strchr(key, '='))
    failf("invalid environment variable name '{}'", key);
  const size_t idx = find_env_key(entries, key, key_len);
  if (idx < entries->count) {
    for (size_t i = idx + 1; i < entries->count; ++i)
      entries->items[i - 1] = entries->items[i];
    --entries->count;
  }
}

void apply_env_modify(Strings *entries, const char *key, const char *value,
                      bool prepend, const char *fallback_existing) {
  if (!*key || strchr(key, '='))
    failf("invalid environment variable name '{}'", key);
  const char *existing = lookup_env_value(entries, key, fallback_existing);
  const char *combined;
  if (!existing || !*existing) {
    combined = value;
  } else if (!*value) {
    combined = existing;
  } else {
    const char sep[2] = {path_list_separator(), '\0'};
    combined = prepend ? format_string("{}{}{}", value, sep, existing)
                       : format_string("{}{}{}", existing, sep, value);
  }
  apply_env_entry(entries, format_string("{}={}", key, combined));
}

static int spawn_passthrough(const char *role, const char *program,
                             const Strings *args, const Strings *env_entries,
                             const char *work_dir, bool clean_env) {
  const char **args_vec = NULL;
  if (args && args->count) {
    args_vec = take((args->count + 1) * sizeof(*args_vec));
    memcpy(args_vec, args->items, args->count * sizeof(*args_vec));
    args_vec[args->count] = NULL;
  }
  const char **env_vec = NULL;
  if (clean_env || (env_entries && env_entries->count)) {
    const size_t n = env_entries ? env_entries->count : 0;
    env_vec = take((n + 1) * sizeof(*env_vec));
    if (n)
      memcpy(env_vec, env_entries->items, n * sizeof(*env_vec));
    env_vec[n] = NULL;
  }
  process_options_t options;
  process_options_init(&options);
  options.program = program;
  options.args = args_vec;
  options.env = env_vec;
  options.cwd = work_dir;
  options.flags = clean_env ? SALTS_PROCESS_CLEAN_ENVIRONMENT : 0;

  process_t *child;
  int rc = process_spawn(&options, &child);
  if (rc)
    failf("{}: cannot start '{}' ({})", role, program, rc);
  process_result_t result;
  rc = wait_child(child, &result);
  process_destroy(child);
  if (command_termination_status())
    return command_termination_status();
  if (rc)
    failf("{}: waiting for '{}' failed ({})", role, program, rc);
  if (result.state == SALTS_PROCESS_SIGNALED)
    return 128 + result.term_signal;
  if (result.state != SALTS_PROCESS_EXITED)
    failf("{}: '{}' ended with state {} (error {})", role, program,
          process_state_name(result.state), result.error_code);
  return result.exit_code;
}

typedef enum {
  ENV_OP_SET,
  ENV_OP_UNSET,
  ENV_OP_PREPEND,
  ENV_OP_APPEND
} EnvOpKind;

typedef struct {
  EnvOpKind kind;
  const char *key;
  const char *value;
} EnvOp;

static void env_usage(void) {
  puts("Usage: " SLATE_NAME " env [OPTIONS] [--] PROGRAM [ARGS...]");
  puts("\nOptions:");
  puts("  --set NAME=VALUE       Set or override an environment variable");
  puts("  --unset NAME           Unset an environment variable");
  puts("  --prepend NAME=VALUE   Prepend VALUE to path-list variable NAME");
  puts("  --append NAME=VALUE    Append VALUE to path-list variable NAME");
  puts("  --chdir DIR            Run PROGRAM with working directory DIR");
  puts("  --clean                Start with an empty environment");
  puts("  --help                 Show help");
}

static void parse_key_value(const char *flag, const char *arg, const char **key,
                            const char **value) {
  const char *eq = strchr(arg, '=');
  if (!eq || eq == arg)
    failf("{} requires NAME=VALUE (got '{}')", flag, arg);
  *key = slice(arg, (size_t)(eq - arg));
  *value = eq + 1;
}

static const char *option_value(int count, char **args, int *index,
                                const char *flag) {
  const size_t len = strlen(flag);
  if (args[*index][len] == '=')
    return args[*index] + len + 1;
  if (*index + 1 >= count)
    failf("{} requires a value", flag);
  return args[++(*index)];
}

static bool match_option(const char *arg, const char *flag) {
  const size_t len = strlen(flag);
  return !strncmp(arg, flag, len) && (arg[len] == '\0' || arg[len] == '=');
}

int run_env_command(int count, char **args) {
  EnvOp *ops = NULL;
  size_t op_count = 0, op_capacity = 0;
  const char *chdir_path = NULL;
  bool clean = false;
  bool has_unset = false;
  int i = 0;
  for (; i < count; ++i) {
    const char *arg = args[i];
    if (same(arg, "--help") || same(arg, "-h")) {
      env_usage();
      return EXIT_SUCCESS;
    }
    if (same(arg, "--")) {
      ++i;
      break;
    }
    if (!starts(arg, "--"))
      break;
    if (same(arg, "--clean")) {
      clean = true;
    } else if (match_option(arg, "--chdir")) {
      chdir_path = option_value(count, args, &i, "--chdir");
    } else if (match_option(arg, "--set")) {
      const char *raw = option_value(count, args, &i, "--set");
      const char *k, *v;
      parse_key_value("--set", raw, &k, &v);
      ops = reserve(ops, op_count + 1, &op_capacity, sizeof(*ops));
      ops[op_count++] = (EnvOp){ENV_OP_SET, k, v};
    } else if (match_option(arg, "--unset")) {
      const char *k = option_value(count, args, &i, "--unset");
      if (!*k || strchr(k, '='))
        failf("--unset requires a variable name (got '{}')", k);
      has_unset = true;
      ops = reserve(ops, op_count + 1, &op_capacity, sizeof(*ops));
      ops[op_count++] = (EnvOp){ENV_OP_UNSET, k, NULL};
    } else if (match_option(arg, "--prepend")) {
      const char *raw = option_value(count, args, &i, "--prepend");
      const char *k, *v;
      parse_key_value("--prepend", raw, &k, &v);
      ops = reserve(ops, op_count + 1, &op_capacity, sizeof(*ops));
      ops[op_count++] = (EnvOp){ENV_OP_PREPEND, k, v};
    } else if (match_option(arg, "--append")) {
      const char *raw = option_value(count, args, &i, "--append");
      const char *k, *v;
      parse_key_value("--append", raw, &k, &v);
      ops = reserve(ops, op_count + 1, &op_capacity, sizeof(*ops));
      ops[op_count++] = (EnvOp){ENV_OP_APPEND, k, v};
    } else {
      failf("env: unknown option '{}'; see '" SLATE_NAME " env --help'", arg);
    }
  }
  if (i >= count)
    fail("env: missing command; see '" SLATE_NAME " env --help'");

  const bool materialize_full_env = clean || has_unset;
  Strings env_entries = {0};
  if (has_unset && !clean)
    list_environment(&env_entries);

  for (size_t k = 0; k < op_count; ++k) {
    const EnvOp *op = &ops[k];
    if (op->kind == ENV_OP_SET) {
      apply_env_entry(&env_entries, format_string("{}={}", op->key, op->value));
    } else if (op->kind == ENV_OP_UNSET) {
      remove_env_key(&env_entries, op->key);
    } else {
      const char *fallback =
          materialize_full_env ? NULL : environment_variable(op->key);
      apply_env_modify(&env_entries, op->key, op->value,
                       op->kind == ENV_OP_PREPEND, fallback);
    }
  }

  const char *work_dir = chdir_path ? path(cwd(), chdir_path) : cwd();
  if (!is_dir(work_dir))
    failf("env: working directory not found: '{}'", work_dir);

  const char *effective_path = lookup_env_value(
      &env_entries, "PATH",
      materialize_full_env ? NULL : environment_variable("PATH"));
  const char *program_arg = args[i];
  const char *program =
      find_program_in_path(work_dir, program_arg, effective_path);
  if (!program)
    failf("env: program not found: '{}'", program_arg);

  Strings child_args = {0};
  for (int j = i + 1; j < count; ++j)
    push(&child_args, args[j]);

  return spawn_passthrough("env", program, &child_args, &env_entries, work_dir,
                           materialize_full_env);
}

/* HostTool resolution shared by `slate exec`, `preTasks[].tool`, and `test.tool`. */
static const char *expand_tool_text(Project *p, const Module *owner,
                                    const char *text, const char *where) {
  return owner ? module_text(p, owner, text) : project_text(p, text, where);
}

static bool match_choice(const Json *expected, const char *actual,
                         const char *where) {
  if (json_type(expected) == JSON_STRING)
    return same(string(expected, where), actual);
  array(expected, where);
  for (size_t i = 0; i < json_array_size(expected); ++i)
    if (same(string(json_array_get(expected, i), where), actual))
      return true;
  return false;
}

static bool match_host_when(const Json *when, const char *where) {
  object(when, where);
  check_fields(when, where, " os arch ");
  const Json *os = member(when, "os");
  if (os && !match_choice(os, host_os(), where))
    return false;
  const Json *arch = member(when, "arch");
  if (arch && !match_choice(arch, host_arch(), where))
    return false;
  return true;
}

static void apply_tool_env_fields(Project *p, const Module *owner,
                                  const Json *record, const char *where,
                                  Strings *env_ops, Strings *merged_env) {
  const Json *env_map = member(record, "env");
  if (env_map) {
    const char *origin = format_string("{}.env", where);
    object(env_map, origin);
    for (size_t i = 0; i < json_object_size(env_map); ++i) {
      const char *key = json_object_key(env_map, i);
      if (!*key || strchr(key, '='))
        failf("{}: invalid environment variable name '{}'", origin, key);
      const char *val = expand_tool_text(
          p, owner, string(json_object_value(env_map, i), origin), origin);
      if (env_ops) {
        push(env_ops, "--set");
        push(env_ops, format_string("{}={}", key, val));
      }
      if (merged_env)
        apply_env_entry(merged_env, format_string("{}={}", key, val));
    }
  }
  const char *list_fields[2] = {"envPrepend", "envAppend"};
  for (int pass = 0; pass < 2; ++pass) {
    const bool prepend = pass == 0;
    const Json *map = member(record, list_fields[pass]);
    if (!map)
      continue;
    const char *origin = format_string("{}.{}", where, list_fields[pass]);
    object(map, origin);
    for (size_t i = 0; i < json_object_size(map); ++i) {
      const char *key = json_object_key(map, i);
      if (!*key || strchr(key, '='))
        failf("{}: invalid environment variable name '{}'", origin, key);
      Strings values = {0};
      read_strings(&values, json_object_value(map, i), origin);
      if (prepend) {
        for (size_t j = values.count; j-- > 0;) {
          const char *val = expand_tool_text(p, owner, values.items[j], origin);
          if (env_ops) {
            push(env_ops, "--prepend");
            push(env_ops, format_string("{}={}", key, val));
          }
          if (merged_env)
            apply_env_modify(merged_env, key, val, true,
                             environment_variable(key));
        }
      } else {
        for (size_t j = 0; j < values.count; ++j) {
          const char *val = expand_tool_text(p, owner, values.items[j], origin);
          if (env_ops) {
            push(env_ops, "--append");
            push(env_ops, format_string("{}={}", key, val));
          }
          if (merged_env)
            apply_env_modify(merged_env, key, val, false,
                             environment_variable(key));
        }
      }
    }
  }
}

static void resolve_tool_record(Project *p, const Module *owner,
                                const char *name, ResolvedTool *out,
                                bool collect_env_ops, Strings *stack) {
  if (contains(stack, name))
    failf("tool reference cycle at '{}'", name);
  const Json *tools = member(p->manifest, "tools");
  const Json *declared = member(tools, name);
  if (!declared)
    failf("unknown tool '{}'", name);
  const char *where = format_string("tools.{}", name);
  object(declared, where);
  check_fields(
      declared, where,
      " program tool steps args cwd description env envPrepend envAppend "
      "variants ");

  const char *program = optional_string(member(declared, "program"), where);
  const char *base_tool = optional_string(member(declared, "tool"), where);
  const Json *steps = member(declared, "steps");
  const char *tool_cwd = optional_string(member(declared, "cwd"), where);
  Strings local_args = {0};
  read_strings(&local_args, member(declared, "args"), where);

  const Json *variants = member(declared, "variants");
  Strings variant_records_where = {0};
  const Json **matched_variants = NULL;
  size_t matched_count = 0, matched_cap = 0;
  if (variants) {
    array(variants, where);
    for (size_t i = 0; i < json_array_size(variants); ++i) {
      const Json *variant = json_array_get(variants, i);
      const char *vwhere = format_string("{}.variants[{}]", where, i);
      object(variant, vwhere);
      check_fields(variant, vwhere,
                   " when program tool args cwd env envPrepend envAppend ");
      const Json *when = member(variant, "when");
      if (!when)
        failf("{}: variant requires 'when'", vwhere);
      if (!match_host_when(when, vwhere))
        continue;
      const char *vp = optional_string(member(variant, "program"), vwhere);
      const char *vt = optional_string(member(variant, "tool"), vwhere);
      if (vp && vt)
        failf("{}: 'program' and 'tool' are mutually exclusive", vwhere);
      if (vp) {
        program = vp;
        base_tool = NULL;
      } else if (vt) {
        base_tool = vt;
        program = NULL;
      }
      const char *vcwd = optional_string(member(variant, "cwd"), vwhere);
      if (vcwd)
        tool_cwd = vcwd;
      read_strings(&local_args, member(variant, "args"), vwhere);
      matched_variants = reserve(matched_variants, matched_count + 1,
                                 &matched_cap, sizeof(*matched_variants));
      matched_variants[matched_count++] = variant;
      push(&variant_records_where, vwhere);
    }
  }

  if (steps)
    failf("{}: multi-step tool can only be run with '" SLATE_NAME " exec'",
          where);
  if ((program != NULL) + (base_tool != NULL) != 1)
    failf("{}: requires exactly one of 'program', 'tool', or 'steps'", where);

  push(stack, name);
  if (base_tool) {
    resolve_tool_record(p, owner, base_tool, out, collect_env_ops, stack);
  } else {
    out->program = program;
    out->cwd = p->root;
  }
  --stack->count;

  if (tool_cwd)
    out->cwd = path(p->root, expand_tool_text(p, owner, tool_cwd, where));
  for (size_t i = 0; i < local_args.count; ++i)
    push(&out->args, expand_tool_text(p, owner, local_args.items[i], where));

  apply_tool_env_fields(p, owner, declared, where,
                        collect_env_ops ? &out->env_ops : NULL,
                        &out->merged_env);
  for (size_t i = 0; i < matched_count; ++i)
    apply_tool_env_fields(p, owner, matched_variants[i],
                          variant_records_where.items[i],
                          collect_env_ops ? &out->env_ops : NULL,
                          &out->merged_env);
}

void resolve_host_tool(Project *project, const Module *owner, const char *name,
                       ResolvedTool *out, bool collect_env_ops) {
  *out = (ResolvedTool){0};
  Strings stack = {0};
  resolve_tool_record(project, owner, name, out, collect_env_ops, &stack);
  const char *where = format_string("tools.{}", name);
  const char *program = expand_tool_text(project, owner, out->program, where);
  const char *search_path = lookup_env_value(
      &out->merged_env, "PATH", environment_variable("PATH"));
  out->program = find_program_in_path(project->root, program, search_path);
  if (!out->program)
    failf("{}: host program not found: '{}'", where, program);
}

static int exec_tool_recursive(Project *p, const char *name,
                               const Strings *parent_env,
                               const char *parent_cwd,
                               const Strings *extra_args, Strings *stack) {
  if (contains(stack, name))
    failf("tool reference cycle at '{}'", name);
  const Json *tools = member(p->manifest, "tools");
  const Json *declared = member(tools, name);
  if (!declared)
    failf("exec: unknown tool '{}'", name);
  const char *where = format_string("tools.{}", name);
  object(declared, where);
  check_fields(
      declared, where,
      " program tool steps args cwd description env envPrepend envAppend "
      "variants ");

  const Json *steps = member(declared, "steps");
  if (!steps) {
    ResolvedTool resolved;
    resolve_host_tool(p, NULL, name, &resolved, false);
    Strings effective_env = {0};
    if (parent_env)
      for (size_t i = 0; i < parent_env->count; ++i)
        apply_env_entry(&effective_env, parent_env->items[i]);
    for (size_t i = 0; i < resolved.merged_env.count; ++i)
      apply_env_entry(&effective_env, resolved.merged_env.items[i]);
    const char *work_dir =
        member(declared, "cwd") ? resolved.cwd
                                : (parent_cwd ? parent_cwd : resolved.cwd);
    if (!is_dir(work_dir))
      failf("{}: working directory not found: '{}'", where, work_dir);
    Strings final_args = resolved.args;
    if (extra_args && extra_args->count) {
      final_args = (Strings){0};
      for (size_t i = 0; i < resolved.args.count; ++i)
        push(&final_args, resolved.args.items[i]);
      for (size_t i = 0; i < extra_args->count; ++i)
        push(&final_args, extra_args->items[i]);
    }
    return spawn_passthrough(name, resolved.program, &final_args,
                             &effective_env, work_dir, false);
  }

  if (member(declared, "program") || member(declared, "tool"))
    failf("{}: 'steps' cannot be combined with 'program' or 'tool'", where);
  if (extra_args && extra_args->count)
    failf("{}: forwarded arguments after '--' are not supported on multi-step tools",
          where);
  array(steps, where);
  if (!json_array_size(steps))
    failf("{}: 'steps' must be nonempty", where);

  Strings group_env = {0};
  if (parent_env)
    for (size_t i = 0; i < parent_env->count; ++i)
      apply_env_entry(&group_env, parent_env->items[i]);
  apply_tool_env_fields(p, NULL, declared, where, NULL, &group_env);
  const char *declared_cwd = optional_string(member(declared, "cwd"), where);
  const char *group_cwd = declared_cwd
                              ? path(p->root, project_text(p, declared_cwd, where))
                              : (parent_cwd ? parent_cwd : p->root);

  push(stack, name);
  for (size_t i = 0; i < json_array_size(steps); ++i) {
    const Json *step = json_array_get(steps, i);
    const char *swhere = format_string("{}.steps[{}]", where, i);
    object(step, swhere);
    check_fields(step, swhere, " program tool args cwd env envPrepend envAppend ");
    const char *sp = optional_string(member(step, "program"), swhere);
    const char *st = optional_string(member(step, "tool"), swhere);
    if ((sp != NULL) + (st != NULL) != 1)
      failf("{}: step requires exactly one of 'program' or 'tool'", swhere);
    Strings step_env = {0};
    for (size_t j = 0; j < group_env.count; ++j)
      apply_env_entry(&step_env, group_env.items[j]);
    apply_tool_env_fields(p, NULL, step, swhere, NULL, &step_env);
    const char *scwd_raw = optional_string(member(step, "cwd"), swhere);
    const char *step_cwd =
        scwd_raw ? path(p->root, project_text(p, scwd_raw, swhere)) : group_cwd;
    Strings step_args = {0};
    read_strings(&step_args, member(step, "args"), swhere);
    for (size_t j = 0; j < step_args.count; ++j)
      step_args.items[j] = project_text(p, step_args.items[j], swhere);

    int rc;
    if (st) {
      rc = exec_tool_recursive(p, st, &step_env, step_cwd, &step_args, stack);
    } else {
      if (!is_dir(step_cwd))
        failf("{}: working directory not found: '{}'", swhere, step_cwd);
      const char *program_text = project_text(p, sp, swhere);
      const char *search_path =
          lookup_env_value(&step_env, "PATH", environment_variable("PATH"));
      const char *resolved_prog =
          find_program_in_path(p->root, program_text, search_path);
      if (!resolved_prog)
        failf("{}: host program not found: '{}'", swhere, program_text);
      rc = spawn_passthrough(swhere, resolved_prog, &step_args, &step_env,
                             step_cwd, false);
    }
    if (rc != 0) {
      --stack->count;
      return rc;
    }
  }
  --stack->count;
  return EXIT_SUCCESS;
}

static void exec_usage(void) {
  puts("Usage: " SLATE_NAME " exec [--root DIR] --list");
  puts("       " SLATE_NAME " exec [--root DIR] NAME [-- ARGS...]");
  puts("\nRun a host tool declared under 'tools' in slate.json without loading modules or compilers.");
}

int run_exec_command(int count, char **args) {
  const char *root = NULL;
  const char *tool_name = NULL;
  bool list = false;
  Strings extra = {0};
  int i = 0;
  for (; i < count; ++i) {
    const char *arg = args[i];
    if (same(arg, "--help") || same(arg, "-h")) {
      exec_usage();
      return EXIT_SUCCESS;
    }
    if (same(arg, "--")) {
      for (++i; i < count; ++i)
        push(&extra, args[i]);
      break;
    }
    if (same(arg, "--list")) {
      list = true;
    } else if (match_option(arg, "--root")) {
      root = option_value(count, args, &i, "--root");
    } else if (starts(arg, "--")) {
      failf("exec: unknown option '{}'; see '" SLATE_NAME " exec --help'", arg);
    } else if (!tool_name) {
      tool_name = arg;
    } else {
      failf("exec: unexpected argument '{}'; pass tool arguments after '--'",
            arg);
    }
  }
  if (list && (tool_name || extra.count))
    fail("exec: --list cannot be combined with a tool name or arguments");
  if (!list && !tool_name)
    fail("exec: expected a tool name or --list; see '" SLATE_NAME " exec --help'");

  Request req = {.command = "exec", .root = root};
  Project p = load_project_manifest(&req);
  const Json *tools = member(p.manifest, "tools");
  if (list) {
    if (!tools)
      return EXIT_SUCCESS;
    object(tools, "tools");
    Strings names = {0};
    for (size_t k = 0; k < json_object_size(tools); ++k)
      push(&names, json_object_key(tools, k));
    sort_strings(&names);
    for (size_t k = 0; k < names.count; ++k) {
      const Json *entry = member(tools, names.items[k]);
      const char *desc =
          entry && json_type(entry) == JSON_OBJECT
              ? optional_string(member(entry, "description"),
                                format_string("tools.{}", names.items[k]))
              : NULL;
      if (desc && *desc)
        print_line("{}  {}", names.items[k], desc);
      else
        puts(names.items[k]);
    }
    return EXIT_SUCCESS;
  }

  Strings stack = {0};
  return exec_tool_recursive(&p, tool_name, NULL, NULL, &extra, &stack);
}

static void which_usage(void) {
  puts("Usage: " SLATE_NAME " which PROGRAM...");
}

int run_which_command(int count, char **args) {
  if (count < 1 || same(args[0], "--help") || same(args[0], "-h")) {
    which_usage();
    return count < 1 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  const char *base = cwd();
  for (int i = 0; i < count; ++i) {
    if (starts(args[i], "--"))
      failf("which: unknown option '{}'", args[i]);
    const char *found = find_program(base, args[i]);
    if (!found)
      failf("which: program not found: '{}'", args[i]);
    puts(found);
  }
  return EXIT_SUCCESS;
}

static void host_usage(void) {
  puts("Usage: " SLATE_NAME " host [--rid | --os | --arch | --exe]");
}

int run_host_command(int count, char **args) {
  if (count == 0 || (count == 1 && same(args[0], "--rid"))) {
    print_line("{}-{}", host_os(), host_arch());
    return EXIT_SUCCESS;
  }
  if (count == 1 && (same(args[0], "--help") || same(args[0], "-h"))) {
    host_usage();
    return EXIT_SUCCESS;
  }
  if (count == 1 && same(args[0], "--os")) {
    puts(host_os());
    return EXIT_SUCCESS;
  }
  if (count == 1 && same(args[0], "--arch")) {
    puts(host_arch());
    return EXIT_SUCCESS;
  }
  if (count == 1 && same(args[0], "--exe")) {
    puts(same(host_os(), "windows") ? ".exe" : "");
    return EXIT_SUCCESS;
  }
  fail("host: expected at most one of --rid, --os, --arch, --exe");
}

/* Standard FIPS 180-4 SHA-256 for portable checksum verification. */
typedef struct {
  uint32_t state[8];
  uint64_t total_bits;
  uint8_t block[64];
  size_t block_len;
} Sha256;

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static uint32_t rotr32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

static void sha256_compress(Sha256 *ctx, const uint8_t block[64]) {
  uint32_t w[64];
  for (size_t i = 0; i < 16; ++i)
    w[i] = ((uint32_t)block[i * 4] << 24) |
           ((uint32_t)block[i * 4 + 1] << 16) |
           ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
  for (size_t i = 16; i < 64; ++i) {
    uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2],
           d = ctx->state[3], e = ctx->state[4], f = ctx->state[5],
           g = ctx->state[6], h = ctx->state[7];
  for (size_t i = 0; i < 64; ++i) {
    uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
    uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = s0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  ctx->state[0] += a;
  ctx->state[1] += b;
  ctx->state[2] += c;
  ctx->state[3] += d;
  ctx->state[4] += e;
  ctx->state[5] += f;
  ctx->state[6] += g;
  ctx->state[7] += h;
}

static void sha256_init(Sha256 *ctx) {
  ctx->state[0] = 0x6a09e667u;
  ctx->state[1] = 0xbb67ae85u;
  ctx->state[2] = 0x3c6ef372u;
  ctx->state[3] = 0xa54ff53au;
  ctx->state[4] = 0x510e527fu;
  ctx->state[5] = 0x9b05688cu;
  ctx->state[6] = 0x1f83d9abu;
  ctx->state[7] = 0x5be0cd19u;
  ctx->total_bits = 0;
  ctx->block_len = 0;
}

static void sha256_update(Sha256 *ctx, const uint8_t *data, size_t len) {
  ctx->total_bits += (uint64_t)len * 8u;
  while (len > 0) {
    size_t take_len = 64u - ctx->block_len;
    if (take_len > len)
      take_len = len;
    memcpy(ctx->block + ctx->block_len, data, take_len);
    ctx->block_len += take_len;
    data += take_len;
    len -= take_len;
    if (ctx->block_len == 64u) {
      sha256_compress(ctx, ctx->block);
      ctx->block_len = 0;
    }
  }
}

static void sha256_final_hex(Sha256 *ctx, char out[65]) {
  static const char hex[] = "0123456789abcdef";
  const uint64_t bits = ctx->total_bits;
  ctx->block[ctx->block_len++] = 0x80u;
  if (ctx->block_len > 56u) {
    memset(ctx->block + ctx->block_len, 0, 64u - ctx->block_len);
    sha256_compress(ctx, ctx->block);
    ctx->block_len = 0;
  }
  memset(ctx->block + ctx->block_len, 0, 56u - ctx->block_len);
  for (size_t i = 0; i < 8; ++i)
    ctx->block[56u + i] = (uint8_t)(bits >> (56u - i * 8u));
  sha256_compress(ctx, ctx->block);
  for (size_t i = 0; i < 8; ++i) {
    uint32_t word = ctx->state[i];
    for (size_t j = 0; j < 8; ++j)
      out[i * 8 + j] = hex[(word >> (28u - j * 4u)) & 0xfu];
  }
  out[64] = '\0';
}

static void sha256_file_hex(const char *file_path, char out[65]) {
  size_t len = 0;
  const char *data = read_file(file_path, &len);
  Sha256 ctx;
  sha256_init(&ctx);
  if (len)
    sha256_update(&ctx, (const uint8_t *)data, len);
  sha256_final_hex(&ctx, out);
}

static int verify_sha256sums(const char *sums_file, const char *base_dir,
                             const char *only_file) {
  size_t len = 0;
  const char *content = read_file(sums_file, &len);
  if (len >= 3 && (unsigned char)content[0] == 0xEF &&
      (unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF) {
    content += 3;
    len -= 3;
  }
  vstr rest = vstr_from_buf(content, len);
  size_t checked = 0, failures = 0;
  size_t line_no = 0;
  while (rest.len) {
    ++line_no;
    vstr line =
        vstr_trim(vstr_split_next(&rest, vstr_from_cstr("\n")), " \t\r");
    if (!line.len || line.data[0] == '#')
      continue;
    if (line.len < 66 || (line.data[64] != ' ' && line.data[64] != '\t'))
      failf("{}:{}: invalid SHA256SUMS entry", sums_file, line_no);
    char expected[65];
    for (size_t j = 0; j < 64; ++j) {
      unsigned char ch = (unsigned char)line.data[j];
      if (!isxdigit(ch))
        failf("{}:{}: invalid hex digest", sums_file, line_no);
      expected[j] = (char)tolower(ch);
    }
    expected[64] = '\0';
    size_t pos = 64;
    while (pos < line.len && (line.data[pos] == ' ' || line.data[pos] == '\t'))
      ++pos;
    if (pos < line.len && line.data[pos] == '*')
      ++pos;
    if (pos >= line.len)
      failf("{}:{}: missing filename in SHA256SUMS entry", sums_file, line_no);
    const char *entry_name = slice(line.data + pos, line.len - pos);
    if (only_file && !same(entry_name, only_file))
      continue;
    const char *target = path(base_dir, entry_name);
    if (!is_file(target)) {
      print_line("{}: MISSING", entry_name);
      ++failures;
      ++checked;
      continue;
    }
    char actual[65];
    sha256_file_hex(target, actual);
    ++checked;
    if (same(actual, expected)) {
      print_line("{}: OK", entry_name);
    } else {
      print_line("{}: FAILED (expected {}, got {})", entry_name, expected,
                 actual);
      ++failures;
    }
  }
  if (!checked) {
    if (only_file)
      failf("fs sha256 --check: '{}' not found in '{}'", only_file, sums_file);
    failf("fs sha256 --check: no checksum entries found in '{}'", sums_file);
  }
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}

static int parse_octal_mode(const char *text) {
  if (!*text)
    fail("fs chmod: empty mode");
  unsigned mode = 0;
  for (const char *s = text; *s; ++s) {
    if (*s < '0' || *s > '7')
      failf("fs chmod: invalid octal mode '{}'", text);
    mode = (mode << 3) | (unsigned)(*s - '0');
    if (mode > 07777u)
      failf("fs chmod: mode out of range '{}'", text);
  }
  return (int)mode;
}

static void fs_usage(void) {
  puts("Usage: " SLATE_NAME " fs <op> [OPTIONS] [ARGS...]");
  puts("\nOperations:");
  puts("  mkdir DIR...                              Create directories recursively");
  puts("  copy SRC DST                              Copy file (into DST if DST is a directory)");
  puts("  copy-if-different SRC DST                 Copy file only if missing or content changed");
  puts("  copy-dir SRC DST                          Copy directory tree recursively");
  puts("  rm [-r] [-f] PATH...                      Remove files (or directories with -r)");
  puts("  mv SRC DST                                Rename or move file/directory");
  puts("  touch FILE...                             Create empty file or update modification time");
  puts("  chmod OCTAL FILE...                       Set file permissions (e.g. 0755)");
  puts("  symlink TARGET LINK                       Create a symbolic link");
  puts("  cat FILE...                               Write file contents to stdout");
  puts("  write FILE TEXT                           Write UTF-8 text atomically to FILE");
  puts("  compare FILE1 FILE2                       Exit 0 if byte-identical, 1 if different");
  puts("  sha256 FILE...                            Print lowercase SHA-256 digest(s)");
  puts("  sha256 --check [--dir D] [--file F] SUMS  Verify SHA256SUMS entries");
  puts("  zstd [-l LEVEL] SRC DST                   Compress file with zstd");
  puts("  unzstd SRC DST                            Decompress zstd file");
  puts("  pack [--format F] [-C DIR] ARCHIVE PATH.. Create .tar/.tar.zst/.tar.gz/.zip archive");
  puts("  unpack [--strip N] ARCHIVE DEST           Extract .tar/.tar.zst/.tar.gz/.zip archive");
}

static const char *resolve_destination(const char *src, const char *dst) {
  return is_dir(dst) ? path(dst, filename(src)) : dst;
}

int run_fs_command(int count, char **args) {
  if (count < 1 || same(args[0], "--help") || same(args[0], "-h") ||
      same(args[0], "help")) {
    fs_usage();
    return count < 1 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  const char *op = args[0];
  const char *base = cwd();
  if (same(op, "mkdir")) {
    if (count < 2)
      fail("fs mkdir: expected at least one directory");
    for (int i = 1; i < count; ++i)
      mkdirs(path(base, args[i]));
    return EXIT_SUCCESS;
  }
  if (same(op, "copy") || same(op, "copy-if-different")) {
    if (count != 3)
      failf("fs {}: expected SRC DST", op);
    const char *src = path(base, args[1]);
    const char *dst = resolve_destination(src, path(base, args[2]));
    if (same(op, "copy")) {
      if (!is_file(src))
        failf("fs copy: source is not a file: '{}'", src);
      copy_install_file(src, dst);
    } else {
      copy_if_different(src, dst);
    }
    return EXIT_SUCCESS;
  }
  if (same(op, "copy-dir")) {
    if (count != 3)
      fail("fs copy-dir: expected SRC DST");
    copy_dir(path(base, args[1]), path(base, args[2]));
    return EXIT_SUCCESS;
  }
  if (same(op, "rm")) {
    bool recursive = false, force = false;
    int i = 1;
    for (; i < count; ++i) {
      if (same(args[i], "--")) {
        ++i;
        break;
      }
      if (same(args[i], "-r") || same(args[i], "-R") ||
          same(args[i], "--recursive")) {
        recursive = true;
      } else if (same(args[i], "-f") || same(args[i], "--force")) {
        force = true;
      } else if (same(args[i], "-rf") || same(args[i], "-fr")) {
        recursive = true;
        force = true;
      } else if (starts(args[i], "-")) {
        failf("fs rm: unknown option '{}'", args[i]);
      } else {
        break;
      }
    }
    if (i >= count)
      fail("fs rm: expected at least one path");
    for (; i < count; ++i) {
      const char *target = path(base, args[i]);
      if (!path_exists(target)) {
        if (!force)
          failf("fs rm: path does not exist: '{}'", target);
        continue;
      }
      if (is_dir(target) && !is_link(target) && !recursive)
        failf("fs rm: '{}' is a directory (pass -r to remove recursively)",
              target);
      remove_tree(target);
    }
    return EXIT_SUCCESS;
  }
  if (same(op, "mv")) {
    if (count != 3)
      fail("fs mv: expected SRC DST");
    const char *src = path(base, args[1]);
    const char *dst = resolve_destination(src, path(base, args[2]));
    rename_path(src, dst);
    return EXIT_SUCCESS;
  }
  if (same(op, "touch")) {
    if (count < 2)
      fail("fs touch: expected at least one file");
    for (int i = 1; i < count; ++i)
      touch_file(path(base, args[i]));
    return EXIT_SUCCESS;
  }
  if (same(op, "chmod")) {
    if (count < 3)
      fail("fs chmod: expected OCTAL FILE...");
    const int mode = parse_octal_mode(args[1]);
    for (int i = 2; i < count; ++i)
      chmod_file(path(base, args[i]), mode);
    return EXIT_SUCCESS;
  }
  if (same(op, "symlink")) {
    if (count != 3)
      fail("fs symlink: expected TARGET LINK");
    create_symlink(args[1], path(base, args[2]));
    return EXIT_SUCCESS;
  }
  if (same(op, "cat")) {
    if (count < 2)
      fail("fs cat: expected at least one file");
#ifdef _WIN32
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
    for (int i = 1; i < count; ++i) {
      size_t len = 0;
      const char *data = read_file(path(base, args[i]), &len);
      if (len && fwrite(data, 1, len, stdout) != len)
        fail("fs cat: failed writing to stdout");
    }
    if (fflush(stdout) != 0)
      fail("fs cat: failed flushing stdout");
    return EXIT_SUCCESS;
  }
  if (same(op, "write")) {
    if (count != 3)
      fail("fs write: expected FILE TEXT");
    const char *dst = path(base, args[1]);
    write_file(dst, args[2], strlen(args[2]));
    return EXIT_SUCCESS;
  }
  if (same(op, "compare")) {
    if (count != 3)
      fail("fs compare: expected FILE1 FILE2");
    size_t len1 = 0, len2 = 0;
    const char *d1 = read_file(path(base, args[1]), &len1);
    const char *d2 = read_file(path(base, args[2]), &len2);
    if (len1 != len2 || (len1 && memcmp(d1, d2, len1) != 0))
      return EXIT_FAILURE;
    return EXIT_SUCCESS;
  }
  if (same(op, "sha256")) {
    bool check = false;
    const char *check_dir = NULL;
    const char *only_file = NULL;
    int i = 1;
    for (; i < count; ++i) {
      if (same(args[i], "--")) {
        ++i;
        break;
      }
      if (same(args[i], "--check") || same(args[i], "-c")) {
        check = true;
      } else if (match_option(args[i], "--dir")) {
        check_dir = option_value(count, args, &i, "--dir");
      } else if (match_option(args[i], "--file")) {
        only_file = option_value(count, args, &i, "--file");
      } else if (starts(args[i], "-")) {
        failf("fs sha256: unknown option '{}'", args[i]);
      } else {
        break;
      }
    }
    if (check) {
      if (count - i != 1)
        fail("fs sha256 --check: expected one SHA256SUMS file");
      const char *sums = path(base, args[i]);
      const char *dir = check_dir ? path(base, check_dir) : parent(sums);
      return verify_sha256sums(sums, dir, only_file);
    }
    if (check_dir || only_file)
      fail("fs sha256: --dir and --file require --check");
    if (i >= count)
      fail("fs sha256: expected at least one file");
    for (; i < count; ++i) {
      char hex[65];
      sha256_file_hex(path(base, args[i]), hex);
      print_line("{}  {}", hex, args[i]);
    }
    return EXIT_SUCCESS;
  }
  if (same(op, "zstd"))
    return run_fs_zstd_command(count, args, false);
  if (same(op, "unzstd"))
    return run_fs_zstd_command(count, args, true);
  if (same(op, "pack"))
    return run_fs_pack_command(count, args);
  if (same(op, "unpack"))
    return run_fs_unpack_command(count, args);
  failf("fs: unknown operation '{}'; see '" SLATE_NAME " fs --help'", op);
}
