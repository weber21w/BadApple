/*
 * UzeBadApple BA5H video mode core
 *
 * 576x448i (224 active lines/field), 1bpp monochrome (0x00 Black / 0xFF White),
 * exact 20 clocks per 8 pixels (2.500 clocks/pixel, exact alternating 2,3,2,3
 * cadence across 72 bytes = 1,440 active clocks), direct SD CMD18, no SPI RAM.
 *
 * Architecture:
 *   - 72-byte 256-byte-aligned linear scanline buffer (ba5h_linebuf @ 0x1000)
 *     rendered by an 8.7 KB Flash code-tile table (ba5h_linebuf_table, 17 words/
 *     entry, exact 20 clocks/8 pixels). Allows 100% arbitrary 576-pixel binary
 *     patterns on EVERY scanline with ZERO minimum run length and ZERO detail loss.
 *   - Zero-byte automatic active-video SD pumping: whenever >= 4 consecutive
 *     identical solid bytes (0x00 or 0xFF) appear in ba5h_linebuf, the solid
 *     tiles automatically pump 1 SD byte per 2 solid tiles (40 clocks) with zero
 *     marker bytes in the stream.
 *   - Dense / hard-cut scanlines use RAW_72 (opcode 0x80): rendered directly from
 *     hardware-wrapped FIFO (0x0800..0x0FFF) via ba5h_raw_table (8 KB, 16 words/
 *     entry, exact 20 clocks) while simultaneously updating ba5h_linebuf in-place.
 *   - HBlank uses hardware-jitter-compensated TIMER1_COMPB micro-ISRs for exact
 *     0-cycle NTSC sync (cbi=47, sbi=183, x=0 out=347, x=576 black=1787).
 *   - Audio: authentic SNES BRR4 (4-bit with 4 adaptive 2nd-order IIR filters,
 *     152 bytes/field = 4B initial state + 16x9B + 1x4B tail = exact 262 samples
 *     at 15,720 Hz), decoded by ba5h_decode_brr4_asm during VBlank into mix_buf.
 *   - Pipelined 32-byte burst AVR assembly VBlank refill (ba5h_refill_raw_asm).
 */

#define RLE3_LINES         224
#define BA5H_ROW_BYTES     72

#ifndef BADAPPLE_FIFO_BYTES
#define BADAPPLE_FIFO_BYTES 2048
#endif
#ifndef BADAPPLE_FIFO_TARGET_HI
#define BADAPPLE_FIFO_TARGET_HI 7
#endif
#if (BADAPPLE_FIFO_BYTES % 256) != 0
#error BADAPPLE_FIFO_BYTES must be a multiple of 256
#endif
#define RLE3_FIFO_TARGET_HI BADAPPLE_FIFO_TARGET_HI
#define RLE3_FIFO_BYTES     BADAPPLE_FIFO_BYTES

/* Exact Timer1 COMPB / scanline phase constants (verified against stock kernel
 * TCNT1 grid in cuzebox-ex: cbi=47, sbi=183, x=0 out=347, x=576 black=1787). */
#define BA5H_VSYNC_OCR1B    0x031A  /* 0x031D - 3 (compensates 3c sbic+jmp skip) */
#define BA5H_OCR1B_CBI      0x0010  /* fires cbi ISR -> cbi=47 */
#define BA5H_OCR1B_SBI      0x0095  /* fires sbi ISR -> sbi=183 */
#define BA5H_OCR1B_RAW_END  0x06FA  /* fires right after x=576 black tile 72 (1787) */

.global render_start
.global playback_start
.global StartPlayback
.global StopPlayback
.global StartMenu
.global StartBuffering
.global InitializeVideoMode
.global DisplayLogo
.global VideoModeVsync
.global vram
.global sub_video_mode_rle1
.global ba4g_compb
.global ba5h_refill_raw_asm
.global ba5h_decode_brr4_asm

.global rle3_fifo
.global rle3_fifo_read_ptr
.global rle3_fifo_write_ptr
.global rle3_fifo_count
.global rle3_sd_byte_lo
.global rle3_sd_phase
.global rle3_fields_left
.global rle3_stream_idle
.global ba5h_linebuf
.global ba5h_video_bpp
.global ba5h_palette
.extern rle3_stream_error

.extern mix_buf
.extern mix_pos
.extern ba_audio_write_ptr
.extern ba_audio_enabled

/* -------------------------------------------------------------------------
 * Hardware-aligned SRAM layout:
 *   .ba5h_fifo    @ 0x0800..0x0FFF: rle3_fifo[2048] (exact 2048-byte aligned
 *                 so `andi XH,0x07; ori XH,0x08` wraps any pointer in 2c!)
 *   .ba5h_linebuf @ 0x1000..0x104F: ba5h_linebuf[80] (256-byte aligned;
 *                 72 active bytes + 8 prefetch/sentinel pad bytes).
 * ------------------------------------------------------------------------- */
.section .ba5h_fifo,"aw",@nobits
.balign 2048
rle3_fifo:              .space RLE3_FIFO_BYTES

.section .ba5h_linebuf,"aw",@nobits
.balign 256
ba5h_linebuf:           .space 80

.section .bss
vram:                   .space 1
render_start:           .space 1
playback_start:         .space 1
rle3_fifo_read_ptr:     .space 2
rle3_fifo_write_ptr:    .space 2
rle3_fifo_count:        .space 2
rle3_sd_byte_lo:        .space 1
rle3_sd_phase:          .space 1
rle3_fields_left:       .space 2
rle3_stream_idle:       .space 1
ba5h_line_mode:         .space 1   /* 0=linebuf, 1=solid, 2=raw72 */
ba5h_saved_raw_rd:      .space 2   /* next FIFO read ptr after RAW_72 */
ba5h_video_bpp:         .space 1   /* 1=576x448i 1bpp, 2=288x448i 2bpp */
ba5h_palette:           .space 4   /* RGB332 palette loaded into r2..r5 */
ba5h_lb_stride:         .space 1   /* 17 (1bpp) or 15 (2bpp) */
ba5h_lb_tbl_hi:         .space 1   /* hi8(pm(linebuf table)) */
ba5h_raw_stride:        .space 1   /* 16 (1bpp) or 14 (2bpp) */
ba5h_raw_tbl_hi:        .space 1   /* hi8(pm(raw table)) */

.section .text

/* -------------------------------------------------------------------------
 * Exact 13-clock constant-time SD received-byte store (r22 = SPDR byte).
 * Updates X (write ptr @ 0x0800..0x0FFF), r25:r24 (count), r15 (byte_lo),
 * r23 (sd_phase: 0..1=512B data, 2..3=CRC, 4=wait 0xFE token).
 * ------------------------------------------------------------------------- */
.macro BA5H_SD_STORE13
    cpi  r23,2                        /* 1 */
    brlo .Lsd_data_\@                 /* 2 taken -> 3; 1 nt -> 2 */
    cpi  r23,4                        /* 1 (3) */
    breq .Lsd_tok_\@                  /* 2 taken -> 5; 1 nt -> 4 */
    inc  r23                          /* 1 (5) */
    lpm                               /* 3 (8) */
    lpm                               /* 3 (11) */
    rjmp .Lsd_done_\@                 /* 2 (13) */
.Lsd_tok_\@:
    cpi  r22,0xfe                     /* 1 (6) */
    breq .Lsd_tok_ok_\@               /* 2 taken -> 8; 1 nt -> 7 */
    lpm                               /* 3 (10) */
    nop                               /* 1 (11) */
    rjmp .Lsd_done_\@                 /* 2 (13) */
.Lsd_tok_ok_\@:
    clr  r23                          /* 1 (9) */
    clr  r15                          /* 1 (10) */
    nop                               /* 1 (11) */
    rjmp .Lsd_done_\@                 /* 2 (13) */
.Lsd_data_\@:
    /* Entry = 3c. Need 10c: st(2)+subi(1)+sbci(1)+cpi/brne/ldi(3)+inc/brne/inc(3) = 10 -> 13! */
    st   X+,r22
    subi r24,0xff
    sbci r25,0xff
    cpi  XH,hi8(rle3_fifo + RLE3_FIFO_BYTES)
    brne .Lsd_fifo_nowrap_\@
    ldi  XH,hi8(rle3_fifo)
.Lsd_fifo_nowrap_\@:
    inc  r15
    brne .Lsd_data_nonwrap_\@
    inc  r23
.Lsd_data_nonwrap_\@:
.Lsd_done_\@:
.endm

/* Fast branchless FIFO consumer byte load via X+ (0x0800..0x0FFF: 4 clocks). */
.macro BA5H_FIFO_LD_X dst
    ld   \dst,X+
    andi XH,0x07
    ori  XH,0x08
.endm

/* Fast FIFO consumer byte load + decrement r25:r24 by 1 (6 clocks). */
.macro BA5H_FIFO_POP_X dst
    ld   \dst,X+
    andi XH,0x07
    ori  XH,0x08
    subi r24,1
    sbci r25,0
.endm

/* Pass 4L first-HSync alignment for menu/buffering/blank/EOF (1112 clocks). */
.macro RLE3_FIRST_HSYNC_ALIGN
    ldi  ZL,lo8(277)
    ldi  ZH,hi8(277)
.Lalign_loop_\@:
    sbiw ZL,1
    brne .Lalign_loop_\@
    rjmp .
    nop
.endm

/* =========================================================================
 * TIMER1_COMPB micro-ISR dispatcher for BA5H active 224-line field.
 * Entered from kernelPatch/uzeboxVideoEngineCore.s via:
 *   sbic GPIOR0, 0   (1c when set)
 *   jmp  ba4g_compb  (3c)
 * GPIOR0 states:
 *   0b001 = RAW_72 active scanline terminator (after x=576 black tile 72)
 *   0b011 = HBlank cbi SYNC_PIN (exact TCNT1=47) + PCM + sync_pulse--
 *   0b111 = HBlank sbi SYNC_PIN (exact TCNT1=183) + disable OCIE1B
 * ========================================================================= */
ba4g_compb:
    sbis _SFR_IO_ADDR(GPIOR0),1
    rjmp ba5h_raw72_line_end
    sbic _SFR_IO_ADDR(GPIOR0),2
    rjmp ba5h_compb_sbi

