#!/usr/bin/env python3
"""
twlbg_tool.py — BLZ-Aware TwlBg.cxi Inspector, Decompressor, Compressor & Patcher

Prevents the BLZ stream corruption bug by transparently handling Nintendo 3DS
Backward-LZ77 (BLZ) .code compression, verifying in-place decompression safety
(dst >= src invariant), and updating ExeFS + NCCH SHA-256 hashes.

Also provides `patch-rtcom` to relocate TWPatch RTCom's dynamic plugin page
from XN AXI WRAM (0x00201000, which Prefetch-Aborts on stock/Luma TWL_FIRM
without a custom /luma/twl.firm) into TwlBg's boot-mapped RWX code segment
(0x0012F000), replacing CMD 0x42's broken runtime `svc 0x7A` with a user-mode
L1 D-cache eviction sweep.

Usage:
  python3 tools/twlbg_tool.py info        <TwlBg.cxi>
  python3 tools/twlbg_tool.py extract     <TwlBg.cxi> <out_decomp.bin>
  python3 tools/twlbg_tool.py decompress  <in_comp.bin> <out_decomp.bin>
  python3 tools/twlbg_tool.py compress    <in_decomp.bin> <out_comp.bin>
  python3 tools/twlbg_tool.py repack       <orig.cxi> <patched_decomp.bin> <out.cxi>
  python3 tools/twlbg_tool.py patch-rtcom  <orig.cxi> <out.cxi>
  python3 tools/twlbg_tool.py embed-plugin <orig.cxi> <plugin.bin> <out.cxi>
  python3 tools/twlbg_tool.py embed-inner  <orig.cxi> <plugin.bin> <out.cxi>
  python3 tools/twlbg_tool.py patch-dbg    <orig.cxi> <out.cxi>
"""

import argparse
import hashlib
import struct
from typing import Optional, Tuple

RTCOM_SIGNATURE = bytes.fromhex("ffb44646774610e007b50321")
INNER_CAVE_OFFSET_FROM_RTCOM = 0xE0  # 0x00100540 + 0xE0 = 0x00100620 (file 0x0031F660)
INNER_CAVE_RUNTIME_VA = 0x00100620
INNER_CAVE_THUMB_ENTRY = INNER_CAVE_RUNTIME_VA | 1  # 0x00100621
INNER_CAVE_SIZE = 252  # 0xFC bytes (0x00100620..0x0010071B)
# Self-contained 52-byte Thumb-1 PING + PEEK32 handler placed at N3DS RTCom +0x8C
# (0x0031F60C..0x0031F63F; zero external jumps, zero stack push/pop):
#   step 0    : 0x10 -> 0xB1 (PING), other (0x40) -> inc step_idx & echo
#   steps 1..4: store addr LE bytes into peek_buf (+0xB8); step 4 reads *(u32*)addr
#   steps 5..8: return val LE bytes 0..3 from peek_buf (+0xBC)
BIFROST_INLINE_DBG_STUB = bytes.fromhex(
    "d9b2002a03d110290cd1b121ece707a3"
    "013a032a05d8995404d11a6812685a60"
    "00e0995c426801324260dde700000000"
    "00000000"
)
BIFROST_INLINE_DBG_MAGIC = BIFROST_INLINE_DBG_STUB[:8]
DSFATAL_ANCHOR = b"DsFatalError.bclyt"
DSFATAL_CAVE_OFFSET_FROM_ANCHOR = -0x150
DSFATAL_CAVE_SIZE = 0x284  # 644 bytes
STOCK_RTCOM_PLUGIN_BASE = 0x00201000
BIFROST_RTCOM_PLUGIN_BASE = 0x0012F000
BIFROST_INNER_END_VA = 0x00130000
BIFROST_INNER_SVC7A_SIZE = 0x00030000
# Stage 4a boot-time C renderer placement (N3DS TwlBg_n3ds.cxi):
STAGE4_BOOT_CALLSITE_VA = 0x00300166
STAGE4_BOOT_STOCK_BYTES = bytes.fromhex("05f03ce9")  # blx 0x003053E0 (svc 0x7A)
STAGE4_BOOT_HELPER_VA = 0x00302728
STAGE4_SVC7A_STUB_VA = 0x003053E0
STAGE4_RODATA_SRC_VA = 0x00394000
STAGE4_RUNTIME_DST_VA = 0x0012F000
STAGE4_VSYNC_ENTRY_VA = 0x0012F004
STAGE4_MAX_BYTES = 0x10000  # 64 KB (0x0012F000..0x0013EFFF, from .rodata 0x00394000..0x003A3FFF)
STAGE4_SWAP_CALLSITE_VA = 0x00106090
STAGE4_SWAP_FILE_VA = 0x003250D0
STAGE4_SWAP_STOCK_BYTES = bytes.fromhex("02f016fc")  # bl 0x001088C0
STAGE4_VSYNC_CALLSITE_VA = 0x00103E18
STAGE4_VSYNC_FILE_VA = 0x00322E58
STAGE4_VSYNC_STOCK_BYTES = bytes.fromhex("02f032fb")  # bl 0x00106480
# Thumb-1 user-mode L1 D-cache eviction sweep for RTCom CMD 0x42 (6 bytes, keeping trailing b.n):
#   3b20 : subs r3, #32          (r3 enters as 0x4200 = 528 * 32 when param_byte == 0x00)
#   58c1 : ldr  r1, [r0, r3]     (reads 16,896 B at [0x0010060C + r3], does not alter Z flag)
#   d1fc : bne.n -8              (loops 528 times until r3 == 0, then branches to reply handler)
BIFROST_CMD42_SWEEP_BYTES = bytes.fromhex("203bc158fcd1")


def parse_ncch_and_exheader(cxi: bytes) -> dict:
    if len(cxi) < 0xA00 or cxi[0x100:0x104] != b"NCCH":
        raise ValueError("Input is not a valid NCCH/CXI container.")

    content_mu = struct.unpack_from("<I", cxi, 0x104)[0]
    program_id = struct.unpack_from("<Q", cxi, 0x118)[0]
    exefs_off_mu, exefs_size_mu = struct.unpack_from("<II", cxi, 0x1A0)

    exh = cxi[0x200:0xA00]
    title = exh[0:8].decode("latin1").rstrip("\x00")
    sci_flags = exh[0x0D]
    is_compressed = bool(sci_flags & 0x01)

    text_addr, text_pages, text_size = struct.unpack_from("<III", exh, 0x10)
    stack_size = struct.unpack_from("<I", exh, 0x1C)[0]
    ro_addr, ro_pages, ro_size = struct.unpack_from("<III", exh, 0x20)
    data_addr, data_pages, data_size = struct.unpack_from("<III", exh, 0x30)
    bss_size = struct.unpack_from("<I", exh, 0x3C)[0]

    svcs = []
    for i in range(28):
        desc = struct.unpack_from("<I", exh, 0x370 + i * 4)[0]
        if (desc >> 27) == 0x1E:
            tbl = (desc >> 24) & 7
            mask = desc & 0xFFFFFF
            for bit in range(24):
                if (mask >> bit) & 1:
                    svcs.append(tbl * 24 + bit)

    exefs_off = exefs_off_mu * 512
    ehdr = cxi[exefs_off : exefs_off + 0x200]
    entry_name = ehdr[0:8].decode("latin1").rstrip("\x00")
    code_rel_off, code_comp_size = struct.unpack_from("<II", ehdr, 8)
    if entry_name != ".code":
        raise ValueError(f"Expected ExeFS entry 0 to be '.code', got '{entry_name}'.")

    return {
        "title": title,
        "program_id": program_id,
        "content_bytes": content_mu * 512,
        "is_compressed": is_compressed,
        "sci_flags": sci_flags,
        "text": (text_addr, text_pages, text_size),
        "rodata": (ro_addr, ro_pages, ro_size),
        "data": (data_addr, data_pages, data_size),
        "expected_decomp_size": text_size + ro_size + data_size,
        "bss_size": bss_size,
        "stack_size": stack_size,
        "svcs": svcs,
        "exefs_off": exefs_off,
        "exefs_size": exefs_size_mu * 512,
        "code_start": exefs_off + 0x200 + code_rel_off,
        "code_size": code_comp_size,
    }


