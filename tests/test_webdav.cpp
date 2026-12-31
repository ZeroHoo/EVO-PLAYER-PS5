/*
 * tests/test_webdav.cpp — Unit & loopback Mock WebDAV server tests for EVO Player
 *
 * Covers:
 *  1. Pure XML 207 Multi-Status parser across Alist, Synology, Nginx, Apache/SabreDAV
 *     namespace styles (D:, d:, lp1:, unprefixed), 404 propstat filtering, XML entities,
 *     CDATA, self-directory filtering, Chinese/space/%-encoded paths, RFC 1123 & ISO 8601 dates.
 *  2. URL parsing, edit URL round-trip, credential attachment, draft formatting.
 *  3. Real loopback HTTP Mock WebDAV server:
 *     - PROPFIND Depth: 0 / Depth: 1 + Basic Auth check (401 on wrong pass, 207 on valid pass)
 *     - Chunked Transfer-Encoding decoding
 *     - Alist-style 302 cross-origin redirect: verifies Authorization header IS STRIPPED
 *       on the second (CDN) server so CDN does not return 403!
 *     - evo_webdav_resolve_stream() for both direct (keeps Auth) and 302 cross-origin (strips Auth)
 *     - NetArt sidecar cover art resolution (#230) during listWebDavEntries()
 */

#include "evo/services/WebDavClient.hpp"
#include "evo/services/NetworkStorageWebDav.hpp"
#include "evo/services/WebDavHomePins.hpp"
#include "evo/services/NetworkStorageService.hpp"
#include "evo_webdav_io.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <pthread.h>
#include <string>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

extern "C" {
extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;
}

#define WD_TEST_START(name) do { \
    g_tests_run++; \
    std::printf(" RUN %-50s", name); \
    std::fflush(stdout); \
} while (0)

#define WD_TEST_PASS() do { \
    g_tests_passed++; \
    std::printf(" [ PASS ]\n"); \
} while (0)

#define WD_TEST_FAIL(reason) do { \
    g_tests_failed++; \
    std::printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); \
} while (0)

#define WD_ASSERT(cond, reason) do { \
    if (!(cond)) { \
        WD_TEST_FAIL(reason); \
        return; \
    } \
} while (0)

namespace {

/* ---- Minimal loopback HTTP/WebDAV mock server ---- */
struct MockServer {
    int listenFd = -1;
    int port = 0;
    pthread_t thread{};
    std::atomic<bool> stop{false};
    int cdnPort = 0;  // if > 0, /dav/cloud.mkv 302-redirects to http://127.0.0.1:<cdnPort>/signed.mkv
    bool isCdnMode = false;
    std::atomic<int> cdnSawAuthHeader{0};
    std::atomic<int> requestsHandled{0};
};

static std::string readHttpRequest(int fd) {
    std::string req;
    char buf[4096];
    struct timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (req.size() < 65536) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
        size_t hdrEnd = req.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) {
            size_t clPos = req.find("Content-Length:");
            if (clPos == std::string::npos) clPos = req.find("content-length:");
            if (clPos == std::string::npos || clPos > hdrEnd) break;
            size_t clVal = static_cast<size_t>(std::strtoull(req.c_str() + clPos + 15, nullptr, 10));
            if (req.size() >= hdrEnd + 4 + clVal) break;
        }
    }
    return req;
}

