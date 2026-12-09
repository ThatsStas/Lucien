#include "store.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <system_error>
#include <utility>
#include <vector>

#include "codec.h"
#include "content_hash.h"
#include "writer.h"

namespace lucien::store {
namespace {

namespace fs = std::filesystem;

// Flattened IO error text: the errno reason only (errors.h discloses the
// divergence from Go's nested *fs.PathError shape).
StoreError IoFlatten(int err_no) {
    return StoreError{StoreErrorKind::Io,
                      std::generic_category().message(err_no)};
}

// Floors an instant to whole seconds, mirroring Go's Truncate(time.Second)
// (toward minus infinity). C++'s % follows the dividend's sign, so the
// negative regime folds the remainder explicitly.
Clock::time_point TruncateToSecond(Clock::time_point tp) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        tp.time_since_epoch())
                        .count();
    std::int64_t floored;
    if (ns >= 0) {
        floored = ns - ns % 1000000000;
    } else {
        floored = ns - (((ns % 1000000000) + 1000000000) % 1000000000);
    }
    return Clock::time_point(std::chrono::nanoseconds(floored));
}

// Creates `leaf` and every MISSING ancestor at 0700, pinning each level
// it creates to owner-only afterwards; existing levels keep their modes.
// Mirrors Go's os.MkdirAll(path, 0o700) (store.go:90), which creates the
// whole missing chain private. std::filesystem::create_directories takes
// no mode and gives every level the process default (0777 & ~umask),
// which would leave the chain above the notes directory group- and
// world-traversable. The post-create pin makes each created level hold
// under any umask, matching the leaf pin in Init. A level that already
// exists (or appears mid-walk) is left alone, as MkdirAll leaves it.
[[nodiscard]] std::expected<void, std::string> CreatePrivateChain(
    const fs::path& leaf) {
    std::vector<fs::path> missing;  // deepest first
    for (fs::path p = leaf; !p.empty(); p = p.parent_path()) {
        std::error_code eec;
        const bool present = fs::exists(p, eec);
        if (eec) {
            return std::unexpected(eec.message());
        }
        if (present) {
            break;
        }
        missing.push_back(p);
    }
    // Create shallowest first so each level's parent exists by then.
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        std::error_code mec;
        if (!fs::create_directory(*it, mec)) {
            if (mec && mec != std::errc::file_exists) {
                return std::unexpected(mec.message());
            }
            continue;  // raced with another creator: leave it alone
        }
        std::error_code pec;
        fs::permissions(*it, fs::perms::owner_all, fs::perm_options::replace,
                        pec);
        if (pec) {
            return std::unexpected(pec.message());
        }
    }
    return {};
}

// strconv.Atoi replica for the buffer-number middles (store.go:746):
// optional '+'/'-' sign, all decimal digits, non-empty, int64 range-checked
// with Go's LLONG_MIN special case. Anything else is a parse error, which
// next_buffer ignores.
std::optional<long long> ParseGoAtoi(std::string_view s) {
    if (s.empty()) {
        return std::nullopt;
    }
    std::size_t i  = 0;
    const bool neg = s[0] == '-';
    if (s[0] == '+' || s[0] == '-') {
        i = 1;
    }
    if (i == s.size()) {
        return std::nullopt;  // "+" or "-" alone
    }
    constexpr unsigned long long kPosLimit = 9223372036854775807ULL;
    constexpr unsigned long long kNegLimit = 9223372036854775808ULL;
    const unsigned long long limit         = neg ? kNegLimit : kPosLimit;
    unsigned long long acc                 = 0;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const unsigned long long digit =
            static_cast<unsigned long long>(c - '0');
        if (acc > (limit - digit) / 10) {
            return std::nullopt;  // overflow, as ParseInt reports
        }
        acc = acc * 10 + digit;
    }
    if (neg && acc == kNegLimit) {
        return std::numeric_limits<long long>::min();
    }
    return neg ? -static_cast<long long>(acc) : static_cast<long long>(acc);
}

// store.go:753-761: highest existing entry id plus one; empty -> 1.
int NextEntryID(const std::vector<domain::Entry>& entries) {
    int max_id = 0;
    for (const auto& e : entries) {
        if (e.id > max_id) {
            max_id = e.id;
        }
    }
    if (max_id == std::numeric_limits<int>::max()) {
        // Go's int addition wraps to the minimum, and validate then
        // rejects the negative id ("entry id below 1"), so the append
        // fails with no mutation. Converge on that observable outcome
        // deliberately instead of leaning on signed-overflow UB.
        return std::numeric_limits<int>::min();
    }
    return max_id + 1;
}

// store.go:788-794: appends refuse while the note sits at transcribe with
// pending or running status. The message is the Go %w-wrap of
// ErrPendingTranscription with the id.
std::optional<StoreError> NoTranscriptionInFlight(const domain::Note& n) {
    if (std::string_view(n.processing.step) == domain::StepTranscribe &&
        (std::string_view(n.processing.status) == domain::StatusPending ||
         std::string_view(n.processing.status) == domain::StatusRunning)) {
        return StoreError{
            StoreErrorKind::PendingTranscription,
            "entry_edit blocked while transcription pending: " + n.id};
    }
    return std::nullopt;
}

// Go's strings.TrimSpace is Unicode-aware; this port trims the ASCII
// whitespace repertoire only. DISCLOSED, at all three call sites:
// - The Create text gate: a note text consisting solely of non-ASCII
//   Unicode whitespace (NBSP, NEL, U+2000..U+200A, U+3000, ...) is
//   accepted here and rejected by Go.
// - The AppendText gate: the same direction as the Create text gate —
//   exotic-whitespace-only appended text is accepted here, rejected by Go.
// - NormExt: an audio extension padded with exotic Unicode whitespace
//   (e.g. "m4a" + NBSP) normalises to "m4a" in Go and is accepted, but
//   fails the extension set here with UnsupportedAudio — the inverse
//   direction, consistent with the loud-rejection posture.
// Store-produced files never carry either shape.
std::string_view TrimAsciiSpace(std::string_view s) {
    const auto is_space = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' ||
               c == '\r';
    };
    while (!s.empty() && is_space(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && is_space(s.back()))
        s.remove_suffix(1);
    return s;
}

// The audio extension set (store.go:31), shared by NormExt,
// SupportedAudioExt and ParseBufferName.
constexpr std::array<std::string_view, 5> kAudioExts{"m4a", "mp3", "wav", "ogg",
                                                     "flac"};

