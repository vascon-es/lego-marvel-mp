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

#include "runtime/input_bridge.h"
#include "runtime/frame_hook.h"
#include "runtime/marvel_adapter.h"
#include "runtime/multiplayer.h"
#include "runtime/mp_net.h"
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

void Log(const std::string& line) {
    OutputDebugStringA(("[MarvelMP] " + line + "\n").c_str());
    const std::wstring path = AdjacentPath(L"marvel_mp.log");
    if (path.empty()) return;
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const std::string text = line + "\r\n";
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

std::wstring ReadSetting(const wchar_t* ini, const wchar_t* key, const wchar_t* fallback, DWORD max = 512) {
    std::wstring value(max, L'\0');
    const DWORD length = GetPrivateProfileStringW(L"Multiplayer", key, fallback, value.data(), max, ini);
    value.resize(length);
    return value;
}

// F1 menu request (change room/nick/password): done on the network thread, the same one as Connect.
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
}
void OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    Log(std::string("Parâmetro inválido evitado (etapa: ") + runtime::overlay::LastStage() + ").");
}
void LogLine(const std::string& line) { Log(line); }

// Crash report: when the game is about to close on an error nobody handled, the log gets where it happened
// (module + offset), the mod's last step and the stack, so a crash on a friend's PC can be found from their log.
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
            // Return addresses on the stack that point into code: a rough call stack.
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
    }
    return g_previous_filter ? g_previous_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}
void InstallCrashLog() {
    const LPTOP_LEVEL_EXCEPTION_FILTER previous = SetUnhandledExceptionFilter(OnCrash);
    if (previous != OnCrash) g_previous_filter = previous; // the game (or Steam) put its own: keep calling it after ours
}

