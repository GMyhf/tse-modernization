#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <netdb.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <fcntl.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <iostream>
#include <string_view>
#include <vector>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include "Http.h"

#include "Tse.h"
#include "CommonDef.h"
#include "Url.h"
#include "Page.h"
#include "StrFun.h"

char *userAgent = NULL;
int timeout = DEFAULT_TIMEOUT;
int hideUserAgent = 0;

extern volatile sig_atomic_t g_crawl_shutdown;

namespace {

using SteadyClock = std::chrono::steady_clock;
using Deadline = SteadyClock::time_point;

Deadline MakeDeadline()
{
	// Network phases must remain bounded even when the legacy setting requests
	// an infinite timeout, otherwise shutdown can never reliably join workers.
	const int seconds = timeout >= 0 ? std::max(timeout, 1) : DEFAULT_TIMEOUT;
	return SteadyClock::now() + std::chrono::seconds(seconds);
}

bool AsciiEqualsIgnoreCase(std::string_view left, std::string_view right)
{
	if (left.size() != right.size()) return false;
	for (size_t i = 0; i < left.size(); i++) {
		if (std::tolower(static_cast<unsigned char>(left[i])) !=
			std::tolower(static_cast<unsigned char>(right[i]))) return false;
	}
	return true;
}

template <typename Visitor>
bool VisitHeaderValues(std::string_view header, std::string_view name, Visitor visitor)
{
	bool found = false;
	size_t start = 0;
	while (start < header.size()) {
		size_t end = header.find('\n', start);
		if (end == std::string_view::npos) end = header.size();
		std::string_view line = header.substr(start, end - start);
		if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
		const size_t colon = line.find(':');
		if (colon != std::string_view::npos) {
			std::string_view field = line.substr(0, colon);
			if (AsciiEqualsIgnoreCase(field, name)) {
				std::string_view value = line.substr(colon + 1);
				while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
					value.remove_prefix(1);
				while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
					value.remove_suffix(1);
				found = true;
				visitor(value);
			}
		}
		if (end == header.size()) break;
		start = end + 1;
	}
	return found;
}

bool HasHeaderField(std::string_view header, std::string_view name)
{
	return VisitHeaderValues(header, name, [](std::string_view) {});
}

bool HeaderHasToken(std::string_view header, std::string_view name, std::string_view token)
{
	bool matched = false;
	VisitHeaderValues(header, name, [&](std::string_view value) {
		size_t start = 0;
		while (start <= value.size()) {
			size_t end = value.find(',', start);
			if (end == std::string_view::npos) end = value.size();
			std::string_view item = value.substr(start, end - start);
			while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
				item.remove_prefix(1);
			while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
				item.remove_suffix(1);
			if (AsciiEqualsIgnoreCase(item, token)) matched = true;
			if (end == value.size()) break;
			start = end + 1;
		}
	});
	return matched;
}

bool HeaderHasOnlyToken(std::string_view header, std::string_view name,
	std::string_view token)
{
	size_t tokenCount = 0;
	bool valid = true;
	const bool found = VisitHeaderValues(header, name, [&](std::string_view value) {
		size_t start = 0;
		while (start <= value.size()) {
			size_t end = value.find(',', start);
			if (end == std::string_view::npos) end = value.size();
			std::string_view item = value.substr(start, end - start);
			while (!item.empty() && (item.front() == ' ' || item.front() == '\t'))
				item.remove_prefix(1);
			while (!item.empty() && (item.back() == ' ' || item.back() == '\t'))
				item.remove_suffix(1);
			++tokenCount;
			if (!AsciiEqualsIgnoreCase(item, token)) valid = false;
			if (end == value.size()) break;
			start = end + 1;
		}
	});
	return found && valid && tokenCount == 1;
}

std::string RewriteDecodedFraming(std::string_view header, size_t bodyLength)
{
	std::string rewritten;
	size_t start = 0;
	while (start < header.size()) {
		size_t end = header.find('\n', start);
		if (end == std::string_view::npos) end = header.size();
		std::string_view line = header.substr(start, end - start);
		if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

		bool omit = false;
		const size_t colon = line.find(':');
		if (colon != std::string_view::npos) {
			std::string_view field = line.substr(0, colon);
			omit = AsciiEqualsIgnoreCase(field, "transfer-encoding") ||
				AsciiEqualsIgnoreCase(field, "content-length");
		}
		if (!omit && !line.empty()) {
			rewritten.append(line.data(), line.size());
			rewritten += "\r\n";
		}
		if (end == header.size()) break;
		start = end + 1;
	}
	rewritten += "Content-Length: " + std::to_string(bodyLength) + "\r\n";
	return rewritten;
}

bool WaitForSocket(int sock, bool wantRead, bool wantWrite, Deadline deadline)
{
	while (!g_crawl_shutdown) {
		auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
			deadline - SteadyClock::now());
		if (remaining.count() <= 0) {
			errno = ETIMEDOUT;
			return false;
		}

		// Poll shutdown at least four times per second, including on platforms
		// where signal() installs a restarting handler.
		remaining = std::min(remaining, std::chrono::microseconds(250000));
		struct timeval tv;
		tv.tv_sec = static_cast<time_t>(remaining.count() / 1000000);
		tv.tv_usec = static_cast<suseconds_t>(remaining.count() % 1000000);

		fd_set readSet;
		fd_set writeSet;
		FD_ZERO(&readSet);
		FD_ZERO(&writeSet);
		if (wantRead) FD_SET(sock, &readSet);
		if (wantWrite) FD_SET(sock, &writeSet);

		const int ready = select(sock + 1,
			wantRead ? &readSet : NULL,
			wantWrite ? &writeSet : NULL,
			NULL, &tv);
		if (ready > 0) return true;
		if (ready < 0 && errno != EINTR) return false;
	}

