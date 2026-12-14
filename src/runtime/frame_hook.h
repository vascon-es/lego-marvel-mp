#pragma once

#include <string>

namespace runtime::frame_hook {

// Intercepta IDirect3DDevice9::Present (vtable compartilhada do d3d9.dll) e chama
// `callback` uma vez por quadro na thread que desenha o jogo.
bool Install(void (*callback)(), std::string* error);
bool Installed();

} // namespace runtime::frame_hook