def blz_decompress(data: bytes, verify_inplace: bool = True) -> Tuple[bytes, int]:
    """
    Decompresses Nintendo 3DS Backward-LZ77 (BLZ) .code payload.
    Returns (decompressed_bytes, uncompressed_prefix_length).
    """
    if len(data) < 8:
        raise ValueError("BLZ buffer too small.")

    inc_hdr, add_size = struct.unpack_from("<II", data, len(data) - 8)
    comp_size = inc_hdr & 0xFFFFFF
    hdr_len = inc_hdr >> 24
    if hdr_len < 8 or comp_size > len(data) or comp_size < hdr_len:
        raise ValueError(
            f"Invalid BLZ footer: comp_size=0x{comp_size:X}, hdr_len={hdr_len}, add_size=0x{add_size:X}"
        )

    total_out = len(data) + add_size
    out = bytearray(total_out)
    out[: len(data)] = data

    src = len(data) - hdr_len
    src_end = len(data) - comp_size
    dst = total_out

    while dst > src_end:
        if src <= src_end:
            raise ValueError(
                f"BLZ stream underrun: src=0x{src:X} hit src_end=0x{src_end:X} with dst=0x{dst:X}"
            )
        src -= 1
        flags = out[src]
        for _ in range(8):
            if dst <= src_end:
                break
            if (flags & 0x80) == 0:
                src -= 1
                dst -= 1
                if verify_inplace and dst < src:
                    raise ValueError(f"BLZ in-place violation (literal): dst=0x{dst:X} < src=0x{src:X}")
                out[dst] = out[src]
            else:
                src -= 2
                info = (out[src + 1] << 8) | out[src]
                count = (info >> 12) + 3
                disp = (info & 0xFFF) + 3
                for _ in range(count):
                    dst -= 1
                    if verify_inplace and dst < src:
                        raise ValueError(f"BLZ in-place violation (match): dst=0x{dst:X} < src=0x{src:X}")
                    if dst + disp >= total_out:
                        raise ValueError(f"BLZ back-reference out of bounds at dst=0x{dst:X}, disp=0x{disp:X}")
                    out[dst] = out[dst + disp]
                    if dst <= src_end:
                        break
            flags = (flags << 1) & 0xFF

    if src != src_end or dst != src_end:
        raise ValueError(
            f"BLZ stream desynchronized: final src=0x{src:X}, dst=0x{dst:X}, expected 0x{src_end:X}"
        )

    return bytes(out), src_end


def _blz_compress_once(raw: bytes, prefix_keep: int) -> Tuple[Optional[bytes], int]:
    n = len(raw)
    prefix_keep = max(4, min(prefix_keep, n))

    tokens = []
    head = [-1] * 65536
    prev_link = [-1] * n

    def h3(p: int) -> int:
        return ((raw[p] << 8) ^ (raw[p + 1] << 4) ^ raw[p + 2]) & 0xFFFF

    for i in range(n - 3, max(0, prefix_keep - 20) - 1, -1):
        hv = h3(i)
        prev_link[i] = head[hv]
        head[hv] = i

    pos = n
    while pos > prefix_keep:
        max_len = min(18, pos - prefix_keep)
        best_len = 2
        best_disp = 0

        if max_len >= 3:
            anchor = pos - 3
            cand = prev_link[anchor]
            limit = min(n - 3, anchor + 0x1002)
            steps = 0
            while cand != -1 and cand <= limit and steps < 96:
                disp = cand - anchor
                if disp >= 3:
                    mlen = 0
                    while (
                        mlen < max_len
                        and raw[pos - 1 - mlen] == raw[pos + disp - 1 - mlen]
                    ):
                        mlen += 1
                    if mlen > best_len:
                        best_len = mlen
                        best_disp = disp
                        if best_len == max_len:
                            break
                cand = prev_link[cand]
                steps += 1

        if best_len >= 3:
            info = ((best_len - 3) << 12) | ((best_disp - 3) & 0xFFF)
            tokens.append((True, bytes([info & 0xFF, (info >> 8) & 0xFF]), best_len))
            pos -= best_len
        else:
            pos -= 1
            tokens.append((False, bytes([raw[pos]]), 1))

    rev_stream = bytearray()
    progress = []
    raw_so_far = 0
    comp_so_far = 0

    for i in range(0, len(tokens), 8):
        chunk = tokens[i : i + 8]
        flag = 0
        flag_pos = len(rev_stream)
        rev_stream.append(0)
        comp_so_far += 1
        for bit_idx, (is_ref, payload, rlen) in enumerate(chunk):
            if is_ref:
                flag |= 0x80 >> bit_idx
                rev_stream.append(payload[1])
                rev_stream.append(payload[0])
                comp_so_far += 2
            else:
                rev_stream.append(payload[0])
                comp_so_far += 1
            raw_so_far += rlen
            progress.append((comp_so_far, raw_so_far))
        rev_stream[flag_pos] = flag

    comp_body = bytes(reversed(rev_stream))
    body_len = len(comp_body)

    max_violation = 0
    for c_used, r_used in progress:
        src_pos = prefix_keep + body_len - c_used
        dst_pos = n - r_used
        if src_pos > dst_pos:
            max_violation = max(max_violation, src_pos - dst_pos)

    if max_violation > 0:
        return None, max_violation

    unaligned_len = prefix_keep + body_len
    pad_len = (4 - (unaligned_len % 4)) % 4
    hdr_len = 8 + pad_len
    final_len = unaligned_len + hdr_len

    if final_len >= n:
        raise RuntimeError("Compressed BLZ output is not smaller than raw input.")

    comp_size = body_len + hdr_len
    add_size = n - final_len
    footer = struct.pack("<II", (hdr_len << 24) | comp_size, add_size)

    result = raw[:prefix_keep] + comp_body + (b"\xFF" * pad_len) + footer

    verify_raw, verify_prefix = blz_decompress(result, verify_inplace=True)
    if verify_raw != raw or verify_prefix != prefix_keep:
        raise AssertionError("BLZ round-trip self-verification failed!")

    return result, 0


