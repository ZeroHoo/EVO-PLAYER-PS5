#include "evo/services/WebDavHomePins.hpp"
#include "evo/services/NetworkStorageWebDav.hpp"
#include "evo/services/WebDavClient.hpp"
#include "evo_boot_log.h"
#include "evo_data_path.h"
#include "cJSON.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <time.h>

namespace evo {

namespace {

constexpr const char* kPinsFileName = "evo_webdav_home_pins.json";
constexpr size_t kMaxPinsFileBytes = 256 * 1024;
constexpr long long kCachePollIntervalMs = 2000;

struct PinsCacheState {
    bool initialized = false;
    bool fileExists = false;
    std::string cachedPath;
    time_t lastMtime = 0;
    off_t lastSize = 0;
    long long lastCheckMs = 0;
    std::vector<WebDavHomePin> pins;
};

PinsCacheState g_pinsCache;

long long monoMsNow() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<long long>(ts.tv_sec) * 1000LL + static_cast<long long>(ts.tv_nsec / 1000000L);
}

std::string trimCopy(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

bool isShareRootPath(const NetworkShare& share, const std::string& fullPath) {
    const std::string base = WebDavClient::normalizePath(share.startPath.empty() ? "/" : share.startPath);
    const std::string norm = WebDavClient::normalizePath(fullPath.empty() ? "/" : fullPath);
    return norm == "/" || norm == base;
}

std::string makeTileDetail(const NetworkShare& share, const std::string& fullPath) {
    const std::string base = WebDavClient::normalizePath(share.startPath.empty() ? "/" : share.startPath);
    const std::string norm = WebDavClient::normalizePath(fullPath.empty() ? "/" : fullPath);
    if (norm == "/" || norm == base) {
        return "WebDAV · " + (base == "/" ? share.host : base);
    }
    return share.name.empty() ? ("WebDAV · " + norm) : (share.name + " · " + norm);
}

std::vector<WebDavHomePin> readPinsFromDisk(const std::string& path) {
    std::vector<WebDavHomePin> out;
    if (path.empty()) return out;

    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;

    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return out;
    }
    long len = std::ftell(f);
    if (len <= 0 || static_cast<size_t>(len) > kMaxPinsFileBytes) {
        std::fclose(f);
        return out;
    }
    std::rewind(f);

    std::string buf(static_cast<size_t>(len), '\0');
    const size_t got = std::fread(&buf[0], 1, buf.size(), f);
    std::fclose(f);
    if (got == 0) return out;
    buf.resize(got);

    cJSON* root = cJSON_Parse(buf.c_str());
    if (!root) {
        EVO_LOGW("webdav", "invalid JSON in %s - ignored", path.c_str());
        return out;
    }
    if (cJSON_IsArray(root)) {
        const int count = cJSON_GetArraySize(root);
        for (int i = 0; i < count; ++i) {
            cJSON* item = cJSON_GetArrayItem(root, i);
            if (!item || !cJSON_IsObject(item)) continue;
            cJSON* jShare = cJSON_GetObjectItem(item, "shareId");
            cJSON* jPath = cJSON_GetObjectItem(item, "path");
            cJSON* jName = cJSON_GetObjectItem(item, "name");

            WebDavHomePin pin;
            if (jShare && cJSON_IsString(jShare) && jShare->valuestring) {
                pin.shareId = trimCopy(jShare->valuestring);
            }
            if (jPath && cJSON_IsString(jPath) && jPath->valuestring) {
                pin.path = WebDavClient::normalizePath(trimCopy(jPath->valuestring));
            } else {
                pin.path = "/";
            }
            if (jName && cJSON_IsString(jName) && jName->valuestring) {
                pin.name = trimCopy(jName->valuestring);
            }
            if (!pin.shareId.empty()) {
                out.push_back(std::move(pin));
            }
        }
    }
    cJSON_Delete(root);
    return out;
}

} // namespace

std::string WebDavHomePins::pinsFilePath() {
    const char* p = evo_data_path(kPinsFileName);
    return p ? std::string(p) : std::string();
}

void WebDavHomePins::invalidateCache() {
    g_pinsCache.initialized = false;
    g_pinsCache.lastCheckMs = 0;
}

std::string WebDavHomePins::resolveSharePath(const NetworkShare& share, const std::string& path) {
    const std::string base = WebDavClient::normalizePath(share.startPath.empty() ? "/" : share.startPath);
    const std::string rel = WebDavClient::normalizePath(path.empty() ? "/" : path);
    if (base == "/") return rel;
    if (rel == "/") return base;
    if (rel == base || (rel.rfind(base, 0) == 0 && rel[base.size()] == '/')) {
        return rel;
    }
    return WebDavClient::normalizePath(base + "/" + rel);
}

