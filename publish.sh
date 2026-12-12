#!/bin/bash
# Publishes the newest successful Mac build on the download page
# https://jackysheitan.tailbe95bb.ts.net/hub/tonebox/ (files in ~/projects/hub/site/tonebox).
# Run by cron every hour; does nothing when the newest build is already published.
set -euo pipefail
GH="$HOME/bin/gh"; REPO=julienjcqmn-afk/tonebox
OUT="$HOME/projects/hub/site/tonebox"
read -r RUN NUM < <("$GH" run list -R "$REPO" -w build-mac.yml -s success -L 1 --json databaseId,number -q '.[0] | "\(.databaseId) \(.number)"')
[ -n "${RUN:-}" ] || exit 0
VERSION="0.1.$NUM"
[ "$(cat "$OUT/version.txt" 2>/dev/null)" = "$VERSION" ] && exit 0
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
"$GH" run download "$RUN" -R "$REPO" -n Tonebox-mac -D "$TMP"
T="$TMP/Tonebox-mac.tar.gz"
[ -f "$T" ] || { echo "build $VERSION has no Tonebox-mac.tar.gz" >&2; exit 1; }
tar -tzf "$T" | grep "^Tonebox.component/Contents/MacOS/Tonebox$" >/dev/null || { echo "archive looks wrong" >&2; exit 1; }
cp "$T" "$OUT/Tonebox-mac.tar.gz.new"
(cd "$OUT" && sha256sum Tonebox-mac.tar.gz.new | sed 's/\.new$//' > Tonebox-mac.tar.gz.sha256.new)
mv "$OUT/Tonebox-mac.tar.gz.new" "$OUT/Tonebox-mac.tar.gz"
mv "$OUT/Tonebox-mac.tar.gz.sha256.new" "$OUT/Tonebox-mac.tar.gz.sha256"
cp "$TMP/INSTALL.txt" "$OUT/INSTALL.txt" 2>/dev/null || true
echo "$VERSION" > "$OUT/version.txt"
date -u +%Y-%m-%d > "$OUT/date.txt"
chmod a+r "$OUT"/*
echo "published Tonebox $VERSION"
