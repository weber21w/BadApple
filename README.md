# UzeBadApple — BA5H Dual-Mode (`576×448i` 1bpp & `288×448i` 4-Color) + SNES BRR4 Video Player for Uzebox

A full-motion interlaced video player for the stock ATmega644 **Uzebox** (no SPI RAM required) streaming directly from SD card over raw `CMD18`:

- **Dual Video Modes** (selected automatically per `.BA5` file from the same `BADAPPLE.uze` player):
  - **`576×448i` 1bpp monochrome**: `2.500` clocks/pixel (`20` clocks/byte, exact `2,3,2,3` cadence across `1,440` active clocks), unlimited pixel transitions/line — ideal for crisp black-and-white silhouettes and outlined subtitles.
  - **`288×448i` 2bpp 4-color**: exact `5.000` clocks/pixel (`20` clocks/byte, `4` pixels/byte) with a per-video 4-color Uzebox `BBGGGRRR` palette in the header (default neutral grayscale `00,52,AD,FF`, or any 4 custom colors) and automatic active-video SD pumping on all 4 solid colors (`0x00`, `0x55`, `0xAA`, `0xFF`).
  - Both modes run true 525i interlace (`224` active scanlines/field, alternating `T253`/`T254` fields at `59.94 Hz`) with 0-cycle jitter-compensated NTSC HSync.
- **Audio**: **15,720 Hz authentic SNES BRR4** (4-bit ADPCM with 4 adaptive 2nd-order IIR filters, `152 B/field` = `262` samples/field), decoded in AVR assembly (`ba5h_decode_brr4_asm`) during VBlank into a `524 B` double-buffered PWM ring.
- **Transport**: Direct SD `CMD18` into a hardware-aligned `2,048 B` FIFO (`0x0800..0x0FFF`, 2-cycle wrap), zero-byte active-video solid-span SD pumping, wrap-safe `SPARSE_BATCH` / `FAST_SPAN_COPY` / `RAW_72`, verified starvation-free at `sd-token-wait=64`.
- **UI & Media Packaging**:
  - Crisp **`144×112` square-pixel menu** (up to 9 titles visible without scrolling, up to 16 total) with cursor memory across returns.
  - **Self-Contained JP + English Bundles**:
    - **`BADAPPLE.uze`** (`BADAPPLE_576_1BPP.zip`, `20.4 MiB`): bundles both Japanese Bad Apple (English outlined subtitles) and the English cover at `576×448i` 1bpp.
    - **`BADAPP4C.uze`** (`BADAPPLE_288_2BPP.zip`, `26.1 MiB`): bundles both Japanese Bad Apple (4-shade anti-aliased subtitles) and the English cover at `288×448i` 2bpp 4-color grayscale (`00,52,AD,FF`).
    - Both ROMs work standalone or side-by-side on the same SD card (exposing all 4 entries in `SELECT VIDEO`).
  - **Automatic `*.BA5` SD card discovery** (`PF_USE_DIR=1`): drop any `*.BA5` encoded with `tools/encode_source_to_ba5h.py` onto the SD card root alongside `BADAPPLE.uze` — no recompilation or extra bootloader entries needed.
  - **Startup SD Speed Check**: Runs a ~60 ms `128`-sector `CMD18` benchmark on cold boot before showing the menu; warns with measured `AVG WAIT` / `MAX WAIT` (vs `64 / 1024`) if a card is too slow for dense scenes (`START` continues to the menu).
  - **Pause & Seek**: `START` pauses with a live `MM:SS / MM:SS` timestamp and progress bar; `LEFT`/`RIGHT` (tap or hold) seek ±5 s using the appended paired-frame seek table; `SELECT` returns to the menu.

## Controls

