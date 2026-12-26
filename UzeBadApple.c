#include <avr/io.h>
#include <avr/pgmspace.h>
#include <string.h>
#include <uzebox.h>
#include <petitfatfs/diskio.h>
#include <petitfatfs/pff.h>
#include "videoModeBa5h/videoModeBa5h.h"

#define UZE_DEPENDENCY_BASE        61952UL
#define STREAM_HEADER_BYTES        1024u
#define STREAM_VERSION             1u
#define STREAM_SEEK_META           0x70u
#define SEEK_STEP_FRAMES           150u   /* ~5 seconds at paired 30-Hz image rate */
#define SEEK_REPEAT_DELAY_FIELDS   18u    /* hold ~0.30 s before auto-repeat */
#define SEEK_REPEAT_PERIOD_FIELDS  6u     /* then another 5-s step every ~0.10 s */
#define MENU_SCRATCH_OFFSET        1024u  /* BUFFERING uses top 252 B; scratch sits at 1024..1535 */
#define STREAM_DATA_OFFSET         (UZE_DEPENDENCY_BASE + STREAM_HEADER_BYTES)
#define STREAM_WIDTH_1BPP          576u
#define STREAM_WIDTH_2BPP          288u
#define STREAM_LINES               224u
#define STREAM_FULL_HEIGHT         448u
#define STREAM_CLK_PER_BYTE        20u    /* 1bpp: 2.5 c/px; 2bpp: 5.0 c/px */
#define STREAM_ROW_BYTES           72u
#define STREAM_AUDIO_SAMPLES       262u
#define STREAM_AUDIO_RATE          15720u
#define STREAM_BRR4_BYTES          152u   /* 4B old1/old2 + 16x9B + 1x4B tail = 262 samples */

#ifndef BADAPPLE_FIFO_BYTES
#define BADAPPLE_FIFO_BYTES 2048
#endif
#ifndef BADAPPLE_FIFO_TARGET_HI
#define BADAPPLE_FIFO_TARGET_HI 7
#endif
#ifndef BADAPPLE_VBLANK_RAW_SLOTS
#define BADAPPLE_VBLANK_RAW_SLOTS 2048
#endif
#define FIFO_BYTES           ((u16)BADAPPLE_FIFO_BYTES)
#define FIFO_TARGET          ((u16)BADAPPLE_FIFO_TARGET_HI << 8)
#define FIFO_VBLANK_RAW_SLOTS ((u16)BADAPPLE_VBLANK_RAW_SLOTS)
#if BADAPPLE_FIFO_BYTES <= (BADAPPLE_FIFO_TARGET_HI * 256)
#error FIFO capacity must exceed the fill target
#endif

#define KNOWN_MEDIA_COUNT    9u
#define MAX_MEDIA            16u
#define MEDIA_BAD_APPLE      0u
#define MEDIA_ENGLISH        1u
#define MEDIA_BAD_APPLE_4C   2u
#define MEDIA_ENGLISH_4C     3u
#define MEDIA_SANDVICH       4u
#define MEDIA_MECHANISMS     5u
#define MEDIA_MONARCH        6u
#define MEDIA_GALAPAGOS      7u
#define MEDIA_GHOSTRIDER     8u

#define MENU_W               144u
#define MENU_H               112u
#define MENU_STRIDE          18u
#define MENU_BYTES           (MENU_STRIDE * MENU_H)
#define MENU_VISIBLE_ROWS    9u
#define BUFFER_RENDER_LINES  28u   /* 14 menu rows at 2x vertical scale (252 B << scratch) */
#define SD_BENCH_BLOCKS      128u  /* 64 KB sequential CMD18 speed check on boot */
#define SD_BENCH_MAX_AVG     64u   /* matches encoder --sd-token-wait 64 budget */
#define SD_BENCH_MAX_PEAK    1024u /* max single-sector stall absorbed by 2 KB FIFO */
#define SD_BENCH_TIMEOUT     4096u /* hard per-sector wait limit (~2.8 ms) */

extern BYTE rcv_spi(void);
extern BYTE uzv_sd_stream_start(DWORD lba);
extern BYTE uzv_sd_stream_stop(void);

#define MEDIA_SRC_NONE             0u
#define MEDIA_SRC_BA5              1u   /* standalone *.BA5 at offset 0 */
#define MEDIA_SRC_UZE              2u   /* standalone *.UZE at offset UZE_DEPENDENCY_BASE */
#define MEDIA_SRC_EMBED_UZE        3u   /* concatenated stream inside BADAPPLE.UZE */

typedef struct {
    char fname[13];
    u32  base;
    u8   kind;
} MediaEntry;

static FATFS fs;
static u8 menu_stream_error;
static u16 stream_total_fields;
static u16 stream_total_frames;
static u32 stream_seek_offset;
static u32 stream_base_offset;
static u8 stream_audio_codec;
static DWORD stream_data_lba0;
static u16 media_contiguous_mask;
static MediaEntry media_list[MAX_MEDIA];
static u8 media_count;
static char last_selected_fname[13];
static u32 last_selected_base;
static u8 audio_write_bank;
static u8 sd_bench_done;

volatile u8 rle3_stream_error;
volatile u8 sd_bench_status;  /* 0=not run, 1=pass, 2=too slow, 3=CMD18 error */
volatile u16 sd_bench_avg;
volatile u16 sd_bench_max;

static const char media_base_badapple[]   PROGMEM = "BADAPPLE";
static const char media_base_english[]    PROGMEM = "BADENG";
static const char media_base_badapple4c[] PROGMEM = "BADAPP4C";
static const char media_base_english4c[]  PROGMEM = "BADENG4C";
static const char media_base_sandvich[]   PROGMEM = "BADSAND";
static const char media_base_mechanisms[] PROGMEM = "MECHANIS";
static const char media_base_monarch[]    PROGMEM = "MONARCH";
static const char media_base_galapagos[]  PROGMEM = "GALAPAGO";
static const char media_base_ghostrider[] PROGMEM = "GHOSTRDR";
static const char ext_uze[]               PROGMEM = ".UZE";

static const char title_badapple[]   PROGMEM = "BAD APPLE";
static const char title_english[]    PROGMEM = "BAD APPLE(ENG)";
static const char title_badapple4c[] PROGMEM = "BAD APPLE 4C";
static const char title_english4c[]  PROGMEM = "BAD APPLE(ENG) 4C";
static const char title_sandvich[]   PROGMEM = "BAD SANDVICH";
static const char title_mechanisms[] PROGMEM = "MECHANISMS";
static const char title_monarch[]    PROGMEM = "MONARCH";
static const char title_galapagos[]  PROGMEM = "GALAPAGOS";
static const char title_ghostrider[] PROGMEM = "GHOSTRIDER";

