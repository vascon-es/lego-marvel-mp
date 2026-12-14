#pragma once

#include <cstdint>
#include <string>

namespace runtime::multiplayer {

// Estado comum da sessão enviado pelo relay. Coordenadas e marcha serão
// preenchidas pelo adaptador específico do LEGO Marvel Super Heroes.
struct PlayerState {
    std::string area;
    std::string character;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    int movement_mode = 0;
    float move_x = 0.0f, move_z = 0.0f;
    float facing_x = 0.0f, facing_z = 1.0f;
    std::uint32_t buttons = 0;
    bool in_world = false;
    int rtt_ms = 0;
    std::string level;
    std::uint8_t left_trigger = 0, right_trigger = 0;
    std::int16_t left_x = 0, left_y = 0, right_x = 0, right_y = 0;
};

// Protocolo delimitado por | (versão 3), incluindo os valores crus do XInput
// para que o adaptador possa dirigir o co-op nativo sem perder precisão.
std::string EncodeState(const PlayerState& state);
bool DecodeState(const std::string& packet, PlayerState* out);

} // namespace runtime::multiplayer
