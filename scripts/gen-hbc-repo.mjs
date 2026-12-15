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

const shotBase = `https://raw.githubusercontent.com/${owner}/${repo}/main/docs/screenshots`;
const shots = [['listen-now', 'Listen now'], ['now-playing', 'Now Playing'], ['lyrics', 'Synced lyrics'], ['library-albums', 'Library'], ['album-view', 'An album'], ['search', 'Search'], ['remote-shortcuts', 'Remote shortcuts'], ['settings', 'Settings']];
function description(kind) {
  const nativeNote = kind === 'native'
    ? 'This is the **native** version: written in C++ with SDL2 instead of running in the TV\'s web browser, so it opens faster, scrolls more smoothly and uses far less CPU and memory while music plays. It looks and behaves like the web version. Gamepad support is not in it yet.'
    : 'This is the **web** version: the original Couchtunes, running in the TV\'s web app engine. There is also **Couchtunes Native** in this repository, a faster rewrite with the same look. Install only one of them.';
  return `# Couchtunes ${kind === 'native' ? 'Native' : 'Web'}

An Apple Music-style player for your own [Navidrome](https://www.navidrome.org) server (or any Subsonic / OpenSubsonic server), made for the living-room screen. Drive it with the TV remote: arrow keys, OK and Back.

${nativeNote}

## Features
- Listen now, Library (albums, artists, songs, radios), Favorites and Search with an on-screen keyboard
- Now Playing with an Up next queue, synced lyrics with animated intro dots, and internet radio
- Focus navigation with a lifted white highlight, like a TV interface
- Light and dark themes, selectable streaming quality, adjustable skip steps
- Remote shortcuts: the colored buttons and a shortcuts window
${kind === 'native' ? '- Scrobbling, the next song preloads so skipping is instant, and FLAC plays through an MP3 fallback\n' : ''}
## Screenshots
${shots.map(([f, t]) => `![${t}](${shotBase}/${f}.png)`).join('\n\n')}

Couchtunes is an independent, open-source project (MIT). It is not affiliated with Apple or Navidrome. Source and issues: https://github.com/${owner}/${repo}
`;
}
const manifest = {
  id: info.id, version: (basename(ipk).match(/_(\d[^_]*)_/) || [])[1] || info.version, type: info.type, title: `${info.title} Web`,   // only the listing says Web; the app keeps its own name
  appDescription: 'An Apple Music-style player for your own Navidrome (or any Subsonic) server, made for the TV remote. Listen now, Library, Favorites and Search with an on-screen keyboard; Now Playing with an Up next queue and synced lyrics; internet radio; light and dark themes. This is the web version. Couchtunes Native in this list is a faster, lighter rewrite with the same look: install only one of them. Screenshots and more: https://github.com/' + owner + '/' + repo,
  iconUri, sourceUrl: `https://github.com/${owner}/${repo}`, rootRequired: false,
  ipkUrl: `https://github.com/${owner}/${repo}/releases/download/${tag}/${basename(ipk)}`,
  ipkHash: { sha256: createHash('sha256').update(readFileSync(ipk)).digest('hex') },
  ipkSize: statSync(ipk).size,
};
const manifestFile = `${info.id}.manifest.json`;
const index = { packages: [{
  id: info.id, title: `${info.title} Web`, iconUri,
  manifestUrl: `${pages}/${manifestFile}`, manifest,
  pool: 'main', category: 'multimedia', shortDescription: 'Apple Music-style Navidrome client (web version)', fullDescriptionUrl: `${pages}/web-description.md`,
}] };
const packages = index.packages;
if (nativeIpk) {
  const n = JSON.parse(readFileSync(new URL('../native/pkg/appinfo.json', import.meta.url)));
  const nIcon = 'native-icon.png', nIconUri = `${pages}/${nIcon}`;
  const nVer = (basename(nativeIpk).match(/_(\d[^_]*)_/) || [])[1] || n.version;   // ares-package names the file <id>_<version>_<arch>.ipk
  const nManifest = {
    id: n.id, version: nVer, type: 'native', title: `${n.title} Native`,
    appDescription: 'The native (C++/SDL2) version of Couchtunes: the same Apple Music-style Navidrome player, but it opens faster, scrolls smoother and uses far less CPU and memory while music plays. Listen now, Library, Favorites and Search; Now Playing with Up next and synced lyrics; internet radio; scrobbling; the next song preloads. Install only one of Couchtunes Web and Couchtunes Native. Screenshots and more: https://github.com/' + owner + '/' + repo,
    iconUri: nIconUri, sourceUrl: `https://github.com/${owner}/${repo}`, rootRequired: false,
    ipkUrl: `https://github.com/${owner}/${repo}/releases/download/${tag}/${basename(nativeIpk)}`,
    ipkHash: { sha256: createHash('sha256').update(readFileSync(nativeIpk)).digest('hex') },
    ipkSize: statSync(nativeIpk).size,
  };
  mkdirSync(out, { recursive: true });
  copyFileSync(new URL(`../native/pkg/${n.icon}`, import.meta.url), `${out}/${nIcon}`);
  writeFileSync(`${out}/native-description.md`, description('native'));
  writeFileSync(`${out}/${n.id}.manifest.json`, JSON.stringify(nManifest, null, 2));
  packages.push({ id: n.id, title: `${n.title} Native`, iconUri: nIconUri, manifestUrl: `${pages}/${n.id}.manifest.json`, manifest: nManifest, pool: 'main', category: 'multimedia', shortDescription: 'Native version of Couchtunes: faster, lighter', fullDescriptionUrl: `${pages}/native-description.md` });
}
mkdirSync(out, { recursive: true });
writeFileSync(`${out}/web-description.md`, description('web'));
copyFileSync(new URL(`../webos/${info.icon}`, import.meta.url), `${out}/${info.icon}`);
writeFileSync(`${out}/${manifestFile}`, JSON.stringify(manifest, null, 2));
writeFileSync(`${out}/apps.json`, JSON.stringify(index, null, 2));
console.log(`Add this URL in Homebrew Channel: ${pages}/apps.json`);
