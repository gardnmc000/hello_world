#!/usr/bin/env python3
"""Lists every block of one or more clips as the firmware would score it: slope RMS,
frequency estimate, LTE buzz strength and the strongest tone. The trigger block is marked.

    clip_blocks.py [--pre-roll-ms 1000] <clip.flac|clip.wav> ...
"""
import argparse
import clipaudio as ca

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--pre-roll-ms", type=int, default=1000, help="pre_roll_ms the clips were recorded with")
ap.add_argument("clips", nargs="+")
a = ap.parse_args()
trig = ca.trigger_block(a.pre_roll_ms)

for path in a.clips:
    print(path)
    print("  blk         slope   freq Hz   buzz   tone dB @ Hz")
    for i, b in enumerate(ca.blocks(ca.load(path))):
        slope, freq = ca.analyse(b)
        tdb, tf = ca.tonal(b)
        mark = " <trig" if i == trig else "      "
        print(f"  {i:3d}{mark} {slope:7.0f}  {freq:7.0f}   {ca.lte_buzz(b):5.2f}   {tdb:5.1f} @ {tf:5.0f}")
