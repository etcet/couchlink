// File hooks: copy-on-write for hardlinked game files and save-path redirection.
//
// Copies of a game are trees of NTFS hardlinks. Opening a linked file for writing would change every copy, so
// before such an open the link in this copy is replaced by a private copy of the data (the other links keep the
// old data). Save redirection rewrites paths below a `from` prefix to the same place below `to`.
#include "common.h"

#include <objbase.h>
#include <shlobj.h>

#include <cstdio>
#include <cwchar>

namespace cl {
namespace {

bool g_cow = false;
bool g_saves = false;
CRITICAL_SECTION g_cow_lock;
std::atomic<int> g_cow_fail_notes{0};

HANDLE(WINAPI* o_CreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) = nullptr;
HANDLE(WINAPI* o_CreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) = nullptr;
HANDLE(WINAPI* o_CreateFile2)(LPCWSTR, DWORD, DWORD, DWORD, LPCREATEFILE2_EXTENDED_PARAMETERS) = nullptr;
BOOL(WINAPI* o_CreateDirectoryW)(LPCWSTR, LPSECURITY_ATTRIBUTES) = nullptr;
DWORD(WINAPI* o_GetFileAttributesW)(LPCWSTR) = nullptr;
BOOL(WINAPI* o_GetFileAttributesExW)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID) = nullptr;
HANDLE(WINAPI* o_FindFirstFileW)(LPCWSTR, LPWIN32_FIND_DATAW) = nullptr;
HANDLE(WINAPI* o_FindFirstFileExW)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD) = nullptr;
BOOL(WINAPI* o_DeleteFileW)(LPCWSTR) = nullptr;
BOOL(WINAPI* o_RemoveDirectoryW)(LPCWSTR) = nullptr;
BOOL(WINAPI* o_MoveFileExW)(LPCWSTR, LPCWSTR, DWORD) = nullptr;
BOOL(WINAPI* o_MoveFileWithProgressW)(LPCWSTR, LPCWSTR, LPPROGRESS_ROUTINE, LPVOID, DWORD) = nullptr;
BOOL(WINAPI* o_ReplaceFileW)(LPCWSTR, LPCWSTR, LPCWSTR, DWORD, LPVOID, LPVOID) = nullptr;
BOOL(WINAPI* o_CopyFileW)(LPCWSTR, LPCWSTR, BOOL) = nullptr;
BOOL(WINAPI* o_CopyFileExW)(LPCWSTR, LPCWSTR, LPPROGRESS_ROUTINE, LPVOID, LPBOOL, DWORD) = nullptr;
HRESULT(WINAPI* o_CopyFile2)(PCWSTR, PCWSTR, COPYFILE2_EXTENDED_PARAMETERS*) = nullptr;
HRESULT(WINAPI* o_SHGetKnownFolderPath)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*) = nullptr;
HRESULT(WINAPI* o_SHGetFolderPathW)(HWND, int, HANDLE, DWORD, LPWSTR) = nullptr;

// ---------------------------------------------------------------- redirection

// Rewrites `in` when it lies below a configured `from`. The result keeps the `to` spelling.
bool Redirect(const wchar_t* in, std::wstring& out) {
    if (!in || !*in) return false;
    std::wstring full = NormalizePath(in);
    if (full.empty()) return false;
    for (const SavePair& sp : g_cfg.saves) {
        if (!PathUnder(full, sp.from)) continue;
        out = sp.to + full.substr(sp.from.size());
        if (out.size() >= 240 && out.size() > 2 && out[1] == L':') out = L"\\\\?\\" + out;
        Bump(C_PATH_REDIRECTED);
        return true;
    }
    return false;
}

void StripLongPrefix(std::wstring& path) {
    if (path.compare(0, 4, L"\\\\?\\") == 0) path.erase(0, 4);
}