std::string WebDavHomePins::toBrowserRemotePath(const NetworkShare& share, const std::string& path) {
    const std::string base = WebDavClient::normalizePath(share.startPath.empty() ? "/" : share.startPath);
    const std::string full = resolveSharePath(share, path);
    if (base == "/") return full;
    if (full == base) return "/";
    if (full.rfind(base, 0) == 0 && full.size() > base.size() && full[base.size()] == '/') {
        return WebDavClient::normalizePath(full.substr(base.size()));
    }
    return full;
}

std::string WebDavHomePins::defaultPinLabel(const std::string& shareName, const std::string& fullPath) {
    const std::string norm = WebDavClient::normalizePath(fullPath.empty() ? "/" : fullPath);
    if (norm != "/") {
        const size_t slash = norm.rfind('/');
        if (slash != std::string::npos && slash + 1 < norm.size()) {
            return norm.substr(slash + 1);
        }
    }
    return shareName.empty() ? "WebDAV" : shareName;
}

std::vector<WebDavHomePin> WebDavHomePins::loadRawPins(bool forceReload) {
    const std::string path = pinsFilePath();
    if (path.empty()) return {};

    const long long nowMs = monoMsNow();
    if (!forceReload && g_pinsCache.initialized && g_pinsCache.cachedPath == path) {
        if (nowMs >= g_pinsCache.lastCheckMs && (nowMs - g_pinsCache.lastCheckMs) < kCachePollIntervalMs) {
            return g_pinsCache.pins;
        }
    }

    struct stat st;
    const bool exists = (stat(path.c_str(), &st) == 0);
    const bool unchanged = (!forceReload &&
                            g_pinsCache.initialized &&
                            g_pinsCache.cachedPath == path &&
                            g_pinsCache.fileExists == exists &&
                            (!exists || (g_pinsCache.lastMtime == st.st_mtime && g_pinsCache.lastSize == st.st_size)));

    g_pinsCache.lastCheckMs = nowMs;
    if (unchanged) {
        return g_pinsCache.pins;
    }

    g_pinsCache.initialized = true;
    g_pinsCache.cachedPath = path;
    g_pinsCache.fileExists = exists;
    g_pinsCache.lastMtime = exists ? st.st_mtime : 0;
    g_pinsCache.lastSize = exists ? st.st_size : 0;
    g_pinsCache.pins = exists ? readPinsFromDisk(path) : std::vector<WebDavHomePin>{};
    return g_pinsCache.pins;
}

bool WebDavHomePins::saveRawPins(const std::vector<WebDavHomePin>& pins) {
    const std::string path = pinsFilePath();
    if (path.empty()) return false;

    cJSON* root = cJSON_CreateArray();
    if (!root) return false;

    std::vector<WebDavHomePin> cleaned;
    cleaned.reserve(pins.size());
    for (const auto& p : pins) {
        if (p.shareId.empty()) continue;
        WebDavHomePin itemPin;
        itemPin.shareId = p.shareId;
        itemPin.path = WebDavClient::normalizePath(p.path.empty() ? "/" : p.path);
        itemPin.name = p.name;

        cJSON* item = cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddStringToObject(item, "shareId", itemPin.shareId.c_str());
        cJSON_AddStringToObject(item, "path", itemPin.path.c_str());
        if (!itemPin.name.empty()) {
            cJSON_AddStringToObject(item, "name", itemPin.name.c_str());
        }
        cJSON_AddItemToArray(root, item);
        cleaned.push_back(std::move(itemPin));
    }

    char* rendered = cJSON_Print(root);
    cJSON_Delete(root);
    if (!rendered) return false;

    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        EVO_LOGE("webdav", "cannot save %s (errno %d)", path.c_str(), errno);
        std::free(rendered);
        return false;
    }
    const size_t n = std::strlen(rendered);
    const size_t put = std::fwrite(rendered, 1, n, f);
    const int closeRc = std::fclose(f);
    std::free(rendered);

    if (closeRc == 0 && put == n) {
        struct stat st;
        const bool exists = (stat(path.c_str(), &st) == 0);
        g_pinsCache.initialized = true;
        g_pinsCache.cachedPath = path;
        g_pinsCache.fileExists = exists;
        g_pinsCache.lastMtime = exists ? st.st_mtime : 0;
        g_pinsCache.lastSize = exists ? st.st_size : 0;
        g_pinsCache.lastCheckMs = monoMsNow();
        g_pinsCache.pins = std::move(cleaned);
        return true;
    }
    invalidateCache();
    return false;
}

