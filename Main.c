/*
 * Main.c - SMART ROOM CONTROLLER (Track D), built on the lesson 19 template
 *          ST Nucleo-C031C6, STM32C031C6, Cortex-M0+ at 48 MHz
 *
 * An automatic room: the lamp follows people (PIR), the air conditioner
 * follows the air (MQ-2 gas sensor, with hysteresis), and a vacuum robot
 * cleans at the time you set - but only in an empty room, and it stops the
 * moment anyone moves.  The rules are app.c (pure C, host-tested); this file
 * is the platform: tasks, pins, locks, watchdog.
 *
 *   task      rate     prio  does                                       beats?
 *   input     100 Hz    5    PIR, buttons, air ADC; buzzer; vacuum STEP   yes
 *   app        50 Hz    4    app_step(): the room's rules; relays, LEDs   yes
 *   telem      10 Hz    3    $ROOM/$CFG frames, events, $SYS once a sec   yes
 *   display    20 Hz    2    OLED dashboard over I2C, TM1637 clock        yes
 *   health      4 Hz    1    refresh the watchdog if ALL beat; LD4        -
 *   shell     on input  1    room commands + stats, health, hang, spin    -
 *   idle      always    0    (the kernel's)
 *
 * Shared data and who protects it:
 *   room inputs input -> app       2-line critical section, sticky edges
 *   vac_run     app -> input       one byte, one writer (app)
 *   sound       app -> input       one-slot mailbox; input owns TIM3
 *   room state  app, display, telem, shell   app_lock (a mutex)
 *   I2C1        display, shell     bus_lock
 *   the UART    everyone           print_lock, whole lines
 *   relay/LED pins  app only;  STEP pin  input only;  BSRR: no RMW, no race
 *
 * Build:     build.bat
 * Simulate:  VS Code: F1 -> "Wokwi: Select Config File" -> this folder's
 *            wokwi.toml, then "Wokwi: Start Simulator".  Or simulate.bat.
 * Host:      host\run.bat       (tests app.c and health.c on the PC)
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "stm32c031xx.h"
#include "gpio.h"
#include "os.h"
#include "uart.h"
#include "proto.h"
#include "i2c.h"
#include "oled.h"
#include "adc.h"
#include "pad.h"
#include "beep.h"
#include "kbd.h"
#include "mirror.h"
#include "wdog.h"
#include "health.h"
#include "prof.h"
#include "app.h"
#include "room_io.h"
#include "tm1637.h"
#include "oled_diff.h"
#include "sys.h"

#define BAUD            115200u
#define LED_PIN         5u          /* PA5 = LD4: blinks while the watchdog is fed */

/* ---- THE TABLE.  Rates in ms, priorities (higher = more urgent). -------- */
#define INPUT_MS        10u
#define TEL_MS          100u
#define DISPLAY_MS      50u
#define HEALTH_MS       250u        /* 4 refreshes per 1000 ms IWDG timeout   */
#define FORCE_AFTER_MS  1500u       /* hardware should have reset by now      */

enum { PRIO_SHELL = 1, PRIO_HEALTH = 1, PRIO_DISPLAY = 2, PRIO_TEL = 3,
       PRIO_APP = 4, PRIO_INPUT = 5 };

#define STACK(name, words) static uint32_t name[words] __attribute__((aligned(8)))
/* Stack sizes in 32-bit words.  A task that prints needs ~650 bytes for
 * printf alone.  Check the high-water marks with `stats`. */
#define W_INPUT   160u
#define W_APP     224u
#define W_TEL     288u
#define W_DISP    224u
#define W_HEALTH  256u
#define W_SHELL   320u
STACK(stk_input, W_INPUT);  STACK(stk_app, W_APP);        STACK(stk_tel, W_TEL);
STACK(stk_disp, W_DISP);    STACK(stk_health, W_HEALTH);  STACK(stk_shell, W_SHELL);

/* ---- shared state (declared in sys.h) ------------------------------------ */
os_mutex_t print_lock, bus_lock, app_lock, kbd_lock, mirror_lock;
health_t   health;
prof_t     prof[T_WATCHED] = {
    [T_INPUT]   = { .name = "input",   .period_ms = INPUT_MS },
    [T_APP]     = { .name = "app",     .period_ms = APP_PERIOD_MS },
    [T_DISPLAY] = { .name = "display", .period_ms = DISPLAY_MS },
    [T_TEL]     = { .name = "telem",   .period_ms = TEL_MS },
};
volatile uint32_t fault_hang, fault_spin, i2c_errors;
uint8_t           oled_ok;
uint32_t          boot_flags;
kbd_t             kbd;
volatile uint8_t  tel_quiet;

