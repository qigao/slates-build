# Slate grammar

This reference describes the public CLI and the configuration accepted by the
generator. The [guide](guide.md) shows how to generate, build, and run tests.

The notation uses EBNF for tokens. `record { … }` describes an unordered JSON
object. A field marked `?` may be omitted. `list(T)` is a JSON array and
`map(K, V)` is a JSON object whose keys and values have the given types.
The `+` operator combines the fields of two records.
Both accept empty collections unless constrained below. `String`, `Boolean`,
`Number`, `Value`, and `null` have their JSON meanings. A terminal inside a
record is a JSON string value. Other quoted terminals denote literal tokens.

## CLI

```ebnf
Command     = "slate", (Help | "--version" | Generate | Build | Run | Test | Install | Clean | Tool | Doctor | Graph | Exec | Env | Fs | Which | Host) ;
Help        = "--help" | "help" ;
Generate    = "gen", { Common | Arg("--explain", TargetName) } ;
Build       = "build", { Common | Arg("--explain", TargetName) } ;
Run         = "run", { Common }, [ "--", { ShellArgument } ] ;
Test        = "test", { Common | "--list" | Arg("--filter", String) | Arg("--label", String) | Arg("--accept-exit", Number) }, [ "--", { String } ] ;
Install     = "install", { Common | Arg("--prefix", Path) | Arg("--components", Components) } ;
Clean       = "clean", { ToolSelector | "--all" } ;
Components  = Component, { ",", Component } ;
Component   = "runtime" | "dev" | "symbols" ;
Tool        = "tool", NinjaTool, { ToolSelector }, [ "--", { ShellArgument } ] ;
ToolSelector = Arg("--root", Path) | Arg("--preset", Identifier)
             | Arg("--platform", Identifier) | Arg("--compiler", Driver)
             | Arg("--build-dir", Path) | "--help" ;
Doctor      = "doctor", { Common } ;
Graph       = "graph", { Common | Arg("--format", "dot" | "json") } ;
Exec        = "exec", [ Arg("--root", Path) ], ("--list" | Identifier, [ "--", { ShellArgument } ]) ;
Env         = "env", { EnvOption }, [ "--" ], ShellArgument, { ShellArgument } ;
EnvOption   = Arg("--set", String) | Arg("--unset", String)
            | Arg("--prepend", String) | Arg("--append", String)
            | Arg("--chdir", Path) | "--clean" | "--help" ;
Fs          = "fs", FsOp, { ShellArgument } ;
FsOp        = "mkdir" | "copy" | "copy-if-different" | "copy-dir" | "rm"
            | "mv" | "touch" | "chmod" | "symlink" | "cat" | "write"
            | "compare" | "sha256" | "pack" | "unpack" ;
Which       = "which", ShellArgument, { ShellArgument } ;
Host        = "host", [ "--rid" | "--os" | "--arch" | "--exe" ] ;

Common      = Arg("--root", Path)
            | Arg("--preset", Identifier)
            | Arg("--platform", Identifier)
            | Arg("--compiler", Driver)
            | Arg("--build-dir", Path)
            | Arg("--target", TargetName)
            | "--targets", TargetName, { TargetName }
            | "--targets=" TargetName
            | "--tests"
            | "--help" ;

Arg(flag, value) = flag, value | flag "=" value ;
Driver      = "msvc" | "llvm-mingw" | "clang" | "gcc" ;
```

Each space-separated item is a shell argument. Quote paths that contain spaces.
The separated form of `--targets` consumes every argument up to the next
token starting with `--`. Those arguments are interpreted as labels. The
`--targets=LABEL` form consumes one label, including any commas literally.
For scripts, repeated `--target NAME` gives each option a fixed arity.
Repeated target selections are deduplicated. Repeated scalar options use the
last value. `--explain` selects the explained target when the target list is
empty. `graph` emits DOT by default.

Without `--root`, the generator searches upward from the working directory
for the nearest `slate.json`. Each invocation uses one project root, even
when a repository contains several `slate.json` files. Relative `--root`
paths resolve against the working directory. Ninja's regeneration rules
use internal commands and options.

`build` uses the same target selection as `gen` and runs the generated
default Ninja target. It returns Ninja's exit status.

`run` requires exactly one target name. It builds the host-runnable
executable and runs it with the build directory as its working directory.
Arguments after `--` are passed directly to the executable. `run` returns
the build's exit status on build failure and the executable's exit status
otherwise.

`graph --format json` writes the resolved `preset`, `platform`, `compiler`,
`buildDirectory`, graph `inputs`, and `targets`. Each target has `name`,
`folder`, `manifest`, `kind`, `runnable`, `test`, `testName`, and lists `sources`, `headers`,
`taskInputs`, `taskOutputs`, `publicDeps`, `privateDeps`, `runtimeDeps`. `sources`
contains the resolved absolute source paths for the target. `headers` contains absolute paths from
`install.headers`, headers next to selected sources, headers in the target's
own module-local include directories, and header outputs declared by the
target's `preTasks`. `taskInputs` and `taskOutputs` list the resolved file paths
for tasks owned by the target. A target filter limits the result to the selected
graph.
Without a filter, the JSON includes every admitted target.
`testName` is the declared test name or `null`. `runnable` identifies
host-runnable executable targets; `test` identifies host-runnable declared
tests, including external runners that have no executable artifact of their
own. Editors use `folder` for the module hierarchy and keep the containing
project's command root separate. See the [editor guide](editors.md).

