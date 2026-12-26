// =============================================================================
// container/collide.cpp
//
// 三段流水线的具体形状：
// ① rebuild：侧表 → items_ →（pair 请求需要时）均匀网格
// ② check：网格候选对 → 组对过滤 → 窄相 → 回调
// ③ check_one：单容器 vs 一组，重复查询共享空间索引。
//
// 【报告顺序】候选对按 (items 下标小, 大) 升序枚举；窄相通过的按枚举顺序回调。
// 这个顺序不依赖哈希，也不承诺按句柄大小排序。
// =============================================================================

#include "container/collide.hpp"

#include "error/error.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>
#include <string>

namespace wag::container {
namespace {

bool boxes_overlap(hit_aabb a, hit_aabb b) noexcept {
    return !(a.max_x < b.min_x || b.max_x < a.min_x ||
             a.max_y < b.min_y || b.max_y < a.min_y);
}

std::uint64_t cell_key(std::int32_t x, std::int32_t y) noexcept {
    return (std::uint64_t{static_cast<std::uint32_t>(x)} << 32) |
           static_cast<std::uint32_t>(y);
}

std::size_t index_in(cell_span bounds, std::int32_t x, std::int32_t y) noexcept {
    const auto row = static_cast<std::size_t>(std::int64_t{y} - bounds.y0);
    return row * static_cast<std::size_t>(bounds.width()) +
           static_cast<std::size_t>(std::int64_t{x} - bounds.x0);
}

const container& checked_container(const container_pool& pool, const hit_entry& e) {
    const auto& c = pool.at(e.container);
    if (c.collides == 0) {
        fail_internal("判定侧表：池「" + pool.name() + "」的容器 " +
                      std::to_string(e.container) +
                      " collides=false 却有条目（内部不变量被破坏）");
    }
    return c;
}

} // namespace

collision_world::collision_world(container_pool_set& pools, float cell_size)
    : pools_(pools), grid_(cell_size) {}

void collision_world::rebuild() {
    rebuild_(true);
}

void collision_world::rebuild_for_check_one(std::size_t expected_queries) {
    rebuild_(false);
    hint_check_one_queries(expected_queries);
}

void collision_world::rebuild_(bool build_grid) {
    items_.clear();
    hot_.clear();
    pairs_.clear();
    pairs_valid_ = false;
    candidate_count_ = 0;
    grid_.clear();
    expected_check_one_queries_ = 0;
    check_one_calls_since_rebuild_ = 0;
    check_one_index_valid_ = false;

    for (std::uint32_t p = 0; p < pools_.pool_count(); ++p) {
        const auto& pool = pools_.pool(p);
        const auto& side = pool.side_table();
        for (std::size_t i = 0; i < side.size(); ++i) {
            const auto& e = side.at(i);
            const auto& c = checked_container(pool, e);
            const auto gen = pool.generation_of(e.container);
            const auto h = make_handle(p, e.container, gen);
            items_.push_back({h, &pool, e.container, gen, e});
            hot_.push_back(make_hot(e, c));
            if (build_grid) {
                const auto box = hit_world_aabb(e, c.x, c.y, c.rot);
                grid_.insert(static_cast<std::uint32_t>(items_.size() - 1), box, c.group);
            }
        }
    }
    item_count_ = items_.size();
    built_all_epoch_ = pools_.all_epoch_sum();
    built_pose_epoch_ = pools_.pose_epoch_sum();
}

collision_world::item_hot collision_world::make_hot(const hit_entry& e,
                                                     const container& c) noexcept {
    return {hit_conservative_aabb(e, c.x, c.y, c.rot), c.x, c.y, c.rot, c.group};
}

void collision_world::check(std::uint8_t gA, std::uint8_t gB, report_fn fn,
                            void* user, bool single_request) {
    if (!pairs_valid_) {
        if (single_request) {
            candidate_count_ = grid_.group_pairs(gA, gB, pairs_);
        } else {
            grid_.candidate_pairs(pairs_);
            candidate_count_ = pairs_.size();
            pairs_valid_ = true;
        }
    }

    bool unchanged = pools_.all_epoch_sum() == built_all_epoch_;
    for (const auto& [i, j] : pairs_) {
        bool direct;
        if (unchanged) {
            const auto& a = hot_[i];
            const auto& b = hot_[j];
            direct = a.group == gA && b.group == gB;
            if (!direct && !(a.group == gB && b.group == gA)) continue;
            if (!boxes_overlap(a.cbox, b.cbox)) continue;
            if (!hit_overlap(items_[i].e, a.x, a.y, a.rot,
                             items_[j].e, b.x, b.y, b.rot)) continue;
        } else {
            const auto& a = items_[i];
            const auto& b = items_[j];
            const auto* ca = a.pool->try_get_slot(a.index, a.gen);
            const auto* cb = b.pool->try_get_slot(b.index, b.gen);
            if (ca == nullptr || cb == nullptr) continue;
            direct = ca->group == gA && cb->group == gB;
            if (!direct && !(ca->group == gB && cb->group == gA)) continue;
            if (!hit_overlap(a.e, ca->x, ca->y, ca->rot, b.e, cb->x, cb->y, cb->rot)) continue;
        }
        const auto a = items_[i].h;
        const auto b = items_[j].h;
        fn(user, direct ? a : b, direct ? b : a);
        unchanged = pools_.all_epoch_sum() == built_all_epoch_;
    }
}

collision_world::static_key collision_world::static_key::from(
    std::uint32_t pool_id, std::uint32_t gen, std::uint32_t ordinal,
    const container& c, const hit_entry& e) noexcept {
    const auto bits = [](float value) { return std::bit_cast<std::uint32_t>(value); };
    return {pool_id, e.container, gen, ordinal, bits(c.x), bits(c.y), bits(c.rot),
            e.kind, bits(e.a), bits(e.b), bits(e.ox), bits(e.oy)};
}

hit_entry collision_world::static_key::shape() const noexcept {
    return {container_slot, kind, std::bit_cast<float>(a_bits), std::bit_cast<float>(b_bits),
            std::bit_cast<float>(ox_bits), std::bit_cast<float>(oy_bits)};
}

bool collision_world::scan_pair_items(bool building) {
    // 同池内查询方的移动也会推进 pose epoch。只比较多数侧的身份、顺序和几何位模式。
    const auto topology_miss = [this](std::uint32_t pool_id) {
        static_watch_ = {watch_mode::topology, static_group_, {}, item_count_};
        static_watch_.key.pool_id = pool_id;
        return false;
    };
    dynamic_items_.clear();
    std::size_t cursor = 0;
    std::uint32_t ordinal = 0;
    for (std::uint32_t p = 0; p < pools_.pool_count(); ++p) {
        const auto& pool = pools_.pool(p);
        const auto& side = pool.side_table();
        for (std::size_t i = 0; i < side.size(); ++i, ++ordinal) {
            const auto& e = side.at(i);
            const auto& c = checked_container(pool, e);
            const auto gen = pool.generation_of(e.container);
            if (c.group != static_group_) {
                if (!building && dynamic_items_.size() >= static_snapshots_.size() / 4) return topology_miss(p);
                dynamic_items_.push_back({make_handle(p, e.container, gen), e, c.x, c.y,
                                          c.rot, ordinal, c.group});
                continue;
            }
            const auto key = static_key::from(p, gen, ordinal, c, e);
            if (building) {
                static_snapshots_.push_back({key, make_handle(p, e.container, gen), make_hot(e, c)});
            } else if (cursor == static_snapshots_.size()) {
                return topology_miss(p);
            } else if (static_snapshots_[cursor].key != key) {
                static_watch_ = {watch_mode::slot, static_group_, key, item_count_};
                return false;
            }
            ++cursor;
        }
    }
    return cursor == static_snapshots_.size() || topology_miss(static_cast<std::uint32_t>(pools_.pool_count() - 1));
}

bool collision_world::prepare_static_index(std::uint8_t gA, std::uint8_t gB) {
    auto& watch = static_watch_;
    if (!static_snapshots_.empty() && (static_group_ == gA || static_group_ == gB)) {
        if (scan_pair_items(false)) return true;
        static_snapshots_.clear();
        return false;
    }

    // 见证槽只决定何时尝试重建。恢复时仍从当前侧表完整构建索引。
    if (watch.group == gA || watch.group == gB) {
        if (watch.mode == watch_mode::slot) {
            auto& key = watch.key;
            // 热重载会清空池集合，原来的池号也可能失效。
            const auto* pool = key.pool_id < pools_.pool_count() ? &pools_.pool(key.pool_id) : nullptr;
            const auto* c = pool ? pool->try_get_slot(key.container_slot, key.gen) : nullptr;
            const auto* e = pool ? pool->side_table().find(key.container_slot) : nullptr;
            if (!c || !e || c->group != watch.group) {
                watch.mode = watch_mode::topology;
                watch.item_count = item_count_;
                return false;
            }
            const auto current = static_key::from(key.pool_id, key.gen, key.global_ordinal, *c, *e);
            if (current != key) {
                key = current;
                return false;
            }
        } else if (watch.mode == watch_mode::topology && watch.item_count != item_count_) {
            watch.item_count = item_count_;
            return false;
        }
    }
    watch.mode = watch_mode::none;
    return build_static_index(gA, gB);
}

bool collision_world::build_static_index(std::uint8_t gA, std::uint8_t gB) {
    static_snapshots_.clear();
    std::size_t count_a = 0, count_b = 0;
    for (std::uint32_t p = 0; p < pools_.pool_count(); ++p) {
        const auto& pool = pools_.pool(p);
        const auto& side = pool.side_table();
        for (std::size_t i = 0; i < side.size(); ++i) {
            const auto group = pool.at(side.at(i).container).group;
            count_a += group == gA;
            count_b += group == gB;
        }
    }
    const auto count = std::max(count_a, count_b);
    if (count < 4 * (item_count_ - count)) return false;
    static_group_ = count_a > count_b ? gA : gB;
    static_snapshots_.reserve(count);
    dynamic_items_.reserve(item_count_ - count);
    scan_pair_items(true);

    // 与 check_one 共用构建期的跨度和填充游标，持久索引彼此独立。
    indexed_items_.clear();
    indexed_items_.reserve(count);
    std::uint64_t records = 0;
    cell_span bounds{};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& snap = static_snapshots_[i];
        const auto& hot = snap.hot;
        const auto span = grid_.quantize(hit_world_aabb(snap.key.shape(), hot.x, hot.y, hot.rot));
        if (span.width() == 0) continue;
        if (records == 0) bounds = span;
        bounds.x0 = std::min(bounds.x0, span.x0);
        bounds.y0 = std::min(bounds.y0, span.y0);
        bounds.x1 = std::max(bounds.x1, span.x1);
        bounds.y1 = std::max(bounds.y1, span.y1);
        records += static_cast<std::uint64_t>(span.width() * span.height());
        indexed_items_.emplace_back(i, span);
    }
    const auto width = static_cast<std::uint64_t>(bounds.width());
    const auto height = static_cast<std::uint64_t>(bounds.height());
    if (width > std::max<std::uint64_t>(4096, 4 * records) / height) {
        static_snapshots_.clear();
        return false;
    }
    const auto area = static_cast<std::size_t>(width * height);
    static_dense_bounds_ = bounds;
    static_cell_starts_.assign(area, {});
    static_offsets_.assign(area + 1, 0);
    for (const auto& item : indexed_items_) {
        item.second.each([&](auto x, auto y, auto starts) {
            const auto cell = index_in(bounds, x, y);
            ++static_cell_starts_[cell][starts];
            ++static_offsets_[cell + 1];
        });
    }
    std::partial_sum(static_offsets_.begin(), static_offsets_.end(), static_offsets_.begin());
    dense_cursor_.assign(static_offsets_.begin(), static_offsets_.end() - 1);
    static_entries_.resize(static_cast<std::size_t>(records));
    for (const auto& [idx, span] : indexed_items_) {
        span.each([&](auto x, auto y, auto starts) {
            static_entries_[dense_cursor_[index_in(bounds, x, y)]++] = {idx, starts};
        });
    }
    static_base_candidates_ = 0;
    for (const auto& starts : static_cell_starts_) static_base_candidates_ += cell_unique_pairs(starts);
    dyn_cell_stamp_.assign(area, 0);
    dyn_cell_starts_.resize(area);
    ++static_builds_;
    return true;
}

