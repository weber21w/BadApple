/* BA5H v1 encoder: ISO C99 + standard C library only.
 * Encodes 1440x448 (clock-exact) or 576x448 8-bit grayscale frames + 15720 Hz
 * unsigned-8 PCM into the BA5H 576x448i 1bpp (exact 20 clocks/byte = 2.500
 * clocks/pixel, alternating 2,3,2,3 cadence across 1,440 active clocks) stream
 * with authentic SNES BRR4 4-bit audio (4 adaptive IIR filters), exact HBlank
 * cycle budgeting, zero-detail-loss RAW_72 fallback, automatic solid-span SD
 * pumping, and paired-frame random-access seek table.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <time.h>

#define W_1BPP            576
#define W_2BPP            288
#define ROW_B             72
#define H                 224
#define FULL_H            448
#define CLK_W             1440
#define HEADER_BYTES      1024
#define AUDIO_SAMPLES     262
/* Per-field BRR4 layout (100% self-contained for click-free random seeks):
 *   4 B initial filter state (int16_t old1, int16_t old2)
 * + 16 full 9-byte SNES BRR4 blocks (256 samples) = 144 B
 * +  1 short 4-byte SNES BRR4 tail block (6 samples: 1 header + 3 nibble bytes) = 4 B
 * = 152 bytes/field total (exact 262 samples @ 15,720 Hz)! */
#define BRR4_FIELD_BYTES  152

#define HBLANK_BUDGET_NORMAL     162  /* hardware-verified usable HBlank cycles (poll=312) */
#define HBLANK_BUDGET_AFTER_RAW  140  /* hardware-verified usable HBlank cycles after RAW_72 */
#define MAX_OPS_CYCLES_NORMAL    128  /* hardware-verified CLI <= 305 (>=7c margin before 312) */
#define MAX_OPS_CYCLES_AFTER_RAW 106  /* hardware-verified CLI <= 306 (>=6c margin before 312) */

/* Must match UzeBadApple.c and videoModeBa5hCore.s defaults */
#define DEFAULT_FIFO_CAP     2048
#define DEFAULT_FIFO_TARGET  1792
#define DEFAULT_VBLANK_SLOTS 1250  /* conservative (32B burst + ASM BRR4 gets ~1,500+ in VBlank) */

static FILE *input_file, *audio_file, *output_file;
static const char *output_path;
static int output_created;

static void fail(const char *msg) {
    fprintf(stderr, "encode_ba5h: %s\n", msg);
    if (input_file) fclose(input_file);
    if (audio_file) fclose(audio_file);
    if (output_file) fclose(output_file);
    if (output_created) remove(output_path);
    exit(EXIT_FAILURE);
}

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void write_bytes(const void *data, size_t n) {
    if (fwrite(data, 1, n, output_file) != n) fail("output write failed");
}
static void open_output(const char *path) {
    FILE *ex = fopen(path, "rb");
    if (ex) { fclose(ex); fail("output already exists (use a staging path)"); }
    output_path = path;
    output_file = fopen(path, "wb");
    if (!output_file) fail("cannot create output");
    output_created = 1;
}
static void close_output(void) {
    int st = fclose(output_file);
    output_file = NULL;
    if (st) fail("output close failed");
    output_created = 0;
}
static unsigned parse_uint(const char *arg, unsigned maxv) {
    char *end; unsigned long n;
    if (!*arg || *arg == '-') fail("invalid nonnegative integer option");
    errno = 0; n = strtoul(arg, &end, 10);
    if (errno || *end || n > maxv) fail("integer option out of range");
    return (unsigned)n;
}

static const uint8_t SOLID_BYTE[4] = {0x00, 0x55, 0xAA, 0xFF};

static int solid_shade_of_byte(uint8_t b, int bpp) {
    if (b == 0x00) return 0;
    if (b == 0xFF) return 3;
    if (bpp == 2) {
        if (b == 0x55) return 1;
        if (b == 0xAA) return 2;
    }
    return -1;
}

static int is_solid_byte(uint8_t b, int bpp) {
    return solid_shade_of_byte(b, bpp) >= 0;
}

/* Exact active-video automatic solid-span SD slots from linebuf code-tile table:
 * A run of k >= 4 identical solid bytes ({0x00, 0xFF} in 1bpp; {0x00, 0x55, 0xAA, 0xFF}
 * in 2bpp) yields 1 + (k - 4) / 2 guaranteed SD slots (40 clocks per +2 bytes)! */
static int count_active_sd_slots(const uint8_t linebuf[ROW_B], int bpp) {
    int slots = 0, i = 0;
    while (i < ROW_B) {
        if (!is_solid_byte(linebuf[i], bpp)) { i++; continue; }
        int j = i + 1;
        while (j < ROW_B && linebuf[j] == linebuf[i]) j++;
        int k = j - i;
        if (k >= 4) slots += 1 + (k - 4) / 2;
        i = j;
    }
    return slots;
}

static int popcount8(uint8_t x) {
    int c = 0;
    while (x) { c += (x & 1); x >>= 1; }
    return c;
}

static int byte_pixel_err(uint8_t a, uint8_t b, int bpp) {
    if (bpp == 1) return popcount8((uint8_t)(a ^ b));
    int e = 0;
    for (int sh = 0; sh < 8; sh += 2) {
        int d = ((a >> sh) & 3) - ((b >> sh) & 3);
        e += d < 0 ? -d : d;
    }
    return e;
}

static int uzebox_luma(uint8_t c) {
    int r = (c & 7) * 255 / 7;
    int g = ((c >> 3) & 7) * 255 / 7;
    int b = ((c >> 6) & 3) * 255 / 3;
    return (77 * r + 150 * g + 29 * b + 128) >> 8;
}

static void parse_palette4(const char *s, uint8_t pal[4]) {
    unsigned v[4];
    if (sscanf(s, "%x,%x,%x,%x", &v[0], &v[1], &v[2], &v[3]) != 4 ||
        v[0] > 255 || v[1] > 255 || v[2] > 255 || v[3] > 255) {
        fail("palette must be 4 comma-separated hex bytes (e.g. 00,52,AD,FF)");
    }
    for (int i = 0; i < 4; i++) pal[i] = (uint8_t)v[i];
}

static const int BAYER4[4][4] = {
    { 0,  8,  2, 10},
    {12,  4, 14,  6},
    { 3, 11,  1,  9},
    {15,  7, 13,  5}
};
static const int H4_DITHER[4] = {0, 2, 1, 3};

static int quantize_2bpp_px(int v, int prev_px, const int thr[3], int deadband,
                            int full_y, int x, int dither_mode, int dither_str) {
    if (v <= 0) return 0;
    if (v >= 255) return 3;
    int qv = v;
    if (dither_mode == 1 && dither_str > 0) {
        int b = BAYER4[full_y & 3][x & 3];
        qv += ((b * 2 - 15) * dither_str) / 15;
    } else if (dither_mode == 2 && dither_str > 0) {
        int h = H4_DITHER[x & 3];
        qv += ((h * 2 - 3) * dither_str) / 3;
    }
    if (deadband > 0) {
        for (int k = 0; k < 3; k++) {
            if (qv >= thr[k] - deadband && qv < thr[k] + deadband &&
                (prev_px == k || prev_px == k + 1)) {
                return prev_px;
            }
        }
    }
    if (qv < thr[0]) return 0;
    if (qv < thr[1]) return 1;
    if (qv < thr[2]) return 2;
    return 3;
}

static void quantize_row_2bpp_1440(const uint8_t gray[CLK_W], const uint8_t prev_b[ROW_B],
                                   uint8_t out_b[ROW_B], const int thr[3], int deadband,
                                   int full_y, int dither_mode, int dither_str) {
    for (int i = 0; i < ROW_B; i++) {
        int base = i * 20;
        uint8_t prev = prev_b[i];
        uint8_t acc = 0;
        for (int p = 0; p < 4; p++) {
            int off = base + p * 5;
            int sum = (int)gray[off] + (int)gray[off + 1] + (int)gray[off + 2] +
                      (int)gray[off + 3] + (int)gray[off + 4];
            int avg = (sum + 2) / 5;
            int prev_px = (prev >> (6 - 2 * p)) & 3;
            int q = quantize_2bpp_px(avg, prev_px, thr, deadband, full_y, i * 4 + p, dither_mode, dither_str);
            acc = (uint8_t)((acc << 2) | q);
        }
        out_b[i] = acc;
    }
}

