/*
 * host/test_app.c - the smart room's rules, tested on the PC.
 *
 * Compiles the SAME app.c and health.c the board runs (plus _lib/oled.c's
 * drawing code) with the PC's compiler, drives them with scripted inputs and
 * a fake clock, and checks numbers.  No board, no simulator, no RTOS: a whole
 * week of room time runs in well under a second.
 *
 * Every requirement in the README that is about the LOGIC is checked here;
 * the ones about the platform (latency on the board, CPU load, stacks) are
 * measured in Wokwi with `stats`.
 *
 * Build and run:  run.bat  (Windows)   or   ./run.sh  (Git Bash, Linux, macOS)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "health.h"
#include "oled.h"
#include "oled_diff.h"
#include "i2c.h"

/* ============================================================================
 *  The fake platform
 * ============================================================================ */
static uint32_t sounds, sound_hz_last;
void app_sound(uint32_t hz, uint32_t ms) { (void)ms; sounds++; sound_hz_last = hz; }

static uint32_t i2c_bytes;
int i2c_write_read(uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn)
{
    (void)addr; (void)w; (void)r; (void)rn;
    i2c_bytes += (uint32_t)wn;
    return I2C_OK;
}

static int failures, checks;
#define CHECK(cond, ...) do {                                         \
        int ok_ = (cond);                                             \
        checks++;                                                     \
        printf("  %s  ", ok_ ? "PASS" : "FAIL");                      \
        printf(__VA_ARGS__);                                          \
        printf("\n");                                                 \
        if (!ok_) { failures++; }                                     \
    } while (0)

/* ============================================================================
 *  Scripted inputs and helpers
 * ============================================================================ */
#define MIN_MS 60000u
static room_in_t in;               /* what the "sensors" say this step */

static void reset_in(void) { memset(&in, 0, sizeof in); in.aq_raw = 200; }

static char reply[512];
static void cmd(const char *line) { app_command(line, reply, sizeof reply); }

static void drain_events(void) { char b[96]; while (app_event(b, sizeof b) > 0) { } }

/* One app step with the current inputs; button edges are one-shot. */
static void step(void)
{
    app_step(APP_PERIOD_MS, &in);
    in.pressed = 0;
    in.pir_edges = 0;
}

/* Run for `room_min` room minutes at the current speed. */
static void run_room_min(uint32_t room_min)
{
    uint32_t per = APP_PERIOD_MS * app_cfg()->speed;
    uint32_t steps = (room_min * MIN_MS + per - 1u) / per;
    for (uint32_t i = 0; i < steps; i++) { step(); }
}

static uint32_t steps_until(int (*cond)(void), uint32_t limit)
{
    uint32_t n = 0;
    while (!cond() && n < limit) { step(); n++; }
    return n;
}

static int lamp_off(void)   { return !app_state()->lamp; }
static int ac_on(void)      { return app_state()->ac; }
static int ac_off(void)     { return !app_state()->ac; }
static int cleaning(void)   { return app_state()->vac == VAC_CLEANING; }

static uint32_t rng = 12345u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static void fresh(void)
{
    app_init(0);
    reset_in();
    cmd("clean off");              /* tests that want the vacuum ask for it */
    cmd("airsim off");             /* the air = the sensor; [17] tests the model */
    drain_events();
}

/* ============================================================================
 *  The tests
 * ============================================================================ */
static void test_boot(void)
{
    printf("\n[1] boot: everything off, clock at 08:00\n");
    app_init(0);
    reset_in();
    step();
    const room_state_t *s = app_state();
    uint8_t hh, mm;
    app_clock(&hh, &mm);
    CHECK(!s->lamp && !s->ac && s->vac == VAC_DOCKED, "lamp %u, AC %u, vacuum state %u", s->lamp, s->ac, s->vac);
    CHECK(hh == 8 && mm == 0, "clock %02u:%02u", hh, mm);
}

