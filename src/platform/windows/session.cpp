// session — the Windows half of jaal/platform/session.hpp.

#include <jaal/platform/session.hpp>
#include <jaal/platform/windows/process.hpp>   // join_command_line

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>   // SHGetKnownFolderPath

#include <algorithm>
#include <cwchar>
#include <map>
#include <string>
#include <vector>

namespace jaal::platform {

namespace {

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string known(const KNOWNFOLDERID& id) {
    PWSTR p = nullptr;
    std::string out;
    if (SUCCEEDED(::SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) && p) out = narrow(p);
    if (p) ::CoTaskMemFree(p);
    return out;
}

std::string env(const wchar_t* k) {
    wchar_t buf[32768];
    const DWORD n = ::GetEnvironmentVariableW(k, buf, static_cast<DWORD>(std::size(buf)));
    return n > 0 && n < std::size(buf) ? narrow({buf, n}) : std::string{};
}

error win_error(const char* what, DWORD e = ::GetLastError()) {
    return error{std::errc::io_error, static_cast<std::int32_t>(e), what};
}

HANDLE std_handle(int which) noexcept {
    return ::GetStdHandle(which == 0 ? STD_INPUT_HANDLE : which == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
}

struct ci_less {
    bool operator()(const std::wstring& a, const std::wstring& b) const noexcept {
        return ::_wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

}  // namespace

std::string home_dir() {
    if (auto h = env(L"USERPROFILE"); !h.empty()) return h;
    return known(FOLDERID_Profile);
}

std::string state_dir() {
    if (auto x = env(L"LOCALAPPDATA"); !x.empty()) return x;
    return known(FOLDERID_LocalAppData);
}

std::string config_dir() {
    if (auto x = env(L"APPDATA"); !x.empty()) return x;
    return known(FOLDERID_RoamingAppData);
}

std::string runtime_dir(const std::string& app) {
    // Under the profile (private to its owner by its ACL), short enough for
    // AF_UNIX's 108-byte paths.
    return join_path(join_path(state_dir(), "Temp"), app);
}

void make_parent_dirs(const std::string& path) noexcept {
    const std::wstring w = widen(path);
    for (std::size_t i = 3; i < w.size(); ++i)   // past "C:\"
        if (w[i] == L'\\' || w[i] == L'/') ::CreateDirectoryW(w.substr(0, i).c_str(), nullptr);
}

result<void> ensure_private_dir(const std::string& dir) {
    make_parent_dirs(dir);
    const std::wstring w = widen(dir);
    if (!::CreateDirectoryW(w.c_str(), nullptr) && ::GetLastError() != ERROR_ALREADY_EXISTS)
        return std::unexpected(win_error("CreateDirectory"));
    const DWORD a = ::GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return std::unexpected(error::make(std::errc::not_a_directory, "not a directory"));
    return {};
}

result<void> write_file_atomic(const std::string& path, const std::string& bytes) {
    make_parent_dirs(path);
    const std::wstring w = widen(path), tmp = w + L".tmp";
    const HANDLE f = ::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return std::unexpected(win_error("CreateFile"));
    std::size_t off = 0;
    while (off < bytes.size()) {
        DWORD put = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - off, 1u << 30));
        if (!::WriteFile(f, bytes.data() + off, want, &put, nullptr) || put == 0) {
            const DWORD e = ::GetLastError();
            ::CloseHandle(f);
            ::DeleteFileW(tmp.c_str());
            return std::unexpected(win_error("WriteFile", e));
        }
        off += put;
    }
    ::CloseHandle(f);
    if (!::MoveFileExW(tmp.c_str(), w.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return std::unexpected(win_error("MoveFileEx"));
    return {};
}

std::string current_exe() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) return narrow({buf.data(), n});
        buf.resize(buf.size() * 2);
    }
}

std::uint64_t current_pid() noexcept { return ::GetCurrentProcessId(); }

std::string current_dir() {
    wchar_t buf[32768];
    const DWORD n = ::GetCurrentDirectoryW(static_cast<DWORD>(std::size(buf)), buf);
    return n > 0 && n < std::size(buf) ? narrow({buf, n}) : std::string{};
}

result<std::uint64_t> spawn_detached(const std::vector<std::string>& argv, const std::string& log,
                                     const std::vector<std::pair<std::string, std::string>>& extra) {
    if (argv.empty()) return std::unexpected(error::make(std::errc::invalid_argument, "spawn_detached: no argv"));
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const HANDLE nul = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    HANDLE out = INVALID_HANDLE_VALUE;
    if (!log.empty()) {
        make_parent_dirs(log);
        out = ::CreateFileW(widen(log).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            &inherit, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (out == INVALID_HANDLE_VALUE)
        out = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);

    // The environment: ours, with `extra` layered on.
    std::vector<wchar_t> block;
    if (!extra.empty()) {
        std::map<std::wstring, std::wstring, ci_less> vars;
        std::vector<std::wstring> drives;
        if (wchar_t* base = ::GetEnvironmentStringsW()) {
            for (const wchar_t* p = base; *p; p += std::wcslen(p) + 1) {
                const std::wstring_view kv{p};
                if (kv.starts_with(L'=')) { drives.emplace_back(kv); continue; }
                const auto eq = kv.find(L'=');
                if (eq != std::wstring_view::npos) vars[std::wstring(kv.substr(0, eq))] = std::wstring(kv.substr(eq + 1));
            }
            ::FreeEnvironmentStringsW(base);
        }
        for (const auto& [k, v] : extra) vars[widen(k)] = widen(v);
        for (const auto& d : drives) { block.insert(block.end(), d.begin(), d.end()); block.push_back(0); }
        for (const auto& [k, v] : vars) {
            block.insert(block.end(), k.begin(), k.end());
            block.push_back(L'=');
            block.insert(block.end(), v.begin(), v.end());
            block.push_back(0);
        }
        block.push_back(0);
    }

    // Exactly these three handles are inherited, nothing else of ours.
    HANDLE inherited[2] = {nul, out};
    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attrs(attr_size);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = out;
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    const bool list = ::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size)
                   && ::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                  out == nul ? sizeof(HANDLE) : sizeof inherited, nullptr, nullptr);

