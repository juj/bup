// Loads bup_overlay.dll the way Explorer does and asks it about paths.
//
//   bup_overlay_probe DLL PATH...     prints "none", "ok" or "pending" per path
//   bup_overlay_probe DLL --serve     same, for paths read from stdin (UTF-8)
//   bup_overlay_probe DLL --info      icons, priorities
//   bup_overlay_probe DLL --shell PATH...  what the Windows shell itself shows
//   bup_overlay_probe DLL --register  registers and unregisters in a scratch
//                                     key below HKCU, printing what was written
#include "common/os.h"
#include "common/os_win.h"
#include "overlay/overlay_ids.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <commoncontrols.h>

#include <functional>
#include <iostream>
#include <string>

typedef HRESULT(STDAPICALLTYPE* GetClassObjectFn)(REFCLSID, REFIID, void**);
typedef HRESULT(STDAPICALLTYPE* RegisterFn)();

static IShellIconOverlayIdentifier* create(GetClassObjectFn get, const wchar_t* clsid)
{
    CLSID id;
    IClassFactory* f = nullptr;
    IShellIconOverlayIdentifier* o = nullptr;
    if (CLSIDFromString(clsid, &id) != S_OK || get(id, IID_IClassFactory, (void**)&f) != S_OK) return nullptr;
    f->CreateInstance(nullptr, IID_IShellIconOverlayIdentifier, (void**)&o);
    f->Release();
    return o;
}

static void dump_key(HKEY root, const std::wstring& path)
{
    HKEY k;
    if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    wchar_t name[512], data[1024];
    for (DWORD i = 0;; i++) {
        DWORD nl = 512, dl = sizeof data - 2;
        memset(data, 0, sizeof data);
        if (RegEnumValueW(k, i, name, &nl, nullptr, nullptr, (BYTE*)data, &dl) != ERROR_SUCCESS) break;
        printf("%s [%s] = %s\n", os_utf8(path).c_str(), os_utf8(name).c_str(), os_utf8(data).c_str());
    }
    for (DWORD i = 0;; i++) {
        DWORD nl = 512;
        if (RegEnumKeyExW(k, i, name, &nl, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        dump_key(root, path.empty() ? name : path + L"\\" + name);
    }
    RegCloseKey(k);
}

static int test_registration(HMODULE dll)
{
    std::wstring scratch = L"Software\\bup_overlay_test_" + std::to_wstring(GetCurrentProcessId());
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, scratch.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k,
                        nullptr) != ERROR_SUCCESS)
        return 1;
    // From here on this process sees the scratch key as HKEY_LOCAL_MACHINE.
    // Never go on without that: it would register the DLL for real.
    if (RegOverridePredefKey(HKEY_LOCAL_MACHINE, k) != ERROR_SUCCESS) return 1;
    HRESULT reg = ((RegisterFn)GetProcAddress(dll, "DllRegisterServer"))();
    printf("register 0x%08lx\n", (unsigned long)reg);
    dump_key(k, L"");
    HRESULT unreg = ((RegisterFn)GetProcAddress(dll, "DllUnregisterServer"))();
    printf("unregister 0x%08lx\n", (unsigned long)unreg);
    dump_key(k, L"");
    RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    RegCloseKey(k);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    return 0;
}

