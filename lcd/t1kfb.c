/*
 * t1kfb - drive the Toshiba T1000LE dual-scan STN panel from Raspberry Pi GPIO.
 *
 * Two engines:
 *   - smi (default): DMA streams a prebuilt frame waveform into the SMI
 *     peripheral, which outputs it at a fixed rate. Hardware timed, no CPU
 *     per line, unaffected by interrupts. See smi.c.
 *   - bitbang: like hzeller/rpi-rgb-led-matrix, a busy-looping thread pinned
 *     to an isolated core writes the GPIO registers directly.
 *
 * Panel model (from the maintenance manual pinout, PJ7):
 *   - 640x400, split in an upper and a lower half (200 rows each) that are
 *     refreshed at the same time.
 *   - Each SCP clock shifts 4 pixels of the upper half (UD0-3) and 4 pixels of
 *     the lower half (LD0-3): 160 clocks per line.
 *   - LP latches the shifted line and advances the row driver.
 *   - FP marks the first line of a frame.
 *
 * Works on Pi 1-4 / Zero (BCM283x/BCM2711). NOT on Pi 5 (GPIO lives on RP1).
 *
 * Build: make      Run: sudo ./t1kfb --help
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/fb.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "pins.h"
#include "smi.h"

#define BIT(p) (1u << (p))
#define MAX_W 1024
#define MAX_H 1024

_Static_assert(PIN_UD0 < 32 && PIN_UD1 < 32 && PIN_UD2 < 32 && PIN_UD3 < 32 &&
                   PIN_LD0 < 32 && PIN_LD1 < 32 && PIN_LD2 < 32 && PIN_LD3 < 32 &&
                   PIN_SCP < 32 && PIN_LP < 32 && PIN_FP < 32 && PIN_PVBL < 32 &&
                   PIN_CBLON < 32 && PIN_CBLHI < 32 && PIN_VEE_EN < 32 && PIN_LCD5V_EN < 32,
               "all pins must be in GPIO bank 0");

/* Data bit i of a packed byte goes to data_pins[i]: bits 0-3 upper, 4-7 lower. */
static const int data_pins[8] = {PIN_UD0, PIN_UD1, PIN_UD2, PIN_UD3,
                                 PIN_LD0, PIN_LD1, PIN_LD2, PIN_LD3};

enum backlight { BL_OFF, BL_ON, BL_HIGH };
enum engine { ENGINE_SMI, ENGINE_BITBANG };

static struct {
    enum engine engine;
    int smi_tick_ns, smi_tpc, smi_lp_ticks, dma_chan;
    int width, height;
    int fps;
    int slowdown;     /* each GPIO write is repeated this many times */
    int lp_width;     /* LP pulse width, in GPIO writes */
    int fp_line;      /* which line's LP pulse gets FP asserted */
    bool lsb_first;   /* first pixel of a 4-pixel group on D0 instead of D3 */
    bool invert;      /* swap dark/clear */
    enum backlight backlight;
    int cpu;
    bool rt;
    bool no_vee;
    int vee_delay_frames;
    const char *source;
    bool dither;
    int dither_edge;
    int dither_matrix; /* index into dither_mats */
    int frc;           /* frames per image: 1, or 4 with --frc (greys over time) */
    int threshold;
    int fb_xoff, fb_yoff, fb_scale;
    int conv_hz;
    bool stats;
    const char *invert_file;
    const char *dither_file;
} cfg = {
    .invert_file = "/etc/t1kfb/invert",
    .dither_file = "/etc/t1kfb/dither",
    .engine = ENGINE_SMI,
    /* 2 ticks of 200 ns: SCP 2.5 MHz at 70 Hz with half the DMA traffic of
     * 3 x 100 ns, which kept stripes off the panel under video load. */
    .smi_tick_ns = 200,
    .smi_tpc = 2,
    .smi_lp_ticks = 2,
    .dma_chan = 10,
    .width = 640,
    .height = 400,
    .fps = 70,
    .slowdown = 4,
    .lp_width = 8,
    .fp_line = 0,
    .backlight = BL_ON,
    .cpu = 3,
    .vee_delay_frames = 10,
    .source = "test:calib",
    .threshold = 128,
    .dither_edge = 48,
    .frc = 1,
    .fb_scale = 1,
    .conv_hz = 30,
};

static int half, clocks; /* rows per half, SCP clocks per line */

/* ------------------------------------------------------------------ GPIO */

static volatile uint32_t *gpio;
#define REG_SET 7  /* GPSET0 at 0x1c */
#define REG_CLR 10 /* GPCLR0 at 0x28 */

static uint32_t data_mask, lut_set[256], lut_clr[256];

static void gpio_fsel(int pin, int mode) {
    int reg = pin / 10, sh = (pin % 10) * 3;
    uint32_t v = gpio[reg];
    v &= ~(7u << sh);
    v |= (uint32_t)(mode & 7) << sh;
    gpio[reg] = v;
}
#define FSEL_IN 0
#define FSEL_OUT 1

static inline void gset(uint32_t m) {
    for (int k = 0; k < cfg.slowdown; k++) gpio[REG_SET] = m;
}
static inline void gclr(uint32_t m) {
    for (int k = 0; k < cfg.slowdown; k++) gpio[REG_CLR] = m;
}

static uint32_t all_pins_mask(void) {
    return data_mask | BIT(PIN_SCP) | BIT(PIN_LP) | BIT(PIN_FP) | BIT(PIN_PVBL) |
           BIT(PIN_CBLON) | BIT(PIN_CBLHI) | BIT(PIN_VEE_EN) | BIT(PIN_LCD5V_EN);
}

static char model[128];

static void check_board(void) {
    FILE *f = fopen("/proc/device-tree/model", "r");
    if (f) {
        if (!fgets(model, sizeof model, f)) model[0] = 0;
        fclose(f);
    }
    if (strstr(model, "Raspberry Pi 5")) {
        fprintf(stderr, "This is a Pi 5: its GPIO is on RP1 and can't be bit-banged this way.\n");
        exit(1);
    }
    if (model[0] && !strstr(model, "Raspberry Pi"))
        fprintf(stderr, "warning: unknown board '%s'\n", model);
}

