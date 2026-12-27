#define WIN32_LEAN_AND_MEAN
#define DIRECTINPUT_VERSION 0x0800
#include <Windows.h>
#include <d3d9.h>
#include <dinput.h>

#include "runtime/overlay.h"
#include "runtime/mp_net.h"
#include "runtime/multiplayer.h"
#include "runtime/steam_save_hook.h"

#include <atomic>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dxguid.lib")

namespace runtime::overlay {
namespace {

std::atomic<bool> g_dead{false}; // the game is closing: stop using anything from the mod
LogFn g_log = nullptr;
const char* volatile g_stage = "início";
void SetStage(const char* stage) { g_stage = stage; }
void Report(const char* where, const char* what) {
    static unsigned count = 0;
    if (g_log && count < 20) {
        ++count;
        g_log(std::string("Erro evitado em ") + where + ": " + what);
    }
}

// ---- Minimal ID3DXFont (d3dx9_43.dll is already loaded by the game) ----
struct IFont : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDescA(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDescW(void*) = 0;
    virtual BOOL STDMETHODCALLTYPE GetTextMetricsA(void*) = 0;
    virtual BOOL STDMETHODCALLTYPE GetTextMetricsW(void*) = 0;
    virtual HDC STDMETHODCALLTYPE GetDC() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGlyphData(UINT, IDirect3DTexture9**, RECT*, POINT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE PreloadCharacters(UINT, UINT) = 0;
    virtual HRESULT STDMETHODCALLTYPE PreloadGlyphs(UINT, UINT) = 0;
    virtual HRESULT STDMETHODCALLTYPE PreloadTextA(LPCSTR, INT) = 0;
    virtual HRESULT STDMETHODCALLTYPE PreloadTextW(LPCWSTR, INT) = 0;
    virtual INT STDMETHODCALLTYPE DrawTextA(void*, LPCSTR, INT, LPRECT, DWORD, D3DCOLOR) = 0;
    virtual INT STDMETHODCALLTYPE DrawTextW(void*, LPCWSTR, INT, LPRECT, DWORD, D3DCOLOR) = 0;
    virtual HRESULT STDMETHODCALLTYPE OnLostDevice() = 0;
    virtual HRESULT STDMETHODCALLTYPE OnResetDevice() = 0;
};
using CreateFontFn = HRESULT(WINAPI*)(IDirect3DDevice9*, INT, UINT, UINT, UINT, BOOL, DWORD, DWORD, DWORD, DWORD,
                                      LPCWSTR, IFont**);

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using SetVsConstFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
using ChainPresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSwapChain9*, const RECT*, const RECT*, HWND, const RGNDATA*,
                                                   DWORD);
using GetStateFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPVOID);
using GetDataFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
constexpr int kReset = 16, kPresent = 17, kSetVsConst = 94, kChainPresent = 3, kGetState = 9, kGetData = 10;

ChainPresentFn g_chain_present = nullptr;
GetStateFn g_get_state_a = nullptr, g_get_state_w = nullptr;
GetDataFn g_get_data_a = nullptr, g_get_data_w = nullptr;
std::atomic<bool> g_installed{false};

template <typename Fn>
bool Patch(void** vtable, int index, void* hook, Fn* original) {
    if (vtable[index] == hook) return true;
    DWORD old = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *original = reinterpret_cast<Fn>(vtable[index]);
    vtable[index] = hook;
    VirtualProtect(&vtable[index], sizeof(void*), old, &old);
    return true;
}

std::wstring Wide(const std::string& text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}
std::string Utf8(const wchar_t* text, int n) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, text, n, nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, n, out.data(), size, nullptr, nullptr);
    return out;
}
void PopUtf8(std::string* s) {
    while (!s->empty()) {
        const unsigned char c = static_cast<unsigned char>(s->back());
        s->pop_back();
        if ((c & 0xC0) != 0x80) break;
    }
}

// ---- Camera matrix ----
// The game sends the (world x view x projection) matrix to the shaders. The scenery's one (world = identity) is the
// most repeated in a frame and projects P1 inside the screen: that is the view x projection used to place the names.
struct Candidate {
    float m[16];
    int conv = 0;
    int count = 0;
    UINT reg = 0;
};
Candidate g_cands[32];
int g_cand_count = 0;
DWORD g_render_thread = 0;
std::atomic<bool> g_has_probe{false};
float g_probe[3] = {};

std::recursive_mutex g_mutex; // chosen matrix, names, menu
float g_vp[16] = {};
int g_vp_conv = -1, g_vp_count = 0;
UINT g_vp_reg = 0;
ULONGLONG g_vp_time = 0;
std::string g_debug;
std::vector<Tag> g_tags;

bool Project(const float* m, int conv, const float p[3], float* sx, float* sy, float* sz, float* sw) {
    float c[4];
    for (int i = 0; i < 4; ++i) {
        c[i] = conv == 0 ? m[i * 4 + 0] * p[0] + m[i * 4 + 1] * p[1] + m[i * 4 + 2] * p[2] + m[i * 4 + 3]
                         : p[0] * m[0 + i] + p[1] * m[4 + i] + p[2] * m[8 + i] + m[12 + i];
    }
    if (!(c[3] > 0.05f)) return false;
    *sx = c[0] / c[3];
    *sy = c[1] / c[3];
    *sz = c[2] / c[3];
    *sw = c[3];
    return std::isfinite(*sx) && std::isfinite(*sy);
}

