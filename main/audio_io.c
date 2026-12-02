#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"

#include "audio_codecs.h"
#include "audio_io.h"
#include "audio_rec.h"

#if CONFIG_AEC_ENABLE
#include "esp_aec.h"
#endif

#if CONFIG_MIC_NS_ENABLE
#include "esp_ns.h"
#endif

static const char *TAG = "audio_io";

/* The codecs are opened with this many channels; see the header. */
#define CODEC_CHANNELS 2

#if CONFIG_AEC_ENABLE
/*
 * 32, and it is not about audio quality.
 *
 * The ES7210 emits a 4x16-bit TDM frame -- 64 bits -- and RX and TX share
 * BCLK/WS in full duplex, so playback's frame must be 64 bits too. Reading the
 * same 64 bits as 2 channels x 32 bits gets the whole frame through standard
 * I2S, one 32-bit word carrying two 16-bit lanes, with playback in matching
 * 32-bit slots. It is the width that must match, not the mode: see the note in
 * audio_codecs.c.
 *
 * es7210_set_fs() is written for exactly this: in TDM mode with channel <= 2 and
 * channel_mask == 0 it halves the requested width, so asking for 32 programs
 * 16-bit slots. Do NOT ask for 16 expecting 8-bit slots -- `bits >>= 1` gives 8,
 * es7210_set_bits() has no case 8 and writes 16-bit anyway, so the ADC would
 * clock out 64 bits against 32 from the S3 and the reference would never be
 * shifted out at all.
 *
 * The playback side pays for this too: the ES8311 is opened at the same width,
 * so the drain task left-justifies each mono sample into a 32-bit slot.
 */
#define CODEC_BITS     32
typedef int32_t codec_sample_t;
#else
#define CODEC_BITS     16
typedef int16_t codec_sample_t;
#endif

/*
 * Mono frames per capture read. 1280 at 16 kHz is 80 ms, the chunk size Flux
 * recommends for best model performance and latency.
 *
 * It also cuts the send rate from ~31/s to ~12.5/s. That matters more than it
 * looks: a WebSocket write that cannot complete inside its timeout returns 0,
 * which the client treats as a dead connection and reconnects -- so fewer,
 * larger writes directly reduce the pressure behind that failure. See the
 * "short send timeout" section of the README.
 */
#define CAPTURE_FRAMES AUDIO_IO_CAPTURE_FRAMES

/*
 * Playback ring holds MONO bytes -- the stereo doubling happens in the drain
 * task, so the buffer covers twice the wall-clock it otherwise would. 192 kB of
 * mono at 16 kHz is ~6 s, which comfortably holds one agent turn. Deepgram
 * delivers a turn faster than it plays, so this buffer is what absorbs the
 * difference; too shallow and long replies drop mid-sentence.
 */
#define RING_BYTES  (384 * 1024)
#define CHUNK_MONO  1024

/* How often a parked capture task looks to see whether it is wanted again. The
 * whole of this is hidden behind the WebSocket handshake on the way back up. */
#define CAPTURE_PARK_POLL_MS 100

/* The drain task waits in bounded slices rather than forever so it can notice a
 * flush request itself. A stream buffer cannot be reset while a reader is
 * blocked on it, so the reader has to be the one to do the draining. */
#define DRAIN_WAIT_MS 50

/* How long after the last playback write we still consider the agent to be
 * speaking, covering audio already handed to the I2S DMA. */
#define PLAYBACK_TAIL_MS 300

static esp_codec_dev_handle_t s_spk;
static esp_codec_dev_handle_t s_mic;
static StreamBufferHandle_t s_ring;
static audio_io_capture_sink_t s_sink;
static audio_io_tap_t s_play_tap;
static audio_io_tap_t s_cap_tap;

static volatile uint32_t s_played;
static volatile uint32_t s_dropped;
static volatile uint32_t s_captured;
/*
 * Playback recency, SPLIT BY OWNER. Two tasks stamp this -- the drain task after
 * a codec write, and the WebSocket task as it queues -- and a 32-bit CPU stores a
 * 64-bit value in two halves, so a reader could land mid-write and see a time
 * that never existed. Exactly the fault 25e48d4 fixed for s_speech_us, and the
 * same remedy: one writer each, narrowed to 32-bit ms where a store is
 * indivisible. The reader takes the smaller elapsed, which is correct across the
 * 49-day wrap in a way that comparing the stamps themselves is not.
 */
static volatile uint32_t s_play_write_ms;  /* drain task only */
static volatile uint32_t s_play_queue_ms;  /* WebSocket task only */
static volatile bool s_flush_pending;

/*
 * Set when a turn has been interrupted -- see audio_io_mute_playback(). The
 * producer drops everything until the turn ends, because flushing the ring alone
 * only silences what has already arrived: Deepgram keeps sending the rest of the
 * reply, the ring refills, and the agent resumes mid-word a moment later.
 */
static volatile bool s_play_muted;

/*
 * Set by anything that BREAKS THE BYTE STREAM -- a flush, an interrupt. Consumed
 * by audio_io_play(), which owns the carry and is the only task allowed to touch
 * it: clearing the carry from the interrupting task instead would race a stitch
 * already in progress, and dropping a byte misaligns the stream just as surely as
 * keeping a stale one.
 *
 * Without this, a half sample left over from a cut-off turn is stitched onto the
 * FIRST chunk of the next one, and every sample after it is offset by a byte for
 * the rest of the session. It is not a click; it is white noise that never
 * recovers.
 */
static volatile bool s_play_gap;

/*
 * The alarm chime, which the drain task SYNTHESISES rather than anyone queueing.
 *
 * audio_io_play() and the ring have exactly one writer, the WebSocket task, and
 * the carry and the queue stamp above are only correct because of it. A second
 * producer pushing tone into the ring would interleave with the greeting the
 * moment a session came up mid-ring -- the white-noise failure the carry exists
 * to prevent. So the chime never enters the ring: when this is set and the ring
 * is EMPTY, the drain task fills its own buffer with tone and writes that. Agent
 * audio always wins, the codec write paces the tone in real time, and stopping
 * is a store -- there is nothing queued to flush.
 */
static volatile bool s_chime_on;

/*
 * A single tone -- Echo's -- made the same way as the chime and for the same
 * reason: the drain task synthesises it when the ring is empty, and nobody
 * queues it. The request is ONE word, a sequence number over the pitch and the
 * length (see audio_io_tone()), so the drain task can never read a new pitch
 * with an old length: a 32-bit store is indivisible and three are not.
 */
#define TONE_SEQ_SHIFT  24
#define TONE_MS_SHIFT   12
#define TONE_FIELD      0xFFFu
static volatile uint32_t s_tone_req;
/*
 * When a tone last went to the codec. Its own stamp, NOT s_play_write_ms: that
 * one is what audio_io_playback_active() reads, and Echo waits on that to
 * know when the AGENT has finished speaking -- a stamp that the player's own
 * key press refreshed would read as the agent starting. Only the amplifier's
 * idle timer reads both. Drain task only.
 */
static uint32_t s_tone_write_ms;

/*
 * The uplink withheld outright, whatever the VAD says: while an alarm chimes
 * into a live session -- a pure tone is what the echo canceller handles worst,
 * and its residue can clear the uplink VAD and read to the agent as the user
 * barging in -- and while Echo is up. Withheld, not zeroed -- the VAD gate
 * above already withholds blocks, so a gap is something the stream is built
 * for. The canceller and the display tap still see everything.
 *
 * ONE BIT PER HOLDER (audio_io_hold_t), because the two overlap by design: an
 * alarm ringing is what closes Echo, and Echo letting go on its way out must
 * not let go of the alarm's hold too. Changed atomically; two tasks set bits.
 */
static volatile uint32_t s_uplink_hold;

#if CONFIG_AEC_ENABLE
/*
 * The canceller, and the two buffers it needs beside the ones already here.
 *
 * FD_LOW_COST by measurement, not by the published table: it achieved 17.3 dB of
 * ERLE on Espressif's own vectors against their 18.3 -- BOTH AT nlp_level = AGGR,
 * which is what the bench hardcodes and NOT what this build necessarily runs; see
 * CONFIG_AEC_NLP_LEVEL. The SR modes have no non-linear stage at all
 * (aec_nlp_process() returns 0) and scored NEGATIVE.
 *
 * ITS INTERNAL-RAM COST IS ~14.7 kB, AND THE OLD "16 BYTES" WAS WRONG.
 *
 * Measured 2026-08-29 on this board, steady state past 20 s uptime, live session,
 * gate still closed, AEC the only variable -- 39 samples against 33:
 *
 *                     AEC off      AEC on       delta
 *   int (free)        70,260 B     55,564 B     -14,696
 *   intmax (largest)  34,816 B     22,528 B     -12,288
 *   fps                 26.2         19.7          -6.5
 *
 * Both intmax figures were pinned, not noisy. That corroborates the 13,348 B a
 * later test app measured for this mode on esp-sr 2.5.1 and refutes the 16 B
 * this comment used to assert, which came from an archived bench and had been
 * carried forward unchecked ever since.
 *
 * 22.5 kB of largest free block is still 13x the 1,630 B INTERNAL|DMA allocation
 * whose failure killed the previous full-duplex attempt, and far from the 3,584 B
 * the AFE attempt died at -- so this is a real price, not obviously a fatal one.
 * Note the earlier measurement of the SAME class made three times in this
 * project: read intmax, never total free.
 *
 * Buffers come from heap_caps_aligned_alloc(16, ...) because esp_aec.h warns
 * about it twice; plain heap_caps_malloc is what the rest of this file uses and
 * is not good enough here.
 */

/*
 * CONVERGENCE GATE.
 *
 * An adaptive filter knows nothing at boot. The greeting is the first audio it
 * ever sees, and measured over three empty-room runs it leaked enough of that
 * first burst for Deepgram to transcribe the agent's own greeting back as the
 * user -- twice in three runs, never later in the session.
 *
 * So behave like the old half-duplex gate until the filter has actually seen
 * echo, then defer to CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS. Counted in blocks with
 * real reference energy rather than in wall-clock, because silence teaches an
 * adaptive filter nothing: 16 blocks at 64 ms is about a second of the agent
 * actually speaking.
 */
/* A Kconfig bool is UNDEFINED when off rather than 0, so it cannot be used in a
 * C expression -- only in #if, where undefined evaluates to 0. */
#if CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS
#define AEC_GATE_DESC "on (half duplex)"
#else
#define AEC_GATE_DESC "OFF (full duplex)"
#endif

#if CONFIG_AEC_UPLINK_VAD
/*
 * UPLINK VAD STATE.
 *
 * Hangover is counted in capture blocks rather than milliseconds so the
 * comparison is an integer decrement per block and nothing reads the clock in
 * the audio path. One block is CAPTURE_FRAMES at 16 kHz = 64 ms.
 */
#define VAD_BLOCK_MS (CAPTURE_FRAMES * 1000 / 16000)
#define VAD_HANGOVER_BLOCKS \
    ((CONFIG_AEC_UPLINK_VAD_HANGOVER_MS + VAD_BLOCK_MS - 1) / VAD_BLOCK_MS)
static uint32_t s_vad_hold;      /* blocks left before the uplink shuts */
static volatile uint32_t s_vad_suppressed; /* blocks dropped, for telemetry */
#endif

#define AEC_WARMUP_BLOCKS 16
#define AEC_WARMUP_REF_PEAK 500
static uint32_t s_aec_warm;

#if CONFIG_AEC_IDLE_PASSTHROUGH
/*
 * CONFIG_AEC_IDLE_PASSTHROUGH: how quiet the reference lane must be, and for how
 * long, before the raw microphone goes downstream. The lane idles at 2-3 counts
 * and reads hundreds to thousands under the agent's voice on both boards, so 50
 * sits well clear of each. Three blocks is 192 ms, on top of PLAYBACK_TAIL_MS.
 */
#define AEC_IDLE_REF_PEAK   50
#define AEC_IDLE_REF_BLOCKS 3
static uint32_t s_ref_quiet;   /* capture task only */
#endif

static aec_handle_t *s_aec;
static int16_t *s_aec_ref;   /* lane 0, the echo reference */
static int16_t *s_aec_out;   /* cancelled microphone */
static int s_aec_chunk;
#endif