/* room inputs: written by input, consumed by app */
static room_in_t shared_in;

/* the vacuum motor: app decides, input steps.  One byte, one writer. */
static volatile uint8_t vac_run;

/* sound: a one-slot mailbox, app -> input.  The newest request wins. */
static volatile uint16_t snd_hz, snd_ms;
static volatile uint8_t  snd_req;

/* The gas sensor's clean-air baseline (see air_index()).  input writes
 * air_base/air_raw; the shell only REQUESTS a new calibration (air_recal). */
volatile uint8_t  air_recal = 1;         /* 1 at boot: calibrate first      */
volatile int16_t  air_base  = -1;        /* clean-air reading, 0..1000      */
volatile int16_t  air_raw   = 0;         /* the latest raw reading          */

/* ============================================================================
 *  Printing: whole lines, and checksummed frames (lessons 08 and 09)
 * ============================================================================ */
void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    os_mutex_lock(&print_lock);
    vprintf(fmt, ap);
    os_mutex_unlock(&print_lock);
    va_end(ap);
}

void send_body(const char *body, int len)
{
    if (len <= 0) { return; }
    say("$%s*%02X\n", body, (unsigned)proto_checksum(body, (size_t)len));
}

int _write(int fd, const char *buf, int len);           /* uart.c */

void send_raw(const char *buf, size_t len)
{
    os_mutex_lock(&print_lock);
    _write(1, buf, (int)len);
    os_mutex_unlock(&print_lock);
}

/* ============================================================================
 *  The platform half of app.h
 * ============================================================================ */
void app_sound(uint32_t hz, uint32_t ms)
{
    snd_hz  = (uint16_t)(hz > 20000u ? 20000u : hz);
    snd_ms  = (uint16_t)(ms > 2000u ? 2000u : ms);
    snd_req = 1;                     /* last: input sees hz and ms complete */
}

/* ============================================================================
 *  Fault injection - the shell's `hang` and `spin` set these bits.
 * ============================================================================ */
static void fault_point(uint32_t t)
{
    if (fault_spin & (1u << t)) { for (;;) { } }           /* starves the lower */
    if (fault_hang & (1u << t)) { for (;;) { os_delay(1000); } }  /* stuck alone */
}

/* ============================================================================
 *  The air index.  An MQ-2 is a RELATIVE sensor: its datasheet has you
 *  measure R0 in clean air and judge every later reading against it.  The
 *  same here: the first half second after boot (or `aq cal`) is clean air,
 *  and the index is how far the reading has climbed from there towards the
 *  top of the ADC's range, 0..1000.  Wokwi's sensor reads ~885 of 1000 at its
 *  default 400 ppm - without this, the room would start in an alarm.
 * ============================================================================ */
#define CAL_SAMPLES 50                    /* 0.5 s at 100 Hz                 */

static int16_t air_index(int16_t raw)
{
    static int32_t sum;
    static int16_t n;
    if (air_recal) { air_recal = 0; sum = 0; n = 0; air_base = -1; }
    if (air_base < 0) {                   /* calibrating: report clean air   */
        sum += raw;
        if (++n >= CAL_SAMPLES) {
            int32_t b = sum / CAL_SAMPLES;
            air_base = (int16_t)(b > 940 ? 0 : b);   /* no headroom: use raw */
        }
        return 0;
    }
    int32_t room = 1000 - air_base;
    int32_t v = ((int32_t)raw - air_base) * 1000 / room;
    return (int16_t)(v < 0 ? 0 : v > 1000 ? 1000 : v);
}

/* ============================================================================
 *  input - 100 Hz.  The only task that reads the sensors and buttons, and the
 *  only one that touches TIM3 (buzzer) and the STEP pin.
 * ============================================================================ */
