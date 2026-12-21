#ifndef EVO_NETWORK_STORAGE_WEBDAV_HPP
#define EVO_NETWORK_STORAGE_WEBDAV_HPP

#include "evo/services/NetworkStorageService.hpp"
#include <string>
#include <vector>

namespace evo {

bool isWebDavProtocol(NetworkProtocol proto);
const char* webDavProtocolToJson(NetworkProtocol proto);
bool webDavProtocolFromJson(const char* str, NetworkProtocol& outProto);

/* Parses webdav:// or webdavs:// URL into host & default/explicit port for status probing. */
bool parseWebDavServerUrl(const std::string& url, std::string& outHost, int& outPort);

/* Parses user input into NetworkShare. Accepts:
 *   https://user:pass@nas:5244/dav
 *   http://192.168.1.10:5244/dav
 *   webdavs://nas/dav
 *   webdav://nas/dav
 *   192.168.1.10:5244/dav (uses outShare.protocol default if already WEBDAV/WEBDAVS, else WEBDAV)
 */
bool parseWebDavUrl(const std::string& input, NetworkShare& outShare);

std::string buildWebDavMediaUrl(const NetworkShare& share, const std::string& remotePath);
std::string attachWebDavCredentials(const std::string& url, const std::vector<NetworkShare>& shares);
std::string buildWebDavEditUrl(const NetworkShare& share);
std::string formatWebDavDraftAddress(const NetworkShare& share);
std::string autoWebDavShareName(const NetworkShare& share);

NetworkTestResult testWebDavConnection(const NetworkShare& share);
bool listWebDavEntries(const NetworkShare& share,
                       const std::string& remotePath,
                       const NetworkStorageService& service,
                       std::vector<BrowserEntry>& outEntries,
                       std::string& outError);

} // namespace evo

#endif // EVO_NETWORK_STORAGE_WEBDAV_HPP
