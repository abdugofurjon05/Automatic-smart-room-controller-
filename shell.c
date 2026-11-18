/*
 * shell.c - type commands in the serial monitor (Wokwi) or the station.
 *
 * ROOM (parsed by app.c's app_command(), under app_lock):
 *   status                     everything at once
 *   time HH:MM                 set the room clock
 *   speed N                    room minutes per real minute (1..3600)
 *   clean HH:MM [min]          daily cleaning time [and length]
 *   clean now | clean off      start as soon as the room is empty | no plan
 *   lamp N | on | off | auto   timeout in minutes, or a manual override
 *   empty N                    minutes without motion before "empty"
 *   wait N                     how long a run may wait for an empty room
 *   aq ON OFF [ALARM]          AC thresholds (0..1000, ON > OFF: hysteresis)
 *   ac auto | on | off | N     AC mode, or its minimum on/off time
 *   sensor fail | ok           inject / remove an air-sensor fault
 *
 * SYSTEM (the template's health shell):
 *   stats  health  scan  hang <task>  spin <task>  reset  quiet  loud
 *
 * Lines that start with '$' are FRAMES from the station, answered with
 * silence: $KEY (kbd.h) and $MIRROR (mirror.h).
 */
#include <stdio.h>
#include <string.h>
#include "stm32c031xx.h"
#include "os.h"
#include "uart.h"
#include "i2c.h"
#include "oled.h"
#include "wdog.h"
#include "kbd.h"
#include "mirror.h"
#include "app.h"
#include "room_io.h"
#include "tm1637.h"
#include "oled_diff.h"
#include "sys.h"

static uint32_t prev_ticks[OS_MAX_TASKS], prev_now;
static char     reply[420];        /* static: off the shell's stack; `status` fits */

static void cmd_help(void)
{
    say("room   : status | time HH:MM | speed N | clean HH:MM [min] | clean now | clean off\n"
        "         lamp N|on|off|auto | empty N | wait N | aq ON OFF [ALARM] | ac auto|on|off|N\n"
        "         sensor fail|ok | aq cal (this air is clean) | airsim on|off|N (room air model)\n"
        "system : stats | health | scan | hang <task> | spin <task> | reset | quiet | loud\n");
}

static void cmd_stats(void)
{
    uint32_t now = os_ticks(), span = now - prev_now;
    if (span == 0u) { span = 1u; }
    say("over the last %lu ms:\n", (unsigned long)span);
    say("task     pri  cpu%%   stack used/size   period  runs  resp avg/max us  late  over\n");
    for (uint32_t i = 0; i < os_task_count(); i++) {
        os_task_t *t = os_task(i);
        uint32_t pm = (t->ticks - prev_ticks[i]) * 1000u / span;    /* per mille */
        prev_ticks[i] = t->ticks;
        const prof_t *p = 0;
        for (uint32_t k = 0; k < T_WATCHED; k++) {
            if (strcmp(prof[k].name, t->name) == 0) { p = &prof[k]; }
        }
        if (p && p->runs) {
            say("%-8s %3u %3lu.%lu %5lu/%-5lu words %4lu ms %5lu %6lu/%-6u %4u ms %4lu\n",
                t->name, (unsigned)t->base_prio, (unsigned long)(pm / 10u), (unsigned long)(pm % 10u),
                (unsigned long)os_stack_used(t), (unsigned long)t->stack_words,
                (unsigned long)p->period_ms, (unsigned long)p->runs,
                (unsigned long)(p->resp_sum_us / p->runs), (unsigned)p->resp_max_us,
                (unsigned)p->late_max_ms, (unsigned long)p->overruns);
        } else {
            say("%-8s %3u %3lu.%lu %5lu/%-5lu words\n",
                t->name, (unsigned)t->base_prio, (unsigned long)(pm / 10u), (unsigned long)(pm % 10u),
                (unsigned long)os_stack_used(t), (unsigned long)t->stack_words);
        }
    }
    const volatile uart_stats_t *u = uart_stats();
    say("switches %lu, i2c errors %lu, oled %lu bytes in %lu pages, uart tx waits %lu, rx dropped %lu\n",
        (unsigned long)os_switches(), (unsigned long)i2c_errors,
        (unsigned long)oled_diff_bytes(), (unsigned long)oled_diff_pages(),
        (unsigned long)u->tx_waits, (unsigned long)u->rx_dropped);
    say("pir edges (EXTI) %lu, tm1637 missing ACKs %lu\n",
        (unsigned long)io_pir_total(), (unsigned long)tm1637_acks_missing());
    for (uint32_t k = 0; k < T_WATCHED; k++) { prof_request_clear(&prof[k]); }
    prev_now = now;
}