void Consider(UINT reg, const float* m) {
    if (g_cand_count >= 32) {
        // only search among the existing ones
    }
    float p[3] = {g_probe[0], g_probe[1], g_probe[2]};
    for (int conv = 0; conv < 2; ++conv) {
        // perspective: the w row/column is not (0,0,0,1)
        const float a = conv == 0 ? m[12] : m[3], b = conv == 0 ? m[13] : m[7], c = conv == 0 ? m[14] : m[11];
        if (std::fabs(a) + std::fabs(b) + std::fabs(c) < 0.1f) continue;
        float sx, sy, sz, sw;
        if (!Project(m, conv, p, &sx, &sy, &sz, &sw)) continue;
        if (sw < 1.0f || sw > 150.0f || std::fabs(sx) > 1.0f || std::fabs(sy) > 1.0f || sz < -1.05f || sz > 1.05f) continue;
        for (int i = 0; i < g_cand_count; ++i) {
            if (g_cands[i].conv == conv && g_cands[i].reg == reg && std::memcmp(g_cands[i].m, m, 64) == 0) {
                ++g_cands[i].count;
                return;
            }
        }
        if (g_cand_count < 32) {
            Candidate& cand = g_cands[g_cand_count++];
            std::memcpy(cand.m, m, 64);
            cand.conv = conv;
            cand.count = 1;
            cand.reg = reg;
        }
        return;
    }
}

void EndFrameMatrices() {
    int best = -1;
    for (int i = 0; i < g_cand_count; ++i)
        if (best < 0 || g_cands[i].count > g_cands[best].count) best = i;
    std::lock_guard lock(g_mutex);
    if (best >= 0) {
        std::memcpy(g_vp, g_cands[best].m, 64);
        g_vp_conv = g_cands[best].conv;
        g_vp_count = g_cands[best].count;
        g_vp_reg = g_cands[best].reg;
        g_vp_time = GetTickCount64();
    }
    char line[256];
    g_debug = "candidatos " + std::to_string(g_cand_count) + ":";
    for (int i = 0; i < g_cand_count && i < 8; ++i) {
        std::snprintf(line, sizeof(line), " [c%u conv%d x%d]", g_cands[i].reg, g_cands[i].conv, g_cands[i].count);
        g_debug += line;
    }
    g_cand_count = 0;
}

void ConsiderCall(UINT reg, const float* data, UINT count) {
    if (g_dead) return;
    if (data && count >= 4 && g_has_probe.load(std::memory_order_relaxed) &&
        (g_render_thread == 0 || g_render_thread == GetCurrentThreadId())) {
        for (UINT off = 0; off + 4 <= count && off < 12; off += 4) Consider(reg + off, data + off * 4);
    }
}

// ---- Menu ----
enum Field { kRoom, kName, kPassword, kChat, kPlayers, kFieldCount };
struct Ui {
    bool open = false;
    int field = kRoom;
    std::string edit[4];
    int sel = 0;
    std::string notice;
    ULONGLONG notice_until = 0;
    bool apply = false;
    bool saw_key = false;
    unsigned chat_seen = 0;
    ULONGLONG chat_until = 0;
} g_ui;
ApplyFn g_apply = nullptr;
std::string g_pending_copy; // F5: copied outside the lock (Windows sends messages to the window while copying)
unsigned g_frames = 0, g_draws = 0, g_keys = 0;
std::string g_draw_fail;
unsigned g_bb_w = 0, g_bb_h = 0;
HWND g_window = nullptr;
WNDPROC g_old_proc = nullptr;
std::vector<int> g_menu_ids; // ids in menu order (to select/kick)

void Notice(const std::string& text) {
    g_ui.notice = text;
    g_ui.notice_until = GetTickCount64() + 4000;
}

void OpenMenu(bool open) {
    g_ui.open = open;
    if (open) {
        g_ui.edit[kRoom] = mp_net::RoomCode();
        g_ui.edit[kName] = mp_net::SelfName();
        g_ui.edit[kPassword] = mp_net::RoomPassword();
    }
}

