#include "evo/services/NetworkStorageWebDav.hpp"
#include "evo/services/NetArtSidecar.hpp"
#include "evo/services/WebDavClient.hpp"
#include "evo_smb_io.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace evo {

namespace {

std::string trimWs(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

bool hostEqualsCi(const std::string& a, const std::string& b) {
    return a.size() == b.size() && strncasecmp(a.c_str(), b.c_str(), a.size()) == 0;
}

int defaultWebDavPort(NetworkProtocol p) {
    return (p == NetworkProtocol::WEBDAVS) ? 443 : 80;
}

std::string webDavScheme(NetworkProtocol p) {
    return (p == NetworkProtocol::WEBDAVS) ? "webdavs://" : "webdav://";
}

bool compareEntries(const BrowserEntry& a, const BrowserEntry& b) {
    const bool aDir = (a.category == FileCategory::Folder);
    const bool bDir = (b.category == FileCategory::Folder);
    if (aDir != bDir) return aDir;
    return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
}

/* BrowserScreen initializes m_networkRemotePath to "/" on share entry and appends
 * "/<folderName>" as the user navigates down. Join share.startPath (e.g. "/dav")
 * transparently without duplicating the prefix when remotePath already carries it. */
std::string resolveWebDavRemotePath(const std::string& startPath, const std::string& remotePath) {
    const std::string base = WebDavClient::normalizePath(startPath.empty() ? "/" : startPath);
    const std::string rel = WebDavClient::normalizePath(remotePath.empty() ? "/" : remotePath);
    if (base == "/") return rel;
    if (rel == "/") return base;
    if (rel == base || (rel.rfind(base, 0) == 0 && rel[base.size()] == '/')) {
        return rel;
    }
    return WebDavClient::normalizePath(base + "/" + rel);
}

} // namespace

bool isWebDavProtocol(NetworkProtocol proto) {
    return proto == NetworkProtocol::WEBDAV || proto == NetworkProtocol::WEBDAVS;
}

const char* webDavProtocolToJson(NetworkProtocol proto) {
    if (proto == NetworkProtocol::WEBDAVS) return "webdavs";
    if (proto == NetworkProtocol::WEBDAV) return "webdav";
    return (proto == NetworkProtocol::SMB) ? "smb" : "ftp";
}

bool webDavProtocolFromJson(const char* str, NetworkProtocol& outProto) {
    if (!str) return false;
    if (std::strcmp(str, "webdavs") == 0) {
        outProto = NetworkProtocol::WEBDAVS;
        return true;
    }
    if (std::strcmp(str, "webdav") == 0) {
        outProto = NetworkProtocol::WEBDAV;
        return true;
    }
    return false;
}

bool parseWebDavServerUrl(const std::string& url, std::string& outHost, int& outPort) {
    size_t prefixLen = 0;
    int defPort = 80;
    if (url.compare(0, 10, "webdavs://") == 0) {
        prefixLen = 10;
        defPort = 443;
    } else if (url.compare(0, 9, "webdav://") == 0) {
        prefixLen = 9;
        defPort = 80;
    } else {
        return false;
    }

    const size_t slash = url.find('/', prefixLen);
    std::string auth = url.substr(prefixLen, slash == std::string::npos ? std::string::npos : slash - prefixLen);
    const size_t at = auth.rfind('@');
    if (at != std::string::npos) auth = auth.substr(at + 1);

    outHost = auth;
    outPort = defPort;
    const size_t colon = auth.rfind(':');
    if (colon != std::string::npos) {
        outHost = auth.substr(0, colon);
        outPort = std::atoi(auth.c_str() + colon + 1);
    }
    return !outHost.empty() && outPort > 0 && outPort <= 65535;
}

bool parseWebDavUrl(const std::string& input, NetworkShare& outShare) {
    std::string t = trimWs(input);
    if (t.empty()) return false;

    NetworkProtocol proto = isWebDavProtocol(outShare.protocol)
                                ? outShare.protocol
                                : NetworkProtocol::WEBDAV;

    if (strncasecmp(t.c_str(), "https://", 8) == 0) {
        proto = NetworkProtocol::WEBDAVS;
        t = t.substr(8);
    } else if (strncasecmp(t.c_str(), "webdavs://", 10) == 0) {
        proto = NetworkProtocol::WEBDAVS;
        t = t.substr(10);
    } else if (strncasecmp(t.c_str(), "http://", 7) == 0) {
        proto = NetworkProtocol::WEBDAV;
        t = t.substr(7);
    } else if (strncasecmp(t.c_str(), "webdav://", 9) == 0) {
        proto = NetworkProtocol::WEBDAV;
        t = t.substr(9);
    }

    std::string user;
    std::string pass;
    size_t slash = t.find('/');
    std::string authority = (slash == std::string::npos) ? t : t.substr(0, slash);
    std::string startPath = (slash == std::string::npos) ? "/" : t.substr(slash);

    size_t at = authority.rfind('@');
    if (at != std::string::npos) {
        std::string auth = authority.substr(0, at);
        authority = authority.substr(at + 1);
        size_t c = auth.find(':');
        if (c == std::string::npos) {
            user = evo_url_decode_string(auth);
        } else {
            user = evo_url_decode_string(auth.substr(0, c));
            pass = evo_url_decode_string(auth.substr(c + 1));
        }
    }

    std::string host = authority;
    int port = defaultWebDavPort(proto);
    size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        host = authority.substr(0, colon);
        int parsed = std::atoi(authority.c_str() + colon + 1);
        if (parsed <= 0 || parsed > 65535) return false;
        port = parsed;
    }
    if (host.empty()) return false;