def blz_compress(raw: bytes, prefix_keep: int = 0xB0C) -> bytes:
    """
    Compresses a decompressed 3DS .code binary using Nintendo Backward-LZ77 (BLZ),
    preserving an uncompressed prefix (default 0xB0C bytes) and guaranteeing the
    Kernel11 in-place decompression safety invariant (dst >= src at every step).
    """
    cur_prefix = prefix_keep
    for _ in range(5):
        result, max_violation = _blz_compress_once(raw, cur_prefix)
        if result is not None:
            return result
        cur_prefix += max_violation + 64
    raise RuntimeError(
        f"BLZ in-place overlap ({max_violation} B) persisted up to prefix 0x{cur_prefix:X}."
    )


def find_dsfatal_cave(decomp: bytes, text_va: int = 0x00300000) -> Tuple[int, int, int]:
    """
    Locates the unused DsFatalError vtable code cave inside TwlBg.cxi .text.
    Returns (cave_off, cave_va, cave_size).
      - N3DS: string @ 0x00302878 -> cave @ 0x00302728 (644 B)
      - O3DS: string @ 0x0030280C -> cave @ 0x003026BC (644 B)
    If the anchor string was already overwritten by a previously embedded plugin,
    recovers the cave address from RTCom's plugin_base literal.
    """
    idx = decomp.find(DSFATAL_ANCHOR)
    if idx != -1:
        cave_off = idx + DSFATAL_CAVE_OFFSET_FROM_ANCHOR
        if cave_off < 0 or (cave_off % 4) != 0 or cave_off + DSFATAL_CAVE_SIZE > len(decomp):
            raise ValueError(
                f"Computed DsFatalError cave offset 0x{cave_off:X} is invalid or out of bounds."
            )
        return cave_off, text_va + cave_off, DSFATAL_CAVE_SIZE

    rtcom_off = decomp.find(RTCOM_SIGNATURE)
    if rtcom_off != -1:
        end = min(len(decomp) - 3, rtcom_off + 0x100)
        for off in range(rtcom_off, end, 2):
            val = struct.unpack_from("<I", decomp, off)[0]
            base = val & ~1
            if 0x00302500 <= base < 0x00302A00:
                cave_off = base - text_va
                if 0 <= cave_off and cave_off + DSFATAL_CAVE_SIZE <= len(decomp):
                    return cave_off, base, DSFATAL_CAVE_SIZE

    raise ValueError("Could not locate 'DsFatalError.bclyt' anchor or embedded cave in TwlBg .code.")


def inspect_rtcom_plugin_base(decomp: bytes, rtcom_off: int, text_va: int = 0x00300000) -> Optional[int]:
    if rtcom_off < 0:
        return None
    end = min(len(decomp) - 3, rtcom_off + 0x100)
    for off in range(rtcom_off, end, 2):
        val = struct.unpack_from("<I", decomp, off)[0]
        if val in (BIFROST_RTCOM_PLUGIN_BASE, STOCK_RTCOM_PLUGIN_BASE, INNER_CAVE_THUMB_ENTRY, INNER_CAVE_RUNTIME_VA):
            return val
        if 0x00302500 <= (val & ~1) < 0x00302A00:
            return val
    return None


def is_inner_embedded_rtcom(decomp: bytes, rtcom_off: int) -> bool:
    if rtcom_off < 0 or rtcom_off + INNER_CAVE_OFFSET_FROM_RTCOM + 4 > len(decomp):
        return False
    pbase = struct.unpack_from("<I", decomp, rtcom_off + 0xBC)[0]
    if pbase != INNER_CAVE_THUMB_ENTRY:
        return False
    cave_off = rtcom_off + INNER_CAVE_OFFSET_FROM_RTCOM
    return decomp[cave_off : cave_off + 4] != b"\x00\x00\x00\x00"


def embed_plugin_in_inner(
    decomp: bytes,
    plugin_bytes: bytes,
    text_va: int = 0x00300000,
) -> Tuple[bytes, dict]:
    """
    Embeds a compact Thumb-1 ARM11 plugin (<= 252 B) directly inside N3DS
    TwlBg's live, kernel-mapped 0x00100000 inner code segment at 0x00100620
    (file 0x0031F660, zero inner callers) and repoints RTCom [0x0031F63C] to
    0x00100621. Leaves CMD 0x44 beq (rt+0x6A = 19d0), startup_7a, and .bss untouched.
    """
    if len(plugin_bytes) == 0 or len(plugin_bytes) > INNER_CAVE_SIZE:
        raise ValueError(
            f"Plugin size ({len(plugin_bytes)} B) must be between 1 and {INNER_CAVE_SIZE} bytes."
        )
    buf = bytearray(decomp)
    rt = buf.find(RTCOM_SIGNATURE)
    if rt == -1:
        raise ValueError("TWPatch RTCom signature not found in TwlBg .code.")
    if rt + 0xC0 > len(buf) or bytes(buf[rt + 0x74 : rt + 0x78]) != bytes.fromhex("a9740420"):
        raise ValueError(
            f"RTCom layout at 0x{text_va + rt:08X} does not match N3DS RTCom (embed-inner is N3DS-only)."
        )

    cave_off = rt + INNER_CAVE_OFFSET_FROM_RTCOM
    buf[cave_off : cave_off + INNER_CAVE_SIZE] = plugin_bytes.ljust(INNER_CAVE_SIZE, b"\x00")
    old_pbase = struct.unpack_from("<I", buf, rt + 0xBC)[0]
    struct.pack_into("<I", buf, rt + 0xBC, INNER_CAVE_THUMB_ENTRY)
    return bytes(buf), {
        "rtcom_va": text_va + rt,
        "pbase_lit_va": text_va + rt + 0xBC,
        "cave_file_va": text_va + cave_off,
        "cave_runtime_va": INNER_CAVE_RUNTIME_VA,
        "cave_size": INNER_CAVE_SIZE,
        "plugin_size": len(plugin_bytes),
        "old_plugin_base": old_pbase,
        "new_plugin_base": INNER_CAVE_THUMB_ENTRY,
    }


def is_inline_dbg_rtcom(decomp: bytes, rtcom_off: int) -> bool:
    if rtcom_off < 0 or rtcom_off + 0xC0 > len(decomp):
        return False
    return decomp[rtcom_off + 0x8C : rtcom_off + 0x94] == BIFROST_INLINE_DBG_MAGIC


