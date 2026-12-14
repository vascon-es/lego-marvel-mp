#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <Xinput.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "runtime/input_bridge.h"

namespace runtime::multiplayer::input_bridge {
namespace {

using GetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using GetCapabilitiesFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
GetStateFn g_original_get_state = nullptr;
GetCapabilitiesFn g_original_get_capabilities = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_enabled{false};
std::mutex g_state_mutex;
ControllerInput g_local_input{};
ControllerInput g_remote_input{};
bool g_local_valid = false;
bool g_remote_valid = false;
bool g_start_sent = false;
std::atomic<DWORD> g_packet{0};

ControllerInput FromXInput(const XINPUT_GAMEPAD& pad) {
    ControllerInput input;
    input.buttons = pad.wButtons;
    input.left_trigger = pad.bLeftTrigger;
    input.right_trigger = pad.bRightTrigger;
    input.left_x = pad.sThumbLX;
    input.left_y = pad.sThumbLY;
    input.right_x = pad.sThumbRX;
    input.right_y = pad.sThumbRY;
    return input;
}

void ToXInput(const ControllerInput& input, XINPUT_STATE* state) {
    std::memset(state, 0, sizeof(*state));
    state->dwPacketNumber = ++g_packet;
    state->Gamepad.wButtons = input.buttons;
    state->Gamepad.bLeftTrigger = input.left_trigger;
    state->Gamepad.bRightTrigger = input.right_trigger;
    state->Gamepad.sThumbLX = input.left_x;
    state->Gamepad.sThumbLY = input.left_y;
    state->Gamepad.sThumbRX = input.right_x;
    state->Gamepad.sThumbRY = input.right_y;
}

void (*volatile g_game_thread_callback)() = nullptr;

std::atomic<std::uint32_t> g_inject_buttons{0};
std::atomic<ULONGLONG> g_inject_until{0};

DWORD WINAPI HookGetState(DWORD user_index, XINPUT_STATE* state) {
    // O jogo consulta o controle 0 uma vez por quadro na thread principal: e ali que
    // o multiplayer cria e move os personagens dos outros jogadores.
    if (user_index == 0) {
        if (auto callback = g_game_thread_callback) callback();
    }
    if (!state) return ERROR_BAD_ARGUMENTS;
    if (user_index == 0 && g_original_get_state) {
        DWORD result = g_original_get_state(user_index, state);
        if (g_inject_until.load() > GetTickCount64()) {
            if (result != ERROR_SUCCESS) { ZeroMemory(state, sizeof(*state)); result = ERROR_SUCCESS; }
            state->Gamepad.wButtons |= static_cast<WORD>(g_inject_buttons.load());
            ++state->dwPacketNumber;
        }
        if (result == ERROR_SUCCESS) {
            const ControllerInput local = FromXInput(state->Gamepad);
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_local_input = local;
            g_local_valid = true;
        }
        return result;
    }

    if (user_index == 1 && g_enabled.load()) {
        ControllerInput remote;
        bool available = false;
        bool send_start = false;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            available = g_remote_valid;
            if (available) {
                remote = g_remote_input;
                if (!g_start_sent) {
                    g_start_sent = true;
                    send_start = true;
                }
            }
        }
        if (available) {
            if (send_start) {
                remote = {};
                remote.buttons = XINPUT_GAMEPAD_START;
            }
            ToXInput(remote, state);
            return ERROR_SUCCESS;
        }
    }