static void test_lamp(void)
{
    printf("\n[2] lamp: on with motion in ONE step, off after lamp_min of quiet\n");
    fresh();
    in.motion = 1;
    step();
    CHECK(app_state()->lamp == 1, "motion -> lamp on in the same 20 ms step");
    in.motion = 0;
    uint32_t steps = steps_until(lamp_off, 100000u);
    uint32_t room_ms = steps * APP_PERIOD_MS * app_cfg()->speed;
    uint32_t lim = app_cfg()->lamp_min * MIN_MS;
    CHECK(room_ms >= lim && room_ms <= lim + APP_PERIOD_MS * app_cfg()->speed,
          "lamp off after %lu room ms of quiet (limit %lu ms, one step = %lu ms)",
          (unsigned long)room_ms, (unsigned long)lim, (unsigned long)(APP_PERIOD_MS * app_cfg()->speed));

    printf("    a short PIR pulse between two steps is an EDGE, not a level:\n");
    fresh();
    in.pir_edges = 1;              /* the ISR saw it; the level is already low */
    step();
    CHECK(app_state()->lamp == 1, "edge-only motion still turns the lamp on");
}

static void test_lamp_manual(void)
{
    printf("\n[3] lamp button: manual OFF holds while people move, ends when the room is empty\n");
    fresh();
    in.motion = 1; step();
    in.pressed = IN_LAMP_BTN; step();
    CHECK(!app_state()->lamp && app_state()->lamp_mode == LAMP_MAN_OFF, "button -> lamp off, manual");
    for (int i = 0; i < 500; i++) { step(); }      /* still moving */
    CHECK(!app_state()->lamp, "500 steps of motion later the lamp is still off");
    in.motion = 0;
    run_room_min(app_cfg()->lamp_min + 1u);
    CHECK(app_state()->lamp_mode == LAMP_AUTO, "after %u quiet min the override has ended", app_cfg()->lamp_min);
    in.motion = 1; step();
    CHECK(app_state()->lamp == 1, "next person in -> lamp on again (automatic)");

    printf("    manual ON in an empty room stays on, then times out like motion\n");
    fresh();
    in.pressed = IN_LAMP_BTN; step();
    CHECK(app_state()->lamp == 1, "button -> lamp on");
    run_room_min(app_cfg()->lamp_min - 1u);
    CHECK(app_state()->lamp == 1, "still on after %u min", app_cfg()->lamp_min - 1u);
    run_room_min(2);
    CHECK(app_state()->lamp == 0, "off after %u+ min with nobody moving", app_cfg()->lamp_min);
}

static void test_ac_hysteresis(void)
{
    printf("\n[4] AC: hysteresis - on at >= aq_on, off at <= aq_off, nothing in between\n");
    fresh();
    cmd("ac 0");                                   /* no minimum time: pure hysteresis */
    in.aq_raw = 650;
    uint32_t n = steps_until(ac_on, 1000u);
    CHECK(app_state()->ac == 1, "air 650 -> AC on after %lu steps = %lu ms (filter settling)",
          (unsigned long)n, (unsigned long)(n * APP_PERIOD_MS));
    CHECK(n * APP_PERIOD_MS <= 500u, "settled within 500 ms (requirement R2)");
    in.aq_raw = 500;  run_room_min(30);
    CHECK(app_state()->ac == 1, "air 500 (between 450 and 600) -> AC stays ON");
    in.aq_raw = 440;  steps_until(ac_off, 1000u);
    CHECK(app_state()->ac == 0, "air 440 -> AC off");
    in.aq_raw = 590;  run_room_min(30);
    CHECK(app_state()->ac == 0, "air 590 (below 600) -> AC stays OFF");

    printf("    a noisy sensor around one threshold: does the relay chatter?\n");
    fresh();
    uint32_t sw0 = app_state()->ac_switches;
    for (int i = 0; i < 50000; i++) {              /* 1000 real s of +-25 noise around 600 */
        in.aq_raw = (int16_t)(600 + (int32_t)(rnd() % 51u) - 25);
        step();
    }
    uint32_t sw = app_state()->ac_switches - sw0;
    CHECK(sw <= 2u, "%lu relay switches in 50 000 noisy steps (limit 2)", (unsigned long)sw);
}

static void test_ac_min_time(void)
{
    printf("\n[5] AC: minimum on/off time protects the compressor\n");
    fresh();
    in.aq_raw = 900;  steps_until(ac_on, 1000u);
    in.aq_raw = 100;
    uint32_t n = steps_until(ac_off, 100000u);
    uint32_t room_ms = n * APP_PERIOD_MS * app_cfg()->speed;
    CHECK(room_ms >= app_cfg()->ac_min_min * MIN_MS - APP_PERIOD_MS * app_cfg()->speed,
          "clean air at once, but AC off only after %lu room s (minimum %u min)",
          (unsigned long)(room_ms / 1000u), app_cfg()->ac_min_min);
}

