#include "runtime/player_state.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <vector>

namespace runtime::multiplayer {
namespace {

std::string Clean(std::string value, std::size_t limit) {
    for (char& c : value) {
        if (c == '|' || c == '\r' || c == '\n') c = ' ';
    }
    if (value.size() > limit) value.resize(limit);
    if (value.empty()) value = "-";
    return value;
}

bool ParseFloat(const std::string& text, float* out) {
    if (!out || text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const float value = std::strtof(text.c_str(), &end);
    if (errno == ERANGE || end == text.c_str() || *end != '\0' || !std::isfinite(value) || std::fabs(value) > 1000000.0f) return false;
    *out = value;
    return true;
}

bool ParseInt(const std::string& text, int* out) {
    if (!out || text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != '\0' || value < -2147483647L - 1L || value > 2147483647L) return false;
    *out = static_cast<int>(value);
    return true;
}

bool ParseButtons(const std::string& text, std::uint32_t* out) {
    if (!out || text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text.c_str(), &end, 16);
    if (errno == ERANGE || end == text.c_str() || *end != '\0' || value > 0xffffffffUL) return false;
    *out = static_cast<std::uint32_t>(value);
    return true;
}

bool ParseAxis(const std::string& text, std::int16_t* out) {
    int value = 0;
    if (!ParseInt(text, &value) || value < -32768 || value > 32767 || !out) return false;
    *out = static_cast<std::int16_t>(value);
    return true;
}

} // namespace

std::string EncodeState(const PlayerState& state) {
    if (!std::isfinite(state.x) || !std::isfinite(state.y) || !std::isfinite(state.z) ||
        !std::isfinite(state.move_x) || !std::isfinite(state.move_z) ||
        !std::isfinite(state.facing_x) || !std::isfinite(state.facing_z)) return {};

    const std::string area = Clean(state.area, 64);
    const std::string character = Clean(state.character, 48);
    const std::string level = Clean(state.level, 96);
    char packet[512] = {};
    std::snprintf(packet, sizeof(packet), "%s|%s|%.3f|%.3f|%.3f|%d|%.3f|%.3f|%.3f|%.3f|%x|%d|%d|%s|%u|%u|%d|%d|%d|%d|%x",
                  area.c_str(), character.c_str(), state.x, state.y, state.z,
                  std::clamp(state.movement_mode, 0, 15), state.move_x, state.move_z,
                  state.facing_x, state.facing_z, state.buttons, state.in_world ? 1 : 0,
                  std::clamp(state.rtt_ms, 0, 2000), level.c_str(),
                  static_cast<unsigned>(state.left_trigger), static_cast<unsigned>(state.right_trigger),
                  static_cast<int>(state.left_x), static_cast<int>(state.left_y),
                  static_cast<int>(state.right_x), static_cast<int>(state.right_y), static_cast<unsigned>(state.time_ms));
    return packet;
}

bool DecodeState(const std::string& packet, PlayerState* out) {
    if (!out || packet.size() > 448) return false;
    std::vector<std::string> fields;
    std::stringstream stream(packet);
    std::string field;
    while (std::getline(stream, field, '|')) fields.push_back(field);
    if (fields.size() < 20) return false;

    PlayerState next;
    next.area = fields[0];
    next.character = fields[1];
    int world = 0;
    if (!ParseFloat(fields[2], &next.x) || !ParseFloat(fields[3], &next.y) || !ParseFloat(fields[4], &next.z) ||
        !ParseInt(fields[5], &next.movement_mode) || next.movement_mode < 0 || next.movement_mode > 15 ||
        !ParseFloat(fields[6], &next.move_x) || !ParseFloat(fields[7], &next.move_z) ||
        !ParseFloat(fields[8], &next.facing_x) || !ParseFloat(fields[9], &next.facing_z) ||
        !ParseButtons(fields[10], &next.buttons) || !ParseInt(fields[11], &world) || (world != 0 && world != 1) ||
        !ParseInt(fields[12], &next.rtt_ms) || next.rtt_ms < 0 || next.rtt_ms > 2000) return false;
    next.in_world = world == 1;
    next.level = fields[13];
    int left_trigger = 0, right_trigger = 0;
    if (!ParseInt(fields[14], &left_trigger) || left_trigger < 0 || left_trigger > 255 ||
        !ParseInt(fields[15], &right_trigger) || right_trigger < 0 || right_trigger > 255 ||
        !ParseAxis(fields[16], &next.left_x) || !ParseAxis(fields[17], &next.left_y) ||
        !ParseAxis(fields[18], &next.right_x) || !ParseAxis(fields[19], &next.right_y)) return false;
    next.left_trigger = static_cast<std::uint8_t>(left_trigger);
    next.right_trigger = static_cast<std::uint8_t>(right_trigger);
    if (fields.size() >= 21) { // field 20: sender clock (newer versions; older ones ignore it)
        std::uint32_t time_ms = 0;
        if (ParseButtons(fields[20], &time_ms)) next.time_ms = time_ms;
    }
    *out = std::move(next);
    return true;
}

} // namespace runtime::multiplayer
