#pragma once
#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <emmintrin.h>

namespace d3d12
{
// SSE2 is baseline on the x64 UWP target. Unaligned loads/stores keep the
// readback buffer ABI unchanged; tails never access bytes outside the range.
inline void reverse_components(std::byte* data, std::size_t length, std::size_t component)
{
    if (!component || length % component)
        throw std::invalid_argument("Invalid readback component range");
    if (component == 1) return;
    std::size_t offset = 0;
    if (component == 2 || component == 4)
    {
        for (; length - offset >= 16; offset += 16)
        {
            auto value = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + offset));
            value = _mm_or_si128(_mm_slli_epi16(value, 8), _mm_srli_epi16(value, 8));
            if (component == 4)
            {
                value = _mm_shufflelo_epi16(value, _MM_SHUFFLE(2, 3, 0, 1));
                value = _mm_shufflehi_epi16(value, _MM_SHUFFLE(2, 3, 0, 1));
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(data + offset), value);
        }
    }
    for (; offset < length; offset += component)
        std::reverse(data + offset, data + offset + component);
}
}