static void gpio_init(void) {
    check_board();
    int fd = open("/dev/gpiomem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/gpiomem (run as root or add user to the gpio group)");
        exit(1);
    }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        perror("mmap /dev/gpiomem");
        exit(1);
    }
    gpio = p;

    data_mask = 0;
    for (int i = 0; i < 8; i++) data_mask |= BIT(data_pins[i]);
    for (int b = 0; b < 256; b++) {
        uint32_t s = 0;
        for (int i = 0; i < 8; i++)
            if (b & (1 << i)) s |= BIT(data_pins[i]);
        lut_set[b] = s;
        lut_clr[b] = data_mask & ~s;
    }

    /* Safe idle state BEFORE switching to outputs: everything low, backlight off. */
    gpio[REG_CLR] = all_pins_mask();
    if (CBL_ACTIVE_LOW) gpio[REG_SET] = BIT(PIN_CBLON) | BIT(PIN_CBLHI);
    uint32_t m = all_pins_mask();
    for (int pin = 0; pin < 32; pin++)
        if (m & BIT(pin)) gpio_fsel(pin, FSEL_OUT);
}

/* PIN_PVBL enables the switch that powers PJ7-1 (the backlight supply).
 * CBLON/CBLHI are driven along with it; their exact role is unconfirmed
 * (probably inverter on and brightness select). */
static void set_backlight(enum backlight bl) {
    bool on = bl != BL_OFF, hi = bl == BL_HIGH;
    gpio[on ? REG_SET : REG_CLR] = BIT(PIN_PVBL);
    uint32_t on_bit = BIT(PIN_CBLON), hi_bit = BIT(PIN_CBLHI);
    if (CBL_ACTIVE_LOW) {
        gpio[on ? REG_CLR : REG_SET] = on_bit;
        gpio[hi ? REG_CLR : REG_SET] = hi_bit;
    } else {
        gpio[on ? REG_SET : REG_CLR] = on_bit;
        gpio[hi ? REG_SET : REG_CLR] = hi_bit;
    }
}

static void gpio_release(void) {
    gpio[REG_CLR] = BIT(PIN_VEE_EN);
    usleep(50000);
    gpio[REG_CLR] = all_pins_mask();
    uint32_t m = all_pins_mask();
    for (int pin = 0; pin < 32; pin++)
        if (m & BIT(pin)) gpio_fsel(pin, FSEL_IN);
}

/* ------------------------------------------------- lock-free triple buffer */

static uint8_t *frames[3]; /* packed: half rows * clocks bytes */
#define TB_DIRTY 4u
/* Each variable shared between threads sits on its own cache line, so the
 * main thread reading one never stalls the scan thread writing another. */
static _Alignas(64) _Atomic unsigned tb_pending = 1; /* reader starts on 0, writer on 2 */
static int tb_writer = 2;

static void tb_publish(void) {
    tb_writer = (int)(atomic_exchange(&tb_pending, (unsigned)tb_writer | TB_DIRTY) & 3);
}

/* ---------------------------------------------------------- scan thread */

static _Alignas(64) atomic_bool stop_requested;
static _Alignas(64) _Atomic uint64_t st_frames;
static _Alignas(64) _Atomic uint64_t st_overruns;
static _Alignas(64) _Atomic uint64_t st_max_late_ns;
static _Alignas(64) _Atomic uint64_t st_max_shift_ns;
static _Alignas(64) _Atomic uint64_t st_sum_shift_ns;
static _Alignas(64) _Atomic uint64_t st_lines;
static _Alignas(64) _Atomic uint64_t st_late_lines;

static inline uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static inline void shift_line(const uint8_t *row) {
    const uint32_t scp = BIT(PIN_SCP);
    /* Only the SCP low/high phases are stretched by --slowdown; the data
     * writes happen once, in the middle of the low phase:
     *   SCP low (slowdown writes, = hold time) -> data -> SCP high (slowdown). */
    for (int c = 0; c < clocks; c++) {
        uint8_t b = row[c];
        gclr(scp);                  /* falling edge: panel latches previous data */
        gpio[REG_CLR] = lut_clr[b]; /* change data while SCP is low            */
        gpio[REG_SET] = lut_set[b];
        gset(scp); /* rising edge */
    }
    gclr(scp); /* falling edge for the last group */
}

