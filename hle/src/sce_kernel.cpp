#include "vitahle/hle_runtime.hpp"
#include "vitarecomp/guest_execution.hpp"

#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace vitahle {

namespace {
constexpr std::uint32_t kSceOk = 0u;
constexpr std::uint32_t kSceKernelErrorIllegalMemblock = 0x8002D003u;
constexpr std::uint32_t kInvalidArgument = 0x80020005u;
constexpr std::uint32_t kUnknownThread = 0x80028021u;
constexpr std::uint32_t kIllegalStackSize = 0x80028024u;
constexpr std::uint32_t kThreadNotDormant = 0x80028028u;
constexpr std::uint32_t kNoMemory = 0x8002710Bu;
constexpr std::uint32_t kThreadLocalSize = 64u * 1024u;

struct GuestThreadExit {
    bool remove;
    std::int32_t status{0};
};

thread_local std::uint32_t current_guest_thread = 1u;
} // namespace

// Only one guest context executes at a time. Host threads preserve the lifted
// C++ call stacks across the Vita delay calls where guest execution can switch.
class GuestThreads {
public:
    void run(vitarecomp::Runtime &rt, std::uint32_t entry, vitarecomp::ArmContext &ctx,
             std::uint64_t max_dispatches) {
        std::unique_lock lock(mutex_);
        active_lock_ = &lock;
        stopping_ = false;
        try {
            rt.run(entry, ctx, max_dispatches);
        } catch (...) {
            finish(lock);
            throw;
        }
        finish(lock);
    }

    std::uint32_t create(std::uint32_t entry, std::uint32_t stack_size) {
        if (entry == 0u) return kInvalidArgument;
        constexpr auto max_stack = 0xFFFF0000u - vitarecomp::GuestMemory::kDefaultUserBase;
        if (stack_size == 0u || stack_size > max_stack) return kIllegalStackSize;
        std::erase_if(threads_, [](auto &item) {
            auto &thread = item.second;
            if (!thread.removed || thread.starting) return false;
            thread.host.join();
            return true;
        });
        const auto uid = next_uid_++;
        auto &thread = threads_[uid];
        thread.entry = entry;
        thread.stack_size = stack_size;
        return uid;
    }

    std::uint32_t start(vitarecomp::Runtime &rt, std::uint32_t uid,
                        std::uint32_t arg_size, std::uint32_t arg_address) {
        const auto found = threads_.find(uid);
        if (found == threads_.end() || found->second.removed) return kUnknownThread;
        auto &thread = found->second;
        if (thread.starting || (thread.host.joinable() && !thread.finished)) return kThreadNotDormant;
        if (active_lock_ == nullptr || !rt.can_dispatch(thread.entry) ||
            static_cast<std::uint64_t>(arg_size) + 32u > thread.stack_size ||
            (arg_size != 0u && (arg_address == 0u || !rt.memory().is_mapped(arg_address, arg_size)))) {
            return kInvalidArgument;
        }

        std::vector<std::uint8_t> args(arg_size);
        rt.memory().read_bytes(arg_address, args);
        if (thread.host.joinable()) thread.host.join();
        thread.ready = false;
        thread.finished = false;
        thread.exit_status = 0;
        try {
            thread.host = std::thread([this, &rt, &thread, uid, args = std::move(args)] {
                std::unique_lock lock(mutex_);
                active_lock_ = &lock;
                active_thread_ = &thread;
                current_guest_thread = uid;
                vitarecomp::guest_timeslice = [this] { delay(std::chrono::microseconds(100)); };
                execute(rt, thread, args);
                vitarecomp::guest_timeslice = {};
                active_thread_ = nullptr;
                active_lock_ = nullptr;
                thread.finished = true;
                thread.ready = true;
                changed_.notify_all();
            });
        } catch (const std::system_error &) {
            return kNoMemory;
        }
        thread.starting = true;
        // Let the newly started thread run to its first yield or exit. Startup
        // callers can inspect the state it publishes before they begin waiting.
        changed_.wait(*active_lock_, [&] { return thread.ready || stopping_; });
        thread.starting = false;
        if (stopping_ && active_thread_ != nullptr) throw GuestThreadExit{false};
        return kSceOk;
    }

