// Behavioural spec for the config port, mirroring
// internal/config/config_test.go test for test, plus pins for behaviours the Go
// suite leaves implicit: the zero-means-unset quirk, the validate order after
// defaults, the dotted rendering of unknown keys inside [[clients]] (BurntSushi
// reports "clients.<key>", verified against the library), the case-insensitive
// URL scheme (Go's url.Parse lowercases it), and type mismatches surfacing as
// parse-class errors the way BurntSushi's decoder rejects them.

#include "config.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace lucien::config {
namespace {

// Prefix assertion for the error envelopes whose full text the Go suite
// leaves unpinned (parse-class and read-class errors).
#define EXPECT_ERR_STARTS_WITH(actual, prefix)             \
    EXPECT_TRUE(std::string(actual).rfind(prefix, 0) == 0) \
        << "got: " << (actual)

// A complete, minimal, valid TOML config for tests to mutate (Go's valid()).
// Built with @@TOKEN_*@@ placeholders rather than raw-string concatenation:
// a raw string whose content ends in a quote needs the terminator ") to be
// contiguous, and a stray space there silently swallows the rest of the
// document (caught the hard way during slice 1.3 development).
std::string Hex64(char c) { return std::string(64, c); }

void ReplaceAll(std::string& s, std::string_view from, std::string_view to) {
    for (std::size_t pos; (pos = s.find(from)) != std::string::npos;) {
        s.replace(pos, from.size(), to);
    }
}

std::string ValidToml() {
    std::string s = R"(
bind = "127.0.0.1"
port = 8188
notes_dir = "/tmp/notes"
index_path = "/tmp/notes-index.sqlite"
whisper_url = "http://127.0.0.1:9001/v1/audio/transcriptions"

[[clients]]
name = "phone"
token_sha256 = "@@TOKEN_A@@"

[[clients]]
name = "web"
token_sha256 = "@@TOKEN_B@@"
)";
    ReplaceAll(s, "@@TOKEN_A@@", Hex64('a'));
    ReplaceAll(s, "@@TOKEN_B@@", Hex64('b'));
    return s;
}

// dropLine removes the "key = ..." line for the given key (Go's dropLine:
// split on newlines, drop matching lines, rejoin; the trailing empty segment
// keeps the document's final newline alive).
std::string DropLine(const std::string& toml, std::string_view key) {
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (true) {
        const auto nl = toml.find('\n', pos);
        if (nl == std::string::npos) {
            lines.push_back(toml.substr(pos));
            break;
        }
        lines.push_back(toml.substr(pos, nl - pos));
        pos = nl + 1;
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i)
            out += "\n";
        const std::string& line = lines[i];
        const auto trimmed      = line.find_first_not_of(" \t");
        const std::string_view view =
            (trimmed == std::string::npos)
                ? std::string_view{}
                : std::string_view(line).substr(trimmed);
        const bool is_key_line = view.size() >= key.size() + 2 &&
                                 view.substr(0, key.size()) == key &&
                                 view.substr(key.size(), 2) == " =";
        if (!is_key_line)
            out += line;
    }
    return out;
}

// Locates a data-dependency file under the Bazel runfiles tree, falling back
// to the plain relative path for direct runs.
std::string TestDataPath(const char* rel) {
    if (const char* srcdir = std::getenv("TEST_SRCDIR")) {
        if (const char* ws = std::getenv("TEST_WORKSPACE")) {
            const auto p = std::filesystem::path(srcdir) / ws / rel;
            if (std::filesystem::exists(p))
                return p.string();
        }
        const auto flat = std::filesystem::path(srcdir) / rel;
        if (std::filesystem::exists(flat))
            return flat.string();
    }
    return rel;
}

