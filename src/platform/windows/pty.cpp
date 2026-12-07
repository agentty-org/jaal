// windows_pty — the Windows half of jaal/platform/pty.hpp: ConPTY.
// The only file that sees <windows.h> for this capability.

#include <jaal/platform/windows/pty.hpp>
#include <jaal/platform/windows/process.hpp>   // join_command_line, resolves_to_batch

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>   // the process tree: who is in front

#include <algorithm>
#include <cwchar>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jaal::platform {

namespace {

error win_error(const char* what, DWORD e = ::GetLastError()) {
    return error{std::errc::io_error, static_cast<std::int32_t>(e), what};
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string env_var(const wchar_t* name) {
    wchar_t buf[32768];
    const DWORD n = ::GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    return n > 0 && n < std::size(buf) ? narrow({buf, n}) : std::string{};
}

bool is_dir(const std::wstring& p) {
    const DWORD a = ::GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// Windows sorts environment names case-insensitively; so does the block.
struct ci_less {
    bool operator()(const std::wstring& a, const std::wstring& b) const noexcept {
        return ::_wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

/// The parent's environment with `extra` layered on, as a CreateProcessW
/// block: NUL-separated, double-NUL-ended. (Built entry by entry: the block
/// as one string would stop at the first NUL in any conversion.)
std::vector<wchar_t> env_block(const std::vector<std::pair<std::string, std::string>>& extra) {
    std::map<std::wstring, std::wstring, ci_less> vars;
    std::vector<std::wstring> drive_cwds;   // "=C:=C:\..." entries, kept first and as they are
    if (wchar_t* base = ::GetEnvironmentStringsW()) {
        for (const wchar_t* p = base; *p; p += std::wcslen(p) + 1) {
            const std::wstring_view kv{p};
            if (kv.starts_with(L'=')) { drive_cwds.emplace_back(kv); continue; }
            const auto eq = kv.find(L'=');
            if (eq == std::wstring_view::npos) continue;
            vars[std::wstring(kv.substr(0, eq))] = std::wstring(kv.substr(eq + 1));
        }
        ::FreeEnvironmentStringsW(base);
    }
    for (const auto& [k, v] : extra) vars[widen(k)] = widen(v);
    std::vector<wchar_t> block;
    for (const auto& d : drive_cwds) {
        block.insert(block.end(), d.begin(), d.end());
        block.push_back(L'\0');
    }
    for (const auto& [k, v] : vars) {
        block.insert(block.end(), k.begin(), k.end());
        block.push_back(L'=');
        block.insert(block.end(), v.begin(), v.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

// ReleasePseudoConsole (Windows 11 24H2+): the pseudoconsole exits by itself
// once its last client has gone. Looked up, not linked: older kernel32s lack it.
using release_fn = HRESULT(WINAPI*)(HPCON);
release_fn release_pseudoconsole() noexcept {
    static const release_fn fn = [] {
        const HMODULE k = ::GetModuleHandleW(L"kernel32.dll");
        return k ? reinterpret_cast<release_fn>(reinterpret_cast<void (*)()>(::GetProcAddress(k, "ReleasePseudoConsole")))
                 : nullptr;
    }();
    return fn;
}

/// Close a pseudoconsole. Before 24H2 ClosePseudoConsole waits until the
/// output has been drained -- by the loop that is calling us -- so there it
/// runs on the thread pool, never on the caller's thread.
void close_pc(HPCON pc) noexcept {
    if (!pc) return;
    if (release_pseudoconsole()) {
        ::ClosePseudoConsole(pc);   // returns at once on these versions
        return;
    }
    if (!::QueueUserWorkItem([](void* p) -> DWORD {
            ::ClosePseudoConsole(static_cast<HPCON>(p));
            return 0;
        }, pc, WT_EXECUTEDEFAULT))
        ::ClosePseudoConsole(pc);
}

std::uint64_t created_at(DWORD pid) {
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    FILETIME c{}, x{}, k{}, u{};
    std::uint64_t t = 0;
    if (::GetProcessTimes(h, &c, &x, &k, &u)) t = (static_cast<std::uint64_t>(c.dwHighDateTime) << 32) | c.dwLowDateTime;
    ::CloseHandle(h);
    return t;
}

}  // namespace

// ── the shell, and what a process is called ─────────────────────────────

std::string default_shell() {
    if (std::string s = env_var(L"SHELL"); !s.empty() && ::GetFileAttributesW(widen(s).c_str()) != INVALID_FILE_ATTRIBUTES)
        return s;   // a Windows path someone set on purpose (not MSYS's /usr/bin/bash)
    for (const wchar_t* cand : {L"pwsh.exe", L"powershell.exe"}) {
        wchar_t found[MAX_PATH];
        const DWORD n = ::SearchPathW(nullptr, cand, nullptr, MAX_PATH, found, nullptr);
        if (n > 0 && n < MAX_PATH) return narrow({found, n});
    }
    if (std::string c = env_var(L"COMSPEC"); !c.empty()) return c;
    wchar_t sys[MAX_PATH];
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    return n > 0 && n < MAX_PATH ? narrow({sys, n}) + "\\cmd.exe" : std::string("cmd.exe");
}

std::string process_name(std::uint64_t id) {
    if (id == 0) return {};
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(id));
    if (!h) return {};
    wchar_t buf[MAX_PATH * 2];
    DWORD n = static_cast<DWORD>(std::size(buf));
    std::string out;
    if (::QueryFullProcessImageNameW(h, 0, buf, &n)) {
        std::wstring_view p{buf, n};
        if (const auto slash = p.find_last_of(L"\\/"); slash != std::wstring_view::npos) p.remove_prefix(slash + 1);
        if (p.size() > 4 && ::_wcsicmp(std::wstring(p.substr(p.size() - 4)).c_str(), L".exe") == 0) p.remove_suffix(4);
        out = narrow(p);
    }
    ::CloseHandle(h);
    return out;
}

std::string process_cwd(std::uint64_t id) {
    // Windows keeps a process's directory in its PEB
    // (ProcessParameters->CurrentDirectory.DosPath), readable by its owner.
    // The layout is the 64-bit one; a 32-bit process under WOW64 is "".
    if (id == 0) return {};
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, static_cast<DWORD>(id));
    if (!h) return {};
    std::string out;
    BOOL wow = FALSE;
    using query_fn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    static const query_fn query = [] {
        const HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
        return nt ? reinterpret_cast<query_fn>(reinterpret_cast<void (*)()>(::GetProcAddress(nt, "NtQueryInformationProcess")))
                  : nullptr;
    }();
    struct basic_info { void* exit_status; void* peb; ULONG_PTR affinity, priority, pid, parent; } bi{};
    if (sizeof(void*) == 8 && query && ::IsWow64Process(h, &wow) && !wow
        && query(h, 0 /* ProcessBasicInformation */, &bi, sizeof bi, nullptr) >= 0 && bi.peb) {
        void* params = nullptr;
        SIZE_T got = 0;
        struct { USHORT len, max; wchar_t* buf; } dos{};
        if (::ReadProcessMemory(h, static_cast<char*>(bi.peb) + 0x20, &params, sizeof params, &got) && params
            && ::ReadProcessMemory(h, static_cast<char*>(params) + 0x38, &dos, sizeof dos, &got) && dos.buf
            && dos.len > 0 && dos.len < 32768) {
            std::wstring path(dos.len / sizeof(wchar_t), L'\0');
            if (::ReadProcessMemory(h, dos.buf, path.data(), dos.len, &got)) {
                if (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
                out = narrow(path);
            }
        }
    }
    ::CloseHandle(h);
    return out;
}

// ── the pty ─────────────────────────────────────────────────────────────

struct windows_pty::impl {
    HPCON  pc      = nullptr;   // taken (InterlockedExchangePointer) by whoever closes it
    HANDLE in_w    = nullptr;   // we write: the child's keys
    HANDLE out_r   = nullptr;   // we read: what it printed
    HANDLE process = nullptr;
    DWORD  pid     = 0;
    HANDLE exit_wait = nullptr; // pre-24H2: closes the pseudoconsole when the shell ends

    HPCON take_pc() noexcept {
        return static_cast<HPCON>(::InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(&pc), nullptr));
    }

    static void CALLBACK shell_ended(void* self, BOOLEAN) {
        close_pc(static_cast<impl*>(self)->take_pc());
    }

    ~impl() {
        // Without our read end a pre-24H2 close can't block on undrained
        // output; then the exit watcher is waited out, so its callback never
        // touches a freed impl.
        if (out_r) ::CloseHandle(out_r);
        out_r = nullptr;
        if (exit_wait) ::UnregisterWaitEx(exit_wait, INVALID_HANDLE_VALUE);
        close_pc(take_pc());
        if (in_w) ::CloseHandle(in_w);
        if (process) ::CloseHandle(process);
    }
};

windows_pty::windows_pty() : p_(std::make_unique<impl>()) {}
windows_pty::windows_pty(windows_pty&&) noexcept            = default;
windows_pty& windows_pty::operator=(windows_pty&&) noexcept = default;
windows_pty::~windows_pty()                                 = default;

result<windows_pty> windows_pty::spawn(const pty_spec& spec) {
    windows_pty self;
    auto& s = *self.p_;

    // ── two pipes, crossed ───────────────────────────────────────────────
    // Output: 128 KiB, so a burst doesn't stall the program on our drain.
    HANDLE in_r = nullptr, out_w = nullptr;
    if (!::CreatePipe(&in_r, &s.in_w, nullptr, 64 * 1024)) return std::unexpected(win_error("CreatePipe(in)"));
    if (!::CreatePipe(&s.out_r, &out_w, nullptr, 128 * 1024)) {
        ::CloseHandle(in_r);
        return std::unexpected(win_error("CreatePipe(out)"));
    }
    // Our end of the input never blocks: WriteFile takes what fits.
    DWORD nowait = PIPE_NOWAIT;
    ::SetNamedPipeHandleState(s.in_w, &nowait, nullptr, nullptr);

    const COORD size{static_cast<SHORT>(spec.cols > 0 ? spec.cols : 80), static_cast<SHORT>(spec.rows > 0 ? spec.rows : 24)};
    const HRESULT hr = ::CreatePseudoConsole(size, in_r, out_w, 0, &s.pc);
    // The pseudoconsole duplicated both ends; ours must go, or its exit
    // would never break the output pipe.
    ::CloseHandle(in_r);
    ::CloseHandle(out_w);
    if (FAILED(hr)) {
        s.pc = nullptr;
        return std::unexpected(win_error("CreatePseudoConsole", static_cast<DWORD>(hr)));
    }

    // ── the command line ─────────────────────────────────────────────────
    std::vector<std::string> argv = spec.argv;
    if (argv.empty()) argv.push_back(default_shell());
    std::string line = resolves_to_batch(argv[0]) ? cmd_command_line(join_command_line(argv)) : join_command_line(argv);
    std::wstring wline = widen(line);
    wline.push_back(L'\0');   // CreateProcessW writes into its command line

    std::wstring wcwd = widen(spec.cwd);
    if (!wcwd.empty() && !is_dir(wcwd)) wcwd = widen(env_var(L"USERPROFILE"));
    if (!wcwd.empty() && !is_dir(wcwd)) wcwd.clear();

    std::vector<wchar_t> env = env_block(spec.env);

    // ── the child, attached to the pseudoconsole ─────────────────────────
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    // Explicit null std handles: otherwise a child of a process that HAS a
    // console (a server started from one) gets ours, prints there, and the
    // pty stays silent while every call says it worked.
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attrs(attr_size);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    if (!::InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr_size))
        return std::unexpected(win_error("InitializeProcThreadAttributeList"));
    if (!::UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, s.pc, sizeof s.pc,
                                     nullptr, nullptr)) {
        const DWORD e = ::GetLastError();
        ::DeleteProcThreadAttributeList(si.lpAttributeList);
        return std::unexpected(win_error("UpdateProcThreadAttribute", e));
    }
    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessW(nullptr, wline.data(), nullptr, nullptr, FALSE,
                                     EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, env.data(),
                                     wcwd.empty() ? nullptr : wcwd.c_str(), &si.StartupInfo, &pi);
    const DWORD e = ::GetLastError();
    ::DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) return std::unexpected(win_error("CreateProcessW", e));
    ::CloseHandle(pi.hThread);
    s.process = pi.hProcess;
    s.pid = pi.dwProcessId;

    // ── the end of the pty is the end of its output ──────────────────────
    if (const auto rel = release_pseudoconsole()) {
        (void)rel(s.pc);   // it exits on its own once its last client goes
    } else if (!::RegisterWaitForSingleObject(&s.exit_wait, s.process, &impl::shell_ended, &s, INFINITE,
                                              WT_EXECUTEONLYONCE)) {
        s.exit_wait = nullptr;   // (then the end comes at hangup())
    }
    return self;
}

borrowed_handle windows_pty::output() const noexcept { return borrowed_handle{p_ ? p_->out_r : nullptr}; }
borrowed_handle windows_pty::input() const noexcept { return borrowed_handle{p_ ? p_->in_w : nullptr}; }

result<std::size_t> windows_pty::read_some(char* buf, std::size_t cap) {
    DWORD avail = 0;
    if (!::PeekNamedPipe(p_->out_r, nullptr, 0, nullptr, &avail, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_HANDLE_EOF) return std::size_t{0};
        return std::unexpected(win_error("PeekNamedPipe", e));
    }
    if (avail == 0) return std::unexpected(error::make(std::errc::operation_would_block, "windows_pty: read"));
    DWORD got = 0;
    if (!::ReadFile(p_->out_r, buf, static_cast<DWORD>(std::min<std::size_t>(cap, avail)), &got, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE) return std::size_t{0};
        return std::unexpected(win_error("ReadFile", e));
    }
    return static_cast<std::size_t>(got);
}

result<std::size_t> windows_pty::write_some(const char* buf, std::size_t len) {
    if (len == 0) return std::size_t{0};
    DWORD put = 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(len, 1u << 20));
    if (!::WriteFile(p_->in_w, buf, want, &put, nullptr)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_NO_DATA || e == ERROR_BROKEN_PIPE)   // (NO_DATA: the pipe is closing)
            return std::unexpected(error{std::errc::broken_pipe, static_cast<std::int32_t>(e), "windows_pty: write"});
        return std::unexpected(win_error("WriteFile", e));
    }
    if (put == 0) return std::unexpected(error::make(std::errc::operation_would_block, "windows_pty: write"));
    return static_cast<std::size_t>(put);
}

