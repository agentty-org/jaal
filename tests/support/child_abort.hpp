#pragma once
// tests/support/child_abort.hpp — "does this abort?", on every OS.
//
// A test re-runs its own binary with `--child <name>`; main() hands that to
// run_child(), which runs the named case and exits. The parent watches the
// child through jaal's own process capability (so the check is portable and
// bounded: a child that hangs is killed after 5 s and counts as "did not
// abort" -- this is how self-deadlocks are caught, so it must never become one).
//
// How an abort looks: SIGABRT on POSIX; on Windows the CRT's abort() exits
// with code 3.

#include <jaal/meta/target.hpp>
#include <jaal/platform.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <map>
#include <string>
#include <thread>

namespace jaal_test {

inline std::string& self_path() {
    static std::string p;
    return p;
}

/// Call first in main(). Returns true when this process is a child (the
/// case has run and the caller should return its result).
template <class Cases>
bool run_child(int argc, char** argv, const Cases& cases) {
    self_path() = argv[0];
    if (argc < 3 || std::strcmp(argv[1], "--child") != 0) return false;
    std::freopen(JAAL_OS_WINDOWS ? "NUL" : "/dev/null", "w", stderr);   // the abort message is expected
#if JAAL_OS_WINDOWS
    // no "abort() was called" dialog, no Windows Error Reporting
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    if (auto it = cases.find(argv[2]); it != cases.end()) it->second();
    std::_Exit(0);
}

/// Run case `name` in a child: did it abort?
inline bool aborts(const char* name) {
    namespace pf = jaal::platform;
    pf::process_spec spec;
    std::string exe = pf::current_exe();
    if (exe.empty()) exe = self_path();
    spec.argv = {exe, "--child", name};
    spec.stdout_to = pf::stream_to::null;
    spec.stderr_to = pf::stream_to::null;
    auto p = pf::native_process::spawn(spec);
    if (!p) {
        std::fprintf(stderr, "FAIL: couldn't start the child for %s\n", name);
        return false;
    }
    for (int i = 0; i < 500; ++i) {
        if (auto st = p->reap()) {
#if JAAL_OS_WINDOWS
            return st->how == pf::exit_status::kind::exited && st->code == 3;
#else
            return st->how == pf::exit_status::kind::signalled && st->code == SIGABRT;
#endif
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    (void)p->stop(pf::stop_mode::forceful, pf::stop_scope::tree);
    for (int i = 0; i < 100 && !p->reap(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::fprintf(stderr, "FAIL: %s: a child that should have aborted hung (killed after 5 s)\n", name);
    return false;
}

}  // namespace jaal_test
