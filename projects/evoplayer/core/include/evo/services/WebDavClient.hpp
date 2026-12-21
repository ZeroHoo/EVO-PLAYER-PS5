#ifndef EVO_WEBDAV_CLIENT_HPP
#define EVO_WEBDAV_CLIENT_HPP

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace evo {

struct WebDavFileEntry {
    std::string name;
    std::string fullPath;  // decoded server path starting with '/'
    bool isDirectory = false;
    int64_t size = 0;
    time_t modifyTime = 0;
};

struct WebDavHttpResponse {
    int statusCode = 0;
    std::string location;
    std::string contentType;
    std::vector<uint8_t> body;
};

class WebDavClient {
public:
    static constexpr size_t kMaxPropfindBytes = 8u * 1024u * 1024u;
    static constexpr int kMaxRedirects = 5;

    WebDavClient();
    ~WebDavClient();

    void configure(const std::string& host, int port, bool useTls,
                   const std::string& user = "",
                   const std::string& pass = "",
                   int timeoutSec = 6);
    void disconnect();

    /* Tests reachability, auth, WebDAV support and directory existence via
     * PROPFIND Depth: 0 (with Depth: 1 fallback if a server rejects Depth: 0).
     * outHttpStatus is 0 on transport/TLS/DNS error, or the HTTP status code. */
    bool probePath(const std::string& remotePath, int& outHttpStatus, std::string& outError);

    /* Lists immediate children of remotePath using PROPFIND Depth: 1. */
    bool list(const std::string& remotePath, std::vector<WebDavFileEntry>& outEntries);

    /* Downloads a file up to maxBytes (used for cover art sidecars and external subtitles).
     * Follows up to kMaxRedirects redirects and strips Authorization on cross-origin hops. */
    bool retrieveFile(const std::string& remotePath, size_t maxBytes,
                      std::vector<uint8_t>& out, int timeoutSecOverride = 0);

    const std::string& getLastError() const { return m_lastError; }
    int getLastHttpStatus() const { return m_lastHttpStatus; }

    /* Pure helpers exposed for unit testing and URL/XML reuse */
    static std::string base64Encode(const std::string& raw);
    static std::string encodePath(const std::string& decodedPath);
    static std::string decodePath(const std::string& encodedPath);
    static std::string normalizePath(const std::string& path);
    static time_t parseHttpDate(const std::string& text);
    static std::string decodeXmlEntities(const std::string& text);
    static bool parsePropfindXml(const std::string& xml,
                                 const std::string& requestedPath,
                                 std::vector<WebDavFileEntry>& outEntries);

private:
    bool executeRequest(const std::string& host, int port, bool useTls,
                        const std::string& method,
                        const std::string& encodedPath,
                        const std::vector<std::string>& extraHeaders,
                        const std::string& reqBody,
                        size_t maxBodyBytes,
                        int timeoutSec,
                        WebDavHttpResponse& outResp);

    bool sendRequestWithRedirects(const std::string& method,
                                  const std::string& remotePath,
                                  const std::vector<std::string>& extraHeaders,
                                  const std::string& reqBody,
                                  size_t maxBodyBytes,
                                  int timeoutSec,
                                  WebDavHttpResponse& outResp);

    std::string buildAuthHeader() const;

    std::string m_host;
    int m_port = 80;
    bool m_useTls = false;
    std::string m_user;
    std::string m_pass;
    int m_timeoutSec = 6;
    std::string m_lastError;
    int m_lastHttpStatus = 0;
};

} // namespace evo

#endif // EVO_WEBDAV_CLIENT_HPP
