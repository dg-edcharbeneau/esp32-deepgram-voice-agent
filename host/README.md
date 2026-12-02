# Host harnesses

Six things that run on a laptop instead of the board: a geometry parity check,
a dump of the assembled system prompt, a preview of the captive-portal page, a
power-loss test for the conversation store, the alarm clock's arithmetic, and
what the BOOT button does while an alarm rings.

## Geometry parity

Diffs `main/orb_geometry.c` against the upstream TypeScript it was transcribed
from, so a transcription error is caught here rather than by squinting at a
466 px panel.

    ./run.sh

`main/orb_geometry.c` is deliberately free of LVGL and ESP-IDF, which is what
lets the same source compile for the host.

### What is compared

Fourteen frames: all eight behaviours at a fixed `t`, two of them at a non-zero
amplitude, four idle timestamps chosen to catch epochs with and without a
gesture playing, and one mid-transition frame where the wavefront sign
convention is decided.

Each frame is 456 dots, compared dot by dot across all six output fields
(x, y, z, radius, ink, alpha) -- 38,304 numbers a run.

Tolerance is 0.02 px. Observed worst deviation is 0.0043, which is float32
against the reference's doubles -- the port keeps the shell in `float` because
the device has a single-precision FPU.

Draw order is compared first, because it is part of the contract. It is expected
to disagree: the reference sorts on depth alone, where the port buckets by row
band and then depth for PSRAM locality. So `compare.py` falls back to matching
the two frames as a MULTISET -- every reference dot must find one unmatched port
dot agreeing on all six fields -- and prints "same dots, port's own draw order"
when that is what it found.

### What is not compared

`voice_pass()` -- the band-driven swell, ripple, fatten and ink shift. It is this
project's own addition rather than a transcription: the reference's `buildVoice`
takes no band input at all, so there is no upstream frame to diff it against.
`orb_dump.c` therefore passes no bands, and the pass composes over the finished
dot list precisely so it can stay out of the way of what is checked here.

### Why `idle` took a second attempt

`idle` was excluded at first because `idleW = 1` switches on the body layer --
float, breath, squash-and-stretch, spin drift and a projector `roll` -- and
thinking-orbs' `makeProj` has no `roll` argument at all. `ref/core.ts` now carries
a faithful transcription of expo-thinking-orbs' version instead: `roll` is a 2-D
rotation in SCREEN space applied after yaw and tilt and before the scale, and it
leaves z untouched, so it cannot reorder the painter's sort. `orient` is still
unimplemented and throws rather than guess, since nothing here supplies one.

### Three findings worth keeping

- `hashD` must be computed in **double**. It is a chaotic sine hash; its argument
  reaches ~6200, where float32 has ~4e-4 of precision, and the subsequent
  multiply by 43758 turns that into an unrelated number. In float32 the scatter
  table is noise that still looks plausible on screen.
- The body breath (`bodyScale`, 3%) is not gated on idle in the reference. Missing
  it produced a systematic ~4 px error in x and y that no single behaviour made
  obvious.
- A shim that **throws** beats a shim that guesses. The `roll` guard is what
  located the idle boundary precisely, instead of quietly producing plausible
  numbers that were wrong.

## The system prompt

    ./prompt.sh                 as this build's sdkconfig would send it
    ./prompt.sh --resumed       what a session reopened by a voice change sends
    ./prompt.sh --spanish       ... with a Spanish voice, for the {{language}} line

A prompt edit is a words change, and waiting on a flash to read the words back is
the slowest possible way to review one.

This compiles `main/agent_prompt.c` itself, so the block order, the build gating
and the `{{placeholder}}` expansion are the shipping code rather than a copy of
it. What is faked is only the ESP-IDF around it — `prompt_stubs/` supplies
`heap_caps_malloc`, the log macros and the Kconfig defines — plus the three
catalogs, which are tables of strings the assembler never interprets.