#if CONFIG_MIC_NS_ENABLE
/*
 * NOISE SUPPRESSION.
 *
 * Sits AFTER the canceller and before the tap, the uplink VAD and the sink. The
 * ordering is the whole design:
 *
 *   - after the AEC, because a non-linear denoiser upstream of an adaptive
 *     filter wrecks its convergence -- the filter has to see the same raw
 *     microphone the reference lane is echoing into;
 *   - before the tap, so the orb draws the room the way Deepgram hears it
 *     rather than the way the microphone does;
 *   - BELOW the uplink VAD, so the denoiser cannot talk the VAD out of an
 *     interruption. This was the second attempt; see the VAD note below.
 *
 * MEASURED on this board, 150 s per arm from cold boot on a live session, then
 * an acoustic A/B with one speaker reading four fixed lines in one room:
 *
 *                      fps     int mean   intmax    transcription
 *   NS off           20.00      60,331    26,624    4/4 lines correct
 *   esp-sr           14.80      52,894    21,504    3/3 in window
 *
 * THE fps COLUMN WAS RE-MEASURED AND DID NOT AGREE. Nine arms over two days:
 * NS on reads 14.80 / 14.81 / 14.87 / 14.89 / 14.91 / 14.96 / 15.00, so the
 * 14.80 above is solid -- but NS off reads 17.24-17.74, never 20.00. So the
 * cost is about -14%, not the -26% this table implies, and the baseline is the
 * figure that has failed to reproduce.
 *
 * Three suspects tested, all exonerated: CONFIG_HEAP_PROBE (+0.9%),
 * CONFIG_AUDIO_CAPTURE_ALWAYS (0.02-0.13 fps), and the code itself -- the
 * September tree was checked out into a worktree, built NS-off and flashed, and
 * read 17.22 against today's 17.37 at matched ambient. The 20.00 cannot be
 * reproduced from the source that recorded it, so it is that READING which is
 * unreliable, not any change since. docs/audio-path.md has the whole chain.
 *   SpeexDSP          8.63      60,903    29,696    dropped word onsets
 *
 * SPEEXDSP WAS EVALUATED AND REMOVED. It cost 57% of the frame rate -- the
 * denoiser ran from PSRAM, where its FFT missed cache on every pass -- and it
 * chewed quiet word onsets, turning "The quick brown fox" into "A quick brown
 * fox" and losing an utterance outright. Moving its state to internal RAM to
 * buy the speed back was tried and is a hard fail: intmax fell to 10,240 and
 * the device could not open a session at all, TLS write failing on every retry.
 * It is gone from the tree; this note is here so it is not re-proposed.
 *
 * NEITHER ENGINE IMPROVED TRANSCRIPTION AT THIS ROOM'S NOISE LEVEL. Deepgram
 * already handled the audio unaided, so in that room the denoiser paid frame
 * rate for nothing. The feature ships anyway, for louder rooms than that one --
 * and the 4/4 above is the number to beat before anyone calls it a win.
 *
 * A LOUD ROOM HAS SINCE BEEN TRIED BY HAND AND THE DENOISER HELPED (2026-09-19,
 * both arms, one sitting). That is the first result in its favour -- but it was
 * uninstrumented: no log, so no per-arm transcripts and no confirmation the two
 * arms met the same ambient. Reported, not measured. docs/audio-path.md carries
 * the field report and keeps the instrumented run as an open item.
 *
 * AND THAT IS WHY IT SHIPS ON ANYWAY. Almost nobody changes a default, so the
 * default decides what nearly every device does, and the two ways of being
 * wrong are not equally bad: wrong in a quiet room costs ~14% of the frame rate
 * with transcription unaffected, wrong in a loud room costs the transcript. The
 * default belongs where the expensive mistake is the one it prevents. A product
 * judgement, not a measurement -- the numbers above are the honest price of it.
 *
 * NS ABOVE THE VAD WAS A MISTAKE, AND HAS BEEN FIXED. The VAD compares the peak
 * it is given against CONFIG_AEC_UPLINK_VAD_PEAK, and a denoiser upstream of it
 * attenuates the INTERRUPTING SPEECH along with the room -- so fewer blocks
 * clear the threshold and barge-in gets harder. Blocks the VAD discarded during
 * playback, measured across comparable runs:
 *
 *   NS off 22    NS above the VAD 49    NS below the VAD 16
 *
 * The original justification for the old ordering -- that a cleaner floor would
 * help the VAD -- had it backwards, and the middle column is what that cost:
 * roughly double, and perceptible, reported as barge-in being hard to trigger.
 * With the stage moved below, the VAD sees the post-AEC signal exactly as it did
 * before any of this existed and the number returns to baseline.
 *
 * No partial frame ever reaches the engine -- to a stateful noise estimator
 * that is a frame of SILENCE, and it would ratchet the noise floor down onto
 * the speech.
 */
/*
 * esp-sr grades its denoiser 0-2 rather than in dB, and ns_pro_create() takes
 * 10 ms frames ONLY -- 160 samples at 16 kHz.
 *
 * 1024 % 160 = 64. The frame does NOT divide the capture block, so unlike
 * aec_process() this cannot just walk the block in place; it needs a FIFO that
 * spans block boundaries.
 *
 * There are TWO residues, and missing the second one is the easy mistake here.
 * The input residue is what is left after the last whole frame, at most
 * NS_CHUNK-1 samples. The output residue is its mirror: 1024 samples in yields
 * 960 out on one block and 1040 on the next, so the produced count oscillates
 * around the block size and a fixed-size copy would alternately starve and
 * discard. Hence an output FIFO as well, drained exactly CAPTURE_FRAMES at a
 * time.
 *
 * The cost is one block of silence at startup while the FIFO primes, and a
 * STANDING 64 ms of added uplink latency -- not the 10 ms an earlier version of
 * this comment claimed. The 10 ms is only the input residue; the output FIFO
 * additionally holds a full CAPTURE_FRAMES between drains, measured at exactly
 * 1024 samples of standing occupancy in steady state. On a voice agent, 64 ms
 * straight onto the interruption path is a real cost.
 */
#define NS_CHUNK 160
static ns_handle_t s_ns;
static int16_t *s_ns_in;    /* input carry, then this block */
static int16_t *s_ns_out;   /* output FIFO -- ns_process() will not work in place */
static size_t s_ns_carry;   /* unprocessed input samples held over, < NS_CHUNK */
static size_t s_ns_have;    /* processed output samples waiting to be emitted */
static size_t s_ns_out_cap; /* capacity of s_ns_out, in samples -- the bound the
                             * production loop checks against */
/* Set only once the engine is known to be usable at this frame size; the process
 * loop tests it rather than the handle, so a bad divisor or a failed allocation
 * degrades to a pass-through instead of to a mangled uplink. */
static bool s_ns_on;

/*
 * RUNTIME on/off, separate from s_ns_on, which only says the engine EXISTS.
 * The BOOT button's double click drives this.
 *
 * The state is allocated at init and held either way. Deferring the 7 kB of
 * internal staging until first enable would be worse, not better: a multi-kB
 * INTERNAL allocation made mid-session on a fragmented heap is precisely the
 * failure that drops sessions on this board. So the RAM is spent the moment the
 * feature is compiled in, and what the toggle actually buys back is the ~5 fps.
 *
 * volatile and a single word: written from iot_button's task, read every block
 * by capture_task, and nothing else is shared. The FIFO itself is NEVER touched
 * from the button task -- capture_task notices the edge and resets it there,
 * because racing a memcpy against a memset is not worth the two lines it saves.
 */
static volatile bool s_ns_run;
#endif

/* Milliseconds since boot, truncated. One 32-bit store, so no writer can tear it
 * and no reader can catch it half-updated. */
static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}
static int s_volume;
static bool s_volume_from_nvs;
/* Set by audio_io_set_volume_live(), cleared once the level is in flash. */
static volatile bool s_volume_dirty;

/*
 * Volume limits.
 *
 * The floor is 20, not 0, and that is deliberate: esp_codec_dev special-cases
 * volume 0 to -96 dB, which is silence rather than quiet -- and an agent that
 * has muted itself cannot be asked to unmute. 20 is about -40 dB, already
 * barely audible. Muting, if it is ever wanted, needs a way back that is not
 * the voice.
 *
 * The ceiling is the top of the volume curve. Going above it means
 * re-installing the curve, which reallocates inside esp_codec_dev and has no
 * business happening at runtime -- CONFIG_AUDIO_OUT_EXTRA_GAIN_DB is the
 * build-time knob for that, and it lifts the whole scale so this range
 * inherits it.
 */
#define VOLUME_MIN AUDIO_VOLUME_MIN
#define VOLUME_MAX AUDIO_VOLUME_MAX
#define MIC_GAIN_MIN_DB AUDIO_MIC_GAIN_MIN_DB
#define MIC_GAIN_MAX_DB AUDIO_MIC_GAIN_MAX_DB

/* Shared with the saved voice; see voices.c. */
#define NVS_NAMESPACE  "dgagent"
#define NVS_KEY_VOLUME "out_volume"
#define NVS_KEY_NS     "mic_ns"
#define NVS_KEY_MICGAIN "mic_gain"

/*
 * MIC GAIN AT RUNTIME (CONFIG_MIC_GAIN_TOOL), for tuning on the bench by voice.
 *
 * The capture task owns every microphone codec operation -- park, reopen, gain
 * -- so a request is a stored number it applies on its next block, never a
 * codec call from the WebSocket task. Applying is two calls in a fixed order:
 * the device-wide gain, which lands on all four ES7210 inputs, then the echo
 * reference lane put back to CONFIG_AEC_REF_GAIN_DB, exactly as init and the
 * wake path do it -- skip the second and the canceller's reference clips.
 *
 * The uplink gate follows the gain. CONFIG_AEC_UPLINK_VAD_PEAK is the threshold
 * at CONFIG_MIC_IN_GAIN, and a sample threshold has to scale with the gain to
 * mean the same loudness: 200 at 18 dB is 283 at 21 and 399 at 24. Without that,
 * changing the gain would also silently change how hard it is to interrupt.
 */
static volatile int s_mic_gain = CONFIG_MIC_IN_GAIN;       /* in force on the codec */
static volatile int s_mic_gain_want = CONFIG_MIC_IN_GAIN;  /* asked for */
/* Changed by a _live() setter and not yet in flash; audio_io_settings_persist()
 * clears them. Volume's lives with the volume below. */
static volatile bool s_mic_gain_dirty;
#if CONFIG_AEC_UPLINK_VAD
static volatile int s_vad_peak = CONFIG_AEC_UPLINK_VAD_PEAK;
#endif
static void mic_gain_apply(int gain_db);
static void mic_gain_save(int g);

#if CONFIG_MIC_NS_ENABLE
/* A Kconfig bool is UNDEFINED when off rather than 0, so it cannot be read in a
 * C expression -- only in #if. The same trap AEC_GATE_DESC documents above. */
#if CONFIG_MIC_NS_DEFAULT_ON
#define NS_DEFAULT_ON true
#else
#define NS_DEFAULT_ON false
#endif

/*
 * Persisted so the choice survives a reboot, in the same namespace the output
 * volume already uses. A write failure is logged and otherwise ignored: the
 * toggle has still taken effect for this session, and refusing to denoise
 * because flash is unhappy would be the wrong trade.
 */
static void ns_save(bool enabled)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_NS, enabled ? 1 : 0);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not persist NS setting: %s", esp_err_to_name(err));
    }
}

/* NOT_FOUND on a device that has never been toggled, which is the common case
 * -- fall back to the compile-time default rather than treating it as an error.
 * Mirrors the saved-volume read below. */
static bool ns_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return NS_DEFAULT_ON;
    }
    uint8_t saved = 0;
    esp_err_t err = nvs_get_u8(h, NVS_KEY_NS, &saved);
    nvs_close(h);
    return (err == ESP_OK) ? (saved != 0) : NS_DEFAULT_ON;
}

/*
 * Takes effect immediately; does NOT touch flash. Persisting is a separate,
 * deferred step -- see audio_io_ns_persist() and the note in audio_io.h -- so
 * that a caller on a button or timer callback cannot stall the audio path with
 * a cache-off flash erase.
 *
 * Two callers now -- iot_button's task and the touch panel on the LVGL task --
 * so the test-and-set is one atomic exchange: two presses racing each other
 * cannot both see the old value and both log a change.
 */
void audio_io_ns_set(bool enabled)
{
    if (__atomic_exchange_n(&s_ns_run, enabled, __ATOMIC_SEQ_CST) == enabled) {
        return;
    }
    ESP_LOGI(TAG, "noise suppression %s%s", enabled ? "ON" : "OFF",
             s_ns_on ? "" : " (engine unavailable -- preference only)");
}

/* Blocking: this is the flash erase. Call it only from a task that can afford
 * tens of milliseconds with the cache off. */
void audio_io_ns_persist(void)
{
    ns_save(s_ns_run);
}

bool audio_io_ns_enabled(void) { return s_ns_run; }
bool audio_io_ns_available(void) { return s_ns_on; }
#endif

/*
 * The capture task's handle, which exists to make starting twice impossible.
 *
 * Not a diagnostic: audio_io.h states that the task cannot be created twice as
 * though it were a property of this module, and until now nothing enforced it.
 * A second audio_cap task at priority 7 would invalidate every "one writer only,
 * so the read-modify-write needs no lock" argument in ui.c and face_spectrum.c
 * at once -- s_level_peak's peak-hold, the FFT window's hop fill, and the
 * seqlock's publish counter all assume a single producer.
 */
static TaskHandle_t s_capture_task;
static volatile bool s_capture_enabled = true;
/* Tap-only override, consulted only while capture is disabled. See
 * audio_io_capture_set_monitor() in the header for why it exists. */
static volatile bool s_monitor;
static int s_rate;
/* The format both codecs were opened with. File scope so capture_task can
 * reopen the microphone after parking it; see the park block in that task. */
static esp_codec_dev_sample_info_t s_fs;

/*
 * Sample-alignment carries -- the fix for intermittent loud static.
 *
 * PCM here is 16-bit, but nothing upstream respects sample boundaries: the
 * WebSocket transport hands us whatever a TLS record happened to contain, and a
 * stream buffer splits at any byte. Truncating an odd byte count to whole
 * samples throws one byte away, which shifts every following sample by 8 bits.
 * That is not a click -- it is permanent, full-scale noise that lasts until the
 * stream happens to realign.
 *
 * So both ends keep the orphaned byte and stitch it onto the next chunk, and
 * drops are always whole samples.
 */
static uint8_t s_in_carry;
static bool s_in_carry_valid;