def patch_rtcom_inline_dbg(decomp: bytes, text_va: int = 0x00300000) -> Tuple[bytes, dict]:
    """
    Patches N3DS TWPatch RTCom (0x0031F580) in-place with a self-contained
    52-byte Thumb-1 PING + PEEK32 debugger inside +0x8C..+0xBF (zero external
    jumps, zero stack push/pop, zero 0x00300000 or 0x00202000 access on PING).
    """
    buf = bytearray(decomp)
    rt = buf.find(RTCOM_SIGNATURE)
    if rt == -1:
        raise ValueError("TWPatch RTCom signature not found in TwlBg .code.")
    if rt + 0xC0 > len(buf) or bytes(buf[rt + 0x74 : rt + 0x78]) != bytes.fromhex("a9740420"):
        raise ValueError(
            f"RTCom layout at 0x{text_va + rt:08X} does not match N3DS RTCom (patch-dbg is N3DS-only)."
        )
    if bytes(buf[rt + 0x68 : rt + 0x6C]) not in (
        bytes.fromhex("442919d0"),
        bytes.fromhex("44290fd0"),
    ):
        raise ValueError(
            f"Unexpected CMD 0x44 branch instruction at 0x{text_va + rt + 0x68:08X}."
        )

    buf[rt + 0x6A : rt + 0x6C] = bytes.fromhex("0fd0")  # beq +0x0F -> +0x8C (0x31F60C)
    buf[rt + 0x8C : rt + 0xC0] = BIFROST_INLINE_DBG_STUB
    return bytes(buf), {
        "rtcom_va": text_va + rt,
        "branch_va": text_va + rt + 0x6A,
        "stub_va": text_va + rt + 0x8C,
        "stub_size": len(BIFROST_INLINE_DBG_STUB),
    }


def is_embedded_plugin_base(decomp: bytes, pbase: Optional[int], text_va: int = 0x00300000) -> bool:
    if pbase is None:
        return False
    base = pbase & ~1
    if not (0x00302500 <= base < 0x00302A00):
        return False
    off = base - text_va
    if off < 0 or off + 4 > len(decomp):
        return False
    return decomp[off : off + 4] != b"\x00\x00\x00\x00"


def embed_plugin_in_text(
    decomp: bytes,
    plugin_bytes: bytes,
    text_va: int = 0x00300000,
    thumb: bool = True,
) -> Tuple[bytes, dict]:
    """
    Embeds a freestanding position-independent ARM11 plugin binary directly
    into TwlBg's kernel-mapped R-X .text cave (DsFatalError vtable region)
    and repoints TWPatch RTCom CMD 0x44's plugin_base literal to it.
    Leaves startup_7a, .bss, and CMD 0x42 completely untouched.
    """
    buf = bytearray(decomp)
    cave_off, cave_va, cave_size = find_dsfatal_cave(buf, text_va=text_va)
    if len(plugin_bytes) == 0 or len(plugin_bytes) > cave_size:
        raise ValueError(
            f"Plugin size ({len(plugin_bytes)} B) must be between 1 and {cave_size} bytes."
        )

    buf[cave_off : cave_off + cave_size] = plugin_bytes.ljust(cave_size, b"\x00")

    rtcom_off = buf.find(RTCOM_SIGNATURE)
    if rtcom_off == -1:
        raise ValueError("TWPatch RTCom signature not found in TwlBg .code.")

    rt_end = min(len(buf) - 3, rtcom_off + 0x100)
    pbase_off = None
    old_pbase = None
    for off in range(rtcom_off, rt_end + 4, 2):
        val = struct.unpack_from("<I", buf, off)[0]
        if val in (STOCK_RTCOM_PLUGIN_BASE, BIFROST_RTCOM_PLUGIN_BASE) or (
            0x00302500 <= val < 0x00302A00
        ):
            pbase_off = off
            old_pbase = val
            break
    if pbase_off is None:
        raise ValueError("Could not locate RTCom plugin_base literal.")

    new_pbase = cave_va | (1 if thumb else 0)
    struct.pack_into("<I", buf, pbase_off, new_pbase)

    info = {
        "rtcom_va": text_va + rtcom_off,
        "pbase_lit_va": text_va + pbase_off,
        "cave_va": cave_va,
        "cave_size": cave_size,
        "plugin_size": len(plugin_bytes),
        "old_plugin_base": old_pbase,
        "new_plugin_base": new_pbase,
        "thumb": thumb,
    }
    return bytes(buf), info


def patch_rtcom_rwx(decomp: bytes, text_va: int = 0x00300000) -> Tuple[bytes, dict]:
    """
    Relocates TWPatch RTCom's dynamic plugin page inside a decompressed TwlBg
    .code image from XN AXI WRAM (0x00201000) to TwlBg's boot-mapped RWX code
    segment (0x0012F000), and replaces CMD 0x42's broken runtime `svc 0x7A`
    with a user-mode L1 D-cache eviction sweep.
    """
    buf = bytearray(decomp)

    # 1. Locate startup_7a boot literal table in 0x300160..0x3001C8
    boot_found = None
    for off in range(0x160, min(len(buf) - 16, 0x1C8), 4):
        inner_src, svc7a_sz, bss_start, bss_sz = struct.unpack_from("<IIII", buf, off)
        if (
            0x0031E000 <= inner_src < 0x00320000
            and 0x00020000 <= svc7a_sz <= BIFROST_INNER_SVC7A_SIZE
            and 0x00120000 <= bss_start < 0x0012F000
            and 0 < bss_sz <= 0x00010000
        ):
            expected_end = bss_start + bss_sz
            bss_end_off = None
            for eoff in range(0x160, off, 4):
                if struct.unpack_from("<I", buf, eoff)[0] == expected_end:
                    bss_end_off = eoff
                    break
            if bss_end_off is not None:
                boot_found = (bss_end_off, off, inner_src, svc7a_sz, bss_start, bss_sz)
                break

    if boot_found is None:
        raise ValueError("Could not locate TwlBg boot svc 0x7A / inner .bss literal pool.")

    bss_end_off, lit_off, inner_src, old_svc7a_sz, bss_start, old_bss_sz = boot_found
    new_bss_sz = BIFROST_INNER_END_VA - bss_start

    struct.pack_into("<I", buf, bss_end_off, BIFROST_INNER_END_VA)
    struct.pack_into("<I", buf, lit_off + 4, BIFROST_INNER_SVC7A_SIZE)
    struct.pack_into("<I", buf, lit_off + 12, new_bss_sz)

    # 2. Locate RTCom handler
    rtcom_off = buf.find(RTCOM_SIGNATURE)
    if rtcom_off == -1:
        raise ValueError("TWPatch RTCom signature not found in TwlBg .code.")

    rt_end = min(len(buf) - 8, rtcom_off + 0x100)

    # 2a. Patch plugin base literal (0x00201000 -> 0x0012F000)
    pbase_off = None
    old_pbase = None
    for off in range(rtcom_off, rt_end + 4, 2):
        val = struct.unpack_from("<I", buf, off)[0]
        if val in (STOCK_RTCOM_PLUGIN_BASE, BIFROST_RTCOM_PLUGIN_BASE):
            pbase_off = off
            old_pbase = val
            break
    if pbase_off is None:
        raise ValueError("Could not locate RTCom plugin base literal (0x00201000).")

    struct.pack_into("<I", buf, pbase_off, BIFROST_RTCOM_PLUGIN_BASE)

    # 2b. Patch CMD 0x42 (replace `ldr r0,[pc,#imm]; ldr r1,[r0,#0x7c]; svc 0x7a` with D-cache sweep)
    cmd42_off = None
    for off in range(rtcom_off, rt_end, 2):
        chunk6 = bytes(buf[off : off + 6])
        branch_hi = buf[off + 7]
        is_stock_cmd42 = (
            chunk6[1] == 0x48
            and chunk6[2:6] == bytes.fromhex("c16f7adf")
            and branch_hi == 0xE7
        )
        is_patched_cmd42 = (chunk6 == BIFROST_CMD42_SWEEP_BYTES and branch_hi == 0xE7)
        if is_stock_cmd42 or is_patched_cmd42:
            cmd42_off = off
            break

    if cmd42_off is None:
        raise ValueError("Could not locate RTCom CMD 0x42 (`svc 0x7A`) instruction sequence.")

    buf[cmd42_off : cmd42_off + 6] = BIFROST_CMD42_SWEEP_BYTES

    info = {
        "rtcom_va": text_va + rtcom_off,
        "cmd42_va": text_va + cmd42_off,
        "pbase_lit_va": text_va + pbase_off,
        "old_plugin_base": old_pbase,
        "new_plugin_base": BIFROST_RTCOM_PLUGIN_BASE,
        "old_svc7a_size": old_svc7a_sz,
        "new_svc7a_size": BIFROST_INNER_SVC7A_SIZE,
        "bss_start": bss_start,
        "old_bss_end": bss_start + old_bss_sz,
        "new_bss_end": BIFROST_INNER_END_VA,
    }
    return bytes(buf), info


