#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "Document.h"
#include "Md5.h"
#include "Url.h"

using namespace std;

namespace {

constexpr int MAX_RECORD_PAYLOAD_BYTES = 16 * 1024 * 1024;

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

} // namespace

int main(int argc, char* argv[])
{
    vector<string> raw_files = DiscoverRawFiles(argc, argv);
    if (raw_files.empty()) {
        cerr << "Cannot find Tianwang.raw.* input files in current directory\n";
        cerr << "Usage: " << argv[0] << " [Tianwang.raw ...]\n";
        return -1;
    }

    ofstream ofsUrl("Url.idx", ios::in|ios::out|ios::trunc|ios::binary);
    if (!ofsUrl) {
        cerr << "Cannot open Url.idx for output\n";
        return -1;
    }

    ofstream ofsDoc("Doc.idx", ios::in|ios::out|ios::trunc|ios::binary);
    if (!ofsDoc) {
        cerr << "Cannot open Doc.idx for output\n";
        return -1;
    }

    ofstream ofsDocId2Url("DocId2Url.idx", ios::in|ios::out|ios::trunc|ios::binary);
    if (!ofsDocId2Url) {
        cerr << "Cannot open DocId2Url.idx for output\n";
        return -1;
    }

    int cnt = 0;
    CUrl iUrl;
    CDocument iDocument;
    CMD5 iMD5;

    for (const auto& raw_file : raw_files) {
        ifstream ifs(raw_file, ios::binary);
        if (!ifs) {
            cerr << "Cannot open " << raw_file << " for input\n";
            return -1;
        }

        string strLine;
        long nOffset = static_cast<long>(ifs.tellg());
        while (getline(ifs, strLine)) {
            if (strLine.empty() || strLine[0] == '#' || strLine[0] == '\n') {
                nOffset = static_cast<long>(ifs.tellg());
                continue;
            }

            if (!strncmp(strLine.c_str(), "version: 1.0", 12)) {
                if (!getline(ifs, strLine)) break;

                if (!strncmp(strLine.c_str(), "url: ", 5)) {
                    iUrl.m_sUrl = strLine.substr(5);
                    iMD5.GenerateMD5((unsigned char*)iUrl.m_sUrl.c_str(), iUrl.m_sUrl.size());
                    iUrl.m_sChecksum = iMD5.ToString();
                } else {
                    continue;
                }

                int payload_length = -1;
                bool found_next_record = false;
                streampos next_record_pos;
                while (true) {
                    const streampos line_pos = ifs.tellg();
                    if (!getline(ifs, strLine)) break;
                    if (!strncmp(strLine.c_str(), "version: 1.0", 12)) {
                        found_next_record = true;
                        next_record_pos = line_pos;
                        break;
                    }
                    if (!strncmp(strLine.c_str(), "length: ", 8)) {
                        if (sscanf(strLine.substr(8).c_str(), "%d", &payload_length) != 1) {
                            payload_length = -1;
                        }
                        break;
                    }
                }

                if (found_next_record) {
                    cerr << "Skipping record without a valid length in " << raw_file
                         << " at offset " << nOffset << "\n";
                    ifs.clear();
                    ifs.seekg(next_record_pos);
                    nOffset = static_cast<long>(next_record_pos);
                    continue;
                }

                if (payload_length < 0 || payload_length > MAX_RECORD_PAYLOAD_BYTES) {
                    cerr << "Invalid record length in " << raw_file
                         << " at offset " << nOffset << "\n";
                    return -1;
                }
                if (!getline(ifs, strLine)) break;

                const streampos payload_pos = ifs.tellg();
                ifs.seekg(0, ios::end);
                const streampos file_end = ifs.tellg();
                ifs.seekg(payload_pos);
                if (payload_pos == streampos(-1) || file_end == streampos(-1) ||
                    file_end < payload_pos ||
                    file_end - payload_pos < static_cast<streamoff>(payload_length)) {
                    cerr << "Truncated record in " << raw_file << " at offset " << nOffset << "\n";
                    return -1;
                }

                iDocument.m_nDocId = cnt;
                iDocument.m_nPos = nOffset;
                vector<char> content(static_cast<size_t>(payload_length) + 1, 0);
                ifs.read(content.data(), payload_length);
                if (ifs.gcount() != static_cast<streamsize>(payload_length)) {
                    cerr << "Truncated record in " << raw_file << " at offset " << nOffset << "\n";
                    return -1;
                }

                // The Tianwang length field covers only the HTTP payload, while
                // Doc.idx offsets point to the beginning of the metadata record.
                // Store the full span so consumers do not truncate the page tail.
                const long record_end = static_cast<long>(ifs.tellg());
                iDocument.m_nLength = record_end - nOffset;

                iMD5.GenerateMD5((unsigned char*)content.data(), payload_length);
                iDocument.m_sChecksum = iMD5.ToString();

                ofsUrl << iUrl.m_sChecksum;
                ofsUrl << "\t" << iDocument.m_nDocId << endl;

                ofsDoc << iDocument.m_nDocId;
                ofsDoc << "\t" << iDocument.m_nPos;
                ofsDoc << "\t" << iDocument.m_nLength;
                ofsDoc << "\t" << iDocument.m_sChecksum;
                ofsDoc << "\t" << raw_file << endl;

                ofsDocId2Url << iDocument.m_nDocId;
                ofsDocId2Url << "\t" << iUrl.m_sUrl << endl;

                cnt++;
            }

            nOffset = static_cast<long>(ifs.tellg());
        }
    }

    ofsDoc << cnt;
    ofsDoc << "\t" << -1;
    ofsDoc << "\t" << 0;
    ofsDoc << "\t" << "EOF";
    ofsDoc << "\t" << "" << endl;

    cout << "Indexed " << cnt << " documents from " << raw_files.size() << " raw files\n";
    return 0;
}
