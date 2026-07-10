#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/socket.h>
#include <unistd.h>

#include "Http.h"
#include "Page.h"
#include "Url.h"

std::vector<std::string> vsUnreachHost;
std::set<std::string> setVisitedUrlMD5;
std::map<unsigned long, unsigned long> mapIpBlock;
pthread_mutex_t mutexMemory = PTHREAD_MUTEX_INITIALIZER;
volatile sig_atomic_t g_crawl_shutdown = 0;

extern int timeout;

namespace {

int passed = 0;
int failed = 0;
int skipped = 0;

void CancelHandler(int) {
    g_crawl_shutdown = 1;
}

void Check(const std::string& name, bool condition) {
    if (condition) {
        std::cout << "  PASS: " << name << '\n';
        passed++;
    } else {
        std::cerr << "  FAIL: " << name << '\n';
        failed++;
    }
}

void Skip(const std::string& reason) {
    std::cout << "  SKIP: " << reason << '\n';
    skipped++;
}

void SendAll(int socket, const std::string& value) {
    size_t sent = 0;
    while (sent < value.size()) {
#ifdef MSG_NOSIGNAL
        const ssize_t count = send(socket, value.data() + sent,
                                   value.size() - sent, MSG_NOSIGNAL);
#else
        const ssize_t count = send(socket, value.data() + sent,
                                   value.size() - sent, 0);
#endif
        if (count <= 0) return;
        sent += static_cast<size_t>(count);
    }
}

void ReadRequest(int socket) {
    std::string request;
    char buffer[512];
    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 8192) {
        const ssize_t count = recv(socket, buffer, sizeof(buffer), 0);
        if (count <= 0) return;
        request.append(buffer, static_cast<size_t>(count));
    }
}

class LoopbackServer {
public:
    explicit LoopbackServer(std::function<void(int)> handler, int connection_count = 1) {
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) return;

        int enabled = 1;
        setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
            listen(listener_, 1) < 0) {
            close(listener_);
            listener_ = -1;
            return;
        }

        socklen_t length = sizeof(address);
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) < 0) {
            close(listener_);
            listener_ = -1;
            return;
        }
        port_ = ntohs(address.sin_port);

        worker_ = std::thread([this, handler = std::move(handler), connection_count] {
            for (int i = 0; i < connection_count; i++) {
                const int client = accept(listener_, nullptr, nullptr);
                if (client < 0) return;
                handler(client);
                close(client);
            }
        });
    }

    ~LoopbackServer() {
        if (listener_ >= 0) {
            shutdown(listener_, SHUT_RDWR);
            close(listener_);
            listener_ = -1;
        }
        if (worker_.joinable()) worker_.join();
    }

    bool Ready() const { return listener_ >= 0 && port_ != 0; }
    int Port() const { return port_; }

private:
    int listener_ = -1;
    int port_ = 0;
    std::thread worker_;
};

SSL_CTX* CreateSelfSignedContext() {
    SSL_CTX* context = SSL_CTX_new(TLS_server_method());
    EVP_PKEY_CTX* keyContext = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    EVP_PKEY* key = nullptr;
    X509* certificate = nullptr;
    bool valid = context && keyContext &&
        EVP_PKEY_keygen_init(keyContext) == 1 &&
        EVP_PKEY_CTX_set_rsa_keygen_bits(keyContext, 2048) == 1 &&
        EVP_PKEY_keygen(keyContext, &key) == 1;
    if (valid) {
        certificate = X509_new();
        valid = certificate && X509_set_version(certificate, 2) == 1 &&
            ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1) == 1 &&
            X509_gmtime_adj(X509_get_notBefore(certificate), 0) &&
            X509_gmtime_adj(X509_get_notAfter(certificate), 3600) &&
            X509_set_pubkey(certificate, key) == 1;
    }
    if (valid) {
        X509_NAME* name = X509_get_subject_name(certificate);
        valid = name && X509_NAME_add_entry_by_txt(
            name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0) == 1 &&
            X509_set_issuer_name(certificate, name) == 1 &&
            X509_sign(certificate, key, EVP_sha256()) > 0 &&
            SSL_CTX_use_certificate(context, certificate) == 1 &&
            SSL_CTX_use_PrivateKey(context, key) == 1;
    }

    X509_free(certificate);
    EVP_PKEY_free(key);
    EVP_PKEY_CTX_free(keyContext);
    if (!valid) {
        SSL_CTX_free(context);
        return nullptr;
    }
    return context;
}

