/*
 * SMI + DMA panel engine, see smi.h.
 *
 * Register layout follows the BCM2835 SMI as used by the Linux bcm2835-smi
 * driver and Jeremy Bentham's (iosoft.blog) SMI examples. The SMI block is not
 * in the public datasheet, so timings should be confirmed with a scope or the
 * test patterns.
 */
#define _GNU_SOURCE
#include "smi.h"

#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* ---------------------------------------------------------------- layout */

int smi_layout(const struct smi_params *p, struct smi_layout *l, char *err, int errlen) {
    if (p->ticks_per_clock != 2 && p->ticks_per_clock != 3) {
        snprintf(err, (size_t)errlen, "ticks per clock must be 2 or 3");
        return -1;
    }
    /* Smallest divider that keeps a tick within the SMI timing fields. */
    double clk_ns = 0;
    int divi, units = 0;
    for (divi = 1; divi < 4096; divi++) {
        clk_ns = 1000.0 * divi / p->pll_mhz;
        units = (int)(p->tick_ns / clk_ns + 0.5);
        if (units <= 200) break;
    }
    if (units < 3) units = 3;
    l->divi = divi;
    l->units_per_tick = units;
    l->tick_ns = units * clk_ns;

    int min_tpl = p->clocks * p->ticks_per_clock + p->lp_ticks + 3;
    double line_ns = 1e9 / ((double)p->fps * p->half);
    int tpl = (int)(line_ns / l->tick_ns + 0.5);
    if (tpl < min_tpl) {
        snprintf(err, (size_t)errlen,
                 "at %d fps a line lasts %.1f us, but shifting it takes %d ticks of %.0f ns "
                 "(%.1f us). Lower --fps or --smi-tick-ns.",
                 p->fps, line_ns / 1000, min_tpl, l->tick_ns, min_tpl * l->tick_ns / 1000);
        return -1;
    }
    tpl += tpl & 1; /* 16-bit transfers are packed in pairs */
    l->ticks_per_line = tpl;
    l->fps = 1e9 / ((double)tpl * l->tick_ns * p->half);

    for (int b = 0; b < 256; b++) {
        uint16_t v = 0;
        for (int i = 0; i < 8; i++)
            if (b & (1 << i)) v |= (uint16_t)(1u << p->data_sd[i]);
        l->lut[b] = v;
    }
    return 0;
}

/*
 * One line, in ticks:
 *   clock (3 ticks): [data] [data|SCP] [data]   setup, high, hold
 *   clock (2 ticks): [data|SCP] [data]          data changes on the rising edge
 *   then [FP?] [LP|FP?] x lp_ticks [FP?], then idle (all low) to the line length.
 * FP is only set on fp_line, around its LP pulse, like the bit-bang engine.
 */
void smi_build(const struct smi_params *p, const struct smi_layout *l, const uint8_t *packed,
               uint16_t *wave) {
    const uint16_t scp = (uint16_t)(1u << p->scp_sd), lp = (uint16_t)(1u << p->lp_sd),
                   fp = (uint16_t)(1u << p->fp_sd);
    const int tpl = l->ticks_per_line;
    memset(wave, 0, (size_t)tpl * p->half * sizeof *wave);
    for (int line = 0; line < p->half; line++) {
        uint16_t *w = wave + (size_t)line * tpl;
        const uint8_t *row = packed + (size_t)line * p->clocks;
        const uint16_t f = line == p->fp_line ? fp : 0;
        int k = 0;
        for (int c = 0; c < p->clocks; c++) {
            uint16_t d = l->lut[row[c]];
            if (p->ticks_per_clock == 3) {
                w[k++] = d;
                w[k++] = d | scp;
                w[k++] = d;
            } else {
                w[k++] = d | scp;
                w[k++] = d;
            }
        }
        w[k++] = f;
        for (int j = 0; j < p->lp_ticks; j++) w[k++] = lp | f;
        w[k++] = f;
    }
}

/* -------------------------------------------------------------- hardware */

#define BUS_PERIPH 0x7E000000u
#define DMA_OFS 0x007000u
#define CLK_OFS 0x101000u
#define SMI_OFS 0x600000u

/* SMI registers, as word indices */
#define SMI_CS 0
#define SMI_L 1
#define SMI_A 2
#define SMI_D 3
#define SMI_DSR0 4
#define SMI_DSW0 5
#define SMI_DMC 12
#define SMI_DCS 13
#define SMI_DCA 14

