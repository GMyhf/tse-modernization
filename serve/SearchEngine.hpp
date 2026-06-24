/**
 * SearchEngine.hpp — TSE query engine
 *
 * Loads inverted index, document index, and dictionary.
 * Handles query segmentation, inverted list lookup, merging, and ranking.
 */
#pragma once

#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <algorithm>
#include <cstring>
#include <cmath>
#include <chrono>
#include <filesystem>

namespace tse {

// ============================================================
// Document metadata
// ============================================================
struct DocInfo {
    int doc_id;
    long offset;
    long length;
    std::string checksum;
    std::string raw_file;
};

// ============================================================
// Search result
// ============================================================
struct SearchResult {
    std::string url;
    std::string title;
    std::string snippet;
    long size;
};

// ============================================================
// UTF-8 helper
// ============================================================
inline int Utf8CharLen(unsigned char byte) {
    if (byte < 0x80) return 1;
    if (byte < 0xC0) return 1; // continuation byte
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

// ============================================================
// Simple dictionary (loads words.dict)
// ============================================================
class Dictionary {
public:
    bool Load(const std::string& path) {
        std::ifstream ifs(path);
        if (!ifs) return false;
        std::string line;
        while (std::getline(ifs, line)) {
            // Format: id word freq
            size_t sp1 = line.find(' ');
            if (sp1 == std::string::npos) continue;
            size_t sp2 = line.find(' ', sp1 + 1);
            std::string word;
            if (sp2 != std::string::npos)
                word = line.substr(sp1 + 1, sp2 - sp1 - 1);
            else
                word = line.substr(sp1 + 1);
            if (!word.empty()) words_.insert(word);
        }
        return true;
    }

    bool Contains(const std::string& word) const {
        return words_.count(word) > 0;
    }

    size_t Size() const { return words_.size(); }

private:
    std::unordered_set<std::string> words_;
};

// ============================================================
// Query segmentation aligned with the fast index tokenizer.
// ============================================================
class Segmenter {
public:
    explicit Segmenter(const Dictionary&) {}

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

// ============================================================
// Search Engine
// ============================================================
class SearchEngine {
public:
    SearchEngine() = default;

    /**
     * Load indices and dictionary from the data directory.
     * Expected files:
     *   data_dir/sun.iidx        — inverted index (term \t docId1 docId2 ...)
     *   data_dir/Doc.idx         — document index (DocId \t offset \t checksum)
     *   data_dir/Tianwang.raw.XX — raw page data (version/url/date/ip/length/raw)
     *   data_dir/words_utf8.dict — Chinese word dictionary (UTF-8)
     */
    bool Load(const std::string& data_dir) {
        data_dir_ = data_dir;

        if (!LoadDocIndex(data_dir + "/Doc.idx")) {
            std::cerr << "Warning: Could not load Doc.idx\n";
        }
        if (!LoadInvertedIndex(data_dir + "/sun.iidx")) {
            std::cerr << "Warning: Could not load sun.iidx\n";
        }
        if (!dict_.Load(data_dir + "/words_utf8.dict")) {
            dict_.Load(data_dir + "/words.dict");
        }

        segmenter_ = std::make_unique<Segmenter>(dict_);

        // Auto-discover raw data files
        FindRawFiles();

        std::cout << "Loaded " << doc_infos_.size() << " documents, "
                  << inverted_index_.size() << " terms\n";
        return true;
    }

    struct QueryResult {
        std::string query;
        std::vector<std::string> terms;
        std::vector<SearchResult> results;
        int total = 0;
        double time_ms = 0;
    };

    QueryResult Search(const std::string& query, int page = 1, int per_page = 20) {
        QueryResult qr;
        qr.query = query;

        auto t1 = std::chrono::steady_clock::now();

        // Segment query
        if (segmenter_) {
            qr.terms = segmenter_->Segment(query);
        } else {
            qr.terms.push_back(query);
        }

        // Clean terms: keep CJK single-character grams and ASCII terms.
        std::vector<std::string> clean_terms;
        std::unordered_set<std::string> seen_terms;
        for (const auto& t : qr.terms) {
            if (!t.empty() && seen_terms.insert(t).second) {
                clean_terms.push_back(t);
            }
        }
        qr.terms = clean_terms;

        if (qr.terms.empty()) {
            qr.total = 0;
            auto t2 = std::chrono::steady_clock::now();
            qr.time_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
            return qr;
        }

        std::vector<std::string> required_terms;
        for (const auto& term : qr.terms) {
            if (!IsAsciiTerm(term) && Utf8CharCount(term) >= 2) {
                required_terms.push_back(term);
            }
        }

        std::set<int> candidates;
        bool has_required = false;
        for (const auto& term : required_terms) {
            auto it = inverted_index_.find(term);
            if (it == inverted_index_.end()) continue;

            std::set<int> docs(it->second.begin(), it->second.end());
            if (!has_required) {
                candidates = std::move(docs);
                has_required = true;
            } else {
                std::set<int> intersection;
                std::set_intersection(candidates.begin(), candidates.end(),
                                      docs.begin(), docs.end(),
                                      std::inserter(intersection, intersection.begin()));
                candidates = std::move(intersection);
            }
        }

        // TF-IDF scoring.
        //   IDF = log(1 + N / (1 + df))   (smoothed inverse document frequency)
        //   Score(d) = sum_{term in query} IDF(term) * hit(d, term)
        const double N = static_cast<double>(doc_infos_.size());
        std::map<int, double> scores;
        for (const auto& term : qr.terms) {
            auto it = inverted_index_.find(term);
            if (it == inverted_index_.end()) continue;

            double df = static_cast<double>(it->second.size());
            double idf = std::log(1.0 + N / (1.0 + df));

            for (int doc_id : it->second) {
                if (has_required && candidates.count(doc_id) == 0) continue;
                scores[doc_id] += idf;
            }
        }

        // Sort by score descending
        std::vector<std::pair<int, double>> ranked(scores.begin(), scores.end());
        std::sort(ranked.begin(), ranked.end(),
                  [](const auto& a, const auto& b) {
                      if (a.second != b.second) return a.second > b.second;
                      return a.first < b.first;
                  });

        std::vector<SearchResult> visible_results;
        std::unordered_set<std::string> seen_urls;
        for (const auto& item : ranked) {
            SearchResult result = GetResult(item.first, qr.terms);
            if (has_required && !ResultShowsQueryHit(result, required_terms)) continue;
            // Deduplicate: keep only the highest-scoring result per URL
            if (!result.url.empty() && seen_urls.count(result.url)) continue;
            seen_urls.insert(result.url);
            visible_results.push_back(std::move(result));
        }

        qr.total = static_cast<int>(visible_results.size());

        int start = (page - 1) * per_page;
        int end = std::min(start + per_page, static_cast<int>(visible_results.size()));

        for (int i = start; i < end; i++) {
            qr.results.push_back(std::move(visible_results[i]));
        }

        auto t2 = std::chrono::steady_clock::now();
        qr.time_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();

        return qr;
    }

    /**
     * Suggest terms from the index that start with a given prefix.
     * Returns up to `limit` terms sorted by document frequency (popularity).
     */
    std::vector<std::string> Suggest(const std::string& prefix, int limit = 10) const {
        std::vector<std::pair<std::string, int>> matches;
        for (const auto& [term, postings] : inverted_index_) {
            if (term.size() < 2) continue;
            // Case-insensitive prefix match.
            if (term.size() < prefix.size()) continue;
            bool match = true;
            for (size_t i = 0; i < prefix.size(); i++) {
                if (std::tolower(static_cast<unsigned char>(term[i])) !=
                    std::tolower(static_cast<unsigned char>(prefix[i]))) {
                    match = false; break;
                }
            }
            if (!match) continue;
            matches.emplace_back(term, static_cast<int>(postings.size()));
        }
        std::sort(matches.begin(), matches.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        if (static_cast<int>(matches.size()) > limit)
            matches.resize(static_cast<size_t>(limit));
        std::vector<std::string> result;
        for (const auto& m : matches) result.push_back(m.first);
        return result;
    }

    /**
     * Get page snapshot with keyword highlighting
     */
    std::string GetSnapshot(const std::string& url, const std::string& query) {
        for (const auto& di : doc_infos_) {
            std::string record = ReadRecord(di);
            if (record.empty()) continue;
            std::string record_url = GetHeaderLine(record, "url: ");
            if (record_url != url) continue;

            std::string html = ExtractHttpBody(record);
            std::string clean = HtmlToPlainText(html);

            // Segment query and highlight terms
            std::vector<std::string> terms;
            if (segmenter_)
                terms = segmenter_->Segment(query);
            else
                terms.push_back(query);

            // Build highlighted HTML
            std::string result;
            result.reserve(clean.size() * 2);
            // Escape HTML entities in clean text
            for (size_t i = 0; i < clean.size(); ) {
                // Check if any query term starts here (case-insensitive)
                bool matched = false;
                for (const auto& term : terms) {
                    if (term.size() < 2) continue;
                    if (clean.size() - i < term.size()) continue;
                    bool same = true;
                    for (size_t j = 0; j < term.size(); j++) {
                        if (std::tolower((unsigned char)clean[i+j]) !=
                            std::tolower((unsigned char)term[j])) {
                            same = false; break;
                        }
                    }
                    if (same) {
                        // Check character boundary
                        result += "<mark>";
                        result += EscapeHtml(clean.substr(i, term.size()));
                        result += "</mark>";
                        i += term.size();
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    char c = clean[i];
                    switch (c) {
                        case '&': result += "&amp;"; break;
                        case '<': result += "&lt;"; break;
                        case '>': result += "&gt;"; break;
                        case '"': result += "&quot;"; break;
                        default: result += c;
                    }
                    i++;
                }
            }

            return RenderSnapshotPage(url, result, false);
        }

        return RenderSnapshotPage(url, "该页面在本地原始数据文件中不可用。", true);
    }

    // Convert HTML to clean plain text (strip tags, scripts, styles)
    static std::string HtmlToPlainText(const std::string& html) {
        std::string text;
        bool in_tag = false, in_style = false, in_script = false;
        for (size_t i = 0; i < html.size(); i++) {
            char c = html[i];
            if (c == '<') {
                in_tag = true;
                if (i + 8 <= html.size()) {
                    std::string t = html.substr(i, 8);
                    auto tolower = [](unsigned char ch) { return std::tolower(ch); };
                    std::transform(t.begin(), t.end(), t.begin(), tolower);
                    if (t.find("<style") == 0) in_style = true;
                    if (t.find("<script") == 0) in_script = true;
                    if (t.find("</style") == 0) { in_style = false; in_tag = false; i += 7; continue; }
                    if (t.find("</script") == 0) { in_script = false; in_tag = false; i += 8; continue; }
                }
                continue;
            }
            if (in_tag) {
                if (c == '>') in_tag = false;
                continue;
            }
            if (!in_tag && !in_style && !in_script) {
                // Decode common HTML entities
                if (c == '&') {
                    if (html.compare(i, 5, "&amp;") == 0)  { text += '&';  i += 4; continue; }
                    if (html.compare(i, 4, "&lt;") == 0)   { text += '<';  i += 3; continue; }
                    if (html.compare(i, 4, "&gt;") == 0)   { text += '>';  i += 3; continue; }
                    if (html.compare(i, 6, "&quot;") == 0) { text += '"';  i += 5; continue; }
                    if (html.compare(i, 6, "&nbsp;") == 0) { text += ' ';  i += 5; continue; }
                    if (html.compare(i, 5, "&#39;") == 0)  { text += '\''; i += 4; continue; }
                }
                text += c;
            }
        }

        // Collapse whitespace
        std::string clean;
        bool last_was_space = false;
        for (char c : text) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                if (!last_was_space) { clean += ' '; last_was_space = true; }
            } else {
                clean += c;
                last_was_space = false;
            }
        }
        // Strip UTF-8 BOM (U+FEFF = EF BB BF) and other leading noise.
        if (clean.size() >= 3 &&
            static_cast<unsigned char>(clean[0]) == 0xEF &&
            static_cast<unsigned char>(clean[1]) == 0xBB &&
            static_cast<unsigned char>(clean[2]) == 0xBF) {
            clean = clean.substr(3);
        }

        // Trim
        size_t s = clean.find_first_not_of(' ');
        if (s == std::string::npos) return "";
        return clean.substr(s);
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

    static std::string RenderSnapshotPage(const std::string& url,
                                          const std::string& body,
                                          bool is_empty) {
        const std::string safe_url = EscapeHtml(url);
        const std::string status = is_empty ? "快照不可用" : "缓存快照";
        const std::string content = is_empty ? EscapeHtml(body) : body;

        return "<!DOCTYPE html><html lang='zh-CN'><head><meta charset='UTF-8'>"
               "<meta name='viewport' content='width=device-width, initial-scale=1.0'>"
               "<title>" + status + "</title>"
               "<style>"
               ":root{--text:#121826;--muted:#5f6b7a;--border:#d9e0ea;"
               "--surface:#ffffff;--soft:#f6f7f9;--accent:#0f766e;--highlight:#fff1a6}"
               "*{box-sizing:border-box}"
               "body{margin:0;background:var(--soft);color:var(--text);font-family:-apple-system,"
               "BlinkMacSystemFont,'Segoe UI',Roboto,'Helvetica Neue',Arial,'Noto Sans SC',"
               "'PingFang SC','Microsoft YaHei',sans-serif;line-height:1.75}"
               ".wrap{width:min(900px,calc(100% - 32px));margin:28px auto;padding:28px;"
               "background:var(--surface);border:1px solid var(--border);border-radius:8px}"
               ".label{margin:0 0 6px;color:var(--accent);font-size:12px;font-weight:750;"
               "letter-spacing:.08em;text-transform:uppercase}"
               "h1{margin:0;font-size:24px;line-height:1.2;letter-spacing:0}"
               ".url{margin:14px 0 24px;padding:12px;border:1px solid var(--border);"
               "border-radius:8px;background:var(--soft);color:var(--muted);font-size:13px;"
               "word-break:break-all}"
               ".content{font-size:15px;white-space:pre-wrap}"
               ".empty{color:var(--muted)}"
               "mark{padding:0 2px;border-radius:3px;background:var(--highlight);color:inherit}"
               "@media(max-width:640px){.wrap{width:calc(100% - 20px);margin:10px auto;padding:18px}"
               "h1{font-size:20px}}"
               "</style></head><body><main class='wrap'>"
               "<p class='label'>TSE 存档</p>"
               "<h1>" + status + "</h1>"
               "<div class='url'>" + safe_url + "</div>"
               "<div class='content" + std::string(is_empty ? " empty" : "") + "'>" + content + "</div>"
               "</main></body></html>";
    }

private:
    std::string data_dir_;
    std::vector<DocInfo> doc_infos_;
    std::unordered_map<std::string, std::vector<int>> inverted_index_;
    Dictionary dict_;
    std::unique_ptr<Segmenter> segmenter_;
    std::vector<std::string> raw_files_;

    bool LoadDocIndex(const std::string& path) {
        std::ifstream ifs(path);
        if (!ifs) return false;

        std::string line;
        while (std::getline(ifs, line)) {
            DocInfo di{};
            std::istringstream iss(line);
            std::string third;
            if (!(iss >> di.doc_id >> di.offset >> third)) continue;
            if (di.offset < 0) continue;

            if (third.size() == 32) {
                // Legacy format: doc_id offset checksum
                di.length = 102400;
                di.checksum = third;
            } else {
                // Current format: doc_id offset length checksum raw_file
                try {
                    di.length = std::stol(third);
                } catch (...) {
                    di.length = 102400;
                }
                iss >> di.checksum;
                std::getline(iss, di.raw_file);
                size_t first = di.raw_file.find_first_not_of(" \t");
                if (first != std::string::npos) di.raw_file = di.raw_file.substr(first);
                else di.raw_file.clear();
            }

            if (di.doc_id >= 0 && !di.checksum.empty()) {
                doc_infos_.push_back(di);
            }
        }
        return !doc_infos_.empty();
    }

    bool LoadInvertedIndex(const std::string& path) {
        std::ifstream ifs(path);
        if (!ifs) return false;

        std::string line;
        while (std::getline(ifs, line)) {
            size_t tab = line.find('\t');
            if (tab == std::string::npos) continue;

            std::string term = line.substr(0, tab);
            std::string posting_str = line.substr(tab + 1);

            std::vector<int> postings;
            std::istringstream pss(posting_str);
            int doc_id;
            while (pss >> doc_id) {
                postings.push_back(doc_id);
            }

            // Remove very short terms (noise) - same heuristic as original
            if (term.size() >= 2) {
                inverted_index_[term] = std::move(postings);
            }
        }
        return !inverted_index_.empty();
    }

    void FindRawFiles() {
        raw_files_.clear();

        try {
            for (const auto& entry : std::filesystem::directory_iterator(data_dir_)) {
                if (!entry.is_regular_file()) continue;
                const std::string name = entry.path().filename().string();
                if (name.rfind("Tianwang.raw.", 0) == 0 || name == "Tianwang.raw") {
                    raw_files_.push_back(entry.path().string());
                }
            }
        } catch (...) {
            // Keep compatibility with non-directory data paths.
        }

        std::sort(raw_files_.begin(), raw_files_.end());
    }

    std::vector<int> Intersect(const std::vector<int>& a, const std::vector<int>& b) {
        if (b.empty()) return {};
        std::vector<int> result;
        size_t i = 0, j = 0;
        while (i < a.size() && j < b.size()) {
            if (a[i] < b[j]) i++;
            else if (b[j] < a[i]) j++;
            else { result.push_back(a[i]); i++; j++; }
        }
        return result;
    }

    static std::string GetHeaderLine(const std::string& s, const std::string& key) {
        size_t p = s.find(key);
        if (p == std::string::npos) return "";
        p += key.size();
        size_t end = s.find('\n', p);
        std::string value = s.substr(p, end - p);
        if (!value.empty() && value.back() == '\r') value.pop_back();
        return value;
    }

    std::string ReadRecord(const DocInfo& info) const {
        std::vector<std::string> candidates;
        if (!info.raw_file.empty()) {
            candidates.push_back(data_dir_ + "/" + info.raw_file);
            candidates.push_back(info.raw_file);
        } else {
            candidates = raw_files_;
        }

        for (const auto& raw_file : candidates) {
            std::ifstream ifs(raw_file, std::ios::binary);
            if (!ifs) continue;

            ifs.seekg(info.offset);
            const long length = info.length > 0 ? info.length : 102400;
            std::string record(static_cast<size_t>(length), '\0');
            ifs.read(record.data(), record.size());
            record.resize(static_cast<size_t>(ifs.gcount()));
            return record;
        }
        return "";
    }

    static std::string ExtractHttpBody(const std::string& record) {
        // Find Tianwang metadata / HTTP response boundary.
        size_t meta_end = record.find("\n\n");
        size_t meta_skip = 2;
        if (meta_end == std::string::npos) {
            meta_end = record.find("\r\n\r\n");
            meta_skip = 4;
        }
        if (meta_end == std::string::npos) return record;

        size_t http_start = meta_end + meta_skip;

        // Find HTTP header / body boundary.  Standard is \r\n\r\n but some
        // servers (e.g. certain Apache configs) emit \r\n\n instead.
        // Pick the earliest valid separator so we never cut into the body.
        size_t header_end = std::string::npos;
        size_t header_skip = 0;

        auto try_sep = [&](const std::string& sep, size_t skip) {
            size_t pos = record.find(sep, http_start);
            if (pos != std::string::npos && (header_end == std::string::npos || pos < header_end)) {
                header_end = pos;
                header_skip = skip;
            }
        };
        try_sep("\r\n\r\n", 4);
        try_sep("\r\n\n",   3);
        try_sep("\n\n",     2);

        if (header_end == std::string::npos) return record.substr(http_start);
        return record.substr(header_end + header_skip);
    }

    static bool ResultShowsQueryHit(const SearchResult& result,
                                    const std::vector<std::string>& required_terms) {
        const std::string visible = result.title + " " + result.snippet;
        for (const auto& term : required_terms) {
            if (visible.find(term) != std::string::npos) return true;
        }
        return false;
    }

    SearchResult GetResult(int doc_id, const std::vector<std::string>& terms) {
        SearchResult sr;

        // Look up source file and offset in Doc.idx.
        const DocInfo* info = nullptr;
        for (const auto& di : doc_infos_) {
            if (di.doc_id == doc_id) {
                info = &di;
                break;
            }
        }

        if (info && info->offset >= 0) {
            std::string record = ReadRecord(*info);
            if (!record.empty()) {
                std::string url = GetHeaderLine(record, "url: ");
                std::string content = ExtractHttpBody(record);

                sr.url = url;
                sr.title = ExtractTitle(content);
                sr.snippet = GenerateSnippet(content, terms);
                sr.size = static_cast<long>(content.size());
            }
        }

        if (sr.url.empty()) {
            sr.url = "（文档 " + std::to_string(doc_id) + "）";
            sr.title = "（未知）";
            sr.snippet = "";
        }

        return sr;
    }

    std::string ExtractTitle(const std::string& html) {
        // Try <title>...</title> (case-insensitive)
        auto find_tag = [](const std::string& s, const std::string& tag) -> size_t {
            // Brute-force case-insensitive search for the tag
            for (size_t i = 0; i + tag.size() <= s.size(); i++) {
                if (s[i] != '<') continue;
                bool match = true;
                for (size_t j = 0; j < tag.size() && i + j < s.size(); j++) {
                    char c1 = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i + j])));
                    char c2 = static_cast<char>(std::tolower(static_cast<unsigned char>(tag[j])));
                    if (c1 != c2) { match = false; break; }
                }
                if (match) return i;
            }
            return std::string::npos;
        };

        auto strip_title = [](const std::string& html, size_t ts) -> std::string {
            ts = html.find('>', ts);
            if (ts == std::string::npos) return "";

            ts++;
            // Find closing tag (case-insensitive)
            size_t te = std::string::npos;
            for (size_t i = ts; i + 8 <= html.size(); i++) {
                if (html[i] != '<') continue;
                std::string candidate = html.substr(i, 8);
                for (auto& c : candidate)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (candidate == "</title>") { te = i; break; }
                if (candidate.size() > 7 &&
                    candidate.substr(0, 7) == "</title") { te = i; break; }
            }

            if (te != std::string::npos) {
                std::string title = html.substr(ts, te - ts);
                std::string clean = StripHtml(title);
                if (!clean.empty()) return clean;
            }
            return "";
        };

        std::string result = strip_title(html, find_tag(html, "<title"));
        if (!result.empty()) return result;

        // Fallback 1: <h1> heading
        size_t h1 = html.find("<h1");
        if (h1 == std::string::npos) h1 = html.find("<H1");
        if (h1 != std::string::npos) {
            h1 = html.find('>', h1);
            if (h1 != std::string::npos) {
                h1++;
                size_t h1e = html.find("</h1>", h1);
                if (h1e == std::string::npos) h1e = html.find("</H1>", h1);
                if (h1e != std::string::npos) {
                    std::string h = StripHtml(html.substr(h1, h1e - h1));
                    if (!h.empty()) return h;
                }
            }
        }

        // Fallback 2: first meaningful text (skip scripts, styles, comments)
        std::string plain = HtmlToPlainText(html);
        // Take first 80 chars after trimming
        size_t pos = 0;
        while (pos < plain.size() && (plain[pos] == ' ' || plain[pos] == '\n' || plain[pos] == '\r' || plain[pos] == '\t'))
            pos++;
        if (pos < plain.size()) {
            size_t end = std::min(pos + 80, plain.size());
            return plain.substr(pos, end - pos);
        }

        return "（无标题）";
    }

