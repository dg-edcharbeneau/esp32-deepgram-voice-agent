/*
 * G.711 mu-law encoding for the uplink (CONFIG_AUDIO_UPLINK_MULAW).
 *
 * Header-only so host/mulaw.sh can check it on a laptop against every 16-bit
 * input. The arithmetic is the classic 16-bit form -- bias by 0x84, clip at
 * 32635, segment from the top set bit, four mantissa bits, invert -- and the
 * same as host/agent_probe.py's ulaw(), the encoder Flux was first heard
 * through: six clean questions transcribed word for word, as with linear16.
 *
 * Why mu-law at all: it halves the uplink (16 kB/s at 16 kHz against 32), and
 * the Voice Agent API takes no other compressed input. Its Settings refuse
 * opus, ogg-opus, flac and amr-wb (UNPARSABLE_CLIENT_MESSAGE, 2026-12-01).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* One sample. Silence is 0xFF, full scale 0x80, negative full scale 0x00. */
static inline uint8_t mulaw_from_linear(int16_t pcm)
{
    int32_t s = pcm;
    uint8_t sign = 0;
    if (s < 0) {
        s = -s;
        sign = 0x80;
    }
    if (s > 32635) {
        s = 32635;
    }
    s += 0x84;
    /* The bias puts the top bit between 7 and 14, so this is 0..7. */
    const int exp = (31 - __builtin_clz((unsigned)s)) - 7;
    const uint8_t mant = (uint8_t)((s >> (exp + 3)) & 0x0F);
    return (uint8_t)~(sign | (exp << 4) | mant);
}

/* n samples to n bytes. dst and src must not overlap. */
static inline void mulaw_encode(uint8_t *dst, const int16_t *src, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        dst[i] = mulaw_from_linear(src[i]);
    }
}
