// The differential gate (plan phase 3, slice 3.5): "FTS query results
// match the Go queries on the same corpus." This test replays the
// scripted mutation corpus (testing/difftest/script.json) against the
// REAL C++ store+index and compares every query-family projection
// against the golden (testing/difftest/golden.json) produced by the Go
// generator-of-record (tests/difftest/main.go) over the REAL Go
// store+index. Note ids are random ULIDs, so projections mask them to
// the script's symbolic refs ($n1, ...); the corpus invariant (distinct
// modified stamps per snapshot) keeps ORDER BY modified DESC, id DESC
// deterministic without the id tie-break engaging — a tie fails here
// loud, mirroring the generator's enforcement.
//
// Comparison is semantic JSON equality per snapshot, in step order; the
// first mismatch prints both payloads for diagnosis.

#include <gtest/gtest.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "domain/note.h"
#include "index/index.h"
#include "store/codec.h"
#include "store/store.h"

namespace lucien::testing::difftest {
namespace {

namespace fs = std::filesystem;
using Clock  = std::chrono::system_clock;
using json   = nlohmann::json;
using index::Filters;
using index::Index;

// Reads a whole file.
std::string ReadFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open " + p.string());
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return buf.str();
}

// Locates a data-dependency file under the Bazel runfiles tree, falling
// back to the plain relative path for direct runs (same pattern as the
// codec suite's fixture locator).
std::string TestDataPath(const std::string& rel) {
    if (const char* srcdir = std::getenv("TEST_SRCDIR")) {
        if (const char* ws = std::getenv("TEST_WORKSPACE")) {
            const auto p = fs::path(srcdir) / ws / rel;
            if (fs::exists(p))
                return p.string();
        }
        const auto flat = fs::path(srcdir) / rel;
        if (fs::exists(flat))
            return flat.string();
    }
    return rel;
}

json LoadJson(const std::string& rel) {
    return json::parse(ReadFile(TestDataPath(rel)));
}

// ISO UTC second-precision stamp, the Go side's RFC3339 shape. Store
// stamps are second-granularity, so FormatTimestamp emits no fraction.
std::string IsoStamp(Clock::time_point tp) {
    return store::FormatTimestamp(tp);
}

// The replayer: one instance per test run, walking the script.
class Replayer {
   public:
    Replayer(fs::path work, const json& script)
        : work_(std::move(work)), script_(script) {
        base_       = Clock::time_point{std::chrono::seconds(
            script_.at("base_epoch_sec").get<long long>())};
        clock_      = base_;
        auto opened = Index::Open(work_ / "index.sqlite");
        if (!opened) {
            throw std::runtime_error("index open: " + opened.error().message);
        }
        idx_   = std::move(*opened);
        store_ = std::make_unique<store::Store>(work_, vcs_, *idx_);
        store_->SetClock([this] { return clock_; });
        if (auto r = store_->Init(); !r) {
            throw std::runtime_error("store init: " + r.error().message);
        }
    }

