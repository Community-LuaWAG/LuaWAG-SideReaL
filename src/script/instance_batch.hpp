#pragma once

#include "../draw/instance_positions.hpp"

#include <cstdint>
#include <cstring>

namespace wag::script {

inline constexpr char instance_batch_type[] = "SideReaL.InstanceBatch";

struct instance_batch {
    std::uint64_t image;
    std::uint64_t batch_id, uv_epoch;
    float* regions;
    int count;
    float width;
    float height;
    unsigned char xy_bank = 0, uv_bank = 0;

    draw::position_bank banks[2]{};

    draw::position_bank& active_bank() { return banks[xy_bank]; }
    const float* active_positions() { return active_bank().xy.get(); }
    float* spare_positions() {
        auto& spare = banks[xy_bank ^ 1];
        if (spare.xy.use_count() > 1) spare.xy.reset(new float[count * 2]);
        spare.bounds_valid = false;
        return spare.xy.get();
    }

    float* active_regions() { return uv_bank ? regions + count * 4 : regions; }
    float* spare_regions() { return uv_bank || !regions ? regions : regions + count * 4; }

    void commit_positions(int first, int n, const draw::position_bounds& bounds) {
        if (!n) return;
        auto& spare = banks[xy_bank ^ 1];
        if (first == 0 && n == count) {
            spare.bounds = bounds;
            spare.bounds_valid = true;
            xy_bank ^= 1;
            return;
        }
        auto& active = active_bank();
        if (active.xy.use_count() > 1) {
            // Complete the staged page with the unchanged prefix and suffix.
            auto* dst = spare.xy.get();
            const auto* src = active.xy.get();
            std::memmove(dst + first * 2, dst, n * 2 * sizeof(float));
            std::copy_n(src, first * 2, dst);
            const int end = (first + n) * 2;
            std::copy(src + end, src + count * 2, dst + end);
            active.xy.swap(spare.xy);
        } else {
            std::memcpy(active.xy.get() + first * 2, spare.xy.get(), n * 2 * sizeof(float));
        }
        if (active.bounds_valid) active.bounds.extend(bounds);
    }

    void commit_regions(int first, int n) {
        if (n && n == count && first == 0) {
            uv_bank ^= 1;
        } else if (n) {
            std::memcpy(active_regions() + first * 4, spare_regions(), n * 4 * sizeof(float));
        }
        ++uv_epoch;
    }
};

} // namespace wag::script
