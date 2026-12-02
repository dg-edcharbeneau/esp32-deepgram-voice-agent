#!/bin/sh
# Check main/mulaw.h, the uplink's G.711 mu-law encoder, on a laptop: every
# 16-bit input decodes within half a quantization step, and the codes match
# host/agent_probe.py's ulaw() -- the encoder Flux was first heard through --
# byte for byte, when python3 is there to compare with.
#
#   ./mulaw.sh
set -e
cd "$(dirname "$0")"

mkdir -p build
cc -O2 -std=gnu11 -Wall -Wextra -I../main -o build/mulaw_test mulaw_test.c
./build/mulaw_test

if command -v python3 > /dev/null; then
    ./build/mulaw_test --dump > build/mulaw_c.bin
    python3 - build/mulaw_c.bin <<'EOF'
import sys
sys.path.insert(0, ".")
try:
    from agent_probe import ulaw
except ImportError as e:     # agent_probe.py needs websockets; CI has none
    print(f"{'comparison with agent_probe.py ulaw()':<58} skipped ({e.name} missing)")
    sys.exit(0)
c = open(sys.argv[1], "rb").read()
py = bytes(ulaw(x) for x in range(-32768, 32768))
bad = [i - 32768 for i in range(65536) if c[i] != py[i]]
print(f"{'matches agent_probe.py ulaw() on all 65,536 inputs':<58} "
      f"{'ok' if not bad else 'FAILED, first at ' + str(bad[0])}")
sys.exit(1 if bad else 0)
EOF
fi
