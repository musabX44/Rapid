/* 64-bit integer typedefs shared by the compiler and runtime.
   On Linux LP64 these are plain long; on Windows LLP64 they are long long,
   so 64-bit values behave the same on both platforms. */
#ifndef RAPIDC_TYPES_H
#define RAPIDC_TYPES_H

#include <stdint.h>

#if defined(_WIN32)
typedef long long rc_i64;
typedef unsigned long long rc_u64;
#else
typedef long rc_i64;
typedef unsigned long rc_u64;
#endif

#endif /* RAPIDC_TYPES_H */
