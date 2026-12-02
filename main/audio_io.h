/*
 * Full-duplex audio for the agent session: ES7210 capture in, ES8311 playback
 * out, both over the one shared I2S peripheral.
 *
 * WHY ONE MODULE OWNS BOTH
 *
 * bsp_audio_init() configures a single duplex I2S channel pair, and
 * esp_codec_dev_open() drives that shared clock. So the mic and speaker cannot
 * run at different sample rates or channel counts -- opening one reconfigures
 * the other. spec_analyzer_radial's bsp_extra makes the same call: its
 * bsp_extra_codec_set_fs() closes and reopens *both* codecs together with one
 * sample_info. Splitting this across two modules would mean whichever opened
 * last silently redefined the other.
 *
 * CONSEQUENCE FOR THE AGENT SETTINGS
 *
 * The Agent API is happy to send 24 kHz out while taking 16 kHz in, but this
 * hardware cannot do both at once, so both directions run at
 * DG_AUDIO_SAMPLE_RATE. 16 kHz is the rate spec_analyzer_radial proved on this
 * board.
 *
 * CHANNEL LAYOUT
 *
 * The codecs are opened with 2 channels, matching the proven configuration.
 * Deepgram is mono in both directions, so this module converts at the edges:
 * playback duplicates each mono sample into L+R, and capture averages L+R back
 * down to one channel.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

/* Receives captured mono 16-bit PCM at DG_AUDIO_SAMPLE_RATE. Runs on the
 * capture task, so it must not block for long. */
typedef void (*audio_io_capture_sink_t)(const uint8_t *pcm, size_t len);

/*
 * Observer for mono 16-bit PCM at the moment it is handed to the hardware.
 *
 * The point of tapping here rather than at audio_io_play() is pacing: Deepgram
 * delivers a whole turn faster than it plays -- that is what the ring buffer
 * below absorbs -- so a visualizer fed from the network callback would race
 * ahead and finish while the speaker is still talking. The playback tap fires
 * from the drain loop, which is paced by the blocking codec write.
 *
 * Runs on the audio tasks: must not block, and must copy anything it keeps.
 */
typedef void (*audio_io_tap_t)(const int16_t *mono, size_t samples);

/*
 * One capture chunk, in mono frames and in bytes.
 *
 * Published because dg_agent.c has to size its uplink queue in whole chunks, and
 * it was carrying its own literal 2560 with a comment pointing back here -- two
 * numbers that had to agree with nothing to make them. 1280 frames at 16 kHz is
 * 80 ms, the chunk size Flux recommends.
 *
 * NOT A CONSTANT any more -- see below.
 */
/*
 * 1024 with the canceller, 1280 without.
 *
 * aec_get_chunksize() returns 512 for every mode on this chip -- measured, and
 * matching handle.frame_size -- so 1024 is exactly two AEC frames with no
 * remainder. 1280 would leave an alternating 256/0 residue, and a partial frame
 * fed to aec_process() is a frame of silence to the adaptive filter.
 *
 * The non-AEC path keeps 1280 so enabling the canceller is the only thing that
 * changes the send cadence to Deepgram. audio_io_init() re-checks the divisor at
 * runtime against the chunk size the library actually reports.
 */
#if CONFIG_AEC_ENABLE
#define AUDIO_IO_CAPTURE_FRAMES 1024
#else
#define AUDIO_IO_CAPTURE_FRAMES 1280
#endif
#define AUDIO_IO_CAPTURE_BYTES  (AUDIO_IO_CAPTURE_FRAMES * (int)sizeof(int16_t))