// store.go:763-769: lower(strip-leading-dot(trim(ext))), then membership
// in audioExts. The error quotes the NORMALISED ext with Go's %q.
// DISCLOSED nuance: the lowering is byte-wise (ASCII repertoire), while
// Go's strings.ToLower is rune-aware. Membership outcomes are identical
// (all five extensions are pure ASCII and no Unicode case-fold collides
// with them); only the %-quoted rejection text for non-ASCII extensions
// can differ.
std::expected<std::string, StoreError> NormExt(std::string_view ext) {
    std::string e(TrimAsciiSpace(ext));
    if (!e.empty() && e[0] == '.')
        e.erase(0, 1);
    for (char& c : e) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const auto allowed : kAudioExts) {
        if (allowed == std::string_view(e))
            return e;
    }
    return std::unexpected(
        StoreError{StoreErrorKind::UnsupportedAudio,
                   "unsupported audio format: " + domain::QuoteGo(e)});
}

// Go's filepath.Base replica (path.go; probed against go1.27.4):
// empty -> "."; trailing separators stripped; an all-separator input
// returns a single "/"; otherwise the last component. libstdc++'s
// path::filename() diverges on the trailing-slash class ("<id>.1.m4a/"
// -> Go "<id>.1.m4a", filename() ""), so the replica is used at the
// ownership check AND both path joins. A base that passes the prefix
// check always starts with the ULID-shaped id and can never be "/" or
// ".", so the joins stay children of the notes directory.
std::string GoBase(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    while (!path.empty() && path.back() == '/') {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return "/";  // consisted entirely of separators
    }
    const auto slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return std::string(path);
    }
    return std::string(path.substr(slash + 1));
}

// store.go:520-540: validates a numbered audio buffer file name
// (<id>.<n>.<ext>) owned by id, returning the buffer number and the
// normalized extension. filepath.Base semantics (via GoBase): directory
// components are stripped first, so a "./"-prefixed name of the note's
// own buffer is accepted. The number goes through the strconv.Atoi
// replica (ParseGoAtoi): signs accepted, int64 range-checked; num < 1
// rejects. The extension is lowered byte-wise (the NormExt disclosure
// applies).
struct ParsedBuffer {
    long long num;  // Go's int is 64-bit on the port targets
    std::string ext;
};

std::optional<ParsedBuffer> ParseBufferName(std::string_view id,
                                            std::string_view name) {
    const std::string base   = GoBase(name);
    const std::string prefix = std::string(id) + ".";
    if (!base.starts_with(prefix)) {
        return std::nullopt;
    }
    const std::string_view mid(base.data() + prefix.size(),
                               base.size() - prefix.size());
    const auto dot = mid.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return std::nullopt;  // Go's dot <= 0: no dot, or empty middle
    }
    const auto num = ParseGoAtoi(mid.substr(0, dot));
    if (!num || *num < 1) {
        return std::nullopt;
    }
    std::string ext(mid.substr(dot + 1));
    for (char& c : ext) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const auto allowed : kAudioExts) {
        if (allowed == std::string_view(ext)) {
            return ParsedBuffer{*num, ext};
        }
    }
    return std::nullopt;
}

}  // namespace

bool SupportedAudioExt(std::string_view ext) {
    // store.go:773-775: the NormExt normalization, membership only.
    std::string e(TrimAsciiSpace(ext));
    if (!e.empty() && e[0] == '.')
        e.erase(0, 1);
    for (char& c : e) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const auto allowed : kAudioExts) {
        if (allowed == std::string_view(e))
            return true;
    }
    return false;
}

// --- recording doubles (vcs_null.go counterparts) --------------------------

std::expected<void, StoreError> RecordingVcs::Init() {
    std::lock_guard lock(mu_);
    ++inits_;
    return {};
}

std::expected<void, StoreError> RecordingVcs::CommitPaths(
    const std::vector<std::string>& paths, const std::string& message) {
    std::lock_guard lock(mu_);
    if (commit_failure_) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "git commit: simulated failure"});
    }
    commits_.push_back(RecordedCommit{paths, message});
    return {};
}

void RecordingVcs::SetCommitFailure(bool fail) {
    std::lock_guard lock(mu_);
    commit_failure_ = fail;
}

int RecordingVcs::Inits() const {
    std::lock_guard lock(mu_);
    return inits_;
}

std::vector<RecordedCommit> RecordingVcs::Commits() const {
    std::lock_guard lock(mu_);
    return commits_;
}

std::expected<void, StoreError> RecordingIndex::Upsert(const domain::Note& n) {
    std::lock_guard lock(mu_);
    upserts_.push_back(n);
    return {};
}

std::expected<void, StoreError> RecordingIndex::Remove(const std::string& id) {
    std::lock_guard lock(mu_);
    removals_.push_back(id);
    return {};
}

std::vector<domain::Note> RecordingIndex::Upserts() const {
    std::lock_guard lock(mu_);
    return upserts_;
}

std::vector<std::string> RecordingIndex::Removals() const {
    std::lock_guard lock(mu_);
    return removals_;
}

// --- Store -------------------------------------------------------------------

Store::Store(std::filesystem::path dir, Vcs& vcs, Index& idx,
             std::shared_ptr<log::Logger> logger)
    : dir_(std::move(dir)),
      vcs_(vcs),
      idx_(idx),
      // store.go:62-65: nil -> slog.Default(); the C++ mirror resolves
      // nullptr to the spdlog-backed default eagerly (it is a singleton).
      log_(logger ? std::move(logger) : log::Default()),
      clock_(Clock::now),
      monotonic_(entropy_source_, 0) {}

void Store::SetClock(std::function<Clock::time_point()> clock) {
    clock_ = std::move(clock);
}

void Store::SetWorkerWake(std::function<void()> wake) {
    on_mutation_ = std::move(wake);
}

Clock::time_point Store::Now() {
    std::lock_guard lock(mu_);
    return TruncateToSecond(clock_());
}

Clock::time_point Store::now_locked() { return TruncateToSecond(clock_()); }

std::filesystem::path Store::note_path(const std::string& id) const {
    return dir_ / (id + ".json");
}

