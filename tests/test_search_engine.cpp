#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "SearchEngine.hpp"

namespace fs = std::filesystem;

namespace {

int passed = 0;
int failed = 0;

void Check(const std::string& name, bool condition) {
    std::cout << "  " << name << "... ";
    if (condition) {
        std::cout << "PASS\n";
        passed++;
    } else {
        std::cout << "FAIL\n";
        failed++;
    }
}

class SearchFixture {
public:
    SearchFixture() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir_ = fs::temp_directory_path() / ("tse-search-tests-" + std::to_string(stamp));
        fs::create_directories(dir_);
        WriteIndex();
    }

    ~SearchFixture() {
        std::error_code error;
        fs::remove_all(dir_, error);
    }

    const fs::path& Path() const { return dir_; }

private:
    fs::path dir_;

    static std::string Record(const std::string& url, const std::string& title,
                              const std::string& text) {
        const std::string html = "<html><head><title>" + title +
            "</title></head><body><p>" + text + "</p></body></html>";
        return "version: 1.0\nurl: " + url +
            "\ndate: now\nip: 127.0.0.1\nlength: " + std::to_string(html.size()) +
            "\n\nHTTP/1.0 200 OK\r\nContent-Type: text/html\r\n\r\n" + html;
    }

    void WriteIndex() {
        std::vector<std::string> urls;
        std::vector<std::string> records;
        for (int id = 0; id <= 10; id++) {
            std::string url = "http://example.test/doc/" + std::to_string(id);
            std::string title = "Document " + std::to_string(id);
            std::string text = "ordinary fixture content";

            if (id == 0) text = "alpha alpha primary result";
            if (id == 1) {
                url = "http://example.test/shared";
                text = "alpha beta shared result";
            }
            if (id == 2) {
                url = "http://example.test/shared";
                text = "beta 北京 duplicate URL";
            }
            if (id == 10) {
                title = "北京大学";
                text = "北京大学 search fixture sentinel";
            }

            urls.push_back(url);
            records.push_back(Record(url, title, text));
        }

        std::ofstream raw(dir_ / "Tianwang.raw.0", std::ios::binary);
        std::ofstream duplicate_raw(dir_ / "Tianwang.raw.1", std::ios::binary);
        std::ofstream docs(dir_ / "Doc.idx");
        std::ofstream doc_urls(dir_ / "DocId2Url.idx");
        long offset = 0;
        for (size_t id = 0; id < records.size(); id++) {
            if (id == 2) {
                duplicate_raw << records[id];
                docs << id << "\t0\t" << records[id].size()
                     << "\tchecksum\tTianwang.raw.1\n";
            } else {
                raw << records[id];
                docs << id << '\t' << offset << '\t' << records[id].size()
                     << "\tchecksum\tTianwang.raw.0\n";
                offset += static_cast<long>(records[id].size());
            }
            doc_urls << id << '\t' << urls[id] << '\n';
        }

        // Duplicate doc ids encode term frequency. Numeric ordering is
        // deliberately mixed to exercise load-time posting normalization.
        std::ofstream inverted(dir_ / "sun.iidx");
        inverted << "alpha\t0 0 1\n";
        inverted << "beta\t1 2\n";
        inverted << "北京\t10 2\n";
        inverted << "大学\t10\n";
    }
};

void TestUtf8Helpers() {
    Check("ASCII byte length", tse::Utf8CharLen('a') == 1);
    Check("CJK lead byte length", tse::Utf8CharLen(0xe5) == 3);
    Check("UTF-8 continuation byte handling", tse::Utf8CharLen(0x80) == 1);
    Check("ASCII term detection", tse::IsAsciiTerm("hello"));
    Check("CJK term detection", !tse::IsAsciiTerm("搜索"));
    Check("UTF-8 character count", tse::Utf8CharCount("TSE引擎") == 5);
}

void TestSegmenter() {
    tse::Dictionary dictionary;
    tse::Segmenter segmenter(dictionary);

    const auto ascii = segmenter.Segment("Hello WORLD");
    Check("ASCII tokenization", ascii == std::vector<std::string>({"hello", "world"}));

    const auto cjk = segmenter.Segment("搜索引擎");
    Check("CJK n-gram count", cjk.size() == 10);
    Check("CJK bigram", std::find(cjk.begin(), cjk.end(), "搜索") != cjk.end());
    Check("CJK four-gram", std::find(cjk.begin(), cjk.end(), "搜索引擎") != cjk.end());

    const auto mixed = segmenter.Segment("TSE搜索");
    Check("Mixed tokenization", !mixed.empty() && mixed.front() == "tse");
}

