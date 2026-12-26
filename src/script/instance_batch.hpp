#pragma once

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

    // Both position banks live directly after the header in the Lua userdata.
    float* positions() { return reinterpret_cast<float*>(this + 1); }
    float* active_positions() { return positions() + xy_bank * count * 2; }
    float* spare_positions() { return positions() + (xy_bank ^ 1) * count * 2; }
    float* active_regions() { return uv_bank ? regions + count * 4 : regions; }
    float* spare_regions() { return uv_bank || !regions ? regions : regions + count * 4; }

    void commit(int first, int n, bool uv) {
        if (n && n == count && first == 0) {
            (uv ? uv_bank : xy_bank) ^= 1;
        } else if (n && uv) {
            std::memcpy(active_regions() + first * 4, spare_regions(), n * 4 * sizeof(float));
        } else if (n) {
            std::memcpy(active_positions() + first * 2, spare_positions(), n * 2 * sizeof(float));
        }
        if (uv) ++uv_epoch;
    }
};

} // namespace wag::script
