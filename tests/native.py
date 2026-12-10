#!/usr/bin/env python3
"""End-to-end native qualification suite for Slate (zero CMake dependency)."""

from __future__ import annotations

import argparse
import concurrent.futures
import functools
import hashlib
import http.server
import json
import os
import platform
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import zipfile
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread


def norm(p: Path | str) -> str:
    return str(p).replace("\\", "/")


def run_at(
    cwd: Path,
    args: list[str],
    *,
    env: dict[str, str] | None = None,
    expect_fail: str | None = None,
) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        args,
        cwd=str(cwd),
        env=env,
        text=True,
        encoding="utf-8",
        errors="replace",
        capture_output=True,
    )
    combined = (proc.stdout or "") + "\n" + (proc.stderr or "")
    if expect_fail is not None:
        if proc.returncode == 0 or expect_fail not in combined:
            raise AssertionError(
                f"Expected failure containing {expect_fail!r} for {args}\n"
                f"rc={proc.returncode}\nstdout={proc.stdout}\nstderr={proc.stderr}"
            )
    elif proc.returncode != 0:
        raise AssertionError(
            f"Command failed (rc={proc.returncode}): {args}\n"
            f"cwd={cwd}\nstdout={proc.stdout}\nstderr={proc.stderr}"
        )
    return proc


def detect_host() -> tuple[str, str, str]:
    sysname = platform.system().lower()
    host_os = "macos" if sysname == "darwin" else sysname
    if host_os not in {"windows", "macos", "linux", "android", "freebsd", "netbsd", "openbsd", "dragonfly"}:
        raise RuntimeError(f"Unsupported host OS: {sysname}")
    # A runner's Python may be emulated even when the build runs natively.
    mach = (os.environ.get("RUNNER_ARCH") or platform.machine()).lower()
    if mach in ("amd64", "x86_64"):
        host_arch = "x64"
    elif mach in ("aarch64", "arm64"):
        host_arch = "arm64"
    elif mach in ("i386", "i486", "i586", "i686"):
        host_arch = "x86"
    elif mach in ("armv6l", "armv7l", "armv8l"):
        host_arch = "arm"
    elif mach in ("powerpc64", "powerpc64le"):
        host_arch = mach.replace("powerpc", "ppc", 1)
    else:
        host_arch = mach
    exe = ".exe" if host_os == "windows" else ""
    return host_os, host_arch, exe


def write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def write_json(path: Path, data: object) -> None:
    write_text(path, json.dumps(data, indent=2) + "\n")


