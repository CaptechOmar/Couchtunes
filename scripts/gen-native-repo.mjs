// Builds a Homebrew Channel repository for the native Couchtunes app.
// Usage: node scripts/gen-native-repo.mjs <ipk> <owner> <repo> <branch> <out-dir>
import { readFileSync, writeFileSync, mkdirSync, copyFileSync, statSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { basename } from 'node:path';
const [ipk, owner, repo, branch, out] = process.argv.slice(2);
if (!out) { console.error('usage: gen-native-repo.mjs <ipk> <owner> <repo> <branch> <out-dir>'); process.exit(1); }
const info = JSON.parse(readFileSync(new URL('../native/pkg/appinfo.json', import.meta.url)));
const raw = `https://raw.githubusercontent.com/${owner}/${repo}/${branch}`;
const iconUri = `${raw}/${info.icon}`;
const ipkName = basename(ipk);
const manifest = {
  id: info.id, version: process.env.APP_VERSION || info.version, type: 'native', title: info.title,
  appDescription: 'Native (C++/SDL2) Couchtunes player for Navidrome and other Subsonic servers. Experimental.',
  iconUri, sourceUrl: `https://github.com/${owner}/${repo}`, rootRequired: false,
  ipkUrl: `${raw}/${ipkName}`,
  ipkHash: { sha256: createHash('sha256').update(readFileSync(ipk)).digest('hex') },
  ipkSize: statSync(ipk).size,
};
const manifestFile = `${info.id}.manifest.json`;
mkdirSync(out, { recursive: true });
copyFileSync(new URL(`../native/pkg/${info.icon}`, import.meta.url), `${out}/${info.icon}`);
copyFileSync(ipk, `${out}/${ipkName}`);
writeFileSync(`${out}/${manifestFile}`, JSON.stringify(manifest, null, 2));
writeFileSync(`${out}/apps.json`, JSON.stringify({ packages: [{
  id: info.id, title: info.title, iconUri, manifestUrl: `${raw}/${manifestFile}`, manifest,
  pool: 'main', shortDescription: 'Native Couchtunes (experimental)',
}] }, null, 2));
console.log(`${raw}/apps.json`);
