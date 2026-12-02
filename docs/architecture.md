# Architecture

A map of `deepgram_agent`: what the modules are, which task each one runs on,
and how audio gets from the ES7210 microphone to Deepgram and back to the ES8311
speaker. The README explains *why* each piece is the way it is; this document is
the shape of it.

Hardware is a Waveshare ESP32-S3-Touch-AMOLED-1.75C: 466x466 round AMOLED over
QSPI, ES7210 mic and ES8311 speaker on one duplex I2S peripheral, capacitive
touch, and a BOOT button on GPIO 0.

## Modules

Every arrow is a call, pointing from caller to callee. The one rule the whole
layout defends: **nothing outside `ui.c` and the faces may call `lv_*`** — which
is why the catalogs (`voices`, `faces`, `orb_colors`) are separate from the code
that draws. A colour stays a plain `0xRRGGBB` until `orb_raster.c` for the same
reason.

```mermaid
flowchart TB
    subgraph app["Application"]
        main["main.c<br/><i>boot order, telemetry loop,<br/>idle timeout, tap interrupt, sleep</i>"]
        session["session_ctl.c<br/><i>start/stop worker task</i>"]
        boot["boot_button.c<br/><i>GPIO 0: click = toggle, 3 s = forget network</i>"]
    end

    subgraph net["Network"]
        agent["dg_agent.c<br/><i>Agent API WebSocket client</i>"]
        sta["wifi_sta.c<br/><i>station bring-up</i>"]
        creds["wifi_creds.c<br/><i>NVS credentials</i>"]
        prov["wifi_prov.c<br/><i>SoftAP captive portal</i>"]
    end

    subgraph persona["Persona"]
        prompt["agent_prompt.c<br/><i>assembles main/prompt into one system prompt</i>"]
        aname["agent_name.c<br/><i>what it is called + NVS</i>"]
    end

    subgraph mem["Memory"]
        hstore["history_store.c<br/><i>the conversation on flash:<br/>A/B slot ring in `storage`</i>"]
    end

    subgraph cat["Catalogs (LVGL-free, so the WebSocket side can read them)"]
        voices["voices.c<br/><i>Flux voices, languages + NVS</i>"]
        faces["faces.c<br/><i>face names for the schema</i>"]
        colors["orb_colors.c<br/><i>orb colour names + RGB</i>"]
    end

    subgraph audio["Audio"]
        aio["audio_io.c<br/><i>duplex I2S, playback ring, capture task,<br/>optional AEC + uplink VAD</i>"]
    end

    subgraph power["Power"]
        bat["battery.c<br/><i>AXP2101 fuel gauge, read-only, own sampler</i>"]
    end

    subgraph time["Time"]
        clk["clock.c<br/><i>SNTP, timezone, 12/24-hour</i>"]
        tz["tz_table.c<br/><i>IANA to POSIX rules</i>"]
        alm["alarms.c<br/><i>timers + alarms, NVS, ringing</i>"]
        sched["alarm_sched.c<br/><i>next occurrence, parsing;<br/>host-testable</i>"]
    end

    subgraph disp["Display"]
        ui["ui.c<br/><i>panel, touch, canvas, frame timer, VAD</i>"]
        spectrum["face_spectrum.c<br/><i>FFT bars</i>"]
        orbface["face_orb.c<br/><i>behaviour blend</i>"]
        geo["orb_geometry.c<br/><i>pure math, host-testable</i>"]
        raster["orb_raster.c<br/><i>dots to pixels</i>"]
        arc["arc_text.c<br/><i>the status word, bent along the bezel</i>"]
    end

    main --> session & aio & ui & boot & sta & creds & prov & voices & bat & clk & alm
    clk --> tz
    alm --> sched & clk & aio & ui
    alm -. "announce / start_soon" .-> agent & session
    agent --> clk & alm
    prov --> clk
    session --> agent
    agent --> voices & faces & colors & ui & aio & prompt & aname & bat & hstore
    prompt --> voices & faces & colors & aname
    agent -. "on_reload_required" .-> session
    boot -. "toggle / erase+reboot" .-> session
    main -. "toggle / restart, or interrupt<br/>the reply without session_ctl" .-> session
    ui -. "tap / hold" .-> main
    aio -- "taps" --> ui
    ui --> spectrum & orbface
    ui --> colors & arc
    session -. "history flush<br/>(the only task allowed to block on flash)" .-> agent
    orbface --> geo & raster
    prov --> creds & ui
    sta --> creds
```

