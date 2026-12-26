#!/usr/bin/env python3
"""Static ELF/disassembly verifier for BA5H 576x448i 1bpp + SNES BRR4 video core.

Verifies:
  1. Hardware-aligned split SRAM layout:
       rle3_fifo    == 0x0800 (2048 B, 0x0800..0x0FFF -> 2-clock hardware wrap)
       ba5h_linebuf == 0x1000 (256-byte aligned)
       __stack      == 0x07FF with >= 512 B headroom above __bss_end
  2. Code-tile table alignment & exact per-entry byte strides:
       ba5h_linebuf_table: .balign 512, 256 entries x 34 bytes (17 words)
       ba5h_raw_table:     .balign 512, 256 entries x 32 bytes (16 words)
  3. Solid-span SD handlers within rjmp range of solid tiles 0x00 and 0xFF.
  4. Hardware-wrap andi/ori pair in every entry of ba5h_raw_table.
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

    # 2. Verify code-tile table alignments and exact strides
    lt0 = syms['ba5h_linebuf_table']
    rt0 = syms['ba5h_raw_table']
    assert (lt0 & 0x1FF) == 0, f'ba5h_linebuf_table not 512-byte aligned: 0x{lt0:04x}'
    assert (rt0 & 0x1FF) == 0, f'ba5h_raw_table not 512-byte aligned: 0x{rt0:04x}'
    for i in range(256):
        la = syms[f'ba5h_ltile_{i:02x}']
        ra = syms[f'ba5h_rtile_{i:02x}']
        assert la == lt0 + i * 34, f'ba5h_ltile_{i:02x} at 0x{la:04x}, expected 0x{lt0+i*34:04x}'
        assert ra == rt0 + i * 32, f'ba5h_rtile_{i:02x} at 0x{ra:04x}, expected 0x{rt0+i*32:04x}'

    # 3. Verify solid handlers sit within rjmp range of solid tiles
    for suf, idx in (('00', 0x00), ('ff', 0xFF)):
        t = syms[f'ba5h_ltile_{idx:02x}']
        ha = syms[f'ba5h_solid_sd_{suf}']
        dist_words = abs(ha - t) // 2
        assert dist_words < 2048, f'ba5h_solid_sd_{suf} out of rjmp range from tile 0x{idx:02x}: {dist_words} words'

    # 4. Verify raw table wraps XH in 2 cycles (andi + ori) on every entry
    obj = subprocess.check_output(['avr-objdump', '-d', '--start-address', hex(rt0),
                                   '--stop-address', hex(rt0 + 256 * 32), str(elf)], text=True)
    andi_cnt = len(re.findall(r'\bandi\s+r27,\s*0x07\b', obj))
    ori_cnt = len(re.findall(r'\bori\s+r27,\s*0x08\b', obj))
    assert andi_cnt == 256 and ori_cnt == 256, f'expected 256 hardware-wrap pairs in ba5h_raw_table, got {andi_cnt}/{ori_cnt}'

    print(f'PASS check_ba5h_cycles: fifo=0x{fifo:04x}, linebuf=0x{lb:04x}, stack=0x{stack:04x} '
          f'({headroom}B headroom), linebuf_table=0x{lt0:04x} (256x34B), raw_table=0x{rt0:04x} (256x32B, hw-wrap)')


if __name__ == '__main__':
    main()