static void quantize_row_2bpp_288(const uint8_t gray[W_2BPP], const uint8_t prev_b[ROW_B],
                                  uint8_t out_b[ROW_B], const int thr[3], int deadband,
                                  int full_y, int dither_mode, int dither_str) {
    for (int i = 0; i < ROW_B; i++) {
        int base = i * 4;
        uint8_t prev = prev_b[i];
        uint8_t acc = 0;
        for (int p = 0; p < 4; p++) {
            int prev_px = (prev >> (6 - 2 * p)) & 3;
            int q = quantize_2bpp_px((int)gray[base + p], prev_px, thr, deadband,
                                     full_y, base + p, dither_mode, dither_str);
            acc = (uint8_t)((acc << 2) | q);
        }
        out_b[i] = acc;
    }
}

/* Clock-exact 2,3,2,3 sampling from 1440-wide gray row into 72 packed 1bpp bytes.
 * Within each 20-clock tile (8 pixels):
 *   bit 7 (px 0): clocks [ 0.. 1] (2c)
 *   bit 6 (px 1): clocks [ 2.. 4] (3c)
 *   bit 5 (px 2): clocks [ 5.. 6] (2c)
 *   bit 4 (px 3): clocks [ 7.. 9] (3c)
 *   bit 3 (px 4): clocks [10..11] (2c)
 *   bit 2 (px 5): clocks [12..14] (3c)
 *   bit 1 (px 6): clocks [15..16] (2c)
 *   bit 0 (px 7): clocks [17..19] (3c) */
static const int CLK_OFF[8] = {0, 2, 5, 7, 10, 12, 15, 17};
static const int CLK_LEN[8] = {2, 3, 2, 3,  2,  3,  2,  3};

static void quantize_row_1440(const uint8_t gray[CLK_W], const uint8_t prev_b[ROW_B],
                              uint8_t out_b[ROW_B], int deadband) {
    int lo = 128 - deadband;
    int hi = 128 + deadband;
    for (int i = 0; i < ROW_B; i++) {
        int base = i * 20;
        uint8_t prev = prev_b[i];
        uint8_t acc = 0;
        for (int b = 0; b < 8; b++) {
            int off = base + CLK_OFF[b];
            int len = CLK_LEN[b];
            int avg = (len == 2)
                ? ((int)gray[off] + (int)gray[off + 1] + 1) >> 1
                : (((int)gray[off] + (int)gray[off + 1] + (int)gray[off + 2]) * 341 + 512) >> 10;
            int bit;
            if (deadband > 0 && avg >= lo && avg < hi) {
                bit = (prev >> (7 - b)) & 1;
            } else {
                bit = (avg >= 128) ? 1 : 0;
            }
            acc = (uint8_t)((acc << 1) | bit);
        }
        out_b[i] = acc;
    }
}

static void quantize_row_576(const uint8_t gray[W_1BPP], const uint8_t prev_b[ROW_B],
                             uint8_t out_b[ROW_B], int deadband) {
    int lo = 128 - deadband;
    int hi = 128 + deadband;
    for (int i = 0; i < ROW_B; i++) {
        int base = i * 8;
        uint8_t prev = prev_b[i];
        uint8_t acc = 0;
        for (int b = 0; b < 8; b++) {
            int v = gray[base + b];
            int bit;
            if (deadband > 0 && v >= lo && v < hi) {
                bit = (prev >> (7 - b)) & 1;
            } else {
                bit = (v >= 128) ? 1 : 0;
            }
            acc = (uint8_t)((acc << 1) | bit);
        }
        out_b[i] = acc;
    }
}

/* ---- Authentic SNES BRR4 Encoder (bit-exact with ba5h_decode_brr4_asm!) ----
 * Signed 16-bit internal state (old1, old2 in [-32768..+32767]).
 * Exact 4 SNES SPC700 filters (arithmetic right shift, matching AVR ASM bit-for-bit):
 *   filter 0: pred = 0
 *   filter 1: pred = old1 - (old1 >> 4)                                    [15/16]
 *   filter 2: pred = 2*old1 - ((old1 * 3) >> 5) - old2 + (old2 >> 4)       [61/32, -15/16]
 *   filter 3: pred = 2*old1 - ((old1 * 13) >> 6) - old2 + ((old2 * 3) >> 4)[115/64, -13/16]
 * Note: AVR ASM uses exact floor arithmetic right shift (asr/ror) on signed values;
 * in C we use brr_asr(v, s) to guarantee 100% bit-exact two's-complement floor shift! */
static inline int32_t brr_asr(int32_t v, int s) {
    if (v >= 0) return v >> s;
    return -(((-v) + ((1 << s) - 1)) >> s);
}

static inline int32_t brr_predict(int filter, int16_t old1, int16_t old2) {
    int32_t p1 = (int32_t)old1;
    int32_t p2 = (int32_t)old2;
    switch (filter) {
        case 0: return 0;
        case 1: return p1 - brr_asr(p1, 4);
        case 2: return (p1 << 1) - brr_asr(p1 * 3, 5) - p2 + brr_asr(p2, 4);
        default: return (p1 << 1) - brr_asr(p1 * 13, 6) - p2 + brr_asr(p2 * 3, 4);
    }
}

static inline int16_t brr_step(int filter, int shift, int nib_s4, int16_t old1, int16_t old2) {
    int32_t delta = ((int32_t)nib_s4) << shift;
    int32_t s = delta + brr_predict(filter, old1, old2);
    if (s > 32767) s = 32767;
    else if (s < -32768) s = -32768;
    return (int16_t)s;
}

typedef struct {
    int16_t old1, old2;
} BrrState;

static void encode_brr4_block(BrrState *st, const uint8_t *pcm, int nsamp, uint8_t *out) {
    /* Exhaustively search all 4 filters x 13 shifts (52 candidates) for minimum
     * squared error in 16-bit target space (and 8-bit PWM output space!). */
    int64_t best_err = INT64_MAX;
    int best_filter = 0, best_shift = 0;
    uint8_t best_nibs[16];
    int16_t best_o1 = st->old1, best_o2 = st->old2;

    int32_t tgt[16];
    for (int i = 0; i < nsamp; i++) {
        /* Center of 8-bit bin: (pcm - 128) * 256 + 128, clamped to [-32768..32767] */
        int32_t t = ((int32_t)pcm[i] - 128) * 256 + 128;
        if (t > 32767) t = 32767;
        tgt[i] = t;
    }

    for (int filt = 0; filt < 4; filt++) {
        for (int shift = 0; shift <= 13; shift++) {
            int16_t o1 = st->old1, o2 = st->old2;
            int64_t err = 0;
            uint8_t nibs[16];
            int32_t half = (shift > 0) ? (1 << (shift - 1)) : 0;
            for (int i = 0; i < nsamp; i++) {
                int32_t pred = brr_predict(filt, o1, o2);
                int32_t diff = tgt[i] - pred;
                int n;
                if (diff >= 0) n = (int)((diff + half) >> shift);
                else           n = -(int)((-diff + half) >> shift);
                if (n > 7) n = 7;
                else if (n < -8) n = -8;

                /* Check n and adjacent n+-1 to handle saturation/rounding optimally */
                int16_t s0 = brr_step(filt, shift, n, o1, o2);
                int32_t e0 = tgt[i] - (int32_t)s0;
                int64_t be = (int64_t)e0 * e0;
                int bn = n;
                int16_t bs = s0;
                for (int dn = -1; dn <= 1; dn += 2) {
                    int cn = n + dn;
                    if (cn < -8 || cn > 7) continue;
                    int16_t cs = brr_step(filt, shift, cn, o1, o2);
                    int32_t ce = tgt[i] - (int32_t)cs;
                    int64_t ce2 = (int64_t)ce * ce;
                    if (ce2 < be) { be = ce2; bn = cn; bs = cs; }
                }
                err += be;
                if (err >= best_err) break;
                nibs[i] = (uint8_t)(bn & 0x0F);
                o2 = o1;
                o1 = bs;
            }
            if (err < best_err) {
                best_err = err;
                best_filter = filt;
                best_shift = shift;
                memcpy(best_nibs, nibs, (size_t)nsamp);
                best_o1 = o1;
                best_o2 = o2;
            }
        }
    }

    st->old1 = best_o1;
    st->old2 = best_o2;
    out[0] = (uint8_t)((best_shift << 4) | (best_filter << 2));
    for (int i = 0; i < nsamp; i += 2) {
        out[1 + i / 2] = (uint8_t)((best_nibs[i] << 4) | best_nibs[i + 1]);
    }
}