`test` enables test targets and applies the same project and target selectors
as `build`. `--filter` matches a case-sensitive substring of the test name.
`--label` matches an exact label. With `--list`, Slate prints the matching
names and skips generation and building. Otherwise, Ninja builds the
matching test targets and their prerequisites, then Slate runs each test.
The command fails if no tests match, if Ninja fails, or if any test fails.

`install` selects the same roots as `build`. Ninja builds the inputs for the
requested components before installation begins. The default prefix is
`<build-dir>/stage`. An explicit relative prefix resolves from the project
root. The default component list is `runtime,dev,symbols`.

`NinjaTool` is the installed Ninja's subtool name. Use
`slate tool --help` for wrapper usage and `slate tool list` for
available names. `ShellArgument` is a complete argument passed through
unchanged after `--`. The command invokes `ninja -t` in the existing build
directory and returns its exit status. An explicit `--build-dir` bypasses
toolchain resolution. Relative build directories use the project root
when available and otherwise the working directory. `list` can run without
generated files.

### Runner commands

These Ninja forms can be used after generating a build.

```ebnf
NinjaBuild  = "ninja", "-C", BuildPath, { NinjaTarget } ;
ListTargets = "ninja", "-C", BuildPath, "-t", "targets", "all" ;
NinjaTarget = "all" | "install" | "module/", TargetName ;
```

`BuildPath` is the directory reported by `gen` or `build`. The default
Ninja target is `all`, which builds the selected roots. The
`install` target uses the default prefix and all components.

## JSONC and names

Project manifests are UTF-8 JSON with optional BOM, `//` and `/* … */`
comments, and a trailing comma after the final member or element. String
literals use JSON escaping. Object keys must be unique and contain no NUL
characters. Declared string fields must also contain no NUL characters.

```ebnf
Identifier  = IdChar, { IdChar } ;
IdChar      = Letter | Digit | "_" | "-" | "." ;
Letter      = "A" … "Z" | "a" … "z" ;
Digit       = "0" … "9" ;
EnvKey      = (Letter | "_"), { Letter | Digit | "_" } ;
TargetName  = Identifier ;
Visibility  = TargetName | "*" ;
Path        = String ;
Number      = JSON number ;
```

Identifiers exclude `.` and `..`. Target names are unique across all
declared module manifests, including targets disabled for the current
configuration. For example, `--target fast` selects a named target `fast`
declared in `apps/check/module.json`. DOT groups it under `apps/check`.

## Preset fragments

```ebnf
PresetFragment = record {
  "$schema"?: String;
  "include"?: list(Path);
  "defaultPreset"?: Identifier;
  "version"?: Identifier;
  "modules"?: list(Path);
  "moduleFiles"?: list(Path);
  "libraries"?: list(Path);
  "platforms"?: map(Identifier, Platform);
  "toolchains"?: map(Identifier, Toolchain);
  "tools"?: map(Identifier, HostTool);
  "presets"?: map(Identifier, Preset);
  "styles"?: map(Identifier, Style);
  "env"?: list(EnvKey);
};

Platform = record {
  "os": String;
  "arch": String;
  "toolchains": list(Candidate);
};

Candidate = record {
  "id": Identifier;
  "vcpkgTriplet"?: String;
  "vcpkgRoot"?: Path;
};

HostTool = record {
  "program"?: Path;
  "tool"?: Identifier;
  "steps"?: list(ToolStep);
  "args"?: list(String);
  "cwd"?: Path;
  "description"?: String;
  "env"?: map(EnvKey, String);
  "envPrepend"?: map(EnvKey, list(String));
  "envAppend"?: map(EnvKey, list(String));
  "variants"?: list(HostToolVariant);
};

HostToolVariant = record {
  "when": HostWhen;
  "program"?: Path;
  "tool"?: Identifier;
  "args"?: list(String);
  "cwd"?: Path;
  "env"?: map(EnvKey, String);
  "envPrepend"?: map(EnvKey, list(String));
  "envAppend"?: map(EnvKey, list(String));
};

HostWhen = record { "os"?: Choice; "arch"?: Choice; };

ToolStep = record {
  "program"?: Path;
  "tool"?: Identifier;
  "args"?: list(String);
  "cwd"?: Path;
  "env"?: map(EnvKey, String);
  "envPrepend"?: map(EnvKey, list(String));
  "envAppend"?: map(EnvKey, list(String));
};

Toolchain = record {
  "driver": Driver;
  "cc": Path; "cxx": Path; "ar": Path; "ld": Path;
  "launcher"?: Path;
  "hostOs"?: String; "hostArch"?: String;
  "triple"?: String; "sysroot"?: Path;
  "versionContains"?: String;
  "runtimeBins"?: list(Path);
};

Preset = record {
  "inherits"?: Identifier;
  "config"?: Identifier;
  "targetPlatform"?: Identifier;
  "toolchain"?: Identifier; "hostToolchain"?: Identifier;
  "vsDevCmd"?: Value;
  "buildDir"?: Path; "templateDir"?: Path;
  "cStd"?: String; "cxxStd"?: String;
  "linkPoolDepth"?: Number;
  "compilePoolDepth"?: Number;
  "sourceRevision"?: String;
  "testEnvironment"?: list(String);
  "options"?: Options;
  "defines"?: Defines;
  "styles"?: list(Identifier);
  "flags"?: list(String);
  "packages"?: Packages;
  "tests"?: Boolean;
};

Style = record {
  "extends"?: list(Identifier);
  "options"?: Options;
  "defines"?: Defines;
  "flags"?: list(String);
};

Packages = record { "vcpkg"?: Vcpkg; };
Vcpkg = record { "triplet"?: String; "root"?: Value; "config"?: Value; };
Options = map(String, Value) ;
Defines = map(String, String | null) ;
```