void CopyText(const std::string& text) {
    const std::wstring w = Wide(text);
    if (!OpenClipboard(g_window)) return;
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (mem) {
        std::memcpy(GlobalLock(mem), w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    }
    CloseClipboard();
}

void KeyDown(WPARAM key) {
    std::lock_guard lock(g_mutex);
    if (key == VK_F1) {
        OpenMenu(!g_ui.open);
        return;
    }
    if (!g_ui.open) return;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    switch (key) {
    case VK_ESCAPE: OpenMenu(false); break;
    case VK_TAB: g_ui.field = (g_ui.field + (shift ? kFieldCount - 1 : 1)) % kFieldCount; break;
    case VK_UP:
        if (g_ui.field == kPlayers && g_ui.sel > 0) --g_ui.sel;
        else if (g_ui.field != kPlayers) g_ui.field = (g_ui.field + kFieldCount - 1) % kFieldCount;
        break;
    case VK_DOWN:
        if (g_ui.field == kPlayers) ++g_ui.sel;
        else g_ui.field = (g_ui.field + 1) % kFieldCount;
        break;
    case VK_BACK:
        if (g_ui.field < kPlayers) PopUtf8(&g_ui.edit[g_ui.field]);
        break;
    case VK_RETURN:
        if (g_ui.field <= kPassword) {
            if (g_ui.edit[kRoom].empty()) { Notice("Type the room name."); break; }
            g_ui.apply = true;
            Notice("Joining room " + g_ui.edit[kRoom] + "...");
        } else if (g_ui.field == kChat) {
            if (!g_ui.edit[kChat].empty()) mp_net::SendChat(g_ui.edit[kChat]);
            g_ui.edit[kChat].clear();
        } else if (g_ui.sel >= 0 && g_ui.sel < static_cast<int>(g_menu_ids.size())) {
            mp_net::PingPeer(g_menu_ids[g_ui.sel]);
            Notice("Measuring ping...");
        }
        break;
    case VK_F2:
        mp_net::SetP2P(!mp_net::P2PEnabled());
        Notice(mp_net::P2PEnabled() ? "P2P on." : "P2P off (everything through the server).");
        break;
    case VK_F3:
        if (mp_net::OwnerId() != 0 && mp_net::OwnerId() == mp_net::SelfId()) {
            mp_net::SetRoomLocked(!mp_net::RoomLocked());
            Notice(mp_net::RoomLocked() ? "Room locked: nobody new can join." : "Room unlocked.");
        } else {
            Notice("Only the room owner can lock it.");
        }
        break;
    case VK_DELETE:
        if (g_ui.field == kPlayers && g_ui.sel >= 0 && g_ui.sel < static_cast<int>(g_menu_ids.size())) {
            if (mp_net::OwnerId() == mp_net::SelfId()) {
                mp_net::Kick(g_menu_ids[g_ui.sel]);
                Notice("Player kicked.");
            } else {
                Notice("Only the room owner can kick.");
            }
        }
        break;
    case VK_F5: {
        std::string invite = mp_net::RoomCode();
        if (!mp_net::RoomPassword().empty()) invite += " (password: " + mp_net::RoomPassword() + ")";
        g_pending_copy = invite;
        Notice("Code copied: " + invite);
        break;
    }
    default: break;
    }
}

void Char(wchar_t ch) {
    std::lock_guard lock(g_mutex);
    if (!g_ui.open || ch < 32 || g_ui.field >= kPlayers) return;
    std::string& text = g_ui.edit[g_ui.field];
    const size_t limit = g_ui.field == kChat ? 120 : (g_ui.field == kPassword ? 64 : 24);
    if (text.size() < limit) text += Utf8(&ch, 1);
}

LRESULT WndProcImpl(HWND window, UINT msg, WPARAM wparam, LPARAM lparam);
LRESULT CALLBACK WndProc(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_dead) return CallWindowProcW(g_old_proc, window, msg, wparam, lparam);
    try {
        SetStage("janela");
        return WndProcImpl(window, msg, wparam, lparam);
    } catch (const std::exception& e) {
        Report("janela", e.what());
    } catch (...) {
        Report("janela", "?");
    }
    return CallWindowProcW(g_old_proc, window, msg, wparam, lparam);
}
LRESULT WndProcImpl(HWND window, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        bool open;
        {
            std::lock_guard lock(g_mutex);
            g_ui.saw_key = true;
            ++g_keys;
            open = g_ui.open;
        }
        if ((wparam == VK_F1 && !(lparam & (1 << 30))) || open) {
            if (wparam != VK_F1 || !(lparam & (1 << 30))) KeyDown(wparam);
            std::string copy;
            {
                std::lock_guard lock(g_mutex);
                copy.swap(g_pending_copy);
            }
            if (!copy.empty()) CopyText(copy);
            return 0;
        }
        break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (wparam == VK_F1) return 0;
        if (MenuOpen()) return 0;
        break;
    case WM_CHAR:
        if (MenuOpen()) {
            Char(static_cast<wchar_t>(wparam));
            return 0;
        }
        break;
    default: break;
    }
    return CallWindowProcW(g_old_proc, window, msg, wparam, lparam);
}

// ---- Game keyboard (DirectInput): with the menu open the character does not get the keys ----
std::mutex g_kb_mutex;
std::map<void*, bool> g_is_keyboard;
bool IsKeyboard(void* device) {
    std::lock_guard lock(g_kb_mutex);
    auto it = g_is_keyboard.find(device);
    if (it != g_is_keyboard.end()) return it->second;
    DIDEVCAPS caps{sizeof(caps)};
    bool kb = false;
    if (SUCCEEDED(static_cast<IDirectInputDevice8W*>(device)->GetCapabilities(&caps)))
        kb = GET_DIDEVICE_TYPE(caps.dwDevType) == DI8DEVTYPE_KEYBOARD;
    g_is_keyboard[device] = kb;
    return kb;
}
HRESULT Filter(void* device, HRESULT hr, DWORD size, LPVOID data) {
    if (g_dead) return hr;
    if (SUCCEEDED(hr) && data && size == 256 && MenuOpen()) std::memset(data, 0, size);
    (void)device;
    return hr;
}
HRESULT STDMETHODCALLTYPE HookGetStateA(void* d, DWORD size, LPVOID data) { return Filter(d, g_get_state_a(d, size, data), size, data); }
HRESULT STDMETHODCALLTYPE HookGetStateW(void* d, DWORD size, LPVOID data) { return Filter(d, g_get_state_w(d, size, data), size, data); }
HRESULT FilterData(void* device, HRESULT hr, LPDIDEVICEOBJECTDATA data, LPDWORD count) {
    if (g_dead) return hr;
    if (SUCCEEDED(hr) && data && count && *count && MenuOpen() && IsKeyboard(device)) *count = 0;
    return hr;
}
HRESULT STDMETHODCALLTYPE HookGetDataA(void* d, DWORD s, LPDIDEVICEOBJECTDATA data, LPDWORD n, DWORD f) {
    return FilterData(d, g_get_data_a(d, s, data, n, f), data, n);
}
HRESULT STDMETHODCALLTYPE HookGetDataW(void* d, DWORD s, LPDIDEVICEOBJECTDATA data, LPDWORD n, DWORD f) {
    return FilterData(d, g_get_data_w(d, s, data, n, f), data, n);
}

// ---- Drawing ----
IFont* g_font = nullptr;
IFont* g_font_big = nullptr;
IFont* g_font_tag = nullptr;
IDirect3DStateBlock9* g_block = nullptr;
ULONGLONG g_font_retry = 0; // creating the fonts failed: when to try again (0 = never failed)
ULONGLONG g_last_draw = 0;

void ReleaseAll(bool lost_only) {
    if (g_block) { g_block->Release(); g_block = nullptr; }
    for (IFont* f : {g_font, g_font_big, g_font_tag}) {
        if (f) f->OnLostDevice();
    }
    if (!lost_only) {
        for (IFont** f : {&g_font, &g_font_big, &g_font_tag}) {
            if (*f) { (*f)->Release(); *f = nullptr; }
        }
    }
}

