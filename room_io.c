/*
 * room_io.c - the smart room's pins: PIR on EXTI, relays, LEDs, the vacuum
 *
 * Nothing here is new - it is lesson 05 (GPIO, EXTI, NVIC) applied:
 *
 *   PIR    an INTERRUPT counts rising edges, so even a motion pulse shorter
 *          than one input period is never missed; the input task also reads
 *          the level.  The ISR only counts - the task decides (lesson 05).
 *   relays and LEDs   one BSRR store each: set or reset a pin in a single
 *          write, no read-modify-write, so the app task and the input task
 *          (which pulses STEP on port A) can never undo each other's pins.
 *   vacuum a stepper behind an A4988 driver: one rising edge on STEP = one
 *          1.8-degree step, DIR picks the way.  The input task sends one
 *          pulse per 10 ms run - 100 steps/s, half a turn a second.
 */
#include "stm32c031xx.h"
#include "gpio.h"
#include "room_io.h"

#define PIR_PIN    0u      /* PB0  */
#define LAMP_PIN   1u      /* PB1  */
#define AC_PIN     7u      /* PA7  */
#define STEP_PIN   8u      /* PA8  */
#define DIR_PIN    9u      /* PA9  */
#define VACLED_PIN 10u     /* PB10 */
#define ALARM_PIN  2u      /* PB2  */

#define EXTI_PORT_B 1u     /* EXTICR codes: A=0, B=1, C=2, D=3, F=5 */

/* One writer (the ISR), one reader (the input task): an aligned 32-bit
 * counter needs no lock (lesson 03, slide 7).  The reader keeps its own copy
 * of what it has seen and takes the difference. */
static volatile uint32_t pir_edges_isr;
static uint32_t          pir_edges_seen;

static void put(GPIO_TypeDef *port, uint32_t pin, uint8_t on)
{
    port->BSRR = on ? (1u << pin) : (1u << (pin + 16u));
}

void io_init(void)
{
    RCC->IOPENR |= RCC_IOPENR_GPIOAEN | RCC_IOPENR_GPIOBEN;   /* clocks FIRST */

    /* outputs, all off before they become outputs: no glitch at boot */
    put(GPIOB, LAMP_PIN, 0);   put(GPIOA, AC_PIN, 0);
    put(GPIOA, STEP_PIN, 0);   put(GPIOA, DIR_PIN, 0);
    put(GPIOB, VACLED_PIN, 0); put(GPIOB, ALARM_PIN, 0);
    pin_mode(GPIOB, LAMP_PIN, MODE_OUTPUT);
    pin_mode(GPIOA, AC_PIN, MODE_OUTPUT);
    pin_mode(GPIOA, STEP_PIN, MODE_OUTPUT);
    pin_mode(GPIOA, DIR_PIN, MODE_OUTPUT);
    pin_mode(GPIOB, VACLED_PIN, MODE_OUTPUT);
    pin_mode(GPIOB, ALARM_PIN, MODE_OUTPUT);

    /* PIR: a pin comes out of reset ANALOG (lesson 05), so input mode is
     * written, never assumed.  Pull-down: an unplugged sensor reads "nobody". */
    pin_mode(GPIOB, PIR_PIN, MODE_INPUT);
    pin_pull(GPIOB, PIR_PIN, PULL_DOWN);

    /* EXTI line 0 <- port B, rising edge = motion starts.  On the C0 the port
     * select is EXTI->EXTICR[], not SYSCFG (lesson 05, slide on EXTICR). */
    EXTI->EXTICR[0] = (EXTI->EXTICR[0] & ~0xFFu) | EXTI_PORT_B;
    EXTI->RTSR1 |= 1u << PIR_PIN;
    EXTI->RPR1   = 1u << PIR_PIN;               /* drop anything stale    */
    EXTI->IMR1  |= 1u << PIR_PIN;               /* unmask: let it reach NVIC */
    NVIC_SetPriority(EXTI0_1_IRQn, 2);
    NVIC_EnableIRQ(EXTI0_1_IRQn);
}

/* The name IS the connection: startup.c's weak alias in vector 21 is
 * replaced at link time by this strong definition (lesson 05). */
void EXTI0_1_IRQHandler(void)
{
    uint32_t mask = 1u << PIR_PIN;
    if (EXTI->RPR1 & mask) {
        EXTI->RPR1 = mask;                      /* write 1 to clear, or it fires forever */
        pir_edges_isr++;
    }
}

uint8_t io_pir(void) { return (uint8_t)pin_read(GPIOB, PIR_PIN); }

uint8_t io_pir_edges(void)
{
    uint32_t now = pir_edges_isr;               /* one aligned load: atomic */
    uint32_t d = now - pir_edges_seen;          /* wraps correctly          */
    pir_edges_seen = now;
    return (uint8_t)(d > 255u ? 255u : d);
}

uint32_t io_pir_total(void) { return pir_edges_isr; }

void io_write(const room_out_t *o)
{
    put(GPIOB, LAMP_PIN, o->lamp);
    put(GPIOA, AC_PIN, o->ac);
    put(GPIOA, DIR_PIN, o->vac_dir);
    put(GPIOB, VACLED_PIN, o->vac_led);
    put(GPIOB, ALARM_PIN, o->alarm_led);
}

void io_step(void)
{
    /* The A4988 wants STEP high for at least 1 us.  ~40 cycles of a volatile
     * loop at 48 MHz is comfortably more. */
    GPIOA->BSRR = 1u << STEP_PIN;
    for (volatile uint32_t i = 0; i < 16u; i++) { }
    GPIOA->BSRR = 1u << (STEP_PIN + 16u);
}
