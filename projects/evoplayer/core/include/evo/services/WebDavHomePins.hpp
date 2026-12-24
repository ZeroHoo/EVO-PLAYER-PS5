#ifndef EVO_WEBDAV_HOME_PINS_HPP
#define EVO_WEBDAV_HOME_PINS_HPP

#include "evo/services/NetworkStorageService.hpp"
#include <string>
#include <vector>

namespace evo {

struct WebDavHomePin {
    std::string shareId;
    std::string path;   // Normalized remote path (e.g. "/" or "/dav/Movies")
    std::string name;   // Display title on Home Library shelf
};

struct WebDavResolvedHomePin {
    std::string shareId;
    std::string shareName;
    std::string fullPath;          // Canonical server path (e.g. "/dav/Movies")
    std::string browserRemotePath; // Path relative to share.startPath for BrowserScreen (e.g. "/Movies" or "/")
    std::string title;             // Home tile title
    std::string detail;            // Home tile subtitle
    bool fromShareFlag = false;    // True when sourced from NetworkShare::pinToHome
};

/*
 * Dual-mode WebDAV Home Screen shortcut store:
 *  1) JSON file: evo_data_path("evo_webdav_home_pins.json")
 *       [ { "shareId": "...", "path": "/dav/Movies", "name": "Movies" }, ... ]
 *     Supports pinning any number of subdirectories across any WebDAV shares.
 *  2) Share-level JSON flag: "pinToHome": true in evo_network_shares.json
 *     Pins the share's own startPath root directly to Home.
 *
 * UI toggles (Triangle inside a WebDAV folder, Square on a WebDAV server card,
 * or Options on a Home pinned tile) keep both stores consistent and clean.
 */
class WebDavHomePins {
public:
    static std::string pinsFilePath();
    static void invalidateCache();

    static std::vector<WebDavHomePin> loadRawPins(bool forceReload = false);
    static bool saveRawPins(const std::vector<WebDavHomePin>& pins);

    /* Resolves all currently valid pins against live WebDAV shares in NetworkStorageService.
     * Uses an in-memory mtime/size cache (checked at most once every 2 s) so 60 FPS Home
     * rendering performs zero per-frame disk I/O while picking up FTP edits automatically. */
    static std::vector<WebDavResolvedHomePin> collectActivePins();

    /* Normalizes a browser-relative or server-absolute path against share.startPath. */
    static std::string resolveSharePath(const NetworkShare& share, const std::string& path);

    /* Converts a server-absolute or relative path into BrowserScreen's m_networkRemotePath
     * (relative to share.startPath) so Circle/Back navigation never duplicates startPath. */
    static std::string toBrowserRemotePath(const NetworkShare& share, const std::string& path);

    /* Derives a clean default tile title (leaf folder name, or shareName for root). */
    static std::string defaultPinLabel(const std::string& shareName, const std::string& fullPath);

    /* Returns true if (share.id, path) is currently pinned to Home. */
    static bool isPinned(const NetworkShare& share, const std::string& path);

    /* Toggles a WebDAV share root or subdirectory pin. Returns true if now pinned, false if unpinned. */
    static bool togglePin(const NetworkShare& share, const std::string& path, const std::string& displayName = "");

    /* Explicitly unpins (shareId, path) — used by LaunchScreen OPTIONS shortcut. */
    static bool unpin(const std::string& shareId, const std::string& path);

    /* Removes all subdirectory pins belonging to a deleted share. */
    static void removePinsForShare(const std::string& shareId);
};

} // namespace evo

#endif // EVO_WEBDAV_HOME_PINS_HPP