    return g_original_get_state ? g_original_get_state(user_index, state) : ERROR_DEVICE_NOT_CONNECTED;
}

DWORD WINAPI HookGetCapabilities(DWORD user_index, DWORD flags, XINPUT_CAPABILITIES* caps) {
    if (!caps) return ERROR_BAD_ARGUMENTS;
    bool available = false;
    if (user_index == 1 && g_enabled.load()) {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        available = g_remote_valid;
    }
    if (available) {
        std::memset(caps, 0, sizeof(*caps));
        caps->Type = XINPUT_DEVTYPE_GAMEPAD;
        caps->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
        caps->Gamepad.wButtons = 0xffff;
        caps->Gamepad.bLeftTrigger = 0xff;
        caps->Gamepad.bRightTrigger = 0xff;
        caps->Gamepad.sThumbLX = 0x7fff;
        caps->Gamepad.sThumbLY = 0x7fff;
        caps->Gamepad.sThumbRX = 0x7fff;
        caps->Gamepad.sThumbRY = 0x7fff;
        return ERROR_SUCCESS;
    }
    return g_original_get_capabilities ? g_original_get_capabilities(user_index, flags, caps) : ERROR_DEVICE_NOT_CONNECTED;
}

bool PatchIat(IMAGE_THUNK_DATA32* slot, FARPROC replacement) {
    if (!slot || !replacement) return false;
    DWORD old_protect = 0;
    if (!VirtualProtect(&slot->u1.Function, sizeof(slot->u1.Function), PAGE_READWRITE, &old_protect)) return false;
    slot->u1.Function = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(replacement));
    DWORD ignored = 0;
    VirtualProtect(&slot->u1.Function, sizeof(slot->u1.Function), old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), &slot->u1.Function, sizeof(slot->u1.Function));
    return true;
}

bool PatchGameImports() {
    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386) return false;
    const auto& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!imports.VirtualAddress || !imports.Size) return false;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
    IMAGE_THUNK_DATA32* state_slot = nullptr;
    IMAGE_THUNK_DATA32* caps_slot = nullptr;
    for (; desc->Name; ++desc) {
        const char* dll = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dll, "XINPUT1_3.dll") != 0) continue;
        auto* lookup = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + desc->FirstThunk);
        for (; lookup->u1.AddressOfData; ++lookup, ++iat) {
            if (!IMAGE_SNAP_BY_ORDINAL32(lookup->u1.Ordinal)) continue;
            const WORD ordinal = IMAGE_ORDINAL32(lookup->u1.Ordinal);
            if (ordinal == 2) {
                state_slot = iat;
            } else if (ordinal == 4) {
                caps_slot = iat;
            }
        }
    }
    if (!state_slot || !caps_slot) return false;
    g_original_get_state = reinterpret_cast<GetStateFn>(state_slot->u1.Function);
    g_original_get_capabilities = reinterpret_cast<GetCapabilitiesFn>(caps_slot->u1.Function);
    if (!PatchIat(state_slot, reinterpret_cast<FARPROC>(&HookGetState))) {
        g_original_get_state = nullptr;
        g_original_get_capabilities = nullptr;
        return false;
    }
    if (!PatchIat(caps_slot, reinterpret_cast<FARPROC>(&HookGetCapabilities))) {
        PatchIat(state_slot, reinterpret_cast<FARPROC>(g_original_get_state));
        g_original_get_state = nullptr;
        g_original_get_capabilities = nullptr;
        return false;
    }
    return true;
}

} // namespace

bool Install() {
    if (g_installed.load()) return true;
    if (!PatchGameImports()) return false;
    g_installed = true;
    return true;
}

bool Installed() { return g_installed.load(); }

void SetEnabled(bool enabled) {
    g_enabled = enabled;
    if (!enabled) ClearRemoteInput();
}

void SetRemoteInput(const ControllerInput& input) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (!g_remote_valid) g_start_sent = false;
    g_remote_input = input;
    g_remote_valid = true;
}

void ClearRemoteInput() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_remote_input = {};
    g_remote_valid = false;
    g_start_sent = false;
}

bool GetLocalInput(ControllerInput* input) {
    if (!input) return false;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (!g_local_valid) return false;
    *input = g_local_input;
    return true;
}

void SetGameThreadCallback(void (*callback)()) { g_game_thread_callback = callback; }

void InjectLocalButtons(std::uint16_t buttons, unsigned milliseconds) {
    g_inject_buttons = buttons;
    g_inject_until = GetTickCount64() + milliseconds;
}

} // namespace runtime::multiplayer::input_bridge