#define CS_ENABLE (1u << 0)
#define CS_DONE (1u << 1)
#define CS_ACTIVE (1u << 2)
#define CS_START (1u << 3)
#define CS_CLEAR (1u << 4)
#define CS_WRITE (1u << 5)
#define CS_SETERR (1u << 13)
#define CS_PXLDAT (1u << 14)

#define DSW_WIDTH_16 (1u << 30)
#define DMC_DMAEN (1u << 28)

/* Clock manager */
#define CM_SMI_CTL (0xB0 / 4)
#define CM_SMI_DIV (0xB4 / 4)
#define CM_PASSWD 0x5A000000u
#define CM_SRC_PLLD 6u
#define CM_ENAB (1u << 4)
#define CM_KILL (1u << 5)
#define CM_BUSY (1u << 7)

/* DMA channel registers, as word indices */
#define DMA_CS 0
#define DMA_CONBLK 1
#define DMA_SOURCE 3
#define DMA_DEBUG 8
#define DMA_ENABLE_WORD (0xFF0 / 4)

#define DMA_ACTIVE (1u << 0)
#define DMA_END (1u << 1)
#define DMA_INT (1u << 2)
#define DMA_ERROR (1u << 8)
#define DMA_PRIO(x) ((uint32_t)(x) << 16)
#define DMA_PANIC_PRIO(x) ((uint32_t)(x) << 20)
#define DMA_WAIT_WRITES (1u << 28)
#define DMA_RESET (1u << 31)

#define TI_WAIT_RESP (1u << 3)
#define TI_DEST_DREQ (1u << 6)
#define TI_SRC_INC (1u << 8)
#define TI_PERMAP(x) ((uint32_t)(x) << 16)
#define DREQ_SMI 4

#define CHUNK 32768u /* bytes per DMA control block (lite channels max 64K) */

/* VideoCore mailbox (GPU memory for DMA) */
#define MBOX_IOCTL _IOWR(100, 0, char *)
#define MEM_ALLOC 0x3000c
#define MEM_LOCK 0x3000d
#define MEM_UNLOCK 0x3000e
#define MEM_RELEASE 0x3000f
#define MEM_FLAGS 0xC /* direct + coherent: uncached */

struct cb {
    uint32_t ti, src, dst, len, stride, next, pad[2];
};

static struct {
    struct smi_params p;
    struct smi_layout l;
    volatile uint32_t *smi, *dmab, *dma, *clk;
    int mbox;
    uint32_t handle, bus;
    size_t size;
    uint8_t *virt;
    struct cb *cb[2];
    int ncb;
    uint16_t *wave[2], *scratch;
    size_t wave_bytes, packed_bytes; /* the whole set of nframes */
    size_t frame_bytes, frame_packed;  /* one frame */
    int nframes;
    uint8_t *last;
    int cur;
    unsigned restarts;
    bool dma_error_reported;
} S = {.mbox = -1};

static uint32_t be32(const uint8_t *b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

static uint32_t periph_base(void) {
    uint8_t b[12];
    size_t n = 0;
    FILE *f = fopen("/proc/device-tree/soc/ranges", "rb");
    if (f) {
        n = fread(b, 1, sizeof b, f);
        fclose(f);
    }
    if (n < 8) return 0x3F000000u; /* Pi 2/3 */
    uint32_t a = be32(b + 4);
    if (a == 0 && n >= 12) a = be32(b + 8); /* Pi 4 */
    return a;
}

static void *map_phys(uint32_t phys, size_t len) {
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/mem (the SMI engine needs root)");
        return NULL;
    }
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)phys);
    close(fd);
    if (p == MAP_FAILED) {
        perror("mmap /dev/mem");
        return NULL;
    }
    return p;
}

static uint32_t mbox_call(uint32_t tag, int n, const uint32_t *args) {
    uint32_t m[16] __attribute__((aligned(16))) = {0};
    int i = 0;
    m[i++] = 0; /* total size, filled below */
    m[i++] = 0; /* request */
    m[i++] = tag;
    m[i++] = (uint32_t)n * 4;
    m[i++] = (uint32_t)n * 4;
    for (int k = 0; k < n; k++) m[i++] = args[k];
    m[i++] = 0; /* end tag */
    m[0] = (uint32_t)i * 4;
    if (ioctl(S.mbox, MBOX_IOCTL, m) < 0) {
        perror("mailbox ioctl");
        return 0;
    }
    return m[5];
}