static void encode_brr4_field(BrrState *st, const uint8_t pcm[AUDIO_SAMPLES],
                              uint8_t out[BRR4_FIELD_BYTES], double *sq_err_acc) {
    /* Write initial 4-byte filter state so random seeks are 100% click-free! */
    put16(out + 0, (uint16_t)st->old1);
    put16(out + 2, (uint16_t)st->old2);
    BrrState verify = *st;

    uint8_t *p = out + 4;
    for (int blk = 0; blk < 16; blk++) {
        encode_brr4_block(st, pcm + blk * 16, 16, p);
        p += 9;
    }
    encode_brr4_block(st, pcm + 256, 6, p);

    /* Accumulate exact 8-bit PWM quantization MSE for SNR reporting */
    if (sq_err_acc) {
        const uint8_t *q = out + 4;
        for (int blk = 0; blk < 17; blk++) {
            int ns = (blk < 16) ? 16 : 6;
            uint8_t hdr = *q++;
            int sh = (hdr >> 4) & 0x0F;
            int flt = (hdr >> 2) & 0x03;
            for (int i = 0; i < ns; i += 2) {
                uint8_t b = *q++;
                for (int k = 0; k < 2; k++) {
                    int raw = (k == 0) ? ((b >> 4) & 0x0F) : (b & 0x0F);
                    if (raw >= 8) raw -= 16;
                    int16_t s = brr_step(flt, sh, raw, verify.old1, verify.old2);
                    verify.old2 = verify.old1;
                    verify.old1 = s;
                    int dec_u8 = ((int)brr_asr((int32_t)s, 8)) + 128;
                    if (dec_u8 < 0) dec_u8 = 0; else if (dec_u8 > 255) dec_u8 = 255;
                    int d = dec_u8 - (int)pcm[blk * 16 + i + k];
                    *sq_err_acc += (double)d * (double)d;
                }
            }
        }
    }
}

/* ---- Exact BA5H Line Patch Planner (72 bytes/row) ---- */
typedef struct {
    int type; /* 0=skip, 1=SPARSE_SET, 2=SPAN_COPY, 3=SPAN_FILL */
    int pos, len;
    uint8_t val;
} Op;

#define CYC_SPARSE_SET        19
#define CYC_SPAN_FILL(L)      (28 + 5 * (L))
#define CYC_SPAN_COPY(L)      (88 + 4 * (L))  /* includes worst-case 0x0FFF->0x0800 wrap */
#define CYC_SPARSE_BATCH(N)   (60 + 6 * (N))  /* ba5h_decode_done_nosd + worst-case odd wrap */
#define CYC_FAST_SPAN_COPY(L) (62 + 4 * (L))  /* ba5h_decode_done_nosd + worst-case wrap */

/* Serialize exact lossless patch using best of:
 *   - FAST_SINGLE_SET (0xA0..0xE7, 2 B)
 *   - SPARSE_BATCH (0xE8..0xF7, N=2..17, 1+2N B, 44+6N cyc)
 *   - FAST_SPAN_COPY (0xF8, L=2..24, 3+L B, 52+4L cyc)
 *   - PATCH_LINE (0x81..0x9F, DP over SPARSE_SET / SPAN_FILL / SPAN_COPY)
 * Returns encoded byte length (0 if cannot fit in max_cyc), writes to out[] and *out_cyc. */