`components/tcp_transport/` overrides ESP-IDF's component of the same name to
patch one line of `transport_ws.c`: `agent.deepgram.com` 404s on a
`Host: host:443` header. Only that file is copied; everything else is referenced
straight out of `$IDF_PATH`, so the override stays a single-file diff.

## The audio path

One duplex I2S peripheral means one sample rate for both directions — 16 kHz
mono, `linear16`, which is what `DG_AUDIO_SAMPLE_RATE` pins. `audio_io.c` owns
both codecs for that reason: opening one reconfigures the other.

```mermaid
flowchart LR
    mic(["ES7210 mics<br/>+ echo reference"]) -->|"4-ch TDM"| cap["capture task<br/>prio 7, core 1<br/><i>1024 frames = 64 ms</i>"]
    cap -->|"mics averaged, echo cancelled"| gate{"capture<br/>enabled?"}
    gate -->|yes| sink["mic_to_agent()"]
    gate -->|no| drop1(["dropped"])
    sink --> ws["dg_agent_send_audio()<br/><i>no-op until READY</i>"]
    ws ==>|"binary frames"| dg{{"Deepgram Agent API<br/>wss://agent.deepgram.com<br/>/v1/agent/converse"}}

    dg ==>|"binary TTS"| oncb["on_audio()<br/><i>WebSocket task</i>"]
    oncb --> ring["playback ring<br/>384 kB PSRAM = 12.3 s mono"]
    ring --> play["playback task<br/>prio 6, core 1<br/><i>mono duplicated to L+R</i>"]
    play -->|"I2S, blocking write"| spk(["ES8311 speaker"])

    gate -.->|"capture tap"| uifeed["ui_feed_mic()"]
    play -.->|"playback tap"| uifeed2["ui_feed_agent()"]
    uifeed & uifeed2 --> uibox["ui.c<br/><i>level, VAD, band split</i>"]

    dg -.->|"UserStartedSpeaking"| flush["audio_io_flush()<br/><i>barge-in</i>"]
    flush -.-> ring
```

Three things in that picture are load-bearing:

- **The ring absorbs pacing.** Deepgram delivers a whole turn faster than it
  plays. The visualizer is tapped at the *drain* end, not at `audio_io_play()`,
  so it stays in step with the speaker instead of racing ahead and finishing
  while the device is still talking.
- **Capture is gated while the agent talks, and parked when nothing wants it.**
  The gate is off by default — `CONFIG_AEC_ENABLE` puts a real canceller in the
  path and the microphone stays open, so the device can be talked over. Setting
  `CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS` brings the half-duplex gate back for
  hardware that needs it; see audio-path.md. When it is on it sits *below* the
  read, so a gated task still reads
  and downmixes and throws the result away. That is fine for the length of a
  reply, and wasteful for the 88% of the device's life with no session at all,
  so `capture_task` has a second tier above the read: when the session gate is
  shut *and* monitor mode is off, it closes the ES7210 outright and polls every
  100 ms until something wants samples again. Closing it from the task that
  reads it is the only safe place; waking costs one poll plus the open, against a
  1.1–6.0 s handshake. `CONFIG_AUDIO_CAPTURE_ALWAYS` compiles the park out.
- **Barge-in drops queued audio.** When Deepgram says the user started speaking,
  anything still in the ring is a reply they have already talked over. A tap on
  the centre button while the speaker is busy does the same flush deliberately —
  see "The tap interrupt" below. Both routes are live by default: the voice path
  because the microphone stays open, and the tap because it works in any room and
  needs no canceller. In a half-duplex build the tap is the *only* barge-in
  there is, because the microphone is gated exactly when someone would be
  talking over it.

## Session lifecycle

`session_ctl.c` exists because stopping is slow and blocking, the gesture that
triggers it arrives on the LVGL task holding the LVGL lock, and the WebSocket
client refuses stop/close called from its own event task. So every request is
signalled to a worker pinned away from the audio core.