	errno = EINTR;
	return false;
}

bool SetNonBlocking(int sock)
{
	const int flags = fcntl(sock, F_GETFL, 0);
	return flags >= 0 && fcntl(sock, F_SETFL, flags | O_NONBLOCK) == 0;
}

int ReadWithDeadline(int sock, SSL *ssl, char *buffer, size_t length,
	Deadline deadline)
{
	while (!g_crawl_shutdown) {
		if (ssl) {
			const int ret = SSL_read(ssl, buffer, static_cast<int>(length));
			if (ret > 0) return ret;

			const int sslError = SSL_get_error(ssl, ret);
			if (sslError == SSL_ERROR_ZERO_RETURN) return 0;
			if (sslError == SSL_ERROR_WANT_READ) {
				if (!WaitForSocket(sock, true, false, deadline)) return -1;
				continue;
			}
			if (sslError == SSL_ERROR_WANT_WRITE) {
				if (!WaitForSocket(sock, false, true, deadline)) return -1;
				continue;
			}
			errno = EIO;
			return -1;
		}

		if (!WaitForSocket(sock, true, false, deadline)) return -1;
		const ssize_t ret = read(sock, buffer, length);
		if (ret >= 0) return static_cast<int>(ret);
		if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
	}

	errno = EINTR;
	return -1;
}

bool ReadExactWithDeadline(int sock, SSL *ssl, char *buffer, size_t length,
	Deadline deadline)
{
	size_t received = 0;
	while (received < length) {
		const int count = ReadWithDeadline(
			sock, ssl, buffer + received, length - received, deadline);
		if (count <= 0) return false;
		received += static_cast<size_t>(count);
	}
	return true;
}

bool ReadLineWithDeadline(int sock, SSL *ssl, std::string &line,
	Deadline deadline, size_t maxLength = 4096)
{
	line.clear();
	while (line.size() < maxLength) {
		char byte;
		if (!ReadExactWithDeadline(sock, ssl, &byte, 1, deadline)) return false;
		if (byte == '\n') {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			return true;
		}
		line.push_back(byte);
	}
	return false;
}

bool ParseChunkSize(const std::string &line, size_t *size)
{
	const size_t extension = line.find(';');
	size_t begin = 0;
	size_t end = extension == std::string::npos ? line.size() : extension;
	while (begin < end && std::isspace(static_cast<unsigned char>(line[begin]))) begin++;
	while (end > begin && std::isspace(static_cast<unsigned char>(line[end - 1]))) end--;
	if (begin == end) return false;

	size_t value = 0;
	for (size_t i = begin; i < end; i++) {
		const unsigned char byte = static_cast<unsigned char>(line[i]);
		int digit = -1;
		if (byte >= '0' && byte <= '9') digit = byte - '0';
		else if (byte >= 'a' && byte <= 'f') digit = byte - 'a' + 10;
		else if (byte >= 'A' && byte <= 'F') digit = byte - 'A' + 10;
		if (digit < 0 || value > (static_cast<size_t>(MAX_PAGE_BUF_SIZE) - digit) / 16)
			return false;
		value = value * 16 + static_cast<size_t>(digit);
	}
	*size = value;
	return true;
}

bool ReadChunkedBody(int sock, SSL *ssl, std::vector<char> &body,
	Deadline deadline)
{
	body.clear();
	body.reserve(DEFAULT_PAGE_BUF_SIZE);
	std::string line;
	for (;;) {
		if (!ReadLineWithDeadline(sock, ssl, line, deadline)) return false;
		size_t chunkSize = 0;
		if (!ParseChunkSize(line, &chunkSize) ||
			chunkSize > static_cast<size_t>(MAX_PAGE_BUF_SIZE) - body.size()) {
			return false;
		}

		if (chunkSize == 0) {
			size_t trailerBytes = 0;
			do {
				if (!ReadLineWithDeadline(sock, ssl, line, deadline)) return false;
				trailerBytes += line.size();
				if (trailerBytes > HEADER_BUF_SIZE) return false;
			} while (!line.empty());
			return true;
		}

		const size_t offset = body.size();
		body.resize(offset + chunkSize);
		if (!ReadExactWithDeadline(
			sock, ssl, body.data() + offset, chunkSize, deadline)) return false;
		if (!ReadLineWithDeadline(sock, ssl, line, deadline) || !line.empty()) return false;
	}
}