class ConfigTest : public ::testing::Test {
   protected:
    void SetUp() override {
        dir_ = std::filesystem::temp_directory_path() /
               ("lucien-config-test-" + std::to_string(++counter_));
        std::filesystem::create_directories(dir_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    std::expected<Config, std::string> LoadToml(const std::string& toml) {
        const auto path = dir_ / "config.toml";
        std::ofstream out(path);
        out << toml;
        out.close();
        return Load(path.string());
    }

    static inline int counter_ = 0;
    std::filesystem::path dir_;
};

// ---------------------------------------------------------------------------
// Ports of config_test.go
// ---------------------------------------------------------------------------

TEST_F(ConfigTest, ValidMinimalAppliesDefaults) {
    const auto r = LoadToml(ValidToml());
    ASSERT_TRUE(r.has_value()) << r.error();
    const Config& cfg = *r;
    EXPECT_EQ(cfg.bind, "127.0.0.1");
    EXPECT_EQ(cfg.port, 8188);
    EXPECT_EQ(cfg.notes_dir, "/tmp/notes");
    ASSERT_EQ(cfg.clients.size(), 2u);
    EXPECT_EQ(cfg.clients[0].name, "phone");
    // Defaults from DESIGN.md 4 and 3.1.
    EXPECT_EQ(cfg.backoff_base_seconds, 60);
    EXPECT_EQ(cfg.backoff_factor, 2);
    EXPECT_EQ(cfg.backoff_cap_seconds, 3600);
    EXPECT_EQ(cfg.max_retries, 10);
    EXPECT_EQ(cfg.trash_retention_days, 30);
    EXPECT_EQ(cfg.max_upload_mb, 50);
    EXPECT_EQ(cfg.worker_idle_poll_seconds, 30);
    EXPECT_EQ(cfg.whisper_language, "auto");
}

TEST_F(ConfigTest, RejectsMissingRequiredField) {
    for (const std::string field :
         {"bind", "notes_dir", "index_path", "whisper_url"}) {
        const auto r = LoadToml(DropLine(ValidToml(), field));
        ASSERT_FALSE(r.has_value())
            << "config missing " << field << " accepted";
        EXPECT_EQ(r.error(), "config: " + field + " is required") << field;
    }
}

TEST_F(ConfigTest, RejectsMissingClients) {
    const auto r = LoadToml(
        R"(
bind = "127.0.0.1"
port = 8188
notes_dir = "/tmp/notes"
index_path = "/tmp/idx.sqlite"
whisper_url = "http://127.0.0.1:9001/v1/audio/transcriptions"
)");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(
        r.error(),
        "config: clients is required (at least one {name, token_sha256})");
}

TEST_F(ConfigTest, RejectsMalformedClientToken) {
    std::string src = ValidToml();
    const auto pos  = src.find(Hex64('a'));
    ASSERT_NE(pos, std::string::npos);
    src.replace(pos, 64, "deadbeef");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(),
              "config: client \"phone\": token_sha256 must be 64 hex chars");
}

TEST_F(ConfigTest, RejectsDuplicateClientNames) {
    std::string src = ValidToml() +
                      R"(
[[clients]]
name = "phone"
token_sha256 = "@@TOKEN_C@@"
)";
    ReplaceAll(src, "@@TOKEN_C@@", Hex64('c'));
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: duplicate client name \"phone\"");
}

TEST_F(ConfigTest, RejectsBadWhisperURL) {
    std::string src   = ValidToml();
    const auto needle = "\"http://127.0.0.1:9001/v1/audio/transcriptions\"";
    const auto pos    = src.find(needle);
    ASSERT_NE(pos, std::string::npos);
    src.replace(pos, std::string(needle).size(), "\"not a url\"");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(
        r.error(),
        "config: whisper_url \"not a url\" is not an absolute http(s) URL");
}

TEST_F(ConfigTest, RejectsBadPort) {
    std::string src = ValidToml();
    const auto pos  = src.find("port = 8188");
    ASSERT_NE(pos, std::string::npos);
    src.replace(pos, 11, "port = 70000");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: port 70000 out of range 0..65535");
}

TEST_F(ConfigTest, AllowsPortZeroForTests) {
    std::string src = ValidToml();
    const auto pos  = src.find("port = 8188");
    ASSERT_NE(pos, std::string::npos);
    src.replace(pos, 11, "port = 0");
    const auto r = LoadToml(src);
    ASSERT_TRUE(r.has_value())
        << "port 0 (ephemeral, needed by system tests) rejected: " << r.error();
}

TEST_F(ConfigTest, RejectsUnknownKey) {
    // The appended key lands INSIDE the last [[clients]] element (TOML
    // scoping: bare keys after a table-array header belong to it), so the
    // dotted rendering is the faithful one; BurntSushi reports the same
    // "clients.notes_dirr" and the Go test's Contains("notes_dirr") passes
    // against it. Verified against the library during development.
    const auto r = LoadToml(ValidToml() + "\nnotes_dirr = \"/typo\"\n");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: unknown key(s): clients.notes_dirr");
}

// A genuinely top-level unknown key renders without the prefix.
TEST_F(ConfigTest, RejectsTopLevelUnknownKey) {
    std::string src = ValidToml();
    const auto needle =
        "whisper_url = \"http://127.0.0.1:9001/v1/audio/transcriptions\"";
    const auto pos = src.find(needle);
    ASSERT_NE(pos, std::string::npos);
    src.insert(pos + std::string(needle).size(), "\nnotes_dirr = \"/typo\"");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: unknown key(s): notes_dirr");
}

