// ContentHash differential test against the Go oracle (note.go:128-135:
// "sha256:" + hex(sha256(join(entry.Text, "\n")))). The expected strings
// are constants from the slice-2.2 oracle run (go1.27.4), the single
// source of truth.

#include "content_hash.h"

#include <gtest/gtest.h>

#include <cctype>
#include <span>
#include <string>
#include <vector>

#include "domain/note.h"
#include "third_party/sha256/sha256.h"

namespace lucien::store {
namespace {

domain::Entry MakeEntry(std::string text) {
    domain::Entry e;
    e.id   = 1;
    e.kind = "text";
    e.text = std::move(text);
    return e;
}

std::vector<domain::Entry> MakeEntries(
    std::initializer_list<const char*> texts) {
    std::vector<domain::Entry> out;
    for (const char* t : texts)
        out.push_back(MakeEntry(t));
    return out;
}

TEST(ContentHash, EmptyEntriesHashTheEmptyString) {
    const std::vector<domain::Entry> none;
    EXPECT_EQ(
        ContentHash(none),
        "sha256:"
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(ContentHash, OracleConstantsMatchGo) {
    const auto one = MakeEntries({"hello"});
    EXPECT_EQ(
        ContentHash(one),
        "sha256:"
        "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");

    const auto two = MakeEntries({"alpha", "beta"});
    EXPECT_EQ(
        ContentHash(two),
        "sha256:"
        "bbfb79e82216bd2db1ad2c507d44ddf80aeb12f64f9562056afe93aad43154d9");

    const auto empties = MakeEntries({"", ""});
    EXPECT_EQ(
        ContentHash(empties),
        "sha256:"
        "01ba4719c80b6fe911b091a7c05124b64eeece964e09c058ef8f9805daca546b");

    std::string long_text;
    for (int i = 0; i < 200; ++i)
        long_text += "The quick brown fox jumps over the lazy dog. ";
    const auto longs = MakeEntries({long_text.c_str()});
    EXPECT_EQ(
        ContentHash(longs),
        "sha256:"
        "dbfa35f721515811308b63e32e8da8f6d57bcd4ee64a48fce00d2fe336fb5c5d");

    // Literal splits keep hex escapes from absorbing following hex digits.
    const std::string latin = std::string(
        "\xc3\xbc"
        "n"
        "\xc3\xaf"
        "c"
        "\xc3\xb8"
        "d"
        "\xc3\xa9"
        " "
        "\xe2\x9c\x93");
    const std::string japanese = std::string(
        "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x81\xae\xe3\x83\x86"
        "\xe3\x82\xad\xe3\x82\xb9\xe3\x83\x88");
    const auto unicodes = MakeEntries({latin.c_str(), japanese.c_str()});
    EXPECT_EQ(
        ContentHash(unicodes),
        "sha256:"
        "5b11eadeccfab4d42e6c0cffd200e40cefdf20b1a1e0e1fcc89f819a2752dde3");
}

TEST(ContentHash, SeparatorIsExactlyNewline) {
    // Pins the join separator through the independently oracle-pinned
    // sha256 primitive: entries ["a","b"] must equal sha256("a\nb").
    const auto two = MakeEntries({"a", "b"});
    const std::string joined{'a', '\n', 'b'};
    const std::span<const std::byte> bytes(
        reinterpret_cast<const std::byte*>(joined.data()), joined.size());
    const std::string want =
        "sha256:" + sha256::LowercaseHex(sha256::Compute(bytes));
    EXPECT_EQ(ContentHash(two), want);
}

TEST(ContentHash, ShapeIsPrefixedLowercaseHex) {
    const auto one      = MakeEntries({"shape probe"});
    const std::string h = ContentHash(one);
    ASSERT_GT(h.size(), 7u);
    EXPECT_EQ(h.substr(0, 7), "sha256:");
    for (char c : h.substr(7)) {
        EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))
            << "non-lowercase-hex character in " << h;
    }
    EXPECT_EQ(h.size(), 7u + 64u);
}

}  // namespace
}  // namespace lucien::store