// Asks the Windows shell itself which overlay it draws for each path. The
// shell of this process sees a scratch registry in which only bup's handlers
// are registered.
static int test_shell(HMODULE dll, const std::vector<std::string>& paths)
{
    std::wstring scratch = L"Software\\bup_overlay_test_" + std::to_wstring(GetCurrentProcessId());
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, scratch.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &k, nullptr) !=
        ERROR_SUCCESS)
        return 1;
    if (RegOverridePredefKey(HKEY_LOCAL_MACHINE, k) != ERROR_SUCCESS) return 1;  // would register for real
    ((RegisterFn)GetProcAddress(dll, "DllRegisterServer"))();
    // COM does not follow the redirection, so the classes go to the user's own
    // registry for the moment. Volatile: gone after logoff even if we crash.
    wchar_t dll_path[MAX_PATH];
    GetModuleFileNameW(dll, dll_path, MAX_PATH);
    static const wchar_t* CLSIDS[] = {BUP_OVERLAY_OK_CLSID, BUP_OVERLAY_PENDING_CLSID};
    for (const wchar_t* c : CLSIDS) {
        HKEY ck;
        std::wstring path = std::wstring(L"Software\\Classes\\CLSID\\") + c + L"\\InprocServer32";
        if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &ck,
                            nullptr) != ERROR_SUCCESS)
            continue;
        RegSetKeyValueW(ck, nullptr, nullptr, REG_SZ, dll_path, (DWORD)((wcslen(dll_path) + 1) * sizeof(wchar_t)));
        RegSetKeyValueW(ck, nullptr, L"ThreadingModel", REG_SZ, L"Apartment", 20);
        RegCloseKey(ck);
    }
    // FileIconInit(TRUE): gives this process the full set of system icons.
    if (auto init = (BOOL(WINAPI*)(BOOL))GetProcAddress(GetModuleHandleW(L"shell32.dll"), MAKEINTRESOURCEA(660))) init(TRUE);
    IImageList* images = nullptr;
    SHGetImageList(SHIL_SMALL, IID_PPV_ARGS(&images));
    for (const std::string& p : paths) {
        SHFILEINFOW fi = {};
        SHGetFileInfoW(os_wide(p).c_str(), 0, &fi, sizeof fi, SHGFI_ICON | SHGFI_SMALLICON | SHGFI_OVERLAYINDEX);
        int overlay = (int)((unsigned)fi.iIcon >> 24), image = -1;
        // Tell the overlays apart by the colour in the middle of the dot.
        COLORREF color = 0;
        if (overlay && images && SUCCEEDED(images->GetOverlayImage(overlay, &image))) {
            HDC dc = CreateCompatibleDC(nullptr);
            BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), 16, -16, 1, 32}};
            void* bits;
            HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            SelectObject(dc, bmp);
            IMAGELISTDRAWPARAMS dp = {};
            dp.cbSize = sizeof dp;
            dp.i = image;
            dp.hdcDst = dc;
            dp.rgbBk = CLR_NONE;
            dp.fStyle = ILD_TRANSPARENT;
            images->Draw(&dp);
            color = GetPixel(dc, 4, 12);
            DeleteDC(dc);
            DeleteObject(bmp);
        }
        int r = GetRValue(color), g = GetGValue(color);
        printf("%s\n", !overlay ? "none" : g > 140 && r < 90 ? "ok" : r > 200 && g > 100 && g < 180 ? "pending" : "other");
        fflush(stdout);
    }
    for (const wchar_t* c : CLSIDS)
        RegDeleteTreeW(HKEY_CURRENT_USER, (std::wstring(L"Software\\Classes\\CLSID\\") + c).c_str());
    RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    RegCloseKey(k);
    RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
    return 0;
}

int main(int argc, char** argv)
{
    os_init_process();
    std::vector<std::string> args = os_args(argc, argv);
    if (args.size() < 2) return 2;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HMODULE dll = LoadLibraryW(os_wide_native(args[0]).c_str());
    if (!dll) {
        fprintf(stderr, "cannot load %s: %s\n", args[0].c_str(), os_win_error_str(GetLastError()).c_str());
        return 1;
    }
    if (args[1] == "--register") return test_registration(dll);
    GetClassObjectFn get = (GetClassObjectFn)GetProcAddress(dll, "DllGetClassObject");
    if (args[1] == "--shell") return test_shell(dll, std::vector<std::string>(args.begin() + 2, args.end()));
    IShellIconOverlayIdentifier* ok = create(get, BUP_OVERLAY_OK_CLSID);
    IShellIconOverlayIdentifier* pending = create(get, BUP_OVERLAY_PENDING_CLSID);
    if (!ok || !pending) return 1;
    auto query = [&](const std::string& path) {
        std::wstring w = os_wide(path);
        LARGE_INTEGER a, b, f;
        QueryPerformanceCounter(&a);
        bool is_ok = ok->IsMemberOf(w.c_str(), 0) == S_OK, is_pending = pending->IsMemberOf(w.c_str(), 0) == S_OK;
        QueryPerformanceCounter(&b);
        QueryPerformanceFrequency(&f);
        printf("%s %lld\n", is_ok && is_pending ? "BOTH" : is_ok ? "ok" : is_pending ? "pending" : "none",
               (long long)((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart));
        fflush(stdout);
    };
    if (args[1] == "--info") {
        for (IShellIconOverlayIdentifier* o : {ok, pending}) {
            wchar_t file[MAX_PATH];
            int index = -1, prio = -1;
            DWORD flags = 0;
            HICON icon = nullptr;
            HRESULT hr = o->GetOverlayInfo(file, MAX_PATH, &index, &flags);
            o->GetPriority(&prio);
            ExtractIconExW(file, index, nullptr, &icon, 1);
            printf("hr=%ld index=%d flags=%lu priority=%d icon=%s file=%s\n", (long)hr, index, flags, prio,
                   icon ? "yes" : "no", os_utf8(file).c_str());
        }
    } else if (args[1] == "--serve") {
        std::string line;
        while (std::getline(std::cin, line)) query(line);
    } else {
        for (size_t i = 1; i < args.size(); i++) query(args[i]);
    }
    ok->Release();
    pending->Release();
    return 0;
}
