/*
 * tm1637.h - 4-digit 7-segment clock display, TM1637, on two GPIO pins
 *
 *   PB13  CLK      PB14  DIO
 *
 * The TM1637 speaks a two-wire protocol that LOOKS like I2C (a clock, a data
 * line, START and STOP, a 9th clock for the ACK) but is not: no address, and
 * bytes go LEAST significant bit first.  So it cannot hang on I2C1 beside the
 * OLED - it gets its own two pins and is bit-banged (lesson 12, slide 3b's
 * I2C bit picture, by hand).
 */
#ifndef TM1637_H
#define TM1637_H

#include <stdint.h>

void tm1637_init(void);

/* Shows HH:MM with the colon on or off.  Sends nothing if the picture has
 * not changed since the last call, so it is cheap to call at 20 Hz.
 * Returns 1 if it sent, 0 if not. */
int  tm1637_show(uint8_t hh, uint8_t mm, uint8_t colon);

uint32_t tm1637_acks_missing(void);   /* ACK bits that came back high */

#endif