/* ---------------- playback ---------------- */

/*
 * One cycle of the chime: a high note, a lower one, then a rest long enough that
 * it reads as a call rather than a tone. Two notes a fifth-ish apart are what
 * people already hear as "something finished"; a single beep reads as an error.
 */
#define CHIME_NOTE1_HZ  880.0f
#define CHIME_NOTE2_HZ  660.0f
#define CHIME_NOTE1_MS  160
#define CHIME_NOTE2_MS  320
#define CHIME_CYCLE_MS  1100
/*
 * Peak level, as a fraction of full scale. Well above speech, which measures
 * about 0.31 RMS at full volume on this board, so an alarm is still heard at a
 * volume someone turned down for conversation -- and short of 1.0, so the decay
 * never lands on a clipped edge. Volume itself is left alone: setting it writes
 * NVS, and an alarm has no business changing the user's level.
 */
#define CHIME_PEAK      0.7f

/*
 * Fill `out` with the next `n` samples of the chime, carrying the position in
 * `*pos` across calls so chunk boundaries are seamless. Each note is a sine with
 * a 5 ms attack and a linear decay to silence -- an envelope that ends at zero is
 * what stops it clicking where the note ends.
 */
static void chime_fill(int16_t *out, size_t n, uint32_t *pos)
{
    const uint32_t rate = (uint32_t)s_rate;
    const uint32_t n1 = rate * CHIME_NOTE1_MS / 1000;
    const uint32_t n2 = rate * CHIME_NOTE2_MS / 1000;
    const uint32_t cycle = rate * CHIME_CYCLE_MS / 1000;
    const uint32_t attack = rate * 5 / 1000;

    for (size_t i = 0; i < n; i++) {
        const uint32_t p = *pos;
        float v = 0.0f;
        uint32_t k = 0, len = 0;
        float hz = 0.0f;
        if (p < n1) {
            k = p;
            len = n1;
            hz = CHIME_NOTE1_HZ;
        } else if (p < n1 + n2) {
            k = p - n1;
            len = n2;
            hz = CHIME_NOTE2_HZ;
        }
        if (len > 0) {
            const float env = (k < attack) ? (float)k / (float)attack
                                           : (float)(len - k) / (float)(len - attack);
            v = CHIME_PEAK * env * sinf(2.0f * (float)M_PI * hz * (float)k / (float)rate);
        }
        out[i] = (int16_t)(v * 32767.0f);
        *pos = (p + 1 >= cycle) ? 0 : p + 1;
    }
}

/*
 * Echo's tones play under the chime's level: they come in quick runs, at the
 * player's own volume, a foot from their face. To be confirmed by ear.
 */
#define TONE_PEAK       0.5f

/*
 * Fill `out` with the next `n` samples of a `len`-sample tone at `hz`, the
 * chime's envelope on one note, and silence once it is over.
 */
static void tone_fill(int16_t *out, size_t n, uint32_t *pos, uint32_t len, float hz)
{
    const uint32_t rate = (uint32_t)s_rate;
    const uint32_t attack = rate * 5 / 1000;
    for (size_t i = 0; i < n; i++) {
        const uint32_t k = *pos;
        float v = 0.0f;
        if (k < len) {
            const float env = (k < attack) ? (float)k / (float)attack
                                           : (float)(len - k) / (float)(len - attack);
            v = TONE_PEAK * env * sinf(2.0f * (float)M_PI * hz * (float)k / (float)rate);
            *pos = k + 1;
        }
        out[i] = (int16_t)(v * 32767.0f);
    }
}

/*
 * THE SPEAKER AMPLIFIER, OFF WHEN NOTHING PLAYS. Its enable pin (GPIO46) is
 * the codec driver's to switch on open and close, and the speaker stays open on
 * purpose -- reopening the ES8311 per turn clicks. So only the amplifier itself
 * is switched, here, on the pin: off once nothing has been written for
 * CONFIG_AUDIO_PA_IDLE_OFF_MS, back on before the next write, with
 * PA_SETTLE_MS for it to come up before the first sample reaches it. The codec
 * keeps clocking silence throughout, so the amplifier wakes into silence.
 * Playback task only.
 */
#if CONFIG_AUDIO_PA_IDLE_OFF_MS > 0
#define PA_SETTLE_MS 20
static bool s_pa_on = true;   /* the codec's open turned it on */
#endif
/* On battery only. On external power the amplifier stays on, as it always did
 * before this switch existed -- which also spares the echo canceller the wake
 * (see CONFIG_AUDIO_PA_IDLE_OFF_MS). Off when the cable went in, it comes back
 * on with the next sound and stays. Written by main's task. */
static volatile bool s_pa_ext_power = true;

/*
 * DEEP IDLE (ui.c): THE AUDIO LINK CLOSED. The i2s driver holds an APB_FREQ_MAX
 * power-management lock per enabled channel, and either one keeps the chip out
 * of light sleep. So once the panel has gone dark, the speaker codec closes --
 * with the microphone already parked, that disables the TX channel too, and
 * with it both locks go -- and reopens for the next sound or on the way out.
 * The reopen is the click the speaker-stays-open rule exists to avoid, so it
 * happens only here: after minutes of dark, never between two sentences.
 *
 * Playback task only, apart from the request flag and the poke.
 */
#define DEEP_IDLE_WAIT_MS 1000
static volatile bool s_deep_idle_want;
static volatile bool s_mic_is_open = true;   /* capture task's mic_open, shared */
static bool s_spk_closed;
static bool s_busy_logged;
static TaskHandle_t s_play_task;
static uint32_t s_reopen_failed_ms;   /* last failed reopen, for the retry gap */
#define SPK_REOPEN_RETRY_MS 500
/*
 * Microphone and speaker share one full-duplex I2S data interface, and opening
 * or closing either changes its channels' enable state. The capture task opens
 * and closes the microphone; deep idle has the playback task close and reopen
 * the speaker. This keeps those from interleaving, and makes "is the
 * microphone open?" and the speaker close one step.
 */
static SemaphoreHandle_t s_codec_lock;

static void codec_lock(void)
{
    if (s_codec_lock != NULL) {
        xSemaphoreTake(s_codec_lock, portMAX_DELAY);
    }
}

static void codec_unlock(void)
{
    if (s_codec_lock != NULL) {
        xSemaphoreGive(s_codec_lock);
    }
}

/*
 * A poke, not xTaskAbortDelay(): that ends ANY blocked wait, including an
 * esp_codec_dev_write()/read() in the middle of its I2S transfer. A
 * notification ends only the waits that wait on notifications -- the playback
 * ring's receive, and the parked microphone's wait below -- never the I2S
 * queues. One lost between waits costs at most one wait's timeout.
 */
static void poke(TaskHandle_t t)
{
    if (t != NULL) {
        xTaskNotifyGive(t);
    }
}

static void spk_close_if_idle(void)
{
    if (s_spk_closed) {
        return;
    }
    codec_lock();
    if (s_mic_is_open) {
        codec_unlock();
        /* Closing the speaker with the microphone open would only defer the TX
         * disable (it shares the clocks), and the locks would stay. */
        if (!s_busy_logged) {
            s_busy_logged = true;
            ESP_LOGI(TAG, "EVT deepidle audio busy (microphone open)");
        }
        return;
    }
    esp_codec_dev_close(s_spk);
    codec_unlock();
    s_spk_closed = true;
    s_busy_logged = false;
#if CONFIG_AUDIO_PA_IDLE_OFF_MS > 0
    s_pa_on = false;   /* the close switched the amplifier off with the codec */
#endif
    ESP_LOGI(TAG, "EVT audio closed");
}

/* True once the speaker is open. A failed open leaves it closed and is
 * retried, at most every SPK_REOPEN_RETRY_MS, by the next caller. */
static bool spk_reopen(void)
{
    if (!s_spk_closed) {
        return true;
    }
    if (s_reopen_failed_ms != 0 && now_ms() - s_reopen_failed_ms < SPK_REOPEN_RETRY_MS) {
        return false;
    }
    esp_codec_dev_sample_info_t fs = s_fs;
    codec_lock();
    /* The same unconditional disable-before-reconfigure as the microphone's
     * reopen (see capture_task), and the same scoped silence for it. */
    esp_log_level_set("i2s_common", ESP_LOG_NONE);
    const int err = esp_codec_dev_open(s_spk, &fs);
    esp_log_level_set("i2s_common", ESP_LOG_INFO);
    codec_unlock();
    if (err != ESP_CODEC_DEV_OK) {
        s_reopen_failed_ms = now_ms() | 1;
        ESP_LOGE(TAG, "speaker reopen failed: %d", err);
        return false;
    }
    s_reopen_failed_ms = 0;
    esp_codec_dev_set_out_vol(s_spk, s_volume);
    s_spk_closed = false;
#if CONFIG_AUDIO_PA_IDLE_OFF_MS > 0
    s_pa_on = true;    /* the open switched it on */
#endif
    s_play_write_ms = now_ms();
    ESP_LOGI(TAG, "EVT audio open");
    return true;
}

void audio_io_deep_idle(bool on)
{
    s_deep_idle_want = on;
    /* Out of their idle waits, so the change is acted on now: the close or
     * reopen here, and a parked microphone's next look sooner. */
    poke(s_play_task);
    if (!on) {
        poke(s_capture_task);
    }
}

void audio_io_set_external_power(bool external)
{
    s_pa_ext_power = external;
}

static void pa_on(void)
{
#if CONFIG_AUDIO_PA_IDLE_OFF_MS > 0
    if (!s_pa_on) {
        gpio_set_level(BSP_POWER_AMP_IO, 1);
        s_pa_on = true;
        vTaskDelay(pdMS_TO_TICKS(PA_SETTLE_MS));
        ESP_LOGI(TAG, "EVT pa on");
    }
#endif
}

static void pa_idle(void)
{
#if CONFIG_AUDIO_PA_IDLE_OFF_MS > 0
    const uint32_t now = now_ms();
    if (s_pa_on && !s_pa_ext_power && now - s_play_write_ms >= (uint32_t)CONFIG_AUDIO_PA_IDLE_OFF_MS &&
        now - s_tone_write_ms >= (uint32_t)CONFIG_AUDIO_PA_IDLE_OFF_MS) {
        gpio_set_level(BSP_POWER_AMP_IO, 0);
        s_pa_on = false;
        ESP_LOGI(TAG, "EVT pa off");
    }
#endif
}

