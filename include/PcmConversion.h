#pragma once
#include <stdint.h>

// Preserve the original 32-bit conversion control: for 16-bit PCM,
// a shift of 16 is unity gain, 15 is +6 dB, 17 is -6 dB.
// Multiplication avoids undefined behavior from left-shifting negative values.
inline int16_t pcm16FromPdm(int16_t input, int shift) {
    if (shift < 1) shift = 1;
    if (shift > 31) shift = 31;
    const int32_t aligned = static_cast<int32_t>(input) * 65536;
    const int32_t scaled = aligned >> shift;
    if (scaled > 32767) return 32767;
    if (scaled < -32768) return -32768;
    return static_cast<int16_t>(scaled);
}