static int encode_exact_patch(const uint8_t prev[ROW_B], const uint8_t target[ROW_B],
                              int max_cyc, uint8_t out[128], int *out_cyc) {
    int best_b = 1000000, best_c = 1000000;
    uint8_t best_buf[128];

    /* 1. Count exact changed bytes & bounding span */
    int diff_pos[ROW_B];
    int ndiff = 0;
    for (int i = 0; i < ROW_B; i++) {
        if (prev[i] != target[i]) diff_pos[ndiff++] = i;
    }
    if (ndiff == 0) { *out_cyc = 0; return 0; }

    /* Candidate A: FAST_SINGLE_SET (1 byte) */
    if (ndiff == 1 && CYC_SPARSE_SET <= max_cyc) {
        best_b = 2; best_c = CYC_SPARSE_SET;
        best_buf[0] = (uint8_t)(0xA0 + diff_pos[0]);
        best_buf[1] = target[diff_pos[0]];
    }

    /* Candidate B: SPARSE_BATCH (2..17 disjoint changed bytes, 6c/byte!) */
    if (ndiff >= 2 && ndiff <= 17) {
        int cc = CYC_SPARSE_BATCH(ndiff);
        int nb = 1 + 2 * ndiff;
        if (cc <= max_cyc && (nb < best_b || (nb == best_b && cc < best_c))) {
            best_b = nb; best_c = cc;
            best_buf[0] = (uint8_t)(0xE6 + ndiff);
            for (int k = 0; k < ndiff; k++) {
                best_buf[1 + 2 * k] = (uint8_t)diff_pos[k];
                best_buf[2 + 2 * k] = target[diff_pos[k]];
            }
        }
    }

    /* Candidate C: FAST_SPAN_COPY (bounding span 2..24 contiguous bytes, 4c/byte!) */
    {
        int span_p = diff_pos[0];
        int span_l = diff_pos[ndiff - 1] - span_p + 1;
        if (span_l >= 2 && span_l <= 24) {
            int cc = CYC_FAST_SPAN_COPY(span_l);
            int nb = 3 + span_l;
            if (cc <= max_cyc && (nb < best_b || (nb == best_b && cc < best_c))) {
                best_b = nb; best_c = cc;
                best_buf[0] = 0xF8;
                best_buf[1] = (uint8_t)span_l;
                best_buf[2] = (uint8_t)span_p;
                memcpy(best_buf + 3, target + span_p, (size_t)span_l);
            }
        }
    }

    /* Candidate D: DP over PATCH_LINE (mixes SPAN_FILL + SPAN_COPY + SPARSE_SET) */
    int dp_c[ROW_B + 1], dp_b[ROW_B + 1], dp_n[ROW_B + 1];
    Op choice[ROW_B + 1];
    int prev_i[ROW_B + 1];

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i <= ROW_B; i++) { dp_c[i] = 1000000; dp_b[i] = 1000000; dp_n[i] = 1000; }
        dp_c[0] = 0; dp_b[0] = 0; dp_n[0] = 0;
        for (int i = 0; i < ROW_B; i++) {
            if (dp_c[i] >= 1000000) continue;
            if (prev[i] == target[i]) {
                int nc = dp_c[i], nb = dp_b[i], nn = dp_n[i];
                int better = (pass == 0) ? (nb < dp_b[i + 1] || (nb == dp_b[i + 1] && nc < dp_c[i + 1]))
                                         : (nc < dp_c[i + 1] || (nc == dp_c[i + 1] && nb < dp_b[i + 1]));
                if (better) {
                    dp_c[i + 1] = nc; dp_b[i + 1] = nb; dp_n[i + 1] = nn;
                    prev_i[i + 1] = i; choice[i + 1].type = 0;
                }
            }
            if (dp_n[i] < 31) {
                /* SPARSE_SET */
                {
                    int nc = dp_c[i] + CYC_SPARSE_SET, nb = dp_b[i] + 2, nn = dp_n[i] + 1;
                    int better = (pass == 0) ? (nb < dp_b[i + 1] || (nb == dp_b[i + 1] && nc < dp_c[i + 1]))
                                             : (nc < dp_c[i + 1] || (nc == dp_c[i + 1] && nb < dp_b[i + 1]));
                    if (better) {
                        dp_c[i + 1] = nc; dp_b[i + 1] = nb; dp_n[i + 1] = nn;
                        prev_i[i + 1] = i; choice[i + 1] = (Op){1, i, 1, target[i]};
                    }
                }
                /* SPAN_FILL (len 2..30) */
                {
                    uint8_t v = target[i];
                    int maxl = 1;
                    while (i + maxl < ROW_B && maxl < 30 && target[i + maxl] == v) maxl++;
                    for (int L = 2; L <= maxl; L++) {
                        int nc = dp_c[i] + CYC_SPAN_FILL(L), nb = dp_b[i] + 3, nn = dp_n[i] + 1;
                        int better = (pass == 0) ? (nb < dp_b[i + L] || (nb == dp_b[i + L] && nc < dp_c[i + L]))
                                                 : (nc < dp_c[i + L] || (nc == dp_c[i + L] && nb < dp_b[i + L]));
                        if (better) {
                            dp_c[i + L] = nc; dp_b[i + L] = nb; dp_n[i + L] = nn;
                            prev_i[i + L] = i; choice[i + L] = (Op){3, i, L, v};
                        }
                    }
                }
                /* SPAN_COPY (len 2..16 inside PATCH_LINE) */
                {
                    int lim = ROW_B - i; if (lim > 16) lim = 16;
                    for (int L = 2; L <= lim; L++) {
                        int nc = dp_c[i] + CYC_SPAN_COPY(L), nb = dp_b[i] + 2 + L, nn = dp_n[i] + 1;
                        int better = (pass == 0) ? (nb < dp_b[i + L] || (nb == dp_b[i + L] && nc < dp_c[i + L]))
                                                 : (nc < dp_c[i + L] || (nc == dp_c[i + L] && nb < dp_b[i + L]));
                        if (better) {
                            dp_c[i + L] = nc; dp_b[i + L] = nb; dp_n[i + L] = nn;
                            prev_i[i + L] = i; choice[i + L] = (Op){2, i, L, 0};
                        }
                    }
                }
            }
        }
        if (dp_c[ROW_B] <= max_cyc && dp_n[ROW_B] <= 31 && dp_n[ROW_B] >= 1) {
            Op rev[32], ops[32]; int n = 0, cur = ROW_B;
            while (cur > 0) {
                if (choice[cur].type != 0) rev[n++] = choice[cur];
                cur = prev_i[cur];
            }
            for (int k = 0; k < n; k++) ops[k] = rev[n - 1 - k];
            int nb = (n == 1 && ops[0].type == 1) ? 2 : (1 + dp_b[ROW_B]);
            int nc = dp_c[ROW_B];
            if (nb < best_b || (nb == best_b && nc < best_c)) {
                best_b = nb; best_c = nc;
                int p = 0;
                if (n == 1 && ops[0].type == 1) {
                    best_buf[p++] = (uint8_t)(0xA0 + ops[0].pos);
                    best_buf[p++] = ops[0].val;
                } else {
                    best_buf[p++] = (uint8_t)(0x80 + n);
                    for (int k = 0; k < n; k++) {
                        if (ops[k].type == 1) {
                            best_buf[p++] = (uint8_t)ops[k].pos;
                            best_buf[p++] = ops[k].val;
                        } else if (ops[k].type == 2) {
                            best_buf[p++] = (uint8_t)(0x80 | (ops[k].len - 2));
                            best_buf[p++] = (uint8_t)ops[k].pos;
                            memcpy(best_buf + p, target + ops[k].pos, (size_t)ops[k].len);
                            p += ops[k].len;
                        } else {
                            best_buf[p++] = (uint8_t)(0xC0 | (ops[k].len - 2));
                            best_buf[p++] = (uint8_t)ops[k].pos;
                            best_buf[p++] = ops[k].val;
                        }
                    }
                }
            }
        }
    }

    if (best_b < 1000000) {
        memcpy(out, best_buf, (size_t)best_b);
        *out_cyc = best_c;
        return best_b;
    }
    *out_cyc = 0;
    return 0;
}

static int serialize_ops(const Op ops[32], int nops, const uint8_t target[ROW_B], uint8_t out[128]) {
    int p = 0;
    if (nops == 1 && ops[0].type == 1) {
        out[p++] = (uint8_t)(0xA0 + ops[0].pos);
        out[p++] = ops[0].val;
        return p;
    }
    /* If all ops are SPARSE_SET and 2..17, emit compact SPARSE_BATCH! */
    int all_sparse = (nops >= 2 && nops <= 17);
    for (int k = 0; all_sparse && k < nops; k++) {
        if (ops[k].type != 1) all_sparse = 0;
    }
    if (all_sparse) {
        out[p++] = (uint8_t)(0xE6 + nops);
        for (int k = 0; k < nops; k++) {
            out[p++] = (uint8_t)ops[k].pos;
            out[p++] = ops[k].val;
        }
        return p;
    }
    out[p++] = (uint8_t)(0x80 + nops);
    for (int k = 0; k < nops; k++) {
        if (ops[k].type == 1) {
            out[p++] = (uint8_t)ops[k].pos;
            out[p++] = ops[k].val;
        } else if (ops[k].type == 2) {
            out[p++] = (uint8_t)(0x80 | (ops[k].len - 2));
            out[p++] = (uint8_t)ops[k].pos;
            memcpy(out + p, target + ops[k].pos, (size_t)ops[k].len);
            p += ops[k].len;
        } else {
            out[p++] = (uint8_t)(0xC0 | (ops[k].len - 2));
            out[p++] = (uint8_t)ops[k].pos;
            out[p++] = ops[k].val;
        }
    }
    return p;
}

/* Zero-drip budgeted encoder: weights stale columns exponentially by stale_age[i]
 * AND strongly prioritizes clearing stale edges back to solid background (0x00/0xFF),
 * while also using SPARSE_BATCH (up to 14 disjoint bytes) and FAST_SPAN_COPY (up to 19
 * contiguous bytes) so no column can ever hang downward as a multi-line vertical streak! */
