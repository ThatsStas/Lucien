#include "log/log.h"

#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/spdlog.h>

namespace lucien::log {
namespace {

class SpdlogAdapter final : public Logger {
  public:
    explicit SpdlogAdapter(std::shared_ptr<spdlog::logger> lg)
        : lg_(std::move(lg)) {}

    void Log(Level level, std::string_view message) override {
        // The message travels as an fmt ARGUMENT, never as the format
        // string, so braces inside log payloads stay literal.
        switch (level) {
            case Level::Debug:
                lg_->debug("{}", message);
                break;
            case Level::Info:
                lg_->info("{}", message);
                break;
            case Level::Warn:
                lg_->warn("{}", message);
                break;
            case Level::Error:
                lg_->error("{}", message);
                break;
        }
    }

  private:
    std::shared_ptr<spdlog::logger> lg_;
};

}  // namespace

std::shared_ptr<Logger> Default() {
    static const std::shared_ptr<Logger> kDefault = [] {
        auto sink = std::make_shared<spdlog::sinks::stderr_sink_mt>();
        auto lg = std::make_shared<spdlog::logger>("lucien",
                                                  std::move(sink));
        lg->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
        lg->set_level(spdlog::level::info);  // slog.Default()'s threshold
        return std::static_pointer_cast<Logger>(
            std::make_shared<SpdlogAdapter>(lg));
    }();
    return kDefault;
}

std::shared_ptr<Logger> Stderr(Level min_level) {
    auto sink = std::make_shared<spdlog::sinks::stderr_sink_mt>();
    auto lg = std::make_shared<spdlog::logger>("lucien", std::move(sink));
    lg->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
    switch (min_level) {
        case Level::Debug:
            lg->set_level(spdlog::level::debug);
            break;
        case Level::Info:
            lg->set_level(spdlog::level::info);
            break;
        case Level::Warn:
            lg->set_level(spdlog::level::warn);
            break;
        case Level::Error:
            lg->set_level(spdlog::level::err);
            break;
    }
    return std::static_pointer_cast<Logger>(
        std::make_shared<SpdlogAdapter>(lg));
}

}  // namespace lucien::log