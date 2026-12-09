// The logging seam: Go injects *slog.Logger into Store and Git (nil ->
// slog.Default()); the C++ port injects a log::Logger the same way
// (nullptr -> Default()). Messages are PREFORMATTED by the call sites:
// Go's structured key/value pairs flatten into space-separated
// "key=value" text. Values with spaces stay unquoted — the log is
// operator-facing, tests assert substrings, and slog's quoting rules
// are not part of any wire contract.

#ifndef LUCIEN_LOG_LOG_H
#define LUCIEN_LOG_LOG_H

#include <memory>
#include <string_view>

namespace lucien::log {

// Severities mirroring log/slog's usage across the Go backend: Debug,
// Info, Warn and Error are the four the store and the git executor
// emit.
enum class Level { Debug, Info, Warn, Error };

class Logger {
   public:
    virtual ~Logger()                                       = default;
    virtual void Log(Level level, std::string_view message) = 0;
};

// The default logger: spdlog-backed stderr sink at info level and
// above, mirroring slog.Default()'s destination and threshold.
std::shared_ptr<Logger> Default();

// Builds a fresh stderr logger at the given threshold. The process's
// --debug flag lowers it to Debug (mirroring Go's NewLogger); every
// other consumer uses Default().
std::shared_ptr<Logger> Stderr(Level min_level);

}  // namespace lucien::log

#endif  // LUCIEN_LOG_LOG_H