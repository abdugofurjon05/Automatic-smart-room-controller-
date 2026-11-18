/*
 * app.c - SMART ROOM CONTROLLER: the room's rules, in pure C.
 *
 * Three rules, one per output, each a small state machine on the room clock:
 *
 *   LAMP      PIR motion -> lamp on.  No motion for lamp_min -> off.
 *             Button A overrides (manual on / manual off); the override
 *             ends by itself once the room has been quiet for lamp_min.
 *
 *   AC        Air index >= aq_on -> AC on; <= aq_off -> off.  The gap
 *             between the two is HYSTERESIS, so a reading that wobbles
 *             around one threshold cannot click the relay on and off.
 *             A minimum on/off time (ac_min_min) protects the compressor,
 *             as every real AC does.  A failed sensor turns it ON
 *             (fail-safe: ventilate) and raises the alarm.
 *
 *   VACUUM    At clean_at the robot waits for an EMPTY room (no motion for
 *             empty_min), then cleans for clean_min.  Motion while it runs
 *             STOPS it in the same step - the safety rule - and it resumes
 *             only after the room is empty again.  If the room never
 *             empties within wait_min, the run is skipped.
 *
 * The shape is the template's (19_Final_Project/app.c): state in static
 * structs, step() is integer arithmetic driven only by dt_ms and the
 * inputs, draw() only reads, telemetry() is one line for the PC.
 *
 * Fixed point (lesson 10): the air filter keeps its state x16 (Q4), so an
 * exponential moving average with alpha = 1/8 loses no precision on a core
 * with no FPU.
 *
 * Pure C: host/test_app.c compiles this exact file with the PC's compiler.
 */
#include <stdio.h>
#include <string.h>
#include "oled.h"
#include "app.h"

#define MIN_MS     60000u
#define QUIET_CAP  (2u * ROOM_DAY_MS)      /* "a long time": counters stop here */

static room_cfg_t   cfg;
static room_state_t s;
static uint8_t      aq_primed;             /* the filter has its first sample */
static uint8_t      air_primed;            /* the room model has its start    */
static uint8_t      inject_aq_fault;       /* `sensor fail` from the shell    */
static uint8_t      lamp_manual_change;    /* the next lamp change is manual  */
static uint32_t     alarm_beep_at;         /* real ms of the next alarm beep  */
static uint32_t     tel_calls;

/* ============================================================================
 *  The event log: what happened, when, for the serial monitor
 * ============================================================================
 * A ring of 8.  The app writes (under app_lock), the telemetry task reads
 * (under app_lock): one lock, so no race.  If nobody reads, the oldest is
 * overwritten and counted in ev_lost - a log must never block the logic.
 */
enum {
    EV_BOOT, EV_LAMP_ON, EV_LAMP_OFF, EV_LAMP_MAN_ON, EV_LAMP_MAN_OFF,
    EV_AC_ON, EV_AC_OFF, EV_AC_FAILSAFE, EV_AC_FORCED,
    EV_ALARM_ON, EV_ALARM_OFF, EV_SENSOR_FAIL, EV_SENSOR_OK,
    EV_VAC_SCHED, EV_VAC_START, EV_VAC_MANUAL, EV_VAC_STOP, EV_VAC_RESUME,
    EV_VAC_DONE, EV_VAC_SKIP, EV_VAC_CANCEL, EV_ROOM_OCC, EV_ROOM_EMPTY,
    EV_COUNT
};

static const char *const ev_text[EV_COUNT] = {
    [EV_BOOT]         = "room controller started",
    [EV_LAMP_ON]      = "lamp ON   - motion",
    [EV_LAMP_OFF]     = "lamp OFF  - no motion",
    [EV_LAMP_MAN_ON]  = "lamp ON   - manual (button)",
    [EV_LAMP_MAN_OFF] = "lamp OFF  - manual: stays off while you are here",
    [EV_AC_ON]        = "AC ON     - air index above the on-threshold",
    [EV_AC_OFF]       = "AC OFF    - air clean again",
    [EV_AC_FAILSAFE]  = "AC ON     - fail-safe: no air reading",
    [EV_AC_FORCED]    = "AC        - switched by hand (shell)",
    [EV_ALARM_ON]     = "ALARM     - air quality dangerous",
    [EV_ALARM_OFF]    = "alarm cleared",
    [EV_SENSOR_FAIL]  = "FAULT     - air sensor failed",
    [EV_SENSOR_OK]    = "air sensor OK again",
    [EV_VAC_SCHED]    = "vacuum    - scheduled time: waiting for an empty room",
    [EV_VAC_START]    = "vacuum    - START: room empty",
    [EV_VAC_MANUAL]   = "vacuum    - START: button",
    [EV_VAC_STOP]     = "vacuum    - STOP: motion! (safety)",
    [EV_VAC_RESUME]   = "vacuum    - resume: room empty again",
    [EV_VAC_DONE]     = "vacuum    - done, back on the dock",
    [EV_VAC_SKIP]     = "vacuum    - run skipped: room never empty",
    [EV_VAC_CANCEL]   = "vacuum    - cancelled: button",
    [EV_ROOM_OCC]     = "room      - occupied",
    [EV_ROOM_EMPTY]   = "room      - empty",
};

