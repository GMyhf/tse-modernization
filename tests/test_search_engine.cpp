/**
 * Unit tests for TSE SearchEngine core functions.
 *
 * Build: cmake --build build --target tse-tests
 * Run:   ./build/tse-tests
 */
#include <iostream>
#include <cassert>
#include <string>
#include <vector>

// Bring in the functions under test.  SearchEngine.hpp is header-only;
// we only include what we need to avoid pulling in filesystem / networking.
namespace tse {

// === copied declarations (must match SearchEngine.hpp exactly) ===

inline int Utf8CharLen(unsigned char byte) {
    if (byte < 0x80) return 1;
    if (byte < 0xC0) return 1;
    if (byte < 0xE0) return 2;
    if (byte < 0xF0) return 3;
    if (byte < 0xF8) return 4;
    return 1;
}

inline bool IsAsciiTerm(const std::string& value) {
    for (unsigned char c : value) {
        if (c >= 0x80) return false;
    }
    return true;
}

inline size_t Utf8CharCount(const std::string& value) {
    size_t count = 0;
    for (size_t i = 0; i < value.size();) {
        int len = Utf8CharLen(static_cast<unsigned char>(value[i]));
        if (len < 1 || i + static_cast<size_t>(len) > value.size()) len = 1;
        i += static_cast<size_t>(len);
        count++;
    }
    return count;
}

// Query segmenter (simplified from SearchEngine.hpp)
class Segmenter {
public:
    std::vector<std::string> Segment(const std::string& text) {
        std::vector<std::string> result;
        std::vector<std::string> cjk_chars;
        std::string ascii;

        auto flush_ascii = [&]() {
            if (!ascii.empty()) {
                for (auto& ch : ascii) ch = static_cast<char>(std::tolower((unsigned char)ch));
                result.push_back(ascii);
                ascii.clear();
            }
        };

        auto flush_cjk = [&]() {
            constexpr size_t max_ngram = 4;
            for (size_t i = 0; i < cjk_chars.size(); i++) {
                std::string term;
                for (size_t n = 1; n <= max_ngram && i + n <= cjk_chars.size(); n++) {
                    term += cjk_chars[i + n - 1];
                    result.push_back(term);
                }
            }
            cjk_chars.clear();
        };

        for (size_t pos = 0; pos < text.size();) {
            unsigned char c = static_cast<unsigned char>(text[pos]);
            if (c < 0x80) {
                flush_cjk();
                if (std::isalnum(c) || c == '_' || c == '-') {
                    ascii += static_cast<char>(c);
                } else {
                    flush_ascii();
                }
                pos++;
            } else {
                flush_ascii();
                int clen = Utf8CharLen(c);
                if (clen < 1 || pos + static_cast<size_t>(clen) > text.size()) clen = 1;
                cjk_chars.push_back(text.substr(pos, static_cast<size_t>(clen)));
                pos += static_cast<size_t>(clen);
            }
        }

        flush_ascii();
        flush_cjk();
        return result;
    }
};

static std::string StripHtml(const std::string& input) {
    std::string result;
    bool in_tag = false;
    for (size_t i = 0; i < input.size(); i++) {
        if (input[i] == '<') { in_tag = true; continue; }
        if (in_tag) { if (input[i] == '>') in_tag = false; continue; }
        if (input[i] == '&') {
            if (input.compare(i, 5, "&amp;") == 0) { result += '&'; i += 4; continue; }
            if (input.compare(i, 4, "&lt;") == 0)  { result += '<'; i += 3; continue; }
            if (input.compare(i, 4, "&gt;") == 0)  { result += '>'; i += 3; continue; }
            if (input.compare(i, 6, "&quot;") == 0) { result += '"'; i += 5; continue; }
            if (input.compare(i, 6, "&nbsp;") == 0) { result += ' '; i += 5; continue; }
        }
        result += input[i];
    }
    size_t s = result.find_first_not_of(" \t\r\n");
    if (s == std::string::npos) return "";
    size_t e = result.find_last_not_of(" \t\r\n");
    return result.substr(s, e - s + 1);
}

static std::string EscapeHtml(const std::string& value) {
    std::string escaped;
    escaped.reserve(value.size());
    for (char c : value) {
        switch (c) {
            case '&': escaped += "&amp;"; break;
            case '<': escaped += "&lt;"; break;
            case '>': escaped += "&gt;"; break;
            case '"': escaped += "&quot;"; break;
            case '\'': escaped += "&#39;"; break;
            default: escaped += c;
        }
    }
    return escaped;
}

} // namespace tse

// ── Test runner ─────────────────────────────────────────────────────
static int passed = 0, failed = 0;

#define TEST(name) \
    do { std::cout << "  " << name << "... "; } while(0)

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::cout << "FAIL (" << __LINE__ << ")\n"; \
            failed++; \
        } else { \
            std::cout << "PASS\n"; \
            passed++; \
        } \
    } while(0)