static void *scan_thread(void *arg) {
    (void)arg;
    cpu_set_t cs;
    CPU_ZERO(&cs);
    CPU_SET(cfg.cpu, &cs);
    if (pthread_setaffinity_np(pthread_self(), sizeof cs, &cs))
        fprintf(stderr, "warning: could not pin scan thread to CPU %d\n", cfg.cpu);
    if (cfg.rt) {
        struct sched_param sp = {.sched_priority = 90};
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp))
            fprintf(stderr, "warning: SCHED_FIFO failed (not root?)\n");
    }

    const uint64_t line_ns = 1000000000ull / ((uint64_t)cfg.fps * (uint64_t)half);
    const uint32_t lp = BIT(PIN_LP), fp = BIT(PIN_FP);
    unsigned disp = 0;
    uint64_t frame = 0, stop_at = 0;
    bool vee_on = false, stopping = false;
    uint64_t next = now_ns();

    for (;;) {
        if (atomic_load_explicit(&tb_pending, memory_order_acquire) & TB_DIRTY)
            disp = atomic_exchange(&tb_pending, disp) & 3;
        const uint8_t *fb = frames[disp];
        uint64_t frame_shift_ns = 0, frame_late_lines = 0;

        for (int line = 0; line < half; line++) {
            uint64_t t0 = now_ns();
            shift_line(fb + (size_t)line * clocks);
            uint64_t shift = now_ns() - t0;
            frame_shift_ns += shift;
            if (shift > atomic_load_explicit(&st_max_shift_ns, memory_order_relaxed))
                atomic_store_explicit(&st_max_shift_ns, shift, memory_order_relaxed);

            /* Pace on the latch so every row is driven for the same time. */
            next += line_ns;
            uint64_t t = now_ns();
            if (t > next) {
                uint64_t late = t - next;
                if (late > line_ns / 10) frame_late_lines++; /* row visibly darker */
                if (late > atomic_load_explicit(&st_max_late_ns, memory_order_relaxed))
                    atomic_store_explicit(&st_max_late_ns, late, memory_order_relaxed);
                if (late > line_ns) {
                    atomic_fetch_add_explicit(&st_overruns, 1, memory_order_relaxed);
                    next = t;
                }
            } else {
                while (now_ns() < next) {
                }
            }

            bool is_fp = line == cfg.fp_line;
            if (is_fp) gset(fp);
            gset(lp);
            for (int k = 1; k < cfg.lp_width; k++) gset(lp);
            gclr(lp);
            if (is_fp) gclr(fp);
        }
        frame++;
        atomic_store_explicit(&st_frames, frame, memory_order_relaxed);
        atomic_fetch_add_explicit(&st_sum_shift_ns, frame_shift_ns, memory_order_relaxed);
        atomic_fetch_add_explicit(&st_lines, (uint64_t)half, memory_order_relaxed);
        if (frame_late_lines)
            atomic_fetch_add_explicit(&st_late_lines, frame_late_lines, memory_order_relaxed);

        /* VEE only while we are clocking the panel: on after a few good
         * frames, off first on shutdown, then keep scanning while it decays. */
        if (!stopping && atomic_load(&stop_requested)) {
            stopping = true;
            set_backlight(BL_OFF);
            gpio[REG_CLR] = BIT(PIN_VEE_EN);
            vee_on = false;
            stop_at = frame + (uint64_t)cfg.fps / 5 + 1; /* ~200 ms */
        }
        if (stopping && frame >= stop_at) break;
        if (!stopping && !vee_on && frame >= (uint64_t)cfg.vee_delay_frames) {
            if (!cfg.no_vee) gpio[REG_SET] = BIT(PIN_VEE_EN);
            vee_on = true;
            set_backlight(cfg.backlight);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------- sources */

/* width*height each, 1 = dark ("ink") pixel. One plane per FRC frame;
 * img is the first (the only one without --frc). */
static uint8_t *planes[4], *img;

static void pack_plane(const uint8_t *src, uint8_t *out) {
    const int W = cfg.width;
    for (int r = 0; r < half; r++) {
        const uint8_t *up = src + (size_t)r * W, *lo = src + (size_t)(r + half) * W;
        for (int c = 0; c < clocks; c++) {
            uint8_t b = 0;
            for (int k = 0; k < 4; k++) {
                int bit = cfg.lsb_first ? k : 3 - k;
                int x = 4 * c + k;
                b |= (uint8_t)(((up[x] ^ cfg.invert) & 1) << bit);
                b |= (uint8_t)(((lo[x] ^ cfg.invert) & 1) << (bit + 4));
            }
            out[(size_t)r * clocks + c] = b;
        }
    }
}

static void pack(uint8_t *out) { pack_plane(img, out); }

/* All cfg.frc frames back to back, for the SMI engine. */
static void pack_all(uint8_t *out) {
    for (int f = 0; f < cfg.frc; f++) pack_plane(planes[f], out + (size_t)f * half * clocks);
}

/* Sources that make one 1-bit image show it in every FRC frame. */
static void sync_planes(void) {
    for (int f = 1; f < cfg.frc; f++) memcpy(planes[f], img, (size_t)cfg.width * cfg.height);
}

static const char *patterns[] = {"calib", "checker", "border", "halves", "hlines", "vlines",
                                 "diag",  "grey",    "all",    "none",   NULL};

/*
 * 4x4 ordered-dither thresholds, used by --dither and test:grey.
 *
 * Bayer leaves some grey levels with whole rows empty next to rows of dots
 * (at level 12, rows 0 and 2 are solid). An STN panel shows a row slightly
 * differently depending on how many of its pixels are dark (crosstalk), so
 * that shows up as horizontal stripes. "balanced" is the same as Bayer
 * wherever Bayer is fine, including the 50% checkerboard, but at every level
 * each row and column holds the same number of dots (+-1), spread out, so the
 * problem levels become diagonals instead of lines.
 */
static const char *dither_mat_names[] = {"balanced", "bayer", NULL};
static const uint8_t dither_mats[2][4][4] = {
    {{0, 8, 4, 12}, {10, 2, 14, 6}, {5, 13, 1, 9}, {15, 7, 11, 3}},
    {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}},
};
#define DITHER_T(y, x) dither_mats[cfg.dither_matrix][(y) & 3][(x) & 3]

/*
 * --frc: greys over time as well as space. The panel is shown 4 frames in
 * turn (FRC, as monochrome LCD controllers of the era did). Each frame is
 * the 4x4 matrix shifted, so every frame on its own is a balanced dither
 * (no stripes, no frame-to-frame flicker of large areas), while each pixel
 * meets one threshold from each quarter of the range, one per frame: over
 * time it shows its own grey rather than a fixed texture. The shifts go back
 * and forth so the pattern doesn't crawl, and a pixel's first two "on"
 * frames are 2 apart (35 Hz rather than 17.5 Hz flicker at 50%). A per-frame
 * offset makes all 64 thresholds distinct: 65 grey levels instead of 17.
 * The shifts are worked out for the balanced matrix.
 */
static const int8_t frc_shift[4][2] = {{0, 0}, {0, 1}, {2, 0}, {2, 1}}; /* dy, dx */
static const uint8_t frc_fine[4] = {0, 2, 1, 3};

static inline int dither_threshold(int y, int x, int f) {
    if (cfg.frc == 1) return DITHER_T(y, x) * 16 + 8;
    return DITHER_T(y + frc_shift[f][0], x + frc_shift[f][1]) * 16 + frc_fine[f] * 4 + 2;
}

static uint8_t *luma_buf; /* width*height grey, for test:grey */
static void dither_luma(const uint8_t *luma, int W, int H, bool dither);

static bool render_test(const char *name) {
    const int W = cfg.width, H = cfg.height;
    if (!strcmp(name, "grey")) {
        /* Vertical bands from clear to dark through every grey level: 17,
         * or 65 with --frc. The middle one is a 1-pixel checkerboard. Always
         * dithered, whatever --dither says, to show what the panel can do. */
        const int nb = cfg.frc > 1 ? 65 : 17;
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int b = x * nb / W, l = 256 - b * 256 / (nb - 1) - 1;
                bool edge = x == 0 || y == 0 || x == W - 1 || y == H - 1;
                luma_buf[(size_t)y * W + x] = (uint8_t)(edge ? 0 : l < 0 ? 0 : l);
            }
        dither_luma(luma_buf, W, H, true);
        return true;
    }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            bool v;
            bool edge = x == 0 || y == 0 || x == W - 1 || y == H - 1;
            if (!strcmp(name, "checker"))
                v = ((x / 8) + (y / 8)) & 1;
            else if (!strcmp(name, "border"))
                v = edge || x == 4 || y == 4 || x == W - 5 || y == H - 5;
            else if (!strcmp(name, "halves")) /* only the upper half dark */
                v = y < H / 2;
            else if (!strcmp(name, "hlines"))
                v = y % 4 == 0;
            else if (!strcmp(name, "vlines"))
                v = x % 4 == 0;
            else if (!strcmp(name, "diag"))
                v = (x + y) % 16 == 0;
            else if (!strcmp(name, "all"))
                v = true;
            else if (!strcmp(name, "none"))
                v = false;
            else if (!strcmp(name, "calib"))
                /* border + solid top-left block (orientation) + thin diagonals
                 * (smooth if the nibble bit order is right, jagged if not)
                 * + a line exactly on the half boundary. */
                v = edge || (x < 32 && y < 32) || ((x - y + 4096) % 32 == 0) ||
                    y == H / 2 || x == W / 2;
            else
                return false;
            img[(size_t)y * W + x] = v;
        }
    sync_planes();
    return true;
}

