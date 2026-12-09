// Config layer: the typed configuration file, its defaults and its
// validation rules. Counterpart of internal/config/config.go (DESIGN.md 12).
// Error messages match the Go originals exactly because the startup path
// surfaces them to operators. A zero value in the file means "unset": an
// explicit max_retries = 0 is not expressible, 0 selects the default 10.

#ifndef LUCIEN_CONFIG_CONFIG_H
#define LUCIEN_CONFIG_CONFIG_H

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace lucien::config {

// One bearer-token holder (phone, web, agent, ribbon).
struct Client {
    std::string name;
    std::string token_sha256;
};

// The full typed configuration. Member order mirrors the Go struct order.
// Fields absent in TOML take the documented defaults after Parse.
struct Config {
    // API binding. Port 0 means ephemeral (used by system tests).
    std::string bind;
    int64_t port = 0;

    // Storage. notes_dir is the git-versioned notes repository; index_path
    // is the derived SQLite cache, kept OUTSIDE notes_dir so it never
    // pollutes the notes git repo (DESIGN 3.1).
    std::string notes_dir;
    std::string index_path;

    std::vector<Client> clients;

    // Transcription (DESIGN 7.1). Language "auto" sends language=auto;
    // "" omits the parameter entirely. The loader defaults it to "auto".
    std::string whisper_url;
    std::string whisper_language;

    // Backoff per DESIGN 4: next_retry_at = now + min(base*factor^n, cap).
    int64_t backoff_base_seconds = 0;
    int64_t backoff_factor       = 0;
    int64_t backoff_cap_seconds  = 0;
    int64_t max_retries          = 0;

    // Bounds the worker's sleep even when no wake signal arrives: DESIGN 6
    // rule 2 demands "a lost signal degrades to a delayed retry, never a
    // stuck note", which requires a ceiling on event-driven waiting.
    int64_t worker_idle_poll_seconds = 0;

    int64_t trash_retention_days = 0;
    int64_t max_upload_mb        = 0;

    // TLS is present from day one but unused in v1 (DESIGN 12): the VPN
    // provides transport security; enabling TLS later is a config change.
    std::string tls_cert_file;
    std::string tls_key_file;
};

// Load reads, decodes, defaults and validates the config file at path.
// Failures carry the Go loader's message format ("config: ...").
std::expected<Config, std::string> Load(const std::string& path);

// Parse validates in-memory TOML (the same contract Load applies to bytes
// read from disk).
std::expected<Config, std::string> Parse(std::string_view data);

}  // namespace lucien::config

#endif  // LUCIEN_CONFIG_CONFIG_H