// Host's save for `room`, from marvel_mp.ini (Role, UseHostSave) and the launcher's download (saves\pending_*).
// At start and on every room switch. A host's save the game already opened stays in memory (its saves keep
// going there, never to the player's real save) until it is replaced by the next room's host save.
void PrepareHostSave(const std::wstring& ini, const std::wstring& saves_dir, const std::string& room, bool switching) {
    const std::wstring role = ReadSetting(ini.c_str(), L"Role", L"join", 32);
    const bool joining = _wcsicmp(role.c_str(), L"host") != 0;
    const bool use_host_save = GetPrivateProfileIntW(L"Multiplayer", L"UseHostSave", 1, ini.c_str()) != 0;
    runtime::mp_net::SetHostSaveOptions(use_host_save, saves_dir, &LogLine, !joining);
    if (switching) Log(std::string("Sala nova: ") + (joining ? "entrando como convidado" : "como host") +
                       (use_host_save ? ", save do host ligado." : ", save do host desligado."));
    const bool in_use = runtime::steam_save::VirtualSaveInUse();
    const std::string active_room = runtime::steam_save::ActiveHostSaveRoom();
    std::string upper = room;
    for (char& c : upper) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    std::string rel, data;
    if (use_host_save && joining && savefiles::ReadPendingHostSave(saves_dir, room, &rel, &data) && !data.empty()) {
        runtime::steam_save::SetVirtualHostSave(upper, rel, data, /*announce*/ switching && in_use);
        return;
    }
    if (!active_room.empty() && active_room != upper) {
        if (in_use) {
            Log("O jogo ainda está no save do host da sala " + active_room + "; ele continua só na memória (seu save real "
                "não é tocado) até chegar o save do host da sala nova ou você fechar o jogo.");
        } else {
            runtime::steam_save::ClearVirtualHostSave(); // never opened: drop it, the new room brings its own
        }
    }
    if (!use_host_save) Log("Save do host desligado (UseHostSave=0): você joga no seu próprio save.");
    else if (!joining) Log("Você é o host desta sala: o seu save é enviado para quem entrar.");
    else Log("Save do host: o launcher não trouxe o save desta sala; o mod busca no servidor assim que entrar na sala.");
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
    wchar_t username[UNLEN + 1]{};
    DWORD username_length = UNLEN + 1;
    if (!GetUserNameW(username, &username_length)) wcscpy_s(username, L"Jogador");

    const std::string server = Utf8(ReadSetting(ini.c_str(), L"Server", L"wss://lego-marvel-mp-server.onrender.com"));
    const std::string room = Utf8(ReadSetting(ini.c_str(), L"Room", L"MARVEL"));
    const std::string name = Utf8(ReadSetting(ini.c_str(), L"Name", username, 128));
    const std::string password = Utf8(ReadSetting(ini.c_str(), L"Password", L"", 256));
    const std::wstring role = ReadSetting(ini.c_str(), L"Role", L"join", 32);
    const bool joining = _wcsicmp(role.c_str(), L"host") != 0;
    Log("Iniciando multiplayer; sala=" + room + ", " + (joining ? "entrando na sala" : "criou a sala") + ", servidor=" + server);

    // Host's save: the Steam hook was put in DllMain, before the game reads any save. If the launcher already
    // downloaded the host's save for this room, the game sees it as Slot 1 from the title screen on.
    runtime::steam_save::Install(Log);
    const std::wstring saves_dir = AdjacentPath(L"saves");
    PrepareHostSave(ini, saves_dir, room, false);
    {
        // First of all: the F1 menu must catch the game before it creates its screen (Direct3D).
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
    if (runtime::marvel::Init(options, Log)) {
        runtime::multiplayer::SetGameAdapter(runtime::marvel::MakeAdapter());
        runtime::marvel::SetCommandFile(AdjacentPath(L"marvel_mp_cmd.txt"));
        std::string error;
        runtime::frame_hook::SetFrameCounter(&runtime::overlay::RenderedFrames);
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
    // Current room, and what marvel_mp.ini said the last time it was read: the ini only counts when it changes (it may
    // give a value back trimmed, or refuse the F1 menu's change in a read-only folder).
    std::string cur_room = room, ini_room = room, ini_name = name, ini_password = password;
    std::string host_room = joining ? std::string() : room; // the room this player created
    const auto same_room = [](const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) == 0; };
    while (g_running.load()) {
        bool apply = false, from_menu = false;
        std::string new_room, new_name, new_password;
        {
            std::lock_guard<std::mutex> lock(g_apply_mutex);
            if (g_apply_pending) {
                apply = from_menu = true;
                Log("Menu F1 pediu para trocar de sala (" + g_apply_room + ").");
                g_apply_pending = false;
                new_room = g_apply_room;
                new_name = g_apply_name;
                new_password = g_apply_password;
            }
        }
        // The launcher writes the room to the ini even with the game already running: switch automatically.
        const ULONGLONG tick = GetTickCount64();
        if (!apply && tick >= next_ini_check) {
            next_ini_check = tick + 1500;
            runtime::marvel::SetSkipCutscenes(GetPrivateProfileIntW(L"Multiplayer", L"SkipCutscenes", 0, ini.c_str()) != 0);
            const std::string r = Utf8(ReadSetting(ini.c_str(), L"Room", L"MARVEL"));
            const std::string n = Utf8(ReadSetting(ini.c_str(), L"Name", username, 128));
            const std::string pw = Utf8(ReadSetting(ini.c_str(), L"Password", L"", 256));
            if (!r.empty() && (r != ini_room || n != ini_name || pw != ini_password)) {
                apply = true;
                Log(std::string("marvel_mp.ini mudou (") + (r != ini_room ? "sala " + ini_room + " -> " + r + "; " : "") +
                    (n != ini_name ? "nick " + ini_name + " -> " + n + "; " : "") + (pw != ini_password ? "senha" : "") + ").");
                if (_wcsicmp(ReadSetting(ini.c_str(), L"Role", L"join", 32).c_str(), L"host") == 0) host_room = r;
                new_room = r;
                new_name = n;
                new_password = pw;
            }
        }
        if (apply) {
            // The F1 menu joins a room: only the one this player created is still theirs. Without this, a host who went to
            // a friend's room kept Role=host and never got the friend's save.
            if (from_menu && !same_room(new_room, cur_room)) {
                WritePrivateProfileStringW(L"Multiplayer", L"Role", same_room(new_room, host_room) ? L"host" : L"join", ini.c_str());
            }
            cur_room = new_room;
            WritePrivateProfileStringW(L"Multiplayer", L"Room", Wide8(new_room).c_str(), ini.c_str());
            WritePrivateProfileStringW(L"Multiplayer", L"Name", Wide8(new_name).c_str(), ini.c_str());
            WritePrivateProfileStringW(L"Multiplayer", L"Password", Wide8(new_password).c_str(), ini.c_str());
            ini_room = Utf8(ReadSetting(ini.c_str(), L"Room", L"MARVEL"));
            ini_name = Utf8(ReadSetting(ini.c_str(), L"Name", username, 128));
            ini_password = Utf8(ReadSetting(ini.c_str(), L"Password", L"", 256));
            Log("Trocando para a sala " + new_room + " como " + new_name + ".");
            // The launcher may have changed Role/UseHostSave together with the room: read them again and put the
            // right save in place before connecting.
            PrepareHostSave(ini, AdjacentPath(L"saves"), new_room, true);
            runtime::multiplayer::Connect(server, new_room, new_name, new_password);
        }
        runtime::multiplayer::Tick();
        const ULONGLONG now = GetTickCount64();
        if (now >= next_status) {
            Log("Estado: " + runtime::multiplayer::StatusText() + "; ID=" +
                std::to_string(runtime::multiplayer::SelfId()) + "; jogadores=" +
                std::to_string(runtime::multiplayer::RemotePlayers().size()) + "; " +
                runtime::marvel::Diagnostics());
            next_status = now + 5000;
            InstallCrashLog(); // again: the game may replace it after starting
        }
        Sleep(16);
    }
    runtime::multiplayer::Disconnect();
    return 0;
}
} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
        // Before the game can read a save: the host's save is served through this hook (see steam_save_hook.cpp).
        runtime::steam_save::Install();
        HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH) {
        runtime::overlay::Shutdown();
        g_running = false;
    }
    return TRUE;
}