static bool load_pbm(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return false;
    }
    int vals[2], n = 0, c;
    char magic[3] = {0};
    if (fread(magic, 1, 2, f) != 2 || strcmp(magic, "P4")) {
        fprintf(stderr, "%s: only binary PBM (P4) is supported\n", path);
        fclose(f);
        return false;
    }
    while (n < 2 && (c = fgetc(f)) != EOF) {
        if (c == '#')
            while ((c = fgetc(f)) != EOF && c != '\n') {
            }
        else if (c >= '0' && c <= '9') {
            ungetc(c, f);
            if (fscanf(f, "%d", &vals[n++]) != 1) break;
        }
    }
    fgetc(f); /* single whitespace after height */
    if (n != 2 || vals[0] <= 0 || vals[1] <= 0) {
        fprintf(stderr, "%s: bad header\n", path);
        fclose(f);
        return false;
    }
    int w = vals[0], h = vals[1], stride = (w + 7) / 8;
    uint8_t *row = malloc((size_t)stride);
    memset(img, 0, (size_t)cfg.width * cfg.height);
    for (int y = 0; y < h; y++) {
        if (fread(row, 1, (size_t)stride, f) != (size_t)stride) break;
        if (y >= cfg.height) continue;
        for (int x = 0; x < w && x < cfg.width; x++)
            img[(size_t)y * cfg.width + x] = (row[x / 8] >> (7 - x % 8)) & 1;
    }
    free(row);
    fclose(f);
    return true;
}

/* Linux framebuffer (fbcon console, X11 on the fbdev driver, or an SDL 1.2
 * fbcon program such as DOSBox). Programs like SDL can change the mode
 * (depth, panning offset, even the size) while we run, so the mode is read
 * again before every frame and the mapping is redone when it changes size. */
static struct {
    int fd;
    uint8_t *mem;
    size_t mem_len;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    uint8_t pal[256]; /* luma of each palette entry, for 8 bpp */
    bool ok;          /* current mode can be read */
} fbs = {.fd = -1};

static void fb_describe(const char *why) {
    fprintf(stderr, "framebuffer %s: %ux%u %ubpp%s\n", why, fbs.v.xres, fbs.v.yres,
            fbs.v.bits_per_pixel, fbs.ok ? "" : " (unsupported, keeping the last image)");
    if (fbs.ok && (fbs.v.xres < (unsigned)(cfg.width * cfg.fb_scale) ||
                   fbs.v.yres < (unsigned)(cfg.height * cfg.fb_scale)))
        fprintf(stderr, "warning: framebuffer is smaller than the panel; the rest stays blank\n");
}

/* Re-read the mode; returns false if it can't be shown right now. */
static bool fb_refresh(bool first) {
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    if (ioctl(fbs.fd, FBIOGET_VSCREENINFO, &v) || ioctl(fbs.fd, FBIOGET_FSCREENINFO, &f)) {
        if (first) perror("FBIOGET_*SCREENINFO");
        return fbs.ok = false;
    }
    bool changed = first || v.xres != fbs.v.xres || v.yres != fbs.v.yres ||
                   v.bits_per_pixel != fbs.v.bits_per_pixel || f.line_length != fbs.f.line_length;
    /* The Pi firmware framebuffer (bcm2708_fb) allocates a new buffer on
     * every mode set, even an identical one, so a changed smem_start means
     * the old mapping no longer shows the screen. */
    if (first || !fbs.mem || f.smem_len != fbs.mem_len || f.smem_start != fbs.f.smem_start) {
        if (fbs.mem) munmap(fbs.mem, fbs.mem_len);
        fbs.mem_len = f.smem_len;
        fbs.mem = mmap(NULL, fbs.mem_len, PROT_READ, MAP_SHARED, fbs.fd, 0);
        if (fbs.mem == MAP_FAILED) {
            perror("mmap framebuffer");
            fbs.mem = NULL;
            return fbs.ok = false;
        }
    }
    fbs.v = v;
    fbs.f = f;
    unsigned bpp = v.bits_per_pixel;
    fbs.ok = (bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32) &&
             (size_t)(v.yoffset + v.yres) * f.line_length <= fbs.mem_len;
    if (fbs.ok && bpp == 8) {
        /* Palette mode (SDL in 8 bpp): look up each index's colour. */
        uint16_t r[256], g[256], b[256];
        struct fb_cmap cm = {.start = 0, .len = 256, .red = r, .green = g, .blue = b};
        if (ioctl(fbs.fd, FBIOGETCMAP, &cm))
            for (int i = 0; i < 256; i++) fbs.pal[i] = (uint8_t)i; /* treat as grey */
        else
            for (int i = 0; i < 256; i++)
                fbs.pal[i] = (uint8_t)(((r[i] >> 8) * 77 + (g[i] >> 8) * 150 + (b[i] >> 8) * 29) >> 8);
    }
    if (changed) fb_describe(first ? "opened" : "mode changed");
    return fbs.ok;
}

