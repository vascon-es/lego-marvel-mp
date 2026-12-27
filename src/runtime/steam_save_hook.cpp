#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include "runtime/steam_save_hook.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

namespace runtime::steam_save {
namespace {

using SteamRemoteStorageFn = void*(__cdecl*)();

// ISteamRemoteStorage vtable methods used by LEGOMARVEL.exe (verified at VA 0x6D3F50..0x6D46D0):
//   [0]  +0x00: bool FileWrite(const char* file, const void* data, int32 size)
//   [1]  +0x04: int32 FileRead(const char* file, void* data, int32 size)
//   [3]  +0x0C: bool FileDelete(const char* file)
//   [6]  +0x18: bool FileExists(const char* file)
//   [8]  +0x20: int32 GetFileSize(const char* file)
//   [9]  +0x24: int64 GetFileTimestamp(const char* file)
//   [11] +0x2C: int32 GetFileCount()
//   [12] +0x30: const char* GetFileNameAndSize(int index, int32* out_size)
using FileWriteFn = bool(__thiscall*)(void*, const char*, const void*, std::int32_t);
using FileReadFn = std::int32_t(__thiscall*)(void*, const char*, void*, std::int32_t);
using FileDeleteFn = bool(__thiscall*)(void*, const char*);
using FileExistsFn = bool(__thiscall*)(void*, const char*);
using GetFileSizeFn = std::int32_t(__thiscall*)(void*, const char*);
using GetFileTimestampFn = std::int64_t(__thiscall*)(void*, const char*);
using GetFileCountFn = std::int32_t(__thiscall*)(void*);
using GetFileNameAndSizeFn = const char*(__thiscall*)(void*, int, std::int32_t*);

constexpr int kIdxFileWrite = 0;
constexpr int kIdxFileRead = 1;
constexpr int kIdxFileDelete = 3;
constexpr int kIdxFileExists = 6;
constexpr int kIdxGetFileSize = 8;
constexpr int kIdxGetFileTimestamp = 9;
constexpr int kIdxGetFileCount = 11;
constexpr int kIdxGetFileNameAndSize = 12;
constexpr int kVtableSlots = 64;

SteamRemoteStorageFn g_orig_get_storage = nullptr;
void* volatile g_real_storage = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_install_logged{false};

struct VirtualFile {
    std::string data;
    std::int64_t timestamp = 0;
};

struct EnumEntry {
    const char* name = "";
    std::int32_t size = 0;
};

std::mutex g_mutex;
LogFn g_log;
bool g_virtual_active = false;
bool g_virtual_read = false;   // the game read the host's save file since it was last set
bool g_virtual_in_use = false; // the game read a host's save in this process (it may be playing on it)
bool g_banner = false;         // arrived while the game was running: show "go back to the title screen" until read
std::string g_virtual_room;
std::map<std::string, VirtualFile> g_virtual_files; // full cloud path ("savedgames/slot1/...") -> content
std::vector<EnumEntry> g_enum_snapshot;

// A host's save that arrives while the game is running waits here until the game looks at its saves again (lists them
// on the title screen, or opens one). Until then the game is still in the world it had: its autosaves go where that
// world came from (the player's real save, or the previous host's in memory), never over the save that just arrived.
// The game never lists the files to write one, but it reads the file back right after writing it.
bool g_waiting = false;      // the game has not looked at the saves since the host's save was set
bool g_old_virtual = false;  // while waiting: the world in use is a previous host's (g_old_files), not the real save
std::map<std::string, VirtualFile> g_old_files;
std::string g_last_write;    // while waiting: last file written, and when (the read-back still belongs to the old world)
ULONGLONG g_last_write_at = 0;
constexpr ULONGLONG kReadBackMs = 2000;
std::deque<std::string> g_interned_names;
std::set<std::string> g_interned_lookup;

// Cached copy of the player's latest real autosave written through ISteamRemoteStorage while not virtual.
std::string g_cached_real_rel;
std::string g_cached_real_data;
std::int64_t g_cached_real_time = 0;

void LogMsg(const std::string& msg) {
    LogFn fn;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        fn = g_log;
    }
    if (fn) fn(msg);
}

// What the game did with its saves, logged once per kind and file (the log shows when it reads them and from where).
std::set<std::string> g_logged; // under g_log_once_mutex
std::mutex g_log_once_mutex;
void LogOnce(const std::string& key, const std::string& msg) {
    {
        std::lock_guard<std::mutex> lock(g_log_once_mutex);
        if (g_logged.size() > 200 || !g_logged.insert(key).second) return;
    }
    LogMsg(msg);
}
void ResetLogOnce() {
    std::lock_guard<std::mutex> lock(g_log_once_mutex);
    g_logged.clear();
}

std::string NormalizeCloudPath(const char* raw) {
    if (!raw) return {};
    std::string out;
    for (const char* p = raw; *p; ++p) {
        char c = *p;
        if (c == '\\') {
            if (!out.empty() && out.back() == '/') continue;
            c = '/';
        } else {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        out.push_back(c);
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    return out;
}

bool IsSavedGamesPath(const std::string& norm) {
    return norm.rfind("savedgames/", 0) == 0 || norm == "savedgames";
}

bool IsSaveDataFile(const std::string& norm) {
    constexpr char kExt[] = ".legomarvelsuperheroessavegamedata";
    constexpr std::size_t kExtLen = sizeof(kExt) - 1;
    return IsSavedGamesPath(norm) && norm.size() > kExtLen &&
           norm.compare(norm.size() - kExtLen, kExtLen, kExt) == 0;
}

const char* InternNameLocked(const std::string& name) {
    auto it = g_interned_lookup.find(name);
    if (it != g_interned_lookup.end()) return it->c_str();
    g_interned_names.push_back(name);
    const auto inserted = g_interned_lookup.insert(g_interned_names.back());
    return inserted.first->c_str();
}

void StopWaitingLocked() {
    g_waiting = false;
    g_old_virtual = false;
    g_old_files.clear();
    g_last_write.clear();
}

// Which files answer a question about a save (read, exists, size, time): a virtual set, or nullptr = the real storage.
std::map<std::string, VirtualFile>* FilesToReadLocked(const std::string& norm) {
    if (!g_virtual_active || !IsSavedGamesPath(norm)) return nullptr;
    if (g_waiting) {
        if (norm == g_last_write && GetTickCount64() - g_last_write_at < kReadBackMs)
            return g_old_virtual ? &g_old_files : nullptr;
        StopWaitingLocked(); // the game is opening a save: from now on it sees the host's
    }
    return &g_virtual_files;
}

// Where a write (or delete) goes: a virtual set, or nullptr = the real storage.
std::map<std::string, VirtualFile>* FilesToWriteLocked(const std::string& norm) {
    if (!g_virtual_active || !IsSavedGamesPath(norm)) return nullptr;
    if (!g_waiting) return &g_virtual_files;
    return g_old_virtual ? &g_old_files : nullptr;
}

template <typename Fn>
Fn RealMethod(void* real, int slot) {
    void** vt = *reinterpret_cast<void***>(real);
    return reinterpret_cast<Fn>(vt[slot]);
}

bool __fastcall HookFileWrite(void*, void*, const char* pchFile, const void* pvData, std::int32_t cubData) {
    void* real = g_real_storage;
    if (!real) return false;
    const std::string norm = NormalizeCloudPath(pchFile);
    bool wrote_virtual = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_waiting && IsSavedGamesPath(norm)) {
            g_last_write = norm;
            g_last_write_at = GetTickCount64();
        }
        if (auto* files = FilesToWriteLocked(norm)) {
            if (!pvData || cubData < 0 || cubData > 16 * 1024 * 1024) return false;
            VirtualFile& vf = (*files)[norm];
            vf.data.assign(static_cast<const char*>(pvData), static_cast<std::size_t>(cubData));
            vf.timestamp = static_cast<std::int64_t>(std::time(nullptr));
            g_enum_snapshot.clear();
            wrote_virtual = true;
        }
    }
    if (wrote_virtual) {
        LogOnce("w:" + norm, "Jogo salvou " + norm + " no save do host (fica na memória; seu save real não muda).");
        return true;
    }
    const bool ok = RealMethod<FileWriteFn>(real, kIdxFileWrite)(real, pchFile, pvData, cubData);
    if (ok && pvData && cubData > 0 && cubData < 8 * 1024 * 1024 && IsSaveDataFile(norm)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_cached_real_rel = norm.substr(sizeof("savedgames/") - 1);
        g_cached_real_data.assign(static_cast<const char*>(pvData), static_cast<std::size_t>(cubData));
        g_cached_real_time = static_cast<std::int64_t>(std::time(nullptr));
        if (g_waiting && norm == g_last_write) g_last_write_at = GetTickCount64(); // Steam may have taken a while
    }
    return ok;
}

std::int32_t __fastcall HookFileRead(void*, void*, const char* pchFile, void* pvData, std::int32_t cubDataToRead) {
    void* real = g_real_storage;
    if (!real) return 0;
    const std::string norm = NormalizeCloudPath(pchFile);
    bool read_virtual = false;
    std::int32_t got = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (auto* files = FilesToReadLocked(norm)) {
            if (!pvData || cubDataToRead <= 0) return 0;
            const auto it = files->find(norm);
            std::size_t n = 0;
            if (it != files->end()) {
                n = std::min<std::size_t>(static_cast<std::size_t>(cubDataToRead), it->second.data.size());
                if (n > 0) std::memcpy(pvData, it->second.data.data(), n);
            }
            read_virtual = true;
            got = static_cast<std::int32_t>(n);
            if (n > 0 && IsSaveDataFile(norm) && files == &g_virtual_files) {
                g_virtual_read = true;
                g_virtual_in_use = true;
                g_banner = false;
            }
        }
    }
    if (read_virtual) {
        LogOnce("r:" + norm, "Jogo leu " + norm + " do SAVE DO HOST (" + std::to_string(got) + " bytes).");
        return got;
    }
    got = RealMethod<FileReadFn>(real, kIdxFileRead)(real, pchFile, pvData, cubDataToRead);
    if (IsSavedGamesPath(norm)) LogOnce("R:" + norm, "Jogo leu " + norm + " do seu próprio save (" + std::to_string(got) + " bytes).");
    return got;
}

