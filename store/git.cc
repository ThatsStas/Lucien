#include "store/git.h"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <utility>

namespace lucien::store {
namespace {

namespace fs = std::filesystem;

// serviceIdent keeps commits deterministic and working on machines
// without a global git identity (like CI temp repos). DESIGN.md 12 has
// no config knob for this; the choice is recorded in the Go DoD report
// (git.go:30-36).
constexpr const char* kServiceName  = "Lucien";
constexpr const char* kServiceEmail = "lucien@localhost";

// The flattened errno reason, the same category as the store's
// IoFlatten (which lives in store.cc's anonymous namespace).
StoreError IoFlatten(int err_no) {
    return StoreError{StoreErrorKind::Io,
                      std::generic_category().message(err_no)};
}

std::string JoinArgs(const std::vector<std::string>& args) {
    std::string out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i > 0)
            out += " ";
        out += args[i];
    }
    return out;
}

std::string TrimAscii(std::string s) {
    const char* ws = " \t\n\v\f\r";
    const auto b   = s.find_first_not_of(ws);
    if (b == std::string::npos)
        return "";
    const auto e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

// Go's ExitError text for a signaled child: "signal: <name>", where
// the name is the lowercased strsignal core ("killed", "terminated",
// "segmentation fault", ...). Approximated via strsignal; the corner
// never fires for well-behaved git invocations.
std::string SignalDeathText(int sig) {
#ifdef __GLIBC__
    const char* desc = ::strsignal(sig);
#else
    const char* desc = nullptr;
#endif
    std::string name =
        desc != nullptr ? desc : std::string("signal ") + std::to_string(sig);
    for (char& c : name) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (!name.empty() && name.back() == '.')
        name.pop_back();
    return "signal: " + name;
}

}  // namespace

Git::Git(std::filesystem::path dir, std::shared_ptr<log::Logger> logger)
    : dir_(std::move(dir)), log_(logger ? std::move(logger) : log::Default()) {}

std::expected<void, StoreError> Git::Init() {
    // git.go:43-53: an existing .git (ANY stat success, file or dir)
    // short-circuits. The error_code overload of fs::exists NEVER
    // throws: every stat error (ENOENT, EACCES, ELOOP, ENOTDIR) comes
    // back false, mirroring Go's "any os.Stat error means not a repo,
    // proceed to init". The throwing overload would raise
    // filesystem_error on EACCES/ELOOP and escape an expected-speaking
    // function, breaking parity.
    std::error_code ec;
    if (fs::exists(dir_ / ".git", ec)) {
        return {};
    }
    if (auto r = Run({"init", "-b", "main"}); !r) {
        log_->Log(log::Level::Error, "git init failed dir=" + dir_.string() +
                                         " err=" + r.error().message);
        return r;
    }
    log_->Log(log::Level::Info, "notes repo initialized dir=" + dir_.string());
    return {};
}

std::expected<void, StoreError> Git::CommitPaths(
    const std::vector<std::string>& paths, const std::string& message) {
    // git.go:58-76.
    if (paths.empty()) {
        return {};
    }
    std::vector<std::string> add_args{"add", "-A", "--"};
    add_args.insert(add_args.end(), paths.begin(), paths.end());
    if (auto r = Run(add_args); !r) {
        std::string joined;
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (i > 0)
                joined += " ";
            joined += paths[i];
        }
        log_->Log(log::Level::Error, "git add failed dir=" + dir_.string() +
                                         " paths=[" + joined + "]" +
                                         " err=" + r.error().message);
        return r;
    }
    auto r = Run({"-c", std::string("user.name=") + kServiceName, "-c",
                  std::string("user.email=") + kServiceEmail, "commit", "-m",
                  message});
    if (!r &&
        r.error().message.find("nothing to commit") != std::string::npos) {
        // A no-op commit is NOT an operator event: history is content
        // history (DESIGN.md 10), the skip stays at debug.
        log_->Log(log::Level::Debug, "git commit skipped message=" + message);
        return {};
    }
    if (!r) {
        log_->Log(log::Level::Error, "git commit failed dir=" + dir_.string() +
                                         " message=" + message +
                                         " err=" + r.error().message);
    }
    return r;
}