static bool fb_open(const char *path) {
    fbs.fd = open(path, O_RDONLY);
    if (fbs.fd < 0) {
        perror(path);
        return false;
    }
    if (!fb_refresh(true) && !fbs.mem) return false;
    return true;
}

static inline unsigned chan8(uint32_t px, const struct fb_bitfield *bf) {
    if (!bf->length) return 0;
    unsigned v = (px >> bf->offset) & ((1u << bf->length) - 1);
    return bf->length >= 8 ? v >> (bf->length - 8) : (v * 255) / ((1u << bf->length) - 1);
}

/*
 * Luma to 1 bit. Without --dither it's a plain threshold. With --dither,
 * smooth areas (photos, video, gradients) get 4x4 ordered dithering, but a
 * pixel next to a sharp jump in brightness (more than --dither-edge) keeps
 * the plain threshold. Otherwise the console's thin grey text strokes would
 * be broken into dots and fade away on the STN panel.
 */
static void dither_luma(const uint8_t *luma, int W, int H, bool dither) {
    const int edge = cfg.dither_edge, th0 = cfg.threshold;
    for (int y = 0; y < H; y++) {
        const uint8_t *r = luma + (size_t)y * W;
        const uint8_t *up = y > 0 ? r - W : r, *dn = y < H - 1 ? r + W : r;
        for (int x = 0; x < W; x++) {
            int l = r[x];
            bool sharp = !dither;
            if (dither) {
                if (edge > 0) { /* any of the 8 neighbours far off? */
                    int x0 = x > 0 ? x - 1 : x, x1 = x < W - 1 ? x + 1 : x;
                    for (int nx = x0; nx <= x1 && !sharp; nx++)
                        sharp = abs(l - up[nx]) > edge || abs(l - r[nx]) > edge ||
                                abs(l - dn[nx]) > edge;
                }
            }
            /* dark source pixel -> ink */
            for (int f = 0; f < cfg.frc; f++)
                planes[f][(size_t)y * W + x] = l < (sharp ? th0 : dither_threshold(y, x, f));
        }
    }
}

/*
 * The framebuffer is uncached memory, and every read of it is a separate trip
 * over the same bus the GPIO writes use. So each source row is copied once
 * with memcpy (wide, sequential reads) into a cached buffer, and the per-pixel
 * work happens there. Reading it pixel by pixel stalled the scan thread.
 */
static void fb_render(void) {
    static uint8_t *rowbuf, *luma;
    static uint32_t *sum;
    static unsigned cap_span, cap_w, cap_px;
    if (!fb_refresh(false)) return; /* keep showing the previous image */
    const int s = cfg.fb_scale, W = cfg.width;
    const unsigned bpp = fbs.v.bits_per_pixel / 8;
    const unsigned span = (unsigned)(W * s); /* source pixels per output row */
    if (span > cap_span) {
        free(rowbuf);
        rowbuf = malloc((size_t)span * 4);
        cap_span = span;
    }
    if ((unsigned)W > cap_w) {
        free(sum);
        sum = malloc((size_t)W * sizeof *sum);
        cap_w = (unsigned)W;
    }
    if ((unsigned)(W * cfg.height) > cap_px) {
        free(luma);
        luma = malloc((size_t)W * cfg.height);
        cap_px = (unsigned)(W * cfg.height);
    }
    const unsigned sx0 = (unsigned)cfg.fb_xoff;
    for (int y = 0; y < cfg.height; y++) {
        memset(sum, 0, (size_t)W * sizeof *sum);
        for (int dy = 0; dy < s; dy++) {
            unsigned sy = (unsigned)(cfg.fb_yoff + y * s + dy), n = 0;
            if (sy < fbs.v.yres && sx0 < fbs.v.xres) {
                n = fbs.v.xres - sx0 < span ? fbs.v.xres - sx0 : span;
                memcpy(rowbuf,
                       fbs.mem + (size_t)(sy + fbs.v.yoffset) * fbs.f.line_length +
                           (size_t)(sx0 + fbs.v.xoffset) * bpp,
                       (size_t)n * bpp);
            }
            for (unsigned i = 0; i < span; i++) {
                unsigned l = 255; /* outside the framebuffer: blank */
                if (i < n) {
                    const uint8_t *p = rowbuf + (size_t)i * bpp;
                    if (bpp == 1) {
                        l = fbs.pal[*p];
                    } else {
                        uint32_t px = 0;
                        for (unsigned b = 0; b < bpp; b++) px |= (uint32_t)p[b] << (8 * b);
                        l = (chan8(px, &fbs.v.red) * 77 + chan8(px, &fbs.v.green) * 150 +
                             chan8(px, &fbs.v.blue) * 29) >> 8;
                    }
                }
                sum[i / (unsigned)s] += l;
            }
        }
        for (int x = 0; x < W; x++) luma[(size_t)y * W + x] = (uint8_t)(sum[x] / (unsigned)(s * s));
    }
    dither_luma(luma, W, cfg.height, cfg.dither);
}

/* ------------------------------------------------------ runtime flags */

/* Colours are inverted while --invert-file exists (XOR with --invert), and
 * dithering is toggled while --dither-file exists (XOR with --dither), so a
 * running service can be switched with `sudo t1kfb-invert on|off|toggle` or
 * `sudo t1kfb-dither ...`. Checked twice a second; returns true when a
 * setting just changed. */
static bool invert_base, dither_base;

static bool poll_flag(const char *path, bool base, bool *val, const char *what,
                      const char *on, const char *off) {
    if (!path[0]) return false;
    bool want = base ^ (access(path, F_OK) == 0);
    if (want == *val) return false;
    *val = want;
    fprintf(stderr, "%s %s\n", what, want ? on : off);
    return true;
}

