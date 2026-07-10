/* URL handling
 */

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <sys/socket.h>
#include <netdb.h>

#include "Tse.h"
#include "Url.h"
#include "Http.h"
#include "Md5.h"
#include "StrFun.h"
#include "CommonDef.h"

/* Is X "."?  */
#define DOTP(x) ((*(x) == '.') && (!*(x + 1)))
/* Is X ".."?  */
#define DDOTP(x) ((*(x) == '.') && (*(x + 1) == '.') && (!*(x + 2)))

map<string,string> mapCacheHostLookup;
extern vector<string> vsUnreachHost;
pthread_mutex_t mutexCacheHost = PTHREAD_MUTEX_INITIALIZER;
extern set<string> setVisitedUrlMD5;
extern map<unsigned long,unsigned long> mapIpBlock;
typedef map<string,string>::value_type valTypeCHL;
extern volatile sig_atomic_t g_crawl_shutdown;

namespace {

struct ResolveState
{
	std::mutex mutex;
	std::condition_variable ready;
	bool done = false;
	string address;
};

constexpr unsigned int kMaxResolverThreads = 16;

std::atomic<unsigned int>& ActiveResolvers()
{
	static auto *counter = new std::atomic<unsigned int>(0);
	return *counter;
}

string ResolveIpv4(const string& host)
{
	auto& activeResolvers = ActiveResolvers();
	if (activeResolvers.fetch_add(1, std::memory_order_relaxed) >= kMaxResolverThreads) {
		activeResolvers.fetch_sub(1, std::memory_order_relaxed);
		return "";
	}

	auto state = std::make_shared<ResolveState>();
	try {
		std::thread([state, host] {
			struct addrinfo hints = {};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_STREAM;
			struct addrinfo *addresses = NULL;
			string result;
			if (getaddrinfo(host.c_str(), NULL, &hints, &addresses) == 0) {
				char buffer[INET_ADDRSTRLEN] = {0};
				for (struct addrinfo *address = addresses;
					address != NULL; address = address->ai_next) {
					if (address->ai_family != AF_INET || address->ai_addr == NULL ||
						address->ai_addrlen < sizeof(struct sockaddr_in)) continue;
					const struct sockaddr_in *ipv4 =
						reinterpret_cast<const struct sockaddr_in *>(address->ai_addr);
					if (inet_ntop(AF_INET, &ipv4->sin_addr, buffer, sizeof(buffer))) {
						result = buffer;
						break;
					}
				}
				freeaddrinfo(addresses);
			}

			{
				std::lock_guard<std::mutex> lock(state->mutex);
				state->address = std::move(result);
				state->done = true;
			}
			state->ready.notify_one();
			ActiveResolvers().fetch_sub(1, std::memory_order_relaxed);
		}).detach();
	} catch (...) {
		activeResolvers.fetch_sub(1, std::memory_order_relaxed);
		return "";
	}

	const auto deadline = std::chrono::steady_clock::now() +
		std::chrono::seconds(DEFAULT_TIMEOUT);
	std::unique_lock<std::mutex> lock(state->mutex);
	while (!state->done && !g_crawl_shutdown) {
		if (std::chrono::steady_clock::now() >= deadline) break;
		state->ready.wait_for(lock, std::chrono::milliseconds(250));
	}
	return state->done ? state->address : "";
}

} // namespace

struct scheme_data
{
	const char *leading_string;
	int default_port;
	int enabled;
};

/* Supported schemes: */
static struct scheme_data supported_schemes[] =
{
	{ "http://",  DEFAULT_HTTP_PORT,  1 },
	{ "https://", DEFAULT_HTTPS_PORT, 1 },
	{ "ftp://",   DEFAULT_FTP_PORT,   1 },

	/* SCHEME_INVALID */
	{ NULL,       -1,                 0 }
};

/* Returns the scheme type if the scheme is supported, or
   SCHEME_INVALID if not.  */
void CUrl::ParseScheme (const char *url)
{
	int i;

	for (i = 0; supported_schemes[i].leading_string; i++)

		if (0 == strncasecmp (url, supported_schemes[i].leading_string,
                          strlen (supported_schemes[i].leading_string))) {

			if (supported_schemes[i].enabled){
				this->m_eScheme = (enum url_scheme) i;
				return;
			}else{
				this->m_eScheme = SCHEME_INVALID;
				return;
			}
		}

	this->m_eScheme = SCHEME_INVALID;
	return;
}

