// Allocation tracer for the PS Vita build. Every allocator (malloc and friends, newlib's reentrant
// _r ones, operator new) is wrapped with -Wl,--wrap, and every free, so the tracer knows which
// allocations are alive and which code made them. VitaAllocTraceDump writes the callers holding
// the most live memory into memlog.txt; requests of 1 MB or more are also logged one by one.
// Match the addresses against the executable with addr2line (minus the module's load offset).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <reent.h>
#include <psp2/kernel/threadmgr.h>

extern "C" {
void *__real_malloc(std::size_t size);
void *__real_calloc(std::size_t count, std::size_t size);
void *__real_realloc(void *pointer, std::size_t size);
void *__real_memalign(std::size_t alignment, std::size_t size);
void *__real_aligned_alloc(std::size_t alignment, std::size_t size);
void  __real_free(void *pointer);
void *__real__malloc_r(struct _reent *r, std::size_t size);
void *__real__calloc_r(struct _reent *r, std::size_t count, std::size_t size);
void *__real__realloc_r(struct _reent *r, void *pointer, std::size_t size);
void *__real__memalign_r(struct _reent *r, std::size_t alignment, std::size_t size);
void  __real__free_r(struct _reent *r, void *pointer);
void *__real__Znwj(std::size_t size);
void *__real__Znaj(std::size_t size);
void *__real__ZnwjSt11align_val_t(std::size_t size, std::align_val_t alignment);
void *__real__ZnajSt11align_val_t(std::size_t size, std::align_val_t alignment);
}