bool __fastcall HookFileDelete(void*, void*, const char* pchFile) {
    void* real = g_real_storage;
    if (!real) return false;
    const std::string norm = NormalizeCloudPath(pchFile);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (auto* files = FilesToWriteLocked(norm)) return files->erase(norm) > 0;
    }
    return RealMethod<FileDeleteFn>(real, kIdxFileDelete)(real, pchFile);
}

bool __fastcall HookFileExists(void*, void*, const char* pchFile) {
    void* real = g_real_storage;
    if (!real) return false;
    const std::string norm = NormalizeCloudPath(pchFile);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (const auto* files = FilesToReadLocked(norm)) return files->find(norm) != files->end();
    }
    return RealMethod<FileExistsFn>(real, kIdxFileExists)(real, pchFile);
}

std::int32_t __fastcall HookGetFileSize(void*, void*, const char* pchFile) {
    void* real = g_real_storage;
    if (!real) return 0;
    const std::string norm = NormalizeCloudPath(pchFile);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (const auto* files = FilesToReadLocked(norm)) {
            const auto it = files->find(norm);
            return it == files->end() ? 0 : static_cast<std::int32_t>(it->second.data.size());
        }
    }
    return RealMethod<GetFileSizeFn>(real, kIdxGetFileSize)(real, pchFile);
}