/************************************************************************
 *  Function name: ParseUrlEx
 *  Input argv:
 *  	-- strUrl: url
 *  Output argv:
 *  	--
 *  Return:
   	true: success
   	false: fail
 *  Fucntion Description: break an URL into scheme, host, port and request.
 *  			result as member variants
 *  Be careful:	release the memory by the client
************************************************************************/
bool CUrl::ParseUrlEx(string strUrl)
{
	this->ParseScheme(strUrl.c_str());
	if( this->m_eScheme != SCHEME_HTTP && this->m_eScheme != SCHEME_HTTPS ){
		return false;
	}
	if (strUrl.size() > URL_LEN) return false;

	const string::size_type schemeEnd = strUrl.find("://");
	if (schemeEnd == string::npos) return false;
	const string::size_type authorityStart = schemeEnd + 3;
	const string::size_type authorityEnd = strUrl.find_first_of("/?#", authorityStart);
	string authority = strUrl.substr(
		authorityStart, authorityEnd == string::npos ? string::npos : authorityEnd - authorityStart);
	if (authority.empty() || authority.find('@') != string::npos ||
		authority.front() == '[') return false;

	int port = m_eScheme == SCHEME_HTTPS ? DEFAULT_HTTPS_PORT : DEFAULT_HTTP_PORT;
	const string::size_type portSeparator = authority.rfind(':');
	if (portSeparator != string::npos) {
		if (authority.find(':') != portSeparator) return false;
		const string portText = authority.substr(portSeparator + 1);
		if (portText.empty()) return false;
		int parsedPort = 0;
		const auto parsed = std::from_chars(
			portText.data(), portText.data() + portText.size(), parsedPort);
		if (parsed.ec != std::errc() || parsed.ptr != portText.data() + portText.size() ||
			parsedPort < 1 || parsedPort > 65535) return false;
		port = parsedPort;
		authority.resize(portSeparator);
	}
	if (authority.empty() || authority.size() >= HOST_LEN || !IsValidHost(authority.c_str()))
		return false;

	string path = "/";
	if (authorityEnd != string::npos && strUrl[authorityEnd] != '#') {
		path = strUrl[authorityEnd] == '?'
			? "/" + strUrl.substr(authorityEnd)
			: strUrl.substr(authorityEnd);
		const string::size_type fragment = path.find('#');
		if (fragment != string::npos) path.resize(fragment);
		if (path.empty()) path = "/";
	}

	const string::size_type fragment = strUrl.find('#');
	m_sUrl = fragment == string::npos ? strUrl : strUrl.substr(0, fragment);
	m_sHost = authority;
	m_sPath = path;
	m_nPort = port;

	return true;
}

/************************************************************************
 *  Function name: ParseUrlEx
 *  Input argv:
 *  	-- url: host name
 *  	-- protocol: result protocol
 *  	-- lprotocol: protocol length
 *  	-- host: result host
 *  	-- lhost: host length
 *  	-- request: result request
 *  	-- lrequest: request length
 *  Output argv:
 *  	--
 *  Return:
   	true: success
   	false: fail
 *  Fucntion Description: break an URL into scheme, host, port and request.
 *  			result as argvs
 *  Be careful:
************************************************************************/
void CUrl::ParseUrlEx(const char *url,
		char *protocol, int lprotocol,
		char *host, int lhost,
		char *request, int lrequest,
		int *port)
{
	char *work,*ptr,*ptr2;

	*protocol = *host = *request = 0;
	*port = 80;

	int len = strlen(url);
	//pthread_mutex_lock(&mutexMemory);
	work = new char[len + 1];
	//pthread_mutex_unlock(&mutexMemory);
	memcpy(work, url, static_cast<size_t>(len));
	work[len] = '\0';

	auto copyComponent = [](char* destination, int capacity, const char* source) {
		if (capacity <= 0) return;
		const size_t count = std::min(strlen(source), static_cast<size_t>(capacity - 1));
		memcpy(destination, source, count);
		destination[count] = '\0';
	};

	// find protocol if any
	ptr = strchr(work, ':');
	if( ptr != NULL ){
		*(ptr++) = 0;
		copyComponent(protocol, lprotocol, work);
	} else {
		copyComponent(protocol, lprotocol, "HTTP");
		ptr = work;
	}

	// skip past opening /'s
	if( (*ptr=='/') && (*(ptr+1)=='/') )
		ptr+=2;

	// find host
	ptr2 = ptr;
	while( IsValidHostChar(*ptr2) && *ptr2 )
		ptr2++;
	*ptr2 = 0;
	copyComponent(host, lhost, ptr);

	// find the request
	int offset = ptr2 - work;
	const char *pStr = url + offset;
	copyComponent(request, lrequest, pStr);

	// find the port number, if any
	ptr = strchr( host, ':' );
	if( ptr != NULL ){
		*ptr = 0;
		*port = atoi(ptr+1);
	}

	//pthread_mutex_lock(&mutexMemory);
	delete [] work;
	//pthread_mutex_unlock(&mutexMemory);
	work = NULL;
}


