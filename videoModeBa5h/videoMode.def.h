#ifndef __VIDEO_MODE_BA5H_DEF_H__
#define __VIDEO_MODE_BA5H_DEF_H__

#define VMODE_ASM_SOURCE   QUOTE(VIDEO_MODE_PATH/videoModeBa5hCore.s)
#define VMODE_C_PROTOTYPES QUOTE(VIDEO_MODE_PATH/videoModeBa5h.h)
#define VMODE_FUNC         sub_video_mode_rle1

#define TILE_HEIGHT 8
#define TILE_WIDTH 8
#define VRAM_TILES_H 0
#define VRAM_TILES_V 0
#define SCREEN_TILES_H 0
#define SCREEN_TILES_V 0
#define VRAM_SIZE 1
#define VRAM_PTR_TYPE char
#define VRAM_ADDR_SIZE 1

#ifndef FIRST_RENDER_LINE
#define FIRST_RENDER_LINE 20
#endif
#ifndef FRAME_LINES
#define FRAME_LINES 224
#endif

#if SOUND_MIXER == MIXER_TYPE_INLINE
#error UzeBadApple BA5H direct-SD timing does not support inline mixer
#endif

#endif