`prompt_blobs.py` generates the `_binary_*_start` / `_binary_*_end` symbols that
`EMBED_TXTFILES` makes on the device. It emits assembly rather than C because
`_end` is a label PAST the data, which C cannot express: a pointer variable at
that symbol would hand `agent_prompt.c` the address of the pointer, and every
block would come out the wrong length.

One wrinkle worth knowing before you edit `prompt.sh`: `agent_prompt.c` is
compiled from a copy in `build/`. A quoted include resolves against the
including file's own directory before any `-I`, so left in `main/` it would pull
in the real `faces.h` and with it cJSON.

## The voice catalog

    ./voices.sh              run the checks
    HOST_LOG=1 ./voices.sh   ... and show what the module logs while doing it

`main/voices.c` is a hundred-odd rows typed by hand, and a slip in one ships
silently: a voice change that does nothing. This compiles the real module with
NVS, logging and cJSON stubbed (`voices_stubs/`) and checks that short names are
unique across languages, every model id is `flux-<name>-<lang>`, every language
is one `flux-general-multi` can hear, each non-English language has one featured
voice and a greeting, and the catalog text fits the buffers it is written into.

## Asking the Agent API directly

    DEEPGRAM_API_KEY=... python3 agent_probe.py update-speak OUTDIR [lang]
    DEEPGRAM_API_KEY=... python3 agent_probe.py matrix OUTDIR [lang ...]
    DEEPGRAM_API_KEY=... python3 agent_probe.py catalog OUTDIR
    DEEPGRAM_API_KEY=... python3 agent_probe.py bargein OUTDIR [lang ...]
    DEEPGRAM_API_KEY=... python3 agent_probe.py opus OUTDIR [questions.txt]
    DEEPGRAM_API_KEY=... python3 agent_probe.py mulaw OUTDIR [questions.txt]

What the server will actually do, without a board, in the device's audio format.
`update-speak` re-runs the [UpdateSpeak repro](../docs/notes/updatespeak.md) and
writes each turn as a WAV with a median F0; listening is the evidence, F0 a hint.
With a language it also switches speak, listen and prompt mid-session. `matrix`
plays a question synthesised by `/v2/speak` into a session per language and
records what was heard and said. `catalog` synthesises every model id in
`voices.c`. `bargein` plays a question over a long agent reply and times
`UserStartedSpeaking`, the event the device's barge-in depends on. Results from
the last run are in
[docs/notes/languages-probe.md](../docs/notes/languages-probe.md).

`opus` and `mulaw` send each line of a questions file (default
`questions/baseline.txt`) once as linear16 and once in the other encoding,
compare what Flux heard, and run the barge-in test both ways. On 2026-12-01 the
server refused Opus outright (`UNPARSABLE_CLIENT_MESSAGE`); `opus` is kept so
that is one command to re-check. `mulaw` matched linear16 on all six clean
lines. The board's own, much quieter audio did worse, so the firmware's
`CONFIG_AUDIO_UPLINK_MULAW` is off by default (see its help). `./mulaw.sh`
checks the firmware's encoder against every 16-bit input, and against this
script's, byte for byte.

## The conversation store

    ./store.sh              run the checks
    HOST_LOG=1 ./store.sh   ... and show what the module logs while doing it

`main/history_store.c` claims that a record is either complete or invisible: the
header goes down last, so a save interrupted by a brownout costs the new record
and never the old one. That is an argument about write ordering, and the device
cannot be asked to demonstrate it — you would have to cut power inside a specific
few microseconds, repeatedly.

So the real module is compiled here against a fake NOR flash. The stub matters as
much as the test: **erase sets bytes to 0xFF and a write only clears bits**, so a
header written into a slot that was not erased first comes out as the AND of the
two. A stub that just `memcpy`'d would let exactly that corruption pass. It can
also be told to cut a write short after N bytes, which is what a power loss looks
like from the flash's side, and it reports success when it does — because a
brownout does not return an error, it does not return at all.