def encode_thumb_bl(src_va: int, dst_va: int) -> bytes:
    diff = dst_va - (src_va + 4)
    if diff < -0x400000 or diff >= 0x400000 or (diff & 1) != 0:
        raise ValueError(f"Thumb BL target 0x{dst_va:08X} out of range from 0x{src_va:08X}.")
    hi = 0xF000 | ((diff >> 12) & 0x7FF)
    lo = 0xF800 | ((diff >> 1) & 0x7FF)
    return struct.pack("<HH", hi, lo)


def encode_thumb_blx(src_va: int, dst_va: int) -> bytes:
    pc_aligned = (src_va + 4) & ~3
    diff = dst_va - pc_aligned
    if diff < -0x400000 or diff >= 0x400000 or (diff & 3) != 0:
        raise ValueError(f"Thumb BLX target 0x{dst_va:08X} out of range from 0x{src_va:08X}.")
    hi = 0xF000 | ((diff >> 12) & 0x7FF)
    lo = 0xE800 | ((diff >> 1) & 0x7FE)
    return struct.pack("<HH", hi, lo)


def is_stage4_renderer_embedded(decomp: bytes, text_va: int = 0x00300000) -> Optional[int]:
    boot_off = STAGE4_BOOT_CALLSITE_VA - text_va
    swap_off = STAGE4_SWAP_FILE_VA - text_va
    vsync_off = STAGE4_VSYNC_FILE_VA - text_va
    helper_off = STAGE4_BOOT_HELPER_VA - text_va
    if swap_off + 4 > len(decomp) or vsync_off + 4 > len(decomp) or helper_off + 48 > len(decomp):
        return None
    if bytes(decomp[boot_off : boot_off + 4]) != encode_thumb_bl(STAGE4_BOOT_CALLSITE_VA, STAGE4_BOOT_HELPER_VA):
        return None
    swap_bytes = bytes(decomp[swap_off : swap_off + 4])
    expect_swap_blx = encode_thumb_blx(STAGE4_SWAP_CALLSITE_VA, STAGE4_RUNTIME_DST_VA)
    expect_swap_bl = encode_thumb_bl(STAGE4_SWAP_CALLSITE_VA, STAGE4_RUNTIME_DST_VA)
    if swap_bytes == expect_swap_blx:
        if bytes(decomp[vsync_off : vsync_off + 4]) != encode_thumb_blx(STAGE4_VSYNC_CALLSITE_VA, STAGE4_VSYNC_ENTRY_VA):
            return None
    elif swap_bytes != expect_swap_bl:
        return None
    dst, src, length = struct.unpack_from("<III", decomp, helper_off + 0x24)
    if dst == STAGE4_RUNTIME_DST_VA and src == STAGE4_RODATA_SRC_VA and 0 < length <= STAGE4_MAX_BYTES:
        return length
    return None


