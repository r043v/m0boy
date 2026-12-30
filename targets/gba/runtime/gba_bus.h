#ifndef M0_GBA_BUS_H
#define M0_GBA_BUS_H
#include "../../common/runtime/armv4t_bus.h"

/* Every date is the low half of the cycle count: dates are only compared to
   others less than 2^31 cycles away. */
enum { GBA_LINE = 1232, GBA_HBLANK = 1007, GBA_LINES = 228, GBA_FRAME = GBA_LINE * GBA_LINES };
/* Why the run loop has to look at the machine before the next instruction. */
/* From the request to the processor. */
enum { GBA_IRQ_DELAY = 4 };
enum { GBA_IRQ = 1, GBA_HALT = 2, GBA_VBLANK = 4 };
enum { GBA_SAVE_NONE, GBA_SAVE_SRAM, GBA_SAVE_FLASH64, GBA_SAVE_FLASH128, GBA_SAVE_EEPROM };
enum { GBA_AUDIO_RATE = 32768, GBA_AUDIO_CYCLES = 512, GBA_AUDIO_FRAMES = 2048 };

typedef struct {
    uint32_t start; /* date at which `counter` was right */
    uint16_t counter, reload, control;
} GbaTimer;
typedef struct {
    uint32_t source, destination, read, write;
    uint32_t latch, at; /* last value read, date of the request being served */
    uint16_t count, left, control; /* count of the next transfer in `left` */
} GbaDma;
typedef struct {
    uint32_t phase, period;
    uint16_t length, shadow, lfsr;
    uint8_t on, step, volume, envelope, sweep;
} GbaTone;
typedef struct {
    uint32_t at; /* date of the next output sample */
    GbaTone tone[4];
    uint8_t wave[2][16];
    uint8_t sequencer, ticks;
    uint8_t fifo_read[2], fifo_count[2];
    int8_t fifo[2][32], sample[2];
    unsigned count; /* stereo samples waiting for the host */
    int16_t out[GBA_AUDIO_FRAMES][2];
} GbaAudio;

typedef struct {
    Armv4tState cpu;
    uint32_t now, next;       /* current date, date of the next device event */
    unsigned attention;
    unsigned frames_due;      /* ends of frame not given to the caller yet */
    uint64_t steps, frames;
    uint32_t last_fetch, next_fetch;
    unsigned sequential, fetch_size;
    uint32_t prefetch_at, prefetch_head;
    unsigned prefetch_on, prefetch_count;
    /* Off on a console. mGBA counts the prefetch another way, and the movies
       recorded on it depend on that: see gba_prefetch_credit. */
    unsigned prefetch_mgba, credit, credit_used, credit_spent;
    uint32_t credit_end;
    uint8_t cost[16][2][2];   /* region, word access, sequential */
    uint16_t waitcnt;
    const uint8_t *bios, *rom;
    size_t rom_size;

    uint32_t irq_at, irq_end, lcd_at, sio_at;
    unsigned irq_high, lcd_step, video_on, halted, sio_busy;
    uint16_t ie, pending, ime;
    GbaTimer timer[4];
    GbaDma dma[4];
    unsigned dma_level, dma_pending, dma_waiting;
    uint32_t dma_end, dma_bus; /* date the bus was given back, its last word */
    uint32_t cart_next;       /* address held by the cartridge during a DMA */
    unsigned cart_open;
    uint16_t keys, keycnt;
    uint16_t dispcnt, green_swap, dispstat, vcount;
    uint16_t io[0x110];       /* registers holding what was written */
    int32_t affine[2][2];     /* current reference points of BG2 and BG3 */
    uint8_t window_on[2], mosaic_line[2], mosaic_count[2];
    uint32_t bios_latch, open_bus;

    unsigned hle;             /* the BIOS services run in C */
    uint32_t hle_missing;     /* services asked for and not provided, one bit each */
    unsigned hle_lost;        /* the program left for an address of the BIOS */
    unsigned save_kind, save_dirty, flash_state, flash_bank, flash_id;
    unsigned eeprom_width, eeprom_count, eeprom_read;
    uint64_t eeprom_bits;
    uint32_t eeprom_address, eeprom_ready; /* date the last block is stored */
    unsigned eeprom_busy, eeprom_cycles; /* time to store a block */
    GbaAudio audio;

    uint8_t ewram[0x40000], iwram[0x8000];
    uint8_t palette[1024], vram[0x18000], oam[1024];
    uint8_t save[0x20000];
    uint16_t pixels[160][240];
    unsigned skip_pixels;     /* measurement mode: advance LCD state, no rendering */
#ifdef GBA_TRACE
    /* Observation of the data transfers: `trace` hears the program and the C
       services after each one, `trace_dma` each unit moved by a channel. */
    void (*trace)(void *, uint32_t address, unsigned size, unsigned write, uint32_t value);
    void (*trace_dma)(void *, uint32_t source, uint32_t destination, unsigned size, uint32_t value);
    void *trace_context;
#endif
} GbaBus;

