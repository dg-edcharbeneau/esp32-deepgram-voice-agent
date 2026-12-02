#!/usr/bin/env python3
"""ERLE and residual echo, per reply, from a four-lane CONFIG_AUDIO_RECORD dump.

    host/erle.py capture.log [--gate 200] [--ref-floor 20]

Needs CONFIG_AUDIO_RECORD_AEC, which records the echo reference and the
microphone after the canceller beside the raw microphone. A reply is a run of
blocks recorded while the agent was speaking. For each one:

  ERLE      10 log10(raw energy / cancelled energy), block by block, over the
            blocks where the reference carries signal and the raw microphone is
            clear of its idle noise floor. Median, and the 10th percentile: a
            missed interruption or a self-interruption is a floor event, not a
            mean one.
  residual  the cancelled signal's peak, and the share of blocks whose peak
            reaches the uplink gate (CONFIG_AEC_UPLINK_VAD_PEAK, --gate).
  clipping  samples at full scale on the raw microphone and on the reference.
            A clipped reference is a nonlinearity the canceller cannot model.

ASSUMES NOBODY TALKED OVER THE AGENT. Near-end speech lands in the cancelled
signal and reads as low ERLE. host/voice_demo.py --questions only speaks while
the board is quiet, so its captures qualify; a capture with barge-in in it
needs its floor read with that in mind.

This replaces reading ERLE off the 3 s "mic peak ... out=" log line, which
samples one block's peaks and mostly lands on silence.
"""
import argparse
import math
import statistics
import sys
from array import array

from rec2wav import FLAG_PLAYBACK, parse

RAW, SENT, REF, AEC = 0, 1, 2, 3


def lane(rec, block, which):
    a = array("h")
    a.frombytes(rec.data[block][which])
    if sys.byteorder != "little":
        a.byteswap()
    return a


def power(a):
    """Mean square with the block's DC removed."""
    m = sum(a) / len(a)
    return sum((x - m) * (x - m) for x in a) / len(a)


def peak(a):
    return max(abs(x) for x in a)


def full_scale(a):
    return sum(1 for x in a if x >= 32767 or x <= -32768)


def replies(rec, bridge=2):
    """Runs of playback blocks, joining runs split by up to `bridge` blocks."""
    runs, cur, gap = [], [], 0
    for i in range(rec.blocks):
        playing = i in rec.flags and rec.flags[i] & FLAG_PLAYBACK
        if playing:
            if cur and gap:
                cur.extend(range(cur[-1] + 1, i))   # the bridged gap
            cur.append(i)
            gap = 0
        elif cur:
            gap += 1
            if gap > bridge:
                runs.append(cur)
                cur, gap = [], 0
    if cur:
        runs.append(cur)
    return runs


def pct(values, p):
    s = sorted(values)
    k = (len(s) - 1) * p
    lo, hi = math.floor(k), math.ceil(k)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("log")
    ap.add_argument("--gate", type=int, default=200,
                    help="uplink gate peak to compare the residual with (default 200)")
    ap.add_argument("--ref-floor", type=float, default=20.0,
                    help="reference RMS, in counts, below which a block has no echo to cancel")
    args = ap.parse_args()

    rec = parse(args.log)
    if rec.lanes < 4:
        sys.exit("this recording has no reference or cancelled lane: "
                 "build with CONFIG_AUDIO_RECORD_AEC")

    # The raw microphone's idle floor, from blocks with nothing playing. ERLE
    # cannot be measured below it: the canceller has nothing left to remove.
    idle = [math.sqrt(power(lane(rec, i, RAW))) for i in rec.data
            if not rec.flags[i] & FLAG_PLAYBACK]
    floor = statistics.median(idle) if idle else 10.0

    print(f"request_id   {rec.rid}")
    print(f"recording    {rec.blocks * rec.block_s:.1f} s, t=0 at {rec.offset_s:+.2f} s into the call")
    print(f"mic floor    {floor:.1f} counts RMS idle ({len(idle)} blocks); ERLE uses blocks "
          f"above {3 * floor:.0f}")

    runs = replies(rec)
    if not runs:
        sys.exit("no playback in this recording: nothing for the canceller to do")

    print(f"\n  reply  call s   len s  ERLE med  ERLE p10  blocks  resid pk  >= gate  "
          f"raw clip  ref clip")
    all_erle, all_resid, all_blocks = [], 0, 0
    for n, run in enumerate(runs, 1):
        erle, resid_pk, over, raw_clip, ref_clip, have = [], 0, 0, 0, 0, 0
        for i in run:
            if i not in rec.data:
                continue
            have += 1
            raw, ref, aec = lane(rec, i, RAW), lane(rec, i, REF), lane(rec, i, AEC)
            p = peak(aec)
            resid_pk = max(resid_pk, p)
            over += p >= args.gate
            raw_clip += full_scale(raw)
            ref_clip += full_scale(ref)
            raw_rms = math.sqrt(power(raw))
            if math.sqrt(power(ref)) < args.ref_floor or raw_rms < 3 * floor:
                continue
            erle.append(10 * math.log10(power(raw) / max(power(aec), 1e-3)))
        all_erle += erle
        all_resid += over
        all_blocks += have
        t = run[0] * rec.block_s + rec.offset_s
        med = f"{statistics.median(erle):6.1f}" if erle else "     -"
        p10 = f"{pct(erle, 0.10):6.1f}" if erle else "     -"
        share = f"{100 * over / have:5.0f}%" if have else "    -"
        print(f"  {n:>5}  {t:6.1f}  {len(run) * rec.block_s:6.1f}  {med} dB  {p10} dB  "
              f"{len(erle):>6}  {resid_pk:>8}  {share}  {raw_clip:>8}  {ref_clip:>8}")

    print()
    if all_erle:
        print(f"overall      ERLE median {statistics.median(all_erle):.1f} dB, "
              f"10th percentile {pct(all_erle, 0.10):.1f} dB, over {len(all_erle)} blocks")
    else:
        print("overall      no block had both a live reference and echo above the floor")
    if all_blocks:
        print(f"residual     {100 * all_resid / all_blocks:.0f}% of playback blocks reach "
              f"the {args.gate} gate")


if __name__ == "__main__":
    main()