    std::wstring line = widen(join_command_line(argv));
    line.push_back(L'\0');
    const std::wstring exe = widen(argv[0]);
    // No console (DETACHED_PROCESS), our Ctrl+C never reaches it (a group of
    // its own), and out of whatever job we're in (a terminal's job object
    // would otherwise kill it with the window) -- falling back when that job
    // forbids breaking away.
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT
                | (list ? EXTENDED_STARTUPINFO_PRESENT : 0);
    PROCESS_INFORMATION pi{};
    BOOL ok = ::CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, flags | CREATE_BREAKAWAY_FROM_JOB,
                               block.empty() ? nullptr : block.data(), nullptr, &si.StartupInfo, &pi);
    if (!ok && ::GetLastError() == ERROR_ACCESS_DENIED)
        ok = ::CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, flags,
                              block.empty() ? nullptr : block.data(), nullptr, &si.StartupInfo, &pi);
    const DWORD e = ::GetLastError();
    if (list) ::DeleteProcThreadAttributeList(si.lpAttributeList);
    ::CloseHandle(nul);
    if (out != nul) ::CloseHandle(out);
    if (!ok) return std::unexpected(win_error("CreateProcessW", e));
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return static_cast<std::uint64_t>(pi.dwProcessId);
}

bool std_is_terminal(int which) noexcept {
    const HANDLE h = std_handle(which);
    if (!h || h == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (::GetConsoleMode(h, &mode)) return true;
    // mintty / MSYS2: a named pipe called \msys-*-pty*-to-master / -from-master
    if (::GetFileType(h) != FILE_TYPE_PIPE) return false;
    struct { DWORD len; wchar_t name[MAX_PATH]; } info{};
    if (!::GetFileInformationByHandleEx(h, FileNameInfo, &info, sizeof info)) return false;
    const std::wstring_view name{info.name, info.len / sizeof(wchar_t)};
    return (name.find(L"msys-") != std::wstring_view::npos || name.find(L"cygwin-") != std::wstring_view::npos)
        && name.find(L"-pty") != std::wstring_view::npos;
}

cells std_terminal_size(int which) noexcept {
    CONSOLE_SCREEN_BUFFER_INFO info{};
    HANDLE h = std_handle(which == 0 ? 1 : which);
    if (!::GetConsoleScreenBufferInfo(h, &info)) {
        // stdin may be the console while stdout isn't (or the reverse): ask
        // the console itself.
        const HANDLE con = ::CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         nullptr, OPEN_EXISTING, 0, nullptr);
        if (con == INVALID_HANDLE_VALUE) return {};
        const BOOL ok = ::GetConsoleScreenBufferInfo(con, &info);
        ::CloseHandle(con);
        if (!ok) return {};
    }
    return {info.srWindow.Right - info.srWindow.Left + 1, info.srWindow.Bottom - info.srWindow.Top + 1};
}

void std_write(int which, std::string_view bytes) noexcept {
    const HANDLE h = std_handle(which);
    std::size_t off = 0;
    while (off < bytes.size()) {
        DWORD put = 0;
        if (!::WriteFile(h, bytes.data() + off, static_cast<DWORD>(std::min<std::size_t>(bytes.size() - off, 1u << 20)),
                         &put, nullptr) || put == 0)
            return;
        off += put;
    }
}

}  // namespace jaal::platform
