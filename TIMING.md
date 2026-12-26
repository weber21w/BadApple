# BA5H v1 Timing & Memory Budget (`576×448i` + SNES BRR4)

## Active Scanline Timing (`1,820` Clocks/Line)

Active playback uses hardware-jitter-compensated `TIMER1_COMPB` micro-ISRs (`ba5h_compb_cbi`, `ba5h_compb_sbi`) to lock HSync to the exact Uzebox Timer1 phase grid (`0`-cycle jitter):

| Event | Exact `TCNT1` | Notes |
|---|---:|---|
| HSync falling edge (`cbi SYNC_PIN`) | `47` (`0x002F`) | Also outputs 1 PCM byte from `mix_buf` and decrements `sync_pulse` |
| HSync rising edge (`sbi SYNC_PIN`) | `183` (`0x00B7`) | Exact `136`-clock HSync pulse |
| HBlank `RAW_72` sync poll (`cli`) | `288` (`0x0120`) | Mode 2 (`ba5h_raw_table`) setup = `44` clocks |
| HBlank `linebuf`/`solid` sync poll (`cli`) | `312` (`0x0138`) | Mode 0 (`ba5h_linebuf_table`) setup = `19` clocks |
| Active pixel `x = 0` (`out DATA_PORT`) | `347` (`0x015B`) | `72` bytes × `20` clocks = `1,440` active clocks |
| Active pixel `x = 576` (`out 0x00`) | `1787` (`0x06FB`) | Exact `1,440`-clock active window |

### Wrap-Safe HBlank Cycle Budgets

Because `rle3_fifo` is a `2,048`-byte ring (`0x0800..0x0FFF`), multi-byte opcodes that can straddle `0x0FFF → 0x0800` exit directly through `ba5h_decode_done_nosd` (skipping the unused HBlank SD check, saving 19 cycles) and are budgeted for their worst-case wrapping path in both `tools/encode_ba5h.c` and `tools/verify_ba5h.py`:

- Normal line budget: `MAX_OPS_CYCLES_NORMAL = 128`
- Line immediately after `RAW_72`: `MAX_OPS_CYCLES_AFTER_RAW = 106`
- `SPARSE_BATCH(N)`: `60 + 6 * N` cycles (up to `11` disjoint bytes/line normal, `7` after `RAW_72`)
- `FAST_SPAN_COPY(L)`: `62 + 4 * L` cycles (up to `16` contiguous bytes/line normal, `11` after `RAW_72`)
- `SPAN_COPY(L)` inside `PATCH_LINE`: `88 + 4 * L` cycles
- `SPARSE_SET`: `19` cycles; `SPAN_FILL(L)`: `28 + 5 * L` cycles

## True 525i Interlaced Field Geometry

With `BADAPPLE_TRUE_INTERLACE=1`, `kernelPatch/uzeboxVideoEngineCore.s` alternates between `T253` and `T254` VSync sequences (`262.5` line-times/field average, `59.94005 Hz`) with `224` active lines per field (`448` interlaced visible lines/frame). `update_sound` runs `262` times per field (`15,720 Hz` logical audio rate).

## `144×112` Menu / Pause / Blank Renderer

`rle3_render_menu_line` and `rle3_render_blank_line` run on the exact `1,655`-clock kernel scanline envelope (`142` setup + `1,440` active + `73` tail = `1,655` + `165` kernel HSync = `1,820` clocks/line):

- `144` px × `10` clocks/px = `1,440` active clocks (exact `80`-clock byte loop × `18` bytes)
- `112` rows × `2×` vertical scale = `224` field lines (`18 × 112 = 2,016 B` inside `rle3_fifo[0..2047]`, `0` extra SRAM)
- Verified via `LOGIC_TRACE`: `1,086 / 1,086` SYNC edges exact (`[910, 1820]` cycles), `0` anomalies.

## Split-SRAM & Flash Layout (ATmega644)

| Region | Address | Size | Purpose |
|---|---|---:|---|
| `.data` + `.bss` | `0x0100..0x04C1` | `962 B` | Kernel, `mix_buf[524]`, PetitFATFS `FATFS`, `media_list[16]`, 2bpp palette/table state |
| Stack (grows down) | `0x07FF` down | `830 B` | Relocated in `.init8` (`ba4g_init_split_stack`) |
| `.ba5h_fifo` | `0x0800..0x0FFF` | `2,048 B` | `rle3_fifo[2048]` (`2048`-byte aligned for 2-clock `andi/ori` wrap) |
| `.ba5h_linebuf` | `0x1000..0x104F` | `80 B` | `ba5h_linebuf[72]` + `8 B` pad (`256`-byte aligned) |
| Flash Program | `0x0000..0xD1BB` | `53,692 B` | Code + 1bpp tables (`16.9 KB`) + 2bpp tables (`14.8 KB`) + 6 solid SD handlers, `87.4%` of `60 KB` ROM area |

Static layout and table alignment/stride invariants are enforced on every build by `tools/check_sram_usage.py` and `tools/check_ba5h_cycles.py`.