static void playback_task(void *arg)
{
    /* Mono in, stereo out: the codec is open with two channels, so every
     * sample has to be written twice. */
    int16_t *mono = heap_caps_malloc(CHUNK_MONO, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    /* PSRAM: esp_codec_dev_write() copies out of here into the I2S DMA
     * descriptors, so it never needs to be DMA-capable itself, and internal RAM
     * is the scarce resource on this board. Measured over the AEC work: moving
     * this and its capture twin took largest free internal block at session start
     * from 32,768 to 59,392. */
    codec_sample_t *stereo = heap_caps_malloc(CHUNK_MONO * sizeof(codec_sample_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mono == NULL || stereo == NULL) {
        /* Name both pools, because only one of these is internal RAM and a
         * message that blames the wrong one sends the next person to the wrong
         * budget. Free the half that succeeded: this task is about to go away,
         * so nothing else will. */
        ESP_LOGE(TAG, "no memory for playback buffers (mono %d B internal, "
                      "stereo %u B PSRAM)", CHUNK_MONO,
                 (unsigned)(CHUNK_MONO * sizeof(codec_sample_t)));
        free(mono);
        free(stereo);
        vTaskDelete(NULL);
    }

    uint8_t *mono_bytes = (uint8_t *)mono;
    uint8_t carry = 0;
    bool carry_valid = false;
    uint32_t chime_pos = 0;
    bool chiming = false;
    uint32_t tone_seen = 0, tone_pos = 0, tone_len = 0;
    float tone_hz = 0.0f;

    while (1) {
        /* Lead with the half sample left over from last time, if any. */
        size_t off = 0;
        if (carry_valid) {
            mono_bytes[0] = carry;
            off = 1;
        }

        /* A new tone replaces whatever is left of the last, from its start. */
        const uint32_t req = s_tone_req;
        if ((req >> TONE_SEQ_SHIFT) != tone_seen) {
            tone_seen = req >> TONE_SEQ_SHIFT;
            tone_hz = (float)(req & TONE_FIELD);
            tone_len = (uint32_t)s_rate * ((req >> TONE_MS_SHIFT) & TONE_FIELD) / 1000;
            tone_pos = 0;
        }

        /* No wait while chiming: the tone is generated the instant the ring is
         * found empty, and the codec write below is what paces the loop. The
         * chime outranks a tone, which waits under it. */
        const bool chime = s_chime_on;
        const bool tone = !chime && tone_pos < tone_len;
        if (s_deep_idle_want && !chime && !tone && !s_flush_pending &&
            xStreamBufferIsEmpty(s_ring) == pdTRUE) {
            spk_close_if_idle();
        } else if (!s_deep_idle_want) {
            spk_reopen();   /* on the way out: before anything wants it */
        }
        size_t got = xStreamBufferReceive(s_ring, mono_bytes + off, CHUNK_MONO - off,
                                         (chime || tone) ? 0
                                         : pdMS_TO_TICKS(s_spk_closed ? DEEP_IDLE_WAIT_MS
                                                                      : DRAIN_WAIT_MS));
        size_t total = off + got;

        if (chime != chiming) {
            /* Every ring starts on the first note, not wherever the last stopped. */
            chiming = chime;
            chime_pos = 0;
        }
        /* Agent audio cuts a tone off rather than leaving the rest of it to
         * sound after the reply, out of time with anything on the screen. */
        if (tone && got > 0) {
            tone_len = 0;
        }
        /*
         * got, not total: the ring being empty is the condition. A half sample
         * held over from an odd-length reply makes total 1 forever, and testing
         * that would never chime and spin on a zero-timeout receive instead. The
         * carry byte is left exactly where it is -- `carry` still holds it, and
         * the next reply picks it up.
         */
        if ((chime || tone) && got == 0 && !s_flush_pending) {
            /* Half a chunk, 32 ms at 16 kHz: short enough that a reply arriving
             * mid-ring takes over within a frame or two. */
            const size_t samples = CHUNK_MONO / sizeof(int16_t) / 2;
            if (chime) {
                chime_fill(mono, samples, &chime_pos);
            } else {
                tone_fill(mono, samples, &tone_pos, tone_len, tone_hz);
            }
            if (!spk_reopen()) {   /* a ring out of deep idle */
                vTaskDelay(pdMS_TO_TICKS(DRAIN_WAIT_MS));
                continue;
            }
            pa_on();
            if (s_play_tap != NULL) {
                s_play_tap(mono, samples);
            }
            for (size_t i = 0; i < samples; i++) {
#if CONFIG_AEC_ENABLE
                const codec_sample_t v = (int32_t)mono[i] << 16;
#else
                const codec_sample_t v = mono[i];
#endif
                stereo[2 * i] = v;
                stereo[2 * i + 1] = v;
            }
            int err = esp_codec_dev_write(s_spk, stereo,
                                          (int)(samples * 2 * sizeof(codec_sample_t)));
            if (err != ESP_CODEC_DEV_OK) {
                ESP_LOGW(TAG, "esp_codec_dev_write failed: %d", err);
            }
            if (chime) {
                s_play_write_ms = now_ms();
            } else {
                s_tone_write_ms = now_ms();
            }
            continue;
        }

        if (s_flush_pending) {
            /* Barge-in. Throw away what we just read plus anything still
             * queued, and drop the carry -- keeping it would misalign the
             * first sample of the next reply. */
            uint8_t scratch[128];
            while (xStreamBufferReceive(s_ring, scratch, sizeof(scratch), 0) > 0) {
            }
            carry_valid = false;
            s_flush_pending = false;
            continue;
        }

        if (got == 0 && !chime && !tone) {
            pa_idle();
        }

        if (total < sizeof(int16_t)) {
            carry_valid = (total == 1);
            if (carry_valid) {
                carry = mono_bytes[0];
            }
            continue;
        }

        size_t samples = total / sizeof(int16_t);
        /* Stash the orphaned byte before it gets overwritten. */
        if (total & 1) {
            carry = mono_bytes[total - 1];
            carry_valid = true;
        } else {
            carry_valid = false;
        }

        if (!spk_reopen()) {
            /* Nowhere to play it: drop this chunk rather than write into a
             * closed codec, and pace the loop while the reopen is retried. */
            vTaskDelay(pdMS_TO_TICKS(DRAIN_WAIT_MS));
            continue;
        }
        pa_on();

        /*
         * Before the write, because the write is what blocks. Note this still
         * runs ahead of what you hear: the I2S DMA holds 6 x 240 frames, ~90 ms
         * at 16 kHz, so a visualizer fed from here leads the speaker by about
         * three frames at steady state.
         */
        if (s_play_tap != NULL) {
            s_play_tap(mono, samples);
        }

        for (size_t i = 0; i < samples; i++) {
#if CONFIG_AEC_ENABLE
            /*
             * Left-justified into the 32-bit slot: the ES8311 takes the top 16
             * bits, so << 16 is the identity transform on the audio and only the
             * container changed. Shifting the other way would attenuate by 96 dB.
             */
            const codec_sample_t v = (int32_t)mono[i] << 16;
#else
            const codec_sample_t v = mono[i];
#endif
            stereo[2 * i] = v;
            stereo[2 * i + 1] = v;
        }

        int err = esp_codec_dev_write(s_spk, stereo,
                                      (int)(samples * 2 * sizeof(codec_sample_t)));
        if (err != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_write failed: %d", err);
        }
        s_play_write_ms = now_ms();
    }
}

/* ---------------- duplex ---------------- */

/* Written once by dg_agent_init(), read by audio_io_set_volume_live(). */
static audio_io_duplex_cb_t s_duplex_cb;

bool audio_io_canceller_running(void)
{
#if CONFIG_AEC_ENABLE
    /* Set once in audio_io_init(), before any task that reads them starts, and
     * never changed after -- so a plain read is safe from any task. */
    return s_aec != NULL && s_aec_ref != NULL && s_aec_out != NULL;
#else
    return false;
#endif
}

bool audio_io_full_duplex(void)
{
    /* #if, not a C expression: a Kconfig bool that is off is UNDEFINED, which
     * only #if reads as 0 -- the trap AEC_GATE_DESC documents. */
#if CONFIG_AEC_ENABLE && !CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS
    return audio_io_canceller_running() &&
           s_volume <= CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME;
#else
    return false;
#endif
}

/* Why audio_io_full_duplex() says what it says, for the EVT duplex lines. */
static const char *duplex_reason(void)
{
#if !CONFIG_AEC_ENABLE
    return "canceller compiled out";
#elif CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS
    return "CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS";
#else
    if (!audio_io_canceller_running()) {
        return "canceller not running";
    }
    if (s_volume > CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME) {
        return "volume above CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME";
    }
    return "canceller running";
#endif
}

void audio_io_set_duplex_callback(audio_io_duplex_cb_t cb)
{
    s_duplex_cb = cb;
}

/* ---------------- capture ---------------- */

static void capture_task(void *arg)
{
#if CONFIG_AEC_ENABLE
    /* Four 16-bit TDM slots per frame -- 8 bytes -- read as two 32-bit I2S words. */
    const size_t stereo_bytes = CAPTURE_FRAMES * AEC_LANES * sizeof(int16_t);
#else
    const size_t stereo_bytes = CAPTURE_FRAMES * CODEC_CHANNELS * sizeof(int16_t);
#endif
    const size_t mono_bytes = CAPTURE_FRAMES * sizeof(int16_t);

    /* PSRAM, same reasoning as the playback side: this is only where
     * esp_codec_dev_read() copies the DMA descriptors to. `mono` stays internal
     * because every consumer walks it per sample.
     *
     * `mono` is 16-byte aligned unconditionally rather than only under the AEC:
     * esp_aec.h warns about the requirement twice, and an alignment that depends
     * on a build flag is the kind that holds until the flag is flipped on the
     * bench and nowhere else. It costs nothing when the canceller is off. */
    int16_t *stereo = heap_caps_malloc(stereo_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *mono = heap_caps_aligned_alloc(16, mono_bytes,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (stereo == NULL || mono == NULL) {
        /* Same as the playback side: name the right pool for each, and release
         * whichever one succeeded. */
        ESP_LOGE(TAG, "no memory for capture buffers (stereo %u B PSRAM, "
                      "mono %u B internal)",
                 (unsigned)stereo_bytes, (unsigned)mono_bytes);
        free(stereo);
        free(mono);
        vTaskDelete(NULL);
    }

#if CONFIG_MIC_LEVEL_LOG
    int64_t next_level_log = 0;
    int64_t next_speak_log = 0;
#endif

    /* The microphone is open on entry -- audio_io_init() opened it. */
    bool mic_open = true;

#if CONFIG_MIC_NS_ENABLE
    /* Edge detector for the runtime NS toggle; see s_ns_run. */
    bool ns_was_running = false;
#endif

    while (1) {
#if !CONFIG_AUDIO_CAPTURE_ALWAYS
        /*
         * PARK BEFORE THE READ, not after the downmix.
         *
         * The session gate further down has always stopped samples reaching the
         * network, which is what it was written for -- but it sits BELOW the
         * read, so a stopped device still pulled 5,120 B off the ES7210 and ran
         * this loop's 1,280-sample downmix 12.5 times a second before throwing
         * the result away. That is 88% of this device's life.
         *
         * The condition is "nobody downstream wants samples", which the existing
         * state already answers: the session gate is shut AND monitor mode is off.
         * Monitor mode is the display test feeding the orb with no session, so it
         * has to keep the microphone running.
         *
         * While parked the codec is CLOSED, which stops the ADC and the I2S clock
         * rather than merely ignoring them -- and closing it here, from the task
         * that reads it, is the only safe place to do so. Closing a codec another
         * task is blocked inside esp_codec_dev_read() on is a race with no upside.
         *
         * Waking costs one poll interval plus the open, against the 1.1-6.0 s the
         * WebSocket handshake takes; see the note on CONNECTING in main.c.
         */
        if (!s_capture_enabled && !s_monitor) {
            if (mic_open) {
                codec_lock();
                esp_codec_dev_close(s_mic);
                s_mic_is_open = false;
                codec_unlock();
                mic_open = false;
                ESP_LOGI(TAG, "microphone parked");
            }
            /* A second in deep idle: nothing can want the microphone until it
             * ends, and audio_io_deep_idle(false) cuts this wait short. A
             * notification wait, so that poke can. */
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_deep_idle_want ? DEEP_IDLE_WAIT_MS
                                                                    : CAPTURE_PARK_POLL_MS));
            continue;
        }
        if (!mic_open) {
            /* Gain before open, mirroring audio_io_init()'s order. */
            esp_codec_dev_set_in_gain(s_mic, (float)s_mic_gain);
            /*
             * ONE UPSTREAM LOG LINE, SILENCED FOR THE LENGTH OF ONE CALL.
             *
             * esp_codec_dev's _i2s_data_set_fmt() disables the I2S channel before
             * reconfiguring it, UNCONDITIONALLY -- it never asks whether the
             * channel was enabled, and it discards the return value. After a
             * close it was not, so the driver logs
             *
             *   E i2s_common: i2s_channel_disable(): the channel has not been
             *   enabled yet
             *
             * and carries on correctly. Nothing is wrong: the reopen that follows
             * works, which the session either side of it demonstrates. But it is
             * an ERROR-level line on every single wake, and a log where E means
             * "look at this" is worth more than one where it does not.
             *
             * Scoped to this call rather than silenced globally, and restored
             * immediately, so a genuine i2s fault anywhere else still shouts. The
             * only i2s activity inside the window is the open being performed
             * here, and its own result is still checked below.
             *
             * Delete this once esp_codec_dev checks the channel state before
             * disabling it.
             */
            /* Under the codec lock, and the flag with the open: a deep-idle
             * speaker close cannot interleave with it (see s_codec_lock). */
            codec_lock();
            esp_log_level_set("i2s_common", ESP_LOG_NONE);
            int oerr = esp_codec_dev_open(s_mic, &s_fs);
            esp_log_level_set("i2s_common", ESP_LOG_INFO);
            s_mic_is_open = (oerr == ESP_CODEC_DEV_OK);
            codec_unlock();
            if (oerr != ESP_CODEC_DEV_OK) {
                ESP_LOGE(TAG, "microphone reopen failed: %d", oerr);
                vTaskDelay(pdMS_TO_TICKS(CAPTURE_PARK_POLL_MS));
                continue;
            }
#if CONFIG_AEC_ENABLE
            /*
             * AFTER the open, and it has to be redone on every wake -- not just
             * once in audio_io_init(). esp_codec_dev_open() ends in
             * _update_codec_setting(), which replays the device-wide mic_gain
             * over all four inputs, so each reopen silently puts
             * CONFIG_MIC_IN_GAIN back onto the reference lane and clips it.
             * Nothing reports that: es7210's vtable never assigns .is_open, so
             * every call here returns OK either way.
             */
            int rerr = esp_codec_dev_set_in_channel_gain(s_mic, AEC_REF_INPUT_MASK,
                                                         (float)CONFIG_AEC_REF_GAIN_DB);
            if (rerr != ESP_CODEC_DEV_OK) {
                ESP_LOGW(TAG, "reference lane gain not restored on wake: %d", rerr);
            }
#endif
            mic_open = true;
            ESP_LOGI(TAG, "microphone resumed");
        }
#endif
        /* A gain asked for by voice, applied here because this task owns the
         * microphone codec. Rare, so the log line is affordable. */
        if (s_mic_gain_want != s_mic_gain) {
            mic_gain_apply(s_mic_gain_want);
            ESP_LOGI(TAG, "EVT micgain %d dB, gate %d", s_mic_gain, audio_io_get_vad_peak());
        }
        int err = esp_codec_dev_read(s_mic, stereo, (int)stereo_bytes);
        if (err != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "esp_codec_dev_read failed: %d", err);
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

#if CONFIG_MIC_LEVEL_LOG
        /*
         * DECIDED BEFORE THE WORK, NOT AFTER IT -- which is the whole reason this
         * sits up here rather than next to the ESP_LOGI that consumes it.
         *
         * The post-AEC peak needs its own pass over the block, and it used to run
         * on every block while being printed at most every 500 ms: seven passes
         * in eight computed and thrown away, on the capture task, inside the
         * budget the canceller had just made tight. Knowing here whether the line
         * will print is what lets that pass be skipped.
         *
         * TWO RATES, AND THE FAST ONE IS THE POINT. A flat 3 s timer samples
         * whatever it lands on, and what it lands on is mostly silence: across
         * four captures only 2 of 11 samples fell during playback, which is the
         * only moment an echo canceller can be judged at all. The first read of
         * those two suggested the reference lane was dead; it was not, it was
         * undersampled. So while the agent is speaking, log every 500 ms.
         */
        const int64_t now = esp_timer_get_time();
        bool want_level_log = false;
        if (audio_io_playback_active() && now >= next_speak_log) {
            next_speak_log = now + 500000;
            next_level_log = now + 3000000;
            want_level_log = true;
        } else if (now >= next_level_log) {
            next_level_log = now + 3000000;
            next_speak_log = now;
            want_level_log = true;
        }
#endif

#if CONFIG_AEC_ENABLE
        /*
         * ONE runtime test, used by every AEC site below.
         *
         * s_aec_ref was previously written inside the downmix loop under the
         * compile-time #if alone, while the null check sat further down. Both of
         * audio_io_init()'s graceful-degradation paths leave these pointers NULL
         * -- so a failed aec_create_from_config(), the one case the comment there
         * promises is survivable, stored to address 0 on the first capture block
         * and panicked. Deterministic, so it would have been a boot loop, on the
         * path meant to avoid one.
         */
        const bool aec_on = (s_aec != NULL && s_aec_ref != NULL && s_aec_out != NULL);

        int32_t peak_l = 0, peak_r = 0, peak_ref = 0;
#if CONFIG_MIC_LEVEL_LOG
        /* Instrumentation only -- peak_ref is not, the convergence gate reads it. */
        int32_t peak_dead = 0, peak_post = 0;
#endif
        for (size_t i = 0; i < CAPTURE_FRAMES; i++) {
            const int16_t *f = &stereo[AEC_LANES * i];
            /*
             * THE TWO MICROPHONE LANES, and only those. The probe in 9479446
             * averaged lanes 0 and 1 because it did not yet know the order; lane
             * 0 is the echo REFERENCE, so mixing it in here would send the
             * speaker's own signal to Deepgram -- guaranteeing the
             * self-conversation this whole exercise exists to stop.
             */
            const int16_t l = f[AEC_LANE_MIC_A];
            const int16_t r = f[AEC_LANE_MIC_B];
            mono[i] = (int16_t)(((int32_t)l + (int32_t)r) / 2);
            if (aec_on) {
                s_aec_ref[i] = f[AEC_LANE_REF];
            }

            /* int32_t, not int16_t: negating INT16_MIN in 16 bits gives
             * INT16_MIN back, so a full-scale negative sample used to read as
             * the quietest possible one. */
            int32_t al = (l < 0) ? -(int32_t)l : (int32_t)l;
            int32_t ar = (r < 0) ? -(int32_t)r : (int32_t)r;
            int32_t aref = (f[AEC_LANE_REF] < 0) ? -(int32_t)f[AEC_LANE_REF]
                                                 : (int32_t)f[AEC_LANE_REF];
            if (al > peak_l) peak_l = al;
            if (ar > peak_r) peak_r = ar;
            if (aref > peak_ref) peak_ref = aref;
#if CONFIG_MIC_LEVEL_LOG
            int32_t adead = (f[AEC_LANE_DEAD] < 0) ? -(int32_t)f[AEC_LANE_DEAD]
                                                   : (int32_t)f[AEC_LANE_DEAD];
            if (adead > peak_dead) peak_dead = adead;
#endif
        }

        /* Debug recording (CONFIG_AUDIO_RECORD): the microphone as it is, before
         * the canceller touches it. A no-op stub otherwise. */
        audio_rec_raw(mono, audio_io_playback_active());

        /*
         * CANCEL BEFORE ANY GATE, TAP OR SINK. Everything downstream -- the level
         * the orb draws, what Deepgram hears -- should see the cleaned signal,
         * not the raw microphone.
         *
         * Two chunks of exactly s_aec_chunk; CAPTURE_FRAMES is sized so there is
         * no remainder, and audio_io_init() refuses to enable the canceller if
         * the library disagrees. The filter is adaptive and stateful, so every
         * block must go through in order even when the session is stopped --
         * skipping frames would make it diverge and it would then have to
         * reconverge mid-reply, which is the worst possible moment.
         */
        if (aec_on) {
            for (size_t off = 0; off + (size_t)s_aec_chunk <= CAPTURE_FRAMES;
                 off += (size_t)s_aec_chunk) {
                aec_process(s_aec, mono + off, s_aec_ref + off, s_aec_out + off);
            }
            /* Debug recording (CONFIG_AUDIO_RECORD_AEC): the reference and the
             * canceller's own output -- not whichever of it and the raw
             * microphone goes downstream -- so an ERLE stays measurable. */
            audio_rec_aec(s_aec_ref, s_aec_out);

#if CONFIG_AEC_IDLE_PASSTHROUGH
            /*
             * RAW MICROPHONE WHILE THE SPEAKER IS SILENT.
             *
             * The canceller only helps while the speaker plays, and it is not
             * harmless when it does not. Measured on the S3 on 2026-11-30: a
             * question asked about 2 s after a reply, with no echo left to
             * cancel, replayed to Flux as "How many days are there in Aleutia?"
             * from the raw microphone and "Holidays are there in Alethia." from
             * the canceller's output, in two runs out of two.
             *
             * So once nothing has played for PLAYBACK_TAIL_MS AND the reference
             * lane itself has been quiet for AEC_IDLE_REF_BLOCKS, the raw
             * downmix stays in `mono`. The reference test is not redundant: the
             * Echo game's tones and anything else that bypasses the playback
             * ring still drive the speaker, and the reference sees all of it.
             * The canceller has already processed this block above, so it stays
             * converged for the next reply. During playback nothing changes.
             */
            if (peak_ref < AEC_IDLE_REF_PEAK) {
                if (s_ref_quiet < AEC_IDLE_REF_BLOCKS) {
                    s_ref_quiet++;
                }
            } else {
                s_ref_quiet = 0;
            }
            const bool passthrough = s_ref_quiet >= AEC_IDLE_REF_BLOCKS &&
                                     !audio_io_playback_active();
#else
            const bool passthrough = false;
#endif
            if (!passthrough) {
                memcpy(mono, s_aec_out, CAPTURE_FRAMES * sizeof(int16_t));
            }

            /* POST-AEC, and that is the point of computing it here rather than in
             * the loop above. The previous attempt reported "mic peak 28-34
             * against 25,102 uncancelled" as evidence the canceller worked; that
             * line was computed in the downmix loop, upstream of aec_process(),
             * and had always been showing the uncancelled microphone. Read from
             * s_aec_out, not `mono`, so out= stays the canceller's output even
             * while the raw microphone is going downstream. */
#if CONFIG_MIC_LEVEL_LOG
            if (want_level_log) {
                for (size_t i = 0; i < CAPTURE_FRAMES; i++) {
                    int32_t a = (s_aec_out[i] < 0) ? -(int32_t)s_aec_out[i]
                                                   : (int32_t)s_aec_out[i];
                    if (a > peak_post) peak_post = a;
                }
            }
#endif

            if (s_aec_warm < AEC_WARMUP_BLOCKS && peak_ref > AEC_WARMUP_REF_PEAK) {
                s_aec_warm++;
                if (s_aec_warm == AEC_WARMUP_BLOCKS) {
                    ESP_LOGI(TAG, "AEC converged (%d blocks of reference audio)",
                             AEC_WARMUP_BLOCKS);
                }
            }
            /* Half-duplex until then regardless of the gate setting -- the filter
             * still gets every frame above, it is only the OUTPUT that is
             * withheld while it is still learning. */
            if (s_aec_warm < AEC_WARMUP_BLOCKS && audio_io_playback_active()) {
                continue;
            }
        }
#else
        int32_t peak_l = 0, peak_r = 0;
        for (size_t i = 0; i < CAPTURE_FRAMES; i++) {
            int16_t l = stereo[2 * i];
            int16_t r = stereo[2 * i + 1];
            /* Average, matching spec_analyzer_radial's downmix. */
            mono[i] = (int16_t)(((int32_t)l + (int32_t)r) / 2);

            /* int32_t, not int16_t: negating INT16_MIN in 16 bits gives
             * INT16_MIN back, so a full-scale negative sample used to read as
             * the quietest possible one. */
            int32_t al = (l < 0) ? -(int32_t)l : (int32_t)l;
            int32_t ar = (r < 0) ? -(int32_t)r : (int32_t)r;
            if (al > peak_l) peak_l = al;
            if (ar > peak_r) peak_r = ar;
        }
#endif


        /*
         * Half duplex. The speaker and mic sit centimetres apart, so without a
         * canceller anything the agent says is captured and sent straight back,
         * and the agent starts answering itself. Dropping capture while it
         * speaks is the crude fix; it also disables barge-in, which is the trade.
         *
         * ONE RUNTIME TEST DECIDES IT, FOR EVERY BUILD: audio_io_full_duplex().
         * It is false with CONFIG_AEC_ENABLE off, as it has been since the
         * previous attempt was abandoned; false with
         * CONFIG_MIC_GATE_WHILE_AGENT_SPEAKS on; and false when the canceller
         * failed to start, which a compile-time test could not see and which
         * used to leave the microphone open and uncancelled during playback. An
         * uncancelled open microphone during playback is the self-conversation,
         * not barge-in, whatever the build intended. xiaozhi-esp32 decides the
         * same way (realtime listening only while its canceller runs), and the
         * prompt is chosen from the same function at every session start. See
         * the Kconfig help for the volume the experiment has to be run at.
         *
         * The real answer is NOT server-side, whatever an earlier version of this
         * comment claimed. Deepgram's "Audio Preprocessing & Barge-In" guide has
         * no AEC setting and explicitly pushes cancellation to the device.
         *
         * A CANCELLER WAS BUILT AND IT WORKS. Not the ~70 kB AFE a4fa137 measured
         * -- that was the wrong object -- but esp-sr's standalone AEC in
         * FD_LOW_COST, which achieves 17.3 dB of ERLE against Espressif's own
         * output at 18.3 on their test vectors. With it running the device stops
         * answering itself: one turn in an empty room where before there were
         * sixteen in twenty-four seconds. (Its internal-RAM cost used to be
         * asserted here as 16 bytes. That figure is disputed and has been moved
         * to the s_aec declaration, where the dispute is written down.)
         *
         * IT DID NOT BUY BARGE-IN when it was tried, for two reasons, neither of
         * them the canceller's: streaming the microphone through the agent's
         * reply saturated the TCP send queue until a 1,630 B DMA allocation
         * failed and the session dropped, and even while that audio reached
         * Deepgram it never distinguished a person talking over the agent from
         * the residual echo. Both measurements were taken at
         * AUDIO_OUT_VOLUME=100, which is the one setting where the required ERLE
         * cannot be met -- that is what is being retested, and it is why the
         * gate is now a flag rather than a constant. Regardless of how it goes,
         * the interrupt on this device stays a tap on the centre button while
         * the agent is speaking -- see on_gesture() in main.c. It works in every
         * room and needs no canceller.
         *
         * The whole investigation, the numbers and where the removed code lives
         * are in docs/notes/echo-cancellation.md. Read it before removing this gate again.
         *
         * THE MUTE DELIBERATELY DOES NOT GATE THIS. It used to, to keep the
         * microphone out of the reply's inbound tail after an interruption. Two
         * things killed that: the release for the mute is the user SPEAKING AGAIN
         * (AgentAudioDone does not arrive reliably -- measured 0 times across a
         * 12-minute run), so a gated mic can never hear its own release; and the
         * session-death that motivated the gating is handled properly now, in
         * transport_ws.c LOCAL PATCH 2, which drops a congested audio frame
         * instead of tearing the socket down. Full duplex here costs dropped
         * frames, not the conversation.
         */
        /*
         * The volume ceiling lives inside audio_io_full_duplex() too, and it is
         * OFF BY DEFAULT: at CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME=100 it never binds.
         *
         * It exists because an archived table predicted this board's amplifier
         * going non-linear between 85 and 100 and ERLE collapsing with it.
         * Measured on hardware, it does not: 23.2 dB mean at volume 100 against
         * 22.4 at 70, and barge-in fires at both. The ceiling was set to 85 on
         * the strength of the table and moved to 100 on the strength of the
         * measurement. See the Kconfig help.
         *
         * Kept rather than deleted because the effect it guards against is real
         * amplifier physics that another unit may show. Lowering it costs
         * barge-in above that volume, and the prompt now follows: a volume change
         * that crosses it reopens the session with the matching duplex block
         * (audio_io_set_volume_live() -> dg_agent.c's on_duplex_change()).
         *
         * Read live rather than latched at init, because audio_io_adjust_volume()
         * can move it mid-session and the ceiling has to move with it.
         */
        if (audio_io_playback_active() && !audio_io_full_duplex()) {
            continue;
        }

#if CONFIG_AEC_UPLINK_VAD
        /*
         * THE UPLINK VAD, AND IT ONLY EXISTS DURING PLAYBACK.
         *
         * The canceller solved the echo; it did not solve the bandwidth. With
         * the gate open the device streamed 32 kB/s straight through the reply
         * and starved the TLS path of INTERNAL|DMA memory -- the 1,630 B
         * allocation failed eight times and the session dropped, exactly as it
         * had before. See the Kconfig help for the measurement.
         *
         * So during playback, forward a block only if the POST-AEC signal has
         * real energy in it. `mono` is already the cancelled signal here, which
         * is what makes the cut worth having: in the reply's quiet passages
         * residual echo stays under 100 and nothing is sent.
         *
         * IT DOES NOT SEPARATE ECHO FROM A VOICE. Residual echo crosses 400 in
         * loud passages, so at the default 200 the uplink is open for most of a
         * reply (about 86% measured; see AEC_UPLINK_VAD_PEAK's help). That
         * costs only bandwidth, and whether someone interrupted stays
         * Deepgram's call.
         *
         * MEASURED ON THE CANCELLED SIGNAL, NOT THE MICROPHONE. Reading the raw
         * lanes here would see the agent's own voice at full strength and hold
         * the uplink open for the entire reply, which is the behaviour being
         * removed. This is the same class of mistake as the level log that
         * reported uncancelled audio for the whole of the previous attempt.
         *
         * A DECISION, NOT A JUMP. It has to be computed here -- while `mono` is
         * the cancelled signal and before anything downstream -- but it must not
         * skip the session gate below or the display tap, so it is carried to
         * the sink as a flag. Outside playback the flag is always true and
         * ordinary listening is bit-for-bit unchanged.
         */
        bool uplink_ok = true;
        if (audio_io_playback_active()) {
            int32_t vad_peak = 0;
            for (size_t i = 0; i < CAPTURE_FRAMES; i++) {
                int32_t a = (mono[i] < 0) ? -(int32_t)mono[i] : (int32_t)mono[i];
                if (a > vad_peak) {
                    vad_peak = a;
                }
            }
            /*
             * A CANCELLED BLOCK LOUDER THAN THE MICROPHONE IS NOT SPEECH.
             * Cancellation only subtracts, so out > raw means the filter has
             * misadapted for that block and is adding echo, not removing it.
             * Seen on the bench 2026-11-04 (raw 671, out 876, half a second
             * into a reply): that one block opened the gate, the hangover held
             * it for a second, and Flux transcribed the agent's own sentence as
             * a barge-in. Such a block cannot START the uplink; a hangover
             * already running continues, so a real interruption is not cut.
             */
            const int32_t raw_peak = (peak_l > peak_r) ? peak_l : peak_r;
            const bool aec_louder = vad_peak > raw_peak;
            if (aec_louder && vad_peak >= s_vad_peak) {
                ESP_LOGW(TAG, "EVT aec block louder than mic (out=%d raw=%d): not opening uplink",
                         (int)vad_peak, (int)raw_peak);
            }
            if (vad_peak >= s_vad_peak && !aec_louder) {
                s_vad_hold = VAD_HANGOVER_BLOCKS;
            } else if (s_vad_hold > 0) {
                /* Inside the hangover: still speech as far as the uplink is
                 * concerned, so the rest of the sentence survives the pauses
                 * between its words. */
                s_vad_hold--;
            } else {
                uplink_ok = false;
                s_vad_suppressed++;
            }
        } else {
            s_vad_hold = 0;
        }
#endif

#if CONFIG_MIC_NS_ENABLE
#if CONFIG_MIC_LEVEL_LOG
        int32_t peak_ns = 0;
#endif
        /*
         * BELOW THE UPLINK VAD, DELIBERATELY, AND THIS IS THE SECOND PLACEMENT.
         *
         * The first version ran the denoiser above the VAD, on the theory that a
         * cleaner floor would make the threshold easier to set. Measured, it did
         * the opposite: the denoiser attenuates the INTERRUPTING SPEECH along
         * with the room, so fewer blocks cleared CONFIG_AEC_UPLINK_VAD_PEAK and
         * barge-in got measurably harder -- blocks discarded during playback
         * went 22 -> 49, and interrupting the agent was reported as hard to
         * trigger.
         *
         * So the VAD above keeps deciding on the post-AEC signal, exactly as it
         * did before any of this existed, and its threshold keeps its meaning.
         * The denoiser runs here instead: still ahead of the tap and the sink,
         * so the orb and Deepgram both get the cleaned audio, but no longer able
         * to talk the VAD out of an interruption.
         */
        /*
         * The edge, not the level. Coming back on with a FIFO still holding
         * samples from before the pause would splice audio from two different
         * moments together, so the carry is dropped here -- on capture_task,
         * which is the only thing allowed to touch those buffers.
         */
        if (s_ns_run && !ns_was_running) {
            s_ns_carry = 0;
            s_ns_have = 0;
        }
        ns_was_running = s_ns_run;

        if (s_ns_on && s_ns_run) {
            /*
             * Carry, then process whole frames only, then keep what is left for
             * the next block. Nothing is ever handed a partial frame -- to a
             * stateful noise estimator that is a frame of silence, and it would
             * ratchet the noise floor down onto the speech.
             */
            memcpy(s_ns_in + s_ns_carry, mono, CAPTURE_FRAMES * sizeof(int16_t));
            const size_t avail = s_ns_carry + CAPTURE_FRAMES;
            size_t done = 0;
            while (done + NS_CHUNK <= avail) {
                /* The bound is the buffer, not the input. Without it the FIFO
                 * ran off its end and corrupted the next allocation on the
                 * heap -- which showed up as a stack overflow in an unrelated
                 * task, three frames away from anything to do with this code. */
                if (s_ns_have + NS_CHUNK > s_ns_out_cap) {
                    break;
                }
                ns_process(s_ns, s_ns_in + done, s_ns_out + s_ns_have);
                done += NS_CHUNK;
                s_ns_have += NS_CHUNK;
            }
            s_ns_carry = avail - done;
            memmove(s_ns_in, s_ns_in + done, s_ns_carry * sizeof(int16_t));

            if (s_ns_have >= CAPTURE_FRAMES) {
                memcpy(mono, s_ns_out, CAPTURE_FRAMES * sizeof(int16_t));
                s_ns_have -= CAPTURE_FRAMES;
                memmove(s_ns_out, s_ns_out + CAPTURE_FRAMES,
                        s_ns_have * sizeof(int16_t));
            } else {
                /* Priming, first block only. Silence rather than the raw block:
                 * emitting undenoised audio here would put the one frame the
                 * bench is least likely to look at on a different code path. */
                memset(mono, 0, CAPTURE_FRAMES * sizeof(int16_t));
            }
#if CONFIG_MIC_LEVEL_LOG
            /* Read here rather than in the loop above for the same reason
             * peak_post is: a level computed upstream of the stage it is meant
             * to be measuring has been mistaken for evidence on this path once
             * already. */
            if (want_level_log) {
                for (size_t i = 0; i < CAPTURE_FRAMES; i++) {
                    int32_t a = (mono[i] < 0) ? -(int32_t)mono[i] : (int32_t)mono[i];
                    if (a > peak_ns) peak_ns = a;
                }
            }
#endif
        }
#endif


#if CONFIG_MIC_LEVEL_LOG
        /*
         * Per-channel peaks, not a combined level. If the board only wires one
         * of the ES7210's inputs, the downmix above halves every sample and a
         * combined meter would just look "quiet" -- this shows which channel is
         * actually live.
         */
        if (want_level_log) {
            /*
             * Built HERE, not once per block. want_level_log is true every 0.5-3
             * s; this loop runs 15.6 times a second inside the priority-7 audio
             * task, and formatting a string on every one of them to throw it
             * away is work this path does not need to do.
             *
             * "ns=0" for a denoiser that is not running reads as TOTAL
             * suppression, which is the opposite of the truth, so an idle stage
             * says so in words. Empty when the feature is not compiled in.
             */
            char ns_field[20] = "";
#if CONFIG_MIC_NS_ENABLE
            if (!s_ns_run) {
                snprintf(ns_field, sizeof ns_field, " ns=off");
            } else if (!s_ns_on) {
                snprintf(ns_field, sizeof ns_field, " ns=n/a");
            } else {
                snprintf(ns_field, sizeof ns_field, " ns=%d", (int)peak_ns);
            }
#endif
#if CONFIG_AEC_ENABLE
            /*
             * L and R are the RAW microphone lanes; `out` is post-AEC. Both are
             * printed because the pair is the measurement -- out against L/R
             * while the speaker is live is the ERLE, and a single number cannot
             * show it. `dead` is MIC4, AC-coupled to AGND: it reads 3-9 always,
             * and is the control that identifies the slot order.
             *
             * `out` is the LAST stage only when the denoiser is off; with it on,
             * `ns` is what leaves this task. Keeping them separate is the point
             * -- ERLE has to stay readable independently of the denoiser, or a
             * regression in one gets attributed to the other.
             */
            ESP_LOGI(TAG, "mic peak L=%d R=%d out=%d ref=%d dead=%d%s%s",
                     (int)peak_l, (int)peak_r, (int)peak_post,
                     (int)peak_ref, (int)peak_dead, ns_field,
                     audio_io_playback_active() ? " (agent speaking)" : "");
#else
            ESP_LOGI(TAG, "mic peak L=%d R=%d%s%s",
                     (int)peak_l, (int)peak_r, ns_field,
                     audio_io_playback_active() ? " (gated: agent speaking)" : "");
#endif
        }
#endif

        /*
         * Session gate. Ahead of the tap as well as the sink, so a stopped
         * device neither streams nor visualizes the room -- a ring still
         * dancing to background noise reads as broken, not as stopped.
         */
#if !CONFIG_AUDIO_CAPTURE_ALWAYS
        if (!s_capture_enabled) {
            if (!s_monitor) {
                continue;
            }
            /*
             * Monitor mode: the display gets levels, the network gets nothing.
             * The continue is the safety property rather than a shortcut -- it is
             * what makes writing to a socket that is not there impossible.
             */
            if (s_cap_tap != NULL) {
                s_cap_tap(mono, CAPTURE_FRAMES);
            }
            continue;
        }
#else
        /* Bench build: the gate is removed so the microphone can be calibrated
         * with the session stopped and nothing able to talk back. The sink is
         * still gated below, so nothing is streamed upstream. */
        if (!s_capture_enabled && s_sink != NULL) {
            /* Feed the tap only; fall through with the sink suppressed. */
            if (s_cap_tap != NULL) {
                s_cap_tap(mono, CAPTURE_FRAMES);
            }
            continue;
        }
#endif

        /* After the gates above, so the tap sees what actually goes upstream. */
        if (s_cap_tap != NULL) {
            s_cap_tap(mono, CAPTURE_FRAMES);
        }

#if CONFIG_AEC_UPLINK_VAD
        /* The tap above already ran, so the orb keeps drawing the room whether
         * or not the network is being spared. Only the uplink is withheld. */
        if (s_sink != NULL && uplink_ok && !s_uplink_hold) {
#else
        if (s_sink != NULL && !s_uplink_hold) {
#endif
            s_sink((const uint8_t *)mono, mono_bytes);
            s_captured += mono_bytes;
            audio_rec_sent(mono);   /* exactly what went up; see audio_rec.h */
        }
    }
}

/* ---------------- setup ---------------- */

/* ---------------- volume ---------------- */

static int volume_clamp(int level)
{
    if (level < VOLUME_MIN) return VOLUME_MIN;
    if (level > VOLUME_MAX) return VOLUME_MAX;
    return level;
}

/*
 * The saved level, or the Kconfig factory default when there is none.
 *
 * Two distinct misses to tolerate, because the namespace is shared with the
 * saved voice: nvs_open fails while nothing at all has been written, and
 * nvs_get_u8 returns NOT_FOUND once the voice exists but the volume does not.
 * Both are ordinary first-run states, not errors.
 */
static int volume_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return volume_clamp(CONFIG_AUDIO_OUT_VOLUME);
    }

    uint8_t saved = 0;
    esp_err_t err = nvs_get_u8(h, NVS_KEY_VOLUME, &saved);
    nvs_close(h);

    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "reading saved volume failed: %s", esp_err_to_name(err));
        }
        return volume_clamp(CONFIG_AUDIO_OUT_VOLUME);
    }
    s_volume_from_nvs = true;
    return volume_clamp((int)saved);
}