#define EVQ 8u
static struct { uint32_t tod_s; uint8_t code; } evq[EVQ];
static uint8_t  ev_head, ev_count;
static uint32_t ev_lost;

static void ev(uint8_t code)
{
    if (ev_count == EVQ) {                      /* full: drop the oldest */
        ev_head = (uint8_t)((ev_head + 1u) % EVQ);
        ev_count--;
        ev_lost++;
    }
    uint8_t i = (uint8_t)((ev_head + ev_count) % EVQ);
    evq[i].tod_s = s.tod_ms / 1000u;
    evq[i].code  = code;
    ev_count++;
}

int app_event(char *buf, size_t n)
{
    if (ev_count == 0u) { return 0; }
    uint32_t t = evq[ev_head].tod_s;
    uint8_t  c = evq[ev_head].code;
    ev_head = (uint8_t)((ev_head + 1u) % EVQ);
    ev_count--;
    return snprintf(buf, n, "%02lu:%02lu %s", (unsigned long)(t / 3600u),
                    (unsigned long)(t / 60u % 60u), c < EV_COUNT ? ev_text[c] : "?");
}

/* ============================================================================
 *  Small helpers
 * ============================================================================ */
static uint32_t sat_add(uint32_t a, uint32_t b)
{
    uint32_t r = a + b;
    return (r < a || r > QUIET_CAP) ? QUIET_CAP : r;
}

const room_state_t *app_state(void) { return &s; }
const room_cfg_t   *app_cfg(void)   { return &cfg; }

/* The air in one word, by the three thresholds:
 *   below aq_off  OK      the AC has nothing to do
 *   below aq_on   FAIR    between the thresholds: the AC keeps what it has
 *   below alarm   BAD     the AC turns on
 *   above         ALARM   red LED, a beep every 2 s
 * A failed sensor has no air reading at all: FAULT. */
const char *app_air_word(int aq)
{
    if (s.aq_fault)                  { return "FAULT"; }
    if (aq < 0)                      { return "--"; }     /* no reading yet */
    if (aq < (int)cfg.aq_off)        { return "OK"; }
    if (aq < (int)cfg.aq_on)         { return "FAIR"; }
    if (aq < (int)cfg.aq_alarm)      { return "BAD"; }
    return "ALARM";
}

void app_clock(uint8_t *hh, uint8_t *mm)
{
    *hh = (uint8_t)(s.tod_ms / 3600000u);
    *mm = (uint8_t)(s.tod_ms / MIN_MS % 60u);
}

void app_init(uint32_t seed)
{
    (void)seed;                                 /* the room has no dice   */
    memset(&s, 0, sizeof s);
    cfg.speed      = 60;                        /* 1 real s = 1 room min  */
    cfg.lamp_min   = 5;
    cfg.empty_min  = 10;
    cfg.clean_at   = 8 * 60 + 30;               /* 08:30: half a real minute after boot */
    cfg.clean_min  = 20;
    cfg.wait_min   = 120;
    cfg.aq_on      = 600;
    cfg.aq_off     = 450;
    cfg.aq_alarm   = 850;
    cfg.ac_min_min = 3;
    cfg.airsim     = 1;                         /* the simulated room's air: on */
    cfg.ac_clean   = 30;                        /* AC: 700 -> 450 in ~8 room min */

    s.tod_ms       = 8u * 3600000u;            /* the room boots at 08:00 */
    s.quiet_ms      = QUIET_CAP;                /* nobody has moved yet    */
    s.lamp_quiet_ms = QUIET_CAP;
    s.ac_since_ms   = QUIET_CAP;                /* AC free to switch now   */
    s.aq            = -1;
    s.aq_shown      = -1;
    aq_primed = 0;
    air_primed = 0;
    inject_aq_fault = 0;
    lamp_manual_change = 0;
    alarm_beep_at = 0;
    tel_calls = 0;
    ev_head = ev_count = 0;
    ev_lost = 0;
    ev(EV_BOOT);
}

/* ============================================================================
 *  The three rules
 * ============================================================================ */
static void step_lamp(uint32_t room_dt, uint8_t btn)
{
    if (btn) {
        s.lamp_quiet_ms = 0;                     /* a hand on the switch = someone here */
        s.lamp_mode = s.lamp ? LAMP_MAN_OFF : LAMP_MAN_ON;
        lamp_manual_change = 1;
    } else if (!s.motion) {
        s.lamp_quiet_ms = sat_add(s.lamp_quiet_ms, room_dt);
    }
    uint8_t present = s.lamp_quiet_ms < (uint32_t)cfg.lamp_min * MIN_MS;
    if (s.lamp_mode != LAMP_AUTO && !present) { s.lamp_mode = LAMP_AUTO; }   /* override ends */

    uint8_t lamp = s.lamp_mode == LAMP_MAN_ON  ? 1u
                 : s.lamp_mode == LAMP_MAN_OFF ? 0u : present;
    if (lamp != s.lamp) {
        s.lamp = lamp;
        ev(lamp_manual_change ? (lamp ? EV_LAMP_MAN_ON : EV_LAMP_MAN_OFF)
                              : (lamp ? EV_LAMP_ON : EV_LAMP_OFF));
    }
    lamp_manual_change = 0;
}

