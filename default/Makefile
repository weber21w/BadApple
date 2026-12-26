PROJECT = UzeBadApple
GAME = BADMEDIA
MCU = atmega644
TARGET = $(GAME).elf
CC = avr-gcc
PYTHON ?= python3
PACKROM ?= ../../../bin/packrom
HOSTCC ?= cc
HOSTCFLAGS ?= -O3 -std=c99 -Wall -Wextra -Wpedantic
HOST_EXEEXT ?=
NATIVE_ENCODER = ../tools/encode_ba5h$(HOST_EXEEXT)
ENCODE = $(PYTHON) ../tools/encode_source_to_ba5h.py --native-encoder $(NATIVE_ENCODER) --audio-peak-normalize

KERNEL_DIR = ../../../kernel
VIDEO_MODE_DIR = ../videoModeBa5h
VIDEO_MODE_PATH = $(abspath $(VIDEO_MODE_DIR))
BADAPPLE_BA4G ?= 1
BADAPPLE_PCM_GAIN ?= 100
BADAPPLE_TRUE_INTERLACE ?= 1
BADAPPLE_FIFO_BYTES ?= 2048
BADAPPLE_FIFO_TARGET_HI ?= 7
BADAPPLE_VBLANK_RAW_SLOTS ?= 2560
BADAPPLE_TRIM_SECONDS ?= 218.5
BADAPPLE_AUDIO_VOLUME ?= 1.0

KERNEL_OPTIONS = -DVIDEO_MODE=0 -DVIDEO_MODE_PATH=$(VIDEO_MODE_PATH) -DINTRO_LOGO=0 -DSOUND_MIXER=MIXER_TYPE_CUSTOM -DNO_CHANNELS=1 -DAUDIO_OUT_HSYNC_CYCLES=135 -DAUDIO_OUT_VSYNC_CYCLES=68 -DBADAPPLE_BA4G=$(BADAPPLE_BA4G) -DBADAPPLE_PCM_GAIN=$(BADAPPLE_PCM_GAIN) -DBADAPPLE_TRUE_INTERLACE=$(BADAPPLE_TRUE_INTERLACE) -DBADAPPLE_FIFO_BYTES=$(BADAPPLE_FIFO_BYTES) -DBADAPPLE_FIFO_TARGET_HI=$(BADAPPLE_FIFO_TARGET_HI) -DBADAPPLE_VBLANK_RAW_SLOTS=$(BADAPPLE_VBLANK_RAW_SLOTS) -DPF_USE_LSEEK=1 -DPF_USE_DIR=1

BUILD_CONFIG = .build-config-badapple
BA5H_TABLES = ../videoModeBa5h/ba5h_linebuf_table.inc ../videoModeBa5h/ba5h_raw_table.inc ../videoModeBa5h/ba5h_linebuf_2bpp_table.inc ../videoModeBa5h/ba5h_raw_2bpp_table.inc
VIDEO_MODE_DEPS = ../videoModeBa5h/videoModeBa5hCore.s ../videoModeBa5h/videoModeBa5h.h ../videoModeBa5h/videoMode.def.h $(BA5H_TABLES)

COMMON = -mmcu=$(MCU)
CFLAGS = $(COMMON) -Wall -Wextra -gdwarf-2 -std=gnu99 -DF_CPU=28636360UL -Os -fsigned-char \
         -ffunction-sections -fdata-sections -fno-toplevel-reorder $(KERNEL_OPTIONS)
ASMFLAGS = $(CFLAGS) -x assembler-with-cpp -Wa,-gdwarf2
LDFLAGS = $(COMMON) -Wl,-Map=$(GAME).map -Wl,-gc-sections \
          -Wl,--section-start=.ba5h_fifo=0x800800 \
          -Wl,--section-start=.ba5h_linebuf=0x801000 \
          -Wl,--defsym=__stack=0x8007ff

INCLUDES = -I"$(KERNEL_DIR)" -I"$(KERNEL_DIR)/petitfatfs" -I".."
DISKIO_STREAM = build/diskio_stream.c