static void test_sensor_fault(void)
{
    printf("\n[6] fault: the air sensor fails -> AC on (fail-safe), alarm, sound\n");
    fresh();
    in.aq_raw = -4;                                /* adc_read() timeout code */
    uint32_t s0 = sounds;
    step();
    const room_state_t *s = app_state();
    CHECK(s->aq_fault && s->ac && s->alarm, "fault %u, AC %u, alarm %u in ONE step", s->aq_fault, s->ac, s->alarm);
    CHECK(sounds > s0, "the alarm beeped (%lu sounds)", (unsigned long)(sounds - s0));
    room_out_t o; app_outputs(&o);
    CHECK(o.alarm_led == 1, "red LED solid for a sensor fault");
    in.aq_raw = 200;
    run_room_min(10);
    CHECK(!app_state()->aq_fault && !app_state()->alarm, "sensor back -> fault and alarm cleared");

    printf("    the same through the shell (the demo's fault injection)\n");
    fresh();
    cmd("sensor fail"); step();
    CHECK(app_state()->aq_fault && app_state()->ac, "`sensor fail` -> fault, AC on");
    cmd("sensor ok"); run_room_min(5);
    CHECK(!app_state()->aq_fault, "`sensor ok` -> recovered");
}

static void test_alarm(void)
{
    printf("\n[7] alarm: dangerous air beeps every 2 real seconds\n");
    fresh();
    in.aq_raw = 950;
    uint32_t s0 = sounds;
    for (int i = 0; i < 500; i++) { step(); }      /* 10 real seconds */
    uint32_t beeps = sounds - s0;
    CHECK(app_state()->alarm, "air 950 -> alarm");
    CHECK(beeps >= 4u && beeps <= 6u, "%lu beeps in 10 s (expected 5)", (unsigned long)beeps);
}

static void test_vacuum_schedule(void)
{
    printf("\n[8] vacuum: starts at the scheduled time in an empty room, runs clean_min, docks\n");
    fresh();
    cmd("clean 08:30 20");
    run_room_min(29);
    CHECK(app_state()->vac == VAC_DOCKED, "08:29 -> still docked");
    run_room_min(2);
    CHECK(app_state()->vac == VAC_CLEANING, "08:31 -> cleaning (room empty since boot)");
    room_out_t o; app_outputs(&o);
    CHECK(o.vac == 1 && o.vac_led == 1, "motor on, green LED on");
    run_room_min(21);
    CHECK(app_state()->vac == VAC_DOCKED && app_state()->vac_runs == 1u,
          "after 20 min of cleaning: docked, runs = %lu", (unsigned long)app_state()->vac_runs);
    run_room_min(24 * 60);
    CHECK(app_state()->vac_runs == 2u, "one day later it ran again: runs = %lu", (unsigned long)app_state()->vac_runs);
}

