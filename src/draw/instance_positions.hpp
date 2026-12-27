#pragma once

#include <algorithm>
#include <limits>
#include <memory>

namespace wag::draw {

struct position_bounds {
    static constexpr float limit = std::numeric_limits<float>::max();
    float min_x = limit, max_x = -limit, min_y = limit, max_y = -limit;

    void include(float x, float y) {
        min_x = std::min(min_x, x);
        max_x = std::max(max_x, x);
        min_y = std::min(min_y, y);
        max_y = std::max(max_y, y);
    }

    void extend(const position_bounds& other) {
        min_x = std::min(min_x, other.min_x);
        max_x = std::max(max_x, other.max_x);
        min_y = std::min(min_y, other.min_y);
        max_y = std::max(max_y, other.max_y);
    }
};

struct position_bank {
    std::shared_ptr<float[]> xy;
    position_bounds bounds;
    bool bounds_valid = false;
};

} // namespace wag::draw
