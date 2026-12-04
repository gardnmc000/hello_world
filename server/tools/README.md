# Clip analysis tools

Small tools for looking inside uploaded clips on the server: decoding FLAC, and measuring
each block the way the firmware scores it. They were written to study RF breakthrough from
the modem, but work on any clips.

Install or update (from Git Bash on the PC; replaces only `~/tools` on the server):

    bash server/tools/install.sh

This builds `flacdecode` on the server from the firmware's own libFLAC
(`components/libflac`, with `flac_host_config.h` in place of its ESP32 `config.h`), so the
server needs no FLAC package. The Python scripts need `python3-numpy`.

| Tool | Use |
|---|---|
| `flacdecode in.flac out.raw` | Decodes a clip to raw 16-bit little-endian mono, 44.1 kHz |
| `clip_blocks.py clip.flac ...` | Every block's slope RMS and frequency (as `analyse_block()`), LTE buzz strength and strongest tone; the trigger block is marked |
| `trigger_features.py clips_dir notes.txt` | The trigger block of every clip in a listening-notes file, to tell bird triggers from buzz triggers |
| `label_spectra.py clips_dir notes.txt ['RF Noise' 'Good']` | Median spectrum of one label against another |

A listening-notes file has one `clipname=Label` per line, for example
`Df30f4426337085526.flac=RF Noise`. Scripts that place the trigger block assume
`pre_roll_ms=1000`; pass `--pre-roll-ms` if the clips were recorded with another value.

Example, on the server:

    ~/tools/trigger_features.py ~/clips/f30f44 ~/notes.txt

## Reading the measures

- **buzz**: how strongly the block's loudness repeats every 1 ms, the LTE subframe rate of
  the BG96. Above about 0.2 the breakthrough is usually audible.
- **tone**: the strongest single line between 2 and 10 kHz, in dB above that band's median.
  Whistles and chirps typically stand 20 dB or more clear; buzz and wind rarely pass 15 dB.
- A trigger with buzz already in the pre-roll, a small rise (x-pre under ~1.8), a frequency
  just over `min_bird_freq_hz` and a tone under ~15 dB was probably fired by the modem.

Found on f30f44, 3-4 December 2026: all 16 clips with audible buzz were recorded while the
modem was on, and about 14 of the 105 clips appear to have been triggered by it.