void EnsureParents(const std::wstring& path) {
    size_t pos = path.rfind(L'\\');
    if (pos == std::wstring::npos || pos < 3) return;
    std::wstring dir = path.substr(0, pos);
    if (o_GetFileAttributesW && o_GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    EnsureParents(dir);
    if (o_CreateDirectoryW) o_CreateDirectoryW(dir.c_str(), nullptr);
}

// ---------------------------------------------------------------- copy on write

bool WriteIntent(DWORD access, DWORD disp) {
    constexpr DWORD kWrite = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA;
    return (access & kWrite) != 0 || disp == TRUNCATE_EXISTING || disp == CREATE_ALWAYS;
}

bool MakesFile(DWORD access, DWORD disp) {
    return WriteIntent(access, disp) || disp == CREATE_NEW || disp == OPEN_ALWAYS;
}

void CowFailed(const std::wstring& path, const char* step) {
    Bump(C_COW_FAILED);
    if (g_cow_fail_notes.fetch_add(1) < 10)
        Note(std::string("copy-on-write failed (") + step + ", error " + std::to_string(GetLastError()) + "): " + Narrow(path));
}

// Replaces the hardlink at `path` by a private file when the file has other links.
void BreakLink(const wchar_t* in, DWORD disp) {
    std::wstring full = NormalizePath(in);
    if (full.empty() || !PathUnder(full, g_cfg.cow_root)) return;
    HANDLE h = o_CreateFileW(full.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;  // does not exist yet (a new file is private by definition)
    BY_HANDLE_FILE_INFORMATION info;
    BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || info.nNumberOfLinks <= 1) return;

    EnterCriticalSection(&g_cow_lock);
    // Another thread may have replaced the link while we waited.
    h = o_CreateFileW(full.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool still_shared = false;
    if (h != INVALID_HANDLE_VALUE) {
        still_shared = GetFileInformationByHandle(h, &info) && info.nNumberOfLinks > 1;
        CloseHandle(h);
    }
    if (still_shared) {
        std::wstring tmp = full + L".clcow" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
        bool made;
        if (disp == TRUNCATE_EXISTING || disp == CREATE_ALWAYS) {
            // The data is about to be thrown away, so skip copying it.
            HANDLE e = o_CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            made = e != INVALID_HANDLE_VALUE;
            if (made) CloseHandle(e);
        } else {
            made = CopyFileW(full.c_str(), tmp.c_str(), TRUE) != FALSE;
        }
        if (!made) {
            CowFailed(full, "copy");
        } else if (!MoveFileExW(tmp.c_str(), full.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            CowFailed(full, "replace");
            DeleteFileW(tmp.c_str());
        } else {
            Bump(C_COW_BROKEN);
        }
    }
    LeaveCriticalSection(&g_cow_lock);
}

// Applies redirection and copy-on-write for an open. Returns true when `out` holds the path to use instead.
bool PrepareOpen(const wchar_t* in, DWORD access, DWORD disp, std::wstring& out) {
    ReentryGuard guard;
    bool redirected = false;
    const wchar_t* eff = in;
    if (g_saves && Redirect(in, out)) {
        redirected = true;
        eff = out.c_str();
        if (MakesFile(access, disp)) EnsureParents(out);
    }
    if (g_cow && WriteIntent(access, disp)) BreakLink(eff, disp);
    return redirected;
}

inline bool Skip(const void* p) { return ReentryGuard::active() || !p || !(g_saves || g_cow); }

// Another player's controller: the game is told it is not there (pads_hook.cpp).
bool RefusePad(const wchar_t* name) {
    if (!PadPathHidden(name)) return false;
    Bump(C_PADS_HIDDEN);
    SetLastError(ERROR_FILE_NOT_FOUND);
    return true;
}

HANDLE WINAPI d_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags,
                            HANDLE tmpl) {
    if (RefusePad(name)) return INVALID_HANDLE_VALUE;
    if (Skip(name)) return o_CreateFileW(name, access, share, sa, disp, flags, tmpl);
    std::wstring path;
    if (PrepareOpen(name, access, disp, path)) name = path.c_str();
    ReentryGuard call_guard;
    return o_CreateFileW(name, access, share, sa, disp, flags, tmpl);
}

HANDLE WINAPI d_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags,
                            HANDLE tmpl) {
    if (g_cfg.hide_pads && name && !ReentryGuard::active() && RefusePad(Widen(name).c_str())) return INVALID_HANDLE_VALUE;
    if (Skip(name)) return o_CreateFileA(name, access, share, sa, disp, flags, tmpl);
    int n = MultiByteToWideChar(CP_ACP, 0, name, -1, nullptr, 0);
    if (n <= 1) return o_CreateFileA(name, access, share, sa, disp, flags, tmpl);
    std::wstring wide(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, name, -1, &wide[0], n);
    wide.resize(static_cast<size_t>(n - 1));
    std::wstring path;
    bool red = PrepareOpen(wide.c_str(), access, disp, path);
    ReentryGuard call_guard;
    if (red) return o_CreateFileW(path.c_str(), access, share, sa, disp, flags, tmpl);
    return o_CreateFileA(name, access, share, sa, disp, flags, tmpl);
}

HANDLE WINAPI d_CreateFile2(LPCWSTR name, DWORD access, DWORD share, DWORD disp, LPCREATEFILE2_EXTENDED_PARAMETERS ext) {
    if (RefusePad(name)) return INVALID_HANDLE_VALUE;
    if (Skip(name)) return o_CreateFile2(name, access, share, disp, ext);
    std::wstring path;
    if (PrepareOpen(name, access, disp, path)) name = path.c_str();
    ReentryGuard call_guard;
    return o_CreateFile2(name, access, share, disp, ext);
}

BOOL WINAPI d_CreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES sa) {
    if (Skip(name) || !g_saves) return o_CreateDirectoryW(name, sa);
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(name, path);
        if (red) EnsureParents(path);
    }
    ReentryGuard call_guard;
    return o_CreateDirectoryW(red ? path.c_str() : name, sa);
}

