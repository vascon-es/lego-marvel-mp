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
#define MARVEL_MP_DLL_NAME L"marvel_mp.dll"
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

// `other_copy`: set when the game has the mod loaded from another folder (two copies would both hook the game).
bool ModulePresent(DWORD pid, const std::wstring& module_path, bool* other_copy = nullptr) {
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
            if (other_copy && _wcsicmp(entry.szModule, kPluginName) == 0) *other_copy = true;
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
    bool other_copy = false;
    if (ModulePresent(pid, dll_path, &other_copy)) return true;
    if (other_copy) {
        *error = L"The game already has the mod loaded from another folder. Close the game and click again.";
        return false;
    }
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
        SetText(kLabelSub, L"Play with up to 16 friends online. Joiners play on the host's save automatically.");
        SetText(kLabelHint, L"In game: F1 opens the room menu (players, code, P2P, chat).");
    } else if (create) {
        SetText(kLabelSub, L"Your room is ready. Send this code to your friends:");
        SetText(kLabelBig, g_room_code);
        SetText(kPlay, L"Play");
        SetText(kLabelStatus, L"");
        SetText(kLabelHint, L"Click Play first so your save uploads to the room for your friends.");
    } else if (join) {
        SetText(kLabelSub, L"Type the code your friend sent you:");
        SetText(kPlay, L"Join and play");
        SetText(kLabelStatus, L"");
        SetText(kLabelHint, L"A password is only needed if the room creator set one.");
        SetFocus(GetDlgItem(g_main, kCode));
    }
    InvalidateRect(g_main, nullptr, TRUE);
}

std::wstring SavesDir() { return g_dir + L"saves"; }
std::wstring OwnDir() { return SavesDir() + L"\\own"; }
std::wstring MarkerPath() { return OwnDir() + L"\\swapped.txt"; }

// Legacy cleanup: restores any raw-disk save swap left over from v1.0.4/v1.0.5.
// New builds serve the host's save in memory via ISteamRemoteStorage so real saves are never overwritten.
bool RestoreLegacySwappedSaves() {
    std::string marker;
    if (!savefiles::ReadAll(MarkerPath(), &marker)) return false;
    const std::wstring saved_games = savefiles::WideUtf8(marker);
    if (saved_games.empty() || !savefiles::IsDir(saved_games)) return false;
    savefiles::DeleteSaves(saved_games);
    const bool ok = savefiles::CopySaves(OwnDir(), saved_games);
    if (ok) DeleteFileW(MarkerPath().c_str());
    return ok;
}

void BackupOwnSavesOnce() {
    const std::wstring saved_games = savefiles::SavedGamesDir();
    if (saved_games.empty() || savefiles::ListSaves(saved_games).empty()) return;
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t stamp[64];
    swprintf_s(stamp, L"\\backup-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    savefiles::CopySaves(saved_games, SavesDir() + stamp);
}

struct Launch {
    std::wstring dll, room, password;
    bool is_host = false;
};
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
    auto status = [](const std::wstring& text) {
        SendMessageW(GetDlgItem(g_main, kLabelStatus), WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text.c_str()));
    };

    static std::wstring save_note;
    static std::wstring last_error;
    save_note.clear();
    last_error.clear();

    const bool want_host_save = !launch->is_host && ReadIni(L"UseHostSave", L"1") != L"0";
    if (launch->is_host || !want_host_save) {
        savefiles::ClearPendingHostSave(SavesDir());
    } else {
        BackupOwnSavesOnce();
        const std::wstring server = ReadIni(L"Server", L"wss://lego-marvel-mp-server.onrender.com");
        std::string host_rel, host_save, err_body;
        int code = 0;
        // Retry for up to ~15 s if the host just clicked Play and is still uploading their save.
        for (int attempt = 0; attempt < 9; ++attempt) {
            if (attempt == 0) {
                status(L"Downloading host's save...");
            } else {
                status(L"Waiting for host's save... (" + std::to_wstring(attempt * 2) + L"s)");
            }
            code = savefiles::FetchHostSaveHttp(server, launch->room, launch->password, &host_rel, &host_save, &err_body,
                                                attempt == 0 ? 45000 : 12000);
            if (code == 200 || code == 403 || code == 429) break;
            if (attempt < 8) Sleep(1800);
        }
        if (code == 403) {
            last_error = err_body.find("expulso") != std::string::npos
                             ? L"You were kicked from this room."
                             : L"Wrong room password.";
            PostMessageW(g_main, kDoneMessage, 5, reinterpret_cast<LPARAM>(last_error.c_str()));
            return 0;
        }
        if (code == 200 && !host_save.empty()) {
            savefiles::WritePendingHostSave(SavesDir(), savefiles::NarrowUtf8(launch->room), host_rel, host_save);
            const DWORD existing_pid = FindGameProcess();
            if (existing_pid && ModulePresent(existing_pid, launch->dll)) {
                save_note = L"Host's save loaded! Return to Title Screen -> Continue to switch into the host's save.";
            } else {
                save_note = L"Host's save ready in Slot 1! Your own Steam Cloud save stays untouched.";
            }
        } else {
            savefiles::ClearPendingHostSave(SavesDir());
            save_note = L"Host hasn't uploaded a save yet — the mod will keep checking while the game loads.";
        }
    }

    DWORD pid = FindGameProcess();
    if (!pid) {
        status(L"Starting the game through Steam...");
        const HINSTANCE opened = ShellExecuteW(nullptr, L"open", kSteamUri, nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(opened) <= 32) {
            PostMessageW(g_main, kDoneMessage, 3, 0);
            return 0;
        }
        const ULONGLONG deadline = GetTickCount64() + 120000;
        while (!(pid = FindGameProcess()) && GetTickCount64() < deadline) Sleep(150);
    }
    if (!pid) {
        PostMessageW(g_main, kDoneMessage, 4, 0);
        return 0;
    }

    status(L"Activating multiplayer in the game...");
    std::wstring error;
    bool injected = false;
    const ULONGLONG give_up = GetTickCount64() + 90000;
    while (!injected && GetTickCount64() < give_up) {
        if (FindGameProcess() != pid) break;
        injected = Inject(pid, launch->dll, &error);
        if (!injected) Sleep(GameHasWindow(pid) ? 800 : 120);
    }
    if (!injected && error.empty()) error = L"The game closed or did not finish starting. Try again.";
    if (!injected) {
        last_error = error;
        PostMessageW(g_main, kDoneMessage, 5, reinterpret_cast<LPARAM>(last_error.c_str()));
        return 0;
    }
    PostMessageW(g_main, kDoneMessage, 0, reinterpret_cast<LPARAM>(save_note.c_str()));
    return 0;
}