| Screen | Input | Action |
|---|---|---|
| Menu | `UP` / `DOWN` | Move cursor |
| Menu | `A` / `START` | Play selected video |
| Playback | `LEFT` / `RIGHT` | Seek −5 s / +5 s (hold to auto-repeat) |
| Playback | `START` | Pause (shows `MM:SS / MM:SS` + progress bar) |
| Playback | `SELECT` | Return to menu (remembers cursor) |
| Pause | `START` | Resume |
| Pause | `LEFT` / `RIGHT` | Seek −5 s / +5 s and resume |
| Pause | `SELECT` | Return to menu |

## Building

Requires `avr-gcc`, `packrom`, `ffmpeg`/`ffprobe`, Python 3 + Pillow, and a host C99 compiler (`cc`).

```sh
cd default
make player          # build BADMEDIA.elf / .hex and run SRAM + cycle checks
make native-encoder  # compile host C99 encoder tools/encode_ba5h
make all             # build player + pack all available .uze ROMs
```

### Encoding Custom Videos (`*.BA5`)

Any video can be converted to a drop-in `.BA5` file and placed on the SD card root next to `BADAPPLE.uze`:

```sh
python3 tools/encode_source_to_ba5h.py input.mp4 MYVIDEO.BA5 \
  --audio-peak-normalize --deadband 0 --transport-floor 400 --sd-token-wait 64
```

Optional flags:
- `--bpp 2 --palette 00,52,AD,FF` — encode as `288×448i` 4-color (`2bpp`) with a custom 4-byte Uzebox `BBGGGRRR` hex palette (default neutral grayscale `00,52,AD,FF`; optional `--dither bayer --dither-strength 18` for ordered dithering).
- `--subtitles subs.srt --subtitle-style outline --subtitle-size 26 --subtitle-stroke 4` — crisp white text with thick black outline directly over video (`--subtitle-style band` for a solid black bottom band, `--subtitle-style split-outline` for top/bottom bilingual lines).
- `--prefilter "gblur=sigma=6.25:sigmaV=2.5"` — isotropic pre-blur for noisy/live-action sources (with `--deadband 8`).
- `--duration SECONDS` — trim source length.

Verify any generated `.BA5` stream offline before putting it on an SD card:

```sh
python3 tools/verify_ba5h.py MYVIDEO.BA5
```

## Included Streams & Verified Sizes (`wait=64`)

| File | Description | Stream Size | `FIFO_min` (at `wait=64`) |
|---|---|---:|---:|
| `BADAPPLE.uze` | Player + Bad Apple JP (subs) + English cover (`576×448i` 1bpp) | 42.53 MB (`20.4 MiB` zip) | `301` / `391` |
| `BADAPP4C.uze` | Player + Bad Apple JP (subs) + English cover (`288×448i` 2bpp 4-color) | 52.37 MB (`26.1 MiB` zip) | `331` / `351` |
| `BADENG.BA5` | Bad Apple!! (English cover standalone sidecar, `576×448i` 1bpp) | 16.89 MB | `391 / 2048` |
| `BADSAND.BA5` | TF2 Bad Sandvich (English outlined subs) | 22.60 MB | `283 / 2048` |
| `MECHANIS.BA5` | Mechanisms of Omniscience (subtitled) | 40.28 MB | `380 / 2048` |
| `MONARCH.BA5` | Monarch Omega (subtitled) | 38.18 MB | `375 / 2048` |
| `GALAPAGO.BA5` | Galapagos B&W | 18.60 MB | `518 / 2048` |
| `GHOSTRDR.BA5` | Ghostrider B&W | 7.45 MB | `521 / 2048` |

## Architecture & Docs

- [FORMAT.md](FORMAT.md) — `BA5H` v1 container header, scanline opcodes, SNES BRR4 layout, seek table, and dual-stream `.UZE` bundling.
- [TIMING.md](TIMING.md) — `576×448i` scanline timing, `TIMER1_COMPB` jitter-compensated HSync, HBlank wrap-safe budgets, and SRAM/Flash map.
- [CURRENT_STATE.txt](CURRENT_STATE.txt) — Quick summary of current firmware footprint and verified stream stats.
