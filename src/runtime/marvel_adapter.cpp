#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>

#include "runtime/marvel_adapter.h"
#include "runtime/overlay.h"
#include "runtime/input_bridge.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace runtime::marvel {
namespace {

constexpr DWORD kExpectedSizeOfImage = 0x1BE9000;

Options g_options;
std::function<void(const std::string&)> g_log;
std::uintptr_t g_base = 0, g_end = 0;
bool g_ready = false;

std::mutex g_mutex;

struct Vec3 { float x, y, z; };

// Guarded reads/writes: the game may free an object during level transitions.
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

std::uintptr_t Rebase(std::uintptr_t va) { return g_base + va - 0x400000; }

// ---------------------------------------------------------------------------
// Native functions and globals of this build (VA with base 0x400000).
constexpr std::uintptr_t kVaPlayerCharacters = 0x1999B98; // real PlayerManager P1/P2 Character* slots (verified at 0xBD801B)
constexpr std::uintptr_t kVaGetControllingPlayer = 0x93FAE0; // Player* __thiscall(Character*): non-null ONLY for human-controlled P1/P2
constexpr std::uintptr_t kVaCharacterVtable = 0x11E111C;
constexpr std::uintptr_t kVaCharTypeManager = 0x181D744;
constexpr std::uintptr_t kVaTypeByName = 0xB74A20;        // int __thiscall(mgr, const char* name)
constexpr std::uintptr_t kVaGetCharResource = 0xC75CE0;   // void* __thiscall(mgr, int type, int kind=0x1F)
constexpr std::uintptr_t kVaWorldOf = 0x7AC490;           // void* __thiscall(object)
constexpr std::uintptr_t kVaCreateCharacter = 0xE3EB10;   // void* __cdecl(world, type, pos*, angle16, name*, flags)
constexpr std::uintptr_t kVaCurrentLevel = 0x19ADDD4;
constexpr std::uintptr_t kVaLevelTable = 0x19AF76C;
constexpr std::uintptr_t kVaLevelCount = 0x19AF770;
constexpr std::uintptr_t kVaTeleport = 0xABD900;
constexpr int kTeleportFlags = 0x59D;

using GetPlayerFn = void*(__thiscall*)(void*);
using TypeByNameFn = int(__thiscall*)(void*, const char*);
using GetCharResFn = void*(__thiscall*)(void*, int, int);
using WorldOfFn = void*(__thiscall*)(void*);
using TeleportFn = void(__cdecl*)(void*, const float*, int, int);
using CreateCharacterFn = void*(__cdecl*)(void*, int, const float*, int, const char*, int);

std::uintptr_t CallGetControllingPlayer(std::uintptr_t character) {
    if (!character || character < 0x10000) return 0;
    __try {
        return reinterpret_cast<std::uintptr_t>(
            reinterpret_cast<GetPlayerFn>(Rebase(kVaGetControllingPlayer))(reinterpret_cast<void*>(character)));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool IsGhostObject(std::uintptr_t object);

bool IsValidCharacter(std::uintptr_t candidate) {
    if (!g_ready || candidate < 0x10000) return false;
    std::uint32_t vtable = 0;
    if (!ReadU32(candidate, &vtable) || vtable != static_cast<std::uint32_t>(Rebase(kVaCharacterVtable))) return false;
    Vec3 pos{};
    return ReadVec(candidate + g_options.position_offset, &pos) && Plausible(pos);
}

// Finds the real human-controlled Character* for player `index` (0 = Player 1, 1 = Player 2).
// Prefers the engine's real PlayerManager table at VA 0x1999B98 and verifies GetControllingPlayer != 0,
// so Story level AI partners, title-screen background NPCs, enemies, and ghosts are never mistaken for P1.
std::uintptr_t Player(int index) {
    if (!g_ready || index < 0 || index > 1) return 0;
    std::uint32_t candidate = 0;
    if (ReadU32(Rebase(kVaPlayerCharacters) + index * 4u, &candidate) && IsValidCharacter(candidate)) {
        if (CallGetControllingPlayer(candidate) != 0) return candidate;
    }
    // Fallback: scan active characters for one with a controlling human player if index == 0,
    // or use legacy PlayerTableRva only if GetControllingPlayer confirms it is human-controlled.
    if (ReadU32(g_base + g_options.player_table_rva + index * 4u, &candidate) &&
        IsValidCharacter(candidate) && !IsGhostObject(candidate) && CallGetControllingPlayer(candidate) != 0) {
        return candidate;
    }
    if (index == 0) {
        constexpr std::uintptr_t kVaActiveList = 0x1999970;
        for (unsigned i = 0; i < 64; ++i) {
            std::uint32_t entry = 0;
            if (!ReadU32(Rebase(kVaActiveList) + i * 4u, &entry) || !entry) continue;
            if (!IsGhostObject(entry) && IsValidCharacter(entry) && CallGetControllingPlayer(entry) != 0) {
                return entry;
            }
        }
    }
    return 0;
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

// Character definition name: [character+0x1C0]+0xC (e.g. "IronManM6", "Hulk").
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

std::string LevelKey();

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

// Checks whether a streamed character's data (+0x2B0) and 3D model (+0x2F0, verified in CreateCharacter 0xE3EBC8)
// have finished arriving from GAME*.DAT before creating the ghost, preventing invisible model-less ghosts.
bool IsCharModelStreamed(int type, bool allow_without_mesh = false) {
    if (type < 0) return false;
    __try {
        void* manager = *reinterpret_cast<void**>(Rebase(kVaCharTypeManager));
        if (!manager) return false;
        const auto res = reinterpret_cast<std::uintptr_t>(
            reinterpret_cast<GetCharResFn>(Rebase(kVaGetCharResource))(manager, type, 0x1F));
        if (res < 0x10000) return false;
        std::uint32_t data_ready = 0, mesh_ready = 0;
        if (!ReadU32(res + 0x2B0, &data_ready) || !data_ready) return false;
        if (allow_without_mesh) return true;
        return ReadU32(res + 0x2F0, &mesh_ready) && mesh_ready != 0;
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

// --- Load a character on demand: SAction_LoadCharacter (0xCD7360) ---
constexpr std::uintptr_t kVaScriptLoadCharacter = 0xCD7360;
constexpr std::uintptr_t kVaFindCharDef = 0x707B40;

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

bool RequestCharacterLoad(std::uintptr_t owner, const char* name) {
    std::uint32_t argument[8] = {};
    argument[6] = reinterpret_cast<std::uint32_t>(name);
    std::uint32_t table[3] = {reinterpret_cast<std::uint32_t>(argument), 0, 0};
    std::uint32_t node[8] = {};
    std::uint32_t nodes[1] = {reinterpret_cast<std::uint32_t>(node)};
    std::uint32_t holder[8] = {};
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

// Movement the way the AI/controller does it (0x4D0790 / 0x980A7A).
constexpr std::uintptr_t kVaSetWantedVelocity = 0x940350;
constexpr std::uintptr_t kVaInitMoveInput = 0x4AC070;
constexpr std::uintptr_t kVaApplyMoveInput = 0x97BE70;
constexpr unsigned kControllerOffset = 0x428;
using SetWantedFn = void(__thiscall*)(void*, const float*);
using InitInputFn = void(__thiscall*)(void*, void*);
using ApplyInputFn = void(__thiscall*)(void*, void*);

unsigned g_cmd_offset = 0x20, g_cmd_bits = 0, g_cmd_frames = 0;

// State/action change (0x970800).
constexpr std::uintptr_t kVaChangeState = 0x970800;
constexpr unsigned kStateTypeOffset = 0x41C, kStateSubOffset = 0x420;
constexpr int kDefaultState = 15;
constexpr std::uintptr_t kVaAttackStateType = 0x14F0AE0;
constexpr std::uintptr_t kVaDeathStateType = 0x14E3838;
constexpr unsigned kMaxHealth = 0x608, kHealth = 0x609;

int DeathStateType() {
    std::uint32_t type = 0;
    return ReadU32(Rebase(kVaDeathStateType), &type) ? static_cast<int>(type) : -1;
}

bool IsMovementState(int type) { return type == 15 || type == 17 || type == 19; }

bool IsForbiddenGhostState(int type) {
    if (type < 0 || IsMovementState(type)) return true;
    const int death = DeathStateType();
    if (death >= 0 && type == death) return true;
    return false;
}

using ChangeStateFn = void(__thiscall*)(void*, int, int, int, int);

bool CallChangeState(std::uintptr_t character, int type, int sub, int extra = 0) {
    __try {
        reinterpret_cast<ChangeStateFn>(Rebase(kVaChangeState))(reinterpret_cast<void*>(character), type, 0, extra, sub);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallChangeStateBlock(std::uintptr_t character, int type, std::uint32_t* block) {
    __try {
        reinterpret_cast<void(__thiscall*)(void*, int, void*, int, int)>(Rebase(kVaChangeState))(
            reinterpret_cast<void*>(character), type, block, 0, -1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// --- Local player actions: captured on the game thread and moved to g_local_snapshot under g_mutex ---
struct LocalAction {
    unsigned seq = 0;
    int type = -1, sub = -1;
    bool has_block = false, has_param = false;
    int extra = 0;
    std::uint32_t d0 = 0, d1 = 0;
};
volatile std::uintptr_t g_local_player = 0;
LocalAction g_local_action;             // game thread only
std::deque<LocalAction> g_action_queue; // game thread only
LocalAction g_sent_action;              // game thread only
ULONGLONG g_sent_action_at = 0;         // game thread only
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
    if (!self || self != g_local_player || IsForbiddenGhostState(type)) return;
    LocalAction next;
    next.seq = g_local_action.seq + 1;
    next.type = type;
    next.sub = sub;
    next.extra = extra;
    next.has_param = param != nullptr;
    std::uint32_t attack_type = 0;
    if (param && ReadU32(Rebase(kVaAttackStateType), &attack_type) && static_cast<int>(attack_type) == type)
        ReadBlock(param, &next.d0, &next.d1, &next.has_block);
    if (!next.has_block && next.has_param) return; // pointers to local stack/entities cannot be sent safely
    g_local_action = next;
    g_action_queue.push_back(next);
    if (g_action_queue.size() > 8) g_action_queue.pop_front();
}

__declspec(naked) void StateChangeStub() {
    __asm {
        pushad
        pushfd
        mov eax, [esp + 36 + 16]
        push eax
        mov eax, [esp + 40 + 12]
        push eax
        mov eax, [esp + 44 + 8]
        push eax
        mov eax, [esp + 48 + 4]
        push eax
        push ecx
        call OnStateChange
        popfd
        popad
        jmp dword ptr [g_state_resume]
    }
}

bool InstallStateHook() {
    if (g_state_hooked) return true;
    auto* target = reinterpret_cast<std::uint8_t*>(Rebase(kVaChangeState));
    const bool chained = target[0] == 0xE9;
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
        if (vx * vx + vz * vz > 0.015f) {
            *reinterpret_cast<std::uint32_t*>(input + 0x20) |= 1;
        }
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

double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// Ghosts
struct RemoteTarget {
    Vec3 pos{};
    std::string name;
    std::string level;
    std::string character;
    int angle = 0;
    float vel_x = 0.0f, vel_z = 0.0f;
    unsigned action_seq = 0;
    bool action_block = false;
    int action_extra = 0;
    std::uint32_t action_d0 = 0, action_d1 = 0;
    int action = -1, action_sub = -1;
    ULONGLONG updated = 0;
    struct Sample { double t; Vec3 pos; float vx, vz; int angle; };
    std::deque<Sample> samples;
    bool has_clock = false;
    std::uint32_t last_sent = 0;
    double sender_ms = 0.0;
    double clock_offset = 0.0;
};

struct Ghost {
    std::uintptr_t object = 0;
    std::string wanted;
    std::string shown;
    Vec3 last_sent{};
    int last_angle = -1;
    unsigned last_action_seq = 0;
    ULONGLONG action_until = 0;
    ULONGLONG last_teleport = 0;
    ULONGLONG off_since = 0;
    ULONGLONG last_drive = 0;
    Vec3 wrote{};
    bool has_wrote = false;
    Vec3 still{};
    ULONGLONG still_since = 0;
    ULONGLONG retry_at = 0;
    ULONGLONG hidden_since = 0;
    bool hidden = false;
};

std::map<int, RemoteTarget> g_targets; // guarded by g_mutex
std::map<int, Ghost> g_ghosts;         // game thread only
std::vector<Ghost> g_pool;             // game thread only (max 4 hidden ghosts kept near P1)
std::atomic<bool> g_skip_cutscenes{false};
std::atomic<std::uint16_t> g_skip_button{0x0010};

// Thread-safe snapshots and event queues shared between GameThreadTick and Worker (multiplayer::Tick).
multiplayer::PlayerState g_local_snapshot;
bool g_have_local_snapshot = false;
std::vector<std::string> g_outgoing_events; // guarded by g_mutex
std::vector<std::string> g_incoming_events; // guarded by g_mutex
std::string g_diag_snapshot = "aguardando quadro do jogo"; // guarded by g_mutex

// Puppet slots read during the game's character update & physics copy on the game thread.
struct PuppetSlot {
    std::uintptr_t object;
    float x, y, z;
    float vx, vz;
    int angle;
    bool hidden;
};
PuppetSlot g_puppets[32] = {};
unsigned g_puppet_count = 0; // game thread only

bool IsGhostObject(std::uintptr_t object) {
    if (!object) return false;
    for (unsigned i = 0; i < g_puppet_count; ++i) {
        if (g_puppets[i].object == object) return true;
    }
    for (const auto& [peer, ghost] : g_ghosts) if (ghost.object == object) return true;
    for (const auto& ghost : g_pool) if (ghost.object == object) return true;
    return false;
}

const PuppetSlot* FindPuppet(std::uintptr_t object) {
    for (unsigned i = 0; i < g_puppet_count; ++i) {
        if (g_puppets[i].object == object) return &g_puppets[i];
    }
    return nullptr;
}

std::uintptr_t g_world = 0;
std::string g_level;
ULONGLONG g_next_create = 0;
unsigned g_created = 0, g_teleports = 0, g_failures = 0, g_actions = 0, g_guarded_faults = 0;

struct MotionStats {
    unsigned frames = 0, tp_first = 0, tp_far = 0, tp_height = 0;
    float game_moved = 0, game_moved_max = 0, game_moved_y_max = 0, gap = 0, gap_max = 0;
} g_motion;
ULONGLONG g_motion_logged = 0;

constexpr std::size_t kMaxGhosts = 15;
constexpr std::size_t kMaxPool = 4;
int g_ghost_mode = 6;
bool g_sync_actions = true;
std::vector<std::pair<unsigned, float>> g_pokes;
constexpr float kHiddenOffset = -2.5f; // ~55 m below P1 so it stays inside the active sector (never culled from 0x1999970)
constexpr float kVelocityPerUnit = 22.0f;
constexpr float kFarDistance = 0.15f;
constexpr float kDeadZone = 0.01f;
constexpr float kMaxDriveSpeed = 4.0f;
constexpr float kMoveDistance = 0.01f;
constexpr float kStepHeight = 0.06f;
constexpr float kSnapDistance = 0.3f;
constexpr ULONGLONG kOffGraceMs = 800;
constexpr float kFallDepth = 0.1f;
constexpr float kTagHeight = 0.1f;
constexpr float kTagHeightBig = 0.16f;
const char* const kFallbackCharacters[] = {"Hulk", "SpiderMan", "Shield_Drone"};

constexpr std::uintptr_t kVaActiveCharacters = 0x1999970;
constexpr unsigned kAngleOffset = 0x94;
constexpr unsigned kWantedVelocity = 0x300;
constexpr unsigned kBodyOffset = 0x184;
constexpr unsigned kBodyPosition = 0x70;
constexpr unsigned kVelocity = 0x320;
constexpr float kAngleToRadians = 6.28318530718f / 65536.0f;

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

// Restores a ghost's health byte (+0x609) to max (+0x608) so enemies or explosions never defeat ghosts.
void KeepGhostHealthy(std::uintptr_t character) {
    std::uint32_t word = 0;
    if (!ReadU32(character + (kMaxHealth & ~3u), &word)) return;
    const std::uint8_t max_hp = static_cast<std::uint8_t>((word >> ((kMaxHealth & 3u) * 8u)) & 0xFFu);
    const std::uint8_t cur_hp = static_cast<std::uint8_t>((word >> ((kHealth & 3u) * 8u)) & 0xFFu);
    if (max_hp > 0 && cur_hp < max_hp) {
        const unsigned shift = (kHealth & 3u) * 8u;
        const std::uint32_t fixed = (word & ~(0xFFu << shift)) | (static_cast<std::uint32_t>(max_hp) << shift);
        WriteU32(character + (kMaxHealth & ~3u), fixed);
    }
}

bool CallKill(std::uintptr_t character);

// Cleanly despawns an evicted ghost underground so the engine frees it from the 64-character active list.
void DespawnGhost(Ghost& ghost, const Vec3& anchor) {
    if (!ghost.object) return;
    CallTeleport(ghost.object, {anchor.x, anchor.y - 4.0f, anchor.z}, 0, kTeleportFlags);
    CallKill(ghost.object);
    ghost.object = 0;
}

std::map<std::string, ULONGLONG> g_load_requested;
unsigned g_loads = 0;

std::uintptr_t CreateGhost(std::uintptr_t world, const RemoteTarget& target, std::string* shown, bool only_wanted = false) {
    std::vector<std::string> names;
    if (!target.character.empty() && target.character != "-") names.push_back(target.character);
    if (only_wanted && names.empty()) return 0;
    if (!only_wanted) {
        if (!g_options.ghost_character.empty()) names.push_back(g_options.ghost_character);
        for (const char* name : kFallbackCharacters) names.push_back(name);
    }

    const ULONGLONG now = GetTickCount64();
    for (const auto& name : names) {
        int type = -1;
        if (!CallTypeByName(name.c_str(), &type) || type < 0) continue;

        // If this is the friend's requested character and we already asked the engine to stream it,
        // wait until its 3D mesh (+0x2F0) finishes streaming before calling CreateCharacter so it never spawns invisible.
        const auto req_it = g_load_requested.find(name);
        if (name == target.character && req_it != g_load_requested.end()) {
            const bool allow_no_mesh = (now - req_it->second) > 10000;
            if (!IsCharModelStreamed(type, allow_no_mesh)) {
                if (now - req_it->second > 6000) {
                    req_it->second = now;
                    RequestCharacterLoad(world, name.c_str());
                }
                if (only_wanted) break;
                continue;
            }
        }

        const float pos[16] = {target.pos.x, target.pos.y, target.pos.z, 1.0f};
        std::uintptr_t handle = 0;
        if (!CallCreate(world, type, pos, 0, &handle) || !handle) {
            if (name == target.character) {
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
        const std::uintptr_t obj = handle - 0x248;
        if (g_log) g_log("Fantasma criado: " + name + " em " + Pos(target.pos) + " objeto " + Hex(obj));
        ++g_created;
        if (shown) *shown = name;
        return obj;
    }
    if (!only_wanted) ++g_failures;
    return 0;
}

void HideIntoPool(Ghost& ghost, const Vec3& anchor, std::uint32_t player_vtable) {
    if (!GhostAlive(ghost, player_vtable) || !InActiveList(ghost.object)) return;
    const Vec3 underground{anchor.x, anchor.y + kHiddenOffset, anchor.z};
    CallTeleport(ghost.object, underground, 0, kTeleportFlags);
    ghost.hidden = true;
    ghost.hidden_since = GetTickCount64();
    while (g_pool.size() >= kMaxPool) {
        DespawnGhost(g_pool.front(), anchor);
        g_pool.erase(g_pool.begin());
    }
    g_pool.push_back(ghost);
}

// Because Player(0) now verifies GetControllingPlayer != 0 on the engine's real PlayerManager table (0x1999B98),
// title-screen background characters return p1 == 0; a short 600 ms settle delay avoids spawning mid-transition.
ULONGLONG g_in_world_since = 0;
bool g_world_ready = false;
bool CheckLocalInWorld(std::uintptr_t p1) {
    bool ok = false;
    if (p1) {
        Vec3 pos{};
        ok = IsValidCharacter(p1) && ReadVec(p1 + g_options.position_offset, &pos) &&
             (std::fabs(pos.x) + std::fabs(pos.y) + std::fabs(pos.z)) > 0.02f;
    }
    const ULONGLONG now = GetTickCount64();
    if (!ok) {
        g_in_world_since = 0;
        g_world_ready = false;
        return false;
    }
    if (!g_in_world_since) g_in_world_since = now;
    g_world_ready = now - g_in_world_since >= 600;
    return g_world_ready;
}

// ---- Ghost puppets: physics override (0x9587FD -> 0xEAA800) ----
constexpr std::uintptr_t kVaBodyCopyCall = 0x9587FD, kVaBodyCopy = 0xEAA800;
std::uintptr_t g_body_copy = 0;
bool g_puppet_hooked = false;
unsigned g_puppet_frames = 0;

void __fastcall BodyCopyHook(void* body, void* /*edx*/, float* dest) {
    reinterpret_cast<void(__thiscall*)(void*, float*)>(g_body_copy)(body, dest);
    const std::uintptr_t character = reinterpret_cast<std::uintptr_t>(dest) - 0x50;
    if (!character || character == g_local_player) return;
    const PuppetSlot* slot = FindPuppet(character);
    if (!slot) return;
    __try {
        auto* b = static_cast<unsigned char*>(body);
        const float centre = *reinterpret_cast<float*>(b + 0x128);
        const float dx = slot->x - dest[0], dy = slot->y - dest[1], dz = slot->z - dest[2];
        auto* c = reinterpret_cast<float*>(character);
        c[0x5C / 4] += dx; c[0x60 / 4] += dy; c[0x64 / 4] += dz;
        c[0x68 / 4] += dx; c[0x6C / 4] += dy; c[0x70 / 4] += dz;
        c[0x160 / 4] = slot->x;
        c[0x164 / 4] = slot->y;
        c[0x168 / 4] = slot->z;
        dest[0] = slot->x;
        dest[1] = slot->y;
        dest[2] = slot->z;
        *reinterpret_cast<float*>(b + 0x70) = slot->x;
        *reinterpret_cast<float*>(b + 0x74) = slot->y - centre;
        *reinterpret_cast<float*>(b + 0x78) = slot->z;
        *reinterpret_cast<float*>(b + 0x14C) = slot->y - centre;
        if (!slot->hidden) {
            auto* angle_ptr = reinterpret_cast<std::uint16_t*>(character + kAngleOffset);
            *angle_ptr = static_cast<std::uint16_t>(slot->angle & 0xFFFF);
            ++g_puppet_frames;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool InstallPuppetHook() {
    if (g_puppet_hooked) return true;
    auto* site = reinterpret_cast<std::uint8_t*>(Rebase(kVaBodyCopyCall));
    if (site[0] != 0xE8) return false;
    const std::uintptr_t current = reinterpret_cast<std::uintptr_t>(site + 5) + *reinterpret_cast<std::int32_t*>(site + 1);
    if (current != Rebase(kVaBodyCopy)) return false;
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

// ---- Root-cause Crash Guards ----
// 1) WeakRef::Init linkers at 0xC19580 (+0x248 entity handles) and 0x472489 (+0x1B4 handles):
//    Over 110 places in LEGOMARVEL.exe convert a Character* to Character+0x248 via `add eax, 248h` without
//    checking for NULL first (such as abilities calling 0x93FAE0 on a playerless ghost, passing 0x00000248 into
//    0xC19540 -> 0xC19580 and crashing at 0xC19589 reading [0x24C]). Treating any pointer < 0x10000 as NULL
//    at 0xC19580 and 0x472489 fixes all 110+ sites across all 150+ characters at once.
// 2) SEH sandbox around Character::Update's state tick (0x980A38..0x980A90) for ghosts, plus native walk-input
//    injection at the exact controller stage (0x980A74) so ghosts play genuine walk/run/idle animations.

bool PatchWeakRefGuard(std::uintptr_t entry_va, std::uintptr_t resume_valid_va, std::uintptr_t return_null_va) {
    auto* site = reinterpret_cast<std::uint8_t*>(Rebase(entry_va));
    // Expected prologue: 56 (push esi) 8B 74 24 08 (mov esi, [esp+8])
    static const std::uint8_t expected[5] = {0x56, 0x8B, 0x74, 0x24, 0x08};
    if (site[0] == 0xE9) return true; // already patched
    if (std::memcmp(site, expected, 5) != 0) return false;

    auto* stub = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) return false;
    std::uint8_t* p = stub;
    std::memcpy(p, expected, 5); p += 5;                   // push esi; mov esi, [esp+8]
    *p++ = 0x81; *p++ = 0xFE;                              // cmp esi, 0x00010000
    *reinterpret_cast<std::uint32_t*>(p) = 0x00010000u; p += 4;
    *p++ = 0x0F; *p++ = 0x82;                              // jb return_null_va
    *reinterpret_cast<std::int32_t*>(p) =
        static_cast<std::int32_t>(Rebase(return_null_va) - reinterpret_cast<std::uintptr_t>(p + 4));
    p += 4;
    *p++ = 0xE9;                                           // jmp resume_valid_va
    *reinterpret_cast<std::int32_t*>(p) =
        static_cast<std::int32_t>(Rebase(resume_valid_va) - reinterpret_cast<std::uintptr_t>(p + 4));
    FlushInstructionCache(GetCurrentProcess(), stub, 32);

    DWORD old = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    site[0] = 0xE9;
    *reinterpret_cast<std::int32_t*>(site + 1) =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(stub) - reinterpret_cast<std::uintptr_t>(site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

// Ghost state update SEH sandbox + native walk-animation input feeder (hooks call 0x7AC490 at VA 0x980A38).
constexpr std::uintptr_t kVaCharStateWorldCall = 0x980A38;
constexpr std::uintptr_t kVaCharStateAfterInput = 0x980A90;
void* g_char_state_world_fn = nullptr;
void* g_char_state_after_input = nullptr;
bool g_state_sandbox_hooked = false;

int __fastcall CheckIsGhostForState(std::uintptr_t character) {
    return (character && character != g_local_player && IsGhostObject(character)) ? 1 : 0;
}

bool RunGhostStateInner(std::uintptr_t character, std::uintptr_t frame_ebp) {
    __try {
        const float dt = *reinterpret_cast<const float*>(frame_ebp + 8);
        void* world = reinterpret_cast<WorldOfFn>(Rebase(kVaWorldOf))(reinterpret_cast<void*>(character));
        std::uintptr_t state = *reinterpret_cast<std::uintptr_t*>(character + kControllerOffset);
        if (state >= 0x10000) {
            if (*reinterpret_cast<std::uint32_t*>(state + 0x6C) == 0) {
                const auto vtable = *reinterpret_cast<std::uintptr_t*>(state);
                const auto on_enter = *reinterpret_cast<std::uintptr_t*>(vtable + 0x24);
                reinterpret_cast<void(__thiscall*)(void*, void*)>(on_enter)(reinterpret_cast<void*>(state), world);
                *reinterpret_cast<std::uint32_t*>(state + 0x6C) = 1;
            }
            state = *reinterpret_cast<std::uintptr_t*>(character + kControllerOffset);
            if (state >= 0x10000) {
                *reinterpret_cast<std::uint8_t*>(state + 0x84) &= 0xF9u;
                const auto vtable = *reinterpret_cast<std::uintptr_t*>(state);
                const auto on_update = *reinterpret_cast<std::uintptr_t*>(vtable + 0x44);
                reinterpret_cast<void(__thiscall*)(void*, void*, float)>(on_update)(reinterpret_cast<void*>(state), world, dt);
            }
            state = *reinterpret_cast<std::uintptr_t*>(character + kControllerOffset);
            if (state >= 0x10000 && ((*reinterpret_cast<std::uint8_t*>(state + 0x28) & 2u) == 0)) {
                const PuppetSlot* puppet = FindPuppet(character);
                const float vx = (puppet && !puppet->hidden) ? puppet->vx : 0.0f;
                const float vz = (puppet && !puppet->hidden) ? puppet->vz : 0.0f;
                alignas(16) const float velocity[4] = {vx, 0.0f, vz, 1.0f};
                reinterpret_cast<SetWantedFn>(Rebase(kVaSetWantedVelocity))(reinterpret_cast<void*>(character), velocity);
                alignas(16) unsigned char input[0x40] = {};
                reinterpret_cast<InitInputFn>(Rebase(kVaInitMoveInput))(input, reinterpret_cast<void*>(state));
                if (vx * vx + vz * vz > 0.015f) {
                    *reinterpret_cast<std::uint32_t*>(input + 0x20) |= 1u;
                }
                reinterpret_cast<ApplyInputFn>(Rebase(kVaApplyMoveInput))(reinterpret_cast<void*>(state), input);
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __stdcall RunGhostStateSandboxed(std::uintptr_t character, std::uintptr_t frame_ebp) {
    if (!RunGhostStateInner(character, frame_ebp)) {
        ++g_guarded_faults;
        CallChangeState(character, kDefaultState, -1, 0);
        if (g_log && g_guarded_faults <= 10) {
            g_log("Crash evitado em habilidade de fantasma (" + Hex(character) + "); estado restaurado para padrão.");
        }
    }
}

__declspec(naked) void GhostStateSandboxStub() {
    __asm {
        // At 0x980A38: ecx == esi == Character*, ebp == Character::Update frame, [esp] == return addr 0x980A3D
        push ecx
        call CheckIsGhostForState
        pop ecx
        test eax, eax
        jnz is_ghost
        jmp dword ptr [g_char_state_world_fn]
    is_ghost:
        add esp, 4 // pop 0x980A3D return address; we resume at 0x980A90 after running the sandboxed state tick
        push ebp
        push esi
        call RunGhostStateSandboxed
        jmp dword ptr [g_char_state_after_input]
    }
}

bool InstallGhostStateSandbox() {
    if (g_state_sandbox_hooked) return true;
    auto* site = reinterpret_cast<std::uint8_t*>(Rebase(kVaCharStateWorldCall));
    if (site[0] != 0xE8) return false;
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(site + 5) + *reinterpret_cast<std::int32_t*>(site + 1);
    if (target != Rebase(kVaWorldOf)) return false;
    g_char_state_world_fn = reinterpret_cast<void*>(target);
    g_char_state_after_input = reinterpret_cast<void*>(Rebase(kVaCharStateAfterInput));

    DWORD old = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<std::int32_t*>(site + 1) =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&GhostStateSandboxStub) - reinterpret_cast<std::uintptr_t>(site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    g_state_sandbox_hooked = true;
    return true;
}

bool g_guards_done = false;
void InstallCrashGuards() {
    if (g_guards_done) return;
    g_guards_done = true;
    const bool ok_248 = PatchWeakRefGuard(0xC19580, 0xC19589, 0xC195B0);
    const bool ok_1b4 = PatchWeakRefGuard(0x472489, 0x472492, 0x4724BF);
    const bool ok_sandbox = InstallGhostStateSandbox();
    if (g_log) {
        g_log(std::string("Proteções contra crash ativas (WeakRef248=") + (ok_248 ? "ok" : "falhou") +
              ", WeakRef1B4=" + (ok_1b4 ? "ok" : "falhou") +
              ", SandboxEstado=" + (ok_sandbox ? "ok" : "falhou") + ").");
    }
}

constexpr double kInterpDelayMs = 100.0;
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
    const float ahead = static_cast<float>(std::min(t - s.t, 220.0)) / 1000.0f / kVelocityPerUnit;
    *pos = {s.pos.x + s.vx * ahead, s.pos.y, s.pos.z + s.vz * ahead};
    *vx = s.vx; *vz = s.vz; *angle = s.angle;
    return true;
}

void UpdateGhosts() {
    {
        const ULONGLONG t = GetTickCount64();
        if (t - g_motion_logged >= 5000) {
            g_puppet_frames = 0;
            g_motion = {};
            g_motion_logged = t;
        }
    }

    const std::uintptr_t p1 = Player(0);
    g_local_player = p1;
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
    g_puppet_count = 0;
    if (!CheckLocalInWorld(p1)) {
        if (!g_ghosts.empty() || !g_pool.empty()) {
            g_ghosts.clear();
            g_pool.clear();
            g_world = 0;
        }
        return;
    }

    Vec3 p1_pos{};
    ReadVec(p1 + g_options.position_offset, &p1_pos);

    const std::uintptr_t p2 = Player(1);
    for (auto it = g_ghosts.begin(); it != g_ghosts.end();) {
        if (it->second.object == p1 || (p2 && it->second.object == p2)) {
            if (g_log) g_log("O jogo passou o controle para o fantasma " + it->second.shown + "; criando outro.");
            it = g_ghosts.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_pool.begin(); it != g_pool.end();) {
        if (it->object == p1 || (p2 && it->object == p2)) it = g_pool.erase(it);
        else ++it;
    }

    std::uint32_t player_vtable = 0;
    ReadU32(p1, &player_vtable);
    std::uintptr_t world = 0;
    if (!CallWorldOf(p1, &world) || !world) return;
    if (world != g_world) {
        if (g_world && g_log) g_log("Troca de fase: fantasmas serão recriados.");
        g_ghosts.clear();
        g_pool.clear();
        g_load_requested.clear();
        g_world = world;
    }

    std::map<int, RemoteTarget> targets;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        targets = g_targets;
    }

    const std::string level = LevelKey();
    if (level != g_level) {
        if (g_log) g_log("Fase atual: " + (level.empty() ? std::string("(carregando)") : level));
        g_level = level;
        g_load_requested.clear();
    }
    for (auto it = targets.begin(); it != targets.end();) {
        const Vec3& p = it->second.pos;
        const bool at_origin = std::fabs(p.x) + std::fabs(p.y) + std::fabs(p.z) < 0.02f;
        if (level.empty() || it->second.level != level || at_origin) it = targets.erase(it);
        else ++it;
    }
    const ULONGLONG now = GetTickCount64();

    // Players who left or moved to another level: park into bounded underground pool.
    for (auto it = g_ghosts.begin(); it != g_ghosts.end();) {
        if (!targets.count(it->first)) {
            HideIntoPool(it->second, p1_pos, player_vtable);
            it = g_ghosts.erase(it);
        } else {
            ++it;
        }
    }

    // Expire old unused pooled ghosts after 20 s so we never hog the 64-slot active character array.
    for (auto it = g_pool.begin(); it != g_pool.end();) {
        if (!GhostAlive(*it, player_vtable) || !InActiveList(it->object)) {
            it = g_pool.erase(it);
        } else if (it->hidden_since && now - it->hidden_since > 20000) {
            DespawnGhost(*it, p1_pos);
            it = g_pool.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto& [peer, target] : targets) {
        auto found = g_ghosts.find(peer);
        if (found != g_ghosts.end() && (!GhostAlive(found->second, player_vtable) || !InActiveList(found->second.object))) {
            g_ghosts.erase(found);
            found = g_ghosts.end();
        }
        if (found == g_ghosts.end()) {
            if (g_ghosts.size() >= kMaxGhosts || now < g_next_create) continue;
            Ghost ghost;
            int reuse_idx = -1;
            for (std::size_t i = 0; i < g_pool.size(); ++i) {
                if (g_pool[i].shown == target.character) { reuse_idx = static_cast<int>(i); break; }
                if (reuse_idx < 0) reuse_idx = static_cast<int>(i);
            }
            if (reuse_idx >= 0 && (g_pool[reuse_idx].shown == target.character || g_pool.size() + g_ghosts.size() >= kMaxGhosts)) {
                ghost = g_pool[reuse_idx];
                g_pool.erase(g_pool.begin() + reuse_idx);
            } else {
                std::string shown;
                g_next_create = now + 350;
                const std::uintptr_t created = CreateGhost(world, target, &shown);
                if (created) {
                    ghost = Ghost{};
                    ghost.object = created;
                    ghost.shown = shown;
                } else if (reuse_idx >= 0) {
                    ghost = g_pool[reuse_idx];
                    g_pool.erase(g_pool.begin() + reuse_idx);
                }
            }
            if (!ghost.object) continue;
            ghost.wanted = target.character;
            ghost.hidden = false;
            ghost.hidden_since = 0;
            ghost.last_teleport = 0;
            ghost.retry_at = now + 800;
            found = g_ghosts.emplace(peer, ghost).first;
        } else if (now >= g_next_create &&
                   (found->second.wanted != target.character ||
                    (found->second.shown != target.character && now >= found->second.retry_at))) {
            const bool retry = found->second.wanted == target.character;
            found->second.wanted = target.character;
            found->second.retry_at = now + 800;

            // Check pool first for an already-loaded matching character!
            int pool_match = -1;
            for (std::size_t i = 0; i < g_pool.size(); ++i) {
                if (g_pool[i].shown == target.character) { pool_match = static_cast<int>(i); break; }
            }
            if (pool_match >= 0) {
                Ghost replacement = g_pool[pool_match];
                g_pool.erase(g_pool.begin() + pool_match);
                HideIntoPool(found->second, p1_pos, player_vtable);
                replacement.wanted = target.character;
                replacement.hidden = false;
                replacement.hidden_since = 0;
                replacement.last_teleport = 0;
                found->second = replacement;
            } else {
                std::string shown;
                const std::uintptr_t created = CreateGhost(world, target, &shown, retry);
                if (created) {
                    g_next_create = now + 350;
                    if (shown != found->second.shown) {
                        HideIntoPool(found->second, p1_pos, player_vtable);
                        Ghost replacement{};
                        replacement.object = created;
                        replacement.shown = shown;
                        replacement.wanted = target.character;
                        replacement.retry_at = now + 1000;
                        found->second = replacement;
                    } else {
                        Ghost extra{};
                        extra.object = created;
                        extra.shown = shown;
                        DespawnGhost(extra, p1_pos);
                    }
                }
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

        // Replay friend's actions safely
        if (g_sync_actions && target.action_seq != 0 && target.action_seq != ghost.last_action_seq) {
            const bool first = ghost.last_action_seq == 0;
            ghost.last_action_seq = target.action_seq;
            const bool same_character = ghost.shown == target.character;
            if (!first && !IsForbiddenGhostState(target.action) && (same_character || target.action_block)) {
                bool ok = false;
                if (target.action_block) {
                    std::uint32_t block[4] = {target.action_d0, target.action_d1, 0, 0};
                    ok = CallChangeStateBlock(ghost.object, target.action, block);
                } else {
                    ok = CallChangeState(ghost.object, target.action, target.action_sub, target.action_extra);
                }
                if (ok) {
                    ++g_actions;
                    ghost.action_until = now + 1200;
                } else {
                    ++g_failures;
                }
            }
        }

        if (g_ghost_mode == 6 && g_puppet_hooked) {
            Vec3 pos{};
            float vx = 0.0f, vz = 0.0f;
            int angle = target.angle;
            if (!SamplePosition(target.samples, NowMs(), &pos, &vx, &vz, &angle)) {
                pos = target.pos;
                vx = target.vel_x;
                vz = target.vel_z;
            }
            Vec3 here{};
            const bool readable = ReadVec(ghost.object + g_options.position_offset, &here);
            const float off_by = readable ? std::fabs(here.x - pos.x) + std::fabs(here.y - pos.y) + std::fabs(here.z - pos.z) : 1e9f;
            if (ghost.last_teleport == 0 || (off_by > 1.5f && now >= ghost.action_until)) {
                if (now - ghost.last_teleport > 400 && CallTeleport(ghost.object, pos, angle, kTeleportFlags)) {
                    ghost.last_teleport = now;
                    ++g_teleports;
                }
            }
            if (g_puppet_count < std::size(g_puppets)) {
                g_puppets[g_puppet_count++] = {ghost.object, pos.x, pos.y, pos.z, vx, vz, angle, false};
            }
            // Fallback walk drive if state-sandbox hook was not installed
            if (!g_state_sandbox_hooked && now >= ghost.action_until) {
                CallDriveLikeAi(ghost.object, vx, vz);
            }
            WriteFloat(ghost.object + kVelocity, vx);
            WriteFloat(ghost.object + kVelocity + 8, vz);
            std::uint32_t angle_word = 0;
            if (ReadU32(ghost.object + kAngleOffset, &angle_word))
                WriteU32(ghost.object + kAngleOffset, (angle_word & 0xFFFF0000u) | (static_cast<std::uint32_t>(angle) & 0xFFFFu));
            continue;
        }

        if (g_ghost_mode == 5) {
            Vec3 here{};
            if (!ReadVec(ghost.object + g_options.position_offset, &here)) { g_ghosts.erase(found); continue; }
            const float age = static_cast<float>(now - target.updated) / 1000.0f;
            const float lead = std::clamp(age + 0.05f, 0.0f, 0.5f);
            const float rvx = target.vel_x, rvz = target.vel_z, rspeed = std::sqrt(rvx * rvx + rvz * rvz);
            const float ex = (target.pos.x - here.x) * kVelocityPerUnit + rvx * lead;
            const float ez = (target.pos.z - here.z) * kVelocityPerUnit + rvz * lead;
            const float ey = (target.pos.y - here.y) * kVelocityPerUnit;
            const float dist = std::sqrt(ex * ex + ez * ez);
            if (std::fabs(ey) <= 4.0f) ghost.off_since = 0;
            else if (!ghost.off_since) ghost.off_since = now;
            const bool height_off = std::fabs(ey) > 12.0f || (ghost.off_since && now - ghost.off_since > 800);
            if (ghost.last_teleport == 0 || dist > 4.0f || height_off) {
                if (now - ghost.last_teleport > 300 && CallTeleport(ghost.object, target.pos, target.angle, kTeleportFlags)) {
                    ghost.last_teleport = now;
                    ghost.off_since = 0;
                    ghost.still = target.pos;
                    ghost.still_since = now;
                    ++g_teleports;
                }
                continue;
            }
            float vx = 0.0f, vz = 0.0f;
            const bool fresh = age < 3.0f;
            if (fresh && rspeed > 0.5f) {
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
                const float speed = std::clamp(dist * 4.0f, 0.3f, kMaxDriveSpeed);
                vx = ex / dist * speed;
                vz = ez / dist * speed;
            }
            if (!CallDriveLikeAi(ghost.object, vx, vz)) ++g_failures;
            continue;
        }

        // Legacy fallback modes 0..4
        Vec3 current{};
        const bool is_far = !ReadVec(ghost.object + g_options.position_offset, &current) ||
                            (current.x - target.pos.x) * (current.x - target.pos.x) +
                                    (current.z - target.pos.z) * (current.z - target.pos.z) > kFarDistance * kFarDistance ||
                            target.pos.y - current.y > kStepHeight || current.y - target.pos.y > kFallDepth;
        if (is_far && now >= ghost.action_until && now - ghost.last_teleport >= g_options.teleport_interval_ms) {
            if (CallTeleport(ghost.object, target.pos, target.angle, kTeleportFlags)) {
                ghost.last_sent = target.pos;
                ghost.last_angle = target.angle;
                ghost.last_teleport = now;
                ++g_teleports;
            } else {
                g_ghosts.erase(found);
            }
        }
    }

    // Keep pooled hidden ghosts pinned 55 m below P1 so physics never drops them through the kill-plane.
    for (const Ghost& pooled : g_pool) {
        if (pooled.object && g_puppet_count < std::size(g_puppets)) {
            KeepGhostHealthy(pooled.object);
            g_puppets[g_puppet_count++] = {pooled.object, p1_pos.x, p1_pos.y + kHiddenOffset, p1_pos.z, 0.0f, 0.0f, 0, true};
        }
    }
}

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

// ---- Breakable objects (blowups) - GAME THREAD ONLY ----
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
std::map<std::string, BlowUpInfo> g_blowups;
std::map<std::string, ULONGLONG> g_remote_broken;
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

void PushOutgoingEvent(std::string ev) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_outgoing_events.size() < 128) g_outgoing_events.push_back(std::move(ev));
}

void UpdateBlowUps() {
    if (!g_world_ready) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_next_blowup_scan) return;
    g_next_blowup_scan = now + 150;
    const std::string level = LevelKey();
    if (level != g_blowup_level) {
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
                g_remote_broken.erase(remote);
            } else {
                PushOutgoingEvent("bu|" + level + "|" + key);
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

// ---- Enemies - GAME THREAD ONLY ----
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
std::map<std::uintptr_t, ULONGLONG> g_remote_killed;
unsigned g_kills_sent = 0, g_kills_applied = 0;
ULONGLONG g_next_enemy_scan = 0;

template <typename Visit>
void ForEachEnemy(Visit visit) {
    const std::uintptr_t p1 = Player(0), p2 = Player(1);
    for (int i = 0; i < 64; ++i) {
        std::uint32_t character = 0;
        if (!ReadU32(Rebase(kVaActiveCharacters) + i * 4, &character) || !character) continue;
        if (character == p1 || character == p2 || IsGhostObject(character)) continue;
        std::uint32_t vtable = 0;
        if (!ReadU32(character, &vtable) || vtable != static_cast<std::uint32_t>(Rebase(kVaCharacterVtable))) continue;
        // Skip AI partners that belong to a human player slot
        if (CallGetControllingPlayer(character) != 0) continue;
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
    Vec3 me{};
    if (level.empty() || !PlayerPos(0, &me)) return;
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
                       std::hypot(pos.x - me.x, pos.z - me.z) < 25.0f) {
                char text[160];
                std::snprintf(text, sizeof(text), "en|%s|%s|%.2f|%.2f|%.2f", level.c_str(), info.name.c_str(), pos.x, pos.y, pos.z);
                PushOutgoingEvent(text);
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
    float best_distance = 6.0f;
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

// Drains remote events queued by the network thread and executes them safely on the game thread!
void ProcessIncomingEventsOnGameThread() {
    std::vector<std::string> batch;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_incoming_events.empty()) return;
        batch.swap(g_incoming_events);
    }
    if (!g_options.ghosts || !g_world_ready) return;
    for (const std::string& payload : batch) {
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
            if (Plausible(where)) ApplyRemoteKill(parts[1], parts[2], where);
        } else if (payload.rfind("bu|", 0) == 0) {
            const std::size_t level_end = payload.find('|', 3);
            if (level_end != std::string::npos) {
                ApplyRemoteBlowUp(payload.substr(3, level_end - 3), payload.substr(level_end + 1));
            }
        }
    }
}

// Captures P1 state & diagnostics on the game thread so the network thread never races with game objects or deques.
void CaptureLocalSnapshotOnGameThread() {
    multiplayer::PlayerState snap;
    bool valid = false;
    const std::uintptr_t p1 = Player(0);
    Vec3 p1_pos{};
    const std::string level = LevelKey();
    if (g_world_ready && p1 && !level.empty() && ReadVec(p1 + g_options.position_offset, &p1_pos) && Plausible(p1_pos)) {
        valid = true;
        snap.area = "lmsh";
        snap.level = level;
        const std::string name = CharacterName(p1);
        snap.character = name.empty() ? "-" : name;
        snap.x = p1_pos.x;
        snap.y = p1_pos.y;
        snap.z = p1_pos.z;
        snap.in_world = true;
        const float yaw = static_cast<float>(ReadAngle(p1)) * kAngleToRadians;
        snap.facing_x = std::sin(yaw);
        snap.facing_z = std::cos(yaw);
        Vec3 velocity{};
        if (ReadVec(p1 + kVelocity, &velocity) && std::isfinite(velocity.x) && std::isfinite(velocity.z)) {
            snap.move_x = velocity.x;
            snap.move_z = velocity.z;
            snap.movement_mode = velocity.x * velocity.x + velocity.z * velocity.z > 0.01f ? 1 : 0;
        }
        const ULONGLONG now = GetTickCount64();
        if (!g_action_queue.empty() && (g_sent_action.seq == 0 || now - g_sent_action_at >= 120)) {
            g_sent_action = g_action_queue.front();
            g_action_queue.pop_front();
            g_sent_action_at = now;
        }
        const LocalAction a = g_sent_action;
        if (a.seq != 0 && (a.has_block || !a.has_param)) {
            char text[64];
            std::snprintf(text, sizeof(text), "lmsh:%u:%d:%d:%d:%d:%x:%x", a.seq, a.type, a.sub, a.extra,
                          a.has_block ? 1 : 0, a.d0, a.d1);
            snap.area = text;
        }
    }

    // Build thread-safe diagnostics string every ~500 ms so Worker never reads game-thread maps directly.
    static ULONGLONG next_diag = 0;
    const ULONGLONG now = GetTickCount64();
    std::string diag;
    const bool build_diag = now >= next_diag;
    if (build_diag) {
        next_diag = now + 500;
        diag = "P1=" + Hex(p1) + (valid ? " " + Pos(p1_pos) : " (menu/carregando)");
        const std::uintptr_t p2 = Player(1);
        Vec3 p2_pos{};
        diag += "; P2=" + Hex(p2) + (p2 && ReadVec(p2 + g_options.position_offset, &p2_pos) ? " " + Pos(p2_pos) : " (-)");
        diag += "; fase=" + (g_level.empty() ? std::string("?") : g_level);
        for (const auto& [peer, ghost] : g_ghosts) {
            Vec3 gp{};
            const bool has = ghost.object && ReadVec(ghost.object + g_options.position_offset, &gp);
            diag += "; fantasma " + ghost.shown + " " + Hex(ghost.object) + (has ? " " + Pos(gp) : " (ilegivel)");
        }
        diag += "; fantasmas=" + std::to_string(g_ghosts.size()) + " (pool " + std::to_string(g_pool.size()) +
                ", criados " + std::to_string(g_created) + ", falhas " + std::to_string(g_failures) +
                ", teleportes " + std::to_string(g_teleports) + ", ações " + std::to_string(g_actions) +
                ", carregados " + std::to_string(g_loads) + ", crashes-evitados " + std::to_string(g_guarded_faults) +
                ", objetos " + std::to_string(g_blowups.size()) + " quebrados env " + std::to_string(g_blowups_sent) +
                " rec " + std::to_string(g_blowups_applied) + ", inimigos env " + std::to_string(g_kills_sent) +
                " rec " + std::to_string(g_kills_applied) + ")";
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    g_local_snapshot = std::move(snap);
    g_have_local_snapshot = valid;
    if (build_diag) g_diag_snapshot = std::move(diag);
}

// ---- Hardware breakpoint (reverse engineering commands only) ----
DWORD g_game_thread = 0;
volatile LONG g_hit_count = 0;
std::uint32_t g_hit_eip[64] = {};
volatile LONG g_hit_n[64] = {};
PVOID g_veh = nullptr;
std::uint32_t g_watch_ecx = 0;
bool g_watch_exec = false;
std::uint32_t g_calls[128][5] = {};
std::uint32_t g_call_data[128][4] = {};
volatile LONG g_call_n = 0;

LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = info->ContextRecord;
    if (!(c->Dr6 & 0xF)) return EXCEPTION_CONTINUE_SEARCH;
    std::uint32_t eip = c->Eip;
    if (g_watch_exec) {
        c->EFlags |= 0x10000;
        if (g_watch_ecx && c->Ecx != g_watch_ecx) { c->Dr6 = 0; return EXCEPTION_CONTINUE_EXECUTION; }
        eip = *reinterpret_cast<std::uint32_t*>(c->Esp);
        const LONG n = InterlockedIncrement(&g_call_n) - 1;
        if (n < 128) {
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
    } else if (cmd == "load") {
        std::string name;
        in >> name;
        std::uintptr_t world = 0, def = 0;
        std::uint32_t loaded = 0, loader = 0;
        if (!p1 || !CallWorldOf(p1, &world) || !world) { DevLog("mundo inválido"); return; }
        ReadU32(world + 0x5C4, &loaded);
        ReadU32(world + 0x630, &loader);
        CallFindCharDef(name.c_str(), &def);
        const bool ok = RequestCharacterLoad(world, name.c_str());
        DevLog("load " + name + ": def=" + Hex(def) + " dono=" + Hex(world) + " +5C4=" + Hex(loaded) +
               " carregador=" + Hex(loader) + (ok ? " pedido feito" : " exceção"));
    } else if (cmd == "spawn") {
        std::string name;
        float dx = 0.1f, dy = 0.0f, dz = 0.0f;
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
    } else if (cmd == "watch") {
        g_watch_exec = false;
        std::string address;
        in >> address;
        for (int i = 0; i < 64; ++i) { g_hit_eip[i] = 0; g_hit_n[i] = 0; }
        g_hit_count = 0;
        SetWatch(static_cast<std::uint32_t>(std::stoul(address, nullptr, 16)), true);
        DevLog("watch em " + address);
    } else if (cmd == "watchx") {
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
    } else if (cmd == "pad") {
        std::string buttons;
        unsigned ms = 300;
        in >> buttons >> ms;
        runtime::multiplayer::input_bridge::InjectLocalButtons(static_cast<std::uint16_t>(std::stoul(buttons, nullptr, 16)), ms);
        DevLog("pad " + buttons);
    } else if (cmd == "skipbtn") {
        std::string buttons;
        in >> buttons;
        g_skip_button = static_cast<std::uint16_t>(std::stoul(buttons, nullptr, 16));
        DevLog("botão de pular cutscene = " + buttons);
    } else if (cmd == "actions") {
        int on = 0;
        in >> on;
        g_sync_actions = on != 0;
        DevLog(std::string("ações dos fantasmas ") + (g_sync_actions ? "ligadas" : "desligadas"));
    } else if (cmd == "ghostmode") {
        in >> g_ghost_mode;
        DevLog("modo dos fantasmas = " + std::to_string(g_ghost_mode));
    } else if (cmd == "poke") {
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
    } else {
        DevLog("comando desconhecido");
    }
}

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

void UpdateOverlay() {
    overlay::GameTick();
    Vec3 p1{};
    const std::uintptr_t player = Player(0);
    if (player && ReadVec(player + g_options.position_offset, &p1)) overlay::SetProbe(p1.x, p1.y + kTagHeight * 0.5f, p1.z);
    std::vector<overlay::Tag> tags;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& [peer, ghost] : g_ghosts) {
            if (!ghost.object || ghost.hidden) continue;
            Vec3 pos{};
            if (!ReadVec(ghost.object + g_options.position_offset, &pos)) continue;
            const auto it = g_targets.find(peer);
            overlay::Tag tag;
            tag.name = it != g_targets.end() ? it->second.name : std::string();
            tag.x = pos.x;
            tag.y = pos.y + (ghost.shown.find("Hulk") != std::string::npos || ghost.shown.find("Thing") != std::string::npos ||
                             ghost.shown.find("Juggernaut") != std::string::npos || ghost.shown.find("Kingpin") != std::string::npos
                                 ? kTagHeightBig
                                 : kTagHeight);
            tag.z = pos.z;
            tags.push_back(std::move(tag));
        }
    }
    overlay::SetTags(std::move(tags));
}

// ---- Cutscene skip (SkipCutscenes=1) - no detached thread spawning! ----
constexpr std::uintptr_t kVaCutsceneManager = 0x181D7D8, kVaCutsceneMovie = 0x14FB110;
ULONGLONG g_release_enter_at = 0;

void SendEnterKey(bool key_up) {
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg || !GetWindowThreadProcessId(fg, &pid) || pid != GetCurrentProcessId()) return;
    INPUT key = {};
    key.type = INPUT_KEYBOARD;
    key.ki.wVk = VK_RETURN;
    key.ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC));
    key.ki.dwFlags = KEYEVENTF_SCANCODE | (key_up ? KEYEVENTF_KEYUP : 0);
    SendInput(1, &key, sizeof(INPUT));
}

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

void UpdateCutsceneSkip() {
    const ULONGLONG now = GetTickCount64();
    if (g_release_enter_at && now >= g_release_enter_at) {
        g_release_enter_at = 0;
        SendEnterKey(true);
    }

    static std::uintptr_t seen = 0;
    static ULONGLONG seen_at = 0, last_press = 0;
    static unsigned presses = 0;
    std::uintptr_t id = 0;
    const bool playing = CutscenePlaying(&id);
    if (!playing) {
        if (seen && g_log) g_log("Cutscene terminou (" + std::to_string(presses) + " toque(s) de pular).");
        seen = 0;
        return;
    }
    if (!seen) {
        seen = id;
        seen_at = now;
        presses = 0;
        if (g_log) g_log("Cutscene começou (" + Hex(id) + ")" + (g_skip_cutscenes ? "; pulando." : "."));
        return;
    }
    if (!g_skip_cutscenes || presses >= 8 || now - seen_at < 800 || now - last_press < 500) return;
    std::uint32_t manager = 0;
    if (ReadU32(Rebase(kVaCutsceneManager), &manager) && manager) {
        std::uint32_t word = 0;
        if (ReadU32(manager + 0xD0, &word) && (word & 0xFF) == 0) WriteU32(manager + 0xD0, (word & 0xFFFFFF00u) | 1u);
    }
    ++presses;
    last_press = now;
    if (presses % 2 == 1) {
        runtime::multiplayer::input_bridge::InjectLocalButtons(g_skip_button.load(), 150);
    } else {
        runtime::multiplayer::input_bridge::InjectLocalButtons(0x1000 /* XINPUT_GAMEPAD_A */, 150);
        SendEnterKey(false);
        g_release_enter_at = now + 120;
    }
}

void GameThreadTickImpl() {
    if (!g_ready) return;
    g_game_thread = GetCurrentThreadId();
    PollCommands();
    overlay::Stage("cutscene");
    UpdateCutsceneSkip();
    overlay::Stage("fantasmas");
    if (g_options.ghosts) UpdateGhosts();
    overlay::Stage("eventos-remotos");
    ProcessIncomingEventsOnGameThread();
    overlay::Stage("objetos");
    if (g_options.ghosts) UpdateBlowUps();
    overlay::Stage("inimigos");
    if (g_options.ghosts) UpdateEnemies();
    overlay::Stage("captura-local");
    CaptureLocalSnapshotOnGameThread();
    overlay::Stage("nomes");
    UpdateOverlay();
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
    if (g_log) g_log("Adaptador Marvel ativo: base " + Hex(g_base) + ", PlayerManager +01599B98, posição +" +
                     Hex(g_options.position_offset));
    return true;
}

multiplayer::GameAdapter MakeAdapter() {
    multiplayer::GameAdapter adapter;
    if (!g_ready) return adapter;

    // Thread-safe: reads snapshot produced on the game thread.
    adapter.capture_local = [](multiplayer::PlayerState& state) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_have_local_snapshot) return false;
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
        if (target.level != remote.state.level) {
            target.samples.clear();
        }
        target.pos = {remote.state.x, remote.state.y, remote.state.z};
        const float yaw = std::atan2(remote.state.facing_x, remote.state.facing_z);
        {
            unsigned seq = 0;
            int type = -1, sub = -1, extra = 0, block = 0;
            unsigned d0 = 0, d1 = 0;
            if (sscanf_s(remote.state.area.c_str(), "lmsh:%u:%d:%d:%d:%d:%x:%x", &seq, &type, &sub, &extra, &block, &d0,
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
                if (target.has_clock && step <= 0 && step > -10000) return;
                if (!target.has_clock || step >= 10000 || step <= -10000) {
                    target.has_clock = true;
                    target.sender_ms = sent;
                    target.clock_offset = arrival - target.sender_ms;
                    target.samples.clear();
                } else {
                    target.sender_ms += step;
                }
                target.last_sent = sent;
                const double offset = arrival - target.sender_ms;
                target.clock_offset = std::min(offset, target.clock_offset + 0.05);
                t = target.sender_ms + target.clock_offset;
            } else {
                target.has_clock = false;
            }
            auto& samples = target.samples;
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

    // Thread-safe: swaps outgoing event queue under g_mutex.
    adapter.capture_events = []() {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::vector<std::string> events;
        events.swap(g_outgoing_events);
        return events;
    };

    // Thread-safe: queues incoming remote events for execution on the game thread instead of calling engine methods from Worker!
    adapter.apply_remote_event = [](int, const std::string& payload) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_incoming_events.size() < 256) g_incoming_events.push_back(payload);
    };

    adapter.remove_remote = [](int peer) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_targets.erase(peer);
    };
    return adapter;
}

std::string Diagnostics() {
    if (!g_ready) return "adaptador desligado";
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_diag_snapshot;
}

} // namespace runtime::marvel
