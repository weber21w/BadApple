#!/usr/bin/env python3
"""Concatenate one or more BA5H streams on exact 512-byte sector boundaries.

Used to bundle Japanese Bad Apple + English Bad Apple into a single self-contained
BADAPPLE.uze dependency while keeping individual data/*.BA5 files clean and standalone.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path


def validate_ba5h_size(path: Path) -> int:
    hdr = path.read_bytes()[:128]
    if len(hdr) < 128 or hdr[:4] != b'BA5H':
        raise SystemExit(f'not a BA5H stream: {path}')
    seek_off, frames = struct.unpack_from('<II', hdr, 0x74)
    expected = seek_off + frames * 4
    actual = path.stat().st_size
    if actual != expected:
        raise SystemExit(f'{path}: size {actual} != header end {expected}')
    return actual


def main(argv: list[str]) -> int:
    if len(argv) < 3:
        raise SystemExit(f'usage: {argv[0]} OUT.BA5 IN1.BA5 [IN2.BA5 ...]')
    out_path = Path(argv[1])
    in_paths = [Path(p) for p in argv[2:]]
    out_path.parent.mkdir(parents=True, exist_ok=True)

    tmp_path = out_path.with_suffix(out_path.suffix + '.tmp')
    offsets: list[tuple[str, int, int]] = []
    with tmp_path.open('wb') as dst:
        pos = 0
        for idx, src_path in enumerate(in_paths):
            sz = validate_ba5h_size(src_path)
            if idx > 0:
                pad = (-pos) & 511
                if pad:
                    dst.write(b'\x00' * pad)
                    pos += pad
            offsets.append((src_path.name, pos, sz))
            with src_path.open('rb') as src:
                while True:
                    chunk = src.read(1 << 20)
                    if not chunk:
                        break
                    dst.write(chunk)
            pos += sz
    tmp_path.replace(out_path)
    parts = ', '.join(f'{name} @ {off} ({sz / 1e6:.2f} MB)' for name, off, sz in offsets)
    print(f'bundled {out_path}: {pos / 1e6:.2f} MB [{parts}]')
    return 0


if __name__ == '__main__':
    raise SystemExit(main(sys.argv))