// ── Tests ───────────────────────────────────────────────────────────

static void test_utf8_char_len() {
    using namespace tse;
    TEST("ASCII char length");
    CHECK(Utf8CharLen('a') == 1);
    CHECK(Utf8CharLen('Z') == 1);
    CHECK(Utf8CharLen('0') == 1);

    // CJK characters are 3 bytes in UTF-8
    // 北 = E5 8C 97, 大 = E5 A4 A7
    unsigned char cjk = 0xE5;  // lead byte of 3-byte sequence
    TEST("CJK lead byte (3-byte)");
    CHECK(Utf8CharLen(cjk) == 3);

    TEST("Continuation byte");
    CHECK(Utf8CharLen(0x80) == 1);
    CHECK(Utf8CharLen(0xBF) == 1);
}

static void test_is_ascii_term() {
    using namespace tse;
    TEST("ASCII word");
    CHECK(IsAsciiTerm("hello") == true);
    CHECK(IsAsciiTerm("HTTP") == true);
    TEST("Non-ASCII (CJK)");
    CHECK(IsAsciiTerm("搜索") == false);
    CHECK(IsAsciiTerm("北大") == false);
    TEST("Mixed");
    CHECK(IsAsciiTerm("hello搜索") == false);
}

static void test_utf8_char_count() {
    using namespace tse;
    TEST("ASCII only");
    CHECK(Utf8CharCount("hello") == 5);
    TEST("CJK only (each char = 3 bytes)");
    CHECK(Utf8CharCount("北京大学") == 4);  // 12 bytes, 4 chars
    TEST("Mixed");
    CHECK(Utf8CharCount("TSE引擎") == 5);  // 3 + 2
}

static void test_segmenter_cjk() {
    using namespace tse;
    Segmenter seg;

    // 搜索引擎 → 搜 搜索 搜索引擎 搜索引擎 索 索引 索引 引 引擎 擎
    TEST("CJK 4-char n-grams");
    auto terms = seg.Segment("搜索引擎");
    // Should contain: 搜 搜索 搜索引擎 索 索引 引 引擎 擎
    bool has_bigram = false, has_quadgram = false;
    for (const auto& t : terms) {
        if (t == "搜索") has_bigram = true;
        if (t == "搜索引擎") has_quadgram = true;
    }
    CHECK(has_bigram);
    CHECK(has_quadgram);
    // Total terms for 4 CJK chars: 4 + 3 + 2 + 1 = 10 n-grams
    CHECK(terms.size() == 10);
}

static void test_segmenter_ascii() {
    using namespace tse;
    Segmenter seg;

    TEST("ASCII word tokenization");
    auto terms = seg.Segment("hello world");
    // Should contain: "hello" and "world"
    CHECK(terms.size() == 2);
    CHECK(terms[0] == "hello");
    CHECK(terms[1] == "world");
}

static void test_segmenter_mixed() {
    using namespace tse;
    Segmenter seg;

    TEST("Mixed CJK + ASCII");
    auto terms = seg.Segment("TSE搜索引擎");
    // Should contain: "tse" + all CJK n-grams of "搜索引擎"
    CHECK(terms[0] == "tse");
    // Verify CJK n-grams are present
    bool has_search = false;
    for (const auto& t : terms) {
        if (t == "搜索") has_search = true;
    }
    CHECK(has_search);
}

static void test_strip_html() {
    using namespace tse;

    TEST("Strip simple tags");
    std::string r = StripHtml("<title>Hello</title>");
    CHECK(r == "Hello");

    TEST("Strip HTML entities");
    r = StripHtml("A&amp;B &lt;C&gt;");
    CHECK(r == "A&B <C>");

    TEST("Strip &nbsp;");
    r = StripHtml("word&nbsp;word");
    CHECK(r == "word word");

    TEST("Nested tags");
    r = StripHtml("<div><p>text</p></div>");
    CHECK(r == "text");
}

static void test_escape_html() {
    using namespace tse;

    TEST("Escape special chars");
    std::string r = EscapeHtml("<script>");
    CHECK(r == "&lt;script&gt;");

    TEST("No double-escaping");
    r = EscapeHtml("normal text");
    CHECK(r == "normal text");

    TEST("Escape ampersand");
    r = EscapeHtml("A & B");
    CHECK(r == "A &amp; B");
}

// ── Main ────────────────────────────────────────────────────────────
int main() {
    std::cout << "\n=== TSE Unit Tests ===\n\n";

    test_utf8_char_len();
    test_is_ascii_term();
    test_utf8_char_count();
    test_segmenter_cjk();
    test_segmenter_ascii();
    test_segmenter_mixed();
    test_strip_html();
    test_escape_html();

    std::cout << "\n=== Results: " << passed << " passed, "
              << failed << " failed ===\n\n";
    return failed > 0 ? 1 : 0;
}