long long Store::next_buffer(const std::string& id,
                             const std::string& ext) const {
    // store.go:733-751. Enumeration failure fails OPEN with 1 (Go :736).
    // The risk is REAL and SILENT: a collided number overwrites the
    // existing buffer through the rename in WriteAtomic, exactly as Go's
    // os.Rename does (store.go:721) — POSIX rename replaces the target.
    // O_EXCL guards only the random temp name, never the target.
    // Fail-open trades abort-for-progress for that risk, as Go does.
    // Numbering is per (id, ext): foreign-extension buffers are ignored.
    const std::string prefix = id + ".";
    const std::string suffix = "." + ext;
    std::error_code ec;
    fs::directory_iterator it(dir_, ec), end;
    if (ec) {
        return 1;
    }
    long long max_n = 0;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            // Go's ReadDir materializes all dirents and fails wholesale;
            // mirror by discarding the partial scan and failing open.
            return 1;
        }
        const std::string name = it->path().filename().string();
        // Go's e.IsDir() is DIRENT-based (ruling 6 parity): a symlink to
        // a directory is NOT skipped here and its middle counts.
        std::error_code st_ec;
        const auto st = fs::symlink_status(it->path(), st_ec);
        if (!st_ec && fs::is_directory(st)) {
            continue;
        }
        if (!name.starts_with(prefix) || !name.ends_with(suffix)) {
            continue;
        }
        if (name.size() < prefix.size() + suffix.size()) {
            continue;  // overlapping prefix/suffix: Go's mid parse fails
        }
        const std::string mid = name.substr(
            prefix.size(), name.size() - prefix.size() - suffix.size());
        if (auto n = ParseGoAtoi(mid); n && *n > max_n) {
            max_n = *n;
        }
    }
    if (ec) {
        // The FINAL increment errored instead of landing on end; Go's
        // ReadDir fails wholesale, so fail open here too. (Mid-loop
        // errors are caught at the top of the body, before the entry is
        // trusted.)
        return 1;
    }
    if (max_n == std::numeric_limits<long long>::max()) {
        // Go's int addition wraps (probe: MaxInt64+1 == MinInt64, and Go
        // then names the buffer "<id>.-9223372036854775808.<ext>").
        // Mirror the wrap without invoking signed-overflow UB.
        return std::numeric_limits<long long>::min();
    }
    return max_n + 1;
}

std::expected<void, StoreError> Store::Init() {
    std::lock_guard lock(mu_);
    // Go's MkdirAll(0o700) creates the notes directory AND every missing
    // ancestor at 0o700, leaving existing levels untouched;
    // CreatePrivateChain reproduces that (std's create_directories would
    // give the intermediate levels the process-default mode). One
    // hardening twist, disclosed: the LEAF is additionally re-pinned on
    // every boot, resetting the mode of an already-existing directory
    // (Go's MkdirAll would preserve it). Tightening is safe and
    // idempotent, and the notes directory must never be group- or
    // world-accessible. Created levels are pinned after mkdir so the
    // result holds under ANY umask (a umask carrying user bits would
    // subtract them from a bare 0700 request).
    if (auto r = CreatePrivateChain(dir_); !r) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "notes dir: " + r.error()});
    }
    std::error_code ec;
    fs::permissions(dir_, fs::perms::owner_all, fs::perm_options::replace, ec);
    if (ec) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "notes dir: " + ec.message()});
    }
    const auto trash = dir_ / ".trash";
    if (auto r = CreatePrivateChain(trash); !r) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "trash dir: " + r.error()});
    }
    fs::permissions(trash, fs::perms::owner_all, fs::perm_options::replace, ec);
    if (ec) {
        return std::unexpected(
            StoreError{StoreErrorKind::Io, "trash dir: " + ec.message()});
    }
    return vcs_.Init();
}

std::string Store::newID() {
    // Monotonic entropy guarantees strictly increasing ids even when the
    // clock is frozen (tests). Mirrors store.go:651-660: on the
    // hypothetical MonotonicOverflow, ulid.Make's role is a fresh
    // non-monotonic id from the same OS source.
    const auto ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            clock_().time_since_epoch())
            .count());
    if (auto id = ulid::New(ms, monotonic_); id) {
        return ulid::ToString(*id);
    }
    ulid::Id fallback{};
    const auto masked = ms & ulid::kMaxTime;
    for (std::size_t i = 0; i < 6; ++i) {
        fallback[i] =
            static_cast<unsigned char>((masked >> (8 * (5 - i))) & 0xFF);
    }
    entropy_source_.Fill(std::span<unsigned char>(fallback.data() + 6, 10));
    return ulid::ToString(fallback);
}

std::expected<domain::Note, StoreError> Store::Create(
    const CreateRequest& req) {
    std::lock_guard lock(mu_);

    // Gates, store.go:118-136, in order.
    if (!domain::IsValidSourceKind(req.source_kind)) {
        return std::unexpected(StoreError{
            StoreErrorKind::Validation,
            "invalid source kind " + domain::QuoteGo(req.source_kind)});
    }
    std::string ext;
    if (req.source_kind == "text") {
        if (TrimAsciiSpace(req.text).empty()) {
            return std::unexpected(
                StoreError{StoreErrorKind::Validation,
                           "text note requires non-empty text"});
        }
    } else if (req.source_kind == "audio") {
        if (!req.audio.has_value()) {
            return std::unexpected(StoreError{
                StoreErrorKind::Validation, "audio note requires audio data"});
        }
        auto normalized = NormExt(req.audio_ext);
        if (!normalized)
            return std::unexpected(normalized.error());
        ext = std::move(*normalized);
    }

    // Assembly, store.go:138-164.
    const std::string state = req.state.empty() ? "inbox" : req.state;
    const auto now          = now_locked();  // mu_ already held by Create
    domain::Note n;
    n.id               = newID();
    n.created          = now;
    n.modified         = now;
    n.state            = state;
    n.state_changed_at = now;
    n.tags        = req.tags;  // empty vector emits [] like Go's nil->[] repair
    n.priority    = req.priority;
    n.source.kind = req.source_kind;
    n.processing.step   = domain::FirstStep(req.source_kind);
    n.processing.status = std::string(domain::StatusPending);
    if (req.remind_at)
        n.remind_at = TruncateToSecond(*req.remind_at);
    if (req.defer_until)
        n.defer_until = TruncateToSecond(*req.defer_until);
    n.dedup.resaved = {};
    if (req.source_kind == "text") {
        domain::Entry e;
        e.id      = 1;
        e.ts      = now;
        e.kind    = "text";
        e.text    = req.text;
        n.entries = {e};
    }
    n.dedup.content_hash = ContentHash(n.entries);
    if (auto v = domain::Validate(n); !v) {
        return std::unexpected(
            StoreError{StoreErrorKind::Validation, v.error()});
    }

    // Side effects, store.go:169-184: audio buffer BEFORE the JSON, one
    // commit, dual rollback removes on persist failure.
    std::vector<std::string> paths{n.id + ".json"};
    if (req.source_kind == "audio") {
        const std::string buf_name = n.id + ".1." + ext;
        const std::span<const std::byte> audio_bytes{*req.audio};
        if (auto w = WriteAtomic(dir_ / buf_name, audio_bytes); !w) {
            return std::unexpected(w.error());
        }
        paths.push_back(buf_name);
    }
    if (auto p = persist(n, paths, "add note " + n.id, true, true); !p) {
        if (req.source_kind == "audio") {  // no partial state on failure
            std::error_code ignored;
            fs::remove(dir_ / (n.id + ".1." + ext), ignored);
            fs::remove(note_path(n.id), ignored);
        }
        return std::unexpected(p.error());
    }
    return n;
}