static void cmd_health(void)
{
    say("heartbeats:");
    for (uint32_t k = 0; k < T_WATCHED; k++) {
        say(" %s=%lu", prof[k].name, (unsigned long)health.beats[k]);
    }
    say("\nwatchdog fed %lu times, %lu checks starved, missing now 0x%02lX\n",
        (unsigned long)health.feeds, (unsigned long)health.starved_checks,
        (unsigned long)health.missing);
    say("last reset: %s (CSR2 0x%08lX)\n", wdog_reset_cause(boot_flags),
        (unsigned long)boot_flags);
}

static void cmd_scan(void)
{
    char line[96];
    int n = snprintf(line, sizeof line, "I2C:");
    for (uint8_t a = 0x08; a <= 0x77; a++) {
        os_mutex_lock(&bus_lock);
        int rc = i2c_probe(a);
        os_mutex_unlock(&bus_lock);
        if (rc == I2C_OK && n < (int)sizeof line - 6) {
            n += snprintf(line + n, sizeof line - (size_t)n, " 0x%02X", a);
        } else if (rc == I2C_TIMEOUT) {
            say("I2C: timeout at 0x%02X - bus stuck?\n", a);
            return;
        }
    }
    say("%s%s\n", line, n == 4 ? " nothing answered" : "");
}

static int inject(volatile uint32_t *mask, const char *name, const char *what)
{
    for (uint32_t k = 0; k < T_WATCHED; k++) {
        if (strcmp(prof[k].name, name) == 0) {
            say("%s: %s - watch `health`, LD4 and the screen\n", what, name);
            *mask |= 1u << k;
            return 1;
        }
    }
    say("tasks: input app display telem\n");
    return 0;
}

void print_keys(void) { say("%s", KEYS_HELP); }

/* A line from the station.  1 if it was one of its frames (handled, never
 * answered), 0 to let the command parser see it. */
static int station_frame(const char *line)
{
    if (kbd_is_key(line)) {
        os_mutex_lock(&kbd_lock);
        int cmd = kbd_frame(&kbd, line, os_ticks());
        os_mutex_unlock(&kbd_lock);
        if (cmd == KBD_HELP) { print_keys(); }
        return 1;
    }
    os_mutex_lock(&mirror_lock);
    int m = mirror_frame(line, os_ticks());
    os_mutex_unlock(&mirror_lock);
    return m;
}

void task_shell(void *arg)
{
    (void)arg;
    char line[40];        /* >= KBD_LINE_MAX (24): the longest $KEY line fits */
    uint32_t n = 0;
    for (;;) {
        char c = (char)uart_getc();                  /* blocks: no CPU used */
        if (c == '\b' || c == 0x7F) { if (n) { n--; } continue; }
        if (c != '\r' && c != '\n') { if (n < sizeof line - 1u) { line[n++] = c; } continue; }
        if (n == 0) { continue; }
        line[n] = '\0';
        n = 0;
        if (line[0] == '$' && station_frame(line)) { continue; }
        if      (strcmp(line, "help")   == 0) { cmd_help(); }
        else if (strcmp(line, "stats")  == 0) { cmd_stats(); }
        else if (strcmp(line, "health") == 0) { cmd_health(); }
        else if (strcmp(line, "scan")   == 0) { cmd_scan(); }
        else if (strncmp(line, "hang ", 5) == 0) { inject(&fault_hang, line + 5, "hang"); }
        else if (strncmp(line, "spin ", 5) == 0) { inject(&fault_spin, line + 5, "spin"); }
        else if (strcmp(line, "aq cal") == 0) {
            air_recal = 1;
            say("aq cal: the next 0.5 s is clean air (was raw %d, baseline %d)\n",
                (int)air_raw, (int)air_base);
        }
        else if (strcmp(line, "quiet")  == 0) { tel_quiet = 1; say("quiet: no $ROOM/$SYS frames - type loud to resume\n"); }
        else if (strcmp(line, "loud")   == 0) { tel_quiet = 0; say("loud: $ROOM, $CFG and $SYS on\n"); }
        else if (strcmp(line, "reset")  == 0) {
            say("reset\n");
            os_delay(20);
            NVIC_SystemReset();
        } else {
            os_mutex_lock(&app_lock);
            int r = app_command(line, reply, sizeof reply);
            os_mutex_unlock(&app_lock);
            if (r >= 0) { say("%s\n", reply); }
            else        { say("unknown: %s\n", line); cmd_help(); }
        }
    }
}
