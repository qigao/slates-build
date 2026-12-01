# Slate examples

The `apps/` project builds a shared statistics library from two modules.
The independent `apps/consumer/` project runs a program against the installed
SDK. Each project has its own `slate.json` and build directory.

<!-- Preserve the example URL used by earlier editor plugin releases. -->
<a id="make-an-http-request"></a>

## Export and consume an SDK

Build the Slate CLI from source and add its `bin/` directory to the front
of `PATH`. You need Ninja and a native C toolchain. Run the commands from
the repository root and use the same toolchain preset for the producer and
consumer. [Build instructions](guide.md#bootstrap-the-generator)

<a id="build-and-run-the-example"></a>

## Configure the producer

The producer's [`apps/slate.json`](https://github.com/qigao/slates-build/blob/main/apps/slate.json)
loads native toolchains and build presets, selects `release` by default, and
lists the `stats` and `sum` module directories.

```json
{
  "include": ["presets/NativeToolchains.json", "presets/DefaultPreset.json"],
  "defaultPreset": "release",
  "modules": ["stats", "sum"]
}
```

The [`stats` module](https://github.com/qigao/slates-build/blob/main/apps/stats/module.json)
declares a shared library and exposes its `include` directory. Its
`private.deps` declares the [`sum` static library](https://github.com/qigao/slates-build/blob/main/apps/sum/module.json)
as an implementation dependency.

On Windows with LLVM-MinGW, set `LLVM_MINGW_ROOT` and add
`--preset release-mingw` to the commands below. For MSVC, set `VSDEVCMD_BAT` and
use `--preset release-msvc`. Set the variable in the process
environment or in both `apps/.env` and `apps/consumer/.env`.
[Sample environment file](https://github.com/qigao/slates-build/blob/main/apps/.env.example)

On macOS, add the LLVM installation's `bin/` directory to `PATH` so Slate can
find `llvm-ar`.

<a id="follow-the-producer-and-consumer-graphs"></a>

## Build the library

Select the producer with `--root apps` and build the `stats` target.
Slate generates the Ninja build, compiles `sum`, and links `stats` against it.

```sh
slate build --root apps --target stats
```

To inspect the dependency graph, run the following command.

```sh
slate graph --root apps --target stats --format dot
```

<a id="define-the-sdk-export"></a>

## Install the SDK

The `stats` module exports version `1.0.0`. Its `install` block tells Slate to
generate package metadata and copy the public headers and companion manifest.

```json
"install": {
  "version": "1.0.0",
  "headers": [{ "from": "include", "to": "include" }],
  "assets": [{ "from": "sdk/module.json", "to": "share/slate/stats" }]
}
```

Install both the runtime and development components under `apps/dist/stats-sdk/`.
Slate resolves the relative `--prefix` from the producer project root.

```sh
slate install --root apps --target stats --components runtime,dev --prefix dist/stats-sdk
```

The SDK now contains the headers, link library, runtime binary, and two
metadata files.

| File in `share/slate/stats/` | Role |
| --- | --- |
| `pkg.json` | Generated metadata with the version, platform, ABI, include directories, link inputs, and runtime files. |
| `module.json` | The producer's [companion manifest](https://github.com/qigao/slates-build/blob/main/apps/stats/sdk/module.json), installed beside `pkg.json`. It declares `stats` as an external target and points `package.file` at `pkg.json`. |

<a id="use-the-sdk-from-another-project"></a>

## Consume the SDK

The independent [`apps/consumer/slate.json`](https://github.com/qigao/slates-build/blob/main/apps/consumer/slate.json)
lists the installed `pkg.json` in `libraries`. The path is relative to the
consumer's project directory.

```json
{
  "libraries": ["../dist/stats-sdk/share/slate/stats/pkg.json"]
}
```

The [`stats-demo` module](https://github.com/qigao/slates-build/blob/main/apps/consumer/stats-demo/module.json)
declares `"private": { "deps": ["stats"] }`. Slate reads `pkg.json` for the
include and link paths and stages the shared library for the executable.

```sh
slate run --root apps/consumer --target stats-demo
```

The program calls `stats_mean()` with the values 2, 4, and 6 and prints
`Mean = 4.0`. [Library manifest rules](guide.md#share-a-library-manifest-across-projects)

### Run from an editor

In VS Code, open the repository root. The workspace points the Slate extension
to the CLI in `out/bootstrap`. On Windows, the **CMake: configure and build Slate**
task builds that CLI. On other platforms, use CMake with `-B out/bootstrap`.
In OpenIDEA, configure the plugin to use Slate v0.1.15 or later.

After installing the SDK, expand **apps → consumer** in the Slate sidebar.
The producer's targets stay under **apps → Targets**; the consumer has its
own **Targets** branch and preset. Select the toolchain preset used to install
the SDK, then click **Run** on the `stats-demo` target. This program needs no
run arguments. [Workspace hierarchy and editor actions](editors.md).

## Prepare a pinned archive

Use `slate exec` to prepare inputs before configuring a compiler. This example
uses Slate 0.1.21 and curl on `PATH`. It downloads Unicode 17.0.0, verifies the
ZIP against a pinned SHA-256, and publishes one verified file. Add the
`tools` entries to `slate.json` in your project root.

```json
{
  "tools": {
    "curl": {
      "program": "curl",
      "args": ["--fail", "--location", "--silent", "--show-error", "--remove-on-error"]
    },
    "prepare-unicode": {
      "cwd": "$root/build/unicode-download",
      "steps": [
        {
          "program": "slate",
          "cwd": "$root",
          "args": ["fs", "mkdir", "$root/build/unicode-download"]
        },
        {
          "tool": "curl",
          "args": ["--output", "UCD-17.0.0.zip", "https://www.unicode.org/Public/17.0.0/ucd/UCD.zip"]
        },
        {
          "program": "slate",
          "args": ["fs", "sha256", "--check", "--dir", ".", "$root/UCD-17.0.0.sha256"]
        },
        {
          "program": "slate",
          "args": ["fs", "unpack", "UCD-17.0.0.zip", "unpacked"]
        },
        {
          "program": "slate",
          "args": ["fs", "copy-if-different", "unpacked/UnicodeData.txt", "$root/build/unicode-inputs/UnicodeData.txt"]
        }
      ]
    }
  }
}
```

Save the checksum alongside `slate.json` and run the workflow from that directory.

```sh
slate fs write UCD-17.0.0.sha256 "2066d1909b2ea93916ce092da1c0ee4808ea3ef8407c94b4f14f5b7eb263d28e *UCD-17.0.0.zip"
slate exec prepare-unicode
```

The first step runs from the project root to create the workflow's working
directory. `--dir .` tells SHA-256 verification to look for the ZIP in that
working directory. A download or checksum failure stops the workflow before
unpack. The last step writes `build/unicode-inputs/UnicodeData.txt` and preserves
its timestamp when the content already matches.

## Restore a versioned SDK

A workflow can also compose Git with an existing SDK restore tool. This example
uses the shared CLI from vcpkg-cache `v0.1.9`, which requires Python 3.12+ and
curl. Point `VCPKG_CACHE_REPOSITORY_ROOT` to the matching tag checkout and set
`VCPKG_CACHE_VERSION` without the `v` prefix. Set `VCPKG_TARGET_TRIPLET` to the
name of the release descriptor under `slates/dependencies/`, without
`.lock.json`. Set those variables in `.env` or the process environment. The
release resolver reads `GH_TOKEN` or `GITHUB_TOKEN` from the calling environment.
On Windows, use a short project path to leave room for nested SDK headers.
[Shared restore CLI and release descriptor](https://github.com/qigao/vcpkg-cache/blob/v0.1.9/docs/restore-native-dependency.md#environment-selected-upstream-releases)

```json
{
  "env": ["VCPKG_CACHE_REPOSITORY_ROOT", "VCPKG_CACHE_VERSION", "VCPKG_TARGET_TRIPLET"],
  "tools": {
    "cache-git": {
      "program": "git",
      "args": ["-C", "${envPath:VCPKG_CACHE_REPOSITORY_ROOT}", "--git-dir=.git", "--work-tree=."]
    },
    "cache-restore": {
      "program": "python3",
      "variants": [{ "when": { "os": "windows" }, "program": "python" }],
      "env": { "VCPKG_CACHE_VERSION": "${env:VCPKG_CACHE_VERSION}" },
      "args": ["${envPath:VCPKG_CACHE_REPOSITORY_ROOT}/scripts/restore-native-dependency.py"]
    },
    "vcpkg-sync": {
      "steps": [
        {
          "tool": "cache-git",
          "args": ["describe", "--tags", "--exact-match", "--match", "v${env:VCPKG_CACHE_VERSION}", "HEAD"]
        },
        { "tool": "cache-git", "args": ["diff", "--stat", "--exit-code", "HEAD", "--"] },
        {
          "tool": "cache-restore",
          "args": [
            "resolve-release", "$root/slates/dependencies/${env:VCPKG_TARGET_TRIPLET}.lock.json",
            "--output-lock", "$root/build/dependencies/${env:VCPKG_TARGET_TRIPLET}-${env:VCPKG_CACHE_VERSION}.lock.json"
          ]
        },
        {
          "tool": "cache-restore",
          "args": [
            "locked", "$root/build/dependencies/${env:VCPKG_TARGET_TRIPLET}-${env:VCPKG_CACHE_VERSION}.lock.json",
            "--destination", "$root/build/dependencies/${env:VCPKG_TARGET_TRIPLET}-${env:VCPKG_CACHE_VERSION}",
            "--payload", "vcpkg_installed", "--reuse"
          ]
        }
      ]
    }
  }
}
```

Run `slate exec vcpkg-sync`. Git checks the tag and tracked changes before the
resolver contacts the release API. The `cache-restore` tool's `env` mapping
passes the selected version to its child process, including when Slate reads it
from `.env`. Use the `root` in
`build/dependencies/<triplet>-<version>/receipt.json` to configure the platform
SDK path.