std::expected<domain::Note, StoreError> Store::AppendText(
    const std::string& id, std::string_view text) {
    std::lock_guard lock(mu_);

    // The blank-text gate runs BEFORE the lookup (store.go:222-225). The
    // ASCII-trim divergence applies here too (disclosure 3, third call
    // site): exotic-whitespace-only text is accepted here, rejected by Go.
    if (TrimAsciiSpace(text).empty()) {
        return std::unexpected(StoreError{StoreErrorKind::Validation,
                                          "append requires non-empty text"});
    }
    auto loaded = read_locked(id);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    domain::Note n = std::move(*loaded);
    if (auto blocked = NoTranscriptionInFlight(n); blocked) {
        return std::unexpected(*blocked);
    }

    // Assembly, store.go:232-236: append the entry, reset the chain to
    // embed/pending unconditionally, rehash over ALL entries, bump only
    // modified.
    const auto now = now_locked();
    domain::Entry e;
    e.id   = NextEntryID(n.entries);
    e.ts   = now;
    e.kind = "text";
    e.text = std::string(text);
    n.entries.push_back(std::move(e));
    n.processing.step    = std::string(domain::StepEmbed);
    n.processing.status  = std::string(domain::StatusPending);
    n.dedup.content_hash = ContentHash(n.entries);
    n.modified           = now;

    // Defensive dead branch: Read gated on validate, and these mutations
    // only write globally valid values, so validate cannot fail here via
    // the public API. Go carries the same dead defense (store.go:237-239).
    if (auto v = domain::Validate(n); !v) {
        return std::unexpected(
            StoreError{StoreErrorKind::Validation, v.error()});
    }
    if (auto p = persist(n, {n.id + ".json"}, "append " + n.id, true, true);
        !p) {
        return std::unexpected(p.error());
    }
    return n;
}

std::expected<domain::Note, StoreError> Store::AppendAudio(
    const std::string& id, std::span<const std::byte> audio,
    std::string_view ext) {
    std::lock_guard lock(mu_);

    // The extension is normalized and gated BEFORE the lookup
    // (store.go:249-252): an unknown id with a bad extension yields
    // UnsupportedAudio, not NotFound.
    auto normalized = NormExt(ext);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    const std::string norm = std::move(*normalized);

    auto loaded = read_locked(id);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    domain::Note n = std::move(*loaded);
    if (auto blocked = NoTranscriptionInFlight(n); blocked) {
        return std::unexpected(*blocked);
    }

    // Buffer <id>.<n>.<ext> written atomically BEFORE the JSON
    // (store.go:260-263).
    const long long buf_num = next_buffer(n.id, norm);
    const std::string buf_name =
        n.id + "." + std::to_string(buf_num) + "." + norm;
    if (auto w = WriteAtomic(dir_ / buf_name, audio); !w) {
        return std::unexpected(w.error());
    }

    // Chain re-entry at transcribe (DESIGN.md 5.3, store.go:264-265).
    // validate() checks the GLOBAL step set, not the per-kind chain, so
    // this is valid even for text notes (note.go:168-173; the chains map
    // is advisory, note.go:83-85).
    n.processing.step   = std::string(domain::StepTranscribe);
    n.processing.status = std::string(domain::StatusPending);
    n.modified          = now_locked();

    // Defensive dead branch, as in AppendText (store.go:266-269).
    if (auto v = domain::Validate(n); !v) {
        std::error_code ignored;
        fs::remove(dir_ / buf_name, ignored);
        return std::unexpected(
            StoreError{StoreErrorKind::Validation, v.error()});
    }
    if (auto p = persist(n, {n.id + ".json", buf_name}, "append " + n.id, true,
                         true);
        !p) {
        // THE QUIRK (store.go:270-273): the rollback removes the BUFFER
        // ONLY. The JSON was already written by persist and stays
        // modified on disk, unlike Create's dual rollback
        // (store.go:178-181). Pinned by the FaultIndex test.
        std::error_code ignored;
        fs::remove(dir_ / buf_name, ignored);
        return std::unexpected(p.error());
    }
    return n;
}