bool MakeFonts(IDirect3DDevice9* device) {
    if (g_font) return true;
    if (g_font_retry && GetTickCount64() < g_font_retry) return false;
    HMODULE d3dx = GetModuleHandleW(L"d3dx9_43.dll");
    if (!d3dx) d3dx = LoadLibraryW(L"d3dx9_43.dll");
    auto create = d3dx ? reinterpret_cast<CreateFontFn>(GetProcAddress(d3dx, "D3DXCreateFontW")) : nullptr;
    if (!create) { g_font_retry = GetTickCount64() + 5000; return false; }
    create(device, 20, 0, FW_SEMIBOLD, 1, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
           DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI", &g_font);
    create(device, 28, 0, FW_BOLD, 1, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
           DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI", &g_font_big);
    create(device, 22, 0, FW_BOLD, 1, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
           DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI", &g_font_tag);
    if (!g_font || !g_font_big || !g_font_tag) { // e.g. the device was lost at that moment: try again later
        for (IFont** f : {&g_font, &g_font_big, &g_font_tag}) {
            if (*f) { (*f)->Release(); *f = nullptr; }
        }
        g_font_retry = GetTickCount64() + 5000;
        return false;
    }
    return true;
}

struct Vertex { float x, y, z, rhw; D3DCOLOR color; };
void Box(IDirect3DDevice9* device, float x, float y, float w, float h, D3DCOLOR color) {
    Vertex v[4] = {{x, y, 0, 1, color}, {x + w, y, 0, 1, color}, {x, y + h, 0, 1, color}, {x + w, y + h, 0, 1, color}};
    device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vertex));
}
int TextWidth(IFont* font, const std::wstring& text) {
    RECT r{0, 0, 0, 0};
    font->DrawTextW(nullptr, text.c_str(), -1, &r, DT_CALCRECT | DT_SINGLELINE, 0);
    return r.right - r.left;
}
void Text(IFont* font, const std::wstring& text, int x, int y, D3DCOLOR color) {
    RECT shadow{x + 2, y + 2, x + 4000, y + 200};
    font->DrawTextW(nullptr, text.c_str(), -1, &shadow, DT_NOCLIP | DT_SINGLELINE, 0xC0000000);
    RECT r{x, y, x + 4000, y + 200};
    font->DrawTextW(nullptr, text.c_str(), -1, &r, DT_NOCLIP | DT_SINGLELINE, color);
}

void SetupStates(IDirect3DDevice9* device) {
    device->SetVertexShader(nullptr);
    device->SetPixelShader(nullptr);
    device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    device->SetTexture(0, nullptr);
    device->SetRenderState(D3DRS_ZENABLE, FALSE);
    device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    device->SetRenderState(D3DRS_FOGENABLE, FALSE);
    device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    device->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
}

// Server refusal codes are Portuguese words in the protocol; show them in English.
std::string RefusedText(const std::string& code) {
    if (code == "senha") return "wrong password";
    if (code == "trancada") return "the room is locked";
    if (code == "expulso") return "you were kicked from this room";
    if (code == "versao") return "different mod version";
    if (code == "cheia") return "the room is full (16 players)";
    return code;
}

const char* NatText(mp_net::Nat nat) {
    switch (nat) {
    case mp_net::Nat::kTesting: return "testing...";
    case mp_net::Nat::kOpen: return "open (P2P should work)";
    case mp_net::Nat::kSymmetric: return "symmetric (P2P unlikely, uses the server)";
    case mp_net::Nat::kBlocked: return "UDP blocked (uses the server)";
    default: return "no UDP";
    }
}

void DrawTags(IDirect3DDevice9* device, int width, int height) {
    float vp[16];
    int conv;
    std::vector<Tag> tags;
    {
        std::lock_guard lock(g_mutex);
        if (g_vp_conv < 0 || GetTickCount64() - g_vp_time > 500) return;
        std::memcpy(vp, g_vp, 64);
        conv = g_vp_conv;
        tags = g_tags;
    }
    for (const Tag& tag : tags) {
        const float p[3] = {tag.x, tag.y, tag.z};
        float sx, sy, sz, sw;
        if (!Project(vp, conv, p, &sx, &sy, &sz, &sw) || sw > 120.0f) continue;
        if (std::fabs(sx) > 1.1f || std::fabs(sy) > 1.1f) continue;
        const int x = static_cast<int>((sx * 0.5f + 0.5f) * width);
        const int y = static_cast<int>((0.5f - sy * 0.5f) * height);
        const std::wstring name = Wide(tag.name.empty() ? "Player" : tag.name);
        const int w = TextWidth(g_font_tag, name);
        Box(device, static_cast<float>(x - w / 2 - 8), static_cast<float>(y - 30), static_cast<float>(w + 16), 28.0f,
            0x99000000);
        Text(g_font_tag, name, x - w / 2, y - 28, 0xFFFFE14D);
    }
}

void DrawChatNotice(IDirect3DDevice9* device, int height) {
    const unsigned seq = mp_net::ChatSeq();
    const ULONGLONG now = GetTickCount64();
    bool show;
    {
        std::lock_guard lock(g_mutex);
        if (seq != g_ui.chat_seen) {
            g_ui.chat_seen = seq;
            g_ui.chat_until = now + 8000;
        }
        show = now < g_ui.chat_until && !g_ui.open;
    }
    if (!show) return;
    auto chat = mp_net::Chat();
    const int lines = std::min<int>(4, static_cast<int>(chat.size()));
    if (lines == 0) return;
    const int y0 = height - 120 - lines * 24;
    Box(device, 16, static_cast<float>(y0 - 6), 620, static_cast<float>(lines * 24 + 12), 0x88000000);
    for (int i = 0; i < lines; ++i) {
        const auto& line = chat[chat.size() - lines + i];
        Text(g_font, Wide(line.name + ": " + line.text), 26, y0 + i * 24, line.self ? 0xFFB0E0FF : 0xFFFFFFFF);
    }
}

// Host's save arrived with the game already running: it is only opened from the title screen. Shown until the game
// reads it (steam_save clears the flag on the FileRead of the save).
constexpr wchar_t kHostSaveBanner[] =
    L"Save do Host recebido! Volte ao Menu Principal -> Continuar Jogo (Slot 1) para entrar no mundo do Host";
void DrawHostSaveBanner(IDirect3DDevice9* device, int width) {
    if (!steam_save::HostSaveBannerPending()) return;
    const int w = TextWidth(g_font, kHostSaveBanner) + 32;
    const int x = std::max(8, (width - w) / 2), y = 64;
    Box(device, static_cast<float>(x), static_cast<float>(y), static_cast<float>(w), 38, 0xE0B01C24);
    Text(g_font, kHostSaveBanner, x + 16, y + 8, 0xFFFFFFFF);
}

void DrawMenu(IDirect3DDevice9* device, int width, int height) {
    Ui ui;
    {
        std::lock_guard lock(g_mutex);
        ui = g_ui;
    }
    const ULONGLONG now = GetTickCount64();
    if (!ui.open) {
        if (now < ui.notice_until) {
            const std::wstring n = Wide(ui.notice);
            Box(device, 16, 16, static_cast<float>(TextWidth(g_font, n) + 24), 34, 0xAA000000);
            Text(g_font, n, 28, 22, 0xFFFFFFFF);
        }
        return;
    }
    const auto info = mp_net::GetNetInfo();
    const auto peers = mp_net::Peers();
    const auto remote = multiplayer::RemotePlayers();
    const int self = mp_net::SelfId(), owner = mp_net::OwnerId();
    const int panel_w = std::min(760, width - 40);
    const int x0 = (width - panel_w) / 2, y0 = std::max(20, height / 2 - 330);
    const int panel_h = std::min(660, height - 40);
    Box(device, static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(panel_w),
        static_cast<float>(panel_h), 0xE0101828);
    Box(device, static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(panel_w), 44, 0xFFB01C24);
    Text(g_font_big, L"LEGO Marvel Multiplayer", x0 + 16, y0 + 6, 0xFFFFFFFF);
    Text(g_font, L"F1 fecha", x0 + panel_w - 100, y0 + 12, 0xFFFFE0E0);

    int y = y0 + 56;
    const int x = x0 + 18;
    auto line = [&](const std::string& text, D3DCOLOR color = 0xFFFFFFFF) {
        Text(g_font, Wide(text), x, y, color);
        y += 26;
    };
    char buf[256];
    const std::string refused = mp_net::RefusedCode();
    if (!refused.empty()) {
        line("Refused by the server: " + RefusedText(refused), 0xFFFF7070);
    } else if (info.connected) {
        std::snprintf(buf, sizeof(buf), "Connected to the server  |  ping %d ms", info.server_rtt_ms);
        line(buf, 0xFF80FF80);
    } else {
        line("Connecting to the server... (the free server can take up to 1 minute to wake up)", 0xFFFFD060);
    }
    std::snprintf(buf, sizeof(buf), "Room code: %s   %s   %s   %s", mp_net::RoomCode().c_str(),
                  mp_net::RoomPassword().empty() ? "(no password)" : "(password)",
                  mp_net::RoomLocked() ? "[LOCKED]" : "",
                  steam_save::IsVirtualHostSaveActive() ? "[Save: host's, Slot 1]" : "[Save: your own]");
    line(buf, 0xFFFFE14D);
    if (steam_save::HostSaveBannerPending())
        line("Save do Host recebido! Volte ao Menu Principal -> Continuar Jogo (Slot 1) para entrar no mundo do Host", 0xFFFF9090);
    std::snprintf(buf, sizeof(buf), "P2P: %s  |  NAT: %s  |  direct %d/%d", info.p2p_on ? "on" : "off",
                  NatText(info.nat), info.direct, info.peers);
    line(buf);
    y += 6;

    // editable fields
    const char* labels[4] = {"Room", "Nick", "Pass", "Chat"};
    for (int f = 0; f < 4; ++f) {
        const bool active = ui.field == f;
        Box(device, static_cast<float>(x - 6), static_cast<float>(y - 2), static_cast<float>(panel_w - 24), 26,
            active ? 0x66FFFFFF : 0x22FFFFFF);
        std::string value = ui.edit[f];
        if (f == kPassword && !value.empty()) value = std::string(value.size(), '*');
        if (active && (now / 500) % 2 == 0) value += "_";
        std::snprintf(buf, sizeof(buf), "%-6s %s", labels[f], value.c_str());
        line(buf, active ? 0xFFFFFFFF : 0xFFC8C8C8);
    }
    y += 6;

    // players
    std::snprintf(buf, sizeof(buf), "Players (%d/16):", static_cast<int>(peers.size()) + 1);
    line(buf, 0xFFFFE14D);
    std::vector<int> ids;
    line("  " + mp_net::SelfName() + " (you)" + (owner == self && self ? "  [owner]" : ""), 0xFFB0E0FF);
    for (const auto& peer : peers) {
        std::string character, level;
        for (const auto& r : remote) {
            if (r.id == peer.id) {
                character = r.state.character;
                level = r.state.level;
            }
        }
        const size_t colon = level.find(':');
        if (colon != std::string::npos) level = level.substr(colon + 1);
        const auto ping = mp_net::LastPing(peer.id);
        std::string ping_text;
        if (ping.valid && ping.pending) ping_text = "  measuring...";
        else if (ping.valid) {
            std::snprintf(buf, sizeof(buf), "  ping %d ms%s", ping.direct_ms >= 0 ? ping.direct_ms : ping.server_ms,
                          ping.direct_ms >= 0 ? " direct" : " server");
            ping_text = buf;
        }
        const bool selected = ui.field == kPlayers && ui.sel == static_cast<int>(ids.size());
        std::snprintf(buf, sizeof(buf), "%s %s  -  %s  -  %s  -  %s%s%s", selected ? ">" : " ", peer.name.c_str(),
                      character.empty() ? "?" : character.c_str(), level.empty() ? "not in a level" : level.c_str(),
                      peer.direct ? "P2P" : "server", ping_text.c_str(), peer.id == owner ? "  [owner]" : "");
        if (y < y0 + panel_h - 170) line(buf, selected ? 0xFFFFFFFF : 0xFFD0D0D0);
        ids.push_back(peer.id);
    }
    {
        std::lock_guard lock(g_mutex);
        g_menu_ids = ids;
        if (g_ui.sel >= static_cast<int>(ids.size())) g_ui.sel = std::max(0, static_cast<int>(ids.size()) - 1);
    }

    // chat
    y = std::max(y + 6, y0 + panel_h - 160);
    auto chat = mp_net::Chat();
    const int lines = std::min<int>(3, static_cast<int>(chat.size()));
    for (int i = 0; i < lines; ++i) {
        const auto& c = chat[chat.size() - lines + i];
        line(c.name + ": " + c.text, c.self ? 0xFFB0E0FF : 0xFFFFFFFF);
    }
    y = y0 + panel_h - 78;
    if (now < ui.notice_until) line(ui.notice, 0xFF80FF80);
    y = y0 + panel_h - 52;
    line("Tab/arrows: field  |  Enter: join room / send chat / measure ping  |  Esc: close", 0xFF9AA4B8);
    line("F2: toggle P2P  |  F3: lock room (owner)  |  Del: kick (owner)  |  F5: copy invite", 0xFF9AA4B8);
}

void HookWindow(IDirect3DDevice9* device, HWND hint) {
    if (g_old_proc) return;
    D3DDEVICE_CREATION_PARAMETERS cp{};
    HWND window = SUCCEEDED(device->GetCreationParameters(&cp)) ? cp.hFocusWindow : nullptr;
    if (!window) window = hint;
    if (!window) return;
    g_window = window;
    g_old_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WndProc)));
}