/* Authentic SNES BRR4 (4-bit with 4 adaptive 2nd-order IIR filters, 152 B/field)
 * is decoded by ba5h_decode_brr4_asm() in videoModeBa5hCore.s. */

static const u8 font5x7[26][5] PROGMEM = {
    {0x7e,0x11,0x11,0x11,0x7e}, /* A */
    {0x7f,0x49,0x49,0x49,0x36}, /* B */
    {0x3e,0x41,0x41,0x41,0x22}, /* C */
    {0x7f,0x41,0x41,0x22,0x1c}, /* D */
    {0x7f,0x49,0x49,0x49,0x41}, /* E */
    {0x7f,0x09,0x09,0x09,0x01}, /* F */
    {0x3e,0x41,0x49,0x49,0x7a}, /* G */
    {0x7f,0x08,0x08,0x08,0x7f}, /* H */
    {0x00,0x41,0x7f,0x41,0x00}, /* I */
    {0x20,0x40,0x41,0x3f,0x01}, /* J */
    {0x7f,0x08,0x14,0x22,0x41}, /* K */
    {0x7f,0x40,0x40,0x40,0x40}, /* L */
    {0x7f,0x02,0x0c,0x02,0x7f}, /* M */
    {0x7f,0x04,0x08,0x10,0x7f}, /* N */
    {0x3e,0x41,0x41,0x41,0x3e}, /* O */
    {0x7f,0x09,0x09,0x09,0x06}, /* P */
    {0x3e,0x41,0x51,0x21,0x5e}, /* Q */
    {0x7f,0x09,0x19,0x29,0x46}, /* R */
    {0x46,0x49,0x49,0x49,0x31}, /* S */
    {0x01,0x01,0x7f,0x01,0x01}, /* T */
    {0x3f,0x40,0x40,0x40,0x3f}, /* U */
    {0x1f,0x20,0x40,0x20,0x1f}, /* V */
    {0x3f,0x40,0x38,0x40,0x3f}, /* W */
    {0x63,0x14,0x08,0x14,0x63}, /* X */
    {0x07,0x08,0x70,0x08,0x07}, /* Y */
    {0x61,0x51,0x49,0x45,0x43}  /* Z */
};
static const u8 font5x7_digits[10][5] PROGMEM = {
    {0x3e,0x51,0x49,0x45,0x3e}, /* 0 */
    {0x00,0x42,0x7f,0x40,0x00}, /* 1 */
    {0x42,0x61,0x51,0x49,0x46}, /* 2 */
    {0x21,0x41,0x45,0x4b,0x31}, /* 3 */
    {0x18,0x14,0x12,0x7f,0x10}, /* 4 */
    {0x27,0x45,0x45,0x45,0x39}, /* 5 */
    {0x3c,0x4a,0x49,0x49,0x30}, /* 6 */
    {0x01,0x71,0x09,0x05,0x03}, /* 7 */
    {0x36,0x49,0x49,0x49,0x36}, /* 8 */
    {0x06,0x49,0x49,0x29,0x1e}  /* 9 */
};
static const u8 glyph_lparen[5] PROGMEM = {0x00,0x1c,0x22,0x41,0x00};
static const u8 glyph_rparen[5] PROGMEM = {0x00,0x41,0x22,0x1c,0x00};
static const u8 glyph_dot[5]    PROGMEM = {0x00,0x00,0x60,0x00,0x00};
static const u8 glyph_colon[5]  PROGMEM = {0x00,0x00,0x36,0x00,0x00};
static const u8 glyph_slash[5]  PROGMEM = {0x20,0x10,0x08,0x04,0x02};
static const u8 glyph_dash[5]   PROGMEM = {0x08,0x08,0x08,0x08,0x08};
static const u8 glyph_under[5]  PROGMEM = {0x40,0x40,0x40,0x40,0x40};

