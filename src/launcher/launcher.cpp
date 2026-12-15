#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>
#include <Shellapi.h>

#include <CommCtrl.h>
#include <winhttp.h>

#include "../runtime/save_files.h"

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <memory>
#include <string>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "winhttp.lib")

namespace {
constexpr wchar_t kGameExe[] = L"LEGOMARVEL.exe";
constexpr wchar_t kSteamUri[] = L"steam://rungameid/249130";
#ifndef MARVEL_MP_DLL_NAME
#ifndef MARVEL_MP_DLL_NAME
#define MARVEL_MP_DLL_NAME L"marvel_mp.dll"
#endif
#endif
constexpr wchar_t kPluginName[] = MARVEL_MP_DLL_NAME;

void ShowError(const std::wstring& message) {
    MessageBoxW(nullptr, message.c_str(), L"LEGO Marvel Super Heroes Multiplayer", MB_OK | MB_ICONERROR);
}

std::wstring DirectoryOf(const std::wstring& path) {
    const std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash + 1);
}

std::wstring CurrentModulePath() {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return {};
    return path;
}

DWORD FindGameProcess() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD pid = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, kGameExe) == 0) {
                pid = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return pid;
}

bool ModulePresent(DWORD pid, const std::wstring& module_path) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExePath, module_path.c_str()) == 0) {
                found = true;
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

std::wstring LocalModuleNameContaining(const void* address) {
    MEMORY_BASIC_INFORMATION memory{};
    if (!VirtualQuery(address, &memory, sizeof(memory)) || !memory.AllocationBase) return {};
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(static_cast<HMODULE>(memory.AllocationBase), path, MAX_PATH);
    if (!length || length >= MAX_PATH) return {};
    const std::wstring full(path);
    const std::size_t slash = full.find_last_of(L"\\/");
    return slash == std::wstring::npos ? full : full.substr(slash + 1);
}

std::uintptr_t RemoteModuleBase(DWORD pid, const std::wstring& name) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::uintptr_t result = 0;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, name.c_str()) == 0) {
                result = reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

bool Inject(DWORD pid, const std::wstring& dll_path, std::wstring* error) {
    if (ModulePresent(pid, dll_path)) return true;
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                     PROCESS_VM_WRITE | PROCESS_VM_READ,
                                 FALSE, pid);
    if (!process) {
        *error = L"Could not open the game process. Make sure the launcher and the game run with the same permission level. (" +
                 std::to_wstring(GetLastError()) + L")";
        return false;
    }

    const auto local_load_library = reinterpret_cast<const void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    const std::wstring module_name = LocalModuleNameContaining(local_load_library);
    const std::uintptr_t remote_base = RemoteModuleBase(pid, module_name);
    if (!local_load_library || module_name.empty() || !remote_base) {
        *error = L"Could not find LoadLibraryW in the game process.";
        CloseHandle(process);
        return false;
    }
    MEMORY_BASIC_INFORMATION local_memory{};
    VirtualQuery(local_load_library, &local_memory, sizeof(local_memory));
    const auto offset = reinterpret_cast<std::uintptr_t>(local_load_library) -
                        reinterpret_cast<std::uintptr_t>(local_memory.AllocationBase);
    const auto remote_load_library = reinterpret_cast<LPTHREAD_START_ROUTINE>(remote_base + offset);

    const SIZE_T bytes = (dll_path.size() + 1) * sizeof(wchar_t);
    void* remote_path = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_path) {
        *error = L"Could not allocate memory in the game process. (" + std::to_wstring(GetLastError()) + L")";
        CloseHandle(process);
        return false;
    }
    SIZE_T written = 0;
    if (!WriteProcessMemory(process, remote_path, dll_path.c_str(), bytes, &written) || written != bytes) {
        *error = L"Could not copy the DLL path into the game. (" + std::to_wstring(GetLastError()) + L")";
        VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, remote_load_library, remote_path, 0, nullptr);
    if (!thread) {
        *error = L"Could not start the DLL in the game process. (" + std::to_wstring(GetLastError()) + L")";
        VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }
    const DWORD wait = WaitForSingleObject(thread, 15000);
    DWORD loaded = 0;
    if (wait != WAIT_OBJECT_0 || !GetExitCodeThread(thread, &loaded) || !loaded) {
        *error = L"The DLL did not initialize. Check marvel_mp.log in the launcher folder.";
        CloseHandle(thread);
        VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }
    CloseHandle(thread);
    VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
    CloseHandle(process);
    return true;
}
} // namespace


