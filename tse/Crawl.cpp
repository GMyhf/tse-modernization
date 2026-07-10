#include "Crawl.h"
#include "Url.h"
#include "Md5.h"

#include <list.h>
#include <hlink.h>
#include <uri.h>

extern pthread_mutex_t mymutex;
extern map<string,string> mapCacheHostLookup;
extern pthread_mutex_t mutexCacheHost;
extern vector<string> vsUnreachHost;
extern char **ParseRobot( char *data, char len);

set<string> setVisitedUrlMD5;
set<string> setVisitedPageMD5;
set<string> setUnvisitedUrlMD5;

set<string> setUnreachHostMD5;

multimap<string, string, less<string> > replicas;


pthread_mutex_t mutexCollection = PTHREAD_MUTEX_INITIALIZER;	// unvisited urls
pthread_mutex_t mutexUnreachHost = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexUnvisitedUrlMD5 = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexVisitedUrlMD5 = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexVisitedPageMD5 = PTHREAD_MUTEX_INITIALIZER;

pthread_mutex_t mutexDetect = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexLink4SEFile = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexLink4HistoryFile = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexIsamFile = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexVisitedUrlFile = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexUnreachHostFile = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t mutexReplicas = PTHREAD_MUTEX_INITIALIZER;
//pthread_mutex_t mutexMemory = PTHREAD_MUTEX_INITIALIZER;

map<unsigned long,unsigned long> mapIpBlock;
bool b_fOver;
unsigned int activeFetches = 0;  // protected by mutexCollection
volatile sig_atomic_t g_crawl_shutdown = 0;
//multimap<string,string, less<string> > mmapUrls;
multimap<string,string > mmapUrls;

namespace {

string NormalizeRedirectPath(const string& pathAndQuery)
{
	const string::size_type queryStart = pathAndQuery.find('?');
	string input = pathAndQuery.substr(0, queryStart);
	const string query = queryStart == string::npos ? "" : pathAndQuery.substr(queryStart);
	string output;
	auto removeLastSegment = [&output] {
		const string::size_type slash = output.rfind('/');
		if (slash == string::npos) output.clear();
		else output.erase(slash);
	};

	while (!input.empty()) {
		if (input.rfind("../", 0) == 0) {
			input.erase(0, 3);
		} else if (input.rfind("./", 0) == 0) {
			input.erase(0, 2);
		} else if (input.rfind("/./", 0) == 0) {
			input.replace(0, 3, "/");
		} else if (input == "/.") {
			input = "/";
		} else if (input.rfind("/../", 0) == 0) {
			input.replace(0, 4, "/");
			removeLastSegment();
		} else if (input == "/..") {
			input = "/";
			removeLastSegment();
		} else if (input == "." || input == "..") {
			input.clear();
		} else {
			const string::size_type nextSlash = input.front() == '/'
				? input.find('/', 1) : input.find('/');
			if (nextSlash == string::npos) {
				output += input;
				input.clear();
			} else {
				output += input.substr(0, nextSlash);
				input.erase(0, nextSlash);
			}
		}
	}

	if (output.empty()) output = "/";
	return output + query;
}

bool ResolveRedirectUrl(const string& baseUrl, const string& location, string& resolved)
{
	if (location.empty() || location.size() > URL_LEN) return false;
	if (CStrFun::FindCase(location, "http://") == 0 ||
		CStrFun::FindCase(location, "https://") == 0) {
		resolved = location;
	} else {
		CUrl base;
		if (!base.ParseUrlEx(baseUrl)) return false;
		const string scheme = base.m_eScheme == SCHEME_HTTPS ? "https" : "http";
		string authority = base.m_sHost;
		const bool nonDefaultPort =
			(base.m_eScheme == SCHEME_HTTPS && base.m_nPort != DEFAULT_HTTPS_PORT) ||
			(base.m_eScheme == SCHEME_HTTP && base.m_nPort != DEFAULT_HTTP_PORT);
		if (nonDefaultPort) authority += ":" + CStrFun::itos(base.m_nPort);

		if (location.front() == '#') {
			resolved = base.m_sUrl;
		} else if (location.rfind("//", 0) == 0) {
			resolved = scheme + ":" + location;
		} else if (location.front() == '/') {
			resolved = scheme + "://" + authority + location;
		} else {
			string path = base.m_sPath;
			const string::size_type query = path.find('?');
			if (query != string::npos) path.resize(query);
			if (location.front() == '?') {
				resolved = scheme + "://" + authority + path + location;
			} else {
				const string::size_type slash = path.rfind('/');
				const string directory = slash == string::npos ? "/" : path.substr(0, slash + 1);
				resolved = scheme + "://" + authority + directory + location;
			}
		}
	}

	CUrl parsed;
	if (!parsed.ParseUrlEx(resolved)) return false;

	const string scheme = parsed.m_eScheme == SCHEME_HTTPS ? "https" : "http";
	string authority = parsed.m_sHost;
	const bool nonDefaultPort =
		(parsed.m_eScheme == SCHEME_HTTPS && parsed.m_nPort != DEFAULT_HTTPS_PORT) ||
		(parsed.m_eScheme == SCHEME_HTTP && parsed.m_nPort != DEFAULT_HTTP_PORT);
	if (nonDefaultPort) authority += ":" + CStrFun::itos(parsed.m_nPort);
	resolved = scheme + "://" + authority + NormalizeRedirectPath(parsed.m_sPath);
	if (resolved.size() > URL_LEN) return false;

	CUrl canonical;
	if (!canonical.ParseUrlEx(resolved)) return false;
	resolved = canonical.m_sUrl;
	return true;
}

void RewriteDecodedResponseHeaders(CPage& page)
{
	string rewritten;
	size_t start = 0;
	while (start < page.m_sHeader.size()) {
		size_t end = page.m_sHeader.find('\n', start);
		if (end == string::npos) end = page.m_sHeader.size();
		string line = page.m_sHeader.substr(start, end - start);
		if (!line.empty() && line.back() == '\r') line.pop_back();

		bool omit = false;
		const size_t colon = line.find(':');
		if (colon != string::npos) {
			string field = line.substr(0, colon);
			CStrFun::Str2Lower(field, field.size());
			omit = field == "content-encoding" || field == "content-length" ||
				field == "transfer-encoding";
		}
		if (!omit && !line.empty()) rewritten += line + "\r\n";
		if (end == page.m_sHeader.size()) break;
		start = end + 1;
	}
	rewritten += "Content-Length: " + CStrFun::itos(page.m_nLenContent) + "\r\n";
	page.m_sHeader.swap(rewritten);
	page.m_nLenHeader = static_cast<int>(page.m_sHeader.size());
	page.m_sContentEncoding.clear();
}

} // namespace

