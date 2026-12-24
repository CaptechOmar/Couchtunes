// Config, Subsonic API access (MD5 token auth) and HTTP, shared by the app.
#pragma once
#include <SDL.h>
#include <curl/curl.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "json.h"

// ---------------------------------------------------------------- config and server

struct Config { std::string server, user, password, theme; bool insecure = false; };
static Config cfg;
static std::string cfgPathUsed, cfgError;

static bool readFile(const std::string& p, std::string& out) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return false;
  std::stringstream ss; ss << f.rdbuf(); out = ss.str();
  return true;
}

static std::vector<std::string> configPaths(const char* arg) {
  std::vector<std::string> v;
  if (arg) v.push_back(arg);
  if (const char* e = getenv("COUCHTUNES_CONFIG")) v.push_back(e);
  v.push_back("config.json");
  v.push_back("/home/root/couchtunes-native.json");
  v.push_back("/media/developer/couchtunes-native.json");
  if (const char* h = getenv("HOME")) v.push_back(std::string(h) + "/.couchtunes-native.json");
  if (const char* h = getenv("USERPROFILE")) v.push_back(std::string(h) + "/.couchtunes-native.json");
  return v;
}

static bool loadConfig(const char* arg) {
  for (auto& p : configPaths(arg)) {
    std::string t;
    if (!readFile(p, t)) continue;
    bool ok; J j = parse_json(t, &ok);
    if (!ok) { cfgError = "Could not read " + p; return false; }
    cfg.server = j["server"].str(); cfg.user = j["user"].str(); cfg.password = j["password"].str();
    cfg.insecure = j["insecure"].b; cfg.theme = j["theme"].str("light");
    while (!cfg.server.empty() && cfg.server.back() == '/') cfg.server.pop_back();
    cfgPathUsed = p;
    if (cfg.server.empty() || cfg.user.empty()) { cfgError = p + " needs server, user and password"; return false; }
    return true;
  }
  cfgError = "No config file found";
  return false;
}

static size_t curlWrite(char* p, size_t s, size_t n, void* ud) { ((std::string*)ud)->append(p, s * n); return s * n; }

static std::string urlEnc(const std::string& s) {
  std::string o; char b[4];
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else { snprintf(b, sizeof b, "%%%02X", c); o += b; }
  }
  return o;
}

// MD5 (RFC 1321). Written out here because the TV ships OpenSSL 3 and the toolchain links OpenSSL 1.1.
static std::string md5hex(const std::string& in) {
  static const uint32_t K[64] = {
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
  static const int Rr[64] = {7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                             4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
  uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
  std::string m = in; m += (char)0x80;
  while (m.size() % 64 != 56) m += (char)0;
  uint64_t bits = (uint64_t)in.size() * 8;
  for (int i = 0; i < 8; i++) m += (char)((bits >> (8 * i)) & 0xff);
  for (size_t off = 0; off < m.size(); off += 64) {
    uint32_t w[16];
    for (int i = 0; i < 16; i++) w[i] = (uint8_t)m[off + i * 4] | ((uint8_t)m[off + i * 4 + 1] << 8) | ((uint8_t)m[off + i * 4 + 2] << 16) | ((uint32_t)(uint8_t)m[off + i * 4 + 3] << 24);
    uint32_t a = a0, b = b0, c = c0, d = d0;
    for (int i = 0; i < 64; i++) {
      uint32_t f; int g;
      if (i < 16) { f = (b & c) | (~b & d); g = i; }
      else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
      else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
      else { f = c ^ (b | ~d); g = (7 * i) % 16; }
      uint32_t t = d; d = c; c = b;
      uint32_t x = a + f + K[i] + w[g];
      b = b + ((x << Rr[i]) | (x >> (32 - Rr[i]))); a = t;
    }
    a0 += a; b0 += b; c0 += c; d0 += d;
  }
  char h[33]; uint32_t v[4] = {a0, b0, c0, d0};
  for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) snprintf(h + i * 8 + j * 2, 3, "%02x", (v[i] >> (8 * j)) & 0xff);
  return h;
}

static std::string apiUrl(const std::string& method, const std::string& extra = "") {
  static std::atomic<unsigned> ctr{1};
  char salt[24]; snprintf(salt, sizeof salt, "%08x%04x", (unsigned)SDL_GetTicks() * 2654435761u, ctr++);
  std::string u = cfg.server + "/rest/" + method + ".view?u=" + urlEnc(cfg.user) + "&t=" + md5hex(cfg.password + salt) +
                  "&s=" + salt + "&v=1.16.1&c=couchtunes-native&f=json";
  if (!extra.empty()) u += "&" + extra;
  return u;
}

static bool httpGet(const std::string& url, std::string& out, long* code = nullptr) {
  CURL* c = curl_easy_init();
  if (!c) return false;
  out.clear();
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curlWrite);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  if (cfg.insecure) { curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L); }
  else {
    for (const char* ca : {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/certs/ca-bundle.crt", "/etc/pki/tls/certs/ca-bundle.crt"}) {
      FILE* f = fopen(ca, "r"); if (f) { fclose(f); curl_easy_setopt(c, CURLOPT_CAINFO, ca); break; }
    }
  }
  CURLcode rc = curl_easy_perform(c);
  long hc = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &hc);
  if (code) *code = hc;
  curl_easy_cleanup(c);
  return rc == CURLE_OK && hc >= 200 && hc < 300;
}

// A download that can be read while it is still arriving (used to start FLAC playback early)
struct ByteStream {
  std::mutex m; std::string buf;
  std::atomic<bool> done{false}, failed{false}, abort{false}; std::atomic<long> code{0}; std::atomic<long long> total{0}; CURL* curl = nullptr;
  size_t size() { std::lock_guard<std::mutex> g(m); return buf.size(); }
};
static size_t streamWrite(char* p, size_t sz, size_t n, void* ud) {
  ByteStream* s = (ByteStream*)ud; if (s->abort) return 0;
  if (!s->total && s->curl) { curl_off_t cl = -1; curl_easy_getinfo(s->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl); if (cl > 0) s->total = cl; }
  std::lock_guard<std::mutex> g(s->m); s->buf.append(p, sz * n); return sz * n;
}
static void httpStream(const std::string& url, std::shared_ptr<ByteStream> s) {
  CURL* c = curl_easy_init();
  if (!c) { s->failed = true; s->done = true; return; }
  s->curl = c;
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, streamWrite);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, s.get());
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  if (cfg.insecure) { curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L); }
  else {
    for (const char* ca : {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/certs/ca-bundle.crt", "/etc/pki/tls/certs/ca-bundle.crt"}) {
      FILE* f = fopen(ca, "r"); if (f) { fclose(f); curl_easy_setopt(c, CURLOPT_CAINFO, ca); break; }
    }
  }
  CURLcode rc = curl_easy_perform(c);
  long hc = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &hc);
  s->code = hc; if (rc != CURLE_OK) s->failed = true;
  s->curl = nullptr; curl_easy_cleanup(c); s->done = true;
}

static J apiCall(const std::string& method, const std::string& extra, std::string* err) {
  std::string body; long code = 0;
  if (!httpGet(apiUrl(method, extra), body, &code)) { if (err) *err = "Request failed (" + std::to_string(code) + ")"; return J(); }
  bool ok; J j = parse_json(body, &ok);
  const J& r = j["subsonic-response"];
  if (!ok || r["status"].str() != "ok") { if (err) *err = r["error"]["message"].str("Unexpected reply"); return J(); }
  return r;
}
