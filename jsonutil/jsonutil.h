// JSON depth-budget guard. nlohmann's parser is recursive descent with
// NO depth limit: a body of N "[" characters recurses N levels deep and
// kills the process (SIGSEGV) long before N reaches a million. Every
// site that parses externally influenced bytes (HTTP request bodies,
// query parameters, whisper responses, note files on disk) must check
// the nesting budget BEFORE handing the body to the parser and answer
// its own malformed/invalid path. Go does not need this (goroutine
// stacks grow to a gigabyte); C++ does.
#pragma once

#include <string_view>

namespace lucien::jsonutil {

// The ceiling. Real payloads nest two levels at most (a note's tags
// array, a whisper {"text": ...} object); ten thousand leaves orders
// of magnitude of headroom while keeping the parser's recursion well
// inside any reasonable thread stack.
inline constexpr long long kMaxNestingDepth = 10000;

// Peak nesting depth of a JSON body, counted WITHOUT parsing: tracks
// in-string and escape state so brackets inside strings do not count.
// Unbalanced closers in garbage drive the running depth negative,
// which is harmless for the peak. An unterminated string swallows the
// rest of the body (its brackets stop counting); the parser rejects
// such a body as malformed regardless.
inline long long MaxNestingDepth(std::string_view s) {
    long long depth = 0;
    long long peak  = 0;
    bool in_string  = false;
    bool escaped    = false;
    for (const char ch : s) {
        if (escaped) {
            escaped = false;
            continue;
        }
        if (in_string) {
            if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
        } else if (ch == '[' || ch == '{') {
            if (++depth > peak) {
                peak = depth;
            }
        } else if (ch == ']' || ch == '}') {
            --depth;
        }
    }
    return peak;
}

// True when the body must NOT go to a recursive-descent parser: its
// peak nesting exceeds the budget. Callers answer their own
// malformed/invalid path (400 envelope, retryable whisper failure,
// codec rejection).
inline bool ExceedsNestingBudget(std::string_view s) {
    return MaxNestingDepth(s) > kMaxNestingDepth;
}

}  // namespace lucien::jsonutil