/* ---- HSync fall (cbi at exact TCNT1=47 / 0x2F) + 1 PCM byte + sync_pulse-- ---- */
ba5h_compb_cbi:
    push ZL
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)     /* lands in 0x20..0x25 (0-cycle jitter!) */

    sbrc ZL,2
    rjmp .+8
    sbrc ZL,1
    rjmp .+4
    nop
    rjmp .
    sbrs ZL,0
    rjmp .

    /* Exits jitter absorber at 0x20+11 = 43 -> +4c pad -> cbi starts at exact TCNT1=47! */
    rjmp .
    rjmp .
    cbi  _SFR_IO_ADDR(SYNC_PORT),SYNC_PIN

    in   ZL,_SFR_IO_ADDR(SREG)
    push ZL
    push ZH
    push r16

    /* Decrement kernel scanline counter */
    lds  ZL,sync_pulse
    dec  ZL
    sts  sync_pulse,ZL

    /* Output 1 PCM sample from 524-byte double ring (mix_buf) */
    lds  ZL,mix_pos
    lds  ZH,mix_pos+1
    ld   r16,Z+
#if BADAPPLE_PCM_GAIN == 50
    subi r16,0x80
    asr  r16
    subi r16,0x80
#elif BADAPPLE_PCM_GAIN == 75
    push r0
    subi r16,0x80
    mov  r0,r16
    asr  r0
    asr  r0
    sub  r16,r0
    subi r16,0x80
    pop  r0
#endif
    sts  _SFR_MEM_ADDR(OCR2A),r16
    cpi  ZL,lo8(mix_buf + 524)
    ldi  r16,hi8(mix_buf + 524)
    cpc  ZH,r16
    brne .Lba5h_pcm_nowrap
    ldi  ZL,lo8(mix_buf)
    ldi  ZH,hi8(mix_buf)
.Lba5h_pcm_nowrap:
    sts  mix_pos,ZL
    sts  mix_pos+1,ZH

    /* Arm COMPB for sbi SYNC_PIN at exact TCNT1=183 (0xB7) */
    ldi  r16,hi8(BA5H_OCR1B_SBI)
    sts  _SFR_MEM_ADDR(OCR1BH),r16
    ldi  r16,lo8(BA5H_OCR1B_SBI)
    sts  _SFR_MEM_ADDR(OCR1BL),r16
    ldi  r16,(1<<OCF1B)
    sts  _SFR_MEM_ADDR(TIFR1),r16
    sbi  _SFR_IO_ADDR(GPIOR0),2       /* GPIOR0 = 0b111 -> next COMPB is sbi */

    pop  r16
    pop  ZH
    pop  ZL
    out  _SFR_IO_ADDR(SREG),ZL
    pop  ZL
    reti

/* ---- HSync rise (sbi at exact TCNT1=183 / 0xB7; 136-clock HSync pulse!) ---- */
ba5h_compb_sbi:
    push ZL
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)     /* lands in 0xA8..0xAD (0-cycle jitter!) */

    sbrc ZL,2
    rjmp .+8
    sbrc ZL,1
    rjmp .+4
    nop
    rjmp .
    sbrs ZL,0
    rjmp .

    /* Exits jitter absorber at 0xA8+11 = 179 -> +4c pad -> sbi starts at exact TCNT1=183! */
    rjmp .
    rjmp .
    sbi  _SFR_IO_ADDR(SYNC_PORT),SYNC_PIN

    /* Disable OCIE1B until next scanline; r1 is always 0 during HBlank. */
    sts  _SFR_MEM_ADDR(TIMSK1),r1
    cbi  _SFR_IO_ADDR(GPIOR0),2
    cbi  _SFR_IO_ADDR(GPIOR0),1       /* GPIOR0 = 0b001: HSync pulse complete */

    pop  ZL
    reti

/* ---- RAW_72 active-scanline terminator (fires right after x=576 black tile 72) ----
 * Arms COMPB=16 IMMEDIATELY before restoring X/r12:r13 so sei lands at TCNT1 ~ 4! */
ba5h_raw72_line_end:
    pop  r0
    pop  r0
    clr  r1
    out  _SFR_IO_ADDR(DATA_PORT),r1   /* guarantees 0x00 HBlank even if pal[0]!=0 */
    inc  r6
    breq .Lba5h_raw72_last
    sts  _SFR_MEM_ADDR(OCR1BH),r1     /* hi8(BA5H_OCR1B_CBI) == 0 */
    ldi  ZL,lo8(BA5H_OCR1B_CBI)
    sts  _SFR_MEM_ADDR(OCR1BL),ZL
    ldi  ZL,(1<<OCF1B)
    sts  _SFR_MEM_ADDR(TIFR1),ZL
    sbi  _SFR_IO_ADDR(GPIOR0),1
    cbi  _SFR_IO_ADDR(GPIOR0),2
    ldi  ZL,(1<<OCIE1B)
    sts  _SFR_MEM_ADDR(TIMSK1),ZL
    sei
    movw XL,r12
    lds  r12,ba5h_saved_raw_rd
    lds  r13,ba5h_saved_raw_rd+1
    rjmp ba5h_hblank_after_arm
.Lba5h_raw72_last:
    movw XL,r12
    lds  r12,ba5h_saved_raw_rd
    lds  r13,ba5h_saved_raw_rd+1
    rjmp ba5h_end_field

/* =========================================================================
 * Main video mode entry point (called at TCNT1=0x234 of line FIRST_RENDER_LINE-1)
 * ========================================================================= */
sub_video_mode_rle1:
    lds  r26,playback_start
    tst  r26
    breq .Lrle3_blank_near
    cpi  r26,2
    brsh .Lrle3_menu_near

    /* Active BA5H field: decrement 16-bit field countdown */
    lds  r24,rle3_fields_left
    lds  r25,rle3_fields_left+1
    sbiw r24,1
    brcc .Lba5h_have_field
    rjmp rle3_eof_field
.Lrle3_blank_near:
    rjmp rle3_blank_field
.Lrle3_menu_near:
    rjmp rle3_menu_field

.Lba5h_have_field:
    sts  rle3_fields_left,r24
    sts  rle3_fields_left+1,r25
    sts  ba_audio_enabled,r26         /* r26 == 1 */

    /* Clear ba5h_linebuf[0..79] to 0x00 before line 0 */
    ldi  ZL,lo8(ba5h_linebuf)
    ldi  ZH,hi8(ba5h_linebuf)
    clr  r1
    ldi  r16,80
.Lba5h_clr_lb:
    st   Z+,r1
    dec  r16
    brne .Lba5h_clr_lb

    /* Load palette registers r2..r5 + precompute field table strides/bases */
    lds  r2,ba5h_palette+0
    lds  r3,ba5h_palette+1
    lds  r4,ba5h_palette+2
    lds  r5,ba5h_palette+3
    ser  r17                          /* 0xFF SPI dummy + packed solid color 3 */
    ldi  r16,17
    ldi  r18,hi8(pm(ba5h_linebuf_table))
    ldi  r19,16
    ldi  r22,hi8(pm(ba5h_raw_table))
    lds  r24,ba5h_video_bpp
    cpi  r24,2
    brne .Lba5h_mode_1bpp
    ldi  r16,15
    ldi  r18,hi8(pm(ba5h_linebuf_2bpp_table))
    ldi  r19,14
    ldi  r22,hi8(pm(ba5h_raw_2bpp_table))
.Lba5h_mode_1bpp:
    sts  ba5h_lb_stride,r16
    sts  ba5h_lb_tbl_hi,r18
    sts  ba5h_raw_stride,r19
    sts  ba5h_raw_tbl_hi,r22
    ldi  r20,lo8(pm(ba5h_line_end_tile))
    ldi  r21,hi8(pm(ba5h_line_end_tile))

    /* Load persistent FIFO / SD state ONCE for the whole 224-line field */
    lds  r12,rle3_fifo_read_ptr
    lds  r13,rle3_fifo_read_ptr+1
    lds  XL,rle3_fifo_write_ptr
    lds  XH,rle3_fifo_write_ptr+1
    lds  r24,rle3_fifo_count
    lds  r25,rle3_fifo_count+1
    lds  r15,rle3_sd_byte_lo
    lds  r23,rle3_sd_phase

    /* Reset per-field multi-line repeat/solid counters */
    clr  r8                           /* repeat lines remaining */
    clr  r9                           /* solid lines remaining */
    clr  r10                          /* solid shade RGB332 (0x00 or 0xFF) */
    clr  r11                          /* solid packed byte (0x00 or 0xFF) */
    clr  r14                          /* 1 = solid line needs linebuf fill */

    /* Line counter: counts 224 active lines upward (256-224 .. 255 -> 0) */
    ldi  r16,(256-RLE3_LINES)
    mov  r6,r16

    /* Disable OCIE1A while active BA5H field runs */
    sts  _SFR_MEM_ADDR(TIMSK1),r1
    sbi  _SFR_IO_ADDR(GPIOR0),0       /* GPIOR0 = 0b001: BA5H active */

    /* Wait for line FIRST_RENDER_LINE-1 to reach TCNT1 >= 1792 (ZH == 7) */
.Lba5h_wait_wrap:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,7
    brne .Lba5h_wait_wrap
    rjmp ba5h_hblank_entry

/* -------------------------------------------------------------------------
 * Common end-of-active-scanline check (at TCNT1 ~ 1790..1815, I=0, r1=0).
 * ------------------------------------------------------------------------- */
ba5h_after_active_line:
    inc  r6
    brne ba5h_hblank_entry
    rjmp ba5h_end_field

/* -------------------------------------------------------------------------
 * Per-line HBlank entry: arms COMPB for cbi (47) and sbi (183), decodes next
 * scanline into ba5h_linebuf, refills SD, then syncs to exact TCNT1=347 (x=0)!
 * ------------------------------------------------------------------------- */
ba5h_hblank_entry:
    sts  _SFR_MEM_ADDR(OCR1BH),r1     /* hi8(BA5H_OCR1B_CBI) == 0 */
    ldi  ZL,lo8(BA5H_OCR1B_CBI)
    sts  _SFR_MEM_ADDR(OCR1BL),ZL
    ldi  ZL,(1<<OCF1B)
    sts  _SFR_MEM_ADDR(TIFR1),ZL
    sbi  _SFR_IO_ADDR(GPIOR0),1       /* GPIOR0 = 0b011 -> next COMPB is cbi */
    cbi  _SFR_IO_ADDR(GPIOR0),2
    ldi  ZL,(1<<OCIE1B)
    sts  _SFR_MEM_ADDR(TIMSK1),ZL
    sei

