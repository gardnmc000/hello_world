#!/usr/bin/env python3
"""Measures the trigger block of every clip in a listening-notes file, to tell triggers
fired by birds from those fired by modem buzz (see clipaudio.py for each measure).

    trigger_features.py [--pre-roll-ms 1000] <clips_dir> <notes.txt>

notes.txt has one 'clipname=Label' per line. Columns:
  trigHz    frequency estimate of the trigger block (the bird test needs min_bird_freq_hz)
  x-pre     its slope RMS over the median of the pre-roll blocks
  buzz-pre  median LTE buzz strength in the pre-roll (buzz already there before the trigger)
  buzz-trig LTE buzz strength in the trigger block
  tone      strongest tone in the trigger block, dB above the 2-10 kHz median, and where
  buzz%     share of the clip's blocks with buzz above 0.2
"""
import argparse, os
import numpy as np
import clipaudio as ca

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--pre-roll-ms", type=int, default=1000)
ap.add_argument("clips_dir")
ap.add_argument("notes")
a = ap.parse_args()
T = ca.trigger_block(a.pre_roll_ms)

rows = []
for name, label in ca.read_labels(a.notes):
    path = os.path.join(a.clips_dir, name)
    if not os.path.exists(path):
        print(f"missing: {path}")
        continue
    blk = ca.blocks(ca.load(path))
    pre = np.median([ca.analyse(b)[0] for b in blk[:T]]) if T > 0 else float("nan")
    slope, freq = ca.analyse(blk[T])
    buzz_pre = np.median([ca.lte_buzz(b) for b in blk[:T]]) if T > 0 else float("nan")
    tdb, tf = ca.tonal(blk[T])
    buzzy = np.mean([ca.lte_buzz(b) > 0.2 for b in blk])
    rows.append((name, label, freq, slope / pre, buzz_pre, ca.lte_buzz(blk[T]), tdb, tf, buzzy))

print(f"{'clip':26s} {'label':10s} trigHz  x-pre  buzz-pre buzz-trig  tone dB @ Hz  buzz%")
for r in sorted(rows, key=lambda r: (r[1], r[0])):
    print(f"{r[0]:26s} {r[1]:10s} {r[2]:5.0f}  {r[3]:5.2f}   {r[4]:5.2f}    {r[5]:5.2f}    {r[6]:5.1f} @ {r[7]:5.0f}  {100*r[8]:4.0f}")