def main() -> int:
    parser = argparse.ArgumentParser(description="Slate end-to-end native test suite")
    parser.add_argument("--builder", required=True, help="Path to slate executable under test")
    parser.add_argument("--cc", required=True, help="C compiler path")
    parser.add_argument("--cxx", default="", help="C++ compiler path (inferred from --cc if omitted)")
    parser.add_argument("--ar", required=True, help="Archiver path")
    parser.add_argument("--driver", default="", help="Toolchain driver (llvm-mingw|clang|gcc|msvc)")
    parser.add_argument("--install-tree", default="", help="Installed Slate prefix for relocation test")
    parser.add_argument("--work", default="", help="Working fixture directory (Unicode path tested)")
    ns = parser.parse_args()

    host_os, host_arch, exe = detect_host()
    path_sep = ";" if host_os == "windows" else ":"
    builder = Path(ns.builder).resolve()
    cc = Path(ns.cc)
    if ns.cxx:
        cxx = Path(ns.cxx)
    else:
        name = cc.name
        if "clang" in name and "++" not in name:
            cxx = cc.with_name(name.replace("clang", "clang++", 1))
        elif name in ("gcc", "gcc.exe"):
            cxx = cc.with_name(name.replace("gcc", "g++", 1))
        else:
            cxx = cc
    ar = Path(ns.ar)

    if ns.driver:
        driver = ns.driver
    elif host_os == "windows" and "mingw" in cc.name.lower():
        driver = "llvm-mingw"
    elif "cl.exe" == cc.name.lower():
        driver = "msvc"
    elif "clang" in cc.name.lower():
        driver = "clang"
    else:
        driver = "gcc"

    ld = cc.with_name("link.exe") if driver == "msvc" else cxx

    temp_ctx = None
    if ns.work:
        work = Path(ns.work).resolve()
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True, exist_ok=True)
    else:
        temp_ctx = tempfile.TemporaryDirectory(prefix="slate-fixture-中文-")
        work = Path(temp_ctx.name) / "fixture 中文 with spaces"
        work.mkdir(parents=True, exist_ok=True)

    try:
        native_cfg = {
            "env": ["SLATE_TEST_CC"],
            "platforms": {
                "native": {
                    "os": host_os,
                    "arch": host_arch,
                    "toolchains": [
                        {"id": "missing", "vcpkgTriplet": "fixture-triplet"},
                        {"id": "native", "vcpkgTriplet": "fixture-triplet"},
                    ],
                }
            },
            "toolchains": {
                "missing": {
                    "driver": driver,
                    "cc": "nonexistent-slate-compiler",
                    "cxx": "nonexistent-slate-compiler",
                    "ar": "nonexistent-slate-ar",
                    "ld": "nonexistent-slate-ld",
                },
                "native": {
                    "driver": driver,
                    "cc": "${envPath:SLATE_TEST_CC}",
                    "cxx": norm(cxx),
                    "ar": norm(ar),
                    "ld": norm(ld),
                },
            },
        }
        cross_targets = []
        if driver in {"clang", "llvm-mingw"}:
            for name, os_name, arch, triple, matches in (
                ("android-arm", "android", "arm", "armv7a-linux-androideabi24", True),
                ("freebsd-ppc64le", "freebsd", "ppc64le", "powerpc64le-unknown-freebsd14.2", True),
                ("netbsd-arm64", "netbsd", "arm64", "aarch64-unknown-netbsd10.0", True),
                ("openbsd-riscv64", "openbsd", "riscv64", "riscv64-unknown-openbsd7.7", True),
                ("dragonfly-x64", "dragonfly", "x64", "x86_64-unknown-dragonfly6.4", True),
                ("wrong-arch", "linux", "ppc64", "powerpc64le-unknown-linux-gnu", False),
                ("wrong-os", "linux", "arm", "armv7a-linux-androideabi24", False),
            ):
                if (os_name, arch) == (host_os, host_arch):
                    continue
                native_cfg["platforms"][name] = {"os": os_name, "arch": arch, "toolchains": [{"id": name}]}
                native_cfg["toolchains"][name] = {**native_cfg["toolchains"]["native"], "triple": triple}
                cross_targets.append((name, matches))
        write_json(work / "config" / "native.json", native_cfg)
        write_text(work / ".env", f"SLATE_TEST_CC={norm(cc)}\n")

        # ---- 1. Core multi-module build, preTasks, shared lib, tests, regeneration ----
        write_json(
            work / "slate.json",
            {
                "version": "1.2.3",
                "include": ["config/native.json"],
                "defaultPreset": "debug",
                "modules": ["modules/math", "modules/shared", "apps/test"],
                "presets": {
                    "debug": {
                        "config": "debug",
                        "cStd": "c11",
                        "cxxStd": "c++17",
                        "tests": True,
                        "options": {"optimization": "none", "debugInfo": "full"},
                        "testEnvironment": ["SLATE_GLOBAL_ENV=from-preset"],
                    },
                    "no-tests": {
                        "inherits": "debug",
                        "tests": False,
                    },
                },
            },
        )
        write_text(
            work / "modules" / "math" / "include" / "math_api.h",
            "#pragma once\nint math_add(int a, int b);\n",
        )
        write_text(
            work / "modules" / "math" / "math.c",
            '#include "math_api.h"\n#include "gen_const.h"\n'
            "int math_add(int a, int b) { return a + b + GEN_OFFSET; }\n",
        )
        write_text(
            work / "modules" / "math" / "gen_const.h.mustache",
            "#define GEN_OFFSET {{offset}}\n",
        )
        write_json(work / "modules" / "math" / "gen_const.json", {"offset": 10})
        write_json(
            work / "modules" / "math" / "module.json",
            {
                "name": "math",
                "kind": "static",
                "sources": {"files": ["math.c"]},
                "preTasks": [
                    {
                        "name": "gen_const",
                        "builtin": "mustache",
                        "template": "gen_const.h.mustache",
                        "data": "gen_const.json",
                        "outputs": ["$builddir/gen/gen_const.h"],
                    }
                ],
                "public": {"includeDirs": ["include"]},
                "private": {"includeDirs": ["$builddir/gen"]},
                "variants": [
                    {
                        "when": {"config": "debug"},
                        "install": {"headers": [{"from": "include", "to": "include"}]},
                    },
                ],
            },
        )

        export_macro = (
            "__declspec(dllexport)"
            if host_os == "windows"
            else '__attribute__((visibility("default")))'
        )
        write_text(
            work / "modules" / "shared" / "include" / "shared_api.h",
            "#pragma once\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
            f"#ifdef FIXTURE_SHARED_BUILD\n{export_macro}\n#endif\n"
            "int shared_value(void);\n"
            "#ifdef __cplusplus\n}\n#endif\n",
        )
        write_text(
            work / "modules" / "shared" / "shared.c",
            '#include "shared_api.h"\n#include "math_api.h"\n'
            "int shared_value(void) { return math_add(12, 12); }\n",
        )
        write_json(
            work / "modules" / "shared" / "module.json",
            {
                "name": "shared",
                "kind": "shared",
                "sources": {"files": ["shared.c"]},
                "public": {"includeDirs": ["include"]},
                "private": {"deps": ["math"], "defines": {"FIXTURE_SHARED_BUILD": None}},
                "install": {
                    "headers": [{"from": "include", "to": "include"}],
                },
            },
        )

        write_text(work / "apps" / "test" / "tool-runtime.txt", "1")
        write_text(
            work / "apps" / "test" / "runtime_check_tool.c",
            '#include <stdio.h>\n'
            'int main(int argc, char **argv) {\n'
            '  if (argc != 3) return 1;\n'
            '  FILE *input = fopen(argv[1], "rb");\n'
            '  if (!input) return 1;\n'
            '  int value = fgetc(input);\n'
            "  if (fclose(input) || value != '1') return 1;\n"
            '  FILE *output = fopen(argv[2], "wb");\n'
            '  if (!output) return 1;\n'
            '  int result = fputc(value, output);\n'
            '  return fclose(output) || result == EOF;\n'
            '}\n',
        )
        runtime_dir = "host/bin" if host_os == "windows" else "lib"
        write_text(
            work / "apps" / "test" / "main.cpp",
            '#include "shared_api.h"\n'
            "#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n"
            "int main(int argc, char **argv) {\n"
            '  const char *g = std::getenv("SLATE_GLOBAL_ENV");\n'
            '  const char *l = std::getenv("SLATE_LOCAL_ENV");\n'
            '  if (!g || std::strcmp(g, "from-preset") != 0) return 2;\n'
            '  if (!l || std::strcmp(l, "literal;with=separators") != 0) return 3;\n'
            '  if (argc >= 2 && std::strcmp(argv[1], "--exit7") == 0) return 7;\n'
            "  return shared_value() == 34 ? 0 : 1;\n"
            "}\n",
        )
        write_json(
            work / "apps" / "test" / "module.json",
            {
                "name": "test_app",
                "kind": "executable",
                "sources": {"files": ["main.cpp"]},
                "private": {"deps": ["shared"]},
                "preTasks": [
                    {
                        "name": "check_tool_runtime",
                        "tool": "runtime_check_tool",
                        "args": [
                            f"{runtime_dir}/tool-runtime.txt",
                            "gen/tool-runtime.checked",
                        ],
                        "outputs": ["$builddir/gen/tool-runtime.checked"],
                    }
                ],
                "targets": {
                    "runtime_check_tool": {
                        "kind": "executable",
                        "toolchainRole": "host",
                        "sources": {"files": ["runtime_check_tool.c"]},
                        "runtimeBins": ["tool-runtime.txt"],
                    }
                },
                "test": {
                    "name": "fixture.cpp",
                    "environment": ["SLATE_LOCAL_ENV=literal;with=separators"],
                    "labels": ["unit", "cpp"],
                },
            },
        )

        # Doctor, Graph (DOT + JSON), Build, Run, Test, Install
        doc = run_at(work, [str(builder), "doctor", "--targets", "test_app"])
        for name, matches in cross_targets:
            run_at(
                work,
                [str(builder), "gen", "--platform", name, "--target", "math", "--build-dir", f"cross/{name}"],
                expect_fail=None if matches else "reports target",
            )
        assert "skipped missing" in doc.stdout and "fixture-triplet" in doc.stdout

        gjson = run_at(work, [str(builder), "graph", "--format", "json"])
        gdata = json.loads(gjson.stdout)
        target_names = {t["name"] for t in gdata["targets"]}
        assert {"math", "shared", "test_app"} <= target_names

        run_at(work, [str(builder), "gen", "--explain", "test_app"])
        run_at(work, [str(builder), "build", "--target", "test_app"])
        test_out = run_at(work, [str(builder), "test", "--label", "unit"])
        assert "PASS fixture.cpp" in test_out.stdout

        # Forwarded args + --accept-exit
        run_at(
            work,
            [str(builder), "test", "--filter", "fixture.cpp", "--accept-exit", "7", "--", "--exit7"],
        )
        run_at(
            work,
            [str(builder), "test", "--filter", "fixture.cpp", "--", "--exit7"],
            expect_fail="exit 7",
        )

        # Standalone tests can compile sources or run a fixture by name.
        app_manifest = work / "apps" / "test" / "module.json"
        app_config = json.loads(app_manifest.read_text(encoding="utf-8"))
        write_json(app_manifest, {**app_config, "include": ["standalone.json"]})
        standalone = app_manifest.with_name("standalone.json")
        write_text(standalone.with_name("standalone_unit.c"), "int main(void) { return 0; }\n")
        write_text(
            standalone.with_name("peer_fixture.c"),
            "#include <stdio.h>\n"
            "int main(int argc, char **argv) {\n"
            "  if (argc != 2) return 1;\n"
            '  FILE *file = fopen(argv[1], "rb");\n'
            "  if (!file) return 2;\n"
            "  const int first = fgetc(file);\n"
            "  fclose(file);\n"
            "  return first == 'x' ? 0 : 3;\n"
            "}\n",
        )
        write_text(standalone.with_name("peer_asset.txt"), "x\n")
        standalone_config = {
            "targets": {
                "peer_fixture": {
                    "kind": "executable",
                    "sources": {"files": ["peer_fixture.c"]},
                    "preTasks": [{
                        "name": "stage_peer_asset",
                        "builtin": "copy_if_different",
                        "inputs": ["peer_asset.txt"],
                        "outputs": ["$builddir/peer_asset.txt"],
                    }],
                }
            },
            "tests": {
                "peer_native": {
                    "sources": {"files": ["standalone_unit.c"]},
                    "labels": ["standalone"],
                },
                "peer_runner": {
                    "tool": "peer_fixture",
                    "args": ["$builddir/peer_asset.txt"],
                    "labels": ["standalone"],
                },
            },
            "forEach": [{
                "files": ["standalone_unit.c"],
                "namePrefix": "loop_",
                "test": {"labels": ["standalone"]},
            }],
        }
        write_json(standalone, standalone_config)
        graph = run_at(work, [str(builder), "graph", "--format", "json", "--tests"])
        discovered = {item["name"]: item for item in json.loads(graph.stdout)["targets"]}
        assert discovered["peer_fixture"]["runnable"] is True
        assert discovered["peer_fixture"]["test"] is False
        for name in ("peer_native", "peer_runner", "loop_standalone_unit", "test_app"):
            assert discovered[name]["runnable"] is False
            assert discovered[name]["test"] is True
        disabled = run_at(
            work, [str(builder), "graph", "--format", "json", "--preset", "no-tests"]
        )
        disabled_targets = {item["name"]: item for item in json.loads(disabled.stdout)["targets"]}
        assert disabled_targets["peer_fixture"]["test"] is False
        assert {"peer_native", "peer_runner", "loop_standalone_unit"}.isdisjoint(disabled_targets)
        run_at(
            work, [str(builder), "test", "--target", "peer_runner", "--build-dir", "peer-build"]
        )
        standalone_out = run_at(work, [str(builder), "test", "--label", "standalone"])
        for name in ("peer_native", "peer_runner", "loop_standalone_unit"):
            assert f"PASS {name}" in standalone_out.stdout
        if host_os == "windows" and work.drive.endswith(":"):
            root = norm(work)
            test_args = [str(builder), "test", "--target", "peer_native"]
            uppercase_root = root[0].upper() + root[1:]
            lowercase_root = root[0].lower() + root[1:]
            run_at(work, [*test_args, "--root", uppercase_root, "--build-dir", f"{uppercase_root}/drive-case"])
            identity_path = work / "drive-case" / "toolchains.json"
            recorded = json.loads(identity_path.read_text(encoding="utf-8"))
            for role in recorded.values():
                for tool in ("cc", "cxx", "ar", "ld"):
                    if role[tool][1:3] == ":/":
                        role[tool] = role[tool][0].upper() + role[tool][1:]
            write_json(identity_path, recorded)
            drive_out = run_at(
                work,
                [*test_args, "--root", lowercase_root, "--build-dir", f"{lowercase_root}/drive-case"],
            )
            assert "ninja: no work to do." in drive_out.stdout
        write_json(standalone, {
            **standalone_config,
            "tests": {"bad_test": {"sources": {"files": ["standalone_unit.c"]}, "test": {}}},
        })
        run_at(work, [str(builder), "graph"], expect_fail="unsupported field 'test'")
        write_json(app_manifest, app_config)

        # Install + SDK pkg.json/.pc export + consumption
        stage = work / "stage-sdk"
        run_at(
            work,
            [str(builder), "install", "--targets", "shared", "math", "--prefix", norm(stage)],
        )
        pkg_json = stage / "share" / "slate" / "shared" / "pkg.json"
        pkg_pc = stage / "lib" / "pkgconfig" / "shared.pc"
        assert pkg_json.is_file(), f"Missing {pkg_json}"
        assert pkg_pc.is_file(), f"Missing {pkg_pc}"
        assert (stage / "share" / "slate" / "math" / "pkg.json").is_file()
        pkg_data = json.loads(pkg_json.read_text(encoding="utf-8"))
        assert pkg_data["version"] == "1.2.3" and "kind" not in pkg_data

        install_fixture = work / "install-validation"
        write_json(install_fixture / "config" / "native.json", native_cfg)
        write_text(install_fixture / ".env", f"SLATE_TEST_CC={norm(cc)}\n")
        write_json(
            install_fixture / "slate.json",
            {
                "include": ["config/native.json"],
                "defaultPreset": "debug",
                "modules": ["lib"],
                "presets": {"debug": {"config": "debug", "cStd": "c11"}},
            },
        )
        write_text(install_fixture / "lib" / "a.c", "int f(void) { return 1; }\n")
        install_module = install_fixture / "lib" / "module.json"
        library = {"name": "a", "kind": "static", "sources": {"files": ["a.c"]}}
        for old_kind in ("prebuilt", "prebuilt_lib", "external"):
            write_json(install_module, {"name": "a", "kind": old_kind})
            run_at(install_fixture, [str(builder), "gen"], expect_fail="is not implemented")
        for bad_provider, message in (
            ({"path": ".", "url": "https://unused"}, "unsupported field 'url'"),
            ({"root": ".", "path": "pkg.json"}, "unsupported field 'path'"),
            ({"path": "."}, "requires an exported SDK file"),
            ({"url": "https://unused"}, "requires url and sha256"),
        ):
            write_json(install_module, {"name": "a", "provider": bad_provider})
            run_at(install_fixture, [str(builder), "gen"], expect_fail=message)
        write_json(install_module, {**library, "provider": {"path": "."}})
        run_at(install_fixture, [str(builder), "gen"], expect_fail="exactly one of kind or provider")
        package = {"path": norm(pkg_json)}
        for extra, error in (
            ({"public": {"libs": ["x"]}}, "unsupported field 'public'"),
            ({"variants": [{"when": {"os": "unused"}, "runtimeBins": []}]},
             "unsupported field 'runtimeBins'"),
            ({"variants": [{"when": {"os": "unused"}, "provider": {"root": "."}}]},
             "cannot mix custom usage and SDK imports"),
        ):
            write_json(install_module, {"name": "a", "provider": package, **extra})
            run_at(install_fixture, [str(builder), "gen"], expect_fail=error)
        for field, value in (("cmakeTarget", "Pkg::A"), ("exportTarget", True)):
            write_json(install_module, {**library, "install": {field: value}})
            run_at(
                install_fixture,
                [str(builder), "gen"],
                expect_fail=f"unsupported field '{field}'",
            )
        write_json(install_module, {**library, "public": {"includeDirs": ["include"]}, "install": {}})
        run_at(install_fixture, [str(builder), "build"])
        run_at(
            install_fixture,
            [str(builder), "install", "--components", "dev"],
            expect_fail="SDK export has no install mapping",
        )

        # Published SDKs from earlier producers include this metadata marker.
        write_json(pkg_json, {**pkg_data, "kind": "prebuilt"})
        # Export a vcpkg port using its file lists, including an installed dependency.
        vcpkg_cfg = json.loads(json.dumps(native_cfg))
        vcpkg_cfg["platforms"]["native"]["toolchains"][1]["vcpkgRoot"] = "vcpkg-installed"
        write_json(install_fixture / "config" / "native.json", vcpkg_cfg)
        tree = install_fixture / "vcpkg-installed"
        triplet = "fixture-triplet"
        math_pkg = stage / "share" / "slate" / "math" / "pkg.json"
        math_lib = (math_pkg.parent / json.loads(math_pkg.read_text(encoding="utf-8"))["public"]["libs"][0]).resolve()
        lib_rel = f"debug/lib/{math_lib.name}"
        lib = tree / triplet / lib_rel
        lib.parent.mkdir(parents=True)
        shutil.copyfile(math_lib, lib)
        nested_lib_rel = f"debug/lib/fixture/{math_lib.name}"
        nested_lib = tree / triplet / nested_lib_rel
        nested_lib.parent.mkdir()
        shutil.copyfile(math_lib, nested_lib)
        header_rel = "include/fixture/math_api.h"
        write_text(tree / triplet / header_rel, "int math_add(int, int);\n")
        write_text(tree / triplet / "include" / "unrelated.h", "#error unrelated port\n")
        license_rel = "share/fixture-port/copyright"
        write_text(tree / triplet / license_rel, "Fixture license\n")
        for port, files in (
            ("fixture-port", [lib_rel, nested_lib_rel, license_rel]),
            ("fixture-headers", [header_rel]),
            ("fixture-private", ["include/unrelated.h"]),
        ):
            write_text(
                tree / "vcpkg" / "info" / f"{port}_1.0_{triplet}.list",
                "".join(f"{triplet}/{name}\n" for name in files),
            )
        write_text(
            tree / "vcpkg" / "status",
            f"Package: fixture-port\nArchitecture: {triplet}\n"
            "Depends: fixture-headers\nStatus: install ok installed\n",
        )
        write_text(install_fixture / "lib" / "a.c", '#include <fixture/math_api.h>\n'
                   "int f(void) { return math_add(12, 12); }\n")
        write_text(install_fixture / "lib" / "main.c",
                   "int f(void);\nint main(void) { return f() != 34; }\n")
        write_json(
            install_module,
            {
                "targets": {
                    "a": {
                        "kind": "static",
                        "sources": {"files": ["a.c"]},
                        "public": {"deps": ["fixture_port"]},
                        "private": {"deps": ["fixture_private"]},
                        "install": {},
                    },
                    "fixture_port": {
                        "provider": {"root": "$vcpkg", "port": "fixture-port"},
                    },
                    "fixture_private": {
                        "provider": {"root": "$vcpkg", "port": "fixture-private"},
                    },
                    "vcpkg_app": {
                        "kind": "executable",
                        "sources": {"files": ["main.c"]},
                        "private": {"deps": ["a"]},
                    },
                },
            },
        )
        run_at(install_fixture, [str(builder), "run", "--target", "vcpkg_app"])
        port_stage = work / "vcpkg-stage"
        run_at(install_fixture, [str(builder), "install", "--target", "a", "--prefix", norm(port_stage)])
        port_manifest = port_stage / "share" / "slate" / "fixture_port" / "pkg.json"
        port_usage = json.loads(port_manifest.read_text(encoding="utf-8"))["public"]
        assert port_usage["includeDirs"] == ["../../../include"]
        assert port_usage["libs"] == [f"../../../lib/{math_lib.name}"]
        assert (port_stage / header_rel).is_file()
        assert (port_stage / "lib" / math_lib.name).is_file()
        assert (port_stage / "lib" / "fixture" / math_lib.name).is_file()
        assert (port_stage / "share" / "licenses" / "fixture-port" / "copyright").is_file()
        assert not (port_stage / "include" / "unrelated.h").exists()
        assert not (port_stage / "share" / "slate" / "fixture_private").exists()

        # Consume exported SDK via a named provider.
        consumer = work / "sdk-consumer"
        write_json(consumer / "config" / "native.json", native_cfg)
        write_text(consumer / ".env", f"SLATE_TEST_CC={norm(cc)}\n")
        consumer_project = {
            "include": ["config/native.json"],
            "defaultPreset": "debug",
            "modules": ["app"],
            "presets": {"debug": {"config": "debug", "cStd": "c11", "tests": True}},
        }
        write_text(
            consumer / "app" / "main.c",
            '#include "shared_api.h"\nint main(void) { return shared_value() == 34 ? 0 : 1; }\n',
        )
        consumer_app = {
            "kind": "executable",
            "sources": {"files": ["main.c"]},
            "private": {"deps": ["ext_shared"]},
            "test": {"name": "consume.sdk"},
        }
        companion = {
            "name": "ext_shared",
            "provider": {"path": "pkg.json"},
        }
        consumer_project["libraries"] = [norm(pkg_json.with_name("module.json"))]
        write_json(consumer / "slate.json", consumer_project)
        app_manifest = consumer / "app" / "module.json"
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        write_json(pkg_json.with_name("module.json"), companion)
        run_at(consumer, [str(builder), "test", "--target", "consumer_app"])

        framework_args = ["-framework", "Security", "-framework", "CoreFoundation"]
        write_json(pkg_json, {**pkg_data, "public": {**pkg_data["public"], "linkFlags": framework_args}})
        run_at(consumer, [str(builder), "gen", "--target", "consumer_app", "--build-dir", "sdk-link-args"])
        ninja = (consumer / "sdk-link-args" / "build.ninja").read_text(encoding="utf-8")
        link_commands = (" ".join(shlex.split(line)) for line in ninja.splitlines() if line.startswith("  argv = "))
        assert any(" ".join(framework_args) in command for command in link_commands), (
            "SDK link arguments lost their order"
        )
        write_json(pkg_json, pkg_data)

        # Manual and imported dependencies can coexist, including in one link.
        manual = consumer / "manual.json"
        write_json(manual, {"name": "manual_headers", "provider": {"root": "."},
                            "public": {"defines": {"MANUAL_API": "1"}}})
        consumer_project["libraries"].append(norm(manual))
        write_json(consumer / "slate.json", consumer_project)
        consumer_app["private"]["deps"].append("manual_headers")
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        main_source = consumer / "app" / "main.c"
        original = main_source.read_text(encoding="utf-8")
        write_text(main_source, "#ifndef MANUAL_API\n#error missing custom usage\n#endif\n" + original)
        run_at(consumer, [str(builder), "test", "--target", "consumer_app"])

        # The alias ext_shared still imports the producer's library named shared.
        write_json(manual, {"name": pkg_data["name"], "provider": {"root": "."}})
        consumer_app["private"]["deps"] = ["ext_shared"]
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        run_at(consumer, [str(builder), "gen", "--target", "consumer_app"],
               expect_fail="both declared manually")
        write_text(main_source, original)

        # Consume a pinned remote SDK and regenerate from cache after the server stops.
        archive = work / "remote-sdk.zip"
        sdk_files = [p for p in stage.rglob("*") if p.is_file() and
                     (p.name != "pkg.json" or p == pkg_json)]
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as output:
            for item in sdk_files:
                output.write(item, item.relative_to(stage))
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(work))
        with http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                url = f"http://127.0.0.1:{server.server_port}/{archive.name}"
                remote = consumer / "remote.json"
                consumer_project["libraries"] = [norm(remote)]
                write_json(consumer / "slate.json", consumer_project)

                def set_remote(url, checksum):
                    write_json(remote, {"name": "ext_shared", "provider": {"url": url, "sha256": checksum}})

                set_remote(url, "0" * 64)
                command = [str(builder), "test", "--target", "consumer_app", "--build-dir", "remote-build"]
                run_at(consumer, command, expect_fail="SHA-256 mismatch")
                cache = consumer / "remote-build" / "sdk-cache"
                assert not list(cache.iterdir())
                set_remote(url, digest)
                probe = [str(builder), "graph", "--format", "json", "--build-dir", "remote-build"]
                with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
                    results = [pool.submit(run_at, consumer, probe) for _ in range(3)]
                    for result in results:
                        assert json.loads(result.result().stdout)["targets"]
                assert list(cache.iterdir()) == [cache / digest]
                run_at(consumer, command)

                tar_sdk = work / "remote-sdk.tar.gz"
                with tarfile.open(tar_sdk, "w:gz") as output:
                    for item in sdk_files:
                        output.add(item, arcname=item.relative_to(stage))
                tar_url = f"http://127.0.0.1:{server.server_port}/{tar_sdk.name}"
                set_remote(tar_url, hashlib.sha256(tar_sdk.read_bytes()).hexdigest())
                run_at(consumer, command)
            finally:
                server.shutdown()
                thread.join()
        run_at(consumer, command)

        # Load the same producer manifest without a wrapper after relocating the SDK.
        moved_sdk = work / "relocated SDK"
        stage.rename(moved_sdk)
        moved_pkg = moved_sdk / pkg_json.relative_to(stage)
        moved_pkg.with_name("module.json").unlink()
        sdk_fragment = consumer / "config" / "sdk.json"
        sdk_env = "SLATE_FIXTURE_SDK"
        sdk_path = "share/slate/shared/pkg.json"
        env_pkg = f"${{envPath:{sdk_env}}}/{sdk_path}"
        write_json(sdk_fragment, {"libraries": [env_pkg]})
        consumer_project["include"].append("config/sdk.json")
        consumer_project["env"] = [sdk_env]
        del consumer_project["libraries"]
        write_json(consumer / "slate.json", consumer_project)
        consumer_app["private"]["deps"] = [pkg_data["name"]]
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        test_sdk = [str(builder), "test", "--target", "consumer_app", "--build-dir", "direct-build"]
        env = dict(os.environ)
        env.pop(sdk_env, None)
        run_at(consumer, test_sdk, env=env, expect_fail=f"{sdk_env} is required")
        write_text(consumer / ".env", f"SLATE_TEST_CC={norm(cc)}\n{sdk_env}=../{moved_sdk.name}\n")
        run_at(consumer, test_sdk, env=env)

        # A duplicate path in a nested fragment resolves to the same package.
        relative_pkg = f"../../{moved_sdk.name}/{sdk_path}"
        write_json(sdk_fragment, {"libraries": [relative_pkg, env_pkg]})
        run_at(consumer, test_sdk, env=env)

        duplicate = moved_pkg.with_name("other.json")
        write_json(duplicate, pkg_data)
        write_json(sdk_fragment, {"libraries": [relative_pkg, norm(duplicate)]})
        run_at(consumer, test_sdk, env=env, expect_fail="duplicate target name 'shared'")
        write_json(sdk_fragment, {"libraries": [relative_pkg]})
        run_at(consumer, test_sdk, env=env)
        write_json(moved_pkg, {**pkg_data, "abi": "invalid"})
        run_at(consumer, ["ninja", "-C", "direct-build"], env=env, expect_fail="is incompatible with")
        write_json(moved_pkg, pkg_data)

        # A downstream SDK can carry the dependency without a separate install mapping.
        write_text(
            consumer / "app" / "adapter.c",
            '#include "shared_api.h"\nint adapter_value(void) { return shared_value(); }\n',
        )
        adapter = {
            "name": "adapter",
            "kind": "static",
            "sources": {"files": ["adapter.c"]},
            "public": {"deps": [pkg_data["name"]]},
            "install": {},
        }
        write_json(app_manifest, adapter)
        reexport = consumer / "reexported SDK"
        run_at(
            consumer,
            [str(builder), "install", "--target", "adapter", "--prefix", norm(reexport)],
            env=env,
        )
        reexport_pkg = reexport / "share" / "slate" / "adapter" / "pkg.json"
        assert reexport_pkg.is_file()
        adapter["install"] = {"version": "2.0.0"}
        write_json(app_manifest, adapter)
        run_at(
            consumer,
            [str(builder), "install", "--target", "adapter", "--prefix", norm(reexport)],
            env=env,
        )
        assert json.loads(reexport_pkg.read_text(encoding="utf-8"))["version"] == "2.0.0"
        write_json(sdk_fragment, {"libraries": [norm(reexport_pkg)]})
        consumer_app["private"]["deps"] = ["adapter"]
        consumer_app["testOnly"] = False
        consumer_app["install"] = {"assets": [{"from": "main.c", "to": "share/fixture"}]}
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        write_text(
            consumer / "app" / "main.c",
            '#include "shared_api.h"\nint adapter_value(void);\n'
            'int main(void) { return adapter_value() == 34 ? 0 : 1; }\n',
        )
        run_at(consumer, test_sdk, env=env)
        consumer_graph = run_at(consumer, [str(builder), "graph", "--format", "json", "--tests"], env=env)
        consumer_node = next(
            node for node in json.loads(consumer_graph.stdout)["targets"] if node["name"] == "consumer_app"
        )
        assert consumer_node["runnable"] is True
        assert consumer_node["test"] is True
        app_stage = consumer / "installed app"
        run_at(
            consumer,
            [str(builder), "install", "--target", "consumer_app", "--prefix", norm(app_stage)],
            env=env,
        )
        assert (app_stage / "share" / "fixture" / "main.c").is_file()
        assert not (app_stage / "share" / "slate" / "consumer_app").exists()

        # Use a real SDK archive via HTTP, then reuse the verified cache offline.
        sdk_archive = work / "remote-sdk.tar"
        run_at(
            work,
            [str(builder), "fs", "pack", "-C", norm(reexport), norm(sdk_archive),
             *sorted(p.name for p in reexport.iterdir())],
        )
        digest = hashlib.sha256(sdk_archive.read_bytes()).hexdigest()
        write_json(sdk_fragment, {"libraries": []})
        consumer_app["private"]["deps"] = ["remote_adapter"]
        remote_package = {
            "url": "",
            "sha256": "0" * 64,
            "file": "share/slate/adapter/pkg.json",
        }
        remote_adapter = {"provider": remote_package, "install": {}}
        remote_app = {
            "name": "consumer_app",
            **consumer_app,
            "targets": {"remote_adapter": remote_adapter},
        }
        remote_args = ["--build-dir", "remote-reexport-build"]
        remote_test = [str(builder), "test", "--target", "consumer_app", *remote_args]
        remote_env = {**env, "NO_PROXY": "127.0.0.1", "no_proxy": "127.0.0.1"}
        handler = partial(SimpleHTTPRequestHandler, directory=work)
        with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
            remote_package["url"] = f"http://127.0.0.1:{server.server_port}/{sdk_archive.name}"
            http_thread = Thread(target=server.serve_forever, daemon=True)
            http_thread.start()
            try:
                write_json(app_manifest, remote_app)
                run_at(consumer, remote_test, env=remote_env, expect_fail="remote SDK SHA-256 mismatch")
                cache = consumer / "remote-reexport-build" / "sdk-cache"
                assert not list(cache.iterdir()), "Failed download left a published SDK"
                remote_package["sha256"] = digest
                write_json(app_manifest, remote_app)
                run_at(consumer, remote_test, env=remote_env)
            finally:
                server.shutdown()
                http_thread.join()
        run_at(consumer, remote_test, env=remote_env)
        assert (cache / digest / remote_package["file"]).is_file()
        remote_stage = work / "remote-reexport"
        run_at(
            consumer,
            [str(builder), "install", "--target", "remote_adapter", "--prefix", norm(remote_stage), *remote_args],
            env=remote_env,
        )
        assert (remote_stage / "share" / "slate" / "remote_adapter" / "pkg.json").is_file()
        assert (remote_stage / "include" / "shared_api.h").is_file()

        # Export the dependency as a reference to the separately installed SDK.
        linked_stage = consumer / "linked SDK"
        linked_pkg = linked_stage / "share" / "slate" / "adapter" / "pkg.json"
        linked_install = [str(builder), "install", "--target", "adapter", "--prefix", norm(linked_stage)]
        producer_libraries = {"libraries": [norm(moved_pkg)]}
        linked_libraries = {"libraries": [norm(linked_pkg), norm(moved_pkg)]}
        consumer_app["private"]["deps"] = ["adapter", "shared"]
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        write_json(sdk_fragment, {"libraries": [norm(reexport_pkg), norm(moved_pkg)]})
        run_at(consumer, test_sdk, env=env, expect_fail="runtime staging collision")

        adapter["install"]["packageDeps"] = True
        write_json(app_manifest, adapter)
        write_json(sdk_fragment, producer_libraries)
        run_at(consumer, linked_install, env=env)
        linked_manifest = json.loads(linked_pkg.read_text(encoding="utf-8"))
        expected_versions = {"shared": pkg_data["version"]}
        assert linked_manifest["dependencyVersions"] == expected_versions
        assert linked_manifest["public"]["deps"] == ["shared"]
        assert not linked_manifest["public"]["includeDirs"]
        assert not linked_manifest["runtimeBins"]
        assert not (linked_stage / "include" / "shared_api.h").exists()
        for declared_runtime in pkg_data["runtimeBins"]:
            built_runtime = (moved_pkg.parent / declared_runtime).resolve()
            assert not (linked_stage / built_runtime.relative_to(moved_sdk.resolve())).exists()
        pc = (linked_stage / "lib" / "pkgconfig" / "adapter.pc").read_text(encoding="utf-8")
        assert f'Requires: shared = {pkg_data["version"]}\n' in pc
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        write_json(sdk_fragment, linked_libraries)
        run_at(consumer, test_sdk, env=env)

        consumer_app["private"]["deps"] = ["adapter"]
        write_json(app_manifest, {"name": "consumer_app", **consumer_app})
        write_json(sdk_fragment, {"libraries": [norm(linked_pkg)]})
        run_at(consumer, test_sdk, env=env, expect_fail="adapter references missing target shared")
        write_json(sdk_fragment, linked_libraries)
        write_json(moved_pkg, {**pkg_data, "version": "9.0.0"})
        run_at(consumer, test_sdk, env=env, expect_fail="adapter requires SDK shared version")
        write_json(moved_pkg, pkg_data)

        adapter["private"] = adapter.pop("public")
        write_text(consumer / "app" / "main.c",
                   'int adapter_value(void);\nint main(void) { return adapter_value() == 34 ? 0 : 1; }\n')
        for kind, scope in (("static", "private"), ("shared", "runtimeDeps")):
            adapter["kind"] = kind
            export = f"{export_macro}\n" if kind == "shared" else ""
            write_text(consumer / "app" / "adapter.c",
                       f'#include "shared_api.h"\n{export}'
                       'int adapter_value(void) { return shared_value(); }\n')
            write_json(app_manifest, adapter)
            write_json(sdk_fragment, producer_libraries)
            run_at(consumer, linked_install, env=env)
            linked_manifest = json.loads(linked_pkg.read_text(encoding="utf-8"))
            assert linked_manifest["dependencyVersions"] == expected_versions
            assert "deps" not in linked_manifest["public"]
            assert linked_manifest[scope] == ({"deps": ["shared"]} if kind == "static" else ["shared"])
            assert len(linked_manifest["runtimeBins"]) == (1 if kind == "shared" else 0)
            assert linked_manifest.get("linkage") == ("shared" if kind == "shared" else None)
            write_json(app_manifest, {"name": "consumer_app", **consumer_app})
            write_json(sdk_fragment, linked_libraries)
            run_at(consumer, test_sdk, env=env)

        # ---- 2. Relocated install tree template verification ----
        if ns.install_tree:
            inst = Path(ns.install_tree).resolve()
            reloc = work / "relocated prefix"
            shutil.copytree(inst, reloc)
            tpl = reloc / "share" / "slates" / "build.ninja.j2"
            tpl.write_text(
                tpl.read_text(encoding="utf-8") + "\n# Rendered from relocated bundle\n",
                encoding="utf-8",
            )
            reloc_bin = reloc / "bin" / f"slate{exe}"
            reloc_out = work / "reloc-build"
            run_at(
                work,
                [str(reloc_bin), "gen", "--target", "math", "--build-dir", norm(reloc_out)],
            )
            ninja_txt = (reloc_out / "build.ninja").read_text(encoding="utf-8")
            assert "# Rendered from relocated bundle" in ninja_txt

        # ---- 3. Standalone `slate fs` operations (including zstd, unzstd, pack, unpack) ----
        fs_work = work / "fs-ops"
        run_at(work, [str(builder), "fs", "mkdir", norm(fs_work / "nested" / "sub")])
        run_at(work, [str(builder), "fs", "write", norm(fs_work / "a.txt"), "hello slate\n"])
        cat_out = run_at(work, [str(builder), "fs", "cat", norm(fs_work / "a.txt")])
        assert cat_out.stdout == "hello slate\n"

        run_at(work, [str(builder), "fs", "copy", norm(fs_work / "a.txt"), norm(fs_work / "b.txt")])
        run_at(work, [str(builder), "fs", "compare", norm(fs_work / "a.txt"), norm(fs_work / "b.txt")])
        run_at(work, [str(builder), "fs", "copy-if-different", norm(fs_work / "a.txt"), norm(fs_work / "b.txt")])
        run_at(work, [str(builder), "fs", "write", norm(fs_work / "c.txt"), "different"])
        run_at(
            work,
            [str(builder), "fs", "compare", norm(fs_work / "a.txt"), norm(fs_work / "c.txt")],
            expect_fail="",
        )
        run_at(work, [str(builder), "fs", "copy-dir", norm(fs_work / "nested"), norm(fs_work / "copied")])
        run_at(work, [str(builder), "fs", "mv", norm(fs_work / "c.txt"), norm(fs_work / "d.txt")])
        assert not (fs_work / "c.txt").exists() and (fs_work / "d.txt").is_file()
        run_at(work, [str(builder), "fs", "touch", norm(fs_work / "empty.txt")])
        assert (fs_work / "empty.txt").is_file()
        run_at(work, [str(builder), "fs", "chmod", "0644", norm(fs_work / "d.txt")])

        # sha256 + --check
        sha_out = run_at(work, [str(builder), "fs", "sha256", norm(fs_work / "a.txt")])
        expected_hash = hashlib.sha256(b"hello slate\n").hexdigest()
        assert sha_out.stdout.startswith(expected_hash)
        write_text(fs_work / "SHA256SUMS", f"{expected_hash}  a.txt\n")
        run_at(work, [str(builder), "fs", "sha256", "--check", norm(fs_work / "SHA256SUMS")])

        # pack / unpack (.tar, .tar.gz, .zip) + stdlib interop + --strip
        payload = b"Slate deflate & archive test payload! " * 400 + bytes(range(256))
        arc_src = fs_work / "arc-stage" / "pkg"
        (arc_src / "sub" / "中文 dir").mkdir(parents=True)
        (arc_src / "sub" / "中文 dir" / "blob.bin").write_bytes(payload)
        (arc_src / "empty.dat").write_bytes(b"")
        (arc_src / "note.txt").write_text("arc-ok\n", encoding="utf-8")
        if host_os != "windows":
            sh_file = arc_src / "run.sh"
            sh_file.write_text("#!/bin/sh\necho ok\n", encoding="utf-8")
            os.chmod(sh_file, 0o755)
            os.symlink("note.txt", arc_src / "note_link.txt")

        for ext in [".tar", ".tar.gz", ".zip"]:
            arc_file = fs_work / f"bundle{ext}"
            run_at(
                work,
                [
                    str(builder),
                    "fs",
                    "pack",
                    "-C",
                    norm(fs_work / "arc-stage"),
                    norm(arc_file),
                    "pkg",
                ],
            )
            dest = fs_work / ("unpacked_" + ext.replace(".", "_"))
            run_at(work, [str(builder), "fs", "unpack", norm(arc_file), norm(dest)])
            assert (dest / "pkg" / "sub" / "中文 dir" / "blob.bin").read_bytes() == payload
            assert (dest / "pkg" / "empty.dat").read_bytes() == b""
            assert (dest / "pkg" / "note.txt").read_text(encoding="utf-8") == "arc-ok\n"
            if host_os != "windows":
                assert (os.stat(dest / "pkg" / "run.sh").st_mode & 0o111) != 0
                assert os.path.islink(dest / "pkg" / "note_link.txt")

            # --strip 1
            stripped = fs_work / ("stripped_" + ext.replace(".", "_"))
            run_at(
                work,
                [str(builder), "fs", "unpack", "--strip", "1", norm(arc_file), norm(stripped)],
            )
            assert (stripped / "note.txt").read_text(encoding="utf-8") == "arc-ok\n"

            # Verify stdlib interoperability for tar, tar.gz, zip
            if ext == ".tar.gz":
                with tarfile.open(arc_file, "r:gz") as tf:
                    f = tf.extractfile("pkg/sub/中文 dir/blob.bin")
                    assert f is not None and f.read() == payload
            elif ext == ".zip":
                with zipfile.ZipFile(arc_file, "r") as zf:
                    assert zf.read("pkg/sub/中文 dir/blob.bin") == payload

        # Security: reject path traversal in zip and tar
        evil_zip = fs_work / "evil.zip"
        with zipfile.ZipFile(evil_zip, "w") as zf:
            zf.writestr("../escape.txt", "nope")
        run_at(
            work,
            [str(builder), "fs", "unpack", norm(evil_zip), norm(fs_work / "evil-out")],
            expect_fail="path traversal",
        )

        # rm / rm -rf
        run_at(work, [str(builder), "fs", "rm", norm(fs_work / "missing.txt")], expect_fail="does not exist")
        run_at(work, [str(builder), "fs", "rm", norm(fs_work / "copied")], expect_fail="is a directory")
        run_at(work, [str(builder), "fs", "rm", "-f", norm(fs_work / "missing.txt")])
        run_at(work, [str(builder), "fs", "rm", "-rf", norm(fs_work / "copied"), norm(fs_work / "nested")])
        assert not (fs_work / "copied").exists()

        # ---- 4. `slate host`, `slate which`, `slate env`, `slate exec`, `HostTool`, `slate clean` ----
        host_out = run_at(work, [str(builder), "host"]).stdout.strip()
        assert host_out == f"{host_os}-{host_arch}", f"host={host_out}"
        assert run_at(work, [str(builder), "host", "--os"]).stdout.strip() == host_os
        assert run_at(work, [str(builder), "host", "--arch"]).stdout.strip() == host_arch
        assert run_at(work, [str(builder), "host", "--exe"]).stdout.strip() == exe
        assert run_at(work, [str(builder), "which", "ninja"]).stdout.strip()

        env_proj = work / "env-tools"
        write_json(env_proj / "native.json", native_cfg)
        write_text(env_proj / ".env", f"SLATE_TEST_CC={norm(cc)}\n")
        write_text(
            env_proj / "src" / "env_probe.c",
            """#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
static const char *val(const char *k) {
  const char *v = getenv(k);
  return v ? v : "<unset>";
}
#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
  if (argc == 3 && wcscmp(argv[1], L"--write") == 0) {
    FILE *f = _wfopen(argv[2], L"wb");
    if (!f) return 2;
    fprintf(f, "SET=%s\\nLIST=%s\\n", val("SLATE_TOOL_SET"), val("SLATE_TOOL_LIST"));
    fclose(f);
    return 0;
  }
  printf("SET=%s|LIST=%s|UNSET=%s|CLEAN=%s\\n",
         val("SLATE_TOOL_SET"), val("SLATE_TOOL_LIST"),
         val("SLATE_TO_UNSET"), val("SLATE_CLEAN_ONLY"));
  if (argc == 2 && wcscmp(argv[1], L"--check-test") == 0) {
    if (strcmp(val("SLATE_TOOL_SET"), "overridden") != 0) return 11;
    if (strcmp(val("SLATE_TOOL_KEEP"), "from-tool") != 0) return 12;
  }
  return 0;
}
#else
int main(int argc, char **argv) {
  if (argc == 3 && strcmp(argv[1], "--write") == 0) {
    FILE *f = fopen(argv[2], "wb");
    if (!f) return 2;
    fprintf(f, "SET=%s\\nLIST=%s\\n", val("SLATE_TOOL_SET"), val("SLATE_TOOL_LIST"));
    fclose(f);
    return 0;
  }
  printf("SET=%s|LIST=%s|UNSET=%s|CLEAN=%s\\n",
         val("SLATE_TOOL_SET"), val("SLATE_TOOL_LIST"),
         val("SLATE_TO_UNSET"), val("SLATE_CLEAN_ONLY"));
  if (argc == 2 && strcmp(argv[1], "--check-test") == 0) {
    if (strcmp(val("SLATE_TOOL_SET"), "overridden") != 0) return 11;
    if (strcmp(val("SLATE_TOOL_KEEP"), "from-tool") != 0) return 12;
  }
  return 0;
}
#endif
""",
        )
        write_json(
            env_proj / "src" / "module.json",
            {
                "targets": {
                    "env_probe": {
                        "kind": "executable",
                        "sources": {"files": ["env_probe.c"]},
                        "variants": [
                            {
                                "when": {"os": "windows", "driver": ["clang", "gcc", "llvm-mingw"]},
                                "private": {"linkFlags": ["-municode"]},
                            }
                        ],
                    }
                }
            },
        )
        write_json(
            env_proj / "slate.json",
            {
                "include": ["native.json"],
                "defaultPreset": "debug",
                "modules": ["src"],
                "presets": {"debug": {"config": "debug", "cStd": "c11", "tests": True}},
            },
        )
        run_at(env_proj, [str(builder), "build", "--target", "env_probe", "--build-dir", "probe-build"])
        probe_exe = env_proj / "probe-build" / "bin" / f"env_probe{exe}"

        sub_env = os.environ.copy()
        sub_env["SLATE_TO_UNSET"] = "present"
        sub_env["SLATE_TOOL_LIST"] = "base"
        env_out = run_at(
            env_proj,
            [
                str(builder),
                "env",
                "--set",
                "SLATE_TOOL_SET=direct",
                "--prepend",
                "SLATE_TOOL_LIST=front",
                "--append",
                "SLATE_TOOL_LIST=back",
                "--unset",
                "SLATE_TO_UNSET",
                "--",
                str(probe_exe),
            ],
            env=sub_env,
        ).stdout
        assert env_out == f"SET=direct|LIST=front{path_sep}base{path_sep}back|UNSET=<unset>|CLEAN=<unset>\n", env_out

        clean_out = run_at(
            env_proj,
            [str(builder), "env", "--clean", "--set", "SLATE_CLEAN_ONLY=yes", "--", str(probe_exe)],
            env=sub_env,
        ).stdout
        assert clean_out == "SET=<unset>|LIST=<unset>|UNSET=<unset>|CLEAN=yes\n", clean_out

        # HostTool preTask env + copy_if_different + test.tool
        env_consumer = work / "env-consumer"
        write_json(env_consumer / "native.json", native_cfg)
        write_text(env_consumer / ".env", f"SLATE_TEST_CC={norm(cc)}\n")
        write_json(
            env_consumer / "slate.json",
            {
                "include": ["native.json"],
                "defaultPreset": "debug",
                "modules": ["src"],
                "tools": {
                    "probe_tool": {
                        "program": norm(probe_exe),
                        "env": {"SLATE_TOOL_SET": "from-tool", "SLATE_TOOL_KEEP": "from-tool"},
                        "envPrepend": {"SLATE_TOOL_LIST": ["first", "second"]},
                        "envAppend": {"SLATE_TOOL_LIST": ["last"]},
                    }
                },
                "presets": {"debug": {"config": "debug", "cStd": "c11", "tests": True}},
            },
        )
        write_json(
            env_consumer / "src" / "module.json",
            {
                "targets": {
                    "gen_env": {
                        "kind": "header_only",
                        "preTasks": [
                            {
                                "name": "emit_env",
                                "tool": "probe_tool",
                                "args": ["--write", "$builddir/env/out.txt"],
                                "outputs": ["$builddir/env/out.txt"],
                            },
                            {
                                "name": "copy_env",
                                "builtin": "copy_if_different",
                                "inputs": ["$builddir/env/out.txt"],
                                "outputs": ["$builddir/env/out.copy.txt"],
                            },
                        ],
                    },
                    "probe_test": {
                        "kind": "header_only",
                        "test": {
                            "tool": "probe_tool",
                            "args": ["--check-test"],
                            "environment": ["SLATE_TOOL_SET=overridden"],
                        },
                    },
                }
            },
        )
        run_at(env_consumer, [str(builder), "build", "--target", "gen_env", "--build-dir", "out-env"], env=sub_env)
        emitted = (env_consumer / "out-env" / "env" / "out.copy.txt").read_text(encoding="utf-8")
        assert emitted == f"SET=from-tool\nLIST=first{path_sep}second{path_sep}base{path_sep}last\n", emitted
        run_at(env_consumer, [str(builder), "test", "--target", "probe_test", "--build-dir", "out-env"], env=sub_env)

        # `slate exec` without loading modules or compilers
        exec_proj = work / "exec-only"
        (exec_proj / "subdir").mkdir(parents=True)
        write_json(
            exec_proj / "broken-mod" / "module.json",
            {"kind": "header_only", "public": {"requiredIncludeDirs": ["nonexistent-sdk-dir"]}},
        )
        write_text(exec_proj / ".env", "EXEC_TAG=from-dotenv\n")
        write_json(
            exec_proj / "slate.json",
            {
                "env": ["EXEC_TAG"],
                "modules": ["broken-mod"],
                "tools": {
                    "base_probe": {
                        "program": norm(probe_exe),
                        "description": "Base probe tool",
                        "cwd": "$root/subdir",
                        "env": {"SLATE_TOOL_SET": "${env:EXEC_TAG}"},
                        "variants": [
                            {"when": {"os": host_os}, "envPrepend": {"SLATE_TOOL_LIST": ["var-os"]}},
                            {"when": {"os": "nonexistent-os"}, "env": {"SLATE_TOOL_SET": "wrong-os"}},
                        ],
                    },
                    "composed_probe": {
                        "tool": "base_probe",
                        "description": "Composed probe tool",
                        "envAppend": {"SLATE_TOOL_LIST": ["composed-tail"]},
                    },
                    "pipeline_steps": {
                        "description": "Multi-step fs + probe pipeline",
                        "steps": [
                            {
                                "program": norm(builder),
                                "args": ["fs", "write", "$root/subdir/step.txt", "step-ok"],
                            },
                            {
                                "tool": "base_probe",
                                "args": ["--write", "$root/subdir/probe.out"],
                            },
                        ],
                    },
                    "cycle_a": {"tool": "cycle_b"},
                    "cycle_b": {"tool": "cycle_a"},
                },
            },
        )
        list_out = run_at(work, [str(builder), "exec", "--root", str(exec_proj), "--list"]).stdout
        assert "base_probe  Base probe tool" in list_out
        assert "composed_probe  Composed probe tool" in list_out
        comp_out = run_at(work, [str(builder), "exec", "--root", str(exec_proj), "composed_probe"]).stdout
        assert comp_out == f"SET=from-dotenv|LIST=var-os{path_sep}composed-tail|UNSET=<unset>|CLEAN=<unset>\n", comp_out
        run_at(work, [str(builder), "exec", "--root", str(exec_proj), "pipeline_steps"])
        assert (exec_proj / "subdir" / "step.txt").read_text(encoding="utf-8") == "step-ok"
        assert (exec_proj / "subdir" / "probe.out").read_text(encoding="utf-8") == "SET=from-dotenv\nLIST=var-os\n"
        run_at(work, [str(builder), "exec", "--root", str(exec_proj), "cycle_a"], expect_fail="tool reference cycle")
        run_at(
            work,
            [str(builder), "exec", "--root", str(exec_proj), "pipeline_steps", "--", "extra"],
            expect_fail="not supported on multi-step tools",
        )

        # `slate clean` and `slate clean --all`
        assert probe_exe.is_file()
        run_at(env_proj, [str(builder), "clean", "--build-dir", "probe-build"])
        assert not probe_exe.exists() and (env_proj / "probe-build" / "build.ninja").is_file()
        run_at(env_proj, [str(builder), "clean", "--all", "--build-dir", "probe-build"])
        assert not (env_proj / "probe-build").exists()
        run_at(
            env_proj,
            [str(builder), "clean", "--root", str(env_proj), "--build-dir", "."],
            expect_fail="refusing to clean the project root",
        )

        # `slate tool list`
        tool_out = run_at(work, [str(builder), "tool", "list"]).stdout
        assert "targets" in tool_out

        # ---- 14. Optional feature profiles stay orthogonal to config ----
        features_proj = work / "features"
        write_json(features_proj / "config" / "native.json", native_cfg)
        write_text(features_proj / ".env", f"SLATE_TEST_CC={norm(cc)}\n")
        write_text(features_proj / "modules" / "core" / "core.c", "int core_value(void) { return 1; }\n")
        write_text(features_proj / "modules" / "core" / "svg.c", "int svg_value(void) { return 2; }\n")
        write_json(
            features_proj / "modules" / "core" / "module.json",
            {
                "targets": {
                    "core": {
                        "kind": "static",
                        "sources": {"files": ["core.c"]},
                        "public": {"includeDirs": ["."]},
                    },
                    "svg_part": {
                        "kind": "static",
                        "when": {"features": ["svg"]},
                        "sources": {"files": ["svg.c"]},
                        "private": {"deps": ["core"]},
                    },
                    "both_parts": {
                        "kind": "static",
                        "when": {"features": ["svg", "vulkan"]},
                        "sources": {"files": ["svg.c"]},
                        "private": {"deps": ["svg_part"]},
                    },
                }
            },
        )
        write_json(
            features_proj / "slate.json",
            {
                "include": ["config/native.json"],
                "modules": ["modules/core"],
                "defaultPreset": "plain",
                "presets": {
                    "base": {"hidden": True, "config": "release"},
                    "abstract": {"options": {}},
                    "broken-chain": {"inherits": "missing", "config": "release"},
                    "plain": {"inherits": "base"},
                    "svg": {"inherits": "plain", "features": ["svg"]},
                    "svg-vulkan": {"inherits": "svg", "features": ["vulkan"]},
                    "bad-shape": {"inherits": "plain", "features": "svg"},
                    "bad-name": {"inherits": "plain", "features": ["not a feature"]},
                },
            },
        )

        def graph_names(preset: str) -> set[str]:
            out = run_at(
                features_proj, [str(builder), "graph", "--preset", preset, "--format", "json"]
            ).stdout
            return {target["name"] for target in json.loads(out)["targets"]}

        assert graph_names("plain") == {"core"}
        assert graph_names("svg") == {"core", "svg_part"}
        assert graph_names("svg-vulkan") == {"core", "svg_part", "both_parts"}
        run_at(
            features_proj,
            [str(builder), "graph", "--preset", "bad-shape"],
            expect_fail="expected an array",
        )
        run_at(
            features_proj,
            [str(builder), "graph", "--preset", "bad-name"],
            expect_fail="invalid feature",
        )
        assert "features: svg, vulkan" in run_at(
            features_proj, [str(builder), "doctor", "--preset", "svg-vulkan"]
        ).stdout
        # Hidden presets remain inheritable but are not directly selectable.
        run_at(
            features_proj,
            [str(builder), "graph", "--preset", "base"],
            expect_fail="is hidden and cannot be selected",
        )
        unknown = run_at(
            features_proj,
            [str(builder), "graph", "--preset", "absent"],
            expect_fail="available presets:",
        )
        suggestions = set(unknown.stderr.partition("available presets: ")[2].strip().split(", "))
        assert {"plain", "svg", "svg-vulkan"} <= suggestions
        assert {"base", "abstract", "broken-chain"}.isdisjoint(suggestions)

        for required in (["svg", "not a feature"], ["not a feature", "svg"]):
            write_json(
                features_proj / "modules" / "core" / "module.json",
                {"name": "malformed", "kind": "header_only", "when": {"features": required}},
            )
            run_at(
                features_proj,
                [str(builder), "graph", "--preset", "plain"],
                expect_fail="invalid feature 'not a feature'",
            )

        print("ALL SLATE NATIVE QUALIFICATION TESTS PASSED!")
        return 0
    finally:
        if temp_ctx is not None:
            temp_ctx.cleanup()


if __name__ == "__main__":
    sys.exit(main())
