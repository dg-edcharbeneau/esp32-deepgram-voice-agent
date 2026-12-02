# Power

The device is stopped or asleep about 88 % of its life, so that is where its
battery goes, and where this page starts.

**There are no current figures here, on purpose.** The AXP2101 reports the
cell's voltage, its own gauge percentage, the charge state and whether USB power
is present -- no battery current and no coulomb counter -- and no meter was
available. So what follows saves power by how it works, each piece checked for
*behaviour* on the board (the right state at the right time, nothing broken),
not for milliamps. The tooling to put numbers on it is below, for when a meter
is to hand.

## What runs when

| | session live | stopped, awake | asleep (orb clock) |
| --- | --- | --- | --- |
| CPU | 240 MHz | 240 MHz | **80 MHz** |
| radio | full power | min modem sleep | **max modem sleep** |
| speaker amplifier | on | off 60 s after the last sound | off |
| microphone | open, echo cancelling | parked | parked |
| panel | 100 %, ~30 fps | 100 %, ~30 fps | 100 % at 5 fps, **40 % after 2 min, off after 5** |
| deep idle | -- | -- | **once the panel is off: light sleep** (below) |

[Echo](echo.md) holds the panel awake, and suspends the session's idle timeout,
while someone is playing: a press or a round in the last two minutes. Then it
sleeps as anything else does, and sleep closes the game.

## The measures

**The CPU scales** (`CONFIG_PM_ENABLE`, `esp_pm_configure` in `main.c`). Two
locks hold it at 240 MHz: the panel being awake (`ui.c`), and a live session
(`session_ctl.c`), whose echo canceller, noise suppressor and uplink run on a
64 ms budget measured at full speed. Without either -- asleep, no session -- it
drops to 80 MHz. 80 is the floor on purpose: below it the APB clock falls from
80 MHz, and with it the console UART and the timing every peripheral was built
against. The asleep orb clock's frame, 25-60 ms at 240 MHz, still fits its
200 ms at 80; its `EVT clock draw` line says by how much.

**Measured: 42 % of sleep at 80 MHz.** The IDF drops the clock only while both
cores are idle and lifts it again on any task or interrupt, so the asleep clock
still draws at 240 MHz (its 22 ms frame is unchanged) and sits at 80 between
frames. With `CONFIG_PM_PROFILING` on, `main.c` prints the IDF's lock and mode
stats 5 s and 65 s into each sleep; over that minute on the bench the CPU spent
25.0 s at 80 MHz and 35.3 s at 240. Core 1 was busy 40 % of it -- drawing the
clock (11 %) and LVGL copying the canvas out to the panel in 16-row strips, five
times a second -- and core 0 21 %, leaving idle about 1,600 times a second: the
1 kHz FreeRTOS tick. Slowing LVGL's own tick to 5 ms and its touch and refresh
timers to 50 ms asleep was tried and changed nothing (25.0 s against 25.4 s), so
it was not kept. The FreeRTOS tick is 1 kHz in `sdkconfig.defaults`, and every
driver and the speech libraries were built against it; changing it is not a
by-design change. The other lever left is the asleep frame itself: fewer frames,
or less of each, after the clock dims.

**Light sleep comes with deep idle**, below. Before it, the asleep device drew
about **50 mA**: Ed's 10 % an hour on the 500 mAh cell. Nearly all of that is
the chip never sleeping; the PMU's unused rails (ALDO2-4, BLDO1-2, CPUSLDO,
DLDO1-2 and DCDC2-4, which feed nothing on this board -- see the schematic)
account for well under 1 mA.

**The radio follows the session.** A live session streams audio both ways and
modem sleep costs it tens of ms of jitter, so it gets none -- the
battery-critical sleep included, which keeps a session going. With no session
the radio carries only beacons and the hourly SNTP: minimum modem sleep while the
panel is awake, maximum (sleeping through the listen interval) while it sleeps.
`session_ctl` puts it back to full power itself before a session's first packet,
so a start does not wait for the loop's next pass.

**The speaker amplifier is off when nothing plays.** Its enable pin (GPIO46)
goes low once nothing has been written for `CONFIG_AUDIO_PA_IDLE_OFF_MS` (60 s,
on battery only), and high again before the next write, with 20 ms for it to
come up. It was 5 s until waking the amplifier turned out to disturb the echo
canceller: switching on changes the echo path faster than the canceller
follows, and at 5 s any pause in a conversation put the next reply inside that
window. 60 s outlasts the pauses and still switches it off between sessions.
Only the amplifier: the ES8311 stays open and clocking silence, because
reopening the codec per turn clicks. If the amplifier's own start is ever
heard, raise the delay or set it to 0.

**The sleeping clock dims, then goes off.** It comes up at full brightness, to
be read across a room, dims to `CONFIG_UI_SLEEP_DIM_PCT` (40 %) after
`CONFIG_UI_SLEEP_DIM_AFTER_MIN` (2 min), and the panel goes off altogether after
`CONFIG_UI_SLEEP_OFF_AFTER_MIN` (5 min), drawing nothing -- the frame timer drops
to once a second -- until a touch, a session or an alarm. An AMOLED's draw is
its lit pixels times its brightness. And the clock flushes only its own 420 px
square, not the whole 466 px frame, five times a second.

