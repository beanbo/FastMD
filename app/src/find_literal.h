#pragma once
#include <bit>
#include <string_view>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

// The two-endpoint filter from WinZero 1.2's Log Viewer, in FastMD's UTF-16 offsets.
// The caller owns case folding, word boundaries and the non-overlapping match policy.
inline size_t FindLiteral(std::wstring_view text, std::wstring_view query, size_t pos) {
#if defined(_M_X64) || defined(__x86_64__)
    static_assert(sizeof(wchar_t) == 2);
    if (query.size() > 1 && query.size() <= text.size()) {
        const auto first = _mm_set1_epi16((short)query.front());
        const auto last = _mm_set1_epi16((short)query.back());
        const size_t count = text.size() - query.size() + 1;
        // Eight complete candidate spans must fit, including the final code unit.
        while (pos < count && count - pos >= 8) {
            const wchar_t* p = text.data() + pos;
            auto a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
            auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + query.size() - 1));
            unsigned mask = 0x5555u & _mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi16(a, first), _mm_cmpeq_epi16(b, last)));
            for (; mask; mask &= mask - 1) {
                size_t hit = pos + std::countr_zero(mask) / 2;
                if (text.substr(hit, query.size()) == query) return hit;
            }
            pos += 8;
        }
    }
#endif
    return text.find(query, pos);
}
