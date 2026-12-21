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

    # 1. NetworkStorageService.hpp — add WEBDAV / WEBDAVS enum values
    ok &= apply_ops(repo, "projects/evoplayer/core/include/evo/services/NetworkStorageService.hpp", [
        (
            "NetworkProtocol enum values",
            "regex",
            r"(?P<ind>[ \t]*)SMB\s*=\s*1\s*\n\};",
            r"\g<ind>SMB = 1,\n\g<ind>WEBDAV = 2,   // [WEBDAV]\n\g<ind>WEBDAVS = 3   // [WEBDAV]\n};",
            "WEBDAV = 2",
        ),
    ], args.check)

    # 2. NetworkStorageService.cpp — thin delegation hooks (all anchors unique, 0 warnings)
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
            "saveConfig protocol mapping",
            "literal",
            'cJSON_AddStringToObject(item, "protocol", (s.protocol == NetworkProtocol::SMB) ? "smb" : "ftp");',
            'cJSON_AddStringToObject(item, "protocol", webDavProtocolToJson(s.protocol)); // [WEBDAV]',
            "webDavProtocolToJson",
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
            r'\g<ind>"${MEDIA}/src/evo_webdav_io.c" # [WEBDAV]\n'
            r'\g<ind>"${REPO_ROOT}/tests/test_webdav.cpp" # [WEBDAV]',
            "test_webdav.cpp",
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

    # 8. BrowserScreen.cpp — Add Server chooser (3rd item: WebDAV) + parse/draft/autoName hooks
    ok &= apply_ops(repo, "projects/evoplayer/core/src/screens/BrowserScreen.cpp", [
        (
            "include NetworkStorageWebDav.hpp",
            "literal",
            '#include "evo/services/NetworkStorageService.hpp"',
            '#include "evo/services/NetworkStorageService.hpp"\n#include "evo/services/NetworkStorageWebDav.hpp" // [WEBDAV]',
            "NetworkStorageWebDav.hpp",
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
    ], args.check)

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