static void task_input(void *arg)
{
    (void)arg;
    uint32_t last = os_ticks();
    for (;;) {
        os_delay_until(&last, INPUT_MS);
        prof_begin(&prof[T_INPUT], last, os_ticks());
        fault_point(T_INPUT);

        /* the app board: buttons A/B debounced, the gas sensor on PA4 read as
         * the "knob" (0..1000) - and the station's keys folded in on top */
        pad_t p;
        pad_read(&p);
        int16_t sensor = p.knob;                 /* the gas sensor, before the keys */
        os_mutex_lock(&kbd_lock);
        kbd_apply(&kbd, &p, os_ticks());
        os_mutex_unlock(&kbd_lock);

        room_in_t in;
        in.motion    = (uint8_t)(io_pir() || (p.down & PAD_SEL));   /* PIR, or station `s` */
        in.pir_edges = io_pir_edges();
        air_raw      = sensor;
        if (!p.adc_ok)            { in.aq_raw = -1; }               /* fault: AC fail-safe */
        else if (p.knob != sensor) { in.aq_raw = p.knob; }          /* station keys 1-5    */
        else                      { in.aq_raw = air_index(sensor); }
        in.pressed   = (uint8_t)(((p.pressed & PAD_A) ? IN_LAMP_BTN : 0u) |
                                 ((p.pressed & PAD_B) ? IN_VAC_BTN : 0u));

        /* STICKY.  Input runs twice per app step: anything seen on the first
         * run must survive the second.  Edges and motion accumulate until the
         * app takes them; the air reading is a level, simply replaced. */
        __disable_irq();
        in.pressed |= shared_in.pressed;
        in.motion  |= shared_in.motion;
        uint32_t e = (uint32_t)in.pir_edges + shared_in.pir_edges;
        in.pir_edges = (uint8_t)(e > 255u ? 255u : e);
        shared_in = in;
        __enable_irq();

        if (vac_run) { io_step(); }              /* 100 steps/s: the brush turns */

        uint32_t now = os_ticks();
        if (snd_req) { snd_req = 0; beep(snd_hz, snd_ms, now); }
        beep_poll(now);

        prof_end(&prof[T_INPUT]);
        health_beat(&health, T_INPUT);
    }
}

/* ============================================================================
 *  app - 50 Hz.  The room's rules, then the outputs to the pins.
 * ============================================================================ */
static void task_app(void *arg)
{
    (void)arg;
    uint32_t last = os_ticks();
    for (;;) {
        os_delay_until(&last, APP_PERIOD_MS);
        prof_begin(&prof[T_APP], last, os_ticks());
        fault_point(T_APP);

        room_in_t in;
        __disable_irq();                         /* take the inputs ...       */
        in = shared_in;
        shared_in.pressed = 0;                   /* ... and the sticky parts  */
        shared_in.pir_edges = 0;
        shared_in.motion = 0;
        __enable_irq();

        room_out_t out;
        os_mutex_lock(&app_lock);
        app_step(APP_PERIOD_MS, &in);            /* fixed dt: deterministic   */
        app_outputs(&out);
        os_mutex_unlock(&app_lock);

        io_write(&out);                          /* relays, LEDs, DIR         */
        vac_run = out.vac;

        prof_end(&prof[T_APP]);
        health_beat(&health, T_APP);
    }
}

/* ============================================================================
 *  display - 20 Hz, low priority.  The OLED dashboard (I2C) and the TM1637
 *  wall clock (its own two pins).
 * ============================================================================ */
static void task_display(void *arg)
{
    (void)arg;
    for (;;) {
        /* BEST EFFORT, on purpose: a full rest after every frame, not a fixed
         * grid.  With os_delay_until() a frame that ever takes longer than
         * 50 ms (I2C in a simulator, a busy bus) leaves the task behind
         * schedule, it never sleeps again, and everything below it - health,
         * the shell with the station's keys, idle - starves.  A late frame
         * costs nothing here; a starved watchdog costs the board. */
        os_delay(DISPLAY_MS);
        uint32_t last = os_ticks();
        prof_begin(&prof[T_DISPLAY], last, last);
        fault_point(T_DISPLAY);

        uint8_t hh, mm;
        os_mutex_lock(&app_lock);
        oled_clear();
        app_draw();
        app_clock(&hh, &mm);
        os_mutex_unlock(&app_lock);

        /* Only the pages that LOOK different go on the bus (oled_diff.h):
         * oled_flush() would resend every lit page, ~1 KB = ~95 ms, every
         * frame - longer than this task's 50 ms period. */
        if (oled_ok) {
            os_mutex_lock(&bus_lock);
            int rc = oled_diff_flush();
            os_mutex_unlock(&bus_lock);
            if (rc != 0) { i2c_errors++; }
        }

        /* The wall clock.  The colon blinks once a REAL second, whatever the
         * room's speed - so you can see the firmware is alive. */
        tm1637_show(hh, mm, (uint8_t)((os_ticks() / 500u) & 1u));

        /* The station's copy of the OLED, only while it asks ($MIRROR,1). */
        static char frame[MIRROR_FRAME_MAX];
        for (int i = 0; i < 2 && uart_tx_room() >= MIRROR_FRAME_MAX; i++) {
            os_mutex_lock(&mirror_lock);
            size_t len = mirror_next(frame, sizeof frame, os_ticks());
            os_mutex_unlock(&mirror_lock);
            if (len == 0) { break; }
            send_raw(frame, len);
        }

        prof_end(&prof[T_DISPLAY]);
        health_beat(&health, T_DISPLAY);
    }
}

