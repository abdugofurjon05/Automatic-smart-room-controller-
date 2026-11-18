# Smart Room Controller — SOC3050 final project, Track D

**It runs a room by itself, so that lights, air and cleaning need no switch:**
the lamp follows people, the air conditioner follows the air, and a vacuum
robot cleans at the time you set — only in an empty room, and it stops the
moment anyone moves.

Target: **ST Nucleo-C031C6** (STM32C031C6, Cortex-M0+, 48 MHz, 32 KB flash,
12 KB RAM) — the course's board — built on the lesson 19 template (RTOS tasks,
watchdog, shell). Bare-metal C on CMSIS registers; no HAL.

| Rule | Input | Output | Behaviour |
|---|---|---|---|
| **Lamp** | PIR motion sensor (PB0, EXTI) | lamp relay (PB1) | on at motion, off after `lamp_min` (5) min with no motion. Button A = manual on/off; the override ends once the room is quiet `lamp_min`. |
| **Air** | MQ-2 gas sensor (PA4, ADC) | AC relay (PA7), alarm LED, buzzer | AC on at air ≥ 600, off at ≤ 450 (**hysteresis**), and never switched sooner than 3 min after the last switch (compressor protection). Air ≥ 850 or a failed sensor: alarm. |
| **Vacuum** | room clock + PIR | stepper motor via A4988 (PA8/PA9), green LED | at `clean_at` (08:30) it waits for an **empty** room (no motion for 10 min), cleans 20 min, docks. **Motion while cleaning stops the motor in the same 20 ms step**; it resumes when the room is empty again. |

The room has its own clock that runs **60× faster** than real time
(1 real second = 1 room minute), so a whole day takes 24 real minutes —
`speed 600` makes it 2.4. The clock shows on a TM1637 7-segment display and on
the OLED.

---

## Documents

- **[Project report (PDF)](docs/Smart_Room_Controller_Report.pdf)** — the
  full write-up: requirements, hardware, software architecture, every rule,
  testing and results, problems found, limitations
  ([HTML version](docs/report.html)).
- **[Presentation slides (PDF)](docs/Smart_Room_Controller_Slides.pdf)**
  ([HTML version](docs/slides.html): open it in a browser, arrow keys to
  move, `F` for full screen).

## What is in this folder

Everything needed to build, test and simulate, except the compiler:

| | |
|---|---|
| `*.c`, `*.h` | the project: the room's rules (`app.c`) and the platform |
| `lib/` | the RTOS, UART, I²C, OLED, ADC, buttons, buzzer, station-key and OLED-mirror drivers (from the SOC3050 course) |
| `startup/` | the STM32C031C6 vector table and reset code, and the linker script |
| `cmsis/` | the Arm CMSIS core headers and ST's register definitions for the chip |
| `station/` | the PC ground station (Python + Tk) with the smart-room view |
| `host/` | the PC tests of the room's logic |
| `docs/` | the report, the slides, their figures |