def embed_stage4_renderer(
    decomp: bytes,
    renderer_bytes: bytes,
    text_va: int = 0x00300000,
) -> Tuple[bytes, dict]:
    """
    Embeds a compiled freestanding ARM11 C renderer (<= 64 KB, linked at
    0x0012F000 with dual ARM32 entry vectors at +0x00/+0x04) inside N3DS TwlBg
    .rodata (0x00394000), installs a 48-byte Thumb-1 boot copy + svc 0x7A helper
    at 0x00302728, hooks the boot svc 0x7A callsite at 0x00300166, hooks
    Top/Bottom swap at inner 0x00106090 -> BLX 0x0012F000, and hooks pre-VSync
    wait at inner 0x00103E18 -> BLX 0x0012F004.
    """
    if len(renderer_bytes) == 0 or len(renderer_bytes) > STAGE4_MAX_BYTES:
        raise ValueError(
            f"Renderer size ({len(renderer_bytes)} B) must be between 1 and {STAGE4_MAX_BYTES} bytes."
        )
    pad = (4 - (len(renderer_bytes) % 4)) % 4
    payload = renderer_bytes + (b"\x00" * pad)
    aligned_len = len(payload)

    buf = bytearray(decomp)
    boot_off = STAGE4_BOOT_CALLSITE_VA - text_va
    swap_off = STAGE4_SWAP_FILE_VA - text_va
    vsync_off = STAGE4_VSYNC_FILE_VA - text_va
    helper_off = STAGE4_BOOT_HELPER_VA - text_va
    rodata_off = STAGE4_RODATA_SRC_VA - text_va

    if bytes(buf[boot_off : boot_off + 4]) != STAGE4_BOOT_STOCK_BYTES:
        raise ValueError(
            f"Unexpected bytes at boot svc 0x7A callsite 0x{STAGE4_BOOT_CALLSITE_VA:08X}: "
            f"{bytes(buf[boot_off : boot_off + 4]).hex()} (expected {STAGE4_BOOT_STOCK_BYTES.hex()})."
        )
    if bytes(buf[swap_off : swap_off + 4]) != STAGE4_SWAP_STOCK_BYTES:
        raise ValueError(
            f"Unexpected bytes at swap callsite 0x{STAGE4_SWAP_CALLSITE_VA:08X} "
            f"(file 0x{STAGE4_SWAP_FILE_VA:08X}): "
            f"{bytes(buf[swap_off : swap_off + 4]).hex()} (expected {STAGE4_SWAP_STOCK_BYTES.hex()})."
        )
    if bytes(buf[vsync_off : vsync_off + 4]) != STAGE4_VSYNC_STOCK_BYTES:
        raise ValueError(
            f"Unexpected bytes at vsync callsite 0x{STAGE4_VSYNC_CALLSITE_VA:08X} "
            f"(file 0x{STAGE4_VSYNC_FILE_VA:08X}): "
            f"{bytes(buf[vsync_off : vsync_off + 4]).hex()} (expected {STAGE4_VSYNC_STOCK_BYTES.hex()})."
        )
    if rodata_off + aligned_len > len(buf):
        raise ValueError("Renderer payload exceeds .rodata bounds.")

    # 1. Place compiled renderer payload at .rodata 0x00394000 (unused DsFatalError data)
    buf[rodata_off : rodata_off + aligned_len] = payload

    # 2. Build 48-byte Thumb-1 boot helper at 0x00302728:
    #      push {r4, r5, r6, lr}
    #      blx  0x003053E0          ; stock svc 0x7A(0x00100000, 0x000281CC)
    #      ldr  r4, [pc, #28]       ; 0x0012F000
    #      ldr  r5, [pc, #28]       ; 0x00394000
    #      ldr  r6, [pc, #32]       ; aligned_len
    #      movs r1, #0
    #      b.n  +4
    #    loop:
    #      ldr  r2, [r5, r1]
    #      str  r2, [r4, r1]
    #      adds r1, r1, #4
    #    cond:
    #      cmp  r1, r6
    #      bcc.n loop
    #      mov  r0, r4
    #      mov  r1, r6
    #      blx  0x003053E0          ; svc 0x7A(0x0012F000, aligned_len)
    #      pop  {r4, r5, r6, pc}    ; restores r5=0 for .bss zero loop
    helper = bytearray()
    helper += bytes.fromhex("70b5")                                               # 0x00: push {r4-r6, lr}
    helper += encode_thumb_blx(STAGE4_BOOT_HELPER_VA + 0x02, STAGE4_SVC7A_STUB_VA)  # 0x02: blx 0x3053E0
    helper += bytes.fromhex("074c074d084e002102e06a586250091db142fad320463146")   # 0x06..0x1D
    helper += encode_thumb_blx(STAGE4_BOOT_HELPER_VA + 0x1E, STAGE4_SVC7A_STUB_VA)  # 0x1E: blx 0x3053E0
    helper += bytes.fromhex("70bd")                                               # 0x22: pop {r4-r6, pc}
    helper += struct.pack("<III", STAGE4_RUNTIME_DST_VA, STAGE4_RODATA_SRC_VA, aligned_len)
    assert len(helper) == 48
    buf[helper_off : helper_off + len(helper)] = helper

    # 3. Patch boot svc 0x7A callsite (0x00300166 -> bl 0x00302728)
    buf[boot_off : boot_off + 4] = encode_thumb_bl(STAGE4_BOOT_CALLSITE_VA, STAGE4_BOOT_HELPER_VA)

    # 4. Patch swap callsite (inner 0x00106090 -> blx 0x0012F000) & pre-VSync callsite (0x00103E18 -> blx 0x0012F004)
    buf[swap_off : swap_off + 4] = encode_thumb_blx(STAGE4_SWAP_CALLSITE_VA, STAGE4_RUNTIME_DST_VA)
    buf[vsync_off : vsync_off + 4] = encode_thumb_blx(STAGE4_VSYNC_CALLSITE_VA, STAGE4_VSYNC_ENTRY_VA)

    return bytes(buf), {
        "boot_callsite_va": STAGE4_BOOT_CALLSITE_VA,
        "boot_helper_va": STAGE4_BOOT_HELPER_VA,
        "rodata_src_va": STAGE4_RODATA_SRC_VA,
        "runtime_dst_va": STAGE4_RUNTIME_DST_VA,
        "swap_callsite_va": STAGE4_SWAP_CALLSITE_VA,
        "vsync_callsite_va": STAGE4_VSYNC_CALLSITE_VA,
        "vsync_entry_va": STAGE4_VSYNC_ENTRY_VA,
        "renderer_size": len(renderer_bytes),
        "aligned_size": aligned_len,
    }


