#!/usr/bin/env python3
"""Turn a CONFIG_AUDIO_RECORD dump in a serial log back into audio.

    host/rec2wav.py capture.log [out.wav]

Writes a 16 kHz WAV with one channel per recorded lane, in this order:
  1 raw   the microphone before echo cancellation
  2 sent  exactly what was sent to Deepgram (silence where the uplink VAD held
          a block back)
  3 ref   the echo-reference lane                     } only with
  4 aec   the microphone after the canceller, before  } CONFIG_AUDIO_RECORD_AEC
          the denoiser and the uplink gate            }
and prints a per-second timeline aligned to the server's "seconds into call",
which counts from Deepgram's Welcome.

Takes the LAST complete recording in the log. Lines are numbered on the device,
so a block lost on the serial link is reported rather than silently closing up
the timeline: it is written as silence in every channel. Two-lane captures from
before CONFIG_AUDIO_RECORD_AEC existed still parse.

host/erle.py imports parse() from here.
"""
import base64
import re
import struct
import sys
import wave

FLAG_PLAYBACK = 0x01
FLAG_SENT = 0x02
LANE_NAMES = ("raw", "sent", "ref", "aec")


class Recording:
    """One recording: its header, and per block the lanes as raw bytes."""

    def __init__(self, rid, blocks, frames, rate, start_us, welcome_us, lanes):
        self.rid, self.blocks, self.frames, self.rate = rid, blocks, frames, rate
        self.start_us, self.welcome_us, self.lanes = start_us, welcome_us, lanes
        self.data = {}    # block number -> tuple of `lanes` byte strings
        self.flags = {}   # block number -> FLAG_* bits

    @property
    def block_s(self):
        return self.frames / self.rate

    @property
    def offset_s(self):
        """Where recording t=0 falls, in seconds into the call (after Welcome)."""
        return (self.start_us - self.welcome_us) / 1e6 if self.welcome_us > 0 else 0.0

    def samples(self, block, lane):
        """One lane of one block as a tuple of ints; silence for a lost block."""
        bufs = self.data.get(block)
        if bufs is None:
            return (0,) * self.frames
        return struct.unpack(f"<{self.frames}h", bufs[lane])


def parse(path):
    """The last complete recording in a serial log."""
    text = open(path, "rb").read().decode("latin-1").replace("\r", "")

    begin = None
    for m in re.finditer(r"REC begin rid=(\S+) blocks=(\d+) frames=(\d+) rate=(\d+) "
                         r"start_us=(-?\d+) welcome_us=(-?\d+)(?: lanes=(\d+))?", text):
        begin = m
    if begin is None:
        sys.exit("no 'REC begin' in that log")
    rec = Recording(begin.group(1), int(begin.group(2)), int(begin.group(3)),
                    int(begin.group(4)), int(begin.group(5)), int(begin.group(6)),
                    int(begin.group(7) or 2))
    body = text[begin.end():]
    end = body.find("REC end")
    if end < 0:
        print("warning: no 'REC end' -- the capture stopped mid-dump", file=sys.stderr)
    else:
        body = body[:end]

    nbytes = rec.frames * 2
    for m in re.finditer(r"^REC (\d+) (\d+) (.+)$", body, re.M):
        fields = m.group(3).split()
        if len(fields) != rec.lanes:
            continue
        try:
            bufs = tuple(base64.b64decode(f, validate=True) for f in fields)
        except Exception:
            continue
        if any(len(b) != nbytes for b in bufs):
            continue
        i = int(m.group(1))
        rec.data[i], rec.flags[i] = bufs, int(m.group(2))
    return rec


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    rec = parse(sys.argv[1])

    missing = [i for i in range(rec.blocks) if i not in rec.data]
    out = sys.argv[2] if len(sys.argv) > 2 else f"rec-{rec.rid}.wav"
    with wave.open(out, "wb") as w:
        w.setnchannels(rec.lanes)
        w.setsampwidth(2)
        w.setframerate(rec.rate)
        frames_out = bytearray()
        for i in range(rec.blocks):
            lanes = [rec.samples(i, lane) for lane in range(rec.lanes)]
            for s in zip(*lanes):
                frames_out += struct.pack(f"<{rec.lanes}h", *s)
        w.writeframes(bytes(frames_out))

    names = ", ".join(f"{n + 1} {LANE_NAMES[n]}" for n in range(rec.lanes))
    print(f"request_id   {rec.rid}")
    print(f"wrote        {out}  ({rec.blocks * rec.block_s:.1f} s; channels {names})")
    print(f"alignment    recording t=0 is {rec.offset_s:+.2f} s into the call (after Welcome)")
    if missing:
        print(f"warning      {len(missing)} block(s) lost on the serial link, written as silence")

    def peak(i, lane):
        return max(abs(s) for s in rec.samples(i, lane))

    extra = "  ref peak  aec peak" if rec.lanes == 4 else ""
    print(f"\n  call s   playback  sent/blocks  raw peak  sent peak{extra}")
    per = int(round(1 / rec.block_s))
    for start in range(0, rec.blocks, per):
        idx = [i for i in range(start, min(start + per, rec.blocks)) if i in rec.data]
        if not idx:
            continue
        pb = sum(1 for i in idx if rec.flags[i] & FLAG_PLAYBACK)
        sn = sum(1 for i in idx if rec.flags[i] & FLAG_SENT)
        rp = max(peak(i, 0) for i in idx)
        sp = max(peak(i, 1) for i in idx)
        t = start * rec.block_s + rec.offset_s
        row = (f"  {t:6.1f}   {'yes' if pb else ' - ':>8}  {sn:>3}/{len(idx):<3}     "
               f"{rp:>7}  {sp:>9}")
        if rec.lanes == 4:
            row += f"  {max(peak(i, 2) for i in idx):>8}  {max(peak(i, 3) for i in idx):>8}"
        print(row)


if __name__ == "__main__":
    main()