ba5h_hblank_after_arm:
    /* Active multi-line REPEAT run? */
    tst  r8
    breq .Lba5h_chk_solid_run
    dec  r8
    sts  ba5h_line_mode,r1            /* mode 0 = linebuf */
    rjmp ba5h_hblank_sd_refill

.Lba5h_chk_solid_run:
    /* Active multi-line SOLID run? */
    tst  r9
    breq .Lba5h_fetch_cmd
    dec  r9
    ldi  r16,1
    sts  ba5h_line_mode,r16           /* mode 1 = solid */
    rjmp ba5h_hblank_sd_refill

.Lba5h_fetch_cmd:
    /* Hard <256-byte FIFO reserve guard */
    tst  r25
    brne .Lba5h_fifo_ok
    rjmp ba5h_line_starved

.Lba5h_fifo_ok:
    /* Swap X (SD write ptr) <-> r12:r13 (FIFO read ptr) for fast X+ decoding */
    movw r18,XL
    movw XL,r12
    movw r12,r18

    BA5H_FIFO_POP_X r18               /* cmd byte */

    /* 0x00..0x3F: REPEAT_LINES (1..64) */
    cpi  r18,0x40
    brsh .Lba5h_not_rep
    mov  r8,r18
    sts  ba5h_line_mode,r1            /* mode 0 = linebuf */
    rjmp ba5h_decode_done_swap

.Lba5h_not_rep:
    /* 0x40..0x5F: SOLID color 0 (1..32); 0x60..0x7F: SOLID color 3 (1..32) */
    cpi  r18,0x80
    brsh .Lba5h_not_solid
    mov  r16,r18
    andi r16,0x1F
    mov  r9,r16                       /* remaining solid lines after this one */
    mov  r10,r2                       /* color 0 = pal[0] (0x00 in 1bpp) */
    clr  r11                          /* packed byte = 0x00 */
    cpi  r18,0x60
    brlo .Lba5h_sol_blk
    mov  r10,r5                       /* color 3 = pal[3] (0xFF in 1bpp) */
    mov  r11,r17                      /* packed byte = 0xFF */
.Lba5h_sol_blk:
    ldi  r16,1
    mov  r14,r16                      /* request linebuf fill during solid active */
    sts  ba5h_line_mode,r16           /* mode 1 = solid */
    rjmp ba5h_decode_done_swap

.Lba5h_not_solid:
    /* 0x80: RAW_72_LINE */
    cpi  r18,0x80
    brne .+2
    rjmp ba5h_decode_raw72

    /* 0x81..0x9F: PATCH_LINE */
    cpi  r18,0xA0
    brlo .Lba5h_patch_line

    /* 0xE8..0xF7: SPARSE_BATCH (N = cmd - 0xE6 = 2..17 disjoint (pos,val) pairs)
     * 0xF8:       FAST_SPAN_COPY (len = 2..24, pos, len raw bytes)
     * 0xF9/0xFA:  SOLID_COLOR1/2_LINES (2bpp: next byte = cnt-1, 0x55/0xAA) */
    cpi  r18,0xE8
    brlo .Lba5h_fast_single
    cpi  r18,0xF8
    brlo .Lba5h_go_spb
    brne .Lba5h_go_sol12
    rjmp ba5h_fast_span_copy
.Lba5h_go_spb:
    rjmp ba5h_sparse_batch
.Lba5h_go_sol12:
    BA5H_FIFO_POP_X r9
    mov  r10,r3
    ldi  r16,0x55
    cpi  r18,0xF9
    breq .Lba5h_sol12_set
    mov  r10,r4
    ldi  r16,0xAA
.Lba5h_sol12_set:
    mov  r11,r16
    ldi  r16,1
    mov  r14,r16
    sts  ba5h_line_mode,r16
    rjmp ba5h_decode_done_swap

.Lba5h_fast_single:
    /* 0xA0..0xE7: FAST_SINGLE_SET (pos = cmd - 0xA0, val = next byte) */
    subi r18,0xA0
    mov  ZL,r18
    ldi  ZH,hi8(ba5h_linebuf)
    BA5H_FIFO_POP_X r19
    st   Z,r19
    sts  ba5h_line_mode,r1
    rjmp ba5h_decode_done_swap

/* ---- 0x81..0x9F: PATCH_LINE (n_ops = cmd - 0x80, 1..31 ops) ---- */
.Lba5h_patch_line:
    subi r18,0x80
    mov  r16,r18                      /* r16 = remaining ops */
    ldi  ZH,hi8(ba5h_linebuf)
.Lba5h_op_loop:
    BA5H_FIFO_LD_X r18                /* op byte (4c) */
    cpi  r18,0x80
    brsh .Lba5h_op_span
    /* SPARSE_SET: pos = op (0..71), val = next byte (18c total!) */
    mov  ZL,r18
    BA5H_FIFO_LD_X r19
    st   Z,r19
    sbiw r24,2
    dec  r16
    brne .Lba5h_op_loop
    sts  ba5h_line_mode,r1
    rjmp ba5h_decode_done_swap

.Lba5h_op_span:
    cpi  r18,0xC0
    brsh .Lba5h_op_fill
    /* SPAN_COPY: len = (op & 0x3F) + 2 (2..24), pos = next byte, then len raw bytes.
     * Unrolled 4-clock/byte ladder with single-split 0x0FFF->0x0800 wrap! */
    andi r18,0x3F
    subi r18,lo8(-2)
    BA5H_FIFO_LD_X YL                 /* pos */
    ldi  YH,hi8(ba5h_linebuf)
    sbiw r24,2
    sub  r24,r18
    sbci r25,0
    cpi  XH,hi8(rle3_fifo + RLE3_FIFO_BYTES - 256)
    breq .Lcpy_chk_wrap
.Lcpy_fast_one:
    mov  r19,r18
    add  r19,r19                      /* 2 * len words */
    ldi  ZL,lo8(pm(.Lcpy_sub_end))
    ldi  ZH,hi8(pm(.Lcpy_sub_end))
    sub  ZL,r19
    sbc  ZH,r1
    icall
    ldi  ZH,hi8(ba5h_linebuf)
    dec  r16
    breq .+2
    rjmp .Lba5h_op_loop
    sts  ba5h_line_mode,r1
    rjmp ba5h_decode_done_swap

.Lcpy_chk_wrap:
    mov  r22,XL
    add  r22,r18
    brcc .Lcpy_fast_one
    sub  r18,r22                      /* k1 = bytes before 0x1000 (>= 1) */
    mov  r19,r18
    add  r19,r19
    ldi  ZL,lo8(pm(.Lcpy_sub_end))
    ldi  ZH,hi8(pm(.Lcpy_sub_end))
    sub  ZL,r19
    sbc  ZH,r1
    icall
    ldi  XH,hi8(rle3_fifo)
    mov  r18,r22                      /* k2 = bytes after 0x0800 (0..23) */
    tst  r18
    brne .Lcpy_fast_one
    ldi  ZH,hi8(ba5h_linebuf)
    dec  r16
    breq .+2
    rjmp .Lba5h_op_loop
    sts  ba5h_line_mode,r1
    rjmp ba5h_decode_done_swap

.Lba5h_op_fill:
    /* SPAN_FILL: len = (op & 0x3F) + 2, pos, val */
    andi r18,0x3F
    subi r18,lo8(-2)
    BA5H_FIFO_LD_X ZL
    BA5H_FIFO_LD_X r19
    sbiw r24,3
.Lba5h_fill_loop:
    st   Z+,r19
    dec  r18
    brne .Lba5h_fill_loop
    dec  r16
    breq .+2
    rjmp .Lba5h_op_loop
    sts  ba5h_line_mode,r1
    rjmp ba5h_decode_done_swap

/* ---- 0xE8..0xF7: SPARSE_BATCH (N = cmd - 0xE6 = 2..17 disjoint (pos,val) pairs) ----
 * Unrolled 6-clock/pair ladder with single-split 0x0FFF->0x0800 wrap handling. */
ba5h_sparse_batch:
    subi r18,0xE6                     /* N = 2..17 */
    mov  r16,r18                      /* r16 = N */
    lsl  r18                          /* r18 = 2*N bytes */
    sub  r24,r18
    sbci r25,0
    ldi  YH,hi8(ba5h_linebuf)
    cpi  XH,hi8(rle3_fifo + RLE3_FIFO_BYTES - 256)
    breq .Lspb_chk_wrap
.Lspb_fast_tail:
    mov  r19,r16
    add  r19,r19
    add  r19,r16                      /* 3 * count words */
    ldi  ZL,lo8(pm(.Lspb_sub_end))
    ldi  ZH,hi8(pm(.Lspb_sub_end))
    sub  ZL,r19
    sbc  ZH,r1
    icall
.Lspb_done:
    sts  ba5h_line_mode,r1
    rjmp ba5h_decode_done_nosd

.Lspb_chk_wrap:
    mov  r22,XL
    add  r22,r18                      /* Carry=1 iff XL + 2*N >= 256 */
    brcc .Lspb_fast_tail
    sub  r18,r22                      /* bytes_before = 2*N - r22 (1..34) */
    lsr  r18                          /* k1 = bytes_before >> 1 (0..17) */
    breq .Lspb_after_k1
    mov  r19,r18
    add  r19,r18
    add  r19,r18                      /* 3 * k1 words */
    ldi  ZL,lo8(pm(.Lspb_sub_end))
    ldi  ZH,hi8(pm(.Lspb_sub_end))
    sub  ZL,r19
    sbc  ZH,r1
    icall
.Lspb_after_k1:
    /* If original XL was odd, X is now 0x0FFF (XL & 1 == 1): straddle 1 pair across wrap.
     * If original XL was even, X is now 0x1000 (XL == 0, XL & 1 == 0): wrap XH -> 0x08. */
    sbrs XL,0
    rjmp .Lspb_even_wrap
    ld   YL,X+                        /* reads 0x0FFF -> X=0x1000 */
    ldi  XH,hi8(rle3_fifo)            /* X=0x0800 */
    ld   r19,X+                       /* reads 0x0800 -> X=0x0801 */
    st   Y,r19
    rjmp .Lspb_do_k2
.Lspb_even_wrap:
    ldi  XH,hi8(rle3_fifo)            /* X=0x0800 */
.Lspb_do_k2:
    lsr  r22                          /* k2 = r22 >> 1 (0..16) */
    breq .Lspb_done
    mov  r16,r22
    rjmp .Lspb_fast_tail