std::expected<domain::Note, StoreError> Store::Edit(
    const std::string& id, const Patch& p, Clock::time_point base_modified) {
    std::lock_guard lock(mu_);

    // Read and the concurrency check (store.go:303-309). Go returns the
    // FULL note alongside ErrStale so the API can answer 409 with it;
    // std::expected cannot carry value and error together, so the note
    // rides in StoreError::context.
    auto loaded = read_locked(id);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    domain::Note n = std::move(*loaded);
    if (n.modified != TruncateToSecond(base_modified)) {
        StoreError stale{StoreErrorKind::Stale, "base_modified mismatch"};
        stale.context = n;
        return std::unexpected(std::move(stale));
    }

    // The entry-edit engagement gate (store.go:310-313): the BARE
    // sentinel, no ': <id>' wrap — unlike the append gate.
    if (p.entry_edit &&
        std::string_view(n.processing.step) == domain::StepTranscribe &&
        (std::string_view(n.processing.status) == domain::StatusPending ||
         std::string_view(n.processing.status) == domain::StatusRunning)) {
        return std::unexpected(
            StoreError{StoreErrorKind::PendingTranscription,
                       "entry_edit blocked while transcription pending"});
    }

    // Baseline for no-op detection (store.go:315; Go ignores the marshal
    // error, our emitter is infallible).
    const std::string orig = SerializeNote(n);
    bool state_changed     = false;

    // State (store.go:317-326): membership gate first, then assign only
    // when the value DIFFERS (same-state patches keep the stamp).
    if (p.state) {
        if (!domain::IsValidState(*p.state)) {
            return std::unexpected(
                StoreError{StoreErrorKind::Validation,
                           "invalid state " + domain::QuoteGo(*p.state)});
        }
        if (*p.state != n.state) {
            n.state            = *p.state;
            n.state_changed_at = now_locked();  // clock sample 1 of 2 (Go :323)
            state_changed      = true;
        }
    }

    // Tags (store.go:327-337): per-tag gates, then replace the WHOLE
    // list as sent (DESIGN.md 5.7). The rejection text mirrors Go's
    // %+v struct format: raw field values, no quoting.
    if (p.tags) {
        for (const auto& t : *p.tags) {
            if (t.name.empty() || !domain::IsValidTagBy(t.by)) {
                return std::unexpected(StoreError{
                    StoreErrorKind::Validation,
                    "invalid tag {Name:" + t.name + " By:" + t.by + "}"});
            }
        }
        n.tags = *p.tags;
    }

    // Priority (store.go:338-343).
    if (p.priority) {
        if (*p.priority < -20 || *p.priority > 19) {
            return std::unexpected(StoreError{StoreErrorKind::Validation,
                                              "priority " +
                                                  std::to_string(*p.priority) +
                                                  " outside -20..19"});
        }
        n.priority = *p.priority;
    }

    // Nullable timestamps (store.go:344-349): the Set* flags distinguish
    // "clear to null" from "leave alone"; truncTime(nil) == nil.
    if (p.set_remind_at) {
        n.remind_at = p.remind_at
                          ? std::optional<Clock::time_point>{TruncateToSecond(
                                *p.remind_at)}
                          : std::nullopt;
    }
    if (p.set_defer_until) {
        n.defer_until = p.defer_until
                            ? std::optional<Clock::time_point>{TruncateToSecond(
                                  *p.defer_until)}
                            : std::nullopt;
    }

    // Entry edit (store.go:350-363): find by id, replace the text,
    // recompute the hash over the entries.
    if (p.entry_edit) {
        bool found = false;
        for (auto& e : n.entries) {
            if (e.id == p.entry_edit->id) {
                e.text = p.entry_edit->text;
                found  = true;
                break;
            }
        }
        if (!found) {
            return std::unexpected(StoreError{
                StoreErrorKind::EntryNotFound,
                "entry id not found: " + std::to_string(p.entry_edit->id)});
        }
        n.dedup.content_hash = ContentHash(n.entries);
    }

    // No-op detection (store.go:365-369, 798-817). Go strips "modified"
    // from both marshalled maps and re-compares; our emitter is
    // deterministic and injective, so comparing full serialisations with
    // the candidate's modified equalised to the original's is equivalent
    // FOR STORE-WRITTEN FILES. HAND-MADE CORNERS, DISCLOSED (both
    // violate the store's write invariant, so both are disclosed rather
    // than chased):
    // - "tags": null (or the key absent) passes Read in both trees; Go's
    //   decoder leaves Tags nil and its comparison finds null != [], so
    //   Go PERSISTS an empty-tags patch, while our codec normalises
    //   null/absent to [] at decode time (ruling 9) and the same patch
    //   is a no-op HERE. Undoing the normalisation is foreclosed by
    //   ruling 9.
    // - NON-ZERO UTC OFFSETS on remind_at/defer_until (e.g.
    //   "2024-01-01T00:00:00+02:00"): Go's decoder keeps the offset and
    //   its string-level comparison sees "+02:00" != "Z", so Go PERSISTS
    //   a same-instant patch; our codec normalises the offset to the
    //   instant at decode time and the emitter renders Z, so the same
    //   patch is a no-op HERE. "+00:00" does NOT separate (Go's Z07:00
    //   formatter collapses zero offsets to Z); both set_remind_at and
    //   set_defer_until are affected; a different-instant or clearing
    //   patch persists in both trees.
    // A content-equal patch persists NOTHING (DESIGN.md 10: history is
    // content history). At this point n.modified is still the original's
    // (the stamp sits below), so serialising the candidate directly
    // compares every field against the baseline — exactly Go's
    // modified-stripped comparison.
    if (SerializeNote(n) == orig) {
        return n;
    }

    n.modified = now_locked();  // clock sample 2 of 2 (Go samples :370)
    if (auto v = domain::Validate(n); !v) {
        return std::unexpected(
            StoreError{StoreErrorKind::Validation, v.error()});
    }
    std::string msg = "edit " + n.id;
    if (state_changed) {
        msg = "state " + n.id + " " + n.state;
    }
    // EDITS NEVER WAKE THE WORKER (store.go:378 passes wake=false).
    if (auto pm = persist(n, {n.id + ".json"}, msg, true, false); !pm) {
        return std::unexpected(pm.error());
    }
    return n;
}

std::expected<void, StoreError> Store::Delete(const std::string& id) {
    std::lock_guard lock(mu_);
    // store.go:389-422. Readability is the ONLY gate: any state may be
    // deleted. The note is read through the same locked funnel as Read
    // (strict ULID gate included, ruling 8).
    auto n = read_locked(id);
    if (!n) {
        return std::unexpected(n.error());
    }

    const auto trash = dir_ / ".trash";
    // Go's MkdirAll(trash, 0o700) (store.go:395): CreatePrivateChain
    // mirrors the create-if-missing chain semantics (existing levels
    // keep their modes; Init already pinned .trash to 0700 on boot).
    if (auto r = CreatePrivateChain(trash); !r) {
        return std::unexpected(StoreError{StoreErrorKind::Io, r.error()});
    }
    // HANDED-MADE CORNERS, DISCLOSED: Go's MkdirAll ALSO fails when
    // .trash exists as a non-directory (ENOTDIR), before any side
    // effect. CreatePrivateChain treats any existing path as satisfied,
    // so detect the same condition here and fail early; the message is
    // the flattened errno reason (disclosure 4's category) where Go
    // nests *fs.PathError. A DANGLING SYMLINK .trash separates the
    // trees in TEXT and TIMING only: Go's Mkdir fails immediately with
    // EEXIST (the symlink occupies the name), while fs::exists follows
    // the dead link, sees nothing, and the first rename fails with the
    // ENOENT reason. Outcomes converge (both refuse before any file
    // moves; index and commit untouched), the precondition violates
    // the store's write invariant, so it is disclosed rather than
    // chased.
    {
        std::error_code tec;
        const bool present = fs::exists(trash, tec);
        if (tec) {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, tec.message()});
        }
        if (present && !fs::is_directory(trash)) {
            return std::unexpected(StoreError{
                StoreErrorKind::Io, std::generic_category().message(ENOTDIR)});
        }
    }

    // The name list: the JSON first (the seeded name), then every
    // non-directory entry carrying the "<id>." prefix, EXCLUDING the
    // JSON itself (store.go:398-407). ReadDir returns entries SORTED
    // by filename; the C++ iterator is unordered, so the enumerated
    // subset is sorted while the seed stays first.
    std::vector<std::string> names{n->id + ".json"};
    std::vector<std::string> enumerated;
    std::error_code ec;
    fs::directory_iterator it(dir_, ec), end;
    if (ec) {
        return std::unexpected(StoreError{StoreErrorKind::Io, ec.message()});
    }
    for (; it != end; it.increment(ec)) {
        if (ec) {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, ec.message()});
        }
        const auto name = it->path().filename().string();
        // The dir test uses the ENTRY's own type (symlink_status), not
        // the target's: Go's DirEntry.IsDir reflects the dirent, so a
        // symlink-to-directory is MOVED here, exactly like the Go tree
        // (same semantics as All()'s enumeration, ruling 6).
        std::error_code pec;
        const auto st = fs::symlink_status(it->path(), pec);
        if (!pec && fs::is_directory(st))
            continue;
        if (name.starts_with(n->id + ".") && name != n->id + ".json") {
            enumerated.push_back(name);
        }
    }
    std::sort(enumerated.begin(), enumerated.end());
    names.insert(names.end(), enumerated.begin(), enumerated.end());

    // Move each file to .trash, staging the alternating source/trash
    // pairs in move order (store.go:408-414). NO ROLLBACK: a failed
    // rename leaves the already-moved files in trash and skips the
    // index/commit steps; Go carries the same partial-move exposure.
    // The wrap mirrors "trash %s: %w" with the flattened errno reason
    // inside (disclosure 4's category).
    std::vector<std::string> staged;
    for (const auto& name : names) {
        std::error_code rec;
        fs::rename(dir_ / name, trash / name, rec);
        if (rec) {
            return std::unexpected(StoreError{
                StoreErrorKind::Io, "trash " + name + ": " + rec.message()});
        }
        staged.push_back(name);
        staged.push_back(".trash/" + name);
    }

    // Index removal BEFORE the commit (store.go:415-417), the "index
    // remove: %w" wrap preserved; the commit error propagates VERBATIM
    // (store.go:418-420). No wake: deletion arms no pending note.
    if (auto r = idx_.Remove(n->id); !r) {
        return std::unexpected(
            StoreError{r.error().kind, "index remove: " + r.error().message});
    }
    if (auto c = vcs_.CommitPaths(staged, "delete " + n->id); !c) {
        return std::unexpected(c.error());
    }
    return {};
}