bool WriteWithDeadline(int sock, SSL *ssl, const char *buffer, size_t length,
	Deadline deadline)
{
	size_t written = 0;
	while (written < length && !g_crawl_shutdown) {
		if (ssl) {
			const int ret = SSL_write(ssl, buffer + written,
				static_cast<int>(length - written));
			if (ret > 0) {
				written += static_cast<size_t>(ret);
				continue;
			}

			const int sslError = SSL_get_error(ssl, ret);
			if (sslError == SSL_ERROR_WANT_READ) {
				if (!WaitForSocket(sock, true, false, deadline)) return false;
				continue;
			}
			if (sslError == SSL_ERROR_WANT_WRITE) {
				if (!WaitForSocket(sock, false, true, deadline)) return false;
				continue;
			}
			return false;
		}

		if (!WaitForSocket(sock, false, true, deadline)) return false;
		#ifdef MSG_NOSIGNAL
		const ssize_t ret = send(sock, buffer + written, length - written, MSG_NOSIGNAL);
		#else
		const ssize_t ret = write(sock, buffer + written, length - written);
		#endif
		if (ret > 0) {
			written += static_cast<size_t>(ret);
			continue;
		}
		if (ret < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
			continue;
		return false;
	}
	return written == length;
}

void CloseTransport(int &sock, SSL *&ssl)
{
	if (ssl) {
		SSL_free(ssl);
		ssl = NULL;
	}
	if (sock >= 0) {
		close(sock);
		sock = -1;
	}
}

bool EstablishTls(int sock, const char *host, SSL **result, Deadline deadline)
{
	SSL_CTX *context = SSL_CTX_new(TLS_client_method());
	if (!context) return false;
	if (SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) != 1 ||
		SSL_CTX_set_default_verify_paths(context) != 1) {
		SSL_CTX_free(context);
		return false;
	}
	SSL_CTX_set_verify(context, SSL_VERIFY_PEER, NULL);

	SSL *ssl = SSL_new(context);
	SSL_CTX_free(context);
	if (!ssl) return false;

	SSL_set_fd(ssl, sock);
	struct in_addr ipv4Address;
	if (inet_pton(AF_INET, host, &ipv4Address) == 1) {
		if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host) != 1) {
			SSL_free(ssl);
			return false;
		}
	} else {
		if (SSL_set_tlsext_host_name(ssl, host) != 1 || SSL_set1_host(ssl, host) != 1) {
			SSL_free(ssl);
			return false;
		}
	}
	while (!g_crawl_shutdown) {
		const int connected = SSL_connect(ssl);
		if (connected == 1 && SSL_get_verify_result(ssl) == X509_V_OK) {
			*result = ssl;
			return true;
		}

		const int error = SSL_get_error(ssl, connected);
		if (error == SSL_ERROR_WANT_READ) {
			if (WaitForSocket(sock, true, false, deadline)) continue;
		} else if (error == SSL_ERROR_WANT_WRITE) {
			if (WaitForSocket(sock, false, true, deadline)) continue;
		}
		break;
	}

	SSL_free(ssl);
	return false;
}

} // namespace

CHttp::CHttp()
{
}

CHttp::~CHttp()
{
}


	/*
         * Actually downloads the page, registering a hit (donation)
         *      If the fileBuf passed in is NULL, the url is downloaded and then
         *      freed; otherwise the necessary space is allocated for fileBuf.
         *      Returns size of download on success, 
			-1 on error is set,
	 		-2 out of ip block,
	 		-3 invalid host,
			-4 MIME is imag/xxx
	 		-300 on 301.
         */

