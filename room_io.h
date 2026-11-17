/*
 * room_io.h - the smart room's own pins (everything the app board lacks)
 *
 *   PB0  input, pull-down, EXTI line 0   PIR motion sensor OUT (active high)
 *   PB1  output                          LAMP relay IN   (relay COM-NO closes = lamp on)
 *   PA7  output                          AC relay IN     (relay COM-NO closes = AC on)
 *   PA8  output                          vacuum: A4988 STEP (one rising edge = one step)
 *   PA9  output                          vacuum: A4988 DIR
 *   PB10 output                          vacuum LED (green)
 *   PB2  output                          alarm LED (red)
 *   PB13 / PB14                          TM1637 clock display CLK / DIO (tm1637.h)
 *
 * The app board's pins are pad.h's: PA4 = the gas sensor's AOUT (read as the
 * "knob"), PB4 = button A (lamp), PB5 = button B (vacuum), PA6 = buzzer,
 * PB8/PB9 = I2C OLED, PA2/PA3 = USART2, PA5 = LD4.
 *
 * Why the relay?  A microcontroller pin gives 3.3 V and a few mA; a lamp or an
 * air conditioner runs on 230 V AC and amps.  The pin drives the relay's coil
 * (through the module's transistor), and the relay's CONTACT switches the
 * mains - the two circuits never touch.  On a real AC unit the contact goes
 * in place of its thermostat call wire, or the AC's own power; a modern
 * split unit is driven instead by an IR LED replaying its remote's codes.
 */
#ifndef ROOM_IO_H
#define ROOM_IO_H

#include <stdint.h>
#include "app.h"

void    io_init(void);                 /* after pad_init(): clocks are on    */
uint8_t io_pir(void);                  /* PIR OUT level now, 1 = motion      */
uint8_t io_pir_edges(void);            /* rising edges since the last call   */
uint32_t io_pir_total(void);           /* all edges the ISR has counted      */
void    io_write(const room_out_t *o); /* relays, LEDs, motor direction      */
void    io_step(void);                 /* one STEP pulse to the A4988        */

#endif