typedef map<unsigned long,unsigned long>::value_type valTypeIpBlock;
typedef map<string,string>::value_type mvalType;

void
SaveReplicas(const char* filename);

struct package
{
	CCrawl *crawl;
	CPage *page;
};

vector<string> vsParsedLinks;

int onfind(const char *elem, const char *attr, struct uri *uri, void *arg)
{
	struct package *p=(struct package*)arg;
	char buff[URL_LEN+1];
	
//	if (uri_recombine(uri, buff, URL_LEN+1, C_URI) >= 0)
	if (uri_recombine(uri, buff, URL_LEN+1, C_SCHEME| C_AUTHORITY| C_PATH| C_QUERY ) >= 0)

	{
		vsParsedLinks.push_back(buff);
		if( !p->page->IsFilterLink(buff) )
		{
			// accept "a,link,frame,iframe,img,area"

			if (strcasecmp(elem, "img") == 0)
			{
				pthread_mutex_lock(&mutexLink4HistoryFile);
				if( p->crawl->m_ofsLink4HistoryFile ){
					p->crawl->m_ofsLink4HistoryFile << buff << endl;
				}
				pthread_mutex_unlock(&mutexLink4HistoryFile);

			} else {
				p->crawl->AddUrl( buff );
			}
/*
			else if (strcasecmp(elem, "img") == 0)
			{
				pthread_mutex_lock(&mutexLink4HistoryFile);
				if( p->crawl->m_ofsLink4HistoryFile ){
					p->crawl->m_ofsLink4HistoryFile << p->page->m_sUrl << endl;;
				}
				pthread_mutex_unlock(&mutexLink4HistoryFile);
			}
*/
		}
	}

	uri_destroy(uri);
	free(uri);
	return 1;
}

/***********************************************************************
 * Function name: start
 * Input argv:
 * 	-- arg: the CCrawl handle
 * Output argv:
 * 	--
 * Return:
***********************************************************************/
void* start(void *arg)
{
	return ( (CCrawl*)arg )->fetch(arg);
}

/*****************************************************************
 * Function name: SaveUnvisitedUrl
 * Input argv:
 *      --
 * Output argv:
 *      --
 * Return:
 * Function Description: Save teh Unvisited Url
 * Version: 1.0
 * Be careful:
 ****************************************************************/
void SaveUnvisitedUrl()
{
	ofstream ofsUnvisitedUrl;
	ofsUnvisitedUrl.open(UNVISITED_FILE.c_str(), ios::in|ios::out|ios::trunc|ios::binary);
        if (!ofsUnvisitedUrl) {
		cerr << "cannot open " << UNVISITED_FILE << "for output" << endl;
		exit (-1);
	}

	multimap<string,string>::iterator it = mmapUrls.begin();
	for (; it!=mmapUrls.end(); it++) {
		ofsUnvisitedUrl << ((*it).second).c_str() << "\n";
	}

	ofsUnvisitedUrl << endl;
	ofsUnvisitedUrl.close();

}

/***********************************************************************
 * Function name: fetch
 * Input argv:
 * 	-- arg: the CCrawl handle
 * Output argv:
 * 	--
 * Return:
***********************************************************************/
void* CCrawl::fetch(void *arg)
{
	string strUrl;

	int	nGSock = -1;
	string	strGEndpoint;

	// create a Tianwang file for output the raw page data
	string ofsName = DATA_TIANWANG_FILE + "." + CStrFun::itos((long long)(uintptr_t)pthread_self());
	CTianwangFile tianwangFile(ofsName);

	// create a Link4SE file for output the raw link data
	ofsName = DATA_LINK4SE_FILE + "." + CStrFun::itos((long long)(uintptr_t)pthread_self());
	CLink4SEFile link4SEFile(ofsName);

	for(;;){
		bool haveUrl = false;
		bool shouldStop = false;

		pthread_mutex_lock(&mutexCollection);
		int cnt = static_cast<int>(mmapUrls.size());
		if (g_crawl_shutdown) {
			shouldStop = true;
		} else if(cnt > 0){
			cout << "collection has: " << cnt << " unvisited urls" << endl;
			multimap<string,string>::iterator it=mmapUrls.begin();
			strUrl = (*it).second;
			mmapUrls.erase(it);
			haveUrl = true;
			activeFetches++;
		} else {
			shouldStop = b_fOver && activeFetches == 0;
		}
		pthread_mutex_unlock(&mutexCollection);

		if (shouldStop) break;

		if (!haveUrl) {
			usleep(1000);
			continue;
		}

		// parse URL
		CUrl iUrl;
		if( iUrl.ParseUrlEx(strUrl) == false ){
			cout << "ParseUrlEx error in fetch(): " << strUrl << endl;
			pthread_mutex_lock(&mutexCollection);
			activeFetches--;
			pthread_mutex_unlock(&mutexCollection);
			continue;
		}

		const string endpoint = CStrFun::itos(static_cast<int>(iUrl.m_eScheme)) +
			":" + iUrl.m_sHost + ":" + CStrFun::itos(iUrl.m_nPort);
		if( strGEndpoint != endpoint ){
			if (nGSock >= 0) close(nGSock);
			nGSock = -1;
			strGEndpoint = endpoint;
		}

		(( CCrawl* )arg)->DownloadFile(&tianwangFile,&link4SEFile,iUrl,nGSock);
		pthread_mutex_lock(&mutexCollection);
		activeFetches--;
		pthread_mutex_unlock(&mutexCollection);
	}

	if (nGSock >= 0) close(nGSock);
	tianwangFile.Close();
	link4SEFile.Close();
	return nullptr;
}