class SelfSignedTlsServer {
public:
    explicit SelfSignedTlsServer(int connectionCount = 1)
        : context_(CreateSelfSignedContext()) {
        if (!context_) return;
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) return;

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 ||
            listen(listener_, 1) < 0) {
            close(listener_);
            listener_ = -1;
            return;
        }
        socklen_t length = sizeof(address);
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) < 0) {
            close(listener_);
            listener_ = -1;
            return;
        }
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this, connectionCount] {
            for (int connection = 0; connection < connectionCount; connection++) {
                const int client = accept(listener_, nullptr, nullptr);
                if (client < 0) return;
                SSL* ssl = SSL_new(context_);
                if (ssl) {
                    SSL_set_fd(ssl, client);
                    if (SSL_accept(ssl) == 1) {
                        char request[2048];
                        SSL_read(ssl, request, sizeof(request));
                        const std::string response =
                            "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n"
                            "Content-Length: 5\r\nConnection: close\r\n\r\nhello";
                        size_t sent = 0;
                        while (sent < response.size()) {
                            const int count = SSL_write(
                                ssl, response.data() + sent,
                                static_cast<int>(response.size() - sent));
                            if (count <= 0) break;
                            sent += static_cast<size_t>(count);
                        }
                        SSL_shutdown(ssl);
                    }
                    SSL_free(ssl);
                }
                close(client);
            }
        });
    }

    ~SelfSignedTlsServer() {
        if (listener_ >= 0) {
            shutdown(listener_, SHUT_RDWR);
            close(listener_);
        }
        if (worker_.joinable()) worker_.join();
        SSL_CTX_free(context_);
    }

    bool Ready() const { return context_ && listener_ >= 0 && port_ != 0; }
    int Port() const { return port_; }

    bool WriteCertificate(const char* path) const {
        FILE* file = std::fopen(path, "w");
        if (!file) return false;
        const bool written = PEM_write_X509(file, SSL_CTX_get0_certificate(context_)) == 1;
        std::fclose(file);
        return written;
    }

private:
    SSL_CTX* context_ = nullptr;
    int listener_ = -1;
    int port_ = 0;
    std::thread worker_;
};

int FetchHost(const std::string& host, int port, bool tls, char** body,
              char** header, char** location, int* socket) {
    CHttp http;
    return http.Fetch(std::string(tls ? "https" : "http") +
        "://" + host + ":" + std::to_string(port) + "/fixture",
        body, header, location, socket);
}

int Fetch(int port, bool tls, char** body, char** header, char** location, int* socket) {
    return FetchHost("127.0.0.1", port, tls, body, header, location, socket);
}

void FreeFetchResult(char* body, char* header, char* location, int socket) {
    free(body);
    free(header);
    free(location);
    if (socket >= 0) close(socket);
}

void TestExactContentLengthReturnsImmediately() {
    LoopbackServer server([](int client) {
        ReadRequest(client);
        const std::string response =
            "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nX-Fixture: " +
            std::string(2048, 'x') +
            "\r\nContent-Length:5\r\nConnection: close\r\n\r\nhello";
        SendAll(client, response);
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    });
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    const auto start = std::chrono::steady_clock::now();
    const int result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    Check("exact Content-Length body succeeds", result == 5 && body &&
          std::string(body, 5) == "hello");
    Check("exact Content-Length does not wait for peer close",
          elapsed < std::chrono::milliseconds(800));
    Check("Connection: close socket is not reused", socket == -1);
    FreeFetchResult(body, header, location, socket);
}

void TestTruncatedContentLengthFails() {
    LoopbackServer server([](int client) {
        ReadRequest(client);
        SendAll(client,
            "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n"
            "Content-Length: 10\r\nConnection: close\r\n\r\nshort");
    });
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    const int result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    Check("shorter-than-declared body fails", result < 0 && socket == -1);
    FreeFetchResult(body, header, location, socket);
}