// ---------------------------------------------------------------------------------------------
// Launcher window: create a room (generates a code) or join with someone's code. Plug and play.
// ---------------------------------------------------------------------------------------------
namespace {
constexpr wchar_t kTitle[] = L"LEGO Marvel Super Heroes Multiplayer";
constexpr COLORREF kBg = RGB(16, 22, 36), kPanel = RGB(28, 36, 56), kRed = RGB(176, 28, 36), kRedHot = RGB(206, 44, 52),
                   kGray = RGB(52, 62, 86), kGrayHot = RGB(70, 82, 110), kText = RGB(240, 240, 245),
                   kMuted = RGB(150, 160, 184), kYellow = RGB(255, 225, 77);
enum Id {
    kNick = 100, kCreate, kJoin, kContinue, kCode, kPassword, kPlay, kBack, kCopy, kHostPassword, kSkip,
    kLabelTitle = 200, kLabelSub, kLabelNick, kLabelCode, kLabelPass, kLabelBig, kLabelStatus, kLabelHint
};
enum Page { kHome, kCreatePage, kJoinPage, kRunning };

HWND g_main = nullptr;
HFONT g_font = nullptr, g_font_bold = nullptr, g_font_title = nullptr, g_font_code = nullptr;
HBRUSH g_bg_brush = nullptr, g_panel_brush = nullptr;
std::wstring g_dir, g_ini, g_dll;
std::wstring g_room_code;
Page g_page = kHome;
HWND g_hot = nullptr;
constexpr UINT kDoneMessage = WM_APP + 1;

std::wstring ReadIni(const wchar_t* key, const wchar_t* fallback) {
    wchar_t buf[256]{};
    GetPrivateProfileStringW(L"Multiplayer", key, fallback, buf, 256, g_ini.c_str());
    return buf;
}
void WriteIni(const wchar_t* key, const std::wstring& value) {
    WritePrivateProfileStringW(L"Multiplayer", key, value.c_str(), g_ini.c_str());
}

std::wstring NewCode() {
    static const wchar_t alphabet[] = L"ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    unsigned long long x = counter.QuadPart ^ (static_cast<unsigned long long>(GetCurrentProcessId()) << 32) ^ GetTickCount64();
    std::wstring code;
    for (int i = 0; i < 6; ++i) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        code += alphabet[x % 32];
    }
    return code;
}

std::wstring Text(int id) {
    HWND control = GetDlgItem(g_main, id);
    const int n = GetWindowTextLengthW(control);
    std::wstring text(n, L'\0');
    if (n) GetWindowTextW(control, text.data(), n + 1);
    return text;
}
std::wstring Trim(std::wstring text) {
    while (!text.empty() && iswspace(text.back())) text.pop_back();
    size_t i = 0;
    while (i < text.size() && iswspace(text[i])) ++i;
    return text.substr(i);
}
std::wstring Upper(std::wstring text) {
    for (auto& c : text) c = towupper(c);
    return text;
}

void SetText(int id, const std::wstring& text) { SetWindowTextW(GetDlgItem(g_main, id), text.c_str()); }
// Cutscene skip: saved in the ini, the mod reads it every 1.5 s (works with the game already open).
bool SkipCutscenes() { return ReadIni(L"SkipCutscenes", L"0") == L"1"; }
std::wstring SkipText() { return SkipCutscenes() ? L"Skip cutscenes: ON" : L"Skip cutscenes: OFF"; }
void Show(int id, bool show) { ShowWindow(GetDlgItem(g_main, id), show ? SW_SHOW : SW_HIDE); }

