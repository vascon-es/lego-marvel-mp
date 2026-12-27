#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>

#include "runtime/marvel_adapter.h"
#include "runtime/overlay.h"
#include "runtime/input_bridge.h"
#include "runtime/mp_net.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <fstream>
#include <sstream>
#include <vector>
#include <map>
#include <deque>

namespace runtime::marvel {
namespace {

constexpr DWORD kExpectedSizeOfImage = 0x1BE9000;

Options g_options;
std::function<void(const std::string&)> g_log;
std::uintptr_t g_base = 0, g_end = 0;
bool g_ready = false;

std::mutex g_mutex;

struct Vec3 { float x, y, z; };

// Guarded reads/writes: the game may free the object between reading the
// pointer and the access (level change, character removed).
bool ReadU32(std::uintptr_t address, std::uint32_t* out) {
    __try {
        *out = *reinterpret_cast<volatile std::uint32_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadVec(std::uintptr_t address, Vec3* out) {
    __try {
        const volatile float* f = reinterpret_cast<volatile float*>(address);
        out->x = f[0];
        out->y = f[1];
        out->z = f[2];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WriteU32(std::uintptr_t address, std::uint32_t value) {
    __try {
        *reinterpret_cast<volatile std::uint32_t*>(address) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WriteFloat(std::uintptr_t address, float value) {
    __try {
        *reinterpret_cast<volatile float*>(address) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WriteVec(std::uintptr_t address, const Vec3& v) {
    __try {
        volatile float* f = reinterpret_cast<volatile float*>(address);
        f[0] = v.x;
        f[1] = v.y;
        f[2] = v.z;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool InImage(std::uintptr_t value) { return value >= g_base && value < g_end; }
bool Plausible(const Vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
           std::fabs(v.x) < 1e6f && std::fabs(v.y) < 1e6f && std::fabs(v.z) < 1e6f;
}

// Valid player = non-null pointer, vtable inside the executable, finite position.
std::uintptr_t Player(int index) {
    if (!g_ready) return 0;
    std::uint32_t player = 0, vtable = 0;
    if (!ReadU32(g_base + g_options.player_table_rva + index * 4u, &player) || player < 0x10000) return 0;
    if (!ReadU32(player, &vtable) || !InImage(vtable)) return 0;
    Vec3 pos{};
    if (!ReadVec(player + g_options.position_offset, &pos) || !Plausible(pos)) return 0;
    return player;
}

bool PlayerPos(int index, Vec3* out) {
    const std::uintptr_t player = Player(index);
    return player && ReadVec(player + g_options.position_offset, out) && Plausible(*out);
}

bool CopyText(std::uintptr_t text, char* buffer, int size) {
    __try {
        for (int i = 0; i < size - 1; ++i) {
            const char c = reinterpret_cast<const volatile char*>(text)[i];
            buffer[i] = c;
            if (!c) return true;
        }
        buffer[size - 1] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Character definition name: [character+0x1C0]+0xC (e.g. "IronManM6", "Hulk"), accepted by TypeByName.
std::string CharacterName(std::uintptr_t character) {
    std::uint32_t holder = 0, text = 0;
    if (!character || !ReadU32(character + 0x1C0, &holder) || holder < 0x10000) return {};
    if (!ReadU32(holder + 0xC, &text) || text < 0x10000) return {};
    char buffer[48] = {};
    if (!CopyText(text, buffer, sizeof(buffer))) return {};
    for (const char* c = buffer; *c; ++c) {
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) return {};
    }
    return buffer;
}

std::string LevelKey(); // defined near the test commands

std::string Hex(std::uintptr_t v) {
    char text[16];
    std::snprintf(text, sizeof(text), "%08X", static_cast<unsigned>(v));
    return text;
}

std::string Pos(const Vec3& v) {
    char text[64];
    std::snprintf(text, sizeof(text), "(%.2f, %.2f, %.2f)", v.x, v.y, v.z);
    return text;
}


// ---------------------------------------------------------------------------
// Native functions of this build (VA with base 0x400000; see docs/REVERSE_ENGINEERING.md).
constexpr std::uintptr_t kVaCharTypeManager = 0x181D744; // global pointer to the type manager
constexpr std::uintptr_t kVaTypeByName = 0xB74A20;       // short __thiscall(mgr, const char* name)
constexpr std::uintptr_t kVaWorldOf = 0x7AC490;          // void* __thiscall(object)
constexpr std::uintptr_t kVaCreateCharacter = 0xE3EB10;  // void* __cdecl(world, type, pos*, angle16, name*, flags)
constexpr std::uintptr_t kVaCurrentLevel = 0x19ADDD4;    // int: current level index (written at 0xBAEA41)
constexpr std::uintptr_t kVaLevelTable = 0x19AF76C;      // pointer to the level definitions (stride 0x2AC, path at +0)
constexpr std::uintptr_t kVaLevelCount = 0x19AF770;      // number of levels (44 in this build)
constexpr std::uintptr_t kVaTeleport = 0xABD900;         // void __cdecl(character, float pos[4], angle16, flags)
constexpr int kTeleportFlags = 0x59D;                     // value the game itself uses at 0x9478D0

std::uintptr_t Rebase(std::uintptr_t va) { return g_base + va - 0x400000; }

using TypeByNameFn = int(__thiscall*)(void*, const char*);
using WorldOfFn = void*(__thiscall*)(void*);
using TeleportFn = void(__cdecl*)(void*, const float*, int, int);
using CreateCharacterFn = void*(__cdecl*)(void*, int, const float*, int, const char*, int);

bool CallTypeByName(const char* name, int* out) {
    __try {
        void* manager = *reinterpret_cast<void**>(Rebase(kVaCharTypeManager));
        if (!manager) return false;
        *out = reinterpret_cast<TypeByNameFn>(Rebase(kVaTypeByName))(manager, name);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallWorldOf(std::uintptr_t object, std::uintptr_t* out) {
    __try {
        *out = reinterpret_cast<std::uintptr_t>(reinterpret_cast<WorldOfFn>(Rebase(kVaWorldOf))(reinterpret_cast<void*>(object)));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// --- Load a character on demand: the "LoadCharacter" script action (SAction_LoadCharacter, 0xCD7360) ---
// It reads from the context: [[ctx+0xC]+0xC] = owner (needs +0x5C4 != 0; the loader is at +0x630) and the name
// from the argument [ctx+0x2C][byte ctx+0x31 - 1]+0x14 -> index in the table [ctx+0x1C] (12 bytes per item) -> +0x18.
constexpr std::uintptr_t kVaScriptLoadCharacter = 0xCD7360;
constexpr std::uintptr_t kVaFindCharDef = 0x707B40; // CharDef* __cdecl(name, 0)

bool CallFindCharDef(const char* name, std::uintptr_t* out) {
    __try {
        *out = reinterpret_cast<std::uintptr_t>(
            reinterpret_cast<void*(__cdecl*)(const char*, int)>(Rebase(kVaFindCharDef))(name, 0));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallScriptLoad(void* ctx) {
    __try {
        static std::uint32_t dummy_action[16] = {};
        reinterpret_cast<int(__thiscall*)(void*, void*)>(Rebase(kVaScriptLoadCharacter))(dummy_action, ctx);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Asks the game to load the character (asynchronous). owner = WorldOf of a character in the level.
bool RequestCharacterLoad(std::uintptr_t owner, const char* name) {
    std::uint32_t argument[8] = {};          // +0x18 = name
    argument[6] = reinterpret_cast<std::uint32_t>(name);
    std::uint32_t table[3] = {reinterpret_cast<std::uint32_t>(argument), 0, 0};
    std::uint32_t node[8] = {};              // +0x14 = index 0
    std::uint32_t nodes[1] = {reinterpret_cast<std::uint32_t>(node)};
    std::uint32_t holder[8] = {};            // +0xC = owner
    holder[3] = static_cast<std::uint32_t>(owner);
    std::uint8_t ctx[0x40] = {};
    *reinterpret_cast<std::uint32_t*>(ctx + 0x0C) = reinterpret_cast<std::uint32_t>(holder);
    *reinterpret_cast<std::uint32_t*>(ctx + 0x1C) = reinterpret_cast<std::uint32_t>(table);
    *reinterpret_cast<std::uint32_t*>(ctx + 0x2C) = reinterpret_cast<std::uint32_t>(nodes);
    ctx[0x31] = 1;
    return CallScriptLoad(ctx);
}

bool CallCreate(std::uintptr_t world, int type, const float* pos, int angle, std::uintptr_t* out) {
    __try {
        *out = reinterpret_cast<std::uintptr_t>(reinterpret_cast<CreateCharacterFn>(Rebase(kVaCreateCharacter))(
            reinterpret_cast<void*>(world), type, pos, angle, nullptr, 1));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Movement the way the AI does it (0x4D0790): requested velocity + movement command applied to the controller.
constexpr std::uintptr_t kVaSetWantedVelocity = 0x940350; // void __thiscall(character, const float v[4])
constexpr std::uintptr_t kVaInitMoveInput = 0x4AC070;     // void __thiscall(command, controller)
constexpr std::uintptr_t kVaApplyMoveInput = 0x97BE70;    // void __thiscall(controller, command)
constexpr unsigned kControllerOffset = 0x428;             // [character+0x428]: controller (+0x70 = character)
using SetWantedFn = void(__thiscall*)(void*, const float*);
using InitInputFn = void(__thiscall*)(void*, void*);
using ApplyInputFn = void(__thiscall*)(void*, void*);

// Test: extra bits in the movement command (command "cmdbits <offset> <hex> <frames>").
unsigned g_cmd_offset = 0x20, g_cmd_bits = 0, g_cmd_frames = 0;

// State/action change (0x970800, the character's virtual method +0x104): ChangeState(type, parameter, ?, subtype).
// Types seen: 15 idle/walking, 0 attack, 16 jump, 19 fall/landing, 226 Hulk special.
constexpr std::uintptr_t kVaChangeState = 0x970800;
constexpr unsigned kStateTypeOffset = 0x41C, kStateSubOffset = 0x420;
constexpr int kDefaultState = 15;
constexpr std::uintptr_t kVaAttackStateType = 0x14F0AE0; // attack state number (registered at load)
constexpr std::uintptr_t kVaDeathStateTypeEarly = 0x14E3838; // death state number (same as kVaDeathStateType below)

// Movement states: the ghost already reproduces them from position/velocity (idle/walking, falling, landing).
// The jump (16) is sent as an action so the ghost plays the jump animation.
bool IsMovementState(int type) { return type == 15 || type == 17 || type == 19; }
using ChangeStateFn = void(__thiscall*)(void*, int, int, int, int);

bool CallChangeState(std::uintptr_t character, int type, int sub, int extra = 0) {
    __try {
        reinterpret_cast<ChangeStateFn>(Rebase(kVaChangeState))(reinterpret_cast<void*>(character), type, 0, extra, sub);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// --- Local player actions: a detour on ChangeState (0x970800) records each P1 action with its data ---
// Function start: push -1 (6A FF) + push imm32 (68 ...) = 7 bytes, already relocated in memory.
struct LocalAction {
    unsigned seq = 0;
    int type = -1, sub = -1;
    bool has_block = false, has_param = false;
    int extra = 0;
    std::uint32_t d0 = 0, d1 = 0;
};
volatile std::uintptr_t g_local_player = 0; // current P1 (decided once per game frame, see ResolveLocalPlayer)
LocalAction g_local_action;                 // written only on the game thread
LocalAction g_sent_action;                  // action currently going out in the state (game thread)
ULONGLONG g_sent_action_at = 0;

// ---- Hand-over between the network thread (Worker: capture_local, capture_events, apply_remote_event,
// Diagnostics) and the game thread (GameThreadTick). Everything below is only touched under g_sync_mutex, and the
// lock is never held while calling into the game (a game call can re-enter OnStateChange on the same thread).
std::mutex g_sync_mutex;
std::deque<LocalAction> g_action_queue;      // P1 actions not yet shown to the network (filled by OnStateChange)
multiplayer::PlayerState g_local_snapshot;   // P1 as of the last game frame (built by the game thread)
bool g_local_snapshot_valid = false;
ULONGLONG g_local_snapshot_at = 0;
std::vector<std::string> g_outgoing_events;  // objects broken / enemies defeated here, waiting for the network
std::deque<std::string> g_incoming_events;   // the same from the others, applied on the game thread
std::string g_diag_snapshot;                 // status line for the log (built by the game thread)
void* g_state_resume = nullptr;
bool g_state_hooked = false;

void ReadBlock(const std::uint32_t* block, std::uint32_t* d0, std::uint32_t* d1, bool* ok) {
    __try {
        *d0 = block[0];
        *d1 = block[1];
        *ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *ok = false;
    }
}

void __stdcall OnStateChange(std::uintptr_t self, int type, const std::uint32_t* param, int extra, int sub) {
    // Movement (idle, jump, fall) does not count: otherwise going back to normal erases the hit before it is sent.
    if (!self || self != g_local_player || type < 0 || IsMovementState(type)) return;
    // Dying is not replayed on the ghosts: the others would see our ghost fall dead (and the ghost would respawn).
    std::uint32_t death_type = 0;
    if (ReadU32(Rebase(kVaDeathStateTypeEarly), &death_type) && static_cast<int>(death_type) == type) return;
    LocalAction next;
    next.seq = g_local_action.seq + 1;
    next.type = type;
    next.sub = sub;
    next.extra = extra;
    next.has_param = param != nullptr;
    // The normal attack (type [0x14F0AE0], from 0xACE960) carries a {u16, u16, u32, target} block; the target is not valid over the network.
    std::uint32_t attack_type = 0;
    if (param && ReadU32(Rebase(kVaAttackStateType), &attack_type) && static_cast<int>(attack_type) == type)
        ReadBlock(param, &next.d0, &next.d1, &next.has_block);
    g_local_action = next;
    std::lock_guard<std::mutex> lock(g_sync_mutex);
    g_action_queue.push_back(next);
    if (g_action_queue.size() > 8) g_action_queue.pop_front(); // combos: keep the latest ones
}

__declspec(naked) void StateChangeStub() {
    __asm {
        pushad
        pushfd
        mov eax, [esp + 36 + 16] // subtype (4th argument)
        push eax
        mov eax, [esp + 40 + 12] // 3rd argument
        push eax
        mov eax, [esp + 44 + 8]  // parameter (2nd argument)
        push eax
        mov eax, [esp + 48 + 4]  // type (1st argument)
        push eax
        push ecx                 // character
        call OnStateChange
        popfd
        popad
        jmp dword ptr [g_state_resume]
    }
}

bool InstallStateHook() {
    if (g_state_hooked) return true;
    auto* target = reinterpret_cast<std::uint8_t*>(Rebase(kVaChangeState));
    const bool chained = target[0] == 0xE9; // another copy of the DLL already detoured it
    if (!chained && (target[0] != 0x6A || target[1] != 0xFF || target[2] != 0x68)) return false;
    auto* trampoline = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!trampoline) return false;
    if (chained) {
        const std::uintptr_t previous = reinterpret_cast<std::uintptr_t>(target + 5) + *reinterpret_cast<std::int32_t*>(target + 1);
        trampoline[0] = 0xE9;
        *reinterpret_cast<std::int32_t*>(trampoline + 1) =
            static_cast<std::int32_t>(previous - reinterpret_cast<std::uintptr_t>(trampoline + 5));
    } else {
        std::memcpy(trampoline, target, 7);
        trampoline[7] = 0xE9;
        *reinterpret_cast<std::int32_t*>(trampoline + 8) =
            static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(target + 7) - reinterpret_cast<std::uintptr_t>(trampoline + 12));
    }
    g_state_resume = trampoline;
    DWORD old = 0;
    if (!VirtualProtect(target, 7, PAGE_EXECUTE_READWRITE, &old)) return false;
    target[0] = 0xE9;
    *reinterpret_cast<std::int32_t*>(target + 1) =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&StateChangeStub) - reinterpret_cast<std::uintptr_t>(target + 5));
    if (!chained) {
        target[5] = 0x90;
        target[6] = 0x90;
    }
    VirtualProtect(target, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 7);
    g_state_hooked = true;
    return true;
}

// Actions with data (attack): the parameter points to a {u16, u16, u32, target} block.
bool CallChangeStateBlock(std::uintptr_t character, int type, std::uint32_t* block) {
    __try {
        reinterpret_cast<void(__thiscall*)(void*, int, void*, int, int)>(Rebase(kVaChangeState))(
            reinterpret_cast<void*>(character), type, block, 0, -1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int ReadStateType(std::uintptr_t character, int* sub) {
    std::uint32_t type = 0, subtype = 0;
    if (!ReadU32(character + kStateTypeOffset, &type) || !ReadU32(character + kStateSubOffset, &subtype)) return -1;
    if (sub) *sub = static_cast<std::int16_t>(subtype & 0xffff);
    return static_cast<int>(type);
}

bool CallDriveLikeAi(std::uintptr_t character, float vx, float vz) {
    std::uint32_t controller = 0;
    if (!ReadU32(character + kControllerOffset, &controller) || controller < 0x10000) return false;
    __try {
        alignas(16) const float velocity[4] = {vx, 0.0f, vz, 1.0f};
        reinterpret_cast<SetWantedFn>(Rebase(kVaSetWantedVelocity))(reinterpret_cast<void*>(character), velocity);
        alignas(16) unsigned char input[0x40] = {};
        reinterpret_cast<InitInputFn>(Rebase(kVaInitMoveInput))(input, reinterpret_cast<void*>(controller));
        *reinterpret_cast<std::uint32_t*>(input + 0x20) |= 1;
        if (g_cmd_frames > 0 && g_cmd_offset + 4 <= sizeof(input)) {
            *reinterpret_cast<std::uint32_t*>(input + g_cmd_offset) |= g_cmd_bits;
            --g_cmd_frames;
        }
        reinterpret_cast<ApplyInputFn>(Rebase(kVaApplyMoveInput))(reinterpret_cast<void*>(controller), input);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallTeleport(std::uintptr_t character, const Vec3& pos, int angle, int flags) {
    __try {
        const float p[4] = {pos.x, pos.y, pos.z, 1.0f};
        reinterpret_cast<TeleportFn>(Rebase(kVaTeleport))(reinterpret_cast<void*>(character), p, angle & 0xffff, flags);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}


// Sub-millisecond clock for the ghosts' movement (GetTickCount64 only moves in ~16 ms steps).
double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// Ghosts: one extra character per remote player, as in LEGO Dimensions (no co-op).
struct RemoteTarget {
    Vec3 pos{};
    std::string name; // nickname (shown above the character)
    std::string level; // "index:path" of the remote player's level
    std::string character;
    int angle = 0; // facing 0..0xFFFF (character field +0x94)
    float vel_x = 0.0f, vel_z = 0.0f;
    unsigned action_seq = 0;
    bool action_block = false;
    int action_extra = 0;
    std::uint32_t action_d0 = 0, action_d1 = 0;
    int action = -1, action_sub = -1; // friend's current state type (+0x41C) and subtype (+0x420); ground velocity (+0x320/+0x328) drives the walk animation
    ULONGLONG updated = 0;
    // Snapshot buffer: every position received, stamped with the moment the friend's game captured it (their
    // clock moved onto ours through the smallest delay seen), on a sub-millisecond clock. The ghost is shown
    // kInterpDelayMs in the past, interpolated between the two samples around that moment, so neither uneven
    // packet arrival nor the 16 ms GetTickCount steps make it stutter.
    struct Sample { double t; Vec3 pos; float vx, vz; int angle; };
    std::deque<Sample> samples;
    bool has_clock = false;
    std::uint32_t last_sent = 0; // friend's clock (ms) in the last packet
    double sender_ms = 0.0;      // the same, unwrapped
    double clock_offset = 0.0;   // our clock - their clock, smallest seen (creeps up slowly to follow route changes)
};
struct Ghost {
    std::uintptr_t object = 0; // character object (same class as P1)
    std::string wanted;        // character the remote player asked for
    std::string shown;         // character actually created (may be the stand-in)
    Vec3 last_sent{};
    int last_angle = -1;
    unsigned last_action_seq = 0;
    ULONGLONG action_until = 0; // during an action the ghost is not teleported (teleporting cancels the action)
    ULONGLONG last_teleport = 0;
    ULONGLONG off_since = 0;
    ULONGLONG last_drive = 0;  // mode 4: last frame the position was slid
    Vec3 wrote{};              // mode 4: position written last frame (to measure what the game changes)
    bool has_wrote = false;
    Vec3 still{};              // mode 5: where it was when it last made progress
    ULONGLONG still_since = 0;   // since when the ghost is too far from the friend's spot (0 = close enough)
    ULONGLONG retry_at = 0;    // stand-in in use: when to retry the right character
    bool hidden = false;
};

std::map<int, RemoteTarget> g_targets; // guarded by g_mutex (written by the network thread)
std::map<int, Ghost> g_ghosts;         // game thread only
std::vector<Ghost> g_pool;             // hidden characters kept for reuse
std::string g_ghost_info;              // ghost summary for the status line (guarded by g_mutex)
std::atomic<bool> g_skip_cutscenes{false};
std::atomic<std::uint16_t> g_skip_button{0x0010}; // XINPUT_GAMEPAD_START (command "skipbtn <hex>" changes it)

bool IsGhostObject(std::uintptr_t object) {
    for (const auto& [peer, ghost] : g_ghosts) if (ghost.object == object) return true;
    for (const auto& ghost : g_pool) if (ghost.object == object) return true;
    return false;
}
std::uintptr_t g_world = 0;
std::string g_level;
ULONGLONG g_next_create = 0;
unsigned g_created = 0, g_teleports = 0, g_failures = 0, g_actions = 0;
// Ghost motion diagnostics (mode 4), logged and reset every 5 s.
struct MotionStats {
    unsigned frames = 0, tp_first = 0, tp_far = 0, tp_height = 0;
    float game_moved = 0, game_moved_max = 0, game_moved_y_max = 0, gap = 0, gap_max = 0;
} g_motion;
ULONGLONG g_motion_logged = 0;

constexpr std::size_t kMaxGhosts = 15;
// Animation tests (commands "ghostmode" and "poke"): 0 = teleport only, 1 = teleport + velocity,
// 2 = velocity, teleport only when far, 3 = moved like the AI, 4 = position slid every frame,
// 5 = steered like a controller, 6 = puppet: interpolated network position fixed after physics (default).
int g_ghost_mode = 6;
bool g_sync_actions = true; // replay the friend's actions on the ghost (command "actions 0" turns it off)
std::vector<std::pair<unsigned, float>> g_pokes; // written on every ghost every frame
constexpr float kHiddenDepth = -10000.0f;
// Scale: one position unit (+0x50) is about 22 velocity units (+0x320, roughly metres): measured with a running Hulk
// (3.8 velocity vs 0.17 position per second) and a test character created 0.3 units away (~4 minifigs).
constexpr float kVelocityPerUnit = 22.0f;
constexpr float kFarDistance = 0.15f;  // ~3 m off for a while: teleport to the friend's spot
constexpr float kDeadZone = 0.01f;     // ~0.2 m: close enough, no pull
constexpr float kMaxDriveSpeed = 4.0f; // velocity units (~running speed)
constexpr float kMoveDistance = 0.01f; // ~0.2 m: the friend moved
constexpr float kStepHeight = 0.06f;   // ~1.3 m: higher than a step or ramp (jump/flight)
constexpr float kSnapDistance = 0.3f;  // ~7 m: so far that it teleports at once
constexpr ULONGLONG kOffGraceMs = 800; // closer than that: let it walk back for a moment before teleporting
constexpr float kFallDepth = 0.1f;     // ~2 m below: fell through the floor
constexpr float kTagHeight = 0.1f;     // nametag above a minifig's head
constexpr float kTagHeightBig = 0.16f; // above a big figure (Hulk)
const char* const kFallbackCharacters[] = {"Hulk", "SpiderMan", "Shield_Drone"};

constexpr std::uintptr_t kVaActiveCharacters = 0x1999970; // list of the active characters in the level
constexpr unsigned kAngleOffset = 0x94;                     // u16: character facing (0x4000 = 90°)
constexpr unsigned kWantedVelocity = 0x300; // velocity requested by the controller (x, y, z, 1), max ~2.5
constexpr unsigned kBodyOffset = 0x184;   // character -> physics body; the game copies body+0x70 to +0x50
constexpr unsigned kBodyPosition = 0x70;
constexpr unsigned kVelocity = 0x320;       // actual velocity; the walk/run animation follows it
constexpr float kAngleToRadians = 6.28318530718f / 65536.0f;

// A character hidden far below the map leaves this list and teleporting it starts to fail.
bool InActiveList(std::uintptr_t object) {
    for (unsigned i = 0; i < 64; ++i) {
        std::uint32_t entry = 0;
        if (!ReadU32(Rebase(kVaActiveCharacters) + i * 4, &entry)) return false;
        if (entry == object) return true;
    }
    return false;
}

int ReadAngle(std::uintptr_t character) {
    std::uint32_t value = 0;
    if (!ReadU32(character + kAngleOffset, &value)) return 0;
    return static_cast<int>(value & 0xffff);
}

bool GhostAlive(const Ghost& ghost, std::uint32_t player_vtable) {
    std::uint32_t vt = 0;
    return ghost.object && ReadU32(ghost.object, &vt) && vt == player_vtable;
}

std::map<std::string, ULONGLONG> g_load_requested; // character -> when we asked for it to load
unsigned g_loads = 0;
// Streaming: right after a load request the game already creates the character, but a character created before its
// model arrived stays invisible for good. The game itself asks 0xC75CE0([0x181D744], type, 0x1F) before creating one
// (0xA3095D: 0 = not loaded yet); the ghost waits for the same answer (the stand-in is used meanwhile).
constexpr std::uintptr_t kVaCharacterResource = 0xC75CE0;
bool CharacterReady(int type) {
    std::uint32_t manager = 0;
    if (!ReadU32(Rebase(kVaCharTypeManager), &manager) || manager < 0x10000) return true; // cannot tell: as before
    __try {
        return reinterpret_cast<void*(__thiscall*)(void*, int, int)>(Rebase(kVaCharacterResource))(
                   reinterpret_cast<void*>(manager), type, 0x1F) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

std::uintptr_t CreateGhost(std::uintptr_t world, const RemoteTarget& target, std::string* shown, bool only_wanted = false) {
    std::vector<std::string> names;
    if (!target.character.empty() && target.character != "-") names.push_back(target.character);
    if (only_wanted && names.empty()) return 0;
    if (!g_options.ghost_character.empty()) names.push_back(g_options.ghost_character);
    for (const char* name : kFallbackCharacters) names.push_back(name);
    for (const auto& name : names) {
        int type = -1;
        if (!CallTypeByName(name.c_str(), &type) || type < 0) continue;
        const float pos[16] = {target.pos.x, target.pos.y, target.pos.z, 1.0f};
        std::uintptr_t handle = 0;
        // Not loaded (or its model still streaming in): ask for it and use the stand-in meanwhile.
        if (!CharacterReady(type) || !CallCreate(world, type, pos, 0, &handle) || !handle) {
            if (name == target.character) {
                // Ask the game to load the friend's character; use the stand-in meanwhile.
                const ULONGLONG now = GetTickCount64();
                auto& last = g_load_requested[name];
                if (last == 0 || now - last > 5000) {
                    last = now;
                    if (RequestCharacterLoad(world, name.c_str())) {
                        ++g_loads;
                        if (g_log) g_log("Carregando personagem " + name + " para o fantasma.");
                    }
                }
            }
            if (only_wanted) break;
            continue;
        }
        if (g_log) g_log("Fantasma criado: " + name + " em " + Pos(target.pos) + " objeto " + Hex(handle - 0x248));
        ++g_created;
        if (shown) *shown = name;
        return handle - 0x248; // CreateCharacter returns character+0x248
    }
    ++g_failures;
    return 0;
}

void Hide(Ghost& ghost) {
    Vec3 pos{};
    if (ReadVec(ghost.object + g_options.position_offset, &pos)) {
        pos.y = kHiddenDepth;
        CallTeleport(ghost.object, pos, 0, kTeleportFlags);
    }
    ghost.hidden = true;
}

// Is the player really playing? On the title screen/menus the game already has a "P1" (Manhattan loads in the
// background), but it is not a character in the world: creating ghosts or loading characters then crashes the game.
ULONGLONG g_in_world_since = 0;
ULONGLONG g_world_lost_at = 0; // when the player stopped looking valid (0 = valid)
bool g_world_ready = false;

// ---- Local player ----
// The P1 slot (0x1961CB8) is the reference, as before. During a character swap or a transition it can be empty or
// point at something that is not a character for a frame or two: then the game's current controlled character
// ([0x1999B98], same object as the slot in normal play) is used, and failing that the last good character for up to
// 1.5 s. So the result never flashes to 0 and the ghosts never drop. (Measured: 0x93FAE0 "player of character" is
// NOT a human test: it also answers for enemies, e.g. Goon_Sandman, so it is not used here.)
constexpr std::uintptr_t kVaControlledCharacter = 0x1999B98;
constexpr ULONGLONG kLocalGraceMs = 1500;
bool IsCharacter(std::uintptr_t object) {
    std::uint32_t vtable = 0;
    Vec3 pos{};
    return object >= 0x10000 && ReadU32(object, &vtable) && vtable == static_cast<std::uint32_t>(Rebase(0x11E111C)) &&
           ReadVec(object + g_options.position_offset, &pos) && Plausible(pos);
}
std::uintptr_t ResolveLocalPlayer() {
    static std::uintptr_t last_good = 0;
    static ULONGLONG last_good_at = 0;
    const ULONGLONG now = GetTickCount64();
    std::uintptr_t chosen = Player(0);
    if (!IsCharacter(chosen)) {
        std::uint32_t controlled = 0;
        if (ReadU32(Rebase(kVaControlledCharacter), &controlled) && IsCharacter(controlled) && !IsGhostObject(controlled))
            chosen = controlled;
    }
    if (chosen && IsCharacter(chosen)) {
        last_good = chosen;
        last_good_at = now;
        return chosen;
    }
    if (last_good && now - last_good_at < kLocalGraceMs && IsCharacter(last_good)) return last_good;
    return chosen; // the slot as it is (menus, loading): CheckLocalInWorld decides
}

bool CheckLocalInWorld(std::uintptr_t p1) {
    bool ok = false;
    if (p1) {
        std::uint32_t vtable = 0;
        Vec3 pos{};
        ok = ReadU32(p1, &vtable) && vtable == static_cast<std::uint32_t>(Rebase(0x11E111C)) &&
             ReadVec(p1 + g_options.position_offset, &pos) && std::isfinite(pos.x) && std::isfinite(pos.y) &&
             std::isfinite(pos.z) && (std::fabs(pos.x) + std::fabs(pos.y) + std::fabs(pos.z)) > 0.05f;
    }
    const ULONGLONG now = GetTickCount64();
    if (!ok) {
        // A frame or two without a valid player (character swap, animation): keep counting as in the world for
        // 1.5 s, or the others would see us vanish and our ghosts would drop. Longer than that: menu or loading.
        if (!g_world_lost_at) g_world_lost_at = now;
        if (g_world_ready && now - g_world_lost_at < kLocalGraceMs) return false;
        g_in_world_since = 0;
        g_world_ready = false;
        return false;
    }
    g_world_lost_at = 0;
    if (!g_in_world_since) g_in_world_since = now;
    g_world_ready = now - g_in_world_since >= 2000;
    return g_world_ready;
}

// ---- Ghost puppets -------------------------------------------------------------------------------------
// Every frame, after the physics step, the game copies each character's position from its physics body
// ([character+0x184], position at +0x70, height at +0x14C plus a centre offset at +0x128) to character+0x50
// (call at 0x9587FD to 0xEAA800). That call is redirected here: for ghosts the copy is replaced by the
// network position, and the body is put there too, so physics, AI and collisions can never move a ghost.
constexpr std::uintptr_t kVaBodyCopyCall = 0x9587FD, kVaBodyCopy = 0xEAA800;
struct PuppetSlot { std::uintptr_t object; float x, y, z; };
PuppetSlot g_puppets[32] = {};
unsigned g_puppet_count = 0;  // written only by the game thread
std::uintptr_t g_body_copy = 0;
bool g_puppet_hooked = false;
unsigned g_puppet_frames = 0;

void __fastcall BodyCopyHook(void* body, void* /*edx*/, float* dest) {
    reinterpret_cast<void(__thiscall*)(void*, float*)>(g_body_copy)(body, dest);
    const std::uintptr_t character = reinterpret_cast<std::uintptr_t>(dest) - 0x50;
    for (unsigned i = 0; i < g_puppet_count; ++i) {
        const PuppetSlot& slot = g_puppets[i];
        if (slot.object != character) continue;
        __try {
            auto* b = static_cast<unsigned char*>(body);
            const float centre = *reinterpret_cast<float*>(b + 0x128);
            // The bounding box (+0x5C min, +0x68 max, built from the body just before) and the root position at
            // +0x160 (what the model is drawn at) must move with it, or the model stays where physics left it
            // (or is culled as off-screen) while only the name tag follows.
            const float dx = slot.x - dest[0], dy = slot.y - dest[1], dz = slot.z - dest[2];
            auto* c = reinterpret_cast<float*>(character);
            c[0x5C / 4] += dx; c[0x60 / 4] += dy; c[0x64 / 4] += dz;
            c[0x68 / 4] += dx; c[0x6C / 4] += dy; c[0x70 / 4] += dz;
            c[0x160 / 4] = slot.x;
            c[0x164 / 4] = slot.y;
            c[0x168 / 4] = slot.z;
            dest[0] = slot.x;
            dest[1] = slot.y;
            dest[2] = slot.z;
            *reinterpret_cast<float*>(b + 0x70) = slot.x;
            *reinterpret_cast<float*>(b + 0x74) = slot.y - centre;
            *reinterpret_cast<float*>(b + 0x78) = slot.z;
            *reinterpret_cast<float*>(b + 0x14C) = slot.y - centre;
            ++g_puppet_frames;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return;
    }
}

bool InstallPuppetHook() {
    if (g_puppet_hooked) return true;
    auto* site = reinterpret_cast<std::uint8_t*>(Rebase(kVaBodyCopyCall));
    if (site[0] != 0xE8) return false;
    const std::uintptr_t current = reinterpret_cast<std::uintptr_t>(site + 5) + *reinterpret_cast<std::int32_t*>(site + 1);
    if (current != Rebase(kVaBodyCopy)) return false; // not the expected game code
    g_body_copy = current;
    DWORD old = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<std::int32_t*>(site + 1) =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&BodyCopyHook) - reinterpret_cast<std::uintptr_t>(site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    g_puppet_hooked = true;
    return true;
}

// Crash guards. Some character abilities ask the character for its player (0x93FAE0) and use the answer without
// checking it; a ghost has no player, so the game read address 0x24C and closed (LEGOMarvel.exe+819589, called from
// +12D175). Each "add eax, 248h" right after such a call becomes: if eax is 0, take the path the game already has
// for "no target"; otherwise continue as before.
struct CrashGuard { std::uintptr_t site; std::uintptr_t skip; }; // site = "add eax,248h" (05 48 02 00 00)
constexpr CrashGuard kCrashGuards[] = {
    {0x52D15A, 0x52D192}, // ability state: [ebx] stays 0 -> ends the state (0x52DB09)
    {0x555223, 0x5552A1}, // same check the function already does just above for another character
};
// WeakRef::Init (0xC19580 and 0x472489): "push esi; mov esi,[esp+8]; test esi,esi; je <null path>". A ghost can hand
// it a small bogus pointer (not 0) that it then writes through. Only the first 5 bytes (push + mov, whole
// instructions) become a jump to a stub that does the same two instructions, treats esi < 0x10000 as null (the
// function's own null path: pop esi; ret 4) and otherwise returns to the original "test esi,esi".
struct WeakRefGuard { std::uintptr_t site; std::uint8_t disp; std::uintptr_t null_path; };
constexpr WeakRefGuard kWeakRefGuards[] = {
    {0xC19580, 0x27, 0xC195B0},
    {0x472489, 0x2D, 0x4724BF},
};
void InstallWeakRefGuards() {
    for (const WeakRefGuard& guard : kWeakRefGuards) {
        auto* site = reinterpret_cast<std::uint8_t*>(Rebase(guard.site));
        const std::uint8_t expected[9] = {0x56, 0x8B, 0x74, 0x24, 0x08, 0x85, 0xF6, 0x74, guard.disp};
        if (std::memcmp(site, expected, sizeof(expected)) != 0) {
            if (g_log) g_log("Proteção WeakRef não aplicada em " + Hex(static_cast<std::uint32_t>(guard.site)) + " (código diferente).");
            continue;
        }
        auto* stub = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!stub) continue;
        std::uint8_t* p = stub;
        std::memcpy(p, site, 5); p += 5;                            // push esi; mov esi,[esp+8]
        *p++ = 0x81; *p++ = 0xFE;                                   // cmp esi, 0x10000
        *reinterpret_cast<std::uint32_t*>(p) = 0x10000; p += 4;
        *p++ = 0x0F; *p++ = 0x82;                                   // jb null path
        *reinterpret_cast<std::int32_t*>(p) = static_cast<std::int32_t>(Rebase(guard.null_path) - reinterpret_cast<std::uintptr_t>(p + 4));
        p += 4;
        *p++ = 0xE9;                                                // jmp site+5 (test esi,esi; je ...)
        *reinterpret_cast<std::int32_t*>(p) =
            static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(site + 5) - reinterpret_cast<std::uintptr_t>(p + 4));
        FlushInstructionCache(GetCurrentProcess(), stub, 32);
        DWORD old = 0;
        if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) continue;
        site[0] = 0xE9;
        *reinterpret_cast<std::int32_t*>(site + 1) =
            static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(stub) - reinterpret_cast<std::uintptr_t>(site + 5));
        VirtualProtect(site, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, 5);
    }
}

bool g_guards_done = false;
void InstallCrashGuards() {
    if (g_guards_done) return;
    g_guards_done = true;
    InstallWeakRefGuards();
    for (const CrashGuard& guard : kCrashGuards) {
        auto* site = reinterpret_cast<std::uint8_t*>(Rebase(guard.site));
        static const std::uint8_t expected[5] = {0x05, 0x48, 0x02, 0x00, 0x00};
        if (std::memcmp(site, expected, 5) != 0) {
            if (g_log) g_log("Proteção contra crash não aplicada em " + Hex(static_cast<std::uint32_t>(guard.site)) + " (código diferente).");
            continue;
        }
        auto* stub = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!stub) continue;
        std::uint8_t* p = stub;
        *p++ = 0x85; *p++ = 0xC0;                      // test eax, eax
        *p++ = 0x0F; *p++ = 0x84;                      // jz skip
        *reinterpret_cast<std::int32_t*>(p) = static_cast<std::int32_t>(Rebase(guard.skip) - reinterpret_cast<std::uintptr_t>(p + 4));
        p += 4;
        std::memcpy(p, expected, 5); p += 5;           // add eax, 248h
        *p++ = 0xE9;                                   // jmp back
        *reinterpret_cast<std::int32_t*>(p) =
            static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(site + 5) - reinterpret_cast<std::uintptr_t>(p + 4));
        FlushInstructionCache(GetCurrentProcess(), stub, 32);
        DWORD old = 0;
        if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) continue;
        site[0] = 0xE9;
        *reinterpret_cast<std::int32_t*>(site + 1) =
            static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(stub) - reinterpret_cast<std::uintptr_t>(site + 5));
        VirtualProtect(site, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, 5);
    }
    if (g_log) g_log("Proteções contra crash de habilidades nos fantasmas aplicadas.");
}

// Position shown for a friend now: the buffered samples kInterpDelayMs ago, interpolated (or, if the buffer
// ran dry, the last one carried forward by its velocity for at most 250 ms).
constexpr double kInterpDelayMs = 110.0;
bool SamplePosition(const std::deque<RemoteTarget::Sample>& samples, double now, Vec3* pos, float* vx, float* vz, int* angle) {
    if (samples.empty()) return false;
    const double t = now - kInterpDelayMs;
    if (t <= samples.front().t) {
        const auto& s = samples.front();
        *pos = s.pos; *vx = s.vx; *vz = s.vz; *angle = s.angle;
        return true;
    }
    for (std::size_t i = 1; i < samples.size(); ++i) {
        const auto& a = samples[i - 1];
        const auto& b = samples[i];
        if (t > b.t) continue;
        const float f = b.t > a.t ? static_cast<float>((t - a.t) / (b.t - a.t)) : 1.0f;
        pos->x = a.pos.x + (b.pos.x - a.pos.x) * f;
        pos->y = a.pos.y + (b.pos.y - a.pos.y) * f;
        pos->z = a.pos.z + (b.pos.z - a.pos.z) * f;
        *vx = a.vx + (b.vx - a.vx) * f;
        *vz = a.vz + (b.vz - a.vz) * f;
        const int turn = ((b.angle - a.angle + 0x8000) & 0xffff) - 0x8000;
        *angle = (a.angle + static_cast<int>(turn * f)) & 0xffff;
        return true;
    }
    const auto& s = samples.back();
    const float ahead = static_cast<float>(std::min(t - s.t, 250.0)) / 1000.0f / kVelocityPerUnit;
    *pos = {s.pos.x + s.vx * ahead, s.pos.y, s.pos.z + s.vz * ahead};
    *vx = s.vx; *vz = s.vz; *angle = s.angle;
    return true;
}

int DeathStateType();
// Ghosts never die here (an enemy or the local player hitting them): health byte +0x609 kept at its maximum +0x608.
void KeepGhostHealthy(std::uintptr_t character) {
    std::uint32_t word = 0;
    if (!ReadU32(character + 0x608, &word)) return;
    const std::uint32_t max = word & 0xFF, hp = (word >> 8) & 0xFF;
    if (max > 0 && max < 0x80 && hp != max) WriteU32(character + 0x608, (word & 0xFFFF00FFu) | (max << 8));
}

void UpdateGhosts() {
    {
        const ULONGLONG t = GetTickCount64();
        if (t - g_motion_logged >= 5000) {
            if (g_motion_logged && g_log && (g_motion.frames || g_motion.tp_far || g_motion.tp_height)) {
                char line[300];
                const float n = g_motion.frames ? static_cast<float>(g_motion.frames) : 1.0f;
                std::snprintf(line, sizeof line,
                              "Movimento 5s: quadros %u; jogo moveu o fantasma media %.3f m max %.2f m (altura max %.2f m); "
                              "distancia do alvo media %.2f m max %.2f m; teleportes primeiro %u longe %u altura %u",
                              g_motion.frames, g_motion.game_moved / n, g_motion.game_moved_max, g_motion.game_moved_y_max,
                              g_motion.gap / n, g_motion.gap_max, g_motion.tp_first, g_motion.tp_far, g_motion.tp_height);
                g_log(line);
            }
            if (g_motion_logged && g_log && g_puppet_frames)
                g_log("Fantasmas (boneco): " + std::to_string(g_puppet_frames) + " posições aplicadas depois da física em 5 s; teleportes " +
                      std::to_string(g_teleports) + ".");
            g_puppet_frames = 0;
            g_motion = {};
            g_motion_logged = t;
        }
    }

    const std::uintptr_t p1 = g_local_player; // resolved at the start of the frame (ResolveLocalPlayer)
    if (!g_state_hooked && !InstallStateHook() && g_log) {
        static bool warned = false;
        if (!warned) g_log("Aviso: não deu para desviar a troca de estado; ações não serão enviadas.");
        warned = true;
    }
    InstallCrashGuards();
    if (!g_puppet_hooked && !InstallPuppetHook() && g_log) {
        static bool warned = false;
        if (!warned) g_log("Aviso: gancho dos fantasmas não instalado; eles vão andar pela física do jogo.");
        warned = true;
    }
    if (!CheckLocalInWorld(p1)) {
        // Grace window: the ghosts stay where they were (their puppet slots kept); really out of the world: let go.
        if (!g_world_ready) g_puppet_count = 0;
        return;
    }
    g_puppet_count = 0; // rebuilt below for the ghosts of this frame
    // Same character as a friend (e.g. both Hulk): the game's character swap can hand our own control to the
    // ghost. That object is now us: stop driving it (otherwise we would be teleported onto the friend) and
    // create a fresh ghost for the friend.
    for (auto it = g_ghosts.begin(); it != g_ghosts.end();) {
        if (it->second.object == p1) {
            if (g_log) g_log("O jogo passou o controle para o fantasma " + it->second.shown + "; criando outro.");
            it = g_ghosts.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_pool.begin(); it != g_pool.end();) {
        if (it->object == p1) it = g_pool.erase(it);
        else ++it;
    }
    std::uint32_t player_vtable = 0;
    ReadU32(p1, &player_vtable);
    std::uintptr_t world = 0;
    if (!CallWorldOf(p1, &world) || !world) return;
    if (world != g_world) { // new level: the game already discarded the previous level's characters
        if (g_world && g_log) g_log("Troca de fase: fantasmas serão recriados.");
        g_ghosts.clear();
        g_pool.clear();
        g_world = world;
    }

    std::map<int, RemoteTarget> targets;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        targets = g_targets;
    }
    // Only players in the same level appear; the others stay hidden.
    const std::string level = LevelKey();
    if (level != g_level) {
        if (g_log) g_log("Fase atual: " + (level.empty() ? std::string("(carregando)") : level));
        g_level = level;
    }
    for (auto it = targets.begin(); it != targets.end();) {
        // Position (0, 0, 0): the friend is still loading (older versions send it) - no ghost yet.
        const Vec3& p = it->second.pos;
        const bool at_origin = std::fabs(p.x) + std::fabs(p.y) + std::fabs(p.z) < 0.05f;
        if (level.empty() || it->second.level != level || at_origin) it = targets.erase(it);
        else ++it;
    }
    const ULONGLONG now = GetTickCount64();

    // Who left the room: hide and keep for reuse.
    for (auto it = g_ghosts.begin(); it != g_ghosts.end();) {
        if (!targets.count(it->first)) {
            if (GhostAlive(it->second, player_vtable)) {
                Hide(it->second);
                g_pool.push_back(it->second);
            }
            it = g_ghosts.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto& [peer, target] : targets) {
        auto found = g_ghosts.find(peer);
        if (found != g_ghosts.end() && !GhostAlive(found->second, player_vtable)) {
            if (g_log) {
                std::uint32_t vt = 0;
                ReadU32(found->second.object, &vt);
                g_log("Fantasma " + found->second.shown + " (objeto " + Hex(found->second.object) +
                      ") foi apagado pelo jogo; vtable agora " + Hex(vt) + ". Recriando.");
            }
            g_ghosts.erase(found);
            found = g_ghosts.end();
        }
        if (found == g_ghosts.end()) {
            if (g_ghosts.size() >= kMaxGhosts || now < g_next_create) continue;
            Ghost ghost;
            for (auto it = g_pool.begin(); it != g_pool.end();) { // reuse a hidden one, preferably the same character
                if (!GhostAlive(*it, player_vtable) || !InActiveList(it->object)) { it = g_pool.erase(it); continue; }
                if (!ghost.object || it->shown == target.character) ghost = *it;
                ++it;
            }
            if (ghost.object) {
                for (auto it = g_pool.begin(); it != g_pool.end(); ++it)
                    if (it->object == ghost.object) { g_pool.erase(it); break; }
            }
            if (!ghost.object || (ghost.shown != target.character && g_pool.size() + g_ghosts.size() < kMaxGhosts)) {
                std::string shown;
                g_next_create = now + 500; // at most one creation every half second
                const std::uintptr_t created = CreateGhost(world, target, &shown);
                if (created) {
                    if (ghost.object) g_pool.push_back(ghost);
                    ghost = Ghost{};
                    ghost.object = created;
                    ghost.shown = shown;
                }
                if (!ghost.object) continue;
            }
            ghost.wanted = target.character;
            ghost.hidden = false;
            ghost.last_teleport = 0;
            ghost.last_angle = -1;
            ghost.last_action_seq = target.action_seq; // when it appears, do not replay the friend's old action
            ghost.action_until = 0;
            found = g_ghosts.emplace(peer, ghost).first;
        } else if (now >= g_next_create &&
                   (found->second.wanted != target.character ||
                    (found->second.shown != target.character && now >= found->second.retry_at))) {
            // The friend changed character (or the right one finished loading): create the new one and hide the old one.
            const bool retry = found->second.wanted == target.character;
            found->second.wanted = target.character;
            found->second.retry_at = now + 1500;
            g_next_create = now + 500;
            // A hidden ghost of that character is waiting in the reserve: bring it back instead of making another.
            // Drop the dead ones first: erasing from the vector while keeping an iterator to it left "reuse" dangling.
            g_pool.erase(std::remove_if(g_pool.begin(), g_pool.end(), [&](const Ghost& g) {
                return !GhostAlive(g, player_vtable) || !InActiveList(g.object);
            }), g_pool.end());
            const auto reuse = std::find_if(g_pool.begin(), g_pool.end(),
                                            [&](const Ghost& g) { return g.shown == target.character; });
            std::string shown;
            std::uintptr_t created = 0;
            if (reuse != g_pool.end()) {
                created = reuse->object;
                shown = reuse->shown;
                g_pool.erase(reuse);
            } else if (g_pool.size() + g_ghosts.size() < kMaxGhosts + 8) { // reserve full: keep the stand-in for now
                created = CreateGhost(world, target, &shown, retry);
            }
            if (created && shown != found->second.shown) {
                Hide(found->second);
                g_pool.push_back(found->second);
                Ghost replacement;
                replacement.object = created;
                replacement.shown = shown;
                replacement.wanted = target.character;
                replacement.retry_at = now + 1500;
                replacement.last_action_seq = target.action_seq;
                found->second = replacement;
            } else if (created) {
                Ghost extra; // same character as before: keep the new one hidden
                extra.object = created;
                extra.shown = shown;
                Hide(extra);
                g_pool.push_back(extra);
            }
        }
        Ghost& ghost = found->second;
        KeepGhostHealthy(ghost.object);
        if (g_ghost_mode >= 1 && g_ghost_mode <= 4) {
            WriteFloat(ghost.object + kWantedVelocity, target.vel_x);
            WriteFloat(ghost.object + kWantedVelocity + 8, target.vel_z);
            WriteFloat(ghost.object + kVelocity, target.vel_x);
            WriteFloat(ghost.object + kVelocity + 8, target.vel_z);
        }
        for (const auto& [offset, value] : g_pokes) WriteFloat(ghost.object + offset, value);
        // Actions (attack, jump, special...): replay on the ghost when the friend's state changes.
        // Actions (attack, special...): replay on the ghost each new action of the friend (sequence number).
        if (g_sync_actions && target.action_seq != 0 && target.action_seq != ghost.last_action_seq) {
            ghost.last_action_seq = target.action_seq;
            const bool same_character = ghost.shown == target.character;
            if (!IsMovementState(target.action) && target.action != DeathStateType() &&
                (same_character || target.action_block)) {
                bool ok = false;
                if (target.action_block) {
                    std::uint32_t block[4] = {target.action_d0, target.action_d1, 0, 0};
                    ok = CallChangeStateBlock(ghost.object, target.action, block);
                } else {
                    ok = CallChangeState(ghost.object, target.action, target.action_sub, target.action_extra);
                }
                if (ok) {
                    ++g_actions;
                    ghost.action_until = now + 1500;
                } else {
                    ++g_failures;
                }
            }
        }
        if (g_ghost_mode == 6 && g_puppet_hooked) {
            // Puppet: shown where the friend was kInterpDelayMs ago (smooth), placed after the physics step by
            // BodyCopyHook. Velocity and facing are copied so the walk/run animation plays.
            Vec3 pos{};
            float vx = 0.0f, vz = 0.0f;
            int angle = target.angle;
            if (!SamplePosition(target.samples, NowMs(), &pos, &vx, &vz, &angle)) { pos = target.pos; vx = target.vel_x; vz = target.vel_z; }
            Vec3 here{};
            const bool readable = ReadVec(ghost.object + g_options.position_offset, &here);
            const float off_by = readable ? std::fabs(here.x - pos.x) + std::fabs(here.y - pos.y) + std::fabs(here.z - pos.z) : 1e9f;
            if (ghost.last_teleport == 0 || off_by > 1.5f) {
                // First frame or the game moved it somewhere else entirely (level reload): a real teleport resets
                // the game's own state for the character.
                if (now - ghost.last_teleport > 500 && CallTeleport(ghost.object, pos, angle, kTeleportFlags)) {
                    ghost.last_teleport = now;
                    ++g_teleports;
                }
            }
            if (g_puppet_count < std::size(g_puppets)) g_puppets[g_puppet_count++] = {ghost.object, pos.x, pos.y, pos.z};
            // Legs: writing only the velocity (+0x320) made it slide. While the friend walks (and the ghost is not
            // playing an action) it is steered like the AI, so the game runs its own walk/run cycle; where it ends
            // up is still decided by BodyCopyHook (the network position), never by this steering.
            const float speed = std::sqrt(vx * vx + vz * vz);
            bool driven = false;
            if (speed > 0.15f && now >= ghost.action_until) {
                const float k = speed > kMaxDriveSpeed ? kMaxDriveSpeed / speed : 1.0f;
                driven = CallDriveLikeAi(ghost.object, vx * k, vz * k);
            }
            if (!driven) {
                WriteFloat(ghost.object + kWantedVelocity, 0.0f);
                WriteFloat(ghost.object + kWantedVelocity + 8, 0.0f);
            }
            WriteFloat(ghost.object + kVelocity, vx);
            WriteFloat(ghost.object + kVelocity + 8, vz);
            std::uint32_t angle_word = 0;
            if (ReadU32(ghost.object + kAngleOffset, &angle_word))
                WriteU32(ghost.object + kAngleOffset, (angle_word & 0xFFFF0000u) | (static_cast<std::uint32_t>(angle) & 0xFFFFu));
            continue;
        }
        if (g_ghost_mode == 5) {
            // Same as the LEGO Dimensions MP: the ghost is never moved by writing its position. Every frame it gets
            // the friend's direction and speed through the character's move input (the game walks it, with its own
            // animation and collisions), bent a little towards where the friend is now. Teleport only when > 4 m
            // away, > 4 m above/below, or stuck for 1 s. Distances below are in metres (velocity units).
            Vec3 here{};
            if (!ReadVec(ghost.object + g_options.position_offset, &here)) { g_ghosts.erase(found); continue; }
            const float age = static_cast<float>(now - target.updated) / 1000.0f;
            const float lead = std::clamp(age + 0.05f, 0.0f, 0.5f); // where the friend is NOW (packet age + latency)
            const float rvx = target.vel_x, rvz = target.vel_z, rspeed = std::sqrt(rvx * rvx + rvz * rvz);
            const float ex = (target.pos.x - here.x) * kVelocityPerUnit + rvx * lead;
            const float ez = (target.pos.z - here.z) * kVelocityPerUnit + rvz * lead;
            const float ey = (target.pos.y - here.y) * kVelocityPerUnit;
            const float dist = std::sqrt(ex * ex + ez * ez);
            // Height: stairs, ramps and jumps make it differ for a moment; only a lasting gap (fell, other floor) or
            // a huge one teleports.
            if (std::fabs(ey) <= 4.0f) ghost.off_since = 0;
            else if (!ghost.off_since) ghost.off_since = now;
            const bool height_off = std::fabs(ey) > 12.0f || (ghost.off_since && now - ghost.off_since > 800);
            if (ghost.last_teleport == 0 || dist > 4.0f || height_off) {
                if (ghost.last_teleport == 0) ++g_motion.tp_first;
                else if (height_off) ++g_motion.tp_height;
                else ++g_motion.tp_far;
                if (now - ghost.last_teleport > 300 && CallTeleport(ghost.object, target.pos, target.angle, kTeleportFlags)) {
                    ghost.last_teleport = now;
                    ghost.off_since = 0;
                    ghost.still = target.pos;
                    ghost.still_since = now;
                    ++g_teleports;
                }
                continue;
            }
            g_motion.frames++;
            g_motion.gap += dist;
            g_motion.gap_max = std::max(g_motion.gap_max, dist);
            float vx = 0.0f, vz = 0.0f;
            const bool fresh = age < 3.0f;
            if (fresh && rspeed > 0.5f) {
                // Friend moving: his direction, bent towards the spot, faster when behind and slower when ahead.
                const float k = 0.8f * std::min(dist, 1.5f);
                float dx = rvx / rspeed + (dist > 0.001f ? ex / dist * k : 0.0f);
                float dz = rvz / rspeed + (dist > 0.001f ? ez / dist * k : 0.0f);
                const float n = std::sqrt(dx * dx + dz * dz);
                if (n > 0.001f) { dx /= n; dz /= n; }
                const float along = ex * dx + ez * dz;
                const float speed = std::clamp(rspeed + 3.0f * along, rspeed * 0.5f, rspeed * 1.6f);
                vx = dx * speed;
                vz = dz * speed;
            } else if (dist > 0.12f) {
                // Friend stopped and the ghost off the spot: walk there, slowing down when close.
                const float speed = std::clamp(dist * 4.0f, 0.3f, kMaxDriveSpeed);
                vx = ex / dist * speed;
                vz = ez / dist * speed;
            }
            if (!CallDriveLikeAi(ghost.object, vx, vz)) ++g_failures;
            if (vx == 0.0f && vz == 0.0f) {
                // Standing still: face where the friend faces.
                std::uint32_t angle_word = 0;
                if (ReadU32(ghost.object + kAngleOffset, &angle_word))
                    WriteU32(ghost.object + kAngleOffset, (angle_word & 0xFFFF0000u) | (static_cast<std::uint32_t>(target.angle) & 0xFFFFu));
            }
            // Stuck (another character, a wall): trying to walk for 1 s without leaving the place -> jump to the spot.
            const float moved = std::hypot(here.x - ghost.still.x, here.z - ghost.still.z) * kVelocityPerUnit;
            if (moved > 0.05f || (vx == 0.0f && vz == 0.0f) || dist < 0.6f) {
                ghost.still = here;
                ghost.still_since = now;
            } else if (now - ghost.still_since > 1000) {
                if (CallTeleport(ghost.object, target.pos, target.angle, kTeleportFlags)) {
                    ghost.last_teleport = now;
                    ++g_teleports;
                    ++g_motion.tp_far;
                }
                ghost.still = target.pos;
                ghost.still_since = now;
            }
            continue;
        }
        if (g_ghost_mode == 4) {
            // Smooth follow (like the LEGO Dimensions MP): every frame the ghost's position slides towards the
            // friend's, with the friend's velocity and facing so the walk/run animation plays. Teleport only when
            // very far (loading, game teleport). No AI steering and no teleport per gap: that made them stutter.
            Vec3 here{};
            if (!ReadVec(ghost.object + g_options.position_offset, &here)) { g_ghosts.erase(found); continue; }
            const float gx = target.pos.x - here.x, gy = target.pos.y - here.y, gz = target.pos.z - here.z;
            const ULONGLONG last = ghost.last_drive ? ghost.last_drive : now;
            const float dt = std::clamp(static_cast<float>(now - last) / 1000.0f, 0.0f, 0.1f);
            ghost.last_drive = now;
            if (ghost.has_wrote) {
                // How far the game moved the ghost since our write (expected: velocity * dt / 22).
                const float mx = here.x - ghost.wrote.x, my = here.y - ghost.wrote.y, mz = here.z - ghost.wrote.z;
                const float moved = std::sqrt(mx * mx + mz * mz) * kVelocityPerUnit; // in ~metres
                g_motion.frames++;
                g_motion.game_moved += moved;
                g_motion.game_moved_max = std::max(g_motion.game_moved_max, moved);
                g_motion.game_moved_y_max = std::max(g_motion.game_moved_y_max, std::fabs(my) * kVelocityPerUnit);
                const float gap = std::sqrt(gx * gx + gz * gz) * kVelocityPerUnit;
                g_motion.gap += gap;
                g_motion.gap_max = std::max(g_motion.gap_max, gap);
            }
            ghost.has_wrote = false;
            if (ghost.last_teleport == 0 || gx * gx + gz * gz > kSnapDistance * kSnapDistance || std::fabs(gy) > kSnapDistance) {
                if (ghost.last_teleport == 0) ++g_motion.tp_first;
                else if (std::fabs(gy) > kSnapDistance) ++g_motion.tp_height;
                else ++g_motion.tp_far;
                if (CallTeleport(ghost.object, target.pos, target.angle, kTeleportFlags)) {
                    ghost.last_teleport = now;
                    ++g_teleports;
                }
            } else {
                const float k = std::min(1.0f, dt * 8.0f); // ~0.12 s to close a gap
                ghost.wrote = {here.x + gx * k, here.y + gy * k, here.z + gz * k};
                ghost.has_wrote = WriteVec(ghost.object + g_options.position_offset, ghost.wrote);
                // +0x50 is only a copy: every frame the game copies it back from the physics body ([+0x184],
                // matrix at +0x40, position at +0x70, centre a bit above the feet). Move the body by the same step.
                std::uint32_t body = 0;
                Vec3 centre{};
                if (ReadU32(ghost.object + kBodyOffset, &body) && body && ReadVec(body + kBodyPosition, &centre))
                    WriteVec(body + kBodyPosition, {centre.x + gx * k, centre.y + gy * k, centre.z + gz * k});
            }
            WriteFloat(ghost.object + kWantedVelocity, target.vel_x);
            WriteFloat(ghost.object + kWantedVelocity + 8, target.vel_z);
            WriteFloat(ghost.object + kVelocity, target.vel_x);
            WriteFloat(ghost.object + kVelocity + 8, target.vel_z);
            std::uint32_t angle_word = 0;
            if (ReadU32(ghost.object + kAngleOffset, &angle_word))
                WriteU32(ghost.object + kAngleOffset, (angle_word & 0xFFFF0000u) | (static_cast<std::uint32_t>(target.angle) & 0xFFFFu));
            continue;
        }
        if (g_ghost_mode == 3) {
            // Fix drift by pulling towards the received position, on top of the friend's velocity.
            Vec3 here{};
            float vx = target.vel_x, vz = target.vel_z;
            if (ReadVec(ghost.object + g_options.position_offset, &here)) {
                // Position units are ~22x bigger than velocity units: close the gap in about a second, gently.
                // A strong pull overshoots (the AI accelerates late) and the ghost shakes back and forth.
                const float gx = target.pos.x - here.x, gz = target.pos.z - here.z;
                if (gx * gx + gz * gz > kDeadZone * kDeadZone) {
                    vx += gx * kVelocityPerUnit;
                    vz += gz * kVelocityPerUnit;
                }
                const float speed = std::sqrt(vx * vx + vz * vz);
                if (speed > kMaxDriveSpeed) {
                    vx *= kMaxDriveSpeed / speed;
                    vz *= kMaxDriveSpeed / speed;
                }
            }
            if (!CallDriveLikeAi(ghost.object, vx, vz)) ++g_failures;
        }
        Vec3 current{};
        const bool is_far = !ReadVec(ghost.object + g_options.position_offset, &current) ||
                         (current.x - target.pos.x) * (current.x - target.pos.x) +
                                 (current.z - target.pos.z) * (current.z - target.pos.z) > kFarDistance * kFarDistance ||
                            // In the air (jump/flight) or fallen below the ground: height follows by teleport.
                            target.pos.y - current.y > kStepHeight || current.y - target.pos.y > kFallDepth;
        const float dx = ghost.last_sent.x - target.pos.x, dy = ghost.last_sent.y - target.pos.y,
                    dz = ghost.last_sent.z - target.pos.z;
        const int turn = std::abs(((target.angle - ghost.last_angle + 0x8000) & 0xffff) - 0x8000);
        bool moved = dx * dx + dy * dy + dz * dz > kMoveDistance * kMoveDistance || ghost.last_teleport == 0 ||
                           ghost.last_angle < 0 || turn > 0x400;
        // Only teleport when it stays off for a moment (walking catches up on its own) or is very far away:
        // teleporting on every small gap made the ghosts jitter.
        const float gap2 = (current.x - target.pos.x) * (current.x - target.pos.x) +
                           (current.z - target.pos.z) * (current.z - target.pos.z);
        if (!is_far) ghost.off_since = 0;
        else if (!ghost.off_since) ghost.off_since = now;
        const bool off_long = is_far && (now - ghost.off_since >= kOffGraceMs || gap2 > kSnapDistance * kSnapDistance);
        if (g_ghost_mode >= 2 && ghost.last_teleport != 0 && !off_long) moved = false;
        // Teleporting (0xABDDE0/0xA8CC70) returns the character to the default state: do not interrupt actions.
        if (now < ghost.action_until && ghost.last_teleport != 0) moved = false;
        if (moved && now - ghost.last_teleport >= g_options.teleport_interval_ms) {
            // Small height difference (ramp, step): keep the local ground height, otherwise the ghost
            // appears in the air and keeps switching between falling and standing.
            Vec3 destination = target.pos;
            if (ghost.last_teleport != 0 && std::fabs(target.pos.y - current.y) < kStepHeight) destination.y = current.y;
            if (CallTeleport(ghost.object, destination, target.angle, kTeleportFlags)) {
                ghost.last_sent = target.pos;
                ghost.last_angle = target.angle;
                ghost.last_teleport = now;
                ghost.off_since = 0;
                ++g_teleports;
            } else {
                if (g_log) g_log("Teleporte do fantasma " + ghost.shown + " falhou; recriando.");
                g_ghosts.erase(found); // invalid character: recreate on the next frame
                continue;
            }
        }
    }
}

// Current level: index + path ("Manhattan", "Story\\1GrandCentral"...). Empty = loading/menu.
bool CurrentLevel(int* index, std::string* name) {
    std::uint32_t level = 0, table = 0, count = 0;
    if (!ReadU32(Rebase(kVaCurrentLevel), &level) || !ReadU32(Rebase(kVaLevelTable), &table) ||
        !ReadU32(Rebase(kVaLevelCount), &count))
        return false;
    const int value = static_cast<int>(level);
    if (value < 0 || value >= static_cast<int>(count) || count > 256 || table < 0x10000) return false;
    char buffer[64] = {};
    if (!CopyText(table + static_cast<std::uint32_t>(value) * 0x2AC, buffer, sizeof(buffer))) return false;
    *index = value;
    *name = buffer;
    return true;
}

std::string LevelKey() {
    int index = -1;
    std::string name;
    if (!CurrentLevel(&index, &name)) return {};
    return std::to_string(index) + ":" + name;
}

// ---- Breakable objects (blowups) ----
// world+0xEC = BlowUpManager (vtable 0x12413C4); +0x6C = first object, +0x70 = count; objects linked through +0x14.
// Object: unique name in the level at +0x30, state at +0x1C0 (1 = intact), health (byte) at +0x152.
// Hit: virtual method +0x304 (MarvelBlowUp 0x40D040 -> 0xDE1B30), thiscall(attacker, ?, ?, ?); attacker 0 = 1 damage.
// Worlds: table [0x19659B0], items at +0xC (up to 0x800), world = item+0x94.
constexpr std::uintptr_t kVaBlowUpManagerVtable = 0x12413C4;
constexpr std::uintptr_t kVaWorldTable = 0x19659B0;
constexpr unsigned kWorldBlowUps = 0xEC, kBlowUpHead = 0x6C, kBlowUpCount = 0x70, kBlowUpNext = 0x14;
constexpr unsigned kBlowUpName = 0x30, kBlowUpState = 0x1C0, kBlowUpHitSlot = 0x304;
constexpr std::uint32_t kBlowUpIntact = 1;

struct BlowUpInfo {
    std::uintptr_t object = 0;
    std::uint32_t state = 0;
    bool seen = false;
};
std::map<std::string, BlowUpInfo> g_blowups;     // "name|n" -> object (n = repetition of the name in the scan)
std::vector<std::string> g_blowup_events;        // local breaks not sent yet
std::map<std::string, ULONGLONG> g_remote_broken; // broken at the network's request (do not resend)
std::string g_blowup_level;
ULONGLONG g_next_blowup_scan = 0;
unsigned g_blowups_sent = 0, g_blowups_applied = 0;

bool CallBlowUpHit(std::uintptr_t object) {
    __try {
        const auto vtable = *reinterpret_cast<std::uintptr_t*>(object);
        const auto fn = *reinterpret_cast<std::uintptr_t*>(vtable + kBlowUpHitSlot);
        reinterpret_cast<char(__thiscall*)(void*, void*, int, int, int)>(fn)(reinterpret_cast<void*>(object), nullptr, 0, 0, 0);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Walks the breakable objects of every loaded world; calls visit(key, object, state).
template <typename Visit>
void ForEachBlowUp(Visit visit) {
    std::uint32_t table = 0;
    if (!ReadU32(Rebase(kVaWorldTable), &table) || !table) return;
    const std::uint32_t manager_vtable = static_cast<std::uint32_t>(Rebase(kVaBlowUpManagerVtable));
    std::vector<std::uint32_t> worlds;
    std::map<std::string, int> repeats;
    for (int i = 0; i < 0x800; ++i) {
        std::uint32_t entry = 0, world = 0, manager = 0, vtable = 0;
        if (!ReadU32(table + 0xC + i * 4, &entry) || !entry) continue;
        if (!ReadU32(entry + 0x94, &world) || !world) continue;
        if (std::find(worlds.begin(), worlds.end(), world) != worlds.end()) continue;
        worlds.push_back(world);
        if (!ReadU32(world + kWorldBlowUps, &manager) || !manager) continue;
        if (!ReadU32(manager, &vtable) || vtable != manager_vtable) continue;
        std::uint32_t object = 0, count = 0;
        ReadU32(manager + kBlowUpHead, &object);
        ReadU32(manager + kBlowUpCount, &count);
        for (std::uint32_t n = 0; object && n < count && n < 2048; ++n) {
            char name[40] = {};
            std::uint32_t state = 0;
            if (!CopyText(object + kBlowUpName, name, sizeof(name)) || !ReadU32(object + kBlowUpState, &state)) break;
            const std::string key = std::string(name) + "|" + std::to_string(repeats[name]++);
            visit(key, static_cast<std::uintptr_t>(object), state);
            if (!ReadU32(object + kBlowUpNext, &object)) break;
        }
    }
}

// Hits the object until it leaves the intact state (32 hits at most).
bool SmashBlowUp(std::uintptr_t object) {
    for (int i = 0; i < 32; ++i) {
        std::uint32_t state = 0;
        if (!ReadU32(object + kBlowUpState, &state)) return false;
        if (state != kBlowUpIntact) return true;
        if (!CallBlowUpHit(object)) return false;
    }
    std::uint32_t state = 0;
    return ReadU32(object + kBlowUpState, &state) && state != kBlowUpIntact;
}

void UpdateBlowUps() {
    if (!g_world_ready) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_next_blowup_scan) return;
    g_next_blowup_scan = now + 150;
    const std::string level = LevelKey();
    if (level != g_blowup_level) { // new level: new objects
        g_blowup_level = level;
        g_blowups.clear();
        g_remote_broken.clear();
    }
    if (level.empty()) return;
    for (auto& [key, info] : g_blowups) info.seen = false;
    ForEachBlowUp([&](const std::string& key, std::uintptr_t object, std::uint32_t state) {
        auto found = g_blowups.find(key);
        if (found == g_blowups.end() || found->second.object != object) {
            g_blowups[key] = BlowUpInfo{object, state, true};
            return;
        }
        BlowUpInfo& info = found->second;
        info.seen = true;
        if (info.state == kBlowUpIntact && state != kBlowUpIntact) {
            auto remote = g_remote_broken.find(key);
            if (remote != g_remote_broken.end()) {
                g_remote_broken.erase(remote); // broken by us at another player's request
            } else if (g_blowup_events.size() < 64) {
                g_blowup_events.push_back("bu|" + level + "|" + key);
                ++g_blowups_sent;
            }
        }
        info.state = state;
    });
    for (auto it = g_blowups.begin(); it != g_blowups.end();) it = it->second.seen ? std::next(it) : g_blowups.erase(it);
    for (auto it = g_remote_broken.begin(); it != g_remote_broken.end();)
        it = now - it->second > 5000 ? g_remote_broken.erase(it) : std::next(it);
}

void ApplyRemoteBlowUp(const std::string& level, const std::string& key) {
    if (!g_world_ready || level != LevelKey()) return;
    if (g_blowups.find(key) == g_blowups.end()) {
        g_next_blowup_scan = 0;
        UpdateBlowUps();
    }
    auto found = g_blowups.find(key);
    if (found == g_blowups.end() || found->second.state != kBlowUpIntact) return;
    g_remote_broken[key] = GetTickCount64();
    if (SmashBlowUp(found->second.object)) ++g_blowups_applied;
}

// ---- Enemies (and any game character that is not a player/ghost): whoever defeats one knocks down the same enemy (closest, same name) in the other games ----
// Health: byte at character+0x609 (max +0x608). Death = DeathContext state, type [0x14E3838], entered the way the game
// does at 0x4D0660: ChangeState(type, &{7, 0, 0, 1(byte), attacker}, 1, -1).
constexpr std::uintptr_t kVaDeathStateType = 0x14E3838;
constexpr unsigned kHealth = 0x609;
constexpr std::uintptr_t kVaCharacterVtable = 0x11E111C;

int DeathStateType() {
    std::uint32_t type = 0;
    return ReadU32(Rebase(kVaDeathStateType), &type) ? static_cast<int>(type) : -1;
}

bool CallKill(std::uintptr_t character) {
    const int type = DeathStateType();
    if (type < 0) return false;
    std::uint32_t block[6] = {7, 0, 0, 1, 0, 0};
    __try {
        reinterpret_cast<void(__thiscall*)(void*, int, void*, int, int)>(Rebase(kVaChangeState))(
            reinterpret_cast<void*>(character), type, block, 1, -1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// How far from P1 a defeated enemy still counts as ours, and how far from the friend's spot the same enemy is searched
// here (the enemies are not synchronized: each game's stand in other places; the closest one falls). Position units.
// Story missions: the local team (AI partner, the other heroes) fights across the whole arena and the waves only
// open when every henchman is down, so count deaths farther away there.
float EnemyRange(const std::string& level) {
    return (level.find("Story") != std::string::npos ? 70.0f : 25.0f) / kVelocityPerUnit; // metres -> units
}

// Name without the instance number ("Goon_Sandman_1" -> "Goon_Sandman").
std::string BaseName(std::string name) {
    std::size_t end = name.size();
    while (end > 0 && name[end - 1] >= '0' && name[end - 1] <= '9') --end;
    if (end < name.size() && end > 0 && name[end - 1] == '_') name.resize(end - 1);
    return name;
}

struct EnemyInfo {
    std::string name;
    bool dead = false;
    bool seen = false;
};
std::map<std::uintptr_t, EnemyInfo> g_enemies;
std::map<std::uintptr_t, ULONGLONG> g_remote_killed; // killed at the network's request (do not resend)
std::vector<std::string> g_enemy_events;
unsigned g_kills_sent = 0, g_kills_applied = 0;
ULONGLONG g_next_enemy_scan = 0;


template <typename Visit>
void ForEachEnemy(Visit visit) {
    const std::uintptr_t p1 = g_local_player, p0 = Player(0), p2 = Player(1);
    for (int i = 0; i < 64; ++i) {
        std::uint32_t character = 0;
        if (!ReadU32(Rebase(kVaActiveCharacters) + i * 4, &character) || !character) continue;
        if (character == p1 || character == p0 || character == p2 || IsGhostObject(character)) continue;
        std::uint32_t vtable = 0;
        if (!ReadU32(character, &vtable) || vtable != static_cast<std::uint32_t>(Rebase(kVaCharacterVtable))) continue;
        visit(static_cast<std::uintptr_t>(character));
    }
}

bool EnemyDead(std::uintptr_t character) {
    std::uint32_t word = 0;
    int sub = -1;
    if (ReadStateType(character, &sub) == DeathStateType()) return true;
    if (!ReadU32(character + (kHealth & ~3u), &word)) return true;
    return static_cast<std::int8_t>((word >> ((kHealth & 3) * 8)) & 0xff) <= 0;
}

void UpdateEnemies() {
    if (!g_world_ready) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_next_enemy_scan) return;
    g_next_enemy_scan = now + 100;
    const std::string level = LevelKey();
    const float range = EnemyRange(level);
    Vec3 me{};
    if (level.empty() || !g_local_player || !ReadVec(g_local_player + g_options.position_offset, &me)) return;
    for (auto& [object, info] : g_enemies) info.seen = false;
    ForEachEnemy([&](std::uintptr_t character) {
        const bool dead = EnemyDead(character);
        auto found = g_enemies.find(character);
        if (found == g_enemies.end()) {
            g_enemies[character] = EnemyInfo{BaseName(CharacterName(character)), dead, true};
            return;
        }
        EnemyInfo& info = found->second;
        info.seen = true;
        if (!info.dead && dead) {
            auto remote = g_remote_killed.find(character);
            Vec3 pos{};
            if (remote != g_remote_killed.end()) {
                g_remote_killed.erase(remote);
            } else if (!info.name.empty() && ReadVec(character + g_options.position_offset, &pos) &&
                       std::hypot(pos.x - me.x, pos.z - me.z) < range && g_enemy_events.size() < 64) {
                char text[160];
                std::snprintf(text, sizeof(text), "en|%s|%s|%.4f|%.4f|%.4f", level.c_str(), info.name.c_str(), pos.x, pos.y, pos.z);
                g_enemy_events.push_back(text);
                ++g_kills_sent;
            }
        }
        info.dead = dead;
    });
    for (auto it = g_enemies.begin(); it != g_enemies.end();) it = it->second.seen ? std::next(it) : g_enemies.erase(it);
    for (auto it = g_remote_killed.begin(); it != g_remote_killed.end();)
        it = now - it->second > 5000 ? g_remote_killed.erase(it) : std::next(it);
}

void ApplyRemoteKill(const std::string& level, const std::string& name, Vec3 where) {
    if (!g_world_ready || level != LevelKey()) return;
    std::uintptr_t best = 0;
    float best_distance = EnemyRange(level); // only knocks down an enemy near where the friend knocked down theirs
    ForEachEnemy([&](std::uintptr_t character) {
        if (EnemyDead(character) || BaseName(CharacterName(character)) != name) return;
        Vec3 pos{};
        if (!ReadVec(character + g_options.position_offset, &pos)) return;
        const float d = std::sqrt((pos.x - where.x) * (pos.x - where.x) + (pos.y - where.y) * (pos.y - where.y) +
                                  (pos.z - where.z) * (pos.z - where.z));
        if (d < best_distance) { best_distance = d; best = character; }
    });
    if (!best) return;
    g_remote_killed[best] = GetTickCount64();
    if (CallKill(best)) ++g_kills_applied;
}

// ---- Hardware breakpoint (reverse engineering only: commands watch/hits/unwatch) ----
DWORD g_game_thread = 0;
volatile LONG g_hit_count = 0;
std::uint32_t g_hit_eip[64] = {};
volatile LONG g_hit_n[64] = {};
PVOID g_veh = nullptr;
std::uint32_t g_watch_ecx = 0; // execution breakpoint: only counts when ecx (this) is this object
bool g_watch_exec = false;
std::uint32_t g_calls[128][5] = {};
std::uint32_t g_call_data[128][4] = {}; // 16 bytes pointed to by the parameter (action data); last calls: return address + 4 arguments
volatile LONG g_call_n = 0;

LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = info->ContextRecord;
    if (!(c->Dr6 & 0xF)) return EXCEPTION_CONTINUE_SEARCH;
    std::uint32_t eip = c->Eip;
    if (g_watch_exec) {
        c->EFlags |= 0x10000; // RF: resume without triggering again on the same instruction
        if (g_watch_ecx && c->Ecx != g_watch_ecx) { c->Dr6 = 0; return EXCEPTION_CONTINUE_EXECUTION; }
        eip = *reinterpret_cast<std::uint32_t*>(c->Esp); // return address = caller
        const LONG n = InterlockedIncrement(&g_call_n) - 1;
        if (n < 128)
        {
            for (int a = 0; a < 5; ++a) g_calls[n][a] = reinterpret_cast<std::uint32_t*>(c->Esp)[a];
            const std::uint32_t data = g_calls[n][2];
            const bool on_stack = data > c->Esp && data < c->Esp + 0x4000;
            for (int a = 0; a < 4; ++a) g_call_data[n][a] = on_stack ? reinterpret_cast<std::uint32_t*>(data)[a] : 0;
        }
    }
    for (int i = 0; i < 64; ++i) {
        if (g_hit_eip[i] == eip) { InterlockedIncrement(&g_hit_n[i]); break; }
        if (g_hit_eip[i] == 0) { g_hit_eip[i] = eip; InterlockedIncrement(&g_hit_n[i]); break; }
    }
    InterlockedIncrement(&g_hit_count);
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

struct WatchRequest { std::uint32_t address; DWORD dr7; };
DWORD WINAPI WatchThread(LPVOID param) {
    const auto* req = static_cast<WatchRequest*>(param);
    // Applies to every game thread (character logic may run outside the main thread).
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
            if (!thread) continue;
            if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                CONTEXT c{};
                c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                if (GetThreadContext(thread, &c)) {
                    c.Dr0 = req->address;
                    c.Dr7 = req->dr7;
                    c.Dr6 = 0;
                    SetThreadContext(thread, &c);
                }
                ResumeThread(thread);
            }
            CloseHandle(thread);
        }
        CloseHandle(snap);
    }
    delete req;
    return 0;
}

void SetWatch(std::uint32_t address, bool enable) {
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, WatchHandler);
    // L0 + write (RW0=01) + 4 bytes (LEN0=11)
    auto* req = new WatchRequest{address, enable ? 0x000D0001u : 0u};
    HANDLE t = CreateThread(nullptr, 0, WatchThread, req, 0, nullptr);
    if (t) CloseHandle(t);
}

std::wstring g_cmd_path;
ULONGLONG g_next_cmd_check = 0;
std::vector<std::uintptr_t> g_spawned;

void DevLog(const std::string& line) { if (g_log) g_log("[DEV] " + line); }

std::string HexDump(std::uintptr_t address, unsigned length) {
    std::string text;
    for (unsigned i = 0; i < length; i += 4) {
        std::uint32_t v = 0;
        if (!ReadU32(address + i, &v)) { text += " ??"; break; }
        float f;
        std::memcpy(&f, &v, 4);
        char item[64];
        if (i % 16 == 0) { std::snprintf(item, sizeof(item), "\n  +%03X:", i); text += item; }
        if (std::isfinite(f) && std::fabs(f) > 0.001f && std::fabs(f) < 100000.0f)
            std::snprintf(item, sizeof(item), " %08X(%.2f)", v, f);
        else
            std::snprintf(item, sizeof(item), " %08X", v);
        text += item;
    }
    return text;
}

// Looks near the creation's return for the freshly written position vector.
void LocatePosition(std::uintptr_t handle, const float* pos) {
    for (int delta = -0x400; delta <= 0x400; delta += 4) {
        Vec3 v{};
        if (!ReadVec(handle + delta, &v)) continue;
        if (std::fabs(v.x - pos[0]) < 0.05f && std::fabs(v.y - pos[1]) < 0.05f && std::fabs(v.z - pos[2]) < 0.05f)
            DevLog("  posição encontrada em retorno" + std::string(delta < 0 ? "-" : "+") + Hex(static_cast<unsigned>(std::abs(delta))));
    }
}

void RunCommand(const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd.empty() || cmd[0] == '#') return;
    DevLog("> " + line);
    const std::uintptr_t p1 = Player(0);
    if (cmd == "overlay") {
        DevLog(overlay::DebugText());
    } else if (cmd == "info") {
        std::uintptr_t world = 0;
        const bool ok = p1 && CallWorldOf(p1, &world);
        std::uint32_t vt = 0;
        if (p1) ReadU32(p1, &vt);
        DevLog("P1=" + Hex(p1) + " vtable=+" + Hex(vt ? vt - g_base : 0) + " mundo=" + (ok ? Hex(world) : std::string("falhou")));
        if (p1) DevLog("P1 bytes:" + HexDump(p1, 0x80));
    } else if (cmd == "type") {
        std::string name;
        in >> name;
        int type = -1;
        const bool ok = CallTypeByName(name.c_str(), &type);
        DevLog(name + " -> tipo " + (ok ? std::to_string(type) : std::string("falhou")));
    } else if (cmd == "load") { // load <name>: asks the game to load the character
        std::string name;
        in >> name;
        std::uintptr_t world = 0, def = 0;
        std::uint32_t loaded = 0, loader = 0;
        if (!CallWorldOf(p1, &world) || !world) { DevLog("mundo inválido"); return; }
        ReadU32(world + 0x5C4, &loaded);
        ReadU32(world + 0x630, &loader);
        CallFindCharDef(name.c_str(), &def);
        const bool ok = RequestCharacterLoad(world, name.c_str());
        DevLog("load " + name + ": def=" + Hex(def) + " dono=" + Hex(world) + " +5C4=" + Hex(loaded) +
               " carregador=" + Hex(loader) + (ok ? " pedido feito" : " exceção"));
    } else if (cmd == "spawn") {
        std::string name;
        float dx = 2.0f, dy = 0.0f, dz = 0.0f;
        in >> name >> dx >> dy >> dz;
        Vec3 base{};
        std::uintptr_t world = 0;
        int type = -1;
        if (!PlayerPos(0, &base)) { DevLog("sem P1"); return; }
        if (!CallWorldOf(p1, &world) || !world) { DevLog("mundo inválido"); return; }
        if (!CallTypeByName(name.c_str(), &type) || type < 0) { DevLog("tipo não encontrado: " + name); return; }
        float pos[16] = {base.x + dx, base.y + dy, base.z + dz, 1.0f};
        std::uintptr_t handle = 0;
        if (!CallCreate(world, type, pos, 0, &handle)) { DevLog("exceção na criação"); return; }
        DevLog("criado " + name + " tipo " + std::to_string(type) + " retorno=" + Hex(handle) + " em " +
               Pos({pos[0], pos[1], pos[2]}));
        if (handle) {
            g_spawned.push_back(handle);
            LocatePosition(handle, pos);
        }
    } else if (cmd == "watch") { // watch <hex address>: records who writes to it
        g_watch_exec = false;
        std::string address;
        in >> address;
        for (int i = 0; i < 64; ++i) { g_hit_eip[i] = 0; g_hit_n[i] = 0; }
        g_hit_count = 0;
        SetWatch(static_cast<std::uint32_t>(std::stoul(address, nullptr, 16)), true);
        DevLog("watch em " + address);
    } else if (cmd == "watchx") { // watchx <hex function> [hex this]: records who calls the function
        std::string address, self;
        in >> address >> self;
        for (int i = 0; i < 64; ++i) { g_hit_eip[i] = 0; g_hit_n[i] = 0; }
        g_hit_count = 0;
        g_watch_ecx = self.empty() ? 0 : self == "p1" ? static_cast<std::uint32_t>(Player(0))
                                                     : static_cast<std::uint32_t>(std::stoul(self, nullptr, 16));
        g_call_n = 0;
        g_watch_exec = true;
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, WatchHandler);
        auto* req = new WatchRequest{static_cast<std::uint32_t>(std::stoul(address, nullptr, 16) - 0x400000 + base), 0x00000001u};
        HANDLE t = CreateThread(nullptr, 0, WatchThread, req, 0, nullptr);
        if (t) CloseHandle(t);
        DevLog("watchx em " + address);
    } else if (cmd == "calls") {
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const LONG n = g_call_n < 128 ? g_call_n : 128;
        for (LONG i = 0; i < n; ++i)
            DevLog("chamada de " + Hex(g_calls[i][0] - base + 0x400000) + ": " + Hex(g_calls[i][1]) + " " +
                   Hex(g_calls[i][2]) + " " + Hex(g_calls[i][3]) + " " + Hex(g_calls[i][4]) + " | " +
                   Hex(g_call_data[i][0]) + " " + Hex(g_call_data[i][1]) + " " + Hex(g_call_data[i][2]) + " " +
                   Hex(g_call_data[i][3]));
        g_call_n = 0;
    } else if (cmd == "unwatch") {
        g_watch_exec = false;
        SetWatch(0, false);
        DevLog("watch desligado");
    } else if (cmd == "hits") {
        std::string text = "hits=" + std::to_string(g_hit_count);
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        for (int i = 0; i < 64 && g_hit_eip[i]; ++i)
            text += " " + Hex(g_hit_eip[i] - base + 0x400000) + "x" + std::to_string(g_hit_n[i]);
        DevLog(text);
    } else if (cmd == "pad") { // pad <XInput buttons hex> <ms>
        std::string buttons;
        unsigned ms = 300;
        in >> buttons >> ms;
        runtime::multiplayer::input_bridge::InjectLocalButtons(static_cast<std::uint16_t>(std::stoul(buttons, nullptr, 16)), ms);
        DevLog("pad " + buttons);
    } else if (cmd == "skipbtn") { // skipbtn <XInput buttons hex>: button used to skip cutscenes
        std::string buttons;
        in >> buttons;
        g_skip_button = static_cast<std::uint16_t>(std::stoul(buttons, nullptr, 16));
        DevLog("botão de pular cutscene = " + buttons);
    } else if (cmd == "stateblk") { // stateblk <hex character> <type|-g hex global> <hex d0> <hex d1> <hex d2>
        std::string address, type_text, d0, d1, d2;
        in >> address >> type_text >> d0 >> d1 >> d2;
        int type = 0;
        if (type_text.rfind("g", 0) == 0) {
            std::uint32_t value = 0;
            ReadU32(Rebase(std::stoul(type_text.substr(1), nullptr, 16)), &value);
            type = static_cast<int>(value);
        } else {
            type = std::stoi(type_text);
        }
        const auto object = static_cast<std::uintptr_t>(std::stoul(address, nullptr, 16));
        std::uint32_t block[4] = {static_cast<std::uint32_t>(std::stoul(d0, nullptr, 16)),
                                  static_cast<std::uint32_t>(std::stoul(d1, nullptr, 16)),
                                  static_cast<std::uint32_t>(std::stoul(d2, nullptr, 16)), 0};
        const bool ok = CallChangeStateBlock(object, type, block);
        int now_sub = -1;
        DevLog(std::string(ok ? "ok" : "exceção") + " tipo " + std::to_string(type) + ", agora " + std::to_string(ReadStateType(object, &now_sub)));
    } else if (cmd == "state") { // state <hex character> <type> [subtype]
        std::string address;
        int type = 0, sub = -1;
        in >> address >> type >> sub;
        const auto object = static_cast<std::uintptr_t>(std::stoul(address, nullptr, 16));
        const bool ok = CallChangeState(object, type, sub);
        int now_sub = -1;
        DevLog(std::string(ok ? "ok" : "exceção") + ", tipo agora " + std::to_string(ReadStateType(object, &now_sub)));
    } else if (cmd == "cmdbits") {
        std::string off, bits;
        in >> off >> bits >> g_cmd_frames;
        g_cmd_offset = static_cast<unsigned>(std::stoul(off, nullptr, 16));
        g_cmd_bits = static_cast<unsigned>(std::stoul(bits, nullptr, 16));
        DevLog("cmdbits +" + off + " " + bits);
    } else if (cmd == "actions") {
        int on = 0;
        in >> on;
        g_sync_actions = on != 0;
        DevLog(std::string("ações dos fantasmas ") + (g_sync_actions ? "ligadas" : "desligadas"));
    } else if (cmd == "ghostmode") {
        in >> g_ghost_mode;
        DevLog("modo dos fantasmas = " + std::to_string(g_ghost_mode));
    } else if (cmd == "poke") { // poke <hex offset> <float> | poke clear
        std::string offset;
        float value = 0;
        in >> offset >> value;
        if (offset == "clear") g_pokes.clear();
        else g_pokes.emplace_back(static_cast<unsigned>(std::stoul(offset, nullptr, 16)), value);
        DevLog("pokes: " + std::to_string(g_pokes.size()));
    } else if (cmd == "dump") {
        std::string address;
        unsigned length = 0x100;
        in >> address >> std::hex >> length;
        DevLog(address + ":" + HexDump(static_cast<std::uintptr_t>(std::stoul(address, nullptr, 16)), length));
    } else if (cmd == "tp") { // tp <hex character> x y z [hex flags] [hex angle]
        std::string address;
        Vec3 v{};
        std::string flags_text, angle_text;
        in >> address >> v.x >> v.y >> v.z >> flags_text >> angle_text;
        const int flags = flags_text.empty() ? kTeleportFlags : static_cast<int>(std::stoul(flags_text, nullptr, 16));
        const int angle = angle_text.empty() ? 0 : static_cast<int>(std::stoul(angle_text, nullptr, 16));
        DevLog(CallTeleport(static_cast<std::uintptr_t>(std::stoul(address, nullptr, 16)), v, angle, flags) ? "ok" : "exceção");
    } else if (cmd == "kill") { // kill <hex character>
        std::string address;
        in >> address;
        const auto object = static_cast<std::uintptr_t>(std::stoul(address, nullptr, 16));
        const bool ok = CallKill(object);
        DevLog(std::string(ok ? "ok" : "exceção") + ", morto=" + (EnemyDead(object) ? "sim" : "não"));
    } else if (cmd == "enemies") {
        ForEachEnemy([&](std::uintptr_t c) {
            Vec3 pos{};
            ReadVec(c + g_options.position_offset, &pos);
            DevLog(Hex(c) + " " + CharacterName(c) + " " + Pos(pos) + (EnemyDead(c) ? " morto" : " vivo"));
        });
    } else if (cmd == "smash") { // smash <name|n>: breaks the object as if it came from the network
        std::string key;
        in >> key;
        g_next_blowup_scan = 0;
        UpdateBlowUps();
        auto found = g_blowups.find(key);
        if (found == g_blowups.end()) { DevLog("objeto não encontrado: " + key + " (" + std::to_string(g_blowups.size()) + " conhecidos)"); return; }
        const bool ok = SmashBlowUp(found->second.object);
        std::uint32_t state = 0;
        ReadU32(found->second.object + kBlowUpState, &state);
        DevLog(key + (ok ? " quebrado" : " não quebrou") + ", estado " + std::to_string(state));
    } else if (cmd == "blowups") { // lists the breakable objects near P1
        Vec3 me{};
        PlayerPos(0, &me);
        std::vector<std::pair<float, std::string>> nearby;
        for (const auto& [key, info] : g_blowups) {
            Vec3 pos{};
            if (!ReadVec(info.object + 0x50, &pos)) continue;
            const float d = std::sqrt((pos.x - me.x) * (pos.x - me.x) + (pos.z - me.z) * (pos.z - me.z));
            nearby.emplace_back(d, key + " estado " + std::to_string(info.state));
        }
        std::sort(nearby.begin(), nearby.end());
        DevLog(std::to_string(g_blowups.size()) + " objetos");
        for (std::size_t i = 0; i < nearby.size() && i < 8; ++i) DevLog("  " + std::to_string(nearby[i].first).substr(0, 4) + " m " + nearby[i].second);
    } else if (cmd == "w32") { // w32 <hex address> <hex value>
        std::string address, value;
        in >> address >> value;
        auto* target = reinterpret_cast<std::uint32_t*>(std::stoul(address, nullptr, 16));
        const std::uint32_t v = static_cast<std::uint32_t>(std::stoul(value, nullptr, 16));
        DWORD old = 0;
        const bool ok = VirtualProtect(target, 4, PAGE_READWRITE, &old) != 0;
        if (ok) { *target = v; VirtualProtect(target, 4, old, &old); }
        DevLog(ok ? "ok" : "falhou");
    } else if (cmd == "write") { // write <hex address> x y z
        std::string address;
        Vec3 v{};
        in >> address >> v.x >> v.y >> v.z;
        DevLog(WriteVec(static_cast<std::uintptr_t>(std::stoul(address, nullptr, 16)), v) ? "ok" : "falhou");
    } else {
        DevLog("comando desconhecido");
    }
}

// Reads marvel_mp_cmd.txt (next to the DLL), runs it and deletes it. Runs on the game thread.
void PollCommands() {
    const ULONGLONG now = GetTickCount64();
    if (g_cmd_path.empty() || now < g_next_cmd_check) return;
    g_next_cmd_check = now + 300;
    if (GetFileAttributesW(g_cmd_path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    std::vector<std::string> lines;
    {
        std::ifstream file(g_cmd_path);
        for (std::string line; std::getline(file, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    DeleteFileW(g_cmd_path.c_str());
    for (const auto& line : lines) {
        try { RunCommand(line); } catch (...) { DevLog("erro no comando: " + line); }
    }
}

} // namespace

void SetCommandFile(const std::wstring& path) { g_cmd_path = path; }
void SetSkipCutscenes(bool on) {
    if (g_skip_cutscenes.exchange(on) != on && g_log) g_log(on ? "Pular cutscenes: ligado." : "Pular cutscenes: desligado.");
}
// Names above the ghosts and P1 position (so the menu finds the camera matrix).
void UpdateOverlay() {
    overlay::GameTick();
    Vec3 p1{};
    const std::uintptr_t player = g_local_player;
    if (player && ReadVec(player + g_options.position_offset, &p1)) overlay::SetProbe(p1.x, p1.y + kTagHeight * 0.5f, p1.z); // chest height (units ~22 m)
    std::vector<overlay::Tag> tags;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_ghost_info.clear();
    for (const auto& [peer, ghost] : g_ghosts) { // where each ghost really is (for the log)
        Vec3 gp{};
        const bool has = ghost.object && ReadVec(ghost.object + g_options.position_offset, &gp);
        g_ghost_info += "; fantasma " + ghost.shown + " " + Hex(ghost.object) + (has ? " " + Pos(gp) : " (ilegivel)") +
                        (InActiveList(ghost.object) ? " ativo" : " FORA-da-lista") + (ghost.hidden ? " escondido" : "");
    }
    for (const auto& [peer, ghost] : g_ghosts) {
        if (!ghost.object || ghost.hidden) continue;
        Vec3 pos{};
        if (!ReadVec(ghost.object + g_options.position_offset, &pos)) continue;
        const auto it = g_targets.find(peer);
        overlay::Tag tag;
        tag.name = it != g_targets.end() ? it->second.name : std::string();
        tag.x = pos.x;
        tag.y = pos.y + (ghost.shown == "Hulk" || ghost.shown.find("Hulk") != std::string::npos ? kTagHeightBig : kTagHeight);
        tag.z = pos.z;
        tags.push_back(std::move(tag));
    }
    overlay::SetTags(std::move(tags));
}

// ---- Cutscene skip (SkipCutscenes=1) ----
// "Cutscene playing" is the game's own check (script condition CutScenePlaying, 0xE692C0 -> 0xC22BE0):
// manager [0x181D7D8], current cutscene at +0xC4, playing while its +0x10 != 0 (or [0x14FB110] != -1 for movies).
// To skip, the mod presses the skip button for the player (XInput, controller 0) while the cutscene plays:
// first press shows the game's skip prompt, the next one confirms. At most 4 presses per cutscene.
constexpr std::uintptr_t kVaCutsceneManager = 0x181D7D8, kVaCutsceneMovie = 0x14FB110;

bool CutscenePlaying(std::uintptr_t* id) {
    std::uint32_t manager = 0, current = 0, active = 0, movie = 0xFFFFFFFF;
    *id = 0;
    if (!ReadU32(Rebase(kVaCutsceneManager), &manager) || manager < 0x10000) return false;
    if (ReadU32(manager + 0xC4, &current) && current >= 0x10000 && ReadU32(current + 0x10, &active) && active) {
        *id = current;
        return true;
    }
    if (ReadU32(Rebase(kVaCutsceneMovie), &movie) && movie != 0xFFFFFFFF) {
        *id = 0x80000000u | movie;
        return true;
    }
    return false;
}

// Campaign together: when the room owner's cutscene ends (skipped or not), the others skip theirs too ("cs|<level>"),
// so everybody gets into the arena at the same time. Game thread only.
std::vector<std::string> g_cutscene_events; // our "cs|" for the network (moved to g_outgoing_events by ExchangeEvents)
ULONGLONG g_remote_skip_until = 0;          // the owner skipped: skip a cutscene playing (or starting) until then
std::string g_remote_skip_level;            // ... only if it started in this level
std::string g_cutscene_level;               // level where the last cutscene here started
ULONGLONG g_cutscene_ended_at = 0;          // when it ended (0 = still playing, or none yet)

void ApplyRemoteCutsceneSkip(const std::string& level) {
    const ULONGLONG now = GetTickCount64();
    // We got past that cutscene before the owner did: nothing to skip (and the next one must not be skipped for it).
    if (g_cutscene_ended_at && now - g_cutscene_ended_at < 10000 && g_cutscene_level == level) return;
    g_remote_skip_until = now + 10000;
    g_remote_skip_level = level;
    if (g_log) g_log("O dono da sala passou da cutscene: pulando aqui tambem.");
}

// Enter pressed by the cutscene skip: let go of it ~120 ms later, from the game thread (no extra thread).
ULONGLONG g_release_return_at_ms = 0;
WORD g_release_return_scan = 0;
void ReleaseReturnKey() {
    if (!g_release_return_at_ms || GetTickCount64() < g_release_return_at_ms) return;
    g_release_return_at_ms = 0;
    INPUT key = {};
    key.type = INPUT_KEYBOARD;
    key.ki.wVk = VK_RETURN;
    key.ki.wScan = g_release_return_scan;
    key.ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    SendInput(1, &key, sizeof(INPUT));
}

void UpdateCutsceneSkip() {
    static std::uintptr_t seen = 0;
    static ULONGLONG seen_at = 0, last_press = 0;
    static unsigned presses = 0;
    std::uintptr_t id = 0;
    const bool playing = CutscenePlaying(&id);
    const ULONGLONG now = GetTickCount64();
    if (!playing) {
        if (seen && g_log) g_log("Cutscene terminou (" + std::to_string(presses) + " toque(s) de pular).");
        const int self = runtime::mp_net::SelfId();
        if (seen && self && self == runtime::mp_net::OwnerId() && g_cutscene_events.size() < 8) {
            g_cutscene_events.push_back("cs|" + g_cutscene_level); // the owner is past it: the others skip theirs
        }
        if (seen) {
            g_cutscene_ended_at = now;
            g_remote_skip_until = 0; // the owner's skip was for this one, not for the next
        }
        seen = 0;
        return;
    }
    // The current-cutscene pointer alternates between two slots while one cutscene plays: only a new start
    // (after nothing was playing) counts as a new cutscene.
    if (!seen) {
        seen = id;
        seen_at = now;
        presses = 0;
        g_cutscene_level = LevelKey();
        g_cutscene_ended_at = 0;
        if (g_log) g_log("Cutscene começou (" + Hex(id) + ")" + (g_skip_cutscenes ? "; pulando." : "."));
        return;
    }
    const bool skip = g_skip_cutscenes || (now < g_remote_skip_until && g_cutscene_level == g_remote_skip_level);
    if (!skip || presses >= 8 || now - seen_at < 800 || now - last_press < 500) return;
    // Every cutscene can be skipped: the game checks allowcutskip (manager+0xD0) before the cutscene's own flag.
    std::uint32_t manager = 0;
    if (ReadU32(Rebase(kVaCutsceneManager), &manager) && manager) {
        std::uint32_t word = 0;
        if (ReadU32(manager + 0xD0, &word) && (word & 0xFF) == 0) WriteU32(manager + 0xD0, (word & 0xFFFFFF00u) | 1u);
    }
    ++presses;
    last_press = now;
    // Odd presses: the skip button (Start); even presses: confirm the skip prompt (A, and Enter on the keyboard).
    if (presses % 2 == 1) {
        runtime::multiplayer::input_bridge::InjectLocalButtons(g_skip_button.load(), 150);
    } else {
        runtime::multiplayer::input_bridge::InjectLocalButtons(0x1000 /* XINPUT_GAMEPAD_A */, 150);
        DWORD pid = 0;
        HWND fg = GetForegroundWindow();
        if (fg && GetWindowThreadProcessId(fg, &pid) && pid == GetCurrentProcessId()) {
            INPUT keys[2] = {};
            keys[0].type = keys[1].type = INPUT_KEYBOARD;
            keys[0].ki.wVk = keys[1].ki.wVk = VK_RETURN;
            keys[0].ki.wScan = keys[1].ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC));
            keys[0].ki.dwFlags = keys[1].ki.dwFlags = KEYEVENTF_SCANCODE;
            keys[1].ki.dwFlags |= KEYEVENTF_KEYUP;
            SendInput(1, &keys[0], sizeof(INPUT));
            g_release_return_at_ms = now + 120; // key-up sent by ReleaseReturnKey on a later game frame
            g_release_return_scan = keys[0].ki.wScan;
        }
    }
    if (g_log) g_log("Pular cutscene: toque " + std::to_string(presses) + (presses % 2 ? " (Start)" : " (A/Enter)"));
}

// P1 as the network sends it, read on the game thread; the network thread only copies it (capture_local).
void BuildLocalSnapshot() {
    multiplayer::PlayerState state;
    bool valid = false;
    const std::uintptr_t p1 = g_local_player;
    Vec3 pos{};
    if (p1 && g_world_ready && ReadVec(p1 + g_options.position_offset, &pos) && Plausible(pos)) {
        const std::string level = LevelKey();
        if (!level.empty()) {
            valid = true;
            state.area = "lmsh";
            state.level = level;
            const std::string name = CharacterName(p1);
            state.character = name.empty() ? "-" : name;
            state.x = pos.x;
            state.y = pos.y;
            state.z = pos.z;
            state.in_world = true;
            const float yaw = static_cast<float>(ReadAngle(p1)) * kAngleToRadians;
            state.facing_x = std::sin(yaw);
            state.facing_z = std::cos(yaw);
            Vec3 velocity{};
            if (ReadVec(p1 + kVelocity, &velocity) && std::isfinite(velocity.x) && std::isfinite(velocity.z)) {
                state.move_x = velocity.x;
                state.move_z = velocity.z;
                state.movement_mode = velocity.x * velocity.x + velocity.z * velocity.z > 0.01f ? 1 : 0;
            }
        }
    }
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_sync_mutex);
    // area carries the last action: "lmsh:seq:type:sub:extra:block(0/1):d0:d1" (hex in the data).
    // Each action stays in the state for at least 120 ms, so combos all get through.
    if (!g_action_queue.empty() && (g_sent_action.seq == 0 || now - g_sent_action_at >= 120)) {
        g_sent_action = g_action_queue.front();
        g_action_queue.pop_front();
        g_sent_action_at = now;
    }
    if (valid) {
        const LocalAction a = g_sent_action;
        if (a.seq != 0 && (a.has_block || !a.has_param)) {
            char text[64];
            std::snprintf(text, sizeof(text), "lmsh:%u:%d:%d:%d:%d:%x:%x", a.seq, a.type, a.sub, a.extra,
                          a.has_block ? 1 : 0, a.d0, a.d1);
            state.area = text;
        }
        g_local_snapshot = std::move(state);
        g_local_snapshot_valid = true;
        g_local_snapshot_at = now;
    } else if (!g_world_ready) {
        g_local_snapshot_valid = false; // menu, loading: the others stop showing us
    }
}

// Events from the others, received by the network thread, applied here (breaking objects and knocking down enemies
// are game calls). Our own events go the other way.
void ExchangeEvents() {
    std::deque<std::string> incoming;
    {
        std::lock_guard<std::mutex> lock(g_sync_mutex);
        incoming.swap(g_incoming_events);
        for (auto& e : g_blowup_events) if (g_outgoing_events.size() < 256) g_outgoing_events.push_back(std::move(e));
        for (auto& e : g_enemy_events) if (g_outgoing_events.size() < 256) g_outgoing_events.push_back(std::move(e));
        for (auto& e : g_cutscene_events) if (g_outgoing_events.size() < 256) g_outgoing_events.push_back(std::move(e));
    }
    g_blowup_events.clear();
    g_enemy_events.clear();
    g_cutscene_events.clear();
    for (const std::string& payload : incoming) {
        // "en|<level>|<name>|x|y|z": another player defeated an enemy there.
        if (payload.rfind("en|", 0) == 0) {
            std::vector<std::string> parts;
            std::stringstream stream(payload);
            std::string part;
            while (std::getline(stream, part, '|')) parts.push_back(part);
            if (parts.size() != 6) continue;
            Vec3 where{};
            where.x = std::strtof(parts[3].c_str(), nullptr);
            where.y = std::strtof(parts[4].c_str(), nullptr);
            where.z = std::strtof(parts[5].c_str(), nullptr);
            ApplyRemoteKill(parts[1], parts[2], where);
            continue;
        }
        // "cs|<level>": the room owner got past a cutscene.
        if (payload.rfind("cs|", 0) == 0) {
            ApplyRemoteCutsceneSkip(payload.substr(3));
            continue;
        }
        // "bu|<level>|<name>|<n>": another player broke this object.
        if (payload.rfind("bu|", 0) != 0) continue;
        const std::size_t level_end = payload.find('|', 3);
        if (level_end == std::string::npos) continue;
        ApplyRemoteBlowUp(payload.substr(3, level_end - 3), payload.substr(level_end + 1));
    }
}

std::string BuildDiagnostics() {
    std::string text;
    for (int i = 0; i < 2; ++i) {
        std::uint32_t raw = 0;
        ReadU32(g_base + g_options.player_table_rva + i * 4u, &raw);
        Vec3 pos{};
        text += (i ? "; ultimo=" : "P1=") + Hex(raw); // 0x1961CBC is the tail of the character list, not Player 2
        text += PlayerPos(i, &pos) ? " " + Pos(pos) : " (inválido)";
    }
    if (g_local_player && g_local_player != Player(0)) text += "; controlado=" + Hex(g_local_player);
    text += "; fase=" + (g_level.empty() ? std::string("?") : g_level);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        text += g_ghost_info;
    }
    text += "; fantasmas=" + std::to_string(g_ghosts.size()) + " reserva=" + std::to_string(g_pool.size()) +
            " (criados " + std::to_string(g_created) + ", falhas " + std::to_string(g_failures) + ", teleportes " +
            std::to_string(g_teleports) + ", ações " + std::to_string(g_actions) + ", carregados " + std::to_string(g_loads) +
            ", objetos " + std::to_string(g_blowups.size()) + " quebrados enviados " + std::to_string(g_blowups_sent) +
            " recebidos " + std::to_string(g_blowups_applied) + ", inimigos derrotados enviados " +
            std::to_string(g_kills_sent) + " recebidos " + std::to_string(g_kills_applied) + ")";
    return text;
}

void GameThreadTickImpl() {
    if (!g_ready) return;
    g_game_thread = GetCurrentThreadId();
    PollCommands();
    ReleaseReturnKey();
    overlay::Stage("jogador");
    g_local_player = ResolveLocalPlayer();
    overlay::Stage("cutscene");
    UpdateCutsceneSkip();
    overlay::Stage("fantasmas");
    if (g_options.ghosts) UpdateGhosts();
    else CheckLocalInWorld(g_local_player);
    overlay::Stage("objetos");
    if (g_options.ghosts) UpdateBlowUps();
    overlay::Stage("inimigos");
    if (g_options.ghosts) UpdateEnemies();
    overlay::Stage("eventos");
    ExchangeEvents();
    BuildLocalSnapshot();
    overlay::Stage("nomes");
    UpdateOverlay();
    static ULONGLONG next_diag = 0;
    const ULONGLONG now = GetTickCount64();
    if (now >= next_diag) {
        next_diag = now + 1000;
        std::string diag = BuildDiagnostics();
        std::lock_guard<std::mutex> lock(g_sync_mutex);
        g_diag_snapshot.swap(diag);
    }
}

void GameThreadTick() {
    if (overlay::ShuttingDown()) return;
    static unsigned errors = 0;
    try {
        GameThreadTickImpl();
    } catch (const std::exception& e) {
        if (g_log && errors++ < 20) g_log(std::string("Erro evitado no tique do jogo: ") + e.what());
    } catch (...) {
        if (g_log && errors++ < 20) g_log("Erro evitado no tique do jogo.");
    }
}

bool Init(const Options& options, const std::function<void(const std::string&)>& log) {
    g_options = options;
    g_log = log;
    const auto module = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(module + dos->e_lfanew);
    if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386 || nt->OptionalHeader.SizeOfImage != kExpectedSizeOfImage) {
        if (g_log) g_log("Build do LEGOMARVEL.exe diferente da mapeada (SizeOfImage " +
                         Hex(nt->OptionalHeader.SizeOfImage) + "); sincronização de posição desligada.");
        g_ready = false;
        return false;
    }
    g_base = module;
    g_end = module + nt->OptionalHeader.SizeOfImage;
    g_ready = true;
    if (g_log) g_log("Adaptador Marvel ativo: base " + Hex(g_base) + ", tabela de jogadores +" +
                     Hex(g_options.player_table_rva) + ", posição +" + Hex(g_options.position_offset));
    return true;
}

multiplayer::GameAdapter MakeAdapter() {
    multiplayer::GameAdapter adapter;
    if (!g_ready) return adapter;
    adapter.capture_local = [](multiplayer::PlayerState& state) {
        // Network thread: no game memory here, only the copy the game thread made this frame.
        std::lock_guard<std::mutex> lock(g_sync_mutex);
        if (!g_local_snapshot_valid || GetTickCount64() - g_local_snapshot_at > 3000) return false; // menu/loading
        state = g_local_snapshot;
        return true;
    };
    adapter.update_remote = [](const multiplayer::RemotePlayer& remote, bool) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!remote.state.in_world) {
            g_targets.erase(remote.id);
            return;
        }
        RemoteTarget& target = g_targets[remote.id];
        target.pos = {remote.state.x, remote.state.y, remote.state.z};
        const float yaw = std::atan2(remote.state.facing_x, remote.state.facing_z);
        {
            unsigned seq = 0;
            int type = -1, sub = -1, extra = 0, block = 0;
            unsigned d0 = 0, d1 = 0;
            if (std::sscanf(remote.state.area.c_str(), "lmsh:%u:%d:%d:%d:%d:%x:%x", &seq, &type, &sub, &extra, &block, &d0,
                            &d1) == 7 && type >= 0) {
                target.action_seq = seq;
                target.action = type;
                target.action_sub = sub;
                target.action_extra = extra;
                target.action_block = block != 0;
                target.action_d0 = d0;
                target.action_d1 = d1;
            }
        }
        target.vel_x = std::clamp(remote.state.move_x, -10.0f, 10.0f);
        target.vel_z = std::clamp(remote.state.move_z, -10.0f, 10.0f);
        target.angle = static_cast<int>(std::lround(yaw / kAngleToRadians)) & 0xffff;
        target.character = remote.state.character;
        target.name = remote.name;
        target.level = remote.state.level;
        target.updated = GetTickCount64();
        {
            const double arrival = NowMs();
            double t = arrival;
            const std::uint32_t sent = remote.state.time_ms;
            if (sent) {
                const std::int32_t step = static_cast<std::int32_t>(sent - target.last_sent);
                if (target.has_clock && step <= 0 && step > -10000) return; // duplicate or late (out of order): skip
                if (!target.has_clock || step >= 10000 || step <= -10000) { // first packet, or their game restarted
                    target.has_clock = true;
                    target.sender_ms = sent;
                    target.clock_offset = arrival - target.sender_ms;
                    target.samples.clear();
                } else {
                    target.sender_ms += step;
                }
                target.last_sent = sent;
                const double offset = arrival - target.sender_ms;
                // Smallest delay seen = the fastest the network ever delivered; creep up 0.05 ms per packet so a
                // lasting change of route is followed in a few seconds.
                target.clock_offset = std::min(offset, target.clock_offset + 0.05);
                t = target.sender_ms + target.clock_offset;
            } else {
                target.has_clock = false;
            }
            auto& samples = target.samples;
            // Teleported or a new level (> ~11 m in one packet): start the buffer over.
            if (!samples.empty()) {
                const Vec3& b = samples.back().pos;
                const float jump = std::fabs(b.x - target.pos.x) + std::fabs(b.y - target.pos.y) + std::fabs(b.z - target.pos.z);
                if (jump > 0.5f) samples.clear();
            }
            if (samples.empty() || t > samples.back().t + 0.5)
                samples.push_back({t, target.pos, target.vel_x, target.vel_z, target.angle});
            while (samples.size() > 64 || (samples.size() > 2 && t - samples[1].t > 2000.0)) samples.pop_front();
        }
    };
    adapter.capture_events = []() {
        std::vector<std::string> events;
        std::lock_guard<std::mutex> lock(g_sync_mutex);
        events.swap(g_outgoing_events);
        return events;
    };
    adapter.apply_remote_event = [](int peer, const std::string& payload) {
        // Skipping the cutscene ("cs|") only follows the room owner.
        const bool from_owner = payload.rfind("cs|", 0) == 0 && peer != 0 && peer == mp_net::OwnerId();
        if (payload.rfind("en|", 0) != 0 && payload.rfind("bu|", 0) != 0 && !from_owner) return;
        std::lock_guard<std::mutex> lock(g_sync_mutex);
        if (g_incoming_events.size() < 256) g_incoming_events.push_back(payload); // applied by the game thread
    };
    adapter.remove_remote = [](int peer) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_targets.erase(peer);
    };
    return adapter;
}

std::string Diagnostics() {
    if (!g_ready) return "adaptador desligado";
    std::lock_guard<std::mutex> lock(g_sync_mutex);
    return g_diag_snapshot.empty() ? std::string("aguardando o primeiro quadro do jogo") : g_diag_snapshot;
}

} // namespace runtime::marvel
