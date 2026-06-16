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

                while (getline(ifs, strLine)) {
                    if (!strncmp(strLine.c_str(), "length: ", 8)) {
                        sscanf(strLine.substr(8).c_str(), "%d", &(iDocument.m_nLength));
                        break;
                    }
                }

                getline(ifs, strLine);

                iDocument.m_nDocId = cnt;
                iDocument.m_nPos = nOffset;
                vector<char> content(iDocument.m_nLength + 1, 0);
                ifs.read(content.data(), iDocument.m_nLength);
                iMD5.GenerateMD5((unsigned char*)content.data(), iDocument.m_nLength);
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