    void delay(std::chrono::microseconds duration) {
        if (active_lock_ == nullptr) {
            std::this_thread::sleep_for(duration);
            return;
        }
        if (active_thread_ != nullptr) {
            active_thread_->ready = true;
            changed_.notify_all();
        }
        if (duration <= std::chrono::microseconds(500)) {
            auto *saved_thread = active_thread_;
            auto *saved_lock = active_lock_;
            active_thread_ = nullptr;
            active_lock_ = nullptr;
            saved_lock->unlock();
            std::this_thread::yield();
            saved_lock->lock();
            active_lock_ = saved_lock;
            active_thread_ = saved_thread;
        } else {
            static const bool fast_mode = std::getenv("DIABOLIK_FAST") != nullptr;
            const auto eff_dur = fast_mode ? std::max(std::chrono::microseconds(500), duration / 4) : duration;
            const auto wake = std::chrono::steady_clock::now() + eff_dur;
            changed_.wait_until(*active_lock_, wake, [&] { return stopping_; });
        }
        if (stopping_ && active_thread_ != nullptr) throw GuestThreadExit{false};
    }

    std::uint32_t create_event(std::uint32_t pattern) {
        const auto uid = next_uid_++;
        events_.emplace(uid, pattern);
        return uid;
    }

    std::uint32_t set_event(std::uint32_t uid, std::uint32_t bits) {
        const auto found = events_.find(uid);
        if (found == events_.end()) return kInvalidArgument;
        found->second |= bits;
        changed_.notify_all();
        return kSceOk;
    }

    std::uint32_t delete_event(std::uint32_t uid) {
        const auto erased = events_.erase(uid);
        changed_.notify_all();
        return erased ? kSceOk : kInvalidArgument;
    }

    std::uint32_t wait_event(vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto uid = ctx.gpr[0], bits = ctx.gpr[1], mode = ctx.gpr[2];
        if (!events_.contains(uid) || !bits || !active_lock_) return kInvalidArgument;
        const auto ready = [&] {
            if (stopping_ || !events_.contains(uid)) return true;
            const auto matching = events_.at(uid) & bits;
            return (mode & 1u) ? matching != 0 : matching == bits;
        };
        const auto timeout = rt.memory().read32(ctx.sp());
        if (!ready()) {
            if (active_thread_) active_thread_->ready = true;
            changed_.notify_all();
            if (timeout) {
                const auto duration = std::chrono::microseconds(rt.memory().read32(timeout));
                const auto deadline = std::chrono::steady_clock::now() + duration;
                const auto signaled = changed_.wait_until(*active_lock_, deadline, ready);
                const auto left = std::chrono::duration_cast<std::chrono::microseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                rt.memory().write32(timeout, left > 0 ? static_cast<std::uint32_t>(left) : 0u);
                if (!signaled) return 0x80028005u;
            } else {
                changed_.wait(*active_lock_, ready);
            }
        }
        if (stopping_) throw GuestThreadExit{false};
        if (!events_.contains(uid)) return kInvalidArgument;
        auto &pattern = events_.at(uid);
        if (ctx.gpr[3]) rt.memory().write32(ctx.gpr[3], pattern);
        if (mode & 2u) pattern = 0;
        if (mode & 4u) pattern &= ~bits;
        return kSceOk;
    }

    std::uint32_t remove(std::uint32_t uid) {
        const auto found = threads_.find(uid);
        if (found == threads_.end() || found->second.removed) return kUnknownThread;
        auto &thread = found->second;
        if (thread.starting) return kThreadNotDormant;
        if (thread.host.joinable()) {
            if (!thread.finished) return kThreadNotDormant;
            thread.host.join();
        }
        threads_.erase(found);
        return kSceOk;
    }