static void test_vacuum_safety(void)
{
    printf("\n[9] vacuum SAFETY: motion stops it in the same step; it resumes only when empty\n");
    fresh();
    in.pressed = IN_VAC_BTN; step();
    CHECK(cleaning(), "button B -> cleaning");
    run_room_min(5);
    in.motion = 1; step();
    room_out_t o; app_outputs(&o);
    CHECK(app_state()->vac == VAC_PAUSED && o.vac == 0,
          "motion -> paused, motor output 0 in the SAME 20 ms step");
    uint32_t done = app_state()->vac_done_ms;
    for (int i = 0; i < 200; i++) { step(); }
    CHECK(app_state()->vac_done_ms == done, "while people move, no cleaning time accrues");
    in.motion = 0;
    run_room_min(app_cfg()->empty_min - 1u);
    CHECK(app_state()->vac == VAC_PAUSED, "%u min quiet: still paused", app_cfg()->empty_min - 1u);
    uint32_t n = steps_until(cleaning, 100000u);
    CHECK(cleaning(), "resumed after %u min of quiet (+%lu steps)", app_cfg()->empty_min, (unsigned long)n);
    CHECK(app_state()->vac_stops == 1u, "safety stops counted: %lu", (unsigned long)app_state()->vac_stops);

    printf("    fuzz: 7 room days of random people, random air - is the motor EVER on with motion?\n");
    app_init(0); reset_in(); cmd("clean 09:00 30"); cmd("speed 600"); cmd("empty 5");
    uint32_t bad = 0, steps = 0, runs_seen = 0, lamp_bad = 0;
    uint32_t total = 7u * 24u * 60u * MIN_MS / (APP_PERIOD_MS * 600u);
    uint32_t presence = 0;
    for (uint32_t i = 0; i < total; i++) {
        if (presence == 0 && rnd() % 300u == 0u) { presence = rnd() % 600u; }     /* someone comes in */
        in.motion = (uint8_t)(presence > 0 && rnd() % 4u != 0u);
        if (presence) { presence--; }
        if (rnd() % 5000u == 0u) { in.pir_edges = 1; }
        if (rnd() % 20000u == 0u) { in.pressed |= IN_VAC_BTN; }
        if (rnd() % 20000u == 0u) { in.pressed |= IN_LAMP_BTN; }
        in.aq_raw = (int16_t)(rnd() % 1001u);
        uint8_t moving = (uint8_t)(in.motion || in.pir_edges);
        step();
        steps++;
        room_out_t q; app_outputs(&q);
        if (moving && q.vac) { bad++; }
        if (moving && app_state()->lamp_mode == LAMP_AUTO && !q.lamp) { lamp_bad++; }
        drain_events();
    }
    runs_seen = app_state()->vac_runs;
    CHECK(bad == 0u, "%lu steps (%lu room days): motor on during motion %lu times",
          (unsigned long)steps, 7UL, (unsigned long)bad);
    CHECK(lamp_bad == 0u, "automatic lamp off during motion %lu times", (unsigned long)lamp_bad);
    printf("        (%lu runs finished, %lu safety stops, %lu AC switches)\n", (unsigned long)runs_seen,
           (unsigned long)app_state()->vac_stops, (unsigned long)app_state()->ac_switches);
}

static void test_vacuum_waits(void)
{
    printf("\n[10] vacuum: an occupied room delays the run; never empty -> skipped\n");
    fresh();
    cmd("clean 08:10 20");
    in.motion = 1;
    run_room_min(15);
    CHECK(app_state()->vac == VAC_WAITING, "08:15, people moving -> WAITING");
    in.motion = 0;
    run_room_min(app_cfg()->empty_min + 1u);
    CHECK(cleaning(), "%u min after they left -> cleaning", app_cfg()->empty_min);

    fresh();
    cmd("clean 08:10 20"); cmd("wait 30");
    in.motion = 1;
    run_room_min(60);
    CHECK(app_state()->vac == VAC_DOCKED && app_state()->vac_runs == 0u,
          "busy for 50 min after 08:10 with wait 30 -> skipped, docked");
}

static void test_midnight(void)
{
    printf("\n[11] the clock: midnight wraps, a 00:05 plan still fires\n");
    fresh();
    cmd("time 23:58"); cmd("clean 00:05 10");
    run_room_min(10);
    uint8_t hh, mm; app_clock(&hh, &mm);
    CHECK(hh == 0 && mm >= 7 && mm <= 9 && app_state()->day == 1u, "23:58 + 10 min = %02u:%02u, day %lu",
          hh, mm, (unsigned long)app_state()->day);
    CHECK(cleaning(), "the 00:05 run started after midnight");

    printf("    at speed 3600 (one step = 72 room s) the plan is not jumped over\n");
    fresh();
    cmd("speed 3600"); cmd("clean 13:37 5");
    uint32_t started = 0;
    for (int i = 0; i < 2000 && !started; i++) { step(); started = cleaning(); }
    CHECK(started, "13:37 caught at 72 room s per step");
}

