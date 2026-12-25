#!/usr/bin/env python3
"""
tools/patch_nds_bifrost.py

Automated NitroSDK ARM9 binary analyzer & patcher for Project Bifrost (Phase 4).
Unpacks an NDS ROM's ARM9 binary (with lossless BLZ decompression via
twlbg_tool.py), locates standard NitroSDK GX / Texture / DisplayList / MPU
functions by signature, injects the freestanding ARM9 capture runtime
(nds_capture/build/bifrost_capture.bin) at 0x02400000 in Extended RAM, and
writes a patched .nds ROM ready for melonDS (BIFROST_EXT_RAM=1) -> pc_previewer.

Usage:
    python3 tools/patch_nds_bifrost.py analyze <input.nds>
    python3 tools/patch_nds_bifrost.py patch <input.nds> <output.nds> [--runtime nds_capture/build/bifrost_capture.bin]
"""

from __future__ import annotations

import argparse
import pathlib
import struct
import sys
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import twlbg_tool  # noqa: E402

CAP_CODE_BASE   = 0x02400000
CAP_CONFIG_ADDR = 0x02400040
CAP_TRAMP_BASE  = 0x02404000
CAP_TRAMP_MAX   = 0x0000C000  # 48 KB (0x02404000..0x0240FFFF, clear of state at 0x02410000)
CAP_CONFIG_MAGIC = 0x43524642  # 'BFRC'

# Vector entry offsets in nds_capture/src/entry.S
VEC_INIT           = CAP_CODE_BASE + 0x00
VEC_G3D_SEND_DL    = CAP_CODE_BASE + 0x04
VEC_G3D_BUF_OP_N   = CAP_CODE_BASE + 0x08
VEC_MI_CPU_SEND32  = CAP_CODE_BASE + 0x0C
VEC_GX_LOAD_TEX    = CAP_CODE_BASE + 0x10
VEC_GX_LOAD_PLTT   = CAP_CODE_BASE + 0x14
VEC_GX_END_TEX     = CAP_CODE_BASE + 0x18
VEC_PORT_WRITE     = CAP_CODE_BASE + 0x1C
VEC_G3_MTX_HELPER  = CAP_CODE_BASE + 0x20
VEC_SWAP_BUFFERS   = CAP_CODE_BASE + 0x24