/* scheme://user:pass@host[:port]... 
 *                    ^              
 * We attempt to break down the URL into the components path,
 * params, query, and fragment.  They are ordered like this:
 * scheme://host[:port][/path][;params][?query][#fragment] 
 */

/*
bool CUrl::ParseUrl(string strUrl)
{
	string::size_type idx;

	this->ParseScheme(strUrl.c_str());	
	if( this->m_eScheme != SCHEME_HTTP )
		return false;

	// get host name
	this->m_sHost = strUrl.substr(7);
	idx = m_sHost.find('/');
	if(idx != string::npos){
		m_sHost = m_sHost.substr(0,idx);
	}

	this->m_sUrl = strUrl;

	return true;
}
*/

CUrl::CUrl()
{
	this->m_sUrl = ""; 
	this->m_eScheme= SCHEME_INVALID;
        
	this->m_sHost = "";  
	this->m_nPort = DEFAULT_HTTP_PORT; 
        
	this->m_sPath = "";
	/*
	this->m_sParams = "";
	this->m_sQuery = "";
	this->m_sFragment = "";

	this->m_sDir = "";
	this->m_sFile = "";
        
        this->m_sUser = "";
	this->m_sPasswd = "";
	*/

}

CUrl::~CUrl()
{

}


/****************************************************************************
 *  Function name: GetIpByHost
 *  Input argv:
 *  	-- host: host name
 *  Output argv:
 *  	--
 *  Return:
   	ip: sucess
   	NULL: fail
 *  Function Description: get the ip address by host name
 *  Be careful: release the memory by the client
****************************************************************************/
char * CUrl::GetIpByHost(const char *host)
{
	if( !host ){	// null pointer
		return NULL;
	}

	if( !IsValidHost(host) ){	// invalid host
		return NULL;
	}

	class CacheHostLock
	{
	public:
		explicit CacheHostLock(pthread_mutex_t *mutex) : m_mutex(mutex)
		{
			pthread_mutex_lock(m_mutex);
		}

		~CacheHostLock()
		{
			pthread_mutex_unlock(m_mutex);
		}

		CacheHostLock(const CacheHostLock &) = delete;
		CacheHostLock &operator=(const CacheHostLock &) = delete;

	private:
		pthread_mutex_t *m_mutex;
	};

	auto copyIp = [](const char *ip) -> char * {
		const size_t len = strlen(ip);
		char *result = new char[len + 1];
		memcpy(result, ip, len + 1);
		return result;
	};

	unsigned long inaddr = (unsigned long)inet_addr( host );
	//if ( (int)inaddr != -1){
	if ( inaddr != INADDR_NONE){ // host is just ip
		return copyIp(host);

        } else {
		// First find from cache. Copy the value while holding the lock so no
		// iterator or c_str() pointer escapes into a concurrent map update.
		string cachedIp;
		{
			CacheHostLock lock(&mutexCacheHost);
			map<string,string>::const_iterator it = mapCacheHostLookup.find(host);
			if( it != mapCacheHostLookup.end() ){
				cachedIp = it->second;
			}
		}

		if( !cachedIp.empty() ){	// find in host lookup cache
			inaddr = (unsigned long)inet_addr( cachedIp.c_str() );
			//if ( (int)inaddr != -1){
			if ( inaddr != INADDR_NONE ){
				//cout << ":)" ;
				return copyIp(cachedIp.c_str());
        		}
		}
	}

	// Resolve outside crawler workers so SIGTERM and the network deadline can
	// stop waiting even when the platform resolver itself is not cancellable.
	const string resolvedIp = ResolveIpv4(host);
	if (resolvedIp.empty()) return NULL;

	// cache host lookup
	{
		CacheHostLock lock(&mutexCacheHost);
		//if( mapCacheHostLookup.count(host) == 0){
		if( mapCacheHostLookup.find(host) == mapCacheHostLookup.end() ){
			//cout << endl << host << " and " << abuf << endl;
				mapCacheHostLookup.insert(valTypeCHL(host, resolvedIp));
		}
	}

	return copyIp(resolvedIp.c_str());
}