    startPath = WebDavClient::normalizePath(WebDavClient::decodePath(startPath));

    outShare.protocol = proto;
    outShare.host = host;
    outShare.port = port;
    outShare.user = user;
    outShare.password = pass;
    outShare.domain.clear();
    outShare.startPath = startPath;
    outShare.name = autoWebDavShareName(outShare);
    return true;
}

std::string buildWebDavMediaUrl(const NetworkShare& share, const std::string& remotePath) {
    std::string creds;
    if (!share.user.empty() && share.user != "anonymous" && share.user != "guest") {
        creds = NetworkStorageService::percentEncode(share.user);
        if (!share.password.empty()) {
            creds += ":" + NetworkStorageService::percentEncode(share.password);
        }
        creds += "@";
    }
    const int defPort = defaultWebDavPort(share.protocol);
    std::string portStr;
    if (share.port > 0 && share.port != defPort) {
        portStr = ":" + std::to_string(share.port);
    }
    std::string cleanPath = resolveWebDavRemotePath(share.startPath, remotePath);
    return webDavScheme(share.protocol) + creds + share.host + portStr + WebDavClient::encodePath(cleanPath);
}

std::string attachWebDavCredentials(const std::string& url, const std::vector<NetworkShare>& shares) {
    NetworkProtocol proto = NetworkProtocol::WEBDAV;
    size_t prefixLen = 0;
    if (url.compare(0, 10, "webdavs://") == 0) {
        proto = NetworkProtocol::WEBDAVS;
        prefixLen = 10;
    } else if (url.compare(0, 9, "webdav://") == 0) {
        proto = NetworkProtocol::WEBDAV;
        prefixLen = 9;
    } else {
        return url;
    }

    const int defPort = defaultWebDavPort(proto);
    size_t authEnd = url.find_first_of("/?#", prefixLen);
    std::string auth = (authEnd == std::string::npos)
                           ? url.substr(prefixLen)
                           : url.substr(prefixLen, authEnd - prefixLen);
    std::string pathPart = (authEnd == std::string::npos) ? "/" : url.substr(authEnd);

    if (auth.find('@') != std::string::npos) return url;

    std::string host = auth;
    int port = defPort;
    size_t colon = auth.rfind(':');
    if (colon != std::string::npos) {
        host = auth.substr(0, colon);
        int parsed = std::atoi(auth.c_str() + colon + 1);
        if (parsed > 0 && parsed <= 65535) port = parsed;
    }
    if (host.empty()) return url;

    const std::string decodedPath = WebDavClient::normalizePath(WebDavClient::decodePath(pathPart));
    const NetworkShare* match = nullptr;

    for (auto it = shares.rbegin(); it != shares.rend(); ++it) {
        const auto& s = *it;
        if (s.protocol != proto) continue;
        int sPort = (s.port > 0) ? s.port : defPort;
        if (sPort != port || !hostEqualsCi(s.host, host)) continue;
        std::string prefix = WebDavClient::normalizePath(s.startPath);
        if (prefix == "/" ||
            (decodedPath.rfind(prefix, 0) == 0 &&
             (decodedPath.size() == prefix.size() || decodedPath[prefix.size()] == '/'))) {
            match = &s;
            break;
        }
    }
    if (!match) {
        for (auto it = shares.rbegin(); it != shares.rend(); ++it) {
            const auto& s = *it;
            if (s.protocol != proto) continue;
            int sPort = (s.port > 0) ? s.port : defPort;
            if (sPort == port && hostEqualsCi(s.host, host)) {
                match = &s;
                break;
            }
        }
    }
    if (!match || match->user.empty() || match->user == "anonymous" || match->user == "guest") {
        return url;
    }

    std::string creds = NetworkStorageService::percentEncode(match->user);
    if (!match->password.empty()) {
        creds += ":" + NetworkStorageService::percentEncode(match->password);
    }
    creds += "@";

    std::string portStr;
    if (match->port > 0 && match->port != defPort) {
        portStr = ":" + std::to_string(match->port);
    }
    return webDavScheme(proto) + creds + match->host + portStr + pathPart;
}

