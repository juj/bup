// UTF-8 <-> UTF-16 helpers for the Windows-only parts of bup.
#pragma once

#include <string>

std::wstring os_wide(const std::string& s);
std::string os_utf8(const std::wstring& s);
// "C:/a/b" -> L"\\\\?\\C:\\a\\b", for passing bup paths to the Win32 API.
std::wstring os_wide_path(const std::string& path);
// Native path without the \\?\ prefix, for shell functions that reject it.
std::wstring os_wide_native(const std::string& path);
// Text for a GetLastError() / WSAGetLastError() code.
std::string os_win_error_str(unsigned long code);