static void volume_save(int level)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_VOLUME, (uint8_t)level);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        /* Same policy as the saved voice: the session keeps the new level
         * either way, only the next boot loses it. */
        ESP_LOGW(TAG, "could not persist volume: %s", esp_err_to_name(err));
    }
}

static int vad_peak_for(int gain_db)
{
#if CONFIG_AEC_UPLINK_VAD
    return (int)lroundf((float)CONFIG_AEC_UPLINK_VAD_PEAK *
                        powf(10.0f, (float)(gain_db - CONFIG_MIC_IN_GAIN) / 20.0f));
#else
    (void)gain_db;
    return 0;
#endif
}

/* The saved gain when the tool is built in, else the Kconfig one. A saved value
 * is ignored without the tool, so turning it off always means the default. */
static int mic_gain_load(void)
{
#if CONFIG_MIC_GAIN_TOOL
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t saved = 0;
        const esp_err_t err = nvs_get_u8(h, NVS_KEY_MICGAIN, &saved);
        nvs_close(h);
        if (err == ESP_OK && saved >= MIC_GAIN_MIN_DB && saved <= MIC_GAIN_MAX_DB) {
            return saved;
        }
    }
#endif
    return CONFIG_MIC_IN_GAIN;
}

/* Capture task only (and init, before it exists). */
static void mic_gain_apply(int gain_db)
{
    esp_codec_dev_set_in_gain(s_mic, (float)gain_db);
#if CONFIG_AEC_ENABLE
    esp_codec_dev_set_in_channel_gain(s_mic, AEC_REF_INPUT_MASK, (float)CONFIG_AEC_REF_GAIN_DB);
#endif
    s_mic_gain = gain_db;
#if CONFIG_AEC_UPLINK_VAD
    s_vad_peak = vad_peak_for(gain_db);
#endif
}