void FrameImpl(IDirect3DDevice9* device, HWND hint);
void Frame(IDirect3DDevice9* device, HWND hint) {
    if (g_dead) return;
    try {
        SetStage("desenho");
        FrameImpl(device, hint);
    } catch (const std::exception& e) {
        Report("desenho", e.what());
    } catch (...) {
        Report("desenho", "?");
    }
}
void FrameImpl(IDirect3DDevice9* device, HWND hint) {
    if (!device) return;
    ++g_frames;
    g_render_thread = GetCurrentThreadId();
    EndFrameMatrices();
    const ULONGLONG now = GetTickCount64();
    g_last_draw = now;
    HookWindow(device, hint);
    static bool greeted = false;
    if (!greeted) {
        greeted = true;
        std::lock_guard lock(g_mutex);
        Notice("Multiplayer on in room " + mp_net::RoomCode() + "  -  press F1 to see the room");
        g_ui.notice_until = GetTickCount64() + 10000;
    }
    if (!MakeFonts(device)) { g_draw_fail = "fonte"; return; }
    if (!g_block && FAILED(device->CreateStateBlock(D3DSBT_ALL, &g_block))) { g_draw_fail = "stateblock"; return; }
    IDirect3DSurface9* back = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) || !back) { g_draw_fail = "backbuffer"; return; }
    ++g_draws;
    D3DSURFACE_DESC desc{};
    back->GetDesc(&desc);
    g_bb_w = desc.Width;
    g_bb_h = desc.Height;
    g_block->Capture();
    IDirect3DSurface9* old_target = nullptr;
    device->GetRenderTarget(0, &old_target);
    device->SetRenderTarget(0, back);
    D3DVIEWPORT9 viewport{0, 0, desc.Width, desc.Height, 0.0f, 1.0f};
    device->SetViewport(&viewport);
    if (SUCCEEDED(device->BeginScene())) {
        SetupStates(device);
        const int w = static_cast<int>(desc.Width), h = static_cast<int>(desc.Height);
        DrawTags(device, w, h);
        SetupStates(device);
        DrawChatNotice(device, h);
        SetupStates(device);
        DrawHostSaveBanner(device, w);
        SetupStates(device);
        DrawMenu(device, w, h);
        device->EndScene();
    }
    device->SetRenderTarget(0, old_target ? old_target : back);
    if (old_target) old_target->Release();
    back->Release();
    g_block->Apply();
}

