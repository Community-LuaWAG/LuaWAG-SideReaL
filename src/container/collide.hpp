// =============================================================================
// container/collide.hpp
//
// 碰撞胶水：侧表→ 宽相（均匀网格）→ 窄相→ 报告。
//
// 【它不做的事】
// · 不决定"删不删 / 掉不掉血 / 算不算命中"（：引擎只报告）
// · 不持久化组对规则（：每帧由脚本声明检哪两组）
// · 不解释 group（：不透明标签，只做相等比较）
//
// 单组对收集可复用逐项验证过的多数侧网格。带回调的 check 仍按 rebuild 的快照执行。
// =============================================================================

#pragma once

#include "container/broad.hpp"
#include "container/hit.hpp"
#include "container/pool.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace wag::container {

class collision_world {
public:
    using report_fn = void (*)(void* user, handle a, handle b);

    collision_world(container_pool_set& pools, float cell_size);

 /// 帧初：把各池侧表里的条目投影成网格条目。
    void rebuild();
    /// 仅当本帧只有 check_one 请求时调用；不构建它用不到的网格。
    void rebuild_for_check_one(std::size_t expected_queries = 0);
    void hint_check_one_queries(std::size_t n) noexcept { expected_check_one_queries_ = n; }

 /// 检 group A 与 group B；每对命中调用一次 fn（按句柄升序的报告顺序不保证，
 /// 但**同一对每帧最多一次**）。
    /// single_request 仅用于整轮唯一的组对，要求自 rebuild 起组标签未变。
    void check(std::uint8_t gA, std::uint8_t gB, report_fn fn, void* user,
               bool single_request = false);

 /// 一侧只有一个容器时的快路径（的 check_one）。
    void check_one(handle h, std::uint8_t gB, report_fn fn, void* user);

    /// 独立结算整轮唯一组对，按报告顺序覆盖扁平输出。
    void collect_single_pair(std::uint8_t gA, std::uint8_t gB, std::vector<handle>& out_hits);
    [[nodiscard]] std::vector<handle>& hit_buffer() noexcept { return hit_buffer_; }
    [[nodiscard]] std::uint64_t static_build_count() const noexcept { return static_builds_; }
    [[nodiscard]] std::size_t item_count() const noexcept { return item_count_; }
    [[nodiscard]] std::uint64_t candidate_count() const noexcept { return candidate_count_; }

private:
    void rebuild_(bool build_grid);

    struct item_ref {
        handle h;
        const container_pool* pool;
        std::uint32_t index;
        std::uint32_t gen;
        hit_entry e;
    };

    struct item_hot {
        hit_aabb cbox;
        float x, y, rot;
        std::uint8_t group;
        std::uint8_t pad[3]{};
    };
    static_assert(sizeof(item_hot) == 32);

    struct static_key {
        std::uint32_t pool_id, container_slot, gen, global_ordinal;
        std::uint32_t x_bits, y_bits, rot_bits;
        hit_kind kind;
        std::uint32_t a_bits, b_bits, ox_bits, oy_bits;
        bool operator==(const static_key&) const = default;
        static static_key from(std::uint32_t pool_id, std::uint32_t gen, std::uint32_t ordinal,
                               const container& c, const hit_entry& e) noexcept;
        [[nodiscard]] hit_entry shape() const noexcept;
    };
    enum class watch_mode { none, slot, topology };
    struct static_watch {
        watch_mode mode = watch_mode::none;
        std::uint8_t group = 0;
        static_key key{};
        std::size_t item_count = 0;
    };
    struct static_snapshot {
        static_key key;
        handle h;
        item_hot hot;
    };
    struct static_entry {
        std::uint32_t static_idx;
        std::uint8_t starts;
    };
    static_assert(sizeof(static_entry) == 8);
    struct dynamic_item {
        handle h;
        hit_entry e;
        float x, y, rot;
        std::uint32_t global_ordinal;
        std::uint8_t group;
    };
    struct dynamic_cell {
        std::uint64_t key;
        std::uint8_t starts;
    };
    struct ordered_hit {
        std::uint64_t key;
        handle a, b;
    };
    struct csr_entry {
        std::uint32_t idx;
        std::uint8_t group;
    };
    struct sparse_entry {
        std::uint64_t key;
        std::uint32_t idx;
    };
    struct sparse_cell {
        std::uint64_t key;
        std::size_t start, end;
    };

    [[nodiscard]] static item_hot make_hot(const hit_entry& e, const container& c) noexcept;
    [[nodiscard]] bool quantize(hit_aabb box, cell_span& span) const noexcept;
    [[nodiscard]] std::size_t dense_index(std::int32_t x, std::int32_t y) const noexcept;
    [[nodiscard]] std::pair<std::size_t, std::size_t>
    cell_slice(std::int32_t x, std::int32_t y) const noexcept;
    void build_check_one_index(std::uint64_t pose_epoch);
    bool scan_pair_items(bool building);
    bool prepare_static_index(std::uint8_t gA, std::uint8_t gB);
    bool build_static_index(std::uint8_t gA, std::uint8_t gB);
    void probe_static_index(std::uint8_t gA, std::uint8_t gB, std::vector<handle>& out_hits);

    container_pool_set& pools_;
    uniform_grid grid_;
    std::vector<item_ref> items_;
    std::vector<item_hot> hot_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pairs_;
    bool pairs_valid_ = false;
    std::size_t item_count_ = 0;
    std::uint64_t candidate_count_ = 0;
    std::uint64_t built_all_epoch_ = 0;
    std::uint64_t built_pose_epoch_ = 0;

    std::vector<handle> hit_buffer_;
    std::uint8_t static_group_ = 0;
    static_watch static_watch_;
    std::uint64_t static_builds_ = 0;
    std::uint64_t static_base_candidates_ = 0;
    cell_span static_dense_bounds_{};
    std::vector<static_snapshot> static_snapshots_;
    std::vector<cell_starts> static_cell_starts_;
    std::vector<std::size_t> static_offsets_;
    std::vector<static_entry> static_entries_;
    std::vector<dynamic_item> dynamic_items_;
    std::uint32_t dyn_stamp_ = 0;
    std::vector<std::uint32_t> dyn_cell_stamp_;
    std::vector<cell_starts> dyn_cell_starts_;
    std::vector<std::size_t> touched_dense_cells_;
    std::vector<dynamic_cell> oob_dyn_cells_;
    std::vector<ordered_hit> ordered_hits_;

    std::size_t expected_check_one_queries_ = 0;
    std::size_t check_one_calls_since_rebuild_ = 0;
    bool check_one_index_valid_ = false;
    bool check_one_index_in_use_ = false;
    std::uint64_t check_one_pose_epoch_ = 0;
    cell_span dense_bounds_{};
    std::vector<std::size_t> dense_offsets_;
    std::vector<std::size_t> dense_cursor_;
    std::vector<std::pair<std::uint32_t, cell_span>> indexed_items_;
    std::vector<sparse_entry> sparse_entries_;
    std::vector<sparse_cell> sparse_cells_;
    std::vector<csr_entry> csr_entries_;
    std::vector<std::uint32_t> large_items_;
    std::vector<std::uint32_t> stamps_;
    std::vector<std::uint32_t> query_candidates_;
    std::uint32_t query_stamp_ = 0;
};

} // namespace wag::container
