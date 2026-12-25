#!/usr/bin/env python3
"""
deploy_sd.py — Cross-platform (Windows & WSL) 3DS SD card deployment helper.

Creates a one-time full backup of the Nintendo 3DS SD card (into gitignored
`dumps/sd_backup/` by default) before making changes, copies built Project
Bifröst binaries with SHA-256 verification, checks whether
`<SD>/luma/sysmodules/TwlBg.cxi` has RTCom enabled, and safely ejects the card
when finished.

Usage:
  python3 tools/deploy_sd.py                    # Backup (if needed), deploy, & eject
  python3 tools/deploy_sd.py --sd I:/           # Specify SD card root explicitly
  python3 tools/deploy_sd.py --build            # Run `make all` before deploying
  python3 tools/deploy_sd.py --backup-dir DIR   # Custom backup destination
  python3 tools/deploy_sd.py --skip-backup      # Skip initial SD card backup
  python3 tools/deploy_sd.py --force-backup     # Re-create backup even if present
  python3 tools/deploy_sd.py --no-eject         # Keep SD card mounted after deploy
  python3 tools/deploy_sd.py --twlbg-n3ds       # Also install dumps/TwlBg_n3ds.cxi
  python3 tools/deploy_sd.py --twlbg-o3ds       # Also install dumps/TwlBg.cxi
  python3 tools/deploy_sd.py --twlbg path.cxi   # Also install a custom TwlBg.cxi
"""

import argparse
from datetime import datetime, timezone
import hashlib
import os
import shutil
import string
import subprocess
import sys
import time
from pathlib import Path
from typing import Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
DEFAULT_BACKUP_DIR = REPO_ROOT / "dumps" / "sd_backup"
BACKUP_SENTINEL = ".backup_complete"
SKIP_ROOT_DIRS = {
    "system volume information",
    "$recycle.bin",
    ".spotlight-v100",
    ".trashes",
    ".fseventsd",
}

