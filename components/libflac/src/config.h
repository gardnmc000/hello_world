/*
 *  libFLAC build configuration for the ESP32-S3 (Xtensa LX7, 32-bit, little endian).
 *  Written for this project in place of the config.h that libFLAC's CMake or configure
 *  would generate.  See README.md in this component.
 */
#ifndef BW_LIBFLAC_CONFIG_H
#define BW_LIBFLAC_CONFIG_H

#define PACKAGE_VERSION         "1.4.3"

#define CPU_IS_BIG_ENDIAN       0
#define WORDS_BIGENDIAN         0
#define ENABLE_64_BIT_WORDS     0       /*  32-bit CPU: 32-bit bit-buffer words  */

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

/*  Every libFLAC allocation goes to PSRAM.  Left to malloc(), anything under 16 KB
 *  (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL) would come from the scarce internal RAM, and the
 *  encoder makes many allocations of about that size.  <stdlib.h> is included first so its
 *  declarations are seen before the names are redefined.                                 */
#include <stdlib.h>
#include "esp_heap_caps.h"
#define BW_FLAC_CAPS            (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define malloc(size)            heap_caps_malloc((size), BW_FLAC_CAPS)
#define calloc(n, size)         heap_caps_calloc((n), (size), BW_FLAC_CAPS)
#define realloc(ptr, size)      heap_caps_realloc((ptr), (size), BW_FLAC_CAPS)
#define free(ptr)               heap_caps_free(ptr)

#endif