/***********************************************************************
 * Function name: DownloadFile
 * Input argv:
 * 	-- pTianwang: the CCrawl handle
 * 	-- pLink4SE: the CCrawl handle
 * 	-- iUrl: the URL for crawling
 * 	-- nGSock: the previous global socket
 * Output argv:
 * 	--
 * Return:
***********************************************************************/
void CCrawl::DownloadFile(CTianwangFile *pTianwangFile,
	CLink4SEFile *pLink4SEFile, CUrl iUrl, int& nGSock)
{
	char	*downloaded_file = NULL,
		*fileHead = NULL,
		*location = NULL;
	int file_length = 0;
	string strUrlLocation = "";
	string currentUrl = iUrl.m_sUrl;
	int nSock = nGSock;

	cout << "1. pid=" << pthread_self() << " sock = " << nGSock << endl;

	CHttp http;
	file_length = http.Fetch(iUrl.m_sUrl, &downloaded_file, &fileHead, &location, &nSock);

	#ifdef DEBUG	// just download
		cout << "######file length: ######" << file_length << endl;
		cout << "######head: ######" << fileHead << endl;
	#endif

	int nCount = 0;
	while( file_length == -300 ){ // moved to an another place
		if (!location || strlen(location) > URL_LEN || nCount == 3 || *location == '\0') {
			if( location )
			{
				//pthread_mutex_lock(&mutexMemory); 
				free( location ); location = NULL;
				//pthread_mutex_unlock(&mutexMemory);
			}
			file_length = -1;
			break;
		}

		const string redirectLocation = location;
		if(location)
		{
			//pthread_mutex_lock(&mutexMemory);
			free(location); location = NULL;
			//pthread_mutex_unlock(&mutexMemory);
		}

		if (!ResolveRedirectUrl(currentUrl, redirectLocation, strUrlLocation)) {
			file_length = -1;
			break;
		}
		if (strUrlLocation == currentUrl) {
			file_length = -1;
			break;
		}

		CPage iPage;
		if( iPage.IsFilterLink(strUrlLocation) ){
			file_length = -1;
			break;
		}

		cout << "2. pid=" << pthread_self() << " sock = " << nGSock << endl;
		currentUrl = strUrlLocation;
		file_length = http.Fetch(currentUrl, &downloaded_file, &fileHead, &location, &nSock);
		nCount++;
	}
	CUrl effectiveUrl;
	if (!effectiveUrl.ParseUrlEx(currentUrl)) effectiveUrl = iUrl;

	if (currentUrl != iUrl.m_sUrl && nSock >= 0) {
		close(nSock);
		nSock = -1;
	}
	nGSock = nSock;

	if(file_length == -1){ // unreachable, skipped.
		cout << "!-: " << currentUrl << endl;
		//pthread_mutex_lock(&mutexMemory);
		if (fileHead)
		{
			free(fileHead); fileHead=NULL;
		}
		if (downloaded_file)
		{
			free(downloaded_file); downloaded_file=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);

		cout << "-unreach host: " << effectiveUrl.m_sHost << endl;;
		return;
	}

	if(file_length == -2){ // out of ip block .
		//pthread_mutex_lock(&mutexMemory);
		if (fileHead)
		{
			free(fileHead); fileHead=NULL;
		}
		if (downloaded_file)
		{
			free(downloaded_file); downloaded_file=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);

		// save unreach host
		        SaveUnreachHost(effectiveUrl.m_sHost);

		cout << "-out of block host: " << effectiveUrl.m_sHost << endl;;
		return;
	}

	if(file_length == -3) { // invalid host or ip
		//pthread_mutex_lock(&mutexMemory);
		if (fileHead)
		{
			free(fileHead); fileHead=NULL;
		}
		if (downloaded_file)
		{
			free(downloaded_file); downloaded_file=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);
		cout << "-invalid host: " << effectiveUrl.m_sHost << endl;
		return;
	}

	if(file_length == -4) {	// MIME is image/xxx
		//pthread_mutex_lock(&mutexMemory);
		if (fileHead)
		{
			free(fileHead); fileHead=NULL;
		}
		if (downloaded_file)
		{
			free(downloaded_file); downloaded_file=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);

		if( m_ofsLink4HistoryFile ){
			pthread_mutex_lock(&mutexLink4HistoryFile);
			m_ofsLink4HistoryFile << currentUrl << endl;;
			pthread_mutex_unlock(&mutexLink4HistoryFile);
		}

		cout << "-imgage host: " << effectiveUrl.m_sHost << endl;
		return;
	}

	/* still experiment
	char **dir;
	dir =  ParseRobot( downloaded_file, file_length);
	for( int i = 0; dir[i] != NULL ; i++){
		cout << dir[i] << endl;
		free( dir[i] );
	}

	exit(1);
	*/

	// so small, maybe some unuseful info, skipped
	//if(file_length < 40){	// for ImgSE, 
/*
	if(file_length < 256){	// for SE
		//pthread_mutex_lock(&mutexMemory);
		if (fileHead)
		{
			free(fileHead); fileHead=NULL;
		}
		if (downloaded_file)
		{
			free(downloaded_file); downloaded_file=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);
		cout << "#";
		return;
	}
*/

	// deal with normal page
	if (!fileHead || !downloaded_file)
	{
		//pthread_mutex_lock(&mutexMemory);
		if (fileHead)
		{
			free(fileHead); fileHead=NULL;
		}
		if (downloaded_file)
		{
			free(downloaded_file); downloaded_file=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);
		close(nGSock);
		nGSock = -1;
		cout << "-size0 host: " << effectiveUrl.m_sHost << endl;
		return;
	}

	CPage iPage(currentUrl, strUrlLocation, fileHead, downloaded_file, file_length);
	//pthread_mutex_lock(&mutexMemory);
	if (fileHead)
	{
		free(fileHead); fileHead=NULL;
	}
	if (downloaded_file)
	{
		free(downloaded_file); downloaded_file=NULL;
	}
	//pthread_mutex_unlock(&mutexMemory);

	iPage.ParseHeaderInfo(iPage.m_sHeader);
	iPage.m_sLocation = currentUrl == iUrl.m_sUrl ? "" : currentUrl;

	if( iPage.m_bConnectionState == false ){
		close(nGSock);
		nGSock = -1;
	}

	// when crawling images for ImgSE, remember to comment the paragraph
	// when crawling plain text for SE, remember to open the paragraph
	// paragraph begin

	// iPage.m_sContentType != "text/css" &&
	if( iPage.m_sContentType != "text/html" && 
		iPage.m_sContentType != "text/plain" &&
		iPage.m_sContentType != "text/xml" &&
		iPage.m_sContentType != "application/msword" &&
		iPage.m_sContentType != "application/pdf" &&
		iPage.m_sContentType != "text/rtf" &&
		iPage.m_sContentType != "application/postscript" &&
		iPage.m_sContentType != "application/vnd.ms-execl" &&
		iPage.m_sContentType != "application/vnd.ms-powerpoint" ){

		cout << "-unwant type  host: " << effectiveUrl.m_sHost << endl;
		return;
	}

	// paragraph end

	#ifdef DEBUG    // content encoding
		cout <<"######Content encoding: ######" << endl 
			<< iPage.m_sContentEncoding << endl;
	#endif

	const bool isGzip = iPage.m_sContentEncoding == "gzip" ||
		iPage.m_sContentEncoding == "x-gzip";
	const bool isDeflate = iPage.m_sContentEncoding == "deflate";
	if (isGzip || isDeflate) {
		constexpr size_t kMaxInflatedSize = 5 * 1024 * 1024;
		auto inflateContent = [&](int windowBits, string& output) {
			z_stream stream = {};
			stream.next_in = reinterpret_cast<Bytef*>(
				const_cast<char*>(iPage.m_sContent.data()));
			stream.avail_in = static_cast<uInt>(iPage.m_sContent.size());

			if (inflateInit2(&stream, windowBits) != Z_OK) return false;

			char chunk[32 * 1024];
			int status = Z_OK;
			output.clear();
			while (status != Z_STREAM_END) {
				stream.next_out = reinterpret_cast<Bytef*>(chunk);
				stream.avail_out = sizeof(chunk);
				status = inflate(&stream, Z_NO_FLUSH);
				if (status != Z_OK && status != Z_STREAM_END) break;

				const size_t produced = sizeof(chunk) - stream.avail_out;
				if (produced > kMaxInflatedSize - output.size()) {
					status = Z_MEM_ERROR;
					break;
				}
				output.append(chunk, produced);

				if (status == Z_OK && produced == 0 && stream.avail_in == 0) {
					status = Z_DATA_ERROR;
					break;
				}
			}

			inflateEnd(&stream);
			return status == Z_STREAM_END;
		};

		string uncompressed;
		bool inflated = inflateContent(isGzip ? MAX_WBITS + 16 : MAX_WBITS,
			uncompressed);
		// Some HTTP/1.1 servers send a raw RFC 1951 stream for "deflate".
		if (!inflated && isDeflate) {
			inflated = inflateContent(-MAX_WBITS, uncompressed);
		}
		if (!inflated) {
			cout << "-invalid or oversized compressed response host: "
				<< effectiveUrl.m_sHost << endl;
			return;
		}

		iPage.m_sContent.swap(uncompressed);
		iPage.m_nLenContent = static_cast<int>(iPage.m_sContent.size());
		iPage.m_nContentLength = iPage.m_nLenContent;
		RewriteDecodedResponseHeaders(iPage);
	}


	CMD5 iMD5;
	string strDigest;

	/////////////////////////////
	// because we can make sure the url in the setVisitedUrlMd5
	// is not same(we have check it before insert it to the collection),
	// we intert it directly.  however...
	iMD5.GenerateMD5( (unsigned char*)currentUrl.c_str(), currentUrl.length() );
	strDigest = iMD5.ToString();

	pthread_mutex_lock(&mutexVisitedUrlMD5);
	const bool effectiveAlreadyVisited =
		setVisitedUrlMD5.find(strDigest) != setVisitedUrlMD5.end();
	if (!effectiveAlreadyVisited) {
		setVisitedUrlMD5.insert(strDigest);
		SaveVisitedUrlMD5(strDigest);
	}
	if (currentUrl != iUrl.m_sUrl) {
		iMD5.GenerateMD5((unsigned char*)iUrl.m_sUrl.c_str(), iUrl.m_sUrl.length());
		const string originDigest = iMD5.ToString();
		if (setVisitedUrlMD5.find(originDigest) == setVisitedUrlMD5.end()) {
			setVisitedUrlMD5.insert(originDigest);
			SaveVisitedUrlMD5(originDigest);
		}
	}
	if( effectiveAlreadyVisited ) {
		cout << "!vurl: ";    //1.crawled already
		pthread_mutex_unlock(&mutexVisitedUrlMD5);
		return;
	}
	pthread_mutex_unlock(&mutexVisitedUrlMD5);


	/////////////////////////////
	// whether it is a visited page
	// for ImgSE, should comment this paragraph
	// for SE, should uncomment this paragraph

	// begin
	iMD5.GenerateMD5( (unsigned char*)iPage.m_sContent.c_str(), iPage.m_sContent.length() );
	strDigest = iMD5.ToString();
	pthread_mutex_lock(&mutexVisitedPageMD5);
	replicas.insert(pair<string, string>(strDigest, currentUrl));
	if( setVisitedPageMD5.find(strDigest) != setVisitedPageMD5.end() ) {
		cout << "!vpage: ";		// crawled already
		pthread_mutex_unlock(&mutexVisitedPageMD5);
		return;
	}
	setVisitedPageMD5.insert(strDigest);
	SaveVisitedPageMD5(strDigest);
	pthread_mutex_unlock(&mutexVisitedPageMD5);
		
	// end

	///////////////////////
	// save as ISAM file
	//SaveIsamRawData(&iUrl, &iPage);
	
	cout << "+";

	////////////////////
	// save as Tianwang format
	SaveTianwangRawData(pTianwangFile, &iUrl, &iPage);

	////////////////////
	// save visited Urls
	SaveVisitedUrl(currentUrl);

	//return;	// just crawl seeds

	/////////////////////////////////////
	// Parse hyperlinks
	if (iPage.m_sContentType != "text/html") { // we can only find links in tex/html
		return;
	}

/*
	if (iPage.ParseHyperLinks() == false){
		return;
	}

	SaveLink4SE( &iPage);
	SaveLink4History( &iPage);

	map<string,string>::iterator it4SE = iPage.m_mapLink4SE.begin();
	string str;
	for( ; it4SE!= iPage.m_mapLink4SE.end(); ++it4SE ){
		str = (*it4SE).first;
		AddUrl( str.c_str() );

	}
*/
	// using XIE Han's link parser


        struct uri page_uri;
	//FILE *tmp;

	//tmp = tmpfile();
	
	//fwrite(iPage.m_sContent.c_str(), iPage.m_nLenContent, 1, tmp);
	//fseek(tmp, 0, SEEK_SET);
	//fclose(tmp);

	pthread_mutex_lock(&mutexDetect);

	if (iPage.m_sLocation.empty())
	{
		uri_parse_string(iPage.m_sUrl.c_str(), &page_uri);
	}
	else
	{
		uri_parse_string(iPage.m_sLocation.c_str(), &page_uri);
	}
	
	struct package p={this,&iPage};
	//hlink_detect(tmp, &page_uri, onfind, &p);

	hlink_detect_string(iPage.m_sContent.c_str(), &page_uri, onfind, &p);

	struct file_arg pLinks = {&iUrl, &iPage};

	SaveLink4SE031121( &pLinks );

	// save as Link4SE format
	//SaveLink4SERawData(pLink4SEFile, &iUrl, &iPage);

	pthread_mutex_unlock(&mutexDetect);


	uri_destroy(&page_uri);
	cout << "Parse End......" << endl;

	return;
}

