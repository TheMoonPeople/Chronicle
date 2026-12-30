// Included ahead of every unit of the PS Vita build: what VitaSDK's newlib lacks of the POSIX
// interfaces the port's host code uses.
#pragma once

#include <fcntl.h>

// The Vita has no exec, so no descriptor outlives the process in a child.
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
