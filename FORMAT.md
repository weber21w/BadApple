# BA5H v1 Stream & Container Format (`576×448i` 1bpp / `288×448i` 2bpp + SNES BRR4)

`BA5H` v1 stores paired-field interlaced video (`224` active scanlines/field, `72` bytes/row) in either `576×448i` 1bpp monochrome or `288×448i` 2bpp 4-color mode together with field-aligned SNES BRR4 audio (`152` bytes/field = `262` samples at `15,720 Hz`) and a trailing paired-frame seek index.

Streams live either:
- Standalone as `<NAME>.BA5` starting at file offset `0`, or
- Attached inside a `.UZE` file starting at `UZE_DEPENDENCY_BASE = 61952` (`512 B` header + `60 KB` padded ROM). Multiple `.BA5` streams can be concatenated on exact 512-byte sector boundaries via `tools/bundle_ba5h.py` (used to bundle JP + ENG inside `BADAPPLE.uze`).

## 1024-Byte Header

All multi-byte fields are little-endian. The payload begins at `base + 1024` (always a 512-byte sector boundary).

- `0x00`: ASCII `BA5H`
- `0x04`: `uint16` version = `1`
- `0x06`: `uint16` header bytes = `1024`
- `0x08`: `uint16` active width = `576` (`1bpp`) or `288` (`2bpp`)
- `0x0a`: `uint16` active rows/field = `224`
- `0x0c`: `uint8` clocks per byte = `20` (`1bpp`: `2.500` clocks/px `2,3,2,3`; `2bpp`: exact `5.000` clocks/px)
- `0x0d`: `uint8` bits per pixel = `1` or `2`
- `0x0e`: `uint8` row bytes = `72`
- `0x0f`: `uint8` audio codec (`2` = SNES BRR4, `0` = raw 8-bit unsigned PCM)
- `0x10`: `uint32` paired 30-Hz image count (`frames`)
- `0x14`: `uint32` renderer field count (`fields`)
- `0x18`: `uint16` audio samples/field = `262`
- `0x1a`: `uint16` logical audio sample rate = `15720`
- `0x1c`: `uint32` payload offset = `1024`
- `0x20`: `uint32` streamed payload bytes (excluding seek table)
- `0x24`: `uint32` maximum single-field bytes
- `0x28`: `uint32` maximum single-line bytes
- `0x2c`: `uint32` total `RAW_72` scanlines
- `0x30`: `uint16` audio bytes/field (`152` for BRR4, `262` for PCM8)
- `0x38`: `uint16` full interlaced height = `448`
- `0x3a`: `uint8` interlace flag = `1`
- `0x3b`: `uint8` first field parity = `0` (even)
- `0x3c..0x3f`: `uint8[4]` Uzebox `BBGGGRRR` palette (used in `2bpp` mode, default `0x00, 0x52, 0xAD, 0xFF`; `1bpp` uses `0x00`/`0xFF`)
- `0x70`: ASCII `SEEK`
- `0x74`: `uint32` seek-table offset relative to `base` (`1024 + payload_bytes`)
- `0x78`: `uint32` seek-table entry count (`== frames == (fields + 1) / 2`)
- `0x7c`: `uint16` fields per seek entry = `2`
- `0x7e`: `uint8` seek entry bytes = `4`
- `0x7f`: `uint8` paired-field seek flag = `1`
- `0x80`: optional ASCII `TSAF` transport-safety block (`0x88`: modeled `sd-token-wait`)

## Field Layout

Each field starts with its own self-contained audio block followed by `224` active scanline records:

1. **Audio block (`152` bytes for SNES BRR4)**:
   - `4` bytes initial filter history: `int16_t old1`, `int16_t old2` (enables click-free random seeks)
   - `16` full `9`-byte SNES BRR blocks (`1` header byte `(shift<<4)|(filter<<2)` + `8` nibble-pair bytes = `256` samples)
   - `1` short `4`-byte tail block (`1` header byte + `3` nibble-pair bytes = `6` samples)
   - Total: `4 + 144 + 4 = 152` bytes = exact `262` samples/field.
2. **224 Video Scanlines** (updating the `72`-byte persistent `ba5h_linebuf`, cleared to `0x00` at field start):
   - `0x00..0x3F`: `REPEAT_LINES` (`op + 1` = `1..64` repeats of `ba5h_linebuf`)
   - `0x40..0x5F`: `SOLID_BLACK_LINES` (`(op & 0x1F) + 1` = `1..32` all-`0x00` lines; pumps 36 active SD slots/line)
   - `0x60..0x7F`: `SOLID_WHITE_LINES` (`(op & 0x1F) + 1` = `1..32` all-`0xFF` lines; pumps 36 active SD slots/line)
   - `0x80`: `RAW_72` (`72` raw bytes + `1` trailing `0x00` sentinel = `74` bytes total; streamed directly from FIFO while updating `ba5h_linebuf`)
   - `0x81..0x9F`: `PATCH_LINE` (`op - 0x80` sub-ops: `0x00..0x47` single-byte `SPARSE_SET`, `0x80..0xBF` `SPAN_COPY`, `0xC0..0xFF` `SPAN_FILL`)
   - `0xA0..0xE7`: `FAST_SINGLE_SET` (`pos = op - 0xA0`, `1` value byte = `2` bytes total)
   - `0xE8..0xF7`: `SPARSE_BATCH` (`N = op - 0xE6` = `2..17` `(pos, val)` pairs, unrolled 6 cycles/pair)
   - `0xF8`: `FAST_SPAN_COPY` (`len`, `pos`, `len` raw bytes, unrolled 4 cycles/byte)
   - `0xF9`: `SOLID_COLOR1_LINES` (`2bpp` only: next byte `cnt - 1` = `1..64` solid `0x55` / `pal[1]` lines; pumps 36 active SD slots/line)
   - `0xFA`: `SOLID_COLOR2_LINES` (`2bpp` only: next byte `cnt - 1` = `1..64` solid `0xAA` / `pal[2]` lines; pumps 36 active SD slots/line)

## Zero-Byte Active-Video SD Pumping

Whenever `ba5h_linebuf` contains `k >= 4` consecutive identical solid bytes (`0x00`/`0xFF` in `1bpp`; `0x00`/`0x55`/`0xAA`/`0xFF` in `2bpp`), the Flash code-tile renderer automatically branches into its adjacent solid-span SD handler and pumps `1 + (k - 4) / 2` raw SD SPI bytes during active video with zero marker bytes in the stream.

## Seek Table & Multi-Stream Bundling

At `base + 1024 + payload_bytes`, `frames` little-endian `uint32` offsets give the payload-relative byte offset of each even field (`field 2k`). The total stream length is `seek_offset + frames * 4`. When concatenating streams into `BADAPPLE.uze`, stream 1 starts at `(stream0_end + 511) & ~511` so both stream headers and data payloads remain 512-byte sector aligned.