std::expected<domain::Note, StoreError> Store::Claim(const std::string& id) {
    std::lock_guard lock(mu_);
    // store.go:429-443. Only a PENDING note can be claimed, which
    // serializes claims per note. The gate message mirrors
    // "%w: claim needs pending, status is %q" with the sentinel text;
    // the status is validate-gated to the ASCII trio, so QuoteGo is the
    // trivial quoting it deserves.
    auto n = read_locked(id);
    if (!n) {
        return std::unexpected(n.error());
    }
    if (n->processing.status != domain::StatusPending) {
        return std::unexpected(
            StoreError{StoreErrorKind::StepMismatch,
                       "processing step/status mismatch: claim needs pending, "
                       "status is " +
                           domain::QuoteGo(n->processing.status)});
    }
    n->processing.status = std::string(domain::StatusRunning);
    // The claim RIDES ALONG into the next content commit: persist with
    // commit=false and wake=false (store.go:438). No clock sample: the
    // modified stamp does not move.
    if (auto pm = persist(*n, {}, "", false, false); !pm) {
        return std::unexpected(pm.error());
    }
    log_->Log(log::Level::Info,
              "note claimed id=" + n->id + " step=" + n->processing.step);
    return *n;
}

std::expected<domain::Note, StoreError> Store::CompleteStep(
    const std::string& id, const std::string& step,
    const std::function<void(domain::Note&)>& apply,
    const std::string& commit_msg) {
    std::lock_guard lock(mu_);
    // store.go:449-477. The gate demands the CURRENT step AND running;
    // the message mirrors "%w: want %s/running, have %s/%s" — %s, not
    // %q, so no quoting here.
    auto n = read_locked(id);
    if (!n) {
        return std::unexpected(n.error());
    }
    if (n->processing.step != step ||
        n->processing.status != domain::StatusRunning) {
        return std::unexpected(
            StoreError{StoreErrorKind::StepMismatch,
                       "processing step/status mismatch: want " + step +
                           "/running, have " + n->processing.step + "/" +
                           n->processing.status});
    }
    apply(*n);  // the caller's content changes, under the mutex
    // Advance the chain and RESET the retry bookkeeping: Go replaces
    // the whole Processing (store.go:459), dropping retry_count,
    // next_retry_at and last_error with it.
    n->processing        = domain::Processing{};
    n->processing.step   = domain::NextStep(n->source.kind, step);
    n->processing.status = std::string(domain::StatusPending);
    n->modified = now_locked();  // the single clock sample (store.go:460)
    // Fill in any missing entry stamps (store.go:461-465): the zero
    // stamp is the default-constructed instant (the zero-time mapping).
    for (auto& e : n->entries) {
        if (e.ts == Clock::time_point{}) {
            e.ts = n->modified;
        }
    }
    // The nil->[] repair (store.go:466-468) is vacuous here: a
    // std::vector has no nil state and serialises as [] either way.
    n->dedup.content_hash = ContentHash(n->entries);
    if (auto v = domain::Validate(*n); !v) {
        return std::unexpected(
            StoreError{StoreErrorKind::Validation, v.error()});
    }
    // Commit WITH wake (store.go:473): the worker is woken for the
    // next pending step. The JSON alone rides the commit.
    if (auto pm = persist(*n, {n->id + ".json"}, commit_msg, true, true); !pm) {
        return std::unexpected(pm.error());
    }
    return *n;
}