DWORD WINAPI d_GetFileAttributesW(LPCWSTR name) {
    if (Skip(name) || !g_saves) return o_GetFileAttributesW(name);
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(name, path);
    }
    ReentryGuard call_guard;
    return o_GetFileAttributesW(red ? path.c_str() : name);
}

BOOL WINAPI d_GetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info) {
    if (Skip(name) || !g_saves) return o_GetFileAttributesExW(name, level, info);
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(name, path);
    }
    ReentryGuard call_guard;
    return o_GetFileAttributesExW(red ? path.c_str() : name, level, info);
}

HANDLE WINAPI d_FindFirstFileW(LPCWSTR name, LPWIN32_FIND_DATAW data) {
    if (Skip(name) || !g_saves) return o_FindFirstFileW(name, data);
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(name, path);
    }
    ReentryGuard call_guard;
    return o_FindFirstFileW(red ? path.c_str() : name, data);
}

HANDLE WINAPI d_FindFirstFileExW(LPCWSTR name, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter,
                                 DWORD flags) {
    if (Skip(name) || !g_saves) return o_FindFirstFileExW(name, level, data, op, filter, flags);
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(name, path);
    }
    ReentryGuard call_guard;
    return o_FindFirstFileExW(red ? path.c_str() : name, level, data, op, filter, flags);
}

BOOL WINAPI d_DeleteFileW(LPCWSTR name) {
    if (Skip(name) || !g_saves) return o_DeleteFileW(name);
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(name, path);
    }
    ReentryGuard call_guard;
    return o_DeleteFileW(red ? path.c_str() : name);
}

BOOL WINAPI d_RemoveDirectoryW(LPCWSTR name) {
    if (Skip(name) || !g_saves) return o_RemoveDirectoryW(name);
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(name, path);
    }
    ReentryGuard call_guard;
    return o_RemoveDirectoryW(red ? path.c_str() : name);
}

BOOL WINAPI d_MoveFileExW(LPCWSTR existing, LPCWSTR target, DWORD flags) {
    Bump(C_FILE_MOVES);
    if (Skip(existing) || !g_saves) return o_MoveFileExW(existing, target, flags);
    std::wstring from, to;
    bool from_red = Redirect(existing, from);
    bool to_red = Redirect(target, to);
    if (to_red) {
        ReentryGuard guard;
        EnsureParents(to);
    }
    ReentryGuard call_guard;
    BOOL ok = o_MoveFileExW(from_red ? from.c_str() : existing, to_red ? to.c_str() : target, flags);
    if (!ok) {
        DWORD error = GetLastError();
        Bump(C_FILE_MOVES_FAILED);
        Note("MoveFileExW failed (" + std::to_string(error) + "): " + Narrow(existing ? existing : L"") +
             " -> " + Narrow(target ? target : L""));
        SetLastError(error);
    }
    return ok;
}

BOOL WINAPI d_MoveFileWithProgressW(LPCWSTR existing, LPCWSTR target, LPPROGRESS_ROUTINE progress, LPVOID data, DWORD flags) {
    Bump(C_FILE_MOVES);
    if (Skip(existing) || !g_saves) return o_MoveFileWithProgressW(existing, target, progress, data, flags);
    std::wstring from, to;
    bool from_red = Redirect(existing, from);
    bool to_red = Redirect(target, to);
    if (to_red) {
        ReentryGuard guard;
        EnsureParents(to);
    }
    ReentryGuard call_guard;
    BOOL ok = o_MoveFileWithProgressW(from_red ? from.c_str() : existing, to_red ? to.c_str() : target, progress, data, flags);
    if (!ok) {
        DWORD error = GetLastError();
        Bump(C_FILE_MOVES_FAILED);
        Note("MoveFileWithProgressW failed (" + std::to_string(error) + "): " + Narrow(existing ? existing : L"") +
             " -> " + Narrow(target ? target : L""));
        SetLastError(error);
    }
    return ok;
}

