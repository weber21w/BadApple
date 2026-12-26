#!/usr/bin/env python3
"""Encode any video source to BA5H v1 (576x448i 1bpp + SNES BRR4 audio).

Uses ffmpeg for decoding, clock-exact area-resampling to 1440x448 (matching the
exact 2,3,2,3 AVR clock positions across the 1,440-cycle active scanline),
optional prefilters/subtitles, and peak-normalized 15720 Hz audio, then invokes
the native C99 encoder tools/encode_ba5h.
"""
from __future__ import annotations

import argparse
from array import array
import json
import math
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

CLK_W = 1440
BA5H_W = 576
FULL_H = 448
AUDIO_RATE = 15720
CLK_OFF = (0, 2, 5, 7, 10, 12, 15, 17)
CLK_LEN = (2, 3, 2, 3, 2, 3, 2, 3)

FONT_CANDIDATES = (
    '/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf',
    '/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf',
    '/usr/share/fonts/truetype/liberation/LiberationSansNarrow-Bold.ttf',
    'C:/Windows/Fonts/ARIALBD.TTF',
    'C:/Windows/Fonts/ARIALNB.TTF',
)


def _parse_srt_time(s: str) -> float:
    h, m, sec, ms = map(int, re.split('[:,]', s.strip()))
    return h * 3600.0 + m * 60.0 + sec + ms / 1000.0


def load_subtitle_cues(path: Path, preserve_newlines: bool = False) -> list[tuple[float, float, str]]:
    """Load timed text cues from either an .srt file or a *-captions.json file."""
    if path.suffix.lower() == '.json':
        data = json.loads(path.read_text(encoding='utf-8'))
        return [(float(c['start']), float(c['end']), str(c['text'])) for c in data['cues']]
    raw = path.read_text(encoding='utf-8-sig').strip()
    cues: list[tuple[float, float, str]] = []
    joiner = '\n' if preserve_newlines else ' '
    for block in re.split(r'\n\s*\n', raw):
        lines = [ln.strip() for ln in block.splitlines() if ln.strip()]
        if len(lines) < 3 or '-->' not in lines[1]:
            continue
        start_s, end_s = lines[1].split('-->', 1)
        text = joiner.join(lines[2:])
        cues.append((_parse_srt_time(start_s), _parse_srt_time(end_s), text))
    return cues


def _dilate_576_rows(fill_rows: list[int], stroke: int) -> list[int]:
    """Dilate a 576-wide 1bpp image (one 576-bit int per row) by a Euclidean disk."""
    band_h = len(fill_rows)
    if stroke <= 0:
        return list(fill_rows)
    mask_576 = (1 << BA5H_W) - 1
    out = [0] * band_h
    for dy in range(-stroke, stroke + 1):
        rx = math.isqrt(stroke * stroke - dy * dy)
        for sy, rval in enumerate(fill_rows):
            if not rval:
                continue
            ty = sy + dy
            if 0 <= ty < band_h:
                h = rval
                for dx in range(1, rx + 1):
                    h |= ((rval << dx) & mask_576) | (rval >> dx)
                out[ty] |= h
    return out


def _extract_outline_runs(band, band_top: int, stroke: int) -> tuple[int, int, list[tuple[int, bytes]]]:
    """Dilate a 576-wide 1bpp glyph mask by a Euclidean disk and return
    (y_abs, h_rows, runs) of clock-exact 1440-wide opaque (0x00/0xFF) spans."""
    band_h = band.height
    packed = band.tobytes()
    fill_rows = [int.from_bytes(packed[y * 72:(y + 1) * 72], 'big')
                 for y in range(band_h)]
    outline_rows = _dilate_576_rows(fill_rows, stroke)
    active_ys = [y for y, ov in enumerate(outline_rows) if ov]
    if not active_ys:
        return (0, 0, [])
    y_lo, y_hi = active_ys[0], active_ys[-1] + 1
    runs: list[tuple[int, bytes]] = []
    for y in range(y_lo, y_hi):
        ov = outline_rows[y]
        if not ov:
            continue
        out_b = ov.to_bytes(72, 'big')
        fill_b = fill_rows[y].to_bytes(72, 'big')
        # Sentinel 1 = transparent, 0 = black outline, 255 = white fill
        row_state = bytearray([1] * CLK_W)
        for i in range(72):
            ob = out_b[i]
            if not ob:
                continue
            fb = fill_b[i]
            base_x = i * 20
            for bit in range(8):
                m = 0x80 >> bit
                if ob & m:
                    off = base_x + CLK_OFF[bit]
                    ln = CLK_LEN[bit]
                    row_state[off:off + ln] = (b'\xff' if (fb & m) else b'\x00') * ln
        row_base = (y - y_lo) * CLK_W
        x = 0
        while x < CLK_W:
            if row_state[x] == 1:
                x += 1
                continue
            x0 = x
            while x < CLK_W and row_state[x] != 1:
                x += 1
            runs.append((row_base + x0, bytes(row_state[x0:x])))
    return (band_top + y_lo, y_hi - y_lo, runs)


