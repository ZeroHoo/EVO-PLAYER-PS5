#!/usr/bin/env python3
"""
scripts/apply-webdav-hooks.py — Apply or check minimal WebDAV thin hooks.

Design goal:
  Keep >90% of WebDAV code in standalone new files and inject only tiny,
  `[WEBDAV]`-marked dispatch hooks into upstream files so future
  `git rebase origin/main` stays nearly conflict-free.

Usage:
  python3 scripts/apply-webdav-hooks.py --check   # Dry-run anchor verification
  python3 scripts/apply-webdav-hooks.py --apply   # Apply hooks idempotently
"""

import argparse
import pathlib
import re
import sys


def apply_ops(repo: pathlib.Path, rel_path: str, ops: list, dry_run: bool) -> bool:
    p = repo / rel_path
    if not p.exists():
        print(f"[ERROR] Missing target file: {rel_path}")
        return False

    orig = p.read_text(encoding="utf-8")
    text = orig
    changed = 0
    already = 0

    for desc, mode, pattern, replacement, guard in ops:
        if guard in text:
            already += 1
            continue

        if mode == "literal":
            cnt = text.count(pattern)
            if cnt == 0:
                print(f"[MISS]  {rel_path}: anchor not found for '{desc}'")
                return False
            if cnt > 1:
                print(f"[WARN]  {rel_path}: anchor matched {cnt} times for '{desc}', patching first occurrence")
            text = text.replace(pattern, replacement, 1)
            changed += 1
        elif mode == "regex":
            matches = list(re.finditer(pattern, text, flags=re.MULTILINE))
            if not matches:
                print(f"[MISS]  {rel_path}: regex anchor not found for '{desc}'")
                return False
            if len(matches) > 1:
                print(f"[WARN]  {rel_path}: regex matched {len(matches)} times for '{desc}', patching first occurrence")
            text = re.sub(pattern, replacement, text, count=1, flags=re.MULTILINE)
            changed += 1
        else:
            raise ValueError(f"Unknown mode: {mode}")

    if changed > 0:
        if dry_run:
            print(f"[CHECK] {rel_path}: {changed} hook(s) ready to apply ({already} already present)")
        else:
            p.write_text(text.replace("\r\n", "\n"), encoding="utf-8", newline="\n")
            print(f"[APPLY] {rel_path}: applied {changed} hook(s) ({already} already present)")
    else:
        print(f"[OK]    {rel_path}: all {already} hook(s) already applied")
    return True