int CHttp::Fetch(string strUrl, char **fileBuf, char **fileHeadBuf, char **location, int* nPSock )
{
	char *tmp, *url, *requestBuf, *pageBuf;
	const char *host, *path;
	int sock, bytesRead = 0, bufsize = REQUEST_BUF_SIZE;
	int ret = -1, tempSize;
	SSL *ssl = NULL;
	int port = 80;


	if (nPSock == NULL) return -1;
	if (fileBuf) *fileBuf = NULL;
	if (fileHeadBuf) *fileHeadBuf = NULL;
	if (location) *location = NULL;

	if( strUrl.empty() ){
		cout << "strUrl is NULL" << endl;
		return -1;
	}

	/* Copy the url passed in into a buffer we can work with, change, etc. */
/*
	url = (char*)malloc(strUrl.length()+1);
	if( url == NULL ){
		cout << "can not allocate enought memory for url" << endl;
		return -1;
	} else {
		memset(url, 0,strUrl.length()+1);
		memcpy(url, strUrl.c_str(), strUrl.length() );
	}
*/
	//pthread_mutex_lock(&mutexMemory);
	url = strdup(strUrl.c_str());
	//pthread_mutex_unlock(&mutexMemory);
	if( url == NULL ){
		cout << "!error: stdup() in Fetch()" << endl;
		return -1;
	}

	// parse the url
	CUrl u;
	if( u.ParseUrlEx(url) == false ){
		cout << "ParseUrlEx error in Fetch(): " << strUrl << endl;
		free(url);
		return -1;
	}

	host = u.m_sHost.c_str();
	path = u.m_sPath.c_str();
	if( u.m_nPort > 0 ) port = u.m_nPort;
	bool is_https = (u.m_eScheme == SCHEME_HTTPS);

	/* Compose a request string */
	//pthread_mutex_lock(&mutexMemory);
	requestBuf = (char*)malloc(bufsize);
	//pthread_mutex_unlock(&mutexMemory);
	if(requestBuf == NULL){
		if (url)
		{
			//pthread_mutex_lock(&mutexMemory);
			free(url); url=NULL;
			//pthread_mutex_unlock(&mutexMemory);
		}
		cout << "can not allocate enought memory for requestBuf" << endl;
		return -1;
	}
	requestBuf[0] = 0;

	if( strlen(path) < 1 ){
		/* The url has no '/' in it, assume the user is making a root-level
                 *      request */
		tempSize = strlen("GET /") + strlen(HTTP_VERSION) +2;
/*
		if( tempSize > bufsize ){
			free(url);
			free(requestBuf);
			cout << "tempSize larger than bufsize" << endl;
			return -1;
		}
*/

		if(checkBufSize(&requestBuf, &bufsize, tempSize) ||
			snprintf(requestBuf, bufsize, "GET / %s\r\n", 
			HTTP_VERSION) < 0 )
		{
			//pthread_mutex_lock(&mutexMemory);
			if (url)
			{
				 free(url); url=NULL;
			}
			if (requestBuf)
			{
				 free(requestBuf); requestBuf=NULL;
			}
			//pthread_mutex_unlock(&mutexMemory);
			cout << "1.checkBuffSize(&requestBuf..) error" << endl;
			return -1;
		}

	}else{
		tempSize = strlen("GET ") + strlen(path) + strlen(HTTP_VERSION) + 4;

		if(checkBufSize(&requestBuf, &bufsize, tempSize) ||
			snprintf(requestBuf, bufsize, "GET %s %s\r\n", 
			path, HTTP_VERSION) < 0)
		{

			//pthread_mutex_lock(&mutexMemory);
			if (url)
			{
				 free(url); url=NULL;
			}
			if (requestBuf)
			{
				 free(requestBuf); requestBuf=NULL;
			}
			//pthread_mutex_unlock(&mutexMemory);
			cout << "2._checkBuffSize(&requestBuf..) error" << endl;
			return -1;
		}

	}


	/* Use Host: even though 1.0 doesn't specify it.  Some servers
         *      won't play nice if we don't send Host, and it shouldn't hurt anything */
	string hostHeader = host;
	const bool nonDefaultPort =
		(is_https && port != DEFAULT_HTTPS_PORT) || (!is_https && port != DEFAULT_HTTP_PORT);
	if (nonDefaultPort) hostHeader += ":" + std::to_string(port);
	tempSize = (int)strlen("Host: ") + (int)hostHeader.size() + 3;/* +3 for "\r\n\0" */

	if(checkBufSize(&requestBuf, &bufsize, tempSize + 128)){
		//pthread_mutex_lock(&mutexMemory);
		if (url)
		{
			 free(url); url=NULL;
		}
		if (requestBuf)
		{
			 free(requestBuf); requestBuf=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);
		cout << "3._checkBuffSize(&requestBuf..) error" << endl;
		return -1;
	}

	strcat(requestBuf, "Host: ");
	strcat(requestBuf, hostHeader.c_str());
	strcat(requestBuf, "\r\n");

	if(!hideUserAgent && userAgent == NULL) {

		tempSize = (int)strlen("User-Agent: ") +
			(int)strlen(DEFAULT_USER_AGENT) + (int)strlen(VERSION) + 4;
		if(checkBufSize(&requestBuf, &bufsize, tempSize)) {
			//pthread_mutex_lock(&mutexMemory);
			if (url)
			{
			 	free(url); url=NULL;
			}
			if (requestBuf)
			{
			 	free(requestBuf); requestBuf=NULL;
			}
			//pthread_mutex_unlock(&mutexMemory);
			cout << "4._checkBuffSize(&requestBuf..) error" << endl;
			return -1;
		}
		strcat(requestBuf, "User-Agent: ");
		strcat(requestBuf, DEFAULT_USER_AGENT);
		strcat(requestBuf, "/");
		strcat(requestBuf, VERSION);
		strcat(requestBuf, "\r\n");

	} else if(!hideUserAgent) {

		tempSize = (int)strlen("User-Agent: ") + (int)strlen(userAgent) + 3;
		if(checkBufSize(&requestBuf, &bufsize, tempSize)) {

			//pthread_mutex_lock(&mutexMemory);
			if (url)
			{
			 	free(url); url=NULL;
			}
			if (requestBuf)
			{
			 	free(requestBuf); requestBuf=NULL;
			}
			//pthread_mutex_unlock(&mutexMemory);
			cout << "5._checkBuffSize(&requestBuf..) error" << endl;
			return -1;
		}
		strcat(requestBuf, "User-Agent: ");
		strcat(requestBuf, userAgent);
		strcat(requestBuf, "\r\n");
	}

	//tempSize = (int)strlen("Connection: Close\n\n");
	tempSize = (int)strlen("Connection: Keep-Alive\r\n\r\n");
	if(checkBufSize(&requestBuf, &bufsize, tempSize)) {
		//pthread_mutex_lock(&mutexMemory);
		if (url)
		{
		 	free(url); url=NULL;
		}
		if (requestBuf)
		{
		 	free(requestBuf); requestBuf=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);
		cout << "6._checkBuffSize(&requestBuf..) error" << endl;
		return -1;
	}


	//strcat(requestBuf, "Connection: Close\n\n");
	strcat(requestBuf, "Connection: Keep-Alive\r\n\r\n");


	/* Now free any excess memory allocated to the buffer */
	//pthread_mutex_lock(&mutexMemory);
	tmp = (char *)realloc(requestBuf, strlen(requestBuf) + 1);
	//pthread_mutex_unlock(&mutexMemory);
	if(tmp == NULL){
		//pthread_mutex_lock(&mutexMemory);
		if (url)
		{
		 	free(url); url=NULL;
		}
		if (requestBuf)
		{
		 	free(requestBuf); requestBuf=NULL;
		}
		//pthread_mutex_unlock(&mutexMemory);
		cout << "realloc for tmp error" << endl;
		return -1;
	}
	requestBuf = tmp;

	// A TLS session cannot be reconstructed over a socket retained from a
	// previous Fetch call, so HTTPS connections are intentionally not reused.
	if (is_https && *nPSock != -1) {
		close(*nPSock);
		*nPSock = -1;
	}

	bool reused_socket = *nPSock != -1;
	sock = reused_socket ? *nPSock : CreateSocket(host, port);
	if (sock < 0) {
		const int result = sock == -2 ? -2 : -3;
		free(url);
		free(requestBuf);
		return result;
	}

	if (!SetNonBlocking(sock)) {
		close(sock);
		*nPSock = -1;
		free(url);
		free(requestBuf);
		return -1;
	}

	if (is_https && !EstablishTls(sock, host, &ssl, MakeDeadline())) {
		CloseTransport(sock, ssl);
		*nPSock = -1;
		free(url);
		free(requestBuf);
		return -1;
	}

	bool request_sent = WriteWithDeadline(
		sock, ssl, requestBuf, strlen(requestBuf), MakeDeadline());
	if (!request_sent && reused_socket && !is_https) {
		// A server may close an idle keep-alive socket between requests. Retry
		// once on a fresh connection before reporting a fetch failure.
		CloseTransport(sock, ssl);
		*nPSock = -1;
		reused_socket = false;
		sock = CreateSocket(host, port);
		request_sent = sock >= 0 && SetNonBlocking(sock) && WriteWithDeadline(
			sock, NULL, requestBuf, strlen(requestBuf), MakeDeadline());
	}
	if (!request_sent) {
		CloseTransport(sock, ssl);
		*nPSock = -1;
		free(url);
		free(requestBuf);
		return -1;
	}

	//pthread_mutex_lock(&mutexMemory);
	if (url)
	{
		free(url); url=NULL;
	}
	if (requestBuf)
	{
		free(requestBuf); requestBuf=NULL;
	}
	//pthread_mutex_unlock(&mutexMemory);


	char headerBuf[HEADER_BUF_SIZE];
	/* Grab enough of the response to get the metadata */
	memset( headerBuf,0,HEADER_BUF_SIZE );
	//cout << "old sock is " << sock << endl;
	ret = read_header(sock, headerBuf, ssl);
	//cout << "ret = " << ret << endl;
	if(ret < 0) { 
		CloseTransport(sock, ssl);
		*nPSock = -1;
		if (reused_socket && !g_crawl_shutdown) {
			return Fetch(strUrl, fileBuf, fileHeadBuf, location, nPSock);
		}
		return -1;
	}

	//cout << headerBuf << endl;
	if( strlen(headerBuf) == 0 ){
		cout << "strlen(headerBuf) = 0" << headerBuf << endl;
		cout << "strUrl: " << strUrl << endl << endl;;
		CloseTransport(sock, ssl);
                *nPSock = -1;
		return -1;
	}

	CPage iPage;
	iPage.ParseHeaderInfo(headerBuf);
	if (iPage.m_nStatusCode == -1)
	{
		CloseTransport(sock, ssl);
		*nPSock = -1;
		cout << "headerBuf: " << headerBuf << endl;
		cout << "!header error: not find HTTP" << endl;
		return -1;
	}

	#ifdef DEBUG	// http return code
		cout <<"######Http return code: ######" << endl << i << endl;
	#endif


	// deal with http://net.cs.pku.edu.cn/~cnds
	if (iPage.m_nStatusCode == 301 || iPage.m_nStatusCode == 302 ||
		iPage.m_nStatusCode == 303 || iPage.m_nStatusCode == 307 ||
		iPage.m_nStatusCode == 308)
	{
		if (iPage.m_sLocation.empty() || iPage.m_sLocation.size()>URL_LEN || !location)
		{	
			CloseTransport(sock, ssl);
			*nPSock = -1;
			cout << headerBuf << endl;
			cout << "!error: Location" << endl;
			return -1;
		} else{
			//pthread_mutex_lock(&mutexMemory);
			char *loc=strdup(iPage.m_sLocation.c_str());
			//pthread_mutex_unlock(&mutexMemory);
			*location = loc;
			CloseTransport(sock, ssl);
			*nPSock = -1;
			return -300;
		}
	}

	if(iPage.m_nStatusCode<200 || iPage.m_nStatusCode>299 ){
		CloseTransport(sock, ssl);
		*nPSock = -1;
		cout << "!header code = " << iPage.m_nStatusCode << endl;
		return -1;
	}

	// when crawling images for ImgSE, remember to comment the paragraph
	// when crawling plain text for SE, remember to open the paragraph
	// paragraph begin
	if( iPage.m_sContentType.find("image") != string::npos ){ // 
		CloseTransport(sock, ssl);
		*nPSock = -1;
		return -4;
        }
	// paragraph end

	const bool noBodyStatus = iPage.m_nStatusCode == 204 || iPage.m_nStatusCode == 205;
	const bool hasTransferEncoding = HasHeaderField(headerBuf, "transfer-encoding");
	const bool isChunked = !noBodyStatus &&
		HeaderHasOnlyToken(headerBuf, "transfer-encoding", "chunked");
	const bool hasDeclaredContentLength = HasHeaderField(headerBuf, "content-length");
	if ((hasTransferEncoding && !isChunked) ||
		(hasTransferEncoding && hasDeclaredContentLength)) {
		CloseTransport(sock, ssl);
		*nPSock = -1;
		cout << "!error: unsupported or ambiguous Transfer-Encoding" << endl;
		return -1;
	}
	const bool hasContentLength = !isChunked &&
		(noBodyStatus || hasDeclaredContentLength);
	if (hasDeclaredContentLength && iPage.m_nContentLength < 0)
	{
		CloseTransport(sock, ssl);
		*nPSock = -1;
		cout << headerBuf << endl;
		cout << "!error: Content-length" << endl;
		return -1;
	}

	if (hasContentLength && iPage.m_nContentLength > MAX_PAGE_BUF_SIZE)
	{
		cout << "the page discarded due to its size " 
			<< iPage.m_nContentLength 
			<< " is larger than " << MAX_PAGE_BUF_SIZE << endl;
		CloseTransport(sock, ssl);
		*nPSock = -1;
		return -1;
	}
	const size_t expectedLength = hasContentLength
		? static_cast<size_t>(noBodyStatus ? 0 : iPage.m_nContentLength)
		: 0;
	size_t capacity = hasContentLength
		? std::max<size_t>(expectedLength, 1)
		: static_cast<size_t>(DEFAULT_PAGE_BUF_SIZE);
	capacity = std::min<size_t>(capacity, MAX_PAGE_BUF_SIZE);

	#ifdef DEBUG	// http content length
		cout <<"######Content length: ######" << endl
		     << (hasContentLength ? iPage.m_nContentLength : -1) << endl;
	#endif

	pageBuf = (char *)malloc(capacity + 1);
	if(pageBuf == NULL){
		CloseTransport(sock, ssl);
		*nPSock = -1;
		cout << "malloc for pageBuf" << endl;
		return -1;
	}
	
	/* Begin reading the body of the file */
	auto failBodyRead = [&](const char* message) {
		CloseTransport(sock, ssl);
		*nPSock = -1;
		free(pageBuf);
		pageBuf = NULL;
		cout << message << endl;
		return -1;
	};

	const Deadline body_deadline = MakeDeadline();
	if (isChunked) {
		std::vector<char> decodedBody;
		if (!ReadChunkedBody(sock, ssl, decodedBody, body_deadline)) {
			return failBodyRead(
				g_crawl_shutdown ? "chunked response read cancelled" :
				"invalid or incomplete chunked response body");
		}
		free(pageBuf);
		capacity = std::max<size_t>(decodedBody.size(), 1);
		pageBuf = static_cast<char *>(malloc(capacity + 1));
		if (!pageBuf) return failBodyRead("malloc() failed for decoded response body");
		if (!decodedBody.empty()) {
			memcpy(pageBuf, decodedBody.data(), decodedBody.size());
		}
		bytesRead = static_cast<int>(decodedBody.size());
	} else {
		for(;;){
			if (hasContentLength && static_cast<size_t>(bytesRead) >= expectedLength) break;
			if (!hasContentLength && static_cast<size_t>(bytesRead) == capacity) {
			if (capacity >= static_cast<size_t>(MAX_PAGE_BUF_SIZE)) {
				return failBodyRead("the page was discarded because it exceeded the size limit");
			}
			const size_t newCapacity = std::min<size_t>(
				capacity * 2, static_cast<size_t>(MAX_PAGE_BUF_SIZE));
			char* grown = (char*)realloc(pageBuf, newCapacity + 1);
			if (!grown) return failBodyRead("realloc() failed while reading the page");
			pageBuf = grown;
			capacity = newCapacity;
		}

			const size_t available = hasContentLength
				? expectedLength - static_cast<size_t>(bytesRead)
				: capacity - static_cast<size_t>(bytesRead);
			ret = ReadWithDeadline(
				sock, ssl, pageBuf + bytesRead, available, body_deadline);
			if (ret < 0) return failBodyRead(
				g_crawl_shutdown ? "response body read cancelled" :
				"timed out or failed while reading the response body");

		if(ret == 0) {
			if (hasContentLength && static_cast<size_t>(bytesRead) < expectedLength)
				return failBodyRead("the response body was shorter than Content-Length");
			break;
		}
			bytesRead += ret;
		}
	}

	/*
	 * The download buffer is too large.  Trim off the safety padding.
	*/

	//pthread_mutex_lock(&mutexMemory);
	char *trimmedPage = (char *)realloc(pageBuf, bytesRead+1);
	//pthread_mutex_unlock(&mutexMemory);
	if(trimmedPage == NULL){
		CloseTransport(sock, ssl);
		*nPSock = -1;
		free(pageBuf); pageBuf=NULL;
		cout << "2.realloc()" << endl;
		return -1;
	}
	pageBuf = trimmedPage;


	pageBuf[bytesRead] = '\0';


	if(fileBuf == NULL){	/* They just wanted us to "hit" the url */
		if (pageBuf)
		{
			//pthread_mutex_lock(&mutexMemory);
			free(pageBuf); pageBuf=NULL;
			//pthread_mutex_unlock(&mutexMemory);
		}
	}else if (fileHeadBuf != NULL) {

			const string outputHeader = isChunked
				? RewriteDecodedFraming(headerBuf, static_cast<size_t>(bytesRead))
				: string(headerBuf);
			char *tmp;
		//tmp = (char *)malloc(HEADER_BUF_SIZE);
		//pthread_mutex_lock(&mutexMemory);
			tmp = (char *)malloc(outputHeader.size() + 1);
		//pthread_mutex_unlock(&mutexMemory);
			if(tmp == NULL){
				CloseTransport(sock, ssl);
				*nPSock = -1;
			if (pageBuf)
			{
				//pthread_mutex_lock(&mutexMemory);
				free(pageBuf); pageBuf=NULL;
				//pthread_mutex_unlock(&mutexMemory);
			}
			cout << "malloc() for headerBuf" << endl;
                	return -1;
        	}
			//memcpy( tmp, headerBuf, HEADER_BUF_SIZE-1 );
				memcpy(tmp, outputHeader.c_str(), outputHeader.size() + 1);
			*fileHeadBuf = tmp;

			*fileBuf = pageBuf;
		} else {
			free(pageBuf);
			CloseTransport(sock, ssl);
			*nPSock = -1;
			return -1;
		}

		const bool connection_close = HeaderHasToken(headerBuf, "connection", "close");
		if (is_https || (!hasContentLength && !isChunked) || connection_close) {
			CloseTransport(sock, ssl);
			*nPSock = -1;
		} else {
			*nPSock = sock;
		}
		return bytesRead;
}
	
