#ifndef SLATE_MODULE_H
#define SLATE_MODULE_H

#include "build.h"

void load_modules(Graph *graph);
void merge_package_usage(Usage *target, const Usage *source);
void resolve_vcpkg(Project *project, Module *module, const Json *package);
void resolve_vcpkg_dev(Project *project, Module *module);
const char *resolve_remote_package(Project *project, Module *module,
                                   const Json *package, const char **root);
const char *module_text(Project *project, const Module *module,
                        const char *text);
const char *module_path(Project *project, const Module *module,
                        const char *name);
void read_module_paths(Project *project, const Module *module, Strings *paths,
                       const Json *value);
void read_usage(Project *project, const Module *module, Usage *usage,
                Strings *deps, const Json *value, const char *origin);

#endif