    std::uint32_t wait_thread_end(vitarecomp::Runtime &rt, std::uint32_t uid,
                                  std::uint32_t stat_ptr, std::uint32_t timeout_ptr) {
        if (uid == current_guest_thread) return 0x80028025u; // SCE_KERNEL_ERROR_WAIT_DELETE / deadlock
        const auto found = threads_.find(uid);
        if (found == threads_.end() || found->second.removed) return kUnknownThread;
        if (!active_lock_) return kInvalidArgument;
        if (timeout_ptr != 0u && !rt.memory().is_mapped(timeout_ptr, 4u)) return kInvalidArgument;

        if (!found->second.finished) {
            if (active_thread_ != nullptr) {
                active_thread_->ready = true;
                changed_.notify_all();
            }
            const auto ready_pred = [&] {
                if (stopping_) return true;
                const auto it = threads_.find(uid);
                return it == threads_.end() || it->second.finished;
            };
            if (timeout_ptr != 0u) {
                const auto duration = std::chrono::microseconds(rt.memory().read32(timeout_ptr));
                const auto deadline = std::chrono::steady_clock::now() + duration;
                const bool signaled = changed_.wait_until(*active_lock_, deadline, ready_pred);
                const auto left = std::chrono::duration_cast<std::chrono::microseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                rt.memory().write32(timeout_ptr, left > 0 ? static_cast<std::uint32_t>(left) : 0u);
                if (!signaled) return 0x80028005u; // SCE_KERNEL_ERROR_WAIT_TIMEOUT
            } else {
                changed_.wait(*active_lock_, ready_pred);
            }
        }
        if (stopping_) {
            if (active_thread_ != nullptr) throw GuestThreadExit{false, 0};
            return kSceOk;
        }
        const auto after = threads_.find(uid);
        if (after == threads_.end()) return kUnknownThread;
        if (stat_ptr != 0u && rt.memory().is_mapped(stat_ptr, 4u)) {
            rt.memory().write32(stat_ptr, static_cast<std::uint32_t>(after->second.exit_status));
        }
        return kSceOk;
    }

    std::uint32_t create_lw_mutex(std::uint32_t work, std::uint32_t attr, std::int32_t init_count) {
        if (work == 0u) return kInvalidArgument;
        const std::uint32_t count = init_count > 0 ? static_cast<std::uint32_t>(init_count) : 0u;
        lw_mutexes_[work] = LwMutex{count > 0u ? current_guest_thread : 0u, count, (attr & 2u) != 0u};
        return kSceOk;
    }

    std::uint32_t delete_lw_mutex(std::uint32_t work) {
        if (work == 0u) return kInvalidArgument;
        lw_mutexes_.erase(work);
        changed_.notify_all();
        return kSceOk;
    }

    std::uint32_t lock_lw_mutex(vitarecomp::Runtime &rt, std::uint32_t work, std::uint32_t count,
                                std::uint32_t timeout_ptr, bool try_only) {
        if (work == 0u || count == 0u) return kInvalidArgument;
        auto &mtx = lw_mutexes_[work];
        if (mtx.owner == current_guest_thread) {
            if (!mtx.recursive) return 0x80028186u; // SCE_KERNEL_ERROR_LW_MUTEX_RECURSIVE
            mtx.count += count;
            return kSceOk;
        }
        if (mtx.owner != 0u) {
            if (try_only) return 0x80028185u; // SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_LOCK
            if (!active_lock_) return kInvalidArgument;
            if (active_thread_) active_thread_->ready = true;
            changed_.notify_all();
            const auto ready = [&] {
                if (stopping_) return true;
                const auto it = lw_mutexes_.find(work);
                return it == lw_mutexes_.end() || it->second.owner == 0u;
            };
            if (timeout_ptr != 0u && rt.memory().is_mapped(timeout_ptr, 4u)) {
                const auto duration = std::chrono::microseconds(rt.memory().read32(timeout_ptr));
                const auto deadline = std::chrono::steady_clock::now() + duration;
                const bool signaled = changed_.wait_until(*active_lock_, deadline, ready);
                const auto left = std::chrono::duration_cast<std::chrono::microseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                rt.memory().write32(timeout_ptr, left > 0 ? static_cast<std::uint32_t>(left) : 0u);
                if (!signaled) return 0x80028005u;
            } else {
                changed_.wait(*active_lock_, ready);
            }
            if (stopping_) {
                if (active_thread_ != nullptr) throw GuestThreadExit{false, 0};
                return kSceOk;
            }
        }
        auto &acquired = lw_mutexes_[work];
        acquired.owner = current_guest_thread;
        acquired.count = count;
        return kSceOk;
    }