static u16 rd16(const u8 *p){
    return (u16)p[0] | ((u16)p[1] << 8);
}
static u32 rd32(const u8 *p){
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static void sd_release(void){
    while(rcv_spi() != 0xffu){}
    PORTD |= (1u << PD6);
}

static PGM_P known_base_P(u8 id){
    if(id==MEDIA_BAD_APPLE) return media_base_badapple;
    if(id==MEDIA_ENGLISH) return media_base_english;
    if(id==MEDIA_BAD_APPLE_4C) return media_base_badapple4c;
    if(id==MEDIA_ENGLISH_4C) return media_base_english4c;
    if(id==MEDIA_SANDVICH) return media_base_sandvich;
    if(id==MEDIA_MECHANISMS) return media_base_mechanisms;
    if(id==MEDIA_MONARCH) return media_base_monarch;
    if(id==MEDIA_GALAPAGOS) return media_base_galapagos;
    return media_base_ghostrider;
}

static PGM_P known_title_P(u8 id){
    if(id==MEDIA_BAD_APPLE) return title_badapple;
    if(id==MEDIA_ENGLISH) return title_english;
    if(id==MEDIA_BAD_APPLE_4C) return title_badapple4c;
    if(id==MEDIA_ENGLISH_4C) return title_english4c;
    if(id==MEDIA_SANDVICH) return title_sandvich;
    if(id==MEDIA_MECHANISMS) return title_mechanisms;
    if(id==MEDIA_MONARCH) return title_monarch;
    if(id==MEDIA_GALAPAGOS) return title_galapagos;
    return title_ghostrider;
}

static void known_uze_filename(u8 id, char *dst){
    strcpy_P(dst,known_base_P(id));
    strcat_P(dst,ext_uze);
}

static char upper_ch(char c){
    return (c>='a' && c<='z') ? (char)(c-'a'+'A') : c;
}

static u8 stem_matches_P(const char *fname, PGM_P stem_P){
    u8 i=0;
    for(;;){
        char a=upper_ch(fname[i]);
        char b=(char)pgm_read_byte(stem_P+i);
        if(a=='.') a='\0';
        if(a!=b) return 0u;
        if(b=='\0') return 1u;
        i++;
    }
}

static u8 entry_known_rank(const MediaEntry *e){
    u8 id;
    if(e->kind==MEDIA_SRC_EMBED_UZE){
        return stem_matches_P(e->fname,media_base_badapple4c) ? MEDIA_ENGLISH_4C : MEDIA_ENGLISH;
    }
    for(id=0;id<KNOWN_MEDIA_COUNT;id++){
        if(stem_matches_P(e->fname,known_base_P(id))) return id;
    }
    return KNOWN_MEDIA_COUNT;
}

static u8 ends_with_ba5(const char *fn){
    u8 n=(u8)strlen(fn);
    if(n<5u) return 0u;
    return (fn[n-4u]=='.' && upper_ch(fn[n-3u])=='B' &&
            upper_ch(fn[n-2u])=='A' && fn[n-1u]=='5');
}

static u8 same_stem(const char *a, const char *b){
    u8 i=0;
    for(;;){
        char ca=upper_ch(a[i]), cb=upper_ch(b[i]);
        if(ca=='.') ca='\0';
        if(cb=='.') cb='\0';
        if(ca!=cb) return 0u;
        if(ca=='\0') return 1u;
        i++;
    }
}

static u8 stem_is_listed(const char *fn){
    u8 i;
    for(i=0;i<media_count;i++){
        if(media_list[i].kind==MEDIA_SRC_EMBED_UZE){
            PGM_P emb=stem_matches_P(media_list[i].fname,media_base_badapple4c)
                      ? media_base_english4c : media_base_english;
            if(stem_matches_P(fn,emb)) return 1u;
        }else if(same_stem(media_list[i].fname,fn)){
            return 1u;
        }
    }
    return 0u;
}

static u8 fat_cache_sector(u32 sector){
    return disk_readp(&rle3_fifo[MENU_SCRATCH_OFFSET], sector, 0u, 512u) == RES_OK;
}

static u8 verify_contiguous_file(void){
    const u32 cluster_bytes=(u32)fs.csize*512UL;
    const u8 entry_bytes=(fs.fs_type==FS_FAT16) ? 2u : 4u;
    u32 clusters, remain, cl, byte_off, sector=0xffffffffUL;
    u16 in_sector;
    u8 *fat=&rle3_fifo[MENU_SCRATCH_OFFSET];

    if((fs.fs_type!=FS_FAT16 && fs.fs_type!=FS_FAT32) || !cluster_bytes) return 0;
    clusters=(fs.fsize+cluster_bytes-1UL)/cluster_bytes;
    if(!clusters) return 0;
    if(clusters==1UL) return 1;

    cl=(u32)fs.org_clust;
    remain=clusters-1UL;
    while(remain--){
        u32 next;
        byte_off=cl*(u32)entry_bytes;
        if(sector != fs.fatbase+(byte_off>>9)){
            sector=fs.fatbase+(byte_off>>9);
            if(!fat_cache_sector(sector)) return 0;
        }
        in_sector=(u16)(byte_off&511u);
        if(entry_bytes==2u){
            next=(u32)fat[in_sector] | ((u32)fat[in_sector+1u]<<8);
        }else{
            next=(u32)fat[in_sector] | ((u32)fat[in_sector+1u]<<8) |
                 ((u32)fat[in_sector+2u]<<16) | ((u32)fat[in_sector+3u]<<24);
            next &= 0x0fffffffUL;
        }
        if(next!=cl+1UL) return 0;
        cl++;
    }
    return 1;
}

static u8 validate_stream_header(const u8 *p){
    u32 fields,frames,payload,seekoff;
    u16 w;
    u8 bpp,codec;
    if(p[0]!='B'||p[1]!='A'||p[2]!='5'||p[3]!='H') return 0;
    w=rd16(&p[8]);
    bpp=p[13];
    if(!((bpp==1u && w==STREAM_WIDTH_1BPP) || (bpp==2u && w==STREAM_WIDTH_2BPP))) return 0;
    if(rd16(&p[4])!=STREAM_VERSION || rd16(&p[6])!=STREAM_HEADER_BYTES ||
       rd16(&p[10])!=STREAM_LINES ||
       p[12]!=STREAM_CLK_PER_BYTE || p[14]!=STREAM_ROW_BYTES) return 0;
    codec=p[15];
    if(codec!=0u && codec!=2u) return 0;
    if(rd16(&p[0x18])!=STREAM_AUDIO_SAMPLES || rd16(&p[0x1a])!=STREAM_AUDIO_RATE ||
       rd32(&p[0x1c])!=STREAM_HEADER_BYTES ||
       rd16(&p[0x30])!=(codec ? STREAM_BRR4_BYTES : STREAM_AUDIO_SAMPLES) ||
       rd16(&p[0x38])!=STREAM_FULL_HEIGHT || p[0x3a]!=1u || p[0x3b]!=0u) return 0;
    if(p[STREAM_SEEK_META]!='S'||p[STREAM_SEEK_META+1u]!='E'||
       p[STREAM_SEEK_META+2u]!='E'||p[STREAM_SEEK_META+3u]!='K'||
       rd16(&p[0x7c])!=2u || p[0x7e]!=4u || p[0x7f]!=1u) return 0;
    fields=rd32(&p[0x14]);
    frames=rd32(&p[0x78]);
    payload=rd32(&p[0x20]);
    seekoff=rd32(&p[0x74]);
    if(!fields || fields>65535UL || frames!=(fields+1UL)/2UL || frames>32767UL) return 0;
    return seekoff==(u32)STREAM_HEADER_BYTES+payload;
}

static u8 probe_file_stream(const char *fn, u32 base, u32 *next_aligned_off, DWORD *base_lba_out){
    FRESULT fr; UINT br=0; u32 end_off;
    fr=pf_open(fn); sd_release(); if(fr!=FR_OK) return 0;
    if(fs.fsize < base + STREAM_HEADER_BYTES + 1024UL) return 0;
    fr=pf_lseek(base); sd_release();
    if(fr!=FR_OK || fs.fptr!=base) return 0;
    fr=pf_read(rle3_fifo,128u,&br); sd_release();
    if(fr!=FR_OK || br!=128u || !validate_stream_header(rle3_fifo)) return 0;
    end_off=base + rd32(&rle3_fifo[0x74]) + rd32(&rle3_fifo[0x78])*4UL;
    if(fs.fsize < end_off) return 0;
    if(next_aligned_off) *next_aligned_off=(end_off + 511UL) & ~511UL;
    if(base_lba_out) *base_lba_out=fs.dsect;
    return 1;
}

static u8 probe_embedded_stream(DWORD base0_lba, u32 base1){
    DWORD lba1; u32 end_off;
    if(fs.fsize < base1 + STREAM_HEADER_BYTES + 1024UL) return 0;
    lba1=base0_lba + (DWORD)((base1 - UZE_DEPENDENCY_BASE) >> 9);
    if(disk_readp(rle3_fifo,lba1,0u,128u)!=RES_OK){ sd_release(); return 0; }
    sd_release();
    if(!validate_stream_header(rle3_fifo)) return 0;
    end_off=base1 + rd32(&rle3_fifo[0x74]) + rd32(&rle3_fifo[0x78])*4UL;
    return fs.fsize >= end_off;
}

static u8 scan_media(void){
    FRESULT fr; DIR dir; FILINFO fno;
    u8 id,i,j,ba5_start;
    char fn[13]; u32 next_off=0; DWORD base0_lba=0;

    media_count=0u;
    media_contiguous_mask=0u;
    fr=pf_mount(&fs); sd_release();
    if(fr!=FR_OK) return 0u;

    /* 1. Probe BADAPPLE.UZE and BADAPP4C.UZE first so concatenated JP+ENG bundles
     *    expose both titles from a single .UZE file in O(1) sector reads. */
    for(i=0u;i<2u;i++){
        u8 bid=(i==0u) ? MEDIA_BAD_APPLE : MEDIA_BAD_APPLE_4C;
        known_uze_filename(bid,fn);
        if(media_count<MAX_MEDIA && probe_file_stream(fn,UZE_DEPENDENCY_BASE,&next_off,&base0_lba)){
            strcpy(media_list[media_count].fname,fn);
            media_list[media_count].base=UZE_DEPENDENCY_BASE;
            media_list[media_count].kind=MEDIA_SRC_UZE;
            media_count++;
            if(media_count<MAX_MEDIA && probe_embedded_stream(base0_lba,next_off)){
                strcpy(media_list[media_count].fname,fn);
                media_list[media_count].base=next_off;
                media_list[media_count].kind=MEDIA_SRC_EMBED_UZE;
                media_count++;
            }
        }
    }

    /* 2. Auto-discover any *.BA5 file in the SD root directory (known or custom). */
    ba5_start=media_count;
    fr=pf_opendir(&dir,""); sd_release();
    if(fr==FR_OK){
        while(media_count<MAX_MEDIA){
            fr=pf_readdir(&dir,&fno); sd_release();
            if(fr!=FR_OK || !fno.fname[0]) break;
            if(fno.fattrib & (AM_DIR|AM_VOL|AM_HID|AM_SYS)) continue;
            if(!ends_with_ba5(fno.fname)) continue;
            if(stem_is_listed(fno.fname)) continue;
            strcpy(media_list[media_count].fname,fno.fname);
            media_list[media_count].base=0UL;
            media_list[media_count].kind=MEDIA_SRC_BA5;
            media_count++;
        }
    }
    /* Validate each discovered .BA5 header and compact out invalid files. */
    j=ba5_start;
    for(i=ba5_start;i<media_count;i++){
        if(probe_file_stream(media_list[i].fname,0UL,0,0)){
            if(j!=i) media_list[j]=media_list[i];
            j++;
        }
    }
    media_count=j;

    /* 3. Backward-compatible fallback for standalone known *.UZE files. */
    for(id=1u;id<KNOWN_MEDIA_COUNT && media_count<MAX_MEDIA;id++){
        known_uze_filename(id,fn);
        if(stem_is_listed(fn)) continue;
        if(probe_file_stream(fn,UZE_DEPENDENCY_BASE,0,0)){
            strcpy(media_list[media_count].fname,fn);
            media_list[media_count].base=UZE_DEPENDENCY_BASE;
            media_list[media_count].kind=MEDIA_SRC_UZE;
            media_count++;
        }
    }

    /* 4. Sort: known titles first in canonical order, then custom *.BA5 alphabetically. */
    for(i=1u;i<media_count;i++){
        MediaEntry key=media_list[i];
        u8 kr=entry_known_rank(&key);
        j=i;
        while(j>0u){
            u8 pr=entry_known_rank(&media_list[j-1u]);
            if(pr<kr || (pr==kr && strcmp(media_list[j-1u].fname,key.fname)<=0)) break;
            media_list[j]=media_list[j-1u];
            j--;
        }
        media_list[j]=key;
    }
    return media_count;
}

static void menu_pixel(u8 x,u8 y,u8 on){
    u16 off;
    u8 bit;
    if(x>=MENU_W || y>=MENU_H) return;
    off=(u16)y*MENU_STRIDE+(x>>3);
    bit=(u8)(0x80u>>(x&7u));
    if(on) rle3_fifo[off] |= bit;
    else   rle3_fifo[off] &= (u8)~bit;
}

static void menu_char(u8 x,u8 y,char ch){
    u8 col,row,bits;
    PGM_P glyph;
    ch=upper_ch(ch);
    if(ch>='A' && ch<='Z') glyph=(PGM_P)&font5x7[(u8)(ch-'A')][0];
    else if(ch>='0' && ch<='9') glyph=(PGM_P)&font5x7_digits[(u8)(ch-'0')][0];
    else if(ch=='(') glyph=(PGM_P)glyph_lparen;
    else if(ch==')') glyph=(PGM_P)glyph_rparen;
    else if(ch=='.') glyph=(PGM_P)glyph_dot;
    else if(ch==':') glyph=(PGM_P)glyph_colon;
    else if(ch=='/') glyph=(PGM_P)glyph_slash;
    else if(ch=='-') glyph=(PGM_P)glyph_dash;
    else if(ch=='_') glyph=(PGM_P)glyph_under;
    else return;
    for(col=0;col<5u;col++){
        bits=pgm_read_byte(glyph+col);
        for(row=0;row<7u;row++) if(bits&(1u<<row)) menu_pixel((u8)(x+col),(u8)(y+row),1u);
    }
}

static void menu_text_P(u8 x,u8 y,PGM_P s){
    char ch;
    while((ch=(char)pgm_read_byte(s++))!=0){
        if(ch!=' ') menu_char(x,y,ch);
        x=(u8)(x+6u);
    }
}

static void menu_text(u8 x,u8 y,const char *s){
    char ch;
    while((ch=*s++)!=0){
        if(ch!=' ') menu_char(x,y,ch);
        x=(u8)(x+6u);
    }
}

static void menu_hline(u8 x0,u8 x1,u8 y){
    u8 x;
    for(x=x0;x<=x1;x++) menu_pixel(x,y,1u);
}

static void menu_arrow(u8 y){
    menu_pixel(10u,(u8)(y+1u),1u);
    menu_pixel(10u,(u8)(y+2u),1u); menu_pixel(11u,(u8)(y+2u),1u);
    menu_pixel(10u,(u8)(y+3u),1u); menu_pixel(11u,(u8)(y+3u),1u); menu_pixel(12u,(u8)(y+3u),1u);
    menu_pixel(10u,(u8)(y+4u),1u); menu_pixel(11u,(u8)(y+4u),1u);
    menu_pixel(10u,(u8)(y+5u),1u);
}

static void menu_entry_title(u8 idx,u8 y){
    const u8 x=18u;
    const MediaEntry *e=&media_list[idx];
    u8 rank=entry_known_rank(e);
    if(rank<KNOWN_MEDIA_COUNT){
        menu_text_P(x,y,known_title_P(rank));
    }else{
        char stem[9]; u8 i=0;
        while(i<8u && e->fname[i] && e->fname[i]!='.'){
            stem[i]=upper_ch(e->fname[i]);
            i++;
        }
        stem[i]='\0';
        menu_text(x,y,stem);
    }
}

static void build_menu(u8 selected){
    u16 i; u8 idx,y=18u,shown=0u,first;
    first=selected>=MENU_VISIBLE_ROWS ? (u8)(selected-(MENU_VISIBLE_ROWS-1u)) : 0u;
    for(i=0;i<FIFO_BYTES;i++) rle3_fifo[i]=0u;
    menu_text_P(36u,4u,PSTR("SELECT VIDEO"));
    menu_hline(12u,131u,13u);
    for(idx=first;idx<media_count && shown<MENU_VISIBLE_ROWS;idx++){
        if(idx==selected) menu_arrow(y);
        menu_entry_title(idx,y);
        y=(u8)(y+9u);
        shown++;
    }
    if(!media_count) menu_text_P(30u,52u,PSTR("NO VIDEO FOUND"));
    if(menu_stream_error==1u) menu_text_P(36u,101u,PSTR("FIFO STARVED"));
    else if(menu_stream_error) menu_text_P(48u,101u,PSTR("SD ERROR"));
    else if(media_count>MENU_VISIBLE_ROWS) menu_text_P(39u,101u,PSTR("MORE VIDEOS"));
    else if(media_count) menu_text_P(33u,101u,PSTR("START TO PLAY"));
}

static void build_buffering_screen(void){
    u16 i;
    for(i=0;i<MENU_SCRATCH_OFFSET;i++) rle3_fifo[i]=0u;
    menu_text_P(36u,4u,PSTR("BUFFERING..."));
}

extern volatile u8 sync_phase;
static void set_render_lines(u8 lines){
    while(sync_phase!=0u){}
    SetRenderingParameters(FIRST_RENDER_LINE,lines);
}

static void start_full_menu(void){
    set_render_lines(STREAM_LINES);
    StartMenu();
}

static void start_buffering_menu(void){
    SetRenderingParameters(FIRST_RENDER_LINE,BUFFER_RENDER_LINES);
    StartBuffering();
}

#if BADAPPLE_TRUE_INTERLACE
extern volatile u8 sync_ilace_field;
#endif

static void start_full_playback(void){
#if BADAPPLE_TRUE_INTERLACE
    WaitVsync(1);
    WaitVsync(1);
    if(sync_ilace_field==0u) WaitVsync(1);
#endif
    set_render_lines(STREAM_LINES);
    StartPlayback();
}

static void fmt_mmss(u16 sec, char *dst){
    u8 m=(u8)(sec/60u), s=(u8)(sec%60u);
    if(m>99u){ m=99u; s=59u; }
    dst[0]=(char)('0'+(m/10u));
    dst[1]=(char)('0'+(m%10u));
    dst[2]=':';
    dst[3]=(char)('0'+(s/10u));
    dst[4]=(char)('0'+(s%10u));
}

static void build_pause_screen(u16 frame){
    u16 i; char ts[14]; u8 fill,x;
    for(i=0;i<FIFO_BYTES;i++) rle3_fifo[i]=0u;
    menu_text_P(54u,8u,PSTR("PAUSED"));
    menu_hline(24u,119u,18u);

    fmt_mmss((u16)(frame/30u),&ts[0]);
    ts[5]=' '; ts[6]='/'; ts[7]=' ';
    fmt_mmss((u16)(stream_total_frames/30u),&ts[8]);
    ts[13]='\0';
    menu_text(33u,24u,ts);

    /* 96-px progress bar frame (x=24..119, y=35..40) with 92-px inner fill */
    menu_hline(24u,119u,35u);
    menu_hline(24u,119u,40u);
    for(x=36u;x<40u;x++){ menu_pixel(24u,x,1u); menu_pixel(119u,x,1u); }
    fill=stream_total_frames ? (u8)(((u32)frame*92UL)/(u32)stream_total_frames) : 0u;
    if(fill>92u) fill=92u;
    if(fill){
        menu_hline(26u,(u8)(25u+fill),37u);
        menu_hline(26u,(u8)(25u+fill),38u);
    }

    menu_text_P(39u,52u,PSTR("LEFT REWIND"));
    menu_text_P(33u,64u,PSTR("RIGHT FORWARD"));
    menu_text_P(36u,76u,PSTR("START RESUME"));
    menu_text_P(39u,88u,PSTR("SELECT MENU"));
}

static u8 restore_selected(void){
    u8 i;
    if(!last_selected_fname[0]) return 0u;
    for(i=0;i<media_count;i++){
        if(media_list[i].base==last_selected_base &&
           strcmp(media_list[i].fname,last_selected_fname)==0) return i;
    }
    return 0u;
}

static void fmt_u16(u16 v, char *dst){
    char tmp[6];
    u8 n=0u,i;
    if(!v){ dst[0]='0'; dst[1]='\0'; return; }
    while(v){
        tmp[n++]=(char)('0'+(v%10u));
        v/=10u;
    }
    for(i=0u;i<n;i++) dst[i]=tmp[(u8)(n-1u-i)];
    dst[n]='\0';
}

static void bench_drain_514(void){
    u16 rem=513u;
    SPDR=0xffu;
    while(rem--){
        while(!(SPSR&(1u<<SPIF))){}
        (void)SPDR;
        SPDR=0xffu;
    }
    while(!(SPSR&(1u<<SPIF))){}
    (void)SPDR;
}

/* Cold-boot CMD18 inter-sector token-wait benchmark (~60 ms over 128 sectors).
 * Uses pipelined SPI polling (~22 cycles/byte) with render_lines_count == 0
 * (VBlank-equivalent HSync ISR duty) to measure the same steady-state wait
 * budget enforced by --sd-token-wait 64. Returns: 1=pass, 2=slow, 3=read err. */
static u8 benchmark_sd_card(void){
    const MediaEntry *e=&media_list[0];
    u32 seek_pos=(e->kind==MEDIA_SRC_BA5) ? 0UL : UZE_DEPENDENCY_BASE;
    UINT br=0u;
    DWORD start_lba;
    u32 file_sectors,total_wait=0UL;
    u16 blocks,b,max_wait=0u;
    u8 ok=1u;

    sd_bench_avg=0u;
    sd_bench_max=0u;
    if(pf_open(e->fname)!=FR_OK){ sd_release(); return 3u; }
    sd_release();
    if(fs.fsize<=seek_pos+1024UL) return 3u;
    if(pf_lseek(seek_pos)!=FR_OK || fs.fptr!=seek_pos){ sd_release(); return 3u; }
    sd_release();
    if(pf_read(rle3_fifo,128u,&br)!=FR_OK || br!=128u){ sd_release(); return 3u; }
    sd_release();

    start_lba=fs.dsect;
    file_sectors=(fs.fsize-seek_pos)>>9;
    if(file_sectors<2UL) return 3u;
    blocks=(file_sectors>=(u32)(SD_BENCH_BLOCKS+1u)) ? SD_BENCH_BLOCKS : (u16)(file_sectors-1u);

    if(uzv_sd_stream_start(start_lba)!=0u){
        (void)uzv_sd_stream_stop();
        return 3u;
    }
    for(b=0u;b<blocks;b++){
        u16 wait=0u;
        u8 rc;
        bench_drain_514();
        SPDR=0xffu;
        for(;;){
            while(!(SPSR&(1u<<SPIF))){}
            rc=SPDR;
            if(rc==0xfeu) break;
            if(rc!=0xffu){ ok=0u; break; }
            SPDR=0xffu;
            wait++;
            if(wait>=SD_BENCH_TIMEOUT){
                while(!(SPSR&(1u<<SPIF))){}
                (void)SPDR;
                ok=0u;
                break;
            }
        }
        if(!ok) break;
        total_wait+=(u32)wait;
        if(wait>max_wait) max_wait=wait;
    }
    if(ok) bench_drain_514();
    if(uzv_sd_stream_stop()!=0u) ok=0u;

    sd_bench_avg=(u16)((total_wait+(u32)(blocks>>1))/(u32)blocks);
    sd_bench_max=max_wait;
    if(!ok) return 3u;
    if(sd_bench_avg>SD_BENCH_MAX_AVG || sd_bench_max>SD_BENCH_MAX_PEAK) return 2u;
    return 1u;
}

static void build_sd_warning_screen(u8 status){
    u16 i;
    char num[6];
    for(i=0;i<FIFO_BYTES;i++) rle3_fifo[i]=0u;
    if(status==2u){
        menu_text_P(36u,8u,PSTR("SLOW SD CARD"));
        menu_hline(18u,125u,18u);
        menu_text_P(24u,26u,PSTR("AVG WAIT:"));
        fmt_u16(sd_bench_avg,num);
        menu_text(84u,26u,num);
        menu_text_P(24u,36u,PSTR("MAX WAIT:"));
        fmt_u16(sd_bench_max,num);
        menu_text(84u,36u,num);
        menu_text_P(24u,46u,PSTR("LIMIT: 64 / 1024"));
        menu_text_P(18u,62u,PSTR("PLAYBACK MAY STALL"));
        menu_text_P(27u,72u,PSTR("ON DENSE SCENES"));
        menu_text_P(21u,82u,PSTR("TRY A FASTER CARD"));
    }else{
        menu_text_P(33u,8u,PSTR("SD SPEED TEST"));
        menu_hline(18u,125u,18u);
        menu_text_P(21u,34u,PSTR("CMD18 READ FAILED"));
        menu_text_P(24u,48u,PSTR("CHECK OR REPLACE"));
        menu_text_P(39u,58u,PSTR("THE SD CARD"));
    }
    menu_text_P(21u,98u,PSTR("START TO CONTINUE"));
}

static void show_sd_warning(u8 status){
    u16 last,joy,pressed;
    build_sd_warning_screen(status);
    start_full_menu();
    last=ReadJoypad(0);
    for(;;){
        WaitVsync(1);
        joy=ReadJoypad(0);
        pressed=(u16)(joy&(u16)~last);
        last=joy;
        if(pressed&(BTN_START|BTN_A)) return;
    }
}

static void run_boot_sd_check(void){
    if(sd_bench_done || !media_count) return;
    sd_bench_done=1u;
    sd_bench_status=benchmark_sd_card();
    if(sd_bench_status!=1u){
        show_sd_warning(sd_bench_status);
    }
}

static u8 choose_media(void){
    u8 selected;
    u16 last,joy,pressed;

    set_render_lines(0u);
    (void)scan_media();
    run_boot_sd_check();
    selected=restore_selected();
    build_menu(selected);
    start_full_menu();
    last=ReadJoypad(0);

    for(;;){
        WaitVsync(1);
        joy=ReadJoypad(0);
        pressed=(u16)(joy & (u16)~last);
        last=joy;
        if((pressed&BTN_UP) && media_count){
            selected=(selected==0u) ? (u8)(media_count-1u) : (u8)(selected-1u);
            build_menu(selected);
        }else if((pressed&BTN_DOWN) && media_count){
            selected=(u8)(selected+1u);
            if(selected>=media_count) selected=0u;
            build_menu(selected);
        }else if(pressed&(BTN_A|BTN_START)){
            if(selected<media_count){
                strcpy(last_selected_fname,media_list[selected].fname);
                last_selected_base=media_list[selected].base;
                StopPlayback();
                WaitVsync(1);
                return selected;
            }
            set_render_lines(0u);
            (void)scan_media();
            run_boot_sd_check();
            selected=restore_selected();
            build_menu(selected);
            start_full_menu();
            last=ReadJoypad(0);
        }
    }
}

/* Consume 1 byte from the ring buffer during foreground/VBlank. */
static inline u8 fifo_pop_byte(u16 *rp, u16 base, u16 end){
    u8 v = *((const u8*)(*rp));
    (*rp)++;
    if(*rp == end) *rp = base;
    return v;
}

/* Decode one field's audio block (either 152-byte SNES BRR4 or 262-byte raw
 * 8-bit PCM) directly from rle3_fifo into the inactive 262-byte bank of mix_buf. */
static u8 decode_field_audio_from_fifo(void){
    const u16 need = stream_audio_codec ? STREAM_BRR4_BYTES : STREAM_AUDIO_SAMPLES;
    const u16 base = (u16)rle3_fifo;
    const u16 end  = (u16)(base + FIFO_BYTES);
    u8 *dst = audio_write_bank ? (mix_buf + STREAM_AUDIO_SAMPLES) : mix_buf;
    u16 rp, cnt;

    if(rle3_fifo_count < need){
        ba5h_refill_raw_asm(320u);
        if(rle3_fifo_count < need) return 0u;
    }

    if(!stream_audio_codec){
        u16 i = STREAM_AUDIO_SAMPLES;
        rp  = rle3_fifo_read_ptr;
        cnt = (u16)(rle3_fifo_count - need);
        while(i--) *dst++ = fifo_pop_byte(&rp, base, end);
        rle3_fifo_read_ptr = rp;
        rle3_fifo_count = cnt;
    }else{
        ba5h_decode_brr4_asm(dst);
    }

    audio_write_bank ^= 1u;
    return 1u;
}

static void drain_raw_block_to_command_boundary(void){
    (void)SPSR;
    (void)SPDR;
    u8 phase=rle3_sd_phase;
    u8 low=rle3_sd_byte_lo;
    u16 n=0;
    if(phase<2u){
        n=(phase==0u) ? (u16)(512u-(u16)low) : (u16)(256u-(u16)low);
        while(n--) (void)rcv_spi();
        phase=2u;
    }
    if(phase==2u){ (void)rcv_spi(); phase=3u; }
    if(phase==3u){ (void)rcv_spi(); }
}

static u8 open_stream_file(u8 media_id){
    FRESULT fr; UINT br=0; u32 fields,frames,base,data_off,seek_pos; DWORD base_lba;
    u8 kind,i;
    const MediaEntry *e;
    u8 *hdr=&rle3_fifo[MENU_SCRATCH_OFFSET];

    ba_audio_enabled=0u;
    if(media_id>=media_count) return 0;
    e=&media_list[media_id];
    kind=e->kind;
    base=e->base;
    if(kind==MEDIA_SRC_NONE) return 0;

    data_off=base + STREAM_HEADER_BYTES;
    fr=pf_mount(&fs); sd_release(); if(fr!=FR_OK) return 0;
    fr=pf_open(e->fname); sd_release(); if(fr!=FR_OK) return 0;
    if(fs.fsize < data_off + 1024UL) return 0;

    if(!(media_contiguous_mask&(u16)(1u<<media_id))){
        if(!verify_contiguous_file()) return 0;
        media_contiguous_mask |= (u16)(1u<<media_id);
        for(i=0;i<media_count;i++){
            if(strcmp(media_list[i].fname,e->fname)==0)
                media_contiguous_mask |= (u16)(1u<<i);
        }
    }

    /* Seek to stream 0 (0 for .BA5, 61952 for .UZE) to get exact base0 LBA in O(1),
     * then jump directly by sector offset for embedded stream 1 (avoids slow uncached pf_lseek!). */
    seek_pos=(kind==MEDIA_SRC_BA5) ? 0UL : UZE_DEPENDENCY_BASE;
    fr=pf_lseek(seek_pos); sd_release();
    if(fr!=FR_OK || fs.fptr!=seek_pos) return 0;
    fr=pf_read(hdr,128u,&br); sd_release();
    if(fr!=FR_OK || br!=128u) return 0;
    base_lba=fs.dsect;
    if(kind==MEDIA_SRC_EMBED_UZE){
        base_lba += (DWORD)((base - UZE_DEPENDENCY_BASE) >> 9);
        if(disk_readp(hdr,base_lba,0u,128u)!=RES_OK){ sd_release(); return 0; }
        sd_release();
    }
    if(!validate_stream_header(hdr)) return 0;

    stream_data_lba0=base_lba + (DWORD)(STREAM_HEADER_BYTES>>9);
    fields=rd32(&hdr[0x14]);
    frames=rd32(&hdr[0x78]);
    stream_seek_offset=rd32(&hdr[0x74]);
    stream_base_offset=base;
    stream_audio_codec=hdr[15];
    stream_total_fields=(u16)fields;
    stream_total_frames=(u16)frames;
    ba5h_video_bpp=hdr[13];
    if(ba5h_video_bpp==2u){
        ba5h_palette[0]=hdr[0x3c];
        ba5h_palette[1]=hdr[0x3d];
        ba5h_palette[2]=hdr[0x3e];
        ba5h_palette[3]=hdr[0x3f];
    }else{
        ba5h_palette[0]=0x00u;
        ba5h_palette[1]=0x00u;
        ba5h_palette[2]=0x00u;
        ba5h_palette[3]=0xffu;
    }
    if(fs.fsize < base + stream_seek_offset + (u32)stream_total_frames*4UL) return 0;
    return 1;
}

static u8 direct_file_read(u32 pos,u8 *dst,u16 n){
    while(n){
        DWORD lba=stream_data_lba0+(DWORD)(pos>>9)-(DWORD)((stream_base_offset+STREAM_HEADER_BYTES)>>9);
        u16 ofs=(u16)(pos&511UL), cnt=(u16)(512u-ofs);
        DRESULT r;
        if(cnt>n) cnt=n;
        r=disk_readp(dst,lba,ofs,cnt); sd_release();
        if(r!=RES_OK) return 0;
        dst+=cnt; pos+=cnt; n=(u16)(n-cnt);
    }
    return 1;
}

static u8 read_seek_offset(u16 frame,u32 *off){
    u32 pos;
    if(frame>=stream_total_frames) return 0;
    pos=stream_base_offset+stream_seek_offset+(u32)frame*4UL;
    if(!direct_file_read(pos,&rle3_fifo[MENU_SCRATCH_OFFSET],4u)) return 0;
    *off=rd32(&rle3_fifo[MENU_SCRATCH_OFFSET]);
    return 1;
}

static u8 start_stream_at_frame(u16 frame){
    u32 rel; DWORD lba; u16 skip,base=(u16)rle3_fifo;
    if(frame>=stream_total_frames || !read_seek_offset(frame,&rel)) return 0;

    lba=stream_data_lba0+(rel>>9);
    skip=(u16)(rel&511UL);
    if(uzv_sd_stream_start(lba)!=0u) return 0;
    while(skip){ (void)rcv_spi(); skip--; }
    skip=(u16)(rel&511UL);

    rle3_fifo_read_ptr=base;
    rle3_fifo_write_ptr=base;
    rle3_fifo_count=0u;
    rle3_sd_byte_lo=(u8)skip;
    rle3_sd_phase=(u8)(skip>>8);
    rle3_fields_left=(u16)(stream_total_fields-(u16)(frame*2u));
    rle3_stream_idle=0u;
    rle3_stream_error=0u;

    /* Prime FIFO, decode this even field's own leading audio block into bank 0
     * (giving exact audio with zero silent preroll on every start and seek!),
     * then top the FIFO back up to FIFO_TARGET before enabling video. */
    ba5h_refill_raw_asm(0xffffu);
    if(rle3_fifo_count<FIFO_TARGET){
        drain_raw_block_to_command_boundary();
        (void)uzv_sd_stream_stop();
        return 0;
    }

    audio_write_bank=0u;
    if(!decode_field_audio_from_fifo()){
        drain_raw_block_to_command_boundary();
        (void)uzv_sd_stream_stop();
        return 0;
    }
    ba5h_refill_raw_asm(0xffffu);

    mix_pos=(u16)mix_buf;
    ba_audio_write_ptr=(u16)(mix_buf+STREAM_AUDIO_SAMPLES);
    return 1;
}

static void stop_raw_stream(void){
    StopPlayback();
    ba_audio_enabled=0u;
    drain_raw_block_to_command_boundary();
    (void)uzv_sd_stream_stop();
}

static u16 current_paired_frame(void){
    u16 next_field=(u16)(stream_total_fields-rle3_fields_left);
    u16 frame=(u16)(next_field>>1);
    if(frame>=stream_total_frames) frame=(u16)(stream_total_frames-1u);
    return frame;
}

static u16 seek_step(u16 frame,u8 forward){
    if(forward){
        u16 last=(u16)(stream_total_frames-1u);
        if(last<SEEK_STEP_FRAMES || frame>=(u16)(last-SEEK_STEP_FRAMES)) return last;
        return (u16)(frame+SEEK_STEP_FRAMES);
    }
    return frame>SEEK_STEP_FRAMES ? (u16)(frame-SEEK_STEP_FRAMES) : 0u;
}

static u8 pause_controls(u16 *frame){
    u16 joy,last=ReadJoypad(0),pressed;
    build_pause_screen(*frame);
    start_full_menu();
    for(;;){
        WaitVsync(1);
        joy=ReadJoypad(0);
        pressed=(u16)(joy&(u16)~last);
        last=joy;
        if(pressed&BTN_SELECT){
            StopPlayback();
            WaitVsync(1);
            return 0;
        }
        if(pressed&BTN_START){
            StopPlayback();
            WaitVsync(1);
            return 1;
        }
        if(pressed&BTN_LEFT){
            *frame=seek_step(*frame,0u);
            StopPlayback();
            WaitVsync(1);
            return 1;
        }
        if(pressed&BTN_RIGHT){
            *frame=seek_step(*frame,1u);
            StopPlayback();
            WaitVsync(1);
            return 1;
        }
    }
}

static u8 play_media(u8 media_id){
    u16 frame=0u,joy,last,pressed;
    u8 restart,hold_dir=0u,hold_timer=0u;
    menu_stream_error=0u;

    build_buffering_screen();
    start_buffering_menu();
    WaitVsync(1);
    if(!open_stream_file(media_id)){
        StopPlayback();
        WaitVsync(1);
        return 0;
    }
    StopPlayback();
    WaitVsync(1);

    for(;;){
        if(!start_stream_at_frame(frame)) return 0;
        start_full_playback();
        last=ReadJoypad(0);
        restart=0u;

        while(!rle3_stream_idle){
            u8 seek_dir=0u,now_dir=0u;
            WaitVsync(1);
            if(rle3_stream_idle) break;

            joy=ReadJoypad(0);
            pressed=(u16)(joy&(u16)~last);
            last=joy;

            if(pressed&BTN_SELECT){
                frame=current_paired_frame();
                stop_raw_stream();
                return 1;
            }
            if(pressed&BTN_START){
                frame=current_paired_frame();
                stop_raw_stream();
                hold_dir=0u; hold_timer=0u;
                if(!pause_controls(&frame)) return 1;
                build_buffering_screen(); start_buffering_menu(); WaitVsync(1);
                StopPlayback(); WaitVsync(1);
                restart=1u;
                break;
            }

            if((pressed&BTN_LEFT) && !(joy&BTN_RIGHT)){
                seek_dir=1u; hold_dir=1u; hold_timer=SEEK_REPEAT_DELAY_FIELDS;
            }else if((pressed&BTN_RIGHT) && !(joy&BTN_LEFT)){
                seek_dir=2u; hold_dir=2u; hold_timer=SEEK_REPEAT_DELAY_FIELDS;
            }else{
                if((joy&BTN_LEFT) && !(joy&BTN_RIGHT)) now_dir=1u;
                else if((joy&BTN_RIGHT) && !(joy&BTN_LEFT)) now_dir=2u;

                if(!now_dir){
                    hold_dir=0u; hold_timer=0u;
                }else if(now_dir!=hold_dir){
                    hold_dir=now_dir; hold_timer=SEEK_REPEAT_DELAY_FIELDS;
                }else if(hold_timer){
                    hold_timer--;
                }else{
                    seek_dir=now_dir;
                    hold_timer=SEEK_REPEAT_PERIOD_FIELDS;
                }
            }

            if(seek_dir){
                u16 cur=current_paired_frame();
                u16 target=seek_step(cur,(u8)(seek_dir==2u));
                if(target!=cur){
                    frame=target;
                    stop_raw_stream();
                    build_buffering_screen(); start_buffering_menu(); WaitVsync(1);
                    StopPlayback(); WaitVsync(1);
                    restart=1u;
                    break;
                }
            }

            /* Decode the upcoming field's audio block into the inactive mix_buf
             * bank, then run pipelined ASM refill to top up the FIFO before
             * FIRST_RENDER_LINE! */
            if(rle3_fields_left){
                if(!decode_field_audio_from_fifo()){
                    rle3_stream_error=1u;
                    rle3_stream_idle=1u;
                    break;
                }
                ba5h_refill_raw_asm(FIFO_VBLANK_RAW_SLOTS);
            }
        }
        if(restart) continue;

        StopPlayback();
        drain_raw_block_to_command_boundary();
        (void)uzv_sd_stream_stop();
        menu_stream_error=rle3_stream_error;
        return 1;
    }
}

/* uzeboxCore.c's Initialize() (.init8) writes SPL=0xFF, SPH=0x10 from io_table.
 * Because BA4G places rle3_fifo at 0x0800..0x0FFF and ba4g_linebuf at 0x1000..0x105F,
 * move the stack into the 1.1 KB free region 0x0379..0x07FF right after Initialize()
 * and before .init9 calls main(). */
void ba4g_init_split_stack(void) __attribute__((naked, used, section(".init8")));
void ba4g_init_split_stack(void){
    __asm__ __volatile__(
        "cli\n\t"
        "ldi r24, 0xff\n\t"
        "out %0, r24\n\t"
        "ldi r24, 0x07\n\t"
        "out %1, r24\n\t"
        "sei\n\t"
        :
        : "I" (_SFR_IO_ADDR(SPL)), "I" (_SFR_IO_ADDR(SPH))
        : "r24"
    );
}

int main(void){
    for(;;){
        u8 selected=choose_media();
        if(!play_media(selected)){
            StopPlayback();
            ba_audio_enabled=0u;
            WaitVsync(1);
            PORTD |= (1u << PD6);
            (void)SPSR;
            (void)SPDR;
            (void)rcv_spi();
            menu_stream_error=2u;
        }
    }
}