def render_crisp_576_cues(cues: list[tuple[float, float, str]], font_size: int = 30,
                          band_top: int = 312, style: str = 'band',
                          stroke: int = 4) -> tuple[int, str, list[tuple[float, float, object]]]:
    """Rasterize timed captions into crisp 576-wide 1bpp captions expanded
    clock-exact to 1440-wide grayscale (0 or 255) so encode_ba5h reproduces every
    letter stroke bit-for-bit with natural word spacing and zero blur.

    style='band'          : solid black bottom band with crisp white text (Mechanisms/Monarch).
    style='outline'       : white text with thick black outline at bottom over video.
    style='split-outline' : 2-line bilingual cues split cleanly between top (line 1, e.g. Romaji)
                            and bottom (line 2, e.g. English) with thick black outline, keeping
                            both lines full-size while separating the two FIFO bursts across the frame.
    """
    from PIL import Image, ImageDraw, ImageFont

    font_path = next((p for p in FONT_CANDIDATES if Path(p).is_file()), None)
    if font_path is None:
        raise SystemExit('No bold TrueType font found for subtitle rendering')
    font = ImageFont.truetype(font_path, font_size)
    band_h = FULL_H - band_top
    is_outline = style in ('outline', 'split-outline')
    pad_x = 16 + (stroke if is_outline else 0)
    max_w = BA5H_W - 2 * pad_x

    def wrap_line(txt: str) -> list[str]:
        words = txt.split()
        out_lines: list[str] = []
        cur = ''
        for w in words:
            cand = f'{cur} {w}'.strip()
            if cur and font.getlength(cand) > max_w:
                out_lines.append(cur)
                cur = w
            else:
                cur = cand
        if cur:
            out_lines.append(cur)
        return out_lines

    rendered: list[tuple[float, float, object]] = []
    for start, end, text in cues:
        if style == 'split-outline':
            parts = [p.strip() for p in text.splitlines() if p.strip()]
            slices: list[tuple[int, int, list[tuple[int, bytes]]]] = []
            line_h = font_size + 8 + stroke
            if len(parts) >= 2:
                # Top band (line 1, e.g. Romaji) and bottom band (line 2, e.g. English)
                top_lines = wrap_line(parts[0])
                bot_lines = wrap_line(' '.join(parts[1:]))
                for lines_grp, y_band, align_bottom in (
                    (top_lines, 8, False),
                    (bot_lines, FULL_H - 96, True),
                ):
                    bh = 96
                    bimg = Image.new('1', (BA5H_W, bh), 0)
                    bdraw = ImageDraw.Draw(bimg)
                    tot_h = len(lines_grp) * line_h
                    y0 = (bh - (16 + stroke) - tot_h) if align_bottom else (8 + stroke)
                    y0 = max(stroke + 2, y0)
                    for idx, ln in enumerate(lines_grp):
                        bbox = font.getbbox(ln)
                        tw = bbox[2] - min(0, bbox[0])
                        x0 = max(pad_x, (BA5H_W - tw) // 2 - min(0, bbox[0]))
                        bdraw.text((x0, y0 + idx * line_h), ln, font=font, fill=1)
                    sl = _extract_outline_runs(bimg, y_band, stroke)
                    if sl[1] > 0:
                        slices.append(sl)
            elif parts:
                bot_lines = wrap_line(parts[0])
                bh = 96
                bimg = Image.new('1', (BA5H_W, bh), 0)
                bdraw = ImageDraw.Draw(bimg)
                tot_h = len(bot_lines) * line_h
                y0 = max(stroke + 2, bh - (16 + stroke) - tot_h)
                for idx, ln in enumerate(bot_lines):
                    bbox = font.getbbox(ln)
                    tw = bbox[2] - min(0, bbox[0])
                    x0 = max(pad_x, (BA5H_W - tw) // 2 - min(0, bbox[0]))
                    bdraw.text((x0, y0 + idx * line_h), ln, font=font, fill=1)
                sl = _extract_outline_runs(bimg, FULL_H - 96, stroke)
                if sl[1] > 0:
                    slices.append(sl)
            rendered.append((start, end, slices))
            continue

        lines = wrap_line(text)
        band = Image.new('1', (BA5H_W, band_h), 0)
        draw = ImageDraw.Draw(band)
        line_h = font_size + 8 + (stroke if is_outline else 0)
        total_h = len(lines) * line_h
        bottom_margin = 16 + stroke if is_outline else 14
        y0 = max(8 + (stroke if is_outline else 0), band_h - bottom_margin - total_h)
        for idx, line in enumerate(lines):
            bbox = font.getbbox(line)
            tw = bbox[2] - min(0, bbox[0])
            x0 = max(pad_x, (BA5H_W - tw) // 2 - min(0, bbox[0]))
            draw.text((x0, y0 + idx * line_h), line, font=font, fill=1)

        if style == 'band':
            packed = band.tobytes()  # 72 bytes per row
            out = bytearray(CLK_W * band_h)
            for y in range(band_h):
                row_in = packed[y * 72:(y + 1) * 72]
                base_y = y * CLK_W
                for i in range(72):
                    b = row_in[i]
                    if not b:
                        continue
                    base_x = base_y + i * 20
                    for bit in range(8):
                        if b & (0x80 >> bit):
                            off = base_x + CLK_OFF[bit]
                            ln = CLK_LEN[bit]
                            out[off:off + ln] = b'\xff' * ln
            rendered.append((start, end, bytes(out)))
        else:
            rendered.append((start, end, [_extract_outline_runs(band, band_top, stroke)]))
    return band_top, style, rendered


def overlay_subtitles_on_raw(video_path: Path, band_top: int, style: str,
                             cues: list[tuple[float, float, object]]) -> None:
    """In-place overlay of rendered 1440-wide captions onto frames.gray."""
    frame_bytes = CLK_W * FULL_H
    band_off = band_top * CLK_W
    total_frames = video_path.stat().st_size // frame_bytes
    cue_idx = 0
    applied = 0
    with video_path.open('r+b') as fh:
        for f in range(total_frames):
            t = f / 30.0
            while cue_idx < len(cues) and t >= cues[cue_idx][1]:
                cue_idx += 1
            if cue_idx < len(cues) and cues[cue_idx][0] <= t < cues[cue_idx][1]:
                payload = cues[cue_idx][2]
                if style == 'band':
                    fh.seek(f * frame_bytes + band_off)
                    fh.write(payload)
                else:
                    for y_abs, h_rows, runs in payload:
                        if h_rows > 0:
                            pos = f * frame_bytes + y_abs * CLK_W
                            fh.seek(pos)
                            buf = bytearray(fh.read(h_rows * CLK_W))
                            for off, seg in runs:
                                buf[off:off + len(seg)] = seg
                            fh.seek(pos)
                            fh.write(buf)
                applied += 1
    print(f'subtitles ({style}): overlaid {len(cues)} cues across {applied}/{total_frames} frames',
          file=sys.stderr)


def peak_normalize_u8(raw_float: bytes) -> bytes:
    samples = array('f')
    samples.frombytes(raw_float)
    if sys.byteorder != 'little':
        samples.byteswap()
    if not samples:
        return b''
    positive, negative = max(samples), min(samples)
    limits = []
    if positive > 0:
        limits.append(126.0 / (128.0 * positive))
    if negative < 0:
        limits.append(127.0 / (-128.0 * negative))
    gain = min(limits) if limits else 1.0
    pcm = bytes(max(1, min(254, round(128 + v * 128 * gain))) for v in samples)
    print(f'audio peak normalize: gain {gain:.4f} ({20*math.log10(gain):+.2f} dB), range {min(pcm)}..{max(pcm)}',
          file=sys.stderr)
    return pcm


def extract_audio(source: Path, duration: float, volume: float, normalize_peak: bool) -> bytes:
    cmd = ['ffmpeg', '-v', 'error', '-i', str(source)]
    if duration > 0:
        cmd += ['-t', f'{duration:.9f}']
    if volume != 1.0:
        cmd += ['-af', f'volume={volume:.4f}']
    cmd += [
        '-vn', '-ac', '1', '-ar', str(AUDIO_RATE),
        '-acodec', 'pcm_f32le' if normalize_peak else 'pcm_u8',
        '-f', 'f32le' if normalize_peak else 'u8', '-'
    ]
    raw = subprocess.check_output(cmd)
    return peak_normalize_u8(raw) if normalize_peak else raw


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('source', type=Path)
    ap.add_argument('dst', type=Path)
    ap.add_argument('--native-encoder', type=Path)
    ap.add_argument('--duration', type=float, default=0.0)
    ap.add_argument('--audio-volume', type=float, default=1.0)
    ap.add_argument('--audio-peak-normalize', action='store_true')
    ap.add_argument('--pcm-raw', action='store_true')
    ap.add_argument('--crop', default='',
                    help='optional ffmpeg crop W:H:X:Y applied BEFORE scaling to 1440x448')
    ap.add_argument('--prefilter', default='',
                    help='extra ffmpeg video filters after 1440x448 scale')
    ap.add_argument('--subtitles', type=Path,
                    help='SRT or *-captions.json file overlaid as crisp 576-wide 1bpp captions')
    ap.add_argument('--bitmap-subtitles', type=Path, dest='subtitles',
                    help='alias for --subtitles (accepts .srt or *-captions.json)')
    ap.add_argument('--subtitle-size', type=int, default=30)
    ap.add_argument('--subtitle-style', choices=('band', 'outline', 'split-outline'), default='band')
    ap.add_argument('--subtitle-stroke', type=int, default=4)
    ap.add_argument('--bpp', type=int, choices=(1, 2), default=1,
                    help='1 = 576x448i 1bpp (default), 2 = 288x448i 4-color 2bpp')
    ap.add_argument('--palette', default='00,52,AD,FF',
                    help='2bpp 4-color Uzebox BBGGGRRR hex palette (default 00,52,AD,FF)')
    ap.add_argument('--dither', choices=('none', 'bayer', 'h4'), default='none',
                    help='2bpp dithering mode: none (default, cleanest), bayer (4x4), or h4 (4x1)')
    ap.add_argument('--dither-strength', type=int, default=18,
                    help='dither amplitude for 2bpp when --dither != none (0..64, default 18)')
    ap.add_argument('--deadband', type=int, default=0)
    ap.add_argument('--transport-safe', action='store_true', default=True)
    ap.add_argument('--no-transport-safe', action='store_false', dest='transport_safe')
    ap.add_argument('--transport-floor', type=int, default=512)
    ap.add_argument('--sd-token-wait', type=int, default=64)
    ap.add_argument('--limit-fields', type=int, default=0)
    args = ap.parse_args()

    exe = (args.native_encoder or Path(__file__).with_name(
        'encode_ba5h.exe' if os.name == 'nt' else 'encode_ba5h')).resolve()
    if not exe.is_file():
        ap.error(f'native encoder not found: {exe}; build with make native-encoder')

    rendered_subs = None
    if args.subtitles:
        if not args.subtitles.is_file():
            raise SystemExit(f'subtitle file not found: {args.subtitles}')
        raw_cues = load_subtitle_cues(args.subtitles, preserve_newlines=(args.subtitle_style == 'split-outline'))
        rendered_subs = render_crisp_576_cues(
            raw_cues, font_size=args.subtitle_size,
            style=args.subtitle_style, stroke=args.subtitle_stroke)

    audio = extract_audio(args.source, args.duration, args.audio_volume, args.audio_peak_normalize)

    # Scale to 1440x448 for exact 2/3 AVR clock-position area sampling!
    chain = ['fps=30']
    if args.crop:
        chain.append(f'crop={args.crop}')
    chain.append(f'scale={CLK_W}:{FULL_H}:flags=area')
    if args.prefilter:
        chain.append(args.prefilter)
    chain.append('format=gray')

    cmd = ['ffmpeg', '-v', 'error', '-i', str(args.source)]
    if args.duration > 0:
        cmd += ['-t', f'{args.duration:.9f}']
    if args.limit_fields > 0:
        frames30 = (args.limit_fields + 1) // 2
        cmd += ['-frames:v', str(frames30)]
    cmd += ['-an', '-vf', ','.join(chain), '-vsync', '0', '-f', 'rawvideo', '-pix_fmt', 'gray']

    args.dst.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.ba5h-', dir=args.dst.parent) as work:
        work_p = Path(work)
        video_path = work_p / 'frames.gray'
        audio_path = work_p / 'audio.u8'
        out_path = work_p / 'stream.ba5'
        audio_path.write_bytes(audio)
        subprocess.run(cmd + [str(video_path)], check=True)
        if rendered_subs is not None:
            overlay_subtitles_on_raw(video_path, rendered_subs[0], rendered_subs[1], rendered_subs[2])

        enc = [str(exe), str(video_path), str(out_path), '--audio-u8', str(audio_path),
               '--input-width', str(CLK_W), '--bpp', str(args.bpp), '--deadband', str(args.deadband)]
        if args.bpp == 2:
            enc += ['--palette', args.palette, '--dither', args.dither,
                    '--dither-strength', str(args.dither_strength)]
        if args.pcm_raw:
            enc.append('--pcm-raw')
        if args.transport_safe:
            enc += ['--transport-safe', '--transport-floor', str(args.transport_floor),
                    '--sd-token-wait', str(args.sd_token_wait)]
        if args.limit_fields > 0:
            enc += ['--limit-fields', str(args.limit_fields)]
        subprocess.run(enc, check=True)
        os.replace(out_path, args.dst)

    print(f'wrote {args.dst}: {args.dst.stat().st_size / 1e6:.2f} MB')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