std::expected<domain::Note, StoreError> Store::FailStep(
    const std::string& id, const std::string& step, int retry_count,
    std::optional<Clock::time_point> next_retry, std::string last_err) {
    std::lock_guard lock(mu_);
    // store.go:483-513. Same gate shape as CompleteStep ("%w: want
    // %s/running, have %s/%s", %s not %q).
    auto n = read_locked(id);
    if (!n) {
        return std::unexpected(n.error());
    }
    if (n->processing.step != step ||
        n->processing.status != domain::StatusRunning) {
        return std::unexpected(
            StoreError{StoreErrorKind::StepMismatch,
                       "processing step/status mismatch: want " + step +
                           "/running, have " + n->processing.step + "/" +
                           n->processing.status});
    }
    n->processing.retry_count = retry_count;
    // last_error is ENGAGED UNCONDITIONALLY, even for the empty string
    // (store.go:493-494 takes the address of the string regardless).
    n->processing.last_error = std::move(last_err);
    if (next_retry) {
        // truncTime (store.go:495, 777-783): UTC + second-floor; the
        // note goes BACK to PENDING for retry.
        n->processing.next_retry_at = TruncateToSecond(*next_retry);
        n->processing.status        = std::string(domain::StatusPending);
    } else {
        n->processing.next_retry_at.reset();
        n->processing.status = std::string(domain::StatusFailed);
    }
    // Bookkeeping persists WITHOUT a commit but WITH a wake
    // (store.go:502): the worker re-arms for the retry. No clock
    // sample. The Go log lines follow the persist (store.go:505-511);
    // note the attribute RENAMES attempt to attempts in the permanent
    // branch — mirrored verbatim.
    if (auto pm = persist(*n, {}, "", false, true); !pm) {
        return std::unexpected(pm.error());
    }
    if (n->processing.status == domain::StatusPending) {
        log_->Log(log::Level::Info,
                  "step failed, retry scheduled id=" + n->id + " step=" + step +
                      " attempt=" + std::to_string(retry_count) +
                      " next_retry_at=" +
                      FormatTimestamp(*n->processing.next_retry_at) +
                      " err=" + *n->processing.last_error);
    } else {
        log_->Log(log::Level::Warn,
                  "step failed permanently id=" + n->id + " step=" + step +
                      " attempts=" + std::to_string(retry_count) +
                      " err=" + *n->processing.last_error);
    }
    return *n;
}

std::expected<std::vector<std::string>, StoreError> Store::AudioBuffers(
    const std::string& id) {
    std::lock_guard lock(mu_);
    // store.go:545-569. No existence gate, no ULID gate: the id never
    // reaches a path, only the directory listing's own names are
    // examined. ReadDir's sorted order is irrelevant here — the RESULT
    // is sorted by buffer NUMBER (store.go:563), and std::sort mirrors
    // Go's unstable sort.Slice (ties, reachable only via hand-made
    // signed duplicates like "1" and "+1", are unspecified in both).
    struct Found {
        std::string name;
        long long num;
    };
    std::vector<Found> found;
    std::error_code ec;
    fs::directory_iterator it(dir_, ec), end;
    if (ec) {
        return std::unexpected(StoreError{StoreErrorKind::Io, ec.message()});
    }
    for (; it != end; it.increment(ec)) {
        if (ec) {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, ec.message()});
        }
        const std::string name = it->path().filename().string();
        // The dir test uses the entry's own type (ruling 6).
        std::error_code pec;
        const auto st = fs::symlink_status(it->path(), pec);
        if (!pec && fs::is_directory(st))
            continue;
        if (auto parsed = ParseBufferName(id, name)) {
            found.push_back(Found{name, parsed->num});
        }
    }
    std::sort(found.begin(), found.end(),
              [](const Found& a, const Found& b) { return a.num < b.num; });
    std::vector<std::string> names;
    names.reserve(found.size());
    for (const auto& f : found) {
        names.push_back(f.name);
    }
    return names;
}

std::expected<std::vector<std::byte>, StoreError> Store::ReadBuffer(
    const std::string& id, const std::string& name) {
    std::lock_guard lock(mu_);
    // store.go:573-578. Ownership check first; the rejection text
    // mirrors "notestore: %q is not an audio buffer of %s".
    if (!ParseBufferName(id, name)) {
        return std::unexpected(StoreError{
            StoreErrorKind::Validation, "notestore: " + domain::QuoteGo(name) +
                                            " is not an audio buffer of " +
                                            id});
    }
    // filepath.Base semantics (GoBase): the path join uses the BASENAME
    // only, so directory components in the caller's name can never
    // steer the read outside the notes directory.
    const auto path = dir_ / GoBase(name);
    const int fd    = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(IoFlatten(errno));
    }
    std::vector<std::byte> bytes;
    char buf[65536];
    for (;;) {
        const auto nr = ::read(fd, buf, sizeof buf);
        if (nr < 0) {
            const int err = errno;
            if (err == EINTR)
                continue;
            ::close(fd);
            return std::unexpected(IoFlatten(err));
        }
        if (nr == 0)
            break;
        bytes.insert(bytes.end(), reinterpret_cast<const std::byte*>(buf),
                     reinterpret_cast<const std::byte*>(buf) + nr);
    }
    ::close(fd);
    return bytes;
}

std::expected<void, StoreError> Store::DeleteBuffers(
    const std::string& id, const std::vector<std::string>& names,
    const std::string& commit_msg) {
    std::lock_guard lock(mu_);
    // store.go:584-599. VALIDATION-FIRST: every name is checked before
    // any removal, so a mixed list aborts whole.
    for (const auto& name : names) {
        if (!ParseBufferName(id, name)) {
            return std::unexpected(
                StoreError{StoreErrorKind::Validation,
                           "notestore: " + domain::QuoteGo(name) +
                               " is not an audio buffer of " + id});
        }
    }
    // Removal tolerates ENOENT (store.go:591 os.IsNotExist): already-
    // deleted buffers are not an error, so a crashed step re-runs
    // indistinguishably (DESIGN.md 4). Other errors propagate with the
    // flattened errno reason (disclosure 4's category).
    for (const auto& name : names) {
        std::error_code rec;
        fs::remove(dir_ / GoBase(name), rec);
        if (rec && rec != std::errc::no_such_file_or_directory) {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, rec.message()});
        }
    }
    // Conditional commit: the message set AND the list non-empty
    // (store.go:595). The commit carries the names AS GIVEN (Go passes
    // names, not basenames); the error propagates verbatim.
    if (!commit_msg.empty() && !names.empty()) {
        if (auto c = vcs_.CommitPaths(names, commit_msg); !c) {
            return std::unexpected(c.error());
        }
    }
    return {};
}

std::expected<domain::Note, StoreError> Store::ResetToPending(
    const std::string& id) {
    std::lock_guard lock(mu_);
    // store.go:605-619. Boot recovery for crash-mid-step (DESIGN.md 6
    // rule 3): a running note goes back to pending. ANY other status
    // is a no-op returning the note untouched — no persist at all.
    auto n = read_locked(id);
    if (!n) {
        return std::unexpected(n.error());
    }
    if (n->processing.status != domain::StatusRunning) {
        return *n;
    }
    n->processing.status = std::string(domain::StatusPending);
    // Bookkeeping only: no clock sample, no commit, no wake.
    if (auto pm = persist(*n, {}, "", false, false); !pm) {
        return std::unexpected(pm.error());
    }
    log_->Log(log::Level::Info, "note re-armed after boot id=" + n->id +
                                    " step=" + n->processing.step);
    return *n;
}

