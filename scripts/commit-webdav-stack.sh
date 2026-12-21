#!/usr/bin/env bash
# Creates a clean 4-commit atomic stack on branch `feature/webdav` and enables
# `git rerere` so future `git fetch upstream && git rebase upstream/main` stays
# nearly conflict-free.
set -euo pipefail

BRANCH="${WEBDAV_BRANCH:-feature/webdav}"
git config rerere.enabled true

if git rev-parse --verify "${BRANCH}" >/dev/null 2>&1; then
    git checkout "${BRANCH}"
else
    git checkout -b "${BRANCH}"
fi

# Commit 1: Pure standalone new files (0% merge conflict on rebase)
git add \
    projects/evoplayer/core/include/evo/services/WebDavClient.hpp \
    projects/evoplayer/core/src/services/WebDavClient.cpp \
    projects/evoplayer/core/include/evo/services/NetworkStorageWebDav.hpp \
    projects/evoplayer/core/src/services/NetworkStorageWebDav.cpp \
    projects/evoplayer/media/include/evo_webdav_io.h \
    projects/evoplayer/media/src/evo_webdav_io.c \
    projects/evoplayer/webdav.mk \
    tests/test_webdav.cpp \
    scripts/apply-webdav-hooks.py \
    scripts/build-webdav-pkg.sh \
    scripts/commit-webdav-stack.sh \
    .github/workflows/build-webdav-pkg.yml \
    WEBDAV_IMPLEMENTATION.md
git commit -m "webdav: add standalone WebDavClient, evo_webdav_io, tests and CI workflow"

# Commit 2: Build and host test wiring
git add \
    projects/evoplayer/Makefile \
    tests/run_tests.sh \
    tests/test_runner.c
git commit -m "webdav: wire webdav.mk and host test runner"

# Commit 3: Core storage, cover art sidecar and stream I/O thin hooks
git add \
    projects/evoplayer/core/include/evo/services/NetworkStorageService.hpp \
    projects/evoplayer/core/src/services/NetworkStorageService.cpp \
    projects/evoplayer/core/include/evo/services/NetArtFetcher.hpp \
    projects/evoplayer/core/src/services/NetArtFetcher.cpp \
    projects/evoplayer/media/src/evo_stream_io.c \
    projects/evoplayer/src/evo_error.c
git commit -m "webdav: hook NetworkStorageService, NetArtFetcher and evo_stream_io"

# Commit 4: BrowserScreen UI hooks isolated in last commit
git add projects/evoplayer/core/src/screens/BrowserScreen.cpp
git commit -m "webdav: add BrowserScreen Add/Edit Server hooks"

echo ""
echo "Done! 4-commit stack ready on ${BRANCH}."
echo "Push to GitHub:"
echo "  git push -u origin ${BRANCH}"
echo ""
echo "Future upstream sync (low-conflict rebase):"
echo "  git remote add upstream https://github.com/sainsaji/EVO-PLAYER-PS5.git 2>/dev/null || true"
echo "  git fetch upstream && git rebase upstream/main"
