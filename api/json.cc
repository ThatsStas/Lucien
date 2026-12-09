// The API's JSON emission seam (json.h): nlohmann renders every payload
// under OUR contract (docs/CPP-FAST-PATH-PLAN.md): RFC 8259 escaping,
// compact output. Field order is fixed by the schemas below; timestamps
// ride the codec's FormatTimestamp (whole-second RFC 3339 UTC).

#include "api/json.h"

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

#include "store/codec.h"

namespace lucien::api {
namespace {

using oj = nlohmann::ordered_json;

oj TagToJson(const domain::Tag& t) {
    oj o      = oj::object();
    o["name"] = t.name;
    o["by"]   = t.by;
    return o;
}

oj SourceToJson(const domain::Source& s) {
    oj o      = oj::object();
    o["kind"] = s.kind;
    o["url"]  = s.url.has_value() ? oj(*s.url) : oj(nullptr);
    return o;
}

oj EntryToJson(const domain::Entry& e) {
    oj o      = oj::object();
    o["id"]   = e.id;
    o["ts"]   = store::FormatTimestamp(e.ts);
    o["kind"] = e.kind;
    o["text"] = e.text;
    return o;
}

oj ProcessingToJson(const domain::Processing& pr) {
    oj o               = oj::object();
    o["step"]          = pr.step;
    o["status"]        = pr.status;
    o["retry_count"]   = pr.retry_count;
    o["next_retry_at"] = pr.next_retry_at.has_value()
                             ? oj(store::FormatTimestamp(*pr.next_retry_at))
                             : oj(nullptr);
    o["last_error"] =
        pr.last_error.has_value() ? oj(*pr.last_error) : oj(nullptr);
    return o;
}

oj DedupToJson(const domain::Dedup& dd) {
    oj o          = oj::object();
    o["url_hash"] = dd.url_hash.has_value() ? oj(*dd.url_hash) : oj(nullptr);
    o["content_hash"] = dd.content_hash;
    oj resaved        = oj::array();
    for (const auto& t : dd.resaved)
        resaved.push_back(store::FormatTimestamp(t));
    o["resaved"] = resaved;
    return o;
}

}  // namespace

std::string JsonQuoted(std::string_view s) { return nlohmann::json(s).dump(); }

std::string ErrorEnvelope(std::string_view msg) {
    oj o       = oj::object();
    o["error"] = std::string(msg);
    return o.dump();
}

std::string SerializeNoteCompact(const domain::Note& n) {
    // The codec's fixed field order, compact.
    oj doc                  = oj::object();
    doc["id"]               = n.id;
    doc["created"]          = store::FormatTimestamp(n.created);
    doc["modified"]         = store::FormatTimestamp(n.modified);
    doc["state"]            = n.state;
    doc["state_changed_at"] = store::FormatTimestamp(n.state_changed_at);
    oj tags                 = oj::array();
    for (const auto& t : n.tags)
        tags.push_back(TagToJson(t));
    doc["tags"]     = tags;
    doc["priority"] = n.priority;
    doc["source"]   = SourceToJson(n.source);
    oj entries      = oj::array();
    for (const auto& e : n.entries)
        entries.push_back(EntryToJson(e));
    doc["entries"]     = entries;
    doc["processing"]  = ProcessingToJson(n.processing);
    doc["remind_at"]   = n.remind_at.has_value()
                             ? oj(store::FormatTimestamp(*n.remind_at))
                             : oj(nullptr);
    doc["defer_until"] = n.defer_until.has_value()
                             ? oj(store::FormatTimestamp(*n.defer_until))
                             : oj(nullptr);
    doc["dedup"]       = DedupToJson(n.dedup);
    return doc.dump();
}

std::string SerializeListResult(const index::ListResult& r) {
    // Summary shape: id, state, tags, priority, created, modified,
    // source, processing (step/status only), snippet.
    oj notes = oj::array();
    for (const auto& s : r.notes) {
        oj o       = oj::object();
        o["id"]    = s.id;
        o["state"] = s.state;
        oj tags    = oj::array();
        for (const auto& t : s.tags)
            tags.push_back(TagToJson(t));
        o["tags"]       = tags;
        o["priority"]   = s.priority;
        o["created"]    = store::FormatTimestamp(s.created);
        o["modified"]   = store::FormatTimestamp(s.modified);
        o["source"]     = SourceToJson(s.source);
        oj proc         = oj::object();
        proc["step"]    = s.proc.step;
        proc["status"]  = s.proc.status;
        o["processing"] = proc;
        o["snippet"]    = s.snippet;
        notes.push_back(o);
    }
    oj doc       = oj::object();
    doc["notes"] = notes;
    doc["total"] = r.total;
    return doc.dump();
}

std::string SerializeTags(const std::vector<index::TagCount>& tags) {
    oj arr = oj::array();
    for (const auto& tc : tags) {
        oj o       = oj::object();
        o["tag"]   = tc.tag;
        o["count"] = tc.count;
        arr.push_back(o);
    }
    oj doc      = oj::object();
    doc["tags"] = arr;
    return doc.dump();
}

}  // namespace lucien::api