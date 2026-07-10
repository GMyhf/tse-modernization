//./ForwardDocIdx Tianwang.raw.2559638448.seg > moon.fdx
#include <iostream>
#include <fstream>

using namespace std;

const string SEPARATOR("/  ");          // delimiter between words

int main(int argc, char* argv[])
{
	if (argc < 2) {
		cerr << "Usage: " << argv[0] << " file.seg [file.seg ...]\n";
		return -1;
	}

	string strLine,strDocNum;
	for (int i = 1; i < argc; i++) {
		ifstream ifsImgInfo(argv[i]);
		if (!ifsImgInfo) {
			cerr << "Cannot open " << argv[i] << " for input\n";
			return -1;
		}

		int cnt = 0;
		while (getline(ifsImgInfo, strLine)) {
			cnt++;
			if (cnt%2 == 1){
				strDocNum = strLine;
				continue;
			}
			if (strLine.empty() || strLine[0]=='#' || strLine[0]=='\n'){
				continue;
			}

			string::size_type begin = 0;
			string::size_type idx;
			while ( (idx = strLine.find(SEPARATOR, begin)) != string::npos ) {
				cout.write(strLine.data() + begin,
					static_cast<streamsize>(idx - begin));
				cout << '\t' << strDocNum << '\n';
				begin = idx + SEPARATOR.size();
			}

			//if (cnt==100) break;
		}
	}

	return 0;
}