void TestChunkedBodyIsDecoded() {
    LoopbackServer server([](int client) {
        ReadRequest(client);
        SendAll(client,
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
            "Transfer-Encoding:chunked\r\nConnection: Keep-Alive\r\n\r\n"
            "5\r\nhello\r\n6;fixture=yes\r\n world\r\n"
            "0\r\nX-Fixture: complete\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    });
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    const auto start = std::chrono::steady_clock::now();
    const int result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    Check("chunked body and extensions are decoded",
          result == 11 && body && std::string(body, 11) == "hello world");
    Check("decoded chunked headers use Content-Length framing",
          header && std::string(header).find("Transfer-Encoding") == std::string::npos &&
          std::string(header).find("Content-Length: 11") != std::string::npos);
    Check("chunked terminator does not wait for peer close",
          elapsed < std::chrono::milliseconds(1000));
    Check("fully consumed chunked connection remains reusable", socket >= 0);
    FreeFetchResult(body, header, location, socket);
}

void TestUnsupportedTransferCodingFails() {
    auto verify = [](const std::string& transferEncoding, const std::string& name,
                     bool includeContentLength) {
        LoopbackServer server([transferEncoding, includeContentLength](int client) {
            ReadRequest(client);
            SendAll(client,
                "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                "Transfer-Encoding: " + transferEncoding +
                (includeContentLength ? "\r\nContent-Length: 5" : "") +
                "\r\nConnection: close\r\n\r\n0\r\n\r\n");
        });
        if (!server.Ready()) {
            Skip("loopback bind is unavailable");
            return;
        }

        char* body = nullptr;
        char* header = nullptr;
        char* location = nullptr;
        int socket = -1;
        const int result = Fetch(
            server.Port(), false, &body, &header, &location, &socket);
        Check(name, result < 0 && socket == -1);
        FreeFetchResult(body, header, location, socket);
    };

    verify("gzip, chunked", "unsupported transfer-coding before chunked is rejected", false);
    verify("chunked, gzip", "transfer-coding after chunked is rejected", false);
    verify("chunked, chunked", "duplicate chunked transfer-coding is rejected", false);
    verify("chunked", "Transfer-Encoding with Content-Length is rejected", true);
}

void TestExtensionHeaderDoesNotFrameBody() {
    LoopbackServer server([](int client) {
        ReadRequest(client);
        SendAll(client,
            "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n"
            "X-Content-Length: 99\r\nConnection: close\r\n\r\nhello");
    });
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    const int result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    Check("extension header is not mistaken for Content-Length",
          result == 5 && body && std::string(body, 5) == "hello");
    FreeFetchResult(body, header, location, socket);
}

void TestNoBodyStatusReturnsImmediately() {
    LoopbackServer server([](int client) {
        ReadRequest(client);
        SendAll(client,
            "HTTP/1.1 204 No Content\r\nConnection: Keep-Alive\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    });
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    const auto start = std::chrono::steady_clock::now();
    const int result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    Check("204 response has an empty body", result == 0 && body && *body == '\0');
    Check("204 response does not wait for peer close",
          elapsed < std::chrono::milliseconds(1000));
    Check("204 keep-alive connection remains reusable", socket >= 0);
    FreeFetchResult(body, header, location, socket);
}

void TestModernRedirectStatus() {
    LoopbackServer server([](int client) {
        ReadRequest(client);
        SendAll(client,
            "HTTP/1.1 308 Permanent Redirect\r\nLocation:/next\r\n"
            "Content-Length:0\r\nConnection: close\r\n\r\n");
    });
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    const int result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    Check("HTTP 308 redirect returns its exact Location",
          result == -300 && location && std::string(location) == "/next" && socket == -1);
    FreeFetchResult(body, header, location, socket);
}

void TestLongUrlParsing() {
    const std::string path = "/" + std::string(600, 'a') + "?q=value#fragment";
    CUrl url;
    const bool parsed = url.ParseUrlEx("https://example.test:8443" + path);
    Check("long URL path is not truncated",
          parsed && url.m_sPath.size() == 609 &&
          url.m_sPath == path.substr(0, path.find('#')));
    Check("explicit HTTPS port is preserved", parsed && url.m_nPort == 8443);
    Check("URL fragments are removed from resource identity",
          parsed && url.m_sUrl.find('#') == std::string::npos);
    CUrl invalid;
    Check("invalid characters anywhere in a hostname are rejected",
          !invalid.ParseUrlEx("http://example.test!invalid/path"));
    CUrl shortHost;
    Check("short valid hostnames are accepted",
          shortHost.ParseUrlEx("http://a.co/path") && shortHost.m_sHost == "a.co");
    CPage page;
    Check("valid repeated path slashes are not filtered",
          !page.IsFilterLink("http://example.test/a//b"));

    const std::string prefix = "http://example.test";
    const std::string boundaryUrl =
        prefix + "/" + std::string(URL_LEN - prefix.size() - 1, 'b');
    CUrl boundary;
    Check("URL_LEN bytes are accepted without truncation",
          boundary.ParseUrlEx(boundaryUrl) && boundary.m_sUrl == boundaryUrl &&
          boundary.m_sPath.size() == URL_LEN - prefix.size());
    CUrl oversized;
    Check("URLs longer than URL_LEN are rejected",
          !oversized.ParseUrlEx(boundaryUrl + "x"));
}

void TestDnsResolution() {
    CUrl url;
    char* address = url.GetIpByHost("localhost");
    Check("bounded DNS resolver returns an IPv4 address",
          address != nullptr && std::strlen(address) > 0);
    delete [] address;
}

void TestStaleKeepAliveRetries() {
    LoopbackServer server([](int client) {
        ReadRequest(client);
        SendAll(client,
            "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n"
            "Content-Length: 5\r\nConnection: Keep-Alive\r\n\r\nhello");
    }, 2);
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    int result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    Check("keep-alive response retains the socket", result == 5 && socket >= 0);
    free(body);
    free(header);
    free(location);
    body = header = location = nullptr;

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    result = Fetch(server.Port(), false, &body, &header, &location, &socket);
    Check("stale keep-alive socket retries on a fresh connection",
          result == 5 && body && std::string(body, 5) == "hello");
    FreeFetchResult(body, header, location, socket);
}

void TestTlsHandshakeCanBeCancelled() {
    LoopbackServer server([](int) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    });
    if (!server.Ready()) {
        Skip("loopback bind is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    g_crawl_shutdown = 0;
    std::thread cancel([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        raise(SIGUSR1);
    });

    const auto start = std::chrono::steady_clock::now();
    const int result = Fetch(server.Port(), true, &body, &header, &location, &socket);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    cancel.join();
    g_crawl_shutdown = 0;

    Check("stalled TLS handshake is cancelled", result < 0 && socket == -1);
    Check("TLS cancellation is observed promptly",
          elapsed < std::chrono::milliseconds(1200));
    FreeFetchResult(body, header, location, socket);
}

void TestUntrustedTlsCertificateIsRejected() {
    SelfSignedTlsServer server;
    if (!server.Ready()) {
        Skip("self-signed TLS fixture is unavailable");
        return;
    }

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    const int result = Fetch(server.Port(), true, &body, &header, &location, &socket);
    Check("self-signed TLS certificate is rejected", result < 0 && socket == -1);
    FreeFetchResult(body, header, location, socket);
}

void TestTrustedTlsHostnameVerification() {
    SelfSignedTlsServer server(2);
    if (!server.Ready()) {
        Skip("trusted TLS identity fixture is unavailable");
        return;
    }

    char certificatePath[] = "/tmp/tse-test-ca-XXXXXX";
    const int certificateFd = mkstemp(certificatePath);
    if (certificateFd < 0) {
        Skip("temporary CA file is unavailable");
        return;
    }
    close(certificateFd);
    if (!server.WriteCertificate(certificatePath)) {
        unlink(certificatePath);
        Skip("temporary CA certificate could not be written");
        return;
    }

    const char* previousValue = std::getenv("SSL_CERT_FILE");
    const bool hadPreviousValue = previousValue != nullptr;
    const std::string previous = previousValue ? previousValue : "";
    setenv("SSL_CERT_FILE", certificatePath, 1);

    char* body = nullptr;
    char* header = nullptr;
    char* location = nullptr;
    int socket = -1;
    int result = FetchHost(
        "localhost", server.Port(), true, &body, &header, &location, &socket);
    Check("trusted TLS certificate with matching hostname succeeds",
          result == 5 && body && std::string(body, 5) == "hello");
    FreeFetchResult(body, header, location, socket);

    body = header = location = nullptr;
    socket = -1;
    result = FetchHost(
        "127.0.0.1", server.Port(), true, &body, &header, &location, &socket);
    Check("trusted TLS certificate with mismatched hostname is rejected",
          result < 0 && socket == -1);
    FreeFetchResult(body, header, location, socket);

    if (hadPreviousValue) setenv("SSL_CERT_FILE", previous.c_str(), 1);
    else unsetenv("SSL_CERT_FILE");
    unlink(certificatePath);
}

} // namespace

int main() {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, CancelHandler);
    timeout = 2;

    std::cout << "\n=== TSE HTTP Client Tests ===\n\n";
    TestExactContentLengthReturnsImmediately();
    TestTruncatedContentLengthFails();
    TestChunkedBodyIsDecoded();
    TestUnsupportedTransferCodingFails();
    TestExtensionHeaderDoesNotFrameBody();
    TestNoBodyStatusReturnsImmediately();
    TestModernRedirectStatus();
    TestStaleKeepAliveRetries();
    TestTlsHandshakeCanBeCancelled();
    TestUntrustedTlsCertificateIsRejected();
    TestTrustedTlsHostnameVerification();
    TestLongUrlParsing();
    TestDnsResolution();
    std::cout << "\n=== Results: " << passed << " passed, "
              << failed << " failed, " << skipped << " skipped ===\n\n";
    if (skipped > 0 && failed == 0) return 77;
    return failed == 0 ? 0 : 1;
}