/* ---- 0xF8: FAST_SPAN_COPY (len = 2..24, pos, len raw bytes; 4 clocks/byte!) ---- */
ba5h_fast_span_copy:
    BA5H_FIFO_LD_X r18                /* len (2..24) */
    BA5H_FIFO_LD_X YL                 /* pos */
    ldi  YH,hi8(ba5h_linebuf)
    sbiw r24,2
    sub  r24,r18
    sbci r25,0
    cpi  XH,hi8(rle3_fifo + RLE3_FIFO_BYTES - 256)
    breq .Lfsc_chk_wrap
.Lfsc_fast_one:
    mov  r19,r18
    add  r19,r19                      /* 2 * len words */
    ldi  ZL,lo8(pm(.Lcpy_sub_end))
    ldi  ZH,hi8(pm(.Lcpy_sub_end))
    sub  ZL,r19
    sbc  ZH,r1
    icall
.Lfsc_done:
    sts  ba5h_line_mode,r1
    rjmp ba5h_decode_done_nosd

.Lfsc_chk_wrap:
    mov  r22,XL
    add  r22,r18
    brcc .Lfsc_fast_one
    sub  r18,r22                      /* k1 >= 1 */
    mov  r19,r18
    add  r19,r19
    ldi  ZL,lo8(pm(.Lcpy_sub_end))
    ldi  ZH,hi8(pm(.Lcpy_sub_end))
    sub  ZL,r19
    sbc  ZH,r1
    icall
    ldi  XH,hi8(rle3_fifo)
    mov  r18,r22
    tst  r18
    brne .Lfsc_fast_one
    rjmp .Lfsc_done

/* Unrolled 17-entry sparse-set ladder (51 words = 102 B; 6 clocks/pair!) */
.Lspb_ladder:
    .rept 17
        ld   YL,X+
        ld   r19,X+
        st   Y,r19
    .endr
.Lspb_sub_end:
    ret

/* Unrolled 24-entry copy ladder (48 words = 96 B; 4 clocks/byte!) */
.Lcpy_ladder:
    .rept 24
        ld   r19,X+
        st   Y+,r19
    .endr
.Lcpy_sub_end:
    ret

/* ---- 0x80: RAW_72_LINE (72 active bytes + 1 trailing 0x00 sentinel = 73 bytes) ---- */
ba5h_decode_raw72:
    subi r24,73
    sbci r25,0
    ldi  r16,2
    sts  ba5h_line_mode,r16           /* mode 2 = raw72 */
    movw ZL,XL
    adiw ZL,63
    adiw ZL,10                        /* Z = X + 73 */
    andi ZH,0x07
    ori  ZH,0x08                      /* hardware wrap into 0x0800..0x0FFF */
    sts  ba5h_saved_raw_rd,ZL
    sts  ba5h_saved_raw_rd+1,ZH
    rjmp ba5h_decode_done_swap

/* Fast exit directly to ba5h_wait_x0 for heavy ops (SPARSE_BATCH / FAST_SPAN_COPY)
 * that never qualify for HBlank SD refill (cyc > 40): saves 19 cycles so worst-case
 * 0x0FFF->0x0800 FIFO wrap never overruns TCNT1=312! */
ba5h_decode_done_nosd:
    movw r18,XL
    movw XL,r12
    movw r12,r18
    rjmp ba5h_wait_x0

/* Restore X = SD write ptr, r12:r13 = FIFO read ptr after decoding */
ba5h_decode_done_swap:
    movw r18,XL
    movw XL,r12
    movw r12,r18

/* -------------------------------------------------------------------------
 * Pipelined HBlank SD refill loop:
 *   mode 0/1 (poll=312): launch while TCNT1 < 240 (safe: 240+51 = 291 < 312!)
 *   mode 2   (poll=288): launch while TCNT1 < 220 (safe: 220+51 = 271 < 288!)
 * ------------------------------------------------------------------------- */
ba5h_hblank_sd_refill:
    cpi  r25,RLE3_FIFO_TARGET_HI
    brlo .+2
    rjmp ba5h_wait_x0
    lds  r19,ba5h_line_mode
    ldi  r18,240
    cpi  r19,2
    brne .+2
    ldi  r18,220
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,6
    brsh .Lhb_sd_launch
    tst  ZH
    breq .+2
    rjmp ba5h_wait_x0
    cp   ZL,r18
    brlo .+2
    rjmp ba5h_wait_x0

.Lhb_sd_launch:
    out  _SFR_IO_ADDR(SPDR),r17
    ldi  r16,5
.Lhb_sd_wait0:
    dec  r16
    brne .Lhb_sd_wait0
    nop
    nop

.Lhb_sd_pipe_loop:
    in   r22,_SFR_IO_ADDR(SPSR)
    in   r22,_SFR_IO_ADDR(SPDR)
    cpi  r25,RLE3_FIFO_TARGET_HI
    brsh .Lhb_sd_final
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,6
    brsh .Lhb_sd_cont
    tst  ZH
    brne .Lhb_sd_final
    cp   ZL,r18
    brsh .Lhb_sd_final

.Lhb_sd_cont:
    out  _SFR_IO_ADDR(SPDR),r17
    BA5H_SD_STORE13
    rjmp .Lhb_sd_pipe_loop

.Lhb_sd_final:
    BA5H_SD_STORE13

/* -------------------------------------------------------------------------
 * Mode-aware x=0 synchronization (exact TCNT1=347 across all 3 modes!):
 *   mode 0 (linebuf) / mode 1 (solid): poll at TCNT1=312 (0x38)
 *   mode 2 (raw72):                    poll at TCNT1=288 (0x20)
 * ------------------------------------------------------------------------- */
ba5h_wait_x0:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,1
    brne ba5h_wait_x0
    cli

    lds  r16,ba5h_line_mode
    cpi  r16,2
    breq .Lba5h_wait_raw72

.Lba5h_poll_x0:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    cpi  ZL,0x38
    brlo .Lba5h_poll_x0
    sbrc ZL,2
    rjmp .+8
    sbrc ZL,1
    rjmp .+4
    nop
    rjmp .
    sbrs ZL,0
    rjmp .

    tst  r16                          /* 1c (325) */
    breq ba5h_render_linebuf          /* 2c taken -> 328; 1c nt -> 327 */
    rjmp ba5h_render_solid_line       /* 2c -> 329 */

.Lba5h_wait_raw72:
.Lba5h_poll_raw72:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    cpi  ZL,0x20
    brlo .Lba5h_poll_raw72
    sbrc ZL,2
    rjmp .+8
    sbrc ZL,1
    rjmp .+4
    nop
    rjmp .
    sbrs ZL,0
    rjmp .
    rjmp ba5h_render_raw72_line       /* 2c -> 303 */

/* ---- Mode 0: Render ba5h_linebuf[0..71] via 20-clock code-tile table ----
 * Entered at TCNT1 = 328. Exact 19 clocks setup (1bpp OR 2bpp) -> OUT at EXACT 347! */
ba5h_render_linebuf:
    ldi  YL,lo8(ba5h_linebuf)         /* 1 */
    ldi  YH,hi8(ba5h_linebuf)         /* 1 */
    lds  r22,ba5h_lb_stride           /* 2 (17 for 1bpp, 15 for 2bpp) */
    lds  r7,ba5h_lb_tbl_hi            /* 2 (hi8(pm(linebuf table))) */
    ld   r18,Y+                       /* 2 (byte 0) */
    mul  r18,r22                      /* 2 */
    movw ZL,r0                        /* 1 */
    add  ZH,r7                        /* 1 (Z = tile[byte 0]) */
    ld   r18,Y+                       /* 2 (byte 1) */
    mul  r18,r22                      /* 2 (r1:r0 = byte 1 * stride) */
    ldi  r16,BA5H_ROW_BYTES           /* 1 (72 tiles) */
    ijmp                              /* 2 -> tile 0 OUT starts at EXACT TCNT1=347! */

/* Exit target (r21:r20) reached at EXACT x=576 (TCNT1 = 1787) when r16 hits 0! */
ba5h_line_end_tile:
    out  _SFR_IO_ADDR(DATA_PORT),r2   /* EXACT x=576 (black when pal[0]==0) */
    clr  r1
    out  _SFR_IO_ADDR(DATA_PORT),r1   /* guarantees 0x00 HBlank even if pal[0]!=0 */
    rjmp ba5h_after_active_line

/* ---- Mode 2: Render RAW_72 directly from hardware-wrapped FIFO ----
 * Entered at TCNT1 = 303. Exact 44 clocks setup (1bpp OR 2bpp) -> OUT at EXACT 347! */
ba5h_render_raw72_line:
    rjmp .                            /* 2 clocks pad */
    rjmp .                            /* 2 clocks pad (4 total) */
    movw r18,XL                       /* 1 (swap SD write ptr <-> FIFO read ptr) */
    movw XL,r12                       /* 1 */
    movw r12,r18                      /* 1 */
    ldi  YL,lo8(ba5h_linebuf)         /* 1 */
    ldi  YH,hi8(ba5h_linebuf)         /* 1 */
    lds  r22,ba5h_raw_stride          /* 2 (16 for 1bpp, 14 for 2bpp) */
    lds  r7,ba5h_raw_tbl_hi           /* 2 (hi8(pm(raw table))) */
    ld   r18,X+                       /* 2 (byte 0) */
    andi XH,0x07                      /* 1 (hardware wrap 0x0800..0x0FFF) */
    ori  XH,0x08                      /* 1 */
    st   Y+,r18                       /* 2 (linebuf[0] = byte 0) */
    mul  r18,r22                      /* 2 */
    movw ZL,r0                        /* 1 */
    add  ZH,r7                        /* 1 (Z = rtile[byte 0]) */
    ld   r18,X+                       /* 2 (byte 1) */
    andi XH,0x07                      /* 1 */
    ori  XH,0x08                      /* 1 */
    mul  r18,r22                      /* 2 (r1:r0 = byte 1 * 16; r18 = byte 1!) */
    ldi  r16,hi8(BA5H_OCR1B_RAW_END)  /* 1 */
    sts  _SFR_MEM_ADDR(OCR1BH),r16    /* 2 */
    ldi  r16,lo8(BA5H_OCR1B_RAW_END)  /* 1 */
    sts  _SFR_MEM_ADDR(OCR1BL),r16    /* 2 */
    ldi  r16,(1<<OCF1B)               /* 1 */
    sts  _SFR_MEM_ADDR(TIFR1),r16     /* 2 */
    ldi  r16,(1<<OCIE1B)              /* 1 */
    sts  _SFR_MEM_ADDR(TIMSK1),r16    /* 2 */
    sei                               /* 1 */
    ijmp                              /* 2 -> tile 0 OUT starts at EXACT TCNT1=347! */

