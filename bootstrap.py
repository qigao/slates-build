#!/usr/bin/env python3
"""Zero-CMake cold bootstrap for Slate: generates a minimal build.ninja and runs Ninja.

Normal development and CI use an existing Slate binary (`slate build`).
Use this script only when bootstrapping Slate on a brand-new OS/architecture
with no prebuilt Slate CLI available.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path


def load_dotenv(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    if not path.is_file():
        return values
    for raw in path.read_text(encoding="utf-8-sig").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip()
        v = v.strip()
        if len(v) >= 2 and v[0] == v[-1] and v[0] in ("'", '"'):
            v = v[1:-1]
        values[k] = v
    return values


def ninja_escape(s: str) -> str:
    return s.replace("$", "$$").replace(":", "$:").replace(" ", "$ ")


def main() -> int:
    parser = argparse.ArgumentParser(description="Cold bootstrap Slate via direct Ninja generation")
    parser.add_argument("--build-dir", default="out/bootstrap", help="Bootstrap output directory")
    parser.add_argument("--cc", default="", help="C compiler path")
    ns = parser.parse_args()

    root = Path(__file__).resolve().parent
    dotenv = load_dotenv(root / ".env")

    def env_req(key: str) -> str:
        val = os.environ.get(key) or dotenv.get(key)
        if not val:
            raise SystemExit(f"bootstrap.py: missing required environment variable {key}")
        return str((root / val).resolve()).replace("\\", "/")

    salts_base = env_req("SALTS_BASE_ROOT")
    salts_utils = env_req("SALTS_UTILS_ROOT")
    cmeta = env_req("CMETA_ROOT")

    slate_meta = json.loads((root / "slate.json").read_text(encoding="utf-8"))
    version = slate_meta["version"]
    mod_meta = json.loads((root / "src" / "module.json").read_text(encoding="utf-8"))
    sources = mod_meta["sources"]["files"]

    sysname = platform.system().lower()
    is_win = sysname == "windows"
    is_mac = sysname == "darwin"

    cc = ns.cc or os.environ.get("CC") or ""
    if not cc and is_win:
        mingw = os.environ.get("LLVM_MINGW_ROOT") or dotenv.get("LLVM_MINGW_ROOT") or ""
        if mingw:
            machine = platform.machine().lower()
            arch = {
                "amd64": "x86_64",
                "x86_64": "x86_64",
                "arm64": "aarch64",
                "aarch64": "aarch64",
                "x86": "i686",
            }.get(machine)
            if not arch:
                raise SystemExit(f"bootstrap.py: unsupported Windows host {machine} (set --cc or CC)")
            cc = str((root / mingw / "bin" / f"{arch}-w64-mingw32-clang.exe").resolve())
    if not cc:
        cc = shutil.which("clang") or shutil.which("gcc") or ""
    if not cc:
        raise SystemExit("bootstrap.py: could not locate C compiler (set --cc or CC)")
    cc = cc.replace("\\", "/")

    bdir = (root / ns.build_dir).resolve()
    gen_dir = bdir / "generated"
    obj_dir = bdir / "obj"
    bin_dir = bdir / "bin"
    tpl_dir = bdir / "share" / "slates"
    for d in (gen_dir, obj_dir, bin_dir, tpl_dir):
        d.mkdir(parents=True, exist_ok=True)

    (gen_dir / "template_paths.h").write_text(
        "#ifndef SLATE_TEMPLATE_PATHS_H\n"
        "#define SLATE_TEMPLATE_PATHS_H\n"
        '#define PROJECT_TEMPLATE_DIR "build/templates"\n'
        '#define BUILD_TEMPLATE_DIR "share/slates"\n'
        '#define INSTALLED_TEMPLATE_PATH "../share/slates"\n'
        "#endif\n",
        encoding="utf-8",
    )
    for f in (root / "share" / "slates").iterdir():
        if f.is_file():
            shutil.copy2(f, tpl_dir / f.name)

    includes = [
        str(gen_dir).replace("\\", "/"),
        f"{salts_base}/include",
        f"{salts_utils}/include",
        f"{salts_utils}/include/mustache",
        f"{salts_utils}/include/jinja",
        f"{cmeta}/include",
    ]
    inc_flags = " ".join(f'-I"{i}"' for i in includes)
    cflags = (
        f'-std=c11 -O2 -Wall -Wextra -Wpedantic '
        f'-DSLATE_NAME=\\"slate\\" -DSLATE_VERSION=\\"{version}\\" {inc_flags}'
    )

    if is_win:
        libs = [
            f'"{salts_base}/lib/libcmd_parser.a"',
            f'"{salts_base}/lib/libdotenv_parser.a"',
            f'"{salts_base}/lib/libjson_parser.a"',
            f'"{salts_base}/lib/libxml_parser.a"',
            f'"{salts_base}/lib/libquery_vm.a"',
            f'"{salts_utils}/lib/libmustache.a"',
            f'"{salts_utils}/lib/libjinja.dll.a"',
            f'"{cmeta}/lib/libcmeta_cmeta.a"',
            f'"{salts_base}/lib/libsalts.dll.a"',
            "-lshell32",
        ]
        rpath = ""
        exe_out = str((bin_dir / "slate.exe").resolve()).replace("\\", "/")
        for dll in (
            Path(salts_base) / "bin" / "libsalts.dll",
            Path(salts_base) / "bin" / "libunicode.dll",
            Path(salts_utils) / "bin" / "libjinja.dll",
        ):
            shutil.copy2(dll, bin_dir / dll.name)
    elif is_mac:
        libs = [
            f'"{salts_base}/lib/libcmd_parser.a"',
            f'"{salts_base}/lib/libdotenv_parser.a"',
            f'"{salts_base}/lib/libjson_parser.a"',
            f'"{salts_base}/lib/libxml_parser.a"',
            f'"{salts_base}/lib/libquery_vm.a"',
            f'"{salts_utils}/lib/libmustache.a"',
            f'"{salts_utils}/lib/libjinja.dylib"',
            f'"{salts_base}/lib/libunicode.dylib"',
            f'"{cmeta}/lib/libcmeta_cmeta.a"',
            f'"{salts_base}/lib/libsalts.dylib"',
        ]
        rpath = f'-Wl,-rpath,@loader_path/../lib -Wl,-rpath,"{salts_base}/lib" -Wl,-rpath,"{salts_utils}/lib"'
        exe_out = str((bin_dir / "slate").resolve()).replace("\\", "/")
    else:
        libs = [
            f'"{salts_base}/lib/libcmd_parser.a"',
            f'"{salts_base}/lib/libdotenv_parser.a"',
            f'"{salts_base}/lib/libjson_parser.a"',
            f'"{salts_base}/lib/libxml_parser.a"',
            f'"{salts_base}/lib/libquery_vm.a"',
            f'"{salts_utils}/lib/libmustache.a"',
            f'"{salts_utils}/lib/libjinja.so"',
            f'"{salts_base}/lib/libunicode.so"',
            f'"{cmeta}/lib/libcmeta_cmeta.a"',
            f'"{salts_base}/lib/libsalts.so"',
        ]
        rpath = f"'-Wl,-rpath,$$ORIGIN/../lib' -Wl,-rpath,\"{salts_base}/lib\" -Wl,-rpath,\"{salts_utils}/lib\""
        exe_out = str((bin_dir / "slate").resolve()).replace("\\", "/")

    lines = [
        "ninja_required_version = 1.10",
        "rule cc",
        f'  command = "{cc}" {cflags} -MMD -MF $out.d -c $in -o $out',
        "  depfile = $out.d",
        "  deps = gcc",
        "rule link",
        f'  command = "{cc}" {rpath} -o $out $in ' + " ".join(libs),
    ]
    objs: list[str] = []
    for src in sources:
        src_abs = str((root / "src" / src).resolve()).replace("\\", "/")
        obj_abs = str((obj_dir / (src + ".o")).resolve()).replace("\\", "/")
        objs.append(obj_abs)
        lines.append(f"build {ninja_escape(obj_abs)}: cc {ninja_escape(src_abs)}")
    lines.append(
        f"build {ninja_escape(exe_out)}: link "
        + " ".join(ninja_escape(o) for o in objs)
    )
    lines.append(f"default {ninja_escape(exe_out)}")
    (bdir / "build.ninja").write_text("\n".join(lines) + "\n", encoding="utf-8")

    subprocess.run(["ninja", "-C", str(bdir)], check=True)
    print(f"Bootstrapped {exe_out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