int CHttp::CreateSocket(const char *host, int port)
{
	int sock;		// Socket descriptor
	struct sockaddr_in sa;	// Socket address


	unsigned long   inaddr;
	int ret;

	CUrl url;
	char *ip = url.GetIpByHost(host);

	if( ip == NULL ){ // gethostbyname() error in GetIpByHost()
		//cout << "invalid host: " << host << endl;
		return -1;

	} else {
		// filter ip (decide whether it is inside the ip block)
		if( url.IsValidIp(ip) ){
			// inside
			inaddr = (unsigned long)inet_addr(ip);

			if( inaddr == INADDR_NONE ){
				// release the buffer, be careful
				//pthread_mutex_lock(&mutexMemory);
				delete [] ip; ip = NULL;
				//pthread_mutex_unlock(&mutexMemory);
				cout << "invalid ip " << ip << endl;
				return -1;
			}

			memcpy((char *)&sa.sin_addr, (char *)&inaddr, sizeof(inaddr));

			// release the buffer, be carful
			//pthread_mutex_lock(&mutexMemory);
			delete [] ip; ip = NULL;
			//pthread_mutex_unlock(&mutexMemory);

		} else { // out of ip block
			// release the buffer, be carful
			//pthread_mutex_lock(&mutexMemory);
			delete [] ip; ip = NULL;
			//pthread_mutex_unlock(&mutexMemory);
			//cout << "out of ip block: " << host << endl;
			return -2;
		}
	}


	/* Copy host address from hostent to (server) socket address */
	sa.sin_family = AF_INET;		
	sa.sin_port = htons(port);	/* Put portnum into sockaddr */

	sock = -1;
	sock = socket(AF_INET, SOCK_STREAM, 0);
	if(sock < 0 ) { 
		cout << "socket() in CreateSocket" << endl;
		return -1;
	}

	int optval = 1;
  	if (setsockopt (sock, SOL_SOCKET, SO_REUSEADDR,
		(char *)&optval, sizeof (optval)) < 0){

		cout << "setsockopt() in CreateSocket" << endl;
		close(sock);
		return -1;
	}

        //ret = connect(sock, (struct sockaddr *)&sa, sizeof(sa));
        ret = nonb_connect(sock, (struct sockaddr *)&sa, DEFAULT_TIMEOUT);
        if(ret == -1) { 
		cout << "nonb_connect() in CreateSocket" << endl;
		close(sock);
		return -1; 
	}

        return sock;
}
		