static void step_air(uint32_t room_dt, int16_t raw)
{
    /* ---- the sensor, filtered -------------------------------------------- */
    uint8_t fault = (uint8_t)(raw < 0 || inject_aq_fault);
    if (fault) {
        if (!s.aq_fault) { ev(EV_SENSOR_FAIL); }
        s.aq_fault = 1;
        s.aq = -1;
        aq_primed = 0;
        air_primed = 0;
    } else {
        if (s.aq_fault) { ev(EV_SENSOR_OK); s.aq_fault = 0; }
        int32_t x = raw > 1000 ? 1000 : raw;
        if (!aq_primed) { s.aq_q4 = x * 16; aq_primed = 1; s.aq_shown = (int16_t)x; }
        else            { s.aq_q4 += (x * 16 - s.aq_q4) / 8; }    /* EMA, alpha 1/8 */
        int16_t sensor = (int16_t)((s.aq_q4 + 8) / 16);

        /* ---- the ROOM AIR MODEL (cfg.airsim) -----------------------------
         * In the simulator nothing cleans the air: the gas sensor reads what
         * its slider (or the station's keys 1-5) says, whatever the AC does.
         * The model gives the room an air of its own:
         *   - a CHANGE in the sensor is pollution coming in (it rose) or
         *     fresh air (it fell): the room's air moves by the same amount;
         *   - with the AC on, the room loses cfg.ac_clean per room minute;
         *     with it off, it airs out by itself, AIR_NATURAL_PER_MIN.
         * Kept x1000 (fixed point, lesson 10): at speed 1 one step removes
         * 30 * 20 / 60 = 10 thousandths - an integer index would lose it.
         * On a REAL board the sensor measures the real room: `airsim off`. */
        if (cfg.airsim) {
            if (!air_primed) { s.air_milli = (int32_t)sensor * 1000; air_primed = 1; }
            else             { s.air_milli += (int32_t)(sensor - s.aq_sensor) * 1000; }
            uint32_t rate = s.ac ? cfg.ac_clean : AIR_NATURAL_PER_MIN;    /* per room minute */
            s.air_milli -= (int32_t)(rate * room_dt / 60u);               /* x1000 per room ms */
            if (s.air_milli < 0)       { s.air_milli = 0; }
            if (s.air_milli > 1000000) { s.air_milli = 1000000; }
            s.aq = (int16_t)((s.air_milli + 500) / 1000);
        } else {
            s.aq = sensor;
        }
        s.aq_sensor = sensor;
    }
    /* What the SCREEN shows moves only in steps of 5: a reading that wobbles
     * by one count would otherwise resend an OLED page every frame. */
    int32_t d = s.aq - s.aq_shown;
    if (s.aq < 0 || d >= 5 || d <= -5 || (s.aq_shown < 0 && s.aq >= 0)) { s.aq_shown = s.aq; }

    /* ---- the AC: hysteresis + minimum on/off time ------------------------ */
    s.ac_since_ms = sat_add(s.ac_since_ms, room_dt);
    uint8_t want = s.ac;
    if      (s.ac_mode == AC_FORCE_ON)  { want = 1; }
    else if (s.ac_mode == AC_FORCE_OFF) { want = 0; }
    else if (s.aq_fault)                { want = 1; }             /* fail-safe   */
    else if (s.aq >= (int16_t)cfg.aq_on)  { want = 1; }
    else if (s.aq <= (int16_t)cfg.aq_off) { want = 0; }
    /* between aq_off and aq_on: keep what we have - that IS the hysteresis */

    if (want != s.ac) {
        uint8_t forced = s.ac_mode != AC_AUTO;
        if (forced || s.ac_since_ms >= (uint32_t)cfg.ac_min_min * MIN_MS) {
            s.ac = want;
            s.ac_since_ms = 0;
            s.ac_switches++;
            ev(forced ? EV_AC_FORCED : s.aq_fault ? EV_AC_FAILSAFE : want ? EV_AC_ON : EV_AC_OFF);
        }
    }

    /* ---- the alarm: bad air, or no air reading at all -------------------- */
    uint8_t alarm = s.alarm;
    if (s.aq_fault || s.aq >= (int16_t)cfg.aq_alarm)  { alarm = 1; }
    else if (s.aq < (int16_t)cfg.aq_alarm - 50)       { alarm = 0; }   /* 50: its own hysteresis */
    if (alarm != s.alarm) {
        s.alarm = alarm;
        ev(alarm ? EV_ALARM_ON : EV_ALARM_OFF);
        alarm_beep_at = s.real_ms;               /* beep at once */
    }
    if (s.alarm && (int32_t)(s.real_ms - alarm_beep_at) >= 0) {
        app_sound(1760, 150);
        alarm_beep_at = s.real_ms + 2000u;       /* every 2 real seconds */
    }
}

