/*
 * oled_diff.h - send only the OLED pages whose PIXELS changed
 *
 * _lib/oled.c marks a page dirty when any pixel in it is written to a new
 * value - and oled_clear() writes every lit page to zero, so a dashboard that
 * clears and redraws every frame makes ALL its pages dirty, every frame:
 * 8 x 129 bytes = 1 KB, ~95 ms on Wokwi's ~100 kHz I2C - longer than the
 * display task's 50 ms period.  The task would never sleep, and the health
 * task below it would starve.
 *
 * This flush asks a different question: is the page DIFFERENT from what the
 * panel already shows?  It keeps a 32-bit hash per page (32 bytes of RAM,
 * not the 1 KB a copy would cost) and sends a page only when its hash moved.
 * A clock colon blinking costs one page; a still screen costs nothing.
 *
 * Call it INSTEAD of oled_flush(), under the bus lock.  Pure C apart from
 * i2c_write_read(), so the host test can count its bytes.
 */
#ifndef OLED_DIFF_H
#define OLED_DIFF_H

#include <stdint.h>

int      oled_diff_flush(void);     /* 0, or the I2C error (page retried next time) */
void     oled_diff_reset(void);     /* forget the hashes: next flush sends all     */
uint32_t oled_diff_bytes(void);     /* bytes put on the bus so far                 */
uint32_t oled_diff_pages(void);     /* pages sent so far                           */

#endif
