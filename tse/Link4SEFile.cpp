#include "Link4SEFile.h"

extern map<string,string> mapCacheHostLookup;
extern vector<string> vsParsedLinks;
extern pthread_mutex_t mutexCacheHost;

CLink4SEFile::CLink4SEFile()
{
}

CLink4SEFile::CLink4SEFile(string str) : CFileEngine(str)
{
}

CLink4SEFile::~CLink4SEFile()
{
	m_ofsFile.close();
}

bool CLink4SEFile::Write(void * arg)
{
	if (!arg || !m_ofsFile) return false;

	if (vsParsedLinks.size()==0) return false;

	file_arg *pFile = (file_arg *)arg;

	CUrl *iUrl = pFile->pUrl;
	CPage *iPage = pFile->pPage;

	char strDownloadTime[128];
	time_t tDate;

	memset(strDownloadTime, 0, 128);
	time(&tDate);
	struct tm utcTime;
	gmtime_r(&tDate, &utcTime);
	strftime(strDownloadTime, 128, "%a, %d %b %Y %H:%M:%S GMT", &utcTime);

	string links;
	vector<string>::iterator it;
	for (it=vsParsedLinks.begin(); it!=vsParsedLinks.end(); ++it)
	{
		links = links + *it + "\n";
	}

	m_ofsFile << "version: 1.0\n";
	m_ofsFile << "url: " << iPage->m_sUrl;
	if (iPage->m_sUrl != iUrl->m_sUrl) {
		m_ofsFile << "\norigin: " << iUrl->m_sUrl;
	}

	m_ofsFile << "\ndate: " << strDownloadTime;
	CUrl effectiveUrl;
	const string effectiveHost = effectiveUrl.ParseUrlEx(iPage->m_sUrl)
		? effectiveUrl.m_sHost : iUrl->m_sHost;
	string cachedIp;
	pthread_mutex_lock(&mutexCacheHost);
	map<string,string>::const_iterator cached = mapCacheHostLookup.find(effectiveHost);
	if (cached != mapCacheHostLookup.end()) cachedIp = cached->second;
	pthread_mutex_unlock(&mutexCacheHost);
	m_ofsFile << "\nip: " << (cachedIp.empty() ? effectiveHost : cachedIp);

	m_ofsFile << "\noutdegree: " << vsParsedLinks.size();
	m_ofsFile << "\nlength: " << links.size() + iPage->m_nLenHeader + 1 
		<< "\n\n" << iPage->m_sHeader << "\n";

	m_ofsFile << links;
	m_ofsFile << endl;

	return true;
}