static void step_vacuum(uint32_t room_dt, uint32_t prev_tod, uint8_t wrapped, uint8_t btn)
{
    /* ---- the schedule: did the clock pass clean_at during this step? ----- */
    if (cfg.clean_at >= 0) {
        uint32_t at = (uint32_t)cfg.clean_at * MIN_MS;
        uint8_t crossed = wrapped ? (at > prev_tod || at <= s.tod_ms)
                                  : (at > prev_tod && at <= s.tod_ms);
        if (crossed && s.vac == VAC_DOCKED) {
            s.vac = VAC_WAITING;
            s.vac_done_ms = s.vac_wait_ms = 0;
            ev(EV_VAC_SCHED);
        }
    }

    /* ---- button B: start now, or stop whatever it is doing --------------- */
    if (btn) {
        if (s.vac == VAC_DOCKED) {
            s.vac = VAC_CLEANING;
            s.vac_done_ms = s.vac_wait_ms = 0;
            ev(EV_VAC_MANUAL);
            app_sound(880, 120);
        } else {
            s.vac = VAC_DOCKED;
            ev(EV_VAC_CANCEL);
            app_sound(440, 120);
        }
    }

    uint8_t  empty = s.quiet_ms >= (uint32_t)cfg.empty_min * MIN_MS;
    uint32_t wait_lim = (uint32_t)cfg.wait_min * MIN_MS;

    switch (s.vac) {
    case VAC_WAITING:
        if (empty) {
            s.vac = VAC_CLEANING;
            ev(EV_VAC_START);
            app_sound(880, 120);
        } else if ((s.vac_wait_ms = sat_add(s.vac_wait_ms, room_dt)) >= wait_lim) {
            s.vac = VAC_DOCKED;
            ev(EV_VAC_SKIP);
        }
        break;

    case VAC_CLEANING:
        if (s.motion) {                          /* SAFETY: stop in THIS step */
            s.vac = VAC_PAUSED;
            s.vac_stops++;
            ev(EV_VAC_STOP);
            app_sound(330, 250);
            break;
        }
        s.vac_done_ms += room_dt;
        if (s.vac_done_ms >= (uint32_t)cfg.clean_min * MIN_MS) {
            s.vac_done_ms = (uint32_t)cfg.clean_min * MIN_MS;
            s.vac = VAC_DOCKED;
            s.vac_runs++;
            ev(EV_VAC_DONE);
            app_sound(1320, 100);
        }
        break;

    case VAC_PAUSED:
        if (empty) {
            s.vac = VAC_CLEANING;
            ev(EV_VAC_RESUME);
        } else if ((s.vac_wait_ms = sat_add(s.vac_wait_ms, room_dt)) >= wait_lim) {
            s.vac = VAC_DOCKED;
            ev(EV_VAC_SKIP);
        }
        break;

    default:
        break;
    }
}

void app_step(uint32_t dt_ms, const room_in_t *in)
{
    uint32_t room_dt = dt_ms * cfg.speed;
    s.real_ms += dt_ms;

    /* ---- the room clock --------------------------------------------------- */
    uint32_t prev_tod = s.tod_ms;
    uint8_t  wrapped = 0;
    s.tod_ms += room_dt;
    while (s.tod_ms >= ROOM_DAY_MS) { s.tod_ms -= ROOM_DAY_MS; s.day++; wrapped = 1; }

    /* ---- motion: the PIR's level, or an edge too short for the level ----- */
    s.motion = (uint8_t)(in->motion || in->pir_edges);
    s.motion_events += in->pir_edges;
    s.quiet_ms = s.motion ? 0u : sat_add(s.quiet_ms, room_dt);
    if (s.motion) { s.lamp_quiet_ms = 0; }
    uint8_t occ = s.quiet_ms < (uint32_t)cfg.empty_min * MIN_MS;
    if (occ != s.occupied) { s.occupied = occ; ev(occ ? EV_ROOM_OCC : EV_ROOM_EMPTY); }

    step_lamp(room_dt, (uint8_t)(in->pressed & IN_LAMP_BTN));
    step_air(room_dt, in->aq_raw);
    step_vacuum(room_dt, prev_tod, wrapped, (uint8_t)(in->pressed & IN_VAC_BTN));
}

void app_outputs(room_out_t *o)
{
    uint8_t slow = (uint8_t)((s.real_ms / 500u) & 1u);   /* 1 Hz blink   */
    uint8_t fast = (uint8_t)((s.real_ms / 125u) & 1u);   /* 4 Hz blink   */
    o->lamp      = s.lamp;
    o->ac        = s.ac;
    o->vac       = (uint8_t)(s.vac == VAC_CLEANING);
    o->vac_dir   = (uint8_t)((s.vac_done_ms / (2u * MIN_MS)) & 1u);   /* new lane every 2 room min */
    o->vac_led   = s.vac == VAC_CLEANING ? 1u : s.vac == VAC_WAITING ? slow
                 : s.vac == VAC_PAUSED ? fast : 0u;
    o->alarm_led = s.alarm ? (s.aq_fault ? 1u : fast) : 0u;
}

/* ============================================================================
 *  The OLED dashboard, 128 x 64
 * ============================================================================
 * 8 x 8 icons in the panel's own format: one byte per column, bit 0 at the
 * top (oled.h, oled_sprite).
 */