/* ---- Mode 1: Solid full-width scanline (holds r10 constant for 1,440 clocks!) ----
 * Entered at TCNT1 = 329. Pad 18 clocks -> out DATA_PORT starts at EXACT TCNT1=347! */
ba5h_render_solid_line:
    .rept 6
        lpm                           /* 18 clocks pad */
    .endr
    out  _SFR_IO_ADDR(DATA_PORT),r10  /* EXACT TCNT1=347! */

    /* Fill ba5h_linebuf[0..71] = r11 on first solid line */
    tst  r14
    breq .Lsol_sd_pump
    clr  r14
    ldi  ZL,lo8(ba5h_linebuf)
    ldi  ZH,hi8(ba5h_linebuf)
    ldi  r16,BA5H_ROW_BYTES
.Lsol_fill_lb:
    st   Z+,r11
    dec  r16
    brne .Lsol_fill_lb

.Lsol_sd_pump:
    cpi  r25,RLE3_FIFO_TARGET_HI
    brlo .+2
    rjmp .Lsol_wait_x576
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,6
    brlo .Lsol_sd_launch
    breq .+2
    rjmp .Lsol_wait_x576
    cpi  ZL,0xA4
    brlo .+2
    rjmp .Lsol_wait_x576

.Lsol_sd_launch:
    out  _SFR_IO_ADDR(SPDR),r17
    ldi  r16,5
.Lsol_sd_w0:
    dec  r16
    brne .Lsol_sd_w0
    nop
    nop

.Lsol_sd_loop:
    in   r22,_SFR_IO_ADDR(SPSR)
    in   r22,_SFR_IO_ADDR(SPDR)
    cpi  r25,RLE3_FIFO_TARGET_HI
    brsh .Lsol_sd_final
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,6
    brlo .Lsol_sd_cont
    brne .Lsol_sd_final
    cpi  ZL,0xA4
    brsh .Lsol_sd_final

.Lsol_sd_cont:
    out  _SFR_IO_ADDR(SPDR),r17
    BA5H_SD_STORE13
    nop
    nop
    rjmp .Lsol_sd_loop

.Lsol_sd_final:
    BA5H_SD_STORE13

.Lsol_wait_x576:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,6
    brne .Lsol_wait_x576
.Lsol_poll_x576:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    cpi  ZL,0xE8
    brlo .Lsol_poll_x576
    sbrc ZL,2
    rjmp .+8
    sbrc ZL,1
    rjmp .+4
    nop
    rjmp .
    sbrs ZL,0
    rjmp .
    lpm
    lpm
    out  _SFR_IO_ADDR(DATA_PORT),r1   /* EXACT x=576 black (r1==0) at TCNT1=1787! */
    rjmp ba5h_after_active_line

/* -------------------------------------------------------------------------
 * Hard <256-byte FIFO starvation handler (maintains exact 1820-clock sync).
 * ------------------------------------------------------------------------- */
ba5h_line_starved:
    ldi  r16,1
    sts  rle3_stream_error,r16
    sts  rle3_stream_idle,r16
    sts  ba_audio_enabled,r1
    sts  playback_start,r1
.Lba5h_starve_wait_sbi:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,1
    brne .Lba5h_starve_wait_sbi
    cli
.Lba5h_starve_wait_wrap:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    cpi  ZH,7
    brne .Lba5h_starve_wait_wrap
    inc  r6
    breq ba5h_end_field
    sts  _SFR_MEM_ADDR(OCR1BH),r1
    ldi  ZL,lo8(BA5H_OCR1B_CBI)
    sts  _SFR_MEM_ADDR(OCR1BL),ZL
    ldi  ZL,(1<<OCF1B)
    sts  _SFR_MEM_ADDR(TIFR1),ZL
    sbi  _SFR_IO_ADDR(GPIOR0),1
    cbi  _SFR_IO_ADDR(GPIOR0),2
    ldi  ZL,(1<<OCIE1B)
    sts  _SFR_MEM_ADDR(TIMSK1),ZL
    sei
    rjmp .Lba5h_starve_wait_sbi

/* -------------------------------------------------------------------------
 * End of active 224-line BA5H field: publish state, wait to final HSync at
 * exact TCNT1=47, restore kernel Timer1 state, set SYNC_FLAG_VSYNC, return.
 * ------------------------------------------------------------------------- */
ba5h_end_field:
    sts  rle3_fifo_read_ptr,r12
    sts  rle3_fifo_read_ptr+1,r13
    sts  rle3_fifo_write_ptr,XL
    sts  rle3_fifo_write_ptr+1,XH
    sts  rle3_fifo_count,r24
    sts  rle3_fifo_count+1,r25
    sts  rle3_sd_byte_lo,r15
    sts  rle3_sd_phase,r23

    out  _SFR_IO_ADDR(GPIOR0),r1
    ldi  ZL,hi8(BA5H_VSYNC_OCR1B)
    sts  _SFR_MEM_ADDR(OCR1BH),ZL
    ldi  ZL,lo8(BA5H_VSYNC_OCR1B)
    sts  _SFR_MEM_ADDR(OCR1BL),ZL

.Lba5h_end_wait_wrap:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    lds  ZH,_SFR_MEM_ADDR(TCNT1H)
    tst  ZH
    brne .Lba5h_end_wait_wrap
.Lba5h_end_poll:
    lds  ZL,_SFR_MEM_ADDR(TCNT1L)
    cpi  ZL,0x18
    brlo .Lba5h_end_poll
    sbrc ZL,2
    rjmp .+8
    sbrc ZL,1
    rjmp .+4
    nop
    rjmp .
    sbrs ZL,0
    rjmp .
    lpm
    lpm
    call hsync_pulse

    ldi  ZL,(1<<OCF1A)|(1<<OCF1B)
    sts  _SFR_MEM_ADDR(TIFR1),ZL
    ldi  ZL,(1<<OCIE1A)
    sts  _SFR_MEM_ADDR(TIMSK1),ZL

    lds  ZL,sync_flags
    ldi  r20,SYNC_FLAG_FIELD
    ori  ZL,SYNC_FLAG_VSYNC
    eor  ZL,r20
    sts  sync_flags,ZL
    ret

/* =========================================================================
 * Pipelined 32-byte burst AVR assembly VBlank / startup raw SD refill:
 *   void ba5h_refill_raw_asm(u16 raw_slots);
 * ========================================================================= */
ba5h_refill_raw_asm:
    push r14
    push r15
    push r16
    push r17
    push r28
    push r29

    in   r18,_SFR_IO_ADDR(SPSR)
    in   r18,_SFR_IO_ADDR(SPDR)

    movw YL,r24
    sbiw YL,0
    brne .+2
    rjmp .Lvb_exit_fast

    lds  XL,rle3_fifo_write_ptr
    lds  XH,rle3_fifo_write_ptr+1
    lds  r24,rle3_fifo_count
    lds  r25,rle3_fifo_count+1
    lds  r15,rle3_sd_byte_lo
    lds  r23,rle3_sd_phase
    lds  r14,playback_start
    ser  r17

.Lvb_outer:
    cpi  r25,RLE3_FIFO_TARGET_HI
    brlo .+2
    rjmp .Lvb_done
    sbiw YL,0
    brne .+2
    rjmp .Lvb_done

    tst  r14
    breq .Lvb_try_burst
    lds  r16,sync_phase
    tst  r16
    breq .Lvb_try_burst
    lds  r16,sync_pulse
    cpi  r16,20
    brlo .Lvb_try_burst
    cpi  r16,(SYNC_HSYNC_PULSES - FIRST_RENDER_LINE + 2)
    brsh .Lvb_try_burst
    rjmp .Lvb_done

.Lvb_try_burst:
    cpi  r25,(RLE3_FIFO_TARGET_HI - 1)
    brlo .Lvb_chk_y32
    brne .Lvb_go_single
    cpi  r24,0xE1
    brsh .Lvb_go_single
.Lvb_chk_y32:
    tst  YH
    brne .Lvb_burst32
    cpi  YL,32
    brsh .Lvb_burst32
.Lvb_go_single:
    rjmp .Lvb_single_start

.Lvb_burst32:
    sbiw YL,32
    ldi  r19,31
    out  _SFR_IO_ADDR(SPDR),r17

.Lvb_b_loop:
    in   r22,_SFR_IO_ADDR(SPSR)
    sbrs r22,SPIF
    rjmp .Lvb_b_loop
    in   r22,_SFR_IO_ADDR(SPDR)
    out  _SFR_IO_ADDR(SPDR),r17
    cpi  r23,2
    brlo .Lvb_b_data
    cpi  r23,4
    breq .Lvb_b_tok
    inc  r23
    rjmp .Lvb_b_next
.Lvb_b_tok:
    cpi  r22,0xfe
    brne .Lvb_b_next
    clr  r23
    clr  r15
    rjmp .Lvb_b_next
.Lvb_b_data:
    st   X+,r22
    adiw r24,1
    andi XH,0x07
    ori  XH,0x08
    inc  r15
    brne .Lvb_b_next
    inc  r23
.Lvb_b_next:
    nop
    dec  r19
    brne .Lvb_b_loop

.Lvb_b_waitlast:
    in   r22,_SFR_IO_ADDR(SPSR)
    sbrs r22,SPIF
    rjmp .Lvb_b_waitlast
    in   r22,_SFR_IO_ADDR(SPDR)
    cpi  r23,2
    brlo .Lvb_bl_data
    cpi  r23,4
    breq .Lvb_bl_tok
    inc  r23
    rjmp .Lvb_outer
.Lvb_bl_tok:
    cpi  r22,0xfe
    brne .Lvb_bl_end
    clr  r23
    clr  r15
.Lvb_bl_end:
    rjmp .Lvb_outer
.Lvb_bl_data:
    st   X+,r22
    adiw r24,1
    andi XH,0x07
    ori  XH,0x08
    inc  r15
    brne .Lvb_bl_end
    inc  r23
    rjmp .Lvb_outer

.Lvb_single_start:
    out  _SFR_IO_ADDR(SPDR),r17