/*
 * MICROPHONE NOISE SUPPRESSION, at runtime.
 *
 * Present only when CONFIG_MIC_NS_ENABLE is set; the whole group compiles away
 * otherwise, and so does the BOOT-button gesture that drives it, so a build
 * without the denoiser pays nothing -- not even the double-click window that
 * would otherwise slow the single-click session toggle.
 *
 * The engine's memory is allocated at init and held whether or not it is
 * running. What the toggle buys back is CPU (~5 fps), not RAM. See the NS block
 * in audio_io.c for why deferring the allocation would be worse.
 *
 * audio_io_ns_available() says the engine exists and is usable -- it is false
 * if ns_pro_create() or its staging buffers failed, in which case set() still
 * records the preference but nothing will process.
 *
 * Safe from any task.
 */
#if CONFIG_MIC_NS_ENABLE
/*
 * set() takes effect on the next capture block and does NOT touch flash;
 * persist() is the flash erase and BLOCKS, so it belongs on a task that can
 * afford tens of milliseconds with the cache off -- session_ctl's worker, via
 * session_ctl_request_ns_save(). Splitting them is what keeps a button callback
 * from stalling the audio path.
 */
void audio_io_ns_set(bool enabled);
void audio_io_ns_persist(void);
bool audio_io_ns_enabled(void);
bool audio_io_ns_available(void);
#endif

/* Opens both codecs at the shared rate and starts the playback task. */
esp_err_t audio_io_init(int sample_rate);

/* Starts the capture task feeding `sink`. Call after audio_io_init(). */
esp_err_t audio_io_capture_start(audio_io_capture_sink_t sink);

/* Queue mono PCM from the agent for playback. Non-blocking; returns
 * ESP_ERR_NO_MEM when the buffer was full and audio was dropped. */
esp_err_t audio_io_play(const uint8_t *pcm, size_t len);

/* Observe agent audio as it reaches the speaker. Pass NULL to detach. */
void audio_io_set_playback_tap(audio_io_tap_t tap);

/* Observe mic audio as it goes to the sink -- so the tap sees exactly what is
 * sent upstream, including nothing at all while capture is gated. */
void audio_io_set_capture_tap(audio_io_tap_t tap);

/* Drop everything queued -- used for barge-in. */
void audio_io_flush(void);

/*
 * The alarm chime. Safe from any task; each is a single store.
 *
 * The tone is generated by the playback task itself whenever the ring is empty,
 * never queued through audio_io_play() -- see s_chime_on in the .c for why a
 * second writer would corrupt the stream. Agent audio always takes precedence,
 * and while the chime sounds audio_io_playback_active() is true, exactly as it
 * is for speech.
 *
 * Stop it, and let the tail drain, BEFORE a session opens the microphone: a tone
 * is the worst possible thing for the echo canceller to warm up on, and its
 * residue can clear the uplink VAD and read as the user barging in.
 */
void audio_io_chime_start(void);
void audio_io_chime_stop(void);

/*
 * One tone, `hz` for `ms` (each at most 4095), cutting short any tone still
 * sounding -- Echo's quarters. Made by the playback task exactly as the chime
 * is, and outranked by it and by agent audio, which cuts a tone off.
 *
 * NOT counted by audio_io_playback_active(), which goes on meaning "the agent
 * is speaking": Echo waits on that between levels, and its own tones must not
 * read as the callout. One caller at a time; the LVGL task.
 */
void audio_io_tone(unsigned hz, unsigned ms);

/* Who is holding the uplink: each holds and lets go independently, and the
 * uplink stays withheld while any one does. */
typedef enum {
    AUDIO_HOLD_ALARM = 1 << 0,   /* chiming into a live session */
    AUDIO_HOLD_ECHO = 1 << 1,   /* the game is up: the agent only calls levels */
} audio_io_hold_t;

/* Withhold the microphone uplink while `hold` -- an alarm chiming into a live
 * session, so the tone cannot reach the agent as speech, or Echo. The capture
 * path, the echo canceller and the display tap carry on. Safe from any task. */
void audio_io_uplink_hold(audio_io_hold_t who, bool hold);