std::int64_t __fastcall HookGetFileTimestamp(void*, void*, const char* pchFile) {
    void* real = g_real_storage;
    if (!real) return 0;
    const std::string norm = NormalizeCloudPath(pchFile);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (const auto* files = FilesToReadLocked(norm)) {
            const auto it = files->find(norm);
            return it == files->end() ? 0 : it->second.timestamp;
        }
    }
    return RealMethod<GetFileTimestampFn>(real, kIdxGetFileTimestamp)(real, pchFile);
}

void RebuildEnumSnapshotLocked(void* real) {
    g_enum_snapshot.clear();
    const std::int32_t real_count = RealMethod<GetFileCountFn>(real, kIdxGetFileCount)(real);
    auto get_name = RealMethod<GetFileNameAndSizeFn>(real, kIdxGetFileNameAndSize);
    for (std::int32_t i = 0; i < real_count; ++i) {
        std::int32_t sz = 0;
        const char* raw_name = get_name(real, i, &sz);
        if (!raw_name) continue;
        const std::string norm = NormalizeCloudPath(raw_name);
        if (IsSavedGamesPath(norm)) continue; // replaced by virtual host save
        g_enum_snapshot.push_back({InternNameLocked(raw_name), sz});
    }
    for (const auto& [path, vf] : g_virtual_files) {
        g_enum_snapshot.push_back({InternNameLocked(path), static_cast<std::int32_t>(vf.data.size())});
    }
}