```mermaid
stateDiagram-v2
    [*] --> Stopped

    Stopped --> Connecting: request_start / tap / BOOT click
    Connecting --> Buffering: socket open, Settings sent
    Buffering --> Ready: SettingsApplied
    Ready --> Ready: conversation turns
    Ready --> Connecting: socket dropped (client retries)

    Ready --> Stopped: request_stop (idle timeout)
    Ready --> Stopped: tap (speaker not busy)
    Buffering --> Stopped: tap
    Connecting --> Stopped: tap

    Ready --> Ready: set_voice / reset_voice (UpdateSpeak, in place)
    Ready --> Reloading: voice update refused, or in-place off
    Reloading --> Connecting: reopen with new Settings

    Ready --> Failed: transport / handshake error
    Connecting --> Failed: transport / handshake error
    Failed --> Connecting: hold / BOOT click

    Ready --> Forgotten: new_conversation (confirmed)
    Stopped --> Forgotten: hold again
    Forgotten --> Connecting: fresh Settings, greeting fires

    note right of Reloading
        The fallback when an Update* is
        refused, and the only route with
        CONFIG_DEEPGRAM_VOICE_UPDATE_IN_PLACE
        off. The recent turns are replayed
        into it, so the conversation survives.
    end note

    note right of Forgotten
        The ONLY two paths that clear the
        conversation, and both are confirmed.
        Nothing else does -- a tap, a hold,
        the idle timeout and a reconnect all
        keep it. See persistence.md.
    end note

    note right of Stopped
        The conversation is KEPT here, and on
        flash -- so this survives a reboot as
        well as a dropped socket. The centre
        reads "stopped, saved", and the next
        start reads "resuming".

        Idle timeout watches Deepgram's own
        end-of-turn and start-of-speech, plus
        playback -- never the local VAD, so a
        headless boot still times out.

        Thirty seconds after this state is
        reached the panel and radio sleep.
        See "Sleep" below.
    end note
```

Inputs that drive this are deliberately interchangeable: a screen tap, a BOOT
button click, the idle timer, and the agent's own function calls all land on the
same non-blocking `session_ctl_request_*()` surface.

**No transition here forgets the conversation** except the two marked
`Forgotten`. That is a change: a deliberate tap-to-stop used to clear it, on the
reading that stopping on purpose means being finished. A tap is how you stop the
device streaming, and people reach for it for reasons that have nothing to do
with being done talking, so the gesture that was easiest to hit was also the only
one that destroyed something. [persistence.md](persistence.md) has the store, the
write cadence and the confirmation rules.

### The tap interrupt

One target, two meanings, and exactly one of them per tap. `on_gesture()` in
`main.c` branches on `audio_io_playback_active()`: the speaker being busy means
"stop talking", anything else means "start or end the conversation". It is an
`if`/`else` on purpose — an interrupt must never be able to also hang up. The
interrupt used to have a target of its own, everything outside the 70 px button,
which collected every brush of the bezel; `ui.h` and
`docs/notes/echo-cancellation.md` both
record that complaint.

Silencing a reply takes two halves, because the flush cannot see whether the
reply is still *arriving*:

- **`audio_io_flush()`** empties the ring, which is the whole job for a tap after
  the last byte has landed — logged as `EVT interrupt (tail)`.
- **`audio_io_mute_playback(true)`** is the other half when a turn is still
  inbound. Deepgram has no interrupt message and keeps sending: 410 kB of story
  measured arriving over the 14 s after one tap, all of it discarded. Without the
  mute the agent merely pauses and resumes mid-word.

The mute is released by `on_user_started_speaking()` — which is why it must not
gate the microphone — with a `MUTE_MAX_MS` deadline as a backstop for a tap that
is never followed by speech, and an explicit `end_interrupt()` on a new socket, a
dead stream, and a deliberate stop, since a deadline outliving its session was
observed firing four seconds into the next one. An `INTERRUPT_GRACE_MS` window
after a tap swallows the second press of an impatient double-tap, which would
otherwise land on the toggle arm and hang up.

None of this goes through `session_ctl`: `request()` drops anything arriving
while busy or inside `COOLDOWN_MS`, which is exactly when someone interrupts.
Every call is a single flag store, safe on the LVGL task.

### Sleep

With a session up the board runs the panel at full brightness and ~29 fps, Wi-Fi
with modem sleep disabled, and both codecs clocked — and it used to stay that way
after the session ended, which is 88% of its life. That is where the heat was
going.

`SLEEP_AFTER_STOPPED_MS` is 30 s measured from the session stopping, and the
session stops after `CONFIG_SESSION_IDLE_TIMEOUT_S` (default 15) of quiet, so
sleep lands about 45 s after anyone last spoke — long enough that a pause in a
conversation never reaches it. Provisioning needs no guard: `enter_provisioning()`
is `noreturn` and runs before the telemetry loop, so the timer cannot engage
while the setup QR is up.