PresentFn g_present_orig[4] = {};
ResetFn g_reset_orig[4] = {};
SetVsConstFn g_set_vs_orig[4] = {};
template <int N>
HRESULT STDMETHODCALLTYPE HookPresentN(IDirect3DDevice9* device, const RECT* src, const RECT* dst, HWND window,
                                       const RGNDATA* dirty) {
    Frame(device, window);
    return g_present_orig[N](device, src, dst, window, dirty);
}
template <int N>
HRESULT STDMETHODCALLTYPE HookResetN(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* params) {
    if (g_dead) return g_reset_orig[N](device, params);
    ReleaseAll(true);
    const HRESULT hr = g_reset_orig[N](device, params);
    for (IFont* f : {g_font, g_font_big, g_font_tag}) {
        if (f) f->OnResetDevice();
    }
    return hr;
}
template <int N>
HRESULT STDMETHODCALLTYPE HookSetVsConstN(IDirect3DDevice9* device, UINT reg, const float* data, UINT count) {
    ConsiderCall(reg, data, count);
    return g_set_vs_orig[N](device, reg, data, count);
}
void* g_present_hooks[4] = {&HookPresentN<0>, &HookPresentN<1>, &HookPresentN<2>, &HookPresentN<3>};
void* g_reset_hooks[4] = {&HookResetN<0>, &HookResetN<1>, &HookResetN<2>, &HookResetN<3>};
void* g_set_vs_hooks[4] = {&HookSetVsConstN<0>, &HookSetVsConstN<1>, &HookSetVsConstN<2>, &HookSetVsConstN<3>};

