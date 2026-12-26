/*
 * Bad Apple Pass 3I custom line-rate PCM output.
 *
 * There is no music mixer and no user-time UpdateSound step. The kernel calls
 * update_sound from every normal HSync and from the selected VSYNC half-lines,
 * yielding exactly MIX_BANK_SIZE=262 output samples per field. A 524-byte
 * double ring is filled one field ahead by the video stream decoder.
 *
 * The enabled and disabled common paths are both 59 clocks. Pass 3I optionally
 * attenuates each unsigned PCM byte around midpoint 0x80 before OCR2A; the
 * gain arithmetic replaces equal padding, so video/sync timing is unchanged.
 * The
 * stock sync-edge tail is retained verbatim: 68 clocks on pre/post-EQ and
 * 135 clocks on normal HSync. Therefore the validated video timing sees the
 * same AUDIO_OUT_* cycle costs as the former null mixer.
 */
#include <avr/io.h>
#include <defines.h>

#if AUDIO_OUT_HSYNC_CYCLES != 135
#error Bad Apple PCM mixer requires AUDIO_OUT_HSYNC_CYCLES=135
#endif
#if AUDIO_OUT_VSYNC_CYCLES != 68
#error Bad Apple PCM mixer requires AUDIO_OUT_VSYNC_CYCLES=68
#endif
#if MIX_BUF_SIZE != 524
#error Bad Apple PCM mixer expects the normal 524-byte two-field ring
#endif

#ifndef BADAPPLE_PCM_GAIN
#define BADAPPLE_PCM_GAIN 100
#endif
#if BADAPPLE_PCM_GAIN != 50 && BADAPPLE_PCM_GAIN != 75 && BADAPPLE_PCM_GAIN != 100
#error BADAPPLE_PCM_GAIN must be 50, 75, or 100
#endif

.global update_sound
.global update_sound_buffer
.global update_sound_buffer_2
.global update_sound_buffer_fast
.global process_music
.global sound_enabled
.global mixer
.global mix_buf
.global mix_pos
.global ba_audio_write_ptr
.global ba_audio_enabled

.section .bss
.balign 2
mix_buf:             .space MIX_BUF_SIZE
mix_pos:             .space 2
ba_audio_write_ptr:  .space 2
ba_audio_enabled:    .space 1
sound_enabled:       .space 1
/* Compatibility symbol for kernels that retain an otherwise dead reference. */
mixer:               .space 1

.section .text

process_music:
    ret

update_sound_buffer:
update_sound_buffer_2:
update_sound_buffer_fast:
    ret

/* Fixed no-register delay helpers used only inside the 59-clock common body. */
.macro BA_PAD12
    .rept 6
        rjmp .
    .endr
.endm
.macro BA_PAD15
    .rept 7
        rjmp .
    .endr
    nop
.endm
.macro BA_PAD18
    .rept 9
        rjmp .
    .endr
.endm
.macro BA_PAD33
    .rept 16
        rjmp .
    .endr
    nop
.endm

update_sound:
    /* 8 clocks. */
    push r16
    push r17
    push r18
    push ZL

    /* Gate audio until startup has loaded the first 262-byte field. */
    lds  r18,ba_audio_enabled
    tst  r18
    breq .Lba_silence

    /* Enabled path through the jump to common-pop = 43 clocks after pushes:
     * enable test 4 + ring/output 19 + pad 18 + jump 2. Together with pushes
     * and pops this makes the common body exactly 59 clocks. */
    lds  ZL,mix_pos
    lds  ZH,mix_pos+1
    ld   r16,Z+
#if BADAPPLE_PCM_GAIN == 50
    /* -6.02 dB: 0x80 + ((sample-0x80) >> 1), 3 clocks. */
    subi r16,0x80
    asr  r16
    subi r16,0x80
#elif BADAPPLE_PCM_GAIN == 75
    /* -2.50 dB: 3/4 centered amplitude, 6 clocks. */
    subi r16,0x80
    mov  r17,r16
    asr  r17
    asr  r17
    sub  r16,r17
    subi r16,0x80
#endif
    sts  _SFR_MEM_ADDR(OCR2A),r16

    ldi  r16,hi8(MIX_BUF_SIZE+mix_buf)
    cpi  ZL,lo8(MIX_BUF_SIZE+mix_buf)
    cpc  ZH,r16
    ldi  r16,lo8(mix_buf)
    ldi  r17,hi8(mix_buf)
    brlo .+2
    movw ZL,r16
    sts  mix_pos,ZL
    sts  mix_pos+1,ZH

#if BADAPPLE_PCM_GAIN == 50
    BA_PAD15
#elif BADAPPLE_PCM_GAIN == 75
    BA_PAD12
#else
    BA_PAD18
#endif
    rjmp .Lba_common_pop

.Lba_silence:
    /* Taken gate = 5 clocks after pushes. Fixed midpoint output plus 33+2
     * padding reaches the same common-pop cycle as the enabled path. */
    ldi  r16,0x80
    sts  _SFR_MEM_ADDR(OCR2A),r16
    BA_PAD33
    rjmp .Lba_common_pop

.Lba_common_pop:
    pop  ZL
    pop  r18
    pop  r17
    pop  r16

    /* Stock sync-edge tail. Common body above is exactly 59 clocks. */
    sbrc ZL,0
    sbi  _SFR_IO_ADDR(SYNC_PORT),SYNC_PIN
    sbrs ZL,0
    rjmp .+2
    ret

    ldi  ZH,20
.Lba_hsync_wait:
    dec  ZH
    brne .Lba_hsync_wait
    rjmp .

    sbrc ZL,1
    sbi  _SFR_IO_ADDR(SYNC_PORT),SYNC_PIN
    sbrs ZL,1
    rjmp .
    ret
