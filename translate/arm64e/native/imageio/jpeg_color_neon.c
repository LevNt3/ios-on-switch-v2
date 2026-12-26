/* Instantiates only the 3-byte RGB NEON color/merge kernels from libjpeg-turbo
 * (omitting the 6 unused RGBX/BGR/XRGB variants to save RX gap space). */
#define JPEG_INTERNALS
#include "src/jinclude.h"
#include "src/jpeglib.h"
#include "src/jsimd.h"
#include "src/jdct.h"
#include "src/jsimddct.h"
#include "simd/jsimd.h"
#include "simd/arm/align.h"
#include "neon-compat.h"

#include <arm_neon.h>

#define F_0_344 11277
#define F_0_714 23401
#define F_1_402 22971
#define F_1_772 29033

ALIGN(16) static const int16_t jsimd_ycc_rgb_convert_neon_consts[] = {-F_0_344, F_0_714, F_1_402, F_1_772};

#include "simd/arm/jdcolext-neon.c"
#include "simd/arm/jdmrgext-neon.c"

#define F_0_298 19595
#define F_0_587 38470
#define F_0_113 7471
#define F_0_168 11059
#define F_0_331 21709
#define F_0_500 32768
#define F_0_418 27439
#define F_0_081 5329

ALIGN(16)
static const uint16_t jsimd_rgb_ycc_neon_consts[] = {F_0_298, F_0_587, F_0_113, F_0_168,
                                                     F_0_331, F_0_500, F_0_418, F_0_081};

#include "simd/arm/aarch64/jccolext-neon.c"
#include "simd/arm/jcgryext-neon.c"