    std::uint32_t unlock_lw_mutex(std::uint32_t work, std::uint32_t count) {
        if (work == 0u) return kInvalidArgument;
        const auto it = lw_mutexes_.find(work);
        if (it == lw_mutexes_.end()) return kSceOk;
        if (it->second.owner != current_guest_thread) return 0x80028187u;
        if (count >= it->second.count) {
            it->second.count = 0u;
            it->second.owner = 0u;
            changed_.notify_all();
        } else {
            it->second.count -= count;
        }
        return kSceOk;
    }

    std::uint32_t create_timer() {
        const auto uid = next_uid_++;
        timers_.emplace(uid, Timer{});
        return uid;
    }

    std::uint32_t start_timer(std::uint32_t uid) {
        const auto found = timers_.find(uid);
        if (found == timers_.end()) return kInvalidArgument;
        if (!found->second.running) {
            found->second.running = true;
            found->second.start_time = std::chrono::steady_clock::now();
        }
        return kSceOk;
    }

    std::uint32_t stop_timer(std::uint32_t uid) {
        const auto found = timers_.find(uid);
        if (found == timers_.end()) return kInvalidArgument;
        if (found->second.running) {
            found->second.elapsed += std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - found->second.start_time);
            found->second.running = false;
        }
        return kSceOk;
    }

    std::uint64_t get_timer_time_wide(std::uint32_t uid) const {
        const auto found = timers_.find(uid);
        if (found == timers_.end()) return 0ull;
        auto total = found->second.elapsed;
        if (found->second.running) {
            total += std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - found->second.start_time);
        }
        const auto count = total.count();
        return count > 0 ? static_cast<std::uint64_t>(count) : 0ull;
    }

    std::uint32_t delete_timer(std::uint32_t uid) {
        return timers_.erase(uid) ? kSceOk : kInvalidArgument;
    }

private:
    struct Thread {
        std::uint32_t entry = 0u;
        std::uint32_t stack_size = 0u;
        std::int32_t exit_status = 0;
        bool starting = false;
        bool ready = false;
        bool finished = false;
        bool removed = false;
        std::thread host;
    };

    struct Timer {
        bool running = false;
        std::chrono::steady_clock::time_point start_time{};
        std::chrono::microseconds elapsed{0};
    };

    struct LwMutex {
        std::uint32_t owner = 0u;
        std::uint32_t count = 0u;
        bool recursive = true;
    };

    void execute(vitarecomp::Runtime &rt, Thread &thread, const std::vector<std::uint8_t> &args) {
        std::int32_t stack_uid = 0;
        std::int32_t tls_uid = 0;
        auto &memory = rt.memory();
        try {
            stack_uid = memory.alloc_memblock("guest_thread_stack", vitarecomp::MemBlockType::UserRw, thread.stack_size);
            tls_uid = memory.alloc_memblock("guest_thread_tls", vitarecomp::MemBlockType::UserRw, kThreadLocalSize);
            const auto *stack = memory.find_memblock(stack_uid);
            const auto arg_size = static_cast<std::uint32_t>(args.size());
            const auto sp = (stack->base + stack->size - arg_size) & ~7u;
            vitarecomp::ArmContext ctx;
            ctx.set_sp(sp);
            ctx.tpidrurw = memory.find_memblock(tls_uid)->base;
            ctx.gpr[0] = arg_size;
            if (arg_size != 0u) {
                memory.write_bytes(sp, args);
                ctx.gpr[1] = sp;
            }
            std::cerr << "[START_THREAD] uid=" << current_guest_thread
                      << " entry=" << vitarecomp::hex32(thread.entry)
                      << " args=" << arg_size << " argp=" << vitarecomp::hex32(ctx.gpr[1]) << '\n';
            vitarecomp::run_guest_context(rt, thread.entry, ctx, 50'000'000u);
            thread.exit_status = static_cast<std::int32_t>(ctx.gpr[0]);
        } catch (const GuestThreadExit &exit) {
            thread.exit_status = exit.status;
            thread.removed = exit.remove;
        } catch (const std::exception &error) {
            rt.stop("Guest thread " + vitarecomp::hex32(thread.entry) + ": " + error.what());
        }
        if (tls_uid != 0) memory.free_memblock(tls_uid);
        if (stack_uid != 0) memory.free_memblock(stack_uid);
    }

    void finish(std::unique_lock<std::mutex> &lock) {
        active_lock_ = nullptr;
        stopping_ = true;
        changed_.notify_all();
        lock.unlock();
        for (auto &[uid, thread] : threads_) {
            if (thread.host.joinable()) thread.host.join();
        }
        threads_.clear();
    }

    static thread_local std::unique_lock<std::mutex> *active_lock_;
    static thread_local Thread *active_thread_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::unordered_map<std::uint32_t, Thread> threads_;
    std::unordered_map<std::uint32_t, std::uint32_t> events_;
    std::unordered_map<std::uint32_t, Timer> timers_;
    std::unordered_map<std::uint32_t, LwMutex> lw_mutexes_;
    std::uint32_t next_uid_ = 2u;
    bool stopping_ = false;
};

