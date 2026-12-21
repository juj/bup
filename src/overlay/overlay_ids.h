// Identity of the Explorer icon overlay handlers, shared by the DLL, the
// installer code in bup_ui and the tests.
//
// Windows loads only the first 11 or so overlay handlers in alphabetical
// order, so vendors compete with leading spaces: OneDrive uses one and
// TortoiseGit/SVN two. bup needs two slots and uses three.
#pragma once

#define BUP_OVERLAY_DLL L"bup_overlay.dll"
#define BUP_OVERLAY_REG_PATH L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers"

#define BUP_OVERLAY_OK_NAME L"   Bup1UpToDate"
#define BUP_OVERLAY_OK_CLSID L"{6D0E3B0C-7C1B-4E0C-9A52-3B1F6A5E8D01}"
#define BUP_OVERLAY_PENDING_NAME L"   Bup2Pending"
#define BUP_OVERLAY_PENDING_CLSID L"{6D0E3B0C-7C1B-4E0C-9A52-3B1F6A5E8D02}"