static void test_commands(void)
{
    printf("\n[12] shell commands: good input changes the room, bad input changes nothing\n");
    fresh();
    int r = app_command("time 07:45", reply, sizeof reply);
    uint8_t hh, mm; app_clock(&hh, &mm);
    CHECK(r > 0 && hh == 7 && mm == 45, "time 07:45 -> %02u:%02u  \"%s\"", hh, mm, reply);
    app_command("speed 0", reply, sizeof reply);
    CHECK(app_cfg()->speed == 60, "speed 0 rejected  \"%s\"", reply);
    app_command("aq 500 600", reply, sizeof reply);
    CHECK(app_cfg()->aq_on == 600, "aq ON < OFF rejected (no hysteresis)");
    app_command("aq 700 500 900", reply, sizeof reply);
    CHECK(app_cfg()->aq_on == 700 && app_cfg()->aq_off == 500 && app_cfg()->aq_alarm == 900, "aq 700 500 900  \"%s\"", reply);
    app_command("clean 25:00", reply, sizeof reply);
    CHECK(app_cfg()->clean_at == -1, "clean 25:00 rejected");
    app_command("clean 10:15 45", reply, sizeof reply);
    CHECK(app_cfg()->clean_at == 615 && app_cfg()->clean_min == 45, "clean 10:15 45  \"%s\"", reply);
    CHECK(app_command("dance", reply, sizeof reply) == -1, "unknown word -> -1 (the shell prints help)");
    r = app_command("status", reply, sizeof reply);
    CHECK(r > 0 && r < 420, "status is %d bytes (shell buffer 420)", r);
    printf("%s\n", reply);
}

static void test_events(void)
{
    printf("\n[13] the event log: readable lines, never blocks\n");
    fresh();
    in.motion = 1; step();
    char b[96], first[96] = "", lamp[96] = "";
    while (app_event(b, sizeof b) > 0) {
        if (!first[0]) { strcpy(first, b); }
        if (strstr(b, "lamp ON")) { strcpy(lamp, b); }
    }
    CHECK(strstr(first, "occupied") != 0, "first event: \"%s\"", first);
    CHECK(lamp[0] != '\0', "then: \"%s\"", lamp);
    for (int i = 0; i < 40; i++) { in.pressed = IN_LAMP_BTN; step(); }   /* flood it */
    int k = 0;
    while (app_event(b, sizeof b) > 0) { k++; }
    CHECK(k == 8, "a flood keeps the newest 8 (got %d)", k);
}

static void test_draw_and_telemetry(void)
{
    printf("\n[14] OLED and telemetry: lit pixels, bytes per frame, frames fit 80 bytes\n");
    fresh();
    in.motion = 1; in.aq_raw = 700; step();
    oled_clear(); app_draw();
    int lit = 0;
    for (int y = 0; y < OLED_H; y++) { for (int x = 0; x < OLED_W; x++) { lit += oled_get(x, y); } }
    CHECK(lit > 400, "%d pixels lit on the dashboard", lit);
    i2c_bytes = 0; oled_flush();
    printf("        _lib's oled_flush(): %lu bytes for this frame = %lu ms at Wokwi's ~100 kHz,\n"
           "        and the same again EVERY frame after oled_clear() - longer than the 50 ms period\n",
           (unsigned long)i2c_bytes, (unsigned long)(i2c_bytes * 9u / 100u));

    /* the display task's real flush: 20 Hz for 60 real seconds of a busy room */
    oled_diff_reset();
    fresh(); cmd("speed 60");
    i2c_bytes = 0;
    uint32_t worst = 0;
    for (int f = 0; f < 20 * 60; f++) {
        in.motion = (uint8_t)((f / 100) % 2);      /* people come and go every 5 s */
        in.aq_raw = (int16_t)(300 + (f / 100) * 37 % 500 + (int)(rnd() % 3u));   /* the slider moves every 5 s; +-1 noise */
        step(); step(); step();                    /* 50 ms = 2.5 app steps        */
        uint32_t before = i2c_bytes;
        oled_clear(); app_draw(); oled_diff_flush();
        uint32_t one = i2c_bytes - before;
        if (f > 0 && one > worst) { worst = one; }
        drain_events();
    }
    uint32_t per_s = i2c_bytes / 60u;
    CHECK(per_s * 9u / 100u <= 250u, "oled_diff_flush(): %lu bytes/s = %lu ms of I2C per second (limit 250 ms = 25 %%)",
          (unsigned long)per_s, (unsigned long)(per_s * 9u / 100u));
    printf("        worst single frame %lu bytes = %lu ms (frame period 50 ms)\n",
           (unsigned long)worst, (unsigned long)(worst * 9u / 100u));

    char body[80];
    int longest = 0;
    app_init(0); reset_in(); cmd("speed 3600");
    for (int i = 0; i < 100000; i++) {
        in.motion = (uint8_t)(rnd() % 2u);
        in.aq_raw = (int16_t)((int32_t)(rnd() % 1100u) - 50);
        step();
        int n = app_telemetry(body, sizeof body);
        if (n > longest) { longest = n; }
        drain_events();
    }
    CHECK(longest < 80, "longest $ROOM/$CFG body %d bytes", longest);
}

