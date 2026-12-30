#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
消防融合通信 Windows 版防撤回补丁
原理：在 Electron 主进程 main.js 的 le()（native 回调 JSON 唯一解析入口）
注入 isCanceled 中和逻辑，恢复被撤回消息的原文并追加「（这是被撤回）」。
用法：
  直接双击 exe（无参数）：
    - 若 exe 放在融合通信安装目录下，自动检测并打补丁，返回适配成功提示
    - 否则提供「文件夹选择窗口 / 手动输入安装目录」进行适配
  python patch.py apply [安装目录|app.asar]   打补丁（自动备份原 app.asar）
  python patch.py restore [安装目录|app.asar] 从备份还原
  python patch.py status [安装目录|app.asar]  查看补丁状态
  python patch.py verify [安装目录|app.asar]  校验补丁完整性
"""
import json
import os
import shutil
import struct
import sys
import time

DEFAULT_INSTALL_DIR = r"D:\software\XFRHTX"
DEFAULT_ASAR = os.path.join(DEFAULT_INSTALL_DIR, "resources", "app.asar")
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


# ---------- 安装目录自动检测 / 手动选择 ----------

def exe_dir():
    """exe 所在目录（源码运行时为 patch.py 所在目录）"""
    if getattr(sys, "frozen", False):
        return os.path.dirname(os.path.abspath(sys.executable))
    return os.path.dirname(os.path.abspath(__file__))


def asar_from_install_dir(path):
    """接受安装目录或 app.asar 文件，返回 (asar_path, install_dir)；无法识别返回 (None, 规范化路径)"""
    p = os.path.abspath(os.path.expanduser(str(path).strip().strip('"').strip("'")))
    if os.path.isdir(p):
        return os.path.join(p, "resources", "app.asar"), p
    if os.path.isfile(p) and os.path.basename(p).lower() == "app.asar":
        return p, os.path.dirname(os.path.dirname(p))
    return None, p


def probe_asar(asar):
    """校验 app.asar 是否是可适配的融合通信版本，返回 (ok, 说明)"""
    if not os.path.isfile(asar):
        return False, "未找到 " + asar
    try:
        with open(asar, "rb") as f:
            hdr, base, _ = read_asar_header(f)
            main = read_main_js(f, hdr, base)
    except Exception as e:
        return False, "app.asar 解析失败：%s" % e
    patched = MARK.encode() in main
    if not patched and main.count(ANCHOR.encode()) != 1:
        return False, "app.asar 版本不匹配（未找到 le() 锚点，可能不是融合通信 8.4.4）"
    return True, "已打补丁" if patched else "待打补丁"


def auto_detect():
    """仅检测 exe 所在目录，返回 (asar, install_dir, 来源, 状态)；未命中返回 None"""
    d = exe_dir()
    asar, install = asar_from_install_dir(d)
    if not asar or not os.path.isfile(asar):
        return None
    ok, info = probe_asar(asar)
    if ok:
        return asar, install, "exe 所在目录", info
    print("  [!] exe 所在目录命中但不可适配：%s" % info)
    return None


def pick_directory_gui():
    """弹出 Windows 原生文件夹选择框（shell32，无第三方依赖）；取消/失败返回 None"""
    try:
        import ctypes
        from ctypes import wintypes

        class BROWSEINFOW(ctypes.Structure):
            _fields_ = [
                ("hwndOwner", wintypes.HWND),
                ("pidlRoot", ctypes.c_void_p),
                ("pszDisplayName", ctypes.c_wchar * 260),
                ("lpszTitle", ctypes.c_wchar_p),
                ("ulFlags", wintypes.UINT),
                ("lpfn", ctypes.c_void_p),
                ("lParam", wintypes.LPARAM),
                ("iImage", ctypes.c_int),
            ]

        shell32 = ctypes.windll.shell32
        ole32 = ctypes.windll.ole32
        shell32.SHBrowseForFolderW.argtypes = [ctypes.POINTER(BROWSEINFOW)]
        shell32.SHBrowseForFolderW.restype = ctypes.c_void_p
        shell32.SHGetPathFromIDListW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p]
        shell32.SHGetPathFromIDListW.restype = wintypes.BOOL
        ole32.CoTaskMemFree.argtypes = [ctypes.c_void_p]
        ole32.CoTaskMemFree.restype = None

        bi = BROWSEINFOW()
        bi.lpszTitle = "选择融合通信安装目录（其下应包含 resources\\app.asar）"
        # BIF_RETURNONLYFSDIRS | BIF_EDITBOX | BIF_NEWDIALOGSTYLE | BIF_NONEWFOLDERBUTTON
        bi.ulFlags = 0x0001 | 0x0010 | 0x0040 | 0x0200

        ole32.CoInitialize(None)
        try:
            pidl = shell32.SHBrowseForFolderW(ctypes.byref(bi))
            if not pidl:
                return None
            buf = ctypes.create_unicode_buffer(260)
            ok = shell32.SHGetPathFromIDListW(pidl, buf)
            ole32.CoTaskMemFree(pidl)
            return buf.value if ok else None
        finally:
            ole32.CoUninitialize()
    except Exception:
        return None


def interactive_choose_dir():
    """返回用户选择的原始路径字符串，取消/退出返回 None"""
    print("")
    print("[!] 未自动找到融合通信安装目录，请手动指定：")
    print("  1) 打开文件夹选择窗口选择安装目录")
    print("  2) 手动输入安装目录（可直接把文件夹拖进此窗口）")
    print("  3) 使用默认目录 " + DEFAULT_INSTALL_DIR)
    print("  4) 退出")
    while True:
        try:
            choice = input("请选择 [1/2/3/4]，默认 1：").strip()
        except (EOFError, KeyboardInterrupt):
            return None
        if choice in ("", "1"):
            d = pick_directory_gui()
            if d:
                return d
            print("  [!] 文件夹选择窗口不可用或未选择，请改用手动输入。")
            continue
        if choice == "2":
            try:
                v = input("请输入融合通信安装目录（例如 D:\\software\\XFRHTX）：").strip()
            except (EOFError, KeyboardInterrupt):
                return None
            return v or None
        if choice == "3":
            return DEFAULT_INSTALL_DIR
        if choice in ("4", "q", "Q"):
            return None
        print("  [!] 输入无效，请输入 1、2、3 或 4。")


def print_success(asar, install_dir):
    print("")
    print("=" * 60)
    print("[SUCCESS] 适配成功！融合通信防撤回补丁已生效就绪。")
    print("  安装目录 : " + install_dir)
    print("  补丁文件 : " + asar)
    print("  补丁状态 : 已应用并通过完整性校验")
    print("  现在可以启动融合通信，被撤回消息将显示原文并带「（这是被撤回）」标记。")
    print("=" * 60)


def run_adapt(asar, install_dir):
    ok, info = probe_asar(asar)
    if not ok:
        print("[FAIL] 适配失败：" + info)
        return 1
    code = do_apply(asar)
    if code != 0:
        return code
    code = do_verify(asar)
    if code != 0:
        print("[FAIL] 补丁完整性校验失败")
        return 1
    print_success(asar, install_dir)
    return 0


def interactive_main():
    print("=" * 60)
    print("  消防融合通信 Windows 防撤回补丁 1.0.1")
    print("=" * 60)
    print("[*] 自动检测 exe 所在目录：" + exe_dir())
    hit = auto_detect()
    if hit:
        asar, install, label, info = hit
        print("  [OK] %s：%s（%s）" % (label, install, info))
        return run_adapt(asar, install)
    print("  [-] exe 不在融合通信安装目录下，或未检测到可用的 app.asar。")

    while True:
        raw = interactive_choose_dir()
        if raw is None:
            print("[i] 已退出，未做任何修改。")
            return 1
        asar, install = asar_from_install_dir(raw)
        if not asar:
            print("[FAIL] 路径无效：%s" % raw)
            print("       请指定包含 resources\\app.asar 的安装目录，或直接指定 app.asar 文件。")
            continue
        ok, info = probe_asar(asar)
        if not ok:
            print("[FAIL] 适配失败：%s" % info)
            print("       目录：%s" % install)
            continue
        return run_adapt(asar, install)


def resolve_target(arg):
    """把命令行参数解析为 asar 路径；未传参时按自动检测顺序"""
    if arg:
        asar, install = asar_from_install_dir(arg)
        if not asar:
            raise RuntimeError("invalid path: " + arg)
        return asar
    hit = auto_detect()
    if hit:
        return hit[0]
    return DEFAULT_ASAR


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
    args = sys.argv[1:]
    cmd = args[0] if args else "interactive"
    code = 0
    try:
        if cmd == "interactive":
            code = interactive_main()
        else:
            asar = resolve_target(args[1] if len(args) > 1 else None)
            if cmd == "apply":
                code = run_adapt(asar, os.path.dirname(os.path.dirname(asar)))
            elif cmd == "restore":
                code = do_restore(asar)
            elif cmd == "status":
                do_status(asar)
            elif cmd == "verify":
                code = do_verify(asar)
            else:
                print("usage: NoRecall-Win-1.0.1.exe [apply|restore|status|verify] [安装目录|app.asar]")
                code = 2
    except Exception as e:
        import traceback
        print("[ERROR]", repr(e))
        traceback.print_exc()
        code = 1
    if frozen and len(args) == 0:
        try:
            input("Press Enter to exit...")
        except Exception:
            pass
    sys.exit(code)
