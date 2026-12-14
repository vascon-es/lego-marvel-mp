#pragma once

#include <cstdint>

namespace runtime::multiplayer::input_bridge {

struct ControllerInput {
    std::uint16_t buttons = 0;
    std::uint8_t left_trigger = 0, right_trigger = 0;
    std::int16_t left_x = 0, left_y = 0, right_x = 0, right_y = 0;
};

// Patches only this executable's XINPUT1_3.dll import slots. No global DLL
// replacement is used. The caller installs this after the game module loads.
bool Install();
bool Installed();
void SetEnabled(bool enabled);
void SetRemoteInput(const ControllerInput& input);
void ClearRemoteInput();
bool GetLocalInput(ControllerInput* input);
// Chamado na thread principal do jogo a cada leitura do controle 0 (uma vez por quadro).
void SetGameThreadCallback(void (*callback)());
// Teste: soma botões ao controle 0 por alguns milissegundos (comando "pad" da DLL).
void InjectLocalButtons(std::uint16_t buttons, unsigned milliseconds);

} // namespace runtime::multiplayer::input_bridge