void collision_world::probe_static_index(std::uint8_t gA, std::uint8_t gB,
                                         std::vector<handle>& out_hits) {
    if (++dyn_stamp_ == 0) {
        std::fill(dyn_cell_stamp_.begin(), dyn_cell_stamp_.end(), 0);
        ++dyn_stamp_;
    }
    touched_dense_cells_.clear();
    oob_dyn_cells_.clear();
    ordered_hits_.clear();
    const auto bounds = static_dense_bounds_;
    const bool static_first = static_group_ == gA;
    const auto partner = static_first ? gB : gA;
    for (const auto& d : dynamic_items_) {
        const auto span = grid_.quantize(hit_world_aabb(d.e, d.x, d.y, d.rot));
        const auto cbox = hit_conservative_aabb(d.e, d.x, d.y, d.rot);
        span.each([&](auto x, auto y, auto starts) {
            if (x < bounds.x0 || x > bounds.x1 || y < bounds.y0 || y > bounds.y1) {
                oob_dyn_cells_.push_back({cell_key(x, y), starts});
                return;
            }
            const auto cell = index_in(bounds, x, y);
            if (dyn_cell_stamp_[cell] != dyn_stamp_) {
                dyn_cell_stamp_[cell] = dyn_stamp_;
                dyn_cell_starts_[cell] = static_cell_starts_[cell];
                touched_dense_cells_.push_back(cell);
            }
            ++dyn_cell_starts_[cell][starts];
            if (d.group != partner) return;
            for (auto i = static_offsets_[cell]; i < static_offsets_[cell + 1]; ++i) {
                const auto& entry = static_entries_[i];
                if ((starts | entry.starts) != 3) continue;
                const auto& snap = static_snapshots_[entry.static_idx];
                const auto& s = snap.hot;
                if (!boxes_overlap(cbox, s.cbox)) continue;
                // 椭圆的保守退化取决于参数顺序。窄相按侧表序，输出按请求序。
                const auto a = snap.key.global_ordinal, b = d.global_ordinal;
                const auto shape = snap.key.shape();
                const bool hit = a < b
                    ? hit_overlap(shape, s.x, s.y, s.rot, d.e, d.x, d.y, d.rot)
                    : hit_overlap(d.e, d.x, d.y, d.rot, shape, s.x, s.y, s.rot);
                if (hit) {
                    const auto key = (std::uint64_t{std::min(a, b)} << 32) | std::max(a, b);
                    ordered_hits_.push_back({key, static_first ? snap.h : d.h, static_first ? d.h : snap.h});
                }
            }
        });
    }
    candidate_count_ = static_base_candidates_;
    for (const auto cell : touched_dense_cells_) {
        candidate_count_ += cell_unique_pairs(dyn_cell_starts_[cell]) - cell_unique_pairs(static_cell_starts_[cell]);
    }
    const auto by_key = [](const auto& a, const auto& b) { return a.key < b.key; };
    std::sort(oob_dyn_cells_.begin(), oob_dyn_cells_.end(), by_key);
    for (auto it = oob_dyn_cells_.begin(); it != oob_dyn_cells_.end();) {
        const auto key = it->key;
        cell_starts counts{};
        do {
            ++counts[it->starts];
            ++it;
        } while (it != oob_dyn_cells_.end() && it->key == key);
        candidate_count_ += cell_unique_pairs(counts);
    }
    std::sort(ordered_hits_.begin(), ordered_hits_.end(), by_key);
    out_hits.reserve(2 * ordered_hits_.size());
    for (const auto& hit : ordered_hits_) {
        out_hits.push_back(hit.a);
        out_hits.push_back(hit.b);
    }
}

