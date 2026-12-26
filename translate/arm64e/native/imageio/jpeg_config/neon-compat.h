#ifndef SWITCH_IMAGEIO_JPEG_CONFIG_NEON_COMPAT_H_
#define SWITCH_IMAGEIO_JPEG_CONFIG_NEON_COMPAT_H_

#define HAVE_VLD1_S16_X3 1
#define HAVE_VLD1_U16_X2 1
#define HAVE_VLD1Q_U8_X4 1

#define BUILTIN_CLZ(x)     __builtin_clz(x)
#define BUILTIN_CLZLL(x)   __builtin_clzll(x)
#define BUILTIN_BSWAP64(x) __builtin_bswap64(x)

#pragma clang diagnostic ignored "-Wdeclaration-after-statement"
#pragma clang diagnostic ignored "-Wc99-extensions"

#endif