void
SaveReplicas(const char* filename)
{
	//ofstream ofs(filename, ios::out|ios::app);
	ofstream ofs(filename, ios::out|ios::binary|ios::app);
	if( !ofs ){
		cout << "error open file " << endl;
	}
	string md5;

	pthread_mutex_lock(&mutexReplicas);
	multimap<string, string, less<string> >::const_iterator it;
	ostringstream *oss = 0;
	int i = 0;
	for ( it=replicas.begin(); it != replicas.end(); it ++)
	{
		if (!md5.empty() && md5 != it->first)
		{
			if (i>=2)
				ofs<<(*oss).str()<<endl;
			//pthread_mutex_lock(&mutexMemory);
			delete(oss);
			oss = new ostringstream;
			//pthread_mutex_unlock(&mutexMemory);
			(*oss)<<it->first<<endl;
			i = 0;
			md5 = it->first;
		}
		else if (md5.empty())
		{	
			md5 = it->first;
			//pthread_mutex_lock(&mutexMemory);
			oss = new ostringstream;
			//pthread_mutex_unlock(&mutexMemory);
			(*oss)<<it->first<<endl;
			i = 0;
		}
		if (oss != 0)
			(*oss)<<it->second<<endl;
		i++;
	}

	pthread_mutex_unlock(&mutexReplicas);
}