std::int32_t __fastcall HookGetFileCount(void*, void*) {
    void* real = g_real_storage;
    if (!real) return 0;
    std::int32_t count = 0;
    bool virtual_list = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_virtual_active) {
            StopWaitingLocked(); // the title screen shows the host's save from here on
            RebuildEnumSnapshotLocked(real);
            count = static_cast<std::int32_t>(g_enum_snapshot.size());
            virtual_list = true;
        }
    }
    if (virtual_list) {
        LogOnce("c:v", "Jogo listou os saves: mostrando o save do host no Slot 1.");
        return count;
    }
    count = RealMethod<GetFileCountFn>(real, kIdxGetFileCount)(real);
    LogOnce("c:r", "Jogo listou os saves: " + std::to_string(count) + " arquivo(s) do seu próprio save.");
    return count;
}

const char* __fastcall HookGetFileNameAndSize(void*, void*, int iFile, std::int32_t* pnFileSizeInBytes) {
    void* real = g_real_storage;
    if (!real) {
        if (pnFileSizeInBytes) *pnFileSizeInBytes = 0;
        return "";
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_virtual_active) {
            StopWaitingLocked();
            if (g_enum_snapshot.empty()) RebuildEnumSnapshotLocked(real);
            if (iFile < 0 || iFile >= static_cast<int>(g_enum_snapshot.size())) {
                if (pnFileSizeInBytes) *pnFileSizeInBytes = 0;
                return "";
            }
            if (pnFileSizeInBytes) *pnFileSizeInBytes = g_enum_snapshot[iFile].size;
            return g_enum_snapshot[iFile].name;
        }
    }
    return RealMethod<GetFileNameAndSizeFn>(real, kIdxGetFileNameAndSize)(real, iFile, pnFileSizeInBytes);
}

void* g_proxy_vtable[kVtableSlots] = {};
struct ProxyObject {
    void** vtable = g_proxy_vtable;
} g_proxy_object;
std::once_flag g_vtable_once;

void InitProxyVtable() {
    auto* thunks = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, kVtableSlots * 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    for (int i = 0; i < kVtableSlots; ++i) {
        std::uint8_t* p = thunks + i * 16;
        // mov ecx, dword ptr [&g_real_storage]  (8B 0D <addr32>)
        *p++ = 0x8B; *p++ = 0x0D;
        *reinterpret_cast<std::uint32_t*>(p) = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&g_real_storage));
        p += 4;
        // mov eax, dword ptr [ecx]              (8B 01)
        *p++ = 0x8B; *p++ = 0x01;
        // jmp dword ptr [eax + i * 4]           (FF A0 <disp32>)
        *p++ = 0xFF; *p++ = 0xA0;
        *reinterpret_cast<std::uint32_t*>(p) = static_cast<std::uint32_t>(i * 4);
        g_proxy_vtable[i] = thunks + i * 16;
    }
    FlushInstructionCache(GetCurrentProcess(), thunks, kVtableSlots * 16);
    g_proxy_vtable[kIdxFileWrite] = reinterpret_cast<void*>(&HookFileWrite);
    g_proxy_vtable[kIdxFileRead] = reinterpret_cast<void*>(&HookFileRead);
    g_proxy_vtable[kIdxFileDelete] = reinterpret_cast<void*>(&HookFileDelete);
    g_proxy_vtable[kIdxFileExists] = reinterpret_cast<void*>(&HookFileExists);
    g_proxy_vtable[kIdxGetFileSize] = reinterpret_cast<void*>(&HookGetFileSize);
    g_proxy_vtable[kIdxGetFileTimestamp] = reinterpret_cast<void*>(&HookGetFileTimestamp);
    g_proxy_vtable[kIdxGetFileCount] = reinterpret_cast<void*>(&HookGetFileCount);
    g_proxy_vtable[kIdxGetFileNameAndSize] = reinterpret_cast<void*>(&HookGetFileNameAndSize);
}