static int encode_budgeted(uint8_t linebuf[ROW_B], const uint8_t target[ROW_B],
                           const int stale_age[ROW_B], int bpp,
                           int max_bytes, int max_cyc, uint8_t out[128], int *out_cyc) {
    if (max_bytes < 2 || max_cyc < CYC_SPARSE_SET) { *out_cyc = 0; return 0; }
    int64_t w_err[ROW_B];
    for (int i = 0; i < ROW_B; i++) {
        int bits = byte_pixel_err(linebuf[i], target[i], bpp);
        if (!bits) { w_err[i] = 0; continue; }
        int age = stale_age[i];
        int64_t w = (int64_t)bits * (1 + 16LL * age * age);
        if (is_solid_byte(target[i], bpp)) {
            w *= (age > 0) ? 16 : 4; /* clear stale background drips first + unlock SD slots! */
        }
        w_err[i] = w;
    }

    /* Candidate 1: Pure SPARSE_BATCH (up to min(14, (max_cyc-44)/6, (max_bytes-1)/2) bytes!) */
    uint8_t best_buf[128];
    uint8_t best_lb[ROW_B];
    int best_nb = 0, best_cyc = 0;
    int64_t best_gain = 0;

    {
        int max_n_c = (max_cyc >= 60) ? ((max_cyc - 60) / 6) : 0;
        int max_n_b = (max_bytes - 1) / 2;
        int max_n = max_n_c < max_n_b ? max_n_c : max_n_b;
        if (max_n > 17) max_n = 17;
        if (max_n >= 2) {
            int idx[ROW_B], ncand = 0;
            for (int i = 0; i < ROW_B; i++) if (w_err[i] > 0) idx[ncand++] = i;
            /* Sort descending by w_err */
            for (int a = 0; a < ncand; a++) {
                int bi = a;
                for (int b = a + 1; b < ncand; b++)
                    if (w_err[idx[b]] > w_err[idx[bi]]) bi = b;
                int t = idx[a]; idx[a] = idx[bi]; idx[bi] = t;
            }
            int take = ncand < max_n ? ncand : max_n;
            if (take >= 2) {
                /* Sort chosen positions ascending for cache-friendly order */
                for (int a = 0; a < take; a++)
                    for (int b = a + 1; b < take; b++)
                        if (idx[b] < idx[a]) { int t = idx[a]; idx[a] = idx[b]; idx[b] = t; }
                int64_t gain = 0;
                uint8_t tmp_lb[ROW_B];
                memcpy(tmp_lb, linebuf, ROW_B);
                uint8_t tmp[128];
                tmp[0] = (uint8_t)(0xE6 + take);
                for (int k = 0; k < take; k++) {
                    int p = idx[k];
                    tmp[1 + 2 * k] = (uint8_t)p;
                    tmp[2 + 2 * k] = target[p];
                    tmp_lb[p] = target[p];
                    gain += w_err[p];
                }
                if (gain > best_gain) {
                    best_gain = gain;
                    best_nb = 1 + 2 * take;
                    best_cyc = CYC_SPARSE_BATCH(take);
                    memcpy(best_buf, tmp, (size_t)best_nb);
                    memcpy(best_lb, tmp_lb, ROW_B);
                }
            }
        }
    }

    /* Candidate 2: Single FAST_SPAN_COPY (up to 24 contiguous bytes, 4c/byte!) */
    {
        int max_l_c = (max_cyc >= 62) ? ((max_cyc - 62) / 4) : 0;
        int max_l_b = max_bytes - 3;
        int max_l = max_l_c < max_l_b ? max_l_c : max_l_b;
        if (max_l > 24) max_l = 24;
        if (max_l >= 2) {
            int64_t fsc_gain = 0;
            int fsc_pos = -1, fsc_len = 0;
            for (int i = 0; i < ROW_B; i++) {
                if (!w_err[i]) continue;
                int64_t sum = 0;
                int lim = ROW_B - i; if (lim > max_l) lim = max_l;
                for (int L = 1; L <= lim; L++) {
                    sum += w_err[i + L - 1];
                    if (L >= 2 && w_err[i + L - 1] > 0 && sum > fsc_gain) {
                        fsc_gain = sum; fsc_pos = i; fsc_len = L;
                    }
                }
            }
            if (fsc_pos >= 0 && fsc_gain > best_gain) {
                best_gain = fsc_gain;
                best_nb = 3 + fsc_len;
                best_cyc = CYC_FAST_SPAN_COPY(fsc_len);
                best_buf[0] = 0xF8;
                best_buf[1] = (uint8_t)fsc_len;
                best_buf[2] = (uint8_t)fsc_pos;
                memcpy(best_buf + 3, target + fsc_pos, (size_t)fsc_len);
                memcpy(best_lb, linebuf, ROW_B);
                memcpy(best_lb + fsc_pos, target + fsc_pos, (size_t)fsc_len);
            }
        }
    }

    /* Candidate 3: Greedy mixed PATCH_LINE (excels when SPAN_FILL clears wide runs!) */
    {
        uint8_t tmp_lb[ROW_B];
        int64_t cur_w[ROW_B];
        memcpy(tmp_lb, linebuf, ROW_B);
        memcpy(cur_w, w_err, sizeof(cur_w));
        Op ops[32]; int nops = 0, payload_b = 0, used_c = 0;
        int64_t gain = 0;
        while (nops < 31) {
            int best_type = 0, best_pos = -1, best_len = 1, best_op_b = 0, best_cost_c = 0;
            int64_t best_num = 0;
            int best_den = 1;
            if (used_c + CYC_SPARSE_SET <= max_cyc) {
                int total_b = (nops == 0) ? 2 : (1 + payload_b + 2);
                if (total_b <= max_bytes) {
                    for (int i = 0; i < ROW_B; i++) {
                        if (cur_w[i] > 0 && cur_w[i] * best_den > best_num * 2) {
                            best_num = cur_w[i]; best_den = 2;
                            best_type = 1; best_pos = i; best_len = 1;
                            best_op_b = 2; best_cost_c = CYC_SPARSE_SET;
                        }
                    }
                }
            }
            if (1 + payload_b + 3 <= max_bytes) {
                for (int i = 0; i < ROW_B; i++) {
                    if (!cur_w[i]) continue;
                    uint8_t v = target[i];
                    int64_t sum_e = cur_w[i];
                    for (int L = 2; L <= 30 && i + L <= ROW_B && target[i + L - 1] == v; L++) {
                        int cc = CYC_SPAN_FILL(L);
                        if (used_c + cc > max_cyc) break;
                        int64_t ei = cur_w[i + L - 1];
                        if (!ei) continue;
                        sum_e += ei;
                        if (sum_e * best_den > best_num * 3) {
                            best_num = sum_e; best_den = 3;
                            best_type = 3; best_pos = i; best_len = L;
                            best_op_b = 3; best_cost_c = cc;
                        }
                    }
                }
            }
            if (1 + payload_b + 4 <= max_bytes) {
                for (int i = 0; i < ROW_B; i++) {
                    if (!cur_w[i]) continue;
                    int64_t sum_e = cur_w[i];
                    for (int L = 2; L <= 16 && i + L <= ROW_B; L++) {
                        int cc = CYC_SPAN_COPY(L);
                        int op_b = 2 + L;
                        if (used_c + cc > max_cyc || 1 + payload_b + op_b > max_bytes) break;
                        int64_t ei = cur_w[i + L - 1];
                        sum_e += ei;
                        if (!ei) continue;
                        if (sum_e * best_den > best_num * op_b) {
                            best_num = sum_e; best_den = op_b;
                            best_type = 2; best_pos = i; best_len = L;
                            best_op_b = op_b; best_cost_c = cc;
                        }
                    }
                }
            }
            if (!best_type) break;
            ops[nops++] = (Op){best_type, best_pos, best_len,
                               (best_type == 2) ? 0 : target[best_pos]};
            for (int k = 0; k < best_len; k++) {
                tmp_lb[best_pos + k] = (best_type == 2) ? target[best_pos + k] : target[best_pos];
                gain += cur_w[best_pos + k];
                cur_w[best_pos + k] = 0;
            }
            used_c += best_cost_c;
            payload_b += best_op_b;
        }
        if (nops > 0 && gain > best_gain) {
            best_gain = gain;
            best_nb = serialize_ops(ops, nops, target, best_buf);
            /* If serialize_ops promoted to SPARSE_BATCH, update cycle cost */
            int all_sp = (nops >= 2 && nops <= 17);
            for (int k = 0; all_sp && k < nops; k++) if (ops[k].type != 1) all_sp = 0;
            best_cyc = all_sp ? CYC_SPARSE_BATCH(nops) : used_c;
            memcpy(best_lb, tmp_lb, ROW_B);
        }
    }

    if (best_nb == 0) { *out_cyc = 0; return 0; }
    memcpy(linebuf, best_lb, ROW_B);
    memcpy(out, best_buf, (size_t)best_nb);
    *out_cyc = best_cyc;
    return best_nb;
}

/* ---- Exact FIFO / SD Transport Model ---- */
typedef struct {
    int occ, phase, byte_lo, min_occ;
    int cap, target, wait;
} Fifo;