int audio_io_set_mic_gain_live(int requested_db)
{
    /* The ES7210's PGA steps in 3 dB to 30 (es7210.c get_db()), so round to a
     * step. Below 6 a voice is lost; 30 already made the device hear itself. */
    int g = ((requested_db + 1) / 3) * 3;
    if (g < MIC_GAIN_MIN_DB) g = MIC_GAIN_MIN_DB;
    if (g > MIC_GAIN_MAX_DB) g = MIC_GAIN_MAX_DB;
    if (g != s_mic_gain_want) {
        s_mic_gain_want = g;
        s_mic_gain_dirty = true;
    }
    return g;
}

int audio_io_set_mic_gain(int requested_db)
{
    const int g = audio_io_set_mic_gain_live(requested_db);
    mic_gain_save(g);
    return g;
}

/* Blocking: a flash write. Never from the LVGL or audio tasks. */
static void mic_gain_save(int g)
{
    s_mic_gain_dirty = false;
#if CONFIG_MIC_GAIN_TOOL
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY_MICGAIN, (uint8_t)g);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not persist mic gain: %s", esp_err_to_name(err));
    }
#else
    (void)g;
#endif
}

/* What the capture task has been asked for, which a control showing the level
 * wants: the applied value lags it by up to one block. */
int audio_io_get_mic_gain(void)
{
    return s_mic_gain_want;
}

