#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <d3d9.h>

#include "runtime/frame_hook.h"

#include <atomic>
#include <cstdint>
#include <cstring>

#pragma comment(lib, "d3d9.lib")
#pragma comment(lib, "user32.lib")

namespace runtime::frame_hook {
namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using EndSceneFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using ChainPresentFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSwapChain9*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
constexpr int kPresentIndex = 17, kEndSceneIndex = 42, kChainPresentIndex = 3;

PresentFn g_present = nullptr;
EndSceneFn g_end_scene = nullptr;
ChainPresentFn g_chain_present = nullptr;
void (*volatile g_callback)() = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_busy{false};
unsigned (*volatile g_frame_counter)() = nullptr; // frames the game has drawn (overlay), if known

// The character stage (0x798DD0) runs several times per drawn frame (sub-stages). The callback runs at most once
// per drawn frame (when the overlay's frame counter is moving) and never sooner than 4 ms after the previous run,
// timed with QueryPerformanceCounter (GetTickCount64 moves in ~16 ms steps: a 10 ms gate on it skipped frames).
LARGE_INTEGER g_qpc_freq{};
LONGLONG g_last_call = 0, g_counter_moved_at = 0;
unsigned g_counter_seen = 0, g_counter_at_call = 0;
void Frame() {
    auto callback = g_callback;
    if (!callback) return;
    if (!g_qpc_freq.QuadPart) QueryPerformanceFrequency(&g_qpc_freq);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const LONGLONG min_gap = g_qpc_freq.QuadPart / 250; // 4 ms
    if (now.QuadPart - g_last_call < min_gap) return;
    unsigned frame = 0;
    bool counter_alive = false;
    if (auto counter = g_frame_counter) {
        frame = counter();
        if (frame != g_counter_seen) {
            g_counter_seen = frame;
            g_counter_moved_at = now.QuadPart;
        }
        counter_alive = now.QuadPart - g_counter_moved_at < g_qpc_freq.QuadPart / 2; // drew a frame in the last 0.5 s
        if (counter_alive && frame == g_counter_at_call) return; // already ran for this drawn frame
    }
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return;
    g_last_call = now.QuadPart;
    g_counter_at_call = frame;
    callback();
    g_busy = false;
}

HRESULT STDMETHODCALLTYPE HookPresent(IDirect3DDevice9* device, const RECT* src, const RECT* dst, HWND window,
                                      const RGNDATA* dirty) {
    Frame();
    return g_present(device, src, dst, window, dirty);
}

HRESULT STDMETHODCALLTYPE HookEndScene(IDirect3DDevice9* device) {
    Frame();
    return g_end_scene(device);
}

HRESULT STDMETHODCALLTYPE HookChainPresent(IDirect3DSwapChain9* chain, const RECT* src, const RECT* dst, HWND window,
                                           const RGNDATA* dirty, DWORD flags) {
    Frame();
    return g_chain_present(chain, src, dst, window, dirty, flags);
}

template <typename Fn>
bool Patch(void** vtable, int index, void* replacement, Fn* original) {
    DWORD old = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *original = reinterpret_cast<Fn>(vtable[index]);
    vtable[index] = replacement;
    VirtualProtect(&vtable[index], sizeof(void*), old, &old);
    return true;
}

// --- Inline hook on the ApiCharacterManager update (VA 0x798DD0 in this build) ---
// First instruction: cmp byte ptr ds:[abs32],0 (7 bytes, absolute address already relocated).
constexpr std::uintptr_t kVaCharacterStage = 0x798DD0;
std::uint8_t* g_trampoline = nullptr;
void* g_resume = nullptr;

void __cdecl GameFrame() { Frame(); }

__declspec(naked) void StageStub() {
    __asm {
        pushad
        pushfd
        call GameFrame
        popfd
        popad
        jmp dword ptr [g_resume]
    }
}

bool InstallGameHook(std::string* error) {
    auto* target = reinterpret_cast<std::uint8_t*>(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) +
                                                   kVaCharacterStage - 0x400000);
    const bool chained = target[0] == 0xE9; // another copy of the DLL already detoured this function
    if (!chained && (target[0] != 0x80 || target[1] != 0x3D || target[6] != 0x00)) {
        if (error) *error = "bytes inesperados em 0x798DD0";
        return false;
    }
    g_trampoline = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_trampoline) return false;
    if (chained) {
        const std::uintptr_t previous = reinterpret_cast<std::uintptr_t>(target + 5) + *reinterpret_cast<std::int32_t*>(target + 1);
        g_trampoline[0] = 0xE9;
        *reinterpret_cast<std::int32_t*>(g_trampoline + 1) =
            static_cast<std::int32_t>(previous - reinterpret_cast<std::uintptr_t>(g_trampoline + 5));
    } else {
        std::memcpy(g_trampoline, target, 7);
        g_trampoline[7] = 0xE9;
        *reinterpret_cast<std::int32_t*>(g_trampoline + 8) =
            static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(target + 7) - reinterpret_cast<std::uintptr_t>(g_trampoline + 12));
    }
    g_resume = g_trampoline;
    DWORD old = 0;
    if (!VirtualProtect(target, 7, PAGE_EXECUTE_READWRITE, &old)) return false;
    target[0] = 0xE9;
    *reinterpret_cast<std::int32_t*>(target + 1) =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&StageStub) - reinterpret_cast<std::uintptr_t>(target + 5));
    if (!chained) {
        target[5] = 0x90;
        target[6] = 0x90;
    }
    VirtualProtect(target, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, 7);
    return true;
}

} // namespace

bool Install(void (*callback)(), std::string* error) {
    g_callback = callback;
    if (g_installed.load()) return true;
    // Preferred: the game's own update loop (runs even if the D3D9 Present is not found).
    if (InstallGameHook(error)) {
        g_installed = true;
        return true;
    }

    // A temporary device in a hidden window just to find the d3d9.dll vtable.
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        if (error) *error = "Direct3DCreate9 falhou";
        return false;
    }
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MarvelMPFrameHook";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr,
                                  wc.hInstance, nullptr);
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = window;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    IDirect3DDevice9* device = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                   D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_DISABLE_DRIVER_MANAGEMENT, &pp, &device);
    if (FAILED(hr)) {
        hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, window, D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                               &pp, &device);
    }
    bool ok = false;
    if (SUCCEEDED(hr) && device) {
        void** vtable = *reinterpret_cast<void***>(device);
        ok = Patch(vtable, kPresentIndex, reinterpret_cast<void*>(&HookPresent), &g_present);
        ok = Patch(vtable, kEndSceneIndex, reinterpret_cast<void*>(&HookEndScene), &g_end_scene) || ok;
        IDirect3DSwapChain9* chain = nullptr;
        if (SUCCEEDED(device->GetSwapChain(0, &chain)) && chain) {
            void** chain_vtable = *reinterpret_cast<void***>(chain);
            ok = Patch(chain_vtable, kChainPresentIndex, reinterpret_cast<void*>(&HookChainPresent), &g_chain_present) || ok;
            chain->Release();
        }
        if (!ok && error) *error = "VirtualProtect na vtable falhou";
        device->Release();
    } else if (error) {
        *error = "CreateDevice temporário falhou";
    }
    d3d->Release();
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    g_installed = ok;
    return ok;
}

bool Installed() { return g_installed.load(); }

void SetFrameCounter(unsigned (*counter)()) { g_frame_counter = counter; }

} // namespace runtime::frame_hook