static bool poll_flag_files(void) {
    static uint64_t next;
    uint64_t t = now_ns();
    if (t < next) return false;
    next = t + 500000000ull;
    bool changed = poll_flag(cfg.invert_file, invert_base, &cfg.invert, "colours", "inverted",
                             "normal");
    changed |= poll_flag(cfg.dither_file, dither_base, &cfg.dither, "dithering", "on", "off");
    return changed;
}

/* --------------------------------------------------------------- main */

static void on_signal(int sig) {
    (void)sig;
    atomic_store(&stop_requested, true);
}

static void usage(void) {
    printf(
        "usage: t1kfb [options]\n"
        "  --source SRC        test:NAME | fb[:/dev/fb0] | pbm:FILE   (default test:calib)\n"
        "                      test patterns:");
    for (int i = 0; patterns[i]; i++) printf(" %s", patterns[i]);
    printf(
        "\n"
        "  --size WxH          panel size (default 640x400)\n"
        "  --fps N             refresh rate (default 70)\n"
        "  --engine E          smi (DMA, hardware timed; default) | bitbang (CPU loop)\n"
        "SMI engine:\n"
        "  --smi-tick-ns N     length of one output step (default 200)\n"
        "  --smi-clock-ticks N 2: data changes on the SCP rising edge (default; half\n"
        "                      the DMA traffic), 3: SCP setup/high/hold\n"
        "  --smi-lp-ticks N    LP pulse width in ticks (default 2)\n"
        "  --dma-chan N        DMA channel (default 10)\n"
        "Bitbang engine:\n"
        "  --slowdown N        stretch each SCP high/low phase to N GPIO writes (default 4)\n"
        "  --lp-width N        LP pulse width in GPIO writes (default 8)\n"
        "  --cpu N             core for the scan thread (default 3, isolate it with isolcpus=3)\n"
        "  --rt                use SCHED_FIFO (set kernel.sched_rt_runtime_us=-1 too)\n"
        "Both:\n"
        "  --fp-line N         line whose latch carries FP (default 0)\n"
        "  --lsb-first         first pixel of each group on D0 (default D3)\n"
        "  --invert            swap dark and clear pixels\n"
        "  --backlight MODE    off | on | high (default on; turned on once VEE is up)\n"
        "  --no-vee            never enable VEE (scope/timing tests)\n"
        "  --vee-delay N       frames before VEE is enabled (default 10)\n"
        "  --dither            ordered dithering for fb source (default: threshold)\n"
        "  --threshold N       luma threshold 0-255 for fb source (default 128)\n"
        "  --dither-edge N     with --dither, pixels next to a brightness jump above N\n"
        "                      use the threshold so text stays sharp (default 48,\n"
        "                      0 = dither everything)\n"
        "  --frc               greys over time too: 4 frames in turn, 65 levels\n"
        "                      (SMI engine; applies wherever dithering does)\n"
        "  --dither-matrix M   balanced | bayer (default balanced; bayer gives\n"
        "                      horizontal stripes on the STN panel)\n"
        "  --fb-offset X,Y     top-left of the region read from the framebuffer\n"
        "  --fb-scale N        downscale the framebuffer by N (box filter)\n"
        "  --conv-hz N         framebuffer sampling rate (default 30)\n"
        "  --stats             print refresh statistics every 5 s\n"
        "  --invert-file PATH  invert colours while PATH exists, checked twice a second\n"
        "                      (default /etc/t1kfb/invert, \"\" to disable; see t1kfb-invert)\n"
        "  --dither-file PATH  flip --dither while PATH exists, checked twice a second\n"
        "                      (default /etc/t1kfb/dither, \"\" to disable; see t1kfb-dither)\n");
}

static int parse_enum(const char *s, const char *const *names) {
    for (int i = 0; names[i]; i++)
        if (!strcmp(s, names[i])) return i;
    fprintf(stderr, "bad value '%s'\n", s);
    exit(2);
}

/* ------------------------------------------------------------ SMI engine */

static void fill_smi_params(struct smi_params *p) {
    static const int pins[11] = {PIN_UD0, PIN_UD1, PIN_UD2, PIN_UD3, PIN_LD0, PIN_LD1,
                                 PIN_LD2, PIN_LD3, PIN_SCP, PIN_LP,  PIN_FP};
    memset(p, 0, sizeof *p);
    p->half = half;
    p->clocks = clocks;
    p->fp_line = cfg.fp_line;
    p->fps = cfg.fps;
    p->tick_ns = cfg.smi_tick_ns;
    p->ticks_per_clock = cfg.smi_tpc;
    p->lp_ticks = cfg.smi_lp_ticks;
    p->nframes = cfg.frc;
    p->dma_chan = cfg.dma_chan;
    p->pll_mhz = strstr(model, "Raspberry Pi 4") || strstr(model, "Compute Module 4") ? 750 : 500;
    for (int i = 0; i < 8; i++) p->data_sd[i] = data_pins[i] - 8;
    p->scp_sd = PIN_SCP - 8;
    p->lp_sd = PIN_LP - 8;
    p->fp_sd = PIN_FP - 8;
    p->gpio = gpio;
    p->gpio_pins = pins;
    p->n_gpio_pins = 11;
}

