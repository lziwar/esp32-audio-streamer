#include "PcmConversion.h"
#include <cassert>
#include <cstdint>

int main() {
    // All possible PCM16 inputs must be bit-exact at unity gain.
    for (int v = -32768; v <= 32767; ++v)
        assert(pcm16FromPdm(static_cast<int16_t>(v), 16) == v);
    assert(pcm16FromPdm(1000, 15) == 2000);
    assert(pcm16FromPdm(-1000, 15) == -2000);
    assert(pcm16FromPdm(1000, 17) == 500);
    assert(pcm16FromPdm(-1000, 17) == -500);
    assert(pcm16FromPdm(20000, 15) == 32767);
    assert(pcm16FromPdm(-20000, 15) == -32768);
    assert(pcm16FromPdm(0, 1) == 0);
    assert(pcm16FromPdm(32767, 1) == 32767);
    assert(pcm16FromPdm(-32768, 1) == -32768);
    assert(pcm16FromPdm(32767, 31) == 0);
    assert(pcm16FromPdm(-32768, 31) == -1);
}
