/*
 * SMI + DMA panel engine.
 *
 * The SMI peripheral is used as a hardware-timed waveform generator: every
 * panel signal (8 data bits, SCP, LP, FP) is an SMI data bit, and SMI outputs
 * one 16-bit word ("tick") at a fixed rate. A whole frame of ticks lives in
 * GPU memory and a DMA channel loops over it forever, so refresh needs no CPU
 * and every line lasts exactly the same time.
 */
#ifndef T1K_SMI_H
#define T1K_SMI_H

#include <stdint.h>

struct smi_params {
    /* panel geometry */
    int half;   /* rows per half (lines per frame) */
    int clocks; /* SCP clocks per line */
    int fp_line;
    /* timing */
    int fps;
    int tick_ns;         /* requested tick length */
    int ticks_per_clock; /* 3: setup/high/hold (safe), 2: data changes on rising edge */
    int lp_ticks;        /* LP pulse width in ticks */
    int nframes;         /* frames per image, looped in turn (FRC greys); 0 or 1 = one */
    /* hardware */
    int dma_chan;
    double pll_mhz;     /* PLLD: 500 on Pi 1-3, 750 on Pi 4 */
    int data_sd[8];     /* SMI data bit for packed data bit i */
    int scp_sd, lp_sd, fp_sd;
    volatile uint32_t *gpio; /* mapped GPIO block, for switching pins to ALT1 */
    const int *gpio_pins;    /* the 11 GPIOs to hand to SMI */
    int n_gpio_pins;
};

/* Computed timing, filled by smi_layout(). */
struct smi_layout {
    int units_per_tick; /* SMI clock cycles per tick (setup + strobe + hold) */
    int divi;           /* SMI clock divider */
    double tick_ns;     /* actual tick length */
    int ticks_per_line; /* even */
    double fps;         /* actual frame rate */
    uint16_t lut[256];  /* packed data byte -> SMI word bits */
};

/* Pure helpers (no hardware access). */
int smi_layout(const struct smi_params *p, struct smi_layout *l, char *err, int errlen);
void smi_build(const struct smi_params *p, const struct smi_layout *l, const uint8_t *packed,
               uint16_t *wave);

/* Hardware. smi_open() maps registers, allocates GPU memory and builds the
 * first frame; smi_start() begins scanning; smi_show() swaps in a new frame
 * (returns 0 on success); smi_poll() restarts SMI if it stopped and returns
 * the number of restarts so far; smi_stop() stops scanning and frees all. */
int smi_open(const struct smi_params *p, const uint8_t *first_frame);
int smi_start(void);
int smi_show(const uint8_t *packed);
unsigned smi_poll(void);
/* smi_open() and smi_show() take nframes packed frames back to back. */
/* Busy-measures the real frame rate for about `seconds` by following the DMA.
 * Below the nominal rate means the DMA can't keep the SMI fed and lines are
 * being stretched (bus contention). */
double smi_measure_fps(double seconds);
void smi_stop(void);
const struct smi_layout *smi_get_layout(void);

#endif
