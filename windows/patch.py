#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
消防融合通信 Windows 版防撤回补丁
原理：在 Electron 主进程 main.js 的 le()（native 回调 JSON 唯一解析入口）
注入 isCanceled 中和逻辑，恢复被撤回消息的原文并追加「（这是被撤回）」。
用法：
  python patch.py apply    打补丁（自动备份原 app.asar）
  python patch.py restore  从备份还原
  python patch.py status   查看补丁状态
  python patch.py verify   校验补丁完整性
"""
import json
import os
import shutil
import struct
import sys
import time

DEFAULT_ASAR = r"D:\software\XFRHTX\resources\app.asar"
BACKUP_SUFFIX = ".norecall.bak"
TMP_SUFFIX = ".norecall.tmp"
MARK = "/*__NORECALL_WIN_PATCH_V1__*/"
ANCHOR = 'function le(e){if("string"!==typeof e)return e;try{return JSON.parse(e)}catch{return e}}'
REPLACEMENT = (
    'function le(e){if("string"!==typeof e)return e;'
    'try{var __nr_r=JSON.parse(e);'
    'if(e.indexOf("isCanceled")>=0)__nrNeutralize(__nr_r,0);'
    'return __nr_r;}catch{return e}}'
)


def load_inject_code():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "norecall_inject.js")
    with open(path, "r", encoding="utf-8") as f:
        code = f.read().strip()
    if MARK not in code:
        raise RuntimeError("inject script missing version marker")
    return code


def read_asar_header(f):
    f.seek(0)
    a, b, c, d = struct.unpack("<IIII", f.read(16))
    if a != 4 or c != b - 4 or d > c - 4:
        raise RuntimeError("unexpected asar header: %r" % ((a, b, c, d),))
    json_bytes = f.read(d)
    hdr = json.loads(json_bytes.decode("utf-8"))
    base = 12 + c
    return hdr, base, (a, b, c, d)


def build_asar_header(hdr):
    json_bytes = json.dumps(hdr, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    jlen = len(json_bytes)
    c = 4 + jlen
    c += (-c) % 4
    b = c + 4
    return struct.pack("<IIII", 4, b, c, jlen) + json_bytes + b"\x00" * (c - 4 - jlen)


def read_main_js(f, hdr, base):
    node = hdr["files"]["main.js"]
    off = int(node["offset"])
    size = int(node["size"])
    f.seek(base + off)
    return f.read(size)


def collect_files(hdr):
    """返回 [(node, path)] 的所有文件叶子节点（按原 offset 排序）"""
    leaves = []
    def walk(node, path=""):
        files = node.get("files")
        if not files:
            return
        for name, child in files.items():
            p = path + "/" + name
            if "files" in child:
                walk(child, p)
            elif "offset" in child and "size" in child:
                leaves.append((child, p))
    walk(hdr)
    return leaves


def rebuild_asar(src_path, dst_path, hdr, base, replacements):
    """按标准 asar 格式全量重建，replacements: {path: bytes}"""
    leaves = sorted(collect_files(hdr), key=lambda x: int(x[0]["offset"]))
    with open(src_path, "rb") as f:
        blobs = []
        for node, p in leaves:
            data = replacements.get(p)
            if data is None:
                f.seek(base + int(node["offset"]))
                data = f.read(int(node["size"]))
            blobs.append((node, p, data))
    # 先分配 offset，再构造 header（offset 位数可能影响长度，迭代收敛）
    def assign_offsets(header_len):
        cur = 0
        items = []
        for node, p, data in blobs:
            node["offset"] = str(cur)
            node["size"] = len(data)
            items.append((p, data, header_len + cur))
            cur += len(data)
        return items, cur
    # 先估一次 header 长度，再迭代到稳定
    header_len = 12 + 1586744
    for _ in range(6):
        items, total = assign_offsets(header_len)
        new_header = build_asar_header(hdr)
        if len(new_header) == header_len:
            break
        header_len = len(new_header)
    else:
        raise RuntimeError("asar header size did not converge")
    with open(dst_path, "wb") as out:
        out.write(new_header)
        for p, data, expected in items:
            assert out.tell() == expected, "offset mismatch at " + p
            out.write(data)
    return total


def check_running():
    try:
        import subprocess
        out = subprocess.check_output(
            ["tasklist", "/fi", "imagename eq XFRHTX.exe", "/fo", "csv"],
            stderr=subprocess.DEVNULL, text=True, errors="ignore"
        )
        if "XFRHTX.exe" in out:
            print("[!] 检测到 XFRHTX.exe 正在运行，请先关闭融合通信再打补丁。")
            return False
    except Exception:
        pass
    return True


def do_status(asar):
    bak = asar + BACKUP_SUFFIX
    print("asar :", asar, ("%d bytes" % os.path.getsize(asar)) if os.path.exists(asar) else "MISSING")
    print("bak  :", bak, ("%d bytes" % os.path.getsize(bak)) if os.path.exists(bak) else "MISSING")
    if not os.path.exists(asar):
        return
    with open(asar, "rb") as f:
        hdr, base, _ = read_asar_header(f)
        main = read_main_js(f, hdr, base)
    print("main.js:", len(main), "bytes, offset", hdr["files"]["main.js"]["offset"])
    print("patched:", MARK.encode() in main)
    if MARK.encode() in main:
        idx = main.find(b"NEUTRALIZED #")
        print("marker :", "OK" if idx >= 0 else "UNEXPECTED")


def do_apply(asar):
    if not os.path.exists(asar):
        raise RuntimeError("asar not found: " + asar)
    if not check_running():
        return 1
    bak = asar + BACKUP_SUFFIX
    with open(asar, "rb") as f:
        hdr, base, _ = read_asar_header(f)
        main = read_main_js(f, hdr, base)
    if MARK.encode() in main:
        print("[i] 已经打过补丁，无需重复操作。")
        return 0
    if main.count(ANCHOR.encode()) != 1:
        raise RuntimeError("anchor not found or ambiguous in main.js")
    if not os.path.exists(bak):
        print("[*] 备份原 app.asar ...")
        shutil.copyfile(asar, bak)
        try:
            shutil.copystat(asar, bak)
        except OSError:
            pass
    else:
        print("[i] 保留已有备份:", bak)

    inject = load_inject_code()
    new_main = main.replace(ANCHOR.encode(), (inject + "\n" + REPLACEMENT).encode("utf-8"), 1)

    tmp = asar + TMP_SUFFIX
    t0 = time.time()
    try:
        rebuild_asar(asar, tmp, hdr, base, {"/main.js": new_main})
        os.replace(tmp, asar)
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)
    print("[OK] 补丁完成，耗时 %.1fs" % (time.time() - t0))
    print("     main.js: %d -> %d bytes" % (len(main), len(new_main)))
    print("     备份   :", bak)
    return 0


def do_restore(asar):
    bak = asar + BACKUP_SUFFIX
    if not os.path.exists(bak):
        raise RuntimeError("backup not found: " + bak)
    if not check_running():
        return 1
    shutil.copyfile(bak, asar)
    print("[OK] 已从备份还原:", bak)
    return 0


def do_verify(asar):
    with open(asar, "rb") as f:
        hdr, base, _ = read_asar_header(f)
        main = read_main_js(f, hdr, base)
    ok = (MARK.encode() in main and b"__nrNeutralize" in main and REPLACEMENT.encode() in main)
    print("[%s] asar header & main.js 校验" % ("OK" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    if os.name == "nt":
        try:
            import ctypes
            ctypes.windll.kernel32.SetConsoleOutputCP(65001)
        except Exception:
            pass
    for _s in (sys.stdout, sys.stderr):
        try:
            _s.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
    frozen = bool(getattr(sys, "frozen", False))
    cmd = sys.argv[1] if len(sys.argv) > 1 else ("apply" if frozen else "status")
    asar = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_ASAR
    code = 0
    try:
        if cmd == "apply":
            code = do_apply(asar)
        elif cmd == "restore":
            code = do_restore(asar)
        elif cmd == "status":
            do_status(asar)
        elif cmd == "verify":
            code = do_verify(asar)
        else:
            print("usage: NoRecall-Win-1.0.1.exe [apply|restore|status|verify] [asar_path]")
            code = 2
    except Exception as e:
        import traceback
        print("[ERROR]", repr(e))
        traceback.print_exc()
        code = 1
    if frozen and len(sys.argv) == 1:
        try:
            input("Press Enter to exit...")
        except Exception:
            pass
    sys.exit(code)