namespace {

constexpr std::size_t kTraceBytes = 1024 * 1024;
constexpr unsigned    kLiveSlots = 1u << 19; // 6 MB of table

struct Live {
    std::uintptr_t pointer; // 0 empty, 1 removed
    std::uint32_t  size;
    std::uintptr_t caller;
};

Live              *g_live = nullptr;
bool               g_live_full = false;
unsigned           g_live_count = 0, g_live_used = 0;
std::atomic_flag   g_lock = ATOMIC_FLAG_INIT;
unsigned long long g_large_total = 0;
bool               g_in_log = false;

// The lock's holder; an allocation the holder makes while holding it (newlib tail-calls into the
// wrapped _r functions) is not tracked instead of deadlocking. Waiters yield, so a holder of lower
// priority on the same core can finish.
std::atomic<int> g_owner{0};

bool HeldByMe() { return g_owner.load(std::memory_order_relaxed) == sceKernelGetThreadId(); }

void Lock() {
    while (g_lock.test_and_set(std::memory_order_acquire)) {
        sceKernelDelayThread(0);
    }
    g_owner.store(sceKernelGetThreadId(), std::memory_order_relaxed);
}
void Unlock() {
    g_owner.store(0, std::memory_order_relaxed);
    g_lock.clear(std::memory_order_release);
}

unsigned Hash(std::uintptr_t pointer) { return static_cast<unsigned>((pointer >> 3) * 2654435761u) & (kLiveSlots - 1); }

void Insert(std::uintptr_t pointer, std::size_t size, std::uintptr_t caller) {
    if (g_live == nullptr) {
        g_live = static_cast<Live *>(__real__calloc_r(_REENT, kLiveSlots, sizeof(Live)));
        if (g_live == nullptr) {
            g_live_full = true;
            return;
        }
    }
    if (g_live_used > kLiveSlots - kLiveSlots / 8) {
        // Too many removed slots: rebuild the table without them.
        Live *old = g_live;
        g_live = static_cast<Live *>(__real__calloc_r(_REENT, kLiveSlots, sizeof(Live)));
        if (g_live == nullptr) {
            g_live = old;
            g_live_full = true;
            return;
        }
        g_live_used = 0;
        g_live_count = 0;
        for (unsigned i = 0; i < kLiveSlots; i++) {
            if (old[i].pointer > 1) {
                unsigned index = Hash(old[i].pointer);
                while (g_live[index].pointer != 0) index = (index + 1) & (kLiveSlots - 1);
                g_live[index] = old[i];
                g_live_used++;
                g_live_count++;
            }
        }
        __real__free_r(_REENT, old);
        if (g_live_used > kLiveSlots - kLiveSlots / 4) {
            g_live_full = true;
            return;
        }
    }
    unsigned index = Hash(pointer), first_removed = ~0u;
    for (unsigned probe = 0; probe < kLiveSlots; probe++, index = (index + 1) & (kLiveSlots - 1)) {
        Live &slot = g_live[index];
        if (slot.pointer == pointer) {
            slot.size = static_cast<std::uint32_t>(size);
            slot.caller = caller;
            return;
        }
        if (slot.pointer == 1 && first_removed == ~0u) first_removed = index;
        if (slot.pointer == 0) {
            Live &target = first_removed != ~0u ? g_live[first_removed] : slot;
            if (&target == &slot) g_live_used++;
            target = {pointer, static_cast<std::uint32_t>(size), caller};
            g_live_count++;
            return;
        }
    }
}

void Remove(std::uintptr_t pointer) {
    if (g_live == nullptr || pointer == 0) return;
    unsigned index = Hash(pointer);
    for (unsigned probe = 0; probe < kLiveSlots; probe++, index = (index + 1) & (kLiveSlots - 1)) {
        Live &slot = g_live[index];
        if (slot.pointer == 0) return;
        if (slot.pointer == pointer) {
            slot.pointer = 1;
            g_live_count--;
            return;
        }
    }
}

extern "C" {
void *__wrap_malloc(std::size_t);
void *__wrap_calloc(std::size_t, std::size_t);
void *__wrap_realloc(void *, std::size_t);
void *__wrap_memalign(std::size_t, std::size_t);
void *__wrap_aligned_alloc(std::size_t, std::size_t);
void *__wrap__Znwj(std::size_t);
void *__wrap__Znaj(std::size_t);
void *__wrap__ZnwjSt11align_val_t(std::size_t, std::align_val_t);
void *__wrap__ZnajSt11align_val_t(std::size_t, std::align_val_t);
}

bool InRange(std::uintptr_t caller, const void *function, unsigned span) {
    std::uintptr_t start = reinterpret_cast<std::uintptr_t>(function) & ~std::uintptr_t{1};
    return caller >= start && caller < start + span;
}

// Calls from inside the allocators themselves: the outer layer records the real caller.
bool Inner(std::uintptr_t caller) {
    // newlib's public functions tail-call the _r ones, so the caller seen there is the wrapper.
    if (InRange(caller, reinterpret_cast<const void *>(&__wrap_malloc), 48) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap_calloc), 48) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap_realloc), 64) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap_memalign), 48) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap_aligned_alloc), 48) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap__Znwj), 48) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap__Znaj), 48) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap__ZnwjSt11align_val_t), 48) ||
        InRange(caller, reinterpret_cast<const void *>(&__wrap__ZnajSt11align_val_t), 48))
        return true;
    return InRange(caller, reinterpret_cast<const void *>(&__real_malloc), 96) ||
           InRange(caller, reinterpret_cast<const void *>(&__real_calloc), 96) ||
           InRange(caller, reinterpret_cast<const void *>(&__real_realloc), 96) ||
           InRange(caller, reinterpret_cast<const void *>(&__real_memalign), 96) ||
           InRange(caller, reinterpret_cast<const void *>(&__real_aligned_alloc), 96) ||
           InRange(caller, reinterpret_cast<const void *>(&__real__Znwj), 64) ||
           InRange(caller, reinterpret_cast<const void *>(&__real__Znaj), 64) ||
           InRange(caller, reinterpret_cast<const void *>(&__real__ZnwjSt11align_val_t), 96) ||
           InRange(caller, reinterpret_cast<const void *>(&__real__ZnajSt11align_val_t), 96);
}

void Record(const char *kind, std::size_t size, void *result, void *caller_pointer) {
    if (g_in_log || result == nullptr || HeldByMe()) return;
    const std::uintptr_t caller = reinterpret_cast<std::uintptr_t>(caller_pointer);
    if (Inner(caller)) return;
    Lock();
    if (!g_live_full) Insert(reinterpret_cast<std::uintptr_t>(result), size, caller);
    const bool large = size >= kTraceBytes;
    if (large) g_large_total += size;
    const unsigned long large_mb = static_cast<unsigned long>(g_large_total >> 20);
    Unlock();
    if (large) {
        g_in_log = true;
        std::fprintf(stderr, "alloc: %s %lu KB -> %p from %p (large total %lu MB)\n", kind,
                     static_cast<unsigned long>(size / 1024), result, caller_pointer, large_mb);
        g_in_log = false;
    }
}

void Forget(void *pointer) {
    if (pointer == nullptr || HeldByMe()) return;
    Lock();
    Remove(reinterpret_cast<std::uintptr_t>(pointer));
    Unlock();
}

} // namespace