```mermaid
flowchart LR
    tlm["main.c telemetry loop<br/><i>1 Hz</i>"] -->|"stopped > 30 s<br/>or charge < critical"| want["ui_set_sleep(true, dim)<br/><i>a request, not an act</i>"]
    want --> lvgl["LVGL task applies it<br/><i>refuses during the display test</i>"]
    lvgl --> panel["frame timer 200 ms, the orb clock<br/>100%, 40% after 2 min, off after 5,<br/>15% if critical<br/>CPU free to drop to 80 MHz"]
    touch(["touch"]) -.->|"withdraws the request<br/>and wakes at once"| lvgl
    lvgl --> truth["ui_is_asleep()"]
    truth -->|"tracked by the loop"| radio["wifi_sta_set_power_save_mode()<br/><i>max modem sleep asleep, min awake,<br/>none in a session</i>"]
    mic["capture task parks itself<br/><i>independently, 30 s earlier</i>"]
```

Three things about that shape:

- **The panel is the source of truth, not the loop.** `ui_set_sleep()` only
  stores a request; the frame timer applies it on the LVGL task, and a touch
  withdraws it and wakes the panel there and then without telling the loop. So
  the loop reads `ui_is_asleep()` back and *detects* the wake edge rather than
  assuming it, restarting the 30 s count from the wake.
- **A critical battery is the one thing that outranks the session.** Below
  `CONFIG_BATTERY_CRITICAL_PCT` the loop holds the panel asleep whether or not a
  session is running, checked *ahead* of the branch that would otherwise wake it
  and dims it to 15 % — the panel is the largest draw on the board and dimming
  it is the only lever this firmware has over the remaining charge. It is the
  only sleep that dims. The session itself is left alone:
  a device that hangs up mid-sentence to save power is worse than one that goes
  dark and keeps talking.
