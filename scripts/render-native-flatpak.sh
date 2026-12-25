#!/usr/bin/env bash
# Fills in the app id and owner for the native Flatpak and writes the files to flatpak/native/out/.
# Usage: scripts/render-native-flatpak.sh <github-owner> [branch]      (prints the manifest path; branch defaults to master, use beta for pre-releases)
# The app id is the same one the earlier Electron Flatpak used, so people who installed that one get the native app as an update.
set -euo pipefail
cd "$(dirname "$0")/.."
OWNER="${1:?Give your GitHub user or organisation name}"
BRANCH="${2:-master}"
SAFE="$(echo "$OWNER" | tr 'A-Z-' 'a-z_')"
APP_ID="io.github.${SAFE}.Couchtunes"
OUT=flatpak/native/out
mkdir -p "$OUT"
sed "s/@APP_ID@/${APP_ID}/g" flatpak/native/couchtunes-native.desktop > "$OUT/${APP_ID}.desktop"
if [ "$BRANCH" != master ]; then sed -i "s/^Name=Couchtunes\$/Name=Couchtunes (${BRANCH^})/" "$OUT/${APP_ID}.desktop"; fi
sed -e "s/@APP_ID@/${APP_ID}/g" -e "s/@OWNER@/${OWNER}/g" flatpak/couchtunes.metainfo.xml > "$OUT/${APP_ID}.metainfo.xml"
sed "s/@APP_ID@/${APP_ID}/g" flatpak/native/couchtunes-native.yml > "$OUT/${APP_ID}.yml"
if [ "$BRANCH" != master ]; then sed -i "s/^app-id: .*/&\nbranch: ${BRANCH}/" "$OUT/${APP_ID}.yml"; fi
echo "flatpak/native/out/${APP_ID}.yml"
