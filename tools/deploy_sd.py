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
from typing import Optional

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
from twlbg_tool import RTCOM_SIGNATURE, blz_decompress, parse_ncch_and_exheader  # noqa: E402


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
                size = src_file.stat().st_size
                shutil.copy2(src_file, dst_file)
            except PermissionError as exc:
                # Only warn for root OS metadata files; fail for user/3DS files.
                if rel_dir == Path(".") or any(
                    part.lower() in SKIP_ROOT_DIRS for part in rel_dir.parts
                ):
                    print(f"[!] Skipping protected OS file {src_file}: {exc}")
                    continue
                raise

            file_count += 1
            total_bytes += size
            if (file_count % 100 == 0) or (total_bytes - last_reported_bytes >= progress_byte_step):
                last_reported_bytes = total_bytes
                mb = total_bytes / (1024 ** 2)
                print(f"    ... {file_count} files copied ({mb:.1f} MB)")

    timestamp = datetime.now(timezone.utc).isoformat()
    sentinel.write_text(
        f"timestamp={timestamp}\n"
        f"source={sd_root}\n"
        f"files={file_count}\n"
        f"bytes={total_bytes}\n",
        encoding="utf-8",
    )
    mb = total_bytes / (1024 ** 2)
    print(f"[+] Full SD card backup complete: {backup_dir} ({file_count} files, {mb:.1f} MB)")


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


def eject_sd_card(sd_root: Path) -> bool:
    sys.stdout.flush()
    drive_letter = extract_windows_drive_letter(sd_root)
    ps_exe = shutil.which("powershell.exe") if os.name != "nt" else "powershell.exe"

    if drive_letter and ps_exe:
        ps_cmd = (
            "$shell = New-Object -ComObject Shell.Application; "
            f"$item = $shell.Namespace(17).ParseName('{drive_letter}:'); "
            "if ($null -eq $item) { exit 2 }; "
            "$item.InvokeVerb('Eject')"
        )
        res = subprocess.run(
            [ps_exe, "-NoProfile", "-Command", ps_cmd],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            err = res.stderr.strip() or f"exit code {res.returncode}"
            print(
                f"[!] WARNING: Failed to request eject for {drive_letter}:\\ ({err}). "
                "Please eject it manually before removing."
            )
            return False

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
            print(
                f"\n[+] TwlBg check: {twlbg_path} OK "
                f"(decompressed 0x{len(decomp):X} B, RTCom active @ 0x{rt_va:08X})"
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

    # Optionally install TwlBg.cxi (backing up any different existing file)
    twlbg_src: Optional[Path] = None
    if args.twlbg_n3ds:
        twlbg_src = REPO_ROOT / "dumps" / "TwlBg_n3ds.cxi"
    elif args.twlbg_o3ds:
        twlbg_src = REPO_ROOT / "dumps" / "TwlBg.cxi"
    elif args.twlbg:
        twlbg_src = args.twlbg.resolve()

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