TEST_F(ConfigTest, RejectsNonsenseBackoff) {
    std::string src = ValidToml();
    const auto needle =
        "whisper_url = \"http://127.0.0.1:9001/v1/audio/transcriptions\"";
    const auto pos = src.find(needle);
    ASSERT_NE(pos, std::string::npos);
    src.insert(pos + std::string(needle).size(), "\nmax_retries = -1");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: max_retries must be >= 0");
}

// DESIGN.md 12: TLS fields exist from day one but are unused in v1.
TEST_F(ConfigTest, TLSFieldsPresentButUnused) {
    std::string src = ValidToml();
    const auto needle =
        "whisper_url = \"http://127.0.0.1:9001/v1/audio/transcriptions\"";
    const auto pos = src.find(needle);
    ASSERT_NE(pos, std::string::npos);
    src.insert(pos + std::string(needle).size(),
               "\ntls_cert_file = \"/etc/lucien/tls.pem\"\n"
               "tls_key_file = \"/etc/lucien/tls.key\"");
    const auto r = LoadToml(src);
    ASSERT_TRUE(r.has_value())
        << "TLS fields rejected although spec'd present: " << r.error();
    EXPECT_EQ(r->tls_cert_file, "/etc/lucien/tls.pem");
    EXPECT_EQ(r->tls_key_file, "/etc/lucien/tls.key");
}

// The shipped example must stay valid against the loader (renamed or removed
// keys would otherwise silently drift). Reads the mirror under
// testing/fixtures; see that directory's README for the sync duty.
TEST(ConfigExample, IsValid) {
    std::ifstream in(TestDataPath("testing/fixtures/config.example.toml"));
    ASSERT_TRUE(in.is_open()) << "fixture mirror not found";
    std::stringstream buf;
    buf << in.rdbuf();
    std::string src = buf.str();
    // The example ships REPLACE_ME_64_HEX placeholders (Go test substitutes
    // 64 'd's before parsing).
    for (std::size_t pos;
         (pos = src.find("REPLACE_ME_64_HEX")) != std::string::npos;) {
        src.replace(pos, 17, Hex64('d'));
    }
    const auto r = Parse(src);
    ASSERT_TRUE(r.has_value()) << "config.example.toml rejected: " << r.error();
    EXPECT_EQ(r->whisper_language, "auto");
    EXPECT_EQ(r->port, 8188);
}

// ---------------------------------------------------------------------------
// Parity pins the Go suite leaves implicit
// ---------------------------------------------------------------------------

// config.go's headline quirk: a zero value in the file means "unset", so an
// explicit max_retries = 0 is not expressible; 0 selects the default 10.
TEST_F(ConfigTest, ZeroMeansUnsetDefault) {
    std::string src = ValidToml();
    const auto needle =
        "whisper_url = \"http://127.0.0.1:9001/v1/audio/transcriptions\"";
    const auto pos = src.find(needle);
    ASSERT_NE(pos, std::string::npos);
    src.insert(
        pos + std::string(needle).size(),
        "\nmax_retries = 0\nbackoff_factor = 0\nworker_idle_poll_seconds = 0");
    const auto r = LoadToml(src);
    ASSERT_TRUE(r.has_value()) << r.error();
    EXPECT_EQ(r->max_retries, 10);
    EXPECT_EQ(r->backoff_factor, 2);
    EXPECT_EQ(r->worker_idle_poll_seconds, 30);
}

// Negatives skip the defaults (only == 0 defaults) and land in validate, in
// the Go order: base, factor, cap-vs-base, retries, idle, trash, upload.
TEST_F(ConfigTest, NegativeValuesReachValidateInGoOrder) {
    struct Case {
        const char* assignment;
        const char* message;
    };
    const Case cases[] = {
        {"backoff_base_seconds = -5",
         "config: backoff_base_seconds must be > 0"},
        {"backoff_factor = -1", "config: backoff_factor must be >= 1"},
        {"backoff_cap_seconds = 30",
         "config: backoff_cap_seconds must be >= backoff_base_seconds"},
        {"max_retries = -1", "config: max_retries must be >= 0"},
        {"worker_idle_poll_seconds = -1",
         "config: worker_idle_poll_seconds must be >= 0"},
        {"trash_retention_days = -1",
         "config: trash_retention_days must be > 0"},
        {"max_upload_mb = -1", "config: max_upload_mb must be > 0"},
    };
    for (const Case& c : cases) {
        std::string src = ValidToml();
        const auto needle =
            "whisper_url = \"http://127.0.0.1:9001/v1/audio/transcriptions\"";
        const auto pos = src.find(needle);
        ASSERT_NE(pos, std::string::npos);
        src.insert(pos + std::string(needle).size(),
                   std::string("\n") + c.assignment);
        const auto r = LoadToml(src);
        ASSERT_FALSE(r.has_value()) << c.assignment << " accepted";
        EXPECT_EQ(r.error(), c.message) << c.assignment;
    }
}