Both windows are covered: cut mid-payload, and cut mid-header. Also the ring
wrap (so the highest-sequence rule is picking between real candidates rather than
the only one), a deliberate clear reading back differently from an unwritten
partition, and a missing partition being reported rather than fatal.

The missing-partition check runs **first**, deliberately: `history_store.c`
caches the partition lookup once it succeeds, correctly, since a partition does
not come and go on a real device. Run after any successful load, that check would
be testing the cache.

Not covered: the byte arena in `dg_agent.c`, which is not separable from the
WebSocket client. Its eviction and its bounds check are exercised by the reboot
test in [docs/persistence.md](../docs/persistence.md).

## Alarms and timezones

    ./alarms.sh

Compiles `main/alarm_sched.c` and `main/tz_table.c` as they are. Both are plain C
over libc's time functions, so no stubs are needed. It checks three things:

- **Next-occurrence arithmetic** across both daylight saving nights in Chicago
  and London. Each zone runs twice, once by IANA name through the laptop's
  zone database and once as the POSIX rule newlib gets on the device. A
  spring-forward 02:30 must ring at 03:00, and a fall-back 01:30 must ring once.
  Also the week and the year wrapping.
- **The miss window and the parsers** the agent's tools depend on (`07:30`,
  `weekdays`, `mon,wed`), including refusing a half-understood list of days.
- **Every row of the timezone table** against tzdata, four samples a day for a
  year from November 2026. A rule typed wrong fails here by name, not on a
  device on the night the clocks change. Its first run caught three Canadian
  zones written with rules that tzdata 2026e retires on 1 Nov 2026. See
  [docs/clock.md](../docs/clock.md).

Expectations are written as UTC instants, so the test checks the calendar
rather than the library it is running on.

## The BOOT button during an alarm

    ./button.sh

Compiles `main/boot_button.c` against fakes in `button_stubs/` and fires press
sequences in the order `espressif/button` emits them. The checks:
- While an alarm rings, the press itself dismisses it.
- A click, a double click or a 5-second hold that press turns into does nothing
  else: no session toggle, no noise-reduction toggle, and above all no
  `wifi_creds_erase()`.
- A second press inside the 1.5 s window is still swallowed.
- Afterwards, and with nothing ringing, every gesture means what it always did,
  including the 3-second hold that forgets Wi-Fi.

It exists because the first version dismissed only on a click, and a sleepy hand
holding BOOT to silence the chime erased the saved network instead. The test
fails on that version, which was checked by putting the bug back. It proves the
decisions; the component's real event timing still takes one press on the
board.

The fake `esp_log.h` includes `sdkconfig.h` because the real one does, and
`boot_button.c` depends on that for `CONFIG_MIC_NS_ENABLE`. Without it the
double click compiles out, and every double-click check passes on code that
isn't there.

## Recording a session, and replaying it into Flux

Three tools for the audio path, all working from a build with
`CONFIG_AUDIO_RECORD=y`, which prints each session's first 30 s to the console
when the session ends (60 s with `CONFIG_AUDIO_RECORD_AEC` off). The dump runs
at about 60 kB/s, so capture for a minute and a half after the session ends.

    host/rec2wav.py capture.log [out.wav]
    host/erle.py capture.log [--gate 200]
    host/flux_replay.py sent.wav [offset_s]

`rec2wav.py` rebuilds a WAV from a captured serial log -- the raw microphone
before echo cancellation, exactly what was sent to Deepgram (silence where the
uplink VAD held a block back), and with `CONFIG_AUDIO_RECORD_AEC` two more
channels: the echo reference and the canceller's own output. It prints a
per-second timeline on the server's "seconds into call" clock, with the
session's request_id. Lines are numbered on the device, so a block lost on the
serial link is reported and written as silence rather than closing up the
timeline.