.Lvb_loop:
    in   r22,_SFR_IO_ADDR(SPSR)
    sbrs r22,SPIF
    rjmp .Lvb_loop
    in   r22,_SFR_IO_ADDR(SPDR)

    sbiw YL,1
    breq .Lvb_store_last
    cpi  r25,RLE3_FIFO_TARGET_HI
    brsh .Lvb_store_last
    cpi  r25,(RLE3_FIFO_TARGET_HI - 1)
    brne .Lvb_chk_vsync
    cpi  r24,0xFF
    breq .Lvb_store_last

.Lvb_chk_vsync:
    tst  r14
    breq .Lvb_launch_next
    lds  r16,sync_phase
    tst  r16
    breq .Lvb_launch_next
    lds  r16,sync_pulse
    cpi  r16,20
    brlo .Lvb_launch_next
    cpi  r16,(SYNC_HSYNC_PULSES - FIRST_RENDER_LINE + 2)
    brlo .Lvb_store_last

.Lvb_launch_next:
    out  _SFR_IO_ADDR(SPDR),r17
    cpi  r23,2
    brlo .Lvb_data
    cpi  r23,4
    breq .Lvb_tok
    inc  r23
    rjmp .Lvb_loop
.Lvb_tok:
    cpi  r22,0xfe
    brne .Lvb_loop
    clr  r23
    clr  r15
    rjmp .Lvb_loop
.Lvb_data:
    st   X+,r22
    adiw r24,1
    andi XH,0x07
    ori  XH,0x08
    inc  r15
    brne .Lvb_loop
    inc  r23
    rjmp .Lvb_loop

.Lvb_store_last:
    cpi  r23,2
    brlo .Lvb_data_last
    cpi  r23,4
    breq .Lvb_tok_last
    inc  r23
    rjmp .Lvb_done
.Lvb_tok_last:
    cpi  r22,0xfe
    brne .Lvb_done
    clr  r23
    clr  r15
    rjmp .Lvb_done
.Lvb_data_last:
    st   X+,r22
    adiw r24,1
    andi XH,0x07
    ori  XH,0x08
    inc  r15
    brne .Lvb_done
    inc  r23

.Lvb_done:
    sts  rle3_fifo_write_ptr,XL
    sts  rle3_fifo_write_ptr+1,XH
    sts  rle3_fifo_count,r24
    sts  rle3_fifo_count+1,r25
    sts  rle3_sd_byte_lo,r15
    sts  rle3_sd_phase,r23
.Lvb_exit_fast:
    pop  r29
    pop  r28
    pop  r17
    pop  r16
    pop  r15
    pop  r14
    ret

/* =========================================================================
 * Authentic SNES BRR4 AVR assembly field decoder:
 *   void ba5h_decode_brr4_asm(u8 *dst);  // r25:r24 = dst (262-byte mix_buf bank)
 * Caller guarantees rle3_fifo_count >= 152.
 * Field layout (152 bytes):
 *   - 4 bytes initial filter history: int16_t old1, int16_t old2 (click-free seeks!)
 *   - 16 full 9-byte SNES BRR4 blocks (256 samples)
 *   -  1 short 4-byte SNES BRR4 tail block (6 samples)
 * Bit-for-bit identical to encode_ba5h.c brr_predict() and brr_step()!
 * ========================================================================= */
ba5h_decode_brr4_asm:
    push r2
    push r11
    push r12
    push r13
    push r14
    push r15
    push r16
    push r17
    push r28
    push r29

    clr  r2                           /* r2 = 0 constant (r1 clobbered by mul/muls) */
    movw YL,r24                       /* Y = dst (262 bytes) */
    lds  XL,rle3_fifo_read_ptr
    lds  XH,rle3_fifo_read_ptr+1

    /* Pop 4-byte initial filter history: old1 (r25:r24), old2 (r13:r12) */
    BA5H_FIFO_LD_X r24
    BA5H_FIFO_LD_X r25
    BA5H_FIFO_LD_X r12
    BA5H_FIFO_LD_X r13

    ldi  r17,17                       /* 17 blocks: blocks 17..2 = 8 pairs, block 1 = 3 pairs */
.Lbrr_blk_loop:
    BA5H_FIFO_LD_X r18                /* BRR header byte: (shift<<4) | (filter<<2) */
    mov  r15,r18
    swap r15
    ldi  r19,0x0F
    and  r15,r19                      /* r15 = shift (0..13) */
    mov  r16,r18
    lsr  r16
    lsr  r16
    andi r16,0x03                     /* r16 = filter (0..3) */

    ldi  r18,8
    cpi  r17,1
    brne .+2
    ldi  r18,3                        /* final tail block has 3 nibble-pair bytes = 6 samples */
    mov  r11,r18

.Lbrr_pair_loop:
    BA5H_FIFO_LD_X r14                /* packed byte: high nibble first, then low nibble */

    /* High nibble (sample 2k) */
    mov  r18,r14
    swap r18
    andi r18,0x0F
    rcall .Lbrr_sample

    /* Low nibble (sample 2k+1) */
    mov  r18,r14
    andi r18,0x0F
    rcall .Lbrr_sample

    dec  r11
    brne .Lbrr_pair_loop

    dec  r17
    brne .Lbrr_blk_loop

    /* Publish updated FIFO read ptr and count -= 152 */
    sts  rle3_fifo_read_ptr,XL
    sts  rle3_fifo_read_ptr+1,XH
    lds  r24,rle3_fifo_count
    lds  r25,rle3_fifo_count+1
    subi r24,152
    sbci r25,0
    sts  rle3_fifo_count,r24
    sts  rle3_fifo_count+1,r25

    clr  r1                           /* restore GCC __zero_reg__ */
    pop  r29
    pop  r28
    pop  r17
    pop  r16
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  r11
    pop  r2
    ret

/* Decode 1 SNES BRR4 sample:
 *   In:  r18 = unsigned nibble 0..15, r15 = shift (0..13), r16 = filter (0..3),
 *        r25:r24 = old1, r13:r12 = old2, r2 = 0, Y = dst.
 *   Out: updates old2=old1, old1=s, stores (u8)((s>>8)+128) to *Y++.
 *   Clobbers: r0, r1, r18..r23, ZL, ZH. */
.Lbrr_sample:
    /* Sign-extend 4-bit nibble r18 -> int8 (-8..+7) */
    sbrc r18,3
    ori  r18,0xF0

    /* Sign byte r19 = (r18 < 0) ? 0xFF : 0x00 */
    mov  r19,r2
    sbrc r18,7
    dec  r19

    /* Compute 24-bit signed delta = ((int32)r18) << shift into r22:r21:r20.
     * Fast nibble/byte split leaves at most 3 loop iterations (0..3)! */
    mov  r23,r15
    cpi  r23,8
    brlo .Lbrr_sh_lt8
    subi r23,8
    clr  r20
    cpi  r23,4
    brlo .Lbrr_sh_8_11
    subi r23,4
    mov  r21,r18
    swap r21
    andi r21,0xF0
    mov  r22,r19
    rjmp .Lbrr_sh_chk
.Lbrr_sh_8_11:
    mov  r21,r18
    mov  r22,r19
    rjmp .Lbrr_sh_chk
.Lbrr_sh_lt8:
    cpi  r23,4
    brlo .Lbrr_sh_0_3
    subi r23,4
    mov  r20,r18
    swap r20
    andi r20,0xF0
    mov  r21,r19
    mov  r22,r19
    rjmp .Lbrr_sh_chk
.Lbrr_sh_0_3:
    mov  r20,r18
    mov  r21,r19
    mov  r22,r19
.Lbrr_sh_chk:
    tst  r23
    breq .Lbrr_sh_done
.Lbrr_sh_loop:
    lsl  r20
    rol  r21
    rol  r22
    dec  r23
    brne .Lbrr_sh_loop
.Lbrr_sh_done:

    /* Dispatch filter 0..3 */
    tst  r16
    brne .+2
    rjmp .Lbrr_clamp
    cpi  r16,1
    brne .Lbrr_f23

    /* ---- Filter 1: delta + old1 - (old1 >> 4) ---- */
    mov  r19,r2
    sbrc r25,7
    dec  r19
    add  r20,r24
    adc  r21,r25
    adc  r22,r19

    movw r18,r24                      /* r19:r18 = old1 >> 4 */
    asr  r19
    ror  r18
    asr  r19
    ror  r18
    asr  r19
    ror  r18
    asr  r19
    ror  r18
    mov  r23,r2
    sbrc r19,7
    dec  r23
    sub  r20,r18
    sbc  r21,r19
    sbc  r22,r23
    rjmp .Lbrr_clamp

.Lbrr_f23:
    /* Common for Filter 2 & Filter 3: delta += 2*old1 - old2 */
    movw r18,r24
    mov  r23,r2
    sbrc r19,7
    dec  r23
    lsl  r18
    rol  r19
    rol  r23
    add  r20,r18
    adc  r21,r19
    adc  r22,r23

    mov  r23,r2
    sbrc r13,7
    dec  r23
    sub  r20,r12
    sbc  r21,r13
    sbc  r22,r23

    cpi  r16,2
    brne .Lbrr_f3

    /* ---- Filter 2: += (old2 >> 4) - ((old1 * 3) >> 5) ---- */
    movw r18,r12                      /* r19:r18 = old2 >> 4 */
    asr  r19
    ror  r18
    asr  r19
    ror  r18
    asr  r19
    ror  r18
    asr  r19
    ror  r18
    mov  r23,r2
    sbrc r19,7
    dec  r23
    add  r20,r18
    adc  r21,r19
    adc  r22,r23

    /* r1:r19:r18 = old1 * 3 (exact signed 24-bit), then << 3 -> r1:r19 = (old1*3)>>5 */
    ldi  r23,3
    mul  r24,r23
    movw r18,r0
    muls r25,r23
    add  r19,r0
    adc  r1,r2
    lsl  r18
    rol  r19
    rol  r1
    lsl  r18
    rol  r19
    rol  r1
    lsl  r18
    rol  r19
    rol  r1
    mov  r23,r2
    sbrc r1,7
    dec  r23
    sub  r20,r19
    sbc  r21,r1
    sbc  r22,r23
    rjmp .Lbrr_clamp

