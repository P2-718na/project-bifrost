#!/usr/bin/env python3
"""
deploy_sd.py — Cross-platform (Windows & WSL) 3DS SD card deployment helper.

Copies built Project Bifröst binaries to a Nintendo 3DS SD card with SHA-256
verification, and checks whether `<SD>/luma/sysmodules/TwlBg.cxi` has RTCom
enabled.

Usage:
  python3 tools/deploy_sd.py                    # Auto-detect SD card & copy .nds + .3dsx
  python3 tools/deploy_sd.py --sd I:/           # Specify SD card root explicitly
  python3 tools/deploy_sd.py --build            # Run `make all` before deploying
  python3 tools/deploy_sd.py --twlbg-n3ds       # Also install dumps/TwlBg_n3ds.cxi
  python3 tools/deploy_sd.py --twlbg-o3ds       # Also install dumps/TwlBg.cxi
  python3 tools/deploy_sd.py --twlbg path.cxi   # Also install a custom TwlBg.cxi
"""

import argparse
import hashlib
import os
import shutil
import string
import subprocess
import sys
from pathlib import Path
from typing import Optional

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent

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
    print("\n[+] Deployment complete. Safely eject the SD card before inserting it into your 3DS.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as e:
        print(f"[ERROR] {e}", file=sys.stderr)
        raise SystemExit(1)
