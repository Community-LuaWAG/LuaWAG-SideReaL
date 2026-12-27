// =============================================================================
// container/pool.cpp
//
// 单池与多池的实现。规则出处见 pool.hpp 顶部（/ /）。
//
// 【本文件只做四件事】
// 分配、查询、标记 dead、帧末回收。
// 它**不**知道 class、img、碰撞、渲染 —— 那些是上层的事。
// =============================================================================

#include "container/pool.hpp"

#include "error/error.hpp"
#include "log/log.hpp"

#include <string>
#include <cstdint>
#include <cstdlib>
#include <utility>

namespace wag::container {
namespace {

/// 新槽位的初始值。
/// 【默认值来自字段表】sx/sy 默认 1.0；visible 默认可见；
/// 其余为 0（img=0 表示无贴图，class_id 由 spawn 写入）。
void reset_container(container& c) noexcept {
    c = container{};
    c.sx = 1.0f;
    c.sy = 1.0f;
    c.rgba = 0xFFFFFFFFu;
    c.visible = 1;
}

/// 80% 阈值：32767 × 0.8 = 26213.6 ⇒ 向上取整 26214（"达 80%"）。
constexpr std::uint32_t warning_threshold =
    (pool_capacity * 8u + 9u) / 10u;

std::string pool_full_message(const std::string& name, std::uint32_t alive) {
 //：错误信息必须含池名 / 容量 / 当前存活数
    return "[池] " + name + " 已满：容量 32767，存活 " + std::to_string(alive) +
           "（多池是强制的结构：请为该类容器另开一池）";
}

[[noreturn]] void fail_bad_handle(const container_pool& pool, handle h,
                                  const char* why) {
    fail_internal("容器句柄失效：池「" + pool.name() + "」，下标 " +
                  std::to_string(handle_index(h)) + "，" + why +
                  "（handle=" + std::to_string(h) + "）");
}

} // namespace

const char* handle_failure_name(handle_failure f) noexcept {
 // 【措辞与 get() 的诊断逐条对齐】两处说的是同一件事，就不该有两种说法。
 // get() 那边是 fail_bad_handle(*this, h, "容器已销毁") 之类；
 // 这里是给它一个"不报错"的读法。将来 get() 改用本函数时，措辞自然统一。
    switch (f) {
    case handle_failure::none:
        return "有效";
    case handle_failure::invalid_handle:
        return "句柄为 0（invalid_handle）";
    case handle_failure::bad_pool:
        return "池 id 不存在，或与所属池不符";
    case handle_failure::bad_index:
        return "下标越界";
    case handle_failure::dead:
        return "容器已销毁";
    case handle_failure::stale_generation:
        return "代号不匹配（旧句柄）";
    }
    return "未知的失效原因";
}

// -----------------------------------------------------------------------------
// container_pool
// -----------------------------------------------------------------------------

container_pool::container_pool(std::uint32_t pool_id, std::string name)
    : pool_id_(pool_id), name_(std::move(name)) {
 // 一次性分配：容量固定 ⇒ 之后没有任何扩容/搬迁
 // 【data_ 必须与 meta_ 同长】try_allocate 直接 data_[idx]；
 // 只 resize meta_ 会让第一次 spawn 就下标访问空 vector（灾难恢复时丢过这一行）。
    data_.resize(pool_capacity);
    meta_.resize(pool_capacity);

 // 空闲表从大到小填，于是 back() 先给出下标 0（诊断时更直观）
    free_.reserve(pool_capacity);
    for (std::uint32_t i = pool_capacity; i > 0; --i) {
        free_.push_back(i - 1);
    }
}

container* container_pool::try_allocate(handle& out) noexcept {
    out = invalid_handle;
    if (free_.empty()) {
 // 没有空位：可能是"全活"也可能是"全活+待回收"。
 // 两种都算满（：待死槽不算空位）。
        return nullptr;
    }

    const std::uint32_t idx = free_.back();
    free_.pop_back();

    slot_meta& m = meta_[idx];
    m.state = 1; // 存活
    const auto word = idx >> 6;
    const auto bit = std::uint64_t{1} << (idx & 63u);
    live_bits_[word] |= bit;
    occupied_bits_[word] |= bit;
    if (word > max_occupied_word_) max_occupied_word_ = word;

    container& c = data_[idx];
    reset_container(c);

    ++alive_;
    if (alive_ > peak_) {
        peak_ = alive_;
    }

    out = make_handle(pool_id_, idx, m.gen);
    ++all_epoch_;
    ++pose_epoch_;
    ++topology_epoch_;
    ++group_epoch_[0];
    check_warning_();
    return &c;
}

container* container_pool::allocate(handle& out) {
    container* c = try_allocate(out);
    if (c == nullptr) {
        fail_internal(full_message());
    }
    return c;
}

std::string container_pool::full_message() const {
 // 【消息只在这里拼一次】allocate 与交界处都从这里取（见 pool.hpp 的说明）。
    return pool_full_message(name_, alive_);
}

container* container_pool::get(handle h) {
    const container* c = get_const_(h);
    ++all_epoch_;
    ++pose_epoch_;
    ++raw_mutable_epoch_;
    return const_cast<container*>(c);
}

void container_pool::write_container(handle h, const container& next) {
    auto& slot = *const_cast<container*>(get_const_(h));
    const auto old_group = slot.group;
    slot = next;
    ++all_epoch_;
    ++pose_epoch_;
    ++group_epoch_[old_group];
    if (next.group != old_group) ++group_epoch_[next.group];
}

const container* container_pool::get_const_(handle h) const {
    const container* c = try_get_const(h);
    if (c != nullptr) {
        return c;
    }

 // 逐种原因报清楚：同一个"取不到"有四种完全不同的成因
    if (h == invalid_handle) {
        fail_bad_handle(*this, h, "句柄为 0（invalid_handle）");
    }
    if (handle_pool(h) != pool_id_) {
        fail_bad_handle(*this, h, "池 id 与本池不符");
    }
    const std::uint32_t idx = handle_index(h);
    if (idx >= pool_capacity) {
        fail_bad_handle(*this, h, "下标越界");
    }
    if (meta_[idx].state != 1) {
        fail_bad_handle(*this, h, "容器已销毁");
    }
    fail_bad_handle(*this, h, "代号不匹配（旧句柄）");
}

void container_pool::kill(handle h) {
 // 经 get 校验：无效句柄在这里就 L3，不会静默漏过
    (void)get_const_(h);
    const std::uint32_t idx = handle_index(h);

    slot_meta& m = meta_[idx];
    if (m.state == 2) {
 // 同一帧重复 kill：第二次是脚本错误，必须报出来（不静默）
        fail_internal("容器被重复销毁：池「" + name_ + "」，下标 " +
                      std::to_string(idx) + "（同一帧 kill 两次）");
    }
    dead_.push_back(idx);
    m.state = 2;
    ++all_epoch_;
    ++topology_epoch_;
    ++group_epoch_[data_[idx].group];
    live_bits_[idx >> 6] &= ~(std::uint64_t{1} << (idx & 63u));
 // alive_ 不变：标记 dead 的槽在帧末回收前仍然占用
}

object_counts container_pool::count_objects(
    std::optional<std::uint8_t> group) const noexcept {
    if (alive_ == 0) return {};
    object_counts n;
    if (!group) {
        n.occupied = alive_;
        n.live = alive_ - static_cast<std::uint32_t>(dead_.size());
        for_each_live([&n](const container& c) {
            n.renderable += c.visible != 0 && c.img != 0;
        });
        return n;
    }
    for (std::uint32_t w = 0; w <= max_occupied_word_; ++w) {
        for (auto bits = occupied_bits_[w]; bits != 0; bits &= bits - 1) {
            const auto bit = static_cast<std::uint32_t>(std::countr_zero(bits));
            const container& c = data_[64u * w + bit];
            if (c.group != *group) continue;

            ++n.occupied;
            if ((live_bits_[w] & (std::uint64_t{1} << bit)) != 0) {
                ++n.live;
                n.renderable += c.visible != 0 && c.img != 0;
            }
        }
    }
    return n;
}

object_counts container_pool_set::count_objects(
    std::uint32_t pool_id, std::optional<std::uint8_t> group) const {
    return pool(pool_id).count_objects(group);
}

object_counts container_pool_set::count_objects_all(
    std::optional<std::uint8_t> group) const noexcept {
    object_counts total;
    for (const auto& p : pools_) {
        if (p->alive_count() == 0) {
            continue;
        }
        const object_counts n = p->count_objects(group);
        total.live += n.live;
        total.occupied += n.occupied;
        total.renderable += n.renderable;
    }
    return total;
}

void container_pool::recycle_dead(std::vector<recycled_record>* out) {
    if (!dead_.empty()) {
        ++all_epoch_;
        ++pose_epoch_;
        ++topology_epoch_;
    }
    for (const std::uint32_t idx : dead_) {
        slot_meta& m = meta_[idx];
        if (out != nullptr) {
 //：del 拿到的是"回收前"仍然有效的句柄（gen 尚未 +1）。
            out->push_back(recycled_record{data_[idx].class_id,
                                           make_handle(pool_id_, idx, m.gen)});
        }
        m.state = 0;
        m.gen = next_gen(m.gen);
        free_.push_back(idx);
        occupied_bits_[idx >> 6] &= ~(std::uint64_t{1} << (idx & 63u));
        --alive_;
    }
    dead_.clear();
    while (max_occupied_word_ > 0 && occupied_bits_[max_occupied_word_] == 0) {
        --max_occupied_word_;
    }
    check_warning_();
}

void container_pool::check_warning_() {
    if (alive_ >= warning_threshold) {
        if (!warned_) {
            warned_ = true;
            ++warn_entries_;
 //：每次进入该区间只记一次；信息含池名与 n / 32767
            log::record("池", "" + name_ + " 达 80%（" + std::to_string(alive_) +
                        " / 32767）");
        }
    } else {
        warned_ = false;
    }
}

// -----------------------------------------------------------------------------
// container_pool_set
// -----------------------------------------------------------------------------

std::uint32_t container_pool_set::create_pool(std::string name) {
    const std::uint32_t id = static_cast<std::uint32_t>(pools_.size());
    if (id >= max_pools) {
        fail_internal("容器池数量已达上限 4096（池 id 为 u12，且永不复用）");
    }
    pools_.push_back(std::make_unique<container_pool>(id, std::move(name)));
    return id;
}

void container_pool_set::clear_all() noexcept {
 // /：只在热重载代际边界调用。
 // pools_.size() 就是下一个池 id 的来源 ⇒ clear 后 id 从 0 重新开始。
 // 不派发 del / kill：旧 Lua 即将关闭，回调没有落脚点。
    pools_.clear();
    recycled_.clear();
    ++generation_;
}

void container_pool_set::reset_classes() noexcept {
 // /：只清类存在位；分派器引用由 script::state 的重载事务清。
    classes_.clear();
}

container* container_pool_set::allocate(std::uint32_t pool_id, handle& out) {
    if (pool_id >= pools_.size()) {
        out = invalid_handle;
        fail_internal("容器池 id 不存在：" + std::to_string(pool_id) +
                      "（当前池数 " + std::to_string(pools_.size()) + "）");
    }
    return pools_[pool_id]->allocate(out);
}

container_pool& container_pool_set::pool_for_handle(handle h) {
    const std::uint32_t id = handle_pool(h);
    if (id >= pools_.size()) {
        fail_internal("容器句柄失效：池 id " + std::to_string(id) +
                      " 不存在（handle=" + std::to_string(h) + "）");
    }
    return *pools_[id];
}

container* container_pool_set::get(handle h) {
    return pool_for_handle(h).get(h);
}

void container_pool_set::write_container(handle h, const container& next) {
    pool_for_handle(h).write_container(h, next);
}

const container* container_pool_set::try_get_const(handle h) const noexcept {
    const auto id = handle_pool(h);
    return id < pools_.size() ? pools_[id]->try_get_const(h) : nullptr;
}

std::uint64_t container_pool_set::all_epoch_sum() const noexcept {
    std::uint64_t total = 0;
    for (const auto& p : pools_) total += p->all_epoch();
    return total;
}

std::uint64_t container_pool_set::pose_epoch_sum() const noexcept {
    std::uint64_t total = 0;
    for (const auto& p : pools_) total += p->pose_epoch();
    return total;
}

void container_pool_set::kill(handle h) {
    pool_for_handle(h).kill(h);
}

void container_pool_set::recycle_dead() {
    recycled_.clear();
    for (auto& p : pools_) {
        p->recycle_dead(&recycled_);
    }
}

container_pool& container_pool_set::pool(std::uint32_t id) {
    if (id >= pools_.size()) {
        fail_internal("容器池 id 不存在：" + std::to_string(id) + "（当前池数 " +
                      std::to_string(pools_.size()) + "）");
    }
    return *pools_[id];
}

const container_pool& container_pool_set::pool(std::uint32_t id) const {
    if (id >= pools_.size()) {
        fail_internal("容器池 id 不存在：" + std::to_string(id) + "（当前池数 " +
                      std::to_string(pools_.size()) + "）");
    }
    return *pools_[id];
}

} // namespace wag::container
