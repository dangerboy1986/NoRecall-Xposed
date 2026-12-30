#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""打包 Windows 防撤回补丁为单文件 exe（内嵌注入 JS，无外部依赖）"""
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PATCH = os.path.join(HERE, "patch.py")
INJECT = os.path.join(HERE, "norecall_inject.js")
BUILD = os.path.join(HERE, "_build")
OUT = os.path.join(HERE, "releases")
NAME = "NoRecall-Win-1.0.1"

OLD_FN = '''def load_inject_code():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "norecall_inject.js")
    with open(path, "r", encoding="utf-8") as f:
        code = f.read().strip()
    if MARK not in code:
        raise RuntimeError("inject script missing version marker")
    return code'''

NEW_FN = '''INJECT_CODE = {!r}


def load_inject_code():
    code = INJECT_CODE.strip()
    if MARK not in code:
        raise RuntimeError("inject script missing version marker")
    return code'''


def main():
    src = open(PATCH, "r", encoding="utf-8").read()
    inject = open(INJECT, "r", encoding="utf-8").read().strip()
    if OLD_FN not in src:
        raise RuntimeError("load_inject_code anchor not found")
    standalone = src.replace(OLD_FN, NEW_FN.format(inject), 1)
    os.makedirs(BUILD, exist_ok=True)
    os.makedirs(OUT, exist_ok=True)
    entry = os.path.join(BUILD, "standalone_patch.py")
    with open(entry, "w", encoding="utf-8", newline="\n") as f:
        f.write(standalone)

    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--onefile", "--console", "--clean", "--noconfirm",
        "--distpath", os.path.join(BUILD, "dist"),
        "--workpath", os.path.join(BUILD, "work"),
        "--specpath", BUILD,
        "--name", NAME,
        entry,
    ]
    print("[*] building", NAME, "...")
    subprocess.check_call(cmd)
    exe = os.path.join(BUILD, "dist", NAME + ".exe")
    dst = os.path.join(OUT, NAME + ".exe")
    shutil.copyfile(exe, dst)
    print("[OK]", dst, os.path.getsize(dst), "bytes")


if __name__ == "__main__":
    main()
