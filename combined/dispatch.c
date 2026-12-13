/*
 * One d3d11.dll for both of Wanszai's Sega Rally ports.
 *
 * The add-on for segarally.exe (MAME 0.150 based, ..\src\proxy.c) and the one for
 * srally_pc.exe (the decompiled port, ..\srallypc\proxy.c) are built into this one file
 * unchanged, their three public functions renamed (m2p_... and sp_...). When the DLL
 * loads it looks at the program that loaded it and from then on hands every call to
 * that program's add-on; the other one never runs.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wchar.h>
#include <string.h>

#define CREATE_DEVICE_ARGS IDXGIAdapter *ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, \
    const D3D_FEATURE_LEVEL *fl, UINT nfl, UINT sdk, ID3D11Device **dev, D3D_FEATURE_LEVEL *ofl, ID3D11DeviceContext **ctx
#define CREATE_SWAPCHAIN_ARGS IDXGIAdapter *ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT flags, \
    const D3D_FEATURE_LEVEL *fl, UINT nfl, UINT sdk, const DXGI_SWAP_CHAIN_DESC *scd, IDXGISwapChain **sc, \
    ID3D11Device **dev, D3D_FEATURE_LEVEL *ofl, ID3D11DeviceContext **ctx

BOOL WINAPI m2p_DllMain(HINSTANCE, DWORD, LPVOID);
HRESULT WINAPI m2p_Hook_D3D11CreateDevice(CREATE_DEVICE_ARGS);
HRESULT WINAPI m2p_Hook_D3D11CreateDeviceAndSwapChain(CREATE_SWAPCHAIN_ARGS);
BOOL WINAPI sp_DllMain(HINSTANCE, DWORD, LPVOID);
HRESULT WINAPI sp_Hook_D3D11CreateDevice(CREATE_DEVICE_ARGS);
HRESULT WINAPI sp_Hook_D3D11CreateDeviceAndSwapChain(CREATE_SWAPCHAIN_ARGS);

static int g_sp;            /* 1 = srally_pc.exe */

/* srally_pc.exe: by its name, or (if renamed) by its 3D shader's text in its read-only data */
static int is_srally_pc(void)
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, MAX_PATH);
    const wchar_t *name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    if (!_wcsnicmp(name, L"srally_pc", 9)) return 1;
    static const char SCENE[] = "float4 psms(PO i";
    HMODULE m = GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (memcmp(sec[i].Name, ".rdata", 6)) continue;
        const char *base = (const char *)m + sec[i].VirtualAddress;
        size_t len = sec[i].Misc.VirtualSize;
        for (size_t o = 0; o + sizeof SCENE <= len; o++)
            if (base[o] == 'f' && !memcmp(base + o, SCENE, sizeof SCENE - 1)) return 1;
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID res)
{
    if (reason == DLL_PROCESS_ATTACH) g_sp = is_srally_pc();
    return g_sp ? sp_DllMain(inst, reason, res) : m2p_DllMain(inst, reason, res);
}

HRESULT WINAPI Hook_D3D11CreateDevice(CREATE_DEVICE_ARGS)
{
    return g_sp ? sp_Hook_D3D11CreateDevice(ad, dt, sw, flags, fl, nfl, sdk, dev, ofl, ctx)
                : m2p_Hook_D3D11CreateDevice(ad, dt, sw, flags, fl, nfl, sdk, dev, ofl, ctx);
}

HRESULT WINAPI Hook_D3D11CreateDeviceAndSwapChain(CREATE_SWAPCHAIN_ARGS)
{
    return g_sp ? sp_Hook_D3D11CreateDeviceAndSwapChain(ad, dt, sw, flags, fl, nfl, sdk, scd, sc, dev, ofl, ctx)
                : m2p_Hook_D3D11CreateDeviceAndSwapChain(ad, dt, sw, flags, fl, nfl, sdk, scd, sc, dev, ofl, ctx);
}