BOOL WINAPI d_ReplaceFileW(LPCWSTR replaced, LPCWSTR replacement, LPCWSTR backup, DWORD flags, LPVOID exclude, LPVOID reserved) {
    Bump(C_FILE_REPLACES);
    if (Skip(replaced) || !g_saves) return o_ReplaceFileW(replaced, replacement, backup, flags, exclude, reserved);
    std::wstring replaced_path, replacement_path, backup_path;
    bool replaced_red = Redirect(replaced, replaced_path);
    bool replacement_red = Redirect(replacement, replacement_path);
    bool backup_red = backup && Redirect(backup, backup_path);
    if (replaced_red) {
        ReentryGuard guard;
        EnsureParents(replaced_path);
    }
    if (backup_red) {
        ReentryGuard guard;
        EnsureParents(backup_path);
    }
    ReentryGuard call_guard;
    BOOL ok = o_ReplaceFileW(replaced_red ? replaced_path.c_str() : replaced,
                             replacement_red ? replacement_path.c_str() : replacement,
                             backup_red ? backup_path.c_str() : backup,
                             flags, exclude, reserved);
    if (!ok) {
        DWORD error = GetLastError();
        Bump(C_FILE_REPLACES_FAILED);
        Note("ReplaceFileW failed (" + std::to_string(error) + "): " + Narrow(replacement ? replacement : L"") +
             " -> " + Narrow(replaced ? replaced : L""));
        SetLastError(error);
    }
    return ok;
}

BOOL WINAPI d_CopyFileW(LPCWSTR existing, LPCWSTR target, BOOL fail_if_exists) {
    if (Skip(existing) || !g_saves) return o_CopyFileW(existing, target, fail_if_exists);
    std::wstring from, to;
    bool from_red = Redirect(existing, from);
    bool to_red = Redirect(target, to);
    if (to_red) {
        ReentryGuard guard;
        EnsureParents(to);
    }
    ReentryGuard call_guard;
    BOOL ok = o_CopyFileW(from_red ? from.c_str() : existing, to_red ? to.c_str() : target, fail_if_exists);
    if (!ok && (from_red || to_red)) {
        DWORD error = GetLastError();
        Note("CopyFileW failed (" + std::to_string(error) + "): " + Narrow(existing ? existing : L"") +
             " -> " + Narrow(target ? target : L""));
        SetLastError(error);
    }
    return ok;
}

BOOL WINAPI d_CopyFileExW(LPCWSTR existing, LPCWSTR target, LPPROGRESS_ROUTINE progress, LPVOID data, LPBOOL cancel, DWORD flags) {
    if (Skip(existing) || !g_saves) return o_CopyFileExW(existing, target, progress, data, cancel, flags);
    std::wstring from, to;
    bool from_red = Redirect(existing, from);
    bool to_red = Redirect(target, to);
    if (to_red) {
        ReentryGuard guard;
        EnsureParents(to);
    }
    ReentryGuard call_guard;
    BOOL ok = o_CopyFileExW(from_red ? from.c_str() : existing, to_red ? to.c_str() : target, progress, data, cancel, flags);
    if (!ok && (from_red || to_red)) {
        DWORD error = GetLastError();
        Note("CopyFileExW failed (" + std::to_string(error) + "): " + Narrow(existing ? existing : L"") +
             " -> " + Narrow(target ? target : L""));
        SetLastError(error);
    }
    return ok;
}

HRESULT WINAPI d_CopyFile2(PCWSTR existing, PCWSTR target, COPYFILE2_EXTENDED_PARAMETERS* params) {
    if (Skip(existing) || !g_saves) return o_CopyFile2(existing, target, params);
    std::wstring from, to;
    bool from_red = Redirect(existing, from);
    bool to_red = Redirect(target, to);
    if (to_red) {
        ReentryGuard guard;
        EnsureParents(to);
    }
    ReentryGuard call_guard;
    HRESULT hr = o_CopyFile2(from_red ? from.c_str() : existing, to_red ? to.c_str() : target, params);
    if (FAILED(hr) && (from_red || to_red)) {
        DWORD error = GetLastError();
        char hrbuf[16];
        std::snprintf(hrbuf, sizeof(hrbuf), "0x%08lX", static_cast<unsigned long>(hr));
        Note("CopyFile2 failed (" + std::string(hrbuf) + "): " + Narrow(existing ? existing : L"") +
             " -> " + Narrow(target ? target : L""));
        SetLastError(error);
    }
    return hr;
}

