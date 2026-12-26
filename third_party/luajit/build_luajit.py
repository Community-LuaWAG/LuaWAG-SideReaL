"""Rebuild the pinned Win64 UCRT single-number GC64 LuaJIT with python -B."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

sys.dont_write_bytecode = True
os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RECIPE = HERE / "recipe"
ARCHIVE_NAME = "LuaJIT-24c20c94e7db195b640854619577441f9b4bc6be.tar.gz"
STOCK = "561561a3870953552989b75f17807bfb9bc4c073a1fb1155ae6c0849e6fad500"


def prepare(source, archive_path, stock):
    source.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive_path) as archive:
        for entry in archive:
            entry.name = entry.name.partition("/")[2]
            if entry.name:
                archive.extract(entry, source, filter="data")
    for name in ("iscygpty.c", "iscygpty.h"):
        (source / "src" / name).unlink(missing_ok=True)
    patches = sorted(RECIPE.glob("00[1-4]-*.patch"))
    if len(patches) != 4:
        raise ValueError("Incomplete MSYS2 recipe")
    if not stock:
        patches.append(HERE / "stage11_vec.patch")
        patches.append(HERE / "stage13_table.patch")
        patches.append(HERE / "stage14_u32.patch")
        patches.append(HERE / "stage16_f32.patch")
        patches.append(HERE / "stage17_container.patch")
    # Apply against the extracted tree even when it sits inside a Git checkout.
    patch_env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(source.parent))
    for path in patches:
        subprocess.run(["git", "apply", "--no-index"], cwd=source, env=patch_env,
                       input=path.read_bytes().replace(b"\r\n", b"\n"), check=True)
    makefile = source / "Makefile"
    makefile.write_bytes(makefile.read_bytes().replace(b"export PREFIX= /usr/local",
                                                       b"export PREFIX=/ucrt64"))
    if not stock:
        shutil.copyfile(HERE / "lj_opt_vec.dasc", source / "src/lj_opt_vec.dasc")


def build(stock, msys, archive, work):
    source = work / "luajit-src"
    prepare(source, archive, stock)
    env = dict(os.environ, MSYSTEM="UCRT64", MSYSTEM_PREFIX="/ucrt64",
               TEMP=str(msys / "tmp"), TMP=str(msys / "tmp"), TMPDIR="/tmp",
               SOURCE_DATE_EPOCH="1788788879", LC_ALL="C", TZ="UTC")
    env["PATH"] = os.pathsep.join(map(str, [msys / "ucrt64/bin", msys / "usr/bin",
                                           Path(os.environ["SystemRoot"]) / "System32"]))
    for key in ("CCACHE_DIR", "GCC_EXEC_PREFIX", "CPATH", "C_INCLUDE_PATH", "LIBRARY_PATH",
                "MAKEFLAGS", "BASH_ENV"):
        env.pop(key, None)
    command = """
set -eu
export PATH=/ucrt64/bin:/usr/bin
set -a
""" + (RECIPE / "ucrt64.conf").read_text(encoding="utf-8") + """
set +a
make clean
export XCFLAGS=-DLUAJIT_ENABLE_GC64
if [ "$1" = vector ]; then
  make -C src host/minilua.exe XCFLAGS=$XCFLAGS
  src/host/minilua.exe dynasm/dynasm.lua -o src/lj_opt_vec.h src/lj_opt_vec.dasc
fi
make -j8 amalg BUILDMODE=static XCFLAGS=$XCFLAGS
make -j8 XCFLAGS=$XCFLAGS
strip --strip-unneeded src/lua51.dll
"""
    mode = "stock" if stock else "vector"
    subprocess.run([msys / "usr/bin/bash.exe", "--noprofile", "--norc", "-c", command,
                    "build", mode], env=env, cwd=source, check=True)
    src = source / "src"
    digest = hashlib.sha256((src / "lua51.dll").read_bytes()).hexdigest()
    print(mode, digest)
    if stock:
        if digest != STOCK:
            raise ValueError("Stock DLL differs from Stage 10")
        return
    prefix = work / "luajit-prefix"
    shutil.copytree(source / "dynasm", prefix / "share/dynasm", dirs_exist_ok=True)
    for folder, names in [("bin", ["lua51.dll", "luajit.exe"]),
                          ("lib", ["libluajit-5.1.dll.a"]),
                          ("include/luajit-2.1", ["lua.h", "luaconf.h", "lualib.h", "lauxlib.h",
                                                   "luajit.h", "lua.hpp"])]:
        target = prefix / folder
        target.mkdir(parents=True, exist_ok=True)
        for name in names:
            shutil.copy2(src / name, target)


if __name__ == "__main__":
    study = ROOT / "build/day-integer/runtime-study"
    local_msys = study / "msys"
    local_work = ROOT / "build/stage11-luajit-20261225"
    local_archive = study / ARCHIVE_NAME
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify-stock", action="store_true", help="build only the MSYS2 recipe")
    parser.add_argument("--msys", type=Path, default=local_msys if local_msys.is_dir() else Path("C:/msys64"),
                        help="MSYS2 installation root")
    parser.add_argument("--work", type=Path, default=local_work if local_work.is_dir() else ROOT / "build/luajit",
                        help="directory for the source tree and installation prefix")
    parser.add_argument("--archive", type=Path, help=f"LuaJIT source archive (default: {ARCHIVE_NAME} in work)")
    args = parser.parse_args()
    archive = args.archive or (local_archive if local_archive.is_file() else args.work / ARCHIVE_NAME)
    build(args.verify_stock, args.msys.resolve(), archive, args.work.resolve())
