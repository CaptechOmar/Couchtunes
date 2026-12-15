// Builds a Homebrew Channel repository (apps.json + manifest + icon) for GitHub Pages.
// Usage: node scripts/gen-hbc-repo.mjs <ipk-file> <github-owner> <repo-name> <tag> <out-dir> [native-ipk-file]
// With a native-ipk the native Couchtunes app is listed next to the web app.
import { readFileSync, writeFileSync, mkdirSync, copyFileSync, statSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { basename } from 'node:path';

const [ipk, owner, repo, tag, out, nativeIpk] = process.argv.slice(2);
if (!out) { console.error('usage: gen-hbc-repo.mjs <ipk> <owner> <repo> <tag> <out-dir>'); process.exit(1); }
const info = JSON.parse(readFileSync(new URL('../webos/appinfo.json', import.meta.url)));
const pages = `https://${owner.toLowerCase()}.github.io/${repo}`;
const iconUri = `${pages}/${info.icon}`;
const manifest = {
  id: info.id, version: info.version, type: info.type, title: `${info.title} Web`,   // only the listing says Web; the app keeps its own name
  appDescription: 'Apple Music-style client for Navidrome and other Subsonic servers.',
  iconUri, sourceUrl: `https://github.com/${owner}/${repo}`, rootRequired: false,
  ipkUrl: `https://github.com/${owner}/${repo}/releases/download/${tag}/${basename(ipk)}`,
  ipkHash: { sha256: createHash('sha256').update(readFileSync(ipk)).digest('hex') },
  ipkSize: statSync(ipk).size,
};
const manifestFile = `${info.id}.manifest.json`;
const index = { packages: [{
  id: info.id, title: `${info.title} Web`, iconUri,
  manifestUrl: `${pages}/${manifestFile}`, manifest,
  pool: 'main', shortDescription: 'Apple Music-style Navidrome client',
}] };
const packages = index.packages;
if (nativeIpk) {
  const n = JSON.parse(readFileSync(new URL('../native/pkg/appinfo.json', import.meta.url)));
  const nIcon = 'native-icon.png', nIconUri = `${pages}/${nIcon}`;
  const nVer = (basename(nativeIpk).match(/_(\d[^_]*)_/) || [])[1] || n.version;   // ares-package names the file <id>_<version>_<arch>.ipk
  const nManifest = {
    id: n.id, version: nVer, type: 'native', title: `${n.title} Native`,
    appDescription: 'Native (C++/SDL2) Couchtunes for webOS: the same Apple Music-style player, built for speed.',
    iconUri: nIconUri, sourceUrl: `https://github.com/${owner}/${repo}`, rootRequired: false,
    ipkUrl: `https://github.com/${owner}/${repo}/releases/download/${tag}/${basename(nativeIpk)}`,
    ipkHash: { sha256: createHash('sha256').update(readFileSync(nativeIpk)).digest('hex') },
    ipkSize: statSync(nativeIpk).size,
  };
  mkdirSync(out, { recursive: true });
  copyFileSync(new URL(`../native/pkg/${n.icon}`, import.meta.url), `${out}/${nIcon}`);
  writeFileSync(`${out}/${n.id}.manifest.json`, JSON.stringify(nManifest, null, 2));
  packages.push({ id: n.id, title: `${n.title} Native`, iconUri: nIconUri, manifestUrl: `${pages}/${n.id}.manifest.json`, manifest: nManifest, pool: 'main', shortDescription: 'Native version of Couchtunes (faster on the TV)' });
}
mkdirSync(out, { recursive: true });
copyFileSync(new URL(`../webos/${info.icon}`, import.meta.url), `${out}/${info.icon}`);
writeFileSync(`${out}/${manifestFile}`, JSON.stringify(manifest, null, 2));
writeFileSync(`${out}/apps.json`, JSON.stringify(index, null, 2));
console.log(`Add this URL in Homebrew Channel: ${pages}/apps.json`);
