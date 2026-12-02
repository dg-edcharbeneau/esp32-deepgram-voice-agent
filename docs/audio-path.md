# How the audio path works

Mic to Deepgram to speaker: the tasks, the ring buffer, the echo gate, and the
BSP init-order trap.

## How the audio path works

**One module owns both codecs.** `bsp_audio_init()` configures a single duplex
I2S channel pair, and `esp_codec_dev_open()` drives that shared clock — so the
mic and speaker cannot run at different sample rates or channel counts, and
opening one reconfigures the other. `spec_analyzer_radial`'s `bsp_extra` makes
the same call: its `bsp_extra_codec_set_fs()` closes and reopens *both* codecs
together with one `sample_info`. Split across two modules, whichever opened last
would silently redefine the other.

**That forces one sample rate.** The Agent API is happy to send 24 kHz out while
taking 16 kHz in; this hardware is not. Both directions run at
`DG_AUDIO_SAMPLE_RATE` = 16 kHz, which is what `spec_analyzer_radial` proved on
this board. One constant in [dg_agent.h](../main/dg_agent.h) drives the `Settings`
message and both codecs.

**Channels are converted at the edges.** The codecs open with 2 channels,
matching the proven configuration; Deepgram is mono both ways. Playback
duplicates each mono sample into L+R, capture averages L+R back down to one.

