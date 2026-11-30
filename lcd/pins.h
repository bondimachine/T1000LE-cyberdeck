/*
 * Raspberry Pi GPIO assignment for the T1000LE LCD (connector PJ7).
 *
 * All pins must be in GPIO bank 0 (0..31) so a single SET/CLR register write
 * can change several at once. Physical header pin numbers are in comments.
 *
 * Signals are wired directly at 3.3V; if the panel misreads them, buffer the
 * clocks (SCP/LP/FP) with a 74AHCT125 on the switched LCD 5V, see README.md.
 *
 * SMI engine: the 8 data lines plus SCP, LP and FP must all be on GPIO 8-23
 * (SMI data bits SD0-SD15), in any order. Only those 11 pins are handed to
 * SMI; the enables below stay ordinary GPIO even when they sit in that range.
 * SPI0 (GPIO 8-11) and the serial console (GPIO 14/15) must be disabled.
 */
#ifndef T1K_PINS_H
#define T1K_PINS_H

/* Data bus: upper half of the panel (UDx) and lower half (LDx). */
#define PIN_UD0 16 /* header 36 -> PJ7-11 */
#define PIN_UD1 17 /* header 11 -> PJ7-12 */
#define PIN_UD2 18 /* header 12 -> PJ7-13 */
#define PIN_UD3 19 /* header 35 -> PJ7-14 */
#define PIN_LD0 20 /* header 38 -> PJ7-18 */
#define PIN_LD1 21 /* header 40 -> PJ7-19 */
#define PIN_LD2 22 /* header 15 -> PJ7-20 */
#define PIN_LD3 23 /* header 16 -> PJ7-21 */

/* Timing. */
#define PIN_SCP 8  /* header 24 -> PJ7-9  shift clock      (was GPIO 24) */
#define PIN_LP 9   /* header 21 -> PJ7-8  line latch pulse (was GPIO 25) */
#define PIN_FP 10  /* header 19 -> PJ7-7  frame pulse      (was GPIO 26) */
/* Enable for the backlight power switch (active high). The switch feeds
 * PJ7-1 (PVBL, the backlight supply). Never wire this pin to PJ7-1 directly. */
#define PIN_PVBL 27 /* header 13 */

/* Other backlight line (":000" suffix = active low); exact role unconfirmed.
 * PJ7-4, listed as CBLHI, is ground on the panel side: leave it unconnected
 * (or tie it to GND), never to a GPIO. */
#define PIN_CBLON 5 /* header 29 -> PJ7-3 */
#define CBL_ACTIVE_LOW 1

/* Power switches on our adapter board (active high). */
#define PIN_VEE_EN 12   /* header 32: enables the negative VEE supply -> PJ7-16 */
#define PIN_LCD5V_EN 13 /* header 33: enables switched 5V           -> PJ7-15 */

#endif