void CopyToClipboard(const std::wstring& text) {
    if (!OpenClipboard(g_main)) return;
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    if (mem) {
        memcpy(GlobalLock(mem), text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    }
    CloseClipboard();
}

void Layout(Page page) {
    g_page = page;
    const bool home = page == kHome, create = page == kCreatePage, join = page == kJoinPage, running = page == kRunning;
    Show(kLabelNick, home); Show(kNick, home);
    Show(kCreate, home); Show(kJoin, home);
    Show(kSkip, home);
    const std::wstring last = ReadIni(L"Room", L"");
    Show(kContinue, home && !last.empty());
    if (!last.empty()) SetText(kContinue, L"Continue in the last room:  " + last);
    Show(kLabelBig, create); Show(kCopy, create); Show(kHostPassword, create);
    Show(kLabelCode, join); Show(kCode, join);
    Show(kLabelPass, create || join); Show(kPassword, join);
    Show(kPlay, create || join);
    Show(kBack, create || join);
    Show(kLabelStatus, running || create || join);
    Show(kLabelHint, true);
    if (home) {
        SetText(kLabelSub, L"Play with up to 16 friends online. Everyone plays their own game and sees the others in the world.");
        SetText(kLabelHint, L"In game: F1 opens the room menu (players, code, P2P, chat).");
    } else if (create) {
        SetText(kLabelSub, L"Your room is ready. Send this code to your friends:");
        SetText(kLabelBig, g_room_code);
        SetText(kPlay, L"Play");
        SetText(kLabelStatus, L"");
        SetText(kLabelHint, L"Your friends open the launcher, click \"Join a room\" and type the code.");
    } else if (join) {
        SetText(kLabelSub, L"Type the code your friend sent you:");
        SetText(kPlay, L"Join and play");
        SetText(kLabelStatus, L"");
        SetText(kLabelHint, L"A password is only needed if the room creator set one.");
        SetFocus(GetDlgItem(g_main, kCode));
    }
    InvalidateRect(g_main, nullptr, TRUE);
}

// ---------------------------------------------------------------------------------------------------------------
// Host's save: the room owner's game uploads its newest save to the server; whoever joins downloads it here and,
// as soon as the game process starts (after Steam synced its cloud files, before the game reads them), it replaces
// their save. Their own saves are copied to saves\own first and put back the moment the game closes (a second copy
// of this launcher waits for that, even if this window was closed). saves\backup-<date> keeps an extra copy.
std::wstring SavesDir() { return g_dir + L"saves"; }
std::wstring OwnDir() { return SavesDir() + L"\\own"; }
std::wstring MarkerPath() { return OwnDir() + L"\\swapped.txt"; }

std::string Narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring WideFrom(const std::string& text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

// GET <server>/save?room=CODE. The ini's Server is ws:// or wss://; the same host answers plain HTTP(S).
// Returns the HTTP status (0 = no connection).
int FetchHostSave(const std::wstring& room, const std::wstring& password, std::wstring* relative, std::string* data) {
    std::wstring server = ReadIni(L"Server", L"wss://lego-marvel-mp-server.onrender.com");
    bool secure = true;
    if (server.rfind(L"wss://", 0) == 0) server = server.substr(6);
    else if (server.rfind(L"ws://", 0) == 0) { server = server.substr(5); secure = false; }
    else if (server.rfind(L"https://", 0) == 0) server = server.substr(8);
    else if (server.rfind(L"http://", 0) == 0) { server = server.substr(7); secure = false; }
    const std::size_t slash = server.find(L'/');
    if (slash != std::wstring::npos) server.resize(slash);
    INTERNET_PORT port = secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    const std::size_t colon = server.rfind(L':');
    if (colon != std::wstring::npos) {
        port = static_cast<INTERNET_PORT>(_wtoi(server.c_str() + colon + 1));
        server.resize(colon);
    }
    int status = 0;
    HINTERNET session = WinHttpOpen(L"LegoMarvelMPLauncher/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) session = WinHttpOpen(L"LegoMarvelMPLauncher/1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return 0;
    WinHttpSetTimeouts(session, 10000, 10000, 70000, 70000); // the free server may take up to a minute to wake up
    HINTERNET connect = WinHttpConnect(session, server.c_str(), port, 0);
    std::wstring code;
    for (wchar_t c : room) if (iswalnum(c)) code += c;
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", (L"/save?room=" + code).c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)
                                : nullptr;
    const std::wstring header = L"x-room-pass: " + password;
    if (request && WinHttpSendRequest(request, password.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : header.c_str(),
                                      password.empty() ? 0 : static_cast<DWORD>(-1L), nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD value = 0, size = sizeof(value);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &value,
                            &size, WINHTTP_NO_HEADER_INDEX);
        status = static_cast<int>(value);
        std::string body;
        DWORD available = 0;
        while (WinHttpQueryDataAvailable(request, &available) && available && body.size() < 4 * 1024 * 1024) {
            std::string chunk(available, '\0');
            DWORD read = 0;
            if (!WinHttpReadData(request, chunk.data(), available, &read) || !read) break;
            body.append(chunk.data(), read);
        }
        if (status == 200) {
            const std::size_t newline = body.find('\n');
            std::wstring path = newline == std::string::npos ? std::wstring{} : WideFrom(body.substr(0, newline));
            for (auto& c : path) if (c == L'/') c = L'\\';
            bool safe = path.size() > 6 && path.rfind(L"slot", 0) == 0 && path.find(L"..") == std::wstring::npos &&
                        std::count(path.begin(), path.end(), L'\\') == 1;
            if (!safe || !savefiles::Base64Decode(body.substr(newline + 1), data)) status = -1;
            else *relative = path;
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return status;
}

// Puts the player's own saves back (after the game closed). Safe to call when nothing was swapped.
bool RestoreOwnSaves() {
    std::string marker;
    if (!savefiles::ReadAll(MarkerPath(), &marker)) return false;
    const std::wstring saved_games = WideFrom(marker);
    if (saved_games.empty() || !savefiles::IsDir(saved_games)) return false;
    savefiles::DeleteSaves(saved_games); // the host's save (and whatever was saved on it while playing)
    const bool ok = savefiles::CopySaves(OwnDir(), saved_games);
    if (ok) DeleteFileW(MarkerPath().c_str());
    return ok;
}

// Replaces the player's save by the host's. Returns false (and changes nothing) if anything fails.
bool UseHostSave(const std::wstring& relative, const std::string& data, std::wstring* error) {
    if (GetFileAttributesW(MarkerPath().c_str()) != INVALID_FILE_ATTRIBUTES) RestoreOwnSaves(); // left over from a crash
    const std::wstring saved_games = savefiles::SavedGamesDir();
    if (saved_games.empty()) {
        *error = L"Steam save folder not found";
        return false;
    }
    CreateDirectoryW(saved_games.c_str(), nullptr);
    CreateDirectoryW(SavesDir().c_str(), nullptr);
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t stamp[64];
    swprintf_s(stamp, L"\\backup-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    savefiles::CopySaves(saved_games, SavesDir() + stamp); // extra copy, never deleted by the mod
    savefiles::DeleteSaves(OwnDir());
    if (!savefiles::CopySaves(saved_games, OwnDir()) ||
        !savefiles::WriteAll(MarkerPath(), Narrow(saved_games))) {
        *error = L"could not back up your save";
        return false;
    }
    // The host's file goes to the host's slot and also to the slot this PC played last, so "continue" opens it.
    savefiles::SaveFile mine;
    const bool had_own = savefiles::Newest(saved_games, &mine);
    bool ok = savefiles::WriteAll(saved_games + L"\\" + relative, data);
    if (ok && had_own && mine.relative != relative) ok = savefiles::WriteAll(saved_games + L"\\" + mine.relative, data);
    if (!ok) {
        RestoreOwnSaves();
        *error = L"could not write the host's save";
        return false;
    }
    return true;
}

// Second copy of the launcher, with no window: waits for the game to close and puts the player's saves back.
void StartRestoreWatcher(DWORD pid) {
    std::wstring command = L"\"" + CurrentModulePath() + L"\" --restore-save " + std::to_wstring(pid);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, g_dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

struct Launch { std::wstring dll, room, password; };
struct WindowSearch { DWORD pid; bool found; };
BOOL CALLBACK FindWindowOf(HWND window, LPARAM param) {
    auto* search = reinterpret_cast<WindowSearch*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == search->pid && IsWindowVisible(window)) {
        search->found = true;
        return FALSE;
    }
    return TRUE;
}
bool GameHasWindow(DWORD pid) {
    WindowSearch search{pid, false};
    EnumWindows(FindWindowOf, reinterpret_cast<LPARAM>(&search));
    return search.found;
}
DWORD WINAPI LaunchThread(void* param) {
    std::unique_ptr<Launch> launch(static_cast<Launch*>(param));
    auto status = [](const wchar_t* text) { SendMessageW(GetDlgItem(g_main, kLabelStatus), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text)); };
    DWORD pid = FindGameProcess();
    // Joining someone's room: download the host's save first (nothing if we are the first one in the room).
    static std::wstring save_note;
    save_note.clear();
    std::wstring host_relative;
    std::string host_save;
    const bool want_host_save = ReadIni(L"UseHostSave", L"1") != L"0";
    if (want_host_save && !pid) {
        status(L"Looking for the host's save...");
        const int code = FetchHostSave(launch->room, launch->password, &host_relative, &host_save);
        if (code != 200) {
            host_save.clear();
            save_note = code == 404 ? L"No host save in this room yet: playing on your own save." : L"Could not get the host's save: playing on your own save.";
        }
    } else if (want_host_save && pid) {
        save_note = L"The game was already open: close it and click again to play on the host's save.";
    }
    if (!pid) {
        status(L"Starting the game through Steam...");
        const HINSTANCE opened = ShellExecuteW(nullptr, L"open", kSteamUri, nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(opened) <= 32) {
            PostMessageW(g_main, kDoneMessage, 3, 0);
            return 0;
        }
        const ULONGLONG deadline = GetTickCount64() + 120000;
        while (!(pid = FindGameProcess()) && GetTickCount64() < deadline) Sleep(250);
    }
    if (!pid) {
        PostMessageW(g_main, kDoneMessage, 4, 0);
        return 0;
    }
    if (!host_save.empty()) {
        // Steam already synced its cloud files (the process exists); the game reads saves only at the title screen.
        std::wstring error;
        if (UseHostSave(host_relative, host_save, &error)) {
            StartRestoreWatcher(pid);
            save_note = L"Playing on the host's save. Your own save comes back when you close the game.";
        } else {
            save_note = L"Could not use the host's save (" + error + L"): playing on your own save.";
        }
    }
    status(L"Waiting for the game to load...");
    // The process shows up before Windows finishes loading the game: retry until injection works.
    std::wstring error;
    bool injected = false;
    const ULONGLONG give_up = GetTickCount64() + 90000;
    while (!injected && GetTickCount64() < give_up) {
        if (FindGameProcess() != pid) break; // the game closed
        // Turn the mod on as early as possible (before the game creates its screen), but Windows may still be loading
        // the process: then injection fails and is retried right away.
        injected = Inject(pid, launch->dll, &error);
        if (!injected) Sleep(GameHasWindow(pid) ? 1000 : 150);
    }
    if (!injected && error.empty()) error = L"The game closed or did not finish starting. Try again.";
    if (!injected) {
        static std::wstring last_error;
        last_error = error;
        PostMessageW(g_main, kDoneMessage, 5, reinterpret_cast<LPARAM>(last_error.c_str()));
        return 0;
    }
    PostMessageW(g_main, kDoneMessage, 0, reinterpret_cast<LPARAM>(save_note.c_str()));
    return 0;
}

void Play(const std::wstring& room, const std::wstring& password) {
    std::wstring nick = Trim(Text(kNick));
    if (nick.empty()) nick = L"Player";
    WriteIni(L"Name", nick);
    WriteIni(L"Room", room);
    WriteIni(L"Password", password);
    // DLL already in the game: it switches room by itself when the ini changes.
    Layout(kRunning);
    SetText(kLabelSub, L"Room " + room + (password.empty() ? L"" : L" (with password)") + L"  -  nick " + nick);
    SetText(kLabelStatus, L"Getting ready...");
    EnableWindow(GetDlgItem(g_main, kPlay), FALSE);
    HANDLE thread = CreateThread(nullptr, 0, LaunchThread, new Launch{g_dll, room, password}, 0, nullptr);
    if (thread) CloseHandle(thread);
}

HWND Make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, HFONT font) {
    HWND control = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_main,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    return control;
}

void DrawButton(const DRAWITEMSTRUCT* item) {
    const bool primary = item->CtlID == kCreate || item->CtlID == kPlay;
    const bool hot = item->hwndItem == g_hot || (item->itemState & ODS_SELECTED);
    const bool disabled = (item->itemState & ODS_DISABLED) != 0;
    const COLORREF color = disabled ? kGray : primary ? (hot ? kRedHot : kRed) : (hot ? kGrayHot : kGray);
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(item->hDC, &item->rcItem, brush);
    DeleteObject(brush);
    wchar_t text[128]{};
    GetWindowTextW(item->hwndItem, text, 128);
    SetBkMode(item->hDC, TRANSPARENT);
    SetTextColor(item->hDC, disabled ? kMuted : kText);
    SelectObject(item->hDC, g_font_bold);
    RECT r = item->rcItem;
    DrawTextW(item->hDC, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

LRESULT CALLBACK ButtonProc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam, UINT_PTR, DWORD_PTR) {
    if (msg == WM_MOUSEMOVE && g_hot != window) {
        HWND old = g_hot;
        g_hot = window;
        if (old) InvalidateRect(old, nullptr, FALSE);
        InvalidateRect(window, nullptr, FALSE);
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
        TrackMouseEvent(&track);
    } else if (msg == WM_MOUSELEAVE && g_hot == window) {
        g_hot = nullptr;
        InvalidateRect(window, nullptr, FALSE);
    }
    return DefSubclassProc(window, msg, wparam, lparam);
}

HWND MakeButton(const wchar_t* text, int x, int y, int w, int h, int id) {
    HWND button = Make(L"BUTTON", text, BS_OWNERDRAW | WS_TABSTOP, x, y, w, h, id, g_font_bold);
    SetWindowSubclass(button, ButtonProc, 1, 0);
    return button;
}

LRESULT CALLBACK MainProc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_CREATE: {
        g_main = window;
        const int W = 560;
        Make(L"STATIC", L"LEGO Marvel Multiplayer", SS_LEFT, 28, 22, W - 56, 40, kLabelTitle, g_font_title);
        Make(L"STATIC", L"", SS_LEFT, 28, 66, W - 56, 40, kLabelSub, g_font);
        // home
        Make(L"STATIC", L"Your nick:", SS_LEFT, 28, 118, 120, 22, kLabelNick, g_font);
        HWND nick = Make(L"EDIT", ReadIni(L"Name", L"").c_str(), ES_AUTOHSCROLL | WS_TABSTOP | WS_BORDER, 140, 114, W - 168, 28, kNick, g_font);
        SendMessageW(nick, EM_SETLIMITTEXT, 24, 0);
        MakeButton(L"Create room", 28, 162, W - 56, 54, kCreate);
        MakeButton(L"Join a room", 28, 226, W - 56, 54, kJoin);
        MakeButton(L"Continue in the last room", 28, 290, W - 56, 40, kContinue);
        MakeButton(SkipText().c_str(), 28, 340, W - 56, 36, kSkip);
        // create
        Make(L"STATIC", L"", SS_CENTER, 28, 110, W - 56, 70, kLabelBig, g_font_code);
        MakeButton(L"Copy code", 180, 184, W - 360, 34, kCopy);
        Make(L"STATIC", L"Password (optional):", SS_LEFT, 28, 238, 150, 22, kLabelPass, g_font);
        Make(L"EDIT", L"", ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP | WS_BORDER, 180, 234, W - 208, 28, kHostPassword, g_font);
        // join
        Make(L"STATIC", L"Code:", SS_LEFT, 28, 128, 120, 22, kLabelCode, g_font);
        HWND code = Make(L"EDIT", L"", ES_AUTOHSCROLL | ES_UPPERCASE | WS_TABSTOP | WS_BORDER, 180, 118, W - 208, 40, kCode, g_font_code);
        SendMessageW(code, EM_SETLIMITTEXT, 32, 0);
        Make(L"EDIT", L"", ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP | WS_BORDER, 180, 234, W - 208, 28, kPassword, g_font);
        MakeButton(L"Play", 28, 282, W - 56, 54, kPlay);
        MakeButton(L"Back", 28, 344, 120, 32, kBack);
        Make(L"STATIC", L"", SS_LEFT, 160, 350, W - 188, 24, kLabelStatus, g_font_bold);
        Make(L"STATIC", L"", SS_LEFT, 28, 392, W - 56, 40, kLabelHint, g_font);
        Layout(kHome);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wparam);
        const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lparam));
        SetBkColor(dc, kBg);
        SetTextColor(dc, id == kLabelBig ? kYellow : id == kLabelHint ? kMuted : id == kLabelStatus ? kYellow : kText);
        return reinterpret_cast<LRESULT>(g_bg_brush);
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wparam);
        SetBkColor(dc, kPanel);
        SetTextColor(dc, kText);
        return reinterpret_cast<LRESULT>(g_panel_brush);
    }
    case WM_ERASEBKGND: {
        RECT r;
        GetClientRect(window, &r);
        FillRect(reinterpret_cast<HDC>(wparam), &r, g_bg_brush);
        RECT bar{0, 0, r.right, 6};
        HBRUSH red = CreateSolidBrush(kRed);
        FillRect(reinterpret_cast<HDC>(wparam), &bar, red);
        DeleteObject(red);
        return 1;
    }
    case WM_DRAWITEM:
        DrawButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lparam));
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wparam)) {
        case kCreate:
            g_room_code = NewCode();
            Layout(kCreatePage);
            break;
        case kJoin: Layout(kJoinPage); break;
        case kContinue: Play(ReadIni(L"Room", L""), ReadIni(L"Password", L"")); break;
        case kBack: Layout(kHome); break;
        case kSkip:
            WriteIni(L"SkipCutscenes", SkipCutscenes() ? L"0" : L"1");
            SetText(kSkip, SkipText());
            InvalidateRect(GetDlgItem(window, kSkip), nullptr, TRUE);
            break;
        case kCopy:
            CopyToClipboard(g_room_code);
            SetText(kLabelStatus, L"Code copied!");
            break;
        case kPlay:
            if (g_page == kCreatePage) {
                Play(g_room_code, Trim(Text(kHostPassword)));
            } else {
                std::wstring code = Upper(Trim(Text(kCode)));
                if (code.empty()) {
                    SetText(kLabelStatus, L"Type the room code.");
                    break;
                }
                Play(code, Trim(Text(kPassword)));
            }
            break;
        }
        return 0;
    case kDoneMessage:
        if (wparam == 0) {
            SetText(kLabelStatus, L"Done! Multiplayer is on. Press F1 in game.");
            const wchar_t* note = reinterpret_cast<const wchar_t*>(lparam);
            SetText(kLabelHint, note && *note ? std::wstring(note)
                                              : std::wstring(L"This window closes by itself. If the game was already in another room, it switches automatically."));
            SetTimer(window, 1, note && *note ? 10000 : 6000, nullptr);
        } else {
            const wchar_t* text = wparam == 3   ? L"Could not start the game through Steam. Open the game and click again."
                                  : wparam == 4 ? L"The game did not start within 2 minutes. Open it through Steam and click again."
                                                : reinterpret_cast<const wchar_t*>(lparam);
            MessageBoxW(window, text, kTitle, MB_OK | MB_ICONERROR);
            Layout(kHome);
            EnableWindow(GetDlgItem(window, kPlay), TRUE);
        }
        return 0;
    case WM_TIMER:
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, msg, wparam, lparam);
}