With `CONFIG_AEC_ENABLE` the *width* changes but the channel count does not: the
ES7210 emits a 4x16-bit TDM frame and the chip reads it as 2 channels x 32 bits.
RX and TX share BCLK/WS in full duplex, so the two directions' frames must be
the same width, and playback goes out in the same two 32-bit slots. It is the
width that has to match, not the mode: xiaozhi-esp32's fix for another S3 board
keeps RX in TDM against 32-bit standard TX
([audit](notes/echo-cancellation-audit.md#its-newest-commit-uses-this-repos-frame-width-design)).
Each 32-bit word carries two 16-bit lanes, ordered
`[ref, mic, dead, mic]`, and capture averages the two microphone lanes while the
reference feeds the canceller. Playback left-justifies each mono sample into the
32-bit slot. See [notes/echo-cancellation.md](notes/echo-cancellation.md).

**Sample alignment is enforced at both ends.** This one caused intermittent
loud static, so it is worth understanding. PCM here is 16-bit, but nothing
upstream respects sample boundaries — the WebSocket transport hands over
whatever a TLS record happened to hold, and a stream buffer splits at any byte,
so odd-length chunks are routine. Truncating an odd count to whole samples
throws one byte away and shifts every following sample by 8 bits: not a click,
but full-scale noise that persists until the stream happens to realign. The same
slip occurs if a full buffer accepts an odd-length short write.

So both ends keep the orphaned byte and stitch it onto the next chunk, and drops
are rounded to whole samples — a full buffer now costs a click instead of a
burst of static. Verified on the host against random odd-length splits: byte-exact
with a roomy buffer, and with a deliberately tiny one forcing 46% drops, every
surviving sample is still correctly phased.

**Playback never blocks the socket.** `on_audio()` runs on the WebSocket task,
where a stall stops the whole session, so `audio_io_play()` drops PCM into a
384 kB PSRAM stream buffer with a zero timeout and returns; a task on core 1
drains it, doubles it to stereo, and writes to the codec. The buffer holds mono,
so it covers 12.3 s — Deepgram sends a turn faster than it plays, and the buffer
absorbs the difference. Drops are counted rather than ignored, because the
symptom is a gap you can hear.

Both codecs are opened once and left open; reopening per turn clicks.

**Flushing is done by the reader.** `xStreamBufferReset()` fails outright while a
task is blocked reading — which the drain task normally is — so calling it from
`audio_io_flush()` silently did nothing. Instead the flush sets a flag and the
drain task, which waits in 50 ms slices rather than forever, discards the queued
audio and its carry byte itself. Dropping the carry matters: keeping it would
misalign the first sample of the next reply.

### Echo, and why the microphone can stay open

The speaker and mic sit centimetres apart, so without cancellation anything the
agent says is captured and sent straight back — and the agent starts answering
itself. **`CONFIG_AEC_ENABLE` is on by default** and is what stops that: esp-sr's
standalone AEC sits in the capture path, and the ES7210 runs in 4-channel TDM so
the hardware echo-reference lane is powered and sample-aligned with the
microphones.

With it, `CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS` is off and the microphone stays
open while the agent talks. You can cut in mid-sentence; `UserStartedSpeaking`
fires during playback and the reply stops.

**Turning `CONFIG_AEC_ENABLE` off returns the device to half duplex**, where
capture is dropped for the length of playback plus a 300 ms tail for audio
already in the I2S DMA. That is the crude fix, and it costs barge-in entirely:
you cannot interrupt by voice, only by tapping. It is the right setting for
hardware where cancellation cannot reach the ERLE this board reaches — see
[notes/echo-cancellation.md](notes/echo-cancellation.md).

**The real answer is not server-side, and an earlier version of this file was
wrong to say it was.** Deepgram's
[Audio Preprocessing & Barge-In](https://developers.deepgram.com/guides/deep-dives/audio-preprocessing-barge-in)
guide has no AEC setting and explicitly pushes it to the device: platform-level
cancellation has direct access to both the microphone and the speaker output, so
time alignment is handled for it. For hardware with no browser it names exactly
this situation — a separate mic stream and speaker reference stream — and treats
server-side AEC as an advanced case needing zero clock skew.

**Waveshare's "hardware echo cancellation" is also wrong.** The ES7210 datasheet
titles it "High Performance Four Channels Audio ADC"; there is no echo canceller
in it, nor in the ES8311, nor in the NS4150B amplifier.

**What the board really gives you is an echo *reference*** — which is the part
that is genuinely hard to retrofit. The schematic netlist shows an `AEC ADC`
block tapping the ES8311's outputs through a differential RC network into ES7210
MIC3P/MIC3N, every component populated. The reference is captured by the same
ADC, on the same clock, in the same frame as the mics, so it is sample-aligned by
construction.

Nothing enables it by default: the BSP builds the ES7210 with `mic_selected` at
0, so the driver falls back to MIC1|MIC2 and MIC3 is never powered. And SDOUT2 —
the non-TDM route to MIC3 — is cut on this board (R48 is NC), so **4-channel TDM
is the only way it reaches the S3.**

Commit `9479446` proves it — the code is not in the tree any more, but
`git show 9479446` brings back the 4-channel TDM bring-up that produced these
numbers. With all four inputs selected and the frame read as 2 ch x 32-bit
standard I2S, measured peaks per lane:

| lane | idle | playback | what it is |
|---|---|---|---|
| 0 | 2–3 | 7867–9359 | **the echo reference** — note the absent noise floor |
| 1 | 30–115 | 537–11439 | a MEMS mic |
| 2 | 3 | 3–9 | MIC4, AC-coupled to AGND, dead always |
| 3 | 30–115 | 520–12353 | the other MEMS mic |

Lane 2 being permanently dead is the control that identifies the ordering rather
than guessing it — and the slot order is *not* MIC1/2/3/4, because a 32-bit word
arrives MSB-first and stores little-endian so each pair swaps in memory.

**In August 2026, cancellation stopped there, on RAM.** `espressif/esp-sr`'s
AFE does the job on paper — `input_format = "MMNR"`, `aec_init = true`, 16-bit
16 kHz, already this project's format — and it initialises without complaint.
What it needs is about **70 kB of internal RAM**, against the ~78 kB free once
the display is up. Enabling it did not degrade the session; it stopped the
session from happening at all, because mbedTLS could no longer get a buffer for
the TLS handshake:

```
esp_transport_write() returned 0
```

The whole experiment is in `a4fa137` with the measurements. Internal RAM is
the binding constraint on this board — see [Threading and
memory](#threading-and-memory) — and a 70 kB canceller
does not fit next to a 466x466 display and a TLS socket. So the gate stayed on,
and the AEC scaffolding was removed rather than left in the tree implying a
capability the device did not have.

**Then the 70 kB turned out to be the AFE, not the canceller** (2026-08-25).
esp-sr also ships a standalone AEC — `aec_create_from_config()` /
`aec_process()`, no ring buffers and no model stages — published at
**8.2–26.9 kB of internal RAM** depending on mode, against 66,219 B free with a
live session. That reopened the question `a4fa137` had closed. The standalone
canceller is the one this firmware runs, measured on the device from
2026-08-29 (below); the price list and the budget are in
[notes/echo-cancellation.md](notes/echo-cancellation.md).

It was long assumed here that if barge-in were revisited, the cheap route would be
a **double-talk detector** rather than full cancellation: learn the room's
coupling ratio while only the agent speaks, then flag any mic level above that
ratio as a second voice, needing no adaptive filter and no 70 kB.

**That is now disproven, with numbers.** Measured on 2026-08-25 with the gate off
**at `CONFIG_AUDIO_OUT_VOLUME=100`** — the volume matters and was not recorded at
the time — the signal-to-echo ratio at the microphone is **-11 dB**, i.e. the
person is four times quieter than the device's own voice. Because the microphone sums power, a talker
at the echo's own level raises the mic by 3.0 dB and a typical talker by **0.33 dB**,
which no threshold can separate from noise. The reference lane does not rescue it:
`9479446`'s own numbers put the lane *quieter* than the microphones, an echo return
loss of about -2.4 dB.

Cancellation is the only acoustic route, and it was built and measured: esp-sr's
standalone AEC in `AEC_MODE_FD_LOW_COST` achieves **17.3 dB of ERLE** on
Espressif's own test vectors against their own output's 18.3, and with it running
the device stops answering itself in an empty room -- one turn where before there
were sixteen in twenty-four seconds.

**It did not give barge-in when first tried, and both reasons have since been
resolved.** They were: streaming the microphone through the agent's reply
saturates the TCP send queue until a TLS allocation fails and the session drops,
and even while that audio was reaching Deepgram it never distinguished a person
talking over the agent from the residual echo.

The second was a volume artifact — every measurement above was taken at volume
100. The first was bandwidth rather than cancellation, and is fixed by sending
less: `CONFIG_AEC_UPLINK_VAD` forwards a block during playback only when the
**post-AEC** level clears a threshold, so the reply's quiet passages cost no
uplink and a real interruption still gets through.

Sending fewer bytes instead was measured in December. The Agent API refuses
Opus; G.711 mu-law (`CONFIG_AUDIO_UPLINK_MULAW`) halves the uplink, and with
the gate off it kept the largest free internal block at 14,848 B where linear16
fell to 1,792. But near-end speech reaches the uplink quietly, peaks of −38 to
−34 dBFS, and at that level mu-law's quantising changed 6 of 18 replayed
utterances' transcripts, 2 of them from right to wrong. So it is off by
default, and the gate stays.

**Full duplex works and is the shipping default**, measured across volumes 70
and 100. The **tap on the centre button** stays regardless: it works in any room,
needs no canceller, and remains the interrupt for a half-duplex build.

The whole investigation, including the measurement errors made along the way, is
in [notes/echo-cancellation.md](notes/echo-cancellation.md), and a check of
these docs against the code is in
[notes/echo-cancellation-audit.md](notes/echo-cancellation-audit.md).

### What reaches Deepgram while the agent talks

Between the canceller and the uplink, `capture_task` decides block by block
what goes up. In order:

```
downmix → AEC (or the raw downmix, when the speaker has gone quiet)
        → convergence gate → duplex gate → uplink VAD verdict → NS
        → level log → session gate → tap → sink (unless an uplink hold is on)
```

**Duplex is decided at runtime, by one test.** `audio_io_full_duplex()` is true
when full duplex is compiled in, the canceller is running, and the volume is
at or under `CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME`. Otherwise capture is dropped
during playback, as in a half-duplex build. That covers a canceller that
failed to start: it used to leave the microphone open with nothing cancelling
it, which is the self-conversation the gate exists to prevent. The system
prompt follows the same test, rebuilt on every connect, so the model is told
the truth about interrupting. A volume change that crosses the ceiling reopens
the session once the agent finishes its sentence. The boot log says which mode
and why, `EVT duplex full (canceller running)`, and the `TLM` line carries
`dx=full|half`. `CONFIG_AEC_BENCH_FAIL` skips creating the canceller, to test
the fallback on a bench.

**A convergence gate holds the first second back.** The canceller knows nothing
at boot, and the greeting is the first audio it hears; in three empty-room runs
it leaked enough of that first burst for Deepgram to transcribe the agent's own
greeting back as the user, twice. So until the canceller has seen 16 blocks
with a reference peak over 500, about a second of the agent actually speaking,
capture during playback is dropped whatever the duplex mode. The canceller
still gets every block; only its output is held back. It happens once per
boot, and it means **the first second or so of agent speech after a boot can't
be interrupted by voice.** The log marks the end: `AEC converged (16 blocks of
reference audio)`.

**While the speaker is silent, the raw microphone goes up**
(`CONFIG_AEC_IDLE_PASSTHROUGH`, on). Once nothing has played for the 300 ms
playback tail and the reference lane has stayed quiet for three blocks, the
canceller's output is set aside and the averaged microphones go upstream
instead. There is no echo left to cancel then, and an adapted canceller was
measured damaging the user's next words: replaying one recording into Flux,
the raw microphone gave "Tell me three short sentences about the ocean." and
the canceller's output "How many three short sentences about the ocean". The
canceller still processes every block, so it stays converged for the next
reply, and playback is unchanged.

**During playback, the uplink VAD** forwards a block only when its post-AEC
peak clears `CONFIG_AEC_UPLINK_VAD_PEAK`, as described above. It saves
bandwidth in the reply's quiet passages; it does not tell echo from a voice.

**An uplink hold covers tones.** A pure tone is what the canceller handles
worst, and its residue can read as someone barging in. So while an alarm
chimes into a live session, or the Echo game is up, nothing goes upstream. The
canceller and the display still see every block.

## Noise suppression

**On by default**, using esp-sr's standalone `ns_pro`. `CONFIG_MIC_NS_ENABLE`
compiles it in; `CONFIG_MIC_NS_DEFAULT_ON` is the power-on state, and a double
click on the BOOT button overrides that at runtime.

The canceller above removes the device's *own speaker*. It does nothing about the
room — fans, HVAC, traffic — which otherwise goes up the wire to Deepgram at full
level. A denoiser is a different stage solving a different problem.

### Why it is on by default

Because **almost nobody changes a default**, so the default decides what nearly
every device actually does, and the two ways of being wrong are not equally bad:

| | denoiser ON | denoiser OFF |
|---|---|---|
| **quiet room** | costs ~14% of the frame rate and 7.4 kB; transcription unaffected — the baseline already scored 4/4 | free |
| **loud room** | helped, by ear, in the one room it has been tried in | **the product does not do its job** |

Being wrong in the quiet-room case costs a slightly choppier orb. Being wrong in
the loud-room case costs the transcript, which is the entire point of the
device. So the default belongs where the expensive mistake is the one it
prevents — and the toggle exists for anyone who would rather have the frame rate
back (BOOT double-click, remembered across reboots).

Worth being explicit that this is a **product judgement, not a measurement
result.** The measurements below do not justify it on their own: in the only
instrumented room, the denoiser bought nothing. What justifies it is that the
room the device gets deployed into is not the room it was measured in, and the
cost of guessing wrong is asymmetric.

**The corollary raises the stakes on `CONFIG_MIC_NS_ESPSR_MODE`, which is 2
(aggressive) and has never been run at anything else.** If mode 2 chews quiet
word onsets — the failure that disqualified SpeexDSP, hinted at once by esp-sr
("A quick brown fox **jumped**") — then default-on propagates that to every
device, including the noisy-room users it is meant to protect. That is the one
way this default could actively harm the people it is for, and it is the reason
the mode question is still listed as open rather than closed.

Where the denoiser sits in `capture_task` (the full order, gates included, is in
[What reaches Deepgram while the agent talks](#what-reaches-deepgram-while-the-agent-talks)),
and every position in it was argued for:

```
downmix → AEC → uplink VAD verdict → NS → level log → session gate → tap → sink
```

- **After the AEC**, because a non-linear denoiser upstream of an adaptive filter
  wrecks its convergence — the filter has to see the same raw microphone the
  reference lane is echoing into.
- **Below the uplink VAD.** The first version had it above, reasoning that a
  cleaner floor would make the threshold easier to set. That was backwards and
  it was measured; see below.
- **Ahead of the tap and the sink**, so the orb draws the room the way Deepgram
  hears it.

### What it costs

| | |
|---|---|
| frame rate | **about −14%** (17.4 → 14.9; see below) |
| internal RAM | **−7.4 kB**, held whether or not it is running |
| uplink latency | **+64 ms**, from the frame-size FIFO |
| RX overruns | unchanged |

The RAM is spent at init either way, so the button only recovers the CPU.

**The honest caveat, kept deliberately:** in the room this was tested in the
denoiser did *not* improve transcription — the no-NS baseline already scored 4/4.
It is here for louder environments than that one, and the measurements that say
so are below rather than quietly dropped.


### Why esp-sr, and why not SpeexDSP

`CONFIG_MIC_NS_ENABLE` uses esp-sr's standalone `ns_pro` — already linked, no
new dependency. Its one awkwardness is frame size: `ns_pro_create` takes 10 ms
frames only (160 samples) and `AUDIO_IO_CAPTURE_FRAMES` is 1024 under the AEC,
so `1024 % 160 = 64` and it cannot walk the block in place the way
`aec_process` does. It therefore carries an input and an output FIFO, costing
7,104 B of internal staging and a standing **64 ms** of added uplink latency.

**SpeexDSP was evaluated and removed.** It was vendored from
[rjsachse/ESP32-SpeexDSP](https://github.com/rjsachse/ESP32-SpeexDSP) — itself
an Arduino wrapper over stock upstream SpeexDSP C — specifically because Speex
accepts any frame size, so a 256-sample frame divided both 1024 and 1280 exactly
and needed no FIFO at all. That advantage was real and it was not enough:

- **57% of the frame rate**, against esp-sr's 26%. Its state lived in PSRAM
  (mandatory, see below), so the FFT missed cache on every pass.
- **It damaged speech.** It ate quiet word onsets — "A quick brown fox" for
  "The quick brown fox", "Seashells seashells" for "She sells seashells" — and
  lost an utterance outright, where the no-NS baseline transcribed 4/4.
- **Its state could not be moved out of PSRAM.** Doing so to buy the frame rate
  back dropped `intmax` to 10,240 and the device then could not open a session
  at all: TLS write failed on every retry and it sat in CONNECTING forever. That
  is the same internal-RAM starvation that killed the earlier full-duplex
  attempt, and it is also why the upstream library ships `USE_PSRAM` — on a
  board like this it is load-bearing, not a convenience.

The numbers below are kept so this is not re-proposed.

### Turning it on and off from the button

`CONFIG_MIC_NS_ENABLE` compiles the denoiser in; **a double click on the BOOT
button turns it on and off at runtime**, and the choice is saved to NVS so it
survives a reboot. `CONFIG_MIC_NS_DEFAULT_ON` is only the power-on state before
anyone has touched it. The status caption confirms each press, and the `mic peak`
line reports `ns=off` rather than `ns=0` when the stage is idle — zero would read
as total suppression, which is the opposite of the truth.

Three consequences worth knowing:

- **Switching it on injects one silent block.** The FIFO is reset on the off→on
  edge so audio from before the pause cannot be spliced onto audio from after
  it, and the first block out of a reset FIFO is the priming block, which is
  silence. That is 64 ms, and it goes up the wire mid-sentence if you toggle
  while talking. Switching it *off* costs nothing.


- **The RAM is spent either way.** The engine and its 7,104 B of staging are
  allocated at init and held whether or not it is running. Deferring that to the
  first press would be worse: a multi-kB internal allocation made mid-session on
  a fragmented heap is exactly what drops sessions on this board. What the toggle
  buys back is the CPU — roughly 5 fps — not the memory.
- **The gesture is compiled out with the feature**, not left present replying
  "not built". Registering a double click makes `iot_button` withhold every
  single click until the double-click window closes, and the single click is the
  session toggle — the documented escape hatch. A build without the denoiser does
  not pay a slower escape hatch for a feature it does not have.

### What was measured

All three arms on 2026-09-07: cold boot, live session, 150 s each, ~129
steady-state telemetry samples, same face, same room, identical bench config
(`CONFIG_AUDIO_CAPTURE_ALWAYS=y`, `CONFIG_SESSION_IDLE_TIMEOUT_S=0`).

| arm | fps | Δfps | `int` mean | Δ internal | `intmax` floor | rx overruns |
|---|---|---|---|---|---|---|
| NS off | 20.00 | — | 60,331 | — | 26,624 | +0 |
| Speex (PSRAM) | 8.63 | **−11.37 (−57%)** | 60,903 | +572 | 29,696 | +0 |
| esp-sr | 14.80 | **−5.20 (−26%)** | 52,894 | **−7,438** | 21,504 | +0 |

Flash: baseline `0x1a6880`, Speex `0x1ab320` (+18,592 B), esp-sr `0x1ab050`
(+17,872 B). With `CONFIG_MIC_NS_ENABLE=n` the binary is what it was before any
of this existed.

**The engines do not rank, they trade.** esp-sr is 2.2× cheaper on CPU and costs
7.4 kB of internal RAM — the resource this board has least of, and the one whose
exhaustion drops sessions. Speex costs essentially no internal RAM and more than
half the frame rate. Neither touched the I2S ring: `rxovf` did not move on any
arm, so the capture task is not running long enough to starve DMA in either case.

The esp-sr internal cost (7,438 B measured) matches its predicted staging
(7,104 B) almost exactly, which is the corroboration that the FIFOs are what it
is paying for.

### The acoustic result

Measured 2026-09-11: one speaker, four fixed lines, same room and noise for all
three arms, plus an attempt to talk over the agent each time.

| arm | transcription |
|---|---|
| NS off | **4/4 lines correct** |
| Speex | dropped word **onsets** — "A quick brown fox" for "The quick brown fox", "Seashells seashells" for "She sells seashells" — and lost one utterance entirely |
| esp-sr | 3/3 correct within the capture window |

**Neither denoiser improved transcription in THIS room, and Speex made it
worse.** At this noise level Deepgram already handles the audio unaided, so the
denoiser spent frame rate and bought nothing. The scope was always the caveat:
it is a statement about a quiet room, and the loud room is the condition NS
exists for. That one has since been tried — see the field report below.

ERLE was unaffected, as predicted — NS sits downstream of the canceller.
`L=7438 → out=63` with the agent speaking, comparable across arms.

### Field report: the loud room, 2026-09-19

**Uninstrumented, and flagged as such.** Both arms — `CONFIG_MIC_NS_ENABLE` off
and on at mode 2 — were run by hand in one genuinely loud room, in one sitting,
by the person holding the board. **With the denoiser on the device worked well**;
that is the first evidence in NS's favour this project has, and it is evidence
for exactly the condition the feature was switched on for.

What it is not: a capture. No serial log was taken, so there are no per-arm
transcripts, no `fps`, no `vadsup`, no `rxovf`, no `lowdma`, and no `mic peak`
readings to confirm the two arms met the same ambient level. It is one
experienced pair of ears comparing two builds back to back, which is worth more
than nothing and less than the table above it.

So the quiet-room result stands as measured, this stands as reported, and the
two should not be read off the same axis. The instrumented version of this run
is still the open item; what has changed is the expected sign of its result.

### Why NS goes below the uplink VAD

The first version placed the denoiser **above** the VAD, justified as "the
threshold is measured against a floor that has had the room taken out of it."
**That reasoning was backwards.** The VAD compares its input peak against
`CONFIG_AEC_UPLINK_VAD_PEAK`, and a denoiser upstream of it attenuates the
*interrupting speech* along with the room — so fewer blocks clear the threshold
and the interruption never reaches Deepgram.

Blocks discarded by the VAD during playback, comparable runs:

| NS off | NS above the VAD | NS below the VAD |
|---|---|---|
| 22 | **49** | **16** |

The middle column was perceptible — interrupting the agent was reported as hard
to trigger. **The stage now runs below the VAD**, so the VAD decides on the
post-AEC signal exactly as it did before any of this existed and its threshold
keeps its original meaning. The denoiser still sits ahead of the tap and the
sink, so the orb and Deepgram both get cleaned audio.

So the denoiser comes after the VAD verdict: downmix → AEC → uplink VAD verdict →
**NS** → level log → session gate → tap → sink, with the gates added since
shown in the full order above.

### The 64 ms, and where it comes from

An earlier version of this document claimed the esp-sr FIFO cost "up to 10 ms"
of added latency. That was wrong: 10 ms is only the *input* residue. The output
FIFO additionally holds a full `CAPTURE_FRAMES` between drains — measured at
exactly 1024 samples of standing occupancy in steady state, i.e. **64 ms**, and
it lands directly on the interruption path.

This also explains the `ns=` values in the esp-sr logs that look impossible
(`out=516 ns=16114`): `out=` is the current block and `ns=` is the FIFO's
output, which is a block or two behind it. The two are not measuring the same
moment and should not be compared within a line on that arm.

### What is still open

The feature ships; these are the threads left, in the order I would pull them.

- **A genuinely noisy room, instrumented.** Tried by hand on 2026-09-19 and the
  denoiser helped (see the field report above), which is the first result that
  favours it — but no capture was taken, so there are no per-arm numbers and no
  proof the two arms saw the same ambient. Re-running it with a log is now about
  confirming a positive rather than hunting for one, which makes it cheaper to
  justify and no less worth doing.
- **`CONFIG_MIC_NS_ESPSR_MODE` has only been run at its default, 2 (aggressive).**
  Start milder. Eating quiet word onsets is what disqualified SpeexDSP, it is a
  property of aggressive suppression rather than of that one library, and one
  esp-sr run hinted at it ("A quick brown fox **jumped**"). A single utterance,
  so not conclusive — which is exactly why it is worth a deliberate run.
- **`CONFIG_AEC_UPLINK_VAD_PEAK` was re-tuned in October, for the gain, not the
  denoiser.** See "Barge-in at volume 70" below; the October runs passed with
  noise suppression on and off alike, and caught interruptions more readily on.
- **Long-run heap behaviour.** Every capture started from a boot-fresh heap. A
  board twenty minutes into use fragments further — `intmax` has been recorded
  dipping to 6,144 over ~22 minutes against the 25,600 measured here.

### Bench notes worth keeping

- **Read `lowdma=`, not `dmamax=`.** The TLM line samples at 1 Hz and cannot see
  a collapse between samples; `heap_probe`'s 50 ms sampler can, and `lowint=` /
  `lowdma=` are its floors since boot. Measured on two consecutive 60 s and 20 s
  boots: `dmamax` read 19,456 and 20,480 live while the floors were **11,776**
  and **6,656**. Quoting the live figure overstates headroom by 2-3x. `-1` means
  `CONFIG_HEAP_PROBE` is off, not a floor of zero.

- `CONFIG_AUDIO_CAPTURE_ALWAYS=y` plus `CONFIG_SESSION_IDLE_TIMEOUT_S=0` is the
  harness: the capture task never parks, so the NS stage runs on every block with
  no voice needed, and the session holds open so the heap carries real TLS
  pressure. A boot-fresh idle heap is far more generous and not comparable to
  the AEC table above.
- **Check the flash delta before trusting a run.** The first esp-sr build
  measured +96 B, because `1024 % 160 != 0` is a compile-time constant and the
  compiler had deleted the whole engine as unreachable. Every number from that
  build described a device with no denoiser. The real figure is +17,872 B.
- **A tap on the screen toggles the session off** and silently ends a run.
- **One reader per port.** A serial reader still holding the port makes
  `idf.py flash` fail with `The chip stopped responding`, which reads like a dead
  board and is not one.
- The board does not keep one device node — it has enumerated as both
  `usbmodem1101` and `usbmodem101`. Glob for it.
- Reset and read over a **single** handle; a separate reset tool plus a `cat`
  reader splits the byte stream and produces logs that look like stale builds.

### The BSP init-order trap

`bsp_audio_codec_speaker_init()` and its microphone twin call `bsp_i2c_init()`
only inside an `if (i2s_data_if == NULL)` guard — that is, only when they are
also doing the I2S setup. Calling `bsp_audio_init()` yourself first makes that
guard false, so I2C never comes up and the codec control interface is built on a
NULL bus handle:

```
assert failed: bsp_audio_codec_speaker_init esp32_s3_touch_amoled_1_75c.c:225 (i2c_ctrl_if)
```

So `audio_io_init()` does **not** call `bsp_audio_init()`. It does not need to:
`esp_codec_dev_open()` sets the clock anyway, overriding the BSP's 22050 Hz
default. This is the order `bsp_extra` uses.

---

[Back to the README](../README.md)

## Barge-in at volume 70, October 2026

Barge-in stopped working at volume 70 and above (50 still worked) with nothing
changed on the device. The firmware was ruled out on the board, not on paper:
0.7.0 and `85f3518` -- the 30 August build whose commit records "barge-in fires"
at 70 and 100 -- both failed the same way, on the same settings, with echo levels
at the microphone matching August's. Whatever moved is outside this repo.

A recording of each session (`CONFIG_AUDIO_RECORD`: the raw mic and exactly what
was sent) split the failure in two:

- **At 24 dB the interruption never left the device intact.** The echo plus a
  voice over it pinned the mic at 32,768, and the canceller cannot subtract what
  clipped. Replaying the recorded uplink into Flux STT on its own
  (`host/flux_replay.py`) found no turn at those moments either.
- **At 18 dB it does, and the agent sometimes still does not act.** Session
  `01a165b8-6a6f-7180-96d0-c5210810b4a2`: Flux STT finds a StartOfTurn at about
  22.7 s in the replayed uplink; the live agent did not barge in there. That half
  is Deepgram-side, and the recording reproduces it.

What fixed the device half, measured: `CONFIG_MIC_IN_GAIN` 24 -> 18 dB (no
clipping seen then, though December's recordings at volume 70 found both mics
at full scale 284-457 times in each long reply; residual echo under 100 in
quiet passages), `CONFIG_AEC_UPLINK_VAD_PEAK` 400 -> 200 (the
same threshold at the lower gain -- left at 400 it chopped a talking-over voice
into fragments, and interruptions only landed in the agent's pauses), with noise
suppression on. 30 dB was tried and is worse than 24: the device heard itself read
the time and answered it.

The language model was a separate problem. After a working barge-in on "okay",
gpt-4o-mini picked the story back up; a prompt rule against it was ignored.
gpt-5.4-mini stopped and stayed stopped, and is the model now.

**Ducking was tried and does not work here, and neither would a local barge-in.**
The idea was to turn the agent down (-12 dB) the moment the post-cancellation
signal showed someone talking over it, so the canceller had less echo to fight
during double-talk. It fired on the agent's own voice: 4 times in one reply and 12
in another, with nobody talking, and the agent's volume pumped up and down.
Residual echo is under 100 in quiet passages but crosses 400 in loud ones, and a
voice over the agent lands in the same range -- there is no threshold on this
signal that separates the two, so the device cannot make that call by itself.
Muting the agent on it ("local barge-in") would cut the agent off instead of
fading it. The decision has to stay with Deepgram, which hears the whole signal.