////////////////////////////////////////////////////////////////////////////
// Construction/Destruction
////////////////////////////////////////////////////////////////////////////

CCrawl::CCrawl()
{
}

CCrawl::CCrawl(string inputFileName, string outputFileName)
{
	m_sInputFileName = inputFileName;
	m_sOutputFileName = outputFileName; // + ".txt"
}

CCrawl::~CCrawl()
{
	m_ofsVisitedUrlFile.close();
	m_ofsLink4SEFile.close();
	m_ofsLink4HistoryFile.close();
	m_isamFile.Close();
	m_ofsVisitedUrlMD5File.close();
	m_ofsVisitedPageMD5File.close();
}

/*****************************************************************
 ** Function name: SigTerm
 ** Input argv:
 **      --
 ** Output argv:
 **      --
 ** Return:
 ** Function Description: signal function
 ** Version: 1.0
 ** Be careful:
 *****************************************************************/
static void SigTerm(int x)
{
	g_crawl_shutdown = 1;
}

void CCrawl::GetVisitedUrlMD5()
{
	ifstream ifsMD5(URL_MD5_FILE.c_str(),ios::binary);
	if(!ifsMD5){
		//cerr << "did not find " << UrlMD5_FILE << " for iutput" << endl;
		return;
	}
	
	string strMD5;
	while( getline(ifsMD5,strMD5) ){
		setVisitedUrlMD5.insert(strMD5);	
	}

	ifsMD5.close();
	cout << "got " << setVisitedUrlMD5.size() << " md5 values of visited urls" << endl;
}

void CCrawl::GetVisitedPageMD5()
{
	ifstream ifsMD5(PAGE_MD5_FILE.c_str(),ios::binary);
	if(!ifsMD5){
		//cerr << "did not find " << PageMD5_FILE << " for iutput" << endl;
		return;
	}
	
	string strMD5;
	while( getline(ifsMD5,strMD5) ){
		setVisitedPageMD5.insert(strMD5);	
	}

	ifsMD5.close();
	cout << "got " << setVisitedPageMD5.size() << " md5 values of visited pages" << endl;
}

void CCrawl::GetIpBlock()
{
	ifstream ifsIpBlock(IP_BLOCK_FILE.c_str());
	if (!ifsIpBlock){
		//cerr << "Cannot open " << IP_BLOCK_FILE << " for input." << endl;
		return;
	}
	string strIpBlock;
	while( getline(ifsIpBlock,strIpBlock) ){
		if(strIpBlock[0]=='\0' || strIpBlock[0]=='#' 
			|| strIpBlock[0]== '\n'){

			continue;
		}

		char buf1[64], buf2[64];

                buf1[0]='\0'; buf2[0]='\0';
                sscanf( strIpBlock.c_str(), "%s %s", buf1, buf2 );

		mapIpBlock.insert(valTypeIpBlock( inet_addr(buf1), inet_addr(buf2)) );	
	}
	ifsIpBlock.close();

}

void CCrawl::GetUnreachHostMD5()
{
	//vsUnreachHost.reserve(MAX_UNREACHABLE_HOST_NUM);
	ifstream ifsUnreachHost(UNREACH_HOST_FILE.c_str());
	if (!ifsUnreachHost){
		cerr << "Cannot open " << UNREACH_HOST_FILE << " for input." << endl;
		return;
	}
	
	string strUnreachHost;
	//int i=0;
	while( getline(ifsUnreachHost,strUnreachHost) ){
		if(strUnreachHost[0]=='\0' || strUnreachHost[0]=='#' 
			|| strUnreachHost[0]== '\n'){

			continue;
		}

		CStrFun::Str2Lower( strUnreachHost, strUnreachHost.size() );
		//vsUnreachHost.push_back(strUnreachHost);
		CMD5 iMD5;
		iMD5.GenerateMD5( (unsigned char*)strUnreachHost.c_str(), strUnreachHost.size() );
		string strDigest = iMD5.ToString();
		setUnreachHostMD5.insert(strDigest);
		//i++;
		//if(i == MAX_UNREACHABLE_HOST_NUM) break;
	}

	ifsUnreachHost.close();

}

