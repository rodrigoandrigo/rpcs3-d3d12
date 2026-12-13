#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace d3d12
{
// Native D24 words and D32F guest bitfields need only integer extraction;
// no floating-point arithmetic or rounding is involved in this path.
inline void pack_raw24_samples(const std::byte* source, std::byte* destination,
    std::size_t count, bool floating)
{
    std::size_t i = 0;
#if defined(_M_X64) || defined(__SSE2__)
    const auto shift = _mm_cvtsi32_si128(floating ? 7 : 0);
    for (; i + 4 <= count; i += 4)
    {
        const auto z = _mm_srl_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + i * 4)), shift);
        const auto packed = _mm_or_si128(_mm_and_si128(_mm_srli_epi32(z,16),_mm_set1_epi32(255)),
            _mm_or_si128(_mm_and_si128(z,_mm_set1_epi32(0xff00)),
                _mm_slli_epi32(_mm_and_si128(z,_mm_set1_epi32(255)),16)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(destination + i * 4),packed);
    }
#endif
    for (; i < count; ++i)
    {
        std::uint32_t z; std::memcpy(&z,source + i * 4,4);
        if (floating) z >>= 7;
        destination[i*4] = std::byte(z >> 16);
        destination[i*4+1] = std::byte(z >> 8);
        destination[i*4+2] = std::byte(z);
        destination[i*4+3] = std::byte{0};
    }
}

inline void unpack_stencil_samples(const std::byte* source, std::byte* destination,
    std::size_t count, std::size_t stride)
{
    if (stride == 1) { std::memcpy(destination,source,count); return; }
    std::size_t i = 0;
#if defined(_M_X64) || defined(__SSE2__)
    if (stride == 4) for (; i + 16 <= count; i += 16)
    {
        const auto a = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + i*4)),24);
        const auto b = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + i*4+16)),24);
        const auto c = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + i*4+32)),24);
        const auto d = _mm_srli_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + i*4+48)),24);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(destination+i),
            _mm_packus_epi16(_mm_packs_epi32(a,b),_mm_packs_epi32(c,d)));
    }
#endif
    const std::size_t component = stride == 4 ? 3 : 4;
    for (; i < count; ++i) destination[i] = source[i*stride+component];
}

// Expanded D24 MSAA samples are floats. Use double arithmetic just like the
// scalar codec: multiplying in float changes the final 24-bit integer near
// rounding boundaries. Store guest big-endian Z24 followed by a zero byte.
inline void pack_unorm24_samples(const std::byte* source, std::byte* destination, std::size_t count)
{
    std::size_t i = 0;
#if defined(_M_X64) || defined(__SSE2__)
    const auto zero = _mm_setzero_pd(), one = _mm_set1_pd(1.0);
    const auto scale = _mm_set1_pd(16777215.0), half = _mm_set1_pd(0.5);
    for (; i + 4 <= count; i += 4)
    {
        const auto samples = _mm_loadu_ps(reinterpret_cast<const float*>(source + i * 4));
        const auto low = _mm_min_pd(one, _mm_max_pd(zero, _mm_cvtps_pd(samples)));
        const auto high = _mm_min_pd(one, _mm_max_pd(zero, _mm_cvtps_pd(_mm_movehl_ps(samples, samples))));
        const auto a = _mm_cvttpd_epi32(_mm_add_pd(_mm_mul_pd(low, scale), half));
        const auto b = _mm_cvttpd_epi32(_mm_add_pd(_mm_mul_pd(high, scale), half));
        const auto z = _mm_unpacklo_epi64(a, b);
        const auto packed = _mm_or_si128(_mm_srli_epi32(z, 16),
            _mm_or_si128(_mm_and_si128(z, _mm_set1_epi32(0xff00)),
                _mm_slli_epi32(_mm_and_si128(z, _mm_set1_epi32(0xff)), 16)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(destination + i * 4), packed);
    }
#endif
    for (; i < count; ++i)
    {
        float sample;
        std::memcpy(&sample, source + i * 4, 4);
        const auto z = static_cast<std::uint32_t>(std::llround(std::clamp(double(sample), 0., 1.) * 16777215.));
        destination[i * 4] = std::byte(z >> 16);
        destination[i * 4 + 1] = std::byte(z >> 8);
        destination[i * 4 + 2] = std::byte(z);
        destination[i * 4 + 3] = std::byte{0};
    }
}
}