static void fifo_svc(Fifo *f) {
    if (f->occ >= f->target) return;
    if (f->phase < 2) {
        f->occ++;
        f->byte_lo = (f->byte_lo + 1) & 255;
        if (!f->byte_lo) f->phase++;
    } else if (f->phase < 4 + f->wait) {
        f->phase++;
    } else {
        f->phase = 0;
        f->byte_lo = 0;
    }
}

static void fifo_consume(Fifo *f, int n) {
    f->occ -= n;
    if (f->occ < f->min_occ) f->min_occ = f->occ;
}

typedef struct {
    uint32_t fp_len;
    uint32_t max_line;
    uint32_t raw72_cnt;
    uint32_t solid_cnt;
    uint32_t rep_cnt;
    uint32_t rc_cnt;
    uint32_t hard_rc_cnt;
    Fifo fifo_out;
} FieldPassRes;

static void encode_field_pass(uint8_t (*q_rows)[ROW_B], const int line_cap[H],
                              const Fifo *fifo_in, int safe, int floor_val, int bpp,
                              uint8_t fbuf[H * 80], FieldPassRes *res) {
    Fifo fifo = *fifo_in;
    uint8_t linebuf[ROW_B];
    int stale_age[ROW_B];
    memset(linebuf, 0, sizeof(linebuf));
    memset(stale_age, 0, sizeof(stale_age));
    memset(res, 0, sizeof(*res));

    uint32_t fp_len = 0;
    int rep_run = 0, sol_run = 0, sol_shade = -1;
    int prev_was_raw = 0;

    #define FLUSH_RUNS() do { \
        if (rep_run > 0) { \
            fbuf[fp_len++] = (uint8_t)(rep_run - 1); \
            fifo_consume(&fifo, 1); \
            rep_run = 0; \
        } \
        if (sol_run > 0) { \
            if (sol_shade == 0 || sol_shade == 3) { \
                fbuf[fp_len++] = (uint8_t)((sol_shade == 3 ? 0x60 : 0x40) | (sol_run - 1)); \
                fifo_consume(&fifo, 1); \
            } else { \
                fbuf[fp_len++] = (uint8_t)(sol_shade == 1 ? 0xF9 : 0xFA); \
                fbuf[fp_len++] = (uint8_t)(sol_run - 1); \
                fifo_consume(&fifo, 2); \
            } \
            sol_run = 0; \
        } \
    } while (0)

    for (int y = 0; y < H; y++) {
        const uint8_t *target = q_rows[y];
        int shade0 = solid_shade_of_byte(target[0], bpp);
        int is_solid = (shade0 >= 0);
        if (is_solid) {
            for (int i = 1; i < ROW_B; i++) {
                if (target[i] != target[0]) { is_solid = 0; break; }
            }
        }
        int same = (memcmp(linebuf, target, ROW_B) == 0);
        int hb_sd = 0, act_sd = 0, line_emitted_b = 0;

        if (same) {
            if (sol_run > 0) FLUSH_RUNS();
            res->rep_cnt++;
            rep_run++;
            if (rep_run == 64) { FLUSH_RUNS(); line_emitted_b = 1; }
            hb_sd = 2;
            act_sd = count_active_sd_slots(linebuf, bpp);
            prev_was_raw = 0;
        } else if (is_solid) {
            int max_sol = (shade0 == 0 || shade0 == 3) ? 32 : 64;
            if (rep_run > 0 || (sol_run > 0 && sol_shade != shade0)) FLUSH_RUNS();
            sol_shade = shade0;
            sol_run++;
            res->solid_cnt++;
            memset(linebuf, SOLID_BYTE[shade0], ROW_B);
            if (sol_run == max_sol) {
                FLUSH_RUNS();
                line_emitted_b = (shade0 == 0 || shade0 == 3) ? 1 : 2;
            }
            hb_sd = 2;
            act_sd = 36;
            prev_was_raw = 0;
        } else {
            FLUSH_RUNS();
            int max_ops = prev_was_raw ? MAX_OPS_CYCLES_AFTER_RAW : MAX_OPS_CYCLES_NORMAL;
            uint8_t exact_buf[128];
            int cyc = 0;
            int bytes = encode_exact_patch(linebuf, target, max_ops, exact_buf, &cyc);
            int use_raw = (bytes == 0 || bytes >= 74);
            int cand_b = use_raw ? 74 : bytes;
            int cand_hb = use_raw ? 1 : ((cyc <= 40 && !prev_was_raw) ? 1 : 0);

            int cap_b = line_cap ? line_cap[y] : 74;
            int hard_rc = safe && (fifo.occ - cand_b < floor_val);
            int soft_rc = (!hard_rc) && (cand_b > cap_b);
            if (hard_rc || soft_rc) {
                uint8_t tmp[128];
                int avail = safe ? (fifo.occ - floor_val) : cap_b;
                int lim = hard_rc ? (avail < 32 ? avail : 32) : cap_b;
                if (safe && lim > avail) lim = avail;
                if (lim < 0) lim = 0;
                int rc_cyc = 0;
                int nb = encode_budgeted(linebuf, target, stale_age, bpp, lim, max_ops, tmp, &rc_cyc);
                res->rc_cnt++;
                if (hard_rc) res->hard_rc_cnt++;
                if (nb == 0) {
                    rep_run++;
                    if (rep_run == 64) { FLUSH_RUNS(); line_emitted_b = 1; }
                    hb_sd = 2;
                } else {
                    memcpy(fbuf + fp_len, tmp, (size_t)nb);
                    fp_len += (uint32_t)nb;
                    fifo_consume(&fifo, nb);
                    line_emitted_b = nb;
                    hb_sd = (rc_cyc <= 40 && !prev_was_raw) ? 1 : 0;
                }
                act_sd = count_active_sd_slots(linebuf, bpp);
                prev_was_raw = 0;
            } else if (use_raw) {
                res->raw72_cnt++;
                memcpy(linebuf, target, ROW_B);
                fbuf[fp_len++] = 0x80;
                memcpy(fbuf + fp_len, target, ROW_B);
                fp_len += ROW_B;
                fbuf[fp_len++] = 0x00; /* trailing black tile 72 sentinel */
                fifo_consume(&fifo, 74);
                line_emitted_b = 74;
                hb_sd = cand_hb;
                act_sd = 0;
                prev_was_raw = 1;
            } else {
                memcpy(linebuf, target, ROW_B);
                memcpy(fbuf + fp_len, exact_buf, (size_t)bytes);
                fp_len += (uint32_t)bytes;
                fifo_consume(&fifo, bytes);
                line_emitted_b = bytes;
                hb_sd = cand_hb;
                act_sd = count_active_sd_slots(linebuf, bpp);
                prev_was_raw = 0;
            }
        }
        /* Update per-column staleness tracker so any skipped byte is fixed on the very next row */
        for (int i = 0; i < ROW_B; i++) {
            if (linebuf[i] == target[i]) stale_age[i] = 0;
            else if (stale_age[i] < 16) stale_age[i]++;
        }
        if ((uint32_t)line_emitted_b > res->max_line) res->max_line = (uint32_t)line_emitted_b;
        for (int s = 0; s < hb_sd + act_sd; s++) fifo_svc(&fifo);
    }
    FLUSH_RUNS();
    #undef FLUSH_RUNS

    res->fp_len = fp_len;
    res->fifo_out = fifo;
}

static void read_audio(uint8_t block[AUDIO_SAMPLES]) {
    size_t n = 0;
    if (audio_file) {
        n = fread(block, 1, AUDIO_SAMPLES, audio_file);
        if (ferror(audio_file)) fail("audio read failed");
    }
    memset(block + n, 128, AUDIO_SAMPLES - n);
}

