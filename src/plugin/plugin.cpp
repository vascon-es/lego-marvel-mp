#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <Lmcons.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>

#include "runtime/frame_hook.h"
#include "runtime/input_bridge.h"
#include "runtime/marvel_adapter.h"
#include "runtime/mp_net.h"
#include "runtime/multiplayer.h"
#include "runtime/overlay.h"
#include "runtime/save_files.h"
#include "runtime/steam_save_hook.h"

namespace {
HMODULE g_module = nullptr;
std::atomic<bool> g_running{true};

std::string Utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (count <= 1) return {};
    std::string result(static_cast<std::size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, result.data(), count, nullptr, nullptr);
    result.resize(static_cast<std::size_t>(count - 1));
    return result;
}

std::wstring AdjacentPath(const wchar_t* filename) {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(g_module, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return {};
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return {};
    slash[1] = L'\0';
    std::wstring result(path);
    result += filename;
    return result;
}

std::mutex g_log_mutex;
HANDLE g_log_handle = INVALID_HANDLE_VALUE;

void Log(const std::string& line) {
    OutputDebugStringA(("[MarvelMP] " + line + "\n").c_str());
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_handle == INVALID_HANDLE_VALUE) {
        const std::wstring path = AdjacentPath(L"marvel_mp.log");
        if (path.empty()) return;
        g_log_handle = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_log_handle == INVALID_HANDLE_VALUE) return;
    }
    const std::string text = line + "\r\n";
    DWORD written = 0;
    WriteFile(g_log_handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

void FlushLog() {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_handle != INVALID_HANDLE_VALUE) FlushFileBuffers(g_log_handle);
}

std::wstring ReadSetting(const wchar_t* ini, const wchar_t* key, const wchar_t* fallback, DWORD max = 512) {
    std::wstring value(max, L'\0');
    const DWORD length = GetPrivateProfileStringW(L"Multiplayer", key, fallback, value.data(), max, ini);
    value.resize(length);
    return value;
}

std::mutex g_apply_mutex;
bool g_apply_pending = false;
std::string g_apply_room, g_apply_name, g_apply_password;
void OnMenuApply(const std::string& room, const std::string& name, const std::string& password) {
    std::lock_guard<std::mutex> lock(g_apply_mutex);
    g_apply_room = room;
    g_apply_name = name;
    g_apply_password = password;
    g_apply_pending = true;
}

std::wstring Wide8(const std::string& text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

void OnAbort(int) {
    std::string trace;
    void* frames[32]{};
    const USHORT n = CaptureStackBackTrace(0, 32, frames, nullptr);
    char buf[48];
    for (USHORT i = 0; i < n; ++i) {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(frames[i]), &module);
        wchar_t name[MAX_PATH]{};
        GetModuleFileNameW(module, name, MAX_PATH);
        const wchar_t* base = wcsrchr(name, L'\\');
        std::snprintf(buf, sizeof(buf), " %ls+%X", base ? base + 1 : name,
                      static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(frames[i]) - reinterpret_cast<std::uintptr_t>(module)));
        trace += buf;
    }
    Log(std::string("O mod ia abortar o jogo (etapa: ") + runtime::overlay::LastStage() + ", thread " +
        std::to_string(GetCurrentThreadId()) + "). Pilha:" + trace);
    FlushLog();
}
void OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    Log(std::string("Parâmetro inválido evitado (etapa: ") + runtime::overlay::LastStage() + ").");
}
void LogLine(const std::string& line) { Log(line); }

std::string ModuleOffset(const void* address) {
    HMODULE module = nullptr;
    char buf[MAX_PATH + 32];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &module) || !module) {
        std::snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(address)));
        return buf;
    }
    wchar_t name[MAX_PATH]{};
    GetModuleFileNameW(module, name, MAX_PATH);
    const wchar_t* base = wcsrchr(name, L'\\');
    std::snprintf(buf, sizeof(buf), "%ls+%X", base ? base + 1 : name,
                  static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module)));
    return buf;
}
LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;
std::atomic<bool> g_crash_logged{false};
LONG WINAPI OnCrash(EXCEPTION_POINTERS* info) {
    if (!g_crash_logged.exchange(true) && info && info->ExceptionRecord) {
        const EXCEPTION_RECORD* r = info->ExceptionRecord;
        char head[256];
        std::snprintf(head, sizeof(head), "CRASH: erro %08X em %s", static_cast<unsigned>(r->ExceptionCode),
                      ModuleOffset(r->ExceptionAddress).c_str());
        std::string line = head;
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
            std::snprintf(head, sizeof(head), " (%s no endereço %08X)", r->ExceptionInformation[0] == 1 ? "escrita" : "leitura",
                          static_cast<unsigned>(r->ExceptionInformation[1]));
            line += head;
        }
        if (info->ContextRecord) {
            const CONTEXT* c = info->ContextRecord;
            std::snprintf(head, sizeof(head), "; eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X",
                          static_cast<unsigned>(c->Eax), static_cast<unsigned>(c->Ebx), static_cast<unsigned>(c->Ecx),
                          static_cast<unsigned>(c->Edx), static_cast<unsigned>(c->Esi), static_cast<unsigned>(c->Edi),
                          static_cast<unsigned>(c->Ebp), static_cast<unsigned>(c->Esp));
            line += head;
            std::string trace;
            const auto* stack = reinterpret_cast<const std::uintptr_t*>(c->Esp);
            int found = 0;
            for (int i = 0; i < 256 && found < 12; ++i) {
                std::uintptr_t value = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), stack + i, &value, sizeof(value), nullptr)) break;
                MEMORY_BASIC_INFORMATION mbi{};
                if (!value || !VirtualQuery(reinterpret_cast<void*>(value), &mbi, sizeof(mbi)) ||
                    !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) continue;
                trace += " " + ModuleOffset(reinterpret_cast<void*>(value));
                ++found;
            }
            line += "; pilha:" + trace;
        }
        Log(line + "; etapa do mod: " + runtime::overlay::LastStage() + ", thread " + std::to_string(GetCurrentThreadId()));
        FlushLog();
    }
    return g_previous_filter ? g_previous_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}