# BA5H 576x448i 1bpp + SNES BRR4 streams live in data/*.BA5 so pre-existing
# BA3K data/*.RLE and BA4G data/*.BA4 caches remain untouched.
BADAPPLE_DATA   = ../data/BADAPPLE.BA5
ENGLISH_DATA    = ../data/BADENG.BA5
BADAPP4C_DATA   = ../data/BADAPP4C.BA5
BADENG4C_DATA   = ../data/BADENG4C.BA5
SANDVICH_DATA   = ../data/BADSAND.BA5
MECHANISMS_DATA = ../data/MECHANIS.BA5
MONARCH_DATA    = ../data/MONARCH.BA5
GALAPAGOS_DATA  = ../data/GALAPAGO.BA5
GHOSTRIDER_DATA = ../data/GHOSTRDR.BA5

BADAPPLE_SOURCE   = ../data/source1.mp4
ENGLISH_SOURCE    = ../data/source2.mp4
SANDVICH_SOURCE   = ../data/source3.mp4
MECHANISMS_SOURCE = $(if $(wildcard ../data/source4.mkv),../data/source4.mkv,../data/mechanisms-of-omniscience.mp4)
MONARCH_SOURCE    = $(if $(wildcard ../data/source5.mkv),../data/source5.mkv,../data/monarch-omega.mp4)
GALAPAGOS_SOURCE  = $(if $(wildcard ../data/galapogos-bw.mp4),../data/galapogos-bw.mp4,$(if $(wildcard ../data/galapogos.mp4),../data/galapogos.mp4,))
GHOSTRIDER_SOURCE = $(if $(wildcard ../data/ghostrider.mp4),../data/ghostrider.mp4,)

# Per-source tuning for maximum 576x448i 1bpp crispness + transport safety at wait=64:
# Bad Apple (JP) & Bad Sandvich (TF2) burn in synced English subtitles at the bottom
# with crisp 26 px bold white text + thick 4 px black outline over the video.
# Mechanisms & Monarch restore the Pass 4L isotropic blur (sigma=6.25 H / 2.5 V at 1440x448)
# and burn in crisp 576-wide 1bpp lyric captions on a solid black bottom band.
BADAPPLE_SUBTITLES   ?= ../data/badapple.srt
SANDVICH_SUBTITLES   ?= ../data/badsand.srt
MECHANISMS_SUBTITLES ?= ../data/mechanisms.srt
MONARCH_SUBTITLES    ?= ../data/monarch.srt
BADAPPLE_ARGS   = --duration $(BADAPPLE_TRIM_SECONDS) --audio-volume $(BADAPPLE_AUDIO_VOLUME) --subtitles "$(BADAPPLE_SUBTITLES)" --subtitle-style outline --subtitle-size 26 --subtitle-stroke 4 --deadband 0 --transport-floor 400 --sd-token-wait 64
ENGLISH_ARGS    = --crop 1440:1080:240:0 --deadband 0 --transport-floor 464 --sd-token-wait 64
BADAPP4C_ARGS   = --bpp 2 --palette 00,52,AD,FF --dither none --duration $(BADAPPLE_TRIM_SECONDS) --audio-volume $(BADAPPLE_AUDIO_VOLUME) --subtitles "$(BADAPPLE_SUBTITLES)" --subtitle-style outline --subtitle-size 26 --subtitle-stroke 4 --deadband 0 --transport-floor 480 --sd-token-wait 64
BADENG4C_ARGS   = --bpp 2 --palette 00,52,AD,FF --dither none --crop 1440:1080:240:0 --deadband 0 --transport-floor 464 --sd-token-wait 64
SANDVICH_ARGS   = --subtitles "$(SANDVICH_SUBTITLES)" --subtitle-style outline --subtitle-size 26 --subtitle-stroke 4 --deadband 0 --transport-floor 400 --sd-token-wait 64
MECHANISMS_ARGS = --prefilter "gblur=sigma=6.25:sigmaV=2.5" --subtitles "$(MECHANISMS_SUBTITLES)" --deadband 8 --sd-token-wait 64
MONARCH_ARGS    = --prefilter "gblur=sigma=6.25:sigmaV=2.5" --subtitles "$(MONARCH_SUBTITLES)" --deadband 8 --sd-token-wait 64
GALAPAGOS_ARGS  = --deadband 8 --sd-token-wait 64
GHOSTRIDER_ARGS = --prefilter "hqdn3d=4:3:6:4.5,eq=contrast=1.25:gamma=1.2" --deadband 8 --sd-token-wait 64

