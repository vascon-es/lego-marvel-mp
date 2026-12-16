#pragma once
// In-memory ISteamRemoteStorage virtual overlay for LEGO Marvel Super Heroes (Steam build).
// Lets joiners play on the room owner's save without touching or corrupting their real Steam Cloud
// files or remotecache.vdf, and lets the host read/capture their live Steam Cloud save directly.

#include <cstdint>
#include <functional>
#include <string>

namespace runtime::steam_save {

using LogFn = std::function<void(const std::string&)>;

// Hooks LEGOMARVEL.exe's SteamRemoteStorage IAT entry. Safe to call multiple times.
bool Install(LogFn log = {});

// Activates virtual host-save mode for `room`: presents `data` as Slot 1 in ISteamRemoteStorage
// and redirects all save writes/deletes to virtual memory so the local player's real saves are untouched.
void SetVirtualHostSave(const std::string& room, const std::string& relative_path, const std::string& data);

// Disables virtual host-save mode and immediately exposes the player's real Steam Cloud saves again.
void ClearVirtualHostSave();

bool IsVirtualHostSaveActive();
std::string ActiveHostSaveRoom();

// Reads the local player's newest real save (bypassing any active virtual save).
// Uses live ISteamRemoteStorage caches/reads when available.
// `out_relative` is formatted like "slot1/game1.legomarvelsuperheroessavegamedata".
bool ReadRealNewestSave(std::string* out_relative, std::string* out_data, std::string* out_key = nullptr);

} // namespace runtime::steam_save
