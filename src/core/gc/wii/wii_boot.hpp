#pragma once

#include "gc/hle_boot.hpp"

namespace ezy::gc::wii {

// Leaves the machine as the Wii's system menu and the game's apploader leave it when they jump to
// the game: the low memory (WiiBrew, "Memory map"; Dolphin's Boot_BS2Emu.cpp and IOS's
// VersionInfo.cpp, read on 2026-12-26), the CPU's registers, and the game in memory. Unlike on the
// GameCube, the disc's own apploader runs, on `cpu`, and says what to read and where to start.
// `memory` must be a Wii's, and `cpu` a Broadway. Throws std::runtime_error if it cannot.
void wii_boot(Gekko& cpu, Memory& memory, Disc& disc, const HleBootOptions& options = {});

}  // namespace ezy::gc::wii