void* __cdecl HookSteamRemoteStorage() {
    void* real = g_orig_get_storage ? g_orig_get_storage() : nullptr;
    if (!real) return nullptr;
    g_real_storage = real;
    std::call_once(g_vtable_once, InitProxyVtable);
    return &g_proxy_object;
}

bool PatchIatSlot(IMAGE_THUNK_DATA32* slot, void* replacement) {
    DWORD old_protect = 0;
    if (!VirtualProtect(&slot->u1.Function, sizeof(slot->u1.Function), PAGE_READWRITE, &old_protect)) return false;
    slot->u1.Function = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(replacement));
    VirtualProtect(&slot->u1.Function, sizeof(slot->u1.Function), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), &slot->u1.Function, sizeof(slot->u1.Function));
    return true;
}

} // namespace

bool Install(LogFn log_fn) {
    const bool log = static_cast<bool>(log_fn);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (log) g_log = std::move(log_fn);
    }
    if (g_installed.load()) {
        if (log && !g_install_logged.exchange(true))
            LogMsg(g_orig_get_storage ? "Gancho do save da Steam ativo (o save do host fica só na memória)."
                                      : "Gancho do save da Steam já estava ativo.");
        return true;
    }

    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386) return false;
    const auto& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!imports.VirtualAddress || !imports.Size) return false;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
    IMAGE_THUNK_DATA32* target_slot = nullptr;
    for (; desc->Name; ++desc) {
        const char* dll = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dll, "steam_api.dll") != 0) continue;
        auto* lookup = reinterpret_cast<IMAGE_THUNK_DATA32*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + desc->FirstThunk);
        for (; lookup->u1.AddressOfData; ++lookup, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL32(lookup->u1.Ordinal)) continue;
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + lookup->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), "SteamRemoteStorage") == 0) {
                target_slot = iat;
                break;
            }
        }
        if (target_slot) break;
    }

    if (!target_slot) {
        LogMsg("Gancho do save da Steam NÃO instalado: SteamRemoteStorage não encontrado nas importações.");
        return false;
    }
    const auto current = reinterpret_cast<void*>(static_cast<std::uintptr_t>(target_slot->u1.Function));
    if (current == reinterpret_cast<void*>(&HookSteamRemoteStorage)) {
        g_installed = true;
        return true;
    }
    g_orig_get_storage = reinterpret_cast<SteamRemoteStorageFn>(current);
    if (!PatchIatSlot(target_slot, reinterpret_cast<void*>(&HookSteamRemoteStorage))) {
        g_orig_get_storage = nullptr;
        return false;
    }
    g_installed = true;
    if (log) {
        g_install_logged = true;
        LogMsg("Gancho do save da Steam ativo (o save do host fica só na memória).");
    }
    return true;
}

void SetVirtualHostSave(const std::string& room, const std::string& relative_path, const std::string& data, bool announce) {
    if (data.empty()) return;
    // Always Slot 1 under the name the game uses for its save file, whatever slot the host played in, so
    // "Continue" and "Load Game -> Slot 1" open it. (relative_path is only shown in the log.)
    const std::string filename = "game1.legomarvelsuperheroessavegamedata";
    const std::string target_path = "savedgames/slot1/" + filename;
    const std::int64_t now_ts = static_cast<std::int64_t>(std::time(nullptr));

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Still waiting from the save before this one: the world in use has not changed.
        if (!g_waiting) {
            g_old_virtual = g_virtual_active; // the game already saw (or plays on) a host's save: never the real one
            g_old_files.clear();
            if (g_old_virtual) g_old_files.swap(g_virtual_files);
            g_last_write.clear();
            g_waiting = true;
        }
        g_virtual_files.clear();
        g_virtual_files[target_path] = VirtualFile{data, now_ts};
        g_enum_snapshot.clear();
        g_virtual_room = room;
        g_virtual_active = true;
        g_virtual_read = false;
        g_banner = announce;
    }
    ResetLogOnce();
    LogMsg("Save do host ativado na memória para a sala " + room + " (" + std::to_string(data.size() / 1024) +
           " KB, enviado como " + relative_path + ", aparece como " + target_path +
           "). Seus saves reais não são alterados.");
}