result<void> windows_pty::resize(int cols, int rows) {
    const HPCON pc = p_ ? p_->pc : nullptr;
    if (!pc) return {};   // hung up: nobody to tell
    const COORD c{static_cast<SHORT>(std::clamp(cols, 1, 32767)), static_cast<SHORT>(std::clamp(rows, 1, 32767))};
    const HRESULT hr = ::ResizePseudoConsole(pc, c);
    if (FAILED(hr)) return std::unexpected(win_error("ResizePseudoConsole", static_cast<DWORD>(hr)));
    return {};
}

void windows_pty::hangup() noexcept {
    if (p_) close_pc(p_->take_pc());
}

std::uint64_t windows_pty::id() const noexcept { return p_ ? p_->pid : 0; }

std::uint64_t windows_pty::foreground() const {
    // ConPTY has no foreground process group. What a title wants -- what is
    // running in this terminal now -- is the newest process started under
    // the shell (or the shell itself), followed down while it starts more
    // (cargo -> rustc is "cargo": one level, as a job's leader would be).
    if (!p_ || p_->pid == 0) return 0;
    const DWORD shell = p_->pid;
    const std::uint64_t born = created_at(shell);
    const HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return shell;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    DWORD best = 0;
    std::uint64_t newest = 0;
    if (::Process32FirstW(snap, &e)) {
        do {
            if (e.th32ParentProcessID != shell || e.th32ProcessID == shell) continue;
            // A parent id can outlive its process and be reused: a child
            // older than the shell isn't the shell's.
            const std::uint64_t t = created_at(e.th32ProcessID);
            if (t == 0 || t < born) continue;
            if (::_wcsicmp(e.szExeFile, L"conhost.exe") == 0 || ::_wcsicmp(e.szExeFile, L"OpenConsole.exe") == 0) continue;
            if (t >= newest) {
                newest = t;
                best = e.th32ProcessID;
            }
        } while (::Process32NextW(snap, &e));
    }
    ::CloseHandle(snap);
    return best ? best : shell;
}

}  // namespace jaal::platform