HRESULT STDMETHODCALLTYPE HookChainPresent(IDirect3DSwapChain9* chain, const RECT* src, const RECT* dst, HWND window,
                                           const RGNDATA* dirty, DWORD flags) {
    IDirect3DDevice9* device = nullptr;
    if (SUCCEEDED(chain->GetDevice(&device)) && device) {
        Frame(device, window);
        device->Release();
    }
    return g_chain_present(chain, src, dst, window, dirty, flags);
}
bool InstallInput() {
    HMODULE dinput = LoadLibraryW(L"dinput8.dll");
    using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
    auto create = dinput ? reinterpret_cast<CreateFn>(GetProcAddress(dinput, "DirectInput8Create")) : nullptr;
    if (!create) return false;
    bool ok = false;
    IDirectInput8W* di_w = nullptr;
    if (SUCCEEDED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W,
                         reinterpret_cast<void**>(&di_w), nullptr)) && di_w) {
        IDirectInputDevice8W* kb = nullptr;
        if (SUCCEEDED(di_w->CreateDevice(GUID_SysKeyboard, &kb, nullptr)) && kb) {
            void** vt = *reinterpret_cast<void***>(kb);
            ok = Patch(vt, kGetState, reinterpret_cast<void*>(&HookGetStateW), &g_get_state_w);
            ok = Patch(vt, kGetData, reinterpret_cast<void*>(&HookGetDataW), &g_get_data_w) && ok;
            kb->Release();
        }
        di_w->Release();
    }
    IDirectInput8A* di_a = nullptr;
    if (SUCCEEDED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8A,
                         reinterpret_cast<void**>(&di_a), nullptr)) && di_a) {
        IDirectInputDevice8A* kb = nullptr;
        if (SUCCEEDED(di_a->CreateDevice(GUID_SysKeyboard, &kb, nullptr)) && kb) {
            void** vt = *reinterpret_cast<void***>(kb);
            // A and W may share the same table: do not install twice
            if (vt[kGetState] != reinterpret_cast<void*>(&HookGetStateW)) {
                Patch(vt, kGetState, reinterpret_cast<void*>(&HookGetStateA), &g_get_state_a);
                Patch(vt, kGetData, reinterpret_cast<void*>(&HookGetDataA), &g_get_data_a);
            }
            kb->Release();
        }
        di_a->Release();
    }
    return ok;
}

// The game's device may be another d3d9 class (e.g. "pure device"), with another method table.
// Creates temporary devices in each mode and hooks every table (without touching the game's objects).
std::map<void*, int> g_patched_tables;
std::string g_find_log;

// Detour at the start of the d3d9 function (the device's method table gets restored by the game/d3d9).
// If the function already starts with a jmp (Steam overlay), chain: the original becomes that jmp's target.
bool Detour(void* function, void* hook, void** original) {
    auto* code = static_cast<unsigned char*>(function);
    if (code[0] == 0xE9 && *reinterpret_cast<std::int32_t*>(code + 1) ==
                               static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(hook) -
                                                         reinterpret_cast<std::uintptr_t>(code) - 5))
        return true; // already ours
    size_t copy = 0;
    if (code[0] == 0xE9) copy = 0;
    else if (code[0] == 0x6A && code[2] == 0xB8) copy = 7;        // push imm8; mov eax, imm32
    else if (code[0] == 0x8B && code[1] == 0xFF && code[2] == 0x55 && code[3] == 0x8B && code[4] == 0xEC) copy = 5;
    else if (code[0] == 0x68 && code[5] == 0x68) copy = 10;      // push imm32; push imm32
    else return false;
    if (copy == 0) {
        *original = code + 5 + *reinterpret_cast<std::int32_t*>(code + 1);
    } else {
        auto* stub = static_cast<unsigned char*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!stub) return false;
        std::memcpy(stub, code, copy);
        stub[copy] = 0xE9;
        *reinterpret_cast<std::int32_t*>(stub + copy + 1) =
            static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(code + copy) - reinterpret_cast<std::uintptr_t>(stub + copy + 5));
        *original = stub;
    }
    DWORD old = 0;
    if (!VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old)) return false;
    code[0] = 0xE9;
    *reinterpret_cast<std::int32_t*>(code + 1) =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(hook) - reinterpret_cast<std::uintptr_t>(code) - 5);
    for (size_t i = 5; i < copy; ++i) code[i] = 0x90;
    VirtualProtect(code, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 16);
    return true;
}

std::map<void*, int> g_detoured;
bool PatchDevice(IDirect3DDevice9* device) {
    void** vt = *reinterpret_cast<void***>(device);
    void* fns[3] = {vt[kPresent], vt[kReset], vt[kSetVsConst]};
    if (g_detoured.count(fns[0])) return true;
    const int slot = static_cast<int>(g_detoured.size());
    if (slot >= 4) return false;
    bool ok = Detour(fns[0], g_present_hooks[slot], reinterpret_cast<void**>(&g_present_orig[slot]));
    ok = Detour(fns[1], g_reset_hooks[slot], reinterpret_cast<void**>(&g_reset_orig[slot])) && ok;
    ok = Detour(fns[2], g_set_vs_hooks[slot], reinterpret_cast<void**>(&g_set_vs_orig[slot])) && ok;
    g_detoured[fns[0]] = slot;
    char buf[96];
    std::snprintf(buf, sizeof(buf), " %08X:%s", static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(fns[0])),
                  ok ? "ok" : "falhou");
    {
        std::lock_guard lock(g_mutex);
        g_find_log += buf;
    }
    return ok;
}

using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                                   IDirect3DDevice9**);
CreateDeviceFn g_create_device = nullptr;
std::mutex g_patch_mutex;
HRESULT STDMETHODCALLTYPE HookCreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND window, DWORD flags,
                                           D3DPRESENT_PARAMETERS* params, IDirect3DDevice9** out) {
    const HRESULT hr = g_create_device(d3d, adapter, type, window, flags, params, out);
    if (SUCCEEDED(hr) && out && *out) {
        std::lock_guard lock(g_patch_mutex);
        PatchDevice(*out);
        g_installed = true;
    }
    return hr;
}

} // namespace

