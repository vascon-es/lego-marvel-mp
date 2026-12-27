#pragma once
// Where LEGO Marvel Super Heroes keeps its saves (Steam Cloud folder + non-Steam fallbacks),
// pending host-save handoff between launcher and DLL, and HTTP /save fetcher.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winhttp.lib")

namespace savefiles {

constexpr wchar_t kAppId[] = L"249130";
constexpr wchar_t kExtension[] = L".legomarvelsuperheroessavegamedata";

inline std::string NarrowUtf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::wstring WideUtf8(const std::string& text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

inline std::wstring SteamPath() {
    wchar_t buf[MAX_PATH]{};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
        buf[0]) {
        std::wstring path = buf;
        for (auto& c : path) if (c == L'/') c = L'\\';
        return path;
    }
    size = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath", RRF_RT_REG_SZ, nullptr, buf, &size) ==
            ERROR_SUCCESS &&
        buf[0]) {
        std::wstring path = buf;
        for (auto& c : path) if (c == L'/') c = L'\\';
        return path;
    }
    return L"C:\\Program Files (x86)\\Steam";
}

inline DWORD ActiveSteamUserId() {
    DWORD user = 0;
    DWORD size = sizeof(user);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"ActiveUser", RRF_RT_REG_DWORD, nullptr, &user,
                     &size) == ERROR_SUCCESS) {
        return user;
    }
    return 0;
}