thread_local std::unique_lock<std::mutex> *GuestThreads::active_lock_ = nullptr;
thread_local GuestThreads::Thread *GuestThreads::active_thread_ = nullptr;

void delay_guest_thread(GuestThreads &threads, std::uint32_t microseconds) {
    threads.delay(std::chrono::microseconds(microseconds));
}

void run_with_guest_threads(GuestThreads &threads, vitarecomp::Runtime &runtime,
                            std::uint32_t entry, vitarecomp::ArmContext &ctx,
                            std::uint64_t max_dispatches) {
    threads.run(runtime, entry, ctx, max_dispatches);
}

void exit_guest_thread(vitarecomp::Runtime &runtime, std::int32_t status, bool delete_thread) {
    if (current_guest_thread != 1u) throw GuestThreadExit{delete_thread, status};
    runtime.stop("sceKernelExitThread(" + std::to_string(status) + ")");
}

std::shared_ptr<GuestThreads> register_sce_kernel(vitarecomp::Runtime &runtime) {
    auto threads = std::make_shared<GuestThreads>();
    // sceKernelAllocMemBlock(name, type, size, opt)
    auto alloc_memblock_fn = [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t name_ptr = ctx.gpr[0];
        const auto type = static_cast<vitarecomp::MemBlockType>(ctx.gpr[1]);
        const std::uint32_t size = ctx.gpr[2];
        const std::uint32_t opt_ptr = ctx.gpr[3];
        std::uint32_t alignment = vitarecomp::GuestMemory::kPageSize;
        if (opt_ptr != 0u && rt.memory().is_mapped(opt_ptr, 12u)) {
            const std::uint32_t opt_size = rt.memory().read32(opt_ptr);
            const std::uint32_t opt_attr = rt.memory().read32(opt_ptr + 4u);
            if (opt_size >= 12u && (opt_attr & 4u) != 0u) {
                const std::uint32_t req_align = rt.memory().read32(opt_ptr + 8u);
                if (req_align >= vitarecomp::GuestMemory::kPageSize &&
                    (req_align & (req_align - 1u)) == 0u) {
                    alignment = req_align;
                }
            }
        }
        const std::string name = name_ptr != 0u && rt.memory().is_mapped(name_ptr)
                                     ? rt.memory().read_c_string(name_ptr)
                                     : "memblock";
        ctx.gpr[0] = static_cast<std::uint32_t>(
            rt.memory().alloc_memblock(name, type, size, alignment));
    };
    runtime.register_hle("SceLibKernel", 0xB9D5EBDEu, alloc_memblock_fn);
    runtime.register_hle("SceSysmem", 0xB9D5EBDEu, alloc_memblock_fn);

    // sceKernelFreeMemBlock(uid)
    auto free_memblock_fn = [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto uid = static_cast<std::int32_t>(ctx.gpr[0]);
        ctx.gpr[0] = rt.memory().free_memblock(uid) ? kSceOk : kSceKernelErrorIllegalMemblock;
    };
    runtime.register_hle("SceLibKernel", 0xA91E15EEu, free_memblock_fn);
    runtime.register_hle("SceSysmem", 0xA91E15EEu, free_memblock_fn);

    // sceKernelGetMemBlockBase(uid, basep)
    auto get_memblock_base_fn = [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const auto uid = static_cast<std::int32_t>(ctx.gpr[0]);
        const std::uint32_t out_ptr = ctx.gpr[1];
        const auto *blk = rt.memory().find_memblock(uid);
        if (blk == nullptr || !rt.memory().is_mapped(out_ptr, 4u)) {
            ctx.gpr[0] = kSceKernelErrorIllegalMemblock;
            return;
        }
        rt.memory().write32(out_ptr, blk->base);
        ctx.gpr[0] = kSceOk;
    };
    runtime.register_hle("SceLibKernel", 0xB8EF5818u, get_memblock_base_fn);
    runtime.register_hle("SceSysmem", 0xB8EF5818u, get_memblock_base_fn);

    // Cooperative LwMutex implementation so yields don't race guest mutexes (e.g. heap)
    runtime.register_hle("SceLibKernel", 0xDA6EC8EFu, [threads](auto &, auto &ctx) {
        ctx.gpr[0] = threads->create_lw_mutex(ctx.gpr[0], ctx.gpr[2], static_cast<std::int32_t>(ctx.gpr[3]));
    });
    runtime.register_hle("SceLibKernel", 0x244E76D2u, [threads](auto &, auto &ctx) {
        ctx.gpr[0] = threads->delete_lw_mutex(ctx.gpr[0]);
    });
    auto lock_lw = [threads](auto &rt, auto &ctx) {
        ctx.gpr[0] = threads->lock_lw_mutex(rt, ctx.gpr[0], ctx.gpr[1], ctx.gpr[2], false);
    };
    runtime.register_hle("SceLibKernel", 0x46E7BE7Bu, lock_lw);
    runtime.register_hle("SceLibKernel", 0x3148C6B6u, lock_lw);
    runtime.register_hle("SceLibKernel", 0xA6A2C915u, [threads](auto &rt, auto &ctx) {
        ctx.gpr[0] = threads->lock_lw_mutex(rt, ctx.gpr[0], ctx.gpr[1], 0u, true);
    });
    auto unlock_lw = [threads](auto &, auto &ctx) {
        ctx.gpr[0] = threads->unlock_lw_mutex(ctx.gpr[0], ctx.gpr[1]);
    };
    runtime.register_hle("SceLibKernel", 0x120AFC8Cu, unlock_lw);
    runtime.register_hle("SceLibKernel", 0x91FA6614u, unlock_lw);
    runtime.register_hle("SceLibKernel", 0x8516D040u, [threads](auto &, auto &ctx) {
        ctx.gpr[0] = threads->create_event(ctx.gpr[2]);
    });
    runtime.register_hle("SceThreadmgr", 0x5840162Cu, [threads](auto &, auto &ctx) {
        ctx.gpr[0] = threads->delete_event(ctx.gpr[0]);
    });
    runtime.register_hle("SceThreadmgr", 0xEC94DFF7u, [threads](auto &, auto &ctx) {
        ctx.gpr[0] = threads->set_event(ctx.gpr[0], ctx.gpr[1]);
    });
    auto wait_event = [threads](auto &rt, auto &ctx) { ctx.gpr[0] = threads->wait_event(rt, ctx); };
    runtime.register_hle("SceLibKernel", 0x83C0E2AFu, wait_event);
    runtime.register_hle("SceLibKernel", 0xE737B1DFu, wait_event);
    runtime.register_hle("SceLibKernel", 0x0FB972F9u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = current_guest_thread; // sceKernelGetThreadId
    });
    runtime.register_hle("SceLibKernel", 0x632980D7u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const auto ch = static_cast<std::uint8_t>(ctx.gpr[1] & 0xFFu);
        for (std::uint32_t i = 0; i < ctx.gpr[2]; ++i) rt.memory().write8(dst + i, ch);
        ctx.gpr[0] = dst; // sceClibMemset
    });
    runtime.register_hle("SceLibKernel", 0xB110C123u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        ctx.gpr[0] = static_cast<std::uint32_t>(us & 0xFFFFFFFFull);
        ctx.gpr[1] = static_cast<std::uint32_t>(us >> 32u); // sceKernelGetProcessTimeWide
    });

    // SceUlt work area sizes & queue stubs
    runtime.register_hle("SceUlt", 0x5435C586u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 4096u; });
    runtime.register_hle("SceUlt", 0x644DA029u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 4096u; });
    runtime.register_hle("SceUlt", 0xECDA7FEEu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 4096u; });

    // SceUlt mutex stubs
    runtime.register_hle("SceUlt", 0x001EAC8Au, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltMutexLock
    runtime.register_hle("SceUlt", 0x897C9097u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltMutexUnlock
    runtime.register_hle("SceUlt", 0x5AFEC7A1u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 1u; }); // _sceUltMutexCreate -> handle 1
    runtime.register_hle("SceUlt", 0xEEBD9052u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltMutexDestroy

    // SceUlt queue stubs
    runtime.register_hle("SceUlt", 0x14DA1BB4u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 1u; }); // _sceUltQueueCreate -> handle 1
    runtime.register_hle("SceUlt", 0xA7E78FF9u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltQueuePush
    runtime.register_hle("SceUlt", 0x6D356B29u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltQueueTryPush
    runtime.register_hle("SceUlt", 0x2A1A8EA6u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltQueueTryPop
    runtime.register_hle("SceUlt", 0xF37862DEu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltQueueDestroy

    // SceUlt queue data resource pool stubs
    runtime.register_hle("SceUlt", 0x40856827u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 1u; }); // _sceUltQueueDataResourcePoolCreate -> handle 1
    runtime.register_hle("SceUlt", 0x2B8D33F1u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltQueueDataResourcePoolDestroy
    runtime.register_hle("SceUlt", 0x62F9493Eu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 4096u; }); // _sceUltWaitingQueueResourcePoolCreate
    runtime.register_hle("SceUlt", 0x644DA029u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 4096u; }); // sceUltWaitingQueueResourcePoolGetWorkAreaSize
    runtime.register_hle("SceUlt", 0xC9E96714u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltWaitingQueueResourcePoolDestroy

    // SceUlt ulthread stubs
    runtime.register_hle("SceUlt", 0x86DDA3AEu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 1u; }); // _sceUltUlthreadRuntimeCreate -> handle 1
    runtime.register_hle("SceUlt", 0x8486DDE6u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // _sceUltUlthreadRuntimeOptParamInitialize
    runtime.register_hle("SceUlt", 0x4E9A745Cu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltUlthreadRuntimeDestroy
    runtime.register_hle("SceUlt", 0xB1290375u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 1u; }); // _sceUltUlthreadCreate -> handle 1
    runtime.register_hle("SceUlt", 0x1E401DF8u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltUlthreadExit
    runtime.register_hle("SceUlt", 0x63483381u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltUlthreadJoin
    runtime.register_hle("SceUlt", 0xB4CF88ACu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) { ctx.gpr[0] = 0u; }); // sceUltUlthreadTryJoin

    auto delay_thread = [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        threads->delay(std::chrono::microseconds(ctx.gpr[0]));
        ctx.gpr[0] = kSceOk;
    };
    runtime.register_hle("SceLibKernel", 0x4B675D05u, delay_thread);
    runtime.register_hle("SceThreadmgr", 0x4B675D05u, delay_thread);
    runtime.register_hle("SceThreadmgr", 0x9C0180E1u, delay_thread); // sceKernelDelayThreadCB

    runtime.register_hle("SceLibKernel", 0xC5C11EE7u, [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->create(ctx.gpr[1], ctx.gpr[3]);
    });
    runtime.register_hle("SceLibKernel", 0xF08DE149u, [threads](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->start(rt, ctx.gpr[0], ctx.gpr[1], ctx.gpr[2]);
    });
    runtime.register_hle("SceThreadmgr", 0x1BBDE3D9u, [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->remove(ctx.gpr[0]);
    });
    runtime.register_hle("SceThreadmgr", 0x1D17DECFu, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        exit_guest_thread(rt, static_cast<std::int32_t>(ctx.gpr[0]), true);
    });

    // sceKernelWaitThreadEnd / sceKernelWaitThreadEndCB(thid, *stat, *pTimeout)
    auto wait_thread_end_fn = [threads](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->wait_thread_end(rt, ctx.gpr[0], ctx.gpr[1], ctx.gpr[2]);
    };
    runtime.register_hle("SceLibKernel", 0xDDB395A9u, wait_thread_end_fn);
    runtime.register_hle("SceLibKernel", 0xC54941EDu, wait_thread_end_fn);
    runtime.register_hle("SceThreadmgr", 0xDDB395A9u, wait_thread_end_fn);
    runtime.register_hle("SceThreadmgr", 0xC54941EDu, wait_thread_end_fn);

    // Kernel timers
    runtime.register_hle("SceLibKernel", 0x2255B2A5u, [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->create_timer(); // sceKernelCreateTimer
    });
    runtime.register_hle("SceThreadmgr", 0x48091E0Cu, [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->start_timer(ctx.gpr[0]); // sceKernelStartTimer
    });
    runtime.register_hle("SceThreadmgr", 0x869E9F20u, [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->stop_timer(ctx.gpr[0]); // sceKernelStopTimer
    });
    runtime.register_hle("SceThreadmgr", 0x3EFD3165u, [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        const std::uint64_t us = threads->get_timer_time_wide(ctx.gpr[0]); // sceKernelGetTimerTimeWide
        ctx.gpr[0] = static_cast<std::uint32_t>(us & 0xFFFFFFFFull);
        ctx.gpr[1] = static_cast<std::uint32_t>(us >> 32u);
    });
    runtime.register_hle("SceThreadmgr", 0xAB1E42C4u, [threads](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = threads->delete_timer(ctx.gpr[0]); // sceKernelDeleteTimer
    });

    // sceKernelDeleteCallback(cb)
    runtime.register_hle("SceThreadmgr", 0xD469676Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = kSceOk;
    });

    // sceKernelChangeThreadCpuAffinityMask(thid, mask)
    runtime.register_hle("SceThreadmgr", 0x15129174u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = kSceOk;
    });

    // sceKernelPowerTick(type)
    runtime.register_hle("SceProcessmgr", 0x2252890Cu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = kSceOk;
    });

    // Compiler / runtime support
    runtime.register_hle("SceLibKernel", 0x37691BF8u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &) {
        rt.stop("SceLibKernel::__stack_chk_fail(): Stack smashing detected");
    });
    runtime.register_hle("SceLibKernel", 0x4373B548u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // __sce_aeabi_idiv0
    });
    runtime.register_hle("SceLibKernel", 0xFB235848u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u; // __sce_aeabi_ldiv0
        ctx.gpr[1] = 0u;
    });

    // sceKernelGetProcessTimeLow()
    runtime.register_hle("SceLibKernel", 0xF4EE4FA9u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        ctx.gpr[0] = static_cast<std::uint32_t>(us & 0xFFFFFFFFull);
    });

    // sceKernelGetProcessTimeWide()
    runtime.register_hle("SceLibKernel", 0x7B5B8D0Bu, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        ctx.gpr[0] = static_cast<std::uint32_t>(us & 0xFFFFFFFFull);
        ctx.gpr[1] = static_cast<std::uint32_t>(us >> 32u);
    });

    // sceKernelGetThreadCpuAffinityMask2(threadId) - return 1 (CPU 0)
    runtime.register_hle("SceLibKernel", 0x8C57AC2Au, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 1u;
    });

    // sceKernelChangeThreadPriority(threadId, priority) - stub
    runtime.register_hle("SceThreadmgr", 0xBD0139F2u, [](vitarecomp::Runtime &, vitarecomp::ArmContext &ctx) {
        ctx.gpr[0] = 0u;
    });

    // sceKernelExitProcess(res)
    runtime.register_hle("SceProcessmgr", 0xC9B97D19u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        rt.stop("sceKernelExitProcess(" + std::to_string(static_cast<std::int32_t>(ctx.gpr[0])) + ")");
    });

    // sceClibMemcpy(dst, src, size)
    runtime.register_hle("SceLibKernel", 0x633219C7u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const std::uint32_t src = ctx.gpr[1];
        const std::uint32_t len = ctx.gpr[2];
        for (std::uint32_t i = 0; i < len; ++i) {
            rt.memory().write8(dst + i, rt.memory().read8(src + i));
        }
        ctx.gpr[0] = dst;
    });

    // sceClibMemset(dst, ch, size)
    runtime.register_hle("SceLibKernel", 0x26D9C761u, [](vitarecomp::Runtime &rt, vitarecomp::ArmContext &ctx) {
        const std::uint32_t dst = ctx.gpr[0];
        const auto ch = static_cast<std::uint8_t>(ctx.gpr[1] & 0xFFu);
        const std::uint32_t len = ctx.gpr[2];
        for (std::uint32_t i = 0; i < len; ++i) {
            rt.memory().write8(dst + i, ch);
        }
        ctx.gpr[0] = dst;
    });
    return threads;
}

} // namespace vitahle
