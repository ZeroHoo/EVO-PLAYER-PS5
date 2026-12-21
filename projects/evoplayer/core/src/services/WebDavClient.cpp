#include "evo/services/WebDavClient.hpp"

#include "evo_boot_log.h"
#include "evo_net.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netdb.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef NO_OPENSSL
#include <openssl/ssl.h>
#endif

namespace evo {

namespace {

std::string toLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool iequals(const std::string& a, const std::string& b) {
    return a.size() == b.size() && strncasecmp(a.c_str(), b.c_str(), a.size()) == 0;
}

bool containsCi(const std::string& hay, const char* needle) {
    const size_t n = std::strlen(needle);
    if (n == 0) return true;
    if (hay.size() < n) return false;
    for (size_t i = 0; i + n <= hay.size(); ++i) {
        if (strncasecmp(hay.c_str() + i, needle, n) == 0) return true;
    }
    return false;
}

bool isUnreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_' || c == '~';
}

/* Portable UTC days-since-epoch (Howard Hinnant algorithm; avoids timegm). */
int64_t daysFromCivil(int y, unsigned m, unsigned d) {
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool parseMonth3(const char* mon, int& outMonth) {
    static const char* kMonths[12] = {
        "jan", "feb", "mar", "apr", "may", "jun",
        "jul", "aug", "sep", "oct", "nov", "dec"
    };
    for (int i = 0; i < 12; ++i) {
        if (strncasecmp(mon, kMonths[i], 3) == 0) {
            outMonth = i + 1;
            return true;
        }
    }
    return false;
}

struct ParsedHttpUrl {
    bool useTls = false;
    std::string host;
    int port = 80;
    std::string pathAndQuery;
};

bool parseHttpUrl(const std::string& url, ParsedHttpUrl& out) {
    size_t pos = 0;
    if (strncasecmp(url.c_str(), "https://", 8) == 0) {
        out.useTls = true;
        out.port = 443;
        pos = 8;
    } else if (strncasecmp(url.c_str(), "http://", 7) == 0) {
        out.useTls = false;
        out.port = 80;
        pos = 7;
    } else {
        return false;
    }

    size_t pathPos = url.find('/', pos);
    std::string authority = (pathPos == std::string::npos) ? url.substr(pos) : url.substr(pos, pathPos - pos);
    out.pathAndQuery = (pathPos == std::string::npos) ? "/" : url.substr(pathPos);

    size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (authority.empty()) return false;

    if (authority.front() == '[') {
        size_t closeBracket = authority.find(']');
        if (closeBracket == std::string::npos) return false;
        out.host = authority.substr(1, closeBracket - 1);
        if (closeBracket + 1 < authority.size() && authority[closeBracket + 1] == ':') {
            int p = std::atoi(authority.c_str() + closeBracket + 2);
            if (p <= 0 || p > 65535) return false;
            out.port = p;
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            int p = std::atoi(authority.c_str() + colon + 1);
            if (p <= 0 || p > 65535) return false;
            out.port = p;
        } else {
            out.host = authority;
        }
    }
    return !out.host.empty();
}

bool decodeChunkedBody(const uint8_t* raw, size_t rawLen, size_t maxBytes, std::vector<uint8_t>& out) {
    out.clear();
    size_t pos = 0;
    while (pos < rawLen) {
        size_t lineEnd = pos;
        while (lineEnd + 1 < rawLen && !(raw[lineEnd] == '\r' && raw[lineEnd + 1] == '\n')) {
            ++lineEnd;
        }
        if (lineEnd + 1 >= rawLen) return false;

        std::string sizeLine(reinterpret_cast<const char*>(raw + pos), lineEnd - pos);
        size_t semi = sizeLine.find(';');
        if (semi != std::string::npos) sizeLine.resize(semi);
        sizeLine = trimAscii(sizeLine);
        if (sizeLine.empty()) return false;

        char* endPtr = nullptr;
        unsigned long long chunkSize = std::strtoull(sizeLine.c_str(), &endPtr, 16);
        if (!endPtr || *endPtr != '\0') return false;

        pos = lineEnd + 2;
        if (chunkSize == 0) {
            return true;
        }
        if (chunkSize > maxBytes || out.size() + static_cast<size_t>(chunkSize) > maxBytes) {
            return false;
        }
        if (pos + static_cast<size_t>(chunkSize) + 2 > rawLen) {
            return false;
        }
        out.insert(out.end(), raw + pos, raw + pos + static_cast<size_t>(chunkSize));
        pos += static_cast<size_t>(chunkSize);
        if (raw[pos] != '\r' || raw[pos + 1] != '\n') return false;
        pos += 2;
    }
    return false;
}

/* Strip XML namespace prefix: "D:response" -> "response", "lp1:getcontentlength" -> "getcontentlength". */
std::string xmlLocalName(const std::string& rawName) {
    size_t colon = rawName.rfind(':');
    std::string local = (colon == std::string::npos) ? rawName : rawName.substr(colon + 1);
    return toLowerAscii(local);
}

/* Extract path from an href that may be either "/dav/foo" or "https://host:port/dav/foo". */
std::string extractPathFromHref(const std::string& href) {
    std::string s = trimAscii(href);
    size_t schemePos = s.find("://");
    if (schemePos != std::string::npos) {
        size_t pathPos = s.find('/', schemePos + 3);
        s = (pathPos == std::string::npos) ? "/" : s.substr(pathPos);
    }
    size_t q = s.find_first_of("?#");
    if (q != std::string::npos) s.resize(q);
    return s;
}

int openBoundedSocket(const std::string& host, int port, int timeoutSec) {
    struct addrinfo hints;
    struct addrinfo* res = nullptr;
    char portStr[16];
    std::snprintf(portStr, sizeof(portStr), "%d", port);
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || !res) {
        return -1;
    }

    int sock = -1;
    const int timeoutMs = (timeoutSec > 0 ? timeoutSec : 6) * 1000;
    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        sock = evo_net_connect_addr(rp, timeoutMs, nullptr);
        if (sock >= 0) {
            struct timeval tv;
            tv.tv_sec = timeoutSec > 0 ? timeoutSec : 6;
            tv.tv_usec = 0;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            break;
        }
    }
    freeaddrinfo(res);
    return sock;
}

} // namespace

