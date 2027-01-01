/* What the headers of OBS and the plugin expect from MSVC and MinGW lacks. */
#pragma once
#include <intrin.h>
#include <time.h>

#ifndef TIME_UTC
#define TIME_UTC 1
#define timespec_get(time, base) (clock_gettime(CLOCK_REALTIME, (time)), (base))
#endif
#define __iso_volatile_load8(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define __iso_volatile_load32(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define __iso_volatile_store8(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define __iso_volatile_store32(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define _InterlockedExchange8(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
