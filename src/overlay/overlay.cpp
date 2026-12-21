// bup_overlay.dll: Explorer icon overlay handlers.
//
// A green dot marks files that are backed up, an orange dot files that are
// new or changed since the last backup. Explorer asks each of the two COM
// classes "is this path a member?". The code runs inside explorer.exe and in
// every program that shows a file dialog, so nothing may throw or block.
#include "common/util.h"
#include "common/os_win.h"
#include "overlay/overlay_ids.h"
#include "overlay/overlay_state.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shlwapi.h>

#include <mutex>
#include <new>
#include <string>

static HINSTANCE g_dll;
static volatile LONG g_refs;

struct Handler {
    const wchar_t* name;
    const wchar_t* clsid;
    const wchar_t* description;
    OverlayState state;
    int icon;      // index of the icon resource (see overlay.rc)
};

static const Handler HANDLERS[] = {
    {BUP_OVERLAY_OK_NAME, BUP_OVERLAY_OK_CLSID, L"bup overlay: backed up", OVERLAY_OK, 0},
    {BUP_OVERLAY_PENDING_NAME, BUP_OVERLAY_PENDING_CLSID, L"bup overlay: backup pending", OVERLAY_PENDING, 1},
};

// Explorer asks both handlers about the same path in turn.
static OverlayState cached_state(const std::wstring& path)
{
    static std::mutex mu;
    static std::wstring last_path;
    static OverlayState last_state;
    static ULONGLONG last_time;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (path == last_path && GetTickCount64() - last_time < 100) return last_state;
    }
    OverlayState s = overlay_state(normalize_path(os_utf8(path)));
    std::lock_guard<std::mutex> lk(mu);
    last_path = path;
    last_state = s;
    last_time = GetTickCount64();
    return s;
}

class Overlay : public IShellIconOverlayIdentifier {
public:
    explicit Overlay(const Handler* handler) : h(handler) { InterlockedIncrement(&g_refs); }

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_IShellIconOverlayIdentifier) return E_NOINTERFACE;
        *out = static_cast<IShellIconOverlayIdentifier*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return (ULONG)n;
    }

    STDMETHODIMP IsMemberOf(LPCWSTR path, DWORD) override
    {
        try {
            // Ordinary drive and network paths only, not "::{GUID}" shell items.
            if (!path || !path[0] || !path[1] || PathIsRelativeW(path)) return S_FALSE;
            return cached_state(path) == h->state ? S_OK : S_FALSE;
        } catch (...) {
            return S_FALSE;
        }
    }
    STDMETHODIMP GetOverlayInfo(LPWSTR file, int max, int* index, DWORD* flags) override
    {
        if (!file || !index || !flags || max <= 0) return E_POINTER;
        DWORD n = GetModuleFileNameW(g_dll, file, (DWORD)max);
        if (n == 0 || n >= (DWORD)max) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        *index = h->icon;
        *flags = ISIOI_ICONFILE | ISIOI_ICONINDEX;
        return S_OK;
    }
    // 0 is the highest priority. An item can show one overlay only; let
    // version control overlays win where both apply.
    STDMETHODIMP GetPriority(int* p) override
    {
        if (!p) return E_POINTER;
        *p = 50 + h->icon;
        return S_OK;
    }

private:
    virtual ~Overlay() { InterlockedDecrement(&g_refs); }
    const Handler* h;
    LONG refs = 1;
};

class Factory : public IClassFactory {
public:
    explicit Factory(const Handler* handler) : h(handler) { InterlockedIncrement(&g_refs); }
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_IClassFactory) return E_NOINTERFACE;
        *out = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override
    {
        LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return (ULONG)n;
    }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        Overlay* o = new (std::nothrow) Overlay(h);
        if (!o) return E_OUTOFMEMORY;
        HRESULT hr = o->QueryInterface(iid, out);
        o->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override
    {
        if (lock) InterlockedIncrement(&g_refs);
        else InterlockedDecrement(&g_refs);
        return S_OK;
    }

private:
    virtual ~Factory() { InterlockedDecrement(&g_refs); }
    const Handler* h;
    LONG refs = 1;
};

BOOL APIENTRY DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_dll = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    for (const Handler& h : HANDLERS) {
        CLSID id;
        if (CLSIDFromString(h.clsid, &id) != S_OK || id != clsid) continue;
        Factory* f = new (std::nothrow) Factory(&h);
        if (!f) return E_OUTOFMEMORY;
        HRESULT hr = f->QueryInterface(iid, out);
        f->Release();
        return hr;
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow() { return g_refs == 0 ? S_OK : S_FALSE; }

// ---- registration (needs administrator rights) -----------------------------------------

static LONG set_value(const std::wstring& key, const wchar_t* name, const std::wstring& value)
{
    return RegSetKeyValueW(HKEY_LOCAL_MACHINE, key.c_str(), name, REG_SZ, value.c_str(),
                           (DWORD)((value.size() + 1) * sizeof(wchar_t)));
}

static std::wstring clsid_key(const Handler& h) { return std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + h.clsid; }
static std::wstring overlay_key(const Handler& h) { return std::wstring(BUP_OVERLAY_REG_PATH L"\\") + h.name; }

STDAPI DllUnregisterServer()
{
    LONG rc = ERROR_SUCCESS;
    for (const Handler& h : HANDLERS)
        for (const std::wstring& key : {overlay_key(h), clsid_key(h)}) {
            LONG e = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key.c_str());
            if (e != ERROR_SUCCESS && e != ERROR_FILE_NOT_FOUND) rc = e;
        }
    return HRESULT_FROM_WIN32(rc);
}

STDAPI DllRegisterServer()
{
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(g_dll, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    for (const Handler& h : HANDLERS) {
        LONG e = set_value(clsid_key(h), nullptr, h.description);
        if (e == ERROR_SUCCESS) e = set_value(clsid_key(h) + L"\\InprocServer32", nullptr, path);
        if (e == ERROR_SUCCESS) e = set_value(clsid_key(h) + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
        if (e == ERROR_SUCCESS) e = set_value(overlay_key(h), nullptr, h.clsid);
        if (e != ERROR_SUCCESS) {
            DllUnregisterServer();
            return HRESULT_FROM_WIN32(e);
        }
    }
    return S_OK;
}
