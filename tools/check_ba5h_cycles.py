#!/usr/bin/env python3
"""Static ELF/disassembly verifier for BA5H (576x448i 1bpp + 288x448i 2bpp + SNES BRR4).

Verifies:
  1. Hardware-aligned split SRAM layout:
       rle3_fifo    == 0x0800 (2048 B, 0x0800..0x0FFF -> 2-clock hardware wrap)
       ba5h_linebuf == 0x1000 (256-byte aligned)
       __stack      == 0x07FF with >= 512 B headroom above __bss_end
  2. Code-tile table alignment & exact per-entry byte strides:
       ba5h_linebuf_table:      .balign 512, 256 entries x 34 bytes (17 words)
       ba5h_raw_table:          .balign 512, 256 entries x 32 bytes (16 words)
       ba5h_linebuf_2bpp_table: .balign 512, 256 entries x 30 bytes (15 words)
       ba5h_raw_2bpp_table:     .balign 512, 256 entries x 28 bytes (14 words)
  3. All 6 solid-span SD handlers within rjmp range of their solid tiles.
  4. Hardware-wrap andi/ori pair in every entry of both raw tables.
"""
import re
import subprocess
import sys
from pathlib import Path


def main():
    elf = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1] / 'default' / 'BADMEDIA.elf'
    nm = subprocess.check_output(['avr-nm', '-n', str(elf)], text=True)
    syms = {}
    for line in nm.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms[parts[2]] = int(parts[0], 16)

    # 1. Verify SRAM hardware alignment
    fifo = syms['rle3_fifo'] - 0x800000
    lb = syms['ba5h_linebuf'] - 0x800000
    stack = syms['__stack'] - 0x800000
    bss_end = syms['__bss_end'] - 0x800000
    assert fifo == 0x0800, f'rle3_fifo must be 0x0800 for 2c hardware wrap, got 0x{fifo:04x}'
    assert lb == 0x1000, f'ba5h_linebuf must be 0x1000 (256-byte aligned), got 0x{lb:04x}'
    assert stack == 0x07FF, f'__stack must be 0x07FF, got 0x{stack:04x}'
    headroom = (stack + 1) - bss_end
    assert headroom >= 512, f'insufficient stack headroom: {headroom} B'

    # 2. Verify code-tile table alignments and exact strides (1bpp + 2bpp)
    tables = [
        ('ba5h_linebuf_table', 'ba5h_ltile', 34),
        ('ba5h_raw_table', 'ba5h_rtile', 32),
        ('ba5h_linebuf_2bpp_table', 'ba5h_l2tile', 30),
        ('ba5h_raw_2bpp_table', 'ba5h_r2tile', 28),
    ]
    addrs = {}
    for tname, pfx, stride in tables:
        t0 = syms[tname]
        addrs[tname] = t0
        assert (t0 & 0x1FF) == 0, f'{tname} not 512-byte aligned: 0x{t0:04x}'
        for i in range(256):
            ta = syms[f'{pfx}_{i:02x}']
            assert ta == t0 + i * stride, f'{pfx}_{i:02x} at 0x{ta:04x}, expected 0x{t0 + i * stride:04x}'

    # 3. Verify all 6 solid handlers sit within rjmp range of their solid tiles
    for tile_pfx, h_pfx, pairs in (
        ('ba5h_ltile', 'ba5h_solid_sd', (('00', 0x00), ('ff', 0xFF))),
        ('ba5h_l2tile', 'ba5h_solid2_sd', (('00', 0x00), ('55', 0x55), ('aa', 0xAA), ('ff', 0xFF))),
    ):
        for suf, idx in pairs:
            t = syms[f'{tile_pfx}_{idx:02x}']
            ha = syms[f'{h_pfx}_{suf}']
            dist_words = abs(ha - t) // 2
            assert dist_words < 2048, f'{h_pfx}_{suf} out of rjmp range from {tile_pfx}_{suf}: {dist_words} words'

    # 4. Verify both raw tables wrap XH in 2 cycles (andi + ori) on every entry
    for tname, stride in (('ba5h_raw_table', 32), ('ba5h_raw_2bpp_table', 28)):
        rt0 = addrs[tname]
        obj = subprocess.check_output(['avr-objdump', '-d', '--start-address', hex(rt0),
                                       '--stop-address', hex(rt0 + 256 * stride), str(elf)], text=True)
        andi_cnt = len(re.findall(r'\bandi\s+r27,\s*0x07\b', obj))
        ori_cnt = len(re.findall(r'\bori\s+r27,\s*0x08\b', obj))
        assert andi_cnt == 256 and ori_cnt == 256, f'expected 256 hw-wrap pairs in {tname}, got {andi_cnt}/{ori_cnt}'

    print(f'PASS check_ba5h_cycles: fifo=0x{fifo:04x}, linebuf=0x{lb:04x}, stack=0x{stack:04x} ({headroom}B headroom), '
          f'1bpp=0x{addrs["ba5h_linebuf_table"]:04x}/0x{addrs["ba5h_raw_table"]:04x}, '
          f'2bpp=0x{addrs["ba5h_linebuf_2bpp_table"]:04x}/0x{addrs["ba5h_raw_2bpp_table"]:04x}')


if __name__ == '__main__':
    main()
