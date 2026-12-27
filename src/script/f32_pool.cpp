#include "script/f32_pool.hpp"

#if defined(WAG_HAVE_LUAJIT)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace wag::script::f32_pool {
namespace {

inline void pause_cpu() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

#if defined(_WIN32)
// Windows can park individual cores between frames. Allow migration across
// the entire performance class, within the process's allowed processors.
DWORD_PTR performance_mask() {
    DWORD_PTR allowed, system;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system)) return 0;
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (!bytes) return 0;
    auto data = std::make_unique<unsigned char[]>(bytes);
    auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.get());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, info, &bytes)) return 0;
    PROCESSOR_NUMBER caller;
    GetCurrentProcessorNumberEx(&caller);
    DWORD_PTR mask = 0;
    int best = 0;
    for (DWORD offset = 0; offset < bytes; offset += info->Size) {
        info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.get() + offset);
        const auto& core = info->Processor;
        const auto& group = core.GroupMask[0];
        if (group.Group != caller.Group || !(group.Mask & allowed) || !core.EfficiencyClass) continue;
        if (core.EfficiencyClass > best) {
            best = core.EfficiencyClass;
            mask = 0;
        }
        if (core.EfficiencyClass == best) mask |= group.Mask & allowed;
    }
    return mask;
}
#endif

class Pool {
    // The low nibble counts unclaimed slices plus the caller's reserved slice.
    // 1 means drained, 0 means shutdown after the first publication.
    alignas(64) std::atomic<std::uint64_t> gen_{0};
    alignas(64) Task task_;
    void* context_;
#if defined(__x86_64__) || defined(_M_X64)
    unsigned mxcsr_;
#endif
    alignas(64) std::atomic<int> completed_{0};
    alignas(64) std::atomic<int> parked_{0};
    alignas(64) std::thread workers_[max_participants - 1];

    void publish(int participants) {
        const auto next = (gen_.load(std::memory_order_relaxed) & ~std::uint64_t{15}) + 16;
        // Paired SC operations here and before blocking prevent both sides
        // missing each other (store buffering across gen_ and parked_).
        gen_.store(next | participants, std::memory_order_seq_cst);
        if (parked_.load(std::memory_order_seq_cst)) {
#if defined(_WIN32)
            WakeByAddressAll(&gen_);
#else
            gen_.notify_all();
#endif
        }
    }

    std::uint64_t wait_next(std::uint64_t seen) {
        using clock = std::chrono::steady_clock;
        const auto deadline = clock::now() + std::chrono::milliseconds(2);
        do {
            for (int i = 0; i < 64; ++i) {
                const auto current = gen_.load(std::memory_order_acquire);
                if (current != seen) return current;
                pause_cpu();
            }
        } while (clock::now() < deadline);

        parked_.fetch_add(1, std::memory_order_seq_cst);
        while (gen_.load(std::memory_order_seq_cst) == seen) {
#if defined(_WIN32)
            WaitOnAddress(&gen_, &seen, sizeof(seen), INFINITE);
#else
            gen_.wait(seen, std::memory_order_acquire);
#endif
        }
        parked_.fetch_sub(1, std::memory_order_relaxed);
        return gen_.load(std::memory_order_acquire);
    }

    std::uint64_t drain(std::uint64_t current) {
        while ((current & 15) > 1) {
            // Claim against the full generation before touching the job. Each
            // RMW acquires the publication, and a claim pins the job until completion.
            if (!gen_.compare_exchange_weak(current, current - 1, std::memory_order_acquire)) continue;
#if defined(__x86_64__) || defined(_M_X64)
            _mm_setcsr(mxcsr_);
#endif
            task_(context_, (current & 15) - 1);
            completed_.fetch_add(1, std::memory_order_release);
            current = gen_.load(std::memory_order_acquire);
        }
        return current;
    }

    void work() {
        std::uint64_t seen = 0;
        do {
            seen = drain(wait_next(seen));
        } while (seen & 15);
    }

public:
    void start(int count) {
#if defined(_WIN32)
        const auto mask = performance_mask();
#endif
        for (int i = 0; i < count; ++i) {
#if defined(_WIN32)
            workers_[i] = std::thread([this, mask] {
                if (mask) SetThreadAffinityMask(GetCurrentThread(), mask);
                work();
            });
#else
            workers_[i] = std::thread(&Pool::work, this);
#endif
        }
    }

    ~Pool() {
        publish(0);
        for (auto& worker : workers_)
            if (worker.joinable()) worker.join();
    }

    void wake() {
        if (parked_.load(std::memory_order_acquire) != 0) publish(1);
    }

    void dispatch(int participants, Task task, void* context) {
        task_ = task;
        context_ = context;
#if defined(__x86_64__) || defined(_M_X64)
        mxcsr_ = _mm_getcsr();
#endif
        completed_.store(0, std::memory_order_relaxed);
        publish(participants);
        task(context, 0);
        // Finish unclaimed slices without waiting for sleeping workers to run.
        drain(gen_.load(std::memory_order_acquire));
        while (completed_.load(std::memory_order_acquire) != participants - 1) pause_cpu();
    }
};

std::mutex owner;
std::atomic<bool> used_recently{false};
int states = 0;
Pool* pool = nullptr;

} // namespace

int threads() {
    static const int total = std::clamp(std::thread::hardware_concurrency(), 1u, max_participants);
    return total;
}

void retain() {
    std::lock_guard lock(owner);
    ++states;
}

void release() {
    std::lock_guard lock(owner);
    if (--states == 0) {
        delete pool;
        pool = nullptr;
        used_recently.store(false, std::memory_order_relaxed);
    }
}

void on_frame_begin() {
    if (!used_recently.exchange(false, std::memory_order_relaxed)) return;
    std::unique_lock lock(owner, std::try_to_lock);
    if (lock && pool) pool->wake();
}

void run(int participants, Task task, void* context) {
    if (participants == 1) return task(context, 0);
    std::lock_guard lock(owner);
    if (!pool) {
        auto created = std::make_unique<Pool>();
        created->start(threads() - 1);
        pool = created.release();
    }
    used_recently.store(true, std::memory_order_relaxed);
    pool->dispatch(participants, task, context);
}

} // namespace wag::script::f32_pool
#else
namespace wag::script::f32_pool {
void on_frame_begin() {}
} // namespace wag::script::f32_pool
#endif