TEST_F(ConfigTest, RejectsEmptyClientName) {
    std::string src = ValidToml();
    const auto pos  = src.find("name = \"phone\"");
    ASSERT_NE(pos, std::string::npos);
    src.replace(pos, 14, "name = \"\"");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: client with empty name");
}

// BurntSushi renders keys nested inside [[clients]] with a dotted path
// ("clients.nickname", verified against the library); the C++ walker mirrors
// that rendering.
TEST_F(ConfigTest, UnknownKeyInsideClientRenderedDotted) {
    std::string src = ValidToml();
    const auto pos  = src.find("token_sha256");
    ASSERT_NE(pos, std::string::npos);
    const auto eol = src.find('\n', pos);
    src.insert(eol, "\nnickname = \"oops\"");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: unknown key(s): clients.nickname");
}

// A scalar where the clients array is expected, and a string where an
// integer is expected, are decode-class errors in BurntSushi; the C++ loader
// surfaces them under the same "config: parse:" envelope.
TEST_F(ConfigTest, TypeMismatchSurfacesAsParseError) {
    const auto scalar_clients = LoadToml(ValidToml() + "\n");
    ASSERT_TRUE(scalar_clients.has_value());  // sanity: the base doc is valid
    std::string src = ValidToml();
    const auto pos  = src.find("[[clients]]");
    ASSERT_NE(pos, std::string::npos);
    src.replace(pos, src.size() - pos, "clients = 5\n");
    const auto r = LoadToml(src);
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "config: parse:");

    std::string src2 = ValidToml();
    const auto pos2  = src2.find("port = 8188");
    ASSERT_NE(pos2, std::string::npos);
    src2.replace(pos2, 11, "port = \"eighty\"");
    const auto r2 = LoadToml(src2);
    ASSERT_FALSE(r2.has_value());
    EXPECT_ERR_STARTS_WITH(r2.error(), "config: parse:");

    // toml++'s value<int64_t>() coerces bool to int; the loader's kind
    // check must reject it the way BurntSushi does.
    std::string src3 = ValidToml();
    const auto needle3 =
        "whisper_url = \"http://127.0.0.1:9001/v1/audio/transcriptions\"";
    const auto pos3 = src3.find(needle3);
    ASSERT_NE(pos3, std::string::npos);
    src3.insert(pos3 + std::string(needle3).size(), "\nmax_retries = true");
    const auto r3 = LoadToml(src3);
    ASSERT_FALSE(r3.has_value());
    EXPECT_ERR_STARTS_WITH(r3.error(), "config: parse:");
}

// Go's url.Parse lowercases the scheme, so "HTTP://..." is a valid whisper
// URL; the C++ gate mirrors that.
TEST_F(ConfigTest, URLSchemeIsCaseInsensitive) {
    std::string src   = ValidToml();
    const auto needle = "\"http://127.0.0.1:9001/v1/audio/transcriptions\"";
    const auto pos    = src.find(needle);
    ASSERT_NE(pos, std::string::npos);
    src.replace(pos, std::string(needle).size(),
                "\"HTTP://127.0.0.1:9001/v1/audio/transcriptions\"");
    const auto r = LoadToml(src);
    ASSERT_TRUE(r.has_value()) << r.error();
}

TEST(Load, ReportsUnreadablePath) {
    const auto r = Load("/nonexistent/lucien/config.toml");
    ASSERT_FALSE(r.has_value());
    EXPECT_ERR_STARTS_WITH(r.error(), "config: read ");
}

TEST_F(ConfigTest, LoadOnDirectoryReturnsReadError) {
    // Pointing --config at a directory is a realistic operator mistake:
    // Go's os.ReadFile fails with EISDIR inside the read envelope.
    // libstdc++'s ifstream would otherwise "open" the directory and
    // silently read nothing, flowing an empty document into validate.
    const auto r = Load(dir_.string());
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), "config: read " + dir_.string() + ": read " +
                             dir_.string() + ": is a directory");
}

}  // namespace
}  // namespace lucien::config