/*
 * Host checks for main/mulaw.h; run by host/mulaw.sh.
 *
 * Every 16-bit input goes through the encoder and back through the standard
 * G.711 decoder. Inside the clip the result must land within half a
 * quantization step of the input, and the decoded value must never go down as
 * the input goes up.
 *
 *   ./build/mulaw_test --dump   writes all 65,536 codes to stdout, in input
 *                               order from -32768, for comparing with another
 *                               encoder (host/mulaw.sh does, with Python's)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mulaw.h"

static int failures;

static void check(const char *what, int ok)
{
    printf("%-58s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) {
        failures++;
    }
}

/* The standard decoder: the midpoint of the code's quantization interval. */
static int decode(uint8_t u)
{
    u = (uint8_t)~u;
    const int exp = (u >> 4) & 7;
    const int s = ((((u & 0x0F) << 3) + 0x84) << exp) - 0x84;
    return (u & 0x80) ? -s : s;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--dump") == 0) {
        for (int x = -32768; x <= 32767; x++) {
            putchar(mulaw_from_linear((int16_t)x));
        }
        return 0;
    }

    check("silence encodes as 0xFF", mulaw_from_linear(0) == 0xFF);
    check("full scale encodes as 0x80", mulaw_from_linear(32767) == 0x80);
    check("negative full scale encodes as 0x00", mulaw_from_linear(-32768) == 0x00);

    int within = 1, monotonic = 1, prev = decode(mulaw_from_linear(-32768));
    for (int x = -32768; x <= 32767; x++) {
        const uint8_t u = mulaw_from_linear((int16_t)x);
        const int y = decode(u);
        /* Half a step of the code's own segment; outside the clip the error
         * is the clip's, not the encoder's. */
        const int half = 1 << ((((uint8_t)~u >> 4) & 7) + 2);
        if (x >= -32635 && x <= 32635 && abs(y - x) > half) {
            if (within) {
                printf("  %d -> 0x%02X -> %d, off by more than %d\n", x, u, y, half);
            }
            within = 0;
        }
        if (y < prev) {
            if (monotonic) {
                printf("  %d -> %d after %d\n", x, y, prev);
            }
            monotonic = 0;
        }
        prev = y;
    }
    check("every input decodes within half a step", within);
    check("decoded level never falls as the input rises", monotonic);

    int16_t pcm[1024];
    uint8_t block[1024];
    for (int i = 0; i < 1024; i++) {
        pcm[i] = (int16_t)(i * 64 - 32768);
    }
    mulaw_encode(block, pcm, 1024);
    int same = 1;
    for (int i = 0; i < 1024; i++) {
        same &= block[i] == mulaw_from_linear(pcm[i]);
    }
    check("a capture block encodes sample by sample", same);

    printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