.Lbrr_f3:
    /* ---- Filter 3: += ((old2 * 3) >> 4) - ((old1 * 13) >> 6) ---- */
    ldi  r23,3
    mul  r12,r23
    movw r18,r0
    mov  ZL,r13
    muls ZL,r23
    add  r19,r0
    adc  r1,r2
    lsl  r18
    rol  r19
    rol  r1
    lsl  r18
    rol  r19
    rol  r1
    lsl  r18
    rol  r19
    rol  r1
    lsl  r18
    rol  r19
    rol  r1
    mov  r23,r2
    sbrc r1,7
    dec  r23
    add  r20,r19
    adc  r21,r1
    adc  r22,r23

    ldi  r23,13
    mul  r24,r23
    movw r18,r0
    muls r25,r23
    add  r19,r0
    adc  r1,r2
    lsl  r18
    rol  r19
    rol  r1
    lsl  r18
    rol  r19
    rol  r1
    mov  r23,r2
    sbrc r1,7
    dec  r23
    sub  r20,r19
    sbc  r21,r1
    sbc  r22,r23

.Lbrr_clamp:
    /* Saturate 24-bit signed r22:r21:r20 to int16 [-32768..+32767] */
    sbrs r22,7
    rjmp .Lbrr_chk_pos
    cpi  r22,0xFF
    brne .Lbrr_clamp_min
    sbrc r21,7
    rjmp .Lbrr_clamped
.Lbrr_clamp_min:
    clr  r20
    ldi  r21,0x80
    rjmp .Lbrr_clamped
.Lbrr_chk_pos:
    tst  r22
    brne .Lbrr_clamp_max
    sbrs r21,7
    rjmp .Lbrr_clamped
.Lbrr_clamp_max:
    ser  r20
    ldi  r21,0x7F
.Lbrr_clamped:
    movw r12,r24                      /* old2 = old1 */
    movw r24,r20                      /* old1 = s */
    subi r21,0x80                     /* (u8)((s >> 8) + 128) */
    st   Y+,r21                       /* *dst++ */
    ret

/* =========================================================================
 * Menu / Buffering / Blank / EOF renderers (preserved verbatim from Pass 4L!)
 * ========================================================================= */
rle3_end_field:
    call hsync_pulse

    lds  ZL,sync_flags
    ldi  r20,SYNC_FLAG_FIELD
    ori  ZL,SYNC_FLAG_VSYNC
    eor  ZL,r20
    sts  sync_flags,ZL

    ldi  ZL,(1<<OCF1A)
    sts  _SFR_MEM_ADDR(TIFR1),ZL
    ret

rle3_menu_field:
    cpi  r26,3
    breq rle3_buffer_field

    /* .Lrle3_menu_near trampoline costs +2c vs Pass 4L direct brsh; 1 nop (vs 3) preserves exact phase! */
    ldi  ZL,32
rle3_menu_entry_delay:
    lpm
    nop
    dec  ZL
    brne rle3_menu_entry_delay
    nop
    RLE3_FIRST_HSYNC_ALIGN

    ldi  r16,(256-RLE3_LINES)
    mov  r7,r16
    mov  r6,r16
rle3_repeat_menu_line:
    nop
rle3_next_menu_line:
    call hsync_pulse
    nop
    rcall rle3_render_menu_line
    inc  r6
    brne rle3_repeat_menu_line
    rjmp rle3_end_field

rle3_buffer_field:
    /* .Lrle3_menu_near trampoline costs +2c vs Pass 4L direct brsh; 0 nops (vs 2) preserves exact phase! */
    ldi  ZL,32
rle3_buffer_entry_delay:
    lpm
    nop
    dec  ZL
    brne rle3_buffer_entry_delay
    RLE3_FIRST_HSYNC_ALIGN

    ldi  r16,(256-28)
    mov  r7,r16
    mov  r6,r16
rle3_repeat_buffer_line:
    nop
rle3_next_buffer_line:
    call hsync_pulse
    nop
    rcall rle3_render_menu_line
    inc  r6
    brne rle3_repeat_buffer_line
    rjmp rle3_end_field

rle3_blank_field:
    ldi  ZL,32
rle3_blank_entry_delay:
    lpm
    nop
    dec  ZL
    brne rle3_blank_entry_delay
    .rept 4
        nop
    .endr
    rjmp rle3_blank_lines

rle3_eof_field:
    clr  r24
    sts  ba_audio_enabled,r24
    sts  playback_start,r24
    ldi  r24,1
    sts  rle3_stream_idle,r24
    ldi  ZL,30
rle3_eof_entry_delay:
    lpm
    nop
    dec  ZL
    brne rle3_eof_entry_delay
    .rept 4
        nop
    .endr

rle3_blank_lines:
    RLE3_FIRST_HSYNC_ALIGN
    ldi  r16,(256-RLE3_LINES)
    mov  r6,r16
rle3_repeat_blank_line:
    nop
rle3_next_blank_line:
    call hsync_pulse
    nop
    rcall rle3_render_blank_line
    inc  r6
    brne rle3_repeat_blank_line
    rjmp rle3_end_field

/* Exact 1655-clock blank scanline renderer (verbatim from Pass 4L!) */
rle3_render_blank_line:
    ldi  r24,lo8(412)
    ldi  r25,hi8(412)
.Lrle3_blank_loop:
    sbiw r24,1
    brne .Lrle3_blank_loop
    rjmp .
    ret

/* Exact 1655-clock 144x112 1bpp menu renderer (142 setup + 1440 active + 73 tail = 1655).
 * 144 px x 10 clocks/px = 1440 active clocks; 112 rows x 2x vertical scale = 224 field lines.
 * Framebuffer occupies 18 x 112 = 2016 bytes inside rle3_fifo[0..2047] (1:1 square pixels). */
rle3_render_menu_line:
    ldi  XL,lo8(rle3_fifo)
    ldi  XH,hi8(rle3_fifo)
    mov  r24,r6
    sub  r24,r7
    lsr  r24                          /* 2x vertical scale: 0..223 -> 0..111 */
    ldi  r25,18                       /* 18 bytes (144 pixels) per row */
    mul  r24,r25
    add  XL,r0
    adc  XH,r1
    clr  r1
    ld   r18,X+
    lsl  r18
    sbc  r19,r19
    ldi  r20,18                       /* 18 bytes x 80 clocks = 1440 active clocks */

    /* 16 clocks above + 1 + 20*6 + 5 = 142 clocks to x=0 */
    ldi  r21,21
.Lrle3_menu_setup_wait:
    lpm
    dec  r21
    brne .Lrle3_menu_setup_wait

.Lrle3_menu_byte_loop:
    .rept 7
        out  _SFR_IO_ADDR(DATA_PORT),r19
        lsl  r18
        sbc  r19,r19
        lpm
        rjmp .
        rjmp .
    .endr
    out  _SFR_IO_ADDR(DATA_PORT),r19
    ld   r18,X+
    lsl  r18
    sbc  r19,r19
    rjmp .
    dec  r20
    brne .Lrle3_menu_byte_loop
    nop

    out  _SFR_IO_ADDR(DATA_PORT),r1
    .rept 22
        lpm
    .endr
    rjmp .
    ret

/* =========================================================================
 * C-callable mode controls
 * ========================================================================= */
StartPlayback:
    ldi r24,1
    sts playback_start,r24
    sts render_start,r24
    ret

StartMenu:
    clr r24
    sts ba_audio_enabled,r24
    ldi r24,2
    sts playback_start,r24
    ldi r24,1
    sts render_start,r24
    ret

StartBuffering:
    clr r24
    sts ba_audio_enabled,r24
    ldi r24,3
    sts playback_start,r24
    ldi r24,1
    sts render_start,r24
    ret

StopPlayback:
    clr r24
    sts ba_audio_enabled,r24
    sts playback_start,r24
    ret

DisplayLogo:
    ret

VideoModeVsync:
    ret

InitializeVideoMode:
    clr r24
    out _SFR_IO_ADDR(GPIOR0),r24
    ldi r24,hi8(BA5H_VSYNC_OCR1B)
    sts _SFR_MEM_ADDR(OCR1BH),r24
    ldi r24,lo8(BA5H_VSYNC_OCR1B)
    sts _SFR_MEM_ADDR(OCR1BL),r24
    clr r24
    sts ba_audio_enabled,r24
    sts playback_start,r24
    sts rle3_fifo_read_ptr,r24
    sts rle3_fifo_read_ptr+1,r24
    sts rle3_fifo_write_ptr,r24
    sts rle3_fifo_write_ptr+1,r24
    sts rle3_fifo_count,r24
    sts rle3_fifo_count+1,r24
    sts rle3_sd_byte_lo,r24
    sts rle3_sd_phase,r24
    sts rle3_fields_left,r24
    sts rle3_fields_left+1,r24
    sts rle3_stream_idle,r24
    sts rle3_stream_error,r24
    sts ba5h_palette+0,r24
    sts ba5h_palette+1,r24
    sts ba5h_palette+2,r24
    ldi r24,0xFF
    sts ba5h_palette+3,r24
    ldi r24,1
    sts ba5h_video_bpp,r24
    sts render_start,r24
    ret

/* =========================================================================
 * BA5H Flash code-tile tables + adjacent zero-byte solid-span SD handlers!
 * 20 clocks per 8 pixels (2.500 clocks/px, exact 2,3,2,3 alternating cadence).
 * ba5h_solid_sd_00 sits right before ba5h_ltile_00; ba5h_solid_sd_ff sits
 * right after ba5h_ltile_ff (both rjmp targets within < 80 words!).
 * ========================================================================= */
.macro BA5H_SOLID_HANDLER pfx, suffix, byteval, stride
/* Entered at EXACT clk 5 when byte[i] == byteval AND byte[i+1] == byteval.
 * r1:r0 = byteval * stride, Y = &linebuf[i+2], r16 = tiles remaining (incl i). */