std::vector<WebDavResolvedHomePin> WebDavHomePins::collectActivePins() {
    std::vector<WebDavResolvedHomePin> result;
    auto& ns = NetworkStorageService::getInstance();
    const auto& shares = ns.getWebDavAllShares();

    auto findShare = [&](const std::string& id) -> const NetworkShare* {
        for (const auto& s : shares) {
            if (s.id == id && isWebDavProtocol(s.protocol)) return &s;
        }
        return nullptr;
    };

    auto alreadyAdded = [&](const std::string& shareId, const std::string& fullPath) -> bool {
        for (const auto& r : result) {
            if (r.shareId == shareId && r.fullPath == fullPath) return true;
        }
        return false;
    };

    /* 1. Explicit subdirectory / share pins from evo_webdav_home_pins.json */
    const auto rawPins = loadRawPins(false);
    for (const auto& raw : rawPins) {
        const NetworkShare* share = findShare(raw.shareId);
        if (!share) continue;
        const std::string fullPath = resolveSharePath(*share, raw.path);
        if (alreadyAdded(share->id, fullPath)) continue;

        WebDavResolvedHomePin rp;
        rp.shareId = share->id;
        rp.shareName = share->name;
        rp.fullPath = fullPath;
        rp.browserRemotePath = toBrowserRemotePath(*share, fullPath);
        rp.title = raw.name.empty() ? defaultPinLabel(share->name, fullPath) : raw.name;
        rp.detail = makeTileDetail(*share, fullPath);
        rp.fromShareFlag = false;
        result.push_back(std::move(rp));
    }

    /* 2. Share-level "pinToHome": true in evo_network_shares.json */
    for (const auto& share : shares) {
        if (!isWebDavProtocol(share.protocol) || !share.pinToHome) continue;
        const std::string fullPath = resolveSharePath(share, "/");
        if (alreadyAdded(share.id, fullPath)) continue;

        WebDavResolvedHomePin rp;
        rp.shareId = share.id;
        rp.shareName = share.name;
        rp.fullPath = fullPath;
        rp.browserRemotePath = "/";
        rp.title = share.name.empty() ? defaultPinLabel(share.host, fullPath) : share.name;
        rp.detail = makeTileDetail(share, fullPath);
        rp.fromShareFlag = true;
        result.push_back(std::move(rp));
    }

    return result;
}

bool WebDavHomePins::isPinned(const NetworkShare& share, const std::string& path) {
    if (!isWebDavProtocol(share.protocol)) return false;
    const std::string fullPath = resolveSharePath(share, path);
    if (share.pinToHome && isShareRootPath(share, fullPath)) return true;

    const auto rawPins = loadRawPins(true);
    for (const auto& p : rawPins) {
        if (p.shareId == share.id && resolveSharePath(share, p.path) == fullPath) {
            return true;
        }
    }
    return false;
}

bool WebDavHomePins::togglePin(const NetworkShare& share, const std::string& path, const std::string& displayName) {
    if (!isWebDavProtocol(share.protocol)) return false;
    const std::string fullPath = resolveSharePath(share, path);
    const bool rootPin = isShareRootPath(share, fullPath);

    if (isPinned(share, fullPath)) {
        unpin(share.id, fullPath);
        return false;
    }

    if (rootPin) {
        NetworkShare updated = share;
        updated.pinToHome = true;
        NetworkStorageService::getInstance().addShare(updated);
        return true;
    }

    auto pins = loadRawPins(true);
    WebDavHomePin pin;
    pin.shareId = share.id;
    pin.path = fullPath;
    pin.name = displayName.empty() ? defaultPinLabel(share.name, fullPath) : displayName;
    pins.push_back(std::move(pin));
    saveRawPins(pins);
    return true;
}

bool WebDavHomePins::unpin(const std::string& shareId, const std::string& path) {
    auto& ns = NetworkStorageService::getInstance();
    const NetworkShare* share = ns.getShare(shareId);
    const std::string normTarget = share ? resolveSharePath(*share, path)
                                         : WebDavClient::normalizePath(path.empty() ? "/" : path);
    bool removed = false;

    if (share && isWebDavProtocol(share->protocol) && share->pinToHome && isShareRootPath(*share, normTarget)) {
        NetworkShare updated = *share;
        updated.pinToHome = false;
        ns.addShare(updated);
        removed = true;
    }

    auto pins = loadRawPins(true);
    const size_t before = pins.size();
    pins.erase(std::remove_if(pins.begin(), pins.end(), [&](const WebDavHomePin& p) {
        if (p.shareId != shareId) return false;
        const std::string pNorm = share ? resolveSharePath(*share, p.path)
                                        : WebDavClient::normalizePath(p.path.empty() ? "/" : p.path);
        return pNorm == normTarget;
    }), pins.end());

    if (pins.size() != before) {
        saveRawPins(pins);
        removed = true;
    }
    return removed;
}

void WebDavHomePins::removePinsForShare(const std::string& shareId) {
    if (shareId.empty()) return;
    auto pins = loadRawPins(true);
    const size_t before = pins.size();
    pins.erase(std::remove_if(pins.begin(), pins.end(), [&](const WebDavHomePin& p) {
        return p.shareId == shareId;
    }), pins.end());
    if (pins.size() != before) {
        saveRawPins(pins);
    }
}

} // namespace evo