extern "C" {

#define CALLER __builtin_return_address(0)

void *__wrap_malloc(std::size_t size) {
    void *result = __real_malloc(size);
    Record("malloc", size, result, CALLER);
    return result;
}
void *__wrap_calloc(std::size_t count, std::size_t size) {
    void *result = __real_calloc(count, size);
    Record("calloc", count * size, result, CALLER);
    return result;
}
void *__wrap_realloc(void *pointer, std::size_t size) {
    Forget(pointer);
    void *result = __real_realloc(pointer, size);
    Record("realloc", size, result, CALLER);
    return result;
}
void *__wrap_memalign(std::size_t alignment, std::size_t size) {
    void *result = __real_memalign(alignment, size);
    Record("memalign", size, result, CALLER);
    return result;
}
void *__wrap_aligned_alloc(std::size_t alignment, std::size_t size) {
    void *result = __real_aligned_alloc(alignment, size);
    Record("aligned_alloc", size, result, CALLER);
    return result;
}
void __wrap_free(void *pointer) {
    Forget(pointer);
    __real_free(pointer);
}
void *__wrap__malloc_r(struct _reent *r, std::size_t size) {
    void *result = __real__malloc_r(r, size);
    Record("_malloc_r", size, result, CALLER);
    return result;
}
void *__wrap__calloc_r(struct _reent *r, std::size_t count, std::size_t size) {
    void *result = __real__calloc_r(r, count, size);
    Record("_calloc_r", count * size, result, CALLER);
    return result;
}
void *__wrap__realloc_r(struct _reent *r, void *pointer, std::size_t size) {
    Forget(pointer);
    void *result = __real__realloc_r(r, pointer, size);
    Record("_realloc_r", size, result, CALLER);
    return result;
}
void *__wrap__memalign_r(struct _reent *r, std::size_t alignment, std::size_t size) {
    void *result = __real__memalign_r(r, alignment, size);
    Record("_memalign_r", size, result, CALLER);
    return result;
}
void __wrap__free_r(struct _reent *r, void *pointer) {
    Forget(pointer);
    __real__free_r(r, pointer);
}
void *__wrap__Znwj(std::size_t size) {
    void *result = __real__Znwj(size);
    Record("new", size, result, CALLER);
    return result;
}
void *__wrap__Znaj(std::size_t size) {
    void *result = __real__Znaj(size);
    Record("new[]", size, result, CALLER);
    return result;
}
void *__wrap__ZnwjSt11align_val_t(std::size_t size, std::align_val_t alignment) {
    void *result = __real__ZnwjSt11align_val_t(size, alignment);
    Record("new(align)", size, result, CALLER);
    return result;
}
void *__wrap__ZnajSt11align_val_t(std::size_t size, std::align_val_t alignment) {
    void *result = __real__ZnajSt11align_val_t(size, alignment);
    Record("new[](align)", size, result, CALLER);
    return result;
}

} // extern "C"

namespace dc::platform {

// Writes the callers holding the most live memory.
void VitaAllocTraceDump(std::FILE *log) {
    struct Sum {
        std::uintptr_t     caller;
        unsigned long long bytes;
        unsigned           count;
    };
    constexpr int kSums = 1024;
    static Sum    sums[kSums];
    for (Sum &sum : sums) sum = {};
    unsigned long long total = 0;
    unsigned           live = 0;
    bool               full = false;
    Lock();
    if (g_live != nullptr) {
        for (unsigned i = 0; i < kLiveSlots; i++) {
            const Live &slot = g_live[i];
            if (slot.pointer <= 1) continue;
            total += slot.size;
            unsigned index = static_cast<unsigned>((slot.caller >> 1) * 2654435761u) % kSums;
            for (int probe = 0; probe < kSums; probe++, index = (index + 1) % kSums) {
                if (sums[index].caller == slot.caller || sums[index].caller == 0) {
                    sums[index].caller = slot.caller;
                    sums[index].bytes += slot.size;
                    sums[index].count++;
                    break;
                }
            }
        }
    }
    live = g_live_count;
    full = g_live_full;
    Unlock();
    Sum top[24] = {};
    for (const Sum &sum : sums) {
        if (sum.caller == 0) continue;
        for (int i = 0; i < 24; i++) {
            if (sum.bytes > top[i].bytes) {
                for (int j = 23; j > i; --j) top[j] = top[j - 1];
                top[i] = sum;
                break;
            }
        }
    }
    std::fprintf(log, "live allocations: %u, %.1f MB%s; top callers:\n", live, total / 1048576.0,
                 full ? " (table full: undercounted)" : "");
    for (const Sum &sum : top) {
        if (sum.caller == 0) break;
        std::fprintf(log, "  %08lx %8.2f MB in %u\n", static_cast<unsigned long>(sum.caller), sum.bytes / 1048576.0,
                     sum.count);
    }
    std::fflush(log);
}

} // namespace dc::platform