def crc16_modbus(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xA001
            else:
                crc >>= 1
    return crc & 0xFFFF


def encode_arm_b(from_va: int, to_va: int, link: bool = False, cond: int = 0xE) -> int:
    delta = to_va - (from_va + 8)
    if (delta & 3) != 0:
        raise ValueError(f"Unaligned ARM branch {from_va:#x} -> {to_va:#x}")
    imm24 = delta >> 2
    if imm24 < -(1 << 23) or imm24 >= (1 << 23):
        raise ValueError(f"ARM branch out of +-32MB range: {from_va:#x} -> {to_va:#x}")
    op = 0x0B000000 if link else 0x0A000000
    return (cond << 28) | op | (imm24 & 0x00FFFFFF)


def is_pc_relative_arm(insn: int) -> bool:
    """Return True if an ARM instruction cannot be safely relocated verbatim."""
    top = (insn >> 25) & 0x7
    if top == 0x5:  # B / BL
        return True
    if top == 0x2:  # LDR/STR imm offset
        rn = (insn >> 16) & 0xF
        if rn == 15:
            return True
    if top == 0x0 or top == 0x1:  # data processing
        rn = (insn >> 16) & 0xF
        rd = (insn >> 12) & 0xF
        if rn == 15 or rd == 15:
            return True
    return False


def u32(buf: bytes | bytearray, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def put_u32(buf: bytearray, off: int, val: int) -> None:
    struct.pack_into("<I", buf, off, val & 0xFFFFFFFF)


def find_words(buf: bytes | bytearray, base_va: int, pat: List[int], start: int = 0, end: Optional[int] = None) -> List[int]:
    needle = struct.pack(f"<{len(pat)}I", *pat)
    end_off = len(buf) if end is None else end
    hits = []
    pos = start
    while pos < end_off:
        idx = buf.find(needle, pos, end_off)
        if idx == -1:
            break
        if (idx & 3) == 0:
            hits.append(base_va + idx)
        pos = idx + 4
    return hits


def find_func_start(buf: bytes | bytearray, base_va: int, va: int, max_back: int = 256) -> Optional[int]:
    off = va - base_va
    for back in range(0, max_back, 4):
        if off - back < 0:
            break
        w = u32(buf, off - back)
        if (w & 0xFFFF4000) == 0xE92D4000:
            return base_va + off - back
    return None


def bl_target(pc_va: int, insn: int) -> Optional[int]:
    if (insn & 0x0F000000) != 0x0B000000:
        return None
    imm = insn & 0x00FFFFFF
    if imm & 0x00800000:
        imm |= 0xFF000000
    return (pc_va + 8 + ((imm - (1 << 32) if imm & 0x80000000 else imm) << 2)) & 0xFFFFFFFF


def parse_rom(path: pathlib.Path) -> dict:
    rom = path.read_bytes()
    hdr = rom[:0x200]
    title = hdr[0:12].decode("ascii", "replace").rstrip("\0")
    code = hdr[12:16].decode("ascii", "replace")
    arm9_off, arm9_entry, arm9_ram, arm9_size = struct.unpack_from("<IIII", hdr, 0x20)
    arm7_off, arm7_entry, arm7_ram, arm7_size = struct.unpack_from("<IIII", hdr, 0x30)
    ov9_off, ov9_size = struct.unpack_from("<II", hdr, 0x50)
    fat_off, fat_size = struct.unpack_from("<II", hdr, 0x48)
    arm9_raw = rom[arm9_off:arm9_off + arm9_size]

    # Check whether secure area (first 0x800 bytes) is already decrypted
    sec0, sec1 = struct.unpack_from("<II", arm9_raw, 0)
    secure_decrypted = (sec0 == 0xE7FFDEFF and sec1 == 0xE7FFDEFF)

    # Locate NitroSDK ModuleParams magic (0xDEC00621)
    mp_idx = arm9_raw.find(struct.pack("<I", 0xDEC00621))
    comp_end = 0
    if mp_idx >= 0x1C:
        comp_end = struct.unpack_from("<I", arm9_raw, mp_idx - 0x1C + 20)[0]

    if comp_end != 0:
        arm9_dec, _ = twlbg_tool.blz_decompress(arm9_raw)
        was_compressed = True
    else:
        arm9_dec = arm9_raw
        was_compressed = False

    mp_idx = arm9_dec.find(struct.pack("<I", 0xDEC00621))
    if mp_idx < 0x1C:
        raise RuntimeError("Could not find NitroSDK ModuleParams magic 0xDEC00621 in ARM9")
    mp_off = mp_idx - 0x1C
    auto_start, auto_end, auto_data, bss_start, bss_end, _, sdk_ver = struct.unpack_from("<7I", arm9_dec, mp_off)

    # Parse AutoLoad entries to locate ITCM payload
    itcm_info = None
    cur_data_off = auto_data - arm9_ram
    ao = auto_start - arm9_ram
    autoloads = []
    while ao < auto_end - arm9_ram:
        dest, sz, bss = struct.unpack_from("<III", arm9_dec, ao)
        autoloads.append({"dest": dest, "size": sz, "bss": bss, "file_off": cur_data_off})
        if dest == 0x01FF8000:
            itcm_info = autoloads[-1]
        cur_data_off += sz
        ao += 12

    overlays = []
    for i in range(ov9_size // 32):
        ov_id, ram_addr, ram_size, ov_bss, _, _, file_id, flags = struct.unpack_from("<8I", rom, ov9_off + i * 32)
        f_start, f_end = struct.unpack_from("<II", rom, fat_off + file_id * 8)
        overlays.append({
            "id": ov_id, "ram": ram_addr, "size": ram_size, "bss": ov_bss,
            "file_id": file_id, "file_sz": f_end - f_start, "flags": flags,
        })

    return {
        "rom": rom,
        "title": title,
        "code": code,
        "arm9_off": arm9_off,
        "arm9_entry": arm9_entry,
        "arm9_ram": arm9_ram,
        "arm9_size_comp": arm9_size,
        "arm9_dec": arm9_dec,
        "was_compressed": was_compressed,
        "secure_decrypted": secure_decrypted,
        "mp_off": mp_off,
        "auto_data": auto_data,
        "bss_start": bss_start,
        "bss_end": bss_end,
        "sdk_ver": sdk_ver,
        "autoloads": autoloads,
        "itcm": itcm_info,
        "overlays": overlays,
    }


def scan_inline_gx_stores(
    arm9: bytes | bytearray,
    base_va: int,
    static_end_off: int,
    skip_ranges: List[Tuple[int, int]],
) -> List[dict]:
    """
    Find ARM STR{cond} rV, [rB, #+/-imm] instructions targeting 0x04000400..0x0400057C
    via intra-function register tracking from LDR rB, [PC, #imm].
    """
    sites = []
    seen_va = set()

    def in_skip(va: int) -> bool:
        return any(s <= va < e for s, e in skip_ranges)

    for off in range(0, static_end_off, 4):
        va = base_va + off
        if in_skip(va):
            continue
        w = u32(arm9, off)
        # LDR{cond} Rd, [PC, #+/-imm12] (skip cond == 0xF)
        if ((w >> 28) & 0xF) == 0xF:
            continue
        if (w & 0x0F7F0000) != 0x051F0000:
            continue
        u_bit = (w >> 23) & 1
        imm = w & 0xFFF
        lit_off = (off + 8 + imm) if u_bit else (off + 8 - imm)
        if lit_off < 0 or lit_off + 4 > static_end_off or (lit_off & 3) != 0:
            continue
        lit_val = u32(arm9, lit_off)
        if not (0x04000400 <= lit_val <= 0x04000580):
            continue
        rd = (w >> 12) & 0xF
        if rd >= 13:
            continue

        # Track register rd forward inside the same function (stop on clobber/return)
        reg_val = lit_val
        for step in range(1, 256):
            o2 = off + step * 4
            if o2 >= static_end_off:
                break
            va2 = base_va + o2
            if in_skip(va2):
                break
            i2 = u32(arm9, o2)
            cond = (i2 >> 28) & 0xF
            if cond == 0xF:
                continue

            # Return?
            if i2 == 0xE12FFF1E or ((i2 & 0x0FFF8000) == 0x08BD8000):
                if cond == 0xE:
                    break
                continue

            # STR{cond} rV, [rn, #+/-imm12] (P=1, U=?, B=0, W=0, L=0)
            if (i2 & 0x0F700000) == 0x05000000:
                rn = (i2 >> 16) & 0xF
                rv = (i2 >> 12) & 0xF
                if rn == rd and rv < 13:
                    so = i2 & 0xFFF
                    if not ((i2 >> 23) & 1):
                        so = -so
                    target_reg = reg_val + so
                    if 0x04000400 <= target_reg <= 0x04000580 and (target_reg & 3) == 0:
                        if va2 not in seen_va:
                            seen_va.add(va2)
                            sites.append({
                                "va": va2,
                                "off": o2,
                                "cond": cond,
                                "rb": rn,
                                "rv": rv,
                                "imm_off": so,
                                "reg_addr": target_reg,
                                "insn": i2,
                            })
                continue

            # BL: invalidates caller-saved r0..r3, r12
            if (i2 & 0x0F000000) == 0x0B000000:
                if rd in (0, 1, 2, 3, 12):
                    break
                continue

            # Unconditional branch: stop forward linear trace
            if (i2 & 0xFF000000) == 0xEA000000:
                break

            # Clobber check on rd
            top2 = (i2 >> 25) & 0x7
            if top2 in (0, 1):  # data proc
                op = (i2 >> 21) & 0xF
                if op not in (0x8, 0x9, 0xA, 0xB):  # not TST/TEQ/CMP/CMN
                    if ((i2 >> 12) & 0xF) == rd:
                        break
            elif top2 == 2:  # LDR (L=1)
                if ((i2 >> 20) & 1) and ((i2 >> 12) & 0xF) == rd:
                    break
            elif top2 == 4:  # LDM (L=1)
                if ((i2 >> 20) & 1) and ((i2 >> rd) & 1):
                    break

    sites.sort(key=lambda s: s["va"])
    return sites


def analyze_rom(info: dict) -> dict:
    arm9 = info["arm9_dec"]
    base = info["arm9_ram"]
    static_end_off = info["auto_data"] - base
    itcm_info = info["itcm"]
    itcm = arm9[itcm_info["file_off"]:itcm_info["file_off"] + itcm_info["size"]] if itcm_info else b""
    itcm_base = 0x01FF8000

    syms: Dict[str, Optional[int]] = {}

    # 1. CP15 MPU Region 1 literals (0x0200002D = 8 MB in _start, 0x0200002B = 4 MB in OS_Init)
    r1_lits = sorted(
        find_words(arm9, base, [0x0200002D], start=0, end=static_end_off) +
        find_words(arm9, base, [0x0200002B], start=0, end=static_end_off)
    )
    syms["mpu_region1_lit"] = r1_lits[0] if r1_lits else None
    syms["mpu_region1_lits"] = r1_lits

    # 1b. OS_InitArena hi-heap literal (0x023E0000 -> patched to 0x023DF000 so nds-bootstrap
    # patchHiHeapPointer() does not grow main heap into 0x02400000..0x027C0000)
    syms["hi_heap_lits"] = find_words(arm9, base, [0x023E0000], start=0, end=static_end_off)

    # 2. _start NitroStartUp BL (second BL in the 3-BL sequence right before ldr r1, =NitroMain; ldr lr, =0xFFFF0000; bx r1)
    syms["startup_bl_va"] = None
    syms["startup_orig_target"] = None
    for off in range(0x800, 0xB00, 4):
        if u32(arm9, off) == 0xE12FFF11:  # bx r1
            if off >= 16:
                cand_off = off - 16
                tgt = bl_target(base + cand_off, u32(arm9, cand_off))
                if tgt is not None:
                    syms["startup_bl_va"] = base + cand_off
                    syms["startup_orig_target"] = tgt
                    break

    # 3. MI_CpuSend32 (exact 6-word NitroSDK routine)
    mi_pat = [0xE080C002, 0xE150000C, 0xB8B00004, 0xB5812000, 0xBAFFFFFB, 0xE12FFF1E]
    mi_hits = find_words(arm9, base, mi_pat, start=0, end=static_end_off)
    syms["MI_CpuSend32"] = mi_hits[0] if mi_hits else None

    # 4. G3_MultMtx33 / G3_MultMtx43 / G3_LoadMtx43 / G3_LoadMtx44
    g3_cmds = {
        "G3_MultMtx33": 0x1A,
        "G3_MultMtx43": 0x19,
        "G3_LoadMtx43": 0x17,
        "G3_LoadMtx44": 0x16,
    }
    for name, cmd in g3_cmds.items():
        pat = [0xE59F100C, 0xE3A02000 | cmd, 0xE59FC008, 0xE5812000, 0xE12FFF1C, 0x04000400]
        hits = find_words(arm9, base, pat, start=0, end=static_end_off)
        syms[name] = hits[0] if hits else None

    # 5. ITCM: NNS_G3dGeBufferOP_N & NNS_G3dGeSendDL
    syms["NNS_G3dGeBufferOP_N"] = None
    syms["NNS_G3dGeSendDL"] = None
    if itcm:
        # Locate NNS_G3dGeSendDL by cmp r4, #0x100 (0xE3540C01) + push {r4,r5,lr} (0xE92D4030)
        send_hits = []
        for off in range(0, len(itcm) - 24, 4):
            if u32(itcm, off) == 0xE92D4030 and u32(itcm, off + 16) == 0xE3540C01:
                send_hits.append(itcm_base + off)
        if send_hits:
            send_va = send_hits[0]
            syms["NNS_G3dGeSendDL"] = send_va
            # NNS_G3dGeSendDL directly calls NNS_G3dGeBufferOP_N when sz < 0x100
            so = send_va - itcm_base
            for k in range(0, 0x80, 4):
                t = bl_target(send_va + k, u32(itcm, so + k))
                if t is not None and itcm_base <= t < itcm_base + len(itcm):
                    # Verify prologue push {..., lr}
                    if (u32(itcm, t - itcm_base) & 0xFFFF4000) == 0xE92D4000:
                        syms["NNS_G3dGeBufferOP_N"] = t
                        break

    # 6. GX_BeginLoadTex -> GX_LoadTex -> GX_EndLoadTex (via LCDC table 0x0000,0x0000,0x0000,0x6800)
    syms["GX_BeginLoadTex"] = None
    syms["GX_LoadTex"] = None
    syms["GX_EndLoadTex"] = None
    hw_pat = struct.pack("<HHHH", 0, 0, 0, 0x6800)
    pos = 0
    while pos < static_end_off and not syms["GX_BeginLoadTex"]:
        ro_idx = arm9.find(hw_pat, pos, static_end_off)
        if ro_idx == -1:
            break
        pos = ro_idx + 2
        if (ro_idx & 1) != 0:
            continue
        tbl_va = base + ro_idx
        ptr_hits = find_words(arm9, base, [tbl_va], start=0, end=static_end_off)
        if ptr_hits:
            fn = find_func_start(arm9, base, ptr_hits[0], max_back=0x100)
            if fn:
                syms["GX_BeginLoadTex"] = fn
                lt = find_func_start(arm9, base, fn - 0x20, max_back=0x200)
                if lt:
                    syms["GX_LoadTex"] = lt
                    et = find_func_start(arm9, base, lt - 0x10, max_back=0x100)
                    if et:
                        syms["GX_EndLoadTex"] = et

    # 7. GX_BeginLoadTexPltt -> GX_LoadTexPltt (via halfword table 0x0000,0x6880,0x6890,0x6880,0x6894)
    syms["GX_BeginLoadTexPltt"] = None
    syms["GX_LoadTexPltt"] = None
    pltt_pat = struct.pack("<HHHHH", 0, 0x6880, 0x6890, 0x6880, 0x6894)
    pr_idx = arm9.find(pltt_pat, 0, static_end_off)
    if pr_idx != -1:
        ptbl_va = base + pr_idx
        ptr_hits = find_words(arm9, base, [ptbl_va], start=0, end=static_end_off)
        if ptr_hits:
            fn = find_func_start(arm9, base, ptr_hits[0], max_back=0x100)
            if fn:
                syms["GX_BeginLoadTexPltt"] = fn
                lp = find_func_start(arm9, base, fn - 0x18, max_back=0x100)
                if lp:
                    syms["GX_LoadTexPltt"] = lp

    # Exclude already-hooked bulk functions + DMA async GX helpers from inline STR scanning
    skip_ranges: List[Tuple[int, int]] = []
    for k, span in [
        ("MI_CpuSend32", 0x18),
        ("G3_MultMtx33", 0x1C),
        ("G3_MultMtx43", 0x1C),
        ("G3_LoadMtx43", 0x1C),
        ("G3_LoadMtx44", 0x1C),
    ]:
        if syms.get(k):
            skip_ranges.append((syms[k], syms[k] + span))

    # Skip NitroSDK GX core / MI_SendGXCommandAsync* region around MI_CpuSend32 (0x380 B before it)
    if syms.get("MI_CpuSend32"):
        skip_ranges.append((syms["MI_CpuSend32"] - 0x380, syms["MI_CpuSend32"]))

    inline_sites = scan_inline_gx_stores(arm9, base, static_end_off, skip_ranges)

    return {
        "syms": syms,
        "inline_sites": inline_sites,
    }


def make_orig_stub(tramp_va: int, saved_insn: int, return_va: int) -> bytes:
    if is_pc_relative_arm(saved_insn):
        raise RuntimeError(f"Refusing to relocate PC-relative prologue instruction {saved_insn:#010x} for {return_va-4:#x}")
    return struct.pack("<III", saved_insn, 0xE51FF004, return_va)


def make_port_trampoline(site: dict) -> bytes:
    """
    Build a CPSR-preserving, register-aliasing-safe ARM trampoline for:
      str{cond} rV, [rB, #imm_off]
    Calls bifrost_hook_port_write(r0 = reg_addr, r1 = val).
    """
    rb = site["rb"]
    rv = site["rv"]
    imm_off = site["imm_off"]
    # Saved frame (push {r0, r1, r2, r3, r12, lr} = 24 B, then sub sp, #8; str r12, [sp] = +8 B):
    # Total 32 B pushed (8-byte aligned!)
    #   [sp +  0] = saved CPSR
    #   [sp +  8] = orig r0
    #   [sp + 12] = orig r1
    #   [sp + 16] = orig r2
    #   [sp + 20] = orig r3
    #   [sp + 24] = orig r12
    #   [sp + 28] = orig lr
    stack_slot = {0: 8, 1: 12, 2: 16, 3: 20, 12: 24}

    code: List[int] = [
        0xE92D500F,  # push {r0, r1, r2, r3, r12, lr}
        0xE10FC000,  # mrs r12, cpsr
        0xE24DD008,  # sub sp, sp, #8
        0xE58DC000,  # str r12, [sp]
    ]

    # r0 = orig rB
    if rb in stack_slot:
        code.append(0xE59D0000 | stack_slot[rb])  # ldr r0, [sp, #slot]
    else:
        code.append(0xE1A00000 | rb)              # mov r0, rB

    # Add/sub imm_off to r0
    if imm_off != 0:
        aoff = abs(imm_off)
        if aoff <= 0xFF:
            op = 0xE2800000 if imm_off > 0 else 0xE2400000
            code.append(op | aoff)
        elif (aoff & 3) == 0 and (aoff >> 2) <= 0xFF:
            op = 0xE2800F00 if imm_off > 0 else 0xE2400F00
            code.append(op | (aoff >> 2))
        else:
            raise RuntimeError(f"Unsupported STR offset {imm_off:#x} at {site['va']:#x}")

    # r1 = orig rV
    if rv in stack_slot:
        code.append(0xE59D1000 | stack_slot[rv])  # ldr r1, [sp, #slot]
    else:
        code.append(0xE1A01000 | rv)              # mov r1, rV

    # ldr r12, [pc, #16] -> points to literal word after return pop (+24 from ldr = PC + 16)
    code.append(0xE59FC010)  # ldr r12, [pc, #16]
    code.append(0xE12FFF3C)  # blx r12
    code.append(0xE59DC000)  # ldr r12, [sp]
    code.append(0xE28DD008)  # add sp, sp, #8
    code.append(0xE128F00C)  # msr cpsr_f, r12
    code.append(0xE8BD900F)  # pop {r0, r1, r2, r3, r12, pc}
    code.append(VEC_PORT_WRITE)

    return struct.pack(f"<{len(code)}I", *code)


def make_boot_stub(stub_va: int, cap_src_va: int, cap_len: int, tramp_src_va: int, tramp_len: int, orig_startup_va: int) -> bytes:
    """
    Compact ARM boot stub executed from _start (after MPU Region 1 = 16 MB,
    ITCM AutoLoad, and .bss zeroing, right before NitroStartUp).
    Copies bifrost_capture.bin -> 0x02400000, trampolines -> 0x02404000,
    flushes D-cache & invalidates I-cache, calls bifrost_cap_init(), then
    tail-calls orig NitroStartUp.
    """
    code: List[int] = []

    def emit(w: int) -> int:
        idx = len(code)
        code.append(w)
        return idx

    emit(0xE92D41F0)  # push {r4-r8, lr}
    p_cs = emit(0)    # ldr r4, =cap_src_va
    p_cd = emit(0)    # ldr r5, =CAP_CODE_BASE
    p_cl = emit(0)    # ldr r6, =cap_len
    emit(0xE0847006)  # add r7, r4, r6
    l1 = len(code)
    emit(0xE1540007)  # cmp r4, r7
    emit(0x34948004)  # ldrcc r8, [r4], #4
    emit(0x34858004)  # strcc r8, [r5], #4
    emit(0x3A000000 | ((l1 - (len(code) + 2)) & 0xFFFFFF))

    p_ts = emit(0)    # ldr r4, =tramp_src_va
    p_td = emit(0)    # ldr r5, =CAP_TRAMP_BASE
    p_tl = emit(0)    # ldr r6, =tramp_len
    emit(0xE0847006)  # add r7, r4, r6
    l2 = len(code)
    emit(0xE1540007)  # cmp r4, r7
    emit(0x34948004)  # ldrcc r8, [r4], #4
    emit(0x34858004)  # strcc r8, [r5], #4
    emit(0x3A000000 | ((l2 - (len(code) + 2)) & 0xFFFFFF))

    # Clean entire D-cache (ARM946E-S 4KB, 4-way, 32-byte line) -> or clean range
    # Simply clean & invalidate range 0x02400000..0x02408000 + drain + inval I-cache
    p_d0 = emit(0)    # ldr r4, =CAP_CODE_BASE
    p_d1 = emit(0)    # ldr r5, =CAP_CODE_BASE + 0x8000
    emit(0xE3A00000)  # mov r0, #0
    l3 = len(code)
    emit(0xEE074F3E)  # mcr p15, 0, r4, c7, c14, 1  (clean+inval D-line)
    emit(0xEE074F35)  # mcr p15, 0, r4, c7, c5, 1   (inval I-line)
    emit(0xE2844020)  # add r4, r4, #32
    emit(0xE1540005)  # cmp r4, r5
    emit(0x3A000000 | ((l3 - (len(code) + 2)) & 0xFFFFFF))
    emit(0xEE070F9A)  # mcr p15, 0, r0, c7, c10, 4  (drain write buffer)
    emit(0xEE070F15)  # mcr p15, 0, r0, c7, c5, 0   (inval entire I-cache)

    p_init = emit(0)  # ldr r4, =VEC_INIT
    emit(0xE12FFF34)  # blx r4
    emit(0xE8BD41F0)  # pop {r4-r8, lr}
    emit(0xE51FF004)  # ldr pc, [pc, #-4]
    emit(orig_startup_va)

    def bind_lit(insn_idx: int, rd: int, val: int) -> None:
        lit_idx = len(code)
        code.append(val & 0xFFFFFFFF)
        delta = (lit_idx - (insn_idx + 2)) * 4
        assert 0 <= delta <= 0xFFF
        code[insn_idx] = 0xE59F0000 | (rd << 12) | delta

    bind_lit(p_cs, 4, cap_src_va)
    bind_lit(p_cd, 5, CAP_CODE_BASE)
    bind_lit(p_cl, 6, cap_len)
    bind_lit(p_ts, 4, tramp_src_va)
    bind_lit(p_td, 5, CAP_TRAMP_BASE)
    bind_lit(p_tl, 6, tramp_len)
    bind_lit(p_d0, 4, CAP_CODE_BASE)
    bind_lit(p_d1, 5, CAP_CODE_BASE + 0x10000)
    bind_lit(p_init, 4, VEC_INIT)

    _ = stub_va
    return struct.pack(f"<{len(code)}I", *code)


def patch_rom(info: dict, analysis: dict, runtime_bin: bytes, out_path: pathlib.Path,
              wide: bool = True, diag: bool = True) -> None:
    if not info["secure_decrypted"]:
        raise RuntimeError("ARM9 secure area (0x4000..0x4800) appears Blowfish-encrypted! Decrypt first.")

    syms = analysis["syms"]
    required = [
        "mpu_region1_lit", "startup_bl_va", "startup_orig_target",
        "NNS_G3dGeBufferOP_N", "NNS_G3dGeSendDL", "MI_CpuSend32",
        "GX_LoadTex", "GX_LoadTexPltt", "GX_EndLoadTex",
    ]
    missing = [k for k in required if not syms.get(k)]
    if missing:
        raise RuntimeError(f"Missing required NitroSDK signatures: {missing}")

    if len(runtime_bin) < 0x80 or u32(runtime_bin, 0x40 + 0x1C) != CAP_CONFIG_MAGIC:
        raise RuntimeError("Invalid bifrost_capture.bin (missing 'BFRC' config magic at +0x5C)")

    base = info["arm9_ram"]
    itcm_file_off = info["itcm"]["file_off"]
    itcm_base = 0x01FF8000

    arm9 = bytearray(info["arm9_dec"])
    # Mark ModuleParams.comp_end = 0 (uncompressed static ARM9)
    put_u32(arm9, info["mp_off"] + 20, 0)

    # 1. Expand ALL CP15 MPU Region 1 literals (4 MB 0x0200002B / 8 MB 0x0200002D) -> 8 MB (0x0200002D)
    # Using 0x0200002D (8 MB: 0x02000000..0x027FFFFF) satisfies melonDS AND matches
    # nds-bootstrap v2.4.2's primary mpuInitRegion1Data1 signature so it expands Region 1 to 32 MB.
    mpu_lits = syms.get("mpu_region1_lits") or []
    if not mpu_lits:
        raise RuntimeError("No CP15 MPU Region 1 literals found!")
    for mva in mpu_lits:
        moff = mva - base
        old_val = u32(arm9, moff)
        if old_val not in (0x0200002B, 0x0200002D):
            raise RuntimeError(f"Unexpected MPU Region 1 literal {old_val:#x} at {mva:#x}")
        put_u32(arm9, moff, 0x0200002D)

    # 1b. Guard OS_InitArena hi-heap literal (0x023E0000 -> 0x023DF000) so nds-bootstrap's
    # patchHiHeapPointer() does not grow MKDS's heap to 0x027C0000 over 0x02400000!
    hi_heap_lits = syms.get("hi_heap_lits") or []
    for hva in hi_heap_lits:
        hoff = hva - base
        if u32(arm9, hoff) == 0x023E0000:
            put_u32(arm9, hoff, 0x023DF000)

    # 2. Prepare capture runtime + trampoline pool
    cap = bytearray(runtime_bin)
    if (len(cap) & 3) != 0:
        cap.extend(b"\x00" * (4 - (len(cap) & 3)))

    tramp = bytearray()

    def add_tramp(data: bytes) -> int:
        va = CAP_TRAMP_BASE + len(tramp)
        tramp.extend(data)
        if len(tramp) > CAP_TRAMP_MAX:
            raise RuntimeError(f"Trampoline pool overflow ({len(tramp)} > {CAP_TRAMP_MAX})")
        return va

    def hook_prologue_fn(va: int, is_itcm: bool, vec_va: int) -> int:
        off = (itcm_file_off + (va - itcm_base)) if is_itcm else (va - base)
        orig_insn = u32(arm9, off)
        stub_va = add_tramp(make_orig_stub(CAP_TRAMP_BASE + len(tramp), orig_insn, va + 4))
        put_u32(arm9, off, encode_arm_b(va, vec_va))
        return stub_va

    # Hook ITCM + ARM9 bulk functions with relocated prologue stubs
    orig_send_dl   = hook_prologue_fn(syms["NNS_G3dGeSendDL"],     True,  VEC_G3D_SEND_DL)
    orig_buf_op_n  = hook_prologue_fn(syms["NNS_G3dGeBufferOP_N"], True,  VEC_G3D_BUF_OP_N)
    orig_load_tex  = hook_prologue_fn(syms["GX_LoadTex"],          False, VEC_GX_LOAD_TEX)
    orig_load_pltt = hook_prologue_fn(syms["GX_LoadTexPltt"],      False, VEC_GX_LOAD_PLTT)
    orig_end_tex   = hook_prologue_fn(syms["GX_EndLoadTex"],       False, VEC_GX_END_TEX)

    # Hook MI_CpuSend32 directly (capture runtime implements word-copy itself)
    mi_off = syms["MI_CpuSend32"] - base
    put_u32(arm9, mi_off, encode_arm_b(syms["MI_CpuSend32"], VEC_MI_CPU_SEND32))

    # Hook G3_MultMtx33/43 & G3_LoadMtx43/44 directly (4 words each, no PC-rel relocation!)
    g3_specs = [
        ("G3_MultMtx33", 0x1A, 9),
        ("G3_MultMtx43", 0x19, 12),
        ("G3_LoadMtx43", 0x17, 12),
        ("G3_LoadMtx44", 0x16, 16),
    ]
    g3_hooked = 0
    for name, cmd, wcnt in g3_specs:
        va = syms.get(name)
        if not va:
            continue
        off = va - base
        # Replace body with: mov r1, #cmd; mov r2, #wcnt; ldr pc, [pc, #-4]; .word VEC_G3_MTX_HELPER
        put_u32(arm9, off + 0,  0xE3A01000 | cmd)
        put_u32(arm9, off + 4,  0xE3A02000 | wcnt)
        put_u32(arm9, off + 8,  0xE51FF004)
        put_u32(arm9, off + 12, VEC_G3_MTX_HELPER)
        g3_hooked += 1

    # Populate BifrostCapConfig at +0x40 inside bifrost_capture.bin
    cfg_flags = (1 if wide else 0) | (2 if diag else 0)
    struct.pack_into(
        "<8I", cap, 0x40,
        orig_send_dl,
        orig_buf_op_n,
        0,  # orig_mi_cpu_send32 (reimplemented inline)
        orig_load_tex,
        orig_load_pltt,
        orig_end_tex,
        cfg_flags,
        CAP_CONFIG_MAGIC,
    )

    # 3. Patch all inline STR{cond} rV, [rB, #off] targeting 0x04000400..0x0400057C
    inline_patched = 0
    for site in analysis["inline_sites"]:
        tr_va = add_tramp(make_port_trampoline(site))
        put_u32(arm9, site["off"], encode_arm_b(site["va"], tr_va, link=True, cond=site["cond"]))
        inline_patched += 1

    # 4. Append boot stub + capture runtime + trampolines right after static_bss_end
    payload_start_off = info["bss_end"] - base
    if len(arm9) < payload_start_off:
        arm9.extend(b"\x00" * (payload_start_off - len(arm9)))
    else:
        payload_start_off = (len(arm9) + 3) & ~3
        arm9.extend(b"\x00" * (payload_start_off - len(arm9)))

    # Reserve placeholder for boot stub (compute exact size with dummy values first)
    stub_va = base + payload_start_off
    dummy_stub = make_boot_stub(stub_va, 0, 0, 0, 0, 0)
    cap_src_off = payload_start_off + len(dummy_stub)
    tramp_src_off = cap_src_off + len(cap)
    boot_stub = make_boot_stub(
        stub_va,
        base + cap_src_off,
        len(cap),
        base + tramp_src_off,
        len(tramp),
        syms["startup_orig_target"],
    )
    assert len(boot_stub) == len(dummy_stub)
    arm9.extend(boot_stub)
    arm9.extend(cap)
    arm9.extend(tramp)

    # Hook _start's NitroStartUp BL -> boot_stub
    bl_off = syms["startup_bl_va"] - base
    put_u32(arm9, bl_off, encode_arm_b(syms["startup_bl_va"], stub_va, link=True))

    # 5. Write patched ROM: prefer unused 0xFF tail inside existing power-of-2 ROM
    rom = bytearray(info["rom"])
    last_non_ff = len(rom) - 1
    while last_non_ff >= 0 and rom[last_non_ff] == 0xFF:
        last_non_ff -= 1
    tail_off = (last_non_ff + 0x200) & ~0x1FF

    if tail_off + len(arm9) <= len(rom):
        new_arm9_off = tail_off
        rom[new_arm9_off:new_arm9_off + len(arm9)] = arm9
        new_rom_used = new_arm9_off + len(arm9)
    else:
        new_arm9_off = (len(rom) + 0x1FF) & ~0x1FF
        rom.extend(b"\xFF" * (new_arm9_off - len(rom)))
        rom.extend(arm9)
        new_rom_used = len(rom)
        pow2 = 1 << 17  # min 128 KB
        while pow2 < new_rom_used:
            pow2 <<= 1
        if len(rom) < pow2:
            rom.extend(b"\xFF" * (pow2 - len(rom)))
        cap_byte = (pow2 >> 17).bit_length() - 1
        rom[0x14] = cap_byte

    # Update NDS header fields & Header CRC-16 (0x000..0x15D -> 0x15E)
    struct.pack_into("<I", rom, 0x20, new_arm9_off)
    struct.pack_into("<I", rom, 0x2C, len(arm9))
    struct.pack_into("<I", rom, 0x80, new_rom_used)
    hdr_crc = crc16_modbus(bytes(rom[:0x15E]))
    struct.pack_into("<H", rom, 0x15E, hdr_crc)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(rom)

    print(f"[+] Patched {out_path} ({len(rom):,} bytes)")
    print(f"    ARM9 relocated : {new_arm9_off:#x} ({len(arm9):,} bytes, uncompressed)")
    print(f"    Header CRC-16  : {hdr_crc:#06x}")
    print(f"    MPU Region 1   : {[hex(x) for x in mpu_lits]} -> 0x0200002D (8 MB, nds-bootstrap compatible)")
    print(f"    Hi-Heap guard  : {[hex(x) for x in hi_heap_lits]} -> 0x023DF000 (protects 0x02400000)")
    print(f"    Boot stub      : {stub_va:#x} ({len(boot_stub)} B), cap={len(cap)} B, tramp={len(tramp)}/{CAP_TRAMP_MAX} B")
    print(f"    Hooks installed: SendDL={syms['NNS_G3dGeSendDL']:#x}, BufOP_N={syms['NNS_G3dGeBufferOP_N']:#x}, "
          f"CpuSend32={syms['MI_CpuSend32']:#x}, G3Mtx={g3_hooked}/4")
    print(f"    Tex hooks      : LoadTex={syms['GX_LoadTex']:#x}, LoadPltt={syms['GX_LoadTexPltt']:#x}, EndTex={syms['GX_EndLoadTex']:#x}")
    print(f"    Inline GX STRs : {inline_patched} patched (0x04000400..0x0400057C)")
    print(f"    Aspect mode    : {'15:9 widescreen (400x240)' if wide else '4:3 pillarbox (320x240)'}")
    print(f"    Diag LEDs      : {'ENABLED (G3 6-LED overlay)' if diag else 'DISABLED'}")


def cmd_analyze(args: argparse.Namespace) -> int:
    info = parse_rom(pathlib.Path(args.rom))
    analysis = analyze_rom(info)
    print(f"=== Bifrost NitroSDK Analysis: {info['title']} ({info['code']}) ===")
    print(f"  ARM9 RAM       : {info['arm9_ram']:#x}, comp={info['was_compressed']}, size_dec={len(info['arm9_dec']):#x}")
    print(f"  Secure Area    : {'DECRYPTED (safe to relocate)' if info['secure_decrypted'] else 'ENCRYPTED!'}")
    print(f"  SDK Version    : {info['sdk_ver']:#010x}")
    print(f"  Static BSS     : {info['bss_start']:#x}..{info['bss_end']:#x}")
    if info["itcm"]:
        it = info["itcm"]
        print(f"  ITCM AutoLoad  : dest={it['dest']:#x} size={it['size']:#x} file_off={it['file_off']:#x}")
    print(f"  ARM9 Overlays  : {len(info['overlays'])}")
    print("\nDiscovered NitroSDK Signatures:")
    for k, v in analysis["syms"].items():
        if isinstance(v, list):
            print(f"  {k:<22s}: {[hex(x) for x in v]}")
        else:
            print(f"  {k:<22s}: {hex(v) if v is not None else 'NOT FOUND'}")
    print(f"\nInline GX STR sites (0x04000400..0x0400057C): {len(analysis['inline_sites'])}")
    by_reg: Dict[int, int] = {}
    for s in analysis["inline_sites"]:
        by_reg[s["reg_addr"]] = by_reg.get(s["reg_addr"], 0) + 1
    for r in sorted(by_reg):
        print(f"  {r:#010x}: {by_reg[r]} STR sites")
    return 0


def cmd_patch(args: argparse.Namespace) -> int:
    info = parse_rom(pathlib.Path(args.rom))
    analysis = analyze_rom(info)
    runtime_bin = pathlib.Path(args.runtime).read_bytes()
    patch_rom(info, analysis, runtime_bin, pathlib.Path(args.out),
              wide=(not args.pillarbox), diag=(not args.no_diag))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Project Bifrost automated NitroSDK ROM analyzer & patcher")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_an = sub.add_parser("analyze", help="Analyze an NDS ROM for NitroSDK GX/Tex/MPU hooks")
    p_an.add_argument("rom", help="Input .nds ROM path")
    p_an.set_defaults(func=cmd_analyze)

    p_pa = sub.add_parser("patch", help="Patch an NDS ROM with the Bifrost ARM9 capture runtime")
    p_pa.add_argument("rom", help="Input .nds ROM path")
    p_pa.add_argument("out", help="Output patched .nds ROM path")
    p_pa.add_argument("--runtime", default=str(SCRIPT_DIR.parent / "nds_capture" / "build" / "bifrost_capture.bin"),
                      help="Path to flat bifrost_capture.bin")
    p_pa.add_argument("--pillarbox", action="store_true", help="Flag packets for 4:3 (320x240) instead of 15:9")
    p_pa.add_argument("--no-diag", action="store_true", help="Disable Top-Screen diagnostic LED overlay flag")
    p_pa.set_defaults(func=cmd_patch)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
