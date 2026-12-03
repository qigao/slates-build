#!/usr/bin/env python3
"""Configure Ninja's cold build from the project manifests and installed SDKs."""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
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


def write_if_changed(path: Path, content: str) -> None:
    data = content.encode("utf-8")
    if not path.exists() or path.read_bytes() != data:
        path.write_bytes(data)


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
            raise SystemExit(f"missing required environment variable {key}")
        return str((root / val).resolve()).replace("\\", "/")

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
                raise SystemExit(f"unsupported Windows host {machine} (set --cc or CC)")
            cc = str((root / mingw / "bin" / f"{arch}-w64-mingw32-clang.exe").resolve())
    if not cc:
        cc = shutil.which("clang") or shutil.which("gcc") or ""
    if not cc:
        raise SystemExit("could not locate C compiler (set --cc or CC)")
    cc = cc.replace("\\", "/")

    bdir = (root / ns.build_dir).resolve()
    gen_dir = bdir / "generated"
    obj_dir = bdir / "obj"
    bin_dir = bdir / "bin"
    tpl_dir = bdir / "share" / "slates"
    ninja_dir = bdir / "ninja"
    for d in (gen_dir, ninja_dir):
        d.mkdir(parents=True, exist_ok=True)

    template = (root / "src/template_paths.h.mustache").read_text(encoding="utf-8")
    paths = json.loads((root / "src/template_paths.json").read_text(encoding="utf-8"))
    for key, value in paths.items():
        template = template.replace("{{" + key + "}}", value)
    header = gen_dir / "template_paths.h"
    write_if_changed(header, template)

    # The cold build consumes the same installed packages as the self-host.
    packages = {}
    for entry in slate_meta["libraries"]:
        filename = re.sub(r"\$\{envPath:(\w+)\}", lambda m: env_req(m[1]), entry)
        manifest = root / filename
        package = json.loads(manifest.read_text(encoding="utf-8-sig"))
        packages[package["name"]] = (manifest.parent, package)

    includes = [gen_dir.as_posix()]
    libs = []
    link_inputs = []
    runtime = {}
    flags = []
    for name in mod_meta["private"]["deps"]:
        directory, package = packages[name]
        usage = package["public"]
        includes.extend((directory / inc).resolve().as_posix() for inc in usage["includeDirs"])
        flags.extend(usage["flags"])
        for key, value in usage["defines"].items():
            flags.append(f"-D{key}" if value is None else f"-D{key}={value}")
        libs.extend(f'-L"{(directory / d).resolve().as_posix()}"' for d in usage["libDirs"])
        for lib in usage["libs"]:
            if "/" in lib or "\\" in lib:
                filename = (directory / lib).resolve().as_posix()
                libs.append(f'"{filename}"')
                link_inputs.append(ninja_escape(filename))
            else:
                libs.append(lib if lib.startswith("-") else f"-l{lib}")
        libs.extend(usage["linkFlags"])
        for item in package["runtimeBins"]:
            source = directory / item
            previous = runtime.setdefault(source.name, source)
            if previous.resolve() != source.resolve():
                raise SystemExit(f"conflicting runtime files {previous} and {source}")
    inc_flags = " ".join(f'-I"{i}"' for i in dict.fromkeys(includes))
    cflags = (
        f'-std=c11 -O2 -Wall -Wextra -Wpedantic '
        f'-DSLATE_NAME=\\"slate\\" -DSLATE_VERSION=\\"{version}\\" {inc_flags} '
        + " ".join(flags)
    )

    runtime_dir = bin_dir if is_win else bdir / "lib"
    if is_win:
        libs.append("-lshell32")
        rpath = ""
    elif is_mac:
        rpath = "-Wl,-rpath,@loader_path/../lib"
    else:
        rpath = "'-Wl,-rpath,$$ORIGIN/../lib'"
    exe_out = (bin_dir / ("slate.exe" if is_win else "slate")).as_posix()

    lines = [
        "ninja_required_version = 1.10",
        "rule cc",
        f'  command = "{cc}" {cflags} -MMD -MF $out.d -c $in -o $out',
        "  depfile = $out.d",
        "  deps = gcc",
        "rule link",
        f'  command = "{cc}" {rpath} -o $out $in ' + " ".join(libs),
        "rule copy",
        f'  command = "{sys.executable}" -c "import shutil,sys; shutil.copy2(sys.argv[1],sys.argv[2])" $in $out',
        "  description = Stage $out",
    ]
    objs: list[str] = []
    for src in sources:
        src_abs = str((root / "src" / src).resolve()).replace("\\", "/")
        obj_abs = str((obj_dir / (src + ".o")).resolve()).replace("\\", "/")
        objs.append(obj_abs)
        lines.append(f"build {ninja_escape(obj_abs)}: cc {ninja_escape(src_abs)} | {ninja_escape(header.as_posix())}")
    lines.append(
        f"build {ninja_escape(exe_out)}: link "
        + " ".join(ninja_escape(o) for o in objs)
        + " | " + " ".join(dict.fromkeys(link_inputs))
    )
    outputs = [ninja_escape(exe_out)]
    for directory, files in ((runtime_dir, runtime.values()),
                             (tpl_dir, (p for p in (root / "share/slates").iterdir()
                                        if p.is_file()))):
        for source in sorted(files):
            target = ninja_escape((directory / source.name).as_posix())
            lines.append(f"build {target}: copy {ninja_escape(source.as_posix())}")
            outputs.append(target)
    lines.append("default " + " ".join(outputs))
    write_if_changed(ninja_dir / "build.ninja", "\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