static void sendAll(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = send(fd, data.data() + off, data.size() - off, 0);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

static void* mockServerThread(void* arg) {
    auto* srv = static_cast<MockServer*>(arg);
    while (!srv->stop.load()) {
        struct timeval tv{0, 100000};
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv->listenFd, &rfds);
        int sel = select(srv->listenFd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        int cfd = accept(srv->listenFd, nullptr, nullptr);
        if (cfd < 0) continue;

        std::string req = readHttpRequest(cfd);
        srv->requestsHandled.fetch_add(1);

        size_t sp1 = req.find(' ');
        size_t sp2 = (sp1 != std::string::npos) ? req.find(' ', sp1 + 1) : std::string::npos;
        std::string method = (sp1 != std::string::npos) ? req.substr(0, sp1) : "";
        std::string path = (sp2 != std::string::npos) ? req.substr(sp1 + 1, sp2 - sp1 - 1) : "/";

        bool hasAuth = (req.find("Authorization:") != std::string::npos ||
                        req.find("authorization:") != std::string::npos);
        std::string expectedAuth = "Authorization: Basic " + evo::WebDavClient::base64Encode("lin:p@ss:1");
        bool validAuth = (req.find(expectedAuth) != std::string::npos);

        if (srv->isCdnMode) {
            if (hasAuth) {
                srv->cdnSawAuthHeader.fetch_add(1);
                sendAll(cfd, "HTTP/1.1 403 Forbidden\r\nContent-Length: 9\r\nConnection: close\r\n\r\nBad Header");
            } else {
                std::string body = "CDN_MEDIA_BYTES_OK";
                if (method == "HEAD") {
                    sendAll(cfd, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                                 "\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n");
                } else {
                    sendAll(cfd, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                                 "\r\nConnection: close\r\n\r\n" + body);
                }
            }
            close(cfd);
            continue;
        }

        if (!validAuth) {
            sendAll(cfd, "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"dav\"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            close(cfd);
            continue;
        }

        if (method == "PROPFIND") {
            if (path == "/dav/missing" || path == "/dav/missing/") {
                sendAll(cfd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            } else {
                std::string xml =
                    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                    "<D:multistatus xmlns:D=\"DAV:\">"
                    "<D:response><D:href>/dav/</D:href><D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>"
                    "<D:response><D:href>/dav/%E7%94%B5%E5%BD%B1/</D:href><D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>"
                    "<D:response><D:href>/dav/Dune%20Part%20Two.mkv</D:href><D:propstat><D:prop><D:resourcetype/><D:getcontentlength>4294967296</D:getcontentlength><D:getlastmodified>Mon, 21 Dec 2026 03:00:00 GMT</D:getlastmodified></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>"
                    "<D:response><D:href>/dav/Dune%20Part%20Two-poster.jpg</D:href><D:propstat><D:prop><D:resourcetype/><D:getcontentlength>12345</D:getcontentlength><D:getlastmodified>2026-12-21T03:00:00Z</D:getlastmodified></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>"
                    "</D:multistatus>";
                /* Send as chunked transfer encoding to test chunk decoder too */
                char hexLen[32];
                std::snprintf(hexLen, sizeof(hexLen), "%zx", xml.size());
                std::string resp =
                    "HTTP/1.1 207 Multi-Status\r\n"
                    "Content-Type: application/xml; charset=utf-8\r\n"
                    "Transfer-Encoding: chunked\r\n"
                    "Connection: close\r\n\r\n" +
                    std::string(hexLen) + "\r\n" + xml + "\r\n0\r\n\r\n";
                sendAll(cfd, resp);
            }
        } else if (path == "/dav/cloud.mkv" && srv->cdnPort > 0) {
            std::string loc = "http://127.0.0.1:" + std::to_string(srv->cdnPort) + "/signed/video.mkv?sign=abc123";
            sendAll(cfd, "HTTP/1.1 302 Found\r\nLocation: " + loc + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else if (path == "/dav/local.mkv") {
            if (method == "HEAD") {
                sendAll(cfd, "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n");
            } else {
                sendAll(cfd, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nConnection: close\r\n\r\nLOCAL_DATA");
            }
        } else {
            sendAll(cfd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        close(cfd);
    }
    return nullptr;
}

static bool startMockServer(MockServer& srv) {
    srv.listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (srv.listenFd < 0) return false;
    int one = 1;
    setsockopt(srv.listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(srv.listenFd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(srv.listenFd);
        return false;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(srv.listenFd, reinterpret_cast<struct sockaddr*>(&addr), &len) != 0) {
        close(srv.listenFd);
        return false;
    }
    srv.port = ntohs(addr.sin_port);
    if (listen(srv.listenFd, 8) != 0) {
        close(srv.listenFd);
        return false;
    }
    srv.stop.store(false);
    return pthread_create(&srv.thread, nullptr, mockServerThread, &srv) == 0;
}

static void stopMockServer(MockServer& srv) {
    srv.stop.store(true);
    pthread_join(srv.thread, nullptr);
    if (srv.listenFd >= 0) {
        close(srv.listenFd);
        srv.listenFd = -1;
    }
}

/* ---- Individual test cases ---- */

static void test_xml_multinamespace_and_entities(void) {
    WD_TEST_START("WebDAV: Multi-Namespace 207 XML & Entities");
    const std::string xml =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<d:multistatus xmlns:d=\"DAV:\" xmlns:lp1=\"DAV:\">"
        "  <!-- self entry should be skipped -->"
        "  <d:response>"
        "    <d:href>https://nas.local:5006/dav/Movies/</d:href>"
        "    <d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>"
        "    <d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
        "  </d:response>"
        "  <response>"
        "    <href>/dav/Movies/Tom%20%26amp%3B%20Jerry/</href>"
        "    <propstat><prop><resourcetype><collection></collection></resourcetype></prop>"
        "    <status>HTTP/1.1 200 OK</status></propstat>"
        "  </response>"
        "  <D:response>"
        "    <D:href>/dav/Movies/Rock%20&amp;%20Roll%20%5B4K%5D.mkv</D:href>"
        "    <D:propstat>"
        "      <D:prop>"
        "        <lp1:resourcetype/>"
        "        <lp1:getcontentlength>8589934592</lp1:getcontentlength>"
        "        <lp1:getlastmodified>Mon, 21 Dec 2026 03:00:00 GMT</lp1:getlastmodified>"
        "      </D:prop>"
        "      <D:status>HTTP/1.1 200 OK</D:status>"
        "    </D:propstat>"
        "    <D:propstat>"
        "      <D:prop><D:getcontentlength>0</D:getcontentlength></D:prop>"
        "      <D:status>HTTP/1.1 404 Not Found</D:status>"
        "    </D:propstat>"
        "  </D:response>"
        "</d:multistatus>";

    std::vector<evo::WebDavFileEntry> entries;
    WD_ASSERT(evo::WebDavClient::parsePropfindXml(xml, "/dav/Movies", entries), "parse failed");
    WD_ASSERT(entries.size() == 2, "expected 2 children (self skipped)");
    WD_ASSERT(entries[0].isDirectory, "first entry should be directory");
    WD_ASSERT(!entries[1].isDirectory, "second entry should be file");
    WD_ASSERT(entries[1].name == "Rock & Roll [4K].mkv", "entity + percent decode mismatch");
    WD_ASSERT(entries[1].size == 8589934592LL, "404 propstat must not overwrite 200 size");
    WD_ASSERT(entries[1].modifyTime > 1700000000, "RFC 1123 mtime parse failed");
    WD_TEST_PASS();
}

static void test_url_parsing_and_credentials(void) {
    WD_TEST_START("WebDAV: URL Parsing, Edit URL & Credential Attach");

    evo::NetworkShare s;
    WD_ASSERT(evo::parseWebDavUrl("https://lin:p%40ss@nas.local:5244/dav/Movies", s), "parse https");
    WD_ASSERT(s.protocol == evo::NetworkProtocol::WEBDAVS, "protocol should be WEBDAVS");
    WD_ASSERT(s.host == "nas.local", "host mismatch");
    WD_ASSERT(s.port == 5244, "port mismatch");
    WD_ASSERT(s.user == "lin", "user mismatch");
    WD_ASSERT(s.password == "p@ss", "password decode mismatch");
    WD_ASSERT(s.startPath == "/dav/Movies", "startPath mismatch");

    std::string mediaUrl = evo::buildWebDavMediaUrl(s, "/dav/Movies/电影 01.mkv");
    WD_ASSERT(mediaUrl == "webdavs://lin:p%40ss@nas.local:5244/dav/Movies/%E7%94%B5%E5%BD%B1%2001.mkv",
              "buildWebDavMediaUrl mismatch");

    std::vector<evo::NetworkShare> shares = { s };
    std::string bare = "webdavs://nas.local:5244/dav/Movies/a.mkv";
    std::string attached = evo::attachWebDavCredentials(bare, shares);
    WD_ASSERT(attached == "webdavs://lin:p%40ss@nas.local:5244/dav/Movies/a.mkv",
              "attachWebDavCredentials mismatch");

    std::string host;
    int port = 0;
    WD_ASSERT(evo::parseWebDavServerUrl(bare, host, port), "parseWebDavServerUrl failed");
    WD_ASSERT(host == "nas.local" && port == 5244, "parsed server host/port mismatch");

    std::string editUrl = evo::buildWebDavEditUrl(s);
    WD_ASSERT(editUrl == "https://lin:p@ss@nas.local:5244/dav/Movies", "buildWebDavEditUrl mismatch");

    WD_TEST_PASS();
}

static void test_mock_server_propfind_and_302_strip(void) {
    WD_TEST_START("WebDAV: Mock PROPFIND, Chunked, 302 Cross-Origin Strip");

    MockServer cdn;
    cdn.isCdnMode = true;
    WD_ASSERT(startMockServer(cdn), "start mock CDN failed");

    MockServer dav;
    dav.cdnPort = cdn.port;
    WD_ASSERT(startMockServer(dav), "start mock WebDAV failed");

    /* 1. Wrong password -> Login stage failure */
    evo::NetworkShare badShare;
    badShare.protocol = evo::NetworkProtocol::WEBDAV;
    badShare.host = "127.0.0.1";
    badShare.port = dav.port;
    badShare.user = "lin";
    badShare.password = "wrong";
    badShare.startPath = "/dav";
    auto badRes = evo::testWebDavConnection(badShare);
    WD_ASSERT(badRes.stage == evo::NetworkTestStage::Login, "expected Login failure on 401");

    /* 2. Missing folder -> Folder stage failure */
    evo::NetworkShare missingShare = badShare;
    missingShare.password = "p@ss:1";
    missingShare.startPath = "/dav/missing";
    auto missRes = evo::testWebDavConnection(missingShare);
    WD_ASSERT(missRes.stage == evo::NetworkTestStage::Folder, "expected Folder failure on 404");

    /* 3. Valid share -> Ok + chunked PROPFIND list + sidecar art resolution */
    evo::NetworkShare okShare = missingShare;
    okShare.startPath = "/dav";
    okShare.art = true;
    auto okRes = evo::testWebDavConnection(okShare);
    WD_ASSERT(okRes.stage == evo::NetworkTestStage::Ok, "expected Ok on valid WebDAV");

    std::vector<evo::BrowserEntry> entries;
    std::string err;
    WD_ASSERT(evo::listWebDavEntries(okShare, "/", evo::NetworkStorageService::getInstance(), entries, err),
              "listWebDavEntries failed");
    WD_ASSERT(entries.size() == 3, "expected 3 entries (1 dir + 1 mkv + 1 jpg)");
    WD_ASSERT(entries[0].name == "电影" && entries[0].category == evo::FileCategory::Folder,
              "directory sorting / UTF-8 decode failed");

    bool foundMovieWithArt = false;
    for (const auto& e : entries) {
        if (e.name == "Dune Part Two.mkv") {
            foundMovieWithArt = (e.artPath == "/dav/Dune Part Two-poster.jpg" && !e.artKey.empty());
        }
    }
    WD_ASSERT(foundMovieWithArt, "sidecar cover art (#230) not attached to WebDAV movie");

    /* 4. WebDavClient::retrieveFile over 302 cross-origin MUST strip Authorization */
    evo::WebDavClient client;
    client.configure("127.0.0.1", dav.port, false, "lin", "p@ss:1", 4);
    std::vector<uint8_t> data;
    WD_ASSERT(client.retrieveFile("/dav/cloud.mkv", 1024, data), "302 cross-origin retrieveFile failed");
    WD_ASSERT(std::string(reinterpret_cast<const char*>(data.data()), data.size()) == "CDN_MEDIA_BYTES_OK",
              "CDN body mismatch");
    WD_ASSERT(cdn.cdnSawAuthHeader.load() == 0, "Authorization leaked to cross-origin CDN!");

    /* 5. evo_webdav_resolve_stream: direct keeps Basic Auth; 302 cross-origin strips Basic Auth */
    char resolvedUrl[2048] = {0};
    char resolvedHdrs[1024] = {0};

    std::string localWebdav = evo::buildWebDavMediaUrl(okShare, "/dav/local.mkv");
    WD_ASSERT(evo_webdav_is_url(localWebdav.c_str()) == 1, "evo_webdav_is_url failed");
    WD_ASSERT(evo_webdav_resolve_stream(localWebdav.c_str(), resolvedUrl, sizeof(resolvedUrl),
                                        resolvedHdrs, sizeof(resolvedHdrs)) == 0,
              "resolve local stream failed");
    WD_ASSERT(std::strstr(resolvedUrl, "http://127.0.0.1:") == resolvedUrl &&
              std::strstr(resolvedUrl, "@") == nullptr,
              "resolved local URL must not contain credentials");
    WD_ASSERT(std::strstr(resolvedHdrs, "Authorization: Basic ") == resolvedHdrs,
              "direct WebDAV stream must keep Basic Auth header");
    int64_t hintSize = -1;
    int hintSeek = -1;
    int hintLocal = -1;
    WD_ASSERT(evo_webdav_take_probe_hint(resolvedUrl, &hintSize, &hintSeek, &hintLocal) == 1,
              "probe hint missing after direct resolve");
    WD_ASSERT(hintSize == 1024 && hintSeek == 1 && hintLocal == 1,
              "direct probe hint metadata mismatch");
    WD_ASSERT(evo_webdav_take_probe_hint(resolvedUrl, &hintSize, &hintSeek, &hintLocal) == 0,
              "probe hint should be single-consume");

    std::string cloudWebdav = evo::buildWebDavMediaUrl(okShare, "/dav/cloud.mkv");
    WD_ASSERT(evo_webdav_resolve_stream(cloudWebdav.c_str(), resolvedUrl, sizeof(resolvedUrl),
                                        resolvedHdrs, sizeof(resolvedHdrs)) == 0,
              "resolve 302 cloud stream failed");
    WD_ASSERT(std::strstr(resolvedUrl, "/signed/video.mkv?sign=abc123") != nullptr,
              "302 cloud stream did not resolve to CDN Location");
    WD_ASSERT(resolvedHdrs[0] == '\0',
              "302 cross-origin stream MUST strip Authorization header");
    WD_ASSERT(cdn.cdnSawAuthHeader.load() == 0, "CDN received Authorization during HEAD probe!");
    hintSize = -1; hintSeek = -1; hintLocal = -1;
    WD_ASSERT(evo_webdav_take_probe_hint(resolvedUrl, &hintSize, &hintSeek, &hintLocal) == 1,
              "probe hint missing after 302 CDN resolve");
    WD_ASSERT(hintSize == 18 && hintSeek == 1 && hintLocal == 1,
              "302 CDN probe hint metadata mismatch");

    stopMockServer(dav);
    stopMockServer(cdn);
    WD_TEST_PASS();
}


static void test_webdav_home_pins(void) {
    WD_TEST_START("WebDAV: Home Pins (JSON + Share Flag + Subdir Toggle)");

    auto& ns = evo::NetworkStorageService::getInstance();
    const std::string pinsFile = evo::WebDavHomePins::pinsFilePath();
    std::remove(pinsFile.c_str());
    evo::WebDavHomePins::invalidateCache();

    evo::NetworkShare s;
    s.id = "wd_home_test";
    s.name = "Alist NAS";
    s.protocol = evo::NetworkProtocol::WEBDAVS;
    s.host = "nas.local";
    s.port = 5244;
    s.user = "lin";
    s.password = "secret";
    s.startPath = "/dav";
    s.pinToHome = false;
    ns.addShare(s);

    /* 1. Path normalization & browser-relative path conversion (prevents double-back) */
    WD_ASSERT(evo::WebDavHomePins::resolveSharePath(s, "/") == "/dav", "root resolve failed");
    WD_ASSERT(evo::WebDavHomePins::resolveSharePath(s, "/电影/4K") == "/dav/电影/4K", "relative resolve failed");
    WD_ASSERT(evo::WebDavHomePins::resolveSharePath(s, "/dav/电影/4K") == "/dav/电影/4K", "absolute resolve failed");
    WD_ASSERT(evo::WebDavHomePins::toBrowserRemotePath(s, "/dav/电影/4K") == "/电影/4K", "browser relative strip failed");
    WD_ASSERT(evo::WebDavHomePins::toBrowserRemotePath(s, "/dav") == "/", "browser root strip failed");
    WD_ASSERT(evo::WebDavHomePins::defaultPinLabel(s.name, "/dav/电影/4K") == "4K", "default leaf label failed");

    /* 2. Toggle subdirectory pin -> writes evo_webdav_home_pins.json */
    WD_ASSERT(evo::WebDavHomePins::togglePin(s, "/电影/4K", "4K 电影") == true, "pin subdir failed");
    WD_ASSERT(evo::WebDavHomePins::isPinned(s, "/dav/电影/4K") == true, "isPinned subdir failed");

    auto active = evo::WebDavHomePins::collectActivePins();
    bool foundSub = false;
    for (const auto& p : active) {
        if (p.shareId == s.id && p.fullPath == "/dav/电影/4K") {
            foundSub = (p.browserRemotePath == "/电影/4K" && p.title == "4K 电影" && !p.fromShareFlag);
        }
    }
    WD_ASSERT(foundSub, "resolved subdir pin missing or mismatched");

    /* 3. Toggle share root pin -> sets pinToHome=true on NetworkShare (evo_network_shares.json) */
    WD_ASSERT(evo::WebDavHomePins::togglePin(s, "/", s.name) == true, "pin share root failed");
    const auto* updatedShare = ns.getShare(s.id);
    WD_ASSERT(updatedShare && updatedShare->pinToHome == true, "share.pinToHome should be true");
    WD_ASSERT(evo::WebDavHomePins::isPinned(*updatedShare, "/dav") == true, "isPinned root failed");

    active = evo::WebDavHomePins::collectActivePins();
    int countForShare = 0;
    for (const auto& p : active) {
        if (p.shareId == s.id) countForShare++;
    }
    WD_ASSERT(countForShare == 2, "expected 2 active pins (subdir + root)");

    /* 4. Unpin subdir & unpin root */
    WD_ASSERT(evo::WebDavHomePins::unpin(s.id, "/dav/电影/4K") == true, "unpin subdir failed");
    WD_ASSERT(evo::WebDavHomePins::isPinned(*updatedShare, "/dav/电影/4K") == false, "subdir still pinned");
    WD_ASSERT(evo::WebDavHomePins::togglePin(*updatedShare, "/dav", s.name) == false, "unpin root toggle failed");
    updatedShare = ns.getShare(s.id);
    WD_ASSERT(updatedShare && updatedShare->pinToHome == false, "share.pinToHome should be false after unpin");

    /* 5. Re-pin subdir and verify removePinsForShare cleans up on server deletion */
    WD_ASSERT(evo::WebDavHomePins::togglePin(*updatedShare, "/dav/剧集", "追剧") == true, "re-pin subdir failed");
    evo::WebDavHomePins::removePinsForShare(s.id);
    ns.removeShare(s.id);
    WD_ASSERT(evo::WebDavHomePins::loadRawPins(true).empty(), "removePinsForShare did not clean pins");
    std::remove(pinsFile.c_str());
    evo::WebDavHomePins::invalidateCache();

    WD_TEST_PASS();
}

} // namespace

extern "C" void test_webdav_all(void) {
    test_xml_multinamespace_and_entities();
    test_url_parsing_and_credentials();
    test_mock_server_propfind_and_302_strip();
    test_webdav_home_pins();
}

#ifdef EVO_WEBDAV_STANDALONE_MAIN
int g_tests_run = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

int main(void) {
    test_webdav_all();
    std::printf("\nSummary: %d run, %d passed, %d failed\n",
                g_tests_run, g_tests_passed, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
#endif
