// stub_whisper binary: the system-test stand-in for the Whisper Turbo
// service (DESIGN.md 7.1). Usage:
//
//   stub_whisper --port 0 [--mode ok|error500|error422|garbage|refuse|delay]
//                [--transcript TEXT] [--delay-ms N] [--record FILE.ndjson]
//
// Prints "event=stub_listen addr=127.0.0.1:<port> mode=<mode>" on stderr
// once listening (the harness contract), serves until SIGINT/SIGTERM.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "testing/stub_whisper/stub_whisper.h"

namespace {

std::atomic<bool> g_stop{false};

void OnSignal(int) { g_stop.store(true); }

[[noreturn]] void Usage(const char* msg) {
    std::fprintf(stderr, "stub_whisper: %s\n", msg);
    std::exit(2);
}

}  // namespace

int main(int argc, char** argv) {
    int port               = 0;
    std::string mode_s     = "ok";
    std::string transcript = "stub transcript";
    std::string record;
    long long delay_ms = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next             = [&]() -> const char* {
            if (i + 1 >= argc) {
                Usage((arg + " needs a value").c_str());
            }
            return argv[++i];
        };
        if (arg == "--port") {
            port = std::atoi(next());
        } else if (arg == "--mode") {
            mode_s = next();
        } else if (arg == "--transcript") {
            transcript = next();
        } else if (arg == "--delay-ms") {
            delay_ms = std::atoll(next());
        } else if (arg == "--record") {
            record = next();
        } else {
            Usage(("unknown flag " + arg).c_str());
        }
    }

    using namespace lucien::testing::stub_whisper;
    Mode mode;
    if (!ModeFromString(mode_s, mode)) {
        Usage(("invalid mode " + mode_s).c_str());
    }

    StubWhisper stub(std::move(transcript));
    stub.SetMode(mode);
    if (delay_ms > 0) {
        stub.SetDelay(std::chrono::milliseconds(delay_ms));
    }
    if (!record.empty()) {
        stub.SetRecordFile(record);
    }
    const int bound = stub.Start(port);
    if (bound <= 0) {
        std::fprintf(stderr, "stub_whisper: listen failed\n");
        return 1;
    }
    std::fprintf(stderr, "event=stub_listen addr=127.0.0.1:%d mode=%s\n", bound,
                 std::string(ModeName(mode)).c_str());

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    stub.Stop();
    return 0;
}