BADAPPLE_AVAILABLE   := $(strip $(wildcard $(BADAPPLE_DATA)) $(wildcard $(BADAPPLE_SOURCE)))
ENGLISH_AVAILABLE    := $(strip $(wildcard $(ENGLISH_DATA)) $(wildcard $(ENGLISH_SOURCE)))
SANDVICH_AVAILABLE   := $(strip $(wildcard $(SANDVICH_DATA)) $(wildcard $(SANDVICH_SOURCE)))
MECHANISMS_AVAILABLE := $(strip $(wildcard $(MECHANISMS_DATA)) $(wildcard $(MECHANISMS_SOURCE)))
MONARCH_AVAILABLE    := $(strip $(wildcard $(MONARCH_DATA)) $(wildcard $(MONARCH_SOURCE)))
GALAPAGOS_AVAILABLE  := $(strip $(wildcard $(GALAPAGOS_DATA)) $(wildcard $(GALAPAGOS_SOURCE)))
GHOSTRIDER_AVAILABLE := $(strip $(wildcard $(GHOSTRIDER_DATA)) $(wildcard $(GHOSTRIDER_SOURCE)))

MEDIA_TARGETS :=
ifneq ($(BADAPPLE_AVAILABLE),)
MEDIA_TARGETS += BADAPPLE.uze
endif
ifneq ($(ENGLISH_AVAILABLE),)
MEDIA_TARGETS += BADENG.uze
endif
ifneq ($(SANDVICH_AVAILABLE),)
MEDIA_TARGETS += BADSAND.uze
endif
ifneq ($(MECHANISMS_AVAILABLE),)
MEDIA_TARGETS += MECHANIS.uze
endif
ifneq ($(MONARCH_AVAILABLE),)
MEDIA_TARGETS += MONARCH.uze
endif
ifneq ($(GALAPAGOS_AVAILABLE),)
MEDIA_TARGETS += GALAPAGO.uze
endif
ifneq ($(GHOSTRIDER_AVAILABLE),)
MEDIA_TARGETS += GHOSTRDR.uze
endif

OBJECTS = uzeboxVideoEngineCore.o uzeboxCore.o uzeboxVideoEngine.o pff.o diskio_stream.o soundMixerBadApplePcm.o UzeBadApple.o

all: $(TARGET) $(GAME).hex $(GAME).eep $(GAME).lss $(MEDIA_TARGETS) size sram-check

native-encoder: $(NATIVE_ENCODER)

$(NATIVE_ENCODER): ../tools/encode_ba5h.c
	$(HOSTCC) $(HOSTCFLAGS) $< -o $@

$(BA5H_TABLES): ../tools/gen_ba5h_tables.py
	$(PYTHON) ../tools/gen_ba5h_tables.py

check-host-tools: $(NATIVE_ENCODER)
	@command -v ffmpeg >/dev/null 2>&1 || { echo "ERROR: ffmpeg is required"; exit 1; }
	@command -v ffprobe >/dev/null 2>&1 || { echo "ERROR: ffprobe is required"; exit 1; }

player: $(TARGET) $(GAME).hex $(GAME).eep $(GAME).lss size sram-check
badapple: BADAPPLE.uze
badapple4c: BADAPP4C.uze
english: BADENG.uze
sandvich: BADSAND.uze
mechanisms: MECHANIS.uze
monarch: MONARCH.uze
galapagos: GALAPAGO.uze
ghostrider: GHOSTRDR.uze
media: $(MEDIA_TARGETS)

streams: $(if $(BADAPPLE_AVAILABLE),$(BADAPPLE_DATA)) \
         $(if $(ENGLISH_AVAILABLE),$(ENGLISH_DATA)) \
         $(if $(SANDVICH_AVAILABLE),$(SANDVICH_DATA)) \
         $(if $(MECHANISMS_AVAILABLE),$(MECHANISMS_DATA)) \
         $(if $(MONARCH_AVAILABLE),$(MONARCH_DATA)) \
         $(if $(GALAPAGOS_AVAILABLE),$(GALAPAGOS_DATA)) \
         $(if $(GHOSTRIDER_AVAILABLE),$(GHOSTRIDER_DATA))