/* Does the OLED's page 2 (rows 16..23) show `word` at the right edge?  Draws
 * the word alone on a cleared screen and compares those pixels. */
static int oled_shows_word(const char *word)
{
    oled_clear(); app_draw();
    uint8_t want[8][36], got[8][36];
    int wx = OLED_W - 6 * (int)strlen(word);
    for (int y = 0; y < 8; y++) { for (int x = 0; x < 36 && wx + x < OLED_W; x++) { got[y][x] = (uint8_t)oled_get(wx + x, 16 + y); } }
    oled_clear(); oled_text(wx, 16, word, OLED_ON);
    for (int y = 0; y < 8; y++) { for (int x = 0; x < 36 && wx + x < OLED_W; x++) { want[y][x] = (uint8_t)oled_get(wx + x, 16 + y); } }
    for (int y = 0; y < 8; y++) { for (int x = 0; x < 36 && wx + x < OLED_W; x++) { if (want[y][x] != got[y][x]) { return 0; } } }
    return 1;
}

static void test_air_word(void)
{
    printf("\n[16] is the air bad?  one word on the OLED and in the shell\n");
    static const struct { int16_t raw; const char *word; } cases[] = {
        {100, "OK"}, {500, "FAIR"}, {700, "BAD"}, {900, "ALARM"}, {1000, "ALARM"},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fresh();
        in.aq_raw = cases[i].raw;
        for (int k = 0; k < 200; k++) { step(); }      /* filter settled */
        const char *w = app_air_word(app_state()->aq_shown);
        CHECK(strcmp(w, cases[i].word) == 0 && oled_shows_word(w),
              "air %d -> \"%s\" on the OLED's right edge", app_state()->aq, w);
    }
    fresh(); cmd("ac off"); in.aq_raw = 1000;           /* the longest line: forced, 4 digits */
    for (int k = 0; k < 200; k++) { step(); }
    CHECK(oled_shows_word("ALARM"), "AC forced off at air 1000: \"ALARM\" still fits");
    fresh(); cmd("sensor fail"); step();
    CHECK(strcmp(app_air_word(app_state()->aq), "FAULT") == 0, "failed sensor -> \"FAULT\"");
    fresh(); in.aq_raw = 700;
    for (int k = 0; k < 200; k++) { step(); }
    cmd("aq");
    CHECK(strstr(reply, "= BAD") != 0, "`aq` -> \"%s\"", reply);
}

static int ac_is_off(void) { return !app_state()->ac; }

