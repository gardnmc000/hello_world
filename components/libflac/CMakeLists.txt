# libFLAC 1.4.3 (Xiph.Org, BSD licence: COPYING.Xiph), encoder only. See README.md.
idf_component_register(
    SRCS "src/bitmath.c" "src/bitreader.c" "src/bitwriter.c" "src/cpu.c" "src/crc.c"
         "src/fixed.c" "src/float.c" "src/format.c" "src/lpc.c" "src/md5.c" "src/memory.c"
         "src/stream_decoder.c" "src/stream_encoder.c" "src/stream_encoder_framing.c"
         "src/window.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src" "src/include"
    REQUIRES heap)

target_compile_definitions(${COMPONENT_LIB} PRIVATE HAVE_CONFIG_H NDEBUG)   # as a release build of libFLAC

# Optimised regardless of the project's debug setting, as encoding is the heavy part.
# Upstream code: its warnings are not ours to fix, so they are not treated as errors.
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wno-error -Wno-unused-function
                       -Wno-unused-variable -Wno-unused-but-set-variable -Wno-maybe-uninitialized
                       -Wno-format -Wno-incompatible-pointer-types)