static void usage(void) {
    puts("Usage: encode_ba5h FRAMES.gray OUTPUT.BA5 [--audio-u8 PCM.u8]\n"
         "  [--bpp 1|2] [--palette 00,52,AD,FF] [--dither none|h4|bayer] [--dither-strength N]\n"
         "  [--input-width 1440|576|288] [--pcm-raw] [--deadband N]\n"
         "  [--transport-safe] [--transport-floor 512] [--sd-token-wait 64]\n"
         "  [--fifo-bytes 2048] [--fifo-target 1792] [--vblank-slots 1250]\n"
         "  [--temporal-interlace] [--limit-fields N]\n"
         "Mode 1bpp: 576x448i (2.5 c/px, 2,3,2,3 cadence). Mode 2bpp: 288x448i 4-color (5.0 c/px).\n"
         "Audio is mono unsigned-8 PCM at 15720 Hz (encoded to SNES BRR4 unless --pcm-raw).");
}

int main(int argc, char **argv) {
    const char *audio_path = NULL;
    int in_w = CLK_W;
    int bpp = 1;
    uint8_t pal[4] = {0x00, 0x52, 0xAD, 0xFF};
    int dither_set = 0, dither_mode = 0, dither_str = 18;
    int pcm_raw = 0, deadband = 0, safe = 0, temporal = 0;
    int floor_val = 512, wait = 0;
    int fifo_cap = DEFAULT_FIFO_CAP, fifo_target = DEFAULT_FIFO_TARGET;
    int vblank_slots = DEFAULT_VBLANK_SLOTS;
    unsigned limit = 0;

    if (argc == 2 && !strcmp(argv[1], "--help")) { usage(); return 0; }
    if (argc < 3) { usage(); return EXIT_FAILURE; }
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--pcm-raw")) pcm_raw = 1;
        else if (!strcmp(argv[i], "--transport-safe")) safe = 1;
        else if (!strcmp(argv[i], "--temporal-interlace")) temporal = 1;
        else if (!strcmp(argv[i], "--bpp") && i + 1 < argc) bpp = (int)parse_uint(argv[++i], 2);
        else if (!strcmp(argv[i], "--palette") && i + 1 < argc) parse_palette4(argv[++i], pal);
        else if (!strcmp(argv[i], "--dither") && i + 1 < argc) {
            const char *m = argv[++i];
            dither_set = 1;
            if (!strcmp(m, "bayer")) dither_mode = 1;
            else if (!strcmp(m, "h4")) dither_mode = 2;
            else if (!strcmp(m, "none")) dither_mode = 0;
            else fail("dither must be none, h4, or bayer");
        }
        else if (!strcmp(argv[i], "--dither-strength") && i + 1 < argc) dither_str = (int)parse_uint(argv[++i], 64);
        else if (!strcmp(argv[i], "--input-width") && i + 1 < argc) in_w = (int)parse_uint(argv[++i], 2048);
        else if (!strcmp(argv[i], "--audio-u8") && i + 1 < argc) audio_path = argv[++i];
        else if (!strcmp(argv[i], "--deadband") && i + 1 < argc) deadband = (int)parse_uint(argv[++i], 100);
        else if (!strcmp(argv[i], "--transport-floor") && i + 1 < argc) floor_val = (int)parse_uint(argv[++i], 2304);
        else if (!strcmp(argv[i], "--sd-token-wait") && i + 1 < argc) wait = (int)parse_uint(argv[++i], 255);
        else if (!strcmp(argv[i], "--fifo-bytes") && i + 1 < argc) fifo_cap = (int)parse_uint(argv[++i], 2560);
        else if (!strcmp(argv[i], "--fifo-target") && i + 1 < argc) fifo_target = (int)parse_uint(argv[++i], 2304);
        else if (!strcmp(argv[i], "--vblank-slots") && i + 1 < argc) vblank_slots = (int)parse_uint(argv[++i], 3000);
        else if (!strcmp(argv[i], "--limit-fields") && i + 1 < argc) limit = parse_uint(argv[++i], 65535);
        else fail("unknown option or missing argument");
    }
    if (bpp != 1 && bpp != 2) fail("bpp must be 1 or 2");
    if (bpp == 1 && in_w != CLK_W && in_w != W_1BPP) fail("1bpp input-width must be 1440 or 576");
    if (bpp == 2 && in_w != CLK_W && in_w != W_2BPP) fail("2bpp input-width must be 1440 or 288");
    if (safe && floor_val < 256) fail("transport floor must be >= 256");
    if (!dither_set) dither_mode = 0; /* default none: cleanest solid spans & zero jailbars */
    int eff_dither = dither_mode ? dither_str : 0;

    int thr[3] = {37, 127, 218};
    if (bpp == 2) {
        int lum[4];
        for (int i = 0; i < 4; i++) lum[i] = uzebox_luma(pal[i]);
        thr[0] = (lum[0] + lum[1]) / 2;
        thr[1] = (lum[1] + lum[2]) / 2;
        thr[2] = (lum[2] + lum[3]) / 2;
    }

    input_file = fopen(argv[1], "rb");
    if (!input_file) fail("cannot open grayscale video");
    if (audio_path) {
        audio_file = fopen(audio_path, "rb");
        if (!audio_file) fail("cannot open PCM audio");
    }
    open_output(argv[2]);

    uint8_t header[HEADER_BYTES];
    memset(header, 0, sizeof(header));
    memcpy(header, "BA5H", 4);
    put16(header + 0x04, 1);
    put16(header + 0x06, HEADER_BYTES);
    put16(header + 0x08, bpp == 2 ? W_2BPP : W_1BPP);
    put16(header + 0x0a, H);
    header[0x0c] = 20;              /* clocks per byte (1bpp: 2.5 c/px; 2bpp: 5.0 c/px) */
    header[0x0d] = (uint8_t)bpp;    /* 1=1bpp (576x448i) or 2=2bpp (288x448i) */
    header[0x0e] = ROW_B;           /* 72 bytes/row */
    header[0x0f] = pcm_raw ? 0 : 2; /* 2=SNES BRR4 (152 B/field), 0=raw 8-bit PCM */
    put16(header + 0x18, AUDIO_SAMPLES);
    put16(header + 0x1a, 15720);
    put32(header + 0x1c, HEADER_BYTES);
    put16(header + 0x30, pcm_raw ? AUDIO_SAMPLES : BRR4_FIELD_BYTES);
    put32(header + 0x34, 0);
    put16(header + 0x38, FULL_H);
    header[0x3a] = 1;
    header[0x3b] = 0;
    if (bpp == 2) {
        header[0x3c] = pal[0];
        header[0x3d] = pal[1];
        header[0x3e] = pal[2];
        header[0x3f] = pal[3];
    } else {
        header[0x3c] = 0x00;
        header[0x3d] = 0xFF;
    }
    memcpy(header + 0x70, "SEEK", 4);
    put16(header + 0x7c, 2);
    header[0x7e] = 4;
    header[0x7f] = 1;
    if (safe) {
        memcpy(header + 0x80, "TSAF", 4);
        put16(header + 0x84, (unsigned)floor_val);
        header[0x88] = (uint8_t)wait;
    }
    write_bytes(header, sizeof(header));

    size_t frame_bytes = (size_t)in_w * FULL_H;
    uint8_t *frame = (uint8_t *)malloc(frame_bytes);
    uint32_t *offsets = (uint32_t *)malloc(32768u * sizeof(uint32_t));
    if (!frame || !offsets) fail("out of memory");

    Fifo fifo = {0, 0, 0, fifo_cap, fifo_cap, fifo_target, wait};
    while (fifo.occ < fifo.target) fifo_svc(&fifo);
    fifo.min_occ = fifo.occ;

    BrrState brr = {0, 0};
    double brr_sq_err = 0.0;
    uint32_t fields = 0, payload = 0, max_field = 0, max_line = 0, raw72_total = 0;
    uint64_t rc_rows = 0, solid_rows = 0, rep_rows = 0;
    int audio_bytes = pcm_raw ? AUDIO_SAMPLES : BRR4_FIELD_BYTES;
    clock_t started = clock();

    for (;;) {
        int count = temporal ? 1 : 2;
        if (limit && fields >= limit) break;
        size_t n = fread(frame, 1, frame_bytes, input_file);
        if (!n) { if (ferror(input_file)) fail("video read failed"); break; }
        if (n != frame_bytes) fail("truncated grayscale frame");

        for (int pi = 0; pi < count; pi++) {
            if (limit && fields >= limit) break;
            if (fields >= 65535) fail("exceeds 65535-field limit");
            if (!(fields & 1u)) offsets[fields / 2] = payload;

            int parity = temporal ? (int)(fields & 1u) : pi;
            uint8_t pcm[AUDIO_SAMPLES], aud_enc[AUDIO_SAMPLES];
            read_audio(pcm);
            if (pcm_raw) memcpy(aud_enc, pcm, AUDIO_SAMPLES);
            else encode_brr4_field(&brr, pcm, aud_enc, &brr_sq_err);

            write_bytes(aud_enc, (size_t)audio_bytes);
            if (fields > 0) {
                fifo_consume(&fifo, audio_bytes);
                for (int s = 0; s < vblank_slots; s++) fifo_svc(&fifo);
            }

            uint8_t q_rows[H][ROW_B];
            uint8_t prev_b[ROW_B];
            memset(prev_b, 0, sizeof(prev_b));
            for (int y = 0; y < H; y++) {
                int full_y = 2 * y + parity;
                const uint8_t *gray = frame + (size_t)full_y * (size_t)in_w;
                if (bpp == 2) {
                    if (in_w == CLK_W) quantize_row_2bpp_1440(gray, prev_b, q_rows[y], thr, deadband, full_y, dither_mode, eff_dither);
                    else               quantize_row_2bpp_288(gray, prev_b, q_rows[y], thr, deadband, full_y, dither_mode, eff_dither);
                } else {
                    if (in_w == CLK_W) quantize_row_1440(gray, prev_b, q_rows[y], deadband);
                    else               quantize_row_576(gray, prev_b, q_rows[y], deadband);
                }
                memcpy(prev_b, q_rows[y], ROW_B);
            }

            static uint8_t fbuf_best[H * 80], fbuf_try[H * 80];
            FieldPassRes best_res;
            encode_field_pass(q_rows, NULL, &fifo, safe, floor_val, bpp, fbuf_best, &best_res);

            if (safe && best_res.hard_rc_cnt > 0) {
                /* Selective pacing: keep RAW_72 on the hardest lines (most changed
                 * bytes from previous row) and only cap the easiest excess lines to
                 * SPARSE_BATCH (31 B) first, before ever lowering the global cap! */
                int diff_cnt[H], order[H];
                for (int y = 0; y < H; y++) {
                    int dc = 0;
                    const uint8_t *pr = (y == 0) ? NULL : q_rows[y - 1];
                    for (int i = 0; i < ROW_B; i++) {
                        uint8_t pv = pr ? pr[i] : 0;
                        if (q_rows[y][i] != pv) dc++;
                    }
                    diff_cnt[y] = dc;
                    order[y] = y;
                }
                for (int a = 0; a < H; a++) {
                    int bi = a;
                    for (int b = a + 1; b < H; b++)
                        if (diff_cnt[order[b]] > diff_cnt[order[bi]]) bi = b;
                    int t = order[a]; order[a] = order[bi]; order[bi] = t;
                }
                /* Try keeping top K hardest lines at full 74B RAW_72, rest capped at 31B */
                static const int keep_pct[] = {75, 50, 35, 20, 10, 0};
                int n_hard = 0;
                for (int y = 0; y < H; y++) if (diff_cnt[y] > 14) n_hard++;
                for (size_t ki = 0; ki < sizeof(keep_pct) / sizeof(keep_pct[0]); ki++) {
                    int keep_n = (n_hard * keep_pct[ki]) / 100;
                    int caps[H];
                    for (int y = 0; y < H; y++) caps[y] = 31;
                    for (int k = 0; k < keep_n && k < H; k++) caps[order[k]] = 74;
                    FieldPassRes try_res;
                    encode_field_pass(q_rows, caps, &fifo, safe, floor_val, bpp, fbuf_try, &try_res);
                    if (try_res.hard_rc_cnt < best_res.hard_rc_cnt ||
                        (try_res.hard_rc_cnt == best_res.hard_rc_cnt && try_res.rc_cnt < best_res.rc_cnt)) {
                        memcpy(fbuf_best, fbuf_try, try_res.fp_len);
                        best_res = try_res;
                    }
                    if (best_res.hard_rc_cnt == 0) break;
                }
                if (best_res.hard_rc_cnt > 0) {
                    static const int caps_ladder[] = {25, 19, 13};
                    for (size_t ci = 0; ci < sizeof(caps_ladder) / sizeof(caps_ladder[0]); ci++) {
                        int caps[H];
                        for (int y = 0; y < H; y++) caps[y] = caps_ladder[ci];
                        FieldPassRes try_res;
                        encode_field_pass(q_rows, caps, &fifo, safe, floor_val, bpp, fbuf_try, &try_res);
                        if (try_res.hard_rc_cnt < best_res.hard_rc_cnt) {
                            memcpy(fbuf_best, fbuf_try, try_res.fp_len);
                            best_res = try_res;
                        }
                        if (best_res.hard_rc_cnt == 0) break;
                    }
                }
            }

            fifo = best_res.fifo_out;
            raw72_total += best_res.raw72_cnt;
            solid_rows += best_res.solid_cnt;
            rep_rows += best_res.rep_cnt;
            rc_rows += best_res.rc_cnt;
            if (best_res.max_line > max_line) max_line = best_res.max_line;

            uint32_t field_bytes = (uint32_t)audio_bytes + best_res.fp_len;
            write_bytes(fbuf_best, best_res.fp_len);
            if (UINT32_MAX - HEADER_BYTES - payload < field_bytes + 32768u * 4u)
                fail("BA5H 32-bit size limit exceeded");
            payload += field_bytes;
            if (field_bytes > max_field) max_field = field_bytes;
            fields++;
        }
    }

    if (!fields) fail("source produced no video fields");
    if (safe && fifo.min_occ < 256) fail("modeled FIFO fell below 256-byte hardware guard");

    uint32_t frames30 = (fields + 1) / 2;
    put32(header + 0x10, frames30);
    put32(header + 0x14, fields);
    put32(header + 0x20, payload);
    put32(header + 0x24, max_field);
    put32(header + 0x28, max_line);
    put32(header + 0x2c, raw72_total);
    put32(header + 0x74, HEADER_BYTES + payload);
    put32(header + 0x78, frames30);
    if (safe) put16(header + 0x86, (unsigned)fifo.min_occ);

    for (uint32_t i = 0; i < frames30; i++) {
        uint8_t off[4];
        put32(off, offsets[i]);
        write_bytes(off, 4);
    }
    if (fseek(output_file, 0, SEEK_SET)) fail("cannot seek output header");
    write_bytes(header, HEADER_BYTES);

    fclose(input_file); input_file = NULL;
    if (audio_file) { fclose(audio_file); audio_file = NULL; }
    close_output();
    free(frame); free(offsets);

    double rms_err = 0.0;
    if (!pcm_raw && fields > 0) {
        double mse = brr_sq_err / ((double)fields * AUDIO_SAMPLES);
        rms_err = mse > 0.0 ? mse : 0.0;
    }
    printf("BA5H (%dx448i %dbpp): %u fields (%.2fs), %u payload bytes (%.2f MB), avg %.1f B/f, max field %u, max line %u\n",
           bpp == 2 ? W_2BPP : W_1BPP, bpp,
           fields, fields / 60.0, payload, (HEADER_BYTES + payload + frames30 * 4.0) / 1e6,
           (double)payload / fields, max_field, max_line);
    printf("rows: raw72 %u, solid %.0f, repeat %.0f, transport-rc %.0f; FIFO min %d/%d (wait=%d); BRR4 MSE %.4f (8-bit); CPU %.3fs\n",
           raw72_total, (double)solid_rows, (double)rep_rows, (double)rc_rows,
           fifo.min_occ, fifo_cap, wait, rms_err, (double)(clock() - started) / CLOCKS_PER_SEC);
    return 0;
}
