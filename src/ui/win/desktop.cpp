// Desktop integration on Windows: Start menu shortcuts, start at login, and
// installation of the Explorer icon overlays.
#include "common/log.h"
#include "common/os_win.h"
#include "common/util.h"
#include "overlay/overlay_ids.h"
#include "ui/app.h"
#include "ui/win/ui_win.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

// ---- shortcuts --------------------------------------------------------------------

static std::string programs_dir()
{
    std::string appdata = os_env("APPDATA");
    if (appdata.empty()) appdata = home_dir() + "/AppData/Roaming";
    return normalize_path(appdata) + "/Microsoft/Windows/Start Menu/Programs";
}

static std::string launcher_path() { return programs_dir() + "/bup backup.lnk"; }
static std::string autostart_path() { return programs_dir() + "/Startup/bup backup.lnk"; }

static HRESULT create_shortcut(const std::string& path, const wchar_t* args)
{
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&link);
    if (FAILED(hr)) return hr;
    std::string exe = os_self_exe();
    link->SetPath(os_wide_native(exe).c_str());
    link->SetWorkingDirectory(os_wide_native(path_dirname(exe)).c_str());
    link->SetArguments(args);
    link->SetDescription(L"Continuous backups to your bup silos");
    IPersistFile* file = nullptr;
    hr = link->QueryInterface(IID_IPersistFile, (void**)&file);
    if (SUCCEEDED(hr)) {
        hr = file->Save(os_wide_native(path).c_str(), TRUE);
        file->Release();
    }
    link->Release();
    return hr;
}

static bool set_shortcut(const std::string& path, bool on, const wchar_t* args, std::string* err)
{
    if (!on) {
        if (!os_exists(path) || os_unlink(path)) return true;
        *err = "cannot remove " + native_path(path) + ": " + errno_str();
        return false;
    }
    make_dirs(path_dirname(path));
    HRESULT hr = create_shortcut(path, args);
    if (SUCCEEDED(hr)) return true;
    *err = "cannot create " + native_path(path) + ": " + os_win_error_str((unsigned long)hr);
    return false;
}

bool autostart_enabled() { return os_exists(autostart_path()); }
bool set_autostart(bool on, std::string* err) { return set_shortcut(autostart_path(), on, L"--background", err); }
bool set_launcher(bool on, std::string* err) { return set_shortcut(launcher_path(), on, L"", err); }

// ---- Explorer overlays ------------------------------------------------------------
//
// Explorer looks for overlay handlers in HKEY_LOCAL_MACHINE only, so this
// needs administrator rights once. The DLL is copied to Program Files:
// machine-wide code must not live in a folder that ordinary programs can
// write to, and a copy in the build folder would be locked by Explorer.

const char* const OVERLAYS_RESTART_HINT =
    "Explorer picks this up when it starts: sign out and in again, or restart \"Windows Explorer\" in the Task "
    "Manager.";

bool overlays_installed()
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, BUP_OVERLAY_REG_PATH L"\\" BUP_OVERLAY_OK_NAME, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    RegCloseKey(k);
    return true;
}

static std::wstring install_dir()
{
    wchar_t* p = nullptr;
    std::wstring dir;
    if (SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &p) == S_OK) dir = std::wstring(p) + L"\\bup";
    CoTaskMemFree(p);
    return dir;
}

// A running Explorer keeps the DLL loaded: it cannot be deleted, but renamed.
static DWORD remove_dll(const std::wstring& dll)
{
    if (DeleteFileW(dll.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)
        return ERROR_SUCCESS;
    std::wstring old = dll + L"." + std::to_wstring(GetTickCount64()) + L".old";
    if (!MoveFileExW(dll.c_str(), old.c_str(), 0)) return GetLastError();
    MoveFileExW(old.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    return ERROR_SUCCESS;
}

static DWORD call_registration(const std::wstring& dll, const char* function)
{
    HMODULE m = LoadLibraryW(dll.c_str());
    if (!m) return GetLastError();
    auto fn = (HRESULT(STDAPICALLTYPE*)())GetProcAddress(m, function);
    HRESULT hr = fn ? fn() : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    FreeLibrary(m);
    return SUCCEEDED(hr) ? ERROR_SUCCESS : HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : (DWORD)hr;
}

unsigned long overlays_apply(bool install)
{
    std::wstring dir = install_dir();
    if (dir.empty()) return ERROR_PATH_NOT_FOUND;
    std::wstring dll = dir + L"\\" BUP_OVERLAY_DLL;
    std::wstring source = os_wide_native(path_dirname(os_self_exe())) + L"\\" BUP_OVERLAY_DLL;
    DWORD e = ERROR_SUCCESS;
    if (install) {
        if (GetFileAttributesW(source.c_str()) == INVALID_FILE_ATTRIBUTES) return GetLastError();
        if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return GetLastError();
        e = remove_dll(dll);
        if (e == ERROR_SUCCESS && !CopyFileW(source.c_str(), dll.c_str(), TRUE)) e = GetLastError();
        if (e == ERROR_SUCCESS) e = call_registration(dll, "DllRegisterServer");
    } else {
        // Any copy of the DLL removes the same registry keys.
        e = call_registration(GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES ? dll : source,
                              "DllUnregisterServer");
        if (e == ERROR_SUCCESS) e = remove_dll(dll);
        RemoveDirectoryW(dir.c_str());  // only succeeds when empty
    }
    if (e == ERROR_SUCCESS) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return e;
}

bool overlays_change(bool install, std::string* err)
{
    std::wstring exe = os_wide_native(os_self_exe());
    SHELLEXECUTEINFOW ei = {};
    ei.cbSize = sizeof ei;
    ei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    ei.lpVerb = L"runas";
    ei.lpFile = exe.c_str();
    ei.lpParameters = install ? L"--overlays-elevated install" : L"--overlays-elevated uninstall";
    ei.nShow = SW_HIDE;
    DWORD code = ERROR_SUCCESS;
    if (!ShellExecuteExW(&ei)) {
        code = GetLastError();
    } else {
        WaitForSingleObject(ei.hProcess, INFINITE);
        GetExitCodeProcess(ei.hProcess, &code);
        CloseHandle(ei.hProcess);
    }
    LOGI("overlays %s: code %lu", install ? "install" : "uninstall", code);
    if (code == ERROR_SUCCESS) return true;
    *err = code == ERROR_CANCELLED ? "administrator approval was declined" : os_win_error_str(code);
    return false;
}
