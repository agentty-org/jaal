#pragma once
// jaal::platform::posix_pty — forkpty(3), the master as a watchable handle.
//
// One descriptor is both ends: output() and input() are the same master, so
// a host watches it ONCE (read, plus write while a write would block).
// The child leads its own session with the slave as controlling terminal;
// hangup() is SIGHUP to that session's process group, which is what closing
// a terminal window does.
//
// Reaping: there is none to do. The child is started by a double fork, so
// init (or the nearest subreaper) is its parent and collects it; the host
// sees the end as the master's EOF/EIO, exactly as a terminal does.

#include <cstdint>
#include <memory>

#include "../../core/error.hpp"
#include "../../core/sendable.hpp"
#include "../handle.hpp"
#include "../pty.hpp"

namespace jaal::platform {

class posix_pty {
  public:
    posix_pty(posix_pty&&) noexcept;
    posix_pty& operator=(posix_pty&&) noexcept;
    posix_pty(const posix_pty&)            = delete;
    posix_pty& operator=(const posix_pty&) = delete;
    /// Hangs up (if still running) and closes the master. Never waits.
    ~posix_pty();

    [[nodiscard]] static result<posix_pty> spawn(const pty_spec& spec);

    /// A pty someone else started (the zero that exec'd this one): its
    /// master, taken, and its child's pid. The master is made non-blocking
    /// and close-on-exec.
    [[nodiscard]] static result<posix_pty> adopt(int master, int pid);

    [[nodiscard]] borrowed_handle output() const noexcept;
    [[nodiscard]] borrowed_handle input() const noexcept;
    /// would_block (operation_would_block) when nothing is there; 0 at the end.
    [[nodiscard]] result<std::size_t> read_some(char* buf, std::size_t cap);
    /// would_block when the terminal's input queue is full.
    [[nodiscard]] result<std::size_t> write_some(const char* buf, std::size_t len);
    [[nodiscard]] result<void> resize(int cols, int rows);
    void hangup() noexcept;
    [[nodiscard]] std::uint64_t id() const noexcept;
    [[nodiscard]] std::uint64_t foreground() const;

    /// Give the master up without closing it or hanging up (to hand it to
    /// another program across exec). The child is no longer this object's.
    [[nodiscard]] int release() noexcept;

  private:
    posix_pty();
    struct impl;
    std::unique_ptr<impl> p_;
};

static_assert(Pty<posix_pty>);

}  // namespace jaal::platform

template <> inline constexpr bool jaal::sendable_opt_in<jaal::platform::posix_pty> = true;
