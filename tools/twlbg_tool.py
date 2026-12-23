#!/usr/bin/env python3
"""
twlbg_tool.py — BLZ-Aware TwlBg.cxi Inspector, Decompressor, Compressor & Repacker

Prevents the BLZ stream corruption bug by transparently handling Nintendo 3DS
Backward-LZ77 (BLZ) .code compression, verifying in-place decompression safety
(dst >= src invariant), and updating ExeFS + NCCH SHA-256 hashes.

Usage:
  python3 tools/twlbg_tool.py info       <TwlBg.cxi>
  python3 tools/twlbg_tool.py extract    <TwlBg.cxi> <out_decomp.bin>
  python3 tools/twlbg_tool.py decompress <in_comp.bin> <out_decomp.bin>
  python3 tools/twlbg_tool.py compress   <in_decomp.bin> <out_comp.bin>
  python3 tools/twlbg_tool.py repack     <orig.cxi> <patched_decomp.bin> <out.cxi>
"""

import argparse
import hashlib
import struct
from typing import Tuple

RTCOM_SIGNATURE = bytes.fromhex("ffb44646774610e007b50321")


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


def blz_compress(raw: bytes, prefix_keep: int = 0xB0C) -> bytes:
    """
    Compresses a decompressed 3DS .code binary using Nintendo Backward-LZ77 (BLZ),
    preserving an uncompressed prefix (default 0xB0C bytes) and guaranteeing the
    Kernel11 in-place decompression safety invariant (dst >= src at every step).
    """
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
        raise RuntimeError(
            f"BLZ in-place overlap of {max_violation} bytes; increase prefix_keep."
        )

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

    return result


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
        print(f"  TWPatch RTCom     : DETECTED at VAddr 0x{rtcom_va:08X} (Plugin RWX @ 0x00201000)")
    else:
        print("  TWPatch RTCom     : Not detected (Stock TwlBg)")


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
        cxi = bytearray(f.read())
    meta = parse_ncch_and_exheader(cxi)

    with open(args.new_code, "rb") as f:
        new_code = f.read()

    if meta["is_compressed"]:
        if len(new_code) != meta["expected_decomp_size"]:
            raise ValueError(
                f"Input decompressed code size 0x{len(new_code):X} must match ExHeader total 0x{meta['expected_decomp_size']:X}"
            )
        print(f"[*] Compressing 0x{len(new_code):X} bytes with BLZ and verifying in-place safety...")
        payload = blz_compress(new_code)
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

    with open(args.out_cxi, "wb") as f:
        f.write(final_cxi)

    print(f"[+] Repacked valid CXI -> '{args.out_cxi}' ({len(final_cxi)} bytes, compressed .code = 0x{code_len:X})")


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

    args = p.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
