#!/usr/bin/env python3
"""Pack a raw bk7252n_app.bin into a stock-bootloader-compatible RBL OTA image.

Matches verified disassembly of stock bootloader.bin (RT-Thread OTA V0.2.8-beken):
  - magic      = b"RBL\\0"
  - algo       = 0x0101 (gzip=0x0100 + bit0=1 to pass 0x9a32 != 0 gate, bit1=0 skips AES)
  - pad        = 0x0000
  - part_name  = b"app"
  - payload    = gzip(raw, level=9, mtime=0) + explicit PKCS7 pad (1..16 bytes)
                 (required because bootloader 0x60d0 always runs PKCS7 unpad at EOF)
  - pkg_crc    = IEEE CRC-32 over padded payload [0x60 .. 0x60 + size_pkg)
  - hash       = FNV1a-32 over uncompressed raw firmware
  - size_raw   = len(raw)  (<= 0x110000 = 1,088 KiB)
  - size_pkg   = len(padded_payload)  (<= 0x0AE000 - 96)
  - hdr_crc    = IEEE CRC-32 over header[0..0x5B]
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import struct
import time
import zlib
from pathlib import Path

RBL_HDR_SIZE = 96
MAX_RAW_SIZE = 0x110000
MAX_DL_SIZE = 0x0AE000
ALGO_GZIP_PLAIN = 0x0101


def fnv1a_32(data: bytes) -> int:
    h = 0x811C9DC5
    for b in data:
        h ^= b
        h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def pkcs7_pad(data: bytes, block: int = 16) -> bytes:
    pad_len = block - (len(data) % block)
    return data + bytes([pad_len]) * pad_len


def bootloader_pkcs7_unpad_sim(data: bytes) -> bytes:
    """Exact simulation of stock bootloader.bin 0x60d0 unpad check."""
    if len(data) < 16:
        return data
    tail = data[-16:]
    pad = tail[15]
    matched = 0
    while matched < pad:
        if matched >= 16 or tail[15 - matched] != pad:
            return data
        matched += 1
    return data[:-pad]


def verify_rbl_as_bootloader(blob: bytes, expected_raw: bytes | None = None) -> dict:
    assert len(blob) > RBL_HDR_SIZE, "too short"
    assert len(blob) <= MAX_DL_SIZE, f"exceeds download partition: {len(blob)} > {MAX_DL_SIZE}"
    magic, algo, pad, ts, part, ver, prod, pkg_crc, hval, sz_raw, sz_pkg, hdr_crc = struct.unpack(
        "<4sHHI16s24s24sIIIII", blob[:RBL_HDR_SIZE]
    )
    assert magic == b"RBL\x00", f"bad magic: {magic!r}"
    assert (zlib.crc32(blob[:0x5C]) & 0xFFFFFFFF) == hdr_crc, "hdr_crc mismatch"
    assert (algo & 0x0F) != 0, "bootloader rejects (algo & 0x0F) == 0 ('none encryption Not allow!')"
    assert (algo & 0xFF00) == 0x0100, f"expected gzip algo 0x01xx, got {algo:#x}"
    assert part.split(b"\x00", 1)[0] == b"app", f"bad part_name: {part!r}"
    assert RBL_HDR_SIZE + sz_pkg == len(blob), "size_pkg mismatch"
    assert 0 < sz_raw <= MAX_RAW_SIZE, f"bad size_raw: {sz_raw}"
    assert (sz_pkg & 0x0F) == 0, "size_pkg must be 16-byte aligned for PKCS7"
    payload = blob[RBL_HDR_SIZE:]
    assert (zlib.crc32(payload) & 0xFFFFFFFF) == pkg_crc, "pkg_crc mismatch"
    unpadded = bootloader_pkcs7_unpad_sim(payload)
    raw = gzip.decompress(unpadded)
    assert len(raw) == sz_raw, f"decompressed len {len(raw)} != size_raw {sz_raw}"
    calc_hash = fnv1a_32(raw)
    assert calc_hash == hval, f"FNV1a mismatch: {calc_hash:#x} != {hval:#x}"
    if expected_raw is not None:
        assert raw == expected_raw, "round-trip raw mismatch!"
    return {
        "algo": f"0x{algo:04x}",
        "fw_ver": ver.split(b"\x00", 1)[0].decode("ascii", "replace"),
        "size_raw": sz_raw,
        "size_pkg": sz_pkg,
        "size_total": len(blob),
        "headroom": MAX_DL_SIZE - len(blob),
        "pkg_crc": f"0x{pkg_crc:08x}",
        "hash_fnv1a": f"0x{hval:08x}",
        "hdr_crc": f"0x{hdr_crc:08x}",
        "sha256": hashlib.sha256(blob).hexdigest(),
    }


def pack_rbl(raw_bin: bytes, fw_ver: str, prod_code: str = "LX-A9-0312-NL") -> bytes:
    if not raw_bin or len(raw_bin) > MAX_RAW_SIZE:
        raise ValueError(f"raw_bin size {len(raw_bin)} out of range (1..{MAX_RAW_SIZE})")
    gz = gzip.compress(raw_bin, compresslevel=9, mtime=0)
    padded = pkcs7_pad(gz, 16)
    if RBL_HDR_SIZE + len(padded) > MAX_DL_SIZE:
        raise ValueError(f"OTA image {RBL_HDR_SIZE + len(padded)} exceeds 696 KiB ({MAX_DL_SIZE})")

    pkg_crc = zlib.crc32(padded) & 0xFFFFFFFF
    raw_hash = fnv1a_32(raw_bin)
    part_b = b"app".ljust(16, b"\x00")
    ver_b = fw_ver.encode("ascii")[:23].ljust(24, b"\x00")
    prod_b = prod_code.encode("ascii")[:23].ljust(24, b"\x00")
    hdr_wo_crc = struct.pack(
        "<4sHHI16s24s24sIIII",
        b"RBL\x00",
        ALGO_GZIP_PLAIN,
        0,
        int(time.time()),
        part_b,
        ver_b,
        prod_b,
        pkg_crc,
        raw_hash,
        len(raw_bin),
        len(padded),
    )
    hdr_crc = zlib.crc32(hdr_wo_crc) & 0xFFFFFFFF
    return hdr_wo_crc + struct.pack("<I", hdr_crc) + padded


def main() -> int:
    ap = argparse.ArgumentParser(description="Pack BK7252N gzip+PKCS7 RBL OTA image (algo=0x0101)")
    ap.add_argument("input", type=Path, help="Input raw bk7252n_app.bin")
    ap.add_argument("--ver", required=True, help="Firmware version string (max 23 ASCII)")
    ap.add_argument("--out", required=True, type=Path, help="Output .rbl path")
    ap.add_argument("--prod", default="LX-A9-0312-NL", help="Product code string")
    args = ap.parse_args()

    raw = args.input.read_bytes()
    rbl = pack_rbl(raw, args.ver, args.prod)
    info = verify_rbl_as_bootloader(rbl, expected_raw=raw)
    args.out.write_bytes(rbl)
    print(f"[+] Wrote {args.out} ({info['size_total']} B, headroom {info['headroom']} B / {info['headroom']/1024:.1f} KiB)")
    for k, v in info.items():
        print(f"    {k}: {v}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