\pfx\()_\suffix:
    cpi  r16,4                        /* clk 5 (1) */
    brlo .Lshort_\pfx\()_\suffix      /* clk 6 (2->8; 1->7) */

    ld   r18,Y+                       /* clk 7..8  (2) byte[i+2] */
    ld   r19,Y+                       /* clk 9..10 (2) byte[i+3] */
    cpi  r18,\byteval                 /* clk 11 (1) */
    brne .Lfail2_\pfx\()_\suffix      /* clk 12 (2->14; 1->13) */
    cpi  r19,\byteval                 /* clk 13 (1) */
    brne .Lfail3_\pfx\()_\suffix      /* clk 14 (2->16; 1->15) */

    /* 4+ consecutive identical solid bytes committed (clk 0..79 = 80 clocks!) */
    subi r16,4                        /* clk 15 (1) remaining after i+3 */
    cpi  r25,RLE3_FIFO_TARGET_HI      /* clk 16 (1) */
    brsh .Lfull4_\pfx\()_\suffix      /* clk 17 (2->19; 1->18) */

    /* Launch SD byte 0 at clk 18! Ready at 18+17 = clk 35, read at clk 36! */
    out  _SFR_IO_ADDR(SPDR),r17       /* clk 18 (1) */
    ld   r18,Y+                       /* clk 19..20 (2) byte[i+4] */
    ld   r19,Y                        /* clk 21..22 (2) peek byte[i+5] */
    lpm                               /* clk 23..25 (3) */

    /* Exact 10-clock decision (clk 26..35 -> lands at EXACT clk 36!) */
    cpi  r16,2                        /* clk 26 (1) */
    brlo .Liend1_\pfx\()_\suffix      /* clk 27 (2->29; 1->28) */
    cpi  r18,\byteval                 /* clk 28 (1) */
    brne .Liend2_\pfx\()_\suffix      /* clk 29 (2->31; 1->30) */
    cpi  r19,\byteval                 /* clk 30 (1) */
    brne .Liend3_\pfx\()_\suffix      /* clk 31 (2->33; 1->32) */
    rjmp .                            /* clk 32..33 (2) */
    rjmp .Lsd_loop_\pfx\()_\suffix    /* clk 34..35 (2) -> EXACT clk 36! */
.Liend1_\pfx\()_\suffix:
    lpm                               /* clk 29..31 (3) */
    rjmp .                            /* clk 32..33 (2) */
    rjmp .Lsd_last_\pfx\()_\suffix    /* clk 34..35 (2) -> EXACT clk 36! */
.Liend2_\pfx\()_\suffix:
    lpm                               /* clk 31..33 (3) */
    rjmp .Lsd_last_\pfx\()_\suffix    /* clk 34..35 (2) -> EXACT clk 36! */
.Liend3_\pfx\()_\suffix:
    nop                               /* clk 33 (1) */
    rjmp .Lsd_last_\pfx\()_\suffix    /* clk 34..35 (2) -> EXACT clk 36! */

/* Short exit (r16 = 1..3; entered at EXACT clk 8 -> exits at EXACT clk 20!) */
.Lshort_\pfx\()_\suffix:
    movw ZL,r0                        /* clk 8  (1) */
    add  ZH,r7                        /* clk 9  (1) */
    ld   r18,Y+                       /* clk 10..11 (2) */
    mul  r18,r22                      /* clk 12..13 (2) */
    dec  r16                          /* clk 14 (1) */
    brne .+2                          /* clk 15..16 (2/1) */
    movw ZL,r20                       /*            (0/1) */
    nop                               /* clk 17 (1) */
    ijmp                              /* clk 18..19 (2) -> EXACT clk 20! */

/* Only 2 identical solid bytes (clk 0..39 = 40 clocks; entered at clk 14) */
.Lfail2_\pfx\()_\suffix:
    subi r16,2                        /* clk 14 (1) */
    mul  r18,r22                      /* clk 15..16 (2) */
    movw ZL,r0                        /* clk 17 (1) */
    add  ZH,r7                        /* clk 18 (1) */
    mov  r18,r19                      /* clk 19 (1) */
    mul  r18,r22                      /* clk 20..21 (2) */
    .rept 5
        lpm  r19,Z                    /* clk 22..36 (15; preserves r0!) */
    .endr
    nop                               /* clk 37 (1) */
    ijmp                              /* clk 38..39 (2) -> EXACT clk 40! */

/* Only 3 identical solid bytes (clk 0..59 = 60 clocks; entered at clk 16) */
.Lfail3_\pfx\()_\suffix:
    subi r16,3                        /* clk 16 (1) */
    mul  r19,r22                      /* clk 17..18 (2) */
    movw ZL,r0                        /* clk 19 (1) */
    add  ZH,r7                        /* clk 20 (1) */
    ld   r18,Y+                       /* clk 21..22 (2) */
    mul  r18,r22                      /* clk 23..24 (2) */
    .rept 11
        lpm  r19,Z                    /* clk 25..57 (33; preserves r0!) */
    .endr
    ijmp                              /* clk 58..59 (2) -> EXACT clk 60! */

/* 4 identical solid bytes, FIFO already full (clk 0..79 = 80 clocks; entered at clk 19) */
.Lfull4_\pfx\()_\suffix:
    tst  r16                          /* clk 19 (1) */
    breq .Lfull4_eol_\pfx\()_\suffix  /* clk 20 (2->22; 1->21) */
    ld   r18,Y+                       /* clk 21..22 (2) */
    mul  r18,r22                      /* clk 23..24 (2) */
    movw ZL,r0                        /* clk 25 (1) */
    add  ZH,r7                        /* clk 26 (1) */
    ld   r18,Y+                       /* clk 27..28 (2) */
    mul  r18,r22                      /* clk 29..30 (2) */
    .rept 15
        lpm  r19,Z                    /* clk 31..75 (45; preserves r0!) */
    .endr
    rjmp .                            /* clk 76..77 (2) */
    ijmp                              /* clk 78..79 (2) -> EXACT clk 80! */
.Lfull4_eol_\pfx\()_\suffix:
    movw ZL,r20                       /* clk 22 (1) */
    .rept 18
        lpm  r19,Z                    /* clk 23..76 (54; preserves r0!) */
    .endr
    nop                               /* clk 77 (1) */
    ijmp                              /* clk 78..79 (2) -> EXACT clk 80! */

/* Pipelined 40-clock (+2 solid tiles) loop: entered at EXACT clk 36 + 40*k */
.Lsd_loop_\pfx\()_\suffix:
    in   r22,_SFR_IO_ADDR(SPSR)       /* clk 36 (1) */
    in   r22,_SFR_IO_ADDR(SPDR)       /* clk 37 (1) */
    out  _SFR_IO_ADDR(SPDR),r17       /* clk 38 (1) next byte ready at 55, read at 76! */
    BA5H_SD_STORE13                   /* clk 39..51 (13) */
    inc  YL                           /* clk 52 (1) skip byte[i+5] */
    subi r16,2                        /* clk 53 (1) */
    ld   r18,Y+                       /* clk 54..55 (2) */
    ld   r19,Y                        /* clk 56..57 (2) */
    lpm                               /* clk 58..60 (3) */
    lpm                               /* clk 61..63 (3) */
    rjmp .                            /* clk 64..65 (2) */
    /* Exact 10-clock decision (clk 66..75 -> EXACT clk 76 = 36 + 40!) */
    cpi  r16,2                        /* clk 66 (1) */
    brlo .Llend1_\pfx\()_\suffix      /* clk 67 (2->69; 1->68) */
    cpi  r18,\byteval                 /* clk 68 (1) */
    brne .Llend2_\pfx\()_\suffix      /* clk 69 (2->71; 1->70) */
    cpi  r19,\byteval                 /* clk 70 (1) */
    brne .Llend3_\pfx\()_\suffix      /* clk 71 (2->73; 1->72) */
    rjmp .                            /* clk 72..73 (2) */
    rjmp .Lsd_loop_\pfx\()_\suffix    /* clk 74..75 (2) -> EXACT clk 76! */
.Llend1_\pfx\()_\suffix:
    lpm                               /* clk 69..71 (3) */
    rjmp .                            /* clk 72..73 (2) */
    rjmp .Lsd_last_\pfx\()_\suffix    /* clk 74..75 (2) -> EXACT clk 76! */
.Llend2_\pfx\()_\suffix:
    lpm                               /* clk 71..73 (3) */
    rjmp .Lsd_last_\pfx\()_\suffix    /* clk 74..75 (2) -> EXACT clk 76! */
.Llend3_\pfx\()_\suffix:
    nop                               /* clk 73 (1) */
    rjmp .Lsd_last_\pfx\()_\suffix    /* clk 74..75 (2) -> EXACT clk 76! */

/* Final byte of solid SD run: entered at EXACT clk 36 (+40*k), exits at EXACT clk 80 (+40*k) */
.Lsd_last_\pfx\()_\suffix:
    in   r22,_SFR_IO_ADDR(SPSR)       /* clk 36 (1) */
    in   r22,_SFR_IO_ADDR(SPDR)       /* clk 37 (1) */
    BA5H_SD_STORE13                   /* clk 38..50 (13) */
    ldi  r22,\stride                  /* clk 51 (1) restore linebuf stride */
    tst  r16                          /* clk 52 (1) */
    breq .Llast_eol_\pfx\()_\suffix   /* clk 53 (2->55; 1->54) */
    mul  r18,r22                      /* clk 54..55 (2) */
    movw ZL,r0                        /* clk 56 (1) */
    add  ZH,r7                        /* clk 57 (1) */
    mov  r18,r19                      /* clk 58 (1) */
    mul  r18,r22                      /* clk 59..60 (2) */
    inc  YL                           /* clk 61 (1) */
    .rept 5
        lpm  r19,Z                    /* clk 62..76 (15; preserves r0!) */
    .endr
    nop                               /* clk 77 (1) */
    ijmp                              /* clk 78..79 (2) -> EXACT clk 80! */
.Llast_eol_\pfx\()_\suffix:
    movw ZL,r20                       /* clk 55 (1) */
    .rept 7
        lpm  r19,Z                    /* clk 56..76 (21; preserves r0!) */
    .endr
    nop                               /* clk 77 (1) */
    ijmp                              /* clk 78..79 (2) -> EXACT clk 80! */
.endm

.section .text.ba5h_tables,"ax",@progbits
BA5H_SOLID_HANDLER ba5h_solid_sd, 00, 0x00, 17
#include "videoModeBa5h/ba5h_linebuf_table.inc"
BA5H_SOLID_HANDLER ba5h_solid_sd, ff, 0xFF, 17
#include "videoModeBa5h/ba5h_raw_table.inc"

BA5H_SOLID_HANDLER ba5h_solid2_sd, 00, 0x00, 15
BA5H_SOLID_HANDLER ba5h_solid2_sd, 55, 0x55, 15
#include "videoModeBa5h/ba5h_linebuf_2bpp_table.inc"
BA5H_SOLID_HANDLER ba5h_solid2_sd, aa, 0xAA, 15
BA5H_SOLID_HANDLER ba5h_solid2_sd, ff, 0xFF, 15
#include "videoModeBa5h/ba5h_raw_2bpp_table.inc"
