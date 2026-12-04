#!/usr/bin/env python3
"""Compares the median spectrum of clips with one label against another, e.g. the
'RF Noise' clips against the 'Good' ones, to show where the difference lies.

    label_spectra.py <clips_dir> <notes.txt> [label_a] [label_b]   (default 'RF Noise' 'Good')
"""
import argparse, os
import numpy as np
import clipaudio as ca

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("clips_dir")
ap.add_argument("notes")
ap.add_argument("label_a", nargs="?", default="RF Noise")
ap.add_argument("label_b", nargs="?", default="Good")
a = ap.parse_args()

N = 8192
f = np.fft.rfftfreq(N, 1 / ca.RATE)

def spectrum(x):
    """Mean power spectrum of the whole clip, in dB"""
    fr = x[:len(x) // N * N].reshape(-1, N) * np.hanning(N)
    return 10 * np.log10(np.mean(np.abs(np.fft.rfft(fr)) ** 2, 0) + 1e-9)

spec = {a.label_a: [], a.label_b: []}
for name, label in ca.read_labels(a.notes):
    if label in spec:
        spec[label].append(spectrum(ca.load(os.path.join(a.clips_dir, name))))
for label, s in spec.items():
    if not s:
        raise SystemExit(f"no clips labelled '{label}'")
d = np.median(spec[a.label_a], 0) - np.median(spec[a.label_b], 0)
print(f"{len(spec[a.label_a])} '{a.label_a}' against {len(spec[a.label_b])} '{a.label_b}' clips\n")

print("Largest excess (dB):")
shown = []
for i in np.argsort(d)[::-1]:
    if f[i] < 30 or any(abs(f[i] - s) < 15 for s in shown):
        continue
    shown.append(f[i])
    print(f"  {f[i]:7.1f} Hz  {d[i]:+5.1f}")
    if len(shown) >= 20:
        break
print("\nBy band (dB):")
for lo, hi in ((0, 500), (500, 1000), (1000, 2000), (2000, 3000), (3000, 5000), (5000, 8000), (8000, 12000), (12000, 22050)):
    m = (f >= lo) & (f < hi)
    print(f"  {lo:5d}-{hi:5d} Hz: {np.mean(d[m]):+5.1f}")
