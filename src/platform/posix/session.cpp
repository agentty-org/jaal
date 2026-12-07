// src/platform/posix/session.cpp — per-user directories, this binary, and a
// detached daemon, the POSIX way.

#include <jaal/meta/target.hpp>
#include "jaal/platform/session.hpp"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <fcntl.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if JAAL_OS_APPLE
#  include <mach-o/dyld.h>   // _NSGetExecutablePath
#endif

extern "C" char** environ;

namespace jaal::platform {

namespace {
std::string env(const char* k) {
    const char* v = std::getenv(k);
    return v && *v ? std::string(v) : std::string{};
}
}  // namespace

std::string home_dir() {
    if (auto h = env("HOME"); !h.empty()) return h;
    if (const passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_dir) return pw->pw_dir;
    return "/";
}

std::string state_dir() {
    if (auto x = env("XDG_STATE_HOME"); !x.empty()) return x;
    return home_dir() + "/.local/state";
}

std::string config_dir() {
    if (auto x = env("XDG_CONFIG_HOME"); !x.empty()) return x;
    return home_dir() + "/.config";
}

std::string runtime_dir(const std::string& app) {
    if (auto x = env("XDG_RUNTIME_DIR"); !x.empty()) return x + "/" + app;
    return "/tmp/" + app + "-" + std::to_string(::getuid());
}

void make_parent_dirs(const std::string& path) noexcept {
    for (std::size_t i = 1; i < path.size(); ++i)
        if (path[i] == '/') ::mkdir(path.substr(0, i).c_str(), 0700);
}

result<void> ensure_private_dir(const std::string& dir) {
    make_parent_dirs(dir);
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return std::unexpected(error::from_errno(errno, "mkdir"));
    struct stat st{};
    if (::stat(dir.c_str(), &st) != 0) return std::unexpected(error::from_errno(errno, "stat"));
    if (st.st_uid != ::getuid()) return std::unexpected(error::make(std::errc::permission_denied, "not owned by this user"));
    // Ours but open to others (a umask, an ACL default): close it.
    if ((st.st_mode & 077) != 0 && (::chmod(dir.c_str(), 0700) != 0 || ::stat(dir.c_str(), &st) != 0 || (st.st_mode & 077) != 0))
        return std::unexpected(error::make(std::errc::permission_denied, "not private to this user"));
    return {};
}

result<void> write_file_atomic(const std::string& path, const std::string& bytes) {
    make_parent_dirs(path);
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return std::unexpected(error::from_errno(errno, "open"));
    const char* p = bytes.data();
    std::size_t left = bytes.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n > 0) { p += n; left -= static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        const int e = errno;
        ::close(fd);
        ::unlink(tmp.c_str());
        return std::unexpected(error::from_errno(e, "write"));
    }
    ::close(fd);
    if (::rename(tmp.c_str(), path.c_str()) != 0) return std::unexpected(error::from_errno(errno, "rename"));
    return {};
}

std::string current_exe() {
    char buf[PATH_MAX];
#if JAAL_OS_APPLE
    std::uint32_t size = sizeof buf;
    char real[PATH_MAX];
    if (::_NSGetExecutablePath(buf, &size) != 0 || !::realpath(buf, real)) return {};
    std::string p(real);
#else
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return {};
    std::string p(buf, static_cast<std::size_t>(n));
#endif
    // replaced since it started (an upgrade): the path is the new binary's
    if (constexpr std::string_view gone = " (deleted)"; p.ends_with(gone)) p.resize(p.size() - gone.size());
    return p;
}

std::uint64_t current_pid() noexcept { return static_cast<std::uint64_t>(::getpid()); }

std::string current_dir() {
    char buf[PATH_MAX];
    return ::getcwd(buf, sizeof buf) ? std::string(buf) : std::string();
}

result<std::uint64_t> spawn_detached(const std::vector<std::string>& argv, const std::string& log,
                                     const std::vector<std::pair<std::string, std::string>>& extra) {
    if (argv.empty()) return std::unexpected(error::make(std::errc::invalid_argument, "spawn_detached: no argv"));
    // Before fork: the child can't allocate.
    std::vector<std::string> args = argv;
    std::vector<char*> cargv;
    for (auto& a : args) cargv.push_back(a.data());
    cargv.push_back(nullptr);
    std::vector<std::string> env_store;
    for (char** e = environ; e && *e; ++e) {
        const std::string_view kv{*e};
        bool replaced = false;
        for (const auto& [k, v] : extra)
            if (kv.size() > k.size() && kv.starts_with(k) && kv[k.size()] == '=') { replaced = true; break; }
        if (!replaced) env_store.emplace_back(kv);
    }
    for (const auto& [k, v] : extra) env_store.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& e : env_store) envp.push_back(e.data());
    envp.push_back(nullptr);
    const std::string logp = log.empty() ? std::string("/dev/null") : log;

    int pp[2];
    if (::pipe(pp) != 0) return std::unexpected(error::from_errno(errno, "pipe"));
    ::fcntl(pp[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(pp[1], F_SETFD, FD_CLOEXEC);
    const ::pid_t mid = ::fork();
    if (mid < 0) {
        const int e = errno;
        ::close(pp[0]);
        ::close(pp[1]);
        return std::unexpected(error::from_errno(e, "fork"));
    }
    if (mid == 0) {
        ::setsid();
        const ::pid_t child = ::fork();
        if (child != 0) {
            const int v = child > 0 ? static_cast<int>(child) : -1;
            (void)!::write(pp[1], &v, sizeof v);
            ::_exit(0);
        }
        const int in = ::open("/dev/null", O_RDONLY);
        const int out = ::open(logp.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (in >= 0) ::dup2(in, 0);
        if (out >= 0) { ::dup2(out, 1); ::dup2(out, 2); }
        ::umask(077);
        (void)!::chdir("/");
        environ = envp.data();
        ::execv(cargv[0], cargv.data());
        ::_exit(127);
    }
    ::close(pp[1]);
    int st = 0;
    while (::waitpid(mid, &st, 0) < 0 && errno == EINTR) {}
    int pid = -1;
    const bool got = ::read(pp[0], &pid, sizeof pid) == static_cast<ssize_t>(sizeof pid);
    ::close(pp[0]);
    if (!got || pid <= 0) return std::unexpected(error::make(std::errc::resource_unavailable_try_again, "fork"));
    return static_cast<std::uint64_t>(pid);
}

bool std_is_terminal(int which) noexcept { return ::isatty(which) != 0; }

cells std_terminal_size(int which) noexcept {
    winsize ws{};
    if (::ioctl(which, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0) return {};
    return {ws.ws_col, ws.ws_row};
}

void std_write(int which, std::string_view bytes) noexcept {
    const char* p = bytes.data();
    std::size_t left = bytes.size();
    while (left > 0) {
        const ssize_t n = ::write(which, p, left);
        if (n > 0) { p += n; left -= static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        return;
    }
}

}  // namespace jaal::platform