std::string buildWebDavEditUrl(const NetworkShare& share) {
    std::string scheme = (share.protocol == NetworkProtocol::WEBDAVS) ? "https://" : "http://";
    std::string creds;
    if (!share.user.empty() && share.user != "anonymous" && share.user != "guest") {
        creds = share.user;
        if (!share.password.empty()) creds += ":" + share.password;
        creds += "@";
    }
    const int defPort = defaultWebDavPort(share.protocol);
    std::string portStr;
    if (share.port > 0 && share.port != defPort) {
        portStr = ":" + std::to_string(share.port);
    }
    std::string p = (share.startPath.size() > 1) ? share.startPath : "";
    return scheme + creds + share.host + portStr + p;
}

std::string formatWebDavDraftAddress(const NetworkShare& share) {
    std::string scheme = (share.protocol == NetworkProtocol::WEBDAVS) ? "https://" : "http://";
    const int defPort = defaultWebDavPort(share.protocol);
    std::string a = scheme + share.host;
    if (share.port > 0 && share.port != defPort) {
        a += ":" + std::to_string(share.port);
    }
    if (share.startPath.size() > 1) {
        a += share.startPath;
    }
    return a;
}

std::string autoWebDavShareName(const NetworkShare& share) {
    const int defPort = defaultWebDavPort(share.protocol);
    std::string out = share.host;
    if (share.port > 0 && share.port != defPort) {
        out += ":" + std::to_string(share.port);
    }
    if (!share.startPath.empty() && share.startPath != "/") {
        out += share.startPath;
    }
    return out;
}

NetworkTestResult testWebDavConnection(const NetworkShare& share) {
    NetworkTestResult res;
    const bool useTls = (share.protocol == NetworkProtocol::WEBDAVS);
    const int port = (share.port > 0) ? share.port : defaultWebDavPort(share.protocol);

    if (NetworkStorageService::probeReachable(share.host, port, 3000, false) < 0) {
        res.stage = NetworkTestStage::Address;
        res.message = "Could not reach " + share.host + ":" + std::to_string(port);
        return res;
    }

    WebDavClient client;
    client.configure(share.host, port, useTls, share.user, share.password, 6);
    int httpStatus = 0;
    std::string err;
    const std::string targetPath = share.startPath.empty() ? "/" : share.startPath;
    if (client.probePath(targetPath, httpStatus, err)) {
        res.stage = NetworkTestStage::Ok;
        return res;
    }

    if (httpStatus == 0) {
        res.stage = NetworkTestStage::Address;
    } else if (httpStatus == 401 || httpStatus == 403) {
        res.stage = NetworkTestStage::Login;
    } else if (httpStatus == 404) {
        res.stage = NetworkTestStage::Folder;
    } else {
        res.stage = NetworkTestStage::Share;
    }
    res.message = err;
    return res;
}

bool listWebDavEntries(const NetworkShare& share,
                       const std::string& remotePath,
                       const NetworkStorageService& service,
                       std::vector<BrowserEntry>& outEntries,
                       std::string& outError) {
    outEntries.clear();
    outError.clear();

    const bool useTls = (share.protocol == NetworkProtocol::WEBDAVS);
    const int port = (share.port > 0) ? share.port : defaultWebDavPort(share.protocol);
    const std::string path = resolveWebDavRemotePath(share.startPath, remotePath);

    WebDavClient client;
    client.configure(share.host, port, useTls, share.user, share.password, 8);
    std::vector<WebDavFileEntry> davEntries;
    if (!client.list(path, davEntries)) {
        outError = client.getLastError();
        return false;
    }

    std::vector<SidecarEntry> siblings;
    if (share.art) {
        siblings.reserve(davEntries.size());
        for (const auto& de : davEntries) {
            siblings.push_back({ de.name, de.fullPath, de.isDirectory });
        }
    }

    const std::string serverKey = (useTls ? "webdavs://" : "webdav://") +
                                  share.host + ":" + std::to_string(port);

    outEntries.reserve(davEntries.size());
    for (const auto& de : davEntries) {
        BrowserEntry be;
        be.name = de.name;
        be.relativePath = de.fullPath;
        be.fullPath = de.isDirectory ? de.fullPath : buildWebDavMediaUrl(share, de.fullPath);
        be.category = de.isDirectory ? FileCategory::Folder : service.classifyFileName(de.name);
        be.directoryType = de.isDirectory ? 1 : 0;

        if (share.art && !de.isDirectory &&
            (be.category == FileCategory::Video || be.category == FileCategory::Audio)) {
            int sideIdx = pickSidecar(de.name, siblings);
            if (sideIdx >= 0 && static_cast<size_t>(sideIdx) < davEntries.size()) {
                const auto& art = davEntries[static_cast<size_t>(sideIdx)];
                be.artPath = art.fullPath;
                be.artKey = serverKey + "|" + art.fullPath + "|" +
                            std::to_string(art.size) + "|" + std::to_string(art.modifyTime);
            }
        }
        outEntries.push_back(std::move(be));
    }

    std::sort(outEntries.begin(), outEntries.end(), compareEntries);
    return true;
}

} // namespace evo
