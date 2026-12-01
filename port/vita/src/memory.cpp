// The arenas' memory on the PS Vita (platform/memory.hpp), in place of Kazarov's mmap one.
//
// Userland on the Vita cannot change page permissions, so the page after each arena is reserved but
// not protected: an overrun is caught by the arena's own bounds checks (ArenaOverflow), not a fault.
// Every arena's size is added to a running total that vita/src/memlog.cpp reports, which is how the
// first Vita build measures how much of the 512 MB the game's arenas take.

#include "platform/memory.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vita_memory.hpp"

namespace {

constexpr std::size_t kPage = 0x1000;

std::size_t g_arena_bytes = 0;

std::size_t RoundUp(std::size_t value, std::size_t to) { return (value + to - 1) / to * to; }

} // namespace

namespace dc::platform {

std::size_t VitaArenaBytes() { return g_arena_bytes; }

} // namespace dc::platform

std::size_t ArenaMemoryPageSize() { return kPage; }

ArenaMemory ArenaMemoryMap(std::size_t bytes, std::size_t lead) {
    std::size_t capacity = RoundUp(bytes == 0 ? 64 : bytes, 64);
    std::size_t map_size = RoundUp(lead + capacity, kPage) + kPage;
    auto       *map = static_cast<unsigned char *>(aligned_alloc(kPage, map_size));
    if (map == nullptr) {
        // newlib's printf on the Vita has no %zu.
        std::fprintf(stderr, "arena: cannot allocate %lu bytes (%lu already in arenas)\n",
                     static_cast<unsigned long>(map_size), static_cast<unsigned long>(g_arena_bytes));
        std::abort();
    }
    std::memset(map, 0, map_size);
    g_arena_bytes += map_size;
    std::fprintf(stderr, "arena: %lu bytes (%lu in arenas)\n", static_cast<unsigned long>(map_size),
                 static_cast<unsigned long>(g_arena_bytes));
    return {map, map_size, map + map_size - kPage - capacity, capacity, lead};
}

void ArenaMemoryZero(const ArenaMemory &memory) { ArenaMemoryZeroByRemap(memory); }

void ArenaMemoryZeroByRemap(const ArenaMemory &memory) { std::memset(memory.map, 0, memory.map_size - kPage); }

const unsigned char *ArenaMemoryGuard(const ArenaMemory &memory) { return memory.base + memory.capacity; }

void ArenaMemoryUnmap(ArenaMemory &memory) {
    if (memory.map != nullptr) {
        g_arena_bytes -= memory.map_size;
        std::free(memory.map);
    }
    memory = {};
}