HFONT MakeFont(int height, int weight, const wchar_t* face = L"Segoe UI") {
    return CreateFontW(height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR command_line, int show) {
    const std::wstring exe_path = CurrentModulePath();
    if (exe_path.empty()) {
        ShowError(L"Could not find the launcher folder.");
        return 1;
    }
    g_dir = DirectoryOf(exe_path);
    g_ini = g_dir + L"marvel_mp.ini";
    // --restore-save <pid>: no window; wait for the game to close and put the player's own saves back.
    if (command_line && wcsstr(command_line, L"--restore-save")) {
        const DWORD pid = static_cast<DWORD>(_wtoi(wcsstr(command_line, L"--restore-save") + 14));
        if (HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            WaitForSingleObject(game, INFINITE);
            CloseHandle(game);
        }
        for (int i = 0; i < 20 && !RestoreOwnSaves() && GetFileAttributesW(MarkerPath().c_str()) != INVALID_FILE_ATTRIBUTES; ++i)
            Sleep(500); // the file may still be open for a moment
        return 0;
    }
    // A swap left over (PC turned off with the game open): put the player's saves back now.
    if (GetFileAttributesW(MarkerPath().c_str()) != INVALID_FILE_ATTRIBUTES && !FindGameProcess()) RestoreOwnSaves();
    g_dll = g_dir + kPluginName;
    g_ini = g_dir + L"marvel_mp.ini";
    const DWORD attributes = GetFileAttributesW(g_dll.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        ShowError(L"marvel_mp.dll was not found next to the launcher. Extract the whole mod into the same folder.");
        return 2;
    }
    SetProcessDPIAware();
    g_font = MakeFont(19, FW_NORMAL);
    g_font_bold = MakeFont(20, FW_SEMIBOLD);
    g_font_title = MakeFont(34, FW_BOLD);
    g_font_code = MakeFont(44, FW_BOLD, L"Consolas");
    g_bg_brush = CreateSolidBrush(kBg);
    g_panel_brush = CreateSolidBrush(kPanel);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = MainProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"MarvelMPLauncher";
    RegisterClassExW(&wc);
    RECT r{0, 0, 560, 450};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    const int w = r.right - r.left, h = r.bottom - r.top;
    HWND window = CreateWindowExW(0, wc.lpszClassName, kTitle, style, (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                                  (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, nullptr, nullptr, instance, nullptr);
    ShowWindow(window, show);
    // --continue: join the last room right away (same as the "Continue in the last room" button).
    if (command_line && wcsstr(command_line, L"--continue") && !ReadIni(L"Room", L"").empty())
        PostMessageW(window, WM_COMMAND, kContinue, 0);
    UpdateWindow(window);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(window, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
