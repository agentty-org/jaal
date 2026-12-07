#pragma once
// jaal::platform — the facts about the user's session every daemon-and-
// client program asks the OS: where per-user files go, which binary this is,
// how to start a copy of it that outlives the terminal it came from, and
// whether stdin/stdout are a terminal and how big it is.
//
// None of it is policy. The directories are the OS's own conventions:
//
//                  POSIX                                    Windows
//   runtime_dir    $XDG_RUNTIME_DIR, else /tmp/<app>-<uid>  %LOCALAPPDATA%\Temp\<app>
//   state_dir      $XDG_STATE_HOME, else ~/.local/state     %LOCALAPPDATA%
//   config_dir     $XDG_CONFIG_HOME, else ~/.config         %APPDATA%
//   home_dir       $HOME                                    %USERPROFILE%
//
// runtime_dir is for sockets: ensure_private_dir() makes it and refuses one
// someone else can enter (0700 owned by us; on Windows the user profile is
// already private to its owner).

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jaal/meta/target.hpp>
#include "../core/error.hpp"
#include "handle.hpp"

namespace jaal::platform {

[[nodiscard]] std::string home_dir();
[[nodiscard]] std::string state_dir();
[[nodiscard]] std::string config_dir();
/// Where `app`'s sockets go (not created; see ensure_private_dir).
[[nodiscard]] std::string runtime_dir(const std::string& app);

/// Make `dir` (and its parents) if missing; refuse one that is not private
/// to the current user.
[[nodiscard]] result<void> ensure_private_dir(const std::string& dir);
/// Make every directory above `path` (permission 0700 where that exists).
void make_parent_dirs(const std::string& path) noexcept;
/// Replace `path` with `bytes` atomically (a temp file, renamed over it),
/// readable by the owner alone.
[[nodiscard]] result<void> write_file_atomic(const std::string& path, const std::string& bytes);

/// The path separator ('/' or '\\'), and the path joined.
inline constexpr char path_sep =
#if JAAL_OS_WINDOWS
    '\\';
#else
    '/';
#endif
[[nodiscard]] inline std::string join_path(std::string a, const std::string& b) {
    if (!a.empty() && a.back() != '/' && a.back() != '\\') a.push_back(path_sep);
    return a + b;
}

/// The running binary's full path ("" when the OS won't say).
[[nodiscard]] std::string current_exe();
[[nodiscard]] std::uint64_t current_pid() noexcept;
/// The current directory ("" when it's gone).
[[nodiscard]] std::string current_dir();

/// Start `argv` detached from this terminal and this process: its own
/// session (POSIX: setsid after a double fork, so init reaps it; Windows: no
/// console, not in our job, a process group of its own), stdin from the null
/// device, stdout and stderr appended to `log` (or the null device when
/// empty). `env` is layered over ours. Returns once it has started; its pid.
[[nodiscard]] result<std::uint64_t> spawn_detached(const std::vector<std::string>& argv, const std::string& log,
                                                   const std::vector<std::pair<std::string, std::string>>& env = {});

/// Is this standard stream (0, 1, 2) a terminal?
[[nodiscard]] bool std_is_terminal(int which) noexcept;
/// The terminal's size on this standard stream, or {0, 0}.
struct cells { int cols = 0, rows = 0; };
[[nodiscard]] cells std_terminal_size(int which) noexcept;
/// Write all of `bytes` to a standard stream (1 or 2), unbuffered.
void std_write(int which, std::string_view bytes) noexcept;

}  // namespace jaal::platform
