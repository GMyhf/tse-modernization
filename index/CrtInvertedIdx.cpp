// ./CrtInvertedIdx moon.fidx.sort > sun.iidx
#include <iostream>
#include <fstream>

using namespace std;

int main(int argc, char* argv[])
{
	ifstream ifsImgInfo(argv[1]);
	if (!ifsImgInfo) {
		cerr << "Cannot open " << argv[1] << " for input\n";
		return -1;
	}

	string strLine,strDocNum,tmp1="";
	while (getline(ifsImgInfo, strLine)) {
		string::size_type idx;
		string tmp;


		idx = strLine.find("\t");
		tmp = strLine.substr(0,idx);

		// UTF-8 CJK: 4-char n-gram = up to 12 bytes (was 8 for GB2312)
		if (tmp.size()<2 || tmp.size() > 12) continue;

		if (tmp1.empty()) tmp1=tmp;

		if (tmp == tmp1) {
			strDocNum = strDocNum + " " + strLine.substr(idx+1);
		} else {
			if ( strDocNum.empty() )
				strDocNum = strDocNum + " " + strLine.substr(idx+1);

			cout << tmp1 << "\t" << strDocNum << endl;
			tmp1 = tmp;
			strDocNum.clear();
			strDocNum = strDocNum + " " + strLine.substr(idx+1);
		}

		//if (cnt==100) break;
	}
	cout << tmp1 << "\t" << strDocNum << endl;

	return 0;
}