def repack_cxi_bytes(orig_cxi: bytes, new_code: bytes) -> Tuple[bytes, int]:
    cxi = bytearray(orig_cxi)
    meta = parse_ncch_and_exheader(cxi)

    if meta["is_compressed"]:
        if len(new_code) != meta["expected_decomp_size"]:
            raise ValueError(
                f"Input decompressed code size 0x{len(new_code):X} must match ExHeader total 0x{meta['expected_decomp_size']:X}"
            )
        orig_comp = orig_cxi[meta["code_start"] : meta["code_start"] + meta["code_size"]]
        _, orig_prefix = blz_decompress(orig_comp, verify_inplace=True)
        payload = blz_compress(new_code, prefix_keep=max(0xB0C, orig_prefix))
    else:
        payload = new_code

    code_len = len(payload)
    aligned_len = (code_len + 0x1FF) & ~0x1FF
    padded_code = payload.ljust(aligned_len, b"\x00")

    exefs_off = meta["exefs_off"]
    struct.pack_into("<I", cxi, exefs_off + 12, code_len)
    cxi[exefs_off + 0x1E0 : exefs_off + 0x200] = hashlib.sha256(payload).digest()
    cxi[0x160:0x180] = hashlib.sha256(cxi[exefs_off : exefs_off + 0x200]).digest()

    code_start = exefs_off + 0x200
    final_cxi = cxi[:code_start] + padded_code

    struct.pack_into("<I", final_cxi, 0x104, len(final_cxi) // 512)
    struct.pack_into("<I", final_cxi, 0x1A4, (0x200 + aligned_len) // 512)
    return bytes(final_cxi), code_len


def cmd_info(args):
    with open(args.cxi, "rb") as f:
        cxi = f.read()
    meta = parse_ncch_and_exheader(cxi)
    code_raw = cxi[meta["code_start"] : meta["code_start"] + meta["code_size"]]

    print(f"=== CXI Summary: {args.cxi} ===")
    print(f"  Title             : {meta['title']}")
    print(f"  Program ID        : 0x{meta['program_id']:016X}")
    print(f"  CXI Size          : 0x{meta['content_bytes']:X} ({meta['content_bytes']} bytes)")
    print(f"  SCI Flags         : 0x{meta['sci_flags']:02X} (BLZ Compressed: {meta['is_compressed']})")
    t_a, t_p, t_s = meta["text"]
    r_a, r_p, r_s = meta["rodata"]
    d_a, d_p, d_s = meta["data"]
    print(f"  .text             : VAddr 0x{t_a:08X}, Size 0x{t_s:06X} ({t_p} pages)")
    print(f"  .rodata           : VAddr 0x{r_a:08X}, Size 0x{r_s:06X} ({r_p} pages)")
    print(f"  .data             : VAddr 0x{d_a:08X}, Size 0x{d_s:06X} ({d_p} pages)")
    print(f"  .bss / stack      : 0x{meta['bss_size']:X} / 0x{meta['stack_size']:X}")
    print(f"  ExeFS .code size  : 0x{meta['code_size']:X}")
    print(f"  Expected Decomp   : 0x{meta['expected_decomp_size']:X}")
    high_svcs = [f"0x{s:02X}" for s in meta["svcs"] if s >= 0x70]
    print(f"  Privileged SVCs   : {', '.join(high_svcs) if high_svcs else 'None'}")

    if meta["is_compressed"]:
        decomp, prefix_len = blz_decompress(code_raw, verify_inplace=True)
        print(f"  BLZ Verification  : OK (Decompressed 0x{len(decomp):X} bytes, Uncomp Prefix 0x{prefix_len:X})")
    else:
        decomp = code_raw

    rtcom_off = decomp.find(RTCOM_SIGNATURE)
    if rtcom_off != -1:
        rtcom_va = t_a + rtcom_off
        if is_inner_embedded_rtcom(decomp, rtcom_off):
            tag = f"Plugin @ 0x{INNER_CAVE_THUMB_ENTRY:08X} (Thumb-1) [Bifrost embedded inner 0x{INNER_CAVE_THUMB_ENTRY:08X} ready]"
        elif is_inline_dbg_rtcom(decomp, rtcom_off):
            tag = f"Inline stub @ 0x{rtcom_va + 0x8C:08X} (Thumb-1) [Bifrost inline RTCom debugger ready]"
        else:
            pbase = inspect_rtcom_plugin_base(decomp, rtcom_off, text_va=t_a)
            if is_embedded_plugin_base(decomp, pbase, text_va=t_a):
                mode = "Thumb-1" if (pbase & 1) else "ARM"
                tag = f"Plugin @ 0x{pbase:08X} ({mode}) [Bifrost embedded .text ready]"
            elif pbase == BIFROST_RTCOM_PLUGIN_BASE:
                tag = f"Plugin RWX @ 0x{pbase:08X} [Legacy dynamic RWX — rebuild with embed-plugin]"
            elif pbase is not None:
                tag = f"Plugin @ 0x{pbase:08X} [Stock XN — needs patch-dbg/embed-plugin]"
            else:
                tag = "Plugin base unknown"
        print(f"  TWPatch RTCom     : DETECTED at VAddr 0x{rtcom_va:08X} ({tag})")
    else:
        print("  TWPatch RTCom     : Not detected (Stock TwlBg)")

    s4_len = is_stage4_renderer_embedded(decomp, text_va=t_a)
    if s4_len is not None:
        print(
            f"  Stage 4 Renderer  : EMBEDDED ({s4_len} / {STAGE4_MAX_BYTES} B @ "
            f"0x{STAGE4_RUNTIME_DST_VA:08X}, src 0x{STAGE4_RODATA_SRC_VA:08X}, "
            f"hook 0x{STAGE4_SWAP_CALLSITE_VA:08X})"
        )


def cmd_extract(args):
    with open(args.cxi, "rb") as f:
        cxi = f.read()
    meta = parse_ncch_and_exheader(cxi)
    code_raw = cxi[meta["code_start"] : meta["code_start"] + meta["code_size"]]

    if meta["is_compressed"]:
        decomp, prefix = blz_decompress(code_raw, verify_inplace=True)
        if len(decomp) != meta["expected_decomp_size"]:
            raise ValueError(
                f"Decompressed size 0x{len(decomp):X} != ExHeader size 0x{meta['expected_decomp_size']:X}"
            )
        print(f"[+] Extracted & BLZ-decompressed .code -> '{args.out}' (0x{len(decomp):X} bytes, prefix 0x{prefix:X})")
        out_bytes = decomp
    else:
        print(f"[+] Extracted uncompressed .code -> '{args.out}' (0x{len(code_raw):X} bytes)")
        out_bytes = code_raw

    with open(args.out, "wb") as f:
        f.write(out_bytes)


def cmd_decompress(args):
    with open(args.inp, "rb") as f:
        comp = f.read()
    decomp, prefix = blz_decompress(comp, verify_inplace=True)
    with open(args.out, "wb") as f:
        f.write(decomp)
    print(f"[+] Decompressed 0x{len(comp):X} -> 0x{len(decomp):X} bytes (prefix 0x{prefix:X}) -> '{args.out}'")


def cmd_compress(args):
    with open(args.inp, "rb") as f:
        raw = f.read()
    comp = blz_compress(raw)
    with open(args.out, "wb") as f:
        f.write(comp)
    print(f"[+] BLZ-compressed & verified 0x{len(raw):X} -> 0x{len(comp):X} bytes -> '{args.out}'")


def cmd_repack(args):
    with open(args.orig_cxi, "rb") as f:
        orig_cxi = f.read()
    with open(args.new_code, "rb") as f:
        new_code = f.read()

    print(f"[*] Compressing 0x{len(new_code):X} bytes with BLZ and verifying in-place safety...")
    final_cxi, code_len = repack_cxi_bytes(orig_cxi, new_code)

    with open(args.out_cxi, "wb") as f:
        f.write(final_cxi)

    print(f"[+] Repacked valid CXI -> '{args.out_cxi}' ({len(final_cxi)} bytes, compressed .code = 0x{code_len:X})")


def cmd_patch_rtcom(args):
    with open(args.orig_cxi, "rb") as f:
        orig_cxi = f.read()
    meta = parse_ncch_and_exheader(orig_cxi)
    code_raw = orig_cxi[meta["code_start"] : meta["code_start"] + meta["code_size"]]
    decomp, prefix = (
        blz_decompress(code_raw, verify_inplace=True)
        if meta["is_compressed"]
        else (code_raw, 0)
    )

    patched_decomp, info = patch_rtcom_rwx(decomp, text_va=meta["text"][0])
    print(
        f"[*] Patched RTCom @ 0x{info['rtcom_va']:08X}: "
        f"plugin 0x{info['old_plugin_base']:08X} -> 0x{info['new_plugin_base']:08X}, "
        f"boot svc 0x7A size 0x{info['old_svc7a_size']:X} -> 0x{info['new_svc7a_size']:X}, "
        f"CMD 0x42 @ 0x{info['cmd42_va']:08X} -> L1 D-cache sweep"
    )
    print(f"[*] Recompressing 0x{len(patched_decomp):X} bytes (prefix 0x{prefix:X}) & verifying BLZ safety...")
    final_cxi, code_len = repack_cxi_bytes(orig_cxi, patched_decomp)

    with open(args.out_cxi, "wb") as f:
        f.write(final_cxi)

    print(f"[+] Wrote Bifrost RWX TwlBg CXI -> '{args.out_cxi}' ({len(final_cxi)} bytes, .code = 0x{code_len:X})")


def cmd_embed_plugin(args):
    with open(args.orig_cxi, "rb") as f:
        orig_cxi = f.read()
    with open(args.plugin_bin, "rb") as f:
        plugin_bytes = f.read()

    meta = parse_ncch_and_exheader(orig_cxi)
    code_raw = orig_cxi[meta["code_start"] : meta["code_start"] + meta["code_size"]]
    decomp, prefix = (
        blz_decompress(code_raw, verify_inplace=True)
        if meta["is_compressed"]
        else (code_raw, 0)
    )

    patched_decomp, info = embed_plugin_in_text(
        decomp,
        plugin_bytes,
        text_va=meta["text"][0],
        thumb=not args.arm,
    )
    mode = "Thumb-1" if info["thumb"] else "ARM"
    print(
        f"[*] Embedded {info['plugin_size']} / {info['cave_size']} B ({mode}) into "
        f".text cave @ 0x{info['cave_va']:08X}; "
        f"RTCom @ 0x{info['rtcom_va']:08X} lit 0x{info['pbase_lit_va']:08X}: "
        f"0x{info['old_plugin_base']:08X} -> 0x{info['new_plugin_base']:08X}"
    )
    print(f"[*] Recompressing 0x{len(patched_decomp):X} bytes (prefix 0x{prefix:X}) & verifying BLZ safety...")
    final_cxi, code_len = repack_cxi_bytes(orig_cxi, patched_decomp)

    with open(args.out_cxi, "wb") as f:
        f.write(final_cxi)

    print(f"[+] Wrote Bifrost embedded TwlBg CXI -> '{args.out_cxi}' ({len(final_cxi)} bytes, .code = 0x{code_len:X})")


def cmd_embed_inner(args):
    with open(args.orig_cxi, "rb") as f:
        orig_cxi = f.read()
    with open(args.plugin_bin, "rb") as f:
        plugin_bytes = f.read()

    meta = parse_ncch_and_exheader(orig_cxi)
    code_raw = orig_cxi[meta["code_start"] : meta["code_start"] + meta["code_size"]]
    decomp, prefix = (
        blz_decompress(code_raw, verify_inplace=True)
        if meta["is_compressed"]
        else (code_raw, 0)
    )

    patched_decomp, info = embed_plugin_in_inner(decomp, plugin_bytes, text_va=meta["text"][0])
    print(
        f"[*] Embedded {info['plugin_size']} / {info['cave_size']} B (Thumb-1) into "
        f"inner cave 0x{info['cave_runtime_va']:08X} (file 0x{info['cave_file_va']:08X}); "
        f"RTCom @ 0x{info['rtcom_va']:08X} lit 0x{info['pbase_lit_va']:08X}: "
        f"0x{info['old_plugin_base']:08X} -> 0x{info['new_plugin_base']:08X}"
    )

    if args.renderer:
        with open(args.renderer, "rb") as f:
            renderer_bytes = f.read()
        patched_decomp, rinfo = embed_stage4_renderer(
            patched_decomp, renderer_bytes, text_va=meta["text"][0]
        )
        print(
            f"[*] Embedded Stage 4 renderer {rinfo['renderer_size']} B "
            f"(aligned 0x{rinfo['aligned_size']:X}) at .rodata 0x{rinfo['rodata_src_va']:08X} -> "
            f"runtime 0x{rinfo['runtime_dst_va']:08X}; boot helper 0x{rinfo['boot_helper_va']:08X} "
            f"(from 0x{rinfo['boot_callsite_va']:08X}), swap hook 0x{rinfo['swap_callsite_va']:08X}, "
            f"vsync hook 0x{rinfo['vsync_callsite_va']:08X}"
        )

    print(f"[*] Recompressing 0x{len(patched_decomp):X} bytes (prefix 0x{prefix:X}) & verifying BLZ safety...")
    final_cxi, code_len = repack_cxi_bytes(orig_cxi, patched_decomp)

    with open(args.out_cxi, "wb") as f:
        f.write(final_cxi)

    print(f"[+] Wrote Bifrost inner-embedded TwlBg CXI -> '{args.out_cxi}' ({len(final_cxi)} bytes, .code = 0x{code_len:X})")


def cmd_patch_dbg(args):
    with open(args.orig_cxi, "rb") as f:
        orig_cxi = f.read()

    meta = parse_ncch_and_exheader(orig_cxi)
    code_raw = orig_cxi[meta["code_start"] : meta["code_start"] + meta["code_size"]]
    decomp, prefix = (
        blz_decompress(code_raw, verify_inplace=True)
        if meta["is_compressed"]
        else (code_raw, 0)
    )

    patched_decomp, info = patch_rtcom_inline_dbg(decomp, text_va=meta["text"][0])
    print(
        f"[*] Patched N3DS RTCom @ 0x{info['rtcom_va']:08X}: "
        f"beq @ 0x{info['branch_va']:08X} -> inline {info['stub_size']} B Thumb-1 "
        f"PING+PEEK32 debugger @ 0x{info['stub_va']:08X}"
    )
    print(f"[*] Recompressing 0x{len(patched_decomp):X} bytes (prefix 0x{prefix:X}) & verifying BLZ safety...")
    final_cxi, code_len = repack_cxi_bytes(orig_cxi, patched_decomp)

    with open(args.out_cxi, "wb") as f:
        f.write(final_cxi)

    print(f"[+] Wrote Bifrost inline-dbg TwlBg CXI -> '{args.out_cxi}' ({len(final_cxi)} bytes, .code = 0x{code_len:X})")


def main():
    p = argparse.ArgumentParser(description="BLZ-aware TwlBg.cxi inspection and patching utility")
    sub = p.add_subparsers(dest="cmd", required=True)

    p_info = sub.add_parser("info")
    p_info.add_argument("cxi")
    p_info.set_defaults(func=cmd_info)

    p_ext = sub.add_parser("extract")
    p_ext.add_argument("cxi")
    p_ext.add_argument("out")
    p_ext.set_defaults(func=cmd_extract)

    p_dec = sub.add_parser("decompress")
    p_dec.add_argument("inp")
    p_dec.add_argument("out")
    p_dec.set_defaults(func=cmd_decompress)

    p_cmp = sub.add_parser("compress")
    p_cmp.add_argument("inp")
    p_cmp.add_argument("out")
    p_cmp.set_defaults(func=cmd_compress)

    p_rep = sub.add_parser("repack")
    p_rep.add_argument("orig_cxi")
    p_rep.add_argument("new_code")
    p_rep.add_argument("out_cxi")
    p_rep.set_defaults(func=cmd_repack)

    p_prt = sub.add_parser("patch-rtcom")
    p_prt.add_argument("orig_cxi")
    p_prt.add_argument("out_cxi")
    p_prt.set_defaults(func=cmd_patch_rtcom)

    p_emb = sub.add_parser("embed-plugin")
    p_emb.add_argument("orig_cxi")
    p_emb.add_argument("plugin_bin")
    p_emb.add_argument("out_cxi")
    p_emb.add_argument("--arm", action="store_true", help="Mark entry as ARM instead of Thumb-1")
    p_emb.set_defaults(func=cmd_embed_plugin)

    p_ein = sub.add_parser("embed-inner")
    p_ein.add_argument("orig_cxi")
    p_ein.add_argument("plugin_bin")
    p_ein.add_argument("out_cxi")
    p_ein.add_argument("--renderer", default=None, help="Optional freestanding ARM11 Stage 4 renderer binary (linked at 0x0012F000)")
    p_ein.set_defaults(func=cmd_embed_inner)

    p_dbg = sub.add_parser("patch-dbg")
    p_dbg.add_argument("orig_cxi")
    p_dbg.add_argument("out_cxi")
    p_dbg.set_defaults(func=cmd_patch_dbg)

    args = p.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