**The compiler** — `arm-none-eabi-gcc` (built with 15.2.1, xPack) — is
found by `build.bat` in this order: the folder in `%ARM_GCC_PATH%`; the
SOC3050 course repository cloned next to this folder
(`..\soc3050code\tools\arm-toolchain\bin`); or `arm-none-eabi-gcc` on PATH
([xPack](https://github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack/releases)
or Arm GNU Toolchain).

## Run it

```
.\build.bat                 FLASH 30024 B / 32 KB, RAM 11224 B / 12 KB, zero warnings
./build.sh                  the same, from Git Bash / Linux / macOS (identical Main.bin)
```

Then in VS Code (with the Wokwi extension): open this folder, **F1 →
"Wokwi: Start Simulator"**. The whole room is already wired in
`diagram.json`. (No extension? `simulate.bat` opens the browser route.)

**The big picture (optional, recommended for the demo):** with the
simulation running, from this folder ([uv](https://docs.astral.sh/uv/)
fetches Python and pyserial on first use):

```
uv run station/station.py --view smartroom
```

The room is drawn from above: the lamp lights the floor, the PIR's cone flashes
when someone moves, the AC blows, smoke thickens with the air index, the robot
drives its lanes, and a 24-hour timeline shows the day. Click the picture and
the keyboard drives the board: **`s`** someone moves (hold), **`a`** lamp
button, **`b`** vacuum button, **`1`–`5`** air quality (1 clean … 5 smoke).

**Is the air bad right now?** One word says it, the same on the OLED (right
end of the AC line), in the station's *air quality* card, and in the shell's
`aq` and `status` replies:

| Air index | Word | What the board does |
|---|---|---|
| below `aq_off` (450) | **OK** | AC not needed |
| `aq_off` … `aq_on` (450–599) | **FAIR** | AC keeps what it has (hysteresis) |
| `aq_on` … `aq_alarm` (600–849) | **BAD** | AC on; the station's header shows **AIR BAD** |
| `aq_alarm` and up (850+) | **ALARM** | AC on, red LED blinks, beep every 2 s; header blinks **AIR ALARM** |
| no reading | **FAULT** | AC on (fail-safe), red LED solid |

To make the air bad on purpose: press **`4`** (index 700 → BAD) or **`5`**
(900 → ALARM) in the station, **`1`** to clean it again — or drag the Wokwi
gas sensor's *ppm* slider up. The index is measured from the clean-air
baseline taken at boot (the station shows it as *clean air 885* under the
gauge), so 0 means "as clean as at boot". If the slider barely moves the
index, put it all the way down, type `aq cal`, then drag it up.

**Does the AC clean the air? — the room air model.** In a simulator nothing
cleans the air: the sensor reads whatever its slider says. So the firmware
gives the room an air of its own (`airsim on`, the default):

- a **change** in the sensor is pollution coming in (it rose) or fresh air (it
  fell) — the room's air moves by the same amount;
- while the **AC is on** it removes **30** air index per room minute
  (`airsim N` changes it); with the AC off the room airs out by itself, 3 per
  minute.

So smoke at 700 → AC on → the air falls to 450 in about **8 room minutes =
8 real seconds** at ×60 → AC off, by itself. The station's air card counts it
down (*AC cleaning: ≤ 450 in ~8 s*). From 950 (alarm) it takes ~16 room
minutes. On a real board the sensor measures the real room: type `airsim off`.

**When does the robot clean?** Press **SET TIME** on the station's vacuum
card. A window opens: pick the hour and minute (or a quick button: 07:00 …
22:00, *in 5 min*), the length in minutes, and press **SAVE SCHEDULE**
(Enter). It shows when the next run will be — today or tomorrow, in room
minutes and real seconds — and sends the board `clean HH:MM N`; it says
*board confirmed* only once the board's next `$CFG` frame carries the new
plan. **Clean now** sends `clean now`, **No schedule** sends `clean off`.

**Host tests** (the room's logic on the PC, a week of room time in under a
second):

```
host\run.bat                81 checks, 0 failed
```

`run.bat` uses `gcc` if it is on PATH; otherwise it fetches zig's C compiler
through `uv` (nothing is installed system-wide).

---

## Demo script (≈ 5 minutes)

| # | Do | See |
|---|---|---|
| 1 | Start the simulation | Serial banner lists every pin; OLED dashboard; clock **08:00** on the 7-segment display, colon blinking |
| 2 | Click the **PIR** → *Simulate motion* | Lamp relay clicks, **yellow LED on**, OLED `LAMP ON motion`, header `OCCUPIED`, log `[08:0x lamp ON - motion]` |
| 3 | Wait ~5 s (5 room min) | Lamp off by itself: `[.. lamp OFF - no motion]` |
| 4 | Drag the **gas sensor**'s ppm slider up (or type `aq` to see the reading) | Air number climbs; above 600 the **AC relay** closes, **blue LED on**. Move it back a little: the AC **stays on** until ≤ 450 — that is the hysteresis |
| 5 | Wait for **08:30** (or type `clean now`) | Robot starts: **stepper turns**, green LED on, `VAC CLEAN 3/20m` with a progress bar |
| 6 | While it cleans, click the PIR | **Motor stops at once**, green LED blinks fast, `[.. vacuum - STOP: motion! (safety)]`, buzzer. 10 s after motion ends it resumes |
| 7 | Type `sensor fail` | Fault: AC forced on (fail-safe), **red LED solid**, alarm beeps every 2 s. `sensor ok` recovers |
| 8 | Type `hang display` | Health task stops feeding the watchdog; ~1.5 s later the board resets (Wokwi has no IWDG: software reset). All relays boot OFF |
| 9 | Type `stats` | Per-task CPU %, stack high-water marks, response times — the measurement table |

Useful: `time 08:25` jumps the clock, `speed 600` runs a day in 2.4 minutes,
`status` prints everything.

---

## The circuit

| Pin | Part | Notes |
|---|---|---|
| PB0 | PIR motion sensor OUT | input, pull-down, **EXTI line 0** rising edge |
| PA4 | MQ-2 gas sensor AOUT | ADC channel 4, read 100×/s, filtered |
| PB4 / PB5 | button A (lamp) / button B (vacuum) | pull-up, debounced (2 samples) |
| PB1 | lamp **relay** IN | relay COM-NO switches the lamp |
| PA7 | AC **relay** IN | relay COM-NO switches the AC |
| PA8 / PA9 | A4988 STEP / DIR | 100 steps/s while cleaning; DIR flips every lane |
| PB10 / PB2 | green VAC LED / red ALARM LED | |
| PA6 | buzzer | TIM3 CH1 PWM |
| PB8 / PB9 | SSD1306 OLED (I²C1, 0x3C) | the dashboard |
| PB13 / PB14 | TM1637 clock CLK / DIO | bit-banged, its own protocol |
| PA2 / PA3 | USART2 → serial monitor / station | 115200 baud |
| PA5 | LD4 | blinks while the watchdog is fed |

**How does a 3.3 V pin turn on an air conditioner?** Through a **relay**: the
pin drives the relay's coil (via the module's transistor) and the relay's
contact switches the AC's mains circuit — the two circuits never touch. On a
real unit the contact replaces the thermostat's call wire or switches the
unit's supply; a modern split AC is driven instead by an **IR LED** replaying
its remote's codes. In Wokwi the relay's contact switches an LED that stands
for the AC (and another for the lamp). The relays are set to
`"transistor": "pnp"` so that IN high = contact closed.

---

## Shell (Wokwi serial monitor, or the station's command line)

| Command | Does |
|---|---|
| `status` | everything at once |
| `time HH:MM` | set the room clock |
| `speed N` | room minutes per real minute, 1..3600 (default 60) |
| `clean HH:MM [min]` / `clean now` / `clean off` | daily cleaning time and length / start when empty / no plan |
| `lamp N` / `lamp on\|off\|auto` | lamp timeout (min) / manual override |
| `empty N` | minutes without motion before the room counts as empty (default 10) |
| `wait N` | how long a run may wait for an empty room before it is skipped (120) |
| `aq` | the air now and its word, e.g. `air 700 = BAD (OK below 450, FAIR below 600, …)` |
| `aq ON OFF [ALARM]` | AC thresholds, e.g. `aq 600 450 850` (needs ON ≥ OFF + 20) |
| `ac auto\|on\|off` / `ac N` | AC mode / minimum on-off time (min) |
| `sensor fail\|ok` | inject / remove an air-sensor fault |
| `aq cal` | take the air now as clean (the gas sensor's baseline) |
| `airsim on\|off` / `airsim N` | the room air model on/off / how much the AC cleans per room minute (default 30) |
| `stats` `health` `scan` `hang <task>` `spin <task>` `reset` `quiet` `loud` | the template's system commands |

---

## Architecture

| Task | Rate | Prio | Work | Beats watchdog |
|---|---|---|---|---|
| input | 100 Hz | 5 | PIR level + EXTI edges, buttons, gas ADC, station keys; buzzer; vacuum STEP | yes |
| app | 50 Hz | 4 | `app_step()`: the three rules; writes relays, LEDs, DIR | yes |
| telem | 10 Hz | 3 | `$ROOM`/`$CFG` frames, event log lines, `$SYS` and `$CPU` 1 Hz | yes |
| display | ≤ 20 Hz, best effort | 2 | OLED dashboard (only changed pages), TM1637 clock; rests 50 ms after every frame | yes |
| health | 4 Hz | 1 | feeds the IWDG only if all four beat | — |
| shell | on input | 1 | commands | — |

| Shared data | Between | Protection |
|---|---|---|
| room inputs | input → app | 2-line critical section; edges and motion are **sticky** until the app takes them |
| `vac_run` | app → input | one byte, one writer |
| sound request | app → input | one-slot mailbox |
| room state | app, display, telem, shell | `app_lock` mutex |
| I²C1 | display, shell (`scan`) | `bus_lock` |
| UART | everyone | `print_lock`, whole lines |
| PIR edge count | ISR → input | one aligned 32-bit counter, one writer |
| relay / LED / STEP pins | app / input | `BSRR` single store: no read-modify-write race |

**The logic is pure C** (`app.c`): no registers, no RTOS, time only from
`dt_ms`. That is what lets `host/test_app.c` run the same file on the PC.

**One design fix found by the host test:** the template's `oled_flush()`
resends every page that `oled_clear()` touched — 1 KB, ≈ 95 ms on Wokwi's
~100 kHz I²C, every frame, which is longer than the display task's 50 ms
period (the task would never sleep and would starve the health task). The
dashboard therefore keeps one row per OLED page and `oled_diff.c` sends only
pages whose **hash** changed: 67 ms of I²C per second instead of > 550.

**A second fix, found in Wokwi (first run, 2026-11-17).** The board's own
`$SYS` showed idle 0 % and the watchdog fed only twice since boot, while the
higher tasks ran: something at priority ≥ 2 never slept, so `health` and the
`shell` (the station's keys, `$MIRROR`) starved. The display task now rests a
**full period after every frame** (`os_delay`) instead of keeping a fixed grid
(`os_delay_until`): a slow frame can only make the dashboard later, never
starve the tasks below it. `$CPU` (1 Hz) reports every task's share so the
station shows any hog at once. The health task's fallback reset no longer
ends in CMSIS's `for(;;)` either, which would have spun forever where the
simulator ignores a reset request.

**The gas sensor is calibrated, like a real MQ-2.** Wokwi's sensor reads
≈ 885/1000 at its default 400 ppm, which put the room in an alarm from boot.
The first 0.5 s after boot is taken as clean air (an MQ-2's R0), and the air
index is how far the reading has climbed from there to the top of the range:
0 = clean, 1000 = the sensor's maximum. `aq cal` re-takes the baseline.

---

## Theory used, by lesson

| Lesson | Where |
|---|---|
| 03 Concurrency | `volatile` ISR counter with one writer; sticky edges; BSRR instead of `ODR \|=` |
| 04 Startup | the weak-alias vector table: `EXTI0_1_IRQHandler` replaces `Default_Handler` |
| 05 GPIO & interrupts | PIR on EXTI (EXTICR port select, RTSR1, RPR1 write-1-to-clear, NVIC); pull-ups/downs; analog reset state |
| 06 Timers | SysTick tick; TIM3 PWM buzzer; TIM14 profiling; STEP pulse timing |
| 07 RTOS | six tasks, fixed priorities, mutexes with priority inheritance, `os_delay_until` |
| 08 UART | interrupt UART, checksummed `$ROOM` frames, the shell |
| 09 Sensors & buses | ADC (gas sensor), I²C (OLED), a second 2-wire protocol bit-banged (TM1637) |
| 10 Fixed point | Q4 exponential filter on the air reading — no floats anywhere |
| 11 Faults & watchdog | health heartbeats → IWDG; reset cause; fault injection |
| 12 OLED | framebuffer, pages, I²C cost per frame |

---

## Requirements and results

| # | Requirement | Limit | Measured | Method | Pass |
|---|---|---|---|---|---|
| R1 | Lamp reacts to motion | same app step (≤ 20 ms) after the input task sees it | same step | host test [2] | ✔ |
| R2 | AC reacts to bad air | ≤ 500 ms | 20 ms | host test [4] | ✔ |
| R3 | AC relay does not chatter on a noisy sensor | ≤ 2 switches in 1000 s of ±25 noise at the threshold | 1 | host test [4] | ✔ |
| R4 | Vacuum never runs while someone moves | 0 steps with motor on during motion | 0 in 7 room days of random people | host fuzz [9] | ✔ |
| R5 | Lamp timeout accuracy | off within one step after `lamp_min` | 300.0 s room (limit 300 s, step 1.2 s) | host test [2] | ✔ |
| R6 | Schedule never missed, even at speed 3600 | run starts | started | host test [11] | ✔ |
| R7 | OLED I²C load | ≤ 25 % of bus time | 6.7 % (748 B/s) | host test [14] | ✔ |
| R8 | CPU and stacks on the board | idle ≥ 50 %, every stack ≤ 75 %, no `over` | idle **43 %** in Wokwi (display task 52 %: polled I²C at Wokwi's ~100 kHz); stacks not yet read | station's `$CPU` card, 2026-11-17 run | ✘ in Wokwi |
| R9 | Motion → motor off on the board | ≤ 40 ms (input 10 + app 20 + margin) | *to measure* | `stats` resp max of input + app | — |

## Faults and their defined behaviour

| Fault | Behaviour | Shown by |
|---|---|---|
| Someone moves while the robot cleans | motor stops in the same step; resumes after 10 quiet min | demo step 6, host [9] |
| Air sensor fails (the ADC does not start at boot, or `sensor fail`) | AC on (fail-safe ventilation), red LED solid, beep every 2 s; recovers by itself | demo step 7, host [6] |
| A single ADC read times out mid-run | **not yet a fault**: `pad_read()` reports it as 0 = clean air (see the report, *Limitations*) | — |
| A task hangs or spins (`hang display`) | watchdog not fed → reset in ≤ 1.5 s; relays boot OFF | demo step 8, host [15] |
| OLED missing | runs without it (`oled: no ACK`), everything else works | banner |
| Room never empties at cleaning time | run skipped after `wait_min`, logged | host [10] |

## Memory

`FLASH 30024 B / 32768 (91.6 %)`, `RAM 11224 B / 12288 (91.3 %)` — stacks:
input 160, app 224, telem 288, display 224, health 256, shell 320 words.
Check the high-water marks with `stats`.

---

## Files

| | |
|---|---|
| `app.c`, `app.h` | **the room's rules** — pure C, host-tested |
| `Main.c`, `sys.h`, `shell.c` | the platform: tasks, locks, watchdog, commands |
| `room_io.c/.h` | PIR (EXTI), relays, LEDs, A4988 STEP/DIR |
| `tm1637.c/.h` | the 7-segment clock, bit-banged |
| `oled_diff.c/.h` | send only OLED pages that changed |
| `health.c`, `wdog.c`, `prof.c` | from the template, unchanged |
| `host/test_app.c`, `host/run.bat` | 81 checks on the PC |
| `diagram.json`, `wokwi.toml` | the Wokwi circuit and config |
| `station/station.py`, `station/views/l19_smart_room.py` | the ground station and its room view (air verdict, SET TIME window) |
| `lib/`, `startup/`, `cmsis/` | course drivers, startup code and register headers, carried so the project builds on its own |
| `build.bat`, `build.sh` | the build (Windows / Git Bash, Linux, macOS) |

## Wokwi: what is verified, what is not

First run (2026-11-17): the room clock, the schedule (the 08:30 run started
and finished by itself), the AC rule and the telemetry all worked; the CPU
starvation and the gas scale above were found and fixed. Still to check on
the next run:

- **CPU.** The station's *board health* card: idle should now be well above
  0 % and the watchdog *fed*. If a task still takes the CPU, its bar shows it.
- **Gas sensor range.** Wokwi does not document how `ppm` maps to AOUT volts.
  If dragging the ppm slider never pushes the index past 600, lower the
  thresholds (`aq 300 200 500`) or use the station's keys 1-5.
- **Relay polarity.** Set to `pnp` (IN high = closed) from Wokwi's docs. If
  the LEDs are inverted, delete `"transistor": "pnp"` in `diagram.json`.
- **TM1637.** `stats` prints `tm1637 missing ACKs`: 0 means the display
  answered every byte.
# Automatic-smart-room-controller-