void Play(const std::wstring& room, const std::wstring& password, bool is_host) {
    std::wstring nick = Trim(Text(kNick));
    if (nick.empty()) nick = Trim(ReadIni(L"Name", L"Player"));
    if (nick.empty()) nick = L"Player";
    WriteIni(L"Name", nick);
    WriteIni(L"Room", room);
    WriteIni(L"Password", password);
    WriteIni(L"Role", is_host ? L"host" : L"join");
    Layout(kRunning);
    SetText(kLabelSub, (is_host ? L"Hosting room " : L"Joining room ") + room +
                           (password.empty() ? L"" : L" (with password)") + L"  -  nick " + nick);
    SetText(kLabelStatus, L"Getting ready...");
    EnableWindow(GetDlgItem(g_main, kPlay), FALSE);
    HANDLE thread = CreateThread(nullptr, 0, LaunchThread, new Launch{g_dll, room, password, is_host}, 0, nullptr);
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
        case kContinue: {
            const bool was_host = _wcsicmp(ReadIni(L"Role", L"join").c_str(), L"host") == 0;
            Play(ReadIni(L"Room", L""), ReadIni(L"Password", L""), was_host);
            break;
        }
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
                Play(g_room_code, Trim(Text(kHostPassword)), true);
            } else {
                std::wstring code = Upper(Trim(Text(kCode)));
                if (code.empty()) {
                    SetText(kLabelStatus, L"Type the room code.");
                    break;
                }
                Play(code, Trim(Text(kPassword)), false);
            }
            break;
        }
        return 0;
    case kDoneMessage:
        if (wparam == 0) {
            SetText(kLabelStatus, L"Done! Multiplayer is on. Press F1 in game.");
            const wchar_t* note = reinterpret_cast<const wchar_t*>(lparam);
            SetText(kLabelHint, note && *note ? std::wstring(note)
                                              : std::wstring(L"This window closes by itself. If the game was already open, it switches rooms automatically."));
            SetTimer(window, 1, note && *note ? 10000 : 6000, nullptr);
        } else {
            const wchar_t* text = wparam == 3   ? L"Could not start the game through Steam. Open the game and click again."
                                  : wparam == 4 ? L"The game did not start within 2 minutes. Open it through Steam and click again."
                                                : reinterpret_cast<const wchar_t*>(lparam);
            MessageBoxW(window, text, kTitle, MB_OK | MB_ICONERROR);
            EnableWindow(GetDlgItem(window, kPlay), TRUE);
            Layout(kHome);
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
    if (command_line && wcsstr(command_line, L"--restore-save")) {
        const DWORD pid = static_cast<DWORD>(_wtoi(wcsstr(command_line, L"--restore-save") + 14));
        if (HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            WaitForSingleObject(game, INFINITE);
            CloseHandle(game);
        }
        for (int i = 0; i < 20 && !RestoreLegacySwappedSaves() && GetFileAttributesW(MarkerPath().c_str()) != INVALID_FILE_ATTRIBUTES; ++i)
            Sleep(500);
        return 0;
    }
    if (GetFileAttributesW(MarkerPath().c_str()) != INVALID_FILE_ATTRIBUTES && !FindGameProcess()) RestoreLegacySwappedSaves();
    g_dll = g_dir + kPluginName;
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