static int run_smi(bool fb_source) {
    static const int need[11] = {PIN_UD0, PIN_UD1, PIN_UD2, PIN_UD3, PIN_LD0, PIN_LD1,
                                 PIN_LD2, PIN_LD3, PIN_SCP, PIN_LP,  PIN_FP};
    for (int i = 0; i < 11; i++)
        if (need[i] < 8 || need[i] > 23) {
            fprintf(stderr, "SMI engine: GPIO %d is outside 8-23, see pins.h (or --engine bitbang)\n",
                    need[i]);
            gpio_release();
            return 1;
        }

    struct smi_params p;
    fill_smi_params(&p);
    uint8_t *packed = malloc((size_t)half * clocks * cfg.frc);
    pack_all(packed);
    if (smi_open(&p, packed) || smi_start()) {
        smi_stop();
        gpio_release();
        return 1;
    }
    const struct smi_layout *l = smi_get_layout();
    double scp_mhz = 1000.0 / (l->tick_ns * cfg.smi_tpc);
    fprintf(stderr,
            "SMI: %dx%d @ %.1f Hz, tick %.0f ns, SCP %.2f MHz, %d ticks/line (shift uses %.0f%%), "
            "DMA %d. VEE %s. Ctrl-C to stop.\n",
            cfg.width, cfg.height, l->fps, l->tick_ns, scp_mhz, l->ticks_per_line,
            100.0 * (clocks * cfg.smi_tpc) / l->ticks_per_line, cfg.dma_chan,
            cfg.no_vee ? "disabled" : "enabled after warm-up");
    if (cfg.frc > 1) fprintf(stderr, "FRC: %d frames per image\n", cfg.frc);

    uint64_t start = now_ns(), last_stats = start;
    uint64_t vee_at = start + (uint64_t)(cfg.vee_delay_frames * 1e9 / l->fps);
    bool vee_on = false;
    unsigned swaps = 0, swap_fail = 0;
    while (!atomic_load(&stop_requested)) {
        bool inv_changed = poll_flag_files();
        if (fb_source || inv_changed) {
            if (fb_source) fb_render();
            pack_all(packed);
            if (smi_show(packed))
                swap_fail++;
            else
                swaps++;
        }
        unsigned restarts = smi_poll();
        uint64_t t = now_ns();
        if (!vee_on && t >= vee_at) {
            if (!cfg.no_vee) gpio[REG_SET] = BIT(PIN_VEE_EN);
            set_backlight(cfg.backlight);
            vee_on = true;
        }
        if (cfg.stats && t - last_stats >= 5000000000ull) {
            double real = smi_measure_fps(0.5);
            fprintf(stderr,
                    "SMI %.1f fps, measured %.2f (%.1f%%) | frame updates %u, failed %u | "
                    "SMI restarts %u\n",
                    l->fps, real, 100.0 * real / l->fps, swaps, swap_fail, restarts);
            if (real < l->fps * 0.99)
                fprintf(stderr, "  DMA can't keep up: lines are being stretched. Lower the "
                                "data rate (longer --smi-tick-ns or lower --fps)\n");
            swaps = swap_fail = 0;
            last_stats = t;
        }
        usleep(1000000 / (unsigned)cfg.conv_hz);
    }

    /* Backlight and VEE off first, keep scanning while VEE decays. */
    set_backlight(BL_OFF);
    gpio[REG_CLR] = BIT(PIN_VEE_EN);
    usleep(200000);
    smi_stop();
    gpio_release();
    free(packed);
    fprintf(stderr, "stopped\n");
    return 0;
}