/**************************************************************************************
 *  Function name: SaveTianwangRawData
 *  Input argv:
 *  	--	pTianwangFile: tianwang file handle
 *  	--	pUrl: url
 *  	--	pPage: web page
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: save raw page data as tianwang file
**************************************************************************************/
void CCrawl::SaveTianwangRawData(CTianwangFile *pTianwangFile,
				CUrl *pUrl, CPage *pPage)
{
	if( !pTianwangFile || !pUrl || !pPage ){
		return;
	}

	file_arg arg;
	arg.pUrl = pUrl;
	arg.pPage = pPage;

	// each thread writes itself, so dnnot need mutex
	pTianwangFile->Write((void*)&arg);
}

/**************************************************************************************
 *  Function name: SaveLink4SERawData
 *  Input argv:
 *  	--	pLink4SEFile: link4SE file handle
 *  	--	pUrl: url
 *  	--	pPage: web page
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: save raw page data as tianwang file
**************************************************************************************/
void CCrawl::SaveLink4SERawData(CLink4SEFile *pLink4SEFile,
				CUrl *pUrl, CPage *pPage)
{
	if( !pLink4SEFile || !pUrl || !pPage ){
		return;
	}

	file_arg arg;
	arg.pUrl = pUrl;
	arg.pPage = pPage;

	// each thread writes itself, so dnnot need mutex
	pLink4SEFile->Write((void*)&arg);
}

/**************************************************************************************
 *  Function name: SaveIsamRawData
 *  Input argv:
 *  	--	pUrl: url
 *  	--	pPage: web page
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: save raw page data as ISAM file
**************************************************************************************/
void CCrawl::SaveIsamRawData(CUrl *pUrl, CPage *pPage)
{
	if( !pUrl || !pPage ){
		return;
	}

	file_arg arg;
	arg.pUrl = pUrl;
	arg.pPage = pPage;

	pthread_mutex_lock(&mutexIsamFile);

	m_isamFile.Write((void *)&arg);

	pthread_mutex_unlock(&mutexIsamFile);
}

/**************************************************************************************
 *  Function name: SaveVisitedUrl
 *  Input argv:
 *  	--	url: url
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: save raw the Visited Url
**************************************************************************************/
void CCrawl::SaveVisitedUrl(string url)
{
	if( m_ofsVisitedUrlFile ){
		pthread_mutex_lock(&mutexVisitedUrlFile);

		m_ofsVisitedUrlFile << url << endl;

		pthread_mutex_unlock(&mutexVisitedUrlFile);
	}
}

void CCrawl::SaveUnreachHost(string host)
{
	CMD5 iMD5;
	iMD5.GenerateMD5( (unsigned char*)host.c_str(), host.size() );
	string strDigest = iMD5.ToString();
	pthread_mutex_lock(&mutexUnreachHost);
	if( setUnreachHostMD5.find(strDigest) == setUnreachHostMD5.end() ){
		setUnreachHostMD5.insert(strDigest);
		if( m_ofsUnreachHostFile ){
			m_ofsUnreachHostFile << host << endl;
		}
	}
	pthread_mutex_unlock(&mutexUnreachHost);
}

void CCrawl::SaveLink4SE(CPage *iPage)
{
	if( m_ofsLink4SEFile && iPage->m_nRefLink4SENum>0 ){
		pthread_mutex_lock(&mutexLink4SEFile);

		m_ofsLink4SEFile << "root_url: " << iPage->m_sUrl << endl;
		m_ofsLink4SEFile << "charset: " << iPage->m_sCharset << endl;	
		m_ofsLink4SEFile << "number: " << iPage->m_nRefLink4SENum << endl;
		m_ofsLink4SEFile << "link_anchortext: " << endl;
		
		map<string,string>::iterator it4SE = iPage->m_mapLink4SE.begin();
		for( ; it4SE!= iPage->m_mapLink4SE.end(); ++it4SE ){

			m_ofsLink4SEFile << (*it4SE).first << '\t' << (*it4SE).second << endl;;

		}

		pthread_mutex_unlock(&mutexLink4SEFile);
	}
}

bool CCrawl::SaveLink4SE031121(void  *arg)
{
	if( !arg || !m_ofsLink4SEFile ) return false;

	//pthread_mutex_lock(&mutexLink4SEFile);

	if( vsParsedLinks.size() == 0 ) return false;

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
	vector<string>::iterator it = vsParsedLinks.begin();
	for( ; it!= vsParsedLinks.end(); ++it ){
		links = links + *it + "\n";
	}

	m_ofsLink4SEFile << "version: 1.0\n";
	m_ofsLink4SEFile << "url: " << iPage->m_sUrl;
	if (iPage->m_sUrl != iUrl->m_sUrl) {
		m_ofsLink4SEFile << "\norigin: " << iUrl->m_sUrl;
	}

	m_ofsLink4SEFile << "\ndate: " << strDownloadTime;	

	CUrl effectiveUrl;
	const string effectiveHost = effectiveUrl.ParseUrlEx(iPage->m_sUrl)
		? effectiveUrl.m_sHost : iUrl->m_sHost;
	string cachedIp;
	pthread_mutex_lock(&mutexCacheHost);
	map<string,string>::const_iterator cached = mapCacheHostLookup.find(effectiveHost);
	if (cached != mapCacheHostLookup.end()) cachedIp = cached->second;
	pthread_mutex_unlock(&mutexCacheHost);
	m_ofsLink4SEFile << "\nip: " << (cachedIp.empty() ? effectiveHost : cachedIp);

	m_ofsLink4SEFile << "\noutdegree: " << vsParsedLinks.size();
	m_ofsLink4SEFile << "\nlength: " << iPage->m_nLenHeader + links.size() + 1
		  << "\n\n" << iPage->m_sHeader << "\n";
	m_ofsLink4SEFile << links;
	m_ofsLink4SEFile << endl;

	vsParsedLinks.clear();
	//pthread_mutex_unlock(&mutexLink4SEFile);

	return true;
}

			
// not well
void CCrawl::SaveLink4History(CPage *iPage)
{
	if( m_ofsLink4HistoryFile && iPage->m_nRefLink4HistoryNum>0 ){
		pthread_mutex_lock(&mutexLink4HistoryFile);

		//m_ofsLink4HistoryFile << "root_url: " << iPage->m_sUrl << endl;
		//m_ofsLink4HistoryFile << "charset: " << iPage->m_sCharset << endl;	
		//m_ofsLink4HistoryFile << "number: " << iPage->m_nRefLink4HistoryNum << endl;
		//m_ofsLink4HistoryFile << "link: " << endl;
		
		vector<string>::iterator it4History = iPage->m_vecLink4History.begin();
		for( ; it4History!= iPage->m_vecLink4History.end(); ++it4History ){
			string s = *it4History;
			m_ofsLink4HistoryFile << s << endl;
		}

		pthread_mutex_unlock(&mutexLink4HistoryFile);
	}
}