void InstallCrashLog() {
    const LPTOP_LEVEL_EXCEPTION_FILTER previous = SetUnhandledExceptionFilter(OnCrash);
    if (previous != OnCrash) g_previous_filter = previous;
}

DWORD WorkerImpl();
DWORD WINAPI Worker(void*) {
    std::signal(SIGABRT, OnAbort);
    _set_invalid_parameter_handler(OnInvalidParameter);
    InstallCrashLog();
    runtime::overlay::SetLog(&LogLine);
    try {
        return WorkerImpl();
    } catch (const std::exception& e) {
        Log(std::string("Erro na thread da rede: ") + e.what());
    } catch (...) {
        Log("Erro na thread da rede.");
    }
    return 9;
}

DWORD WorkerImpl() {
    const std::wstring ini = AdjacentPath(L"marvel_mp.ini");
    if (ini.empty()) {
        Log("Não foi possível localizar a pasta da DLL.");
        return 1;
    }
    const std::wstring saves_dir = AdjacentPath(L"saves");

    // Install the SteamRemoteStorage IAT hook first so any pre-fetched host save is ready before the title screen.
    runtime::steam_save::Install(Log);

    wchar_t username[UNLEN + 1]{};
    DWORD username_length = UNLEN + 1;
    if (!GetUserNameW(username, &username_length)) wcscpy_s(username, L"Jogador");

    const std::string server = Utf8(ReadSetting(ini.c_str(), L"Server", L"wss://lego-marvel-mp-server.onrender.com"));
    const std::string room = Utf8(ReadSetting(ini.c_str(), L"Room", L"MARVEL"));
    const std::string name = Utf8(ReadSetting(ini.c_str(), L"Name", username, 128));
    const std::string password = Utf8(ReadSetting(ini.c_str(), L"Password", L"", 256));
    const bool use_host_save = GetPrivateProfileIntW(L"Multiplayer", L"UseHostSave", 1, ini.c_str()) != 0;
    const std::wstring role_setting = ReadSetting(ini.c_str(), L"Role", L"join", 32);
    const bool join_role = _wcsicmp(role_setting.c_str(), L"host") != 0;

    runtime::mp_net::ConfigureSaveSync(use_host_save, join_role, saves_dir);
    if (use_host_save && join_role) {
        std::string pre_rel, pre_data;
        if (savefiles::ReadPendingHostSave(saves_dir, room, &pre_rel, &pre_data) && !pre_data.empty()) {
            runtime::steam_save::SetVirtualHostSave(room, pre_rel, pre_data);
        }
    }

    Log("Iniciando multiplayer; sala=" + room + ", papel=" + (join_role ? "join" : "host") + ", servidor=" + server);
    {
        std::string error;
        if (runtime::overlay::Install(&error)) Log("Menu F1 e nomes dos jogadores ativos." + (error.empty() ? std::string() : " (" + error + ")"));
        else Log("Menu F1 não instalado: " + error);
        runtime::overlay::SetApplyCallback(&OnMenuApply);
    }

    runtime::marvel::Options options;
    const std::wstring table = ReadSetting(ini.c_str(), L"PlayerTableRva", L"");
    if (!table.empty()) options.player_table_rva = static_cast<unsigned>(wcstoul(table.c_str(), nullptr, 16));
    const std::wstring offset = ReadSetting(ini.c_str(), L"PositionOffset", L"");
    if (!offset.empty()) options.position_offset = static_cast<unsigned>(wcstoul(offset.c_str(), nullptr, 16));
    options.ghosts = GetPrivateProfileIntW(L"Multiplayer", L"Ghosts", 1, ini.c_str()) != 0;
    const std::string ghost = Utf8(ReadSetting(ini.c_str(), L"GhostCharacter", L"Hulk", 64));
    if (!ghost.empty()) options.ghost_character = ghost;
    options.teleport_interval_ms = GetPrivateProfileIntW(L"Multiplayer", L"TeleportIntervalMs", 100, ini.c_str());
    if (options.teleport_interval_ms < 16) options.teleport_interval_ms = 16;
    runtime::marvel::SetSkipCutscenes(GetPrivateProfileIntW(L"Multiplayer", L"SkipCutscenes", 0, ini.c_str()) != 0);
    if (runtime::marvel::Init(options, Log)) {
        runtime::multiplayer::SetGameAdapter(runtime::marvel::MakeAdapter());
        runtime::marvel::SetCommandFile(AdjacentPath(L"marvel_mp_cmd.txt"));
        std::string error;
        if (runtime::frame_hook::Install(&runtime::marvel::GameThreadTick, &error)) Log("Hook de quadro instalado (atualização dos personagens do jogo).");
        else Log("Hook de quadro não instalado: " + error);
    }

    if (!runtime::multiplayer::Connect(server, room, name, password)) {
        Log("Falha ao iniciar o cliente de rede. Confira Server e Room em marvel_mp.ini.");
        return 2;
    }
    Log(runtime::multiplayer::input_bridge::Installed()
            ? "Hook XInput instalado; aguardando outro jogador na sala."
            : "Conectado sem hook XInput; esta build não expôs as importações esperadas.");

    ULONGLONG next_status = 0, next_ini_check = 0;
    std::string cur_room = room, cur_name = name, cur_password = password;
    while (g_running.load()) {
        bool apply = false;
        bool from_menu = false;
        std::string new_room, new_name, new_password;
        {
            std::lock_guard<std::mutex> lock(g_apply_mutex);
            if (g_apply_pending) {
                apply = true;
                from_menu = true;
                g_apply_pending = false;
                new_room = g_apply_room;
                new_name = g_apply_name;
                new_password = g_apply_password;
            }
        }
        const ULONGLONG tick = GetTickCount64();
        if (!apply && tick >= next_ini_check) {
            next_ini_check = tick + 1500;
            runtime::marvel::SetSkipCutscenes(GetPrivateProfileIntW(L"Multiplayer", L"SkipCutscenes", 0, ini.c_str()) != 0);
            const std::string r = Utf8(ReadSetting(ini.c_str(), L"Room", L"MARVEL"));
            const std::string n = Utf8(ReadSetting(ini.c_str(), L"Name", username, 128));
            const std::string pw = Utf8(ReadSetting(ini.c_str(), L"Password", L"", 256));
            if (!r.empty() && (r != cur_room || n != cur_name || pw != cur_password)) {
                apply = true;
                new_room = r;
                new_name = n;
                new_password = pw;
            }
        }
        if (apply) {
            const bool room_changed = _stricmp(new_room.c_str(), cur_room.c_str()) != 0;
            cur_room = new_room;
            cur_name = new_name;
            cur_password = new_password;
            if (from_menu) {
                WritePrivateProfileStringW(L"Multiplayer", L"Room", Wide8(new_room).c_str(), ini.c_str());
                WritePrivateProfileStringW(L"Multiplayer", L"Name", Wide8(new_name).c_str(), ini.c_str());
                WritePrivateProfileStringW(L"Multiplayer", L"Password", Wide8(new_password).c_str(), ini.c_str());
                if (room_changed) {
                    WritePrivateProfileStringW(L"Multiplayer", L"Role", L"join", ini.c_str());
                    savefiles::ClearPendingHostSave(saves_dir);
                }
            }
            const bool want_host = GetPrivateProfileIntW(L"Multiplayer", L"UseHostSave", 1, ini.c_str()) != 0;
            const std::wstring cur_role = ReadSetting(ini.c_str(), L"Role", L"join", 32);
            const bool is_join = _wcsicmp(cur_role.c_str(), L"host") != 0;
            runtime::mp_net::ConfigureSaveSync(want_host, is_join, saves_dir);

            Log("Menu: trocando para a sala " + new_room + " como " + new_name + ".");
            runtime::multiplayer::Connect(server, new_room, new_name, new_password);
        }
        runtime::multiplayer::Tick();
        const ULONGLONG now = GetTickCount64();
        if (now >= next_status) {
            Log("Estado: " + runtime::multiplayer::StatusText() + "; ID=" +
                std::to_string(runtime::multiplayer::SelfId()) + "; jogadores=" +
                std::to_string(runtime::multiplayer::RemotePlayers().size()) + "; " +
                runtime::marvel::Diagnostics());
            FlushLog();
            next_status = now + 5000;
            InstallCrashLog();
        }
        Sleep(16);
    }
    return 0;
}
} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
        // Hook SteamRemoteStorage synchronously on attach so even ultra-early Steam initialization is caught.
        runtime::steam_save::Install();
        HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_running = false;
        runtime::overlay::Shutdown();
        runtime::mp_net::ShutdownForExit();
        FlushLog();
    }
    return TRUE;
}