- Preset includes resolve from the including document, stay within the
  repository, and are loaded once. Include cycles, duplicate named
  declarations, and duplicate `defaultPreset`, `modules`, or `moduleFiles`
  fail.
- `env` lists allowed variable names. Declarations from included fragments
  are combined and duplicate names fail.
- `modules` lists directories and loads `module.json` from each one. Use
  `"."` for a manifest at the project root. `moduleFiles` lists explicit
  manifest paths and may be used alongside `modules`. Both lists resolve
  paths from the project root and require existing files inside it. The same
  manifest path is loaded once, including when listed in both fields.
- `libraries` accepts paths to installed SDK `pkg.json` files and reusable
  module manifests. An SDK registers its `name` as a target and supplies its
  public usage and runtime files through the same checks as the `salts`
  provider. Paths support `${env:NAME}` and `${envPath:NAME}`. Relative paths
  resolve from the declaring preset fragment and may point outside the project
  root. Lists from included fragments are combined. Slate loads each resolved
  manifest path once and rejects distinct manifests that declare the same
  target name.
- The selected preset must resolve to a `config` after inheritance. Preset
  inheritance applies base settings first. Styles apply their base styles first.
  The module layers project options, preset styles, module styles, module
  settings, and matching variants in that order.
- A platform lists candidates in preference order. A pinned toolchain must
  occur in that list. Native auto-selection needs a unique OS and architecture
  match. A cross build also needs a native platform for host tools.
- LLVM-MinGW and Clang pass `triple` to the compiler and link driver.
  Executable paths are either qualified paths or program names resolved on
  `PATH`. Use a compiler driver for GNU-style linking and `link.exe` for MSVC.
- `linkPoolDepth` uses an integer from 1 to 1024, with a default of 4.
- The package configuration consumes `packages.vcpkg.triplet` as an ABI
  override. The selected candidate's `vcpkgRoot` supplies the SDK root and
  the effective `Preset.config` selects the configuration-specific tree.
  The parser accepts and ignores `packages.vcpkg.root` and
  `packages.vcpkg.config` for compatibility. Their type is `Value` because
  their values are unused and unchecked.

### Candidate selection

The explicit `--platform` takes precedence over `targetPlatform`. Otherwise
one platform must match the host OS and architecture. That platform also
supplies host tools in a cross build. An explicit native target platform can
serve as both host and target platform.

For the target platform, `toolchain` filters by candidate ID and
`--compiler` filters by driver. Both filters must match when supplied.
`hostToolchain` pins the host candidate when needed.
Candidates are tried in list order. The generator checks host restrictions,
resolves the four required executables and any launcher, and validates a
configured `sysroot` directory. The compiler probe checks the effective
target OS and architecture for GNU-style drivers and the reported target
architecture for MSVC. Use Slate architecture names in manifests, such as
`x64`, `x86`, `arm64`, `arm`, `riscv64`, `loongarch64`, `ppc64`, `ppc64le`,
and `s390x`. The probe translates common compiler names such as `x86_64`,
`aarch64`, `armv7`, and `powerpc64le` to their Slate equivalents. Configure
the CPU revision and ABI in the compiler triple or flags. `versionContains`
is a case-sensitive substring on the first reported compiler version line.
The probe runs for public
commands. Ninja's light regeneration check reuses the locked IDs and checks
tool identity.

On Windows, a preset may set `vsDevCmd` to a Visual Studio developer batch
file, for example `"${envPath:VSDEVCMD_BAT}"`. This selects an MSVC candidate
and initializes the environment for the selected target architecture before
tool discovery. An existing matching Visual Studio developer environment can
also supply the compiler and SDK settings.

