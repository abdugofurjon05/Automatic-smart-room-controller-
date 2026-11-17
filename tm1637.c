/*
 * tm1637.c - the clock display, bit-banged on PB13 (CLK) / PB14 (DIO)
 *
 * One frame on the wire, three commands:
 *
 *   START  0x40               STOP    data command: write, address auto-increment
 *   START  0xC0 d0 d1 d2 d3   STOP    address 0, then the four digits' segments
 *   START  0x88 | 7           STOP    display ON, brightness 7 of 7
 *
 * Every byte goes LSB first, eight clocks, then a NINTH clock during which
 * the chip pulls DIO low to acknowledge.  START is DIO falling while CLK is
 * high; STOP is DIO rising while CLK is high - the same conditions as I2C.
 *
 * CLK is ours alone: push-pull.  DIO is shared for one clock in nine, so we
 * drive it push-pull for the data bits and RELEASE it (input, pull-up) for
 * the ACK clock - two drivers must never fight over one wire.
 */
#include "stm32c031xx.h"
#include "gpio.h"
#include "tm1637.h"

#define CLK_PIN 13u
#define DIO_PIN 14u

/* Segment patterns, bit 0 = segment a ... bit 6 = g; bit 7 = the colon
 * (on digit 1, the second one, on Wokwi's "colon" module). */
static const uint8_t SEG[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};

static uint16_t last = 0xFFFFu;        /* the picture on the display now */
static uint32_t nacks;

static void dly(void) { for (volatile uint32_t i = 0; i < 24u; i++) { } }   /* a few us */

static void clk(uint8_t v) { GPIOB->BSRR = v ? (1u << CLK_PIN) : (1u << (CLK_PIN + 16u)); }
static void dio(uint8_t v) { GPIOB->BSRR = v ? (1u << DIO_PIN) : (1u << (DIO_PIN + 16u)); }

static void start(void)
{
    dio(1); clk(1); dly();
    dio(0); dly();                     /* DIO falls while CLK is high: START */
    clk(0); dly();
}

static void stop(void)
{
    clk(0); dio(0); dly();
    clk(1); dly();
    dio(1); dly();                     /* DIO rises while CLK is high: STOP  */
}

static void write_byte(uint8_t b)
{
    for (int i = 0; i < 8; i++) {      /* LSB first - NOT like I2C            */
        clk(0);
        dio((uint8_t)(b & 1u));
        dly();
        clk(1);                        /* the chip samples on this rising edge */
        dly();
        b >>= 1;
    }
    /* the ninth clock: let go of DIO and see whether the chip pulls it low */
    clk(0);
    pin_mode(GPIOB, DIO_PIN, MODE_INPUT);
    dly();
    clk(1);
    dly();
    if (pin_read(GPIOB, DIO_PIN)) { nacks++; }
    clk(0);
    dio(0);                            /* ODR low first, then drive it        */
    pin_mode(GPIOB, DIO_PIN, MODE_OUTPUT);
    dly();
}

void tm1637_init(void)
{
    RCC->IOPENR |= RCC_IOPENR_GPIOBEN;
    clk(1); dio(1);                    /* idle high, set before driving       */
    pin_pull(GPIOB, DIO_PIN, PULL_UP); /* holds DIO high while it is released */
    pin_mode(GPIOB, CLK_PIN, MODE_OUTPUT);
    pin_mode(GPIOB, DIO_PIN, MODE_OUTPUT);
    last = 0xFFFFu;
}

int tm1637_show(uint8_t hh, uint8_t mm, uint8_t colon)
{
    uint16_t pic = (uint16_t)((hh * 100u + mm) * 2u + (colon ? 1u : 0u));
    if (pic == last) { return 0; }
    last = pic;

    uint8_t d[4] = {SEG[hh / 10u % 10u], SEG[hh % 10u], SEG[mm / 10u % 10u], SEG[mm % 10u]};
    if (colon) { d[1] |= 0x80u; }

    start(); write_byte(0x40); stop();
    start(); write_byte(0xC0);
    for (int i = 0; i < 4; i++) { write_byte(d[i]); }
    stop();
    start(); write_byte(0x88u | 7u); stop();
    return 1;
}

uint32_t tm1637_acks_missing(void) { return nacks; }