int audio_io_get_vad_peak(void)
{
#if CONFIG_AEC_UPLINK_VAD
    return s_vad_peak;
#else
    return 0;
#endif
}

int audio_io_get_volume(void)
{
    return s_volume;
}

/*
 * The register write without the flash write, for a control pressed several
 * times in a row: each press is heard at once, and audio_io_settings_persist()
 * saves the level where it came to rest, once, from a task that may block.
 */
int audio_io_set_volume_live(int requested)
{
    int level = volume_clamp(requested);
    if (level == s_volume) {
        return s_volume;   /* already at the stop; no register write */
    }

    int err = esp_codec_dev_set_out_vol(s_spk, level);
    if (err != ESP_CODEC_DEV_OK) {
        /* Nothing was stored on the codec side either, so do not persist. */
        ESP_LOGW(TAG, "volume change rejected: %d", err);
        return s_volume;
    }

    /*
     * Every volume change lands here -- the agent's tools, the touch controls,
     * the panel's speaker test -- so this is the one place a change that
     * crosses CONFIG_AEC_FULL_DUPLEX_MAX_VOLUME can be seen. The microphone
     * follows on its own; the prompt needs telling.
     */
    const bool was_full = audio_io_full_duplex();
    s_volume = level;
    s_volume_dirty = true;
    ESP_LOGI(TAG, "volume %d", level);
    const bool full = audio_io_full_duplex();
    if (full != was_full) {
        ESP_LOGI(TAG, "EVT duplex %s (%s)", full ? "full" : "half", duplex_reason());
        const audio_io_duplex_cb_t cb = s_duplex_cb;
        if (cb != NULL) {
            cb(full);
        }
    }
    return level;
}

int audio_io_set_volume(int requested)
{
    const int before = s_volume;
    const int level = audio_io_set_volume_live(requested);
    if (level != before) {
        s_volume_dirty = false;
        volume_save(level);
    }
    return level;
}

void audio_io_settings_persist(void)
{
    const bool vol = s_volume_dirty, mic = s_mic_gain_dirty;
    if (vol) {
        s_volume_dirty = false;
        volume_save(s_volume);
    }
    if (mic) {
        mic_gain_save(s_mic_gain_want);
    }
    if (vol || mic) {
        ESP_LOGI(TAG, "EVT settings saved%s%s", vol ? " volume" : "", mic ? " micgain" : "");
    }
}

int audio_io_adjust_volume(int delta)
{
    return audio_io_set_volume(s_volume + delta);
}

esp_err_t audio_io_init(int sample_rate)
{
    /*
     * Let the BSP do the I2S bring-up. Its speaker/microphone init calls
     * bsp_i2c_init() + bsp_audio_init() itself, but only behind an
     * `if (i2s_data_if == NULL)` guard -- so calling bsp_audio_init() ourselves
     * first makes that guard false and I2C never comes up, leaving the codec
     * control interface built on a NULL bus handle:
     *
     *   assert failed: bsp_audio_codec_speaker_init ...:225 (i2c_ctrl_if)
     *
     * The sample rate does not need a custom i2s_std_config anyway --
     * esp_codec_dev_open() below sets the clock, overriding the BSP's 22050 Hz
     * default. This is the order spec_analyzer_radial's bsp_extra uses.
     */
#if CONFIG_AEC_ENABLE
    /*
     * NOT THE BSP, and audio_codecs.h has the full reason. In short: the
     * canceller needs the hardware echo-reference lane, which is ES7210 MIC3;
     * bsp_audio_codec_microphone_init() leaves `mic_selected` at 0 so the driver
     * defaults to MIC1|MIC2 and MIC3 is never powered or clocked out. The BSP
     * also keeps its i2s_data_if file-static with no accessor, so there is no way
     * to reach MIC3 through it. audio_codecs_init_tdm() is the BSP's own bring-up
     * with that one field changed.
     *
     * It calls bsp_i2c_init() itself, first, for the same reason the BSP does.
     */
    esp_err_t codec_err = audio_codecs_init_tdm(&s_spk, &s_mic);
    if (codec_err != ESP_OK) {
        ESP_LOGE(TAG, "TDM codec init failed: %s", esp_err_to_name(codec_err));
        return codec_err;
    }
#else
    s_spk = bsp_audio_codec_speaker_init();
    if (s_spk == NULL) {
        ESP_LOGE(TAG, "speaker (ES8311) init failed");
        return ESP_FAIL;
    }

    s_mic = bsp_audio_codec_microphone_init();
    if (s_mic == NULL) {
        ESP_LOGE(TAG, "microphone (ES7210) init failed");
        return ESP_FAIL;
    }
#endif

    s_rate = sample_rate;

    /* One sample_info for both: they share the I2S clock. Kept at file scope so
     * the capture task can reopen the microphone with exactly this format. */
    s_fs = (esp_codec_dev_sample_info_t){
        .sample_rate     = sample_rate,
        .channel         = CODEC_CHANNELS,
        .bits_per_sample = CODEC_BITS,
    };
    esp_codec_dev_sample_info_t fs = s_fs;

    /*
     * Replace the stock volume curve, always -- not just when adding gain.
     *
     * esp_codec_dev maps 0-100 onto -50..0 dB, and on this speaker everything
     * below roughly -15 dB is inaudible, so sixty of the hundred steps did
     * nothing at all: 20-60 were silent, and the whole usable range was
     * squeezed into 70-100. Measured, not assumed.
     *
     * The replacement spans AUDIO_OUT_RANGE_DB below the top instead, so the
     * full travel lands inside the audible part. The range is expressed
     * relative to the top rather than as an absolute floor, so raising
     * AUDIO_OUT_EXTRA_GAIN_DB shifts the whole scale up and keeps the same
     * amount of travel.
     *
     * Note volume 0 is special-cased to -96 dB inside esp_codec_dev regardless
     * of this curve, which is one reason the runtime floor is VOLUME_MIN.
     */
    esp_codec_dev_vol_map_t vol_map[2] = {
        { .vol = 0,   .db_value = (float)(CONFIG_AUDIO_OUT_EXTRA_GAIN_DB -
                                          CONFIG_AUDIO_OUT_RANGE_DB) },
        { .vol = 100, .db_value = (float)CONFIG_AUDIO_OUT_EXTRA_GAIN_DB },
    };
    esp_codec_dev_vol_curve_t curve = { .vol_map = vol_map, .count = 2 };
    int vol_err = esp_codec_dev_set_vol_curve(s_spk, &curve);
    if (vol_err != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "volume curve rejected: %d", vol_err);
    }

    /*
     * Both of these must follow the codec _init() calls above, not precede
     * them: esp_codec_dev_set_out_vol() checks that the codec is open and
     * returns without storing anything if it is not. es8311_codec_new() opens
     * it, so by here it is.
     */
    /* Resolved here rather than in a separate init step, because the codec has
     * to exist before a level can be applied at all. */
    s_volume = volume_load();
    esp_codec_dev_set_out_vol(s_spk, s_volume);
    s_mic_gain = s_mic_gain_want = mic_gain_load();
#if CONFIG_AEC_UPLINK_VAD
    s_vad_peak = vad_peak_for(s_mic_gain);
#endif
    esp_codec_dev_set_in_gain(s_mic, (float)s_mic_gain);

    int err = esp_codec_dev_open(s_spk, &fs);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "speaker open failed: %d", err);
        return ESP_FAIL;
    }
    err = esp_codec_dev_open(s_mic, &fs);
    if (err != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "microphone open failed: %d", err);
        return ESP_FAIL;
    }