static void test_air_model(void)
{
    printf("\n[17] room air model: the AC cleans the air by itself (airsim)\n");
    fresh(); cmd("airsim on");
    CHECK(app_cfg()->airsim == 1 && app_cfg()->ac_clean == 30, "airsim on, the AC removes %u per room minute", app_cfg()->ac_clean);
    in.aq_raw = 100; run_room_min(2);
    int16_t clean = app_state()->aq;
    CHECK(clean >= 90 && clean <= 100, "clean room: air %d (sensor 100, airing out slowly)", clean);

    in.aq_raw = 700;                                   /* smoke: the sensor jumps by 600 */
    uint32_t n = steps_until(ac_on, 1000u);
    int16_t peak = app_state()->aq;
    CHECK(app_state()->ac && peak >= 600, "smoke -> air %d, AC on after %lu ms", peak, (unsigned long)(n * APP_PERIOD_MS));

    uint32_t steps = steps_until(ac_is_off, 100000u);
    uint32_t room_s = steps * APP_PERIOD_MS * app_cfg()->speed / 1000u;
    CHECK(!app_state()->ac && room_s >= 6u * 60u && room_s <= 12u * 60u,
          "the AC cleaned the room: off after %lu room s = %lu real s at x60 (sensor still 700)",
          (unsigned long)room_s, (unsigned long)(room_s / 60u));
    CHECK(app_state()->aq <= 450 && strcmp(app_air_word(app_state()->aq), "FAIR") == 0,
          "air %d -> \"%s\": below the off line, above OK", app_state()->aq, app_air_word(app_state()->aq));
    int16_t a0 = app_state()->aq;
    run_room_min(10);
    CHECK(!app_state()->ac && app_state()->aq < a0 && app_state()->aq > a0 - 40,
          "AC off: the room airs out slowly by itself, %d -> %d in 10 min", a0, app_state()->aq);

    in.aq_raw = 100;                                   /* the window opens: sensor -600 */
    run_room_min(1);
    CHECK(app_state()->aq == 0 && strcmp(app_air_word(app_state()->aq), "OK") == 0,
          "fresh air (sensor -600) -> air %d, \"OK\"", app_state()->aq);

    printf("    alarm-level smoke takes longer; a faster AC cleans sooner\n");
    fresh(); cmd("airsim on"); in.aq_raw = 100; run_room_min(1);
    in.aq_raw = 950; steps_until(ac_on, 1000u);
    uint32_t slow = steps_until(ac_is_off, 200000u) * APP_PERIOD_MS * app_cfg()->speed / 60000u;
    fresh(); cmd("airsim on"); cmd("airsim 90"); in.aq_raw = 100; run_room_min(1);
    in.aq_raw = 950; steps_until(ac_on, 1000u);
    uint32_t fast = steps_until(ac_is_off, 200000u) * APP_PERIOD_MS * app_cfg()->speed / 60000u;
    CHECK(slow > fast && fast >= 3u, "from 950: %lu room min at 30/min, %lu at 90/min (3 min minimum)",
          (unsigned long)slow, (unsigned long)fast);

    printf("    airsim off: the air is the sensor (a real board)\n");
    fresh(); in.aq_raw = 700; run_room_min(30);
    CHECK(app_state()->ac && app_state()->aq >= 695, "model off: air %d after 30 min, AC still on", app_state()->aq);
    char body[96];
    int len = 0;
    for (int i = 0; i < 10; i++) { len = app_telemetry(body, sizeof body); }
    CHECK(strncmp(body, "CFG,", 4) == 0 && len < 80, "$CFG carries airsim, rate, sensor (%d bytes)", len);
    uint16_t keep = app_cfg()->ac_clean;
    cmd("airsim 0");
    CHECK(app_cfg()->ac_clean == keep, "`airsim 0` refused (rate %u kept)", app_cfg()->ac_clean);
}

static void test_health(void)
{
    printf("\n[15] health: the watchdog logic feeds, starves and forces on time (template)\n");
    health_t h;
    health_init(&h, 4, 1500, 0);
    uint32_t now = 0;
    int v = -1;
    for (now = 10; now <= 1000; now += 10) {
        health_beat(&h, 0);
        if (now % 20 == 0)  { health_beat(&h, 1); }
        if (now % 50 == 0)  { health_beat(&h, 2); }
        if (now % 100 == 0) { health_beat(&h, 3); }
        if (now % 250 == 0) { v = health_check(&h, now); }
    }
    CHECK(v == HEALTH_FEED && h.feeds == 4u, "all beating: verdict %d, %lu feeds in 1 s", v, (unsigned long)h.feeds);
    uint32_t force_at = 0;
    for (; now <= 4000 && !force_at; now += 10) {
        health_beat(&h, 0);
        if (now % 20 == 0)  { health_beat(&h, 1); }
        if (now % 100 == 0) { health_beat(&h, 3); }
        if (now % 250 == 0 && health_check(&h, now) == HEALTH_FORCE) { force_at = now; }
    }
    CHECK(h.missing == (1u << 2) && force_at == 2500u, "display hung at 1000 ms: missing 0x%02lX, reset forced at %lu ms",
          (unsigned long)h.missing, (unsigned long)force_at);
}

int main(void)
{
    printf("host tests for \"%s\" and the health monitor\n", APP_NAME);
    test_boot();
    test_lamp();
    test_lamp_manual();
    test_ac_hysteresis();
    test_ac_min_time();
    test_sensor_fault();
    test_alarm();
    test_vacuum_schedule();
    test_vacuum_safety();
    test_vacuum_waits();
    test_midnight();
    test_commands();
    test_events();
    test_draw_and_telemetry();
    test_health();
    test_air_word();
    test_air_model();
    printf("\n%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
