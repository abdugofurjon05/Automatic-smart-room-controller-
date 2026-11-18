/*
 * app.h - SMART ROOM CONTROLLER: the room logic's interface.
 *
 * The platform (Main.c) owns the pins, the tasks, the locks and the watchdog.
 * app.c owns the ROOM: its clock, the lamp, the air conditioner and the
 * vacuum robot.  It is called from three tasks, always under app_lock:
 *
 *   app_init()        once, before the scheduler starts
 *   app_step()        APP task, every APP_PERIOD_MS, with the latest inputs
 *   app_draw()        DISPLAY task, ~20 Hz: the OLED dashboard (read-only)
 *   app_telemetry()   TELEMETRY task, 10 Hz: one $ROOM / $CFG frame body
 *   app_event()       TELEMETRY task: pops one logged event as text
 *   app_command()     SHELL task: `time 07:30`, `clean 10:00 20`, ...
 *
 * RULES (the template's, kept):  no stm32c031xx.h, no registers, no os_*();
 * no floats; all state static in app.c; time comes ONLY from dt_ms.  So the
 * same inputs give the same room on the board and on the PC, and
 * host/test_app.c can replay a whole day in milliseconds.
 *
 * TWO CLOCKS.  dt_ms is REAL time (20 ms a step).  The room's clock runs
 * `speed` times faster (default 60: one real second = one room minute), so a
 * demo shows a whole day in 24 real minutes - or 2.4 at `speed 600`.  Every
 * rule (lamp timeout, empty-room delay, cleaning length, AC minimum on/off
 * time) is written in ROOM minutes; only the buzzer and the LED blinking use
 * real time.
 */
#ifndef APP_H
#define APP_H

#include <stddef.h>
#include <stdint.h>

#define APP_NAME       "smart-room"
#define APP_PERIOD_MS  20u          /* app_step() rate: 50 Hz                    */

#define ROOM_DAY_MS    86400000u    /* one room day, ms                          */

/* ---- inputs: built by the platform's input task -------------------------- */
enum { IN_LAMP_BTN = 1u << 0,       /* button A pressed (edge): lamp on/off      */
       IN_VAC_BTN  = 1u << 1 };     /* button B pressed (edge): vacuum go/stop   */

typedef struct {
    uint8_t  motion;      /* PIR OUT high now (or the station's `s` held)        */
    uint8_t  pir_edges;   /* rising edges seen by EXTI since the previous step   */
    int16_t  aq_raw;      /* air index 0..1000 from the gas sensor, higher = worse;
                             negative = the ADC failed (sensor fault)            */
    uint8_t  pressed;     /* IN_* edges since the previous step                  */
} room_in_t;

/* ---- outputs: the platform writes them to the pins after every step ------- */
typedef struct {
    uint8_t lamp;         /* lamp relay (PB1)                                    */
    uint8_t ac;           /* AC relay (PA7)                                      */
    uint8_t vac;          /* vacuum motor running: the stepper turns             */
    uint8_t vac_dir;      /* stepper direction - flips every lane                */
    uint8_t vac_led;      /* green LED: on cleaning, blinking waiting/paused     */
    uint8_t alarm_led;    /* red LED: bad air or a failed sensor                 */
} room_out_t;

/* ---- the state, readable by tests and the shell ---------------------------- */
enum { LAMP_AUTO = 0, LAMP_MAN_ON, LAMP_MAN_OFF };
enum { AC_AUTO = 0, AC_FORCE_ON, AC_FORCE_OFF };
enum { VAC_DOCKED = 0, VAC_WAITING, VAC_CLEANING, VAC_PAUSED };

typedef struct {
    uint16_t speed;         /* room ms per real ms, 1..3600                      */
    uint16_t lamp_min;      /* lamp off after this long with no motion           */
    uint16_t empty_min;     /* room EMPTY after this long with no motion         */
    int16_t  clean_at;      /* scheduled start, minute of the day; -1 = none     */
    uint16_t clean_min;     /* length of one cleaning run                        */
    uint16_t wait_min;      /* give up a run if the room is not empty this long  */
    uint16_t aq_on;         /* AC on at or above this air index ...              */
    uint16_t aq_off;        /* ... and off at or below this one (hysteresis)     */
    uint16_t aq_alarm;      /* alarm at or above this                            */
    uint16_t ac_min_min;    /* AC must stay on/off at least this long            */
    uint8_t  airsim;        /* 1: the ROOM AIR MODEL is on (see step_air)        */
    uint16_t ac_clean;      /* model: air index the AC removes per room minute   */
} room_cfg_t;

/* The model's other rate: with the AC off a room airs out by itself, slowly. */
#define AIR_NATURAL_PER_MIN  3u

typedef struct {
    uint32_t tod_ms;        /* room time of day, ms since midnight               */
    uint32_t day;           /* days since boot                                   */
    uint32_t quiet_ms;      /* room ms since the last motion (saturates)         */
    uint32_t lamp_quiet_ms; /* ... since the last motion OR lamp button          */
    uint8_t  motion;        /* motion this step                                  */
    uint8_t  occupied;      /* quiet_ms < empty_min                              */

    uint8_t  lamp, lamp_mode;

    int16_t  aq;            /* the ROOM's air index 0..1000, -1 = sensor fault:
                               the sensor's (filtered), or the model's (airsim) */
    int16_t  aq_sensor;     /* the sensor alone, filtered, 0..1000               */
    int32_t  air_milli;     /* the model's room air, x1000 (fixed point)         */
    int16_t  aq_shown;      /* what the OLED shows: aq, moved in steps of 5      */
    int32_t  aq_q4;         /* the filter's state, x16 (Q4 fixed point)          */
    uint8_t  aq_fault;      /* sensor failed (or `sensor fail` injected)         */
    uint8_t  ac, ac_mode, alarm;
    uint32_t ac_since_ms;   /* room ms since the AC last switched                */
    uint32_t ac_switches;

    uint8_t  vac;           /* VAC_* state                                       */
    uint32_t vac_done_ms;   /* room ms cleaned in this run                       */
    uint32_t vac_wait_ms;   /* room ms spent WAITING or PAUSED in this run       */
    uint32_t vac_runs, vac_stops;  /* finished runs; safety stops                */

    uint32_t real_ms;       /* real ms since app_init (blink, beep cadence)      */
    uint32_t motion_events; /* rising edges counted                              */
} room_state_t;

void app_init(uint32_t seed);
void app_step(uint32_t dt_ms, const room_in_t *in);
void app_outputs(room_out_t *out);
void app_draw(void);
int  app_telemetry(char *body, size_t n);

/* Pops the oldest logged event as "HH:MM text"; 0 when there is none. */
int  app_event(char *buf, size_t n);

/* One shell line.  Writes the reply into `reply` and returns its length, or
 * returns -1 if the line is not a room command (the shell then tries its own). */
int  app_command(const char *line, char *reply, size_t n);

/* The room clock for the 7-segment display: hours 0..23, minutes 0..59. */
void app_clock(uint8_t *hh, uint8_t *mm);

/* The air in one word: "OK" (< aq_off), "FAIR" (< aq_on: the AC keeps what it
 * has), "BAD" (< aq_alarm: the AC turns on), "ALARM" (>= aq_alarm), or
 * "FAULT" (no reading).  The OLED, the shell and the tests all use this. */
const char *app_air_word(int aq);

/* ---- provided BY THE PLATFORM, called by the app -------------------------- */
void app_sound(uint32_t hz, uint32_t ms);     /* a tone; returns at once         */

const room_state_t *app_state(void);
const room_cfg_t   *app_cfg(void);

#endif