void TestHtmlHelpers() {
    const std::string plain = tse::SearchEngine::HtmlToPlainText(
        "<style>hidden</style><script>bad()</script><p>A&amp;B&nbsp; C</p>");
    Check("HTML strips script and style", plain == "A&B C");
    Check("HTML escaping",
          tse::SearchEngine::EscapeHtml("<script>'x' & y</script>") ==
              "&lt;script&gt;&#39;x&#39; &amp; y&lt;/script&gt;");
    Check("Highlighting is case-insensitive, longest-first, and escaped",
          tse::SearchEngine::HighlightTerms("Alpha & alphabet", {"alp", "alpha"}) ==
              "<mark>Alpha</mark> &amp; <mark>alpha</mark>bet");
}

void TestSearchIntegration() {
    SearchFixture fixture;
    tse::SearchEngine engine;
    Check("Load real index fixture", engine.Load(fixture.Path().string()));

    auto alpha_page_1 = engine.Search("alpha", 1, 1);
    Check("TF ranking total", alpha_page_1.total == 2);
    Check("TF ranking prefers repeated term",
          alpha_page_1.results.size() == 1 &&
          alpha_page_1.results.front().url == "http://example.test/doc/0");

    auto alpha_page_2 = engine.Search("alpha", 2, 1);
    Check("Pagination materializes requested page only",
          alpha_page_2.results.size() == 1 &&
          alpha_page_2.results.front().url == "http://example.test/shared");

    auto deduplicated = engine.Search("beta");
    Check("Duplicate URLs are collapsed",
          deduplicated.total == 1 && deduplicated.results.size() == 1);

    auto phrase = engine.Search("北京大学");
    Check("Numeric posting intersection",
          phrase.total == 1 && phrase.results.size() == 1 &&
          phrase.results.front().url == "http://example.test/doc/10");

    const std::string snapshot = engine.GetSnapshot("http://example.test/shared", "beta");
    Check("Snapshot URL lookup", snapshot.find("<mark>beta</mark>") != std::string::npos);
    const std::string ranked_snapshot = engine.GetSnapshot("http://example.test/shared", "北京");
    Check("Duplicate URL snapshot follows query ranking",
          ranked_snapshot.find("<mark>北京</mark>") != std::string::npos);
    const std::string longest_snapshot = engine.GetSnapshot(
        "http://example.test/doc/10", "北京大学");
    Check("Snapshot highlighting prefers longest term",
          longest_snapshot.find("<mark>北京大学</mark>") != std::string::npos);

    fs::remove(fixture.Path() / "Tianwang.raw.1");
    const std::string fallback_snapshot = engine.GetSnapshot(
        "http://example.test/shared", "北京");
    Check("Snapshot falls back to readable duplicate",
          fallback_snapshot.find("alpha beta shared result") != std::string::npos &&
          fallback_snapshot.find("快照不可用") == std::string::npos);

    const std::string missing_snapshot = engine.GetSnapshot("http://example.test/missing", "alpha");
    Check("Unknown snapshot uses URL-index miss",
          missing_snapshot.find("快照不可用") != std::string::npos);

    Check("Reload clears and rebuilds indexes", engine.Load(fixture.Path().string()));
    Check("Reload does not duplicate results", engine.Search("alpha").total == 2);

    fs::remove(fixture.Path() / "Tianwang.raw.0");
    auto unavailable_content = engine.Search("alpha", 1, 1);
    Check("URL index survives unavailable raw content",
          unavailable_content.results.size() == 1 &&
          unavailable_content.results.front().url == "http://example.test/doc/0" &&
          unavailable_content.results.front().size == 0);

    tse::SearchEngine missing;
    Check("Missing index reports not ready",
          !missing.Load((fixture.Path() / "missing").string()));
}

} // namespace

int main() {
    std::cout << "\n=== TSE Search Engine Tests ===\n\n";

    TestUtf8Helpers();
    TestSegmenter();
    TestHtmlHelpers();
    TestSearchIntegration();

    std::cout << "\n=== Results: " << passed << " passed, "
              << failed << " failed ===\n\n";
    return failed == 0 ? 0 : 1;
}