int main(int argc, char **argv) {
    static const char *bl_names[] = {"off", "on", "high", NULL};
    static const struct option opts[] = {
        {"source", 1, 0, 's'},    {"size", 1, 0, 'S'},      {"fps", 1, 0, 'f'},
        {"slowdown", 1, 0, 'w'},  {"lp-width", 1, 0, 'l'},  {"fp-line", 1, 0, 'F'},
        {"lsb-first", 0, 0, 'L'}, {"invert", 0, 0, 'i'},
        {"backlight", 1, 0, 'b'}, {"no-vee", 0, 0, 'n'},    {"vee-delay", 1, 0, 'v'},
        {"cpu", 1, 0, 'c'},       {"rt", 0, 0, 'r'},        {"dither", 0, 0, 'd'},
        {"threshold", 1, 0, 't'}, {"fb-offset", 1, 0, 'o'}, {"fb-scale", 1, 0, 'x'},
        {"conv-hz", 1, 0, 'z'},   {"stats", 0, 0, 'T'},     {"help", 0, 0, 'h'},
        {"engine", 1, 0, 'E'},    {"smi-tick-ns", 1, 0, 'k'}, {"smi-clock-ticks", 1, 0, 'K'},
        {"smi-lp-ticks", 1, 0, 'P'}, {"dma-chan", 1, 0, 'D'}, {"invert-file", 1, 0, 'I'},
        {"dither-file", 1, 0, 'J'},   {"dither-edge", 1, 0, 'G'},
        {"dither-matrix", 1, 0, 'M'}, {"frc", 0, 0, 'R'},
        {0, 0, 0, 0}};
    static const char *engine_names[] = {"smi", "bitbang", NULL};
    int o;
    while ((o = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
        switch (o) {
        case 's': cfg.source = optarg; break;
        case 'S':
            if (sscanf(optarg, "%dx%d", &cfg.width, &cfg.height) != 2) return usage(), 2;
            break;
        case 'f': cfg.fps = atoi(optarg); break;
        case 'w': cfg.slowdown = atoi(optarg); break;
        case 'l': cfg.lp_width = atoi(optarg); break;
        case 'F': cfg.fp_line = atoi(optarg); break;
        case 'L': cfg.lsb_first = true; break;
        case 'i': cfg.invert = true; break;
        case 'b': cfg.backlight = parse_enum(optarg, bl_names); break;
        case 'n': cfg.no_vee = true; break;
        case 'v': cfg.vee_delay_frames = atoi(optarg); break;
        case 'c': cfg.cpu = atoi(optarg); break;
        case 'r': cfg.rt = true; break;
        case 'd': cfg.dither = true; break;
        case 't': cfg.threshold = atoi(optarg); break;
        case 'o':
            if (sscanf(optarg, "%d,%d", &cfg.fb_xoff, &cfg.fb_yoff) != 2) return usage(), 2;
            break;
        case 'x': cfg.fb_scale = atoi(optarg); break;
        case 'z': cfg.conv_hz = atoi(optarg); break;
        case 'T': cfg.stats = true; break;
        case 'E': cfg.engine = parse_enum(optarg, engine_names); break;
        case 'k': cfg.smi_tick_ns = atoi(optarg); break;
        case 'K': cfg.smi_tpc = atoi(optarg); break;
        case 'P': cfg.smi_lp_ticks = atoi(optarg); break;
        case 'D': cfg.dma_chan = atoi(optarg); break;
        case 'I': cfg.invert_file = optarg; break;
        case 'J': cfg.dither_file = optarg; break;
        case 'G': cfg.dither_edge = atoi(optarg); break;
        case 'M': cfg.dither_matrix = parse_enum(optarg, dither_mat_names); break;
        case 'R': cfg.frc = 4; break;
        default: usage(); return o == 'h' ? 0 : 2;
        }
    }
    if (cfg.width % 4 || cfg.height % 2 || cfg.width > MAX_W || cfg.height > MAX_H ||
        cfg.fps < 1 || cfg.slowdown < 1 || cfg.lp_width < 1 || cfg.fb_scale < 1 ||
        cfg.conv_hz < 1 || cfg.smi_tick_ns < 10 || cfg.smi_lp_ticks < 1 ||
        (cfg.smi_tpc != 2 && cfg.smi_tpc != 3)) {
        fprintf(stderr, "invalid option values\n");
        return 2;
    }
    if (cfg.frc > 1 && cfg.engine != ENGINE_SMI) {
        fprintf(stderr, "--frc needs the SMI engine\n");
        return 2;
    }
    invert_base = cfg.invert;
    dither_base = cfg.dither;
    poll_flag_files(); /* apply the flag files before the first frame */
    half = cfg.height / 2;
    clocks = cfg.width / 4;
    if (cfg.fp_line < 0 || cfg.fp_line >= half) {
        fprintf(stderr, "--fp-line must be 0..%d\n", half - 1);
        return 2;
    }
    if (cfg.cpu < 0 || cfg.cpu >= sysconf(_SC_NPROCESSORS_CONF)) cfg.cpu = 0;

    for (int f = 0; f < cfg.frc; f++) planes[f] = calloc((size_t)cfg.width * cfg.height, 1);
    img = planes[0];
    luma_buf = calloc((size_t)cfg.width * cfg.height, 1);
    for (int i = 0; i < 3; i++) frames[i] = calloc((size_t)half * clocks, 1);

    /* Prepare the first image before touching the hardware. */
    enum { SRC_STATIC, SRC_FB } kind = SRC_STATIC;
    if (!strncmp(cfg.source, "test:", 5)) {
        if (!render_test(cfg.source + 5)) {
            fprintf(stderr, "unknown pattern '%s'\n", cfg.source + 5);
            return 2;
        }
    } else if (!strncmp(cfg.source, "pbm:", 4)) {
        if (!load_pbm(cfg.source + 4)) return 1;
        sync_planes();
    } else if (!strcmp(cfg.source, "fb") || !strncmp(cfg.source, "fb:", 3)) {
        if (!fb_open(cfg.source[2] ? cfg.source + 3 : "/dev/fb0")) return 1;
        kind = SRC_FB;
        fb_render();
    } else {
        fprintf(stderr, "unknown source '%s'\n", cfg.source);
        return 2;
    }
    pack(frames[tb_writer]);
    tb_publish();

    if (mlockall(MCL_CURRENT | MCL_FUTURE)) perror("warning: mlockall");
    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    gpio_init();
    gpio[REG_SET] = BIT(PIN_LCD5V_EN); /* logic power first */
    usleep(20000);

    if (cfg.engine == ENGINE_SMI) return run_smi(kind == SRC_FB);

    pthread_t th;
    if (pthread_create(&th, NULL, scan_thread, NULL)) {
        perror("pthread_create");
        gpio_release();
        return 1;
    }
    /* Keep this thread (framebuffer copy, stats printing) off the scan core. */
    {
        cpu_set_t others;
        CPU_ZERO(&others);
        long n = sysconf(_SC_NPROCESSORS_CONF);
        for (int i = 0; i < n; i++)
            if (i != cfg.cpu) CPU_SET(i, &others);
        if (n > 1 && pthread_setaffinity_np(pthread_self(), sizeof others, &others))
            fprintf(stderr, "warning: could not move main thread off CPU %d\n", cfg.cpu);
    }
    fprintf(stderr, "scanning %dx%d @ %d Hz on CPU %d, VEE %s. Ctrl-C to stop.\n", cfg.width,
            cfg.height, cfg.fps, cfg.cpu, cfg.no_vee ? "disabled" : "enabled after warm-up");

    uint64_t last_stats = now_ns(), last_frames = 0;
    while (!atomic_load(&stop_requested)) {
        bool inv_changed = poll_flag_files();
        if (kind == SRC_FB || inv_changed) {
            if (kind == SRC_FB) fb_render();
            pack(frames[tb_writer]);
            tb_publish();
        }
        usleep(1000000 / (unsigned)cfg.conv_hz);
        if (cfg.stats && now_ns() - last_stats >= 5000000000ull) {
            uint64_t t = now_ns(), fr = atomic_load(&st_frames);
            double line_us = 1e6 / ((double)cfg.fps * half);
            double max_us = (double)atomic_exchange(&st_max_shift_ns, 0) / 1000.0;
            uint64_t lines = atomic_exchange(&st_lines, 0);
            double avg_us = lines ? (double)atomic_exchange(&st_sum_shift_ns, 0) / 1000.0 /
                                        (double)lines
                                  : 0.0;
            uint64_t late = atomic_exchange(&st_late_lines, 0);
            /* All counters below cover the last interval only. */
            fprintf(stderr,
                    "%.1f fps | shift avg %.1f max %.1f of %.1f us (avg %.0f%%) | "
                    "late lines %llu (1 in %llu), overruns %llu, max late %.1f us\n",
                    (double)(fr - last_frames) * 1e9 / (double)(t - last_stats), avg_us,
                    max_us, line_us, 100.0 * avg_us / line_us, (unsigned long long)late,
                    (unsigned long long)(late ? lines / late : 0),
                    (unsigned long long)atomic_exchange(&st_overruns, 0),
                    (double)atomic_exchange(&st_max_late_ns, 0) / 1000.0);
            last_stats = t;
            last_frames = fr;
        }
    }

    pthread_join(th, NULL); /* turns VEE off and keeps scanning ~200 ms */
    set_backlight(BL_OFF);
    gpio_release();
    fprintf(stderr, "stopped\n");
    return 0;
}