    // Runs the whole script, returning the snapshot array (one entry
    // per query-family step, in step order). Throws on any corpus or
    // backend error.
    json Run() {
        json snaps        = json::array();
        const auto& steps = script_.at("steps");
        for (long i = 0; i < static_cast<long>(steps.size()); ++i) {
            const json& st       = steps[static_cast<std::size_t>(i)];
            const std::string op = st.at("op").get<std::string>();
            if (op == "advance_clock") {
                clock_ += std::chrono::seconds(st.at("seconds").get<int>());
            } else if (op == "create") {
                store::CreateRequest req;
                req.source_kind = "text";
                req.text        = st.value("text", "");
                for (const auto& t : st.value("tags", json::array())) {
                    req.tags.push_back(domain::Tag{t.at(0).get<std::string>(),
                                                   t.at(1).get<std::string>()});
                }
                req.state = st.value("state", "");
                if (st.contains("priority")) {
                    req.priority = st.at("priority").get<int>();
                }
                if (st.contains("remind_offset_sec")) {
                    req.remind_at =
                        clock_ + std::chrono::seconds(
                                     st.at("remind_offset_sec").get<int>());
                }
                if (st.contains("defer_offset_sec")) {
                    req.defer_until =
                        clock_ + std::chrono::seconds(
                                     st.at("defer_offset_sec").get<int>());
                }
                auto n = store_->Create(req);
                if (!n)
                    throw fail_with(n.error().message);
                refs_[st.at("ref").get<std::string>()] = n->id;
            } else if (op == "append_text") {
                auto r = store_->AppendText(RequireRef(st),
                                            st.at("text").get<std::string>());
                if (!r)
                    throw fail_with(r.error().message);
            } else if (op == "edit") {
                if (!st.contains("base_modified_lag_sec")) {
                    throw std::runtime_error(
                        "edit needs base_modified_lag_sec");
                }
                store::Patch p;
                if (st.contains("state"))
                    p.state = st.at("state").get<std::string>();
                if (st.contains("priority"))
                    p.priority = st.at("priority").get<int>();
                if (st.contains("tags")) {
                    std::vector<domain::Tag> tags;
                    for (const auto& t : st.at("tags")) {
                        tags.push_back(domain::Tag{t.at(0).get<std::string>(),
                                                   t.at(1).get<std::string>()});
                    }
                    p.tags = std::move(tags);
                }
                const auto lag = std::chrono::seconds(
                    st.at("base_modified_lag_sec").get<int>());
                auto r = store_->Edit(RequireRef(st), p, clock_ - lag);
                if (!r)
                    throw fail_with(r.error().message);
            } else if (op == "delete") {
                auto r = store_->Delete(RequireRef(st));
                if (!r)
                    throw fail_with(r.error().message);
            } else if (op == "claim") {
                auto r = store_->Claim(RequireRef(st));
                if (!r)
                    throw fail_with(r.error().message);
            } else if (op == "fail_step") {
                std::optional<Clock::time_point> next_retry;
                if (!st.at("retry_offset_sec").is_null()) {
                    next_retry =
                        clock_ + std::chrono::seconds(
                                     st.at("retry_offset_sec").get<int>());
                }
                auto r = store_->FailStep(
                    RequireRef(st), st.at("step").get<std::string>(),
                    st.at("retry_count").get<int>(), next_retry,
                    st.at("last_err").get<std::string>());
                if (!r)
                    throw fail_with(r.error().message);
            } else if (op == "query") {
                snaps.push_back(QuerySnapshot(i, st));
            } else if (op == "discover_due") {
                auto r = idx_->DiscoverDue(clock_, st.at("limit").get<int>());
                if (!r)
                    throw fail_with(r.error().message);
                json ids = json::array();
                for (const auto& id : *r)
                    ids.push_back(RefOf(id));
                snaps.push_back(
                    {{"step", i}, {"op", op}, {"result", {{"ids", ids}}}});
            } else if (op == "earliest_retry") {
                auto r = idx_->EarliestRetry(clock_);
                if (!r)
                    throw fail_with(r.error().message);
                json offset = nullptr;
                if (r->has_value()) {
                    offset = std::chrono::duration_cast<std::chrono::seconds>(
                                 r->value() - base_)
                                 .count();
                }
                snaps.push_back({{"step", i},
                                 {"op", op},
                                 {"result", {{"offset_sec", offset}}}});
            } else if (op == "tags") {
                auto r = idx_->Tags();
                if (!r)
                    throw fail_with(r.error().message);
                json list = json::array();
                for (const auto& tc : *r) {
                    list.push_back({{"tag", tc.tag}, {"count", tc.count}});
                }
                snaps.push_back(
                    {{"step", i}, {"op", op}, {"result", {{"tags", list}}}});
            } else {
                throw std::runtime_error("step " + std::to_string(i) +
                                         ": unknown op " + op);
            }
        }
        return snaps;
    }

   private:
    std::runtime_error fail_with(const std::string& msg) {
        return std::runtime_error(msg);
    }

    const std::string& RequireRef(const json& st) {
        const auto& ref = st.at("ref").get_ref<const std::string&>();
        auto it         = refs_.find(ref);
        if (it == refs_.end()) {
            throw std::runtime_error("undefined ref " + ref);
        }
        return it->second;
    }

    std::string RefOf(const std::string& id) const {
        for (const auto& [ref, got] : refs_) {
            if (got == id)
                return ref;
        }
        throw std::runtime_error("note id " + id + " is not a scripted ref");
    }