inline std::wstring EnvDir(const wchar_t* var) {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(var, buf, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? std::wstring(buf, n) : std::wstring{};
}

inline bool IsDir(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

inline void EnsureDirs(const std::wstring& dir) {
    if (dir.empty()) return;
    std::size_t pos = 0;
    if (dir.size() >= 2 && dir[1] == L':') pos = 3;
    while (pos < dir.size()) {
        const std::size_t slash = dir.find_first_of(L"\\/", pos);
        const std::wstring sub = slash == std::wstring::npos ? dir : dir.substr(0, slash);
        if (!sub.empty() && !IsDir(sub)) CreateDirectoryW(sub.c_str(), nullptr);
        if (slash == std::wstring::npos) break;
        pos = slash + 1;
    }
}

inline bool Newer(const FILETIME& a, const FILETIME& b) { return CompareFileTime(&a, &b) > 0; }

struct SaveFile {
    std::wstring relative; // "slot1\\game1.legomarvelsuperheroessavegamedata"
    FILETIME time{};
    ULONGLONG size = 0;
};

// Every save file under savedgames\slotN\.
inline std::vector<SaveFile> ListSaves(const std::wstring& saved_games) {
    std::vector<SaveFile> out;
    if (saved_games.empty()) return out;
    WIN32_FIND_DATAW slot{};
    HANDLE slots = FindFirstFileW((saved_games + L"\\*").c_str(), &slot);
    if (slots == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(slot.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || slot.cFileName[0] == L'.') continue;
        WIN32_FIND_DATAW file{};
        HANDLE files = FindFirstFileW((saved_games + L"\\" + slot.cFileName + L"\\*" + kExtension).c_str(), &file);
        if (files == INVALID_HANDLE_VALUE) continue;
        do {
            if (file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            SaveFile s;
            s.relative = std::wstring(slot.cFileName) + L"\\" + file.cFileName;
            s.time = file.ftLastWriteTime;
            s.size = (static_cast<ULONGLONG>(file.nFileSizeHigh) << 32) | file.nFileSizeLow;
            out.push_back(s);
        } while (FindNextFileW(files, &file));
        FindClose(files);
    } while (FindNextFileW(slots, &slot));
    FindClose(slots);
    return out;
}

// Active Steam account's userdata\<account>\249130\remote\savedgames, or fallback save directories.
inline std::wstring SavedGamesDir() {
    const std::wstring userdata = SteamPath() + L"\\userdata";
    const DWORD active_user = ActiveSteamUserId();
    if (active_user != 0) {
        const std::wstring active_app = userdata + L"\\" + std::to_wstring(active_user) + L"\\" + kAppId;
        const std::wstring active_dir = active_app + L"\\remote\\savedgames";
        if (!ListSaves(active_dir).empty() || IsDir(active_app)) return active_dir;
    }

    std::wstring best, any;
    FILETIME best_time{};
    WIN32_FIND_DATAW account{};
    HANDLE accounts = FindFirstFileW((userdata + L"\\*").c_str(), &account);
    if (accounts != INVALID_HANDLE_VALUE) {
        do {
            if (!(account.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || account.cFileName[0] == L'.') continue;
            const std::wstring app_dir = userdata + L"\\" + account.cFileName + L"\\" + kAppId;
            if (!IsDir(app_dir)) continue;
            const std::wstring dir = app_dir + L"\\remote\\savedgames";
            if (any.empty()) any = dir;
            for (const SaveFile& s : ListSaves(dir)) {
                if (best.empty() || Newer(s.time, best_time)) {
                    best = dir;
                    best_time = s.time;
                }
            }
        } while (FindNextFileW(accounts, &account));
        FindClose(accounts);
    }
    if (!best.empty()) return best;

    // Non-Steam / emulator / retail fallback locations
    std::vector<std::wstring> fallbacks;
    const std::wstring appdata = EnvDir(L"APPDATA");
    const std::wstring localappdata = EnvDir(L"LOCALAPPDATA");
    if (!appdata.empty()) {
        fallbacks.push_back(appdata + L"\\Warner Bros. Interactive Entertainment\\LEGO MARVEL Super Heroes\\SavedGames");
        fallbacks.push_back(appdata + L"\\Goldberg SteamEmu Saves\\249130\\remote\\savedgames");
    }
    if (!localappdata.empty()) {
        fallbacks.push_back(localappdata + L"\\EMU\\Steam\\249130\\remote\\savedgames");
    }
    for (const auto& dir : fallbacks) {
        for (const SaveFile& s : ListSaves(dir)) {
            if (best.empty() || Newer(s.time, best_time)) {
                best = dir;
                best_time = s.time;
            }
        }
        if (any.empty() && IsDir(dir)) any = dir;
    }
    return !best.empty() ? best : any;
}

inline bool Newest(const std::wstring& saved_games, SaveFile* out) {
    bool found = false;
    for (const SaveFile& s : ListSaves(saved_games)) {
        if (!found || Newer(s.time, out->time)) {
            *out = s;
            found = true;
        }
    }
    return found;
}

inline bool ReadAll(const std::wstring& path, std::string* data) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 8 * 1024 * 1024;
    if (ok) {
        data->resize(static_cast<std::size_t>(size.QuadPart));
        DWORD read = 0;
        ok = ReadFile(file, data->data(), static_cast<DWORD>(data->size()), &read, nullptr) && read == data->size();
    }
    CloseHandle(file);
    return ok;
}

inline bool WriteAll(const std::wstring& path, const std::string& data) {
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) EnsureDirs(path.substr(0, slash));
    const std::wstring temp = path + L".mptmp";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(temp.c_str());
        return false;
    }
    return MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

inline bool CopySaves(const std::wstring& from, const std::wstring& to) {
    EnsureDirs(to);
    bool ok = true;
    for (const SaveFile& s : ListSaves(from)) {
        const std::size_t slash = s.relative.find(L'\\');
        EnsureDirs(to + L"\\" + s.relative.substr(0, slash));
        ok = CopyFileW((from + L"\\" + s.relative).c_str(), (to + L"\\" + s.relative).c_str(), FALSE) && ok;
    }
    return ok;
}

inline void DeleteSaves(const std::wstring& dir) {
    for (const SaveFile& s : ListSaves(dir)) DeleteFileW((dir + L"\\" + s.relative).c_str());
}

inline std::string Base64Encode(const std::string& in) {
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const unsigned v = (static_cast<unsigned char>(in[i]) << 16) | (static_cast<unsigned char>(in[i + 1]) << 8) |
                           static_cast<unsigned char>(in[i + 2]);
        out += table[v >> 18]; out += table[(v >> 12) & 63]; out += table[(v >> 6) & 63]; out += table[v & 63];
    }
    if (i < in.size()) {
        unsigned v = static_cast<unsigned char>(in[i]) << 16;
        if (i + 1 < in.size()) v |= static_cast<unsigned char>(in[i + 1]) << 8;
        out += table[v >> 18]; out += table[(v >> 12) & 63];
        out += i + 1 < in.size() ? table[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

inline bool Base64Decode(const std::string& in, std::string* out) {
    out->clear();
    unsigned buffer = 0;
    int bits = 0;
    for (char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
        else return false;
        buffer = (buffer << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            *out += static_cast<char>((buffer >> bits) & 0xFF);
        }
    }
    return !out->empty();
}

// Pending host save file written by the launcher before starting the game so the DLL can activate
// the virtual ISteamRemoteStorage overlay from frame 0 (before reaching the title screen).
inline std::wstring PendingSaveDataPath(const std::wstring& saves_dir) { return saves_dir + L"\\pending_host_save.bin"; }
inline std::wstring PendingSaveMetaPath(const std::wstring& saves_dir) { return saves_dir + L"\\pending_host_save.meta"; }

inline void ClearPendingHostSave(const std::wstring& saves_dir) {
    DeleteFileW(PendingSaveDataPath(saves_dir).c_str());
    DeleteFileW(PendingSaveMetaPath(saves_dir).c_str());
}

inline bool WritePendingHostSave(const std::wstring& saves_dir, const std::string& room, const std::string& relative,
                                 const std::string& data) {
    if (room.empty() || data.empty()) return false;
    EnsureDirs(saves_dir);
    std::string clean_room = room;
    for (char& c : clean_room) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::string meta = clean_room + "\n" + relative;
    return WriteAll(PendingSaveDataPath(saves_dir), data) && WriteAll(PendingSaveMetaPath(saves_dir), meta);
}

inline bool ReadPendingHostSave(const std::wstring& saves_dir, const std::string& expected_room, std::string* out_relative,
                                std::string* out_data) {
    std::string meta, data;
    if (!ReadAll(PendingSaveMetaPath(saves_dir), &meta) || !ReadAll(PendingSaveDataPath(saves_dir), &data)) return false;
    const std::size_t nl = meta.find('\n');
    if (nl == std::string::npos) return false;
    std::string room = meta.substr(0, nl);
    std::string want = expected_room;
    for (char& c : room) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (char& c : want) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (room.empty() || room != want) return false;
    if (out_relative) *out_relative = meta.substr(nl + 1);
    if (out_data) *out_data = std::move(data);
    return true;
}

// UTF-8 percent-encoding for the room in the URL and for a password that does not fit in a plain HTTP header.
inline std::string PercentEncode(const std::string& text) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.') {
            out += ch;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

// GET <server>/save?room=CODE. Returns HTTP status (200 = decoded save, 404 = not uploaded/empty room, 0 = connection error).
inline int FetchHostSaveHttp(const std::wstring& raw_server, const std::wstring& room, const std::wstring& password,
                             std::string* out_relative, std::string* out_data, std::string* out_error_body = nullptr,
                             int timeout_ms = 25000) {
    std::wstring server = raw_server;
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
    if (server.empty() || port == 0) return 0;

    const bool local = _wcsicmp(server.c_str(), L"localhost") == 0 || server.rfind(L"127.", 0) == 0 ||
                       server.rfind(L"192.168.", 0) == 0 || server.rfind(L"10.", 0) == 0;
    const DWORD access = local ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET session = WinHttpOpen(L"LegoMarvelMP/2", access, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) session = WinHttpOpen(L"LegoMarvelMP/2", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return 0;

    WinHttpSetTimeouts(session, 8000, timeout_ms, timeout_ms, timeout_ms);
    HINTERNET connect = WinHttpConnect(session, server.c_str(), port, 0);
    const std::wstring code = WideUtf8(PercentEncode(NarrowUtf8(room))); // the server trims and upper-cases it
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", (L"/save?room=" + code).c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)
                                : nullptr;
    int status = 0;
    // HTTP headers only carry ASCII safely: a password with accents goes percent-encoded in a header of its own.
    const bool ascii = std::all_of(password.begin(), password.end(), [](wchar_t c) { return c >= 32 && c < 127; });
    const std::wstring header = ascii ? L"x-room-pass: " + password
                                      : L"x-room-pass-utf8: " + WideUtf8(PercentEncode(NarrowUtf8(password)));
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
            std::string path = newline == std::string::npos ? std::string{} : body.substr(0, newline);
            for (char& c : path) if (c == '\\') c = '/';
            const bool safe = path.size() > 6 && (path.rfind("slot", 0) == 0 || path.rfind("Slot", 0) == 0) &&
                              path.find("..") == std::string::npos && std::count(path.begin(), path.end(), '/') == 1;
            std::string decoded;
            if (!safe || !Base64Decode(body.substr(newline + 1), &decoded)) {
                status = -1;
            } else {
                if (out_relative) *out_relative = path;
                if (out_data) *out_data = std::move(decoded);
            }
        } else if (out_error_body) {
            *out_error_body = body;
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return status;
}

} // namespace savefiles