#if CONFIG_AEC_ENABLE
    /*
     * AFTER THE OPEN, AND THAT IS THE WHOLE POINT.
     *
     * esp_codec_dev_set_in_gain() above is device-wide: es7210_set_gain() fans
     * out to _es7210_set_channel_gain(codec, 0xF, db), all four inputs, so the
     * echo reference gets CONFIG_MIC_IN_GAIN too. It is a line-level tap of the
     * ES8311's own output and wants far less -- at 24 dB it has under 8 dB of
     * headroom left, and a clipped reference is a nonlinearity in the one signal
     * a canceller needs clean. But 0 dB is the opposite mistake -- 181 peak,
     * -45 dBFS -- so the value is CONFIG_AEC_REF_GAIN_DB.
     *
     * Setting it BEFORE the open silently does nothing. esp_codec_dev_open()
     * ends in _update_codec_setting(), which replays the stored device-wide
     * mic_gain over every channel -- so the per-channel value is overwritten
     * before a single frame is read, and both calls still return OK because
     * es7210's vtable never assigns .is_open so nothing rejects them. Measured:
     * the reference lane read 13,541 peak when it should read about 850.
     *
     * The mask indexes the ES7210's INPUTS, where the reference is MIC3 (bit 2).
     * That is NOT its position in the captured frame, which is lane 0. Confusing
     * the two silently attenuates a microphone instead.
     *
     * The capture task's park/resume path reapplies MIC_IN_GAIN and reopens the
     * microphone, so it has to reapply this too -- see there.
     */
    int ref_gain_err = esp_codec_dev_set_in_channel_gain(s_mic, AEC_REF_INPUT_MASK,
                                                         (float)CONFIG_AEC_REF_GAIN_DB);
    if (ref_gain_err != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "could not set reference lane gain: %d", ref_gain_err);
    }

    {
        aec_config_t acfg = {
            .mic_num       = 1,
            .ref_num       = 1,
            .out_num       = 1,
            .filter_length = 4,
            .sample_rate   = 16000,
            .caps          = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
            .mode          = AEC_MODE_FD_LOW_COST,
            .nlp_level     = CONFIG_AEC_NLP_LEVEL,
        };
#if CONFIG_AEC_BENCH_FAIL
        /* Bench only, see the Kconfig help: take the refusal path on purpose. */
        (void)acfg;
        s_aec = NULL;
        ESP_LOGW(TAG, "CONFIG_AEC_BENCH_FAIL: not creating the canceller");
#else
        s_aec = aec_create_from_config(&acfg);
#endif
        if (s_aec == NULL) {
            /* Not fatal: a device that still talks is better than one that does
             * not boot. capture_task's aec_on test keeps it from dereferencing
             * this, and audio_io_full_duplex() going false is what closes the
             * microphone during playback -- before that, a failure here left it
             * open and uncancelled while the prompt promised full duplex. */
            ESP_LOGE(TAG, "AEC create failed -- running WITHOUT cancellation");
        } else {
            s_aec_chunk = aec_get_chunksize(s_aec);
            s_aec_ref = heap_caps_aligned_alloc(16, CAPTURE_FRAMES * sizeof(int16_t),
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            s_aec_out = heap_caps_aligned_alloc(16, CAPTURE_FRAMES * sizeof(int16_t),
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (s_aec_ref == NULL || s_aec_out == NULL ||
                s_aec_chunk <= 0 || (CAPTURE_FRAMES % s_aec_chunk) != 0) {
                /* The divisor is checked against what the library REPORTS rather
                 * than against the 512 it is expected to report: a partial frame
                 * handed to aec_process() is a frame of silence to the adaptive
                 * filter, and that failure is silent at every other layer. */
                ESP_LOGE(TAG, "AEC unusable (chunk=%d, frames=%d) -- disabling",
                         s_aec_chunk, CAPTURE_FRAMES);
                aec_destroy(s_aec);
                s_aec = NULL;
                free(s_aec_ref); free(s_aec_out);
                s_aec_ref = NULL; s_aec_out = NULL;
            } else {
                ESP_LOGI(TAG, "AEC: FD_LOW_COST, chunk=%d, %d per capture block, "
                         "nlp=%d, gate=%s", s_aec_chunk, CAPTURE_FRAMES / s_aec_chunk,
                         (int)CONFIG_AEC_NLP_LEVEL, AEC_GATE_DESC);
            }
        }
    }
#endif

    /* Once at boot, in every build: what capture_task and every session's
     * prompt will follow, and why. A volume change that flips it logs again
     * from audio_io_set_volume_live(). */
    ESP_LOGI(TAG, "EVT duplex %s (%s)", audio_io_full_duplex() ? "full" : "half",
             duplex_reason());

#if CONFIG_MIC_NS_ENABLE
    {
        {
            /*
             * The two staging buffers are NOT the same size, and the earlier
             * version of this that assumed they were overran the output by
             * 1.4 kB and took out the neighbouring task's stack.
             *
             * Input needs one block plus the carry: < NS_CHUNK held over.
             *
             * Output needs TWO blocks plus a chunk. The priming block produces
             * 960 samples and cannot drain (960 < 1024), so the next block
             * starts with 960 already banked and adds up to another 1024+160 on
             * top before it gets to drain anything. Worst case is therefore
             * (CAPTURE_FRAMES - 1) + CAPTURE_FRAMES + NS_CHUNK.
             */
            const size_t in_stage  = (CAPTURE_FRAMES + NS_CHUNK) * sizeof(int16_t);
            const size_t out_stage = (2 * CAPTURE_FRAMES + 2 * NS_CHUNK) * sizeof(int16_t);
            s_ns_out_cap = 2 * CAPTURE_FRAMES + 2 * NS_CHUNK;
            s_ns = ns_pro_create(NS_CHUNK * 1000 / 16000, CONFIG_MIC_NS_ESPSR_MODE,
                                 16000);
            s_ns_in = heap_caps_aligned_alloc(16, in_stage,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            s_ns_out = heap_caps_aligned_alloc(16, out_stage,
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (s_ns == NULL || s_ns_in == NULL || s_ns_out == NULL) {
                ESP_LOGE(TAG, "esp-sr NS init failed -- running WITHOUT it");
                if (s_ns != NULL) { ns_destroy(s_ns); s_ns = NULL; }
                free(s_ns_in); free(s_ns_out);
                s_ns_in = NULL; s_ns_out = NULL;
            } else {
                s_ns_on = true;
                s_ns_run = ns_load();
                ESP_LOGI(TAG, "NS: esp-sr ns_pro, frame=%d, mode=%d, %u B "
                         "internal staging (frame does not divide the %d-sample "
                         "block)", NS_CHUNK, (int)CONFIG_MIC_NS_ESPSR_MODE,
                         (unsigned)(in_stage + out_stage), CAPTURE_FRAMES);
                ESP_LOGI(TAG, "NS: %s at boot (BOOT double-click toggles)",
                         s_ns_run ? "RUNNING" : "idle");
            }
        }
    }
#endif

    /* Both stay open for the session; reopening per turn clicks. */

    s_ring = xStreamBufferCreateWithCaps(RING_BYTES, 1, MALLOC_CAP_SPIRAM);
    if (s_ring == NULL) {
        ESP_LOGE(TAG, "no PSRAM for the %d byte playback buffer", RING_BYTES);
        return ESP_ERR_NO_MEM;
    }

    /* Core 1, to keep codec work off the core running the Wi-Fi stack. */
    /* Before capture can start; a no-op unless CONFIG_AUDIO_RECORD. */
    audio_rec_init(CAPTURE_FRAMES);

    /* Before either audio task: they share it from their first open. */
    s_codec_lock = xSemaphoreCreateMutex();
    if (s_codec_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(playback_task, "audio_play", 4096, NULL, 6, &s_play_task, 1) !=
        pdPASS) {
        return ESP_FAIL;
    }

    /* The dB figure is what we asked the curve for; the ES8311 then adds ~3.6 dB
     * of hw_gain compensation on top, so what you hear is a little above it. */
    int floor_db = CONFIG_AUDIO_OUT_EXTRA_GAIN_DB - CONFIG_AUDIO_OUT_RANGE_DB;
    int asked_db = floor_db + s_volume * CONFIG_AUDIO_OUT_RANGE_DB / 100;
    ESP_LOGI(TAG, "codecs open: %d Hz, %d-bit, %d ch | volume %d%s = %d dB "
                  "(range %d dB, gain +%d dB), mic gain %d dB",
             sample_rate, CODEC_BITS, CODEC_CHANNELS, s_volume,
             s_volume_from_nvs ? " (saved)" : " (default)", asked_db,
             CONFIG_AUDIO_OUT_RANGE_DB, CONFIG_AUDIO_OUT_EXTRA_GAIN_DB, s_mic_gain);
    return ESP_OK;
}

esp_err_t audio_io_capture_start(audio_io_capture_sink_t sink)
{
    if (s_mic == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Refused rather than ignored, the same way dg_agent_init() and
     * session_ctl_start() refuse a second call: silently creating a second
     * producer is the kind of fault that shows up as corrupted audio levels
     * somewhere else entirely. */
    if (s_capture_task != NULL) {
        ESP_LOGE(TAG, "capture already started");
        return ESP_ERR_INVALID_STATE;
    }
    s_sink = sink;

    /* Priority above playback: a missed read is lost audio, a late write is
     * only a small gap the ring buffer absorbs. */
    if (xTaskCreatePinnedToCore(capture_task, "audio_cap", 4096, NULL, 7,
                                &s_capture_task, 1) != pdPASS) {
        s_capture_task = NULL;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "capture started: %d frame chunks (%d ms)",
             CAPTURE_FRAMES, CAPTURE_FRAMES * 1000 / s_rate);
    return ESP_OK;
}

esp_err_t audio_io_play(const uint8_t *pcm, size_t len)
{
    if (s_ring == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Ahead of the mute check, not inside it: the gap has to be honoured even
     * when NOTHING arrives while muted, which is precisely the case that bites.
     * Tap late in a turn, get no further chunks to clear the carry on, and the
     * stale byte lands on the next turn instead.
     */
    if (s_play_gap) {
        s_play_gap = false;
        s_in_carry_valid = false;
    }

    if (s_play_muted) {
        /*
         * Interrupted turn: drop the rest of it. Deliberately does NOT stamp the
         * queue clock, so audio_io_playback_active() is allowed to fall -- the
         * speaker IS silent, and the display must stop radiating at it.
         *
         * The microphone stays OPEN through all of this, deliberately. The mute
         * is released by the user speaking again -- see main.c -- so gating the
         * mic on it would make the device deaf to its own release condition.
         */
        return ESP_OK;
    }

    s_play_queue_ms = now_ms();

    /* Stitch the previous frame's orphaned byte onto this one. */
    uint8_t head[2];
    size_t head_len = 0;
    if (s_in_carry_valid && len > 0) {
        head[0] = s_in_carry;
        head[1] = pcm[0];
        head_len = sizeof(head);
        pcm++;
        len--;
        s_in_carry_valid = false;
    }

    size_t body = len & ~(size_t)1;
    if (len & 1) {
        s_in_carry = pcm[body];
        s_in_carry_valid = true;
    }
    if (head_len == 0 && body == 0) {
        return ESP_OK;
    }

    /*
     * Zero timeout: this runs on the WebSocket task, which must keep draining
     * the socket -- blocking here would stall the session. Space is measured
     * first and rounded down to a whole sample so that a full buffer costs a
     * click, not a permanently misaligned stream.
     */
    size_t space = xStreamBufferSpacesAvailable(s_ring) & ~(size_t)1;
    size_t sent = 0;
    size_t dropped = 0;

    if (head_len > 0) {
        if (space >= head_len) {
            sent += xStreamBufferSend(s_ring, head, head_len, 0);
            space -= head_len;
        } else {
            dropped += head_len;
        }
    }
    if (body > 0) {
        size_t to_send = (body < space) ? body : space;
        if (to_send > 0) {
            sent += xStreamBufferSend(s_ring, pcm, to_send, 0);
        }
        dropped += body - to_send;
    }

    s_played += sent;
    if (dropped > 0) {
        s_dropped += dropped;
        /* Rate-limited: a full buffer usually means many frames in a row. */
        static int64_t next_warn_us;
        int64_t now = esp_timer_get_time();
        if (now >= next_warn_us) {
            next_warn_us = now + 1000000;
            ESP_LOGW(TAG, "playback buffer full, dropped %u B (total %" PRIu32 ")",
                     (unsigned)dropped, s_dropped);
        }
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void audio_io_set_playback_tap(audio_io_tap_t tap)
{
    s_play_tap = tap;
}

void audio_io_set_capture_tap(audio_io_tap_t tap)
{
    s_cap_tap = tap;
}

void audio_io_flush(void)
{
    /*
     * Not xStreamBufferReset(): that fails outright while a task is blocked
     * reading, which the drain task normally is -- so the old code silently did
     * nothing. Ask the reader to drain instead; it checks every DRAIN_WAIT_MS.
     */
    if (s_ring != NULL) {
        s_flush_pending = true;
        /* The drain task drops its own carry; this is the producer's half, which
         * audio_io_reset() used to be the only thing that cleared -- and its sole
         * caller is a deliberate session stop, so an auto-reconnect never reached
         * it. */
        s_play_gap = true;
    }
}

void audio_io_note_stream_gap(void)
{
    /* Same flag the flush and the mute raise; audio_io_play() consumes it before
     * the stitch. Safe from any task -- one bool store, and the producer is the
     * only reader. */
    s_play_gap = true;
}

void audio_io_chime_start(void)
{
    s_chime_on = true;
    /* Out of a deep-idle wait now, not up to a second from now: the chime is
     * the alarm, and the speaker has to reopen first. */
    poke(s_play_task);
}

void audio_io_chime_stop(void)
{
    s_chime_on = false;
}

void audio_io_tone(unsigned hz, unsigned ms)
{
    static uint32_t seq;   /* one caller, the LVGL task */
    seq = (seq + 1) & 0xFF;
    if (seq == 0) {
        seq = 1;   /* 0 is the drain task's "none seen yet" */
    }
    hz = hz > TONE_FIELD ? TONE_FIELD : hz;
    ms = ms > TONE_FIELD ? TONE_FIELD : ms;
    s_tone_req = (seq << TONE_SEQ_SHIFT) | ((uint32_t)ms << TONE_MS_SHIFT) | hz;
    poke(s_play_task);
}

#if CONFIG_POWER_STATE_WALK
void audio_io_bench_speaker(bool on)
{
    /* BENCH AID: the ES8311 and its amplifier (the PA pin, switched by the
     * codec driver on enable and close) off and back on, so the power walk can
     * price them. Nothing may play meanwhile -- the walk runs stopped. */
    if (on) {
        esp_codec_dev_sample_info_t fs = s_fs;
        int err = esp_codec_dev_open(s_spk, &fs);
        esp_codec_dev_set_out_vol(s_spk, s_volume);
        ESP_LOGI(TAG, "EVT bench speaker on (%d)", err);
    } else {
        esp_codec_dev_close(s_spk);
        ESP_LOGI(TAG, "EVT bench speaker off");
    }
}
#endif

void audio_io_uplink_hold(audio_io_hold_t who, bool hold)
{
    const uint32_t was = hold ? __atomic_fetch_or(&s_uplink_hold, (uint32_t)who, __ATOMIC_SEQ_CST)
                              : __atomic_fetch_and(&s_uplink_hold, ~(uint32_t)who, __ATOMIC_SEQ_CST);
    if (((was & (uint32_t)who) != 0) != hold) {
        ESP_LOGI(TAG, "EVT uplink hold %s %s", who == AUDIO_HOLD_ALARM ? "alarm" : "echo",
                 hold ? "on" : "off");
    }
}

void audio_io_mute_playback(bool muted)
{
    /*
     * Scoped by the caller, never latched here. main.c releases it when the user
     * speaks again, with a long backstop for a tap that is never followed by
     * speech -- left set forever, the agent would simply stop being audible.
     */
    s_play_muted = muted;
    if (muted) {
        s_play_gap = true;
    }
}

void audio_io_capture_set_enabled(bool enabled)
{
    s_capture_enabled = enabled;
    audio_rec_capture(enabled);
}

void audio_io_capture_set_monitor(bool monitor)
{
    s_monitor = monitor;
}

void audio_io_reset(void)
{
    /* Safe only because the caller has already stopped the WebSocket task, which
     * is the sole writer of the carry. */
    s_in_carry_valid = false;
    s_in_carry = 0;
    s_play_gap = false;
    s_play_muted = false;
    s_played = 0;
    s_dropped = 0;
    s_captured = 0;
}

bool audio_io_playback_active(void)
{
    if (s_ring == NULL) {
        return false;
    }
    if (xStreamBufferBytesAvailable(s_ring) > 0) {
        return true;
    }
    /* Nothing has ever played: both stamps are still 0, and `now - 0` is small
     * for the first PLAYBACK_TAIL_MS after boot -- which would claim playback is
     * active before a single sample has been queued. */
    if (s_play_write_ms == 0 && s_play_queue_ms == 0) {
        return false;
    }
    /* Elapsed per stamp, smaller wins -- see the declarations. */
    uint32_t now = now_ms();
    uint32_t since_write = now - s_play_write_ms;
    uint32_t since_queue = now - s_play_queue_ms;
    uint32_t since = (since_write < since_queue) ? since_write : since_queue;
    return since < PLAYBACK_TAIL_MS;
}

uint32_t audio_io_uplink_suppressed(void)
{
#if CONFIG_AEC_UPLINK_VAD
    return s_vad_suppressed;
#else
    return 0;
#endif
}

void audio_io_stats(uint32_t *played, uint32_t *dropped, uint32_t *captured)
{
    if (played)   *played = s_played;
    if (dropped)  *dropped = s_dropped;
    if (captured) *captured = s_captured;
}