void ClearVirtualHostSave() {
    bool was_active = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        was_active = g_virtual_active;
        g_virtual_active = false;
        g_virtual_read = false;
        g_banner = false;
        g_virtual_room.clear();
        g_virtual_files.clear();
        g_enum_snapshot.clear();
        StopWaitingLocked();
    }
    if (was_active) {
        ResetLogOnce();
        LogMsg("Save do host desligado; o jogo volta a usar o seu próprio save.");
    }
}

bool GetVirtualSave(std::string* out_relative, std::string* out_data) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_virtual_active) return false;
    for (const auto& [path, vf] : g_virtual_files) {
        if (!IsSaveDataFile(path) || vf.data.empty()) continue;
        if (out_relative) *out_relative = path.substr(sizeof("savedgames/") - 1);
        if (out_data) *out_data = vf.data;
        return true;
    }
    return false;
}

bool VirtualSaveInUse() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_virtual_active && g_virtual_in_use;
}

bool VirtualSaveReadSinceSet() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_virtual_active && g_virtual_read;
}

bool HostSaveBannerPending() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_virtual_active && g_banner;
}

bool IsVirtualHostSaveActive() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_virtual_active;
}

std::string ActiveHostSaveRoom() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_virtual_active ? g_virtual_room : std::string{};
}

bool ReadRealNewestSave(std::string* out_relative, std::string* out_data, std::string* out_key) {
    if (!out_relative || !out_data) return false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_cached_real_data.empty() && !g_cached_real_rel.empty()) {
            *out_relative = g_cached_real_rel;
            *out_data = g_cached_real_data;
            if (out_key) {
                char key[128];
                std::snprintf(key, sizeof(key), "%s|%lld|%zu", g_cached_real_rel.c_str(),
                              static_cast<long long>(g_cached_real_time), g_cached_real_data.size());
                *out_key = key;
            }
            return true;
        }
    }
    void* real = g_real_storage;
    if (!real) return false;

    const std::int32_t count = RealMethod<GetFileCountFn>(real, kIdxGetFileCount)(real);
    auto get_name = RealMethod<GetFileNameAndSizeFn>(real, kIdxGetFileNameAndSize);
    auto get_ts = RealMethod<GetFileTimestampFn>(real, kIdxGetFileTimestamp);
    auto read_fn = RealMethod<FileReadFn>(real, kIdxFileRead);

    std::string best_raw;
    std::string best_norm;
    std::int32_t best_size = 0;
    std::int64_t best_ts = -1;

    for (std::int32_t i = 0; i < count; ++i) {
        std::int32_t sz = 0;
        const char* raw_name = get_name(real, i, &sz);
        if (!raw_name || sz <= 0 || sz >= 8 * 1024 * 1024) continue;
        const std::string norm = NormalizeCloudPath(raw_name);
        if (!IsSaveDataFile(norm)) continue;
        const std::int64_t ts = get_ts(real, raw_name);
        if (best_raw.empty() || ts > best_ts) {
            best_raw = raw_name;
            best_norm = norm;
            best_size = sz;
            best_ts = ts;
        }
    }
    if (best_raw.empty()) return false;

    std::string buf(static_cast<std::size_t>(best_size), '\0');
    const std::int32_t got = read_fn(real, best_raw.c_str(), buf.data(), best_size);
    if (got != best_size) return false;

    *out_relative = best_norm.substr(sizeof("savedgames/") - 1);
    *out_data = std::move(buf);
    if (out_key) {
        char key[128];
        std::snprintf(key, sizeof(key), "%s|%lld|%d", out_relative->c_str(), static_cast<long long>(best_ts), best_size);
        *out_key = key;
    }
    return true;
}

} // namespace runtime::steam_save