    // Remove HTML tags and entities, return clean text
    static std::string StripHtml(const std::string& input) {
        std::string result;
        bool in_tag = false;
        for (size_t i = 0; i < input.size(); i++) {
            if (input[i] == '<') {
                in_tag = true;
                continue;
            }
            if (in_tag) {
                if (input[i] == '>') in_tag = false;
                continue;
            }
            // Decode common HTML entities
            if (input[i] == '&') {
                if (input.compare(i, 5, "&amp;") == 0) { result += '&'; i += 4; continue; }
                if (input.compare(i, 4, "&lt;") == 0)  { result += '<'; i += 3; continue; }
                if (input.compare(i, 4, "&gt;") == 0)  { result += '>'; i += 3; continue; }
                if (input.compare(i, 6, "&quot;") == 0) { result += '"'; i += 5; continue; }
                if (input.compare(i, 6, "&nbsp;") == 0) { result += ' '; i += 5; continue; }
            }
            result += input[i];
        }
        // Trim
        size_t s = result.find_first_not_of(" \t\r\n");
        if (s == std::string::npos) return "";
        size_t e = result.find_last_not_of(" \t\r\n");
        return result.substr(s, e - s + 1);
    }

    std::string GenerateSnippet(const std::string& html, const std::vector<std::string>& terms) {
        std::string clean = HtmlToPlainText(html);
        if (clean.empty()) return "";

        // Collapse common breadcrumb / navigation separators into spaces.
        for (auto& c : clean) {
            if (c == '|') c = ' ';
        }
        // Remove » (U+00BB, UTF-8: C2 BB) and › (U+203A, UTF-8: E2 80 BA).
        for (size_t pos = 0; (pos = clean.find("\xc2\xbb", pos)) != std::string::npos; )
            clean.replace(pos, 2, " ");
        for (size_t pos = 0; (pos = clean.find("\xe2\x80\xba", pos)) != std::string::npos; )
            clean.replace(pos, 3, " ");
        // Collapse " --> " patterns (breadcrumbs, also HTML-comment-close artefacts).
        for (size_t pos = 0; (pos = clean.find("-->", pos)) != std::string::npos; )
            clean.replace(pos, 3, "  ");
        // Collapse whitespace
        {
            std::string tmp; tmp.reserve(clean.size());
            bool space = false;
            for (char c : clean) {
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                    if (!space) { tmp += ' '; space = true; }
                } else {
                    tmp += c; space = false;
                }
            }
            clean = std::move(tmp);
        }
        // Trim leading punctuation/whitespace
        size_t ls = 0;
        while (ls < clean.size() &&
               (clean[ls] == ' ' || clean[ls] == '-' || clean[ls] == '>' ||
                clean[ls] == '/' || clean[ls] == '.'))
            ls++;
        if (ls > 0) clean = clean.substr(ls);
        // Trim trailing whitespace
        while (!clean.empty() && clean.back() == ' ') clean.pop_back();