/* ============================================================================
 *  telemetry - 10 Hz: $ROOM / $CFG from the app, the event log as plain
 *  lines, and once a second $SYS:
 *      $SYS,<ms>,<idle per mille>,<switches>,<i2c err>,<oled bytes>,<feeds>
 * ============================================================================ */
static os_task_t *idle_task(void)
{
    for (uint32_t i = 0; i < os_task_count(); i++) {
        os_task_t *t = os_task(i);
        if (t && strcmp(t->name, "idle") == 0) { return t; }
    }
    return 0;
}

static void task_tel(void *arg)
{
    (void)arg;
    char body[80];
    uint32_t last = os_ticks(), n = 0, idle_prev = 0, t_prev = last;
    for (;;) {
        os_delay_until(&last, TEL_MS);
        prof_begin(&prof[T_TEL], last, os_ticks());
        fault_point(T_TEL);

        os_mutex_lock(&app_lock);
        int len = app_telemetry(body, sizeof body);
        os_mutex_unlock(&app_lock);
        if (len >= (int)sizeof body) { len = (int)sizeof body - 1; }
        if (!tel_quiet) { send_body(body, len); }

        /* the event log: printed even when quiet - it is for people */
        for (int k = 0; k < 4; k++) {
            os_mutex_lock(&app_lock);
            int el = app_event(body, sizeof body);
            os_mutex_unlock(&app_lock);
            if (el <= 0) { break; }
            say("[%s]\n", body);
        }

        if (++n % 10u == 0u) {
            os_task_t *idle = idle_task();
            uint32_t now = os_ticks(), it = idle ? idle->ticks : 0;
            uint32_t span = (now != t_prev) ? now - t_prev : 1u;
            uint32_t permille = (it - idle_prev) * 1000u / span;
            idle_prev = it;
            len = snprintf(body, sizeof body, "SYS,%lu,%lu,%lu,%lu,%lu,%lu",
                           (unsigned long)now, (unsigned long)permille,
                           (unsigned long)os_switches(), (unsigned long)i2c_errors,
                           (unsigned long)oled_diff_bytes(), (unsigned long)health.feeds);
            if (!tel_quiet) { send_body(body, len); }

            /* $CPU: every task's share of the last second, per mille, in
             * creation order (input app telem display health shell idle),
             * then the gas sensor's raw reading and clean-air baseline. */
            static uint32_t cpu_prev[OS_MAX_TASKS];
            int k = snprintf(body, sizeof body, "CPU");
            for (uint32_t i = 0; i < os_task_count() && k < (int)sizeof body - 8; i++) {
                os_task_t *t = os_task(i);
                uint32_t pm = (t->ticks - cpu_prev[i]) * 1000u / span;
                cpu_prev[i] = t->ticks;
                k += snprintf(body + k, sizeof body - (size_t)k, ",%lu", (unsigned long)pm);
            }
            if (k < (int)sizeof body - 12) {
                k += snprintf(body + k, sizeof body - (size_t)k, ",%d,%d",
                              (int)air_raw, (int)air_base);
            }
            t_prev = now;
            if (!tel_quiet && k < (int)sizeof body) { send_body(body, k); }
        }

        prof_end(&prof[T_TEL]);
        health_beat(&health, T_TEL);
    }
}

/* ============================================================================
 *  health - 4 Hz, LOWEST priority on purpose: if anything above it hogs the
 *  CPU, this starves too, the refreshes stop, and the IWDG resets the chip.
 * ============================================================================ */