std::expected<void, StoreError> Git::Run(const std::vector<std::string>& args) {
    // git.go:78-89: exec "git -C dir args..." with combined output.
    // fork/execvp + pipe; the parent drains the pipe BEFORE waitpid,
    // so a chatty git cannot deadlock the pair.
    const auto start = std::chrono::steady_clock::now();

    // Assembles Go's run() error envelope "git <args>: <err>: <trimmed
    // out>" (git.go:83-84). Go wraps EVERY error out of CombinedOutput,
    // pipe/fork/output-copy infrastructure failures included, so the
    // infra paths below wear the envelope too. Their inner text is the
    // flattened errno reason where Go carries the exec package's
    // phrasing ("fork/exec ..."); the output slot keeps whatever
    // partial output was drained before the failure.
    auto envelope = [&args](const std::string& err_text,
                            const std::string& out) {
        return StoreError{
            StoreErrorKind::Io,
            "git " + JoinArgs(args) + ": " + err_text + ": " + TrimAscii(out)};
    };

    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) {
        return std::unexpected(envelope(IoFlatten(errno).message, ""));
    }
    // argv is built ABOVE the fork: between fork and execvp only
    // async-signal-safe functions may run in a multithreaded child,
    // and std::vector allocates. Every pointee is stable for the
    // duration of Run (static literals, dir_'s buffer, the caller's
    // args vector), so the pointers stay valid across the fork.
    std::vector<char*> argv;
    argv.reserve(args.size() + 4);
    argv.push_back(const_cast<char*>("git"));
    argv.push_back(const_cast<char*>("-C"));
    argv.push_back(const_cast<char*>(dir_.c_str()));
    for (const auto& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int err = errno;
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        return std::unexpected(envelope(IoFlatten(err).message, ""));
    }
    if (pid == 0) {
        // Child: both streams into the pipe, stdin from /dev/null
        // (Go's nil Stdin equivalent), then exec. Nothing allocated
        // happens between here and execvp.
        ::dup2(pipe_fds[1], STDOUT_FILENO);
        ::dup2(pipe_fds[1], STDERR_FILENO);
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        const int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }
        ::execvp("git", argv.data());
        // DISCLOSED CORNER: git missing from PATH. Go's exec.Command
        // reports "exec: \"git\": executable file not found in $PATH";
        // this port exits 127 with empty output, so the error reads
        // "git <args>: exit status 127: ". Both fail LOUD; the text
        // differs in a corner the backend never ships into.
        ::_exit(127);
    }

    ::close(pipe_fds[1]);
    std::string out;
    char buf[4096];
    for (;;) {
        const auto nr = ::read(pipe_fds[0], buf, sizeof buf);
        if (nr < 0) {
            const int err = errno;
            if (err == EINTR)
                continue;
            ::close(pipe_fds[0]);
            // Reap with EINTR retry as well: a signal landing exactly
            // here must not strand a zombie until process exit.
            int status = 0;
            for (;;) {
                const auto w = ::waitpid(pid, &status, 0);
                if (w < 0 && errno == EINTR)
                    continue;
                break;
            }
            // Partial output rides along, as Go's CombinedOutput does.
            return std::unexpected(envelope(IoFlatten(err).message, out));
        }
        if (nr == 0)
            break;
        out.append(buf, static_cast<std::size_t>(nr));
    }
    ::close(pipe_fds[0]);

    int status = 0;
    for (;;) {
        const auto w = ::waitpid(pid, &status, 0);
        if (w < 0 && errno == EINTR)
            continue;
        break;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        log_->Log(log::Level::Debug, "git command args=" + JoinArgs(args) +
                                         " dur_ms=" + std::to_string(ms));
        return {};
    }

    std::string err_text;
    if (WIFEXITED(status)) {
        err_text = "exit status " + std::to_string(WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        err_text = SignalDeathText(WTERMSIG(status));
    } else {
        err_text = "wait status " + std::to_string(status);
    }
    // The envelope mirrors git.go:83-84; the output is whitespace-
    // trimmed (ASCII trim; git output carries no exotic whitespace in
    // the failure shapes that matter).
    return std::unexpected(envelope(err_text, out));
}

}  // namespace lucien::store