/*
 * Deep idle (ui.c): `on` closes the speaker codec once nothing plays and the
 * microphone is parked, which stops the I2S link and releases its
 * power-management locks so the chip can light-sleep; `off` reopens it. Any
 * sound -- a chime, agent audio -- reopens it first regardless. Safe from any
 * task; the playback task does the work.
 */
void audio_io_deep_idle(bool on);

/* External power (USB) or battery, from main.c. The speaker amplifier's idle
 * switch-off (CONFIG_AUDIO_PA_IDLE_OFF_MS) runs on battery only. */
void audio_io_set_external_power(bool external);

/* BENCH AID (CONFIG_POWER_STATE_WALK): the speaker codec and its amplifier off
 * and back on, for the power walk. Only with nothing playing. */
void audio_io_bench_speaker(bool on);

/*
 * Tell the playback path that the incoming byte stream has broken.
 *
 * Not a flush -- whatever is already queued still plays. This only says that the
 * NEXT bytes to arrive are discontinuous with the last, so the half-sample
 * audio_io_play() may be holding must be dropped rather than stitched onto them.
 *
 * Call it whenever the socket goes away underneath a turn. A websocket
 * auto-reconnect does not pass through session_ctl, so nothing else clears that
 * carry, and one orphaned byte offsets every sample after it for the rest of the
 * session -- audible as white noise, not as a join.
 */
void audio_io_note_stream_gap(void);

/*
 * Discard incoming agent audio until told otherwise.
 *
 * The other half of an interruption. audio_io_flush() silences what has already
 * arrived; this stops what is still coming, because Deepgram has no interrupt
 * message and keeps sending the rest of a reply regardless -- so a flush on its
 * own just makes the agent pause and then resume mid-word.
 *
 * The microphone is NOT gated by this -- see the gate in capture_task(). main.c
 * releases the mute when the user speaks again, so a device that could not hear
 * would never hear its own release.
 *
 * MUST BE SCOPED BY THE CALLER. Left set, the agent stops being audible.
 */
void audio_io_mute_playback(bool muted);

/*
 * Stop or resume streaming captured audio.
 *
 * The capture task keeps reading the codec either way -- the ES7210 is clocked
 * by the shared duplex I2S regardless, so stopping the read would only overflow
 * the RX descriptor ring and produce a stale burst on resume. What this gates is
 * everything downstream: the sink and the tap both stop, so the device goes
 * quiet on the network and the visualizer stops reacting to the room.
 */
void audio_io_capture_set_enabled(bool enabled);

/*
 * Feed the display tap while keeping the network sink shut.
 *
 * A deliberate, temporary exception to the gate above, for the display test:
 * the orb needs real microphone levels to demonstrate its states -- amplitude
 * scales how deep each gesture goes, so at zero half of them look identical --
 * but there is no session to stream to, and writing to a socket that is not
 * there is how the transport errors in the logs happen.
 *
 * Only consulted while capture is DISABLED, so it cannot loosen the gate on a
 * live session. It is the ordering that matters: session_ctl's stop path calls
 * audio_io_capture_set_enabled(false), so set the session down first and this
 * afterwards, or the stop will clear what you just asked for.
 */
void audio_io_capture_set_monitor(bool monitor);

/*
 * Clear producer-side state between sessions.
 *
 * audio_io_flush() only empties the ring; it cannot touch the odd-byte carry,
 * which lives on the WebSocket task. Left set, that byte is stitched onto the
 * first byte of the *next* session and shifts every sample after it by 8 bits --
 * the permanent full-scale noise described at the top of audio_io.c, not a
 * click. Call this once the WebSocket task is known to be idle.
 */
void audio_io_reset(void);

