/*
 *  libFLAC build configuration for flacdecode on the server (little-endian Linux).
 *  Used by install.sh in place of components/libflac/src/config.h, which sends allocations
 *  to the ESP32-S3 PSRAM. Portable C only: no assembler or intrinsics.
 */
#ifndef BW_LIBFLAC_CONFIG_H
#define BW_LIBFLAC_CONFIG_H

#define PACKAGE_VERSION         "1.4.3"

#define CPU_IS_BIG_ENDIAN       0
#define WORDS_BIGENDIAN         0
#define ENABLE_64_BIT_WORDS     0

#define OGG_FOUND               0
#define FLAC__HAS_OGG           0
#define FLAC__HAS_X86INTRIN     0
#define FLAC__HAS_NEONINTRIN    0
#define FLAC__HAS_A64NEONINTRIN 0
#define FLAC__NO_ASM            1
#define FLAC__NO_DLL            1

#define HAVE_LROUND             1
#define HAVE_INTTYPES_H         1
#define HAVE_STDINT_H           1
#define HAVE_STDLIB_H           1
#define HAVE_STRING_H           1
#define HAVE_SYS_TYPES_H        1
#define HAVE_SYS_STAT_H         1
#define HAVE_UNISTD_H           1
#define HAVE_FSEEKO             1
#define HAVE_BSWAP16            1
#define HAVE_BSWAP32            1


#endif
