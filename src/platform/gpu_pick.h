#pragma once
// Which graphics card Direct3D runs on. Asked for no adapter, Windows gives the one that drives the main monitor: on a
// laptop that is the processor's own graphics, even with a GeForce or Radeon next to it. The game and its shader step
// ask for the high-performance one instead, so both prepare shaders for the same driver.
#include <cstdlib>
#include <cwctype>
#include <string>

#include <d3d11.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

namespace platform {

// Settings > Display > Graphics has a choice for this exe: Windows' default adapter then follows it.
inline bool WindowsHasGpuChoice() {
    wchar_t exe[1024]{};
    if (const DWORD n = GetModuleFileNameW(nullptr, exe, 1024); !n || n >= 1024)
        return false;
    wchar_t v[512]{};
    DWORD size = sizeof(v) - sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", exe, RRF_RT_REG_SZ,
                     nullptr, v, &size) != ERROR_SUCCESS)
        return false;
    const std::wstring s = v; // "GpuPreference=2;" (0: let Windows decide), other settings in the same value
    const size_t at = s.find(L"GpuPreference=");
    return at != std::wstring::npos && s[at + 14] != L'0';
}

// The adapter to create the device on; null: Windows' default (its own setting for this exe, Wine / DXVK, an old
// Windows, or nothing better found). MUA3_GPU=<part of a card's name> picks by name, MUA3_GPU=default takes the default.
inline Microsoft::WRL::ComPtr<IDXGIAdapter1> PickAdapter() {
    using Microsoft::WRL::ComPtr;
    std::wstring want;
    if (const char* e = std::getenv("MUA3_GPU"))
        for (; *e; e++)
            want += wchar_t(std::towlower(wint_t(static_cast<unsigned char>(*e))));
    if (want == L"default" || GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") ||
        (want.empty() && WindowsHasGpuChoice()))
        return nullptr;
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return nullptr;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                                   IID_PPV_ARGS(a.ReleaseAndGetAddressOf())));
         i++) {
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            continue;
        std::wstring name = d.Description;
        for (wchar_t& c : name)
            c = wchar_t(std::towlower(c));
        if (want.empty() || name.find(want) != std::wstring::npos)
            return a;
    }
    return nullptr;
}

// D3D11CreateDevice's driver type that goes with PickAdapter's answer.
inline D3D_DRIVER_TYPE DriverTypeFor(IDXGIAdapter* a) {
    return a ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
}

} // namespace platform