WebDavClient::WebDavClient() = default;
WebDavClient::~WebDavClient() { disconnect(); }

void WebDavClient::configure(const std::string& host, int port, bool useTls,
                             const std::string& user, const std::string& pass,
                             int timeoutSec) {
    m_host = host;
    m_useTls = useTls;
    m_port = (port > 0 && port <= 65535) ? port : (useTls ? 443 : 80);
    m_user = user;
    m_pass = pass;
    m_timeoutSec = (timeoutSec > 0) ? timeoutSec : 6;
    m_lastError.clear();
    m_lastHttpStatus = 0;
}

void WebDavClient::disconnect() {
    /* WebDAV uses per-request Connection: close sockets (matching evo_net.c),
     * so no long-lived socket state needs teardown. */
}

std::string WebDavClient::base64Encode(const std::string& raw) {
    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((raw.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= raw.size()) {
        uint32_t v = (static_cast<uint32_t>(static_cast<unsigned char>(raw[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(raw[i + 1])) << 8) |
                     static_cast<uint32_t>(static_cast<unsigned char>(raw[i + 2]));
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back(kTable[v & 0x3F]);
        i += 3;
    }
    size_t rem = raw.size() - i;
    if (rem == 1) {
        uint32_t v = static_cast<uint32_t>(static_cast<unsigned char>(raw[i])) << 16;
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        uint32_t v = (static_cast<uint32_t>(static_cast<unsigned char>(raw[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(raw[i + 1])) << 8);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

std::string WebDavClient::encodePath(const std::string& decodedPath) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string p = decodedPath.empty() ? "/" : decodedPath;
    if (p.front() != '/') p = "/" + p;
    std::string out;
    out.reserve(p.size() * 2);
    for (unsigned char c : p) {
        if (c == '/' || isUnreserved(c)) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string WebDavClient::decodePath(const std::string& encodedPath) {
    std::string out;
    out.reserve(encodedPath.size());
    for (size_t i = 0; i < encodedPath.size(); ++i) {
        if (encodedPath[i] == '%' && i + 2 < encodedPath.size() &&
            std::isxdigit(static_cast<unsigned char>(encodedPath[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(encodedPath[i + 2]))) {
            char hex[3] = { encodedPath[i + 1], encodedPath[i + 2], '\0' };
            out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            i += 2;
        } else {
            out.push_back(encodedPath[i]);
        }
    }
    return out;
}

std::string WebDavClient::normalizePath(const std::string& path) {
    std::string out;
    out.reserve(path.size() + 1);
    bool lastSlash = false;
    for (char c : path) {
        if (c == '/') {
            if (!lastSlash) {
                out.push_back('/');
                lastSlash = true;
            }
        } else {
            out.push_back(c);
            lastSlash = false;
        }
    }
    if (out.empty() || out.front() != '/') out = "/" + out;
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

time_t WebDavClient::parseHttpDate(const std::string& text) {
    std::string s = trimAscii(text);
    if (s.empty()) return 0;

    int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
    /* ISO 8601: 2026-12-21T03:02:32Z */
    if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &year, &mon, &day, &hour, &min, &sec) == 6) {
        if (year >= 1970 && mon >= 1 && mon <= 12 && day >= 1 && day <= 31) {
            int64_t days = daysFromCivil(year, static_cast<unsigned>(mon), static_cast<unsigned>(day));
            return static_cast<time_t>(days * 86400 + hour * 3600 + min * 60 + sec);
        }
    }

    /* RFC 1123: Mon, 21 Dec 2026 03:02:32 GMT */
    char wday[16] = {0}, monStr[16] = {0};
    if (std::sscanf(s.c_str(), "%15[^,], %d %15s %d %d:%d:%d",
                    wday, &day, monStr, &year, &hour, &min, &sec) == 7) {
        if (parseMonth3(monStr, mon) && year >= 1970 && day >= 1 && day <= 31) {
            int64_t days = daysFromCivil(year, static_cast<unsigned>(mon), static_cast<unsigned>(day));
            return static_cast<time_t>(days * 86400 + hour * 3600 + min * 60 + sec);
        }
    }
    return 0;
}

std::string WebDavClient::decodeXmlEntities(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '&') {
            out.push_back(text[i]);
            continue;
        }
        size_t semi = text.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back(text[i]);
            continue;
        }
        std::string ent = text.substr(i + 1, semi - i - 1);
        if (ent == "amp") out.push_back('&');
        else if (ent == "lt") out.push_back('<');
        else if (ent == "gt") out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (!ent.empty() && ent[0] == '#') {
            unsigned long cp = 0;
            if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                cp = std::strtoul(ent.c_str() + 2, nullptr, 16);
            } else {
                cp = std::strtoul(ent.c_str() + 1, nullptr, 10);
            }
            if (cp > 0 && cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp <= 0x10FFFF) {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        } else {
            out.append(text, i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

bool WebDavClient::parsePropfindXml(const std::string& xml,
                                    const std::string& requestedPath,
                                    std::vector<WebDavFileEntry>& outEntries) {
    outEntries.clear();
    const std::string reqNorm = normalizePath(decodePath(requestedPath));

    bool inResponse = false;
    bool inPropstat = false;
    bool inResourcetype = false;

    std::string curHref;
    std::string curDisplayName;
    bool curIsCollection = false;
    int64_t curSize = 0;
    time_t curMtime = 0;

    /* Per-propstat staging so 404 propstats never overwrite valid 200 props */
    std::string psStatus;
    std::string psDisplayName;
    bool psHasCollection = false;
    bool psHasSize = false;
    int64_t psSize = 0;
    bool psHasMtime = false;
    time_t psMtime = 0;

    std::string activeLeaf;
    std::string leafText;
    bool sawMultistatusOrResponse = false;

    auto commitPropstat = [&]() {
        bool ok = psStatus.empty() || psStatus.find(" 200") != std::string::npos;
        if (ok) {
            if (psHasCollection) curIsCollection = true;
            if (psHasSize) curSize = psSize;
            if (psHasMtime) curMtime = psMtime;
            if (!psDisplayName.empty() && curDisplayName.empty()) curDisplayName = psDisplayName;
        }
        psStatus.clear();
        psDisplayName.clear();
        psHasCollection = false;
        psHasSize = false;
        psSize = 0;
        psHasMtime = false;
        psMtime = 0;
    };

    auto commitResponse = [&]() {
        if (curHref.empty()) return;
        std::string rawPath = extractPathFromHref(curHref);
        bool hrefEndsSlash = (!rawPath.empty() && rawPath.back() == '/');
        std::string decoded = normalizePath(decodePath(rawPath));
        if (decoded == reqNorm) return;  // skip directory self entry

        std::string name;
        size_t lastSlash = decoded.rfind('/');
        if (lastSlash != std::string::npos && lastSlash + 1 < decoded.size()) {
            name = decoded.substr(lastSlash + 1);
        }
        if (name.empty()) name = trimAscii(curDisplayName);
        if (name.empty() || name == "." || name == "..") return;

        WebDavFileEntry e;
        e.name = name;
        e.fullPath = decoded;
        e.isDirectory = curIsCollection || (hrefEndsSlash && curSize == 0);
        e.size = e.isDirectory ? 0 : curSize;
        e.modifyTime = curMtime;
        outEntries.push_back(std::move(e));
    };

    const size_t n = xml.size();
    size_t pos = 0;
    while (pos < n) {
        size_t lt = xml.find('<', pos);
        if (lt == std::string::npos) {
            if (!activeLeaf.empty()) leafText.append(xml, pos, n - pos);
            break;
        }
        if (lt > pos && !activeLeaf.empty()) {
            leafText.append(xml, pos, lt - pos);
        }

        /* Comments: <!-- ... --> */
        if (lt + 4 <= n && xml.compare(lt, 4, "<!--") == 0) {
            size_t end = xml.find("-->", lt + 4);
            if (end == std::string::npos) break;
            pos = end + 3;
            continue;
        }
        /* CDATA: <![CDATA[ ... ]]> */
        if (lt + 9 <= n && xml.compare(lt, 9, "<![CDATA[") == 0) {
            size_t end = xml.find("]]>", lt + 9);
            if (end == std::string::npos) break;
            if (!activeLeaf.empty()) leafText.append(xml, lt + 9, end - (lt + 9));
            pos = end + 3;
            continue;
        }
        /* Processing instruction or DOCTYPE: <?...?> or <!...> */
        if (lt + 1 < n && (xml[lt + 1] == '?' || xml[lt + 1] == '!')) {
            size_t gt = xml.find('>', lt + 2);
            if (gt == std::string::npos) break;
            pos = gt + 1;
            continue;
        }

        size_t gt = xml.find('>', lt + 1);
        if (gt == std::string::npos) break;

        std::string tagContent = trimAscii(xml.substr(lt + 1, gt - lt - 1));
        pos = gt + 1;
        if (tagContent.empty()) continue;

        bool isClosing = false;
        bool isSelfClosing = false;
        if (tagContent.front() == '/') {
            isClosing = true;
            tagContent = trimAscii(tagContent.substr(1));
        }
        if (!tagContent.empty() && tagContent.back() == '/') {
            isSelfClosing = true;
            tagContent = trimAscii(tagContent.substr(0, tagContent.size() - 1));
        }

        size_t nameEnd = 0;
        while (nameEnd < tagContent.size() &&
               tagContent[nameEnd] != ' ' && tagContent[nameEnd] != '\t' &&
               tagContent[nameEnd] != '\r' && tagContent[nameEnd] != '\n') {
            ++nameEnd;
        }
        std::string local = xmlLocalName(tagContent.substr(0, nameEnd));
        if (local.empty()) continue;

        if (local == "multistatus") {
            sawMultistatusOrResponse = true;
            continue;
        }

        if (!isClosing) {
            if (local == "response") {
                sawMultistatusOrResponse = true;
                inResponse = true;
                inPropstat = false;
                inResourcetype = false;
                curHref.clear();
                curDisplayName.clear();
                curIsCollection = false;
                curSize = 0;
                curMtime = 0;
                activeLeaf.clear();
                leafText.clear();
            } else if (inResponse && local == "propstat") {
                inPropstat = true;
                psStatus.clear();
                psDisplayName.clear();
                psHasCollection = false;
                psHasSize = false;
                psSize = 0;
                psHasMtime = false;
                psMtime = 0;
            } else if (inResponse && local == "resourcetype") {
                inResourcetype = !isSelfClosing;
            } else if (inResponse && inResourcetype && local == "collection") {
                if (inPropstat) psHasCollection = true;
                else curIsCollection = true;
            } else if (inResponse && !isSelfClosing &&
                       (local == "href" || local == "status" ||
                        local == "getcontentlength" || local == "getlastmodified" ||
                        local == "displayname")) {
                activeLeaf = local;
                leafText.clear();
            }
        } else {
            if (!activeLeaf.empty() && local == activeLeaf) {
                std::string val = decodeXmlEntities(trimAscii(leafText));
                if (local == "href" && curHref.empty()) {
                    curHref = val;
                } else if (local == "status" && inPropstat) {
                    psStatus = val;
                } else if (local == "getcontentlength") {
                    if (!val.empty()) {
                        int64_t sz = std::strtoll(val.c_str(), nullptr, 10);
                        if (sz < 0) sz = 0;
                        if (inPropstat) { psHasSize = true; psSize = sz; }
                        else curSize = sz;
                    }
                } else if (local == "getlastmodified") {
                    time_t t = parseHttpDate(val);
                    if (t > 0) {
                        if (inPropstat) { psHasMtime = true; psMtime = t; }
                        else curMtime = t;
                    }
                } else if (local == "displayname") {
                    if (inPropstat) psDisplayName = val;
                    else if (curDisplayName.empty()) curDisplayName = val;
                }
                activeLeaf.clear();
                leafText.clear();
            } else if (local == "resourcetype") {
                inResourcetype = false;
            } else if (local == "propstat" && inPropstat) {
                commitPropstat();
                inPropstat = false;
            } else if (local == "response" && inResponse) {
                if (inPropstat) {
                    commitPropstat();
                    inPropstat = false;
                }
                commitResponse();
                inResponse = false;
            }
        }
    }
    return sawMultistatusOrResponse;
}

std::string WebDavClient::buildAuthHeader() const {
    if (m_user.empty() || m_user == "anonymous" || m_user == "guest") {
        return "";
    }
    return "Authorization: Basic " + base64Encode(m_user + ":" + m_pass);
}

bool WebDavClient::executeRequest(const std::string& host, int port, bool useTls,
                                  const std::string& method,
                                  const std::string& encodedPath,
                                  const std::vector<std::string>& extraHeaders,
                                  const std::string& reqBody,
                                  size_t maxBodyBytes,
                                  int timeoutSec,
                                  WebDavHttpResponse& outResp) {
    outResp = WebDavHttpResponse{};

    if (useTls) {
#ifdef NO_OPENSSL
        m_lastError = "HTTPS/TLS unavailable in NO_OPENSSL build";
        return false;
#endif
    }

    int sock = openBoundedSocket(host, port, timeoutSec);
    if (sock < 0) {
        m_lastError = "Could not reach " + host + ":" + std::to_string(port);
        return false;
    }

#ifndef NO_OPENSSL
    SSL* ssl = nullptr;
    if (useTls) {
        SSL_CTX* ctx = evo_net_get_ssl_ctx();
        if (!ctx) {
            close(sock);
            m_lastError = "TLS context unavailable";
            return false;
        }
        ssl = SSL_new(ctx);
        if (!ssl) {
            close(sock);
            m_lastError = "TLS session allocation failed";
            return false;
        }
        SSL_set_fd(ssl, sock);
        SSL_set_tlsext_host_name(ssl, host.c_str());
        if (SSL_connect(ssl) != 1) {
            SSL_free(ssl);
            close(sock);
            m_lastError = "TLS handshake failed with " + host;
            return false;
        }
    }
#endif

    auto writeAll = [&](const char* data, size_t len) -> bool {
        size_t off = 0;
        while (off < len) {
            ssize_t n = 0;
#ifndef NO_OPENSSL
            if (ssl) {
                n = SSL_write(ssl, data + off, static_cast<int>(len - off));
            } else
#endif
            {
                n = send(sock, data + off, len - off, 0);
            }
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    };

    auto readSome = [&](uint8_t* buf, size_t cap) -> ssize_t {
        while (true) {
            ssize_t n = 0;
#ifndef NO_OPENSSL
            if (ssl) {
                n = SSL_read(ssl, buf, static_cast<int>(cap));
            } else
#endif
            {
                n = recv(sock, buf, cap, 0);
            }
            if (n < 0 && errno == EINTR) continue;
            return n;
        }
    };

    auto cleanup = [&]() {
#ifndef NO_OPENSSL
        if (ssl) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
            ssl = nullptr;
        }
#endif
        if (sock >= 0) {
            close(sock);
            sock = -1;
        }
    };

    std::string hostHeader = host;
    const int defPort = useTls ? 443 : 80;
    if (port != defPort) {
        hostHeader += ":" + std::to_string(port);
    }

    std::string req;
    req.reserve(512 + reqBody.size());
    req += method + " " + encodedPath + " HTTP/1.1\r\n";
    req += "Host: " + hostHeader + "\r\n";
    req += "User-Agent: EVO-Player/WebDAV\r\n";
    req += "Accept: */*\r\n";
    req += "Connection: close\r\n";
    for (const auto& h : extraHeaders) {
        if (!h.empty()) {
            req += h + "\r\n";
        }
    }
    if (!reqBody.empty()) {
        req += "Content-Length: " + std::to_string(reqBody.size()) + "\r\n";
    }
    req += "\r\n";
    req += reqBody;

    if (!writeAll(req.data(), req.size())) {
        cleanup();
        m_lastError = "Failed to send WebDAV request to " + host;
        return false;
    }

    /* Read headers first, then body up to Content-Length / EOF / cap. */
    std::vector<uint8_t> raw;
    raw.reserve(16384);
    size_t headerEnd = std::string::npos;
    int64_t contentLength = -1;
    bool chunked = false;
    bool isHead = iequals(method, "HEAD");
    const size_t kMaxHeaderBytes = 64 * 1024;

    uint8_t chunk[8192];
    while (true) {
        ssize_t r = readSome(chunk, sizeof(chunk));
        if (r < 0) {
            if (headerEnd != std::string::npos && contentLength < 0 && !chunked) {
                break;
            }
            cleanup();
            m_lastError = "Connection timed out reading from " + host;
            return false;
        }
        if (r == 0) break;

        raw.insert(raw.end(), chunk, chunk + r);

        if (headerEnd == std::string::npos) {
            const char* p = reinterpret_cast<const char*>(raw.data());
            for (size_t i = 0; i + 3 < raw.size(); ++i) {
                if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') {
                    headerEnd = i + 4;
                    break;
                }
            }
            if (headerEnd == std::string::npos) {
                if (raw.size() > kMaxHeaderBytes) {
                    cleanup();
                    m_lastError = "HTTP response headers too large";
                    return false;
                }
                continue;
            }

            /* Parse status line & headers */
            std::string hdrText(reinterpret_cast<const char*>(raw.data()), headerEnd);
            size_t lineStart = 0;
            bool firstLine = true;
            while (lineStart < hdrText.size()) {
                size_t lineEnd = hdrText.find("\r\n", lineStart);
                if (lineEnd == std::string::npos) break;
                std::string line = hdrText.substr(lineStart, lineEnd - lineStart);
                lineStart = lineEnd + 2;
                if (line.empty()) break;

                if (firstLine) {
                    firstLine = false;
                    size_t sp = line.find(' ');
                    if (sp != std::string::npos) {
                        outResp.statusCode = std::atoi(line.c_str() + sp + 1);
                    }
                    continue;
                }
                size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                std::string key = trimAscii(line.substr(0, colon));
                std::string val = trimAscii(line.substr(colon + 1));
                if (iequals(key, "Content-Length")) {
                    contentLength = std::strtoll(val.c_str(), nullptr, 10);
                } else if (iequals(key, "Transfer-Encoding") && containsCi(val, "chunked")) {
                    chunked = true;
                } else if (iequals(key, "Location")) {
                    outResp.location = val;
                } else if (iequals(key, "Content-Type")) {
                    outResp.contentType = val;
                }
            }

            if (isHead || outResp.statusCode == 204 || outResp.statusCode == 304) {
                break;
            }
            if (contentLength >= 0 && static_cast<size_t>(contentLength) > maxBodyBytes) {
                cleanup();
                m_lastError = "Response exceeds size limit";
                return false;
            }
        }

        if (headerEnd != std::string::npos) {
            const size_t bodyGot = raw.size() - headerEnd;
            if (!chunked && contentLength >= 0 && bodyGot >= static_cast<size_t>(contentLength)) {
                break;
            }
            if (bodyGot > maxBodyBytes + (chunked ? 65536u : 0u)) {
                cleanup();
                m_lastError = "Response exceeds size limit";
                return false;
            }
        }
    }

    cleanup();

    if (headerEnd == std::string::npos || outResp.statusCode <= 0) {
        m_lastError = "Malformed HTTP response from " + host;
        return false;
    }

    const uint8_t* bodyPtr = raw.data() + headerEnd;
    size_t bodyLen = raw.size() - headerEnd;
    if (isHead || outResp.statusCode == 204 || outResp.statusCode == 304) {
        outResp.body.clear();
        return true;
    }
    if (chunked) {
        if (!decodeChunkedBody(bodyPtr, bodyLen, maxBodyBytes, outResp.body)) {
            m_lastError = "Malformed chunked response from " + host;
            return false;
        }
    } else {
        if (contentLength >= 0 && bodyLen > static_cast<size_t>(contentLength)) {
            bodyLen = static_cast<size_t>(contentLength);
        }
        if (bodyLen > maxBodyBytes) {
            m_lastError = "Response exceeds size limit";
            return false;
        }
        outResp.body.assign(bodyPtr, bodyPtr + bodyLen);
    }
    return true;
}

bool WebDavClient::sendRequestWithRedirects(const std::string& method,
                                            const std::string& remotePath,
                                            const std::vector<std::string>& extraHeaders,
                                            const std::string& reqBody,
                                            size_t maxBodyBytes,
                                            int timeoutSec,
                                            WebDavHttpResponse& outResp) {
    std::string curHost = m_host;
    int curPort = m_port;
    bool curTls = m_useTls;
    std::string curMethod = method;
    std::string curPath = encodePath(remotePath);
    std::string curBody = reqBody;
    bool sendAuth = true;

    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        std::vector<std::string> hdrs = extraHeaders;
        if (sendAuth) {
            std::string auth = buildAuthHeader();
            if (!auth.empty()) hdrs.push_back(auth);
        }

        if (!executeRequest(curHost, curPort, curTls, curMethod, curPath,
                            hdrs, curBody, maxBodyBytes, timeoutSec, outResp)) {
            m_lastHttpStatus = 0;
            return false;
        }
        m_lastHttpStatus = outResp.statusCode;

        const int st = outResp.statusCode;
        if (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) {
            if (outResp.location.empty() || hop == kMaxRedirects) {
                return true;
            }
            ParsedHttpUrl next;
            if (parseHttpUrl(outResp.location, next)) {
                /* Reject HTTPS -> HTTP downgrade when credentials would be carried */
                if (curTls && !next.useTls && sendAuth && !buildAuthHeader().empty()) {
                    sendAuth = false;
                }
                const bool sameOrigin = (next.useTls == m_useTls) &&
                                        (next.port == m_port) &&
                                        iequals(next.host, m_host);
                if (!sameOrigin) {
                    /* Critical for Alist/CDN 302 redirects: strip Basic Auth cross-origin. */
                    sendAuth = false;
                }
                curHost = next.host;
                curPort = next.port;
                curTls = next.useTls;
                curPath = next.pathAndQuery;
            } else if (!outResp.location.empty() && outResp.location.front() == '/') {
                curPath = outResp.location;
            } else {
                return true;
            }
            if (st == 303 && !iequals(curMethod, "GET") && !iequals(curMethod, "HEAD")) {
                curMethod = "GET";
                curBody.clear();
            }
            continue;
        }
        return true;
    }
    return true;
}

bool WebDavClient::probePath(const std::string& remotePath, int& outHttpStatus, std::string& outError) {
    outHttpStatus = 0;
    outError.clear();
    static const std::string kBody =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<D:propfind xmlns:D=\"DAV:\"><D:prop><D:resourcetype/></D:prop></D:propfind>";

    std::vector<std::string> hdrs = {
        "Depth: 0",
        "Content-Type: application/xml; charset=utf-8"
    };
    WebDavHttpResponse resp;
    if (!sendRequestWithRedirects("PROPFIND", remotePath, hdrs, kBody,
                                  kMaxPropfindBytes, m_timeoutSec, resp)) {
        outError = m_lastError;
        return false;
    }
    outHttpStatus = resp.statusCode;

    /* Some WebDAV servers reject Depth: 0 with 400/403; retry once with Depth: 1. */
    if (resp.statusCode == 400 || resp.statusCode == 403) {
        hdrs[0] = "Depth: 1";
        if (sendRequestWithRedirects("PROPFIND", remotePath, hdrs, kBody,
                                     kMaxPropfindBytes, m_timeoutSec, resp)) {
            outHttpStatus = resp.statusCode;
        }
    }

    if (outHttpStatus == 207 || (outHttpStatus >= 200 && outHttpStatus < 300)) {
        return true;
    }
    if (outHttpStatus == 401 || outHttpStatus == 403) {
        outError = "Login rejected (HTTP " + std::to_string(outHttpStatus) + ")";
    } else if (outHttpStatus == 404) {
        outError = "Folder not found (HTTP 404)";
    } else if (outHttpStatus == 405 || outHttpStatus == 501) {
        outError = "Server does not support WebDAV (HTTP " + std::to_string(outHttpStatus) + ")";
    } else {
        outError = "WebDAV error (HTTP " + std::to_string(outHttpStatus) + ")";
    }
    m_lastError = outError;
    return false;
}

bool WebDavClient::list(const std::string& remotePath, std::vector<WebDavFileEntry>& outEntries) {
    outEntries.clear();
    m_lastError.clear();

    static const std::string kBody =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<D:propfind xmlns:D=\"DAV:\">"
        "<D:prop><D:resourcetype/><D:getcontentlength/><D:getlastmodified/><D:displayname/></D:prop>"
        "</D:propfind>";

    std::string reqPath = normalizePath(remotePath);
    if (reqPath.back() != '/') reqPath.push_back('/');

    std::vector<std::string> hdrs = {
        "Depth: 1",
        "Content-Type: application/xml; charset=utf-8"
    };

    WebDavHttpResponse resp;
    if (!sendRequestWithRedirects("PROPFIND", reqPath, hdrs, kBody,
                                  kMaxPropfindBytes, m_timeoutSec, resp)) {
        EVO_LOGW("webdav", "PROPFIND %s:%d failed: %s", m_host.c_str(), m_port, m_lastError.c_str());
        return false;
    }

    if (resp.statusCode != 207 && !(resp.statusCode >= 200 && resp.statusCode < 300)) {
        m_lastError = "WebDAV PROPFIND failed (HTTP " + std::to_string(resp.statusCode) + ")";
        EVO_LOGW("webdav", "PROPFIND %s:%d HTTP %d", m_host.c_str(), m_port, resp.statusCode);
        return false;
    }

    std::string xml(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
    if (!parsePropfindXml(xml, reqPath, outEntries)) {
        m_lastError = "Invalid WebDAV XML response";
        EVO_LOGW("webdav", "PROPFIND %s:%d returned non-DAV XML (%zu bytes)",
                 m_host.c_str(), m_port, resp.body.size());
        return false;
    }
    return true;
}

bool WebDavClient::retrieveFile(const std::string& remotePath, size_t maxBytes,
                                std::vector<uint8_t>& out, int timeoutSecOverride) {
    out.clear();
    m_lastError.clear();
    const int timeout = (timeoutSecOverride > 0) ? timeoutSecOverride : m_timeoutSec;
    WebDavHttpResponse resp;
    if (!sendRequestWithRedirects("GET", remotePath, {}, "", maxBytes, timeout, resp)) {
        return false;
    }
    if (resp.statusCode < 200 || resp.statusCode >= 300) {
        m_lastError = "WebDAV GET failed (HTTP " + std::to_string(resp.statusCode) + ")";
        return false;
    }
    out = std::move(resp.body);
    return true;
}

} // namespace evo