    json QuerySnapshot(long i, const json& st) {
        const json& f = st.at("filters");
        Filters fl;
        fl.now = clock_;
        if (f.contains("states")) {
            for (const auto& s : f.at("states"))
                fl.states.push_back(s.get<std::string>());
        }
        if (f.contains("tags")) {
            for (const auto& t : f.at("tags"))
                fl.tags.push_back(t.get<std::string>());
        }
        fl.q = f.value("q", "");
        if (f.contains("min_age_sec")) {
            fl.min_age = std::chrono::seconds(f.at("min_age_sec").get<int>());
        }
        if (f.contains("max_age_sec")) {
            fl.max_age = std::chrono::seconds(f.at("max_age_sec").get<int>());
        }
        if (f.contains("modified_since_lag_sec")) {
            fl.modified_since =
                clock_ -
                std::chrono::seconds(f.at("modified_since_lag_sec").get<int>());
        }
        fl.remind_due        = f.value("remind_due", false);
        fl.defer_due         = f.value("defer_due", false);
        fl.processing_status = f.value("processing_status", "");
        if (f.contains("limit"))
            fl.limit = f.at("limit").get<int>();
        if (f.contains("offset"))
            fl.offset = f.at("offset").get<int>();

        auto res = idx_->Query(fl);
        if (!res)
            throw fail_with(res.error().message);

        std::unordered_map<std::string, bool> seen_mod;
        json notes = json::array();
        for (const auto& s : res->notes) {
            const std::string mod = IsoStamp(s.modified);
            if (seen_mod.count(mod)) {
                throw std::runtime_error(
                    "step " + std::to_string(i) + ": modified tie " + mod +
                    " — corpus broke the id-independence invariant");
            }
            seen_mod[mod]  = true;
            json tag_pairs = json::array();
            for (const auto& t : s.tags) {
                tag_pairs.push_back(json::array({t.name, t.by}));
            }
            notes.push_back({
                {"id", RefOf(s.id)},
                {"state", s.state},
                {"priority", s.priority},
                {"created", IsoStamp(s.created)},
                {"modified", mod},
                {"source_kind", s.source.kind},
                {"step", s.proc.step},
                {"status", s.proc.status},
                {"snippet", s.snippet},
                {"tags", tag_pairs},
            });
        }
        return {{"step", i},
                {"op", "query"},
                {"result", {{"total", res->total}, {"notes", notes}}}};
    }

    fs::path work_;
    json script_;
    Clock::time_point base_{};
    Clock::time_point clock_{};
    std::unique_ptr<Index> idx_;
    store::RecordingVcs vcs_;
    std::unique_ptr<store::Store> store_;
    std::unordered_map<std::string, std::string> refs_;  // ref -> id
};

TEST(DifferentialGate, ProjectionsMatchTheGoGolden) {
    const json script = LoadJson("testing/difftest/script.json");
    const json golden = LoadJson("testing/difftest/golden.json");

    // Sanity: the golden must be the real generator output, not the
    // regeneration placeholder.
    ASSERT_FALSE(golden.contains("_PLACEHOLDER"))
        << "golden.json is the placeholder — regenerate it with "
           "tests/difftest (see cpp/testing/difftest/BUILD.bazel)";
    ASSERT_EQ(golden.at("base_epoch_sec").get<long long>(),
              script.at("base_epoch_sec").get<long long>());

    fs::path work = fs::temp_directory_path() /
                    ("lucien-difftest-" + std::to_string(::getpid()) + "-" +
                     std::to_string(::rand()));
    fs::create_directories(work);
    class Guard {
       public:
        explicit Guard(fs::path p) : p_(std::move(p)) {}
        ~Guard() {
            std::error_code ec;
            fs::remove_all(p_, ec);
        }
        fs::path p_;
    } guard(work);

    json snaps;
    try {
        Replayer rp(work, script);
        snaps = rp.Run();
    } catch (const std::exception& e) {
        FAIL() << "replay failed: " << e.what();
    }

    const json& want = golden.at("snapshots");
    ASSERT_EQ(snaps.size(), want.size())
        << "snapshot count differs: replay " << snaps.size() << " vs golden "
        << want.size();
    for (std::size_t i = 0; i < snaps.size() && i < want.size(); ++i) {
        if (snaps[i] != want[i]) {
            FAIL() << "snapshot " << i << " (" << snaps[i].value("op", "?")
                   << " at step " << snaps[i].value("step", -1)
                   << ") diverges from the Go golden:\n  replay: "
                   << snaps[i].dump() << "\n  golden: " << want[i].dump();
        }
    }
    SUCCEED() << snaps.size() << " snapshots match the Go golden";
}

}  // namespace
}  // namespace lucien::testing::difftest