/**************************************************************************************
 *  Function name: SaveVisitedUrlMd5
 *  Input argv:
 *  	--	md5: page md5 value
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: save the visited url Md5
**************************************************************************************/
void CCrawl::SaveVisitedUrlMD5(string md5)
{
	if( m_ofsVisitedUrlMD5File ){
		m_ofsVisitedUrlMD5File << md5 << endl;
	}
}

/**************************************************************************************
 *  Function name: SaveVisitedPageMd5
 *  Input argv:
 *  	--	md5: page md5 value
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: save the visited url Md5
**************************************************************************************/
void CCrawl::SaveVisitedPageMD5(string md5)
{
	if( m_ofsVisitedPageMD5File ){
		m_ofsVisitedPageMD5File << md5 << endl;
	}
}

/**************************************************************************************
 *  Function name: OpenFileForOutput
 *  Input argv:
 *  	--
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: Open the files for output
**************************************************************************************/
void CCrawl::OpenFilesForOutput()
{
	// open isam file for output
	m_isamFile.Open(DATA_FILE_NAME, INDEX_FILE_NAME);

	// open visited.url file for output
	m_ofsVisitedUrlFile.open(m_sOutputFileName.c_str(), ios::out|ios::app|ios::binary);	
	if( !m_ofsVisitedUrlFile ){
		cerr << "cannot open " << VISITED_FILE << " for output\n" << endl;
	}

	// open link4SE.url file for output
	m_ofsLink4SEFile.open(LINK4SE_FILE.c_str(), ios::out|ios::app|ios::binary);	
	if( !m_ofsLink4SEFile ){
		cerr << "cannot open " << LINK4SE_FILE << " for output\n" << endl;
	}

	// open link4History.url file for output
	m_ofsLink4HistoryFile.open(LINK4History_FILE.c_str(), ios::out|ios::app|ios::binary);	
	if( !m_ofsLink4HistoryFile ){
		cerr << "cannot open " << LINK4History_FILE << " for output\n" << endl;
	}

	// open unreach host file for output
	m_ofsUnreachHostFile.open(UNREACH_HOST_FILE.c_str(), ios::out|ios::app|ios::binary);	
	if( !m_ofsUnreachHostFile ){
		cerr << "cannot open " << UNREACH_HOST_FILE << " for output\n" << endl;
	}

	// open visited url md5 file for output
	m_ofsVisitedUrlMD5File.open(URL_MD5_FILE.c_str(), ios::out|ios::app|ios::binary);	
	if( !m_ofsVisitedUrlMD5File ){
		cerr << "cannot open " << URL_MD5_FILE << " for output\n" << endl;
	}
	
	// open visited page md5 file for output
	m_ofsVisitedPageMD5File.open(PAGE_MD5_FILE.c_str(), ios::out|ios::app|ios::binary);	
	if( !m_ofsVisitedPageMD5File ){
		cerr << "cannot open " << PAGE_MD5_FILE << " for output\n" << endl;
	}
}

/***************************************************************************************
 *  Function name: DoCrawl
 *  Input argv:
 *  	--
 *  Output argv:
 *  	--
 *  Return:
 *  Function Description: the main function for crawl
 *  Be careful:
***************************************************************************************/
void CCrawl::DoCrawl()
{
	/* set the signal function */
	g_crawl_shutdown = 0;
	pthread_mutex_lock(&mutexCollection);
	b_fOver = false;
	activeFetches = 0;
	pthread_mutex_unlock(&mutexCollection);
	signal(SIGTERM, SigTerm);
	signal(SIGINT, SigTerm);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD,SIG_IGN);

	// output the begin time
	char strTime[128];
	time_t tDate;

	memset(strTime,0,128);
	time(&tDate);
	strftime(strTime, 128,"%a, %d %b %Y %H:%M:%S GMT", gmtime(&tDate));
	cout << "\n\nBegin at: " << strTime << "\n\n";

	// get the other info from file
	GetVisitedUrlMD5();
	GetVisitedPageMD5();

	GetIpBlock();

	GetUnreachHostMD5();


	// open the seed url file
	ifstream ifsSeed(m_sInputFileName.c_str());
	if (!ifsSeed){
		cerr << "Cannot open " << m_sInputFileName << " for input\n";
		return;
	}

	// open the files for output
	OpenFilesForOutput();

	// Create worker threads and retain only successfully created IDs.
	vector<pthread_t> tids;
	tids.reserve(NUM_WORKERS);
	for(unsigned int i=0; i< NUM_WORKERS; i++){
		pthread_t tid;
		if( pthread_create(&tid, NULL, start, this)) {
			cerr << "create threads error" << endl;
		} else {
			tids.push_back(tid);
		}
	}

	string strUrl;
	CPage iCPage;
	while(!g_crawl_shutdown && getline(ifsSeed, strUrl)){
		string::size_type idx;
		
		if(strUrl[0]=='\0' || strUrl[0]=='#' || strUrl[0]== '\n'){
			continue;
		}

		idx = strUrl.find('\t');
		if(idx != string::npos){
			strUrl = strUrl.substr(0,idx);
		}

		//idx = strUrl.find("http");
		idx = CStrFun::FindCase(strUrl, "http");
		if(idx == string::npos){
			//continue;
			idx = strUrl.find('/');
			if( idx == string::npos ){
				strUrl = "http://" + strUrl + "/";
			}else{
				strUrl = "http://" + strUrl;
			}
		}

		//if( strUrl.length() < 8 ) continue;

		if( iCPage.IsFilterLink(strUrl) ) continue;
		AddUrl(strUrl.c_str());
	}

	// Get the unvisited URL
	ifstream ifsUnvisitedUrl(UNVISITED_FILE.c_str());
	if( ifsUnvisitedUrl ){
		while(!g_crawl_shutdown && getline(ifsUnvisitedUrl, strUrl)){
			string::size_type idx;

			if( strUrl[0]=='\0' || strUrl[0]=='#' || strUrl[0]== '\n'){
				continue;
			}

			idx =  strUrl.find('\t');
			if(idx != string::npos){
				strUrl = strUrl.substr(0,idx);
			}

			// filter invalid urls
			if( iCPage.IsFilterLink(strUrl) ) continue;

			AddUrl(strUrl.c_str());
		}
	}else{
		//cerr << "Cannot open " << UNVISITED_FILE << " for input\n";
	}


	// sleep(30);
	pthread_mutex_lock(&mutexCollection);
	b_fOver = true;
	pthread_mutex_unlock(&mutexCollection);
	cout << "finished to get all unvisited urls." << endl;

	// Wait for the threads. 
	for (pthread_t tid : tids){
		(void)pthread_join(tid, NULL);
	}	

	cout << "closed " << tids.size() << " threads." << endl;

	SaveUnvisitedUrl();
	SaveReplicas("repli");
	if (g_crawl_shutdown) cout << "Terminated." << endl;

	memset(strTime,0,128);
	time(&tDate);
	strftime(strTime, 128,"%a, %d %b %Y %H:%M:%S GMT", gmtime(&tDate));
	cout << "\n\nEnd at: " << strTime << "\n\n";
}