        if (clean.empty()) return "";

        std::vector<std::string> highlight_terms;
        for (const auto& term : terms) {
            if (!IsAsciiTerm(term) && Utf8CharCount(term) >= 2) {
                highlight_terms.push_back(term);
            } else if (IsAsciiTerm(term) && term.size() >= 2) {
                highlight_terms.push_back(term);
            }
        }
        std::sort(highlight_terms.begin(), highlight_terms.end(),
                  [](const auto& a, const auto& b) { return a.size() > b.size(); });

        size_t hit = std::string::npos;
        for (const auto& term : highlight_terms) {
            hit = clean.find(term);
            if (hit != std::string::npos) break;
        }

        size_t start = 0;
        if (hit != std::string::npos) {
            start = hit > 80 ? hit - 80 : 0;
            while (start > 0 && (static_cast<unsigned char>(clean[start]) & 0xC0) == 0x80) {
                start++;
            }
        }

        std::string snippet = clean.substr(start, 240);
        if (start > 0) snippet = "..." + snippet;
        if (start + 240 < clean.size()) snippet += "...";

        std::string out;
        for (size_t i = 0; i < snippet.size();) {
            bool matched = false;
            for (const auto& term : highlight_terms) {
                if (term.empty() || i + term.size() > snippet.size()) continue;
                if (snippet.compare(i, term.size(), term) == 0) {
                    out += "<mark>" + EscapeHtml(term) + "</mark>";
                    i += term.size();
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                int len = Utf8CharLen(static_cast<unsigned char>(snippet[i]));
                if (len < 1 || i + static_cast<size_t>(len) > snippet.size()) len = 1;
                out += EscapeHtml(snippet.substr(i, static_cast<size_t>(len)));
                i += static_cast<size_t>(len);
            }
        }

        return out;
    }
};

} // namespace tse
