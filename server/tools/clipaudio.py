"""Shared helpers for the clip analysis scripts: decoding a clip, the firmware's own
block measurements, and reading a listening-notes file. Needs numpy."""
import os, subprocess, tempfile
import numpy as np

RATE = 44100
BLOCK = 4096                       # SAMPLE_BUFFER_SIZE: the firmware scores one block at a time
BLOCK_MS = 1000.0 * BLOCK / RATE   # ~92.9 ms
DECODER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "flacdecode")


def load(path):
    """A clip's samples as floats: FLAC through flacdecode, WAV after its 44-byte header."""
    if path.endswith(".wav"):
        return np.fromfile(path, "<i2", offset=44).astype(float)
    with tempfile.NamedTemporaryFile(suffix=".raw") as raw:
        subprocess.run([DECODER, path, raw.name], check=True)
        return np.fromfile(raw.name, "<i2").astype(float)


def blocks(x):
    """The clip split into the firmware's 4096-sample blocks."""
    return [x[i * BLOCK:(i + 1) * BLOCK] for i in range(len(x) // BLOCK)]


def trigger_block(pre_roll_ms=1000):
    """Index of the block that fired the trigger, as audio_record_clip() places it.
    Fewer blocks if a clip followed the previous one closely enough to cut its pre-roll."""
    return int(pre_roll_ms / BLOCK_MS + 0.5)


def analyse(b):
    """Slope RMS and frequency estimate, as analyse_block() in main/mgaudio.c."""
    d = np.diff(b)
    slope = np.sqrt(np.mean(d * d))
    var = np.var(b[1:])
    freq = (RATE / np.pi) * np.arcsin(min(slope / np.sqrt(var) / 2, 1)) if var > 0 else 0.0
    return slope, freq


def lte_buzz(b):
    """How strongly the block's envelope repeats every 1 ms (LTE subframes): the
    modem breakthrough. 0 is none; above ~0.2 is usually audible buzz."""
    e = np.abs(np.diff(b))
    e -= e.mean()
    den = np.dot(e, e) + 1e-9
    return max(np.dot(e[:-k], e[k:]) / den for k in range(43, 47))


_freqs = np.fft.rfftfreq(BLOCK, 1 / RATE)
_band = (_freqs >= 2000) & (_freqs < 10000)


def tonal(b):
    """Strongest single line 2-10 kHz, in dB above the band's median, and its frequency.
    Whistles and chirps stand out by 20 dB or more; buzz and wind rarely pass 15 dB."""
    p = np.abs(np.fft.rfft(b * np.hanning(BLOCK))) ** 2
    pb = p[_band]
    return 10 * np.log10(pb.max() / np.median(pb)), _freqs[_band][np.argmax(pb)]


def read_labels(path):
    """A listening-notes file: one 'clipname=Label' per line (e.g. '=Good', '=RF Noise').
    Returns [(name, label)] in file order; blank lines and stray tabs are ignored."""
    out = []
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.replace("\t", "").strip()
        if "=" in line:
            name, label = line.split("=", 1)
            out.append((name.strip(), label.strip()))
    return out
