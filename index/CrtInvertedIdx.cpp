// ./CrtInvertedIdx moon.fidx.sort > sun.iidx
#include <iostream>
#include <fstream>

using namespace std;

int main(int argc, char* argv[])
{
	if (argc < 2) {
		cerr << "Usage: " << argv[0] << " file.fidx.sort\n";
		return -1;
	}

	ifstream ifsImgInfo(argv[1]);
	if (!ifsImgInfo) {
		cerr << "Cannot open " << argv[1] << " for input\n";
		return -1;
	}

	string strLine,strDocNum,tmp1;
	while (getline(ifsImgInfo, strLine)) {
		string::size_type idx = strLine.find('\t');
		if (idx == string::npos || idx == 0 || idx + 1 >= strLine.size()) continue;

		string tmp = strLine.substr(0,idx);

		bool is_ascii = true;
		for (unsigned char ch : tmp) {
			if (ch >= 0x80) {
				is_ascii = false;
				break;
			}
		}
		// UTF-8 CJK 4-grams use at most 12 bytes. ASCII tokens are
		// intentionally allowed to be longer (URLs, identifiers, etc.).
		const size_t max_term_bytes = is_ascii ? 256 : 12;
		if (tmp.size() < 2 || tmp.size() > max_term_bytes) continue;

		if (tmp1.empty()) tmp1=tmp;

		if (tmp == tmp1) {
			strDocNum.push_back(' ');
			strDocNum.append(strLine, idx+1, string::npos);
		} else {
			cout << tmp1 << '\t' << strDocNum << '\n';
			tmp1 = tmp;
			strDocNum.clear();
			strDocNum.push_back(' ');
			strDocNum.append(strLine, idx+1, string::npos);
		}

		//if (cnt==100) break;
	}
	if (!tmp1.empty()) cout << tmp1 << '\t' << strDocNum << '\n';

	return 0;
}