/**********************************************************************************
 *  Function name: IsValidHostChar
 *  Input argv:
 *  	-- ch: the character for testing
 *  Output argv:
 *  	-- 
 *  Return:
   	true: is valid
   	false: is invalid
 *  Function Description: test the specified character valid
 *  			for a host name, i.e. A-Z or 0-9 or -.:
**********************************************************************************/
bool CUrl::IsValidHostChar(char ch)
{
	return( isalpha(ch) || isdigit(ch)
		|| ch=='-' || ch=='.' || ch==':' || ch=='_');
}

/**********************************************************************************
 *  Function name: IsValidHost
 *  Input argv:
 *  	-- ch: the character for testing
 *  Output argv:
 *  	-- 
 *  Return:
   	true: is valid
   	false: is invalid
 *  Function Description: test the specified character valid
 *  			for a host name, i.e. A-Z or 0-9 or -.:
 *  Be careful:
**********************************************************************************/
bool CUrl::IsValidHost(const char *host)
{
	if( !host ){
		return false;
	}

	if( *host == '\0' ){
		return false;
	}

	const size_t length = strlen(host);
	for(size_t i = 0; i < length; i++){
		if( !IsValidHostChar(host[i]) ){
			return false;
		}
	}

	return true;
}

/**********************************************************************************
 *  Function name: IsVisitedUrl
 *  Input argv:
 *  	-- url: url
 *  Output argv:
 *  	-- 
 *  Return:
   	true: is visited
   	false: not visited
 *  Function Description: test the url visited by the MD5
 *  Be careful:
**********************************************************************************/
bool CUrl::IsVisitedUrl(const char *url)
{
	if( !url ){
		return true; // if be null, we think it have been visited
	}

	CMD5 iMD5;
	iMD5.GenerateMD5( (unsigned char*)url, strlen(url) );
	string strDigest = iMD5.ToString();

	if( setVisitedUrlMD5.find(strDigest) != setVisitedUrlMD5.end() ) {
		return true;
	} else {
		return false;
	}

}


/**********************************************************************************
 *  Function name: IsValidIp
 *  Input argv:
 *  	-- ip: ip
 *  Output argv:
 *  	-- 
 *  Return:
   	true: inside the ip block
   	false: outside the ip block
 *  Function Description: decide teh ip whether or not inside the ip block
 *  Be careful:
**********************************************************************************/
bool CUrl::IsValidIp(const char *ip)
{
	if( ip == NULL ){
		return false;
	}

	unsigned long inaddr = (unsigned long)inet_addr(ip);
	if( inaddr == INADDR_NONE ){	// invalid ip
		return false;
	}

	if( mapIpBlock.size() > 0 ){
		map<unsigned long,unsigned long>::iterator pos;
		for(pos=mapIpBlock.begin(); pos!=mapIpBlock.end(); ++pos){
			unsigned long ret;

			ret = inaddr & ~((*pos).second);
			if( ret == (*pos).first ){	// inside
				return true;
			}
		}

		// outside
		return false;
	}

	// if block range is not given, we think it inside also
	return true;
}

/*
 * If it is, return true; otherwise false
 * not very precise
 */
bool CUrl::IsForeignHost(string host)
{
	if( host.empty() ) return true;
	if( host.size() > HOST_LEN ) return true;

	unsigned long inaddr = 0;

	inaddr = (unsigned long)inet_addr( host.c_str() );
	if ( inaddr != INADDR_NONE){ // host is just ip
		return false;
	}

	string::size_type idx = host.rfind('.');
	string tmp;
	if( idx != string::npos ){
		tmp = host.substr(idx+1);
	}

	CStrFun::Str2Lower( tmp, tmp.size() );
	const char *home_host[] ={
		"cn","com","net","org","info",
		"biz","tv","cc", "hk", "tw"
	};

	int home_host_num = 10;

	for(int i=0; i<home_host_num; i++){
		if( tmp == home_host[i] )
			return false;
	}

	return true;
}
	
	
bool CUrl::IsImageUrl(string url)
{
	if( url.empty() ) return false;
	if( url.size() > HOST_LEN ) return false;

	string::size_type idx = url.rfind('.');
	string tmp;
	if( idx != string::npos ){
		tmp = url.substr(idx+1);
	}

	CStrFun::Str2Lower( tmp, tmp.size() );
	const char *image_type[] ={
		"gif","jpg","jpeg","png","bmp",
		"tif","psd"
	};

	int image_type_num = 7;

	for (int i=0; i<image_type_num; i++)
	{
		if( tmp == image_type[i] )
			return true;
	}

	return false;
}
	
	