void collision_world::collect_single_pair(std::uint8_t gA, std::uint8_t gB,
                                          std::vector<handle>& out_hits) {
    out_hits.clear();
    item_count_ = 0;
    for (std::uint32_t p = 0; p < pools_.pool_count(); ++p) {
        item_count_ += pools_.pool(p).side_table().size();
    }
    if (gA != gB && item_count_ >= 256 && prepare_static_index(gA, gB)) {
        probe_static_index(gA, gB, out_hits);
        return;
    }
    rebuild();
    check(gA, gB, [](void* user, handle a, handle b) {
        auto& hits = *static_cast<std::vector<handle>*>(user);
        hits.push_back(a);
        hits.push_back(b);
    }, &out_hits, true);
}

bool collision_world::quantize(hit_aabb box, cell_span& span) const noexcept {
    const float cell = grid_.cell_size();
    const auto coord = [cell](float bound, std::int32_t& out) {
        const float scaled = bound / cell;
        if (!(scaled >= -1.0e8f && scaled <= 1.0e8f)) return false;
        out = static_cast<std::int32_t>(std::floor(scaled));
        return true;
    };
    return coord(box.min_x, span.x0) && coord(box.min_y, span.y0) &&
           coord(box.max_x, span.x1) && coord(box.max_y, span.y1) &&
           span.width() > 0 && span.height() > 0;
}

