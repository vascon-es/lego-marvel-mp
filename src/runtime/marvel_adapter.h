#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "runtime/multiplayer.h"

namespace runtime::marvel {

struct Options {
    unsigned player_table_rva = 0x1561cb8; // VA 0x1961cb8 with base 0x400000 (P1), +4 = P2
    unsigned position_offset = 0x50;      // float x,y,z inside the player object
    bool ghosts = true;                   // creates one extra character per remote player (up to 15)
    std::string ghost_character = "Hulk"; // character used when the friend's one is not loaded in the level
    unsigned teleport_interval_ms = 100;  // minimum interval between teleports of a ghost
};

// Checks the installed build and returns the LEGO Marvel Super Heroes adapter.
// Without the expected build the adapter stays empty and the game runs with no visible multiplayer.
bool Init(const Options& options, const std::function<void(const std::string&)>& log);
multiplayer::GameAdapter MakeAdapter();
std::string Diagnostics();

// Test commands (text file) and ghosts; GameThreadTick runs once per frame on the game thread.
void SetCommandFile(const std::wstring& path);
// Skips in-engine cutscenes as soon as they start (SkipCutscenes=1 in marvel_mp.ini; can change at any time).
void SetSkipCutscenes(bool on);
void GameThreadTick();

} // namespace runtime::marvel
