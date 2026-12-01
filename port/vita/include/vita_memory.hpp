#pragma once

#include <cstddef>

namespace dc::platform {

/** Bytes currently held by the game's arenas (vita/src/memory.cpp). */
std::size_t VitaArenaBytes();

} // namespace dc::platform
