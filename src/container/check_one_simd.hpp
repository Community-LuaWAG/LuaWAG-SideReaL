#pragma once

#include "container/hit.hpp"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define WAG_CHECK_ONE_AVX2 1
#endif

namespace wag::container {

#if defined(WAG_CHECK_ONE_AVX2)
[[gnu::target("avx2")]]
inline std::uint32_t conservative_box_mask(const float* min_x, const float* min_y,
                                    const float* max_x, const float* max_y,
                                    std::size_t count, hit_aabb query) noexcept {
    const auto qminx = _mm256_set1_ps(query.min_x);
    const auto qminy = _mm256_set1_ps(query.min_y);
    const auto qmaxx = _mm256_set1_ps(query.max_x);
    const auto qmaxy = _mm256_set1_ps(query.max_y);
    std::uint32_t mask = 0;
    const auto full = count & ~std::size_t{7};
    for (std::size_t base = 0; base < full; base += 8) {
        const auto separated = _mm256_or_ps(
            _mm256_or_ps(_mm256_cmp_ps(_mm256_loadu_ps(max_x + base), qminx, _CMP_LT_OQ),
                         _mm256_cmp_ps(qmaxx, _mm256_loadu_ps(min_x + base), _CMP_LT_OQ)),
            _mm256_or_ps(_mm256_cmp_ps(_mm256_loadu_ps(max_y + base), qminy, _CMP_LT_OQ),
                         _mm256_cmp_ps(qmaxy, _mm256_loadu_ps(min_y + base), _CMP_LT_OQ)));
        mask |= static_cast<std::uint32_t>(~_mm256_movemask_ps(separated) & 0xFFu) << base;
    }
    for (std::size_t i = full; i < count; ++i) {
        if (!(max_x[i] < query.min_x || query.max_x < min_x[i] ||
              max_y[i] < query.min_y || query.max_y < min_y[i])) {
            mask |= std::uint32_t{1} << i;
        }
    }
    return mask;
}
#endif

} // namespace wag::container
