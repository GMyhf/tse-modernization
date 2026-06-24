#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "Document.h"
#include "Md5.h"
#include "StrFun.h"
#include "Url.h"

using namespace std;

const unsigned int HEADER_BUF_SIZE = 1024;
const size_t MAX_SEGMENT_BYTES = 4 * 1024;
const string SEPARATOR("/  ");

namespace {

struct DocEntry {
    int doc_id = -1;
    long pos = -1;
    int length = 0;
    string checksum;
    string raw_file;
};

vector<string> DiscoverRawFiles(int argc, char* argv[]) {
    vector<string> files;
    for (int i = 1; i < argc; i++) {
        files.emplace_back(argv[i]);
    }

    if (!files.empty()) return files;

    for (const auto& entry : filesystem::directory_iterator(filesystem::current_path())) {
        if (!entry.is_regular_file()) continue;
        const string name = entry.path().filename().string();
        if (name.rfind("Tianwang.raw.", 0) == 0 || name == "Tianwang.raw") {
            files.push_back(name);
        }
    }

    sort(files.begin(), files.end());
    return files;
}

vector<DocEntry> LoadDocIndex() {
    ifstream ifsDoc("Doc.idx");
    if (!ifsDoc) {
        cerr << "Cannot open Doc.idx for input\n";
        return {};
    }

    vector<DocEntry> docs;
    string line;
    while (getline(ifsDoc, line)) {
        if (line.empty()) continue;

        istringstream iss(line);
        DocEntry doc;
        iss >> doc.doc_id >> doc.pos >> doc.length >> doc.checksum;
        getline(iss, doc.raw_file);
        size_t first = doc.raw_file.find_first_not_of(" \t");
        if (first != string::npos) doc.raw_file = doc.raw_file.substr(first);
        else doc.raw_file.clear();

        if (doc.doc_id < 0 || doc.pos < 0 || doc.checksum == "EOF") continue;
        docs.push_back(doc);
    }

    return docs;
}

int Utf8CharLen(unsigned char byte) {
    if (byte < 0x80) return 1;
    if (byte < 0xC0) return 1;
    if (byte < 0xE0) return 2;
    if (byte < 0xF0) return 3;
    if (byte < 0xF8) return 4;
    return 1;
}

bool IsAsciiWordChar(unsigned char ch) {
    return std::isalnum(ch) || ch == '_' || ch == '-';
}

void AppendTerm(string& out, const string& term) {
    if (!term.empty()) out += term + SEPARATOR;
}

void AppendCjkNgrams(string& out, const vector<string>& chars) {
    const size_t max_ngram = 4;
    for (size_t i = 0; i < chars.size(); i++) {
        string term;
        for (size_t n = 1; n <= max_ngram && i + n <= chars.size(); n++) {
            term += chars[i + n - 1];
            AppendTerm(out, term);
        }
    }
}

string FastSegmentText(const string& text) {
    string out;
    string ascii;
    vector<string> cjk_chars;

    auto flush_ascii = [&]() {
        if (!ascii.empty()) {
            transform(ascii.begin(), ascii.end(), ascii.begin(),
                      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            AppendTerm(out, ascii);
            ascii.clear();
        }
    };

    auto flush_cjk = [&]() {
        if (!cjk_chars.empty()) {
            AppendCjkNgrams(out, cjk_chars);
            cjk_chars.clear();
        }
    };

    for (size_t i = 0; i < text.size();) {
        unsigned char ch = static_cast<unsigned char>(text[i]);
        if (ch < 0x80) {
            flush_cjk();
            if (IsAsciiWordChar(ch)) {
                ascii += static_cast<char>(ch);
            } else {
                flush_ascii();
            }
            i++;
            continue;
        }

        flush_ascii();
        int len = Utf8CharLen(ch);
        if (len < 1 || i + static_cast<size_t>(len) > text.size()) len = 1;
        cjk_chars.push_back(text.substr(i, static_cast<size_t>(len)));
        i += static_cast<size_t>(len);
    }

    flush_ascii();
    flush_cjk();
    return out;
}

} // namespace

int main(int argc, char* argv[])
{
    CDocument iDocument;

    const vector<string> requested_files = DiscoverRawFiles(argc, argv);
    if (requested_files.empty()) {
        cerr << "Cannot find Tianwang.raw.* input files in current directory\n";
        cerr << "Usage: " << argv[0] << " [Tianwang.raw ...]\n";
        return -1;
    }

    set<string> requested(requested_files.begin(), requested_files.end());
    vector<DocEntry> docs = LoadDocIndex();
    if (docs.empty()) return -1;

    map<string, ofstream> outputs;
    map<string, ifstream> inputs;
    map<string, int> segmented_counts;

    for (const auto& raw_file : requested_files) {
        inputs.emplace(piecewise_construct,
                       forward_as_tuple(raw_file),
                       forward_as_tuple(raw_file, ios::binary));
        if (!inputs[raw_file]) {
            cerr << "Cannot open " << raw_file << " for input\n";
            return -1;
        }

        outputs.emplace(piecewise_construct,
                        forward_as_tuple(raw_file),
                        forward_as_tuple(raw_file + ".seg", ios::in|ios::out|ios::trunc|ios::binary));
        if (!outputs[raw_file]) {
            cerr << "Cannot open " << raw_file << ".seg for output\n";
            return -1;
        }
        segmented_counts[raw_file] = 0;
    }

    for (const auto& doc : docs) {
        string raw_file = doc.raw_file;
        if (raw_file.empty()) {
            if (requested_files.size() != 1) continue;
            raw_file = requested_files.front();
        }
        if (!requested.count(raw_file)) continue;

        ifstream& ifs = inputs[raw_file];
        ofstream& fout = outputs[raw_file];

        int length = doc.length;
        if (length <= 0) continue;

        vector<char> content(length + 1, 0);
        ifs.clear();
        ifs.seekg(doc.pos);
        ifs.read(content.data(), length);
        if (ifs.gcount() <= 0) continue;

        string record(content.data(), static_cast<size_t>(ifs.gcount()));
        if (record.find("Content-Type: text/html") == string::npos &&
            record.find("Content-Type: text/plain") == string::npos &&
            record.find("content-type: text/html") == string::npos &&
            record.find("content-type: text/plain") == string::npos &&
            record.find("Content-type: text/html") == string::npos &&
            record.find("Content-type: text/plain") == string::npos) {
            continue;
        }

        char *s = content.data();

        int bytesRead = 0, newlines = 0;
        while (newlines != 2 && bytesRead != static_cast<int>(HEADER_BUF_SIZE) - 1 && *s) {
            if (*s == '\n')
                newlines++;
            else if (*s != '\r')
                newlines = 0;
            s++;
            bytesRead++;
        }
        if (bytesRead == static_cast<int>(HEADER_BUF_SIZE) - 1) continue;

        bytesRead = 0;
        newlines = 0;
        while (newlines != 2 && bytesRead != static_cast<int>(HEADER_BUF_SIZE) - 1 && *s) {
            if (*s == '\n')
                newlines++;
            else if (*s != '\r')
                newlines = 0;
            s++;
            bytesRead++;
        }
        if (bytesRead == static_cast<int>(HEADER_BUF_SIZE) - 1) continue;

        iDocument.RemoveTags(s);
        string strLine = s;
        if (strLine.size() > MAX_SEGMENT_BYTES) {
            strLine.resize(MAX_SEGMENT_BYTES);
        }

        CStrFun::ReplaceStr(strLine, "&nbsp;", " ");
        CStrFun::EmptyStr(strLine);

        strLine = FastSegmentText(strLine);
        fout << doc.doc_id << endl << strLine << endl;
        segmented_counts[raw_file]++;
    }

    int total = 0;
    for (const auto& [raw_file, count] : segmented_counts) {
        cout << "Segmented " << count << " documents from " << raw_file << endl;
        total += count;
    }
    cout << "Segmented " << total << " documents total\n";
    return 0;
}