std::expected<domain::Note, StoreError> Store::RetireFromDiscovery(
    const std::string& id) {
    std::lock_guard lock(mu_);
    // Discovery-occupancy fix (see store.h): a note whose step has no
    // registered pipeline would occupy a discovery slot forever; the
    // flip to 'none' drops it from DiscoverDue. Bookkeeping only,
    // ResetToPending's shape: no clock sample, no commit, no wake.
    auto n = read_locked(id);
    if (!n) {
        return std::unexpected(n.error());
    }
    if (n->processing.step == std::string(domain::StepNone)) {
        // Already retired: no file rewrite, no clock, no commit, no
        // wake. BUT reconcile the index row first: a previous persist
        // may have failed BETWEEN the file write and idx_.Upsert (the
        // two are separate storage targets), leaving the file at 'none'
        // and the index row stale — the note would be rediscovered
        // forever and burn a discovery slot. The upsert heals it on
        // the next encounter (idempotent).
        if (auto u = idx_.Upsert(*n); !u) {
            return std::unexpected(StoreError{
                u.error().kind, "index upsert: " + u.error().message});
        }
        return *n;
    }
    const std::string former = n->processing.step;
    n->processing.step       = std::string(domain::StepNone);
    if (auto pm = persist(*n, {}, "", false, false); !pm) {
        return std::unexpected(pm.error());
    }
    log_->Log(log::Level::Debug, "note retired from discovery id=" + n->id +
                                     " former_step=" + former);
    return *n;
}

std::expected<domain::Note, StoreError> Store::read_locked(
    const std::string& id) {
    // store.go:193-215. The ULID gate is STRICT in C++ (disclosed in
    // ulid.h): ids become filenames, so anything that is not a
    // well-formed ULID can never name a note and must not reach the path
    // join (traversal guard).
    if (!ulid::Parse(id)) {
        return std::unexpected(
            StoreError{StoreErrorKind::NotFound, "note not found: " + id});
    }
    const auto path = note_path(id);
    const int fd    = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) {
            return std::unexpected(
                StoreError{StoreErrorKind::NotFound, "note not found: " + id});
        }
        return std::unexpected(IoFlatten(errno));
    }
    std::string content;
    char buf[65536];
    for (;;) {
        const auto nr = ::read(fd, buf, sizeof buf);
        if (nr < 0) {
            const int err = errno;
            // EINTR retries on the SAME descriptor, like Go's os.ReadFile
            // and the writer's write loop: closing here would strand the
            // retry on a closed (possibly recycled) fd number.
            if (err == EINTR)
                continue;
            ::close(fd);
            return std::unexpected(IoFlatten(err));
        }
        if (nr == 0)
            break;
        content.append(buf, static_cast<std::size_t>(nr));
    }
    ::close(fd);

    auto note = DeserializeNote(content);
    if (!note) {
        return std::unexpected(
            StoreError{StoreErrorKind::Corrupt,
                       "corrupt note file: " + id + ": " + note.error()});
    }
    if (note->id != id) {
        return std::unexpected(
            StoreError{StoreErrorKind::Corrupt, "corrupt note file: " + id +
                                                    ": id field is " +
                                                    domain::QuoteGo(note->id)});
    }
    if (auto v = domain::Validate(*note); !v) {
        return std::unexpected(
            StoreError{StoreErrorKind::Corrupt,
                       "corrupt note file: " + id + ": " + v.error()});
    }
    return *note;
}

std::expected<domain::Note, StoreError> Store::Read(const std::string& id) {
    std::lock_guard lock(mu_);
    return read_locked(id);
}

std::expected<AllResult, StoreError> Store::All() {
    std::lock_guard lock(mu_);
    // Go's ReadDir returns entries SORTED by filename; the C++ iterator
    // is unordered, so collect and sort (store.go:628-634).
    std::vector<std::string> names;
    std::error_code ec;
    fs::directory_iterator it(dir_, ec), end;
    if (ec) {
        return std::unexpected(StoreError{StoreErrorKind::Io, ec.message()});
    }
    for (; it != end; it.increment(ec)) {
        if (ec) {
            return std::unexpected(
                StoreError{StoreErrorKind::Io, ec.message()});
        }
        names.push_back(it->path().filename().string());
    }
    std::sort(names.begin(), names.end());

    AllResult result;
    for (const auto& name : names) {
        // Skip dirs, non-.json and dot-prefixed names (store.go:635).
        // The dir test uses the ENTRY's own type (symlink_status), not
        // the target's: Go's DirEntry.IsDir reflects the dirent, so a
        // symlink-to-directory flows into Read and fails there, exactly
        // like the Go tree.
        std::error_code pec;
        const auto st = fs::symlink_status(dir_ / name, pec);
        if (!pec && fs::is_directory(st))
            continue;
        if (name.starts_with(".") || !name.ends_with(".json"))
            continue;
        const std::string id =
            name.substr(0, name.size() - std::string_view(".json").size());
        auto note = read_locked(id);
        if (!note) {
            // Go wraps per file: "<filename>: <inner error>"; the healthy
            // notes still return.
            result.errors.push_back(name + ": " + note.error().message);
            continue;
        }
        result.notes.push_back(std::move(*note));
    }
    return result;
}

std::expected<void, StoreError> Store::persist(
    const domain::Note& n, const std::vector<std::string>& paths,
    const std::string& msg, bool commit, bool wake) {
    // DESIGN.md 2 order: atomic file write, index, commit, worker wake
    // (store.go:664-686). The "note committed" log line fires inside
    // the commit block below, after CommitPaths succeeds (store.go:680).
    const std::string data = SerializeNote(n);
    const std::span<const std::byte> bytes(
        reinterpret_cast<const std::byte*>(data.data()), data.size());
    if (auto w = WriteAtomic(note_path(n.id), bytes); !w) {
        return std::unexpected(w.error());
    }
    if (auto u = idx_.Upsert(n); !u) {
        return std::unexpected(
            StoreError{u.error().kind, "index upsert: " + u.error().message});
    }
    if (commit) {
        if (auto c = vcs_.CommitPaths(paths, msg); !c) {
            return std::unexpected(c.error());
        }
        // store.go:680: the line fires ONLY on a successful commit —
        // Delete and DeleteBuffers commit via the VCS directly,
        // bypassing persist, and stay silent by design.
        log_->Log(log::Level::Info,
                  "note committed id=" + n.id + " commit=" + msg);
    }
    if (wake && on_mutation_) {
        on_mutation_();
    }
    return {};
}

}  // namespace lucien::store
