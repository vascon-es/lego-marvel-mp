#pragma once

#include <cstdint>
#include <string>

namespace runtime::multiplayer {

// Common session state sent through the relay. Coordinates and gait
// are filled by the LEGO Marvel Super Heroes adapter.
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
    // Sender's clock (ms) when this state was captured; 0 = old version without it. Lets the receiver replay
    // the movement with the sender's real timing instead of the uneven arrival times.
    std::uint32_t time_ms = 0;
};

// '|'-delimited protocol (version 3), including the raw XInput values
// so the adapter keeps full precision.
std::string EncodeState(const PlayerState& state);
bool DecodeState(const std::string& packet, PlayerState* out);

} // namespace runtime::multiplayer
