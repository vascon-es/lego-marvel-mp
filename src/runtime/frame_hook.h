#pragma once

#include <string>

namespace runtime::frame_hook {

// Hooks IDirect3DDevice9::Present (the vtable shared by d3d9.dll) and calls
// `callback` once per frame on the thread that renders the game.
bool Install(void (*callback)(), std::string* error);
bool Installed();

} // namespace runtime::frame_hook
