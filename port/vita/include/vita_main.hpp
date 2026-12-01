// The PS Vita entry point and the few calls port/src/main.cpp makes into the Vita build, the way
// switch_main.hpp serves the Switch.
#pragma once

#include "gfx/gfx.hpp"

namespace dc::platform {

using VitaRunFunction = int (*)(int, const char **);

/**
 * Runs the game from ux0:data/chronicle: stdout and stderr go to log.txt there, args.txt there adds
 * command-line words ("--env NAME=VALUE" sets a variable), and a memory report is written to
 * memlog.txt every few seconds while the game runs.
 */
int VitaMain(int argc, const char **argv, VitaRunFunction run);

/** The Vita's screen: 960x544. */
void VitaDisplaySize(int &width, int &height);

/** Render targets at the screen's height. */
void VitaConfigureRenderer(gfx::RendererConfig &config);

/** Logs where the game data must go, for a start with none. */
void VitaShowMissingData();

} // namespace dc::platform