/* Keep all observed encodings at each RAM address and instruction width. */
typedef struct GbaVariant {
    uint32_t word;
    struct GbaVariant *next;
} GbaVariant;
enum { GBA_CODE_ROM = 0x1000000, GBA_CODE_RAM = 0x24000, GBA_CODE_BIOS = 0x2000 };
typedef struct GbaCode {
    uint8_t seen[GBA_CODE_ROM + GBA_CODE_RAM + GBA_CODE_BIOS];
    uint32_t word[GBA_CODE_RAM + GBA_CODE_BIOS][2];
    GbaVariant *variants[GBA_CODE_RAM + GBA_CODE_BIOS][2];
    /* Called once per distinct instruction, including rewritten code. */
    void (*found)(const struct GbaCode *, uint32_t at, unsigned thumb);
} GbaCode;
/* at indexes word[], relative to the start of the RAM entries. */
void gba_code_record_word(GbaCode *, uint32_t at, unsigned thumb, uint32_t word);
void gba_code_clear_word(GbaCode *, uint32_t at, unsigned thumb);
void gba_code_free(GbaCode *);
void gba_code_add(GbaCode *, const GbaBus *); /* the instruction to come */
int gba_code_save(const GbaCode *, const char *path);
/* The line of the map, without its end, for the entry `at` of seen. */
void gba_code_line(const GbaCode *, uint32_t at, unsigned thumb, char *line, size_t size);

/* Images remain owned by the caller for the lifetime of the machine. Without
   a BIOS image, its services run in C and the cartridge starts at once. */
int gba_init(GbaBus *, const uint8_t *bios, size_t bios_size,
             const uint8_t *rom, size_t rom_size);
int gba_access(void *, uint32_t, unsigned, unsigned, uint32_t *);
/* Set when the program reads KEYINPUT; whoever watches clears it. */
extern unsigned gba_keys_read;
/* Told every write to palette, VRAM and OAM, DMA included; NULL by default. */
extern void (*gba_video_log)(uint32_t address, unsigned size, uint32_t value);
void gba_keys(GbaBus *, unsigned pressed);
void gba_waitcnt(GbaBus *, unsigned value);
/* Let time pass without an instruction. */
void gba_lcd_advance(GbaBus *, unsigned cycles);
unsigned gba_line_cycle(const GbaBus *);
int gba_wake(GbaBus *); /* zero while still asleep */
Armv4tExit gba_step(GbaBus *);
Armv4tExit gba_fetched(GbaBus *, uint32_t pc, unsigned size);
/* Run to the start of the next vertical blank. */
void gba_run_frame(GbaBus *);
/* --interp: a recompiled build runs the interpreter alone. */
extern int gba_interp_only;
void gba_frame_end(GbaBus *); /* give one frame to the caller */
size_t gba_save_size(const GbaBus *);

/* Shared by the parts of the machine. */
void gba_events(GbaBus *);
void gba_irq_update(GbaBus *, uint32_t date);
void gba_halt(GbaBus *, unsigned stop);
uint32_t gba_io_read(GbaBus *, uint32_t, unsigned size);
void gba_io_write(GbaBus *, uint32_t, unsigned size, uint32_t value);
int gba_io_access(GbaBus *, uint32_t address, unsigned size, unsigned flags, uint32_t *value);
int gba_video_access(GbaBus *, uint32_t address, unsigned size, unsigned flags, uint32_t *value);
uint32_t gba_open_bus(GbaBus *);
void gba_draw_line(GbaBus *); /* Pixels only, including CPU capture replay. */
void gba_visible_hblank(GbaBus *);
void gba_line_start(GbaBus *);
void gba_audio_reset(GbaBus *);
void gba_audio_sync(GbaBus *);
void gba_audio_write(GbaBus *, unsigned offset, unsigned lanes);
unsigned gba_audio_read(GbaBus *, unsigned offset);
int gba_audio_overflow(GbaBus *, unsigned timer); /* mask of the FIFOs to refill */
void gba_save_detect(GbaBus *);
uint32_t gba_save_read(GbaBus *, uint32_t address);
void gba_save_write(GbaBus *, uint32_t address, uint8_t value);
int gba_eeprom_selected(const GbaBus *, uint32_t address);
unsigned gba_eeprom_read(GbaBus *);
void gba_eeprom_write(GbaBus *, unsigned bit);
void gba_bios_boot(GbaBus *, uint32_t entry);
int gba_bios_swi(void *, Armv4tState *, uint32_t number, uint32_t pc);
Armv4tExit gba_bios_step(GbaBus *);
#ifdef GBA_VIDEO_CAPTURE
/* A GPU compositor (../video/gba_capture.h): every video memory writer marks
   its 256-byte block; the capture clears the marks. */
extern uint8_t gba_vram_dirty[0x18000 >> 8];
extern uint8_t gba_palette_dirty[1024 >> 8];
extern uint8_t gba_oam_dirty[1024 >> 8];
extern void (*gba_video_end_hook)(GbaBus *);
extern void (*gba_video_capture_hook)(GbaBus *, unsigned y);
extern unsigned long gba_draw_line_calls;
#endif
#if defined(GBA_PPU_ACTIVE_LIST) || defined(GBA_PPU_TILE_CACHE)
void gba_ppu_reset(void);
#endif
#ifdef GBA_PPU_ACTIVE_LIST
void gba_ppu_oam_changed(void);
#endif
#ifdef GBA_PPU_TILE_CACHE
void gba_ppu_vram_changed(uint32_t offset, unsigned size);
void gba_ppu_palette_changed(uint32_t offset, unsigned size);
#endif
#endif