/*
 * Speaker level, 0-100, clamped to AUDIO_VOLUME_MIN..MAX.
 *
 * Unlike the voice, this never involves Deepgram -- it is one ES8311 register
 * write, so it takes effect on the very next sample. Safe to call from any task
 * including while playback is in flight: the write goes over I2C while audio
 * goes over I2S, and this codec supplies a hardware volume so esp_codec_dev
 * never touches the PCM buffer on this path.
 *
 * Both setters are single calls rather than get-then-set so the clamp and the
 * write stay together -- adjust is a thin caller of set, so there is exactly one
 * apply, and that is where a lock would go if a second caller ever appears.
 *
 * set() also saves the level to flash, which stalls tasks running from flash
 * while the cache is off. A touch control, on the LVGL task, calls
 * set_volume_live() instead -- the register write alone -- and has the level
 * saved later by audio_io_settings_persist() on a task that can afford it.
 */
#define AUDIO_VOLUME_MIN 20
#define AUDIO_VOLUME_MAX 100
int audio_io_get_volume(void);
int audio_io_set_volume(int level);      /* absolute; returns the resulting level */
int audio_io_set_volume_live(int level); /* same, without the flash write */
int audio_io_adjust_volume(int delta);   /* relative; returns the resulting level */

/*
 * Save whatever a _live() setter changed -- volume, mic gain -- and nothing
 * else. Blocking: this is the flash write, so only from session_ctl's worker
 * (session_ctl_request_settings_save()).
 */
void audio_io_settings_persist(void);

/* True while agent audio is playing or has only just stopped. */
bool audio_io_playback_active(void);

/*
 * DUPLEX, DECIDED AT RUNTIME -- the shape xiaozhi-esp32 uses: its realtime
 * listening mode applies only while its canceller runs.
 *
 * canceller_running() is true once the echo canceller exists: CONFIG_AEC_ENABLE,
 * and aec_create_from_config() succeeded in audio_io_init(). It never changes
 * after init.
 *
 * full_duplex() is whether the microphone stays open while the agent speaks: a
 * full-duplex build, the canceller running, and the speaker at or under
 * CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME. capture_task gates on exactly this, and
 * dg_agent picks the duplex block of the prompt from it at every session start,
 * so the microphone and the prompt cannot disagree. Safe from any task.
 *
 * The callback runs when a volume change flips full_duplex(), on whichever task
 * changed the volume, so it must not block. One callback; NULL clears it.
 */
bool audio_io_canceller_running(void);
bool audio_io_full_duplex(void);
typedef void (*audio_io_duplex_cb_t)(bool full_duplex);
void audio_io_set_duplex_callback(audio_io_duplex_cb_t cb);

/*
 * Microphone gain at runtime (CONFIG_MIC_GAIN_TOOL). set() rounds to the
 * ES7210's 3 dB steps within 6..30, saves it, and returns what will apply; the
 * capture task applies it on its next block, with the echo-reference lane put
 * back and the uplink gate rescaled to match. get_vad_peak() is the gate in
 * force, which is CONFIG_AEC_UPLINK_VAD_PEAK only at CONFIG_MIC_IN_GAIN.
 *
 * set_mic_gain_live() is set() without the flash write, for the same reason
 * set_volume_live() exists. get() is the gain asked for, which the codec
 * reaches within one capture block.
 */
#define AUDIO_MIC_GAIN_MIN_DB 6
#define AUDIO_MIC_GAIN_MAX_DB 30
#define AUDIO_MIC_GAIN_STEP_DB 3
int audio_io_set_mic_gain(int requested_db);
int audio_io_set_mic_gain_live(int requested_db);
int audio_io_get_mic_gain(void);
int audio_io_get_vad_peak(void);

void audio_io_stats(uint32_t *played, uint32_t *dropped, uint32_t *captured);

/*
 * Capture blocks withheld from the uplink by the post-AEC VAD while the agent
 * was speaking. Zero unless CONFIG_AEC_UPLINK_VAD is on.
 *
 * Worth reporting because it is the only way to tell the gate working from the
 * gate never firing: if this stays at zero through a reply, the uplink was
 * continuous and the bandwidth wall is still there.
 */
uint32_t audio_io_uplink_suppressed(void);