/*****************************************************************
** Function name: AddUrl
** Input argv:
**      --
** Output argv:
**      --
** Return:
** Function Description: Add a parsed url into the collection
** Version: 1.0
** Be careful:   An important function!!!
*****************************************************************/
void CCrawl::AddUrl(const char * url)
{
	string strUrl = url;
	if( strUrl.empty() || strUrl.size() < 8 ){ //invalid url
		cout << "!so small!" << strUrl << endl;
		return;
	}
	


	CPage iCPage;
        if( iCPage.NormalizeUrl(strUrl) == false ){
		// cout << "!normalize fail!" << strUrl << endl;
		return;
	}


	CUrl iUrl;

	// for ImgSE, comment the paragraph
	// if image/xxx url, store it to link4History.url
	// begin
	if (iUrl.IsImageUrl(strUrl))
	{
		if( m_ofsLink4HistoryFile ){
			pthread_mutex_lock(&mutexLink4HistoryFile);
			m_ofsLink4HistoryFile << strUrl << endl;;
			pthread_mutex_unlock(&mutexLink4HistoryFile);
		}
		return;
	}
	// end

	if( iUrl.ParseUrlEx(strUrl) == false ){
		cout << "ParseUrlEx error in AddUrl(): " << strUrl << endl;
		return;
	}

	// if it is an invalid host, discard it
	if( iUrl.IsValidHost( iUrl.m_sHost.c_str() ) == false ){
		cout << "!invalid host: " << iUrl.m_sHost << endl;    
		return;
	}

	// filter foreign hosts
	if( iUrl.IsForeignHost(iUrl.m_sHost) ){
		cout << "!foreign hosts: " << iUrl.m_sHost << endl;
		return;
	}

	// if it is a block ip, discard it
	// this work is left in the CreatSocket()
	// because the work of getting ip is inevitable in the CreatSocket function
	// 	and this work is expensive
	// if it is an unreach host, discard it
	// here we only deal with numbers-and-dots notations
	unsigned long inaddr = 0;
	char *ip = NULL;

	inaddr = (unsigned long)inet_addr( iUrl.m_sHost.c_str() );
	if ( inaddr != INADDR_NONE){ // host is just ip
		//pthread_mutex_lock(&mutexMemory);
		ip = new char[iUrl.m_sHost.size()+1];
		//pthread_mutex_unlock(&mutexMemory);
		memset(ip, 0, iUrl.m_sHost.size()+1);
		memcpy(ip, iUrl.m_sHost.c_str(), iUrl.m_sHost.size());

		if( !iUrl.IsValidIp(ip) ){ // out of ip block
			//pthread_mutex_lock(&mutexMemory);
			delete [] ip; ip = NULL;
			//pthread_mutex_unlock(&mutexMemory);
			//cout << "!unreach hosts: " << iUrl.m_sHost << endl;
			return;
		}
		//pthread_mutex_lock(&mutexMemory);
		delete [] ip; ip = NULL;
		//pthread_mutex_unlock(&mutexMemory);
	}
		
	CStrFun::Str2Lower( iUrl.m_sHost, iUrl.m_sHost.size() );
	CMD5 iMD5;
	iMD5.GenerateMD5( (unsigned char*)iUrl.m_sHost.c_str(), iUrl.m_sHost.size() );
	string strDigest = iMD5.ToString();
	pthread_mutex_lock(&mutexUnreachHost);
	bool isUnreachable = setUnreachHostMD5.find(strDigest) != setUnreachHostMD5.end();
	pthread_mutex_unlock(&mutexUnreachHost);
	if( isUnreachable ){
		//cout << "!unreach host! " << iUrl.m_sHost << endl;    
		return;
	}

	// if crawled, discard it
	iMD5.GenerateMD5( (unsigned char*)strUrl.c_str(), strUrl.size() );
	strDigest = iMD5.ToString();

	// Check and reserve the URL atomically with respect to both deduplication sets.
	pthread_mutex_lock(&mutexVisitedUrlMD5);
	pthread_mutex_lock(&mutexUnvisitedUrlMD5);
	bool isKnown = setVisitedUrlMD5.find(strDigest) != setVisitedUrlMD5.end() ||
		setUnvisitedUrlMD5.find(strDigest) != setUnvisitedUrlMD5.end();
	if( !isKnown ) setUnvisitedUrlMD5.insert(strDigest);
	pthread_mutex_unlock(&mutexUnvisitedUrlMD5);
	pthread_mutex_unlock(&mutexVisitedUrlMD5);

	if( isKnown ) return;

	

	// Add to the frontier under the same mutex used by fetch().
	pthread_mutex_lock(&mutexCollection);
	mmapUrls.insert(mvalType( iUrl.m_sHost, strUrl));
	pthread_mutex_unlock(&mutexCollection);

}