// The shell checks and creates the real folder with ordinary file calls; those must not be redirected, so the
// original runs under the guard. The returned string is rewritten afterwards.
HRESULT WINAPI d_SHGetKnownFolderPath(REFKNOWNFOLDERID id, DWORD flags, HANDLE token, PWSTR* out) {
    bool nested = ReentryGuard::active();
    HRESULT hr;
    {
        ReentryGuard guard;
        hr = o_SHGetKnownFolderPath(id, flags, token, out);
    }
    if (FAILED(hr) || !out || !*out || !g_saves || nested) return hr;
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(*out, path);
        if (red) StripLongPrefix(path);
        if (red) EnsureParents(path + L"\\_");
    }
    if (red) {
        size_t bytes = (path.size() + 1) * sizeof(wchar_t);
        wchar_t* mem = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
        if (mem) {
            memcpy(mem, path.c_str(), bytes);
            CoTaskMemFree(*out);
            *out = mem;
        }
    }
    return hr;
}

HRESULT WINAPI d_SHGetFolderPathW(HWND wnd, int csidl, HANDLE token, DWORD flags, LPWSTR buf) {
    bool nested = ReentryGuard::active();
    HRESULT hr;
    {
        ReentryGuard guard;
        hr = o_SHGetFolderPathW(wnd, csidl, token, flags, buf);
    }
    if (FAILED(hr) || !buf || !g_saves || nested) return hr;
    std::wstring path;
    bool red;
    {
        ReentryGuard guard;
        red = Redirect(buf, path);
        if (red) StripLongPrefix(path);
        if (red) EnsureParents(path + L"\\_");
    }
    if (red && path.size() < MAX_PATH) wcscpy_s(buf, MAX_PATH, path.c_str());
    return hr;
}

#define HK(mod, name) InstallHook(mod, #name, reinterpret_cast<void*>(&d_##name), reinterpret_cast<void**>(&o_##name))

}  // namespace

void InstallFiles() {
    g_cow = !g_cfg.cow_root.empty();
    g_saves = !g_cfg.saves.empty();
    if (!g_cow && !g_saves) {
        // Only hiding other players' controllers: the three opens are all that is needed.
        if (!g_cfg.hide_pads) return;
        HMODULE k = GetModuleHandleW(L"kernelbase.dll");
        if (!k) k = GetModuleHandleW(L"kernel32.dll");
        HK(k, CreateFileW);
        HK(k, CreateFileA);
        HK(k, CreateFile2);
        return;
    }
    InitializeCriticalSection(&g_cow_lock);
    HMODULE k = GetModuleHandleW(L"kernelbase.dll");
    if (!k) k = GetModuleHandleW(L"kernel32.dll");
    // The trampolines are also used by the copy-on-write code, so these are always installed.
    HK(k, CreateFileW);
    HK(k, CreateFileA);
    HK(k, CreateFile2);
    HK(k, CreateDirectoryW);
    HK(k, GetFileAttributesW);
    if (g_saves) {
        HK(k, GetFileAttributesExW);
        HK(k, FindFirstFileW);
        HK(k, FindFirstFileExW);
        HK(k, DeleteFileW);
        HK(k, RemoveDirectoryW);
        HK(k, MoveFileExW);
        HK(k, MoveFileWithProgressW);
        HK(k, ReplaceFileW);
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        HK(GetProcAddress(k, "CopyFileW") ? k : k32, CopyFileW);
        HK(GetProcAddress(k, "CopyFileExW") ? k : k32, CopyFileExW);
        HK(GetProcAddress(k, "CopyFile2") ? k : k32, CopyFile2);
        HMODULE sh = GetModuleHandleW(L"shell32.dll");
        if (!sh) sh = LoadLibraryW(L"shell32.dll");
        HK(sh, SHGetKnownFolderPath);
        HK(sh, SHGetFolderPathW);
    }
    g_features.cow = g_cow;
    g_features.saves = g_saves;
}

}  // namespace cl
