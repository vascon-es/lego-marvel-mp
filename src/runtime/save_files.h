#pragma once
// Where LEGO Marvel Super Heroes keeps its saves (Steam Cloud folder) and small helpers to copy them.
// Used by the DLL (the host uploads their save) and by the launcher (whoever joins plays on the host's save).
// Header only: the launcher is built from a single file.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")

namespace savefiles {

constexpr wchar_t kAppId[] = L"249130";
constexpr wchar_t kExtension[] = L".legomarvelsuperheroessavegamedata";

inline std::wstring SteamPath() {
    wchar_t buf[MAX_PATH]{};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
        buf[0]) {
        std::wstring path = buf;
        for (auto& c : path) if (c == L'/') c = L'\\';
        return path;
    }
    return L"C:\\Program Files (x86)\\Steam";
}

inline bool IsDir(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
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

// userdata\<account>\249130\remote\savedgames of the Steam account that saved last (the one playing on this PC).
// Empty if this PC never saved the game.
inline std::wstring SavedGamesDir() {
    const std::wstring userdata = SteamPath() + L"\\userdata";
    WIN32_FIND_DATAW account{};
    HANDLE accounts = FindFirstFileW((userdata + L"\\*").c_str(), &account);
    if (accounts == INVALID_HANDLE_VALUE) return {};
    std::wstring best, any;
    FILETIME best_time{};
    do {
        if (!(account.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || account.cFileName[0] == L'.') continue;
        const std::wstring dir = userdata + L"\\" + account.cFileName + L"\\" + kAppId + L"\\remote\\savedgames";
        if (!IsDir(userdata + L"\\" + account.cFileName + L"\\" + kAppId)) continue;
        if (any.empty()) any = dir;
        for (const SaveFile& s : ListSaves(dir)) {
            if (best.empty() || Newer(s.time, best_time)) {
                best = dir;
                best_time = s.time;
            }
        }
    } while (FindNextFileW(accounts, &account));
    FindClose(accounts);
    return best.empty() ? any : best;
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
    const std::size_t slash = path.find_last_of(L'\\');
    if (slash != std::wstring::npos) CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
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

// Copies every save file of one savedgames folder into another (slot folders included).
inline bool CopySaves(const std::wstring& from, const std::wstring& to) {
    CreateDirectoryW(to.c_str(), nullptr);
    bool ok = true;
    for (const SaveFile& s : ListSaves(from)) {
        const std::size_t slash = s.relative.find(L'\\');
        CreateDirectoryW((to + L"\\" + s.relative.substr(0, slash)).c_str(), nullptr);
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
        else if (c == '=' || c == '\r' || c == '\n') continue;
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

} // namespace savefiles
