#ifndef VIDEO_MODE_BA5H_H
#define VIDEO_MODE_BA5H_H
#include <uzebox.h>
extern u8 rle3_fifo[];
extern volatile u16 rle3_fifo_read_ptr;
extern volatile u16 rle3_fifo_write_ptr;
extern volatile u16 rle3_fifo_count;
extern volatile u8 rle3_sd_byte_lo;
extern volatile u8 rle3_sd_phase;
extern volatile u16 rle3_fields_left;
extern volatile u8 rle3_stream_idle;
extern volatile u8 rle3_stream_error;
extern volatile u8 ba5h_video_bpp;
extern u8 ba5h_palette[4];
extern u8 mix_buf[];
extern volatile u16 mix_pos;
extern volatile u16 ba_audio_write_ptr;
extern volatile u8 ba_audio_enabled;

/* Implemented by videoModeBa5hCore.s */
void StartPlayback(void);
void StartMenu(void);
void StartBuffering(void);
void StopPlayback(void);
void ba5h_refill_raw_asm(u16 raw_slots);
void ba5h_decode_brr4_asm(u8 *dst);
#endif
