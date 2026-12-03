# libflac component

The FLAC encoder from Xiph.Org's reference libFLAC, used to save clips as `.flac`
(firmware 1.7.0 on).

- **Source:** https://github.com/xiph/flac, tag `1.4.3`, commit
  `28e4f0528c76b296c561e922ba67d43751990599` (23 June 2023).
- **Licence:** BSD-style, see `COPYING.Xiph`. Its notice must stay with the code.
- **Contents:** only what the stream encoder needs: `include/FLAC`, part of
  `include/share`, and from `src/libFLAC` the 15 `.c` files listed in `CMakeLists.txt`
  plus `include/private`, `include/protected` and `deduplication`. The decoder is
  included only because the encoder's verify mode links against it.
- **Local changes:** none to the upstream files. `src/config.h` is ours. It replaces the
  generated configuration for the ESP32-S3 (32-bit little endian, no x86 or NEON code,
  no Ogg), and sends every libFLAC allocation to PSRAM.

To update: copy the same files from a newer release, check `config.h` against that
release's `config.cmake.h.in`, rebuild, and compare a decoded clip with the original.
