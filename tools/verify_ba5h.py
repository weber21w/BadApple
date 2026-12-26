#!/usr/bin/env python3
"""Independently decode and verify a BA5H v1 stream (576x448i 1bpp + SNES BRR4):
header metadata, seek table alignment, exact 224-line field structure, HBlank
cycle budgets, automatic solid-span SD service slots, and FIFO low-water safety.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

ROW_B = 72
H = 224
CYC_SPARSE = 19
MAX_OPS_NORMAL = 128
MAX_OPS_AFTER_RAW = 106

def cyc_sparse_batch(n: int) -> int:
    return 60 + 6 * n

def cyc_fast_span_copy(length: int) -> int:
    return 62 + 4 * length

def cyc_span_copy(length: int) -> int:
    return 88 + 4 * length


def count_active_sd(lb: bytearray, bpp: int = 1) -> int:
    solid = (0x00, 0x55, 0xAA, 0xFF) if bpp == 2 else (0x00, 0xFF)
    slots = 0
    i = 0
    while i < ROW_B:
        v = lb[i]
        if v not in solid:
            i += 1
            continue
        j = i + 1
        while j < ROW_B and lb[j] == v:
            j += 1
        k = j - i
        if k >= 4:
            slots += 1 + (k - 4) // 2
        i = j
    return slots


def verify(path: Path, fifo_cap: int, fifo_target: int, vblank_slots: int) -> None:
    data = path.read_bytes()
    if len(data) < 1024:
        raise SystemExit('file too small for BA5H header')
    if data[:4] != b'BA5H':
        raise SystemExit(f'bad magic: {data[:4]!r}')
    ver, hdr_sz, w, h = struct.unpack_from('<HHHH', data, 4)
    clk_per_byte, bpp, row_b, aud_codec = data[12], data[13], data[14], data[15]
    frames30, fields = struct.unpack_from('<II', data, 0x10)
    aud_samp, aud_rate, data_off = struct.unpack_from('<HHI', data, 0x18)
    payload_sz, max_fld, max_ln, raw72_hdr = struct.unpack_from('<IIII', data, 0x20)
    aud_bytes = struct.unpack_from('<H', data, 0x30)[0]
    full_h = struct.unpack_from('<H', data, 0x38)[0]

    assert ver == 1 and hdr_sz == 1024, (ver, hdr_sz)
    assert (bpp, w) in ((1, 576), (2, 288)), (bpp, w)
    assert (h, full_h, clk_per_byte, row_b) == (224, 448, 20, 72)
    pal = tuple(data[0x3c:0x40])
    assert (aud_samp, aud_rate, data_off) == (262, 15720, 1024)
    assert aud_codec in (0, 2)
    assert aud_bytes == (152 if aud_codec == 2 else 262)
    assert data[0x70:0x74] == b'SEEK'
    seek_off, seek_cnt = struct.unpack_from('<II', data, 0x74)
    assert seek_off == 1024 + payload_sz
    assert seek_cnt == frames30 == (fields + 1) // 2
    assert len(data) == seek_off + seek_cnt * 4

    tsaf_wait = 0
    if data[0x80:0x84] == b'TSAF':
        tsaf_wait = data[0x88]

    occ, phase, blo = 0, 0, 0

    def svc(n: int) -> None:
        nonlocal occ, phase, blo
        for _ in range(n):
            if occ >= fifo_target:
                return
            if phase < 2:
                occ += 1
                blo = (blo + 1) & 255
                if blo == 0:
                    phase += 1
            elif phase < 4 + tsaf_wait:
                phase += 1
            else:
                phase = 0
                blo = 0

    while occ < fifo_target:
        svc(1)
    min_occ = occ

    def consume(n: int) -> None:
        nonlocal occ, min_occ
        occ -= n
        if occ < min_occ:
            min_occ = occ

    pos = 1024
    raw72_cnt = 0
    max_field_obs = 0

    for f in range(fields):
        fstart = pos
        if (f & 1) == 0:
            idx_off = struct.unpack_from('<I', data, seek_off + (f // 2) * 4)[0]
            if idx_off != fstart - 1024:
                raise SystemExit(f'seek mismatch at frame {f // 2}: {idx_off} vs {fstart - 1024}')

        if f > 0:
            consume(aud_bytes)
            svc(vblank_slots)
        pos += aud_bytes

        lb = bytearray(ROW_B)
        y = 0
        prev_raw = False
        while y < H:
            if occ < 256:
                raise SystemExit(f'FIFO starved (<256) at field {f} line {y}: occ={occ}')
            op = data[pos]
            pos += 1
            consume(1)
            if op <= 0x3F:
                cnt = op + 1
                if y + cnt > H:
                    raise SystemExit(f'REPEAT overflow field {f} line {y} cnt={cnt}')
                act = count_active_sd(lb, bpp)
                for _ in range(cnt):
                    svc(2 + act)
                y += cnt
                prev_raw = False
            elif op <= 0x7F:
                shade = 0xFF if op >= 0x60 else 0x00
                cnt = (op & 0x1F) + 1
                if y + cnt > H:
                    raise SystemExit(f'SOLID overflow field {f} line {y} cnt={cnt}')
                lb[:] = bytes([shade]) * ROW_B
                for _ in range(cnt):
                    svc(2 + 36)
                y += cnt
                prev_raw = False
            elif op in (0xF9, 0xFA):
                if bpp != 2:
                    raise SystemExit(f'2bpp solid opcode 0x{op:02x} in 1bpp stream field {f} line {y}')
                cnt = data[pos] + 1
                pos += 1
                consume(1)
                if y + cnt > H:
                    raise SystemExit(f'SOLID2 overflow field {f} line {y} cnt={cnt}')
                shade = 0x55 if op == 0xF9 else 0xAA
                lb[:] = bytes([shade]) * ROW_B
                for _ in range(cnt):
                    svc(2 + 36)
                y += cnt
                prev_raw = False
            elif op == 0x80:
                if pos + ROW_B + 1 > seek_off:
                    raise SystemExit(f'truncated RAW_72 field {f} line {y}')
                lb[:] = data[pos:pos + ROW_B]
                if data[pos + ROW_B] != 0:
                    raise SystemExit(f'bad RAW_72 trailing sentinel field {f} line {y}')
                pos += ROW_B + 1
                consume(ROW_B + 1)
                svc(1)
                raw72_cnt += 1
                y += 1
                prev_raw = True
            elif op >= 0xE8:
                max_ops = MAX_OPS_AFTER_RAW if prev_raw else MAX_OPS_NORMAL
                if op <= 0xF7:
                    n = op - 0xE6
                    cyc = cyc_sparse_batch(n)
                    if cyc > max_ops:
                        raise SystemExit(f'HBlank cycle budget exceeded (SPARSE_BATCH {n}) field {f} line {y}: {cyc} > {max_ops}')
                    for _ in range(n):
                        pidx = data[pos]
                        val = data[pos + 1]
                        pos += 2
                        consume(2)
                        if pidx >= ROW_B:
                            raise SystemExit(f'SPARSE_BATCH OOB pos={pidx} field {f} line {y}')
                        lb[pidx] = val
                elif op == 0xF8:
                    length = data[pos]
                    pidx = data[pos + 1]
                    pos += 2
                    consume(2)
                    if length < 2 or length > 24 or pidx + length > ROW_B:
                        raise SystemExit(f'FAST_SPAN_COPY OOB len={length} pos={pidx} field {f} line {y}')
                    cyc = cyc_fast_span_copy(length)
                    if cyc > max_ops:
                        raise SystemExit(f'HBlank cycle budget exceeded (FAST_SPAN_COPY {length}) field {f} line {y}: {cyc} > {max_ops}')
                    lb[pidx:pidx + length] = data[pos:pos + length]
                    pos += length
                    consume(length)
                else:
                    raise SystemExit(f'Unknown opcode 0x{op:02x} field {f} line {y}')
                hb_sd = 1 if (cyc <= 40 and not prev_raw) else 0
                svc(hb_sd + count_active_sd(lb, bpp))
                y += 1
                prev_raw = False
            elif op >= 0xA0:
                pidx = op - 0xA0
                if pidx >= ROW_B:
                    raise SystemExit(f'FAST_SINGLE_SET OOB pos={pidx} field {f} line {y}')
                val = data[pos]
                pos += 1
                consume(1)
                lb[pidx] = val
                hb_sd = 1 if not prev_raw else 0
                svc(hb_sd + count_active_sd(lb, bpp))
                y += 1
                prev_raw = False
            else:
                nops = op - 0x80
                max_ops = MAX_OPS_AFTER_RAW if prev_raw else MAX_OPS_NORMAL
                cyc = 0
                for _ in range(nops):
                    sub = data[pos]
                    pos += 1
                    consume(1)
                    if sub < 0x80:
                        if sub >= ROW_B:
                            raise SystemExit(f'SPARSE_SET OOB pos={sub} field {f} line {y}')
                        lb[sub] = data[pos]
                        pos += 1
                        consume(1)
                        cyc += CYC_SPARSE
                    elif sub < 0xC0:
                        length = (sub & 0x3F) + 2
                        pidx = data[pos]
                        pos += 1
                        consume(1)
                        if pidx + length > ROW_B:
                            raise SystemExit(f'SPAN_COPY OOB field {f} line {y}')
                        lb[pidx:pidx + length] = data[pos:pos + length]
                        pos += length
                        consume(length)
                        cyc += cyc_span_copy(length)
                    else:
                        length = (sub & 0x3F) + 2
                        pidx = data[pos]
                        val = data[pos + 1]
                        pos += 2
                        consume(2)
                        if pidx + length > ROW_B:
                            raise SystemExit(f'SPAN_FILL OOB field {f} line {y}')
                        lb[pidx:pidx + length] = bytes([val]) * length
                        cyc += 28 + 5 * length
                if cyc > max_ops:
                    raise SystemExit(f'HBlank cycle budget exceeded field {f} line {y}: {cyc} > {max_ops}')
                hb_sd = 1 if (cyc <= 40 and not prev_raw) else 0
                svc(hb_sd + count_active_sd(lb, bpp))
                y += 1
                prev_raw = False

        flen = pos - fstart
        if flen > max_field_obs:
            max_field_obs = flen

    if pos != seek_off:
        raise SystemExit(f'payload end mismatch: {pos} vs {seek_off}')
    if raw72_cnt != raw72_hdr:
        raise SystemExit(f'raw72 count mismatch: {raw72_cnt} vs {raw72_hdr}')
    if max_field_obs != max_fld:
        raise SystemExit(f'max_field mismatch: {max_field_obs} vs {max_fld}')

    codec_name = 'BRR4' if aud_codec == 2 else 'PCM8'
    pal_str = f' pal={",".join(f"{c:02X}" for c in pal)}' if bpp == 2 else ''
    print(f'PASS BA5H {w}x448i {bpp}bpp+{codec_name}{pal_str}: {fields} fields ({fields/60:.1f}s), '
          f'{len(data)/1e6:.2f} MB, avg {payload_sz/fields:.1f} B/f, max_field {max_field_obs}, '
          f'raw72 {raw72_cnt}, FIFO_min {min_occ}/{fifo_cap} (wait={tsaf_wait})')


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('file', type=Path)
    ap.add_argument('--fifo-bytes', type=int, default=2048)
    ap.add_argument('--target', type=int, default=1792)
    ap.add_argument('--vblank-slots', type=int, default=1250)
    args = ap.parse_args()
    verify(args.file, args.fifo_bytes, args.target, args.vblank_slots)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