def main() -> int:
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true", help="Verify all upstream anchors without modifying files")
    mode.add_argument("--apply", action="store_true", help="Apply minimal thin hooks idempotently")
    ap.add_argument("--repo", default=".", help="Path to EVO-PLAYER-PS5 repository root")
    args = ap.parse_args()

    repo = pathlib.Path(args.repo).resolve()
    ok = True

    # 1. NetworkStorageService.hpp — WEBDAV/WEBDAVS enum + pinToHome field + share list accessor
    ok &= apply_ops(repo, "projects/evoplayer/core/include/evo/services/NetworkStorageService.hpp", [
        (
            "NetworkProtocol enum values",
            "regex",
            r"(?P<ind>[ \t]*)SMB\s*=\s*1\s*\n\};",
            r"\g<ind>SMB = 1,\n\g<ind>WEBDAV = 2,   // [WEBDAV]\n\g<ind>WEBDAVS = 3   // [WEBDAV]\n};",
            "WEBDAV = 2",
        ),
        (
            "NetworkShare::pinToHome field",
            "regex",
            r"(?P<ind>[ \t]*)(bool\s+art(?:\s*=\s*(?:true|false))?\s*;)",
            r"\g<ind>\g<2>\n\g<ind>bool pinToHome = false; // [WEBDAV:home-pin]",
            "pinToHome",
        ),
        (
            "NetworkStorageService::getWebDavAllShares accessor",
            "regex",
            r"(?P<ind>[ \t]*)(const\s+NetworkShare\*\s+getShare\s*\([^)]*\)\s*(?:const\s*)?;)",
            r"\g<ind>\g<2>\n\g<ind>const std::vector<NetworkShare>& getWebDavAllShares() const { return m_shares; } // [WEBDAV:home-pin]",
            "getWebDavAllShares",
        ),
    ], args.check)

    # 2. NetworkStorageService.cpp — thin delegation hooks + pinToHome JSON persistence
    nss_cpp = "projects/evoplayer/core/src/services/NetworkStorageService.cpp"
    ok &= apply_ops(repo, nss_cpp, [
        (
            "include NetworkStorageWebDav.hpp",
            "literal",
            '#include "evo/services/NetworkStorageService.hpp"',
            '#include "evo/services/NetworkStorageService.hpp"\n#include "evo/services/NetworkStorageWebDav.hpp" // [WEBDAV]',
            "NetworkStorageWebDav.hpp",
        ),
        (
            "parseServerUrl webdav(s)://",
            "regex",
            r'(?P<ind>[ \t]*)else if \(url\.compare\(0, 6, "ftp://"\) == 0\) \{ ftp = true; port = 21; \}',
            r'\g<0>\n\g<ind>else if (parseWebDavServerUrl(url, host, port)) { ftp = false; return true; } // [WEBDAV]',
            "parseWebDavServerUrl",
        ),
        (
            "loadConfig protocol mapping",
            "regex",
            r'(?P<ind>[ \t]*)(share\.protocol\s*=\s*\(std::strcmp\(jProto->valuestring,\s*"smb"\)\s*==\s*0\)\s*\n?[ \t]*\?\s*NetworkProtocol::SMB\s*:\s*NetworkProtocol::FTP;)',
            r'\g<ind>if (!webDavProtocolFromJson(jProto->valuestring, share.protocol)) { // [WEBDAV]\n'
            r'\g<ind>    \g<2>\n'
            r'\g<ind>}',
            "webDavProtocolFromJson",
        ),
        (
            "loadConfig pinToHome field",
            "regex",
            r'(?P<ind>[ \t]*)(if \(jArt && cJSON_IsBool\(jArt\)\) \{\n[ \t]*share\.art = cJSON_IsTrue\(jArt\);\n[ \t]*\})',
            r'\g<ind>\g<2>\n'
            r'\g<ind>cJSON* jPin = cJSON_GetObjectItem(item, "pinToHome"); // [WEBDAV:home-pin]\n'
            r'\g<ind>if (jPin && cJSON_IsBool(jPin)) {\n'
            r'\g<ind>    share.pinToHome = cJSON_IsTrue(jPin);\n'
            r'\g<ind>}',
            'cJSON_GetObjectItem(item, "pinToHome")',
        ),
        (
            "saveConfig protocol mapping",
            "literal",
            'cJSON_AddStringToObject(item, "protocol", (s.protocol == NetworkProtocol::SMB) ? "smb" : "ftp");',
            'cJSON_AddStringToObject(item, "protocol", webDavProtocolToJson(s.protocol)); // [WEBDAV]',
            "webDavProtocolToJson",
        ),
        (
            "saveConfig pinToHome field",
            "regex",
            r'(?P<ind>[ \t]*)(if \(!s\.art\) \{\n[ \t]*cJSON_AddItemToObject\(item, "art", cJSON_CreateFalse\(\)\);\n[ \t]*\})',
            r'\g<ind>\g<2>\n'
            r'\g<ind>if (s.pinToHome) { // [WEBDAV:home-pin]\n'
            r'\g<ind>    cJSON_AddItemToObject(item, "pinToHome", cJSON_CreateTrue());\n'
            r'\g<ind>}',
            '"pinToHome", cJSON_CreateTrue()',
        ),
        (
            "buildMediaUrl delegation",
            "regex",
            r'(std::string cleanPath = remotePath;[\s\S]{0,180}?\n)(?P<ind>[ \t]*)(if \(share\.protocol == NetworkProtocol::SMB\) \{)',
            r'\g<1>\g<ind>if (isWebDavProtocol(share.protocol)) { return buildWebDavMediaUrl(share, cleanPath); } // [WEBDAV]\n\g<ind>\g<3>',
            "buildWebDavMediaUrl",
        ),
        (
            "attachCredentials delegation",
            "regex",
            r'(?P<ind>[ \t]*)(if \(url\.rfind\("smb://", 0\) == 0\) \{)',
            r'\g<ind>if (url.rfind("webdav://", 0) == 0 || url.rfind("webdavs://", 0) == 0) { return attachWebDavCredentials(url, shares); } // [WEBDAV]\n\g<ind>\g<2>',
            "attachWebDavCredentials",
        ),
        (
            "listEntries webdav delegation",
            "regex",
            r'(?P<ind>[ \t]*)(if \(share->protocol == NetworkProtocol::SMB\)\s*\{?)',
            r'\g<ind>if (isWebDavProtocol(share->protocol)) { return listWebDavEntries(*share, remotePath, *this, outEntries, outError); } // [WEBDAV]\n\g<ind>\g<2>',
            "listWebDavEntries",
        ),
        (
            "testConnection webdav delegation",
            "literal",
            "NetworkTestResult NetworkStorageService::testConnection(const NetworkShare& share) {",
            "NetworkTestResult NetworkStorageService::testConnection(const NetworkShare& share) {\n    if (isWebDavProtocol(share.protocol)) return testWebDavConnection(share); // [WEBDAV]",
            "testWebDavConnection",
        ),
        (
            "buildEditUrl webdav delegation",
            "literal",
            "std::string NetworkStorageService::buildEditUrl(const NetworkShare& share) {",
            "std::string NetworkStorageService::buildEditUrl(const NetworkShare& share) {\n    if (isWebDavProtocol(share.protocol)) return buildWebDavEditUrl(share); // [WEBDAV]",
            "buildWebDavEditUrl",
        ),
    ], args.check)

    # 3. NetArtFetcher.hpp & NetArtFetcher.cpp — sidecar cover art over WebDAV (#230)
    ok &= apply_ops(repo, "projects/evoplayer/core/include/evo/services/NetArtFetcher.hpp", [
        (
            "include WebDavClient.hpp",
            "literal",
            '#include "evo/services/SmbClient.hpp"',
            '#include "evo/services/SmbClient.hpp"\n#include "evo/services/WebDavClient.hpp" // [WEBDAV]',
            "WebDavClient.hpp",
        ),
        (
            "m_webdav member",
            "regex",
            r"(?P<ind>[ \t]*)(FtpClient m_ftp;)",
            r"\g<ind>\g<2>\n\g<ind>WebDavClient m_webdav; // [WEBDAV]",
            "m_webdav",
        ),
    ], args.check)

    ok &= apply_ops(repo, "projects/evoplayer/core/src/services/NetArtFetcher.cpp", [
        (
            "disconnect m_webdav",
            "regex",
            r"(m_smb\.disconnect\(\);\n(?P<ind>[ \t]*)m_ftp\.disconnect\(\);)",
            r"\g<1>\n\g<ind>m_webdav.disconnect(); // [WEBDAV]",
            "m_webdav.disconnect()",
        ),
        (
            "fetch webdav sidecar image",
            "regex",
            r"(?P<ind>[ \t]*)(if \(s\.protocol == NetworkProtocol::SMB\) \{)",
            r"\g<ind>if (s.protocol == NetworkProtocol::WEBDAV || s.protocol == NetworkProtocol::WEBDAVS) { // [WEBDAV]\n"
            r"\g<ind>    const bool tls = (s.protocol == NetworkProtocol::WEBDAVS);\n"
            r"\g<ind>    m_webdav.configure(s.host, s.port > 0 ? s.port : (tls ? 443 : 80), tls, s.user, s.password, 6);\n"
            r"\g<ind>    return m_webdav.retrieveFile(req.path, MaxImageBytes, out, 6);\n"
            r"\g<ind>}\n"
            r"\g<ind>\g<2>",
            "NetworkProtocol::WEBDAV",
        ),
    ], args.check)

    # 4. evo_stream_io.c — resolve webdav(s):// into http(s):// + per-open Authorization (with 302 auth strip)
    ok &= apply_ops(repo, "projects/evoplayer/media/src/evo_stream_io.c", [
        (
            "include evo_webdav_io.h",
            "literal",
            '#include "evo_smb_io.h"',
            '#include "evo_smb_io.h"\n#include "evo_webdav_io.h" /* [WEBDAV] */',
            "evo_webdav_io.h",
        ),
        (
            "mark webdav(s):// as network stream",
            "literal",
            'strncmp(path, "smb://", 6) == 0);',
            'strncmp(path, "smb://", 6) == 0 ||\n                      evo_webdav_is_url(path)); /* [WEBDAV] */',
            "evo_webdav_is_url",
        ),
        (
            "resolve webdav stream URL & per-open headers before evo_pio / avformat_open_input",
            "regex",
            r'(?P<ind>[ \t]*)if \(ctx->is_network\) \{\n(?P<ind2>[ \t]*)evo_stream_io_apply_network_options\(&opts, path\);',
            r'\g<ind>char wd_url[2048] = {0}; /* [WEBDAV] */\n'
            r'\g<ind>char wd_hdrs[1024] = {0};\n'
            r'\g<ind>const char *open_path = path;\n'
            r'\g<ind>const char *open_hdrs = evo_stream_headers;\n'
            r'\g<ind>if (evo_webdav_is_url(path) && evo_webdav_resolve_stream(path, wd_url, sizeof(wd_url), wd_hdrs, sizeof(wd_hdrs)) == 0) {\n'
            r'\g<ind>    open_path = wd_url;\n'
            r'\g<ind>    if (wd_hdrs[0]) open_hdrs = wd_hdrs;\n'
            r'\g<ind>}\n'
            r'\g<ind>if (ctx->is_network) {\n'
            r'\g<ind2>evo_stream_io_apply_network_options(&opts, open_path);\n'
            r'\g<ind2>if (wd_hdrs[0]) av_dict_set(&opts, "headers", wd_hdrs, 0); /* [WEBDAV] */',
            "evo_webdav_resolve_stream",
        ),
        (
            "pass resolved open_path & open_hdrs to evo_pio_open",
            "regex",
            r'(?P<ind>[ \t]*)if \(ctx->is_network && !evo_stream_io_url_is_playlist\(path\) &&\n'
            r'(?P<ind2>[ \t]*)strncmp\(path, "http", 4\) == 0\) \{\n'
            r'(?P<ind3>[ \t]*)ctx->pio = evo_pio_open\(path, evo_stream_headers, evo_stream_user_agent\);',
            r'\g<ind>if (ctx->is_network && !evo_stream_io_url_is_playlist(open_path) &&\n'
            r'\g<ind2>strncmp(open_path, "http", 4) == 0) { /* [WEBDAV] */\n'
            r'\g<ind3>ctx->pio = evo_pio_open(open_path, open_hdrs, evo_stream_user_agent);',
            "evo_pio_open(open_path, open_hdrs",
        ),
        (
            "pass resolved open_path to avformat_open_input",
            "literal",
            'int rc = avformat_open_input(&fmt, path, NULL, &opts);',
            'int rc = avformat_open_input(&fmt, open_path, NULL, &opts); /* [WEBDAV] */',
            "avformat_open_input(&fmt, open_path",
        ),
    ], args.check)

    # 5. evo_error.c — strip user:pass@ from webdav:// and webdavs:// in logs
    ok &= apply_ops(repo, "projects/evoplayer/src/evo_error.c", [
        (
            "sanitize webdav:// and webdavs:// URLs in logs",
            "literal",
            '(scheme_len == 5 && strncasecmp(scheme_start, "https", 5) == 0)) {',
            '(scheme_len == 5 && strncasecmp(scheme_start, "https", 5) == 0) ||\n'
            '        (scheme_len == 6 && strncasecmp(scheme_start, "webdav", 6) == 0) || /* [WEBDAV] */\n'
            '        (scheme_len == 7 && strncasecmp(scheme_start, "webdavs", 7) == 0)) {',
            '"webdav", 6',
        ),
    ], args.check)

    # 6. projects/evoplayer/Makefile — single-line `-include webdav.mk`
    ok &= apply_ops(repo, "projects/evoplayer/Makefile", [
        (
            "include webdav.mk fragment",
            "literal",
            "CORE_OBJS := $(CORE_SRCS:.cpp=.o)",
            "CORE_OBJS := $(CORE_SRCS:.cpp=.o)\n-include webdav.mk # [WEBDAV]",
            "-include webdav.mk",
        ),
    ], args.check)

    # 7. tests/run_tests.sh & tests/test_runner.c — wire host unit tests
    ok &= apply_ops(repo, "tests/run_tests.sh", [
        (
            "add WebDAV sources and test_webdav.cpp to SRCS",
            "regex",
            r'(?P<ind>[ \t]*)"\$\{CORE\}/src/services/NetworkStorageService\.cpp"',
            r'\g<ind>"${CORE}/src/services/NetworkStorageService.cpp"\n'
            r'\g<ind>"${CORE}/src/services/WebDavClient.cpp" # [WEBDAV]\n'
            r'\g<ind>"${CORE}/src/services/NetworkStorageWebDav.cpp" # [WEBDAV]\n'
            r'\g<ind>"${CORE}/src/services/WebDavHomePins.cpp" # [WEBDAV:home-pin]\n'
            r'\g<ind>"${MEDIA}/src/evo_webdav_io.c" # [WEBDAV]\n'
            r'\g<ind>"${REPO_ROOT}/tests/test_webdav.cpp" # [WEBDAV]',
            "test_webdav.cpp",
        ),
        (
            "upgrade existing run_tests.sh with WebDavHomePins.cpp",
            "regex",
            r'(?P<ind>[ \t]*)"\$\{CORE\}/src/services/NetworkStorageWebDav\.cpp"[^\n]*',
            r'\g<0>\n\g<ind>"${CORE}/src/services/WebDavHomePins.cpp" # [WEBDAV:home-pin]',
            "WebDavHomePins.cpp",
        ),
    ], args.check)

    ok &= apply_ops(repo, "tests/test_runner.c", [
        (
            "declare and run test_webdav_all()",
            "regex",
            r"(?P<ind>[ \t]*)test_cov_netstore\(\);",
            r"\g<ind>test_cov_netstore();\n\g<ind>extern void test_webdav_all(void); test_webdav_all(); /* [WEBDAV] */",
            "test_webdav_all",
        ),
    ], args.check)

    # 8. BrowserScreen.hpp — expose openWebDavFolder & handleWebDavHomePinToggle
    ok &= apply_ops(repo, "projects/evoplayer/core/include/evo/screens/BrowserScreen.hpp", [
        (
            "BrowserScreen::openWebDavFolder & handleWebDavHomePinToggle declarations",
            "regex",
            r"(?P<ind>[ \t]*)(void setSource\(int sourceIndex\);)",
            r"\g<ind>\g<2>\n"
            r"\g<ind>void openWebDavFolder(const std::string& shareId, const std::string& remotePath); // [WEBDAV:home-pin]\n"
            r"\g<ind>bool handleWebDavHomePinToggle(); // [WEBDAV:home-pin]",
            "openWebDavFolder",
        ),
    ], args.check)

    # 9. BrowserScreen.cpp — Add Server chooser + Home Pin direct jump & UI toggle
    ok &= apply_ops(repo, "projects/evoplayer/core/src/screens/BrowserScreen.cpp", [
        (
            "include NetworkStorageWebDav.hpp",
            "literal",
            '#include "evo/services/NetworkStorageService.hpp"',
            '#include "evo/services/NetworkStorageService.hpp"\n#include "evo/services/NetworkStorageWebDav.hpp" // [WEBDAV]',
            "NetworkStorageWebDav.hpp",
        ),
        (
            "include WebDavHomePins.hpp",
            "regex",
            r'#include "evo/services/NetworkStorageWebDav\.hpp"[^\n]*',
            r'\g<0>\n#include "evo/services/WebDavHomePins.hpp" // [WEBDAV:home-pin]',
            "WebDavHomePins.hpp",
        ),
        (
            "parseAddAddress webdav dispatch",
            "regex",
            r"(?P<ind>[ \t]*)(if \(proto == NetworkProtocol::SMB\) \{)",
            r"\g<ind>if (isWebDavProtocol(proto)) { // [WEBDAV]\n"
            r"\g<ind>    if (!parseWebDavUrl(t, d)) return false;\n"
            r"\g<ind>    s_addDraft = d;\n"
            r"\g<ind>    return !d.user.empty();\n"
            r"\g<ind>}\n"
            r"\g<ind>\g<2>",
            "parseWebDavUrl(t, d)",
        ),
        (
            "draftAddressText webdav formatting",
            "literal",
            "static std::string draftAddressText() {",
            "static std::string draftAddressText() {\n    if (isWebDavProtocol(s_addDraft.protocol)) return formatWebDavDraftAddress(s_addDraft); // [WEBDAV]",
            "formatWebDavDraftAddress",
        ),
        (
            "autoShareName webdav formatting",
            "literal",
            "static std::string autoShareName(const NetworkShare& s) {",
            "static std::string autoShareName(const NetworkShare& s) {\n    if (isWebDavProtocol(s.protocol)) return autoWebDavShareName(s); // [WEBDAV]",
            "autoWebDavShareName",
        ),
        (
            "keep Grid focus onEnter while loading direct WebDAV folder from Home",
            "regex",
            r"(?P<ind>[ \t]*)if \(m_items\.empty\(\)\) \{\n(?P<ind2>[ \t]*)m_focusPane = BrowserFocusPane::Sidebar;",
            r"\g<ind>if (m_items.empty() && !(m_activeSource == 2 && !m_networkShareId.empty())) { // [WEBDAV:home-pin]\n"
            r"\g<ind2>m_focusPane = BrowserFocusPane::Sidebar;",
            "!(m_activeSource == 2 && !m_networkShareId.empty())",
        ),
        (
            "define BrowserScreen::openWebDavFolder & handleWebDavHomePinToggle",
            "literal",
            "void BrowserScreen::openSearch() {",
            "void BrowserScreen::openWebDavFolder(const std::string& shareId, const std::string& remotePath) { // [WEBDAV:home-pin]\n"
            "    m_activeSource = 2;\n"
            "    m_sidebarIndex = 2;\n"
            "    m_focusPane = BrowserFocusPane::Grid;\n"
            "    m_categoryFilter = -1;\n"
            "    m_filterIndex = 0;\n"
            "    m_isSearching = false;\n"
            "    m_searchQuery.clear();\n"
            "    m_returnFocusPath.clear();\n"
            "    m_networkShareId = shareId;\n"
            "    m_networkRemotePath = remotePath.empty() ? \"/\" : remotePath;\n"
            "    if (const auto* share = NetworkStorageService::getInstance().getShare(shareId)) {\n"
            "        if (isWebDavProtocol(share->protocol)) {\n"
            "            m_networkRemotePath = WebDavHomePins::toBrowserRemotePath(*share, m_networkRemotePath);\n"
            "        }\n"
            "    }\n"
            "    m_netKey.clear();\n"
            "    m_netState = NetListState::Idle;\n"
            "    m_netEntries.clear();\n"
            "    m_netError.clear();\n"
            "    m_selectedIndex = 0;\n"
            "    m_scrollOffset = 0;\n"
            "    m_items.clear();\n"
            "}\n\n"
            "bool BrowserScreen::handleWebDavHomePinToggle() { // [WEBDAV:home-pin]\n"
            "    if (m_activeSource != 2) return false;\n"
            "    auto& ns = NetworkStorageService::getInstance();\n"
            "    if (m_networkShareId.empty()) {\n"
            "        if (m_selectedIndex < 0 || m_selectedIndex >= static_cast<int>(m_items.size())) return false;\n"
            "        const auto& item = m_items[static_cast<size_t>(m_selectedIndex)];\n"
            "        if (item.fullPath.rfind(\"netshare://\", 0) != 0) return false;\n"
            "        const std::string sid = item.fullPath.substr(11);\n"
            "        if (sid == \"add_server\" || sid == \"add\" || sid == \"add_smb\") return false;\n"
            "        const auto* share = ns.getShare(sid);\n"
            "        if (!share || !isWebDavProtocol(share->protocol)) return false;\n"
            "        const bool pinned = WebDavHomePins::togglePin(*share, \"/\", share->name);\n"
            "        toast(pinned ? \"PINNED TO HOME\" : \"UNPINNED FROM HOME\", share->name.c_str());\n"
            "        evo_feedback(EVO_FB_CONFIRM);\n"
            "        return true;\n"
            "    }\n"
            "    const auto* share = ns.getShare(m_networkShareId);\n"
            "    if (!share || !isWebDavProtocol(share->protocol)) return false;\n"
            "    std::string targetRel = m_networkRemotePath.empty() ? \"/\" : m_networkRemotePath;\n"
            "    std::string label;\n"
            "    if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_items.size())) {\n"
            "        const auto& item = m_items[static_cast<size_t>(m_selectedIndex)];\n"
            "        if (item.category == FileCategory::Folder && !item.name.empty() && item.name != \"..\") {\n"
            "            if (targetRel == \"/\" || targetRel.empty()) targetRel = \"/\" + item.name;\n"
            "            else targetRel = targetRel + \"/\" + item.name;\n"
            "            label = item.name;\n"
            "        }\n"
            "    }\n"
            "    const std::string fullPath = WebDavHomePins::resolveSharePath(*share, targetRel);\n"
            "    if (label.empty()) label = WebDavHomePins::defaultPinLabel(share->name, fullPath);\n"
            "    const bool pinned = WebDavHomePins::togglePin(*share, fullPath, label);\n"
            "    toast(pinned ? \"PINNED TO HOME\" : \"UNPINNED FROM HOME\", label.c_str());\n"
            "    evo_feedback(EVO_FB_CONFIRM);\n"
            "    return true;\n"
            "}\n\n"
            "void BrowserScreen::openSearch() {",
            "BrowserScreen::openWebDavFolder(",
        ),
        (
            "UI pin/unpin shortcut in BrowserScreen::handleInput (Triangle in WebDAV folder, Square on WebDAV server)",
            "regex",
            r"(?P<ind>[ \t]*)(// 0a1\. Remove Server Confirmation Modal)",
            r"\g<ind>// [WEBDAV:home-pin] Triangle inside a WebDAV folder or Square on a WebDAV server toggles Home pin\n"
            r"\g<ind>if (!m_actionMenuOpen && !m_showDeleteConfirm && !m_serverMenuOpen &&\n"
            r"\g<ind>    !s_addServerChooserOpen && !s_addSignInOpen && !s_pickOpen &&\n"
            r"\g<ind>    !s_addTesting && !m_removeShareConfirmOpen && !m_recentMenuOpen &&\n"
            r"\g<ind>    !m_showTransferDialog && m_focusPane == BrowserFocusPane::Grid && m_activeSource == 2) {\n"
            r"\g<ind>    const bool wantPin = (!m_networkShareId.empty() && (pressed & PadButtons::Triangle)) ||\n"
            r"\g<ind>                         (m_networkShareId.empty() && (pressed & PadButtons::Square));\n"
            r"\g<ind>    if (wantPin && handleWebDavHomePinToggle()) return true;\n"
            r"\g<ind>}\n\n"
            r"\g<ind>\g<2>",
            "if (wantPin && handleWebDavHomePinToggle()) return true;",
        ),
        (
            "cleanup Home pins when removing a WebDAV server",
            "regex",
            r"(?P<ind>[ \t]*)(NetworkStorageService::getInstance\(\)\.removeShare\(m_removeShareId\);)",
            r"\g<ind>\g<2>\n\g<ind>WebDavHomePins::removePinsForShare(m_removeShareId); // [WEBDAV:home-pin]",
            "WebDavHomePins::removePinsForShare",
        ),
        (
            "Add Server chooser Up wrap to 2",
            "regex",
            r"(s_addServerChooserFocused\s*=\s*(?:[^;\n]*:\s*)?)(1)(\s*;)",
            r"\g<1>2\g<3> // [WEBDAV:chooser-up]",
            "[WEBDAV:chooser-up]",
        ),
        (
            "Add Server chooser Down bound to < 2",
            "regex",
            r"(s_addServerChooserFocused\s*<\s*)(1)(\s*\))",
            r"\g<1>2\g<3> /* [WEBDAV:chooser-down] */",
            "[WEBDAV:chooser-down]",
        ),
        (
            "Add Server chooser Cross maps index 2 to WEBDAV",
            "regex",
            r"(?P<ind>[ \t]*)s_addDraft\.protocol\s*=\s*s_addServerChooserFocused\s*==\s*0\s*\?\s*NetworkProtocol::SMB\s*:\s*NetworkProtocol::FTP;",
            r"\g<ind>s_addDraft.protocol = (s_addServerChooserFocused == 0) ? NetworkProtocol::SMB\n"
            r"\g<ind>                      : (s_addServerChooserFocused == 1) ? NetworkProtocol::FTP\n"
            r"\g<ind>                      : NetworkProtocol::WEBDAV; // [WEBDAV]",
            "NetworkProtocol::WEBDAV; // [WEBDAV]",
        ),
        (
            "Add Server chooser menu count & WebDAV item",
            "regex",
            r'(?P<ind>[ \t]*)params\.action_target_sub\s*=\s*"SMB or FTP";\n'
            r'(?P<eyebrow>[ \t]*params\.action_menu_eyebrow\s*=\s*"ADD SERVER[^"]*";\n)'
            r'(?P<ind2>[ \t]*)params\.action_menu_count\s*=\s*2;',
            r'\g<ind>params.action_target_sub = "SMB, FTP or WebDAV"; // [WEBDAV]\n'
            r'\g<eyebrow>'
            r'\g<ind2>params.action_menu_count = 3; // [WEBDAV]',
            "SMB, FTP or WebDAV",
        ),
        (
            "Add Server chooser item[2] WebDAV server",
            "regex",
            r'(?P<ind>[ \t]*)(params\.action_menu_items\[1\]\.label\s*=\s*"FTP server";\n'
            r'[ \t]*params\.action_menu_items\[1\]\.desc\s*=\s*"Connect via Network FTP";\n'
            r'[ \t]*params\.action_menu_items\[1\]\.icon_path\s*=\s*"\.\./icons/icon_globe\.png";\n'
            r'[ \t]*params\.action_menu_items\[1\]\.danger\s*=\s*0;)',
            r'\g<ind>\g<2>\n\n'
            r'\g<ind>params.action_menu_items[2].label = "WebDAV server"; // [WEBDAV]\n'
            r'\g<ind>params.action_menu_items[2].desc = "Connect via WebDAV (HTTP / HTTPS)";\n'
            r'\g<ind>params.action_menu_items[2].icon_path = "../icons/icon_globe.png";\n'
            r'\g<ind>params.action_menu_items[2].danger = 0;',
            "WebDAV server",
        ),
        (
            "WebDAV badge on Network Storage server card",
            "regex",
            r'(?P<ind>[ \t]*)item\.badge\s*=\s*\(share\.protocol == NetworkProtocol::SMB\)\s*\?\s*"SMB"\s*:\s*"FTP";',
            r'\g<ind>item.badge = isWebDavProtocol(share.protocol) ? "WEBDAV" : ((share.protocol == NetworkProtocol::SMB) ? "SMB" : "FTP"); // [WEBDAV:home-pin]',
            'isWebDavProtocol(share.protocol) ? "WEBDAV"',
        ),
        (
            "Footer Triangle hint PIN TO HOME inside WebDAV folders",
            "regex",
            r'(?P<ind>[ \t]*)(if \(curItem\.fullPath\.rfind\("netshare://", 0\) != 0\) \{)',
            r'\g<ind>const auto* wdShare = (m_activeSource == 2 && !m_networkShareId.empty()) ? NetworkStorageService::getInstance().getShare(m_networkShareId) : nullptr; // [WEBDAV:home-pin]\n'
            r'\g<ind>if (wdShare && isWebDavProtocol(wdShare->protocol)) {\n'
            r'\g<ind>    params.footer_triangle_label = "PIN TO HOME";\n'
            r'\g<ind>} else \g<2>',
            'footer_triangle_label = "PIN TO HOME"',
        ),
        (
            "Server Options menu label for WebDAV shares",
            "regex",
            r'(?P<ind>[ \t]*)params\.action_target_sub\s*=\s*isSmb\s*\?\s*"(?P<smb_sub>[^"]*)"\s*:\s*"(?P<ftp_sub>[^"]*)";[ \t]*\n'
            r'(?P<ind2>[ \t]*)params\.action_menu_eyebrow\s*=\s*isSmb\s*\?\s*"(?P<smb_eye>[^"]*)"\s*:\s*"(?P<ftp_eye>[^"]*)";',
            r'\g<ind>const bool isWebDav = (share && isWebDavProtocol(share->protocol)); // [WEBDAV:home-pin]\n'
            r'\g<ind>params.action_target_sub = isWebDav ? "WebDAV Server" : (isSmb ? "\g<smb_sub>" : "\g<ftp_sub>");\n'
            r'\g<ind2>params.action_menu_eyebrow = isWebDav ? "OPTIONS • WEBDAV" : (isSmb ? "\g<smb_eye>" : "\g<ftp_eye>");',
            "isWebDavProtocol(share->protocol)); // [WEBDAV:home-pin]",
        ),
    ], args.check)

    # 10. LaunchScreen.cpp — Home Library shelf dynamic WebDAV pinned folders (6-slot sliding window + Options unpin)
    ok &= apply_ops(repo, "projects/evoplayer/core/src/screens/LaunchScreen.cpp", [
        (
            "include WebDavHomePins.hpp",
            "literal",
            '#include "evo/services/NetworkStorageService.hpp"',
            '#include "evo/services/NetworkStorageService.hpp"\n#include "evo/services/WebDavHomePins.hpp" // [WEBDAV:home-pin]',
            "WebDavHomePins.hpp",
        ),
        (
            "add HomeLibrarySlot builder for Library shelf + WebDAV pins",
            "regex",
            r"(?P<ind>[ \t]*)(int libraryTileCount\(\)\s*\{\n[ \t]*return EVO_ENABLE_EMBY \? 6 : 5;\n[ \t]*\})",
            r"\g<ind>\g<2>\n\n"
            r"\g<ind>struct HomeLibrarySlot { // [WEBDAV:home-pin]\n"
            r"\g<ind>    std::string title;\n"
            r"\g<ind>    std::string detail;\n"
            r"\g<ind>    std::string icon;\n"
            r"\g<ind>    LibAction action = LIB_BROWSE;\n"
            r"\g<ind>    bool isWebDavPin = false;\n"
            r"\g<ind>    std::string shareId;\n"
            r"\g<ind>    std::string fullPath;\n"
            r"\g<ind>    std::string browserRemotePath;\n"
            r"\g<ind>};\n\n"
            r"\g<ind>std::vector<HomeLibrarySlot> buildHomeLibrarySlots() {\n"
            r"\g<ind>    std::vector<HomeLibrarySlot> slots;\n"
            r"\g<ind>    const LibTile* base = libraryTiles();\n"
            r"\g<ind>    const int baseCount = libraryTileCount();\n"
            r"\g<ind>    if (baseCount > 0) {\n"
            r'\g<ind>        slots.push_back({ base[0].title, base[0].detail, base[0].icon, base[0].action, false, "", "", "" });\n'
            r"\g<ind>    }\n"
            r"\g<ind>    const auto pins = WebDavHomePins::collectActivePins();\n"
            r"\g<ind>    for (const auto& pin : pins) {\n"
            r'\g<ind>        slots.push_back({ pin.title, pin.detail, "../icons/icon_folder.png", LIB_BROWSE, true, pin.shareId, pin.fullPath, pin.browserRemotePath });\n'
            r"\g<ind>    }\n"
            r"\g<ind>    for (int i = 1; i < baseCount; ++i) {\n"
            r'\g<ind>        slots.push_back({ base[i].title, base[i].detail, base[i].icon, base[i].action, false, "", "", "" });\n'
            r"\g<ind>    }\n"
            r"\g<ind>    return slots;\n"
            r"\g<ind>}",
            "buildHomeLibrarySlots",
        ),
        (
            "LaunchScreen::navigate dynamic Library maxCol",
            "regex",
            r"(?P<ind>[ \t]*)maxCol\s*=\s*5;",
            r"\g<ind>maxCol = std::max(0, static_cast<int>(buildHomeLibrarySlots().size()) - 1); // [WEBDAV:home-pin]",
            "buildHomeLibrarySlots().size()",
        ),
        (
            "LaunchScreen::activateSelection dispatch pinned WebDAV tiles",
            "regex",
            r"(?P<ind>[ \t]*)if \(m_selectedCol < 0 \|\| m_selectedCol >= libraryTileCount\(\)\)\n"
            r"[ \t]*return;\n"
            r"[ \t]*switch \(libraryTiles\(\)\[m_selectedCol\]\.action\) \{",
            r"\g<ind>const auto slots = buildHomeLibrarySlots(); // [WEBDAV:home-pin]\n"
            r"\g<ind>if (m_selectedCol < 0 || m_selectedCol >= static_cast<int>(slots.size()))\n"
            r"\g<ind>    return;\n"
            r"\g<ind>const auto& chosenSlot = slots[static_cast<size_t>(m_selectedCol)];\n"
            r"\g<ind>if (chosenSlot.isWebDavPin) {\n"
            r"\g<ind>    if (auto bs = dynamic_cast<BrowserScreen*>(screenMgr->getScreen(ScreenId::UsbBrowser))) {\n"
            r"\g<ind>        bs->openWebDavFolder(chosenSlot.shareId, chosenSlot.browserRemotePath);\n"
            r"\g<ind>    }\n"
            r"\g<ind>    screenMgr->navigateTo(ScreenId::UsbBrowser);\n"
            r"\g<ind>    return;\n"
            r"\g<ind>}\n"
            r"\g<ind>switch (chosenSlot.action) {",
            "chosenSlot.isWebDavPin",
        ),
        (
            "LaunchScreen::activateSelection use chosenSlot.action inside LIB_BROWSE/RECENT/FAVORITES",
            "regex",
            r"libraryTiles\(\)\[m_selectedCol\]\.action == LIB_BROWSE[\s\S]{0,90}?libraryTiles\(\)\[m_selectedCol\]\.action == LIB_RECENT",
            r"chosenSlot.action == LIB_BROWSE) ? 0\n"
            r"                                  : (chosenSlot.action == LIB_RECENT",
            "chosenSlot.action == LIB_BROWSE",
        ),
        (
            "LaunchScreen::handleInput Options unpins focused WebDAV tile on Home",
            "regex",
            r"(?P<ind>[ \t]*)\} else if \(m_selectedRow == 1\) \{\n"
            r"(?P<ind2>[ \t]*)openRemoveConfirm\(m_selectedCol\);\n"
            r"[ \t]*\} else \{\n"
            r"[ \t]*evo_feedback\(EVO_FB_BOUNDARY\);\n"
            r"[ \t]*\}",
            r"\g<ind>} else if (m_selectedRow == 1) {\n"
            r"\g<ind2>openRemoveConfirm(m_selectedCol);\n"
            r"\g<ind>} else if (m_selectedRow == 2) { // [WEBDAV:home-pin]\n"
            r"\g<ind2>const auto slots = buildHomeLibrarySlots();\n"
            r"\g<ind2>if (m_selectedCol >= 0 && m_selectedCol < static_cast<int>(slots.size()) &&\n"
            r"\g<ind2>    slots[static_cast<size_t>(m_selectedCol)].isWebDavPin) {\n"
            r"\g<ind2>    const auto& s = slots[static_cast<size_t>(m_selectedCol)];\n"
            r"\g<ind2>    WebDavHomePins::unpin(s.shareId, s.fullPath);\n"
            r'\g<ind2>    toast("UNPINNED FROM HOME", s.title.c_str());\n'
            r"\g<ind2>    evo_feedback(EVO_FB_CONFIRM);\n"
            r"\g<ind2>    const int nextTotal = static_cast<int>(buildHomeLibrarySlots().size());\n"
            r"\g<ind2>    if (m_selectedCol >= nextTotal && nextTotal > 0) m_selectedCol = nextTotal - 1;\n"
            r"\g<ind2>} else {\n"
            r"\g<ind2>    evo_feedback(EVO_FB_BOUNDARY);\n"
            r"\g<ind2>}\n"
            r"\g<ind>} else {\n"
            r"\g<ind2>evo_feedback(EVO_FB_BOUNDARY);\n"
            r"\g<ind>}",
            "WebDavHomePins::unpin(s.shareId",
        ),
        (
            "LaunchScreen::render sliding 6-tile Library shelf with WebDAV pins",
            "regex",
            r"(?P<ind>[ \t]*)const LibTile\* lib = libraryTiles\(\);\n"
            r"[ \t]*params\.library_visible = libraryTileCount\(\);\n\n?"
            r"[ \t]*for \(int i = 0; i < params\.library_visible; \+\+i\) \{\n"
            r"[ \t]*params\.library\[i\]\.title = lib\[i\]\.title;\n"
            r"[ \t]*params\.library\[i\]\.detail = lib\[i\]\.detail;\n"
            r"[ \t]*params\.library\[i\]\.icon_path = lib\[i\]\.icon;\n"
            r"[ \t]*params\.library\[i\]\.progress = -1;\n"
            r"[ \t]*params\.library\[i\]\.art = nullptr;\n"
            r"[ \t]*params\.library\[i\]\.is_focused = \(!railFocused && m_selectedRow == 2 && m_selectedCol == i\);\n"
            r"[ \t]*\}",
            r"\g<ind>static std::vector<HomeLibrarySlot> s_homeSlots; // [WEBDAV:home-pin]\n"
            r"\g<ind>s_homeSlots = buildHomeLibrarySlots();\n"
            r"\g<ind>const int totalSlots = static_cast<int>(s_homeSlots.size());\n"
            r"\g<ind>if (m_selectedRow == 2 && m_selectedCol >= totalSlots && totalSlots > 0) {\n"
            r"\g<ind>    m_selectedCol = totalSlots - 1;\n"
            r"\g<ind>}\n"
            r"\g<ind>int winStart = 0;\n"
            r"\g<ind>if (totalSlots > EVO_RMLUI_TILES && m_selectedRow == 2 && m_selectedCol >= EVO_RMLUI_TILES) {\n"
            r"\g<ind>    winStart = m_selectedCol - EVO_RMLUI_TILES + 1;\n"
            r"\g<ind>    if (winStart + EVO_RMLUI_TILES > totalSlots) winStart = totalSlots - EVO_RMLUI_TILES;\n"
            r"\g<ind>}\n"
            r"\g<ind>params.library_visible = std::min(totalSlots - winStart, EVO_RMLUI_TILES);\n"
            r"\g<ind>for (int i = 0; i < params.library_visible; ++i) {\n"
            r"\g<ind>    const int idx = winStart + i;\n"
            r"\g<ind>    params.library[i].title = s_homeSlots[static_cast<size_t>(idx)].title.c_str();\n"
            r"\g<ind>    params.library[i].detail = s_homeSlots[static_cast<size_t>(idx)].detail.c_str();\n"
            r"\g<ind>    params.library[i].icon_path = s_homeSlots[static_cast<size_t>(idx)].icon.c_str();\n"
            r"\g<ind>    params.library[i].progress = -1;\n"
            r"\g<ind>    params.library[i].art = nullptr;\n"
            r"\g<ind>    params.library[i].is_focused = (!railFocused && m_selectedRow == 2 && m_selectedCol == idx);\n"
            r"\g<ind>}",
            "s_homeSlots = buildHomeLibrarySlots()",
        ),
    ], args.check)

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
