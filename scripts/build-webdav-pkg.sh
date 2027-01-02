#!/usr/bin/env bash
# =============================================================================
# scripts/build-webdav-pkg.sh — Apply WebDAV hooks, run host unit tests,
# build PS5 .pkg in the pinned Docker toolchain, and emit a versioned .pkg.
#
# Run from the EVO-PLAYER-PS5 repository root (Git Bash / WSL / Linux / macOS):
#   ./scripts/build-webdav-pkg.sh
# =============================================================================
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${REPO_ROOT}"

VER="$(tr -d '[:space:]' < projects/evoplayer/VERSION)"
OUT_DIR="${REPO_ROOT}/output/pkg"
mkdir -p "${OUT_DIR}"

echo "==> [1/4] Checking & applying minimal [WEBDAV] thin hooks..."
python3 scripts/apply-webdav-hooks.py --apply --repo "${REPO_ROOT}"

echo "==> [2/4] Running host unit tests (including test_webdav_all)..."
docker compose run --rm ps5-dev ./tests/run_tests.sh

echo "==> [3/4] Building fake-signed PS5 .pkg inside pinned Docker toolchain..."
docker compose run --rm ps5-dev ./scripts/package-app.sh --clean --pkg

SRC_PKG="${REPO_ROOT}/output/app/PPSA99039.pkg"
DST_PKG="${OUT_DIR}/EVOPlayer-${VER}-webdav.pkg"
if [[ ! -f "${SRC_PKG}" ]]; then
    echo "ERROR: expected ${SRC_PKG} was not produced" >&2
    exit 1
fi

cp -f "${SRC_PKG}" "${DST_PKG}"
echo ""
echo "==> [4/4] Done! Versioned PS5 package ready:"
echo "    ${DST_PKG}"
ls -lh "${DST_PKG}"