static inline uint32_t busof(const void *ptr) {
    return S.bus + (uint32_t)((const uint8_t *)ptr - S.virt);
}

static void fsel(int pin, int mode) {
    volatile uint32_t *g = S.p.gpio;
    int reg = pin / 10, sh = (pin % 10) * 3;
    g[reg] = (g[reg] & ~(7u << sh)) | ((uint32_t)mode << sh);
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static bool wait_clock(bool busy) {
    uint64_t end = now_ns() + 10000000ull;
    while (((S.clk[CM_SMI_CTL] & CM_BUSY) != 0) != busy)
        if (now_ns() > end) return false;
    return true;
}

const struct smi_layout *smi_get_layout(void) { return &S.l; }

/* Waveforms for all nframes frames, back to back, into S.scratch. */
static void build_set(const uint8_t *packed) {
    for (int f = 0; f < S.nframes; f++)
        smi_build(&S.p, &S.l, packed + f * S.frame_packed,
                  (uint16_t *)((uint8_t *)S.scratch + f * S.frame_bytes));
}

int smi_open(const struct smi_params *p, const uint8_t *first) {
    char err[256];
    S.p = *p;
    if (smi_layout(p, &S.l, err, sizeof err)) {
        fprintf(stderr, "%s\n", err);
        return -1;
    }
    if (p->dma_chan < 0 || p->dma_chan > 14) {
        fprintf(stderr, "--dma-chan must be 0..14\n");
        return -1;
    }

    uint32_t base = periph_base();
    S.smi = map_phys(base + SMI_OFS, 4096);
    S.dmab = map_phys(base + DMA_OFS, 4096);
    S.clk = map_phys(base + CLK_OFS, 4096);
    if (!S.smi || !S.dmab || !S.clk) return -1;
    S.dma = S.dmab + (size_t)p->dma_chan * 0x100 / 4;

    S.nframes = p->nframes > 1 ? p->nframes : 1;
    S.frame_bytes = (size_t)S.l.ticks_per_line * p->half * sizeof(uint16_t);
    S.frame_packed = (size_t)p->half * p->clocks;
    S.wave_bytes = S.frame_bytes * S.nframes;
    S.packed_bytes = S.frame_packed * S.nframes;
    S.ncb = (int)((S.wave_bytes + CHUNK - 1) / CHUNK);
    size_t cb_bytes = (2 * (size_t)S.ncb * sizeof(struct cb) + 63) & ~(size_t)63;
    S.size = (cb_bytes + 2 * S.wave_bytes + 4095) & ~(size_t)4095;

    S.mbox = open("/dev/vcio", 0);
    if (S.mbox < 0) {
        perror("open /dev/vcio");
        return -1;
    }
    uint32_t a[3] = {(uint32_t)S.size, 4096, MEM_FLAGS};
    S.handle = mbox_call(MEM_ALLOC, 3, a);
    if (!S.handle) {
        fprintf(stderr, "GPU memory allocation of %zu bytes failed\n", S.size);
        return -1;
    }
    S.bus = mbox_call(MEM_LOCK, 1, &S.handle);
    if (!S.bus) {
        fprintf(stderr, "GPU memory lock failed\n");
        return -1;
    }
    S.virt = map_phys(S.bus & ~0xC0000000u, S.size);
    if (!S.virt) return -1;

    S.cb[0] = (struct cb *)S.virt;
    S.cb[1] = S.cb[0] + S.ncb;
    S.wave[0] = (uint16_t *)(S.virt + cb_bytes);
    S.wave[1] = (uint16_t *)((uint8_t *)S.wave[0] + S.wave_bytes);
    S.scratch = malloc(S.wave_bytes);
    S.last = malloc(S.packed_bytes);
    if (!S.scratch || !S.last) return -1;

    /* Two chains of control blocks, each looping onto itself. */
    const uint32_t ti = TI_WAIT_RESP | TI_DEST_DREQ | TI_SRC_INC | TI_PERMAP(DREQ_SMI);
    for (int f = 0; f < 2; f++)
        for (int i = 0; i < S.ncb; i++) {
            size_t off = (size_t)i * CHUNK;
            struct cb c = {
                .ti = ti,
                .src = busof((uint8_t *)S.wave[f] + off),
                .dst = BUS_PERIPH + SMI_OFS + SMI_D * 4,
                .len = (uint32_t)(S.wave_bytes - off < CHUNK ? S.wave_bytes - off : CHUNK),
                .next = busof(&S.cb[f][(i + 1) % S.ncb]),
            };
            S.cb[f][i] = c;
        }

    build_set(first);
    memcpy(S.wave[0], S.scratch, S.wave_bytes);
    memcpy(S.wave[1], S.scratch, S.wave_bytes);
    memcpy(S.last, first, S.packed_bytes);
    S.cur = 0;
    __sync_synchronize();
    return 0;
}

static void smi_kick(void) {
    S.smi[SMI_L] = 0xFFFFFFFEu; /* as long as possible; smi_poll restarts it */
    S.smi[SMI_CS] = CS_ENABLE | CS_PXLDAT | CS_WRITE | CS_START;
}

int smi_start(void) {
    /* Reset our DMA channel (also stops a run left over from a crash). */
    S.dmab[DMA_ENABLE_WORD] |= 1u << S.p.dma_chan;
    S.dma[DMA_CS] = DMA_RESET;
    usleep(100);
    S.dma[DMA_CS] = DMA_INT | DMA_END;
    S.dma[DMA_DEBUG] = 7;

    /* SMI off while it is configured. */
    S.smi[SMI_CS] = 0;
    S.smi[SMI_L] = 0;
    S.smi[SMI_A] = 0;
    S.smi[SMI_DSR0] = 0;
    S.smi[SMI_DSW0] = 0;
    S.smi[SMI_DCS] = 0;
    S.smi[SMI_DCA] = 0;

    /* SMI clock = PLLD / divi. */
    S.clk[CM_SMI_CTL] = CM_PASSWD | CM_KILL;
    usleep(10);
    if (!wait_clock(false)) fprintf(stderr, "warning: SMI clock did not stop\n");
    S.clk[CM_SMI_DIV] = CM_PASSWD | ((uint32_t)S.l.divi << 12);
    usleep(10);
    S.clk[CM_SMI_CTL] = CM_PASSWD | CM_SRC_PLLD | CM_ENAB;
    usleep(10);
    if (!wait_clock(true)) {
        fprintf(stderr, "SMI clock did not start\n");
        return -1;
    }
    usleep(100);

    /* One tick = setup + strobe + hold SMI clocks. The strobe pin (GPIO 7)
     * is not used: SCP is an ordinary data bit. */
    uint32_t u = (uint32_t)S.l.units_per_tick;
    uint32_t setup = u / 4 ? u / 4 : 1, hold = u / 4 ? u / 4 : 1, strobe = u - setup - hold;
    if (S.smi[SMI_CS] & CS_SETERR) S.smi[SMI_CS] = CS_SETERR;
    S.smi[SMI_DSW0] = DSW_WIDTH_16 | setup << 24 | hold << 16 | strobe;
    S.smi[SMI_DMC] = DMC_DMAEN | 8u << 18 | 8u << 12 | 2u << 6 | 2u;

    for (int i = 0; i < S.p.n_gpio_pins; i++) fsel(S.p.gpio_pins[i], 5); /* ALT1 */

    S.smi[SMI_CS] = CS_ENABLE | CS_CLEAR | CS_PXLDAT | CS_WRITE;
    S.dma[DMA_CONBLK] = busof(&S.cb[0][0]);
    S.dma[DMA_CS] = DMA_WAIT_WRITES | DMA_PANIC_PRIO(15) | DMA_PRIO(15) | DMA_ACTIVE;
    smi_kick();

    /* Check the DMA is actually moving through the frame. */
    uint32_t first = S.dma[DMA_CONBLK];
    uint64_t end = now_ns() + 200000000ull;
    while (S.dma[DMA_CONBLK] == first && now_ns() < end) usleep(1000);
    if (S.dma[DMA_CS] & DMA_ERROR) {
        fprintf(stderr, "DMA error (debug 0x%x); try another --dma-chan\n", S.dma[DMA_DEBUG]);
        return -1;
    }
    if (S.ncb > 1 && S.dma[DMA_CONBLK] == first) {
        fprintf(stderr, "DMA is not advancing (SMI CS 0x%08x, DMA CS 0x%08x)\n", S.smi[SMI_CS],
                S.dma[DMA_CS]);
        return -1;
    }
    return 0;
}

int smi_show(const uint8_t *packed) {
    if (!memcmp(packed, S.last, S.packed_bytes)) return 0; /* unchanged */
    int nxt = 1 - S.cur;
    build_set(packed);
    memcpy(S.wave[nxt], S.scratch, S.wave_bytes);
    __sync_synchronize();

    /* Point the end of the current chain at the new one, then wait until the
     * DMA has moved over (it may finish one more pass of the old frame). */
    S.cb[S.cur][S.ncb - 1].next = busof(&S.cb[nxt][0]);
    __sync_synchronize();
    uint32_t lo = busof(&S.cb[nxt][0]), hi = lo + (uint32_t)(S.ncb * sizeof(struct cb));
    uint64_t end = now_ns() + (uint64_t)(4e9 / S.l.fps);
    for (;;) {
        uint32_t a = S.dma[DMA_CONBLK];
        if (a >= lo && a < hi) break;
        if (now_ns() > end) {
            S.cb[S.cur][S.ncb - 1].next = busof(&S.cb[S.cur][0]);
            __sync_synchronize();
            fprintf(stderr, "warning: frame swap timed out (DMA at 0x%08x)\n", a);
            return -1;
        }
        usleep(500);
    }
    S.cb[S.cur][S.ncb - 1].next = busof(&S.cb[S.cur][0]);
    __sync_synchronize();
    S.cur = nxt;
    memcpy(S.last, packed, S.packed_bytes);
    return 0;
}

/* Where the DMA is in the frame it is sending, in bytes, or -1. */
static long frame_pos(void) {
    uint32_t s = S.dma[DMA_SOURCE];
    for (int f = 0; f < 2; f++) {
        uint32_t b = busof(S.wave[f]);
        if (s >= b && s - b < S.wave_bytes) return (long)(s - b);
    }
    return -1;
}

double smi_measure_fps(double seconds) {
    uint64_t t0 = now_ns(), end = t0 + (uint64_t)(seconds * 1e9), t = t0;
    long first = -1, prev = -1, pos = -1;
    unsigned wraps = 0;
    while (t < end) {
        pos = frame_pos();
        t = now_ns();
        if (pos < 0) continue;
        if (first < 0) {
            first = prev = pos;
            t0 = t;
            continue;
        }
        if (pos < prev - (long)S.wave_bytes / 2) wraps++; /* went round */
        prev = pos;
    }
    if (first < 0 || t <= t0) return 0;
    double frames = ((double)wraps * S.wave_bytes + (double)(prev - first)) / (double)S.frame_bytes;
    return frames * 1e9 / (double)(t - t0);
}

unsigned smi_poll(void) {
    if (S.smi[SMI_CS] & CS_DONE) { /* ran out of transfer count */
        S.smi[SMI_CS] = CS_ENABLE | CS_PXLDAT | CS_WRITE | CS_DONE;
        smi_kick();
        S.restarts++;
    }
    if ((S.dma[DMA_CS] & DMA_ERROR) && !S.dma_error_reported) {
        fprintf(stderr, "DMA error (debug 0x%x)\n", S.dma[DMA_DEBUG]);
        S.dma_error_reported = true;
    }
    return S.restarts;
}

void smi_stop(void) {
    if (S.smi) S.smi[SMI_CS] = 0;
    if (S.dma) {
        S.dma[DMA_CS] = DMA_RESET;
        usleep(100);
    }
    if (S.p.gpio) {
        uint32_t m = 0;
        for (int i = 0; i < S.p.n_gpio_pins; i++) m |= 1u << S.p.gpio_pins[i];
        S.p.gpio[10] = m; /* GPCLR0: outputs low before leaving ALT1 */
        for (int i = 0; i < S.p.n_gpio_pins; i++) fsel(S.p.gpio_pins[i], 1);
    }
    if (S.virt) munmap(S.virt, S.size);
    if (S.handle && S.mbox >= 0) {
        mbox_call(MEM_UNLOCK, 1, &S.handle);
        mbox_call(MEM_RELEASE, 1, &S.handle);
    }
    if (S.mbox >= 0) close(S.mbox);
    free(S.scratch);
    free(S.last);
    S.virt = NULL;
    S.handle = 0;
    S.mbox = -1;
    S.scratch = NULL;
    S.last = NULL;
}
