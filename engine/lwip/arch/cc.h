// lwIP's port header for the Switch (and any little-endian newlib/glibc).
#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <sys/time.h>
#include <sys/types.h>

#define LWIP_TIMEVAL_PRIVATE 0
// The C library has ssize_t: lwIP defines its own unless SSIZE_MAX is set.
#ifndef SSIZE_MAX
#define SSIZE_MAX INT_MAX
#endif
#define BYTE_ORDER LITTLE_ENDIAN
#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { printf("lwip: %s\n", x); abort(); } while (0)