- **Asleep it keeps drawing, slowly, at full brightness.** It shows the orb clock
  (see [clock.md](clock.md#the-sleep-clock)), which is there to be read across a
  room — at the old 15 % it was not. A frozen or black panel reads as a crashed
  device, and the LVGL worker has to stay running for touch to be as responsive
  asleep as awake — which is what rules out the adapter's own
  `AUTO_SLEEP_MODE_PAUSE`.
- **The radio follows the session, and sleeps deeper with the panel; the
  microphone does neither.** No modem sleep in a session, because it costs tens
  of ms of jitter to a live stream; minimum modem sleep with no session, maximum
  while the panel sleeps too. The microphone is absent from this entirely —
  `capture_task` parks the ES7210 on its own as soon as nothing downstream wants
  samples, 30 s before the panel sleeps. The CPU, the speaker amplifier and the
  sleeping panel's brightness have their own rules; see [power.md](power.md).
- **Once the panel is off, the LVGL task stops.** Deep idle pauses the adapter
  so the chip can light-sleep, which means the frame timer -- where every sleep
  request is applied -- no longer runs. So `ui_set_sleep(false)` also pokes the
  `deep_idle_waker` task, which resumes LVGL first, and a touch reaches the same
  task through the touch ISR. See [power.md](power.md).

## Protocol

The Agent endpoint takes no query parameters. Everything is in a JSON `Settings`
message that must be first, and the server ignores audio until it has
acknowledged it — which is why `dg_agent` exposes READY as distinct from
CONNECTED.

```mermaid
sequenceDiagram
    participant D as Device
    participant A as Agent API

    D->>A: WSS upgrade (Authorization: Token …)
    A-->>D: Welcome {request_id}
    D->>A: Settings {audio, listen, think+functions, speak, greeting, history}
    A-->>D: SettingsApplied
    Note over D: state = READY, capture ungated

    A-->>D: ConversationText {role: assistant}  (greeting)
    A-->>D: binary PCM
    A-->>D: AgentAudioDone

    loop conversation
        D->>A: binary mic PCM (64 ms chunks)
        D->>A: KeepAlive (during silence)
        A-->>D: UserStartedSpeaking
        A-->>D: ConversationText {role: user}
        A-->>D: FunctionCallRequest
        D->>A: FunctionCallResponse
        A-->>D: ConversationText {role: assistant}
        A-->>D: binary PCM
        A-->>D: AgentAudioDone
    end
```

Client-side functions are signalled by the *absence* of an `endpoint` — with
one, Deepgram would call a web service instead of asking the device:

| Function | Effect | Gated on |
| --- | --- | --- |
| `adjust_volume` | One ES8311 register write, effective on the next sample | always |
| `set_volume` | Same write, absolute rather than relative; both go through `audio_io_set_volume()` | always |
| `set_mic_gain` | `audio_io_set_mic_gain()` saves it; the capture task applies it with the reference lane and the gate rescaled. Experimental | `CONFIG_MIC_GAIN_TOOL` |
| `get_battery` | Reads only. Copies `battery.c`'s last sample and describes it | `CONFIG_BATTERY` |
| `set_face` | `ui_set_face()` — the frame timer picks it up | always |
| `set_color` | `ui_set_orb_color()` — same handoff; orb only | always |
| `start_display_test` | Deferred to `AgentAudioDone`, then stops the session and hands the screen to `ui_start_display_test()` | always |
| `set_name` | Saves to NVS; the model is told, and `{{name}}` carries it from the next `Settings` | always |
| `reset_name` | Back to `CONFIG_AGENT_NAME`, same handoff | always |
| `set_voice` | Saves to NVS, then `UpdateSpeak` (+ `UpdateListen` on a language change) + `UpdatePrompt`; reopens instead if refused | always |
| `list_voices` | Reads only. Every voice in one language, in the function response | always |
| `reset_voice` | Back to `CONFIG_DEEPGRAM_FLUX_VOICE`, same route as `set_voice` | always |
| `new_conversation` | Forgets everything, in RAM and on flash, then reopens. The only destructive one, so the confirmation is enforced in code rather than asked for in the description: the first call only arms | always |

## The system prompt

The persona is **text files, not a Kconfig string**. `main/prompt/` holds one
`.md` per named block; `EMBED_TXTFILES` in `main/CMakeLists.txt` puts them in
flash rodata, so they cost no RAM until a session starts and editing one
triggers a rebuild.

`agent_prompt_build()` joins them in PSRAM and hands `send_settings()` a string
it copies and frees. Three properties are worth keeping:

- **The order is the table in `agent_prompt.c`, not the filenames.** CMake
  mangles a name starting with a digit into an extra leading underscore, so
  `10-formatting.md` would be a trap; the C table is the single place the shape
  of the prompt is stated.
- **One block is build-gated, and the rule is why.** A prompt describing a build
  you did not make is worse than a shorter one, because the model asserts it
  confidently. The build is Flux-only, so `substance-flux.md` is unconditional.
  The duplex block is not: `half-duplex.md` tells the model it cannot be talked
  over but can be tapped, `full-duplex.md` tells it to stop the moment someone
  speaks and never to offer the tap as the way in, and `agent_prompt.c` selects
  between them on `CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS` — the same symbol that
  decides the gate in `audio_io.c`, so the two cannot drift apart. The gate was
  briefly opened without this, and the device told a user with an open
  microphone to "tap the middle of the screen to stop me".
- **The frame does not grow with the prompt.** `agent_prompt_build()` measures
  80 bytes of stack against an 11 kB result, which matters because
  `send_settings()` already sits at 2,944 B of the WebSocket task's 6,144 — see
  `.claude/skills/esp-stack-budget/`.

`{{placeholders}}` are expanded as blocks are copied: `{{name}}`, `{{voice}}`,
`{{language}}` (empty for English), `{{listen_model}}`, `{{speak_model}}`, and
the three catalogs. `{{name}}` is why
renaming the agent needs no session reload — see voice-commands.md. An unknown
one is
copied through verbatim and logged, so a typo shows up rather than vanishing.

A reopened session — a voice change that fell back to a reload is one — appends a note saying the
replayed history is the same conversation, which is what stops the model
starting over.

## Boot and provisioning

Credentials live in NVS and **NVS wins**: `CONFIG_WIFI_SSID` and
`CONFIG_DEEPGRAM_API_KEY` are first-boot seeds only. The portal always ends in a
reboot, which is what keeps the AP-to-STA transition from having to be unpicked
on a live device — and, for the key, is also how it gets applied, since
`dg_agent_init()` reads it once when the client is built.

The two sit in **separate NVS namespaces** (`wifi` and `deepgram`) so forgetting
a network does not cost the user their key. The AP is WPA2 rather than open
specifically because the key crosses it; `wifi_prov.h` carries that argument,
including the one it replaced.

A rejected key is the one failure the client must not retry, so `dg_agent.c`
reads the upgrade status out of the error event and reports `DG_AGENT_BAD_KEY` on
a 401. The **stop happens on another task** — `main.c`'s telemetry loop — because
`on_state()` runs on the WebSocket task and `dg_agent_stop()` waits for that task
to halt.

```mermaid
flowchart TB
    subgraph portal["Captive portal — credentials are NOT erased here"]
        ap["WPA2 SoftAP dg-agent-XXXX"] --> qr["QR on screen:<br/>WIFI:T:WPA;S:…;P:…;;"]
        qr --> srv["httpd: GET / · GET /scan · POST /save<br/>+ DNS responder, 404 → redirect"]
        srv --> save["wifi_creds_save + api_key_save → esp_restart"]
    end

    boot0([app_main]) --> nvs["nvs_flash_init<br/><i>erase and retry if stale</i>"]
    nvs --> btn["boot_button_start<br/><i>first: the escape hatch must work<br/>on a device failing to boot</i>"]
    btn --> vi[voices_init] --> ai["audio_io_init<br/><i>greeting needs somewhere to go</i>"]
    ai --> wsi[wifi_stack_init] --> load{"wifi_creds_load"}

    load -->|"found"| assoc["wifi_sta_start<br/><i>non-blocking</i>"]
    load -->|"nothing"| uistart2["ui_start"]
    assoc --> uistart["ui_start<br/><i>~1.2 s CO5300 reset,<br/>overlapped with association</i>"]

    uistart2 --> ap
    uistart --> capstart["capture task started, gated"] --> wait{"wifi_sta_wait_connected<br/>30 s"}
    wait -->|"ok"| ctl["session_ctl_start<br/><i>after the link: it reads the API key,<br/>and a flash read stalls the cache</i>"]
    ctl --> run["session_ctl_request_start<br/>→ telemetry loop, 1 line/s"]
    wait -->|"unreachable"| ap

    save -.->|"reboot"| boot0
```

The page `GET /` serves is `main/portal.src.html`, embedded through
`EMBED_TXTFILES` exactly as the prompt blocks are, so it is editable as HTML and
openable in a browser rather than being a C string literal in `wifi_prov.c`. It
carries its own CSS and script inline and may not reference an external asset: a
second request is a second chance for a captive-portal webview to wander off to
its connectivity check. `host/portal.sh` previews it.

What actually gets embedded is the minified page `main/minify_html.py` writes
into the build directory, which is why the source can stay commented and
indented. The minifier is deliberately timid: it collapses CSS, but only strips
comments and indentation from the script, and copies `<svg>` subtrees byte for
byte. Joining JS lines means reasoning about semicolon insertion, and the
wordmark is one long `<path d>` that a careless whitespace collapse would bend
into a slightly wrong glyph -- both are bugs you would find by flashing and
squinting, on the one page a bricked device needs you to reach.

Holding BOOT for 3 seconds erases the saved network and reboots straight into
the portal. `GPIO 0` is polled after startup rather than sampled at reset — held
low *through* a reset it puts the ROM into USB download mode, so "hold BOOT while
pressing RESET" is emphatically not a Wi-Fi reset.

### From link-up to the first word

The chart above ends at `got ip`. What follows is five tasks coming up in an
order that matters, and the diagram below is the local half — the wire half is
the Agent API sequence earlier in this document.

```mermaid
sequenceDiagram
    participant M as main task
    participant S as session_ctl
    participant G as dg_agent
    participant W as ws client task
    participant U as dg_uplink
    participant C as audio_cap

    Note over M: got ip

    M->>S: session_ctl_start
    S->>G: dg_agent_init
    G->>G: api_key_load — NVS, else the Kconfig seed
    Note over G: the only read of the key, ever
    G->>G: header built in PSRAM, client strdups it, both freed
    G->>U: create dg_uplink + PSRAM ring buffer
    G->>G: create dg_keepalive

    M->>S: session_ctl_request_start
    S->>G: dg_agent_start
    G->>W: client_start → TLS, cert bundle
    Note over W: 401 here means BAD_KEY, not a bad network
    W-->>S: CONNECTED → Settings sent
    W-->>S: SettingsApplied → READY
    S->>C: capture ungated

    loop while ready
        C->>U: enqueue 64 ms frame, never blocks
        U->>W: send_bin, holds the client lock
        W-->>C: agent PCM → playback, mic stays open (cancelled)
    end

    Note over M: idle 15 s, or a tap
    M->>S: session_ctl_request_stop
    S->>G: dg_agent_stop
    G->>G: s_ready = false, wait for the in-flight send
    G->>G: drain the queue, no CLOSE frame
    G->>W: client_stop
    W-->>S: stopped
```

Four properties of this are load bearing, and three of them were bought the
expensive way.

- **The key is read once.** `dg_agent_init()` is the only caller of
  `api_key_load()`, so a new key takes effect on the reboot the portal always
  performs. Nothing applies one to a live session.
- **`session_ctl_start()` happens after the link is up.** It reads NVS, and on
  this config a flash read briefly disables the cache on both cores — which is
  the one thing not to do while the station is still associating. Nothing needed
  it earlier: every `session_ctl_request_*()` is a no-op while the task does not
  exist, so a tap during "connecting" is ignored rather than starting a session
  with no network.
- **The audio send is not on the capture task.** `audio_cap` enqueues and returns;
  `dg_uplink` owns every `send_bin` and therefore the client lock. That is what
  makes "no send is in flight" something `dg_agent_stop()` can assert before it
  touches the client, and it is what keeps a congested uplink from stalling the
  task that owns the microphone. Overflow drops the newest frame — `updrop` in the
  telemetry line — because a frame of stale speech is worth less than latency.
- **No CLOSE frame is sent.** `esp_websocket_client_close()` takes a timeout and
  forwards `portMAX_DELAY` to the frame send, so on a socket that cannot accept a
  write it never returns — and it runs *before* the stop it precedes. That hung
  the control task with "stopping" on the panel until the board was reset. The
  session now finalises at Deepgram's idle timer instead, which costs a few
  seconds of billing. See `docs/notes/websocket-close-timeout.md`, and the long
  comment in `dg_agent_stop()` for the two workarounds that failed first.

A stop is ~150 ms on a healthy link and a second or two on a bad one. If one ever
fails to finish, main's loop reboots the device after 30 s rather than leaving it
unable to accept a gesture.

## Display

`ui.c` owns everything expensive that is the same whatever is on screen. A face
owns only the pixels inside the canvas.

```mermaid
flowchart TB
    subgraph audiotask["Audio tasks"]
        feed["ui_feed_mic / ui_feed_agent"]
    end

    subgraph lvgltask["LVGL task — prio 4, core 1"]
        timer["frame timer"] --> resolve["resolve behaviour<br/><i>audio path outranks<br/>what the session reported</i>"]
        resolve --> render["face->render(ctx)<br/><i>exactly once per frame</i>"]
        render --> canvas["RGB565 canvas in PSRAM"]
        canvas --> flush["LVGL render buffer<br/><i>internal RAM, 16 rows</i>"]
        flush --> panel(["466×466 AMOLED, QSPI"])
        touch(["touch panel"]) --> gest["tap / hold<br/><i>inner circle only</i>"]
    end

    feed -->|"level, VAD, 3-band split"| shared["shared state<br/><i>volatile, no lv_* calls</i>"]
    feed -->|"raw PCM, if the face wants it"| facepcm["face->feed_pcm"]
    shared --> resolve
    facepcm -.-> render

    render --> orb["orb: shell / rubik / braid / web<br/>chosen by behaviour, ≤840 dots<br/>geometry → raster, 280 ms blends"]
    render --> spec["spectrum: 1024-pt FFT<br/>48 bands → 96 bars"]
```

The frame timer runs at `FRAME_MS` (33 ms) awake and `SLEEP_FRAME_MS` (200 ms)
asleep, at 100% brightness either way except in the battery-critical sleep,
which dims to 15% — see "Sleep" above.

Setters (`ui_set_status`, `ui_set_face`, `ui_set_orb_color`,
`ui_start_display_test`, `ui_set_behaviour`, `ui_show_qr`, `ui_set_stopped`,
`ui_set_failed`, `ui_note_user_speech`, `ui_set_sleep`) are
safe from any task because they only store a value; the frame timer applies it.
The gesture handler runs *on* the LVGL task with the lock held, so it may only
signal.

Two measured constraints shape this. Drawing once per frame into a canvas is
what took the panel from 3.7 fps to a usable rate — a custom `DRAW_MAIN` handler
is re-invoked per render chunk and re-rasterises everything each time. And the
render buffer must be in internal RAM: a PSRAM-sourced SPI transfer needs an
internal bounce buffer of the same size, and a full frame would ask for 434 kB.

**Sixteen rows deep, halved from 32.** At 32 it is 29,824 B of internal RAM and
the same again in SPI DMA transfer buffer, and that is the scarcest resource on
the board -- specifically DMA-capable internal memory, which is a strict subset
of internal and diverges from it badly under load. Measured: the DMA largest
free block fell to 832 B while plain internal still read 7,680, and the 1,600 B
request esp-aes makes twice per TLS record then failed and dropped the Deepgram
session. Halving this took the DMA largest block from 14,848 to 31,744. The cost
is twice as many flush transactions per frame; see the note on `DRAW_ROWS` in
`ui.c` and the measurement in [persistence.md](persistence.md).

## Tasks and cores

| Task | Prio | Core | Owns |
| --- | --- | --- | --- |
| `audio_cap` | 7 | 1 | ES7210 reads, mono downmix, gate, sink + tap |
| `audio_play` | 6 | 1 | ring drain, stereo doubling, blocking I2S write |
| LVGL adapter | 4 | 1 | frame timer, faces, panel flush, touch |
| WebSocket client | — | — | `dg_agent` callbacks; may not stop itself |
| `dg_uplink` | 5 | 0 | every `send_bin`, and therefore the client lock |
| `session_ctl` | 4 | 0 | start/stop/restart/reload, away from audio |
| `dg_keepalive` | 4 | — | `KeepAlive` during silence |
| `prov_dns` | 5 | — | captive-portal DNS, only while provisioning |
| `battery` | 1 | 0 | one AXP2101 read every 5 s, and nothing else |
| `main` | — | — | telemetry line, idle-timeout check |

LVGL sits *below* both audio tasks on the core they share, deliberately: a
starved LVGL task drops frames, a starved audio task drops audio. The adapter
defaults to 6, which would round-robin against playback.

Internal RAM is the scarce resource — 288 kB shared with Wi-Fi, lwIP and TLS —
and the failure mode is not boot but the first WebSocket reconnect, when a
handshake wants a burst of it with the display already up. The telemetry line
carries `intmax` for exactly that reason; if it sags toward 40 kB, shrink
`DRAW_ROWS` before tuning anything else. Everything large lives in PSRAM: the
canvas, the 384 kB playback ring, and the orb's 10.9 kB frame.

## Verification off-device

`orb_geometry.c` is deliberately free of LVGL and ESP-IDF, so the same source
compiles on the host. `host/run.sh` diffs it against the upstream TypeScript it
was transcribed from — fourteen frames, dot by dot across all six output fields,
0.02 px tolerance — which catches a transcription error there instead of by
squinting at a 466 px panel.

`host/portal.sh` opens the captive-portal page in a browser. It is a plain file,
so the only thing the script adds is a `fetch()` shim faking `/scan` — without
one the page shows its scan-failed fallback, which is a real state but not the
one you are usually looking at.

`host/prompt.sh` does the same trick for the persona: it compiles the real
`main/agent_prompt.c` against stub ESP-IDF headers and prints the assembled
prompt, so reviewing a wording change costs a second instead of a flash.
`--resumed` dumps the variant a reopened session sends, and `--spanish` the
`{{language}}` line a non-English voice adds.

`host/store.sh` is the same idea applied to a claim that hardware cannot check.
`main/history_store.c` says a record is either complete or invisible -- the
header goes down last, so a save interrupted by a brownout costs the new record
and never the old one. Demonstrating that on the device would mean cutting power
inside a specific few microseconds, repeatedly. So the real module is compiled
against a fake NOR flash that clears bits rather than copying them and can cut a
write short at any byte. Both power-loss windows are covered, plus the ring wrap
and a blind save across a restart.

```mermaid
flowchart LR
    src["main/orb_geometry.c"] --> hostbin["host/orb_dump<br/><i>native build</i>"]
    ts["host/ref/*.ts<br/><i>expo-thinking-orbs transcription</i>"] --> node["host/orb_ref.mjs"]
    hostbin --> tsv1["port.tsv"]
    node --> tsv2["ref.tsv"]
    tsv1 & tsv2 --> cmp["host/compare.py<br/><i>±0.02 px</i>"]
    src --> dev["device build → orb_raster.c → panel"]
```