static const uint8_t ICON_BULB[8]     = {0x0C, 0x12, 0x61, 0xE1, 0xE1, 0x61, 0x12, 0x0C};
static const uint8_t ICON_BULB_ON[8]  = {0x0C, 0x1E, 0x7F, 0xFF, 0xFF, 0x7F, 0x1E, 0x0C};
static const uint8_t ICON_SNOW[8]     = {0x08, 0x2A, 0x1C, 0x7F, 0x1C, 0x2A, 0x08, 0x00};
static const uint8_t ICON_VAC[8]      = {0x3C, 0x42, 0x81, 0x99, 0x99, 0x81, 0x42, 0x3C};
static const uint8_t ICON_PERSON[8]   = {0x08, 0x84, 0xFC, 0x1F, 0x1F, 0xFC, 0x84, 0x08};

#define BAR_X  11
#define BAR_W  (OLED_W - BAR_X - 1)

static int bar_x(int v) { return BAR_X + (v < 0 ? 0 : v > 1000 ? 1000 : v) * (BAR_W - 1) / 1000; }

/* ONE ROW = ONE PAGE.  The panel is 8 pages of 8 rows, and the display task
 * sends only the pages whose pixels changed (oled_diff.h).  So every row
 * below starts at y = 8 * page and stays inside it: a change in one row costs
 * one page on the bus (136 bytes), never two.  Only the clock's colon blinks.
 *
 *   page 0  header: clock, speed, OCCUPIED / EMPTY      (lit bar, dark text)
 *   page 1  lamp          page 2  AC + air number      page 3  air bar
 *   page 4  vacuum        page 5  cleaning progress    page 6  people
 *   page 7  the buttons and the day
 */
void app_draw(void)
{
    uint8_t hh, mm;
    app_clock(&hh, &mm);
    uint32_t blink = (s.real_ms / 500u) & 1u;
    int aq = s.aq_shown;

    /* ---- page 0: oled_text() draws only the glyph's lit bits, in the colour
     * given, so OLED_OFF on a filled bar gives dark letters. */
    char t[24];
    oled_fill_rect(0, 0, OLED_W, 8, OLED_ON);
    snprintf(t, sizeof t, "%02u%c%02u", (unsigned)hh, blink ? ':' : ' ', (unsigned)mm);
    oled_text(2, 0, t, OLED_OFF);
    snprintf(t, sizeof t, "x%u", (unsigned)cfg.speed);
    oled_text(38, 0, t, OLED_OFF);
    oled_text(s.occupied ? 78 : 96, 0, s.occupied ? "OCCUPIED" : "EMPTY", OLED_OFF);

    /* ---- page 1: lamp ------------------------------------------------------ */
    oled_sprite(0, 8, 8, 8, s.lamp ? ICON_BULB_ON : ICON_BULB, OLED_ON);
    if (s.lamp_mode != LAMP_AUTO) {
        oled_printf(11, 8, "LAMP %-3s manual", s.lamp ? "ON" : "OFF");
    } else if (s.lamp) {
        uint32_t lim = (uint32_t)cfg.lamp_min * MIN_MS;
        uint32_t left = s.lamp_quiet_ms < lim ? (lim - s.lamp_quiet_ms + MIN_MS - 1u) / MIN_MS : 0u;
        if (s.motion) { oled_text(11, 8, "LAMP ON  motion", OLED_ON); }
        else          { oled_printf(11, 8, "LAMP ON  off %lum", (unsigned long)left); }
    } else {
        oled_text(11, 8, "LAMP OFF auto", OLED_ON);
    }

    /* ---- page 2: AC, the air number, and what it means -------------------
     * The verdict word (OK / FAIR / BAD / DANGER) sits at the right edge so
     * nobody has to remember the thresholds to know if the air is bad. */
    oled_sprite(0, 16, 8, 8, ICON_SNOW, OLED_ON);
    if (s.aq_fault) {
        oled_printf(11, 16, "AC %-3s SENSOR!", s.ac ? "ON" : "OFF");
    } else {
        const char *word = app_air_word(aq);
        const char *forced = s.ac_mode == AC_AUTO ? "" : "*";       /* *: forced from the shell */
        int wx = OLED_W - 6 * (int)strlen(word);
        char left[24];
        int len = snprintf(left, sizeof left, "AC %-3s%s air %d", s.ac ? "ON" : "OFF", forced, aq);
        if (11 + 6 * len + 3 > wx) {                 /* no room for the word: drop "air" */
            snprintf(left, sizeof left, "AC %-3s%s %d", s.ac ? "ON" : "OFF", forced, aq);
        }
        oled_text(11, 16, left, OLED_ON);
        oled_text(wx, 16, word, OLED_ON);
    }

    /* ---- page 3: the air bar, ticks at the two thresholds ----------------- */
    oled_rect(BAR_X, 25, BAR_W, 6, OLED_ON);
    if (!s.aq_fault) { oled_fill_rect(BAR_X, 26, bar_x(aq) - BAR_X + 1, 4, OLED_ON); }
    oled_vline(bar_x(cfg.aq_off), 24, 8, OLED_XOR);
    oled_vline(bar_x(cfg.aq_on), 24, 8, OLED_XOR);
    if (s.alarm) { oled_text(2, 24, "!", OLED_ON); }

    /* ---- page 4: vacuum ---------------------------------------------------- */
    oled_sprite(0, 32, 8, 8, ICON_VAC, OLED_ON);
    switch (s.vac) {
    case VAC_CLEANING:
        oled_printf(11, 32, "VAC CLEAN %lu/%um", (unsigned long)(s.vac_done_ms / MIN_MS),
                    (unsigned)cfg.clean_min);
        break;
    case VAC_PAUSED:
        oled_text(11, 32, "VAC STOP  motion", OLED_ON);
        break;
    case VAC_WAITING: {
        uint32_t lim = (uint32_t)cfg.empty_min * MIN_MS;
        uint32_t left = s.quiet_ms < lim ? (lim - s.quiet_ms + MIN_MS - 1u) / MIN_MS : 0u;
        oled_printf(11, 32, "VAC WAIT empty %lum", (unsigned long)left);
        break;
    }
    default:
        if (cfg.clean_at >= 0) {
            oled_printf(11, 32, "VAC DOCK  @%02d:%02d", cfg.clean_at / 60, cfg.clean_at % 60);
        } else {
            oled_text(11, 32, "VAC DOCK  no plan", OLED_ON);
        }
        break;
    }

    /* ---- page 5: progress of the run, while there is one ------------------ */
    if (s.vac == VAC_CLEANING || s.vac == VAC_PAUSED) {
        uint32_t len = (uint32_t)cfg.clean_min * MIN_MS;
        int w = (int)(len ? (uint64_t)s.vac_done_ms * (BAR_W - 2) / len : 0);
        oled_rect(BAR_X, 41, BAR_W, 5, OLED_ON);
        oled_fill_rect(BAR_X + 1, 42, w, 3, OLED_ON);
    }

    /* ---- page 6: the people ------------------------------------------------ */
    if (s.motion || s.occupied) { oled_sprite(0, 48, 8, 8, ICON_PERSON, OLED_ON); }
    if (s.motion) {
        oled_text(11, 48, "MOTION", OLED_ON);
    } else if (s.quiet_ms >= QUIET_CAP) {
        oled_text(11, 48, "nobody yet", OLED_ON);
    } else {
        oled_printf(11, 48, "quiet %lum", (unsigned long)(s.quiet_ms / MIN_MS));
    }

    /* ---- page 7: what the buttons do, and the day -------------------------- */
    oled_printf(0, 56, "A lamp  B vac  day%lu", (unsigned long)(s.day % 100u));
}