static void task_health(void *arg)
{
    (void)arg;
    uint32_t last = os_ticks(), reported = 0;
    for (;;) {
        os_delay_until(&last, HEALTH_MS);
        int verdict = health_check(&health, os_ticks());

        if (verdict == HEALTH_FEED) {
            wdog_feed();
            GPIOA->ODR ^= 1u << LED_PIN;            /* only this task writes PA5 */
            if (reported) { say("health: all tasks beating again\n"); reported = 0; }
            continue;
        }
        if (health.missing != reported) {
            char names[48] = "";
            for (uint32_t i = 0; i < T_WATCHED; i++) {
                if (health.missing & (1u << i)) {
                    strncat(names, " ", sizeof names - strlen(names) - 1u);
                    strncat(names, prof[i].name, sizeof names - strlen(names) - 1u);
                }
            }
            say("health: NOT feeding the watchdog - missing:%s (IWDG resets within %u ms on silicon)\n",
                names, WDOG_TIMEOUT_MS);
            reported = health.missing;
        }
        if (verdict == HEALTH_FORCE) {
            /* Wokwi has no IWDG on this board: do its job in software.  Not
             * CMSIS's NVIC_SystemReset(): it ends in for(;;), and where the
             * reset request is not modelled either, that loop would spin here
             * for ever and starve the shell beside it.  Ask, wait, go on. */
            say("health: no IWDG reset after %u ms - no hardware watchdog here?"
                " software reset\n", FORCE_AFTER_MS);
            os_delay(50);
            __DSB();
            SCB->AIRCR = (0x5FAul << SCB_AIRCR_VECTKEY_Pos) | SCB_AIRCR_SYSRESETREQ_Msk;
            __DSB();
            os_delay(100);                       /* still here: no reset either */
            say("health: the simulator ignored the reset request - carrying on\n");
            health.last_feed_ms = os_ticks();    /* only this task writes it    */
        }
    }
}

/* ============================================================================
 *  main - bring everything up, report it, start the scheduler
 * ============================================================================ */
int main(void)
{
    boot_flags = wdog_reset_flags();           /* first: before anything resets */
    uart_init(SystemCoreClock, BAUD);
    printf("\n=== SMART ROOM CONTROLLER - SOC3050 final project, track D ===\n");
    printf("  chip     : STM32C031C6, Cortex-M0+, %lu Hz\n", (unsigned long)SystemCoreClock);
    printf("  reset    : %s (CSR2 0x%08lX)\n", wdog_reset_cause(boot_flags),
           (unsigned long)boot_flags);

    int a = pad_init();
    printf("  inputs   : PIR PB0 (EXTI0), air sensor PA4 (ADC %s), lamp button PB4, vacuum button PB5\n",
           a == 0 ? "ready" : "FAILED - fail-safe AC on");
    pin_mode(GPIOA, LED_PIN, MODE_OUTPUT);     /* pad_init() opened GPIOA's gate */
    io_init();
    printf("  outputs  : lamp relay PB1, AC relay PA7, vacuum A4988 STEP PA8 / DIR PA9,\n"
           "             vacuum LED PB10, alarm LED PB2, buzzer PA6\n");

    i2c_init();
    int o = oled_init();
    oled_ok = (uint8_t)(o == 0);
    printf("  oled     : %s\n", o == 0 ? "SSD1306 at 0x3C" : o == I2C_NACK ? "no ACK at 0x3C"
                                     : "bus timeout");
    tm1637_init();
    printf("  clock    : TM1637 on PB13 (CLK) / PB14 (DIO)\n");

    beep_init();
    prof_init();
    app_init(0);

    health_init(&health, T_WATCHED, FORCE_AFTER_MS, 0);
    int w = wdog_start();
    printf("  watchdog : IWDG %u ms%s, fed by health every %u ms if all %u tasks beat\n",
           WDOG_TIMEOUT_MS, w == 0 ? "" : " (update flags stuck)", HEALTH_MS, (unsigned)T_WATCHED);
    printf("  room     : clock 08:00, x60 (1 real s = 1 room min), vacuum plan 08:30 for 20 min\n");
    printf("  shell    : status  time HH:MM  speed N  clean HH:MM [min]  lamp ..  aq ..  ac ..  help\n");
    printf("  try      : click the PIR -> Simulate motion; drag the gas sensor's ppm slider\n");
    printf("  station  : uv run tools/station/station.py --view smartroom\n");
    printf("%s\n", KEYS_HELP);
    kbd_init(&kbd);
    beep(660, 60, 0);

    os_task_create("input",   task_input,   0, stk_input,  W_INPUT,  PRIO_INPUT);
    os_task_create("app",     task_app,     0, stk_app,    W_APP,    PRIO_APP);
    os_task_create("telem",   task_tel,     0, stk_tel,    W_TEL,    PRIO_TEL);
    os_task_create("display", task_display, 0, stk_disp,   W_DISP,   PRIO_DISPLAY);
    os_task_create("health",  task_health,  0, stk_health, W_HEALTH, PRIO_HEALTH);
    os_task_create("shell",   task_shell,   0, stk_shell,  W_SHELL,  PRIO_SHELL);
    os_start();
}
