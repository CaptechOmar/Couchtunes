#!/bin/bash
# Publishes a Homebrew Channel list for a pre-release on the hbc-beta branch (it never touches the stable list on Pages).
# Usage: scripts/publish-hbc-beta.sh <tag>      (needs GH_TOKEN, GITHUB_REPOSITORY, GITHUB_REPOSITORY_OWNER)
set -e
TAG="$1"; OWNER="$GITHUB_REPOSITORY_OWNER"; REPO="${GITHUB_REPOSITORY#*/}"
mkdir -p ipk native-ipk site
gh release download "$TAG" -R "$GITHUB_REPOSITORY" -p 'com.cadence.navidrome*.ipk' -D ipk
gh release download "$TAG" -R "$GITHUB_REPOSITORY" -p 'tv.captechomar.couchtunes*.ipk' -D native-ipk || true
HBC_BASE="https://raw.githubusercontent.com/$OWNER/$REPO/hbc-beta" HBC_TITLE_SUFFIX=" Beta" \
  node scripts/gen-hbc-repo.mjs ipk/*.ipk "$OWNER" "$REPO" "$TAG" site $(ls native-ipk/*.ipk 2>/dev/null)
cd site
git init -q -b hbc-beta
git config user.name "github-actions"; git config user.email "actions@users.noreply.github.com"
git add -A; git commit -q -m "Beta Homebrew Channel list for $TAG"
git push -q -f "https://x-access-token:${GH_TOKEN}@github.com/${GITHUB_REPOSITORY}.git" hbc-beta
echo "https://raw.githubusercontent.com/$OWNER/$REPO/hbc-beta/apps.json"
