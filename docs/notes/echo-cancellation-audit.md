# Echo cancellation, checked against the code

> **Audit**, 2026-11-30, of `esp32p4-round-3-4c` at `0cd2ded`. Every claim the
> docs make about echo cancellation was read against the code, and line
> numbers below are as of that commit. Nothing was flashed for this. The P4
> evidence is a serial capture taken during the port on 2026-11-17.
>
> For the history and the measurements behind the design, see
> [echo-cancellation.md](echo-cancellation.md).
>
> **Status, 2026-12-01.** Open items 1-3 are closed, and the board has been
> measured with recordings since: see [Since the audit](#since-the-audit).
> Everything else below stands as written, line numbers included.

## Summary

**Neither board has a hardware echo canceller.** What they have is an echo
*reference*: the ES8311's speaker output is wired back into the ES7210's MIC3
input. The firmware reads that lane in the same frame as the two microphones
and runs esp-sr's standalone canceller on every capture block, which is what
lets the microphone stay open while the agent talks. The device decides only
what to send upstream. Deepgram decides when someone has interrupted.

- **The docs match the code** on every main claim. See the table below.
- **The code does two things the docs don't explain:** a convergence gate
  after boot, and an uplink hold while a tone plays.
- **One gap the docs' own reasoning argues against.** If the canceller fails
  to start, the default build keeps the microphone open during playback with
  nothing cancelling it. Found by reading; never seen on a board.
- **Stale text** in seven places, plus three minor ones.
- **Waveshare's description of the board is accurate except for its "echo
  cancellation circuit".** The schematic shows a passive tap that feeds the
  software canceller its reference; it cancels nothing itself.
- **xiaozhi-esp32, which also runs on this board, agrees on the lane map and
  the frame width.** Its fix for another S3 board suggests the docs overstate
  the duplex constraint. It also runs esp-sr's full AFE here, which this repo
  measured as not fitting.
- **The P4 runs the same code.** A capture shows its reference lane is live
  and the canceller converges. Nobody has talked over the agent on it yet.

## How the device handles echo

In the order `capture_task()` runs it ([audio_io.c](../../main/audio_io.c)):

1. **Read all four ES7210 inputs.** `mic_selected = 0x0F` puts the part into
   4-channel TDM ([audio_codecs.c:254](../../main/audio_codecs.c#L254)). Both
   BSPs leave it unset, which powers only MIC1 and MIC2. The 64-bit frame is
   read as 2 x 32-bit standard I2S, because RX and TX share BCLK and WS. The
   lanes land as `[ref, mic, dead, mic]`
   ([audio_codecs.h:67-71](../../main/audio_codecs.h#L67-L71)).
2. **Split the frame.** The two microphone lanes, 1 and 3, are averaged to
   mono, and lane 0 goes to the canceller as the reference
   ([audio_io.c:1264-1268](../../main/audio_io.c#L1264-L1268)).
3. **Cancel.** `aec_process()` runs in two 512-sample chunks per 1,024-sample
   block ([audio_io.c:1304-1309](../../main/audio_io.c#L1304-L1309)). It is
   esp-sr's standalone AEC, not the AFE: `AEC_MODE_FD_LOW_COST`, filter length
   4, state in PSRAM, suppression from `CONFIG_AEC_NLP_LEVEL` (normal)
   ([audio_io.c:2064-2074](../../main/audio_io.c#L2064-L2074)).
4. **Hold the output back while the filter learns.** The convergence gate,
   described below ([audio_io.c:1325-1337](../../main/audio_io.c#L1325-L1337)).
5. **Half-duplex gate.** Compiled in only when the canceller is off or
   `CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS` is on. Otherwise this spot holds a
   volume ceiling, which never fires at its default of 100
   ([audio_io.c:1410-1438](../../main/audio_io.c#L1410-L1438)).
6. **Uplink VAD.** During playback a block goes upstream only if its post-AEC
   peak reaches `CONFIG_AEC_UPLINK_VAD_PEAK`: 200 at the default 18 dB of mic
   gain, rescaled when the gain changes. The uplink stays open for 1 s after
   the last such block, and a block louder after cancellation than before
   can't open it ([audio_io.c:1469-1507](../../main/audio_io.c#L1469-L1507)).
7. **Noise suppression, level log, session gate, display tap, sink**, in that
   order. The sink also honours the uplink hold
   ([audio_io.c:1686-1696](../../main/audio_io.c#L1686-L1696)).

When Deepgram sends `UserStartedSpeaking`, `on_user_started_speaking()` flushes
playback ([main.c:525-534](../../main/main.c#L525-L534)). That is all of
barge-in on the device side.

Two settings keep the rest of the system from disturbing the canceller:

- **The reference lane's gain** (`CONFIG_AEC_REF_GAIN_DB`, 12 dB) is set after
  every microphone open, because `esp_codec_dev_open()` replays the
  device-wide mic gain over all four inputs and would clip the reference
  ([audio_io.c:2057](../../main/audio_io.c#L2057),
  [audio_io.c:1182](../../main/audio_io.c#L1182)).
- **The amplifier** switches off after 60 s of silence, on battery only.
  Waking it changes the echo path faster than the canceller follows
  (`CONFIG_AUDIO_PA_IDLE_OFF_MS`,
  [audio_io.c:834-841](../../main/audio_io.c#L834-L841)).

## The docs' claims, confirmed

| The docs say | Docs | Code |
|---|---|---|
| Canceller on, microphone open while the agent speaks | [audio-path.md:70-77](../audio-path.md#L70-L77), [tuning.md:59-60](../tuning.md#L59-L60) | `CONFIG_AEC_ENABLE=y`, `CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS=n` ([Kconfig.projbuild:291-327](../../main/Kconfig.projbuild#L291-L327)); neither board's `sdkconfig.defaults.*` overrides them |
| 4-channel TDM read as 2 x 32-bit, lanes `[ref, mic, dead, mic]` | [audio-path.md:26-32](../audio-path.md#L26-L32) | [audio_codecs.c:254](../../main/audio_codecs.c#L254), [audio_codecs.h:67-71](../../main/audio_codecs.h#L67-L71), [audio_io.c:1264-1268](../../main/audio_io.c#L1264-L1268) |
| Playback left-justified into the 32-bit slot | [audio-path.md:31-32](../audio-path.md#L31-L32) | [audio_io.c:1022-1028](../../main/audio_io.c#L1022-L1028) |
| esp-sr's standalone AEC in `FD_LOW_COST`, not the AFE | [audio-path.md:160-164](../audio-path.md#L160-L164) | [audio_io.c:2064-2074](../../main/audio_io.c#L2064-L2074) |
| Reference gain 12 dB, set after the open | [tuning.md:64](../tuning.md#L64), [Kconfig.projbuild:472-497](../../main/Kconfig.projbuild#L472-L497) | [audio_io.c:2057](../../main/audio_io.c#L2057), [audio_io.c:1182](../../main/audio_io.c#L1182) |
| Uplink VAD on the post-AEC peak, 200 at 18 dB, 1 s hangover | [tuning.md:61-62](../tuning.md#L61-L62) | [audio_io.c:1469-1507](../../main/audio_io.c#L1469-L1507), rescaled with the gain at [audio_io.c:2017](../../main/audio_io.c#L2017) |
| Stage order: downmix, AEC, VAD verdict, NS, level log, session gate, tap, sink | [audio-path.md:236](../audio-path.md#L236) | [audio_io.c:1255-1696](../../main/audio_io.c#L1255-L1696), plus two gates the line leaves out (next section) |
| Canceller off means half duplex: playback plus a 300 ms tail | [audio-path.md:79-81](../audio-path.md#L79-L81) | [audio_io.c:1410-1413](../../main/audio_io.c#L1410-L1413), [audio_io.c:97](../../main/audio_io.c#L97), and the BSP's own codecs at [audio_io.c:1952-1963](../../main/audio_io.c#L1952-L1963) |
| The volume ceiling defaults to 100, so it never fires | [tuning.md:65](../tuning.md#L65) | [audio_io.c:1435-1438](../../main/audio_io.c#L1435-L1438) |
| The prompt follows the duplex mode | [Kconfig.projbuild:345-347](../../main/Kconfig.projbuild#L345-L347) | [agent_prompt.c:38](../../main/agent_prompt.c#L38) picks half duplex when the gate is on *or* the canceller is off |
| Noise suppression after the AEC and below the VAD | [audio-path.md:239-246](../audio-path.md#L239-L246) | [audio_io.c:1510-1592](../../main/audio_io.c#L1510-L1592) |
| Amplifier idle-off at 60 s, on battery only | [Kconfig.projbuild:629-652](../../main/Kconfig.projbuild#L629-L652) | [audio_io.c:834-841](../../main/audio_io.c#L834-L841), [main.c:1233](../../main/main.c#L1233) |

## What the code does that the docs don't explain

### A convergence gate after boot

The canceller knows nothing at boot, and the greeting is the first audio it
hears. In three empty-room runs it leaked enough of that first burst for
Deepgram to transcribe the agent's own greeting back as the user, twice
([audio_io.c:228-241](../../main/audio_io.c#L228-L241)).

So until the canceller has seen 16 blocks with a reference peak above 500,
about a second of the agent actually speaking, capture during playback is
dropped whatever the gate is set to
([audio_io.c:1325-1337](../../main/audio_io.c#L1325-L1337)). The canceller
still gets every block; only its output is held back. The count never resets,
so this happens once per boot.

The consequence the docs should state: **the first second or so of agent
speech after a boot can't be interrupted by voice.** The docs name the gate
once, in the table of where removed code lives
([echo-cancellation.md:1020](echo-cancellation.md#L1020)).

### An uplink hold for tones

A pure tone is what the canceller handles worst, and its residue can clear the
uplink VAD and read as the user barging in. So while an alarm chimes into a
live session, and while the Echo game is up (it plays tones too), nothing goes
upstream. The canceller and the display still see everything
([audio_io.c:178-190](../../main/audio_io.c#L178-L190)).
[clock.md:155](../clock.md#L155) covers the chime half.

## Where the code and docs disagree

### If the canceller fails to start, the microphone stays open and uncancelled

`audio_io_init()` treats a failed `aec_create_from_config()`, or a chunk size
that doesn't divide the block, as survivable. It logs
`AEC create failed -- running WITHOUT cancellation` or `AEC unusable` and
carries on ([audio_io.c:2075-2098](../../main/audio_io.c#L2075-L2098)), and
`capture_task()` skips cancellation because its `aec_on` test is false. What
nothing does is close the microphone during playback:

- **The half-duplex gate isn't compiled in.** It exists only when
  `CONFIG_AEC_ENABLE` is off or `CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS` is on
  ([audio_io.c:1410](../../main/audio_io.c#L1410)).
- **The convergence gate doesn't run.** It sits inside `if (aec_on)`.
- **The uplink VAD measures the raw microphone.** The agent's echo there
  reaches thousands of counts on the S3
  ([audio-path.md:367](../audio-path.md#L367) records `L=7438` against
  `out=63`) and 355 in the P4 capture below, against a threshold of 200. The
  check for a block louder after cancellation can't catch it either: the
  downmix is never louder than the louder lane.

So the agent's own voice goes upstream whenever its echo clears 200, which on
the S3 is most of every reply. Meanwhile the build-time prompt tells the model
an echo canceller is present
([full-duplex.md](../../main/prompt/full-duplex.md)). The docs say this must
not happen: "an uncancelled open microphone during playback is the
self-conversation, not barge-in"
([Kconfig.projbuild:337-340](../../main/Kconfig.projbuild#L337-L340), and the
comment at [audio_io.c:1364-1369](../../main/audio_io.c#L1364-L1369) agrees).

**This is from reading the code; it has not been seen on a board.** A failure
is unlikely: the canceller is created once, at boot, on a fresh heap, with its
state in PSRAM.

**How it opened.** `54cc3f4` wrote the fallback when the gate defaulted on, so
a failed canceller fell back to half duplex. `16e098b` turned the gate off by
default the same day (2026-08-30), and nothing re-checked the fallback.
`b4fd648`, from the `aec-gate-guard` branch, handled a different case: a
running canceller that misadapts for one block.

**The fix is a few lines:** treat a canceller that isn't running as half
duplex.

```c
#else
        if (audio_io_playback_active() &&
            (!aec_on || s_volume > CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME)) {
            continue;
        }
#endif
```

`aec_on` is already in scope there. The prompt would still promise full
duplex, the same mismatch the docs accept for the volume ceiling
([Kconfig.projbuild:388-391](../../main/Kconfig.projbuild#L388-L391)).

### Stale text

| Where | Says | Now |
|---|---|---|
| [idf_component.yml:50-53](../../main/idf_component.yml#L50-L53) | the canceller is "only instantiated under CONFIG_AEC_ENABLE, which is default off" | on by default ([Kconfig.projbuild:293](../../main/Kconfig.projbuild#L293)) |
| [Kconfig.projbuild:177](../../main/Kconfig.projbuild#L177), the greeting's help | "There is no barge-in on this board" | barge-in is the shipping default |
| [audio-path.md:127-144](../audio-path.md#L127-L144) | the gate stays on and the AEC scaffolding was removed | 2026-08-26 history in the present tense; [lines 160-180](../audio-path.md#L160-L180) supersede it |
| [audio-path.md:185-191](../audio-path.md#L185-L191) | "Nothing has been measured on the device" | measured from 2026-08-29 on ([lines 160-180](../audio-path.md#L160-L180)); the paragraph also sits below the conclusion it predates |
| [echo-cancellation.md:1188-1192](echo-cancellation.md#L1188-L1192) | uplink threshold "default 400"; residual echo "runs 5-40 counts and never reaches the threshold" | 200 since the 2026-10-22 gain change; residual echo crosses 400 in loud passages, so the uplink is open for about 86% of a reply ([Kconfig.projbuild:442-450](../../main/Kconfig.projbuild#L442-L450)) |
| [Kconfig.projbuild:416-421](../../main/Kconfig.projbuild#L416-L421), the `AEC_UPLINK_VAD` help | residual echo "is a few tens of counts and nothing is sent" | the same correction, from the next option's help |
| [audio_io.c:1451-1455](../../main/audio_io.c#L1451-L1455) | residual echo is "a few tens of counts", so the test "separates cleanly on a plain peak" | no threshold on this signal separates echo from a voice ([audio-path.md:529-531](../audio-path.md#L529-L531)) |

The last three describe the S3. The P4 capture below fits the old description:
its residual echo stayed at 30 or under.

Minor:

- [CMakeLists.txt:88-89](../../main/CMakeLists.txt#L88-L89) says the prompt
  block is picked from `CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS`.
  [agent_prompt.c:38](../../main/agent_prompt.c#L38) also checks
  `CONFIG_AEC_ENABLE`, correctly.
- [Kconfig.projbuild:665-667](../../main/Kconfig.projbuild#L665-L667), the
  `AUDIO_CAPTURE_ALWAYS` help: "the half-duplex mic gate then deafens the
  mic". Only in a half-duplex build.
- [Kconfig.projbuild:634](../../main/Kconfig.projbuild#L634), the
  `AUDIO_PA_IDLE_OFF_MS` help: "The amplifier (GPIO46)". That is the S3's
  pin. The P4's is GPIO 53, and it never idles off (below).

## Waveshare's description of the S3 board

Waveshare describes the board like this:

> The ESP32-S3-Touch-AMOLED-1.75C is a high-performance, highly integrated MCU
> board designed by Waveshare. It features a CNC-machined aluminum alloy case,
> offering a compact and premium appearance. Onboard 1.75inch AMOLED
> capacitive touch display, highly integrated power management chip, 6-axis
> sensor (3-axis accelerometer and 3-axis gyroscope), low power audio codec,
> echo cancellation circuit, and so on. Built-in speaker and with reserved
> space for Lithium Batt, providing powerful support for rapid development and
> product prototype validation.

It was checked against the board's [published schematic][schematic], the BSP
(`waveshare/esp32_s3_touch_amoled_1_75c`), an I2C scan of the board and the
repo's photo of it. Everything holds except the echo cancellation circuit.

### The "AEC" block, as drawn

The block labelled "AEC" on the schematic (R37–R46, C75–C83) copies the
codec's differential output, OUTP and OUTN, into ES7210 MIC3:

- **DC blocking.** C75/C82 (0.47 µF) remove the codec output's DC bias, and
  C76/C83 (0.22 µF) keep DC out of the ES7210.
- **A divider.** R37/R44 (2.2k), R38/R45 (10k) and R39/R46 (20k) in series,
  into R40 (4.3k) across the pair. R41 ("NC/3.3k") is a fitting option for
  more attenuation.
- **Filtering.** C79 (10 nF), C81 (2.2 nF) and C80 (100 pF) across the pair
  roll off the highs and RF.

Every part is passive, so the block cancels nothing: it hands the software
canceller its reference. It taps the codec's own output pins, and the NS4150B
amplifier takes its input from the same OUTP and OUTN nets (through C40/R26
and C45/R28). So the reference is the signal before the amplifier, and carries
none of the amplifier's or the speaker's distortion. A linear canceller can't
remove what isn't in its reference, which is the reasoning behind keeping
`CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME`.

Modelled from the part values as a differential ladder:

| | at 1 kHz | −3 dB point | 4 kHz | 8 kHz |
|---|---|---|---|---|
| R41 not fitted | −24.6 dB | 2.9 kHz | −5.1 dB | −12.3 dB |
| R41 fitted (3.3k) | −31.6 dB | 3.0 kHz | −5.0 dB | −12.1 dB |

The 4 kHz and 8 kHz columns are relative to 1 kHz. Both rows assume the
ES7210's input draws little current; with 10k of input impedance the 1 kHz
figure becomes −27.6 dB.

That loss is why MIC3 gets its own gain, `CONFIG_AEC_REF_GAIN_DB` (12 dB). At
0 dB the reference sat near −45 dBFS
([Kconfig.projbuild:484-486](../../main/Kconfig.projbuild#L484-L486)). The
roll-off above 3 kHz becomes part of the echo path the canceller's adaptive
filter learns.

The schematic also confirms the routing that
[audio_codecs.h](../../main/audio_codecs.h) describes. R47 (51 Ω) joins ES7210
SDOUT1/TDMOUT to GPIO10. R48, which would join SDOUT2 to the same line, is not
fitted, so the 4-channel TDM frame on SDOUT1 is the only way MIC3 reaches the
S3.

### The description, claim by claim

| Claim | Verdict | Evidence |
|---|---|---|
| Waveshare-designed ESP32-S3 board | True | Waveshare's logo on the schematic and the silkscreen. ESP32-S3R8 (8 MB PSRAM in the package) with 16 MB of flash (XM25QH128) |
| "High-performance, highly integrated" | Marketing | Fair on parts count. On this project internal RAM is the limit: esp-sr's ~70 kB AFE didn't fit beside the display and TLS ([audio-path.md:127-144](../audio-path.md#L127-L144)) |
| CNC-machined aluminium alloy case | Not verifiable here | Outside the schematic and the code. The [repo's photo](../images/device-orb.png) shows a round silver metal housing with two side buttons |
| 1.75" AMOLED capacitive touch display | True | A CO5300 AMOLED controller at 466 x 466 and a CST9217 touch chip at I2C 0x5A, on a 31-pin flex connector (J3). The 1.75" figure is Waveshare's |
| Highly integrated power management chip | True | AXP2101 (UP1) at 0x34: DC-DC converters, LDOs, a charger and a fuel gauge. It can't measure current, and the BSP has no driver for it; this repo has its own ([battery.c](../../main/battery.c)) |
| 6-axis sensor | True | QMI8658 (U3) at 0x6B, found by the I2C scan in [clock.md:26-27](../clock.md#L26-L27). The BSP doesn't support it (`BSP_CAPS_IMU 0`) |
| Low-power audio codec | True | ES8311 (U6) for playback, with an ES7210 four-channel ADC (U8) for the microphones and an NS4150B amplifier (U7). "Low power" is the maker's description; not measured here |
| Echo cancellation circuit | **Misleading** | The "AEC" block above is a passive reference tap; the cancelling is software. Waveshare's BSP never uses it: it leaves `mic_selected` unset, so MIC3 is never powered, and with R48 not fitted the reference only reaches the S3 through the 4-channel TDM capture in [audio_codecs.c](../../main/audio_codecs.c) |
| Built-in speaker | True | H3, the SPK pads: a 1511 cavity speaker, 8 Ω 1 W, per the schematic's part note, driven by the NS4150B |
| Reserved space for a lithium battery | True | J1, a 2-pin PH1.25 connector marked BAT, wired to the AXP2101's charger. The bench unit runs on a 500 mAh cell |
| "Powerful support for rapid development" | Marketing | The BSP covers the display, touch, speaker and microphones (`BSP_CAPS_*`). The buttons, the IMU, the power chip and the echo reference are left to the application |

Also wrong in Waveshare's material, outside this description: the BSP's header
lists an RTC on the I2C bus, and the board has none
([clock.md:24-29](../clock.md#L24-L29)).

[schematic]: https://github.com/waveshareteam/ESP32-S3-Touch-AMOLED-1.75C/raw/main/hardware/schematic/ESP32-S3-Touch-AMOLED-1.75C-schematic.pdf

## Compared with xiaozhi-esp32

[xiaozhi-esp32][xiaozhi] is an open-source voice-assistant firmware with
builds for this board, both the 1.75 and the 1.75C ([its board
folder][xz-board]), and for the P4 3.4C. It was read at
[`71add18`][xz-commit] (2026-11-29), not built or run. Three points bear on
this audit.

### It agrees on the lane map

xiaozhi's codec selects all four ES7210 inputs, as this repo does, and gives
the TDM slot order as MIC1, MIC3, MIC2, MIC4
([box_audio_codec.cc:213-214][xz-slots]). This repo reads the 64-bit frame as
two 32-bit words, which arrive MSB-first and are stored little-endian, so each
pair of 16-bit slots swaps in memory: MIC3, MIC1, MIC4, MIC2. That is exactly
the `[ref, mic, dead, mic]` that `9479446` measured
([audio_codecs.h:54-71](../../main/audio_codecs.h#L54-L71)). Two codebases
now agree on it.

### Its newest commit uses this repo's frame-width design

`71add18` fixes the M5Stack CoreS3, another ESP32-S3 board where the ES7210
and the amplifier share BCLK and WS. Its message: "Pair four 16-bit TDM RX
slots with two 32-bit standard I2S TX slots so playback can continue while the
reference is captured. … Write signed speaker samples into the high 16 bits of
a bounded PCM32 buffer." That is the 64-bit frame and the left-justified
playback this repo already uses
([audio_codecs.c:117-121](../../main/audio_codecs.c#L117-L121),
[audio_io.c:1022-1028](../../main/audio_io.c#L1022-L1028)).

Two consequences:

- **The docs overstate the constraint.** They say the RX side "cannot be put
  in TDM mode independently"
  ([audio_io.c:41-45](../../main/audio_io.c#L41-L45)), and that RX and TX
  "cannot be configured separately"
  ([audio-path.md:26-29](../audio-path.md#L26-L29)). The CoreS3 fix keeps RX
  in TDM mode and only widens TX to match, so on that evidence it's the frame
  width that has to match, not the mode. This repo's approach is unaffected;
  only the wording is wrong.
- **xiaozhi's code for this board still has the mismatch.** The board uses
  `BoxAudioCodec`, which pairs standard 16-bit TX with 4 x 16-bit TDM RX
  ([box_audio_codec.cc:112-182][xz-duplex]): the combination the CoreS3 fix
  replaced. What that does on this board would take a run to see.

### It runs the full AFE on this board

xiaozhi runs esp-sr's whole audio front-end here, not the standalone
canceller: `AFE_TYPE_FD`, with `FD_LOW_COST` AEC at very aggressive
suppression, a VAD and WakeNet, allocated with `AFE_MEMORY_ALLOC_MORE_PSRAM`
([afe_audio_engine.cc:126-185][xz-afe]). This repo measured the AFE as not
fitting, at about 70 kB of internal RAM (`a4fa137`,
[audio-path.md:127-144](../audio-path.md#L127-L144)), with `MORE_PSRAM`
already set but with `AFE_TYPE_VC`. `AFE_TYPE_FD`, "full duplex scenarios",
is in this repo's esp-sr 2.5.1 too, and has never been measured here.

That is a lead, not a contradiction: xiaozhi's display, TLS and IDF 6 budgets
differ, and it pins esp-sr 2.4.7. It's only worth chasing for an on-device VAD
or wake word. The standalone canceller already does the echo job for about
14.7 kB.

[xiaozhi]: https://github.com/78/xiaozhi-esp32
[xz-commit]: https://github.com/78/xiaozhi-esp32/commit/71add1874812a780245acdae8581c1593fb6490a
[xz-board]: https://github.com/78/xiaozhi-esp32/tree/71add1874812a780245acdae8581c1593fb6490a/main/boards/waveshare/esp32-s3-touch-amoled-1.75
[xz-slots]: https://github.com/78/xiaozhi-esp32/blob/71add1874812a780245acdae8581c1593fb6490a/main/audio/codecs/box_audio_codec.cc#L213-L214
[xz-duplex]: https://github.com/78/xiaozhi-esp32/blob/71add1874812a780245acdae8581c1593fb6490a/main/audio/codecs/box_audio_codec.cc#L112-L182
[xz-afe]: https://github.com/78/xiaozhi-esp32/blob/71add1874812a780245acdae8581c1593fb6490a/main/audio/engines/afe_audio_engine.cc#L126-L185

## The P4

**Nothing in the docs covers it.** [boards.md](../boards.md) lists the same
two codecs and says nothing about echo. Every ERLE and barge-in number in the
docs and the Kconfig help was measured on the S3, before the P4 arrived on
2026-11-16.

**It runs the S3's code unchanged.**
[audio_codecs.c](../../main/audio_codecs.c) has no board branch: it builds the
codecs from the P4 BSP's pin names, with the same TDM setup and lane order,
and `sdkconfig.defaults.esp32p4` overrides no AEC option. Two things differ:

- **esp-sr is 2.6.2 on the P4** (`dependencies.lock.esp32p4`) and 2.5.1 on the
  S3 (`dependencies.lock`). The canceller's measured RAM cost and ERLE are
  2.5.1 figures.
- **The amplifier never switches off.** The P4 has no battery, so it always
  counts as external power ([main.c:1207-1211](../../main/main.c#L1207-L1211)),
  and the amplifier wake that `CONFIG_AUDIO_PA_IDLE_OFF_MS` works around can't
  happen.

### What a capture shows

Taken on the P4 on 2026-11-17, during the port. The capture file wasn't kept;
these lines come from the transcript of the session that recorded it. The
boot line:

```
I (1634) audio_io: AEC: FD_LOW_COST, chunk=512, 2 per capture block, nlp=0, gate=OFF (full duplex)
```

One turn from a later boot that day, without the agent's sentences:

```
I (44712) dg_agent: user: Tell me a short, uh, three short sentences about an ocean.
I (44885) audio_io: mic peak L=11 R=9 out=9 ref=2 dead=2 ns=0
I (45017) ui: EVT beh LISTENING->SPEAKING after=4.54s
I (46728) audio_io: AEC converged (16 blocks of reference audio)
I (47124) audio_io: mic peak L=260 R=355 out=8 ref=1663 dead=2 ns=1 (agent speaking)
I (47634) audio_io: mic peak L=10 R=12 out=2 ref=16 dead=2 ns=7 (agent speaking)
I (48142) audio_io: mic peak L=10 R=9 out=1 ref=2 dead=2 ns=0 (agent speaking)
I (48652) audio_io: mic peak L=165 R=206 out=30 ref=1149 dead=2 ns=12 (agent speaking)
I (49162) audio_io: mic peak L=49 R=61 out=27 ref=272 dead=2 ns=46 (agent speaking)
I (49691) audio_io: mic peak L=173 R=243 out=29 ref=848 dead=2 ns=37 (agent speaking)
I (50198) audio_io: mic peak L=9 R=11 out=3 ref=3 dead=2 ns=0 (agent speaking)
I (50725) audio_io: mic peak L=36 R=49 out=5 ref=122 dead=2 ns=4 (agent speaking)
I (51011) dg_agent: agent finished speaking
I (51232) audio_io: mic peak L=22 R=33 out=7 ref=104 dead=2 ns=4 (agent speaking)
I (51742) audio_io: mic peak L=127 R=172 out=3 ref=899 dead=2 ns=2 (agent speaking)
I (52265) ui: EVT beh SPEAKING->LISTENING after=7.25s
```

Telemetry from the same capture, seven turns in:
`turns=7 updrop=0 txdrop=0 vadsup=217`.

What it shows:

- **The reference lane is live.** Lane 0 peaks at 1,663 while the agent speaks
  and reads 2 in silence, so this board taps its speaker into MIC3 the way the
  S3 does. Its schematic hasn't been checked.
- **The lane order is the same.** Lane 2 reads 2 throughout, like the S3's
  dead MIC4.
- **The canceller converges.** It did so 1.7 s into the reply. On the four
  blocks with the most reference signal, the peak ratio the docs use for ERLE
  (`L`/`R` against `out`) comes to 17-35 dB, against the S3's 22.4 dB mean at
  volume 70. That is four blocks at an unknown volume: a sign of life, not a
  measurement.
- **The uplink gate works.** Over seven turns it held back 217 blocks of
  playback, with no uplink drops.
- **The echo is much quieter than on the S3.** The raw echo peaked at 355,
  where the S3 reads thousands. The volume wasn't logged, so this could be the
  volume, the enclosure, or both. If it holds at the factory volume, residual
  echo here (30 or less) sits far below the 200 threshold. That is the clean
  separation the older docs describe, which October's recordings showed the S3
  doesn't have.

What it doesn't show:

- **Barge-in.** No saved session records anyone talking over the agent on the
  P4. In the serial output kept from the port and the soak tests (2026-11-17
  to 11-20), `user started speaking` appears three times, each while the board
  was listening.
- **ERLE at a known volume**, or over more than one reply.

## Since the audit

Work on the `xiaozhi-improvements` branch, 2026-11-30 to 12-01, taking what
works from xiaozhi-esp32. Measured on the S3 at volume 70 and 18 dB of mic
gain, with the Mac speaking six fixed questions (`host/voice_demo.py
--questions`) and the recorder on, one run per configuration.

- **The fallback gap is closed** (`558de03`). Duplex is decided at runtime from
  whether the canceller runs, as xiaozhi does, and the prompt follows it per
  session. On the S3, a bench build that skips the canceller
  (`CONFIG_AEC_BENCH_FAIL`) logged `EVT duplex half (canceller not running)`.
- **The recorder now keeps the reference and the canceller's output**
  (`fa4eda5`), so ERLE comes from energy over whole replies rather than the
  3 s log line. Long replies: about 32-35 dB median, about 15 dB at the 10th
  percentile.
- **18 dB isn't clip-free.** Both microphones hit full scale 284-457 times in
  each long reply, against the "no clipping" the docs had.
- **The canceller damaged the user's words after a reply.** Replaying the
  recorded lanes into Flux showed the raw microphone heard right where the
  canceller's output was garbled. While the speaker is silent the raw
  microphone now goes upstream (`4d9a2aa`, `CONFIG_AEC_IDLE_PASSTHROUGH`).
- **The uplink gate stays.** With it off, the largest free internal block fell
  to 1,792 B, beside the 1,630 B allocation whose failure drops the session.
  xiaozhi cuts the bandwidth with Opus instead, which the Agent API refuses.
  Mu-law, which it accepts, kept the block at 14,848 B but cost recognition at
  this board's quiet uplink level (`dcb0e43`, off by default).
- **The stale text, the duplex wording and the convergence gate** are fixed or
  documented in the code comments, the Kconfig help and
  [audio-path.md](../audio-path.md#what-reaches-deepgram-while-the-agent-talks).

## Open items

Each says whether it needs a person. 1-3 are done.

1. **Close the fallback gap.** Done in `558de03`. Code; unattended. Check it
   with a bench build that forces `s_aec` to `NULL`. The greeting is enough
   playback: with the fix, no `mic peak ... (agent speaking)` lines appear
   during it, because the level log runs after the gate.
2. **Fix the stale text**, and reword the duplex constraint as matching frame
   widths (see the xiaozhi section). Done. Docs; unattended.
3. **Document the convergence gate** in [audio-path.md](../audio-path.md),
   with its effect on barge-in after a boot. Done. Docs; unattended.
4. **Barge-in on the P4. Needs a person.** Flash the P4 and capture its
   console (1,000,000 baud; opening the port resets the board). Ask for
   something long, such as "Tell me a story about a lighthouse." While it
   talks, say "Stop" or ask something else, three times across two replies. A
   pass is `dg_agent: user started speaking` during a reply, followed by
   `EVT beh SPEAKING->LISTENING`.

   An unattended version would need a talk-over step in
   [host/voice_demo.py](../../host/voice_demo.py). It already synthesises
   speech and plays it through the Mac's speaker, but waits for the board to
   go quiet first. Its own notes say lines played over the board's playback
   tail were "lost to its echo handling"
   ([voice_demo.py:229-233](../../host/voice_demo.py#L229-L233)), so a miss
   from the Mac's speaker could be level rather than cancellation.
5. **ERLE on the P4 at the factory volume.** Unattended: `host/voice_demo.py`
   can ask the questions. Read the `mic peak` lines marked
   `(agent speaking)`, and the volume from the boot line
   `codecs open: ... volume N`.
6. **The P4 schematic.** Desk work: look for the reference tap the capture
   implies, and compare it with the S3's block described above.
7. **`AFE_TYPE_FD`'s internal-RAM cost on the S3**, only if an on-device VAD
   or wake word is wanted. Bench; unattended: read `int=` and `intmax=` on the
   TLM line with a session live.

## How this was checked

- **Read** at `0cd2ded`: [audio-path.md](../audio-path.md),
  [tuning.md](../tuning.md), [echo-cancellation.md](echo-cancellation.md),
  [boards.md](../boards.md), the Kconfig help, the prompt blocks, and the code
  cited above.
- **Compared** both boards' `sdkconfig.defaults*` and lock files, and the P4
  BSP (`waveshare/esp32_p4_wifi6_touch_lcd_xc` 3.0.1). It has no echo code and
  leaves `mic_selected` unset, as the S3's does.
- **Read** the S3 board's published schematic for the reference tap and for
  Waveshare's description, and modelled the tap's response from its part
  values.
- **Read** xiaozhi-esp32 at `71add18`: its folder for this board,
  `BoxAudioCodec`, `AfeAudioEngine`, and the CoreS3 fix's commit message. It
  was not built or run.
- **Attributed** the P4 capture by its serial port and `bat=-1` (the P4 has no
  battery). The barge-in search covered all serial output kept from sessions
  between 2026-10-20 and 2026-11-20. Every barge-in in it predates the P4.
- **Nothing was flashed or run** for this audit.
