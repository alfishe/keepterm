// A system DLL loaded by name from System32 only (no application folder, no PATH).
#pragma once

#include <windows.h>

#include <string>

namespace kt::platform {

// The full System32 path of a DLL; empty if the folder is unknown.
inline std::wstring system_dll_path(const wchar_t* name) {
    wchar_t dir[MAX_PATH];
    const UINT n = ::GetSystemDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::wstring(dir, n) + L'\\' + name;
}

// LOAD_LIBRARY_SEARCH_SYSTEM32 needs KB2533623 on Windows 7 (in every rollup since 2015, missing on
// a bare SP1): there LoadLibraryExW fails with ERROR_INVALID_PARAMETER, and D3D11, DXGI and
// DirectWrite looked absent. Then the DLL is loaded by its full System32 path, which searches no
// folder either; its own dependencies come from System32 (LOAD_WITH_ALTERED_SEARCH_PATH).
inline HMODULE load_system_dll(const wchar_t* name) {
    if (HMODULE h = ::LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) return h;
    if (::GetLastError() != ERROR_INVALID_PARAMETER) return nullptr;
    const std::wstring path = system_dll_path(name);
    return path.empty() ? nullptr : ::LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

}  // namespace kt::platform