/* ============================================================================
 *  Telemetry, 10 Hz: $ROOM nine times, then $CFG once (the station's view
 *  needs the thresholds and the schedule, but not ten times a second).
 *
 *  ROOM,<real ms>,<room s of day>,<speed>,<motion>,<occupied>,<quiet s>,
 *       <lamp>,<lamp mode>,<air>,<ac>,<alarm>,<vac>,<cleaned s>,<run s>,<clean at>
 *  CFG,<lamp min>,<empty min>,<clean at>,<clean min>,<wait min>,<aq on>,
 *      <aq off>,<aq alarm>,<ac min>,<ac mode>,<runs>,<stops>,<ac switches>,
 *      <airsim>,<ac clean per min>,<sensor alone>
 * ============================================================================ */
int app_telemetry(char *body, size_t n)
{
    if (++tel_calls % 10u == 0u) {
        return snprintf(body, n, "CFG,%u,%u,%d,%u,%u,%u,%u,%u,%u,%u,%lu,%lu,%lu,%u,%u,%d",
                        (unsigned)cfg.lamp_min, (unsigned)cfg.empty_min, (int)cfg.clean_at,
                        (unsigned)cfg.clean_min, (unsigned)cfg.wait_min, (unsigned)cfg.aq_on,
                        (unsigned)cfg.aq_off, (unsigned)cfg.aq_alarm, (unsigned)cfg.ac_min_min,
                        (unsigned)s.ac_mode, (unsigned long)(s.vac_runs % 100000u),
                        (unsigned long)(s.vac_stops % 100000u),
                        (unsigned long)(s.ac_switches % 100000u),
                        (unsigned)cfg.airsim, (unsigned)cfg.ac_clean, (int)s.aq_sensor);
    }
    uint32_t quiet_s = s.quiet_ms / 1000u;
    if (quiet_s > 999999u) { quiet_s = 999999u; }
    return snprintf(body, n, "ROOM,%lu,%lu,%u,%u,%u,%lu,%u,%u,%d,%u,%u,%u,%lu,%lu,%d",
                    (unsigned long)(s.real_ms % 1000000000u), (unsigned long)(s.tod_ms / 1000u),
                    (unsigned)cfg.speed, (unsigned)s.motion, (unsigned)s.occupied,
                    (unsigned long)quiet_s, (unsigned)s.lamp, (unsigned)s.lamp_mode,
                    (int)s.aq, (unsigned)s.ac, (unsigned)s.alarm, (unsigned)s.vac,
                    (unsigned long)(s.vac_done_ms / 1000u),
                    (unsigned long)((uint32_t)cfg.clean_min * 60u), (int)cfg.clean_at);
}

/* ============================================================================
 *  Shell commands (the shell task calls this under app_lock)
 * ============================================================================ */
static const char *skip(const char *p) { while (*p == ' ') { p++; } return p; }

/* A decimal number; returns the text after it, or 0 if there was none. */
static const char *number(const char *p, long *v)
{
    p = skip(p);
    if (*p < '0' || *p > '9') { return 0; }
    long x = 0;
    while (*p >= '0' && *p <= '9') { x = x * 10 + (*p - '0'); if (x > 100000) { return 0; } p++; }
    *v = x;
    return p;
}

