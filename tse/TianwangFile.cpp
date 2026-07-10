#include "TianwangFile.h"

extern map<string,string> mapCacheHostLookup;
extern pthread_mutex_t mutexCacheHost;

CTianwangFile::CTianwangFile()
{
}

CTianwangFile::CTianwangFile(string str) : CFileEngine(str)
{
}

CTianwangFile::~CTianwangFile()
{
	m_ofsFile.close();
}

bool CTianwangFile::Write(void * arg)
{
	if( !arg || !m_ofsFile ){
		return false;
	}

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

	m_ofsFile << "\nlength: " << iPage->m_nLenContent + iPage->m_nLenHeader + 1 
		<< "\n\n" << iPage->m_sHeader << "\n";

	m_ofsFile.write( iPage->m_sContent.c_str(), iPage->m_nLenContent );
	m_ofsFile << endl;

	return true;
}