std::size_t collision_world::dense_index(std::int32_t x, std::int32_t y) const noexcept {
    return static_cast<std::size_t>(
        (y - dense_bounds_.y0) * dense_bounds_.width() + (x - dense_bounds_.x0));
}

std::pair<std::size_t, std::size_t>
collision_world::cell_slice(std::int32_t x, std::int32_t y) const noexcept {
    if (!dense_offsets_.empty()) {
        if (x < dense_bounds_.x0 || x > dense_bounds_.x1 ||
            y < dense_bounds_.y0 || y > dense_bounds_.y1) return {};
        const auto i = dense_index(x, y);
        return {dense_offsets_[i], dense_offsets_[i + 1]};
    }
    const auto key = cell_key(x, y);
    const auto it = std::lower_bound(sparse_cells_.begin(), sparse_cells_.end(), key,
        [](const sparse_cell& cell, std::uint64_t k) { return cell.key < k; });
    if (it == sparse_cells_.end() || it->key != key) return {};
    return {it->start, it->end};
}

void collision_world::build_check_one_index(std::uint64_t pose_epoch) {
    dense_offsets_.clear();
    sparse_entries_.clear();
    sparse_cells_.clear();
    csr_entries_.clear();
    large_items_.clear();
    indexed_items_.clear();
    stamps_.resize(items_.size());
    query_candidates_.reserve(items_.size());

    cell_span bounds{100000000, 100000000, -100000000, -100000000};
    std::uint64_t count = 0;
    for (std::uint32_t idx = 0; idx < items_.size(); ++idx) {
        if (pose_epoch != built_pose_epoch_) {
            const auto& item = items_[idx];
            const auto* c = item.pool->try_get_slot(item.index, item.gen);
            if (c == nullptr) continue;
            hot_[idx] = make_hot(item.e, *c);
        }
        cell_span span{};
        if (!quantize(hot_[idx].cbox, span) || span.width() > 16 ||
            span.height() > 16 || span.width() * span.height() > 64) {
            large_items_.push_back(idx);
            continue;
        }
        count += static_cast<std::uint64_t>(span.width() * span.height());
        bounds.x0 = std::min(bounds.x0, span.x0);
        bounds.y0 = std::min(bounds.y0, span.y0);
        bounds.x1 = std::max(bounds.x1, span.x1);
        bounds.y1 = std::max(bounds.y1, span.y1);
        indexed_items_.emplace_back(idx, span);
    }

    const auto for_each_cell = [&](auto visit) {
        for (const auto& [idx, span] : indexed_items_) {
            for (auto y = span.y0; y <= span.y1; ++y) {
                for (auto x = span.x0; x <= span.x1; ++x) visit(x, y, idx);
            }
        }
    };
    if (count != 0) {
        const auto area = static_cast<std::uint64_t>(bounds.width() * bounds.height());
        if (area <= std::max<std::uint64_t>(4096, 4 * count)) {
            dense_bounds_ = bounds;
            dense_offsets_.resize(static_cast<std::size_t>(area) + 1);
            for_each_cell([&](auto x, auto y, auto) { ++dense_offsets_[dense_index(x, y) + 1]; });
            std::partial_sum(dense_offsets_.begin(), dense_offsets_.end(), dense_offsets_.begin());
            dense_cursor_.assign(dense_offsets_.begin(), dense_offsets_.end() - 1);
            csr_entries_.resize(static_cast<std::size_t>(count));
            for_each_cell([&](auto x, auto y, auto idx) {
                csr_entries_[dense_cursor_[dense_index(x, y)]++] = {idx, hot_[idx].group};
            });
        } else {
            sparse_entries_.reserve(static_cast<std::size_t>(count));
            csr_entries_.reserve(static_cast<std::size_t>(count));
            for_each_cell([&](auto x, auto y, auto idx) {
                sparse_entries_.push_back({cell_key(x, y), idx});
            });
            std::sort(sparse_entries_.begin(), sparse_entries_.end(),
                [](const sparse_entry& a, const sparse_entry& b) {
                    return a.key == b.key ? a.idx < b.idx : a.key < b.key;
                });
            for (const auto& [key, idx] : sparse_entries_) {
                if (sparse_cells_.empty() || sparse_cells_.back().key != key) {
                    const auto start = csr_entries_.size();
                    sparse_cells_.push_back({key, start, start});
                }
                csr_entries_.push_back({idx, hot_[idx].group});
                ++sparse_cells_.back().end;
            }
        }
    }
    check_one_pose_epoch_ = pose_epoch;
    check_one_index_valid_ = true;
}