**Deep idle: the chip sleeps while the panel is dark** (`CONFIG_UI_DEEP_IDLE`,
`ui.c`). Light sleep is allowed from boot (tickless idle, `main.c`), but it only
happens when no power-management lock is held, and something always held one: the
panel awake, a session, or the audio link, whose i2s driver holds a lock per
enabled channel. Once the panel goes off, deep idle releases the last of them:

- the panel controller is put to sleep (SLPIN), not just blanked;
- the speaker codec closes (`audio_io_deep_idle`), which with the microphone
  already parked stops the I2S link and releases its locks;
- the LVGL adapter is paused, stopping its 1 ms tick;
- the touch line (GPIO11) is armed as a wake source, and the BOOT button wakes on
  its GPIO instead of polling every 5 ms;
- the idle polls slow to once a second (`audio_play`, the parked capture task,
  `dg_uplink` without a session).

The chip then naps between the once-a-second main loop (which checks alarms and
timers), Wi-Fi beacons (max modem sleep, listen interval 3) and a touch. A touch,
the BOOT button, a session, an alarm or the stopwatch ends it: one task
(`deep_idle_waker`) wakes the panel controller, reopens the speaker and resumes
LVGL, and the usual paths take it from there. Reopening the speaker is the click
the speaker-stays-open rule otherwise avoids, so it happens only here.

Two costs, both deliberate:

- **The CPU stays powered through light sleep.** Powering it down needs 13.5 kB
  of internal DMA-capable RAM for retention buffers, and with them the TLS
  handshake failed to allocate and no session could start
  (`CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP` off). On the datasheet it is worth
  about 0.1 mA.
- **Time is kept by the RC oscillator while the chip naps.** The board has no
  32 kHz crystal (its pins carry I2C and I2S), so the clock rides on the
  calibrated internal RC through each nap. SNTP corrects it hourly, and alarms
  and timers both fire on it (`alarms.c` moves a timer onto the wall clock as soon
  as the time is known), so drift shows up as an alarm up to that hour's drift
  early or late. TLM `drift=` reports the worst measured drift in ms per hour,
  `alate=` the latest an alarm or timer has rung (ms). If drift is too large,
  `CONFIG_RTC_CLK_SRC_INT_8MD256` is the fix, at tens of µA.

On USB power the chip never light-sleeps: `main.c` holds a `NO_LIGHT_SLEEP` lock
whenever the PMU reports VBUS. There is nothing to save there, and light sleep
stops the USB console. IDF's own guard for that,
`CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION`, is kept but not relied on: it tolerates 3
ticks without a USB start-of-frame and refills that allowance only on a
reconnect, so late ticks use it up for good and the next miss reads as a
disconnect. In deep idle that took about 28 s, and the console died with the cable
in (the chip carried on, light-sleeping). Measure on battery. With `CONFIG_PM_PROFILING`, the IDF's lock and mode stats print 5 s into
deep idle and at every exit, so after a battery run, replugging and tapping shows
how much of it was spent in light sleep.

From the last word, with the defaults:

| Phase | Starts | Lasts | Screen | CPU | Radio | Amp | Mic |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Conversation | -- | until 15 s of silence | orb face, 100 %, ~30 fps | 240 MHz | full power | on while sound plays | on |
| Idle, awake | 15 s | 30 s | orb face, 100 %, ~30 fps | 240 MHz | min modem sleep | off | off |
| Asleep, clock bright | 45 s | 2 min | orb clock, 100 %, 5 fps | 80 MHz between frames | max modem sleep | off | off |
| Asleep, clock dimmed | 2 min 45 s | 3 min | orb clock, 40 %, 5 fps | 80 MHz between frames | max modem sleep | off | off |
| Asleep, deep idle | 5 min 45 s | until woken | off, controller asleep | light sleep but for 1 Hz | max modem sleep | off, codec closed | off |

## Putting numbers on it

With a USB-C power meter between the computer and the board, and the cell full
(TLM `chgst=4`), USB current is the system's own draw. Then:

- **`CONFIG_POWER_STATE_WALK`** (bench only) holds the device in one state at a
  time for 60 s from 45 s after boot -- awake on the face; asleep at 100, 40 and
  15 % and with the panel off; with the amplifier off; the radio at max modem
  sleep and off; a live session -- each announced by `EVT power step N`.
- **The TLM line** carries `slp=` (asleep), `bri=` (brightness, 0 off), `ps=`
  (radio power save: 0 none, 1 min, 2 max), `vbus=` and `dir=`.
- **`host/analyse.py --power LOG`** reports the time per power state, each walk
  step's conditions (and whether the cell was really full), and -- for a capture
  on battery -- the cell's voltage slope in mV/hour, the one on-device proxy for
  draw.
