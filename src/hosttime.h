#pragma once
#include <cstdint>

#if defined(__EMSCRIPTEN__)
  #include <chrono>
#elif defined(_MSC_VER)
  #include <intrin.h>
#endif

static inline uint64_t HostTicks()
{
#if defined(__EMSCRIPTEN__)
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
#elif defined(_MSC_VER)
    return __rdtsc();
#else
    return __builtin_ia32_rdtsc();
#endif
}