Set `triple` for Clang or LLVM-MinGW when the selected compiler's default
target differs from the desired one. GCC needs an executable already
configured for the target. Set `sysroot` when the GNU-style compiler needs
target headers and libraries from a separate SDK tree. See the
[cross-build example](guide.md#add-a-cross-target).

## Module manifests

```ebnf
ModuleManifest = (ModuleRecord | record { "$schema"?: String; }) + ManifestFields ;
ManifestFields = Groups + record { "include"?: list(Path); "modules"?: list(Path); } ;
Groups = record {
  "targets"?: map(Identifier, NamedTarget);
  "forEach"?: list(FileGroup);
};
NamedTarget = (ModuleRecord without the "name" field)
              + record { "targets"?: Value; "forEach"?: Value; } ;

ModuleRecord = record {
  "$schema"?: String;
  "kind": Kind;
  "name"?: Identifier;
  "visibility"?: list(Visibility);
  "toolchainRole"?: "target" | "host";
  "extends"?: list(Identifier);
  "sources"?: Sources;
  "public"?: Usage; "private"?: Usage;
  "options"?: Options;
  "ninjaRules"?: NinjaRules;
  "variants"?: list(Variant);
  "runtimeDeps"?: list(TargetName);
  "runtimeBins"?: list(Path);
  "install"?: InstallMappings;
  "package"?: Package;
  "preTasks"?: list(Task);
  "test"?: Test;
  "testOnly"?: Boolean;
  "when"?: When;
  "outputPrefix"?: String;
};

Kind = "executable" | "static" | "shared" | "cmeta_plugin"
     | "header_only" | "prebuilt" | "external"
     | "static_lib" | "shared_lib" | "prebuilt_lib" ;

Sources = record {
  "files"?: list(Path); "exclude"?: list(Path); "objc"?: list(Path);
};

Usage = record {
  "includeDirs"?: list(Path); "requiredIncludeDirs"?: list(Path);
  "libDirs"?: list(Path); "defines"?: Defines;
  "libs"?: list(String); "flags"?: list(String); "linkFlags"?: list(String);
  "deps"?: list(TargetName);
};

NinjaRules = record {
  "compile"?: Identifier; "archive"?: Identifier;
  "link"?: Identifier; "task"?: Identifier;
};

Variant = record {
  "when": When;
  "sources"?: Sources;
  "public"?: Usage; "private"?: Usage;
  "options"?: Options;
  "ninjaRules"?: NinjaRules;
  "runtimeDeps"?: list(TargetName); "runtimeBins"?: list(Path);
  "install"?: InstallMappings;
  "package"?: Package;
  "preTasks"?: list(Task);
};

When = record {
  "os"?: Choice; "arch"?: Choice; "driver"?: Choice; "config"?: Choice;
  "native"?: Boolean;
};
Choice = String | list(String) ;

FileGroup = record {
  "files": list(FilePattern);
  "exclude"?: list(FilePattern);
  "namePrefix"?: String;
  "target": FileTarget;
};
FileTarget = ModuleRecord without the "name" field ;
FilePattern = String ;
```

At the top level of a module manifest, `modules` lists directories and
loads `module.json` from each directory. `include` lists explicit manifest
paths. Both resolve from the current manifest's directory and can appear
together. A manifest can consist of either field alone. Every resolved file
must exist. Manifests reached through the project's `modules` or `moduleFiles`
must also stay within the project root. Paths reached through `libraries`
can cross it. Slate loads each resolved file once and rejects include cycles.
Included files keep their own relative paths. Graphs group targets outside
the project root under `external`. Ninja tracks every loaded manifest for
regeneration.

The top-level manifest can combine a direct module with `targets` and
`forEach`. The direct module uses its `name` or the manifest directory's
basename by default. Each `targets` entry uses its map key as its name.
The parser accepts and ignores nested `targets` and `forEach` in named
entries. A `forEach.target` declares one target with a derived name.
`files` requires at least one
literal filename or local case-sensitive `*` pattern. Each literal in
`files` must exist. Hidden files and nested paths are outside the match set.

`forEach` removes the filename's final extension and prepends the group's
`namePrefix` if present. For `foo.c` and `namePrefix: "t_"`, the target
name is `t_foo`. Without a prefix, its name is `foo`.

The canonical kinds are `executable`, `static`, `shared`, `cmeta_plugin`,
`header_only`, `prebuilt`, and `external`. The compatibility aliases `static_lib`,
`shared_lib`, and `prebuilt_lib` are equivalent to `static`, `shared`,
and `prebuilt` respectively.

Absent `visibility` or an entry of `*` grants access to all consumers.
An empty list grants access to no other targets. Use target names to grant
access to particular consumers. Direct use of a dependency requires
visibility.
Normal link and runtime dependencies stay within the same toolchain role.

`when` matches every listed field. An array is an OR within that field.
`native` matches any host-role module or a target-role module in a native
build. Variants apply in list order. A source-producing kind needs a nonempty
selected source list. `header_only` and `prebuilt` have no compiled sources.

### Installation mappings

```ebnf
InstallMappings = record {
  "headers"?: list(InstallMapping); "assets"?: list(InstallMapping);
  "version"?: Identifier; "packageDeps"?: Boolean;
};
InstallMapping = record { "from": Path; "to": String; };
```

Mappings from matching variants append to the module's mappings.
`headers` belong to `dev` and `assets` belong to `runtime`.
`from` uses the normal module path expansion. A literal file keeps its
basename. A directory contributes its contents with relative paths
preserved. A case-sensitive `*` in the final path segment selects regular
files in that directory. A missing source or empty pattern match fails
installation. `to` uses slash-separated directories relative to the prefix.
`.` denotes the prefix and `..` is invalid. Conflicting files mapped to
the same destination fail before copying begins.

An `install` record on a linkable library includes relocatable SDK metadata
with the `dev` component. An empty record enables export. A matching variant
can supply the record or override `version`. The `dev` component installs
`share/slate/<name>/pkg.json` and `lib/pkgconfig/<name>.pc`. The version
defaults to the project's `version`, or `0.0.0` when neither version is
declared. Executables and `cmeta_plugin` targets use installation mappings
for their files.
Exported include directories and explicit library paths must resolve to
installed files. Slate generates and checks SDK metadata when building the
`dev` component. Static exports include their link dependencies. Install
`runtime,dev` together when consuming a shared library and its runtime files.
When `packageDeps` is `true`, the metadata references imported SDKs by
their published name and exact version. `public.deps` carries public usage,
`private.deps` retains private static link dependencies, and `runtimeDeps`
retains runtime-only dependencies. Every referenced name has an entry in
`dependencyVersions`. Import these packages under their published names.
An exported shared library records `linkage: "shared"`, which preserves
the shared link boundary when it is imported. Its public dependencies
still supply compile requirements and runtime files.
The consumer's toolchain provides the configured compiler runtime files.
`outputPrefix` applies to `shared` and `cmeta_plugin` and may be empty.
Source extensions are `.c`, `.cc`, `.cpp`, `.cxx`, `.C`, and `.cu`. GNU-style
drivers also accept Objective-C `.m` and selected `.c` files listed under
`sources.objc`.

### Compile and link propagation

- Both `public.deps` and `private.deps` contribute the dependencies' public
  include directories, definitions, and compile flags to the current module.
  Only `public.deps` re-export that compile usage transitively. A module's
  own public compile usage is exported with it.
- Link traversal follows both kinds of dependency edges through `static`,
  `header_only`, and `prebuilt`. Thus a static library's private dependencies
  can reach the final link while their headers, macros, and flags remain
  private to the static library's compile.
- At a `shared` dependency the traversal consumes that library's artifact
  or Windows import library and stops following its internal link edges.
  Each visited dependency contributes its own public library directories,
  libraries and link flags. Static and prebuilt dependencies also contribute
  their private library directories, libraries and link flags.
  An executable or `cmeta_plugin` is rejected as a link dependency. Use
  `runtimeDeps` to make a dynamically loaded plugin available.

### Runtime staging

`runtimeDeps` selects modules and feeds runtime staging. It contributes
no compile usage or linker inputs. Executables, shared libraries, and
`cmeta_plugin` aliases collect shared artifacts and `runtimeBins`
transitively through public, private, and runtime dependency edges.
Module `runtimeBins` resolve at the module directory. Toolchain
`runtimeBins` resolve at the project root and are added to executable and
shared targets, including plugins.

On Windows, staging uses the consuming artifact's directory. This places
the DLLs used by a plugin alongside it and makes a plugin staged for an
executable available beside that executable. On other targets,
build-produced artifacts stay in their own directories and external
runtime files are copied to `<buildDir>/lib`. Build `all` or a
`module/…` alias to include the staging edges.

### Prebuilt libraries

Expose headers through `public.includeDirs` and put library files directly
in `public.libs`. For a vcpkg package, use paths such as
`"$vcpkg/include"` and `"$vcpkgConfig/lib/fmt.lib"`. Use driver or
configuration variants for the actual filenames in each installed triplet.
The generator validates a library path and tracks it as a link input.
Bare library names use the toolchain's search paths and are spelled
`name.lib` for MSVC or `-lname` for GNU-style drivers.
GNU-style entries beginning with `-` are passed through.
`libDirs` supplies ordered search directories. The bundled linker templates
emit `-L` or `/LIBPATH:`, and existing matching files become Ninja inputs.
`flags` supplies compiler arguments. `linkFlags` supplies linker arguments.

### Package providers

```ebnf
Package = VcpkgPackage | LocalPackage | RemotePackage ;
VcpkgPackage = record {
  "provider": "vcpkg"; "name": Identifier;
  "pc"?: Identifier; "static"?: Boolean;
};
LocalPackage = record { "provider": ("local" | "salts"); "file": Path; };
RemotePackage = record {
  "provider": "remote"; "url": String; "sha256": String; "file": Path;
};
```

`external` requires a package. `prebuilt` accepts a package or explicit
usage. A matching variant can replace the package record. Module definitions
override provider definitions with the same name, and usage lists combine.

The vcpkg provider uses the selected role's `vcpkgRoot` and `vcpkgTriplet`.
It queries `pkgconf` on the host with the active configuration's
`lib/pkgconfig` directory and the triplet's `share/pkgconfig`. The search
excludes the host pkg-config directories. `pc` overrides the .pc name
when it differs from the vcpkg port, and `static` includes private pkg-config
dependencies. The provider reads `vcpkg/info/*.list` for runtime files and
PDBs and follows same-triplet dependencies recorded in `vcpkg/status`.
Without a corresponding .pc, the default lookup falls back to the port's
listed headers and directly listed libraries. An explicit `pc` requires
that metadata. Changes to installed metadata trigger Ninja regeneration.

When an exported SDK exposes a vcpkg target's public usage or needs its link
inputs, Slate exports the port's package metadata and stages its development
files from the installed port file lists. Private header-only dependencies
remain build inputs. Selecting a vcpkg target explicitly for installation
exports it the same way. Same-triplet dependencies use the same file selection.
Headers and link files preserve their paths under `include` and `lib`.
Copyright files go to `share/licenses/<port>`. Explicit `install.headers`
mappings supply a custom development layout when present.

The `local` provider reads an installed `pkg.json`. Its `file` resolves from
the declaring module. `salts` is a compatibility spelling for `local`.

The `remote` provider restores a `.tar`, `.tar.gz`, or `.zip` archive over
HTTP or HTTPS. The `url` supports module substitutions. `sha256` contains 64
hex digits. `file` names the package manifest relative to the archive root.
On a cache miss Slate uses the host's `curl`, verifies the archive digest and
extracts the verified asset before publishing it under
`$builddir/packages/<sha256>`. A cache hit uses the same verified extraction.
Use a matching variant to select the URL and digest for each SDK profile.

Both manifest providers resolve SDK usage paths relative to `pkg.json` and
validate the target OS, architecture, Windows compiler ABI, and MSVC debug
configuration. Paths in a remote manifest stay inside the restored archive.
A manifest in `<prefix>/share/slate/<target>/pkg.json` supplies its
prefix-relative development layout for downstream SDK installation.

### Merge precedence

| Field | Effective behavior |
| --- | --- |
| Preset scalar fields and `flags` | A derived preset's supplied field replaces its base field. Preset `styles` lists accumulate base first. |
| `options` | Key-wise last value wins across top-level preset language defaults, preset options, preset styles, module styles, module settings, and matching variants. |
| `defines` | Key-wise last value wins. Effective compile order is preset, styles, public usage of direct dependencies, then the module's public and private usage. Direct public dependency usage precedes direct private dependency usage. `null` emits a bare macro such as `-DFOO` or `/DFOO`. |
| `sources.files`, `sources.objc` | Append unique resolved paths from matching variants. The final accumulated `sources.exclude` filters the source list before the file selected by `forEach` is added. |
| Usage `includeDirs`, `libDirs`, `libs`, `flags`, `linkFlags`, `deps` | Variants append. Include and library paths are deduplicated while preserving first occurrence. Flags and dependency lists append in order. |
| Usage `requiredIncludeDirs` | Existing directories checked when the usage is resolved. They append to the include search path. |
| `ninjaRules` | Key-wise merge by action. A later matching variant replaces only the supplied rule names. |

The built-in option keys are listed here. Template overrides still receive
the resolved context for the selected driver.

| Key | Value |
| --- | --- |
| `optimization` | `none`, `size`, `speed` |
| `debugInfo` | `none`, `full`, `minimal` |
| `warnings` | `default`, `none`, `strict` |
| `lto` | `none`, `thin`, `full`. Thin LTO requires `clang` or `llvm-mingw`. |
| `werror`, `rtti`, `exceptions` | Booleans. RTTI and exceptions apply to C++ sources. |
| `runtimeLib` | `dynamic` or `static` for MSVC |
| `sanitizers` | Driver-specific sanitizer string |
| `cStd`, `cxxStd` | Compiler dialect, for example `c11`, `c17` or `c++20`. A style, module or variant may override the preset default. |
| `pic` | Boolean for GNU-style non-Windows compilation. Defaults to true for libraries and false for executables. |
| `symbolVisibility` | `default` or `hidden`. Hidden emits `-fvisibility=hidden` where supported outside Windows. |
| `visibilityInlinesHidden` | Boolean. Applies `-fvisibility-inlines-hidden` to non-Windows C++ sources. |
| `abiCritical` | Boolean. An opted-in link target or static dependency checks applicable ABI options in the same link unit. Shared library boundaries remain independent. |

The ABI check compares `cxxStd`, `rtti` and `exceptions` for C++ pairs,
`sanitizers` for linked targets and `runtimeLib` for MSVC.
The MSVC template uses `/Z7` for `debugInfo: "full"` and `"minimal"`.
The MSVC linker emits `/DEBUG` and an explicit PDB path for a linked target
with debug information enabled.

## Tasks and tests

```ebnf
Task = record {
  "name": Identifier;
  "builtin"?: "copy" | "copy_if_different" | "mustache";
  "tool"?: TargetName;
  "program"?: Path;
  "template"?: Path; "data"?: Path;
  "inputs"?: list(Path); "outputs": list(Path);
  "args"?: list(String);
  "restat"?: Value;
};

Test = record {
  "name"?: String; "namePrefix"?: String;
  "program"?: Path; "tool"?: TargetName; "args"?: list(String);
  "timeout"?: Number;
  "workingDirectory"?: Path;
  "environment"?: list(String);
  "labels"?: list(String);
};
```

- Each task requires exactly one of `builtin`, `tool`, or `program`. A
  `tool` can name a host-runnable executable target or a preset fragment's
  `tools` entry. A module name takes precedence and must identify a
  host-runnable executable. The task waits for the module's binary and
  staged runtime files. For a named tool, Slate prepends the
  declared tool's `args` and resolves its `program` relative to the project
  root or through `PATH`. A declared `HostTool` may also specify `env`,
  `envPrepend`, and `envAppend` (using the host path-list separator `;` on
  Windows and `:` on POSIX; entries in `envPrepend` preserve list order at the
  front of the variable). For `preTasks`, Slate invokes the tool through
  `slate env`; for `test.tool`, Slate merges tool environment settings before
  preset `testEnvironment` and `test.environment`. A task's own `program`
  resolves relative to the module or through `PATH`.
- Outputs are nonempty, unique across producers, and strictly inside
  `buildDir`. A builtin declares one output. `copy` and `copy_if_different`
  take one input. `mustache` requires `template` and accepts optional JSON
  `data`. The default Ninja task rule uses `restat = 1`. The parser accepts and
  ignores per-task `restat`.
- Module task builtins are `copy`, `copy_if_different`, and `mustache`. The
  generator's Jinja templates render the Ninja graph, naming policy, and build
  arguments.
- A test belongs to an executable, or to a `header_only` target with an
  explicit `program` or `tool`. These runner fields are mutually exclusive.
  `tool` resolves like a task tool and prepends its common arguments. Use
  `${artifact:TARGET}` as a complete program or argument to refer to a native
  fixture before it is built; Slate records the runtime dependency.
  Use at most one of `name` and
  `namePrefix`. The test name is the explicit `name`, or
  `test.namePrefix + module name` when the prefix is supplied, or the module
  name by default. Concatenation inserts no separator. For a `forEach`
  match named `t_foo`, a test prefix of `"unit."` produces `unit.t_foo`.
  Runnable names in the selected graph must be unique. Timeout is a positive
  integer number of seconds within the unsigned integer range. `environment`
  overrides preset `testEnvironment` and inherited variables using
  `NAME=value` strings. The default
  working directory is the build directory and the default program is the
  module artifact.
- `testOnly` controls test admission. When omitted, an executable with a
  `test` declaration is treated as test-only. `--tests` enables test targets.
  `slate test` runs only host-runnable tests.
- Arguments after `slate test ... --` append to the declared arguments.
  Forwarded arguments and `--accept-exit N` require exactly one matching
  test. `--accept-exit` additionally accepts that nonnegative exit code;
  launch errors, signals and timeouts still fail.

## Environment and paths

```ebnf
EnvFile    = { EnvLine, [ CR ], LF }, [ EnvLine ] ;
EnvLine    = HSpace, [ "#", { LineChar } | EnvKey, HSpace, "=", EnvValue ] ;
EnvValue   = HSpace, [ Bare | SQuote, { LineChar }, SQuote
                         | DQuote, { LineChar }, DQuote ], HSpace ;
Bare       = BareInitial, { LineChar } ;
HSpace     = { " " | TAB } ;
SQuote     = Unicode U+0027 ;
DQuote     = Unicode U+0022 ;
BareInitial = LineChar except space, TAB, SQuote, and DQuote ;
LineChar   = any Unicode character except CR, LF, and NUL ;
```

The runtime accepts UTF-8 with optional BOM and either LF or CRLF. Leading
and trailing spaces are trimmed. Wrapping quotes are removed and interior
bytes are literal. Empty values are syntactically valid and fail when used
as required environment values. Assignment lines use `KEY=value`. Only
declared keys contribute values. A duplicate declared key fails.

| Reference | Meaning |
| --- | --- |
| `${env:NAME}` | Explicit string value of a declared key. The process environment takes precedence over the project's `.env`. Missing or empty referenced values fail. |
| `${envPath:NAME}` | Resolve the declared variable as a path from the project root. The result is absolute and uses forward slashes on Windows. |
| `${host:rid}`, `${host:exe}` | Host OS and architecture, and the host executable suffix. Available in expanded manifest fields. |
| `${source:revision}` | Full Git HEAD object ID, or the preset's explicit `sourceRevision` for a source archive. Git reference changes trigger regeneration. |
| `$root`, `$moduledir`, `$builddir`, `$target` | Project root, owning module directory, build directory, and module artifact in expanded module fields. |
| `$vcpkg`, `$vcpkgConfig` | Selected vcpkg triplet directory and its configuration-specific tree. The latter appends `debug` for the debug configuration. |

Environment values are expanded as literal strings. Fields that consume
paths resolve and validate them according to their own rules. Relative
toolchain paths, `buildDir`, and `templateDir` use the project root. Relative
module paths use the module directory. Use absolute environment paths when
sharing a portable setting across modules or passing it to a child process.

`compilePoolDepth` limits concurrent compilation to an integer from 1 to 1024.
The default has no compile pool limit. `options.cFlags` and `options.cxxFlags`
append language-specific flags to the common compile flags.

CUDA sources require an explicit `options.cudaCompiler` executable. On Windows
the selected host driver must be MSVC. `cudaArchitecture` is a numeric compute
capability, `cudaStd` selects the CUDA C++ dialect, and `cudaFlags` and
`cudaHostFlags` supply NVCC and host flags respectively. `cudaRdc: true` enables
relocatable device code; `cudaDeviceLink: true` requires it and emits a device
link step before the target archive or final link. NVCC consumes an options
file through `--options-file`. Generated explicit link libraries must have a
declared task producer; its output participates in Ninja's dependency graph.

## Template contracts

| Input | Rendered form or role |
| --- | --- |
| `ninja-rules.json` | Default names for `compileGnu`, `compileMsvc`, `archive`, `link`, `task`, `regenerate`, and Ninja's `phony` rule. |
| `artifact-names.json.j2` | JSON object of filename prefixes and suffixes. Context contains `os`, `driver`, `arch`, and `config`. |
| `compile_gnu.json.j2`, `compile_msvc.json.j2` | JSON arrays of compiler arguments. Context includes compile policy, source, output, dependency file, includes, defines, and flags. |
| `link_*.json.j2`, `archive_*.json.j2` | JSON arrays of linker or archiver options. The generator appends the ordered objects and link dependencies where applicable. |
| `build.ninja.j2` | Ninja rules and edges. Context contains `rules`, `edges`, and `link_pool_depth`. |
| `pkg.json.j2`, `pkg.pc.j2` | Relocatable SDK metadata installed by the development component. |

### Exact context keys

| Templates | Context keys and types |
| --- | --- |
| `artifact-names.json.j2` | Strings `os`, `driver`, `arch`, `config`. |
| `compile_gnu.json.j2`, `compile_msvc.json.j2` | Strings `standard`, `triple`, `darwin_arch`, `sysroot`, `source`, `output`, `depfile`. Booleans `cxx`, `objc`, `pic`. Lists of strings `includes`, `defines`, `flags`. Record `policy` below. |
| `link_*.json.j2`, `archive_*.json.j2` | Strings `os`, `machine`, `triple`, `darwin_arch`, `sysroot`, `output`, `output_name`, `import_lib`, `pdb`, `lto`, `sanitizers`. Boolean `shared`. List of strings `lib_dirs`. |
| `build.ninja.j2` | Integer `link_pool_depth`. List `rules` with string fields `name`, `kind`. List `edges` with string fields `rule`, `outputs`, `implicit_outputs`, `inputs`, `implicit_inputs`, `order_only`, `run`, `response`, `argv`, `dep`. |
| `pkg.json.j2`, `pkg.pc.j2` | Strings `name`, `version`, `os`, `arch`, `abi`, `config`, `linkage`. The `usage` and `runtime` strings contain JSON. The optional JSON fragments `private_usage`, `runtime_deps`, and `dependency_versions` are empty when absent. The `cflags`, `libs`, `requires`, and `requires_private` strings contain pkg-config fragments. |

Compile `policy` has string fields `optimization`, `debug_info`, `warnings`,
`runtime_lib`, `rtti`, `exceptions`, `lto`, `sanitizers`, and
`symbol_visibility`, plus booleans `debug_crt`, `werror`, and
`visibility_inlines_hidden`. RTTI and exception toggles use `enabled` or
`disabled` when supplied for C++. A definition entry is `NAME` or
`NAME=value`, ready for the driver's macro flag prefix.

Use truthiness checks for optional string fields such as `triple`, `depfile`,
`pdb`, and `import_lib`. Link `machine` is the configured architecture,
and `output_name` is the output's basename. Rule `kind` uses a key from
`ninja-rules.json`, while `name` is the resolved Ninja rule name. Ninja edge
fields arrive escaped for Ninja. Use `tojson` on dynamic strings in argument-array templates.

The filenames and their bundled contents are in
[`share/slates/`](https://github.com/qigao/slates-build/tree/main/share/slates). Add a same-named project override
to change the applicable template. The artifact-name template returns these
string fields.

```ebnf
ArtifactNames = record {
  "executableSuffix": String;
  "staticPrefix": String; "staticSuffix": String;
  "sharedPrefix": String; "sharedSuffix": String;
  "importPrefix": String; "importSuffix": String;
  "objectSuffix": String; "responseSuffix": String;
  "depfileSuffix": String; "pdbSuffix": String;
  "symbolsSuffix"?: String;
};
```

The [end-to-end fixture](https://github.com/qigao/slates-build/blob/main/tests/native.py)
exercises manifest parsing, generation, Ninja execution, regeneration, archives, and `slate test`.