/* "HH:MM" -> minute of the day, or -1. */
static const char *hhmm(const char *p, long *minute)
{
    long h, m;
    p = number(p, &h);
    if (!p || *p != ':') { return 0; }
    p = number(p + 1, &m);
    if (!p || h > 23 || m > 59) { return 0; }
    *minute = h * 60 + m;
    return p;
}

static int word(const char *line, const char *w)
{
    size_t n = strlen(w);
    return strncmp(line, w, n) == 0 && (line[n] == '\0' || line[n] == ' ');
}

static int at_end(const char *p) { return p && *skip(p) == '\0'; }

static int status(char *r, size_t n)
{
    uint8_t hh, mm;
    app_clock(&hh, &mm);
    static const char *const vs[] = {"DOCKED", "WAITING for an empty room", "CLEANING", "PAUSED (motion)"};
    static const char *const lm[] = {"auto", "manual on", "manual off"};
    static const char *const am[] = {"auto", "forced on", "forced off"};
    int k = snprintf(r, n,
        "clock %02u:%02u day %lu, speed x%u | room %s, quiet %lu min\n"
        "lamp  %s (%s), off after %u min quiet\n",
        (unsigned)hh, (unsigned)mm, (unsigned long)s.day, (unsigned)cfg.speed,
        s.occupied ? "OCCUPIED" : "EMPTY",
        (unsigned long)(s.quiet_ms >= QUIET_CAP ? 9999u : s.quiet_ms / MIN_MS),
        s.lamp ? "ON" : "OFF", lm[s.lamp_mode], (unsigned)cfg.lamp_min);
    if (k < 0 || (size_t)k >= n) { return k; }
    int k2 = snprintf(r + k, n - (size_t)k,
        "air   %d %s (sensor %d, model %s) AC on >= %u, off <= %u, alarm >= %u; AC %s (%s), min %u min\n"
        "vac   %s, %lu/%u min, plan ",
        (int)s.aq, app_air_word(s.aq), (int)s.aq_sensor, cfg.airsim ? "on" : "off",
        (unsigned)cfg.aq_on, (unsigned)cfg.aq_off,
        (unsigned)cfg.aq_alarm, s.ac ? "ON" : "OFF", am[s.ac_mode], (unsigned)cfg.ac_min_min,
        vs[s.vac], (unsigned long)(s.vac_done_ms / MIN_MS), (unsigned)cfg.clean_min);
    if (k2 < 0 || (size_t)(k + k2) >= n) { return k + k2; }
    k += k2;
    if (cfg.clean_at >= 0) {
        k2 = snprintf(r + k, n - (size_t)k, "%02d:%02d, needs %u min empty; runs %lu, safety stops %lu",
                      cfg.clean_at / 60, cfg.clean_at % 60, (unsigned)cfg.empty_min,
                      (unsigned long)s.vac_runs, (unsigned long)s.vac_stops);
    } else {
        k2 = snprintf(r + k, n - (size_t)k, "none; runs %lu, safety stops %lu",
                      (unsigned long)s.vac_runs, (unsigned long)s.vac_stops);
    }
    return k + k2;
}