sys.path.insert(0, str(SCRIPT_DIR))
from twlbg_tool import (  # noqa: E402
    BIFROST_RTCOM_PLUGIN_BASE,
    INNER_CAVE_THUMB_ENTRY,
    RTCOM_SIGNATURE,
    STOCK_RTCOM_PLUGIN_BASE,
    blz_decompress,
    embed_plugin_in_inner,
    embed_plugin_in_text,
    inspect_rtcom_plugin_base,
    is_embedded_plugin_base,
    is_inline_dbg_rtcom,
    is_inner_embedded_rtcom,
    is_stage4_renderer_embedded,
    parse_ncch_and_exheader,
    repack_cxi_bytes,
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def is_3ds_sd_root(path: Path) -> bool:
    try:
        return (
            path.is_dir()
            and (path / "luma").is_dir()
            and ((path / "3ds").is_dir() or (path / "Nintendo 3DS").is_dir())
        )
    except OSError:
        return False


def detect_sd_card() -> Path:
    candidates = []
    if os.name == "nt":
        for letter in string.ascii_uppercase[3:]:  # D: .. Z:
            p = Path(f"{letter}:\\")
            if is_3ds_sd_root(p):
                candidates.append(p)
    else:
        mnt = Path("/mnt")
        if mnt.is_dir():
            for letter in string.ascii_lowercase[3:]:  # /mnt/d .. /mnt/z
                p = mnt / letter
                if is_3ds_sd_root(p):
                    candidates.append(p)

    if not candidates:
        raise RuntimeError(
            "Could not auto-detect a 3DS SD card (expected luma/ + 3ds/ or Nintendo 3DS/). "
            "Pass --sd <path> explicitly."
        )
    if len(candidates) > 1:
        found = ", ".join(str(c) for c in candidates)
        raise RuntimeError(
            f"Multiple 3DS SD card candidates detected ({found}). Pass --sd <path> explicitly."
        )
    return candidates[0]


def copy_verified(src: Path, dst: Path) -> None:
    if not src.is_file():
        raise FileNotFoundError(f"Missing build artifact: {src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    src_hash = sha256_file(src)
    shutil.copy2(src, dst)
    dst_hash = sha256_file(dst)
    if src_hash != dst_hash:
        raise RuntimeError(f"SHA-256 mismatch after copying {src} -> {dst}!")
    print(f"[+] Copied {src.relative_to(REPO_ROOT)} -> {dst} ({src.stat().st_size:,} B, SHA-256 {src_hash[:12]}... OK)")


def backup_sd_card(sd_root: Path, backup_dir: Path, force: bool = False) -> None:
    sentinel = backup_dir / BACKUP_SENTINEL
    if sentinel.is_file() and not force:
        print(
            f"[*] SD card backup already present at {backup_dir} "
            "(skipping; use --force-backup to refresh)."
        )
        return

    backup_dir.parent.mkdir(parents=True, exist_ok=True)
    is_volume_root = (
        sd_root == Path(sd_root.anchor) if os.name == "nt" else os.path.ismount(sd_root)
    )
    if is_volume_root:
        need_bytes = shutil.disk_usage(sd_root).used
    else:
        need_bytes = 0
        for dp, dns, fns in os.walk(sd_root):
            if Path(dp) == sd_root:
                dns[:] = [d for d in dns if d.lower() not in SKIP_ROOT_DIRS]
            for fn in fns:
                try:
                    need_bytes += (Path(dp) / fn).stat().st_size
                except OSError:
                    pass
    dst_usage = shutil.disk_usage(backup_dir.parent)
    if dst_usage.free < need_bytes:
        need_gb = need_bytes / (1024 ** 3)
        free_gb = dst_usage.free / (1024 ** 3)
        raise RuntimeError(
            f"Not enough free disk space for SD backup: need ~{need_gb:.2f} GB, "
            f"only {free_gb:.2f} GB free at {backup_dir.parent}. "
            "Free up space, pass --backup-dir, or use --skip-backup."
        )

    if force and backup_dir.exists():
        print(f"[*] Removing previous backup at {backup_dir} (--force-backup)...")
        shutil.rmtree(backup_dir)
    elif sentinel.is_file():
        sentinel.unlink()

    backup_dir.mkdir(parents=True, exist_ok=True)
    print(f"[*] Backing up full SD card {sd_root} -> {backup_dir} ...")

    file_count = 0
    reused_count = 0
    skipped_errors = []
    total_bytes = 0
    last_reported_bytes = 0
    progress_byte_step = 50 * 1024 * 1024  # 50 MB

    for dirpath, dirnames, filenames in os.walk(sd_root):
        cur_dir = Path(dirpath)
        rel_dir = cur_dir.relative_to(sd_root)

        if rel_dir == Path("."):
            dirnames[:] = [
                d for d in dirnames if d.lower() not in SKIP_ROOT_DIRS
            ]

        dst_dir = backup_dir / rel_dir
        dst_dir.mkdir(parents=True, exist_ok=True)

        for fname in filenames:
            src_file = cur_dir / fname
            dst_file = dst_dir / fname
            try:
                src_stat = src_file.stat()
                size = src_stat.st_size
                if dst_file.is_file() and dst_file.stat().st_size == size:
                    reused_count += 1
                else:
                    shutil.copy2(src_file, dst_file)
            except OSError as exc:
                # Do not abort the entire backup/deploy on a bad FAT32 cluster (e.g. LOST.DIR / WinError 1117)
                if dst_file.exists():
                    try:
                        dst_file.unlink()
                    except OSError:
                        pass
                print(f"[!] WARNING: Skipping unreadable file {src_file}: {exc}")
                skipped_errors.append(f"{src_file}: {exc}")
                continue

            file_count += 1
            total_bytes += size
            if (file_count % 100 == 0) or (total_bytes - last_reported_bytes >= progress_byte_step):
                last_reported_bytes = total_bytes
                mb = total_bytes / (1024 ** 2)
                print(f"    ... {file_count} files backed up ({mb:.1f} MB)")

    timestamp = datetime.now(timezone.utc).isoformat()
    sentinel.write_text(
        f"timestamp={timestamp}\n"
        f"source={sd_root}\n"
        f"files={file_count}\n"
        f"reused={reused_count}\n"
        f"skipped_errors={len(skipped_errors)}\n"
        f"bytes={total_bytes}\n"
        + "".join(f"error={e}\n" for e in skipped_errors),
        encoding="utf-8",
    )
    mb = total_bytes / (1024 ** 2)
    extra = f", {len(skipped_errors)} unreadable file(s) skipped" if skipped_errors else ""
    print(f"[+] Full SD card backup complete: {backup_dir} ({file_count} files, {mb:.1f} MB{extra})")


def extract_windows_drive_letter(sd_root: Path) -> Optional[str]:
    if os.name == "nt":
        drv = sd_root.drive
        if len(drv) == 2 and drv[1] == ":" and drv[0].isalpha():
            return drv[0].upper()
        return None

    parts = sd_root.parts
    if (
        len(parts) >= 3
        and parts[0] == "/"
        and parts[1] == "mnt"
        and len(parts[2]) == 1
        and parts[2].isalpha()
    ):
        return parts[2].upper()
    return None


def _is_windows_drive_present(drive_letter: str, sd_root: Path) -> bool:
    if os.name == "nt":
        return Path(f"{drive_letter}:\\").exists()
    check = subprocess.run(
        ["powershell.exe", "-NoProfile", "-Command", f"Test-Path '{drive_letter}:\\'"],
        capture_output=True,
        text=True,
    )
    if check.returncode == 0:
        return check.stdout.strip().lower() == "true"
    try:
        return sd_root.exists() and any(sd_root.iterdir())
    except OSError:
        return False


def _eject_win32_ioctl(drive_letter: str) -> Tuple[bool, str]:
    """
    Locale-independent Win32 media eject via CreateFileW(\\\\?\\X:) +
    FSCTL_LOCK_VOLUME / FSCTL_DISMOUNT_VOLUME / IOCTL_STORAGE_EJECT_MEDIA.
    Works across all Windows display languages (unlike Shell InvokeVerb('Eject')).
    """
    import ctypes
    from ctypes import wintypes

    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    FILE_SHARE_READ = 0x00000001
    FILE_SHARE_WRITE = 0x00000002
    OPEN_EXISTING = 3
    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

    FSCTL_LOCK_VOLUME = 0x00090018
    FSCTL_DISMOUNT_VOLUME = 0x00090020
    IOCTL_STORAGE_MEDIA_REMOVAL = 0x002D4804
    IOCTL_STORAGE_EJECT_MEDIA = 0x002D4808

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
        wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    k32.DeviceIoControl.restype = wintypes.BOOL
    k32.DeviceIoControl.argtypes = [
        wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
        wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID,
    ]
    k32.FlushFileBuffers.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.argtypes = [wintypes.HANDLE]

    dev_path = f"\\\\.\\{drive_letter}:"
    handle = k32.CreateFileW(
        dev_path,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        None,
        OPEN_EXISTING,
        0,
        None,
    )
    if handle == INVALID_HANDLE_VALUE:
        handle = k32.CreateFileW(
            dev_path,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            None,
            OPEN_EXISTING,
            0,
            None,
        )
    if handle == INVALID_HANDLE_VALUE:
        err = ctypes.get_last_error()
        return False, f"CreateFileW({dev_path}) failed with WinError {err}"

    try:
        bytes_ret = wintypes.DWORD(0)
        k32.FlushFileBuffers(handle)

        locked = False
        for _ in range(6):
            if k32.DeviceIoControl(handle, FSCTL_LOCK_VOLUME, None, 0, None, 0, ctypes.byref(bytes_ret), None):
                locked = True
                break
            time.sleep(0.3)

        dismounted = bool(
            k32.DeviceIoControl(handle, FSCTL_DISMOUNT_VOLUME, None, 0, None, 0, ctypes.byref(bytes_ret), None)
        )
        prevent = ctypes.c_byte(0)
        k32.DeviceIoControl(
            handle, IOCTL_STORAGE_MEDIA_REMOVAL,
            ctypes.byref(prevent), ctypes.sizeof(prevent),
            None, 0, ctypes.byref(bytes_ret), None,
        )
        ejected = bool(
            k32.DeviceIoControl(handle, IOCTL_STORAGE_EJECT_MEDIA, None, 0, None, 0, ctypes.byref(bytes_ret), None)
        )
        err = ctypes.get_last_error()
        if ejected or (locked and dismounted):
            return True, "ok"
        return False, f"IOCTL_STORAGE_EJECT_MEDIA failed (WinError {err}, locked={locked}, dismounted={dismounted})"
    finally:
        k32.CloseHandle(handle)


def eject_sd_card(sd_root: Path) -> bool:
    sys.stdout.flush()
    drive_letter = extract_windows_drive_letter(sd_root)

    if os.name == "nt" and drive_letter:
        ok, detail = _eject_win32_ioctl(drive_letter)
        if ok:
            for _ in range(6):
                if not _is_windows_drive_present(drive_letter, sd_root):
                    break
                time.sleep(0.25)
            print(f"[+] Safely ejected {drive_letter}:\\ — you can now remove the SD card.")
            return True

    ps_exe = shutil.which("powershell.exe") if os.name != "nt" else "powershell.exe"
    if drive_letter and ps_exe:
        ps_cmd = (
            "$shell = New-Object -ComObject Shell.Application; "
            f"$item = $shell.Namespace(17).ParseName('{drive_letter}:'); "
            "if ($null -eq $item) { exit 2 }; "
            "$verb = $item.Verbs() | Where-Object { $_.Name -match 'Eject|Espelli' } | Select-Object -First 1; "
            "if ($null -ne $verb) { $verb.DoIt() } else { $item.InvokeVerb('Eject') }"
        )
        res = subprocess.run(
            [ps_exe, "-NoProfile", "-Command", ps_cmd],
            capture_output=True,
            text=True,
        )
        if res.returncode == 0:
            for _ in range(10):
                time.sleep(0.5)
                if not _is_windows_drive_present(drive_letter, sd_root):
                    print(f"[+] Safely ejected {drive_letter}:\\ — you can now remove the SD card.")
                    return True

        print(
            f"[!] WARNING: Eject request was sent to {drive_letter}:\\, but Windows still reports "
            "it mounted (a window or process may have a file open). Please eject it manually before removing."
        )
        return False

    if hasattr(os, "sync"):
        os.sync()
    print(f"[i] Filesystem synced. Please unmount/eject {sd_root} safely before removing.")
    return False


def _embed_plugin_bytes_from_repo(orig_cxi: Path, out_cxi: Path) -> Path:
    plugin_bin = REPO_ROOT / "arm11_plugin" / "build" / "arm11_plugin.bin"
    if not plugin_bin.is_file():
        raise FileNotFoundError(
            f"Missing built ARM11 plugin binary: {plugin_bin} (run `make arm11` first)"
        )
    data = orig_cxi.read_bytes()
    meta = parse_ncch_and_exheader(data)
    raw_code = data[meta["code_start"] : meta["code_start"] + meta["code_size"]]
    decomp, _ = (
        blz_decompress(raw_code, verify_inplace=True)
        if meta["is_compressed"]
        else (raw_code, 0)
    )
    patched_decomp, _ = embed_plugin_in_text(
        decomp, plugin_bin.read_bytes(), text_va=meta["text"][0], thumb=True
    )
    final_cxi, _ = repack_cxi_bytes(data, patched_decomp)
    out_cxi.parent.mkdir(parents=True, exist_ok=True)
    out_cxi.write_bytes(final_cxi)
    print(f"[+] Wrote Bifrost embedded-plugin TwlBg -> {out_cxi} ({len(final_cxi):,} B)")
    return out_cxi


def ensure_bifrost_twlbg_cxi(cxi_path: Path, out_path: Optional[Path] = None) -> Path:
    """
    Ensures `cxi_path` has the Bifrost ARM11 plugin embedded directly in its
    kernel-mapped .text cave (DsFatalError vtable region). If `cxi_path` still
    uses stock TWPatch (0x00201000) or legacy dynamic RWX (0x0012F000), embeds
    `arm11_plugin/build/arm11_plugin.bin` (saving `.stock_rtcom.bak` if in-place).
    """
    data = cxi_path.read_bytes()
    meta = parse_ncch_and_exheader(data)
    raw_code = data[meta["code_start"] : meta["code_start"] + meta["code_size"]]
    decomp, _ = (
        blz_decompress(raw_code, verify_inplace=True)
        if meta["is_compressed"]
        else (raw_code, 0)
    )
    rt_off = decomp.find(RTCOM_SIGNATURE)
    if rt_off == -1:
        return cxi_path

    if is_inner_embedded_rtcom(decomp, rt_off):
        return cxi_path

    pbase = inspect_rtcom_plugin_base(decomp, rt_off, text_va=meta["text"][0])
    if is_embedded_plugin_base(decomp, pbase, text_va=meta["text"][0]):
        return cxi_path

    target = out_path if out_path is not None else cxi_path
    bak = cxi_path.with_name(cxi_path.name + ".stock_rtcom.bak")
    if target == cxi_path and pbase == STOCK_RTCOM_PLUGIN_BASE and not bak.is_file():
        shutil.copy2(cxi_path, bak)
        print(f"[*] Backed up stock-RTCom TwlBg.cxi -> {bak}")

    src_for_embed = bak if (target == cxi_path and (pbase == BIFROST_RTCOM_PLUGIN_BASE or is_inline_dbg_rtcom(decomp, rt_off)) and bak.is_file()) else cxi_path
    pbase_str = f"0x{pbase:08X}" if pbase is not None else ("inline-dbg" if is_inline_dbg_rtcom(decomp, rt_off) else "unknown")
    print(f"[*] Upgrading {cxi_path.name} ({pbase_str}) to Bifrost inner-embedded plugin (0x{INNER_CAVE_THUMB_ENTRY:08X}) ...")

    src_sha = sha256_file(src_for_embed)
    for raw_cand, prebuilt_cand in (
        (REPO_ROOT / "dumps" / "TwlBg_n3ds.cxi", REPO_ROOT / "dumps" / "TwlBg_n3ds_bifrost.cxi"),
        (REPO_ROOT / "dumps" / "TwlBg.cxi", REPO_ROOT / "dumps" / "TwlBg_bifrost.cxi"),
    ):
        if raw_cand.is_file() and prebuilt_cand.is_file() and sha256_file(raw_cand) == src_sha:
            pb_data = prebuilt_cand.read_bytes()
            pb_meta = parse_ncch_and_exheader(pb_data)
            pb_raw = pb_data[pb_meta["code_start"] : pb_meta["code_start"] + pb_meta["code_size"]]
            pb_dec, _ = (
                blz_decompress(pb_raw, verify_inplace=True)
                if pb_meta["is_compressed"]
                else (pb_raw, 0)
            )
            pb_rt = pb_dec.find(RTCOM_SIGNATURE)
            pb_base = inspect_rtcom_plugin_base(pb_dec, pb_rt, text_va=pb_meta["text"][0])
            if is_inner_embedded_rtcom(pb_dec, pb_rt) or is_embedded_plugin_base(pb_dec, pb_base, text_va=pb_meta["text"][0]):
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(prebuilt_cand, target)
                print(f"[+] Installed prebuilt Bifrost TwlBg ({prebuilt_cand.name}) -> {target}")
                return target

    plugin_bin = REPO_ROOT / "arm11_plugin" / "build" / "arm11_plugin.bin"
    if not plugin_bin.is_file():
        raise FileNotFoundError(
            f"Missing built ARM11 plugin binary: {plugin_bin} (run `make arm11` first)"
        )
    try:
        src_data = src_for_embed.read_bytes()
        src_meta = parse_ncch_and_exheader(src_data)
        src_raw = src_data[src_meta["code_start"] : src_meta["code_start"] + src_meta["code_size"]]
        src_dec, _ = (
            blz_decompress(src_raw, verify_inplace=True)
            if src_meta["is_compressed"]
            else (src_raw, 0)
        )
        patched_dec, _ = embed_plugin_in_inner(src_dec, plugin_bin.read_bytes(), text_va=src_meta["text"][0])
        final_cxi, _ = repack_cxi_bytes(src_data, patched_dec)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(final_cxi)
        print(f"[+] Wrote Bifrost inner-embedded TwlBg -> {target} ({len(final_cxi):,} B)")
        return target
    except ValueError:
        return _embed_plugin_bytes_from_repo(src_for_embed, target)


def check_twlbg(twlbg_path: Path) -> None:
    if not twlbg_path.is_file():
        print(f"\n[!] WARNING: {twlbg_path} does NOT exist on the SD card!")
        print("    Stages 2-4 ([A], [X], [Y]) require a TWPatch TwlBg.cxi with RTCom enabled.")
        print("    To install the New 3DS dump from dumps/TwlBg_n3ds.cxi, re-run with:")
        print("      python tools/deploy_sd.py --twlbg-n3ds")
        print("    (For Old 3DS, use --twlbg-o3ds.) Also ensure Luma3DS config has")
        print("    'Enable loading external FIRMs and modules' checked (SELECT on boot).")
        return

    try:
        data = twlbg_path.read_bytes()
        meta = parse_ncch_and_exheader(data)
        raw_code = data[meta["code_start"] : meta["code_start"] + meta["code_size"]]
        decomp, _ = (
            blz_decompress(raw_code, verify_inplace=True)
            if meta["is_compressed"]
            else (raw_code, 0)
        )
        rt_off = decomp.find(RTCOM_SIGNATURE)
        if rt_off != -1:
            rt_va = meta["text"][0] + rt_off
            s4_len = is_stage4_renderer_embedded(decomp, text_va=meta["text"][0])
            s4_note = f", Stage 4 renderer {s4_len:,} B @ 0x0012F000" if s4_len else ""
            if is_inner_embedded_rtcom(decomp, rt_off):
                print(
                    f"\n[+] TwlBg check: {twlbg_path} OK "
                    f"(decompressed 0x{len(decomp):X} B, RTCom @ 0x{rt_va:08X}, "
                    f"[Bifrost embedded inner 0x{INNER_CAVE_THUMB_ENTRY:08X} ready]{s4_note})"
                )
            elif is_inline_dbg_rtcom(decomp, rt_off):
                print(
                    f"\n[+] TwlBg check: {twlbg_path} OK "
                    f"(decompressed 0x{len(decomp):X} B, RTCom @ 0x{rt_va:08X}, "
                    f"[Bifrost inline RTCom debugger ready]{s4_note})"
                )
            else:
                pbase = inspect_rtcom_plugin_base(decomp, rt_off, text_va=meta["text"][0])
                if is_embedded_plugin_base(decomp, pbase, text_va=meta["text"][0]):
                    mode = "Thumb-1" if (pbase & 1) else "ARM"
                    print(
                        f"\n[+] TwlBg check: {twlbg_path} OK "
                        f"(decompressed 0x{len(decomp):X} B, RTCom @ 0x{rt_va:08X}, "
                        f"Embedded plugin @ 0x{pbase:08X} {mode}{s4_note})"
                    )
                elif pbase == BIFROST_RTCOM_PLUGIN_BASE:
                    print(
                        f"\n[!] WARNING: {twlbg_path} has legacy dynamic RWX @ 0x{pbase:08X} "
                        "(rebuild/redeploy with embedded .text plugin)!"
                    )
                else:
                    pbase_str = f"0x{pbase:08X}" if pbase is not None else "unknown"
                    print(
                        f"\n[!] WARNING: {twlbg_path} has RTCom @ 0x{rt_va:08X}, "
                        f"but plugin base is {pbase_str} (non-executable on stock TWL_FIRM)!"
                    )
        else:
            print(
                f"\n[!] WARNING: {twlbg_path} is present but RTCom signature was NOT detected! "
                "Re-run TWPatch with 'rtcom' enabled (or pass --twlbg-n3ds / --twlbg-o3ds)."
            )
    except Exception as exc:
        print(f"\n[!] WARNING: Failed to inspect {twlbg_path}: {exc}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Deploy Project Bifröst binaries to a Nintendo 3DS SD card."
    )
    parser.add_argument("--sd", type=Path, help="Explicit path to the 3DS SD card root.")
    parser.add_argument("--build", action="store_true", help="Run `make all` before copying.")
    parser.add_argument(
        "--backup-dir",
        type=Path,
        default=DEFAULT_BACKUP_DIR,
        help=f"Destination for one-time full SD card backup (default: {DEFAULT_BACKUP_DIR}).",
    )
    parser.add_argument(
        "--skip-backup",
        action="store_true",
        help="Skip the automatic initial SD card backup.",
    )
    parser.add_argument(
        "--force-backup",
        action="store_true",
        help="Re-create the SD card backup even if one is already present.",
    )
    parser.add_argument(
        "--no-eject",
        action="store_true",
        help="Do not safely eject the SD card after deployment.",
    )
    parser.add_argument(
        "--no-loki",
        "--no-mkds",
        dest="no_loki",
        action="store_true",
        help="Skip copying dumps/loki.nds (patched MKDS) even if present.",
    )
    parser.add_argument(
        "--no-twlbg",
        action="store_true",
        help="Skip updating <SD>/luma/sysmodules/TwlBg.cxi.",
    )
    parser.add_argument(
        "--extra-nds",
        type=Path,
        action="append",
        default=[],
        help="Additional .nds ROM path to copy to <SD>/roms/nds/ (repeatable).",
    )

    twl_group = parser.add_mutually_exclusive_group()
    twl_group.add_argument(
        "--twlbg-n3ds",
        action="store_true",
        help="Install dumps/TwlBg_n3ds.cxi to <SD>/luma/sysmodules/TwlBg.cxi.",
    )
    twl_group.add_argument(
        "--twlbg-o3ds",
        action="store_true",
        help="Install dumps/TwlBg.cxi to <SD>/luma/sysmodules/TwlBg.cxi.",
    )
    twl_group.add_argument(
        "--twlbg",
        type=Path,
        help="Install a custom TwlBg.cxi to <SD>/luma/sysmodules/TwlBg.cxi.",
    )
    args = parser.parse_args()

    if args.build:
        print("[*] Running `make all`...")
        subprocess.run(["make", "all"], cwd=REPO_ROOT, check=True)

    sd_root = args.sd.resolve() if args.sd else detect_sd_card()
    if not sd_root.is_dir():
        raise FileNotFoundError(f"SD card path does not exist: {sd_root}")
    print(f"[*] Target 3DS SD card: {sd_root}")

    if not args.skip_backup:
        backup_dir = args.backup_dir.resolve()
        backup_sd_card(sd_root, backup_dir, force=args.force_backup)

    # Copy main built artifacts
    copy_verified(
        REPO_ROOT / "nds" / "project-bifrost.nds",
        sd_root / "roms" / "nds" / "project-bifrost.nds",
    )
    copy_verified(
        REPO_ROOT / "ctr_harness" / "ctr_harness.3dsx",
        sd_root / "3ds" / "ctr_harness.3dsx",
    )

    loki_rom = REPO_ROOT / "dumps" / "loki.nds"
    if not loki_rom.is_file():
        loki_rom = REPO_ROOT / "dumps" / "mkds_bifrost.nds"
    if not args.no_loki and loki_rom.is_file():
        copy_verified(loki_rom, sd_root / "roms" / "nds" / "loki.nds")

    for extra_path in args.extra_nds:
        extra_resolved = extra_path.resolve()
        copy_verified(extra_resolved, sd_root / "roms" / "nds" / extra_resolved.name)

    # Install TwlBg.cxi (defaults to New 3DS Bifrost TwlBg when present unless --no-twlbg)
    twlbg_src: Optional[Path] = None
    if not args.no_twlbg:
        if args.twlbg_n3ds:
            raw_n3ds = REPO_ROOT / "dumps" / "TwlBg_n3ds.cxi"
            bifrost_n3ds = REPO_ROOT / "dumps" / "TwlBg_n3ds_bifrost.cxi"
            twlbg_src = ensure_bifrost_twlbg_cxi(bifrost_n3ds if bifrost_n3ds.is_file() else raw_n3ds, bifrost_n3ds)
        elif args.twlbg_o3ds:
            raw_o3ds = REPO_ROOT / "dumps" / "TwlBg.cxi"
            bifrost_o3ds = REPO_ROOT / "dumps" / "TwlBg_bifrost.cxi"
            twlbg_src = ensure_bifrost_twlbg_cxi(bifrost_o3ds if bifrost_o3ds.is_file() else raw_o3ds, bifrost_o3ds)
        elif args.twlbg:
            twlbg_src = args.twlbg.resolve()
        else:
            raw_n3ds = REPO_ROOT / "dumps" / "TwlBg_n3ds.cxi"
            bifrost_n3ds = REPO_ROOT / "dumps" / "TwlBg_n3ds_bifrost.cxi"
            if bifrost_n3ds.is_file() or raw_n3ds.is_file():
                twlbg_src = ensure_bifrost_twlbg_cxi(
                    bifrost_n3ds if bifrost_n3ds.is_file() else raw_n3ds, bifrost_n3ds
                )

    twlbg_dst = sd_root / "luma" / "sysmodules" / "TwlBg.cxi"
    if twlbg_src is not None:
        if twlbg_dst.is_file() and sha256_file(twlbg_dst) != sha256_file(twlbg_src):
            bak = twlbg_dst.with_suffix(".cxi.bak")
            shutil.copy2(twlbg_dst, bak)
            print(f"[*] Backed up existing TwlBg.cxi -> {bak}")
        copy_verified(twlbg_src, twlbg_dst)
    elif not twlbg_dst.is_file():
        sysmod_dir = twlbg_dst.parent
        alt_matches = [
            sysmod_dir / name
            for name in ("TwlBg_n3ds.cxi", "TwlBg_o3ds.cxi")
            if (sysmod_dir / name).is_file()
        ]
        if len(alt_matches) == 1:
            alt = alt_matches[0]
            alt.rename(twlbg_dst)
            print(f"[+] Renamed {alt} -> {twlbg_dst} (required filename for Luma3DS)")
        elif len(alt_matches) > 1:
            names = ", ".join(p.name for p in alt_matches)
            print(
                f"\n[!] WARNING: Found multiple TwlBg variants in {sysmod_dir} ({names}); "
                "not renaming automatically. Pass --twlbg-n3ds or --twlbg-o3ds."
            )

    if twlbg_dst.is_file() and args.twlbg is None:
        ensure_bifrost_twlbg_cxi(twlbg_dst)

    check_twlbg(twlbg_dst)

    if args.no_eject:
        print("\n[+] Deployment complete. Safely eject the SD card before inserting it into your 3DS.")
    else:
        print("\n[+] Deployment complete. Ejecting SD card...")
        eject_sd_card(sd_root)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as e:
        print(f"[ERROR] {e}", file=sys.stderr)
        raise SystemExit(1)