namespace {
// Temporary devices in each mode (the game may have created its own before the DLL came in).
int PatchTempDevices() {
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) return 0;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MarvelMPOverlay";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr,
                                  wc.hInstance, nullptr);
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = window;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    int patched = 0;
    const DWORD modes[] = {D3DCREATE_SOFTWARE_VERTEXPROCESSING, D3DCREATE_HARDWARE_VERTEXPROCESSING,
                           D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_PUREDEVICE,
                           D3DCREATE_MIXED_VERTEXPROCESSING};
    for (DWORD mode : modes) {
        for (DWORD mt : {0ul, static_cast<unsigned long>(D3DCREATE_MULTITHREADED)}) {
            IDirect3DDevice9* device = nullptr;
            std::lock_guard lock(g_patch_mutex);
            if (SUCCEEDED(g_create_device(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                          mode | mt | D3DCREATE_FPU_PRESERVE, &pp, &device)) && device) {
                if (PatchDevice(device)) ++patched;
                device->Release();
            }
        }
    }
    if (!patched) {
        // Fullscreen game already created: a real device cannot be made. The null reference one uses the same d3d9
        // code for Present/Reset/constants and needs no graphics card.
        IDirect3DDevice9* device = nullptr;
        std::lock_guard lock(g_patch_mutex);
        if (SUCCEEDED(g_create_device(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, window,
                                      D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &pp, &device)) &&
            device) {
            if (PatchDevice(device)) ++patched;
            device->Release();
        }
    }
    d3d->Release();
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return patched;
}
DWORD WINAPI TempDevicesThread(void*) {
    for (int i = 0; i < 60 && !g_dead; ++i) {
        if (PatchTempDevices() > 0) return 0;
        for (int wait = 0; wait < 30 && !g_dead; ++wait) Sleep(100); // 3 s, but the game closing ends it at once
    }
    return 0;
}
} // namespace

bool Install(std::string* error) {
    if (g_installed.load()) return true;
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        if (error) *error = "Direct3DCreate9 falhou";
        return false;
    }
    // Device created by the game from now on: hooks straight on its table.
    const bool ok =
        Patch(*reinterpret_cast<void***>(d3d), 16, reinterpret_cast<void*>(&HookCreateDevice), &g_create_device);
    d3d->Release();
    if (!ok) {
        if (error) *error = "VirtualProtect na tabela do IDirect3D9 falhou";
        return false;
    }
    HANDLE thread = CreateThread(nullptr, 0, TempDevicesThread, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
    if (!InstallInput() && error) *error = "teclado (DirectInput) não bloqueado com o menu aberto";
    g_installed = true;
    return true;
}

bool Installed() { return g_installed.load(); }
void SetLog(LogFn fn) { g_log = fn; }
void Shutdown() {
    g_dead = true;
    if (g_window && g_old_proc) SetWindowLongPtrW(g_window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_old_proc));
}
bool ShuttingDown() { return g_dead; }
unsigned RenderedFrames() { return *static_cast<volatile unsigned*>(&g_frames); }
void Stage(const char* stage) { SetStage(stage); }
const char* LastStage() { return g_stage; }
void SetApplyCallback(ApplyFn fn) { g_apply = fn; }

void SetProbe(float x, float y, float z) {
    g_probe[0] = x;
    g_probe[1] = y;
    g_probe[2] = z;
    g_has_probe = true;
}

void SetTags(std::vector<Tag> tags) {
    std::lock_guard lock(g_mutex);
    g_tags = std::move(tags);
}

bool MenuOpen() {
    std::lock_guard lock(g_mutex);
    return g_ui.open;
}

void GameTickImpl();
void GameTick() {
    if (g_dead) return;
    try {
        SetStage("menu (tique)");
        GameTickImpl();
    } catch (const std::exception& e) {
        Report("menu (tique)", e.what());
    } catch (...) {
        Report("menu (tique)", "?");
    }
}
void GameTickImpl() {
    // If the window gets no WM_KEYDOWN (exclusive keyboard), read F1 directly.
    static bool f1_was = false;
    bool saw_key;
    {
        std::lock_guard lock(g_mutex);
        saw_key = g_ui.saw_key;
    }
    const bool f1 = (GetAsyncKeyState(VK_F1) & 0x8000) != 0 && GetForegroundWindow() == g_window && g_window;
    if (!saw_key && f1 && !f1_was) KeyDown(VK_F1);
    f1_was = f1;

    std::string room, name, password;
    {
        std::lock_guard lock(g_mutex);
        if (!g_ui.apply) return;
        g_ui.apply = false;
        room = g_ui.edit[kRoom];
        name = g_ui.edit[kName];
        password = g_ui.edit[kPassword];
    }
    if (g_apply) g_apply(room, name, password);
}

std::string DebugText() {
    std::lock_guard lock(g_mutex);
    char buf[512];
    float sx = 0, sy = 0, sz = 0, sw = 0;
    const bool ok = g_vp_conv >= 0 && Project(g_vp, g_vp_conv, g_probe, &sx, &sy, &sz, &sw);
    std::snprintf(buf, sizeof(buf), "matriz c%u conv%d x%d (há %llums); P1 na tela %s (%.3f, %.3f) z %.3f w %.2f; nomes %d; ",
                  g_vp_reg, g_vp_conv, g_vp_count, static_cast<unsigned long long>(GetTickCount64() - g_vp_time),
                  ok ? "sim" : "não", sx, sy, sz, sw, static_cast<int>(g_tags.size()));
    char extra[200];
    std::snprintf(extra, sizeof(extra), " | quadros %u desenhos %u teclas %u janela %p menu %d falha %s", g_frames,
                  g_draws, g_keys, static_cast<void*>(g_window), g_ui.open ? 1 : 0, (g_draw_fail + " bb " + std::to_string(g_bb_w) + "x" + std::to_string(g_bb_h)).c_str());
    return buf + g_debug + " | tabelas:" + g_find_log + extra;
}

} // namespace runtime::overlay
