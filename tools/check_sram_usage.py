#!/usr/bin/env python3
"""Fail a build if static SRAM use exceeds the requested ATmega644 budget."""
import re, subprocess, sys
from pathlib import Path

if len(sys.argv) not in (2,3):
    raise SystemExit("usage: check_sram_usage.py <elf> [max_percent]")
elf=Path(sys.argv[1])
limit_pct=float(sys.argv[2]) if len(sys.argv)==3 else 93.0
try:
    out=subprocess.check_output(["avr-size","-A",str(elf)],text=True,stderr=subprocess.STDOUT)
except (OSError,subprocess.CalledProcessError) as e:
    raise SystemExit(f"ERROR: could not run avr-size -A: {e}")
sections={}
addrs={}
for line in out.splitlines():
    m=re.match(r"\s*\.(data|bss|ba4g_fifo|ba4g_linebuf|ba5h_fifo|ba5h_linebuf)\s+(\d+)\s+(\d+)\b",line)
    if m:
        sections[m.group(1)]=int(m.group(2))
        addrs[m.group(1)]=int(m.group(3))
used=sum(sections.values())
ram=4096
pct=100.0*used/ram
limit=int(ram*limit_pct/100.0)
print(f"Static SRAM: {used}/{ram} bytes ({pct:.1f}%); configured ceiling {limit_pct:.1f}% ({limit} bytes)")
fifo_sec = "ba5h_fifo" if "ba5h_fifo" in addrs else ("ba4g_fifo" if "ba4g_fifo" in addrs else None)
if fifo_sec:
    bss_end = (addrs.get("bss", 0x800100) + sections.get("bss", 0)) - 0x800000
    fifo_start = addrs[fifo_sec] - 0x800000
    stack_headroom = fifo_start - bss_end
    print(f"Split-SRAM stack headroom (.bss end 0x{bss_end:04x} .. __stack 0x{fifo_start-1:04x}): {stack_headroom} bytes")
    if stack_headroom < 512:
        raise SystemExit(f"ERROR: stack headroom below .{fifo_sec} is only {stack_headroom} bytes (< 512)")
if used>limit:
    raise SystemExit(f"ERROR: static SRAM exceeds {limit_pct:.1f}% ceiling by {used-limit} bytes; reduce BADAPPLE_FIFO_BYTES in 256-byte steps")
print(f"Total free SRAM above static data: {ram-used} bytes")
