// The process entry point (cmd/lucien/main.go counterpart): config,
// index, store, worker, api — the wiring order of plan §3.1. Flags:
// --config PATH (default lucien.toml) and --debug (lower the log
// threshold to Debug: access lines, auth decisions, whisper calls,
// worker cycles). The harness contract: the bound address is announced
// on stderr as "addr=HOST:PORT" once listening (port 0 in config means
// ephemeral; wildcard binds announce 127.0.0.1, the honest local name).
//
// Shutdown: SIGINT/SIGTERM stop the listener and join the worker loop.
// DISCLOSED: httplib offers no request drain, so in-flight requests at
// shutdown may be cut (Go grants a 5s drain grace); single-user
// homelab surface, accepted.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include <httplib.h>  // the router's full type: main binds and stops it

#include "api/server.h"
#include "config/config.h"
#include "index/index.h"
#include "log/log.h"
#include "store/git.h"
#include "store/store.h"
#include "worker/worker.h"

namespace {

std::atomic<bool> g_stop{false};

void OnSignal(int) { g_stop.store(true); }

// Go's version var (ldflags-injected there); the C++ build carries a
// constant.
constexpr const char* kVersion = "dev";

using lucien::log::Level;

// Go's logResolvedConfig: the effective config at debug level so a "why
// is it doing THAT" report is answerable from the log alone. Client
// NAMES are printed; token hashes never are (they are the secrets).
void LogResolvedConfig(const lucien::config::Config& cfg,
                       const std::shared_ptr<lucien::log::Logger>& log) {
    std::string names;
    for (const auto& c : cfg.clients) {
        if (!names.empty()) {
            names += ",";
        }
        names += c.name;
    }
    log->Log(Level::Debug,
             "resolved config bind=" + cfg.bind +
                 " port=" + std::to_string(cfg.port) +
                 " notes_dir=" + cfg.notes_dir +
                 " index_path=" + cfg.index_path +
                 " whisper_url=" + cfg.whisper_url +
                 " whisper_language=" + cfg.whisper_language +
                 " clients=" + names +
                 " max_retries=" + std::to_string(cfg.max_retries) +
                 " backoff=" + std::to_string(cfg.backoff_base_seconds) +
                 "s*" + std::to_string(cfg.backoff_factor) + "^n capped " +
                 std::to_string(cfg.backoff_cap_seconds) + "s" +
                 " worker_idle_poll_seconds=" +
                 std::to_string(cfg.worker_idle_poll_seconds) +
                 " trash_retention_days=" +
                 std::to_string(cfg.trash_retention_days) +
                 " max_upload_mb=" + std::to_string(cfg.max_upload_mb));
}

int Run(const std::string& config_path,
        const std::shared_ptr<lucien::log::Logger>& log) {
    log->Log(Level::Info, std::string("lucien ") + kVersion + " starting");

    auto cfg = lucien::config::Load(config_path);
    if (!cfg) {
        log->Log(Level::Error, "fatal err=" + cfg.error());
        return 1;
    }
    LogResolvedConfig(*cfg, log);

    auto idx = lucien::index::Index::Open(cfg->index_path);
    if (!idx) {
        log->Log(Level::Error, "fatal err=index: " + idx.error().message);
        return 1;
    }

    lucien::store::Git git(cfg->notes_dir, log);
    // Index::Open hands back a unique_ptr; the store takes the
    // interface reference (index::Index implements store::Index).
    lucien::store::Store store(cfg->notes_dir, git, **idx, log);
    auto init = store.Init();
    if (!init) {
        log->Log(Level::Error, "fatal err=store init: " + init.error().message);
        return 1;
    }

    lucien::worker::Worker worker(store, **idx, *cfg, log);
    // DESIGN.md 6 rule 3: boot recovery runs before the loop AND
    // before serving.
    worker.ResetRunning();

    lucien::api::Server server(store, **idx, *cfg, log);
    auto svr = server.BuildRouter();
    if (!svr) {
        log->Log(Level::Error, "fatal err=router build failed");
        return 1;
    }

    // Bind: port 0 means ephemeral; the announcement reports the ACTUAL
    // bound port. Wildcard binds announce 127.0.0.1 (Go's rule).
    const std::string bind_host =
        cfg->bind.empty() ? std::string("0.0.0.0") : cfg->bind;
    int bound_port = 0;
    if (cfg->port == 0) {
        bound_port = svr->bind_to_any_port(bind_host);
        if (bound_port <= 0) {
            log->Log(Level::Error,
                     "fatal err=listen " + bind_host + ":" +
                         std::to_string(cfg->port));
            return 1;
        }
    } else if (!svr->bind_to_port(bind_host, cfg->port)) {
        log->Log(Level::Error,
                 "fatal err=listen " + bind_host + ":" +
                     std::to_string(cfg->port));
        return 1;
    } else {
        bound_port = cfg->port;
    }
    log->Log(Level::Debug, "listening local_addr=" + bind_host + ":" +
                               std::to_string(bound_port));
    std::string announce_host = bind_host;
    if (announce_host.empty() || announce_host == "0.0.0.0" ||
        announce_host == "::" || announce_host == "[::]") {
        announce_host = "127.0.0.1";
    }
    std::fprintf(stderr, "addr=%s:%d\n", announce_host.c_str(), bound_port);

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    // The watcher ends the listener when a signal lands; listen_after_bind
    // then returns on the main thread, which joins the worker.
    std::thread watcher([&svr] {
        while (!g_stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        svr->stop();
    });

    worker.Start();
    svr->listen_after_bind();
    watcher.join();

    worker.Stop();
    log->Log(Level::Debug, "worker loop stopped");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string config_path = "lucien.toml";
    bool debug = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "lucien: %s needs a value\n",
                             arg.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--config") {
            config_path = next();
        } else if (arg == "--debug") {
            debug = true;
        } else {
            std::fprintf(stderr, "lucien: unknown flag %s\n", arg.c_str());
            return 2;
        }
    }

    auto log = debug ? lucien::log::Stderr(Level::Debug)
                     : lucien::log::Default();
    if (debug) {
        log->Log(Level::Info, "debug logging enabled");
    }
    return Run(config_path, log);
}