int app_command(const char *line, char *r, size_t n)
{
    long a, b, c;
    const char *p;
    line = skip(line);

    if (word(line, "status")) { return status(r, n); }

    if (word(line, "time")) {
        p = hhmm(line + 4, &a);
        if (!at_end(p)) { return snprintf(r, n, "usage: time HH:MM"); }
        s.tod_ms = (uint32_t)a * MIN_MS;
        return snprintf(r, n, "clock set to %02ld:%02ld", a / 60, a % 60);
    }
    if (word(line, "speed")) {
        p = number(line + 5, &a);
        if (!at_end(p) || a < 1 || a > 3600) { return snprintf(r, n, "usage: speed N   (1..3600; 60 = 1 real s per room min)"); }
        cfg.speed = (uint16_t)a;
        return snprintf(r, n, "speed x%ld: one room day takes %ld real s", a, 86400L / a);
    }
    if (word(line, "clean")) {
        const char *q = skip(line + 5);
        if (word(q, "off")) { cfg.clean_at = -1; return snprintf(r, n, "cleaning schedule off"); }
        if (word(q, "now")) {
            if (s.vac == VAC_DOCKED) {
                s.vac = VAC_WAITING;
                s.vac_done_ms = s.vac_wait_ms = 0;
                ev(EV_VAC_SCHED);
            }
            return snprintf(r, n, "vacuum: will start as soon as the room is empty for %u min",
                            (unsigned)cfg.empty_min);
        }
        p = hhmm(q, &a);
        if (!p) { return snprintf(r, n, "usage: clean HH:MM [minutes] | clean now | clean off"); }
        if (!at_end(p)) {
            p = number(p, &b);
            if (!at_end(p) || b < 1 || b > 600) { return snprintf(r, n, "usage: clean HH:MM [1..600 minutes]"); }
            cfg.clean_min = (uint16_t)b;
        }
        cfg.clean_at = (int16_t)a;
        return snprintf(r, n, "cleaning every day at %02ld:%02ld for %u min, once the room is empty %u min",
                        a / 60, a % 60, (unsigned)cfg.clean_min, (unsigned)cfg.empty_min);
    }
    if (word(line, "lamp")) {
        const char *q = skip(line + 4);
        if (word(q, "on") || word(q, "off")) {
            s.lamp_mode = q[1] == 'n' ? LAMP_MAN_ON : LAMP_MAN_OFF;
            s.lamp_quiet_ms = 0;               /* someone typed it: someone is here */
            lamp_manual_change = 1;
            return snprintf(r, n, "lamp %s by hand until the room is quiet %u min",
                            q[1] == 'n' ? "ON" : "OFF", (unsigned)cfg.lamp_min);
        }
        if (word(q, "auto")) { s.lamp_mode = LAMP_AUTO; return snprintf(r, n, "lamp automatic"); }
        p = number(q, &a);
        if (!at_end(p) || a < 1 || a > 240) { return snprintf(r, n, "usage: lamp on|off|auto | lamp N  (1..240 min)"); }
        cfg.lamp_min = (uint16_t)a;
        return snprintf(r, n, "lamp turns off after %ld min without motion", a);
    }
    if (word(line, "empty")) {
        p = number(line + 5, &a);
        if (!at_end(p) || a < 1 || a > 240) { return snprintf(r, n, "usage: empty N  (1..240 min)"); }
        cfg.empty_min = (uint16_t)a;
        return snprintf(r, n, "room counts as empty after %ld min without motion", a);
    }
    if (word(line, "wait")) {
        p = number(line + 4, &a);
        if (!at_end(p) || a < 1 || a > 1440) { return snprintf(r, n, "usage: wait N  (1..1440 min)"); }
        cfg.wait_min = (uint16_t)a;
        return snprintf(r, n, "a run is skipped if the room is not empty within %ld min", a);
    }
    if (word(line, "aq")) {
        const char *q = skip(line + 2);
        if (*q == '\0') {
            return snprintf(r, n, "air %d = %s   (OK below %u, FAIR below %u, BAD below %u, then ALARM;"
                                  " AC on at %u, off at %u)",
                            (int)s.aq, app_air_word(s.aq), (unsigned)cfg.aq_off, (unsigned)cfg.aq_on,
                            (unsigned)cfg.aq_alarm, (unsigned)cfg.aq_on, (unsigned)cfg.aq_off);
        }
        p = number(q, &a);
        p = p ? number(p, &b) : 0;
        c = cfg.aq_alarm;
        if (p && !at_end(p)) { p = number(p, &c); }
        if (!at_end(p) || a > 1000 || c > 1000 || b + 20 > a || c < a) {
            return snprintf(r, n, "usage: aq ON OFF [ALARM]  (0..1000, OFF <= ON - 20 <= ALARM - 20)");
        }
        cfg.aq_on = (uint16_t)a; cfg.aq_off = (uint16_t)b; cfg.aq_alarm = (uint16_t)c;
        return snprintf(r, n, "AC on >= %ld, off <= %ld (hysteresis %ld), alarm >= %ld", a, b, a - b, c);
    }
    if (word(line, "ac")) {
        const char *q = skip(line + 2);
        if (word(q, "auto")) { s.ac_mode = AC_AUTO;      return snprintf(r, n, "AC automatic"); }
        if (word(q, "on"))   { s.ac_mode = AC_FORCE_ON;  return snprintf(r, n, "AC forced ON  (ac auto to undo)"); }
        if (word(q, "off"))  { s.ac_mode = AC_FORCE_OFF; return snprintf(r, n, "AC forced OFF (ac auto to undo)"); }
        p = number(q, &a);
        if (!at_end(p) || a > 60) { return snprintf(r, n, "usage: ac auto|on|off | ac N  (minimum on/off time, 0..60 min)"); }
        cfg.ac_min_min = (uint16_t)a;
        return snprintf(r, n, "AC stays on/off at least %ld min (compressor protection)", a);
    }
    if (word(line, "airsim")) {
        const char *q = skip(line + 6);
        if (word(q, "on")) {
            cfg.airsim = 1;
            air_primed = 0;                         /* start from the sensor's reading */
            return snprintf(r, n, "room air model ON: the AC removes %u per room minute, the room airs out %u per minute by itself",
                            (unsigned)cfg.ac_clean, AIR_NATURAL_PER_MIN);
        }
        if (word(q, "off")) {
            cfg.airsim = 0;
            return snprintf(r, n, "room air model OFF: the air index is the sensor's reading (a real board)");
        }
        p = number(q, &a);
        if (!at_end(p) || a < 1 || a > 500) { return snprintf(r, n, "usage: airsim on | airsim off | airsim N  (AC cleaning per room minute, 1..500)"); }
        cfg.ac_clean = (uint16_t)a;
        return snprintf(r, n, "the AC removes %ld air index per room minute", a);
    }
    if (word(line, "sensor")) {
        const char *q = skip(line + 6);
        if (word(q, "fail")) { inject_aq_fault = 1; return snprintf(r, n, "air sensor fault INJECTED - watch the AC and the alarm"); }
        if (word(q, "ok"))   { inject_aq_fault = 0; return snprintf(r, n, "air sensor fault removed"); }
        return snprintf(r, n, "usage: sensor fail | sensor ok");
    }
    return -1;                                  /* not ours */
}