ifneq ($(wildcard $(BADAPPLE_SOURCE)),)
$(BADAPPLE_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(BADAPPLE_SOURCE) $@ $(BADAPPLE_ARGS)
endif
ifneq ($(wildcard $(ENGLISH_SOURCE)),)
$(ENGLISH_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(ENGLISH_SOURCE) $@ $(ENGLISH_ARGS)
endif
ifneq ($(wildcard $(SANDVICH_SOURCE)),)
$(SANDVICH_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(SANDVICH_SOURCE) $@ $(SANDVICH_ARGS)
endif
ifneq ($(wildcard $(MECHANISMS_SOURCE)),)
$(MECHANISMS_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(MECHANISMS_SOURCE) $@ $(MECHANISMS_ARGS)
endif
ifneq ($(wildcard $(MONARCH_SOURCE)),)
$(MONARCH_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(MONARCH_SOURCE) $@ $(MONARCH_ARGS)
endif
ifneq ($(wildcard $(GALAPAGOS_SOURCE)),)
$(GALAPAGOS_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(GALAPAGOS_SOURCE) $@ $(GALAPAGOS_ARGS)
endif
ifneq ($(wildcard $(GHOSTRIDER_SOURCE)),)
$(GHOSTRIDER_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(GHOSTRIDER_SOURCE) $@ $(GHOSTRIDER_ARGS)
endif

ifneq ($(wildcard $(BADAPPLE_SOURCE)),)
$(BADAPP4C_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(BADAPPLE_SOURCE) $@ $(BADAPP4C_ARGS)
endif
ifneq ($(wildcard $(ENGLISH_SOURCE)),)
$(BADENG4C_DATA):
	@$(MAKE) --no-print-directory check-host-tools
	$(ENCODE) $(ENGLISH_SOURCE) $@ $(BADENG4C_ARGS)
endif

reencode-badapple: check-host-tools
	$(ENCODE) $(BADAPPLE_SOURCE) $(BADAPPLE_DATA) $(BADAPPLE_ARGS)
reencode-badapple4c: check-host-tools
	$(ENCODE) $(BADAPPLE_SOURCE) $(BADAPP4C_DATA) $(BADAPP4C_ARGS)
reencode-english: check-host-tools
	$(ENCODE) $(ENGLISH_SOURCE) $(ENGLISH_DATA) $(ENGLISH_ARGS)
reencode-english4c: check-host-tools
	$(ENCODE) $(ENGLISH_SOURCE) $(BADENG4C_DATA) $(BADENG4C_ARGS)
reencode-sandvich: check-host-tools
	$(ENCODE) $(SANDVICH_SOURCE) $(SANDVICH_DATA) $(SANDVICH_ARGS)
reencode-mechanisms: check-host-tools
	$(ENCODE) $(MECHANISMS_SOURCE) $(MECHANISMS_DATA) $(MECHANISMS_ARGS)
reencode-monarch: check-host-tools
	$(ENCODE) $(MONARCH_SOURCE) $(MONARCH_DATA) $(MONARCH_ARGS)
reencode-galapagos: check-host-tools
	$(ENCODE) $(GALAPAGOS_SOURCE) $(GALAPAGOS_DATA) $(GALAPAGOS_ARGS)
reencode-ghostrider: check-host-tools
	$(ENCODE) $(GHOSTRIDER_SOURCE) $(GHOSTRIDER_DATA) $(GHOSTRIDER_ARGS)

.PHONY: FORCE
FORCE:

$(BUILD_CONFIG): FORCE
	@{ \
	  echo 'CC=$(CC)'; \
	  echo 'CFLAGS=$(CFLAGS)'; \
	  echo 'ASMFLAGS=$(ASMFLAGS)'; \
	} > $@.tmp
	@if test -r $@ && cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

$(DISKIO_STREAM): $(KERNEL_DIR)/petitfatfs/diskio.c ../tools/prepare_diskio_stream.py
	@mkdir -p build
	$(PYTHON) ../tools/prepare_diskio_stream.py $< $@

VENDORED_VIDEO_CORE = ../kernelPatch/uzeboxVideoEngineCore.s
uzeboxVideoEngineCore.o: $(VENDORED_VIDEO_CORE) $(VIDEO_MODE_DEPS) $(BUILD_CONFIG) FORCE
	$(CC) $(ASMFLAGS) $(INCLUDES) -c $< -o $@
uzeboxCore.o: $(KERNEL_DIR)/uzeboxCore.c $(BUILD_CONFIG)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@
soundMixerBadApplePcm.o: ../soundMixerBadApplePcm.s $(BUILD_CONFIG)
	$(CC) $(ASMFLAGS) $(INCLUDES) -c $< -o $@
uzeboxVideoEngine.o: $(KERNEL_DIR)/uzeboxVideoEngine.c $(BUILD_CONFIG)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@
pff.o: $(KERNEL_DIR)/petitfatfs/pff.c $(BUILD_CONFIG)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@
diskio_stream.o: $(DISKIO_STREAM) $(BUILD_CONFIG)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@
UzeBadApple.o: ../UzeBadApple.c ../videoModeBa5h/videoModeBa5h.h $(BUILD_CONFIG)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(TARGET): $(OBJECTS)
	$(CC) $(LDFLAGS) $(OBJECTS) -o $@

$(GAME).hex: $(TARGET)
	avr-objcopy -O ihex -R .eeprom $< $@
$(GAME).eep: $(TARGET)
	-avr-objcopy -j .eeprom --set-section-flags=.eeprom="alloc,load" --change-section-lma .eeprom=0 -O ihex $< $@
$(GAME).lss: $(TARGET)
	avr-objdump -h -S $< > $@

build/BADAPPLE_BUNDLE_1BPP.BA5: $(BADAPPLE_DATA) $(ENGLISH_DATA) ../tools/bundle_ba5h.py
	@mkdir -p build
	$(PYTHON) ../tools/bundle_ba5h.py $@ $(BADAPPLE_DATA) $(ENGLISH_DATA)
build/BADAPPLE_BUNDLE_2BPP.BA5: $(BADAPP4C_DATA) $(BADENG4C_DATA) ../tools/bundle_ba5h.py
	@mkdir -p build
	$(PYTHON) ../tools/bundle_ba5h.py $@ $(BADAPP4C_DATA) $(BADENG4C_DATA)

BADAPPLE.uze: $(GAME).hex build/BADAPPLE_BUNDLE_1BPP.BA5 ../gameinfo_badapple.properties
	$(PACKROM) $< $@ ../gameinfo_badapple.properties
BADAPP4C.uze: $(GAME).hex build/BADAPPLE_BUNDLE_2BPP.BA5 ../gameinfo_badapple4c.properties
	$(PACKROM) $< $@ ../gameinfo_badapple4c.properties
BADENG.uze: $(GAME).hex $(ENGLISH_DATA) ../gameinfo_english.properties
	$(PACKROM) $< $@ ../gameinfo_english.properties
BADSAND.uze: $(GAME).hex $(SANDVICH_DATA) ../gameinfo_sandvich.properties
	$(PACKROM) $< $@ ../gameinfo_sandvich.properties
MECHANIS.uze: $(GAME).hex $(MECHANISMS_DATA) ../gameinfo_mechanisms.properties
	$(PACKROM) $< $@ ../gameinfo_mechanisms.properties
MONARCH.uze: $(GAME).hex $(MONARCH_DATA) ../gameinfo_monarch.properties
	$(PACKROM) $< $@ ../gameinfo_monarch.properties
GALAPAGO.uze: $(GAME).hex $(GALAPAGOS_DATA) ../gameinfo_galapagos.properties
	$(PACKROM) $< $@ ../gameinfo_galapagos.properties
GHOSTRDR.uze: $(GAME).hex $(GHOSTRIDER_DATA) ../gameinfo_ghostrider.properties
	$(PACKROM) $< $@ ../gameinfo_ghostrider.properties

size: $(TARGET)
	avr-size -C --mcu=$(MCU) $(TARGET)

sram-check: $(TARGET) ../tools/check_sram_usage.py ../tools/check_ba5h_cycles.py
	$(PYTHON) ../tools/check_sram_usage.py $(TARGET) 93
	$(PYTHON) ../tools/check_ba5h_cycles.py $(TARGET)

clean:
	rm -rf build *.o *.elf *.hex *.eep *.lss *.map *.uze .build-config-*

.PHONY: native-encoder all clean size sram-check check-host-tools player badapple english sandvich mechanisms monarch galapagos ghostrider media streams reencode-badapple reencode-english reencode-sandvich reencode-mechanisms reencode-monarch reencode-galapagos reencode-ghostrider