void collision_world::check_one(handle h, std::uint8_t gB, report_fn fn,
                                void* user) {
    ++check_one_calls_since_rebuild_;
    const auto* c = pools_.try_get_const(h);
    if (c == nullptr) return;

    const auto index = handle_index(h);
    const auto& side = pools_.pool(handle_pool(h)).side_table();
    const auto* e = side.find(index);
    if (e == nullptr) {
        fail_internal("check_one：句柄 " + std::to_string(h) +
                      " 没有判定条目Rcollides=false 或侧表未同步）");
    }

    hit_entry source_hit = *e;
    const auto report = [&](std::uint32_t idx) {
        const auto& item = items_[idx];
        if (item.h == h) return false;
        const auto* cb = item.pool->try_get_slot(item.index, item.gen);
        if (cb == nullptr || cb->group != gB) return false;
        if (!hit_overlap(source_hit, c->x, c->y, c->rot, item.e, cb->x, cb->y,
                         cb->rot)) return false;
        fn(user, h, item.h);
        if (const auto* current = side.find(index)) source_hit = *current;
        return true;
    };
    const auto scan = [&](std::uint32_t start) {
        for (auto idx = start; idx < items_.size(); ++idx) report(idx);
    };
    if (check_one_index_in_use_ || items_.size() < 64 ||
        (expected_check_one_queries_ < 2 && check_one_calls_since_rebuild_ < 2)) {
        scan(0);
        return;
    }
    const auto qbox = hit_conservative_aabb(source_hit, c->x, c->y, c->rot);
    cell_span span{};
    if (!quantize(qbox, span) || span.width() * span.height() > 256) {
        scan(0);
        return;
    }
    const auto epoch = pools_.pose_epoch_sum();
    if (!check_one_index_valid_ || epoch != check_one_pose_epoch_) {
        build_check_one_index(epoch);
    }
    // Nested native callbacks share the world, so they scan instead of
    // overwriting the active query's CSR scratch.
    struct active_query {
        bool& active;
        explicit active_query(bool& flag) : active(flag) { active = true; }
        ~active_query() { active = false; }
    } active(check_one_index_in_use_);

    // A report can change the source shape or bring an omitted target into range.
    const auto report_indexed = [&](std::uint32_t idx) {
        const auto previous = source_hit;
        if (!report(idx)) return false;
        if (pools_.pose_epoch_sum() == epoch &&
            previous.kind == source_hit.kind && previous.a == source_hit.a &&
            previous.b == source_hit.b && previous.ox == source_hit.ox &&
            previous.oy == source_hit.oy) return false;
        scan(idx + 1);
        return true;
    };
    if (span.x0 == span.x1 && span.y0 == span.y1 && large_items_.empty()) {
        const auto [start, end] = cell_slice(span.x0, span.y0);
        for (auto i = start; i < end; ++i) {
            const auto [idx, group] = csr_entries_[i];
            if (group == gB && boxes_overlap(qbox, hot_[idx].cbox) && report_indexed(idx)) return;
        }
        return;
    }

    if (++query_stamp_ == 0) {
        std::fill(stamps_.begin(), stamps_.end(), 0);
        ++query_stamp_;
    }
    query_candidates_.clear();
    const auto gather = [&](std::uint32_t idx, std::uint8_t group) {
        if (group == gB && stamps_[idx] != query_stamp_ &&
            boxes_overlap(qbox, hot_[idx].cbox)) {
            stamps_[idx] = query_stamp_;
            query_candidates_.push_back(idx);
        }
    };
    for (auto idx : large_items_) gather(idx, hot_[idx].group);
    for (auto y = span.y0; y <= span.y1; ++y) {
        for (auto x = span.x0; x <= span.x1; ++x) {
            const auto [start, end] = cell_slice(x, y);
            for (auto i = start; i < end; ++i) {
                const auto [idx, group] = csr_entries_[i];
                gather(idx, group);
            }
        }
    }
    std::sort(query_candidates_.begin(), query_candidates_.end());
    for (auto idx : query_candidates_) {
        if (report_indexed(idx)) return;
    }
}

} // namespace wag::container