int CHttp::read_header(int sock, char *headerPtr, SSL *ssl)
{
	int bytesRead = 0;
	int newlines = 0;
	const Deadline deadline = MakeDeadline();
	while (newlines != 2 && bytesRead < HEADER_BUF_SIZE - 1) {
		const int readCount = ReadWithDeadline(sock, ssl, headerPtr, 1, deadline);
		if (readCount <= 0) return -1;

		bytesRead++;
		if (*headerPtr == '\r') {
			headerPtr++;
			continue;
		}
		if (*headerPtr == '\n') newlines++;
		else newlines = 0;
		headerPtr++;
	}

	if (newlines != 2 || bytesRead < 2) return -1;
	// Retain the first line ending for compatibility with Tianwang records.
	headerPtr -= 2;
	*headerPtr = '\0';
	return bytesRead;
}

/*
 *function nonblocking connect
 *parameter sec is the second of timing out
 */

int CHttp::nonb_connect(int sockfd,struct sockaddr* sa,int sec)
{
	if (!SetNonBlocking(sockfd)) return -1;
	if (connect(sockfd, sa, sizeof(struct sockaddr)) == 0) return 0;
	if (errno != EINPROGRESS && errno != EWOULDBLOCK) return -1;

	const int seconds = sec >= 0 ? std::max(sec, 1) : DEFAULT_TIMEOUT;
	const Deadline deadline = SteadyClock::now() + std::chrono::seconds(seconds);
	if (!WaitForSocket(sockfd, false, true, deadline)) return -1;

	int socketError = 0;
	socklen_t errorLength = sizeof(socketError);
	if (getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &socketError, &errorLength) < 0 ||
		socketError != 0) {
		if (socketError != 0) errno = socketError;
		return -1;
	}
	return 0;
}

	/*
	 * Determines if the given NULL-terminated buffer is large enough to
	 *      concatenate the given number of characters.  If not, it attempts to
	 *      grow the buffer to fit.
	 * Returns:
	 *      0 on success, or
	 *      -1 on error (original buffer is unchanged).
	 */

int CHttp::checkBufSize(char **buf, int *bufsize, int more)
{
	char *tmp;
	int roomLeft = *bufsize - (strlen(*buf) + 1);

	if(roomLeft > more) return 0;

	//pthread_mutex_lock(&mutexMemory);
	tmp = (char *)realloc(*buf, *bufsize + more + 1);
	//pthread_mutex_unlock(&mutexMemory);
	if(tmp == NULL) return -1;

	*buf = tmp;
	*bufsize += more + 1;
	return 0;
}
