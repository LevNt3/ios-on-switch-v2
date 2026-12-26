#ifndef SWITCH_IMAGEIO_JPEG_CONFIG_JCONFIGINT_H_
#define SWITCH_IMAGEIO_JPEG_CONFIG_JCONFIGINT_H_

#define BUILD  "switch"
#define HIDDEN __attribute__((visibility("hidden")))
#define INLINE inline __attribute__((always_inline))
#define THREAD_LOCAL
#define PACKAGE_NAME      "libjpeg-turbo"
#define VERSION           "3.1.3"
#define SIZEOF_SIZE_T     8
#define HAVE_BUILTIN_CTZL 1
#define FALLTHROUGH       __attribute__((fallthrough));

#ifndef BITS_IN_JSAMPLE
#define BITS_IN_JSAMPLE 8
#endif

#define WITH_SIMD 1

#endif
