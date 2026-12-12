// Couchtunes native: a proof of concept for LG webOS (and desktop, for development).
// Draws everything itself with SDL2, so there is no browser engine in the way.
#include <SDL.h>
#include <SDL_image.h>
#include <SDL_mixer.h>
#include <SDL_ttf.h>
#include <curl/curl.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "json.h"

static const int W = 1920, H = 1080;
static const SDL_Color BG = {18, 18, 20, 255}, FG = {245, 245, 247, 255}, DIM = {152, 152, 160, 255}, ACC = {250, 88, 106, 255}, CARD = {38, 38, 42, 255};

// ---------------------------------------------------------------- config and server

struct Config { std::string server, user, password; bool insecure = false; };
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
  return v;
}

static bool loadConfig(const char* arg) {
  for (auto& p : configPaths(arg)) {
    std::string t;
    if (!readFile(p, t)) continue;
    bool ok; J j = parse_json(t, &ok);
    if (!ok) { cfgError = "Could not read " + p; return false; }
    cfg.server = j["server"].str(); cfg.user = j["user"].str(); cfg.password = j["password"].str();
    cfg.insecure = j["insecure"].b;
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

static J apiCall(const std::string& method, const std::string& extra, std::string* err) {
  std::string body; long code = 0;
  if (!httpGet(apiUrl(method, extra), body, &code)) { if (err) *err = "Request failed (" + std::to_string(code) + ")"; return J(); }
  bool ok; J j = parse_json(body, &ok);
  const J& r = j["subsonic-response"];
  if (!ok || r["status"].str() != "ok") { if (err) *err = r["error"]["message"].str("Unexpected reply"); return J(); }
  return r;
}

// ---------------------------------------------------------------- data

struct Album { std::string id, name, artist, cover; int year = 0; };
struct Song { std::string id, title, artist, cover; int duration = 0, track = 0; };

static Album albumOf(const J& a) { return {a["id"].str(), a["name"].str(a["title"].str()), a["artist"].str(), a["coverArt"].str(a["id"].str()), (int)a["year"].num()}; }
static Song songOf(const J& s) { return {s["id"].str(), s["title"].str(), s["artist"].str(), s["coverArt"].str(s["albumId"].str()), (int)s["duration"].num(), (int)s["track"].num()}; }

// ---------------------------------------------------------------- background work

struct Job { std::function<void()> fn; };
class Pool {
 public:
  explicit Pool(int n) { for (int i = 0; i < n; i++) th.emplace_back([this] { run(); }); }
  ~Pool() { { std::lock_guard<std::mutex> l(m); stop = true; } cv.notify_all(); for (auto& t : th) t.join(); }
  void push(std::function<void()> f) { { std::lock_guard<std::mutex> l(m); q.push_back(std::move(f)); } cv.notify_one(); }
 private:
  void run() {
    for (;;) {
      std::function<void()> f;
      { std::unique_lock<std::mutex> l(m); cv.wait(l, [this] { return stop || !q.empty(); }); if (stop && q.empty()) return; f = std::move(q.front()); q.pop_front(); }
      f();
    }
  }
  std::vector<std::thread> th; std::deque<std::function<void()>> q; std::mutex m; std::condition_variable cv; bool stop = false;
};

// ---------------------------------------------------------------- rendering helpers

static SDL_Renderer* R;
static TTF_Font *fS, *fM, *fL, *fXL;

struct Tex { SDL_Texture* t = nullptr; int w = 0, h = 0; };

static std::map<std::string, Tex> textCache;
static Tex text(TTF_Font* f, const std::string& s, SDL_Color c, int maxW = 0) {
  if (s.empty()) return {};
  std::string k = std::to_string((uintptr_t)f) + "|" + std::to_string(maxW) + "|" + std::to_string(c.r) + "," + std::to_string(c.g) + "|" + s;
  auto it = textCache.find(k);
  if (it != textCache.end()) return it->second;
  if (textCache.size() > 600) { for (auto& e : textCache) SDL_DestroyTexture(e.second.t); textCache.clear(); }
  // cut long text with an ellipsis so it fits the card
  std::string base = s, shown = s;
  SDL_Surface* sf = TTF_RenderUTF8_Blended(f, shown.c_str(), c);
  while (sf && maxW && sf->w > maxW && !base.empty()) {
    SDL_FreeSurface(sf);
    size_t n = base.size() - 1;
    while (n > 0 && (base[n] & 0xC0) == 0x80) n--;                  // do not cut inside a UTF-8 sequence
    base.resize(n);
    while (!base.empty() && base.back() == ' ') base.pop_back();
    shown = base + "\xE2\x80\xA6";
    sf = TTF_RenderUTF8_Blended(f, shown.c_str(), c);
  }
  if (!sf) return {};
  Tex t{SDL_CreateTextureFromSurface(R, sf), sf->w, sf->h};
  SDL_FreeSurface(sf);
  textCache[k] = t;
  return t;
}

static void fill(int x, int y, int w, int h, SDL_Color c, int alpha = 255) {
  SDL_SetRenderDrawBlendMode(R, alpha < 255 ? SDL_BLENDMODE_BLEND : SDL_BLENDMODE_NONE);
  SDL_SetRenderDrawColor(R, c.r, c.g, c.b, alpha);
  SDL_Rect r{x, y, w, h}; SDL_RenderFillRect(R, &r);
}
static void drawText(TTF_Font* f, const std::string& s, int x, int y, SDL_Color c, int maxW = 0) {
  Tex t = text(f, s, c, maxW);
  if (t.t) { SDL_Rect d{x, y, t.w, t.h}; SDL_RenderCopy(R, t.t, nullptr, &d); }
}

// ---------------------------------------------------------------- covers

static Pool pool(3);
static std::mutex coverMu;
static std::map<std::string, SDL_Surface*> coverReady;    // decoded on a worker, turned into a texture on the main thread
static std::set<std::string> coverAsked;
static std::map<std::string, Tex> coverTex;

static void askCover(const std::string& id) {
  if (id.empty() || coverAsked.count(id)) return;
  coverAsked.insert(id);
  pool.push([id] {
    std::string body;
    SDL_Surface* sf = nullptr;
    if (httpGet(apiUrl("getCoverArt", "id=" + urlEnc(id) + "&size=360"), body)) {
      SDL_RWops* rw = SDL_RWFromConstMem(body.data(), (int)body.size());
      sf = IMG_Load_RW(rw, 1);
    }
    std::lock_guard<std::mutex> l(coverMu);
    coverReady[id] = sf;                                     // null means: failed, do not retry
  });
}
static void pumpCovers() {
  std::vector<std::pair<std::string, SDL_Surface*>> got;
  {
    std::lock_guard<std::mutex> l(coverMu);
    int n = 0;
    for (auto it = coverReady.begin(); it != coverReady.end() && n < 2;) { got.push_back(*it); it = coverReady.erase(it); n++; }
  }
  for (auto& g : got) {
    Tex t;
    if (g.second) { t.t = SDL_CreateTextureFromSurface(R, g.second); t.w = g.second->w; t.h = g.second->h; SDL_FreeSurface(g.second); }
    coverTex[g.first] = t;
  }
}
static Tex cover(const std::string& id) { askCover(id); auto it = coverTex.find(id); return it == coverTex.end() ? Tex{} : it->second; }

// ---------------------------------------------------------------- player

struct Player {
  std::vector<Song> queue; int idx = -1;
  Mix_Music* mus = nullptr; std::string data;                 // the whole track is in memory while it plays
  bool loading = false, playing = false, paused = false;
  Uint32 startedAt = 0, pausedAt = 0, pausedTotal = 0;
  std::string error;
  std::mutex mu; std::string readyData; int readyFor = -1; std::string readyErr; bool haveReady = false; int token = 0;

  double elapsed() const {
    if (!playing) return 0;
    Uint32 now = paused ? pausedAt : SDL_GetTicks();
    return (now - startedAt - pausedTotal) / 1000.0;
  }
  void stopMusic() { if (mus) { Mix_HaltMusic(); Mix_FreeMusic(mus); mus = nullptr; } data.clear(); playing = paused = false; }
  void play(const std::vector<Song>& q, int i) { queue = q; start(i); }
  void start(int i) {
    if (i < 0 || i >= (int)queue.size()) { stopMusic(); idx = -1; return; }
    stopMusic(); idx = i; loading = true; error.clear();
    int my = ++token; std::string id = queue[i].id;
    pool.push([this, my, id] {
      std::string body; long code = 0;
      bool ok = httpGet(apiUrl("stream", "id=" + urlEnc(id) + "&format=mp3&maxBitRate=320"), body, &code);
      std::lock_guard<std::mutex> l(mu);
      if (my != token) return;                                // the user moved on
      readyData = ok ? std::move(body) : ""; readyErr = ok ? "" : "Could not load the song (" + std::to_string(code) + ")"; haveReady = true;
    });
  }
  void update() {
    {
      std::lock_guard<std::mutex> l(mu);
      if (haveReady) {
        haveReady = false; loading = false;
        if (!readyErr.empty()) error = readyErr;
        else {
          data = std::move(readyData);
          SDL_RWops* rw = SDL_RWFromConstMem(data.data(), (int)data.size());
          mus = Mix_LoadMUS_RW(rw, 0);
          if (!mus) error = std::string("Cannot play this format: ") + Mix_GetError();
          else if (Mix_PlayMusic(mus, 1) != 0) error = std::string("Audio error: ") + Mix_GetError();
          else { playing = true; paused = false; startedAt = SDL_GetTicks(); pausedTotal = 0; }
        }
      }
    }
    if (playing && !paused && !Mix_PlayingMusic()) { int n = idx + 1; playing = false; start(n < (int)queue.size() ? n : -1); }
  }
  void toggle() {
    if (!playing) return;
    if (paused) { Mix_ResumeMusic(); pausedTotal += SDL_GetTicks() - pausedAt; paused = false; }
    else { Mix_PauseMusic(); pausedAt = SDL_GetTicks(); paused = true; }
  }
  void next() { if (idx >= 0) start(idx + 1 < (int)queue.size() ? idx + 1 : -1); }
  void prev() { if (idx >= 0) start(elapsed() > 4 ? idx : std::max(0, idx - 1)); }
};
static Player player;

// ---------------------------------------------------------------- app state

enum class Screen { Home, Album };
static Screen screen = Screen::Home;
static std::vector<Album> albums;
static std::string status = "Loading…";
static int sel = 0, cols = 6;
static float scrollY = 0, scrollTarget = 0, selScale[512];
static void initScale() { for (float& f : selScale) f = 1.0f; }
static Album openAlbum; static std::vector<Song> songs; static int songSel = 0; static float songScroll = 0;
static std::atomic<bool> albumsLoading{false};
static std::mutex dataMu; static std::vector<Album> newAlbums; static std::vector<Song> newSongs; static bool gotAlbums = false, gotSongs = false; static std::string loadErr;

static const int CARD_W = 250, CARD_H = 330, GAP_X = 36, GAP_Y = 28, LEFT = 120, TOP = 150;

static void loadAlbums() {
  pool.push([] {
    std::string err; J r = apiCall("getAlbumList2", "type=newest&size=60", &err);
    std::lock_guard<std::mutex> l(dataMu);
    if (!err.empty()) { loadErr = err; return; }
    newAlbums.clear();
    for (auto* a : r["albumList2"]["album"].list()) if (a->t == J::Obj) newAlbums.push_back(albumOf(*a));
    gotAlbums = true;
  });
}
static void loadSongs(const Album& al) {
  std::string id = al.id;
  pool.push([id] {
    std::string err; J r = apiCall("getAlbum", "id=" + urlEnc(id), &err);
    std::lock_guard<std::mutex> l(dataMu);
    if (!err.empty()) { loadErr = err; return; }
    newSongs.clear();
    for (auto* s : r["album"]["song"].list()) if (s->t == J::Obj) newSongs.push_back(songOf(*s));
    gotSongs = true;
  });
}

static void pumpData() {
  std::lock_guard<std::mutex> l(dataMu);
  if (gotAlbums) { albums = newAlbums; gotAlbums = false; status = albums.empty() ? "No albums on this server" : ""; }
  if (gotSongs) { songs = newSongs; gotSongs = false; songSel = 0; songScroll = 0; }
  if (!loadErr.empty()) { status = loadErr; loadErr.clear(); }
}

static void openSel() {
  if (sel < 0 || sel >= (int)albums.size()) return;
  openAlbum = albums[sel]; songs.clear(); screen = Screen::Album; songSel = 0; songScroll = 0; loadSongs(openAlbum);
}

static std::string mmss(double s) { int t = (int)s; char b[16]; snprintf(b, sizeof b, "%d:%02d", t / 60, t % 60); return b; }

// ---------------------------------------------------------------- drawing

static void drawBar() {
  int y = H - 120;
  fill(0, y, W, 120, {28, 28, 32, 255});
  if (player.idx < 0) { drawText(fS, "Pick an album, press OK on a song", LEFT, y + 42, DIM); return; }
  const Song& s = player.queue[player.idx];
  Tex c = cover(s.cover);
  if (c.t) { SDL_Rect d{LEFT, y + 14, 92, 92}; SDL_RenderCopy(R, c.t, nullptr, &d); } else fill(LEFT, y + 14, 92, 92, CARD);
  drawText(fM, s.title, LEFT + 116, y + 18, FG, 900);
  drawText(fS, player.loading ? "Loading…" : (player.error.empty() ? s.artist : player.error), LEFT + 116, y + 62, player.error.empty() ? DIM : ACC, 900);
  double e = player.elapsed(); double d = s.duration > 0 ? s.duration : 1;
  int bx = 1180, bw = 560;
  fill(bx, y + 56, bw, 8, CARD);
  fill(bx, y + 56, (int)(bw * std::min(1.0, e / d)), 8, ACC);
  drawText(fS, mmss(e), bx, y + 70, DIM); drawText(fS, mmss(d), bx + bw - 60, y + 70, DIM);
  drawText(fM, player.playing ? (player.paused ? "Paused" : "Playing") : "", bx, y + 14, FG);
}

static void drawHome(float dt) {
  int rowsH = CARD_H + GAP_Y;
  int n = (int)albums.size();
  int selRow = sel / cols;
  float want = std::max(0, selRow * rowsH - 80);
  scrollTarget = want;
  scrollY += (scrollTarget - scrollY) * std::min(1.0f, dt * 12);
  SDL_Rect clip{0, 100, W, H - 100 - 120}; SDL_RenderSetClipRect(R, &clip);
  for (int i = 0; i < n; i++) {
    int r = i / cols, c = i % cols;
    int x = LEFT + c * (CARD_W + GAP_X), y = TOP + r * rowsH - (int)scrollY;
    if (y > H || y + CARD_H < 100) continue;
    float& sc = selScale[i % 512];
    float tgt = (i == sel) ? 1.07f : 1.0f; sc += (tgt - sc) * std::min(1.0f, dt * 14);
    int cw = (int)(CARD_W * sc), ch = (int)(CARD_W * sc);
    int cx = x - (cw - CARD_W) / 2, cy = y - (ch - CARD_W) / 2;
    Tex t = cover(albums[i].cover);
    if (t.t) { SDL_Rect d{cx, cy, cw, ch}; SDL_RenderCopy(R, t.t, nullptr, &d); } else fill(cx, cy, cw, ch, CARD);
    if (i == sel) { SDL_SetRenderDrawColor(R, ACC.r, ACC.g, ACC.b, 255); for (int k = 0; k < 3; k++) { SDL_Rect o{cx - k, cy - k, cw + 2 * k, ch + 2 * k}; SDL_RenderDrawRect(R, &o); } }
    drawText(fS, albums[i].name, x, y + CARD_W + 14, FG, CARD_W);
    drawText(fS, albums[i].artist, x, y + CARD_W + 46, DIM, CARD_W);
  }
  SDL_RenderSetClipRect(R, nullptr);
}

static void drawAlbum(float dt) {
  Tex t = cover(openAlbum.cover);
  if (t.t) { SDL_Rect d{LEFT, 150, 420, 420}; SDL_RenderCopy(R, t.t, nullptr, &d); } else fill(LEFT, 150, 420, 420, CARD);
  drawText(fL, openAlbum.name, LEFT, 600, FG, 420);
  drawText(fM, openAlbum.artist, LEFT, 650, DIM, 420);
  if (openAlbum.year) drawText(fS, std::to_string(openAlbum.year), LEFT, 696, DIM);
  int rowH = 76, x0 = 620, listH = H - 150 - 120 - 10;
  float want = std::max(0, songSel * rowH - listH / 2 + rowH);
  if (songSel * rowH < listH / 2) want = 0;
  songScroll += (want - songScroll) * std::min(1.0f, dt * 12);
  SDL_Rect clip{0, 130, W, H - 130 - 120}; SDL_RenderSetClipRect(R, &clip);
  for (size_t i = 0; i < songs.size(); i++) {
    int y = 150 + (int)i * rowH - (int)songScroll;
    if (y > H || y + rowH < 100) continue;
    bool cur = player.idx >= 0 && player.idx < (int)player.queue.size() && player.queue[player.idx].id == songs[i].id;
    if ((int)i == songSel) fill(x0 - 16, y, W - x0 - LEFT + 16, rowH - 8, CARD);
    drawText(fM, songs[i].track ? std::to_string(songs[i].track) : "", x0, y + 14, DIM);
    drawText(fM, songs[i].title, x0 + 70, y + 14, cur ? ACC : FG, 760);
    drawText(fS, mmss(songs[i].duration), W - LEFT - 70, y + 20, DIM);
  }
  SDL_RenderSetClipRect(R, nullptr);
  if (songs.empty() && status.empty()) drawText(fM, "Loading…", x0, 170, DIM);
}

// ---------------------------------------------------------------- input

static std::string lastKey;
enum class Cmd { None, Left, Right, Up, Down, Ok, Back, PlayPause, Next, Prev };

static Cmd cmdOf(const SDL_Keysym& k) {
  lastKey = std::string(SDL_GetKeyName(k.sym)) + " (" + std::to_string((int)k.sym) + ")";
  switch (k.sym) {
    case SDLK_LEFT: return Cmd::Left; case SDLK_RIGHT: return Cmd::Right; case SDLK_UP: return Cmd::Up; case SDLK_DOWN: return Cmd::Down;
    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SELECT: return Cmd::Ok;
    case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_AC_BACK: return Cmd::Back;
    case SDLK_SPACE: case SDLK_AUDIOPLAY: case SDLK_MEDIASELECT: return Cmd::PlayPause;
    case SDLK_AUDIONEXT: case SDLK_AUDIOFASTFORWARD: return Cmd::Next;
    case SDLK_AUDIOPREV: case SDLK_AUDIOREWIND: return Cmd::Prev;
    default: break;
  }
  return Cmd::None;
}

static bool quit = false;
static void doCmd(Cmd c) {
  if (c == Cmd::PlayPause) { player.toggle(); return; }
  if (c == Cmd::Next) { player.next(); return; }
  if (c == Cmd::Prev) { player.prev(); return; }
  int n = (int)albums.size();
  if (screen == Screen::Home) {
    if (n == 0) return;
    switch (c) {
      case Cmd::Left: if (sel % cols) sel--; break;
      case Cmd::Right: if (sel % cols < cols - 1 && sel + 1 < n) sel++; break;
      case Cmd::Up: if (sel >= cols) sel -= cols; break;
      case Cmd::Down: if (sel + cols < n) sel += cols; else if (sel / cols < (n - 1) / cols) sel = n - 1; break;
      case Cmd::Ok: openSel(); break;
      default: break;
    }
  } else {
    switch (c) {
      case Cmd::Up: if (songSel > 0) songSel--; break;
      case Cmd::Down: if (songSel + 1 < (int)songs.size()) songSel++; break;
      case Cmd::Ok: if (!songs.empty()) player.play(songs, songSel); break;
      case Cmd::Back: case Cmd::Left: screen = Screen::Home; break;
      default: break;
    }
  }
}

static int homeIndexAt(int mx, int my) {
  int rowsH = CARD_H + GAP_Y;
  for (int i = 0; i < (int)albums.size(); i++) {
    int r = i / cols, c = i % cols;
    int x = LEFT + c * (CARD_W + GAP_X), y = TOP + r * rowsH - (int)scrollY;
    if (mx >= x && mx < x + CARD_W && my >= y && my < y + CARD_H && my > 100 && my < H - 120) return i;
  }
  return -1;
}

// ---------------------------------------------------------------- main

static bool savePng(const char* path) {
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_ARGB8888);
  if (!s) return false;
  SDL_RenderReadPixels(R, nullptr, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch);
  bool ok = IMG_SavePNG(s, path) == 0;
  SDL_FreeSurface(s);
  return ok;
}

static TTF_Font* openFont(int px) {
  std::vector<std::string> paths;
  if (const char* e = getenv("COUCHTUNES_FONT")) paths.push_back(e);
  paths.push_back("appfont.ttf");
  if (const char* b = SDL_GetBasePath()) paths.push_back(std::string(b) + "appfont.ttf");
  paths.push_back("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
  for (auto& p : paths) if (TTF_Font* f = TTF_OpenFont(p.c_str(), px)) return f;
  return nullptr;
}

int main(int argc, char** argv) {
  const char *cfgArg = nullptr, *shot = nullptr, *script = nullptr; int shotFrames = 90;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--config") && i + 1 < argc) cfgArg = argv[++i];
    else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
    else if (!strcmp(argv[i], "--script") && i + 1 < argc) script = argv[++i];
    else if (!strcmp(argv[i], "--frames") && i + 1 < argc) shotFrames = atoi(argv[++i]);
  }
  initScale();
  curl_global_init(CURL_GLOBAL_DEFAULT);
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
  IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_WEBP);
  TTF_Init();
  int mixFlags = Mix_Init(MIX_INIT_MP3 | MIX_INIT_OGG | MIX_INIT_FLAC | MIX_INIT_OPUS);
  bool audioOk = Mix_OpenAudio(44100, MIX_DEFAULT_FORMAT, 2, 2048) == 0;

  SDL_Window* win;
  if (shot) win = SDL_CreateWindow("Couchtunes native", 0, 0, W, H, 0);
  else {
    SDL_DisplayMode m; int w = W, h = H;
    if (SDL_GetDesktopDisplayMode(0, &m) == 0 && m.w > 0) { w = m.w; h = m.h; }
    // webOS: SDL_WINDOW_FULLSCREEN, not the desktop variant, which older TVs do not support
    win = SDL_CreateWindow("Couchtunes native", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, w, h, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALLOW_HIGHDPI);
  }
  if (!win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 1; }
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
  R = SDL_CreateRenderer(win, -1, shot ? SDL_RENDERER_SOFTWARE : (SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC));
  if (!R) R = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  SDL_RenderSetLogicalSize(R, W, H);
  fS = openFont(26); fM = openFont(32); fL = openFont(44); fXL = openFont(60);
  if (!fS || !fM || !fL) { fprintf(stderr, "no font found\n"); return 1; }

  bool haveCfg = loadConfig(cfgArg);
  if (haveCfg) { status = "Loading…"; loadAlbums(); } else status = cfgError;

  std::vector<std::string> steps;
  if (script) { std::stringstream ss(script); std::string t; while (std::getline(ss, t, ',')) steps.push_back(t); }
  size_t stepAt = 0; int frame = 0, lastStepFrame = 0;

  Uint32 last = SDL_GetTicks(), fpsT = last; int fpsN = 0, fps = 0;
  while (!quit) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      if (e.type == SDL_QUIT) quit = true;
      else if (e.type == SDL_KEYDOWN) {
        Cmd c = cmdOf(e.key.keysym);
        if (c == Cmd::Back && screen == Screen::Home) { if (e.key.keysym.sym == SDLK_ESCAPE) quit = true; }
        else doCmd(c);
      }
      if (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN) {
        int px, py; SDL_GetMouseState(&px, &py);
        float lx, ly; SDL_RenderWindowToLogical(R, px, py, &lx, &ly);
        if (screen == Screen::Home) {
          int i = homeIndexAt((int)lx, (int)ly);
          if (i >= 0) { sel = i; if (e.type == SDL_MOUSEBUTTONDOWN) openSel(); }
        } else if (e.type == SDL_MOUSEBUTTONDOWN) {
          int rowH = 76; int i = (int)((ly - 150 + songScroll) / rowH);
          if (lx > 600 && i >= 0 && i < (int)songs.size()) { songSel = i; player.play(songs, i); }
          else if (lx < 560) screen = Screen::Home;
        }
      } else if (e.type == SDL_MOUSEWHEEL) {
        if (screen == Screen::Home) { for (int k = 0; k < 2; k++) doCmd(e.wheel.y > 0 ? Cmd::Up : Cmd::Down); }
        else doCmd(e.wheel.y > 0 ? Cmd::Up : Cmd::Down);
      }
    }
    if (script && stepAt < steps.size() && frame - lastStepFrame > 25 && (screen == Screen::Album ? !songs.empty() : !albums.empty())) {
      const std::string& s = steps[stepAt++]; lastStepFrame = frame;
      if (s == "R") doCmd(Cmd::Right); else if (s == "L") doCmd(Cmd::Left); else if (s == "U") doCmd(Cmd::Up); else if (s == "D") doCmd(Cmd::Down);
      else if (s == "OK") doCmd(Cmd::Ok); else if (s == "B") doCmd(Cmd::Back);
    }
    Uint32 now = SDL_GetTicks(); float dt = (now - last) / 1000.0f; last = now; if (dt > 0.1f) dt = 0.1f;
    fpsN++; if (now - fpsT >= 1000) { fps = fpsN; fpsN = 0; fpsT = now; }
    pumpData(); pumpCovers(); player.update();

    fill(0, 0, W, H, BG);
    drawText(fL, screen == Screen::Home ? "Couchtunes" : openAlbum.name, LEFT, 34, FG, 1200);
    if (screen == Screen::Home) drawText(fS, "native preview", LEFT + 290, 52, ACC);
    drawText(fS, std::to_string(fps) + " fps", W - 260, 44, DIM);
    if (!lastKey.empty()) drawText(fS, "last key: " + lastKey, W - 700, 44, DIM, 420);
    if (screen == Screen::Home) drawHome(dt); else drawAlbum(dt);
    if (!status.empty()) {
      drawText(fM, status, LEFT, 180, ACC, W - 2 * LEFT);
      if (!haveCfg) {
        int y = 250;
        drawText(fS, "Create one of these files with your server details:", LEFT, y, FG);
        for (auto& p : configPaths(cfgArg)) { y += 40; drawText(fS, p, LEFT + 30, y, DIM, W - 2 * LEFT); }
        drawText(fS, "{\"server\": \"https://music.example.com\", \"user\": \"name\", \"password\": \"secret\"}", LEFT, y + 60, FG, W - 2 * LEFT);
      }
    }
    drawBar();
    if (!audioOk || !(mixFlags & MIX_INIT_MP3)) drawText(fS, std::string(audioOk ? "" : "audio device failed. ") + ((mixFlags & MIX_INIT_MP3) ? "" : "mp3 decoder missing"), LEFT + 700, H - 150, ACC);
    SDL_RenderPresent(R);
    frame++;
    if (shot && frame >= shotFrames && (!script || stepAt >= steps.size())) { savePng(shot); quit = true; }
    if (shot) SDL_Delay(16);
  }
  player.stopMusic();
  Mix_CloseAudio(); TTF_Quit(); IMG_Quit(); SDL_Quit(); curl_global_cleanup();
  _exit(0);   // background workers may be mid-download; do not wait for them
}