`erle.py` reads a four-channel capture and gives, per reply, the echo return
loss enhancement from energy (median and 10th percentile), how often the
residual echo reaches the uplink gate, and clipping on the microphone and the
reference. It assumes nobody talked over the agent.

`flux_replay.py` streams a 16 kHz mono WAV -- the "sent" channel -- into Flux STT
in real time and prints every turn event. It answers the one question the device
cannot: given exactly this audio, does Flux find a turn here? It needs the
`websockets` package and `DEEPGRAM_API_KEY` in the environment, and bills the
replayed audio to that key. In October it showed a 24 dB uplink with no
detectable interruption in it, and an 18 dB one where Flux found a turn the live
agent had not acted on.

Flux gives the same text for the same file: 36 repeats of 36 matched in
December. So replaying one recording's lanes, or one lane processed two ways,
is a controlled comparison, and one pass per variant is enough. Score against
what was said, though, not against each other: an utterance Flux is unsure of
flips on any change at all, even a gain.

## Asking the board fixed questions

    host/voice_demo.sh --questions questions/baseline.txt [--json OUT] [--linger S]

Speaks each line through the Mac's speaker once the board has gone quiet, and
reports what the board heard, the reply latency, and any user speech reported
during a reply (a self-interruption). `--json` keeps the results, and
`--linger` keeps logging after the last line, for a recording's dump.
`questions/baseline.txt` is the fixed set the December echo and uplink runs
were compared on; add a new file rather than editing it.

## Talking the board through language changes

Speaks to the board through the Mac's speaker and checks its serial log, so a
language change can be shown, or re-checked after a flash, without a person
doing the talking.

    host/voice_demo.sh                      Bulgarian and Spanish, from a reset
    host/voice_demo.sh --languages fr,ja    any of es fr de hi ru pt ja it nl bg
    host/voice_demo.sh --no-reset           the session already running

For each language: "Can you speak it?" in English, a question in it, "English,
please" in it, and a question in English. Lines are synthesised once with
`/v2/speak` (cached in `build/voice_demo/`, with the board's log), and each is
played only after the board has finished *playing* its last reply, because a
line spoken over the board's own voice is lost to its echo handling. A switch
passes when `set_voice` ran and all three updates were acknowledged, or, past
the board's four in-place changes per session, when it reopened the session
with the new voice. A line nobody heard is said again, and so is a change
request that changed nothing; if the board is still in the other language
after that, the run stops there.

macOS only (`afplay`), and needs `DEEPGRAM_API_KEY` and a Python with
`pyserial`: the script finds the ESP-IDF one. Put the board near the speaker.
What it cannot rule out is the room: a laptop speaker across a desk is heard
less well than a person. In November, on the board, streaming Nova-3 `ja` lost
the leading 英語 of "英語でお願いします" in most runs. The clean synthesised
line was always heard, and so was the board's recording sent as one file. But
the board's recording streamed back in reproduced the loss every time, and
whether it happens depends on what was streamed before the line.

## Captive-portal preview

Opens `main/portal.src.html` in a browser, so a wording or layout change costs a
second instead of a flash and a re-provision.

    ./portal.sh              three fake networks, no key stored
    ./portal.sh --key-set    the same, with a key already in NVS
    ./portal.sh --raw        the file untouched, so /scan really fails

The page is a plain file -- that being the point of embedding it through
`EMBED_TXTFILES` rather than keeping it a C string literal in `wifi_prov.c` --
so `--raw` is just the file, and what it shows is the **scan-failed** state:
nothing is answering `/scan`, so the `.catch` branch fires and the manual SSID
box appears. That is a real state worth checking.

The other two modes prepend a `fetch()` shim to fake `/scan`, which is the only
way to see the populated list off-device. The shim is written into `build/`,
never into `main/`, so the embedded page cannot pick it up.

Not covered: `POST /save`. The shim resolves it so the button settles, but
nothing is saved and no reboot follows, and the save path's validation lives in
`wifi_prov.c` rather than in the page.
