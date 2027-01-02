// Couchtunes native: a C++/SDL2 client for Navidrome / Subsonic servers for LG webOS (and desktop, for development).
// Draws everything itself, so there is no browser engine in the way.
#include <SDL.h>
#include <sys/stat.h>
#include <dirent.h>
#include <SDL_image.h>
#include <SDL_mixer.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif
#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#include "icons.h"
#include "net.h"
#include "radio.h"
#include "flac.h"
#include "shape.h"

static const int W = 1920, H = 1080;

// ---------------------------------------------------------------- theme

struct Theme {
  SDL_Color fg, fg2, fg3, focus, focusText, pill, pillSel, btn;
  int meshN; struct Blob { float rx, ry, cx, cy; SDL_Color c; } mesh[5]; SDL_Color base;
};
static Theme TH;
static void setTheme(bool dark) {
  if (!dark) {
    TH = {{29, 29, 31, 255}, {110, 110, 115, 255}, {161, 161, 166, 255}, {255, 255, 255, 255}, {29, 29, 31, 255}, {255, 255, 255, 255}, {0, 0, 0, 255}, {90, 100, 140, 255}, 5,
          {{.60f, .55f, .08f, .12f, {214, 200, 160, 255}}, {.55f, .55f, .96f, .04f, {143, 227, 230, 255}}, {.60f, .50f, .52f, .48f, {183, 195, 222, 255}},
           {.50f, .55f, .14f, .96f, {240, 187, 152, 255}}, {.55f, .55f, .94f, .94f, {159, 176, 189, 255}}}, {201, 207, 214, 255}};
  } else {
    TH = {{245, 245, 247, 255}, {161, 161, 166, 255}, {110, 110, 115, 255}, {72, 72, 76, 255}, {245, 245, 247, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}, {200, 205, 230, 255}, 5,
          {{.60f, .55f, .08f, .12f, {58, 53, 36, 255}}, {.55f, .55f, .96f, .04f, {18, 67, 71, 255}}, {.60f, .50f, .52f, .48f, {34, 44, 69, 255}},
           {.50f, .55f, .14f, .96f, {74, 44, 26, 255}}, {.55f, .55f, .94f, .94f, {31, 43, 53, 255}}}, {21, 23, 27, 255}};
  }
}
static bool darkTheme = false;


// ---------------------------------------------------------------- main-thread queue and workers

static std::mutex pmMu; static std::vector<std::function<void()>> pmQ;
static void postMain(std::function<void()> f) { std::lock_guard<std::mutex> l(pmMu); pmQ.push_back(std::move(f)); }
static void pumpMain() { std::vector<std::function<void()>> q; { std::lock_guard<std::mutex> l(pmMu); q.swap(pmQ); } for (auto& f : q) f(); }

class Pool {
 public:
  explicit Pool(int n) { for (int i = 0; i < n; i++) th.emplace_back([this] { run(); }); }
  ~Pool() { { std::lock_guard<std::mutex> l(m); stop = true; } cv.notify_all(); for (auto& t : th) t.join(); }
  void push(std::function<void()> f) { { std::lock_guard<std::mutex> l(m); q.push_back(std::move(f)); } cv.notify_one(); }
 private:
  void run() {
#ifdef __linux__
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 4);   // background work must not starve the drawing thread
#endif
    for (;;) {
      std::function<void()> f;
      { std::unique_lock<std::mutex> l(m); cv.wait(l, [this] { return stop || !q.empty(); }); if (stop && q.empty()) return; f = std::move(q.front()); q.pop_front(); }
      f();
    }
  }
  std::vector<std::thread> th; std::deque<std::function<void()>> q; std::mutex m; std::condition_variable cv; bool stop = false;
};
static Pool pool(4);

// ---------------------------------------------------------------- data

struct Card { char kind = 'a'; std::string id, title, sub, cover; };     // a album, r artist, p playlist, o radio station
struct Song { std::string id, title, artist, album, albumId, cover; int duration = 0, track = 0; bool starred = false; bool radio = false; std::string stream, home; };

static Card cardAlbum(const J& a) { return {'a', a["id"].str(), a["name"].str(a["title"].str()), a["artist"].str(), a["coverArt"].str(a["id"].str())}; }
static Card cardArtist(const J& a) { int n = (int)a["albumCount"].num(); return {'r', a["id"].str(), a["name"].str(), n ? std::to_string(n) + (n == 1 ? " album" : " albums") : "", a["coverArt"].str(a["id"].str())}; }
static Card cardPlaylist(const J& a) { int n = (int)a["songCount"].num(); return {'p', a["id"].str(), a["name"].str(), std::to_string(n) + (n == 1 ? " song" : " songs"), a["coverArt"].str(a["id"].str())}; }
static Song songOf(const J& s) {
  return {s["id"].str(), s["title"].str(), s["artist"].str(), s["album"].str(), s["albumId"].str(), s["coverArt"].str(s["albumId"].str()),
          (int)s["duration"].num(), (int)s["track"].num(), !s["starred"].str().empty()};
}

template <class T> struct Feed {
  std::vector<T> items; bool loading = false, done = false; int offset = 0;
  std::function<void(int, std::vector<T>&, std::string&, bool&)> fetch;
};
using CardFeed = Feed<Card>; using SongFeed = Feed<Song>;
static std::string status;

template <class T> static void feedMore(const std::shared_ptr<Feed<T>>& f) {
  if (f->loading || f->done || !f->fetch) return;
  f->loading = true; int off = f->offset;
  pool.push([f, off] {
    std::vector<T> out; std::string err; bool last = false;
    f->fetch(off, out, err, last);
    postMain([f, out = std::move(out), err, last]() mutable {
      f->loading = false;
      if (!err.empty()) { status = err; f->done = true; return; }
      f->offset += (int)out.size();
      for (auto& c : out) f->items.push_back(std::move(c));
      if (last || out.empty()) f->done = true;
    });
  });
}

static std::shared_ptr<CardFeed> albumFeed(const std::string& type, const std::string& extra = "", int page = 60) {
  auto f = std::make_shared<CardFeed>();
  f->fetch = [=](int off, std::vector<Card>& out, std::string& err, bool& last) {
    J r = apiCall("getAlbumList2", "type=" + type + "&size=" + std::to_string(page) + "&offset=" + std::to_string(off) + extra, &err);
    if (!err.empty()) return;
    for (auto* a : r["albumList2"]["album"].list()) if (a->t == J::Obj) out.push_back(cardAlbum(*a));
    last = (int)out.size() < page;
  };
  return f;
}
static std::shared_ptr<CardFeed> artistFeed() {
  auto f = std::make_shared<CardFeed>();
  f->fetch = [](int, std::vector<Card>& out, std::string& err, bool& last) {
    J r = apiCall("getArtists", "", &err); if (!err.empty()) return;
    for (auto* ix : r["artists"]["index"].list()) for (auto* a : (*ix)["artist"].list()) if (a->t == J::Obj) out.push_back(cardArtist(*a));
    last = true;
  };
  return f;
}
static std::shared_ptr<CardFeed> playlistFeed() {
  auto f = std::make_shared<CardFeed>();
  f->fetch = [](int, std::vector<Card>& out, std::string& err, bool& last) {
    J r = apiCall("getPlaylists", "", &err); if (!err.empty()) return;
    for (auto* a : r["playlists"]["playlist"].list()) if (a->t == J::Obj) out.push_back(cardPlaylist(*a));
    last = true;
  };
  return f;
}
static std::shared_ptr<SongFeed> songFeed() {
  auto f = std::make_shared<SongFeed>();
  f->fetch = [](int off, std::vector<Song>& out, std::string& err, bool& last) {
    J r = apiCall("search3", "query=&artistCount=0&albumCount=0&songCount=100&songOffset=" + std::to_string(off), &err); if (!err.empty()) return;
    for (auto* s : r["searchResult3"]["song"].list()) if (s->t == J::Obj) out.push_back(songOf(*s));
    last = out.size() < 100;
  };
  return f;
}
// Favorites come from one call; each section picks its own part
static std::shared_ptr<CardFeed> starredCards(bool artists) {
  auto f = std::make_shared<CardFeed>();
  f->fetch = [artists](int, std::vector<Card>& out, std::string& err, bool& last) {
    J r = apiCall("getStarred2", "", &err); if (!err.empty()) return;
    if (artists) { for (auto* a : r["starred2"]["artist"].list()) if (a->t == J::Obj) out.push_back(cardArtist(*a)); }
    else for (auto* a : r["starred2"]["album"].list()) if (a->t == J::Obj) out.push_back(cardAlbum(*a));
    last = true;
  };
  return f;
}
static std::shared_ptr<SongFeed> starredSongs() {
  auto f = std::make_shared<SongFeed>();
  f->fetch = [](int, std::vector<Song>& out, std::string& err, bool& last) {
    J r = apiCall("getStarred2", "", &err); if (!err.empty()) return;
    for (auto* s : r["starred2"]["song"].list()) if (s->t == J::Obj) { Song x = songOf(*s); x.starred = true; out.push_back(x); }
    last = true;
  };
  return f;
}

// ---------------------------------------------------------------- rendering helpers

static SDL_Renderer* R;
static float gdt = 0.016f;
static int frameNo = 0;
static std::map<std::string, Font*> fonts; static std::string fontDir;
static float gTextScale = 1.f;   // screen pixels per layout pixel: text is rendered at the real resolution so it stays sharp when the window is not 1920 x 1080
static Font* F(int px, int weight = 0) {
  std::string k = std::to_string(px) + "/" + std::to_string(weight);
  auto it = fonts.find(k); if (it != fonts.end()) return it->second;
  static const char* names[3] = {"Inter-Regular.ttf", "Inter-SemiBold.ttf", "Inter-Bold.ttf"};
  int ppx = std::max(6, (int)lroundf(px * gTextScale)); float sc = (float)ppx / px;
  Font* f = fontOpen(fontDir + names[weight], ppx);
  static const int arW[3] = {400, 600, 700};   // Arabic text uses Playpen Sans Arabic, at the weight of the style
  Font* fb = fontOpen(fontDir + "PlaypenSansArabic.ttf", ppx, arW[weight]);
  if (!f) f = fb;
  if (f) f->sc = sc; if (fb) fb->sc = sc;
  if (f && fb && f != fb) fontSetFallback(f, fb);
  return fonts[k] = f;
}
static float fTop(Font* f) { return (f->ascent + 1) / f->sc; }    // from the text's top edge down to its baseline, in layout pixels
static float fHeight(Font* f) { return f->height / f->sc; }

struct Tex { SDL_Texture* t = nullptr; SDL_Texture* blur = nullptr; int w = 0, h = 0; int used = 0; bool hasAcc = false; float lum = 0.5f; SDL_Color acc{255, 255, 255, 255}, ink{30, 38, 42, 255}; };

static std::map<std::string, Tex> textCache;
static int textDeferredFrame = -100; static Uint32 splashRelease = 0;
static int textBudget = 3; static bool textDefer = false;   // new strings drawn per frame: a screen full of fresh text appears over a few frames instead of one long stall
static Tex text(Font* f, const std::string& s, SDL_Color c, int maxW = 0) {
  if (s.empty() || !f) return {};
  std::string k = std::to_string((uintptr_t)f) + "|" + std::to_string(maxW) + "|" + std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b) + "|" + s;
  auto it = textCache.find(k);
  if (it != textCache.end()) return it->second;
  if (textDefer) { if (textBudget <= 0) { textDeferredFrame = frameNo; return {}; } textBudget--; }
  if (textCache.size() > 900) { for (auto& e : textCache) SDL_DestroyTexture(e.second.t); textCache.clear(); }
  std::string base = s, shown = s;
  SDL_Surface* sf = renderText(f, shown, c);
  bool first = true;
  while (sf && maxW && sf->w / f->sc > maxW && !base.empty()) {
    int wasW = (int)(sf->w / f->sc);
    SDL_FreeSurface(sf);
    size_t n = base.size() - 1;
    if (first && base.size() > 8) { n = std::min(n, (size_t)((double)base.size() * maxW / wasW)); first = false; }   // jump close to the right length, then trim a letter at a time
    while (n > 0 && (base[n] & 0xC0) == 0x80) n--;
    base.resize(n);
    while (!base.empty() && base.back() == ' ') base.pop_back();
    shown = base + "\xE2\x80\xA6";
    sf = renderText(f, shown, c);
  }
  if (!sf) return {};
  Tex t; t.t = SDL_CreateTextureFromSurface(R, sf); t.w = (int)lroundf(sf->w / f->sc); t.h = (int)lroundf(sf->h / f->sc);
  SDL_SetTextureBlendMode(t.t, SDL_BLENDMODE_BLEND);
  SDL_FreeSurface(sf);
  textCache[k] = t;
  return t;
}
#ifndef COUCHTUNES_WEBOS
// text is drawn at the output's real resolution (not 1920 x 1080 scaled down), which is what keeps small light text smooth
static void applyTextScale() {
  int ow = 0, oh = 0; SDL_GetRendererOutputSize(R, &ow, &oh); if (ow <= 0) return;
  float ns = std::max(0.5f, std::min(2.5f, (float)ow / W)); ns = roundf(ns * 20.f) / 20.f; if (const char* ts = getenv("COUCHTUNES_TEXTSCALE")) ns = (float)atof(ts);
  if (fabsf(ns - gTextScale) < 0.001f) return;
  gTextScale = ns; for (auto& e : textCache) SDL_DestroyTexture(e.second.t); textCache.clear(); fonts.clear();
}
#endif
static int textW(Font* f, const std::string& s) { return text(f, s, {255, 255, 255, 255}).w; }
// y is the text baseline; align: 0 left, 1 centre, 2 right
static void drawText(Font* f, const std::string& s, int x, int base, SDL_Color c, int maxW = 0, int align = 0, int alpha = 255) {
  textDefer = true; Tex t = text(f, s, c, maxW); textDefer = false;
  if (!t.t) return;
  int dx = align == 1 ? x - t.w / 2 : (align == 2 ? x - t.w : x);
  SDL_Rect d{dx, (int)lroundf(base - fTop(f)), t.w, t.h};
  SDL_SetTextureAlphaMod(t.t, alpha);
  SDL_RenderCopy(R, t.t, nullptr, &d);
}
static std::vector<std::string> wrapText(Font* f, const std::string& s, int maxW, int maxLines) {
  std::vector<std::string> lines; std::string cur;
  std::istringstream ss(s); std::string w;
  while (ss >> w) {
    std::string t = cur.empty() ? w : cur + " " + w;
    if (textW(f, t) <= maxW || cur.empty()) cur = t; else { lines.push_back(cur); cur = w; }
  }
  if (!cur.empty()) lines.push_back(cur);
  if ((int)lines.size() > maxLines) { lines.resize(maxLines); lines.back() += "\xE2\x80\xA6"; }
  return lines;
}

static void fillA(int x, int y, int w, int h, SDL_Color c, int a = 255) {
  if (w <= 0 || h <= 0) return;
  SDL_SetRenderDrawBlendMode(R, a < 255 ? SDL_BLENDMODE_BLEND : SDL_BLENDMODE_NONE);
  SDL_SetRenderDrawColor(R, c.r, c.g, c.b, a);
  SDL_Rect r{x, y, w, h}; SDL_RenderFillRect(R, &r);
}
static std::map<int, SDL_Texture*> cornerTex;
static SDL_Texture* corner(int r) {
  auto it = cornerTex.find(r); if (it != cornerTex.end()) return it->second;
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, 2 * r, 2 * r, 32, SDL_PIXELFORMAT_ARGB8888);
  for (int y = 0; y < 2 * r; y++) for (int x = 0; x < 2 * r; x++) {
    float d = hypotf(x + 0.5f - r, y + 0.5f - r); float a = std::max(0.f, std::min(1.f, r - d + 0.5f));
    ((Uint32*)((Uint8*)s->pixels + y * s->pitch))[x] = ((Uint32)(a * 255) << 24) | 0xffffff;
  }
  SDL_Texture* t = SDL_CreateTextureFromSurface(R, s); SDL_FreeSurface(s);
  SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
  return cornerTex[r] = t;
}
// rounded rectangle
static void rr(int x, int y, int w, int h, int r, SDL_Color c, int a = 255) {
  if (w <= 0 || h <= 0) return;
  r = std::min(r, std::min(w, h) / 2);
  if (r < 1) { fillA(x, y, w, h, c, a); return; }
  SDL_Texture* t = corner(r); SDL_SetTextureColorMod(t, c.r, c.g, c.b); SDL_SetTextureAlphaMod(t, a);
  SDL_Rect s1{0, 0, r, r}, s2{r, 0, r, r}, s3{0, r, r, r}, s4{r, r, r, r};
  SDL_Rect d1{x, y, r, r}, d2{x + w - r, y, r, r}, d3{x, y + h - r, r, r}, d4{x + w - r, y + h - r, r, r};
  SDL_RenderCopy(R, t, &s1, &d1); SDL_RenderCopy(R, t, &s2, &d2); SDL_RenderCopy(R, t, &s3, &d3); SDL_RenderCopy(R, t, &s4, &d4);
  fillA(x + r, y, w - 2 * r, h, c, a); fillA(x, y + r, r, h - 2 * r, c, a); fillA(x + w - r, y + r, r, h - 2 * r, c, a);
}
// CSS-like box-shadow: a gaussian-blurred rectangle, rendered once per size and drawn stretched.
struct ShTex { SDL_Texture* t = nullptr; int m = 0; };
static std::map<std::string, ShTex> shCache;
static ShTex shGet(int kw, int kh, int blur, bool circ = false) {
  std::string k = std::to_string(kw) + "x" + std::to_string(kh) + "b" + std::to_string(blur) + (circ ? "c" : "");
  auto it = shCache.find(k); if (it != shCache.end()) return it->second;
  if (shCache.size() > 48) { for (auto& e : shCache) SDL_DestroyTexture(e.second.t); shCache.clear(); }
  double sg = std::max(1.0, blur / 2.0); int m = (int)ceil(sg * 3);
  int tw = kw + 2 * m, th = kh + 2 * m;
  if (circ) {  // blurred disc: rasterise, then separable gaussian
    std::vector<float> a((size_t)tw * th, 0.f), b((size_t)tw * th, 0.f);
    double rx = kw / 2.0, ry = kh / 2.0, cx = m + rx, cy = m + ry;
    for (int j = 0; j < th; j++) for (int i = 0; i < tw; i++) {
      float c = 0; for (int sy = 0; sy < 3; sy++) for (int sx = 0; sx < 3; sx++) { double ux = (i + (sx + .5) / 3 - cx) / rx, uy = (j + (sy + .5) / 3 - cy) / ry; c += (ux * ux + uy * uy <= 1) ? 1.f : 0.f; }
      a[(size_t)j * tw + i] = c / 9;
    }
    int rad = m; std::vector<float> kn(2 * rad + 1); float ks = 0;
    for (int i = -rad; i <= rad; i++) { kn[i + rad] = (float)exp(-(i * i) / (2 * sg * sg)); ks += kn[i + rad]; }
    for (auto& v : kn) v /= ks;
    for (int j = 0; j < th; j++) for (int i = 0; i < tw; i++) { float v = 0; for (int d = -rad; d <= rad; d++) { int ii = i + d; if (ii >= 0 && ii < tw) v += a[(size_t)j * tw + ii] * kn[d + rad]; } b[(size_t)j * tw + i] = v; }
    for (int j = 0; j < th; j++) for (int i = 0; i < tw; i++) { float v = 0; for (int d = -rad; d <= rad; d++) { int jj = j + d; if (jj >= 0 && jj < th) v += b[(size_t)jj * tw + i] * kn[d + rad]; } a[(size_t)j * tw + i] = v; }
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 32, SDL_PIXELFORMAT_ARGB8888);
    for (int j = 0; j < th; j++) { Uint32* row = (Uint32*)((Uint8*)s->pixels + j * s->pitch); for (int i = 0; i < tw; i++) row[i] = ((Uint32)(std::min(1.f, a[(size_t)j * tw + i]) * 255) << 24); }
    SDL_Texture* t = SDL_CreateTextureFromSurface(R, s); SDL_FreeSurface(s);
    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
    return shCache[k] = {t, m};
  }
  std::vector<float> fx(tw), fy(th);
  auto phi = [](double v) { return 0.5 * (1 + erf(v / 1.41421356)); };
  for (int i = 0; i < tw; i++) fx[i] = (float)(phi((i + 0.5 - m) / sg) - phi((i + 0.5 - m - kw) / sg));
  for (int j = 0; j < th; j++) fy[j] = (float)(phi((j + 0.5 - m) / sg) - phi((j + 0.5 - m - kh) / sg));
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 32, SDL_PIXELFORMAT_ARGB8888);
  for (int j = 0; j < th; j++) { Uint32* row = (Uint32*)((Uint8*)s->pixels + j * s->pitch); for (int i = 0; i < tw; i++) row[i] = ((Uint32)(fx[i] * fy[j] * 255) << 24); }
  SDL_Texture* t = SDL_CreateTextureFromSurface(R, s); SDL_FreeSurface(s);
  SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
  return shCache[k] = {t, m};
}
// (x, y, w, h) is the element as drawn now; (kw, kh) the size it grows to, so the cache key stays the same while it animates.
static void shadowCss(int x, int y, int w, int h, int kw, int kh, int offY, int blur, int alpha, bool circ = false) {
  if (alpha <= 0) return;
  ShTex t = shGet(kw, kh, blur, circ);
  float sx = (float)w / kw, sy = (float)h / kh;
  SDL_Rect d{(int)(x - t.m * sx), (int)(y + offY - t.m * sy), (int)((kw + 2 * t.m) * sx), (int)((kh + 2 * t.m) * sy)};
  SDL_SetTextureAlphaMod(t.t, std::min(255, alpha)); SDL_RenderCopy(R, t.t, nullptr, &d);
}
static std::map<std::string, std::array<float, 2>> springs;
// a lightly under-damped spring: value approaches target with a small overshoot (like the original's cubic-bezier(.3,1.35,.5,1))
static float spr(const std::string& k, float target, float stiff = 260, float damp = 22) {
  auto& v = springs[k]; if (springs.size() > 500) springs.clear();
  float dt = std::min(gdt, 0.033f);
  v[1] += ((target - v[0]) * stiff - v[1] * damp) * dt; v[0] += v[1] * dt;
  return v[0];
}
static void icon(icons::Id id, int cx, int cy, int size, SDL_Color c, int a = 255) {
  SDL_Texture* t = icons::get(R, id, size);
  SDL_SetTextureColorMod(t, c.r, c.g, c.b); SDL_SetTextureAlphaMod(t, a);
  SDL_Rect d{cx - size / 2, cy - size / 2, size, size}; SDL_RenderCopy(R, t, nullptr, &d);
}

// ---------------------------------------------------------------- covers (decoded on workers, uploaded on the main thread)

struct CoverData { SDL_Surface* sf = nullptr; SDL_Surface* tiny = nullptr; bool hasAcc = false; float lum = 0.5f; SDL_Color acc{255, 255, 255, 255}, ink{30, 38, 42, 255}; };
static std::mutex coverMu;
static std::map<std::string, CoverData> coverReady;
static std::set<std::string> coverAsked; static std::atomic<int> coversPending{0}; static bool perfShow = false;
static std::map<std::string, Tex> coverTex;

// Average the cover down to 64x36 and blur it a few times; stretched with linear filtering it makes a smooth background.
// A light tint and a dark ink taken from the cover, for the player buttons (like the examples: a pale version of the cover's main colour)
static void hslToRgb(float h, float s, float l, SDL_Color& o) {
  auto f = [&](float n) { float k = fmodf(n + h / 30.f, 12.f), a = s * std::min(l, 1 - l); return l - a * std::max(-1.f, std::min(std::min(k - 3, 9 - k), 1.f)); };
  o = {(Uint8)(f(0) * 255), (Uint8)(f(8) * 255), (Uint8)(f(4) * 255), 255};
}
static void accentFromHue(float h, float s, SDL_Color& acc, SDL_Color& ink) { hslToRgb(h, std::max(0.28f, std::min(0.65f, s)), 0.80f, acc); hslToRgb(h, 0.45f, 0.15f, ink); }
// how light the middle of the cover is (0 dark .. 1 light): decides whether the Up next waveform is drawn white or dark
static float centerLum(SDL_Surface* s) {
  double sum = 0; int n = 0;
  for (int y = 0; y < 12; y++) for (int x = 0; x < 12; x++) {
    int yy = s->h / 4 + y * (s->h / 2) / 12, xx = s->w / 4 + x * (s->w / 2) / 12;
    Uint32 p = ((Uint32*)((Uint8*)s->pixels + yy * s->pitch))[xx];
    sum += 0.2126 * ((p >> 16) & 255) + 0.7152 * ((p >> 8) & 255) + 0.0722 * (p & 255); n++;
  }
  return (float)(sum / n / 255.0);
}
static void accentFromSurface(SDL_Surface* s, SDL_Color& acc, SDL_Color& ink) {
  double R_ = 0, G_ = 0, B_ = 0, W_ = 0;
  for (int y = 0; y < 24; y++) for (int x = 0; x < 24; x++) {
    Uint32 p = ((Uint32*)((Uint8*)s->pixels + (y * s->h / 24) * s->pitch))[x * s->w / 24];
    float r = ((p >> 16) & 255) / 255.f, g = ((p >> 8) & 255) / 255.f, b = (p & 255) / 255.f, mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b)), sat = mx > 0 ? (mx - mn) / mx : 0;
    double w = 0.04 + sat * sat * mx; R_ += r * w; G_ += g * w; B_ += b * w; W_ += w;
  }
  float r = R_ / W_, g = G_ / W_, b = B_ / W_, mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b)), d = mx - mn, h = 0, sat = mx > 0 ? d / mx : 0;
  if (d > 1e-4f) { if (mx == r) h = fmodf((g - b) / d, 6.f); else if (mx == g) h = (b - r) / d + 2; else h = (r - g) / d + 4; h *= 60; if (h < 0) h += 360; }
  accentFromHue(h, sat, acc, ink);
}
static SDL_Surface* blurredTiny(SDL_Surface* s) {
  const int tw = 64, th = 36;
  SDL_Surface* t = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 32, SDL_PIXELFORMAT_ARGB8888);
  std::vector<float> a(tw * th * 3), b(tw * th * 3);
  for (int y = 0; y < th; y++) for (int x = 0; x < tw; x++) {
    int x0 = x * s->w / tw, x1 = std::max(x0 + 1, (x + 1) * s->w / tw), y0 = y * s->h / th, y1 = std::max(y0 + 1, (y + 1) * s->h / th);
    double r = 0, g = 0, bl = 0; int n = 0;
    for (int yy = y0; yy < y1; yy += 2) for (int xx = x0; xx < x1; xx += 2) { Uint32 p = ((Uint32*)((Uint8*)s->pixels + yy * s->pitch))[xx]; r += (p >> 16) & 255; g += (p >> 8) & 255; bl += p & 255; n++; }
    if (!n) n = 1; float* o = &a[(y * tw + x) * 3]; o[0] = r / n; o[1] = g / n; o[2] = bl / n;
  }
  for (int pass = 0; pass < 4; pass++) {
    for (int y = 0; y < th; y++) for (int x = 0; x < tw; x++) for (int k = 0; k < 3; k++) {
      float sum = 0; int n = 0;
      for (int dy = -2; dy <= 2; dy++) for (int dx = -2; dx <= 2; dx++) { int xx = std::min(tw - 1, std::max(0, x + dx)), yy = std::min(th - 1, std::max(0, y + dy)); sum += a[(yy * tw + xx) * 3 + k]; n++; }
      b[(y * tw + x) * 3 + k] = sum / n;
    }
    a.swap(b);
  }
  for (int y = 0; y < th; y++) for (int x = 0; x < tw; x++) {
    float* o = &a[(y * tw + x) * 3]; float m = (o[0] + o[1] + o[2]) / 3;
    int c[3]; for (int k = 0; k < 3; k++) c[k] = std::max(0, std::min(255, (int)(m + (o[k] - m) * 1.25f)));   // a little more colour
    ((Uint32*)((Uint8*)t->pixels + y * t->pitch))[x] = 0xff000000u | (c[0] << 16) | (c[1] << 8) | c[2];
  }
  return t;
}
static void roundCorners(SDL_Surface* s, float rad) {
  for (int y = 0; y < s->h; y++) for (int x = 0; x < s->w; x++) {
    float cx = x + 0.5f < rad ? rad : (x + 0.5f > s->w - rad ? s->w - rad : x + 0.5f);
    float cy = y + 0.5f < rad ? rad : (y + 0.5f > s->h - rad ? s->h - rad : y + 0.5f);
    float d = hypotf(x + 0.5f - cx, y + 0.5f - cy);
    float a = std::max(0.f, std::min(1.f, rad - d + 0.5f));
    if (a >= 1) continue;
    Uint32* p = (Uint32*)((Uint8*)s->pixels + y * s->pitch) + x;
    *p = (*p & 0x00ffffff) | ((Uint32)(((*p >> 24) * a)) << 24);
  }
}
static SDL_Color hslC(float h, float sat, float l) {
  h = fmodf(h, 360.f); float c = (1 - fabsf(2 * l - 1)) * sat, x = c * (1 - fabsf(fmodf(h / 60.f, 2.f) - 1)), m = l - c / 2, r = 0, g = 0, b = 0;
  if (h < 60) { r = c; g = x; } else if (h < 120) { r = x; g = c; } else if (h < 180) { g = c; b = x; } else if (h < 240) { g = x; b = c; } else if (h < 300) { r = x; b = c; } else { r = c; b = x; }
  return {(Uint8)((r + m) * 255), (Uint8)((g + m) * 255), (Uint8)((b + m) * 255), 255};
}
static std::map<std::string, int> radioIdx;   // station name -> position, filled before any cover is asked
static float coverRadius(int size) { return size == 640 ? 10.f / 615 : size == 641 ? 16.f / 584 : 0.042f; }   // like the original: .5rem on cards and the album cover, .8rem on the player cover
static int radioHue(const std::string& n) {
  auto it = radioIdx.find(n); if (it != radioIdx.end()) return (int)fmodf(it->second * 137.508f + 24.f, 360.f);   // the golden angle keeps neighbours far apart
  unsigned h = 2166136261u; for (unsigned char c : n) { h ^= c; h *= 16777619u; } return (int)(h % 360);
}
static std::string coverKey(const std::string& id, int size, bool round) { return id + "#" + std::to_string(size) + (round ? "c" : "r"); }
// ---- cover cache on disk: the images are kept between launches, so the first screens do not wait for the network
static std::vector<std::string> stateDirs();
static std::string coverDirPath(); 
static void writeFile(const std::string& p, const std::string& d) { std::string t = p + ".tmp"; FILE* f = fopen(t.c_str(), "wb"); if (!f) return; size_t w = fwrite(d.data(), 1, d.size(), f); fclose(f); if (w == d.size()) rename(t.c_str(), p.c_str()); else remove(t.c_str()); }
static std::string coverCachePath(const std::string& id, int size) {
  std::string dir = coverDirPath(); if (dir.empty()) return "";
  std::string key = cfg.server + "|" + id + "|" + std::to_string(size); unsigned long long h = 1469598103934665603ull; for (unsigned char c : key) { h ^= c; h *= 1099511628211ull; }
  char b[40]; snprintf(b, sizeof b, "/%016llx.img", h); return dir + b;
}
static void askCover(const std::string& id, int size, bool circle) {
  if (id.empty()) return;
  std::string k = coverKey(id, size, circle);
  if (coverAsked.count(k)) return;
  coverAsked.insert(k); coversPending++;
  pool.push([=] {
    std::string body; CoverData cd;
    if (id.rfind("radio:", 0) == 0) {   // a station has no art: a colored tile (and a soft backdrop), like the original
      int h = radioHue(id.substr(6)); SDL_Color c1 = hslC((float)h, .68f, .52f), c2 = hslC((float)((h + 35) % 360), .70f, .36f);
      const int gs = std::min(size, size >= 500 ? 448 : 256); SDL_Surface* sf = SDL_CreateRGBSurfaceWithFormat(0, gs, gs, 32, SDL_PIXELFORMAT_ARGB8888);
      for (int y = 0; y < gs; y++) for (int x = 0; x < gs; x++) { float t = (x + y) / (2.f * gs);
        ((Uint32*)((Uint8*)sf->pixels + y * sf->pitch))[x] = 0xff000000u | ((int)(c1.r + (c2.r - c1.r) * t) << 16) | ((int)(c1.g + (c2.g - c1.g) * t) << 8) | (int)(c1.b + (c2.b - c1.b) * t); }
      { int is = (int)(gs * 0.42f); SDL_Surface* ics = icons::raster(icons::Radio, is); SDL_SetSurfaceBlendMode(ics, SDL_BLENDMODE_BLEND); SDL_Rect dr{(gs - is) / 2, (gs - is) / 2, is, is}; SDL_BlitSurface(ics, nullptr, sf, &dr); SDL_FreeSurface(ics); }   // the radio glyph is part of the tile, so nothing is rasterised while drawing
      if (size >= 500) {
        SDL_Surface* tn = SDL_CreateRGBSurfaceWithFormat(0, 64, 36, 32, SDL_PIXELFORMAT_ARGB8888); SDL_Color base = hslC((float)((h + 30) % 360), .6f, .30f);
        struct Bl { float x, y; int hue; float l, r; } bl[3] = {{.2f, .25f, h, .58f, .55f}, {.8f, .3f, (h + 70) % 360, .55f, .55f}, {.55f, .85f, (h + 150) % 360, .5f, .6f}};
        for (int y = 0; y < 36; y++) for (int x = 0; x < 64; x++) { float r = base.r, g = base.g, b = base.b;
          for (auto& q : bl) { float d = hypotf(x / 64.f - q.x, (y / 36.f - q.y) * 36.f / 64.f) / q.r; float a = std::max(0.f, 1 - d); SDL_Color bc = hslC((float)q.hue, .85f, q.l); r += (bc.r - r) * a; g += (bc.g - g) * a; b += (bc.b - b) * a; }
          ((Uint32*)((Uint8*)tn->pixels + y * tn->pitch))[x] = 0xff000000u | ((int)r << 16) | ((int)g << 8) | (int)b; }
        cd.tiny = tn; accentFromHue((float)radioHue(id.substr(6)), 0.6f, cd.acc, cd.ink); cd.hasAcc = true;
      }
      roundCorners(sf, circle ? gs / 2.0f : gs * coverRadius(size)); cd.sf = sf;
      std::lock_guard<std::mutex> l(coverMu); coverReady[k] = cd; coversPending--; return;
    }
    std::string cpath = coverCachePath(id, size);
    bool fromDisk = !cpath.empty() && readFile(cpath, body) && body.size() > 100;
    if (fromDisk || httpGet(apiUrl("getCoverArt", "id=" + urlEnc(id) + "&size=" + std::to_string(size)), body)) {
      if (!fromDisk && !cpath.empty() && body.size() > 100) writeFile(cpath, body);      SDL_Surface* raw = IMG_Load_RW(SDL_RWFromConstMem(body.data(), (int)body.size()), 1);
      if (raw) {
        SDL_Surface* s = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ARGB8888, 0); SDL_FreeSurface(raw);
        if (s) {
          if (size >= 500) {   // a tiny copy, stretched over the screen, becomes the blurred Now Playing background
            cd.tiny = blurredTiny(s); accentFromSurface(s, cd.acc, cd.ink); cd.hasAcc = true; cd.lum = centerLum(s);
          }
          roundCorners(s, circle ? std::min(s->w, s->h) / 2.0f : std::min(s->w, s->h) * coverRadius(size));
          cd.sf = s;
        }
      }
    }
    std::lock_guard<std::mutex> l(coverMu);
    coverReady[k] = cd; coversPending--;
  });
}
static void pumpCovers() {
  std::vector<std::pair<std::string, CoverData>> got;
  { std::lock_guard<std::mutex> l(coverMu); int n = 0; for (auto it = coverReady.begin(); it != coverReady.end() && n < 2;) { got.push_back(*it); it = coverReady.erase(it); n++; } }
  for (auto& g : got) {
    Tex t;
    if (g.second.sf) {
      t.t = SDL_CreateTextureFromSurface(R, g.second.sf); t.w = g.second.sf->w; t.h = g.second.sf->h;
      SDL_SetTextureBlendMode(t.t, SDL_BLENDMODE_BLEND); SDL_FreeSurface(g.second.sf);
    }
    if (g.second.tiny) { SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1"); t.blur = SDL_CreateTextureFromSurface(R, g.second.tiny); SDL_FreeSurface(g.second.tiny); }
    t.hasAcc = g.second.hasAcc; t.lum = g.second.lum; t.acc = g.second.acc; t.ink = g.second.ink;
    coverTex[g.first] = t;
  }
  if (frameNo % 240 == 0 && coverTex.size() > 220) {   // forget covers that have not been on screen for a while
    for (auto it = coverTex.begin(); it != coverTex.end();) {
      if (frameNo - it->second.used > 300) { if (it->second.t) SDL_DestroyTexture(it->second.t); if (it->second.blur) SDL_DestroyTexture(it->second.blur); coverAsked.erase(it->first); it = coverTex.erase(it); } else ++it;
    }
  }
}
static Tex* coverGet(const std::string& id, int size = 360, bool circle = false) {
  if (id.empty()) return nullptr;
  askCover(id, size, circle);
  auto it = coverTex.find(coverKey(id, size, circle));
  if (it == coverTex.end()) return nullptr;
  it->second.used = frameNo; return &it->second;
}
static void drawCover(const std::string& id, int x, int y, int w, int h, int size = 360, bool circle = false, int r = 14) {
  Tex* t = coverGet(id, size, circle);
  if (t && t->t) { SDL_Rect d{x, y, w, h}; SDL_RenderCopy(R, t->t, nullptr, &d); }
  else if (circle) rr(x, y, w, h, w / 2, {0, 0, 0, 255}, 22);
  else rr(x, y, w, h, r, {0, 0, 0, 255}, 22);
}


// The dancing waveform on the playing song's cover in Up next (the shape of the web app's icon): five bars that move while the song plays
static bool gWave = false;   // set while it is on screen, so the idle throttle keeps the frames coming
static void drawWave(int cx, int cy, float amp, bool dark, int alpha) {
  static const float base[5] = {163.84f, 389.12f, 245.76f, 573.44f, 317.44f};   // the icon's bar heights (in a 1024 grid)
  static const float fr[5] = {5.3f, 4.1f, 6.2f, 3.6f, 4.8f}, ph[5] = {0.f, 1.7f, 3.1f, 4.4f, 5.6f};
  const float sc = 0.0522f, t = SDL_GetTicks() / 1000.f; SDL_Color col = dark ? SDL_Color{22, 28, 31, 255} : SDL_Color{255, 255, 255, 255};
  int bw = std::max(3, (int)(81.92f * sc + 0.5f));
  for (int i = 0; i < 5; i++) {
    float v = 0.5f + 0.5f * (0.62f * sinf(t * fr[i] + ph[i]) + 0.38f * sinf(t * fr[i] * 1.9f + ph[i] * 2.3f));
    float h = (base[i] * (1 - amp) + (0.2f + 0.8f * v) * 573.44f * amp) * sc;
    int hh = std::max(bw, (int)(h + 0.5f)), x = cx + (int)((i - 2) * 153.6f * sc) - bw / 2;
    rr(x, cy - hh / 2, bw, hh, bw / 2, col, alpha);
  }
  if (amp > 0.01f) gWave = true;
}

// ---------------------------------------------------------------- player

static int setQuality = 320, setSkipB = 10, setSkipF = 10;   // streaming bitrate (0 = original), skip seconds
struct Player {
  std::vector<Song> queue, orig; int idx = -1;
  Mix_Music* mus = nullptr; std::string data; RadioStream radio; bool radioOn = false;
  std::shared_ptr<ByteStream> ps; int psTok = 0, psI = 0; std::string psId; size_t psTry = 0;   // an original-quality song that is still downloading
  FlacTrack flac; bool flacOn = false;   // FLAC is decoded here (see flac.h) because the TV's SDL_mixer cannot
  bool scrobbled = false;
  bool loading = false, playing = false, paused = false, shuffle = false; int repeat = 0;   // 0 off, 1 all, 2 one
  Uint32 startedAt = 0, pausedAt = 0, pausedTotal = 0;
  std::string error; int token = 0;
  std::mt19937 rng{std::random_device{}()};

  const Song* cur() const { return idx >= 0 && idx < (int)queue.size() ? &queue[idx] : nullptr; }
  double elapsed() const {
    if (!playing) return 0;
    Uint32 now = paused ? pausedAt : SDL_GetTicks();
    return (now - startedAt - pausedTotal) / 1000.0;
  }
  void stopMusic() { if (ps) { ps->abort = true; ps.reset(); } if (radioOn) { radio.stop(); radioOn = false; } if (flacOn) { flac.close(); flacOn = false; } if (mus) { Mix_HaltMusic(); Mix_FreeMusic(mus); mus = nullptr; } data.clear(); playing = paused = false; }
  void play(const std::vector<Song>& q, int i, bool shuf = false) {
    orig = q; queue = q; shuffle = false;
    if (shuf) { setShuffle(true, i); i = 0; }
    start(i);
  }
  void setShuffle(bool on, int keep = -1) {
    if (on) {
      if (keep < 0) keep = idx;
      Song first = (keep >= 0 && keep < (int)queue.size()) ? queue[keep] : Song();
      std::vector<Song> rest;
      for (int i = 0; i < (int)queue.size(); i++) if (i != keep) rest.push_back(queue[i]);
      std::shuffle(rest.begin(), rest.end(), rng);
      queue.clear(); if (keep >= 0) queue.push_back(first);
      for (auto& s : rest) queue.push_back(s);
      if (idx >= 0) idx = 0;
    } else if (shuffle) {
      const Song* c = cur(); std::string id = c ? c->id : ""; queue = orig; idx = -1;
      for (int i = 0; i < (int)queue.size(); i++) if (queue[i].id == id) idx = i;
    }
    shuffle = on;
  }
  void start(int i, bool forceMp3 = false) {
    if (i < 0 || i >= (int)queue.size()) { stopMusic(); idx = -1; loading = false; return; }
    stopMusic(); idx = i; loading = true; error.clear();
    int my = ++token; std::string id = queue[i].id;
    if (queue[i].radio) { loading = false; radioOn = true; radio.start(queue[i].stream, cfg.insecure); playing = true; paused = false; startedAt = SDL_GetTicks(); pausedTotal = 0; return; }
    if (!forceMp3 && preState == 2 && preId == id) {   // the next song was already downloaded while the last one played
      std::string body = std::move(preData); preData.clear(); preState = 0; preId.clear(); finish(my, true, 200, i, false, id, std::move(body)); return;
    }
    if (setQuality == 0 && !forceMp3) {   // original quality: download on its own thread so a FLAC can start playing before it is complete
      ps = std::make_shared<ByteStream>(); psTok = my; psI = i; psId = id; psTry = 0;
      std::string url = apiUrl("stream", "id=" + urlEnc(id) + "&format=raw"); auto sp = ps;
      std::thread([url, sp] { httpStream(url, sp); }).detach();
      return;
    }
    pool.push([this, my, id, i, forceMp3] {
      std::string body; long code = 0;
      bool ok = httpGet(apiUrl("stream", "id=" + urlEnc(id) + (setQuality || forceMp3 ? "&format=mp3&maxBitRate=" + std::to_string(setQuality ? setQuality : 320) : std::string("&format=raw"))), body, &code);
      postMain([this, my, ok, code, i, forceMp3, id, body = std::move(body)]() mutable { finish(my, ok, code, i, forceMp3, id, std::move(body)); });
    });
  }
  // preloading: while a song plays, the next one in the queue is downloaded so skipping starts instantly
  std::string preId, preData; int preState = 0, preTok = 0;   // 0 none, 1 downloading, 2 ready
  void preload() {
    if (radioOn || !playing || idx < 0) return;
    int n = repeat == 2 ? idx : idx + 1 < (int)queue.size() ? idx + 1 : repeat == 1 ? 0 : -1;
    if (n < 0 || queue[n].radio) return;
    const std::string id = queue[n].id;
    if (preId == id && preState) return;
    preId = id; preState = 1; preData.clear(); int pt = ++preTok;
    pool.push([this, id, pt] {
      std::string body; long code = 0;
      bool ok = httpGet(apiUrl("stream", "id=" + urlEnc(id) + (setQuality ? "&format=mp3&maxBitRate=" + std::to_string(setQuality) : std::string("&format=raw"))), body, &code);
      postMain([this, id, pt, ok, body = std::move(body)]() mutable {
        if (pt != preTok || preId != id) return;
        if (!ok || body.size() > 90u * 1024 * 1024) { preState = 3; return; }
        preData = std::move(body); preState = 2;
      });
    });
  }
  void finish(int my, bool ok, long code, int i, bool forceMp3, const std::string& id, std::string body) {
    if (my != token) return;
    loading = false;
    if (!ok) { error = "Could not load the song (" + std::to_string(code) + ")"; return; }
    data = std::move(body);
    if (FlacTrack::looksLikeFlac(data) && flac.open(data)) {
      flacOn = true; playing = true; paused = false; startedAt = SDL_GetTicks(); pausedTotal = 0; scrobbled = false; scrobble(id, false); return;
    }
    mus = Mix_LoadMUS_RW(SDL_RWFromConstMem(data.data(), (int)data.size()), 0);
    if (!mus && !forceMp3) { data.clear(); start(i, true); return; }   // a format this TV cannot decode (FLAC, for example): ask the server for an MP3 instead
    if (!mus) error = std::string("Cannot play this format: ") + Mix_GetError();
    else if (Mix_PlayMusic(mus, 1) != 0) error = std::string("Audio error: ") + Mix_GetError();
    else { playing = true; paused = false; startedAt = SDL_GetTicks(); pausedTotal = 0; scrobbled = false; scrobble(id, false); }   // tell the server what is playing now
  }
  static void scrobble(const std::string& id, bool submission) {
    pool.push([id, submission] { std::string err; apiCall("scrobble", "id=" + urlEnc(id) + (submission ? "&submission=true" : "&submission=false"), &err); });
  }
  void pollStream() {
    if (!ps) return;
    if (psTok != token) { ps->abort = true; ps.reset(); return; }
    auto s = ps; bool done = s->done; size_t n = s->size();
    if (done && s->failed) { ps.reset(); finish(psTok, false, s->code, psI, false, psId, std::string()); return; }
    bool isFlac = false;
    if (n >= 4) { std::lock_guard<std::mutex> g(s->m); isFlac = s->buf.compare(0, 4, "fLaC") == 0; }
    if (isFlac && (done || n >= psTry + 512 * 1024) && (n >= 512 * 1024 || done)) {
      psTry = n;
      if (flac.openStream(s)) {   // the header is in; playback begins while the rest downloads
        ps.reset(); loading = false; flacOn = true; playing = true; paused = false; startedAt = SDL_GetTicks(); pausedTotal = 0; scrobbled = false; scrobble(psId, false); return;
      }
    }
    if (done) {   // not FLAC (or unreadable): continue as before with the complete body
      std::string body; { std::lock_guard<std::mutex> g(s->m); body = std::move(s->buf); }
      ps.reset(); finish(psTok, true, 200, psI, false, psId, std::move(body));
    }
  }
  void update() {
    pollStream();
    if (!radioOn && playing && !paused && !scrobbled && idx >= 0 && idx < (int)queue.size()) {   // counted as played after half the song (at most 4 minutes) and at least 15 seconds, like the original
      double e = elapsed(), d = queue[idx].duration; if (e > 15 && e > std::min(d * 0.5, 240.0)) { scrobbled = true; scrobble(queue[idx].id, true); }
    }
    if (playing && !paused && !radioOn && elapsed() > 2 && (preState == 0 || (idx + 1 < (int)queue.size() && preId != queue[idx + 1].id && repeat != 2))) preload();
    if (radioOn) { if (radio.failed) { radioOn = false; radio.stop(); playing = false; error = "Couldn't play this station. It may be offline."; } return; }
    if (playing && !paused && (flacOn ? flac.done.load() : !Mix_PlayingMusic())) {
      playing = false;
      if (repeat == 2) start(idx);
      else if (idx + 1 < (int)queue.size()) start(idx + 1);
      else if (repeat == 1) start(0);
      else { idx = idx; }
    }
  }
  void toggle() {
    if (!playing) return;
    if (radioOn) { if (paused) { radio.resync = true; paused = false; radio.paused = false; } else { paused = true; radio.paused = true; } return; }
    if (paused) { if (flacOn) flac.paused = false; else Mix_ResumeMusic(); pausedTotal += SDL_GetTicks() - pausedAt; paused = false; }
    else { if (flacOn) flac.paused = true; else Mix_PauseMusic(); pausedAt = SDL_GetTicks(); paused = true; }
  }
  void clearQueue() { if (idx < 0 || idx >= (int)queue.size()) { queue.clear(); orig.clear(); idx = -1; return; } Song c = queue[idx]; queue = {c}; orig = queue; idx = 0; }
  void next() { if (cur() && cur()->radio) { start((idx + 1) % (int)queue.size()); return; } if (idx >= 0) start(idx + 1 < (int)queue.size() ? idx + 1 : (repeat == 1 ? 0 : -1)); }
  void prev() { if (cur() && cur()->radio) { start((idx + (int)queue.size() - 1) % (int)queue.size()); return; } if (idx >= 0) start(elapsed() > 4 ? idx : std::max(0, idx - 1)); }
  void seekBy(double d) {
    if (!playing || (!mus && !flacOn) || radioOn) return;
    double pos = std::max(0.0, elapsed() + d); const Song* c = cur(); if (c && c->duration && pos > c->duration - 1) pos = c->duration - 1;
    if (flacOn ? flac.seek(pos) : Mix_SetMusicPosition(pos) == 0) {
      Uint32 now = SDL_GetTicks(); pausedTotal = 0; startedAt = now - (Uint32)(pos * 1000); pausedAt = now;
    }
  }
};
static Player player;

static void starSong(Song& s) {
  s.starred = !s.starred; std::string id = s.id; bool on = s.starred;
  pool.push([id, on] { std::string err; apiCall(on ? "star" : "unstar", "id=" + urlEnc(id), &err); });
  for (auto& q : player.queue) if (q.id == s.id) q.starred = s.starred;
}

static std::string toast; static Uint32 toastUntil = 0;
static void say(const std::string& s) { toast = s; toastUntil = SDL_GetTicks() + 2400; }
static void addToQueue(const Song& s) {
  if (player.queue.empty() || player.idx < 0) { player.play({s}, 0); return; }
  player.queue.push_back(s); if (!player.orig.empty()) player.orig.push_back(s);
  say("Added to Up next");
}

// ---------------------------------------------------------------- UI state

enum Tab { T_LISTEN, T_NOW, T_LIB, T_FAV, T_SEARCH };
static int tab = T_LISTEN, navSel = 0;
static bool settingsOpen = false, loginOpen = false, signedIn = false, quitOpen = false, keysOpen = false; static int quitSel = 0; static int sRowS = 0, sColS = 0;
static bool npOpen = false; static float npE = 0;
static bool inNav = false, quitReq = false;

enum class Cmd { None, Left, Right, Up, Down, Ok, Back, PlayPause, Next, Prev, Red };
struct Hit { SDL_Rect r; std::function<void()> f; };
static std::vector<Hit> hits;
static void addHit(int x, int y, int w, int h, std::function<void()> f) { hits.push_back({{x, y, w, h}, std::move(f)}); }

// ---- Listen now
struct Row { std::string title; std::shared_ptr<CardFeed> feed; float x = 0; };
static std::vector<Row> rows; static int lr = 0, lc = 0; static float listenScroll = 0;

// ---- Library and Favorites
struct Section { std::string label, genre; char type; std::shared_ptr<CardFeed> cf; std::shared_ptr<SongFeed> sf; int sort = 0; };
static const char* SORT_KEYS[5] = {"newest", "alphabeticalByName", "alphabeticalByArtist", "frequent", "random"};
static const char* SORT_NAMES[5] = {"Recently added", "Title", "Artist", "Most played", "Random"};
struct LibView { bool sortFocus = false, sortOpen = false; int sortSel = 0; bool fav = false; std::vector<Section> secs; int side = 0; bool grid = false; int sel = 0, col = 0; float scroll = 0, sideScroll = 0; };
static LibView lib, fav;
static void ensureSection(LibView& v, int i) {
  Section& s = v.secs[i];
  if (s.cf || s.sf) return;
  switch (s.type) {
    case 'a': s.cf = v.fav ? starredCards(false) : albumFeed(SORT_KEYS[s.sort]); break;
    case 'r': s.cf = v.fav ? starredCards(true) : artistFeed(); break;
    case 's': s.sf = v.fav ? starredSongs() : songFeed(); break;
    case 'p': s.cf = playlistFeed(); break;
    case 'g': s.cf = albumFeed("byGenre", "&genre=" + urlEnc(s.genre)); break;
  }
  if (s.cf) feedMore(s.cf); if (s.sf) feedMore(s.sf);
}
static std::vector<Song> radios;
static void playRadioId(const std::string& id) { for (int i = 0; i < (int)radios.size(); i++) if (radios[i].id == id) { player.play(radios, i); return; } }
static void loadRadios() {
  pool.push([] {
    std::string err; J r = apiCall("getInternetRadioStations", "", &err); if (!err.empty()) return;
    std::vector<Song> st;
    for (auto* a : r["internetRadioStations"]["internetRadioStation"].list()) {
      if (a->t != J::Obj || (*a)["streamUrl"].str().empty()) continue;
      Song sg; std::string name = (*a)["name"].str("Radio station");
      sg.id = "radio-" + (*a)["id"].str(); sg.title = name; sg.artist = "Internet radio"; sg.cover = "radio:" + name; sg.radio = true; sg.stream = (*a)["streamUrl"].str(); sg.home = (*a)["homePageUrl"].str();
      st.push_back(sg);
    }
    postMain([st] {
      radios = st; if (st.empty()) return; radioIdx.clear(); for (int i = 0; i < (int)st.size(); i++) radioIdx[st[i].title] = i;
      auto f = std::make_shared<CardFeed>(); f->done = true;
      for (auto& sg : st) {
        std::string host = sg.home; for (const char* pre : {"https://", "http://"}) if (host.rfind(pre, 0) == 0) host = host.substr(strlen(pre));
        if (host.rfind("www.", 0) == 0) host = host.substr(4); size_t e = host.find_first_of("/?#"); if (e != std::string::npos) host.resize(e);
        f->items.push_back({'o', sg.id, sg.title, host.empty() ? "Live radio" : host, sg.cover});
      }
      rows.push_back({"Radio", f}); lib.secs.push_back({"Radios", "", 'o', f, nullptr});
    });
  });
}
static void loadGenres() {
  pool.push([] {
    std::string err; J r = apiCall("getGenres", "", &err); if (!err.empty()) return;
    std::vector<std::string> g;
    for (auto* x : r["genres"]["genre"].list()) { std::string n = (*x)["value"].str(); if (!n.empty() && (*x)["albumCount"].num() > 0) g.push_back(n); }
    std::sort(g.begin(), g.end());
    postMain([g] { for (auto& n : g) lib.secs.push_back({n, n, 'g', nullptr, nullptr}); });
  });
}

// ---- time-based tweens with CSS-like cubic-bezier easing (the original animates the player with these)
struct Tween {
  float from = 0, to = 0, t0 = 0, dur = .4f, delay = 0, x1 = .2f, y1 = .8f, x2 = .2f, y2 = 1;
  static float bez(float a, float b, float c, float d, float x) {
    float lo = 0, hi = 1, t = x;
    for (int i = 0; i < 22; i++) { t = (lo + hi) / 2; float u = 1 - t; float xt = 3 * u * u * t * a + 3 * u * t * t * c + t * t * t; if (xt < x) lo = t; else hi = t; }
    float u = 1 - t; return 3 * u * t * u * b + 3 * u * t * t * d + t * t * t;
  }
  float get(float now) const { float p = (now - t0 - delay) / dur; if (p <= 0) return from; if (p >= 1) return to; return from + (to - from) * bez(x1, y1, x2, y2, p); }
  void go(float target, float now, float duration, float dl = 0) { if (target == to) return; from = get(now); to = target; t0 = now; dur = duration; delay = dl; }
};
static Tween mkTween(float x1, float y1, float x2, float y2) { Tween t; t.x1 = x1; t.y1 = y1; t.x2 = x2; t.y2 = y2; return t; }
// ---- pages (album, artist, playlist) opened on top of a tab
struct Page { char kind = 'a'; Card card; std::vector<Song> songs; std::vector<Card> cards; bool loaded = false; int focus = 2, col = 0; float scroll = 0; std::string meta; std::vector<std::string> titleLines, subLines; int dur = 0; std::string artistId, bio; bool bioOpen = false; std::vector<std::string> bioLines; };
static std::vector<Page> pages;
struct PageAnim { bool active = false; int dir = 0; float t0 = 0; Page leaving; Tween tw; };
static PageAnim pa;
static float nowSec() { return SDL_GetTicks() / 1000.f; }
static void pageAnimStart(int dir) { pa.active = true; pa.dir = dir; pa.tw = Tween(); pa.tw.go(1, nowSec(), .45f); }
static void popPage() { if (pages.empty()) return; pa.leaving = pages.back(); pages.pop_back(); pageAnimStart(-1); }

static void openCard(const Card& c) {
  if (c.kind == 'o') { playRadioId(c.id); return; }
  Page p; p.kind = c.kind; p.card = c;
  p.focus = c.kind == 'r' ? 0 : 2;  // artist: 0 shuffle, 1 bio, 100+i top song, 1000+i album
  p.titleLines = wrapText(F(52, 2), c.title, 1000, 2);
  pages.push_back(p); pageAnimStart(1);
  std::string id = c.id; char kind = c.kind;
  pool.push([id, kind] {
    std::string err; Page res; res.loaded = true;
    if (kind == 'a') {
      J r = apiCall("getAlbum", "id=" + urlEnc(id), &err); if (!err.empty()) { postMain([err] { status = err; }); return; }
      const J& a = r["album"];
      for (auto* s : a["song"].list()) if (s->t == J::Obj) res.songs.push_back(songOf(*s));
      res.card.sub = a["artist"].str(); res.artistId = a["artistId"].str();
      std::string g = a["genre"].str(); int y = (int)a["year"].num();
      res.meta = g + (g.size() && y ? " \xC2\xB7 " : "") + (y ? std::to_string(y) : "");
      res.dur = (int)a["duration"].num();
    } else if (kind == 'p') {
      J r = apiCall("getPlaylist", "id=" + urlEnc(id), &err); if (!err.empty()) { postMain([err] { status = err; }); return; }
      for (auto* s : r["playlist"]["entry"].list()) if (s->t == J::Obj) res.songs.push_back(songOf(*s));
    } else {
      J r = apiCall("getArtist", "id=" + urlEnc(id), &err); if (!err.empty()) { postMain([err] { status = err; }); return; }
      std::vector<std::pair<int, Card>> al;
      for (auto* a : r["artist"]["album"].list()) if (a->t == J::Obj) al.push_back({(int)(*a)["year"].num(), cardAlbum(*a)});
      std::stable_sort(al.begin(), al.end(), [](auto& x, auto& y) { return x.first < y.first; });   // oldest first, like the original
      for (auto& x : al) res.cards.push_back(x.second);
      std::string name = r["artist"]["name"].str();
      J inf = apiCall("getArtistInfo2", "id=" + urlEnc(id), &err); err.clear();
      std::string bio = inf["artistInfo2"]["biography"].str();
      // drop links and tags
      std::string o; bool tag = false; size_t i = 0;
      while (i < bio.size()) {
        if (bio.compare(i, 2, "<a") == 0 && i + 2 < bio.size() && (bio[i + 2] == ' ' || bio[i + 2] == '>')) { size_t e2 = bio.find("</a>", i); if (e2 != std::string::npos) { i = e2 + 4; continue; } }
        if (bio[i] == '<') tag = true; else if (bio[i] == '>' && tag) { tag = false; i++; continue; }
        if (!tag) o += bio[i]; i++;
      }
      while (!o.empty() && isspace((unsigned char)o.back())) o.pop_back(); size_t st = 0; while (st < o.size() && isspace((unsigned char)o[st])) st++; res.bio = o.substr(st);
      J top = apiCall("getTopSongs", "artist=" + urlEnc(name) + "&count=10", &err); err.clear();
      for (auto* sg : top["topSongs"]["song"].list()) if (sg->t == J::Obj) res.songs.push_back(songOf(*sg));
    }
    postMain([id, res]() mutable {
      for (auto& p : pages) if (p.card.id == id && !p.loaded) {
        p.songs = res.songs; p.cards = res.cards; p.loaded = true; p.meta = res.meta; p.dur = res.dur; p.artistId = res.artistId; p.bio = res.bio;
        if (!res.card.sub.empty()) p.card.sub = res.card.sub;
        if (p.kind == 'a') { p.subLines = wrapText(F(40, 1), p.card.sub, 1000, 2); }
        if (p.kind == 'r') { int na = (int)p.cards.size(); p.card.sub = std::to_string(na) + (na == 1 ? " album" : " albums"); }
        if (p.kind == 'r' && !p.bio.empty()) p.bioLines = wrapText(F(18, 0), p.bio, 1040, 60);
        if (!p.dur) for (auto& s : p.songs) p.dur += s.duration;
      }
    });
  });
}

// ---------------------------------------------------------------- drawing

static SDL_Texture* bgTex = nullptr;
static void makeBackground() {
  if (bgTex) SDL_DestroyTexture(bgTex);
  const int bw = 192, bh = 108;
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, bw, bh, 32, SDL_PIXELFORMAT_ARGB8888);
  for (int y = 0; y < bh; y++) for (int x = 0; x < bw; x++) {
    float r = TH.base.r, g = TH.base.g, b = TH.base.b;
    for (int i = TH.meshN - 1; i >= 0; i--) {
      auto& m = TH.mesh[i];
      float dx = (x + 0.5f) / bw - m.cx, dy = (y + 0.5f) / bh - m.cy;
      float t = hypotf(dx / m.rx, dy / m.ry);
      float a = t < 0.7f ? 1 - t / 0.7f : 0;
      r += (m.c.r - r) * a; g += (m.c.g - g) * a; b += (m.c.b - b) * a;
    }
    ((Uint32*)((Uint8*)s->pixels + y * s->pitch))[x] = 0xff000000u | ((int)r << 16) | ((int)g << 8) | (int)b;
  }
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
  bgTex = SDL_CreateTextureFromSurface(R, s); SDL_FreeSurface(s);
}

static std::string mmss(double s) { int t = (int)s; char b[16]; snprintf(b, sizeof b, "%d:%02d", t / 60, t % 60); return b; }

static std::map<std::string, float> anims; static int animCtx = 0;
static float anim(const std::string& k, bool on) {
  if (anims.size() > 4000) anims.clear();
  float& a = anims[k]; a += ((on ? 1.f : 0.f) - a) * std::min(1.f, gdt * 13);
  if (a < 0.003f) a = 0; if (on && a > 0.997f) a = 1;
  return a;
}
static float animC(const Card& c, bool on) { return anim(std::to_string(animCtx) + c.id, on); }

static bool gThrottled = false;
static float navHx = -1, navHw = 0, navVx = 0, navVw = 0;
static void drawNav(float dt) {
  static const char* labels[4] = {"Listen now", "Now Playing", "Library", "Favorites"};
  Font* f = F(24, 1);
  int tw[4], total = 0;
  for (int i = 0; i < 4; i++) { tw[i] = textW(f, labels[i]) + 56; total += tw[i]; }
  int pillW = total + 2 * 64 + 14, px = (W - pillW) / 2, py = 24, ph = 68;
  rr(px, py, pillW, ph, ph / 2, TH.pill, darkTheme ? 24 : 100);
  int xs[6], ws[6], x = px + 6;
  for (int i = 0; i < 4; i++) { xs[i] = x; ws[i] = tw[i]; x += tw[i]; }
  for (int k = 0; k < 2; k++) { xs[4 + k] = x + 4; ws[4 + k] = 56; x += 64; }
  int tgt = inNav ? navSel : (tab == T_SEARCH ? 4 : (tab < 4 ? tab : 0));
  float tx = (float)xs[tgt], twd = (float)ws[tgt];
  if (navHx < 0) { navHx = tx; navHw = twd; }
  // a lightly under-damped spring gives the pill its fluid slide
  float step = std::min(dt, 0.033f);
  navVx += ((tx - navHx) * 620 - navVx * 34) * step; navHx += navVx * step;
  navVw += ((twd - navHw) * 620 - navVw * 34) * step; navHw += navVw * step;
  float fa = anim("navfoc", inNav);
  int hh = ph - 12;
  if (darkTheme) rr((int)navHx, py + 6, (int)navHw, hh, hh / 2, {255, 255, 255, 255}, (int)(30 * (1 - fa)));
  else rr((int)navHx, py + 6, (int)navHw, hh, hh / 2, TH.pillSel, (int)(26 * (1 - fa)));
  if (fa > 0.01f) { int gx = (int)(navHw * 0.035f * fa), gy = (int)(hh * 0.035f * fa); shadowCss((int)navHx - gx, py + 6 - gy, (int)navHw + 2 * gx, hh + 2 * gy, (int)(ws[tgt] * 1.07f), (int)(hh * 1.07f), 10, 28, (int)(77 * fa)); rr((int)navHx - gx, py + 6 - gy, (int)navHw + 2 * gx, hh + 2 * gy, (hh + 2 * gy) / 2, TH.focus, (int)(255 * fa)); }
  for (int i = 0; i < 4; i++) {
    bool t = i == tgt;
    SDL_Color c = t ? (fa > 0.5f ? TH.focusText : TH.fg) : TH.fg2;
    drawText(f, labels[i], xs[i] + tw[i] / 2, py + 43, c, 0, 1);
    int ii = i; addHit(xs[i] - (i == 0 ? 6 : 0), py, tw[i], ph, [ii] { navSel = ii; inNav = true; });
  }
  for (int k = 0; k < 2; k++) {
    bool t = tgt == 4 + k;
    icon(k ? icons::Sliders : icons::Search, xs[4 + k] + 28, py + ph / 2, 30, t && fa > 0.5f ? TH.focusText : (t ? TH.fg : TH.fg2));
    int kk = k; addHit(xs[4 + k] - 4, py, 64, ph, [kk] { navSel = 4 + kk; inNav = true; });
  }
}

static void cardAt(const Card& c, int x, int y, int cover, float fa, int titlePx, bool nameBelow = true) {
  bool circle = c.kind == 'r';
  int w = cover, h = cover, dx = x, dy = y;
  if (fa > 0.01f) { int g = (int)(cover * 0.16f * fa + 0.5f); dx -= g / 2; dy -= g / 2; w += g; h += g; shadowCss(dx, dy, w, h, (int)(cover * 1.16f), (int)(cover * 1.16f), 10, 26, (int)(102 * fa), circle); }
  drawCover(c.cover, dx, dy, w, h, 360, circle);
  if (nameBelow) {
    int tx = circle ? x + cover / 2 : x;
    drawText(F(titlePx, 0), c.title, tx, y + cover + (titlePx > 21 ? 40 : 38), TH.fg, cover, circle ? 1 : 0);
    drawText(F(titlePx - 2, 0), c.sub, tx, y + cover + (titlePx > 21 ? 65 : 63), TH.fg2, cover, circle ? 1 : 0);
  }
}

static void drawListen(float dt) {
  animCtx = 1;
  float want = lr == 0 ? 0 : lr * 441 - 20;
  listenScroll += (want - listenScroll) * std::min(1.0f, dt * 12);
  int sy = (int)listenScroll;
  SDL_Rect clip{0, 100, W, H - 100}; SDL_RenderSetClipRect(R, &clip);
  drawText(F(56, 2), "Listen now", 68, 188 - sy, TH.fg);
  for (int r = 0; r < (int)rows.size(); r++) {
    Row& row = rows[r]; animCtx = 100 + r;
    int top = 310 + r * 441 - sy;
    if (top > H || top + 340 < 100) continue;
    drawText(F(30, 2), row.title, 68, top - 33, TH.fg);
    float tx = r == lr ? -std::max(0, lc - 3) * 263.0f : 0;
    row.x += (tx - row.x) * std::min(1.0f, dt * 12);
    auto& items = row.feed->items;
    for (int c = 0; c < (int)items.size(); c++) {
      int x = 68 + c * 263 + (int)row.x;
      if (x > W || x + 236 < -40) continue;
      bool foc = !inNav && r == lr && c == lc;
      if (foc) continue;
      cardAt(items[c], x, top, 236, animC(items[c], false), 22);
      int rr_ = r, cc = c; addHit(x, top, 236, 236, [rr_, cc] { lr = rr_; lc = cc; inNav = false; });
    }
    if (r == lr && !items.empty() && lc < (int)items.size() && !inNav) { int x = 68 + lc * 263 + (int)row.x; cardAt(items[lc], x, top, 236, animC(items[lc], true), 22); }
    if (r == lr && lc + 6 >= (int)items.size()) feedMore(row.feed);
    if (items.empty() && !row.feed->loading && row.feed->done) drawText(F(24, 0), "Nothing here yet", 68, top + 60, TH.fg3);
  }
  SDL_RenderSetClipRect(R, nullptr);
}

static const SDL_Color ACCENT{250, 36, 60, 255};
static void drawEq(int cx, int cy, SDL_Color c) {
  bool run = player.playing && !player.paused;
  double t = run ? SDL_GetTicks() / 1000.0 : 0;
  static const double ph[3] = {0, -0.45, -0.2}; static const double st[3] = {0.3, 0.8, 0.55};
  for (int i = 0; i < 3; i++) {
    double f = st[i];
    if (run) { double u = fmod((t + ph[i]) / 0.9, 2.0); if (u < 0) u += 2; u = u > 1 ? 2 - u : u; f = 0.2 + 0.8 * u; }
    int h = (int)(30 * f); if (h < 4) h = 4;
    fillA(cx - 12 + i * 9, cy + 15 - h, 5, h, c);
  }
}
static bool g_noHL = false;   // the caller draws one gliding highlight instead of a per-row one
// One highlight that glides (a little springy) from row to row; snaps while nothing is focused so it never flies in from a stale spot.
static float glideY(const std::string& k, float target, bool active) {
  if (!active) { springs[k] = {target, 0}; return target; }
  return spr(k, target, 480, 36);
}
static void rowGlide(const std::string& k, bool active, float target, int x, int w, int h, int radius = 18) {
  float fa = anim(k + "on", active); float y = glideY(k, target, active); if (fa < 0.01f) return;
  int gx = (int)(w * 0.0125f * fa + 0.5f), gy = (int)(h * 0.0125f * fa + 0.5f), yy = (int)y;
  shadowCss(x - gx, yy - gy, w + 2 * gx, h + 2 * gy, (int)(w * 1.025f), (int)(h * 1.025f), 10, 32, (int)(71 * fa));
  rr(x - gx, yy - gy, w + 2 * gx, h + 2 * gy, radius, TH.focus, (int)(255 * fa));
}
static void drawSongRow(const Song& s, int x, int y, int w, int h, bool foc, int heartFocus, bool showAlbum, int num, bool playingNow) {
  float fa = anim("s" + std::to_string(animCtx) + s.id, foc);
  bool hi = fa > 0.5f;
  if (fa > 0.01f && !g_noHL) { int gx = (int)(w * 0.0125f * fa + 0.5f), gy = (int)(h * 0.0125f * fa + 0.5f); shadowCss(x - gx, y - gy, w + 2 * gx, h + 2 * gy, (int)(w * 1.025f), (int)(h * 1.025f), 10, 32, (int)(71 * fa)); rr(x - gx, y - gy, w + 2 * gx, h + 2 * gy, 18, TH.focus, (int)(255 * fa)); }
  SDL_Color tc = hi ? TH.focusText : TH.fg, sc = hi ? SDL_Color{110, 110, 115, 255} : TH.fg2;
  int cy = y + h / 2; int tx;
  if (num >= 0) {
    int nx = x + 65 - (int)(11 * fa);
    if (playingNow) drawEq(nx, cy, ACCENT);
    else if (foc || fa > 0.3f) icon(icons::Play, nx - 12, cy, 22, tc);
    else drawText(F(22, 0), std::to_string(num), nx, cy + 8, TH.fg2, 0, 1);
    tx = x + 117 - (int)(11 * fa);
  } else {
    int ax = x + 22 - (int)(8 * fa);
    drawCover(s.cover, ax, cy - 29, 58, 58, 120, false, 6);
    if (playingNow) { rr(ax, cy - 29, 58, 58, 6, {0, 0, 0, 255}, 110); drawEq(ax + 29, cy, {255, 255, 255, 255}); }
    tx = x + 102 - (int)(8 * fa);
  }
  int right = x + w - (num >= 0 ? 55 : 48); int pRight = x + w - 52 - (int)(6 * fa);
  drawText(F(26, 0), s.title, tx, cy - 2, playingNow ? ACCENT : tc, (showAlbum ? 520 : right - tx - 260));
  drawText(F(21, 0), s.artist, tx, cy + 26, sc, showAlbum ? 520 : right - tx - 260);
  if (showAlbum) drawText(F(24, 0), s.album, x + 674, cy + 8, TH.fg2, 450);
  int px = pRight, hx = px - 62, dx = hx - 42;
  drawText(F(24, 0), mmss(s.duration), dx, cy + 8, TH.fg2, 0, 2);
  bool hf = foc && heartFocus == 1, pf2 = foc && heartFocus == 2;
  if (hf) rr(hx - 26, cy - 26, 52, 52, 14, {0, 0, 0, 255}, 22);
  if (pf2) rr(px - 26, cy - 26, 52, 52, 14, {0, 0, 0, 255}, 22);
  icon(s.starred ? icons::HeartFill : icons::Heart, hx, cy, 32, s.starred ? ACCENT : sc);
  icon(icons::Plus, px, cy, 30, sc);
}

struct Az { std::vector<int> row, col, grp, gStart; std::vector<std::string> gl; int rows = 0; };
static std::string azKey(const std::string& t) {
  if (t.empty()) return "#";
  unsigned char c = t[0];
  if (c < 0x80) return isalpha(c) ? std::string(1, (char)toupper(c)) : "#";
  int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2; return t.substr(0, std::min((size_t)n, t.size()));
}
static Az azBuild(const std::vector<Card>& it, int cols) {
  Az a; std::string last; int r = -1, c = cols;
  for (size_t i = 0; i < it.size(); i++) {
    std::string k = azKey(it[i].title);
    if (a.gl.empty() || k != last) { a.gl.push_back(k); last = k; r++; c = 0; a.gStart.push_back(r); }
    else if (c >= cols) { r++; c = 0; }
    a.row.push_back(r); a.col.push_back(c++); a.grp.push_back((int)a.gl.size() - 1);
  }
  a.rows = r + 1; return a;
}
static const int AZ_H = 66;
static int azY(const Az& a, int i, int top, int pitchY) { return top + (a.grp[i] + 1) * AZ_H + a.row[i] * pitchY; }
static int azMove(const Az& a, int i, int dr) {  // item in the row above/below, closest column
  int tr = a.row[i] + dr; int best = -1;
  for (int j = 0; j < (int)a.row.size(); j++) if (a.row[j] == tr && (best < 0 || abs(a.col[j] - a.col[i]) < abs(a.col[best] - a.col[i]))) best = j;
  return best;
}

static void drawGrid(std::vector<Card>& items, std::shared_ptr<CardFeed>& feed, int x0, int top, int cols, int pitchX, int pitchY, int cover, int selIdx, bool hasFocus, float& scroll, float dt, const std::string& title, int titleX, int minY, std::function<void(int)> hover, bool azOn = false) {
  Az az; if (azOn) az = azBuild(items, cols);
  int selRow = selIdx / cols;
  float want = std::max(0, selRow * pitchY - 90); if (selRow == 0) want = 0;
  if (azOn && !items.empty()) { int si = std::min(selIdx, (int)items.size() - 1); want = std::max(0, azY(az, si, top, pitchY) - top - 90); if (az.row[si] == 0) want = 0; }
  scroll += (want - scroll) * std::min(1.0f, dt * 12);
  int sy = (int)scroll;
  SDL_Rect clip{0, minY, W, H - minY}; SDL_RenderSetClipRect(R, &clip);
  drawText(F(40, 2), title, titleX, top - 33 - sy, TH.fg);
  int focIdx = -1;
  for (int i = 0; i < (int)items.size(); i++) {
    int r = i / cols, c = i % cols;
    if (azOn) { r = az.row[i]; c = az.col[i]; }
    int x = x0 + c * pitchX, y = (azOn ? azY(az, i, top, pitchY) : top + r * pitchY) - sy;
    if (azOn && c == 0 && az.gStart[az.grp[i]] == r) drawText(F(30, 2), az.gl[az.grp[i]], x0 + 4, y - 26, TH.fg);
    if (y > H || y + pitchY < minY) continue;
    if (hasFocus && i == selIdx) { focIdx = i; continue; }
    cardAt(items[i], x, y, cover, animC(items[i], false), 22);
    int ii = i; addHit(x, y, cover, cover, [hover, ii] { hover(ii); });
  }
  if (focIdx >= 0) { int r = focIdx / cols, c = focIdx % cols; if (azOn) { r = az.row[focIdx]; c = az.col[focIdx]; } cardAt(items[focIdx], x0 + c * pitchX, (azOn ? azY(az, focIdx, top, pitchY) : top + r * pitchY) - sy, cover, animC(items[focIdx], true), 22); }
  if (selIdx + cols * 3 >= (int)items.size()) feedMore(feed);
  if (items.empty() && feed->done) drawText(F(26, 0), "Nothing here yet", x0, top + 60 - sy, TH.fg3);
  SDL_RenderSetClipRect(R, nullptr);
}

static void drawLibView(LibView& v, float dt) {
  animCtx = 1000 + (v.fav ? 500 : 0) + v.side;
  // sidebar
  static const char* fixedLabels[] = {"Albums", "Artists", "Songs", "Playlists"};
  (void)fixedLabels;
  int n = (int)v.secs.size();
  float wantS = std::max(0, v.side * 65 - 360); v.sideScroll += (wantS - v.sideScroll) * std::min(1.0f, dt * 12);
  int ssy = (int)v.sideScroll;
  SDL_Rect clip{0, 120, 470, H - 120}; SDL_RenderSetClipRect(R, &clip);
  int fixedN = v.fav ? 3 : 4;
  float hlT = (float)(176 + v.side * 65 - ssy + (v.side >= fixedN ? 64 : 0));
  float hlY = !inNav ? spr(std::string("sidehl") + (v.fav ? "f" : "l"), hlT, 190, 24) : (springs[std::string("sidehl") + (v.fav ? "f" : "l")] = {hlT, 0}, hlT);
  float hlV = fabsf(springs[std::string("sidehl") + (v.fav ? "f" : "l")][1]); int stretch = std::min(26, (int)(hlV * 0.045f));
  { float fa = anim(std::string("sidehlA") + (v.fav ? "f" : "l"), !inNav && !v.grid), fb = anim(std::string("sidehlB") + (v.fav ? "f" : "l"), !inNav && v.grid);
    if (fa > 0.01f) { shadowCss(68, (int)hlY - stretch / 2, 382, 62 + stretch, 382, 62, 8, 24, (int)(64 * fa)); rr(68, (int)hlY - stretch / 2, 382, 62 + stretch, 14 + stretch / 4, TH.focus, (int)(255 * fa)); }
    if (fb > 0.01f) rr(68, (int)hlY - stretch / 2, 382, 62 + stretch, 14, {255, 255, 255, 255}, (int)((darkTheme ? 26 : 90) * fb)); }
  for (int i = 0; i < n; i++) {
    int y = 176 + i * 65 - ssy + (i >= fixedN ? 64 : 0);
    if (i == fixedN) drawText(F(20, 1), "GENRE", 90, y - 28, TH.fg3);
    bool foc = i == v.side && !inNav;
    (void)foc; float fa = (!inNav && !v.grid) ? std::max(0.f, 1.f - fabsf(hlY - y) / 31.f) : 0.f;
    drawText(F(26, 1), v.secs[i].label, 90, y + 40, fa > 0.5f ? TH.focusText : TH.fg, 340);
    int ii = i; addHit(68, y, 382, 62, [&v, ii] { v.side = ii; v.grid = false; v.sel = 0; v.scroll = 0; inNav = false; ensureSection(v, ii); });
  }
  SDL_RenderSetClipRect(R, nullptr);
  if (v.secs.empty()) return;
  Section& s = v.secs[v.side]; ensureSection(v, v.side);
  if (s.sf) {
    auto& items = s.sf->items; int rowH = 96;
    float want = std::max(0, v.sel * rowH - 380); if (v.sel < 4) want = 0;
    v.scroll += (want - v.scroll) * std::min(1.0f, dt * 12); int sy = (int)v.scroll;
    SDL_Rect c2{480, 110, W - 480, H - 110}; SDL_RenderSetClipRect(R, &c2);
    drawText(F(40, 2), s.label, 500, 178 - sy, TH.fg);
    for (int i = 0; i < (int)items.size(); i++) {
      int y = 218 + i * rowH - sy; if (y > H || y + rowH < 100) continue;
      bool foc = v.grid && !inNav && i == v.sel;
      bool pn = player.cur() && player.cur()->id == items[i].id;
      drawSongRow(items[i], 500, y, 1350, 92, foc, v.col, true, -1, pn);
      int ii = i; addHit(500, y, 1350, 92, [&v, ii] { v.grid = true; v.sel = ii; v.col = 0; inNav = false; });
    }
    if (v.sel + 12 >= (int)items.size()) feedMore(s.sf);
    if (items.empty() && s.sf->done) drawText(F(26, 0), "Nothing here yet", 500, 280, TH.fg3);
    SDL_RenderSetClipRect(R, nullptr);
  } else if (s.cf) {
    bool isRound = s.type == 'r';
    drawGrid(s.cf->items, s.cf, 500, 233, 5, 276, 359, 250, v.sel, v.grid && !inNav && !v.sortFocus && !v.sortOpen, v.scroll, dt, s.label, 500, 110,
             [&v](int i) { v.grid = true; v.sel = i; inNav = false; }, isRound && !v.fav);
    if (s.type == 'a' && !v.fav) {   // sort drop-down, level with the title
      int bx = 1480, by = 142 - (int)v.scroll, bw = 370, bh = 60;
      float fa = anim("sortbtn", v.sortFocus && !inNav && !v.sortOpen);
      SDL_Rect clipS{480, 110, W - 480, H - 110}; SDL_RenderSetClipRect(R, &clipS);
      int gx = (int)(bw * 0.035f * fa), gy = (int)(bh * 0.035f * fa);
      rr(bx, by, bw, bh, 16, TH.btn, (int)((darkTheme ? 70 : 60) * (1 - fa)));
      if (fa > 0.01f) { shadowCss(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, (int)(bw * 1.07f), (int)(bh * 1.07f), 10, 28, (int)(77 * fa)); rr(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, 16, TH.focus, (int)(255 * fa)); }
      SDL_Color tc = fa > 0.5f ? TH.focusText : TH.fg;
      drawText(F(25, 1), SORT_NAMES[s.sort], bx + 26, by + 39, tc, bw - 90); icon(icons::ChevDown, bx + bw - 34, by + bh / 2, 26, tc);
      addHit(bx, by, bw, bh, [&v] { v.sortFocus = true; v.grid = true; inNav = false; });
      SDL_RenderSetClipRect(R, nullptr);
      float me = anim("sortmenu", v.sortOpen);
      if (me > 0.01f) {   // .ddmenu: min-width 15rem, .5rem padding, .9rem radius; items .75rem 1rem padding, .6rem radius; focused = white, dark text, 1.04x, soft shadow
        int mw = 300, ih = 59, igap = 3, mh = 5 * ih + 4 * igap + 20, mx = bx + bw - mw, my = by + bh + 12 - (int)((1 - me) * 18); int ma = (int)(255 * me);
        shadowCss(mx, my, mw, mh, mw, mh, 16, 48, (int)(100 * me)); rr(mx, my, mw, mh, 18, darkTheme ? SDL_Color{28, 28, 30, 255} : SDL_Color{255, 255, 255, 255}, ma);
        static float hy = 0; float ty = (float)(my + 10 + v.sortSel * (ih + igap));
        if (me < 0.2f || fabsf(ty - hy) > 400) hy = ty; hy += (ty - hy) * std::min(1.f, gdt * 20.f);
        int gx2 = (int)(mw * 0.02f), gy2 = (int)(ih * 0.02f);
        shadowCss(mx + 10 - gx2, (int)hy - gy2, mw - 20 + 2 * gx2, ih + 2 * gy2, mw - 20, ih, 10, 28, (int)(77 * me));
        rr(mx + 10 - gx2, (int)hy - gy2, mw - 20 + 2 * gx2, ih + 2 * gy2, 12, {255, 255, 255, 255}, ma);
        for (int i = 0; i < 5; i++) {
          int iy = my + 10 + i * (ih + igap); bool f2 = v.sortSel == i;
          SDL_Color tc = f2 ? SDL_Color{17, 17, 17, 255} : TH.fg; int tx = mx + 10 + (i == s.sort ? 20 : 44);
          if (i == s.sort) icon(icons::Check, mx + 10 + 20 + 7, iy + ih / 2, 20, tc, ma);
          drawText(F(21, i == s.sort ? 2 : 1), SORT_NAMES[i], tx + (i == s.sort ? 22 : 0) + (int)((1 - me) * 10), iy + ih / 2 + 8, tc, mw - 90, 0, ma);
          int ii = i; if (v.sortOpen) addHit(mx + 10, iy, mw - 20, ih, [&v, ii] { v.sortSel = ii; });
        }
      }
    }
  }
  if (!status.empty()) drawText(F(24, 0), status, 500, 1040, SDL_Color{250, 36, 60, 255}, W - 560);
}

static void btn(int x, int y, int w, int h, const std::string& label, icons::Id ic, bool foc) {
  float fa = anim("btn" + label + std::to_string(animCtx), foc);
  int gx = (int)(w * 0.035f * fa + 0.5f), gy = (int)(h * 0.035f * fa + 0.5f);
  rr(x, y, w, h, 16, TH.btn, (int)((darkTheme ? 70 : 60) * (1 - fa)));
  if (fa > 0.01f) { shadowCss(x - gx, y - gy, w + 2 * gx, h + 2 * gy, (int)(w * 1.07f), (int)(h * 1.07f), 10, 28, (int)(77 * fa)); rr(x - gx, y - gy, w + 2 * gx, h + 2 * gy, 16, TH.focus, (int)(255 * fa)); }
  SDL_Color c = fa > 0.5f ? TH.focusText : TH.fg;
  int tw = textW(F(26, 1), label); int total = 26 + 14 + tw; int sx = x + (w - total) / 2;
  icon(ic, sx + 13, y + h / 2, 26, c); drawText(F(26, 1), label, sx + 40, y + h / 2 + 9, c);
}

static void drawPage(Page& p, float dt, size_t pi) {
  animCtx = 5000 + (int)(pi == (size_t)-1 ? 99 : pi + 1);
  if (p.kind == 'r') {   // artist: round cover + name + Shuffle + bio, then Top songs and Albums (oldest first)
    const int cols = 6; int nb = (int)p.bioLines.size(), shown = p.bioOpen ? nb : std::min(3, nb);
    int infoH = 192 + (nb ? 22 + shown * 26 : 0), heroH = std::max(300, infoH), heroTop = 150;
    int sy = (int)p.scroll; int nTop = (int)p.songs.size();
    int topHead = heroTop + heroH + 44 + 26, rowsTop = topHead + 24, albHead = (nTop ? rowsTop + nTop * 96 : heroTop + heroH) + 44 + 26, albTop = albHead + 28;
    float want = 0; { int f = p.focus, fy = 0; if (f >= 1000) fy = albTop + ((f - 1000) / cols) * 359; else if (f >= 100) fy = rowsTop + (f - 100) * 96; if (fy > 450) want = (float)(fy - 300); }
    p.scroll += (want - p.scroll) * std::min(1.0f, dt * 12);
    SDL_Rect clip{0, 100, W, H - 100}; SDL_RenderSetClipRect(R, &clip);
    int ay = heroTop + (heroH - 300) / 2 - sy, it = heroTop + (heroH - infoH) / 2 - sy;
    drawCover(p.card.cover, 68, ay, 300, 300, 400, true);
    drawText(F(46, 2), p.card.title, 408, it + 42, TH.fg, 1400);
    drawText(F(20, 0), p.card.sub, 408, it + 78, TH.fg2);
    if (p.loaded && !p.cards.empty()) {
      btn(408, it + 111, 191, 67, "Shuffle", icons::Shuffle, !inNav && p.focus == 0);
      addHit(408, it + 111, 191, 67, [pi] { if (pi < pages.size()) { pages[pi].focus = 0; inNav = false; } });
    }
    if (nb) {
      int bx = 408 - 18, by = it + 192 - 11 + 14 - 14, bw = 1040 + 36, bh = 22 + shown * 26;
      bool bf = !inNav && p.focus == 1; float fa = anim("bio" + std::to_string(animCtx), bf);
      int gx = (int)(bw * 0.01f * fa), gy = (int)(bh * 0.02f * fa);
      if (fa > 0.01f) { shadowCss(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, bw, bh, 10, 28, (int)(71 * fa)); rr(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, 14, {255, 255, 255, 255}, (int)(255 * fa)); }
      for (int i = 0; i < shown; i++) drawText(F(18, 0), p.bioLines[i], 408, by + 11 + 19 + i * 26, fa > 0.5f ? SDL_Color{17, 17, 17, 255} : TH.fg2, 1040);
      addHit(bx, by, bw, bh, [pi] { if (pi < pages.size()) { pages[pi].focus = 1; inNav = false; } });
    }
    if (nTop) {
      drawText(F(26, 2), "Top songs", 68, topHead - sy, TH.fg);
      animCtx = 6000 + (int)pi;
      for (int i = 0; i < nTop; i++) {
        int y = rowsTop + i * 96 - sy; if (y > H || y + 96 < 100) continue;
        bool foc = !inNav && p.focus == 100 + i; bool pn = player.cur() && player.cur()->id == p.songs[i].id;
        drawSongRow(p.songs[i], 68, y, 1784, 92, foc, p.col, true, -1, pn);
        int ii = i; addHit(68, y, 1784, 92, [pi, ii] { if (pi < pages.size()) { pages[pi].focus = 100 + ii; pages[pi].col = 0; inNav = false; } });
      }
      animCtx = 5000 + (int)pi + 1;
    }
    drawText(F(26, 2), "Albums", 68, albHead - sy, TH.fg);
    for (int i = 0; i < (int)p.cards.size(); i++) {
      int x = 68 + (i % cols) * 276, y = albTop + (i / cols) * 359 - sy;
      if (y > H || y + 359 < 100) continue;
      bool foc = !inNav && p.focus == 1000 + i;
      cardAt(p.cards[i], x, y, 250, animC(p.cards[i], foc), 22);
      int ii = i; addHit(x, y, 250, 250, [pi, ii] { if (pi < pages.size()) { pages[pi].focus = 1000 + ii; inNav = false; } });
    }
    if (!p.loaded) drawText(F(26, 0), "Loading\xE2\x80\xA6", 408, it + 130, TH.fg3);
    else if (p.cards.empty()) drawText(F(24, 0), "No albums found for this artist.", 68, albTop, TH.fg2);
    SDL_RenderSetClipRect(R, nullptr);
    return;
  }
  // album or playlist
  drawCover(p.card.cover, 68, 154, 615, 615, 640, false, 10);
  int rowH = 95, top0 = 590;
  float want = 0; (void)top0;
  int sy = (int)p.scroll;
  SDL_Rect clip{700, 110, W - 700, H - 110}; SDL_RenderSetClipRect(R, &clip);
  int x = 758, base = 192 - sy;
  for (size_t i = 0; i < p.titleLines.size(); i++) { drawText(F(52, 2), p.titleLines[i], x, base, TH.fg, 1020); if (i + 1 < p.titleLines.size()) base += 58; }
  if (p.kind == 'a') {   // .alb .by: 1.7rem semibold, with a chevron when it links to the artist
    base += 62;
    bool link = !p.artistId.empty(); bool foc = link && !inNav && p.focus == -1; float fa = anim("albby" + std::to_string(animCtx), foc);
    int tw = textW(F(34, 2), p.card.sub), pw2 = tw + (link ? 14 + 26 : 0) + 28, ph2 = 52, bx2 = x - 14, by2 = base - 36;
    int gx = (int)(pw2 * 0.02f * fa), gy = (int)(ph2 * 0.04f * fa);
    if (fa > 0.01f) { shadowCss(bx2 - gx, by2 - gy, pw2 + 2 * gx, ph2 + 2 * gy, pw2, ph2, 10, 28, (int)(77 * fa)); rr(bx2 - gx, by2 - gy, pw2 + 2 * gx, ph2 + 2 * gy, 14, {255, 255, 255, 255}, (int)(255 * fa)); }
    SDL_Color tc = fa > 0.5f ? SDL_Color{17, 17, 17, 255} : TH.fg2;
    drawText(F(34, 2), p.card.sub, x, base, tc, 940);
    if (link) { icon(icons::ChevRight, x + tw + 4 + 13, base - 10, 26, tc, (int)(178 + 0 * fa)); addHit(bx2, by2, pw2, ph2, [pi] { if (pi < pages.size() && !pages[pi].artistId.empty()) { pages[pi].focus = -1; inNav = false; } }); }
  } else base += 20;
  int metaY = base + 48;
  if (p.kind == 'p') { drawText(F(30, 1), std::to_string(p.songs.size()) + " songs", x, metaY, TH.fg2); metaY += 40; }
  if (!p.meta.empty()) { drawText(F(25, 0), p.meta, x, metaY, TH.fg2); metaY += 40; }
  if (p.loaded) { int mins = std::max(1, (p.dur + 30) / 60); drawText(F(25, 0), std::to_string(p.songs.size()) + (p.songs.size() == 1 ? " song, " : " songs, ") + std::to_string(mins) + " minutes", x, metaY, TH.fg2); metaY += 40; }
  else { drawText(F(25, 0), "Loading\xE2\x80\xA6", x, metaY, TH.fg2); metaY += 40; }
  int by = metaY - 7;
  btn(758, by, 158, 67, "Play", icons::Play, !inNav && p.focus == 0);
  btn(939, by, 191, 67, "Shuffle", icons::Shuffle, !inNav && p.focus == 1);
  addHit(758, by, 158, 67, [pi] { if (pi < pages.size()) { pages[pi].focus = 0; inNav = false; } }); addHit(939, by, 191, 67, [pi] { if (pi < pages.size()) { pages[pi].focus = 1; inNav = false; } });
  int listTop = by + 90;
  if (p.focus >= 2) { int need = listTop + (p.focus - 2 + 1) * rowH + sy - 1000; want = std::max(0, need); }
  p.scroll += (want - p.scroll) * std::min(1.0f, dt * 12);
  for (int i = 0; i < (int)p.songs.size(); i++) {
    int ry = listTop + i * rowH; if (ry > H || ry + rowH < 100) continue;
    bool foc = !inNav && p.focus == 2 + i;
    bool pn = player.cur() && player.cur()->id == p.songs[i].id;
    drawSongRow(p.songs[i], 745, ry, 1098, 94, foc, p.col, p.kind == 'p', p.kind == 'a' ? (p.songs[i].track ? p.songs[i].track : i + 1) : -1, pn);
    int ii = i; addHit(745, ry, 1098, 94, [pi, ii] { if (pi < pages.size()) { pages[pi].focus = 2 + ii; pages[pi].col = 0; inNav = false; } });
  }
  SDL_RenderSetClipRect(R, nullptr);
}

// ---------------------------------------------------------------- Favorites (one scrolling page: songs, albums, artists)

struct FavData { std::vector<Song> songs; std::vector<Card> albums, artists; bool loaded = false, loading = false; };
static FavData favd; static int favSec = 0, favIdx = 0, favCol = 0; static float favScroll = 0;
// sections: 0 buttons (Play, Shuffle), 1 songs, 2 albums, 3 artists
static int favCount(int sec) { switch (sec) { case 0: return favd.songs.empty() ? 0 : 2; case 1: return (int)favd.songs.size(); case 2: return (int)favd.albums.size(); default: return (int)favd.artists.size(); } }
static const int FAV_COLS = 6;
static void loadFav() {
  if (favd.loading) return;
  favd.loading = true;
  pool.push([] {
    std::string err; J r = apiCall("getStarred2", "", &err);
    FavData d; d.loaded = true;
    if (err.empty()) {
      for (auto* x : r["starred2"]["song"].list()) if (x->t == J::Obj) { Song sg = songOf(*x); sg.starred = true; d.songs.push_back(sg); }
      for (auto* x : r["starred2"]["album"].list()) if (x->t == J::Obj) d.albums.push_back(cardAlbum(*x));
      for (auto* x : r["starred2"]["artist"].list()) if (x->t == J::Obj) d.artists.push_back(cardArtist(*x));
    }
    postMain([d, err]() mutable {
      d.loading = false; if (!err.empty()) status = err;
      favd = d; favSec = favd.songs.empty() ? (favd.albums.empty() ? 3 : 2) : 1; favIdx = 0; favCol = 0;
      if (favd.songs.empty() && favd.albums.empty() && favd.artists.empty()) favSec = 0;
    });
  });
}
struct FavLayout { int btnY, songsTop, albHead, albTop, artHead, artTop, bottom; };
static FavLayout favLayout() {
  FavLayout L{}; int S = (int)favd.songs.size(), A = (int)favd.albums.size(), B = (int)favd.artists.size();
  int y = 270;
  L.btnY = 236;
  if (S) { L.songsTop = 300; y = L.songsTop + S * 96 + 40; }
  if (A) { L.albHead = y + 30; L.albTop = L.albHead + 34; y = L.albTop + ((A + FAV_COLS - 1) / FAV_COLS) * 359 + 20; }
  if (B) { L.artHead = y + 30; L.artTop = L.artHead + 34; y = L.artTop + ((B + FAV_COLS - 1) / FAV_COLS) * 359; }
  L.bottom = y; return L;
}
static void drawFav(float dt) {
  animCtx = 3000;
  FavLayout L = favLayout();
  int S = (int)favd.songs.size(), A = (int)favd.albums.size(), B = (int)favd.artists.size();
  // scroll so that the focused item is comfortably on screen
  int fy = 0;
  switch (favSec) { case 0: fy = L.btnY; break; case 1: fy = L.songsTop + favIdx * 96; break; case 2: fy = L.albTop + (favIdx / FAV_COLS) * 359; break; default: fy = L.artTop + (favIdx / FAV_COLS) * 359; }
  float want = (favSec == 0 || fy < 420) ? 0 : fy - 300;
  favScroll += (want - favScroll) * std::min(1.0f, dt * 12); int sy = (int)favScroll;
  SDL_Rect clip{0, 100, W, H - 100}; SDL_RenderSetClipRect(R, &clip);
  drawText(F(56, 2), "Favorites", 68, 188 - sy, TH.fg);
  if (!favd.loaded) drawText(F(26, 0), "Loading\xE2\x80\xA6", 68, 270, TH.fg3);
  else if (!S && !A && !B) { drawText(F(34, 1), "No favorites yet", 68, 290, TH.fg); drawText(F(26, 0), "Press the heart next to a song to keep it here.", 68, 336, TH.fg2); }
  if (S) {
    drawText(F(30, 2), "Songs", 68, 270 - sy, TH.fg);
    int bx = W - 68 - 186 - 18 - 150;   // actions sit on the right, level with the "Songs" heading
    btn(bx, L.btnY - sy - 14, 150, 56, "Play", icons::Play, !inNav && favSec == 0 && favIdx == 0);
    btn(bx + 168, L.btnY - sy - 14, 186, 56, "Shuffle", icons::Shuffle, !inNav && favSec == 0 && favIdx == 1);
    addHit(bx, L.btnY - sy - 14, 150, 56, [] { favSec = 0; favIdx = 0; inNav = false; });
    addHit(bx + 168, L.btnY - sy - 14, 186, 56, [] { favSec = 0; favIdx = 1; inNav = false; });
    for (int i = 0; i < S; i++) {
      int y = L.songsTop + i * 96 - sy; if (y > H || y + 96 < 100) continue;
      bool foc = !inNav && favSec == 1 && favIdx == i;
      bool pn = player.cur() && player.cur()->id == favd.songs[i].id;
      drawSongRow(favd.songs[i], 68, y, 1784, 92, foc, favCol, true, -1, pn);
      int ii = i; addHit(68, y, 1784, 92, [ii] { favSec = 1; favIdx = ii; favCol = 0; inNav = false; });
    }
  }
  auto grid = [&](std::vector<Card>& items, int top, int head, const char* title, int sec) {
    drawText(F(30, 2), title, 68, head - sy, TH.fg);
    animCtx = 3000 + sec;
    for (int i = 0; i < (int)items.size(); i++) {
      int x = 68 + (i % FAV_COLS) * 276, y = top + (i / FAV_COLS) * 359 - sy;
      if (y > H || y + 359 < 100) continue;
      bool foc = !inNav && favSec == sec && favIdx == i;
      cardAt(items[i], x, y, 250, animC(items[i], foc), 22);
      int ii = i; addHit(x, y, 250, 250, [ii, sec] { favSec = sec; favIdx = ii; inNav = false; });
    }
  };
  if (A) grid(favd.albums, L.albTop, L.albHead + 12, "Albums", 2);
  if (B) grid(favd.artists, L.artTop, L.artHead + 12, "Artists", 3);
  SDL_RenderSetClipRect(R, nullptr);
}
static void favCmd(Cmd c) {
  int n = favCount(favSec);
  if (n == 0 && favSec != 0) { if (c == Cmd::Up || c == Cmd::Back) inNav = true; return; }
  if (favSec == 0 && favCount(0) == 0) { if (c == Cmd::Up || c == Cmd::Back) inNav = true; return; }
  auto prevSec = [&](int sec) { for (int k = sec - 1; k >= 0; k--) if (favCount(k)) return k; return -1; };
  auto nextSec = [&](int sec) { for (int k = sec + 1; k <= 3; k++) if (favCount(k)) return k; return -1; };
  auto lastRowIdx = [&](int sec, int col) { int m = favCount(sec); int last = (m - 1) / FAV_COLS; int i = last * FAV_COLS + col; return std::min(i, m - 1); };
  bool grid = favSec >= 2;
  switch (c) {
    case Cmd::Left: if (favSec == 0) { if (favIdx > 0) favIdx--; } else if (favSec == 1) { if (favCol > 0) favCol--; } else if (favIdx % FAV_COLS) favIdx--; break;
    case Cmd::Right: if (favSec == 0) { if (favIdx < 1) favIdx++; } else if (favSec == 1) { if (favCol < 2) favCol++; } else if (favIdx % FAV_COLS < FAV_COLS - 1 && favIdx + 1 < n) favIdx++; break;
    case Cmd::Up: {
      favCol = 0;
      if (favSec == 1 && favIdx > 0) { favIdx--; break; }
      if (grid && favIdx >= FAV_COLS) { favIdx -= FAV_COLS; break; }
      int ps = prevSec(favSec);
      if (ps < 0) { inNav = true; break; }
      int col = grid ? favIdx % FAV_COLS : 0;
      favSec = ps; favIdx = ps == 1 ? favCount(1) - 1 : (ps >= 2 ? lastRowIdx(ps, col) : 0);
      break;
    }
    case Cmd::Down: {
      favCol = 0;
      if (favSec == 0) { if (favCount(1)) { favSec = 1; favIdx = 0; } else { int ns = nextSec(0); if (ns > 0) { favSec = ns; favIdx = 0; } } break; }
      if (favSec == 1) { if (favIdx + 1 < n) { favIdx++; break; } int ns = nextSec(1); if (ns > 0) { favSec = ns; favIdx = 0; } break; }
      if (favIdx + FAV_COLS < n) { favIdx += FAV_COLS; break; }
      if ((n - 1) / FAV_COLS > favIdx / FAV_COLS) { favIdx = n - 1; break; }
      { int ns = nextSec(favSec); if (ns > 0) { int col = favIdx % FAV_COLS; favSec = ns; favIdx = std::min(col, favCount(ns) - 1); } }
      break;
    }
    case Cmd::Ok:
      if (favSec == 0) { if (!favd.songs.empty()) player.play(favd.songs, favIdx ? (int)(player.rng() % favd.songs.size()) : 0, favIdx == 1); }
      else if (favSec == 1) { if (favCol == 2) addToQueue(favd.songs[favIdx]); else if (favCol == 1) starSong(favd.songs[favIdx]); else player.play(std::vector<Song>(favd.songs.begin() + favIdx, favd.songs.end()), 0); }
      else openCard(favSec == 2 ? favd.albums[favIdx] : favd.artists[favIdx]);
      break;
    case Cmd::Back: inNav = true; break;
    default: break;
  }
}

static int npCol2 = 0;
static int npRow = 1, npCol = 2;
// one of the player's buttons: a soft white square when focused, or a light key when switched on (Shuffle, Repeat, Lyrics, Up next)
static SDL_Color npAcc{235, 240, 242, 255}, npInk{30, 38, 42, 255};
// soft = like / lyrics / Up next: a 7% white key at rest; switched on it is the light key at 30% and becomes solid (dark icon) when focused
static void npButton(const std::string& key, icons::Id id, int cx, int cy, int box, int iconSz, bool focused, bool key_, bool on, SDL_Color ic, int iconAlpha, int soft = 0) {   // soft: 1 = like (40% icon), 2 = lyrics / Up next (tinted from the cover)
  float fa = anim("npk" + key, focused);
  if (soft == 1) {   // like: icon at 40%, a light key at 40% (60% focused) when on, dark icon when focused
    float onA = anim("npon" + key, on);
    if (onA > 0.01f) rr(cx - box / 2, cy - box / 2, box, box, 10, {180, 187, 189, 255}, (int)(255 * (0.40f + 0.20f * fa) * onA));
    if (onA > 0.5f || fa > 0.5f) { ic = {42, 50, 53, 255}; iconAlpha = 255; } else iconAlpha = iconAlpha * 40 / 100;
    icon(id, cx, cy, iconSz, ic, iconAlpha); return;
  }
  if (soft == 2) {   // like the reference player: off = a tinted icon, no background; on = a solid pale key from the cover's colour with a dark icon
    float onA = anim("npon" + key, on);
    bool white = ic.r == 255 && ic.g == 255 && ic.b == 255;
    // on: the cover's colour, brightened and less transparent than the focus highlight (a bit brighter again while focused), with a dark icon
    if (onA > 0.01f) { auto mix = [](int a, float m) { return (Uint8)(a + (255 - a) * m); }; float m = 0.25f + 0.10f * fa;
      rr(cx - box / 2, cy - box / 2, box, box, 12, {mix(npAcc.r, m), mix(npAcc.g, m), mix(npAcc.b, m), 255}, (int)(255 * (0.68f + 0.24f * fa) * onA)); }
    if (onA > 0.5f || fa > 0.5f) { ic = npInk; iconAlpha = 255; } else { if (white) ic = npAcc; iconAlpha = 235; }   // dark icon when active or focused
    icon(id, cx, cy, iconSz, ic, iconAlpha); return;
  }
  if (key_ && on) {
    rr(cx - box / 2, cy - box / 2, box, box, 10, {180, 187, 189, 255}, 255);
    ic = {42, 50, 53, 255}; iconAlpha = 255;
  }
  icon(id, cx, cy, iconSz, ic, iconAlpha);
}
static Tween qT = mkTween(.2f, .8f, .2f, 1), lT = mkTween(.22f, .8f, .24f, 1), lyT = mkTween(.2f, .8f, .2f, 1);
static int npMode = 0;         // 0 player, 1 Up next unfolded, 2 lyrics
static int npQ = 0; static float qScroll = 0, qTarget = 0;
static const int QH = 97, QLIST = 388, QHEAD = 63, QTOTAL = 451;
static void qEnsure() {
  int n = (int)player.queue.size();
  if (npQ * QH < qTarget) qTarget = (float)(npQ * QH); else if ((npQ + 1) * QH > qTarget + QLIST) qTarget = (float)((npQ + 1) * QH - QLIST);
  qTarget = std::max(0.f, std::min(qTarget, (float)std::max(0, n * QH - QLIST)));
}
static void lyAsk(const std::string& id, const std::string& artist, const std::string& title);
static void setMode(int m) {
  if (m == npMode) return;
  npMode = m; float n = nowSec();
  qT.go(m == 1 ? 1.f : 0.f, n, .45f); lT.go(m == 2 ? 1.f : 0.f, n, .75f);
  if (m == 2) lyT.go(1, n, .65f, .25f); else lyT.go(0, n, .3f);
  if (m != 1 && (npRow == 5 || npRow == 6)) { npRow = 2; npCol2 = 2; }
  if (m == 1) {
    npRow = 6; npQ = std::max(0, player.idx);
    int cnt = (int)player.queue.size(); qTarget = (float)std::max(0, std::min((npQ - 1) * QH, std::max(0, cnt * QH - QLIST))); qScroll = qTarget;
  }
  if (m == 2) { const Song* s = player.cur(); if (s) lyAsk(s->id, s->artist, s->title); }
}
static void resetNpModes() { npMode = 0; qT = mkTween(.2f, .8f, .2f, 1); lT = mkTween(.22f, .8f, .24f, 1); lyT = mkTween(.2f, .8f, .2f, 1); }

// ---- lyrics (OpenSubsonic getLyricsBySongId; falls back to plain getLyrics)
struct LyLine { double t; std::string text; };
struct Lyr { int state = 0; bool synced = false; double offset = 0; std::vector<LyLine> lines; };   // state: 1 loading, 2 ready, 3 none
static std::map<std::string, Lyr> lyrics;
static void lyAsk(const std::string& id, const std::string& artist, const std::string& title) {
  auto& L = lyrics[id]; if (L.state) return; L.state = 1;
  pool.push([id, artist, title] {
    Lyr out; out.state = 3; std::string err;
    J r = apiCall("getLyricsBySongId", "id=" + urlEnc(id), &err);
    if (err.empty()) {
      const J* pick = nullptr;
      for (auto* l : r["lyricsList"]["structuredLyrics"].list()) { if (!pick) pick = l; if ((*l)["synced"].b) { pick = l; break; } }
      if (pick) {
        out.synced = (*pick)["synced"].b; out.offset = (*pick)["offset"].num() / 1000.0;
        for (auto* ln : (*pick)["line"].list()) out.lines.push_back({(*ln)["start"].num() / 1000.0, (*ln)["value"].str()});
      }
    } else {
      std::string e2; J r2 = apiCall("getLyrics", "artist=" + urlEnc(artist) + "&title=" + urlEnc(title), &e2);
      std::string v = r2["lyrics"]["value"].str();
      if (e2.empty() && !v.empty()) { std::istringstream ss(v); std::string ln; while (std::getline(ss, ln)) { if (!ln.empty() && ln.back() == '\r') ln.pop_back(); out.lines.push_back({0, ln}); } }
    }
    if (out.synced && out.lines.size() > 2) { bool z = true; for (auto& l : out.lines) if (l.t != 0) z = false; if (z) out.synced = false; }   // "synced" with every line at 0 is plain text
    if (!out.lines.empty()) out.state = 2;
    postMain([id, out] { lyrics[id] = out; });
  });
}
struct LyRow { int kind; int i; std::vector<std::string> wrap; float y, h; double s, e; };   // kind 0 line, 1 dots, 2 hidden; i = line index, -1 intro
struct LyView { std::string id; std::vector<LyRow> rows; float total = 0, scroll = 0; std::vector<float> on, past; std::vector<std::array<float, 3>> dl; };
static LyView lyv;
static const int LY_X = 817, LY_Y = 223, LY_W = 1045, LY_H = 656, LY_LH = 48;
static void lyBuild(const Song& s, const Lyr& L) {
  lyv = LyView(); lyv.id = s.id; float y = LY_H * 0.4f; Font* f = F(37, 2); double total = s.duration;
  auto add = [&](LyRow r) { r.y = y; y += r.h; lyv.rows.push_back(std::move(r)); };
  if (L.synced && !L.lines.empty() && L.lines[0].t - L.offset >= 3 && !L.lines[0].text.empty()) add({1, -1, {}, 0, 72, 0, L.lines[0].t - L.offset});
  for (size_t i = 0; i < L.lines.size(); i++) {
    double st = L.lines[i].t - L.offset, ge = i + 1 < L.lines.size() ? L.lines[i + 1].t - L.offset : total;
    bool empty = L.lines[i].text.find_first_not_of(" \t") == std::string::npos;
    if (L.synced && empty && ge - st >= 3) add({1, (int)i, {}, 0, 72, st, ge});
    else if (L.synced && empty) add({2, (int)i, {}, 0, 0, 0, 0});
    else { auto w = wrapText(f, L.lines[i].text, LY_W - 60, 6); if (w.empty()) w.push_back(""); float h = (float)w.size() * LY_LH + 17; add({0, (int)i, w, 0, h, 0, 0}); }
  }
  lyv.total = y + LY_H * 0.4f; lyv.on.assign(lyv.rows.size(), 0.f); lyv.past.assign(lyv.rows.size(), 0.f); lyv.dl.assign(lyv.rows.size(), {0.f, 0.f, 0.f});
}
static void drawTextScaled(Font* f, const std::string& s, int x, int base, SDL_Color c, int alpha, float sc, float pivotY) {
  Tex t = text(f, s, c, 0); if (!t.t) return;
  float top0 = (float)base - fTop(f), y0 = pivotY + (top0 - pivotY) * sc;
  SDL_Rect d{x, (int)y0, (int)(t.w * sc), (int)(t.h * sc)};
  SDL_SetTextureAlphaMod(t.t, std::max(0, std::min(255, alpha))); SDL_RenderCopy(R, t.t, nullptr, &d);
}
static void dotAA(float cx, float cy, float d, int a) {   // an anti-aliased disc at a fractional size and position, so a breathing dot moves smoothly
  static SDL_Texture* t = nullptr;
  if (!t) {
    const int N = 96; SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, N, N, 32, SDL_PIXELFORMAT_ARGB8888);
    for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) { float dd = hypotf(x + .5f - N / 2.f, y + .5f - N / 2.f); float al = std::max(0.f, std::min(1.f, N / 2.f - dd + .5f)); ((Uint32*)((Uint8*)s->pixels + y * s->pitch))[x] = ((Uint32)(al * 255) << 24) | 0xffffff; }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1"); t = SDL_CreateTextureFromSurface(R, s); SDL_FreeSurface(s); SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
  }
  SDL_SetTextureAlphaMod(t, (Uint8)std::max(0, std::min(255, a)));
  SDL_FRect r{cx - d / 2, cy - d / 2, d, d}; SDL_RenderCopyF(R, t, nullptr, &r);
}
static void drawLyrics(float dt, float alpha) {
  const Song* s = player.cur(); if (!s || alpha <= 0.01f) return;
  SDL_Color white{255, 255, 255, 255}; Font* f = F(37, 2);
  auto it = lyrics.find(s->id);
  if (it == lyrics.end() || it->second.state == 0) { lyAsk(s->id, s->artist, s->title); it = lyrics.find(s->id); }
  Lyr& L = it->second;
  if (L.state == 1 || L.state == 3 || L.lines.empty()) { drawText(F(26, 0), L.state == 3 ? "No lyrics for this song." : "Looking for lyrics\xE2\x80\xA6", LY_X, LY_Y + 70, white, LY_W, 0, (int)(180 * alpha)); return; }
  if (lyv.id != s->id) lyBuild(*s, L);
  double t = player.elapsed(), tt = t + L.offset;
  int idx = -1;
  if (L.synced) { int lo = 0, hi = (int)L.lines.size() - 1; while (lo <= hi) { int m = (lo + hi) / 2; if (L.lines[m].t <= tt) { idx = m; lo = m + 1; } else hi = m - 1; } }
  // scroll: the current row is centred; plain lyrics drift down with the song
  float target = 0;
  if (!L.synced) { float d = s->duration > 0 ? (float)s->duration : 1; target = (float)std::min(1.0, t / d) * std::max(0.f, lyv.total - LY_H); }
  else {
    const LyRow* cr = nullptr;
    for (auto& r : lyv.rows) if (r.i == idx && r.kind != 2) cr = &r;
    if (!cr && idx < 0) for (auto& r : lyv.rows) if (r.kind == 1 && r.i == -1) cr = &r;
    if (!cr) for (auto& r : lyv.rows) if (r.kind == 0) { cr = &r; break; }
    if (cr) target = cr->y + cr->h / 2 - LY_H / 2.f;
  }
  float k = std::min(1.f, dt * 6.f); lyv.scroll += (target - lyv.scroll) * k;
  SDL_Rect clip{LY_X - 30, LY_Y, LY_W + 60, LY_H}; SDL_RenderSetClipRect(R, &clip);
  float ka = std::min(1.f, dt * 8.f);
  for (size_t ri = 0; ri < lyv.rows.size(); ri++) {
    LyRow& r = lyv.rows[ri]; if (r.kind == 2) continue;
    float on = (L.synced && r.i == idx) || (L.synced && r.i == -1 && idx < 0) ? 1.f : 0.f, past = (L.synced && r.i >= 0 && r.i < idx) ? 1.f : 0.f;
    lyv.on[ri] += (on - lyv.on[ri]) * ka; lyv.past[ri] += (past - lyv.past[ri]) * ka;
    float yy = LY_Y + r.y - lyv.scroll; if (yy > LY_Y + LY_H || yy + r.h < LY_Y) continue;
    float yc = yy + r.h / 2, tpos = (yc - LY_Y) / LY_H;
    float mask = std::min(1.f, std::max(0.f, tpos / 0.14f)) * std::min(1.f, std::max(0.f, (1 - tpos) / 0.14f));
    float o = lyv.on[ri], pa = lyv.past[ri];
    if (r.kind == 0) {
      float a = (0.38f + (0.26f - 0.38f) * pa); a = a + (1.f - a) * o; float sc = 1.f + 0.04f * o;
      for (size_t j = 0; j < r.wrap.size(); j++) {
        float top = yy + 8 + j * LY_LH; int base = (int)(top + (LY_LH - fHeight(f)) / 2.f + f->ascent / f->sc);
        drawTextScaled(f, r.wrap[j], LY_X, base, white, (int)(255 * a * mask * alpha), sc, yc);
      }
    } else {
      double p = r.e > r.s ? (t - r.s) / (r.e - r.s) : 1; float rowA = (0.35f + 0.65f * o) * mask * alpha;
      // like the original: a dot switches on when its third of the gap starts (opacity and size ease in over half a second), and the last lit dot breathes while the gap runs
      double now = SDL_GetTicks() / 1000.0;
      for (int d = 0; d < 3; d++) {
        float want = (p >= d / 3.0 - 1e-6 && p >= 0) ? 1.f : 0.f; float& lit = lyv.dl[ri][d];
        lit += (want > lit ? 1 : -1) * std::min(fabsf(want - lit), dt * 2.f);   // 0.5 s linear, as in the original
        if (fabsf(want - lit) < 0.01f) lit = want;
        float eo = lit * lit * (3 - 2 * lit);
        float da = 0.28f + 0.72f * lit, ds = 0.8f + 0.2f * eo;
        if (d == 2 && lit > 0.99f && p >= 0 && p < 1) ds *= 1.f + 0.18f * (0.5f - 0.5f * cosf((float)(now * 6.2831853 / 1.6)));
        float sz = 28.f * ds; dotAA(LY_X + 14 + d * 47, yc, sz, (int)(255 * da * rowA));
      }
    }
  }
  SDL_RenderSetClipRect(R, nullptr);
}

// Build the player's heavy pieces (big soft shadows, fonts, icons) one per frame while the app is idle, so opening Now Playing does not hitch.
static void prewarm() {
  static int step = 0; static bool done = false; if (done) return;
  switch (step++) {
    case 0: shGet(584, 584, 36); break;
    case 1: shGet(584, 584, 80); break;
    case 2: for (int px : {44, 32, 26, 22, 20, 24, 18}) { F(px, 0); F(px, 2); } F(37, 2); break;
    case 3: icons::get(R, icons::Prev, 69); icons::get(R, icons::Next, 69); icons::get(R, icons::Play, 84); icons::get(R, icons::Pause, 84); break;
    case 4: for (auto id : {icons::Shuffle, icons::Repeat, icons::Repeat1, icons::Heart, icons::HeartFill, icons::Quote, icons::List}) icons::get(R, id, 33); icons::get(R, icons::ChevDown, 34); break;
    default: done = true;
  }
}
static void drawNow(float dt) {
  const Song* s = player.cur();
  float now = nowSec(), q = qT.get(now), l = lT.get(now), lya = lyT.get(now);
  fillA(0, 0, W, H, {40, 40, 44, 255});
  Tex* c = s ? coverGet(s->cover, 641) : nullptr;
  static std::string lastBackId;   // while the new song's cover is still loading, keep the previous backdrop instead of black
  if (c && c->blur) lastBackId = s->cover; else if (!lastBackId.empty()) { Tex* o = coverGet(lastBackId, 641); if (o && o->blur) c = o; }
  if (c && c->hasAcc) { npAcc = c->acc; npInk = c->ink; } else { npAcc = {235, 240, 242, 255}; npInk = {30, 38, 42, 255}; }
  if (c && c->blur) { SDL_Rect d{0, 0, W, H}; SDL_RenderCopy(R, c->blur, nullptr, &d); }
  fillA(0, 0, W, H, {0, 0, 0, 255}, 70);
  SDL_Color white{255, 255, 255, 255};
  { float fa = anim("npback", npRow == -1);
    if (fa > 0.01f) rr(56 - 30, 56 - 30, 60, 60, 20, white, (int)(56 * fa));
    icon(icons::ChevDown, 56, 56, 34, white);
    addHit(16, 16, 80, 80, [] { npRow = -1; }); }
  if (!s) { drawText(F(36, 1), "Nothing is playing", W / 2, H / 2, white, 0, 1, 200); return; }
  if (s->radio) { if (npRow == 2) npRow = 1; if (npRow == 1 && npCol > 3) npCol = 3; }   // a station has no shuffle, repeat, heart or lyrics: the focus skips them
  auto mx = [&](float a, float b) { return a + (b - a) * l; };
  float sh = q * 238.5f;   // Up next unfolds in the middle of the column: the title moves up, the controls move down
  float metaX = mx(998, 817), tY = mx(396 - sh, 121), aY = mx(442 - sh, 167), alY = mx(479 - sh, 204), metaW = mx(760, 1045);
  float barY = mx(513 + sh, 906), barL = mx(1053, 158), barR = mx(1693, 1762), lblL = mx(998, 103), lblR = mx(1748, 1817);
  float ctlY = mx(616 + sh, 991), actY = mx(727 + sh, 991);
  // the cover grows to full size when music plays and shrinks a little when paused, with a small bounce
  bool running = player.playing && !player.paused;
  float sc = spr("npart", running ? 1.0f : 0.86f, 170, 15);
  float pf = std::max(0.f, std::min(1.f, (sc - 0.86f) / 0.14f));
  int aw = (int)(584 * sc), ax = (int)(mx(630, 465) - aw / 2), ay = (int)(mx(557, 474) - aw / 2);
  shadowCss(ax, ay, aw, aw, 584, 584, 14, 36, (int)(89 * (1 - pf)));
  shadowCss(ax, ay, aw, aw, 584, 584, 30, 80, (int)(127 * pf));
  drawCover(s->cover, ax, ay, aw, aw, 641, false, 16);
  drawText(F(44, 2), s->title, (int)metaX, (int)tY, white, (int)metaW);
  drawText(F(32, 0), s->artist, (int)metaX, (int)aY, white, (int)metaW, 0, 190);
  drawText(F(26, 0), s->album, (int)metaX, (int)alY, white, (int)metaW, 0, 140);
  double e = player.elapsed(); double d = s->duration > 0 ? s->duration : 1;
  if (s->radio) { float pulse = 0.5f + 0.5f * sinf(SDL_GetTicks() / 380.f); int cx0 = (int)lblL + 12, cy0 = (int)barY - 2;
    rr(cx0 - 8, cy0 - 8, 16, 16, 8, {255, 59, 48, 255}, (int)(70 + 185 * pulse));
    drawText(F(24, 2), "LIVE", cx0 + 24, cy0 + 8, white, 0, 0, 235); }
  else {
  drawText(F(22, 0), mmss(e), (int)lblL, (int)barY + 7, white, 0, 0, 180); drawText(F(22, 0), mmss(d), (int)lblR, (int)barY + 7, white, 0, 2, 180);
  int bx = (int)barL, bw = (int)(barR - barL), by = (int)barY - 7;
  float th = 12.f + 9.f * anim("npbarf", npRow == 0);   // swells smoothly, no spring
  int bh = std::max(4, (int)th); rr(bx, by + 7 - bh / 2, bw, bh, bh / 2, white, 64);
  static double shown = 0; static std::string shownId; if (shownId != s->id) { shownId = s->id; shown = e; }
  shown += (e - shown) * std::min(1.0, (double)gdt * 9.0); if (fabs(e - shown) < 0.02) shown = e;
  int fw = (int)(bw * std::min(1.0, shown / d)); if (fw > 0) rr(bx, by + 7 - bh / 2, std::max(fw, bh), bh, bh / 2, white, 255);
  addHit(bx, by - 14, bw, 40, [] { npRow = 0; });
  }
  SDL_Color dim{255, 255, 255, 255};
  struct B { icons::Id id; float nx; int box, sz; bool key, on; int a; };
  B bs[5] = {{s->radio ? icons::List : icons::Shuffle, 1028, 50, 33, true, s->radio ? npMode == 1 : player.shuffle, s->radio ? 255 : 166}, {icons::Prev, 1174, 97, 69, false, false, 255},
             {player.paused || !player.playing ? icons::Play : icons::Pause, 1347, 113, 84, false, false, 255},
             {icons::Next, 1521, 97, 69, false, false, 255}, {player.repeat == 2 ? icons::Repeat1 : icons::Repeat, 1669, 50, 33, true, player.repeat != 0, 166}};
  icons::Id ids[3] = {s->starred ? icons::HeartFill : icons::Heart, icons::Quote, icons::List};
  float nxs[3] = {1027, 1099, 1171}, lxs[3] = {1666, 1738, 1810};
  int cxs[5], axs[3];
  for (int i = 0; i < 5; i++) cxs[i] = (int)mx(bs[i].nx, 110 + (bs[i].nx - 1028) / 641.f * 580.f);
  for (int i = 0; i < 3; i++) axs[i] = (int)mx(nxs[i], lxs[i]);
  // one highlight that flows from button to button (like liquid), sized to the button it lands on
  {
    bool have = false; float tx = 0, ty = 0, tw_ = 0, th_ = 0; bool keyOn = false;
    if (npRow == 1 && npCol >= 0 && npCol < 5) { have = true; tx = (float)cxs[npCol]; ty = ctlY; tw_ = th_ = (float)bs[npCol].box; keyOn = bs[npCol].key && bs[npCol].on; }
    else if (npRow == 2 && npCol2 >= 0 && npCol2 < 3) { have = true; tx = (float)axs[npCol2]; ty = actY; tw_ = th_ = 50; keyOn = (npCol2 == 0 && s->starred) || (npCol2 == 1 && npMode == 2) || (npCol2 == 2 && npMode == 1); }
    // water-drop: the highlight on the button we left shrinks away while a new one swells on the button we land on
    static SDL_Color curC{255, 255, 255, 255}, prvC{255, 255, 255, 255}; static float cur[4] = {0, 0, 0, 0}, prv[4] = {0, 0, 0, 0}; static int curId = -2; static bool curShow = false, prvShow = false; static int curAl = 56, prvAl = 56; static float prog = 1;
    int id = have ? npRow * 10 + (npRow == 1 ? npCol : npCol2) : -1;
    bool show = have && !keyOn;
    if (id != curId) {
      for (int i = 0; i < 4; i++) prv[i] = cur[i];
      prvShow = curShow; prvAl = curAl; prvC = curC; curId = id; prog = 0;
    }
    curAl = (npRow == 2 || (s->radio && npRow == 1 && npCol == 0)) ? 102 : 56;   // like, lyrics and Up next: a 40% highlight
    if (have) { cur[0] = tx; cur[1] = ty; cur[2] = tw_; cur[3] = th_; }
    curShow = show; curC = npRow == 2 ? npAcc : SDL_Color{255, 255, 255, 255};   // like, lyrics and Up next: the highlight takes the cover's colour
    prog = std::min(1.f, prog + std::min(dt, 0.05f) / 0.30f);
    float e1 = 1.f - powf(1.f - prog, 3.f), e0 = 1.f - e1;
    auto drop = [&](float* r, float sc, int al, SDL_Color col) {
      float w = r[2] * sc, h = r[3] * sc; if (w < 2 || al <= 0) return;
      rr((int)(r[0] - w / 2), (int)(r[1] - h / 2), (int)w, (int)h, (int)(0.2f * std::min(w, h)), col, al);
    };
    if (prvShow && prog < 1.f) drop(prv, e0 * e0 * (3 - 2 * e0), prvAl, prvC);
    if (curShow) drop(cur, e1, curAl, curC);
  }
  for (int i = 0; i < 5; i++) {
    int x = cxs[i]; if (s->radio && i == 4) continue;
    if (s->radio && i == 0) npButton("r2", bs[i].id, x, (int)ctlY, bs[i].box, bs[i].sz, npRow == 1 && npCol == i, true, bs[i].on, dim, 255, 2);
    else npButton("c" + std::to_string(i), bs[i].id, x, (int)ctlY, bs[i].box, bs[i].sz, npRow == 1 && npCol == i, bs[i].key, bs[i].on, dim, bs[i].a);
    int ii = i; addHit(x - 48, (int)ctlY - 48, 96, 96, [ii] { npRow = 1; npCol = ii; });
  }
  for (int i = 0; i < 3; i++) {
    int x = axs[i]; if (s->radio) continue;
    bool on = (i == 0 && s->starred) || (i == 1 && npMode == 2) || (i == 2 && npMode == 1);   // liked = on, like lyrics and Up next
    npButton("r" + std::to_string(i), ids[i], x, (int)actY, 50, 33, npRow == 2 && npCol2 == i, true, on, (i == 0 && s->starred) ? SDL_Color{255, 84, 104, 255} : white, 255, 2);
    int ii = i; addHit(x - 36, (int)actY - 36, 72, 72, [ii] { npRow = 2; npCol2 = ii; });
  }
  if (player.loading) drawText(F(24, 0), "Loading\xE2\x80\xA6", (int)metaX, 790, white, 0, 0, 180);
  if (!player.error.empty()) drawText(F(24, 0), player.error, (int)metaX, 830, {255, 140, 150, 255}, 760);

  // Up next, unfolding between the title and the seek bar
  if (q > 0.005f && npMode != 2) {
    int n = (int)player.queue.size(); float qa = std::min(1.f, q * 3.3f);
    int top = (int)alY + 32, hh = (int)(QTOTAL * q), lx = 998, lw = 760;
    SDL_Rect clip{lx - 20, top, lw + 40, hh}; SDL_RenderSetClipRect(R, &clip);
    drawText(F(24, 2), "Up next", lx + 13, top + 34, white, 0, 0, (int)(255 * qa));
    { float fa = anim("npclear", npRow == 5); int cw = textW(F(22, 1), "Clear");
      if (fa > 0.01f) rr(lx + lw - cw - 40, top + 6, cw + 32, 42, 10, white, (int)(56 * fa * qa));
      drawText(F(22, 1), "Clear", lx + lw - 24, top + 35, white, 0, 2, (int)(204 * qa));
      addHit(lx + lw - cw - 40, top + 6, cw + 32, 42, [] { npRow = 5; }); }
    qScroll += (qTarget - qScroll) * std::min(1.f, dt * 14.f);
    int lt = top + QHEAD; SDL_Rect clip2{lx - 20, lt, lw + 40, std::max(0, std::min(QLIST, hh - QHEAD))}; SDL_RenderSetClipRect(R, &clip2);
    for (int i = 0; i < n; i++) {
      int y = lt + i * QH - (int)qScroll; if (y > lt + QLIST || y + QH < lt) continue;
      const Song& qs = player.queue[i]; bool cur = i == player.idx, past = i < player.idx;
      float fa = anim("nq" + std::to_string(i), npRow == 6 && npQ == i); int al = (int)(255 * qa * (past ? 0.5f : 1.f));
      if (fa > 0.01f) rr(lx + 3, y, lw - 6, QH, 10, white, (int)(51 * fa * qa));
      drawCover(qs.cover, lx + 20, y + (QH - 64) / 2, 64, 64, 120, false, 6);
      int tx = lx + 105, maxw = lw - 125 - 20;
      drawText(F(23, 1), qs.title, tx, y + 43, white, maxw, 0, al);
      if (cur) {   // the playing song: the waveform dances in the middle of its cover (dark on a light cover), softly shaded so it reads on any picture
        static float waveAmp = 0; waveAmp += ((player.playing && !player.paused ? 1.f : 0.f) - waveAmp) * std::min(1.f, dt * 6.f);
        Tex* ct = coverGet(qs.cover, 120, false); bool dark = ct && ct->lum > 0.6f;
        rr(lx + 20, y + (QH - 64) / 2, 64, 64, (int)(64 * coverRadius(120) + 0.5f), dark ? SDL_Color{255, 255, 255, 255} : SDL_Color{0, 0, 0, 255}, (int)(70 * qa));
        drawWave(lx + 52, y + QH / 2, waveAmp, dark, (int)(255 * qa));
      }
      drawText(F(20, 0), qs.artist, tx, y + 72, white, maxw, 0, (int)(153 * qa * (past ? 0.5f : 1.f)));
      int ii = i, vis0 = std::max(y, lt), vis1 = std::min(y + QH, lt + QLIST);
      if (vis1 > vis0) addHit(lx + 3, vis0, lw - 6, vis1 - vis0, [ii] { npRow = 6; npQ = ii; });
    }
    SDL_RenderSetClipRect(R, nullptr);
    if (n == 0) drawText(F(24, 0), "Nothing is queued.", lx + 13, lt + 50, white, 0, 0, (int)(180 * qa));
  }
  // lyrics fade and slide in from the right once the pieces have moved
  if (lya > 0.01f || npMode == 2) {
    SDL_Rect vp; SDL_RenderGetViewport(R, &vp);
    float dx = (1 - lya) * 52; SDL_Rect nv{vp.x + (int)dx, vp.y, vp.w, vp.h}; SDL_RenderSetViewport(R, &nv);
    drawLyrics(dt, lya);
    SDL_RenderSetViewport(R, &vp);
  }
}

// ---------------------------------------------------------------- input

static std::string lastKey;
static Cmd cmdOf(const SDL_Keysym& k) {
  lastKey = std::string(SDL_GetKeyName(k.sym)) + " (" + std::to_string((int)k.sym) + ")";
  if (k.scancode == SDL_SCANCODE_AC_BACK || (int)k.scancode == 482) return Cmd::Back;
  { int sc = (int)k.scancode; if (sc == 402 || sc == 480) return Cmd::Next; if (sc == 403 || sc == 481) return Cmd::Prev;   // CH+ / CH- on the TV remote (480 / 481 on the LG remote)
    if (sc == 486 || sc == 398 || sc == 424) return Cmd::Red; if (sc == 487 || sc == 399 || sc == 404 || sc == 425) return Cmd::PlayPause;
    if (sc == 488 || sc == 400 || sc == 405 || sc == 426) return Cmd::Prev; if (sc == 489 || sc == 401 || sc == 406 || sc == 427) return Cmd::Next;
    if (sc == 428 || sc == 813) return Cmd::Prev; if (sc == 814) return Cmd::Next; }   // channel down (CH+ is 427 above)
  switch (k.sym) {
    case SDLK_LEFT: return Cmd::Left; case SDLK_RIGHT: return Cmd::Right; case SDLK_UP: return Cmd::Up; case SDLK_DOWN: return Cmd::Down;
    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SELECT: return Cmd::Ok;
    case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_AC_BACK: case 461: return Cmd::Back;
    case SDLK_SPACE: case SDLK_AUDIOPLAY: case SDLK_MEDIASELECT: return Cmd::PlayPause;
    case SDLK_AUDIONEXT: case SDLK_AUDIOFASTFORWARD: case SDLK_PAGEUP: case 427: case 814: case 402: return Cmd::Next;   // the remote's CH+ / CH- act as next / previous
    case SDLK_AUDIOPREV: case SDLK_AUDIOREWIND: case SDLK_PAGEDOWN: case 428: case 813: case 403: return Cmd::Prev;
    default: break;
  }
  return Cmd::None;
}

static void searchCmd(Cmd c);
static int sRow = 0, kr = 1, kc = 0;
static void setTab(int t) {
  if (t == T_SEARCH) { tab = t; sRow = 0; kr = 1; kc = 0; return; }
  if (t == T_NOW) { npOpen = true; npRow = 1; npCol = 2; inNav = false; return; }
  tab = t;
  if (t == T_LIB) ensureSection(lib, lib.side);
  if (t == T_FAV) loadFav();
}

static Uint32 exitArmUntil = 0;
static void navCmd(Cmd c) {
  switch (c) {
    case Cmd::Left: if (navSel > 0) navSel--; break;
    case Cmd::Right: if (navSel < 5) navSel++; break;
    case Cmd::Down: case Cmd::Ok:
      if (navSel == 4) { pages.clear(); setTab(T_SEARCH); inNav = false; break; }
      if (c == Cmd::Ok && navSel >= 5) { settingsOpen = true; sRowS = 0; sColS = 0; break; }
      if (c == Cmd::Down && navSel >= 5) break;
      if (navSel == T_NOW) { setTab(T_NOW); break; }
      if (navSel < 4 && (c == Cmd::Ok || navSel != tab || !pages.empty())) { if (navSel != tab || c == Cmd::Ok) pages.clear(); setTab(navSel); }
      inNav = false;
      break;
    case Cmd::Back:
      if (!pages.empty()) popPage();
      else { quitOpen = true; quitSel = 0; }
      break;
    default: break;
  }
}

static void playFromPage(Page& p, bool shuf) { if (!p.songs.empty()) player.play(p.songs, shuf ? (int)(player.rng() % p.songs.size()) : 0, shuf); }

static bool artistBusy = false;
static void artistShuffle(std::vector<Card> albums) {
  if (artistBusy || albums.empty()) return;
  artistBusy = true; say("Shuffling\xE2\x80\xA6");
  pool.push([albums] {
    std::vector<Song> all;
    for (auto& a : albums) { std::string err; J r = apiCall("getAlbum", "id=" + urlEnc(a.id), &err); if (!err.empty()) continue; for (auto* sg : r["album"]["song"].list()) if (sg->t == J::Obj) all.push_back(songOf(*sg)); }
    postMain([all]() mutable { artistBusy = false; if (all.empty()) say("No songs found for this artist"); else player.play(all, (int)(player.rng() % all.size()), true); });
  });
}
static void pageCmd(Page& p, Cmd c) {
  if (p.kind == 'r') {
    const int cols = 6; int nA = (int)p.cards.size(), nT = (int)p.songs.size(); bool hasBio = !p.bioLines.empty(), hasShuf = nA > 0;
    int f = p.focus;
    auto firstBelowHero = [&]() { return nT ? 100 : (nA ? 1000 : f); };
    auto aboveTop = [&]() { return hasBio ? 1 : (hasShuf ? 0 : -2); };
    switch (c) {
      case Cmd::Up:
        if (f >= 1000) { int i = f - 1000; if (i >= cols) p.focus = f - cols; else p.focus = nT ? 100 + nT - 1 : aboveTop(); }
        else if (f >= 100) { p.focus = f > 100 ? f - 1 : aboveTop(); }
        else if (f == 1) p.focus = hasShuf ? 0 : -2; else p.focus = -2;
        if (p.focus == -2) { p.focus = f; inNav = true; }
        p.col = 0; break;
      case Cmd::Down:
        if (f == 0) p.focus = hasBio ? 1 : firstBelowHero(); else if (f == 1) p.focus = firstBelowHero();
        else if (f >= 100 && f < 1000) { if (f - 100 + 1 < nT) p.focus = f + 1; else if (nA) p.focus = 1000; }
        else if (f >= 1000 && f - 1000 + cols < nA) p.focus = f + cols;
        p.col = 0; break;
      case Cmd::Left: if (f >= 1000) { if ((f - 1000) % cols) p.focus--; } else if (f >= 100 && p.col > 0) p.col--; break;
      case Cmd::Right: if (f >= 1000) { if ((f - 1000) % cols < cols - 1 && f - 1000 + 1 < nA) p.focus++; } else if (f >= 100 && p.col < 2) p.col++; break;
      case Cmd::Ok:
        if (f == 0) artistShuffle(p.cards);
        else if (f == 1) p.bioOpen = !p.bioOpen;
        else if (f >= 1000) { if (f - 1000 < nA) openCard(p.cards[f - 1000]); }
        else if (f >= 100 && f - 100 < nT) { Song& sg = p.songs[f - 100]; if (p.col == 2) addToQueue(sg); else if (p.col == 1) starSong(sg); else player.play(p.songs, f - 100); }
        break;
      case Cmd::Back: popPage(); break;
      default: break;
    }
    return;
  }
  int n = (int)p.songs.size();
  switch (c) {
    case Cmd::Up: if (p.focus >= 3) p.focus--; else if (p.focus == 2) p.focus = 0; else if (p.focus >= 0 && p.kind == 'a' && !p.artistId.empty()) p.focus = -1; else inNav = true; p.col = 0; break;
    case Cmd::Down: if (p.focus == -1) p.focus = 0; else if (p.focus < 2 && n) p.focus = 2; else if (p.focus >= 2 && p.focus - 2 + 1 < n) p.focus++; p.col = 0; break;
    case Cmd::Left: if (p.focus == 1) p.focus = 0; else if (p.focus >= 2 && p.col > 0) p.col--; else if (p.focus >= 2) {} break;
    case Cmd::Right: if (p.focus == 0) p.focus = 1; else if (p.focus >= 2 && p.col < 2) p.col++; break;
    case Cmd::Ok:
      if (p.focus == -1) { Card ac{'r', p.artistId, p.card.sub, "", p.artistId}; openCard(ac); }
      else if (p.focus == 0) playFromPage(p, false);
      else if (p.focus == 1) playFromPage(p, true);
      else if (p.focus >= 2 && p.focus - 2 < n) { if (p.col == 2) addToQueue(p.songs[p.focus - 2]); else if (p.col == 1) starSong(p.songs[p.focus - 2]); else player.play(p.songs, p.focus - 2); }
      break;
    case Cmd::Back: popPage(); break;
    default: break;
  }
}

static void libCmd(LibView& v, Cmd c) {
  if (v.secs.empty()) { if (c == Cmd::Up) inNav = true; if (c == Cmd::Back) inNav = true; return; }
  Section& s = v.secs[v.side];
  int n = s.sf ? (int)s.sf->items.size() : (s.cf ? (int)s.cf->items.size() : 0);
  if (!v.grid) {
    switch (c) {
      case Cmd::Up: if (v.side > 0) { v.side--; v.sel = 0; v.scroll = 0; ensureSection(v, v.side); } else inNav = true; break;
      case Cmd::Down: if (v.side + 1 < (int)v.secs.size()) { v.side++; v.sel = 0; v.scroll = 0; ensureSection(v, v.side); } break;
      case Cmd::Right: case Cmd::Ok: if (n) { v.grid = true; v.col = 0; } break;
      case Cmd::Back: inNav = true; break;
      default: break;
    }
    return;
  }
  if (s.sf) {
    switch (c) {
      case Cmd::Up: if (v.sel > 0) v.sel--; else inNav = true; v.col = 0; break;
      case Cmd::Down: if (v.sel + 1 < n) v.sel++; v.col = 0; break;
      case Cmd::Left: if (v.col > 0) v.col--; else v.grid = false; break;
      case Cmd::Right: if (v.col < 2) v.col++; break;
      case Cmd::Ok: if (v.sel < n) { if (v.col == 2) addToQueue(s.sf->items[v.sel]); else if (v.col == 1) starSong(s.sf->items[v.sel]); else player.play(std::vector<Song>(s.sf->items.begin() + v.sel, s.sf->items.end()), 0); } break;
      case Cmd::Back: v.grid = false; break;
      default: break;
    }
    return;
  }
  auto sortApply = [&](int k) {
    v.sortOpen = false; if (k == s.sort) return; s.sort = k; s.cf = albumFeed(SORT_KEYS[k]); feedMore(s.cf); v.sel = 0; v.scroll = 0;
  };
  if (s.type == 'a' && !v.fav) {
    if (v.sortOpen) {
      switch (c) {
        case Cmd::Up: if (v.sortSel > 0) v.sortSel--; break;
        case Cmd::Down: if (v.sortSel < 4) v.sortSel++; break;
        case Cmd::Ok: sortApply(v.sortSel); break;
        case Cmd::Back: v.sortOpen = false; break;
        default: break;
      }
      return;
    }
    if (v.sortFocus) {
      switch (c) {
        case Cmd::Ok: v.sortOpen = true; v.sortSel = s.sort; break;
        case Cmd::Down: v.sortFocus = false; break;
        case Cmd::Up: v.sortFocus = false; inNav = true; break;
        case Cmd::Left: v.sortFocus = false; v.grid = false; break;
        case Cmd::Back: v.sortFocus = false; v.grid = false; break;
        default: break;
      }
      return;
    }
    if (c == Cmd::Up && v.sel < 5) { v.sortFocus = true; return; }
  }
  int cols = 5;
  if (s.type == 'r' && !v.fav && n) {
    Az az = azBuild(s.cf->items, cols); int sel = std::min(v.sel, n - 1);
    switch (c) {
      case Cmd::Left: if (az.col[sel] > 0) v.sel--; else v.grid = false; break;
      case Cmd::Right: if (sel + 1 < n && az.row[sel + 1] == az.row[sel]) v.sel++; break;
      case Cmd::Up: { int j = azMove(az, sel, -1); if (j >= 0) v.sel = j; else inNav = true; } break;
      case Cmd::Down: { int j = azMove(az, sel, 1); if (j >= 0) v.sel = j; } break;
      case Cmd::Ok: openCard(s.cf->items[sel]); break;
      case Cmd::Back: v.grid = false; break;
      default: break;
    }
    return;
  }
  switch (c) {
    case Cmd::Left: if (v.sel % cols) v.sel--; else v.grid = false; break;
    case Cmd::Right: if (v.sel % cols < cols - 1 && v.sel + 1 < n) v.sel++; break;
    case Cmd::Up: if (v.sel >= cols) v.sel -= cols; else inNav = true; break;
    case Cmd::Down: if (v.sel + cols < n) v.sel += cols; else if (v.sel / cols < (n - 1) / cols) v.sel = n - 1; break;
    case Cmd::Ok: if (v.sel < n) openCard(s.cf->items[v.sel]); break;
    case Cmd::Back: v.grid = false; break;
    default: break;
  }
}

static void listenCmd(Cmd c) {
  if (rows.empty()) { if (c == Cmd::Up || c == Cmd::Back) inNav = true; return; }
  auto& items = rows[lr].feed->items; int n = (int)items.size();
  switch (c) {
    case Cmd::Left: if (lc > 0) lc--; break;
    case Cmd::Right: if (lc + 1 < n) lc++; break;
    case Cmd::Up: if (lr > 0) { lr--; lc = std::min(lc, std::max(0, (int)rows[lr].feed->items.size() - 1)); } else inNav = true; break;
    case Cmd::Down: if (lr + 1 < (int)rows.size()) { lr++; lc = std::min(lc, std::max(0, (int)rows[lr].feed->items.size() - 1)); } break;
    case Cmd::Ok: if (lc < n) openCard(items[lc]); break;
    case Cmd::Back: inNav = true; break;
    default: break;
  }
}

static void nowCmd(Cmd c) {
  const Song* s = player.cur();
  if (!s && (c == Cmd::Ok || c == Cmd::Left || c == Cmd::Right)) c = Cmd::Back;
  int N = (int)player.queue.size();
  switch (c) {
    case Cmd::Back:
      if (npMode == 1) { setMode(0); if (s && s->radio) { npRow = 1; npCol = 0; } else { npRow = 2; npCol2 = 2; } } else if (npMode == 2) { setMode(0); npRow = 2; npCol2 = 1; } else npOpen = false;
      break;
    case Cmd::Up: case Cmd::Down: {
      if (!s) { npOpen = false; break; }
      int d = c == Cmd::Up ? -1 : 1;
      if (npRow == 6) {
        if (d < 0) { if (npQ > 0) { npQ--; qEnsure(); } else npRow = 5; }
        else { if (npQ + 1 < N) { npQ++; qEnsure(); } else npRow = 0; }
        break;
      }
      if (npMode == 1) {
        if (npRow == 5 && d > 0) { if (N) { npRow = 6; npQ = std::min(N - 1, (int)(qTarget / QH)); } else npRow = 0; break; }
        if (npRow == 0 && d < 0) { if (N) { npRow = 6; npQ = std::min(N - 1, (int)((qTarget + QLIST - 1) / QH)); } else npRow = 5; break; }
        if (npRow == 5 && d < 0) { npRow = -1; break; }
      }
      if (npMode == 2) {
        if (npRow == 2 && d < 0) { npRow = 0; break; }
        if (npRow == 0 && d > 0) { npRow = 1; npCol = 2; break; }
        if (npRow == 1 && d > 0) break;
      }
      int r = npRow + d; if (r > 2) r = 2; if (r < -1) r = -1; npRow = r;
      break;
    }
    case Cmd::Left:
      if (npRow == 0) player.seekBy(-setSkipB);
      else if (npRow == 1 && npCol > 0) npCol--;
      else if (npRow == 2 && npCol2 > 0) npCol2--;
      else if (npRow == 2 && npMode == 2) { npRow = 1; npCol = 4; }
      break;
    case Cmd::Right:
      if (npRow == 0) player.seekBy(setSkipF);
      else if (npRow == 1 && npCol < 4) npCol++;
      else if (npRow == 1 && npMode == 2) { npRow = 2; npCol2 = 0; }
      else if (npRow == 2 && npCol2 < 2) npCol2++;
      break;
    case Cmd::Ok:
      if (npRow == -1) { npOpen = false; }
      else if (npRow == 0) player.toggle();
      else if (npRow == 5) { player.clearQueue(); npQ = 0; qTarget = 0; npRow = N > 1 ? 6 : 5; }
      else if (npRow == 6) { if (npQ >= 0 && npQ < N) player.start(npQ); }
      else if (npRow == 1) {
        if (npCol == 0) { if (s && s->radio) setMode(npMode == 1 ? 0 : 1); else player.setShuffle(!player.shuffle); }
        else if (npCol == 1) player.prev(); else if (npCol == 2) player.toggle(); else if (npCol == 3) player.next();
        else player.repeat = (player.repeat + 1) % 3;
      } else if (npRow == 2 && s) {
        if (npCol2 == 0) { if (player.idx >= 0) starSong(player.queue[player.idx]); }
        else if (npCol2 == 1) setMode(npMode == 2 ? 0 : 2);
        else setMode(npMode == 1 ? 0 : 1);
      }
      break;
    default: break;
  }
}


// ---------------------------------------------------------------- saved state (recent searches, keyboard layout), kept next to the config
struct Recent { char kind = 'a'; std::string id, title, sub, cover; Song song; };
static std::vector<Recent> recents; static int skLayout = 0;   // 0 QWERTY, 1 alphabetical
static int themeMode = 0;   // 0 light, 1 dark, 2 auto (follow the system; computer version)
static std::string statePathUsed, savedTheme, savedLogin[3]; static bool savedLoginSet = false;
static std::vector<std::string> stateDirs() {
  std::vector<std::string> d;
  if (!cfgPathUsed.empty()) { size_t k = cfgPathUsed.find_last_of("/\\"); d.push_back(k == std::string::npos ? "." : cfgPathUsed.substr(0, k)); }
  d.push_back("/media/developer");
  if (char* pp = SDL_GetPrefPath("captechomar", "couchtunes")) { std::string x = pp; SDL_free(pp); while (!x.empty() && x.back() == '/') x.pop_back(); d.push_back(x); }
  if (const char* h = getenv("HOME")) d.push_back(h);
  if (const char* h = getenv("USERPROFILE")) d.push_back(h);
  d.push_back("/tmp");
  return d;
}
static std::string clean(std::string x) { for (auto& c : x) if (c == '\t' || c == '\n' || c == '\r') c = ' '; return x; }
// the folder for cached covers: next to the saved state, wherever that is writable; trimmed to about 120 MB when the app starts
static std::string coverDirPath() {
  static std::once_flag once; static std::string dir;
  std::call_once(once, [] {
    for (auto& d : stateDirs()) { std::string p = d + "/couchtunes-covers"; mkdir(p.c_str(), 0755); std::string t = p + "/.w"; FILE* f = fopen(t.c_str(), "wb"); if (f) { fclose(f); remove(t.c_str()); dir = p; break; } }
    if (dir.empty()) return;
    std::vector<std::pair<time_t, std::pair<std::string, off_t>>> fl; off_t total = 0;
    if (DIR* dd = opendir(dir.c_str())) { while (dirent* e = readdir(dd)) { std::string n = e->d_name; if (n.size() < 5 || n.substr(n.size() - 4) != ".img") continue; struct stat st; if (stat((dir + "/" + n).c_str(), &st) == 0) { fl.push_back({st.st_mtime, {dir + "/" + n, st.st_size}}); total += st.st_size; } } closedir(dd); }
    if (total > (150ll << 20)) { std::sort(fl.begin(), fl.end()); for (auto& f : fl) { if (total <= (100ll << 20)) break; remove(f.second.first.c_str()); total -= f.second.second; } }
  });
  return dir;
}
static bool stateOk = true;
static void stateSave() {
  std::string out = "layout\t" + std::to_string(skLayout) + "\n";
  out += std::string("set\ttheme\t") + (themeMode == 2 ? "auto" : darkTheme ? "dark" : "light") + "\nset\tquality\t" + std::to_string(setQuality) + "\nset\tskipb\t" + std::to_string(setSkipB) + "\nset\tskipf\t" + std::to_string(setSkipF) + "\n";
  if (savedLoginSet) out += "login\t" + clean(savedLogin[0]) + "\t" + clean(savedLogin[1]) + "\t" + clean(savedLogin[2]) + "\n";
  for (auto& r : recents) out += std::string("recent\t") + r.kind + "\t" + clean(r.id) + "\t" + clean(r.title) + "\t" + clean(r.sub) + "\t" + clean(r.cover) + "\t" + clean(r.song.artist) + "\t" + clean(r.song.album) + "\t" + clean(r.song.albumId) + "\t" + std::to_string(r.song.duration) + "\n";
  std::vector<std::string> tries; if (!statePathUsed.empty()) tries.push_back(statePathUsed);
  for (auto& d : stateDirs()) tries.push_back(d + "/couchtunes-native-state.txt");
  for (auto& p : tries) { FILE* f = fopen(p.c_str(), "wb"); if (!f) continue; fwrite(out.data(), 1, out.size(), f); fclose(f); chmod(p.c_str(), 0644); statePathUsed = p; stateOk = true; return; }
  stateOk = false;
}
static void stateLoad() {
  std::string t;
  for (auto& d : stateDirs()) { std::string p = d + "/couchtunes-native-state.txt"; if (readFile(p, t)) { statePathUsed = p; break; } }
  std::istringstream ss(t); std::string ln;
  while (std::getline(ss, ln)) {
    std::vector<std::string> f; size_t st = 0; while (true) { size_t k = ln.find('\t', st); f.push_back(ln.substr(st, k == std::string::npos ? k : k - st)); if (k == std::string::npos) break; st = k + 1; }
    if (f[0] == "layout" && f.size() > 1) skLayout = atoi(f[1].c_str()) ? 1 : 0;
    else if (f[0] == "set" && f.size() > 2) { if (f[1] == "theme") savedTheme = f[2]; else if (f[1] == "quality") setQuality = atoi(f[2].c_str()); else if (f[1] == "skipb") setSkipB = atoi(f[2].c_str()); else if (f[1] == "skipf") setSkipF = atoi(f[2].c_str()); }
    else if (f[0] == "login" && f.size() > 3) { savedLogin[0] = f[1]; savedLogin[1] = f[2]; savedLogin[2] = f[3]; savedLoginSet = !f[1].empty() && !f[2].empty(); }
    else if (f[0] == "recent" && f.size() >= 10) { Recent r; r.kind = f[1].empty() ? 'a' : f[1][0]; r.id = f[2]; r.title = f[3]; r.sub = f[4]; r.cover = f[5]; r.song = {r.id, r.title, f[6], f[7], f[8], r.cover, atoi(f[9].c_str()), 0, false}; recents.push_back(r); }
  }
}
static void pushRecentCard(const Card& c) {
  Recent r; r.kind = c.kind; r.id = c.id; r.title = c.title; r.sub = (c.kind == 'a' ? "Album \xC2\xB7 " + c.sub : c.kind == 'r' ? "Artist" : "Playlist"); r.cover = c.cover;
  recents.erase(std::remove_if(recents.begin(), recents.end(), [&](const Recent& x) { return x.kind == r.kind && x.id == r.id; }), recents.end());
  recents.insert(recents.begin(), r); if (recents.size() > 12) recents.resize(12); stateSave();
}
static void pushRecentSong(const Song& s) {
  Recent r; r.kind = 's'; r.id = s.id; r.title = s.title; r.sub = "Song \xC2\xB7 " + s.artist; r.cover = s.cover; r.song = s;
  recents.erase(std::remove_if(recents.begin(), recents.end(), [&](const Recent& x) { return x.kind == 's' && x.id == r.id; }), recents.end());
  recents.insert(recents.begin(), r); if (recents.size() > 12) recents.resize(12); stateSave();
}

// ---------------------------------------------------------------- search (big field, on-screen keyboard, results, recents, browse categories)
struct Key { std::string label, act; float w = 1; bool fn = false, plain = false; icons::Id ic = icons::Search; bool hasIc = false; };
static std::string sq, sAsked; static Uint32 sTypedAt = 0; static std::string* kbTgt = &sq; static int kbY = 238;
static int skMode = 0; static bool skCaps = false;     // 0 letters, 1 numbers and symbols, 2 Arabic
static int sCard = 0, sSong = 0, sSongCol = 0, sRec = 0, sTile = 0;   // sRow: 0 keyboard, 1 artists, 2 albums, 3 songs, 4 recently searched, 5 browse categories
struct SRes { std::string q; std::vector<Card> artists, albums; std::vector<Song> songs; };
static SRes sres; static float sScroll = 0, sRowX[3] = {0, 0, 0};
static std::vector<std::string> sGenres;
static void searchGo(const std::string& q) {
  if (q.empty()) { sres = SRes(); return; }
  pool.push([q] {
    std::string err; J r = apiCall("search3", "query=" + urlEnc(q) + "&artistCount=8&albumCount=12&songCount=25", &err);
    SRes o; o.q = q;
    if (err.empty()) {
      const J& x = r["searchResult3"];
      for (auto* a : x["artist"].list()) if (a->t == J::Obj) o.artists.push_back(cardArtist(*a));
      for (auto* a : x["album"].list()) if (a->t == J::Obj) o.albums.push_back(cardAlbum(*a));
      for (auto* a : x["song"].list()) if (a->t == J::Obj) o.songs.push_back(songOf(*a));
    }
    postMain([o] { if (o.q == sq) sres = o; });
  });
}
static void typed() { sTypedAt = SDL_GetTicks(); }
static void sqBack() { std::string& T = *kbTgt; while (!T.empty() && (T.back() & 0xC0) == 0x80) T.pop_back(); if (!T.empty()) T.pop_back(); typed(); }
static std::vector<std::string> splitCp(const std::string& s) { std::vector<std::string> o; for (size_t i = 0; i < s.size();) { unsigned char c = s[i]; size_t n = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2; o.push_back(s.substr(i, n)); i += n; } return o; }
static std::vector<std::vector<Key>> kbRows() {
  auto chars = [](const std::vector<std::string>& v, bool plain = false) { std::vector<Key> r; for (auto& c : v) { Key k; k.label = c; k.act = c; k.plain = plain; r.push_back(k); } return r; };
  auto fn = [](const std::string& l, const std::string& a) { Key k; k.label = l; k.act = a; k.fn = true; return k; };
  std::vector<std::vector<Key>> rows;
  Key del; del.label = ""; del.act = "back"; del.fn = true; del.w = 1.8f; del.ic = icons::Backspace; del.hasIc = true;
  Key layoutKey = fn(skLayout ? "QWERTY" : "A\xE2\x80\x93Z", "layout");
  if (skMode == 1) {
    rows.push_back({fn("abc", "mode"), fn("space", "space")});
    rows.push_back(chars(splitCp("1234567890"))); rows.push_back(chars(splitCp(".:/-_@+&?!"))); rows.push_back(chars(splitCp(",#%=^*()[]"))); auto r4 = chars(splitCp("{}~`|\\;'\"<>$")); r4.push_back(del); rows.push_back(r4);   // the same characters, in the same order, as the web version's 123 keys
  } else if (skMode == 2) {
    rows.push_back({layoutKey, fn("123", "mode"), fn("ABC", "lang"), fn("space", "space")});
    if (skLayout) {
      auto l = splitCp("\xD8\xA7\xD8\xA8\xD8\xAA\xD8\xAB\xD8\xAC\xD8\xAD\xD8\xAE\xD8\xAF\xD8\xB0\xD8\xB1\xD8\xB2\xD8\xB3\xD8\xB4\xD8\xB5\xD8\xB6\xD8\xB7\xD8\xB8\xD8\xB9\xD8\xBA\xD9\x81\xD9\x82\xD9\x83\xD9\x84\xD9\x85\xD9\x86\xD9\x87\xD9\x88\xD9\x89\xD9\x8A\xD8\xA1\xD8\xA9\xD8\xA4\xD8\xA6");
      std::vector<std::string> a(l.begin(), l.begin() + 18), b(l.begin() + 18, l.end());
      rows.push_back(chars(a, true)); auto rb = chars(b, true); rb.push_back(del); rows.push_back(rb);
    } else {
      rows.push_back(chars(splitCp("1234567890")));
      rows.push_back(chars(splitCp("\xD8\xB6\xD8\xB5\xD8\xAB\xD9\x82\xD9\x81\xD8\xBA\xD8\xB9\xD9\x87\xD8\xAE\xD8\xAD\xD8\xAC\xD8\xAF")));
      rows.push_back(chars(splitCp("\xD8\xB4\xD8\xB3\xD9\x8A\xD8\xA8\xD9\x84\xD8\xA7\xD8\xAA\xD9\x86\xD9\x85\xD9\x83\xD8\xB7")));
      auto r4 = chars({"\xD8\xB0", "\xD8\xA6", "\xD8\xA1", "\xD8\xA4", "\xD8\xB1", "\xD9\x84\xD8\xA7", "\xD9\x89", "\xD8\xA9", "\xD9\x88", "\xD8\xB2", "\xD8\xB8"}); r4.push_back(del); rows.push_back(r4);
    }
  } else {
    rows.push_back({layoutKey, fn("123", "mode"), fn("\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A", "lang"), fn("space", "space"), fn("Aa", "caps")});
    auto up = [&](const std::string& s) { std::vector<std::string> o = splitCp(s); if (skCaps) for (auto& c : o) c = std::string(1, (char)toupper(c[0])); return o; };
    if (skLayout) { auto r = chars(up("abcdefghijklmnopqrstuvwxyz"), true); r.push_back(del); rows.push_back(r); }
    else {
      rows.push_back(chars(splitCp("1234567890"))); rows.push_back(chars(up("qwertyuiop"))); rows.push_back(chars(up("asdfghjkl")));
      auto r4 = chars(up("zxcvbnm")); r4.push_back(del); rows.push_back(r4);
    }
  }
  return rows;
}
static const int KB_X = 414, KB_W = 1092, KB_H = 57, KB_P = 64;
static std::vector<std::vector<SDL_Rect>> kbRects(const std::vector<std::vector<Key>>& rows) {
  std::vector<std::vector<SDL_Rect>> out;
  for (size_t ri = 0; ri < rows.size(); ri++) {
    auto& r = rows[ri]; std::vector<SDL_Rect> rr_; int y = kbY + (int)ri * KB_P;
    bool flow = ri == 0 || (skLayout && skMode != 1);
    if (flow) {   // keys sized to their label, centred (the function row, and the alphabetical layout)
      int total = 0; std::vector<int> ws;
      for (auto& k : r) { int w = ri == 0 ? std::max(56, textW(F(22, 2), k.label) + 40) : (k.hasIc ? 76 : std::max(50, textW(F(33, 1), k.label) + 14)); ws.push_back(w); total += w + (ri == 0 ? 8 : 4); }
      int x = (W - (total - (ri == 0 ? 8 : 4))) / 2; for (int w : ws) { rr_.push_back({x, y, w, KB_H}); x += w + (ri == 0 ? 8 : 4); }
    } else {
      int pad = (skMode == 0 && ri >= 3) ? (int)(KB_W * 0.045f) : 0; float flex = 0; for (auto& k : r) flex += k.w;
      float unit = (KB_W - 2 * pad - 7.f * (r.size() - 1)) / flex; float x = (float)(KB_X + pad);
      for (auto& k : r) { int w = (int)(unit * k.w); rr_.push_back({(int)x, y, w, KB_H}); x += unit * k.w + 7; }
    }
    out.push_back(rr_);
  }
  return out;
}
static void keyPress(const Key& k) {
  if (k.act == "mode") { skMode = skMode == 1 ? 0 : 1; skCaps = false; kc = 0; return; }
  if (k.act == "lang") { skMode = skMode == 2 ? 0 : 2; skCaps = false; kc = 0; return; }
  if (k.act == "layout") { skLayout = !skLayout; stateSave(); kr = std::min(kr, (int)kbRows().size() - 1); return; }
  if (k.act == "caps") { skCaps = !skCaps; return; }
  if (k.act == "back") { sqBack(); return; }
  if (k.act == "space") { std::string& T = *kbTgt; if (!T.empty() && T.back() != ' ') { T += ' '; typed(); } return; }
  *kbTgt += k.act; typed(); if (skCaps) skCaps = false;
}
static bool sHas(int row) {
  if (row == 0) return true;
  if (row >= 4) return sq.empty() && (row == 4 ? !recents.empty() : !sGenres.empty());
  if (sq.empty()) return false;
  return row == 1 ? !sres.artists.empty() : row == 2 ? !sres.albums.empty() : !sres.songs.empty();
}
static void openGenre(const std::string& g) {
  for (int i = 0; i < (int)lib.secs.size(); i++) if (lib.secs[i].type == 'g' && lib.secs[i].genre == g) {
    pages.clear(); tab = T_LIB; navSel = T_LIB; lib.side = i; lib.grid = true; lib.sel = 0; lib.scroll = 0; ensureSection(lib, i); inNav = false; return;
  }
}
static void openRecent(const Recent& r) {
  if (r.kind == 's') { player.play({r.song}, 0); pushRecentSong(r.song); return; }
  Card c{r.kind, r.id, r.title, r.sub.rfind("Album \xC2\xB7 ", 0) == 0 ? r.sub.substr(8) : "", r.cover}; openCard(c);
}
// 0 handled, 1 left the keyboard upwards, 2 left it downwards, 3 Back
static int kbHandle(Cmd c) {
  auto rows = kbRows(); auto rc = kbRects(rows);
  kr = std::max(0, std::min(kr, (int)rows.size() - 1)); kc = std::max(0, std::min(kc, (int)rows[kr].size() - 1));
  auto nearest = [&](int row) { int cx = rc[kr][kc].x + rc[kr][kc].w / 2, best = 0; for (int i = 0; i < (int)rc[row].size(); i++) if (abs(rc[row][i].x + rc[row][i].w / 2 - cx) < abs(rc[row][best].x + rc[row][best].w / 2 - cx)) best = i; return best; };
  switch (c) {
    case Cmd::Left: if (kc > 0) kc--; break;
    case Cmd::Right: if (kc + 1 < (int)rows[kr].size()) kc++; break;
    case Cmd::Up: if (kr > 0) { kc = nearest(kr - 1); kr--; } else return 1; break;
    case Cmd::Down: if (kr + 1 < (int)rows.size()) { kc = nearest(kr + 1); kr++; } else return 2; break;
    case Cmd::Ok: keyPress(rows[kr][kc]); break;
    case Cmd::Back: return 3;
    default: break;
  }
  return 0;
}
static void drawKeyboard(int sy, bool active, std::function<void(int, int)> onHit) {
  auto rows = kbRows(); auto rc = kbRects(rows);
  std::vector<std::array<int, 3>> up;   // keys that are focused (or easing out of focus), drawn on top
  for (int r = 0; r < (int)rows.size(); r++) for (int k = 0; k < (int)rows[r].size(); k++) {
    const Key& key = rows[r][k]; SDL_Rect q = rc[r][k]; q.y -= sy;
    bool foc = active && kr == r && kc == k;
    float fa = anim("kb" + std::to_string(r) + "_" + std::to_string(k) + (skLayout ? "a" : "q"), foc);
    int rr_ = r, kk = k; addHit(q.x, q.y, q.w, q.h, [onHit, rr_, kk] { onHit(rr_, kk); });
    if (fa > 0.01f) up.push_back({r, k, (int)(fa * 1000)});
    if (fa > 0.5f) continue;
    bool on = key.act == "caps" && skCaps;
    if (!key.plain) rr(q.x, q.y, q.w, q.h, 11, on ? TH.fg : TH.btn, (int)((on ? 255 : (darkTheme ? 70 : 60)) * (1 - fa * 2)));
    SDL_Color tc = on ? (TH.fg.r < 128 ? SDL_Color{255, 255, 255, 255} : SDL_Color{29, 29, 31, 255}) : (key.plain ? TH.fg2 : TH.fg);
    tc.a = (Uint8)(255 * (1 - fa * 2));
    if (key.hasIc) icon(key.ic, q.x + q.w / 2, q.y + q.h / 2, 30, tc);
    else if (key.fn) drawText(F(22, 2), key.label, q.x + q.w / 2, q.y + q.h / 2 + 8, tc, 0, 1, tc.a);
    else drawText(F(33, 1), key.label, q.x + q.w / 2, q.y + q.h / 2 + 12, tc, 0, 1, tc.a);
  }
  std::sort(up.begin(), up.end(), [](auto& a, auto& b) { return a[2] < b[2]; });
  for (auto& u : up) {
    float fa = u[2] / 1000.f; const Key& key = rows[u[0]][u[1]]; SDL_Rect q = rc[u[0]][u[1]]; q.y -= sy;
    int gx = (int)(q.w * 0.14f * fa), gy = (int)(q.h * 0.14f * fa);
    SDL_Rect b{q.x - gx, q.y - gy, q.w + 2 * gx, q.h + 2 * gy};
    shadowCss(b.x, b.y, b.w, b.h, b.w, b.h, 8, 22, (int)(89 * fa)); rr(b.x, b.y, b.w, b.h, 14, {255, 255, 255, 255}, (int)(255 * std::min(1.f, fa * 1.6f)));
    SDL_Color tc{17, 17, 17, 255}; int ta = (int)(255 * std::min(1.f, std::max(0.f, fa * 2 - 0.4f)));
    bool on = key.act == "caps" && skCaps; (void)on;
    if (key.hasIc) icon(key.ic, b.x + b.w / 2, b.y + b.h / 2, (int)(30 + 8 * fa), tc);
    else if (key.fn) drawText(F(26, 2), key.label, b.x + b.w / 2, b.y + b.h / 2 + 9, tc, 0, 1, ta);
    else drawText(F(40, 1), key.label, b.x + b.w / 2, b.y + b.h / 2 + 14, tc, 0, 1, ta);
  }
}
static void searchCmd(Cmd c) {
  if (sRow == 0) {
    int r = kbHandle(c);
    if (r == 1) inNav = true;
    else if (r == 2) { for (int q2 = 1; q2 <= 5; q2++) if (sHas(q2)) { sRow = q2; sCard = 0; sSong = 0; sSongCol = 0; sRec = 0; sTile = 0; break; } }
    else if (r == 3) { if (!sq.empty()) { sq.clear(); typed(); } else inNav = true; }
    return;
  }
  int prev = 0, next = 6; for (int r = sRow - 1; r >= 1; r--) if (sHas(r)) { prev = r; break; } for (int r = sRow + 1; r <= 5; r++) if (sHas(r)) { next = r; break; }
  auto enter = [&](int r) { sRow = r; sCard = std::min(sCard, std::max(0, (int)(r == 1 ? sres.artists : sres.albums).size() - 1)); sSong = 0; sRec = std::min(sRec, std::max(0, (int)recents.size() - 1)); sTile = 0; };
  auto up = [&] { if (prev) enter(prev); else sRow = 0; };
  auto down = [&] { if (next < 6) enter(next); };
  if (c == Cmd::Back) { sRow = 0; return; }
  if (sRow == 3) {
    int n = (int)sres.songs.size();
    switch (c) {
      case Cmd::Up: if (sSong > 0) sSong--; else up(); sSongCol = 0; break;
      case Cmd::Down: if (sSong + 1 < n) sSong++; sSongCol = 0; break;
      case Cmd::Left: if (sSongCol > 0) sSongCol--; break;
      case Cmd::Right: if (sSongCol < 2) sSongCol++; break;
      case Cmd::Ok: if (sSong < n) { if (sSongCol == 2) addToQueue(sres.songs[sSong]); else if (sSongCol == 1) starSong(sres.songs[sSong]); else { pushRecentSong(sres.songs[sSong]); player.play(std::vector<Song>(sres.songs.begin() + sSong, sres.songs.end()), 0); } } break;
      default: break;
    }
    return;
  }
  if (sRow == 5) {
    int n = (int)sGenres.size();
    switch (c) {
      case Cmd::Left: if (sTile > 0) sTile--; break;
      case Cmd::Right: if (sTile + 1 < n) sTile++; break;
      case Cmd::Up: if (sTile >= 5) sTile -= 5; else up(); break;
      case Cmd::Down: if (sTile + 5 < n) sTile += 5; else if (sTile / 5 < (n - 1) / 5) sTile = n - 1; break;
      case Cmd::Ok: if (sTile < n) openGenre(sGenres[sTile]); break;
      default: break;
    }
    return;
  }
  if (sRow == 4) {
    int n = (int)recents.size();
    switch (c) {
      case Cmd::Left: if (sRec > 0) sRec--; break;
      case Cmd::Right: if (sRec + 1 < n) sRec++; break;
      case Cmd::Up: up(); break;
      case Cmd::Down: down(); break;
      case Cmd::Ok: if (sRec < n) openRecent(recents[sRec]); break;
      default: break;
    }
    return;
  }
  auto& cards = sRow == 1 ? sres.artists : sres.albums; int n = (int)cards.size();
  switch (c) {
    case Cmd::Left: if (sCard > 0) sCard--; break;
    case Cmd::Right: if (sCard + 1 < n) sCard++; break;
    case Cmd::Up: up(); break;
    case Cmd::Down: down(); break;
    case Cmd::Ok: if (sCard < n) { pushRecentCard(cards[sCard]); openCard(cards[sCard]); } break;
    default: break;
  }
}
static SDL_Texture* tileTex(const std::string& g, int w, int h) {
  static std::map<std::string, SDL_Texture*> cache; auto it = cache.find(g); if (it != cache.end()) return it->second;
  unsigned hue = 0; for (unsigned char ch : g) hue = (hue * 31 + ch) % 360;
  auto hsl = [](float hh, float ss, float ll, float* o) { float c = (1 - fabsf(2 * ll - 1)) * ss, x = c * (1 - fabsf(fmodf(hh / 60, 2) - 1)), m = ll - c / 2, r = 0, gg = 0, b = 0;
    int k = (int)(hh / 60) % 6; if (k == 0) { r = c; gg = x; } else if (k == 1) { r = x; gg = c; } else if (k == 2) { gg = c; b = x; } else if (k == 3) { gg = x; b = c; } else if (k == 4) { r = x; b = c; } else { r = c; b = x; }
    o[0] = (r + m) * 255; o[1] = (gg + m) * 255; o[2] = (b + m) * 255; };
  float c1[3], c2[3]; hsl((float)hue, .72f, .50f, c1); hsl((float)((hue + 35) % 360), .78f, .38f, c2);
  SDL_Surface* sf = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888); const float rad = 16;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    float t = ((x + .5f - w / 2.f) + (y + .5f - h / 2.f)) / (w + h) + .5f; t = std::max(0.f, std::min(1.f, t));
    float cx = x + .5f < rad ? rad : (x + .5f > w - rad ? w - rad : x + .5f), cy = y + .5f < rad ? rad : (y + .5f > h - rad ? h - rad : y + .5f);
    float d = hypotf(x + .5f - cx, y + .5f - cy); float a = std::max(0.f, std::min(1.f, rad - d + .5f));
    Uint32 r = (Uint32)(c1[0] + (c2[0] - c1[0]) * t), gg = (Uint32)(c1[1] + (c2[1] - c1[1]) * t), b = (Uint32)(c1[2] + (c2[2] - c1[2]) * t);
    ((Uint32*)((Uint8*)sf->pixels + y * sf->pitch))[x] = ((Uint32)(a * 255) << 24) | (r << 16) | (gg << 8) | b;
  }
  SDL_Texture* t = SDL_CreateTextureFromSurface(R, sf); SDL_FreeSurface(sf); SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
  return cache[g] = t;
}
static void drawSearch(float dt) {
  animCtx = 7000;
  if (sq != sAsked && SDL_GetTicks() - sTypedAt > 350) { sAsked = sq; searchGo(sq); }
  if (sGenres.empty()) for (auto& s2 : lib.secs) if (s2.type == 'g') sGenres.push_back(s2.genre);
  bool showRes = !sq.empty();
  int secY[6] = {0, 0, 0, 0, 0, 0}; int y = 610;
  if (showRes) {
    if (!sres.artists.empty()) { secY[1] = y; y += 441; }
    if (!sres.albums.empty()) { secY[2] = y; y += 441; }
    if (!sres.songs.empty()) secY[3] = y;
  } else {
    if (!recents.empty()) { secY[4] = y; y += 210; }
    if (!sGenres.empty()) secY[5] = y;
  }
  float want = 0;
  if (sRow == 1 || sRow == 2 || sRow == 4) want = (float)(secY[sRow] - 190);
  else if (sRow == 3) want = (float)std::max(secY[3] - 190, secY[3] + 70 + sSong * 96 - 420);
  else if (sRow == 5) want = (float)std::max(secY[5] - 190, secY[5] + 70 + (sTile / 5) * 174 - 480);
  sScroll += (want - sScroll) * std::min(1.f, dt * 12); int sy = (int)sScroll;
  SDL_Rect clip{0, 100, W, H - 100}; SDL_RenderSetClipRect(R, &clip);
  { bool foc = sRow == 0 && !inNav;
    rr(68, 116 - sy, W - 136, 84, 17, TH.btn, 40);
    if (foc) { rr(66, 114 - sy, W - 132, 88, 19, TH.fg2, 255); rr(68, 116 - sy, W - 136, 84, 17, darkTheme ? SDL_Color{40, 40, 44, 255} : SDL_Color{240, 240, 243, 255}, 255); }
    icon(icons::Search, 68 + 40, 158 - sy, 38, TH.fg2);
    if (sq.empty()) drawText(F(48, 2), "Artists, Songs and More", 68 + 82, 176 - sy, TH.fg2, W - 300, 0, 200);
    else drawText(F(48, 2), sq, 68 + 82, 176 - sy, TH.fg, W - 300);
    if (foc && (SDL_GetTicks() / 530) % 2 == 0) { int tw = sq.empty() ? 0 : textW(F(48, 2), sq); if (tw > W - 300) tw = W - 300; fillA(68 + 82 + tw + 4, 130 - sy, 3, 54, TH.fg); } }
  kbTgt = &sq; kbY = 238;
  drawKeyboard(sy, sRow == 0 && !inNav, [](int r, int k) { sRow = 0; kr = r; kc = k; inNav = false; });
  if (!showRes) {
    if (!recents.empty()) {
      animCtx = 7300; drawText(F(30, 2), "Recently searched", 68, secY[4] + 18 - sy, TH.fg);
      sRowX[2] += ((sRow == 4 ? -std::max(0, sRec - 3) * 456.f : 0.f) - sRowX[2]) * std::min(1.f, dt * 12);
      int fi = -1;
      for (int i = 0; i < (int)recents.size(); i++) {
        int x = 68 + i * 456 + (int)sRowX[2], yy = secY[4] + 50 - sy; if (x > W || x + 430 < -40) continue;
        bool foc = sRow == 4 && sRec == i && !inNav; if (foc) { fi = i; continue; }
        int ii = i; addHit(x, yy, 430, 108, [ii] { sRow = 4; sRec = ii; inNav = false; });
        rr(x, yy, 430, 108, 16, TH.btn, darkTheme ? 50 : 50);
        Recent& r = recents[i]; drawCover(r.cover, x + 14, yy + 14, 80, 80, 160, r.kind == 'r', 10);
        drawText(F(24, 1), r.title, x + 112, yy + 44, TH.fg, 296); drawText(F(19, 0), r.sub, x + 112, yy + 72, TH.fg2, 296); drawText(F(17, 0), "From your library", x + 112, yy + 95, TH.fg3, 296);
      }
      if (fi >= 0) { int x = 68 + fi * 456 + (int)sRowX[2], yy = secY[4] + 50 - sy; float fa = anim("recf", true); (void)fa;
        shadowCss(x - 6, yy - 4, 442, 116, 442, 116, 10, 28, 77); rr(x - 6, yy - 4, 442, 116, 16, {255, 255, 255, 255}, 255);
        Recent& r = recents[fi]; drawCover(r.cover, x + 14, yy + 14, 80, 80, 160, r.kind == 'r', 10);
        drawText(F(24, 1), r.title, x + 112, yy + 44, {29, 29, 31, 255}, 296); drawText(F(19, 0), r.sub, x + 112, yy + 72, {110, 110, 115, 255}, 296); drawText(F(17, 0), "From your library", x + 112, yy + 95, {140, 140, 145, 255}, 296); }
    }
    if (!sGenres.empty()) {
      drawText(F(30, 2), "Browse categories", 68, secY[5] + 18 - sy, TH.fg);
      int fi = -1;
      for (int i = 0; i < (int)sGenres.size(); i++) {
        int cx = 68 + (i % 5) * 354, cy = secY[5] + 50 + (i / 5) * 174 - sy; if (cy > H || cy + 150 < 100) continue;
        bool foc = sRow == 5 && sTile == i && !inNav; if (foc) { fi = i; continue; }
        int ii = i; addHit(cx, cy, 330, 150, [ii] { sRow = 5; sTile = ii; inNav = false; });
        SDL_Rect d{cx, cy, 330, 150}; SDL_RenderCopy(R, tileTex(sGenres[i], 330, 150), nullptr, &d);
        drawText(F(30, 2), sGenres[i], cx + 22, cy + 56, {255, 255, 255, 255}, 286);
      }
      if (fi >= 0) { int cx = 68 + (fi % 5) * 354, cy = secY[5] + 50 + (fi / 5) * 174 - sy; int gx = 12, gy = 6;
        shadowCss(cx - gx, cy - gy, 330 + 2 * gx, 150 + 2 * gy, 330 + 2 * gx, 150 + 2 * gy, 10, 28, 102);
        SDL_Rect d{cx - gx, cy - gy, 330 + 2 * gx, 150 + 2 * gy}; SDL_RenderCopy(R, tileTex(sGenres[fi], 330, 150), nullptr, &d);
        drawText(F(32, 2), sGenres[fi], cx + 22 - gx / 2, cy + 58, {255, 255, 255, 255}, 300); }
    }
    if (recents.empty() && sGenres.empty()) drawText(F(26, 0), "Search for artists, albums and songs in your library.", 68, 640 - sy, TH.fg3);
  } else {
    if (sres.q == sq && sres.artists.empty() && sres.albums.empty() && sres.songs.empty()) drawText(F(30, 2), "No results for \xE2\x80\x9C" + sq + "\xE2\x80\x9D", 68, 650 - sy, TH.fg2, W - 136);
    for (int sec = 1; sec <= 2; sec++) {
      auto& cards = sec == 1 ? sres.artists : sres.albums; if (cards.empty()) continue;
      animCtx = 7100 + sec; int top = secY[sec] + 50 - sy;
      drawText(F(30, 2), sec == 1 ? "Artists" : "Albums", 68, secY[sec] + 18 - sy, TH.fg);
      float tx = sRow == sec ? -std::max(0, sCard - 3) * 263.0f : 0; sRowX[sec - 1] += (tx - sRowX[sec - 1]) * std::min(1.f, dt * 12);
      int fi = -1;
      for (int i = 0; i < (int)cards.size(); i++) {
        int x = 68 + i * 263 + (int)sRowX[sec - 1]; if (x > W || x + 236 < -40) continue;
        bool foc = sRow == sec && i == sCard && !inNav; if (foc) { fi = i; continue; }
        cardAt(cards[i], x, top, 236, animC(cards[i], false), 22);
        int ss = sec, ii = i; addHit(x, top, 236, 236, [ss, ii] { sRow = ss; sCard = ii; inNav = false; });
      }
      if (fi >= 0) cardAt(cards[fi], 68 + fi * 263 + (int)sRowX[sec - 1], top, 236, animC(cards[fi], true), 22);
    }
    if (!sres.songs.empty()) {
      animCtx = 7200; drawText(F(30, 2), "Songs", 68, secY[3] + 18 - sy, TH.fg);
      for (int i = 0; i < (int)sres.songs.size(); i++) {
        int yy = secY[3] + 50 + i * 96 - sy; if (yy > H || yy + 96 < 100) continue;
        bool foc = sRow == 3 && !inNav && i == sSong; bool pn = player.cur() && player.cur()->id == sres.songs[i].id;
        drawSongRow(sres.songs[i], 68, yy, W - 136, 92, foc, sSongCol, true, -1, pn);
        int ii = i; addHit(68, yy, W - 136, 92, [ii] { sRow = 3; sSong = ii; sSongCol = 0; inNav = false; });
      }
    }
  }
  SDL_RenderSetClipRect(R, nullptr);
}


static void setupViews();
static void modalBtn(int x, int y, int w, int h, const std::string& label, bool foc, const std::string& key, float e, float sc = 1.f);
// ---------------------------------------------------------------- settings
static void applyTheme(bool dark) { darkTheme = dark; setTheme(dark); makeBackground(); stateSave(); }
#ifndef COUCHTUNES_WEBOS
// "Auto" follows the system's light / dark setting (computer version only)
static bool systemDark() {
#ifdef _WIN32
  DWORD v = 1, n = sizeof v;   // windows.h comes in with SDL
  if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", "AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS) return v == 0;
  return false;
#else
  bool dark = false;
  if (FILE* p = popen("gsettings get org.gnome.desktop.interface color-scheme 2>/dev/null", "r")) { char b[128] = {0}; if (fgets(b, sizeof b, p)) dark = strstr(b, "dark") != nullptr; pclose(p); }
  if (!dark) if (const char* g = getenv("GTK_THEME")) { std::string t = g; for (auto& c : t) c = (char)tolower((unsigned char)c); dark = t.find("dark") != std::string::npos; }
  return dark;
#endif
}
static void applyThemeMode(int m) { themeMode = m; bool d = m == 2 ? systemDark() : m == 1; if (d != darkTheme) { darkTheme = d; setTheme(d); makeBackground(); } stateSave(); }
#endif
struct Chip { std::string label, sub; int val; };
static std::vector<Chip> settingChips(int row) {
#ifndef COUCHTUNES_WEBOS
  if (row == 0) return {{"Auto", "Follows your device", 2}, {"Light", "Bright background", 0}, {"Dark", "Easy on the eyes", 1}};
#endif
  if (row == 0) return {{"Light", "Bright background", 0}, {"Dark", "Easy on the eyes", 1}};
  if (row == 1) return {{"Original", "No conversion", 0}, {"High", "MP3 320 kbps", 320}, {"Medium", "MP3 192 kbps", 192}, {"Low", "MP3 128 kbps", 128}};
  if (row == 2 || row == 3) return {{"5 s", "", 5}, {"10 s", "", 10}, {"15 s", "", 15}, {"20 s", "", 20}};
  return {};
}
static int settingCur(int row) {
#ifndef COUCHTUNES_WEBOS
  if (row == 0) return themeMode;
#endif
  return row == 0 ? (darkTheme ? 1 : 0) : row == 1 ? setQuality : row == 2 ? setSkipB : setSkipF; }
static void settingSet(int row, int v) {
#ifndef COUCHTUNES_WEBOS
  if (row == 0) { applyThemeMode(v); return; }
#endif
  if (row == 0) { applyTheme(v == 1); return; }
  if (row == 1) { setQuality = v; say("Quality applies from the next track"); }
  else if (row == 2) setSkipB = v; else setSkipF = v;
  stateSave();
}
static void signOut() {
  player.stopMusic(); player.queue.clear(); player.orig.clear(); player.idx = -1;
  npOpen = false; resetNpModes(); pages.clear(); settingsOpen = false;
  rows.clear(); lib.secs.clear(); fav.secs.clear(); favd = FavData(); lyrics.clear(); sres = SRes(); sq.clear(); sAsked.clear(); sGenres.clear();
  savedLoginSet = false; stateSave();
  signedIn = false; loginOpen = true; tab = T_LISTEN; navSel = 0; inNav = false;
}
static void settingsCmd(Cmd c) {
  auto cols = [&](int r) { return r == 4 ? 2 : r < 0 ? 1 : (int)settingChips(r).size(); };
  switch (c) {
    case Cmd::Back: settingsOpen = false; break;
    case Cmd::Up: if (sRowS > -1) { sRowS--; sColS = sRowS < 0 ? 0 : std::min(sColS, cols(sRowS) - 1); } break;
    case Cmd::Down: if (sRowS < 4) { sRowS++; sColS = std::min(sColS, cols(sRowS) - 1); } break;
    case Cmd::Left: if (sColS > 0) sColS--; break;
    case Cmd::Right: if (sColS + 1 < cols(sRowS)) sColS++; break;
    case Cmd::Ok:
      if (sRowS < 0) { keysOpen = true; }
      else if (sRowS < 4) { auto ch = settingChips(sRowS); if (sColS < (int)ch.size()) settingSet(sRowS, ch[sColS].val); }
      else if (sColS == 0) signOut(); else settingsOpen = false;
      break;
    default: break;
  }
}
static void ringC(int cx, int cy, int r, int sw, SDL_Color fill, SDL_Color stroke, int a) {
  rr(cx - r - sw / 2, cy - r - sw / 2, 2 * r + sw, 2 * r + sw, r + sw / 2, stroke, a);
  rr(cx - r + sw / 2, cy - r + sw / 2, 2 * r - sw, 2 * r - sw, std::max(1, r - sw / 2), fill, a);
}
static void tri(float x1, float y1, float x2, float y2, float x3, float y3, SDL_Color c, int a) {
  int ya = (int)std::min(y1, std::min(y2, y3)), yb = (int)std::max(y1, std::max(y2, y3));
  float px[3] = {x1, x2, x3}, py[3] = {y1, y2, y3};
  for (int y = ya; y <= yb; y++) { float fy = y + 0.5f, lo = 1e9f, hi = -1e9f;
    for (int k = 0; k < 3; k++) { int n = (k + 1) % 3; float ay = py[k], by = py[n]; if ((fy < std::min(ay, by)) || (fy > std::max(ay, by)) || ay == by) continue; float xx = px[k] + (fy - ay) / (by - ay) * (px[n] - px[k]); lo = std::min(lo, xx); hi = std::max(hi, xx); }
    if (hi >= lo) fillA((int)lo, y, std::max(1, (int)(hi - lo + 1)), 1, c, a); }
}
static void drawSettings(float dt) {
  (void)dt;
  float e = anim("setopen", settingsOpen); if (e < 0.01f && !settingsOpen) return;
  if (settingsOpen) hits.clear();
  fillA(0, 0, W, H, {0, 0, 0, 255}, (int)(115 * e));
  // the original at 1920 px: 1rem = 20 px, panel 46rem wide, 2rem 2.2rem padding, 1.3rem between blocks
  const int pw = 920, ph = 909, px = (W - pw) / 2, py0 = (H - ph) / 2; int py = py0 + (int)((1 - e) * 36); int a255 = (int)(255 * e);
  shadowCss(px, py, pw, ph, pw, ph, 24, 64, (int)(100 * e));
  rr(px, py, pw, ph, 20, darkTheme ? SDL_Color{28, 28, 30, 255} : SDL_Color{255, 255, 255, 255}, a255);
  addHit(px, py, pw, ph, [] {});
  drawText(F(30, 2), "Settings", px + 44, py + 40 + 38, TH.fg, 0, 0, a255);
  static const char* heads[4] = {"APPEARANCE", "STREAMING QUALITY", "SKIP BACK", "SKIP FORWARD"};
  static const int ry[4] = {122, 291, 460, 603};
  for (int r = 0; r < 4; r++) {
    drawText(F(17, 2), heads[r], px + 44 + 2, py + ry[r] + 18, TH.fg2, 0, 0, a255);
    auto ch = settingChips(r); int n = (int)ch.size(), gap = 18, iw = pw - 88 - 12, cw = (iw - gap * (n - 1)) / n, h = ch[0].sub.empty() ? 67 : 93;
    for (int i = 0; i < n; i++) {
      int cx = px + 44 + 6 + i * (cw + gap), cy = py + ry[r] + 38 + 6;
      bool foc = settingsOpen && !keysOpen && sRowS == r && sColS == i, sel = settingCur(r) == ch[i].val;
      float fa = anim("sch" + std::to_string(r) + "_" + std::to_string(i), foc);
      int gx = (int)(cw * 0.025f * fa + 0.5f), gy = (int)(h * 0.025f * fa + 0.5f);
      if (fa > 0.01f) shadowCss(cx - gx, cy - gy, cw + 2 * gx, h + 2 * gy, (int)(cw * 1.05f), (int)(h * 1.05f), 10, 28, (int)(89 * fa * e));
      rr(cx - gx, cy - gy, cw + 2 * gx, h + 2 * gy, 11, sel ? TH.fg : TH.btn, (int)((sel ? 255 : (darkTheme ? 70 : 60)) * (1 - fa) * e));
      if (fa > 0.01f) rr(cx - gx, cy - gy, cw + 2 * gx, h + 2 * gy, 11, {255, 255, 255, 255}, (int)(255 * fa * e));
      SDL_Color inv = TH.fg.r < 128 ? SDL_Color{255, 255, 255, 255} : SDL_Color{29, 29, 31, 255};
      SDL_Color tc = fa > 0.5f ? SDL_Color{17, 17, 17, 255} : (sel ? inv : TH.fg);
      int lx = cx + 20 - gx;
      if (sel) { icon(icons::Check, lx + 9, cy + 18 + 16, 20, tc); lx += 28; }
      int by = cy + 18 + 23;
      if (ch[i].sub.empty()) drawText(F(22, 2), ch[i].label, lx, cy + h / 2 + 8, tc, 0, 0, a255);
      else { drawText(F(22, 2), ch[i].label, lx, by, tc, 0, 0, a255); drawText(F(16, 0), ch[i].sub, cx + 20 - gx, by + 27, fa > 0.5f ? SDL_Color{85, 85, 85, 255} : tc, cw - 30, 0, (int)((sel ? 178 : 255) * e)); }
      int rr2 = r, ii = i; addHit(cx, cy, cw, h, [rr2, ii] { sRowS = rr2; sColS = ii; });
    }
  }
  std::string acct = "Signed in as " + cfg.user + (cfg.server.empty() ? "" : " on " + cfg.server);
  drawText(F(19, 0), acct, px + 44, py + 746 + 20, TH.fg2, pw - 88, 0, a255);
  const char* bl[2] = {"Sign out", "Done"};
  { int gap = 26, bw = (pw - 88 - gap) / 2, bh = 69, by = py + 804;
    for (int i = 0; i < 2; i++) { modalBtn(px + 44 + i * (bw + gap), by, bw, bh, bl[i], settingsOpen && !keysOpen && sRowS == 4 && sColS == i, "setbtn" + std::to_string(i), e); int ii = i; addHit(px + 44 + i * (bw + gap), by, bw, bh, [ii] { sRowS = 4; sColS = ii; }); } }
  { int kh = 56, kw = 24 + 26 + 12 + textW(F(20, 2), "Shortcuts") + 24, kx = px + pw - 44 - kw, ky = py + 40; bool kf = settingsOpen && !keysOpen && sRowS < 0; float fa = anim("kbtn", kf);
    int gx = (int)(kw * 0.035f * fa), gy = (int)(kh * 0.035f * fa);
    if (fa > 0.01f) shadowCss(kx - gx, ky - gy, kw + 2 * gx, kh + 2 * gy, (int)(kw * 1.07f), (int)(kh * 1.07f), 10, 28, (int)(89 * fa * e));
    rr(kx - gx, ky - gy, kw + 2 * gx, kh + 2 * gy, 12, SDL_Color{17, 17, 17, 255}, (int)(255 * (1 - fa) * e));
    if (fa > 0.01f) rr(kx - gx, ky - gy, kw + 2 * gx, kh + 2 * gy, 12, {255, 255, 255, 255}, (int)(255 * fa * e));
    SDL_Color tc = fa > 0.5f ? SDL_Color{17, 17, 17, 255} : SDL_Color{255, 255, 255, 255};
    icon(icons::Keyboard, kx + 24 + 13, ky + kh / 2, 26, tc, a255);
    drawText(F(20, 2), "Shortcuts", kx + 24 + 26 + 12, ky + kh / 2 + 7, tc, 0, 0, a255);
    addHit(kx, ky, kw, kh, [] { sRowS = -1; sColS = 0; }); }
}

// the original's quit/settings button: soft grey, and the focused one lifts to white (1.1rem text, .95rem x 1rem padding, .55rem radius)
static void modalBtn(int x, int y, int w, int h, const std::string& label, bool foc, const std::string& key, float e, float sc) {
  float fa = anim(key, foc);
  int gx = (int)(w * 0.035f * fa), gy = (int)(h * 0.035f * fa);
  rr(x, y, w, h, (int)(11 * sc), TH.btn, (int)((darkTheme ? 70 : 60) * (1 - fa) * e));
  if (fa > 0.01f) { shadowCss(x - gx, y - gy, w + 2 * gx, h + 2 * gy, (int)(w * 1.07f), (int)(h * 1.07f), 10, 28, (int)(89 * fa * e)); rr(x - gx, y - gy, w + 2 * gx, h + 2 * gy, (int)(11 * sc), {255, 255, 255, 255}, (int)(255 * fa * e)); }
  SDL_Color tc = fa > 0.5f ? SDL_Color{17, 17, 17, 255} : TH.fg;
  drawText(F((int)(22 * sc), 2), label, x + w / 2, y + h / 2 + (int)(8 * sc), tc, 0, 1, (int)(255 * e));
}

// ---------------------------------------------------------------- quit prompt
static void quitCmd(Cmd c) {
  switch (c) {
    case Cmd::Left: quitSel = 0; break; case Cmd::Right: quitSel = 1; break;
    case Cmd::Back: quitOpen = false; break;
    case Cmd::Ok: if (quitSel == 1) quitReq = true; else quitOpen = false; break;
    default: break;
  }
}
static void drawQuit(float dt) {
  (void)dt; float e = anim("quitopen", quitOpen); if (e < 0.01f && !quitOpen) return;
  if (quitOpen) hits.clear();
  fillA(0, 0, W, H, {0, 0, 0, 255}, (int)(128 * e));
  const float S = 1.15f;   // 15% larger than the original's proportions
  auto sz = [&](int v) { return (int)(v * S + 0.5f); };
  auto lines = wrapText(F(sz(21), 0), "Do you want to close the app, or go back to your music?", sz(520), 3);
  int pad = sz(40), pw = sz(600), ph = pad + sz(42) + sz(18) + (int)lines.size() * sz(29) + sz(24) + sz(69) + sz(32), px = (W - pw) / 2, py = (H - ph) / 2 + (int)((1 - e) * 30);
  shadowCss(px, py, pw, ph, pw, ph, 24, 64, (int)(115 * e));
  rr(px, py, pw, ph, sz(18), darkTheme ? SDL_Color{28, 28, 30, 255} : SDL_Color{255, 255, 255, 255}, (int)(255 * e));
  addHit(px, py, pw, ph, [] {});
  drawText(F(sz(30), 2), "Quit Couchtunes?", px + pad, py + pad + sz(31), TH.fg, 0, 0, (int)(255 * e));
  for (size_t i = 0; i < lines.size(); i++) drawText(F(sz(21), 0), lines[i], px + pad, py + pad + sz(42) + sz(18) + sz(21) + (int)i * sz(29), TH.fg2, 0, 0, (int)(255 * e));
  int gap = sz(26), bw = (pw - 2 * pad - gap) / 2, bh = sz(69), by = py + ph - sz(32) - bh;
  const char* bl[2] = {"Cancel", "Quit"};
  for (int i = 0; i < 2; i++) { modalBtn(px + pad + i * (bw + gap), by, bw, bh, bl[i], quitOpen && quitSel == i, "quitb" + std::to_string(i), e, S); int ii = i; addHit(px + pad + i * (bw + gap), by, bw, bh, [ii] { quitSel = ii; }); }
}

// ---------------------------------------------------------------- shortcuts (TV remote): the Magic Remote picture and what each button does
static std::string lastKeyDbg, lastEvDbg;
#ifndef COUCHTUNES_WEBOS
// ---- computer version: the Shortcuts window with a Keyboard tab and a Controller tab (the layout follows the connected pad)
static int padKind = 0;            // 0 none connected, 1 Xbox-style, 2 PlayStation
static bool lastInputPad = false;
#ifndef COUCHTUNES_WEBOS
static bool cursorHidden = false;
static void setCursorHidden(bool h) { if (h == cursorHidden) return; cursorHidden = h; SDL_ShowCursor(h ? SDL_DISABLE : SDL_ENABLE); }
#endif  // the last input came from a controller
static int keysTab = 0;            // 0 keyboard, 1 controller
static bool keysWasOpen = false;
static int keysFocus = 0;           // 0 the tabs, 1 the Done button
static void keysDesktopCmd(Cmd c) {
  if (c == Cmd::Back) keysOpen = false;
  else if (c == Cmd::Ok) { if (keysFocus == 1) keysOpen = false; }
  else if (c == Cmd::Down) keysFocus = 1;
  else if (c == Cmd::Up) keysFocus = 0;
  else if (keysFocus == 0 && (c == Cmd::Left || c == Cmd::Right)) keysTab = c == Cmd::Left ? 0 : 1;
}
static SDL_Texture* keyImg(const std::string& name) {   // pictures drawn by the web version's Shortcuts window, rendered to PNG files next to the fonts
  static std::map<std::string, SDL_Texture*> cache; auto it = cache.find(name); if (it != cache.end()) return it->second;
  SDL_Texture* t = IMG_LoadTexture(R, (fontDir + name).c_str()); if (t) SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND); cache[name] = t; return t;
}
static void keyImgDraw(const std::string& name, int x, int y, int w, int h, int a) { if (SDL_Texture* t = keyImg(name)) { SDL_SetTextureAlphaMod(t, a); SDL_Rect d{x, y, w, h}; SDL_RenderCopy(R, t, nullptr, &d); } }
static void drawKeysDesktop(float dt) {
  (void)dt; float e = anim("keysopen", keysOpen); if (e < 0.01f && !keysOpen) { keysWasOpen = false; return; }
  if (keysOpen && !keysWasOpen) { keysTab = (padKind && lastInputPad) ? 1 : 0; keysFocus = 0; keysWasOpen = true; }
  if (keysOpen) hits.clear();
  fillA(0, 0, W, H, {0, 0, 0, 255}, (int)(115 * e));
  // same size and spacing as the web version's window (1160 x 879, centred)
  const int pw = 1160, ph = 879, px = (W - pw) / 2, py = (H - ph) / 2 + (int)((1 - e) * 30); int a = (int)(255 * e);
  const int L = px + 44, R2 = px + 596;   // the two columns (424 and 976 on a 1920 wide screen)
  shadowCss(px, py, pw, ph, pw, ph, 30, 80, (int)(115 * e));
  rr(px, py, pw, ph, 18, darkTheme ? SDL_Color{28, 28, 30, 255} : SDL_Color{255, 255, 255, 255}, a);
  addHit(px, py, pw, ph, [] {});
  drawText(F(30, 2), "Shortcuts", L, py + 71, TH.fg, 0, 0, a);
  // tabs: the chosen one is the raised white card with a check mark, the other a flat grey one
  { const char* names[2] = {"Keyboard", "Controller"}; int tx[2] = {L, L + 249}, tw[2] = {228, 225}, ty = py + 112, th = 66;
    for (int i = 0; i < 2; i++) { bool on = keysTab == i; int x = tx[i], y = ty, w = tw[i], h = th;
      if (on) { shadowCss(x - 4, y - 2, w + 8, h + 5, w + 8, h + 5, 10, 28, (int)(89 * e)); x -= 4; y -= 2; w += 8; h += 3; rr(x, y, w, h, 11, {255, 255, 255, 255}, a); }
      else rr(x, y, w, h, 11, darkTheme ? SDL_Color{255, 255, 255, 255} : SDL_Color{0, 0, 0, 255}, (int)(20 * e));
      Font* f = F(22, 2); int lw = textW(f, names[i]), cw = on ? 36 : 0, sx = x + (w - lw - cw) / 2;
      if (on) keyImgDraw("pad-check.png", sx, y + h / 2 - 12, 24, 24, a);
      drawText(f, names[i], sx + cw, y + h / 2 + 8, on ? SDL_Color{17, 17, 17, 255} : TH.fg, 0, 0, a);
      int ii = i; addHit(tx[i], ty, tw[i], th, [ii] { keysTab = ii; }); } }
  SDL_Color capFill = darkTheme ? SDL_Color{58, 58, 61, 255} : SDL_Color{245, 245, 247, 255}, capEdge = darkTheme ? SDL_Color{0, 0, 0, 255} : SDL_Color{0, 0, 0, 255};
  int capEdgeA = darkTheme ? 120 : 14;
  auto cap = [&](int x, int y, const std::string& l) { Font* f = F(20, 0); int w = std::max(40, textW(f, l) + 20); rr(x, y + 1, w, 40, 9, capEdge, capEdgeA * a / 255); rr(x, y, w, 40, 9, capFill, a); drawText(f, l, x + w / 2, y + 27, TH.fg, 0, 1, a); return x + w + 6; };
  auto small = [&](int x, int y, const std::string& l) { Font* f = F(16, 0); drawText(f, l, x, y + 26, TH.fg3.a ? SDL_Color{161, 161, 166, 255} : TH.fg3, 0, 0, a); return x + textW(f, l) + 6; };
  auto head = [&](int x, int y, const char* t) { drawText(F(16, 2), t, x, y + 16, SDL_Color{110, 110, 115, 255}, 0, 0, a); };
  auto segs = [&](int x, int y, const std::vector<std::pair<std::string, bool>>& parts) { int cx = x; for (auto& p2 : parts) { Font* f = F(20, p2.second ? 2 : 0); drawText(f, p2.first, cx, y, TH.fg, 0, 0, a); cx += textW(f, "x" + p2.first + "x") - textW(f, "xx"); } };
  auto note = [&](const std::string& t, int y) { auto ls = wrapText(F(21, 0), t, 1071, 3); int yy = y; for (auto& l : ls) { drawText(F(21, 0), l, L, yy, SDL_Color{110, 110, 115, 255}, 0, 0, a); yy += 29; } };
  std::string sb = std::to_string(setSkipB), sf = std::to_string(setSkipF);
  if (keysTab == 0) {
    int hy = py + 214; head(L, hy, "PLAYBACK"); head(R2, hy, "MOVE AROUND");
    struct R { std::vector<std::string> keys; std::function<void(int, int)> d; };
    auto txt = [&](const std::string& t) { return std::function<void(int, int)>([&, t](int x, int y) { drawText(F(20, 0), t, x, y + 30, TH.fg, 0, 0, a); }); };
    auto rowsDraw = [&](int x, int y0, const std::vector<R>& rows) { int yy = y0; for (auto& r : rows) { int cx = x; for (auto& k : r.keys) { if (k == "or" || k == "+") cx = small(cx, yy + 2, k); else cx = cap(cx, yy + 3, k); } r.d(x + 268, yy); yy += 53; } };
    rowsDraw(L, py + 248, {{{"K", "or", "Ctrl", "+", "Space"}, txt("Play / pause")}, {{",", "or", "Ctrl", "+", "\xE2\x86\x90"}, txt("Previous song")}, {{".", "or", "Ctrl", "+", "\xE2\x86\x92"}, txt("Next song")}, {{"N", "or", "Ctrl", "+", "Enter"}, txt("Open Now Playing")},
      {{"\xE2\x86\x90", "or", "\xE2\x86\x92"}, [&](int x, int y) { segs(x, y + 15, {{"On the seek bar: \xE2\x88\x92", false}, {sb, true}, {" s /", false}}); segs(x, y + 40, {{"+", false}, {sf, true}, {" s", false}}); }}});
    rowsDraw(R2, py + 248, {{{"\xE2\x86\x91", "\xE2\x86\x93", "\xE2\x86\x90", "\xE2\x86\x92"}, txt("Move the focus")}, {{"Enter"}, txt("Choose")}, {{"Esc"}, txt("Go back, close a window")}, {{"F11"}, txt("Full screen")}, {{"?", "or", "F1"}, txt("Show this window")}});
    note("The Ctrl shortcuts also work while you type in Search or on the sign-in page. Media keys on your keyboard work too.", py + 553);
  } else {
    bool ps = padKind == 2;
    keyImgDraw(std::string("pad-") + (ps ? "ps" : "xbox") + (darkTheme ? "-dark.png" : "-light.png"), (W - 340) / 2, py + 209, 340, 218, a);
    SDL_Color chipFill = darkTheme ? SDL_Color{255, 255, 255, 255} : SDL_Color{0, 0, 0, 255}; int cfA = darkTheme ? 36 : 20, cbA = darkTheme ? 56 : 36;
    auto chipW = [&](const std::string& l) { return std::max(53, textW(F(18, 2), l) + 43); };
    auto chip = [&](int x, int y, const std::string& l) { int w = chipW(l); rr(x, y, w, 40, 11, chipFill, cbA * a / 255); rr(x + 1, y + 1, w - 2, 38, 10, darkTheme ? SDL_Color{52, 52, 55, 255} : SDL_Color{236, 236, 238, 255}, a); (void)cfA; drawText(F(18, 2), l, x + w / 2, y + 27, TH.fg, 0, 1, a); return x + w + 13; };
    auto face = [&](int x, int y, int k) { // k 0 A/cross, 1 B/circle, 2 X/square, 3 Y/triangle
      static const SDL_Color xc[4] = {{46, 164, 79, 255}, {216, 58, 52, 255}, {47, 111, 228, 255}, {233, 180, 0, 255}}; static const char* xl[4] = {"A", "B", "X", "Y"}; static const char* gl[4] = {"x", "o", "sq", "tr"};
      if (ps) keyImgDraw(std::string("pad-glyph-") + gl[k] + ".png", x, y, 40, 40, a);
      else { rr(x, y, 40, 40, 20, xc[k], a); drawText(F(19, 2), xl[k], x + 20, y + 27, {255, 255, 255, 255}, 0, 1, a); }
      return x + 40 + 13; };
    struct Cell { int x, y; };
    auto rowAt = [&](int x, int y, std::function<int(int, int)> chips, std::function<void(int, int)> desc) { int ex = chips(x, y + 2); desc(ex + 9, y); };
    auto dtxt = [&](const std::string& t) { return std::function<void(int, int)>([&, t](int x, int y) { drawText(F(20, 0), t, x, y + 29, TH.fg, 0, 0, a); }); };
    auto dskip = [&](const char* w, const std::string& n) { return std::function<void(int, int)>([&, w, n](int x, int y) { segs(x, y + 29, {{w, false}, {n, true}, {" s", false}}); }); };
    int y0 = py + 448, pitch = 51;
    rowAt(L, y0, [&](int x, int y) { x = chip(x, y, "D-pad"); return chip(x, y, "Stick"); }, dtxt("Move the focus"));
    rowAt(L, y0 + pitch, [&](int x, int y) { return face(x, y, 0); }, dtxt("Choose"));
    rowAt(L, y0 + 2 * pitch, [&](int x, int y) { return face(x, y, 1); }, dtxt("Go back, close a window"));
    rowAt(L, y0 + 3 * pitch, [&](int x, int y) { return face(x, y, 2); }, dtxt("Play / pause"));
    rowAt(L, y0 + 4 * pitch, [&](int x, int y) { x = face(x, y, 3); return chip(x, y, ps ? "Options" : "Start"); }, dtxt("Open Now Playing"));
    rowAt(R2, y0, [&](int x, int y) { return chip(x, y, ps ? "L1" : "LB"); }, dtxt("Previous song"));
    rowAt(R2, y0 + pitch, [&](int x, int y) { return chip(x, y, ps ? "R1" : "RB"); }, dtxt("Next song"));
    rowAt(R2, y0 + 2 * pitch, [&](int x, int y) { return chip(x, y, ps ? "L2" : "LT"); }, dskip("Skip back ", sb));
    rowAt(R2, y0 + 3 * pitch, [&](int x, int y) { return chip(x, y, ps ? "R2" : "RT"); }, dskip("Skip forward ", sf));
    rowAt(R2, y0 + 4 * pitch, [&](int x, int y) { return chip(x, y, "Stick click"); }, dtxt("Play / pause, on every page"));
    note(ps ? "On the Search page \xE2\x96\xA1 deletes a letter, \xE2\x96\xB3 switches capitals and Share types a space." : "On the Search page X deletes a letter, Y switches capitals and Select types a space.", py + 735);
  }
  { int bx = L, by = py + 775, bw = pw - 88, bh = 68; float fa = anim("keysdonef", keysFocus == 1);
    if (fa > 0.01f) { int gx = (int)(bw * 0.012f * fa), gy = (int)(bh * 0.035f * fa); shadowCss(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, bw, bh, 10, 28, (int)(89 * fa * e)); rr(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, 11, {255, 255, 255, 255}, (int)(255 * fa * e)); }
    else rr(bx, by, bw, bh, 11, darkTheme ? SDL_Color{255, 255, 255, 255} : SDL_Color{0, 0, 0, 255}, (int)(20 * e));
    drawText(F(22, 1), "Done", bx + bw / 2, by + 44, fa > 0.5f ? SDL_Color{17, 17, 17, 255} : TH.fg, 0, 1, a);
    addHit(bx, by, bw, bh, [] { keysOpen = false; }); }
}
#endif
static void keysCmd(Cmd c) {
#ifndef COUCHTUNES_WEBOS
  keysDesktopCmd(c); return;
#endif
  if (c == Cmd::Back || c == Cmd::Ok) keysOpen = false; else if (c == Cmd::Up) { perfShow = !perfShow; toast = perfShow ? "Performance overlay on" : "Performance overlay off"; toastUntil = SDL_GetTicks() + 1800; } }
static void drawKeys(float dt) {
#ifndef COUCHTUNES_WEBOS
  drawKeysDesktop(dt); return;
#endif
  (void)dt; float e = anim("keysopen", keysOpen); if (e < 0.01f && !keysOpen) return;
  if (keysOpen) hits.clear();
  fillA(0, 0, W, H, {0, 0, 0, 255}, (int)(128 * e));
  const int pw = 1160, ph = 836, px = (W - pw) / 2, py = (H - ph) / 2 + (int)((1 - e) * 30); int a = (int)(255 * e);
  shadowCss(px, py, pw, ph, pw, ph, 24, 64, (int)(115 * e));
  rr(px, py, pw, ph, 18, darkTheme ? SDL_Color{28, 28, 30, 255} : SDL_Color{255, 255, 255, 255}, a);
  addHit(px, py, pw, ph, [] {});
  drawText(F(30, 2), "Shortcuts", px + 44, py + 40 + 31, TH.fg, 0, 0, a);
  // remote picture (viewBox 140 x 400, drawn 420 px tall)
  float sc = 1.05f; int ox = px + 44, oy = py + 40 + 42 + 26 + 28;
  SDL_Color body = darkTheme ? SDL_Color{42, 42, 44, 255} : SDL_Color{245, 245, 247, 255}, key = darkTheme ? SDL_Color{66, 66, 69, 255} : SDL_Color{233, 233, 236, 255}, ln = TH.fg3;
  auto X = [&](float v) { return ox + (int)(v * sc); }; auto Y = [&](float v) { return oy + (int)(v * sc); };
  int sw = 3;
  rr(X(12) - 1, Y(4) - 1, (int)(116 * sc) + 2, (int)(392 * sc) + 2, (int)(50 * sc), ln, a); rr(X(12) + 2, Y(4) + 2, (int)(116 * sc) - 4, (int)(392 * sc) - 4, (int)(48 * sc), body, a);
  ringC(X(70), Y(40), (int)(11 * sc), 2, key, ln, a); ringC(X(70), Y(118), (int)(44 * sc), 2, key, ln, a); ringC(X(70), Y(118), (int)(19 * sc), 2, key, ln, a);
  SDL_Color ar = TH.fg2;
  tri(X(70), Y(82), X(76), Y(90), X(64), Y(90), ar, a * 7 / 10); tri(X(70), Y(154), X(76), Y(146), X(64), Y(146), ar, a * 7 / 10);
  tri(X(34), Y(118), X(42), Y(112), X(42), Y(124), ar, a * 7 / 10); tri(X(106), Y(118), X(98), Y(112), X(98), Y(124), ar, a * 7 / 10);
  ringC(X(38), Y(186), (int)(11 * sc), 2, key, ln, a); ringC(X(102), Y(186), (int)(11 * sc), 2, key, ln, a);
  SDL_Color cols[4] = {{216, 58, 52, 255}, {46, 164, 79, 255}, {233, 180, 0, 255}, {47, 111, 228, 255}};
  for (int i = 0; i < 4; i++) { int r = (int)(9 * sc); rr(X(35 + 25 * i) - r, Y(226) - r, 2 * r, 2 * r, r, cols[i], a); }
  for (int i = 0; i < 2; i++) { float bx = 30 + 50 * i; rr(X(bx) - 1, Y(262) - 1, (int)(30 * sc) + 2, (int)(76 * sc) + 2, (int)(15 * sc), ln, a); rr(X(bx) + 1, Y(262) + 1, (int)(30 * sc) - 2, (int)(76 * sc) - 2, (int)(14 * sc), key, a);
    float cx = bx + 15; SDL_Color mk = SDL_Color{ar.r, ar.g, ar.b, 255};
    fillA(X(cx - 7), Y(286) - 1, (int)(14 * sc), 3, mk, a * 7 / 10); if (i == 0 || i == 1) fillA(X(cx) - 1, Y(279), 3, (int)(14 * sc), mk, a * 7 / 10);
    if (i == 0) {} fillA(X(cx - 7), Y(318) - 1, (int)(14 * sc), 3, mk, a * 7 / 10); }
  // right side: two groups
  int gx = ox + (int)(147) + 32, y = oy - 4;
  auto h4 = [&](const char* t) { drawText(F(16, 2), t, gx, y + 16, TH.fg2, 0, 0, a); y += 4 + 22 + 6; };
  h4("COLORED BUTTONS");
  struct Cb { SDL_Color c; const char* d; } cb[4] = {{cols[0], "Open or close Now Playing"}, {cols[1], "Play / pause"}, {cols[2], "Previous song"}, {cols[3], "Next song"}};
  for (auto& k : cb) { rr(gx, y + 3, 40, 40, 20, k.c, a); drawText(F(20, 0), k.d, gx + 40 + 16, y + 30, TH.fg, 0, 0, a); y += 46 + 7; }
  y += 4; h4("OTHER BUTTONS");
  struct Pb { const char* l1; const char* l2; const char* d; } pb[4] = {{"Arrows", "OK", "Move the focus, choose"}, {"Back", "", "Go back, close a window"}, {"<<", ">>", "Previous / next song"}, {"<", ">", "On the seek bar: back / forward"}};
  for (auto& k : pb) {
    int x = gx;
    for (const char* l : {k.l1, k.l2}) { if (!*l) continue; bool ar2 = l[0] == '<' || l[0] == '>'; int nn = (int)strlen(l); int w = ar2 ? 40 + 14 * (nn - 1) : std::max(40, textW(F(18, 2), l) + 32 + 2); rr(x, y + 3, w, 40, 11, darkTheme ? SDL_Color{82, 82, 86, 255} : SDL_Color{205, 205, 210, 255}, a); rr(x + 1, y + 4, w - 2, 38, 10, key, a);
      if (ar2) { for (int q = 0; q < nn; q++) { float cx2 = x + w / 2.f + (q - (nn - 1) / 2.f) * 14; if (l[0] == '<') tri(cx2 - 6, y + 23, cx2 + 5, y + 14, cx2 + 5, y + 32, TH.fg, a); else tri(cx2 + 6, y + 23, cx2 - 5, y + 14, cx2 - 5, y + 32, TH.fg, a); } } else drawText(F(18, 2), l, x + w / 2, y + 29, TH.fg, 0, 1, a); x += w + 5; }
    drawText(F(20, 0), k.d, x + 11, y + 30, TH.fg, 0, 0, a); y += 46 + 7;
  }
  int ny = py + ph - 36 - 69 - 26;
#ifndef COUCHTUNES_WEBOS
  drawText(F(18, 0), "Keyboard: K or Ctrl+Space play / pause, , or Ctrl+Left previous song, . or Ctrl+Right next song, N or Ctrl+Enter Now Playing, Left / Right on the seek bar skip, arrows move, Enter chooses, Esc goes back, F11 full screen, ? or F1 this window. The Ctrl shortcuts also work while you type. Media keys work too.", px + 44, ny - 6, TH.fg2, pw - 88, 0, a);
#else
  drawText(F(18, 0), "The colored buttons work on every page. Press Up here to show or hide a performance readout.", px + 44, ny - 6, TH.fg2, pw - 88, 0, a);
#endif
  modalBtn(px + 44, py + ph - 36 - 69, pw - 88, 69, "Done", keysOpen, "keysdone", e);
  addHit(px + 44, py + ph - 36 - 69, pw - 88, 69, [] {});
}

// ---------------------------------------------------------------- sign in (server, user, password and the on-screen keyboard)
static std::string lf[3], lErr; static int lfSel = 0, lRow = 0; static bool lBusy = false;   // lRow: 0-2 fields, 3 keyboard, 4 Connect
static void loginTry() {
  if (lBusy) return;
  std::string srv = lf[0]; while (!srv.empty() && srv.back() == ' ') srv.pop_back();
  if (srv.empty() || srv == "http://" || srv == "https://") { lErr = "Enter the address of your Navidrome server."; lRow = 0; lfSel = 0; return; }
  if (srv.rfind("http://", 0) != 0 && srv.rfind("https://", 0) != 0) srv = "http://" + srv;
  while (!srv.empty() && srv.back() == '/') srv.pop_back();
  if (lf[1].empty()) { lErr = "Enter your username."; lRow = 1; lfSel = 1; return; }
  Config old = cfg; cfg.server = srv; cfg.user = lf[1]; cfg.password = lf[2]; lBusy = true; lErr.clear();
  pool.push([old] {
    std::string err; apiCall("ping", "", &err);
    postMain([old, err] {
      lBusy = false;
      if (err.empty()) {
        savedLogin[0] = cfg.server; savedLogin[1] = cfg.user; savedLogin[2] = cfg.password; savedLoginSet = true; stateSave();
        signedIn = true; loginOpen = false; lf[2].clear(); tab = T_LISTEN; navSel = 0; inNav = false; setupViews();
        if (!stateOk) say("Signed in for this session only (couldn't save the login)");
      } else {
        cfg = old; lErr = err.rfind("Request failed", 0) == 0 ? "Can't reach the server. Check the address and that this TV is on the same network." : err;
      }
    });
  });
}
static void loginCmd(Cmd c) {
  if (lBusy) return;
  auto field = [&](int i) { lRow = i; lfSel = i; kbTgt = &lf[i]; };
  if (lRow <= 2) {
    switch (c) {
      case Cmd::Up: if (lRow > 0) field(lRow - 1); break;
      case Cmd::Down: if (lRow < 2) field(lRow + 1); else { lRow = 3; kr = 1; kc = 0; } break;
      case Cmd::Ok: lRow = 3; kr = 1; kc = 0; kbTgt = &lf[lfSel]; break;
      case Cmd::Back: if (!lf[lRow].empty()) lf[lRow].clear(); break;
      default: break;
    }
    return;
  }
  if (lRow == 3) {
    kbTgt = &lf[lfSel]; int r = kbHandle(c);
    if (r == 1) lRow = lfSel; else if (r == 2) lRow = 4; else if (r == 3) lRow = lfSel;
    return;
  }
  switch (c) {
    case Cmd::Up: lRow = 3; kr = (int)kbRows().size() - 1; kc = 0; break;
    case Cmd::Ok: loginTry(); break;
    default: break;
  }
}
static void drawLogin(float dt) {
  (void)dt;
  kbTgt = &lf[lfSel]; kbY = 450;
  drawText(F(56, 2), "Couchtunes", W / 2, 118, TH.fg, 0, 1);
  drawText(F(26, 0), "Connect to your Navidrome server.", W / 2, 166, TH.fg2, 0, 1);
  static const char* ph[3] = {"Server address (http://192.168.1.50:4533)", "Username", "Password"};
  for (int i = 0; i < 3; i++) {
    int x = 510, y = 200 + i * 80, w = 900, h = 64; bool foc = lRow == i;
    rr(x, y, w, h, 16, TH.btn, 50);
    if (foc) { rr(x - 2, y - 2, w + 4, h + 4, 18, TH.fg2, 255); rr(x, y, w, h, 16, darkTheme ? SDL_Color{40, 40, 44, 255} : SDL_Color{240, 240, 243, 255}, 255); }
    std::string v = lf[i];
    if (i == 2) { std::string m; for (unsigned char ch : v) if ((ch & 0xC0) != 0x80) m += "\xE2\x80\xA2"; v = m; }
    if (v.empty()) drawText(F(28, 0), ph[i], x + 24, y + 43, TH.fg2, w - 48, 0, 190);
    else drawText(F(30, 1), v, x + 24, y + 44, TH.fg, w - 60);
    if (lfSel == i && (lRow == i || lRow == 3) && (SDL_GetTicks() / 530) % 2 == 0) { int tw = v.empty() ? 0 : std::min(textW(F(30, 1), v), w - 60); fillA(x + 24 + tw + 3, y + 14, 3, 36, TH.fg); }
    int ii = i; addHit(x, y, w, h, [ii] { lRow = ii; lfSel = ii; kbTgt = &lf[ii]; });
  }
  drawKeyboard(0, lRow == 3, [](int r, int k) { lRow = 3; kr = r; kc = k; });
  { int bw = 320, bh = 72, bx = (W - bw) / 2, by = 800; float fa = anim("loginbtn", lRow == 4);
    int gx = (int)(bw * 0.035f * fa), gy = (int)(bh * 0.035f * fa);
    rr(bx, by, bw, bh, 20, TH.fg, (int)(255 * (1 - fa)));
    if (fa > 0.01f) { shadowCss(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, (int)(bw * 1.07f), (int)(bh * 1.07f), 10, 28, (int)(77 * fa)); rr(bx - gx, by - gy, bw + 2 * gx, bh + 2 * gy, 20, {255, 255, 255, 255}, (int)(255 * fa)); }
    SDL_Color tc = fa > 0.5f ? SDL_Color{29, 29, 31, 255} : (TH.fg.r < 128 ? SDL_Color{255, 255, 255, 255} : SDL_Color{29, 29, 31, 255});
    drawText(F(28, 2), lBusy ? "Connecting\xE2\x80\xA6" : "Connect", W / 2, by + 47, tc, 0, 1);
    addHit(bx, by, bw, bh, [] { lRow = 4; }); }
  if (!lErr.empty()) drawText(F(24, 1), lErr, W / 2, 920, {250, 36, 60, 255}, W - 300, 1);
}

static void doCmd(Cmd c) {
  if (c == Cmd::Red) { if (quitOpen || keysOpen || loginOpen || settingsOpen) return; if (npOpen) npOpen = false; else { setTab(T_NOW); } return; }
  if (c == Cmd::PlayPause) { player.toggle(); return; }
  if (c == Cmd::Next) { player.next(); return; }
  if (c == Cmd::Prev) { player.prev(); return; }
  if (quitOpen) { quitCmd(c); return; }
  if (keysOpen) { keysCmd(c); return; }
  if (loginOpen) { loginCmd(c); return; }
  if (settingsOpen) { settingsCmd(c); return; }
  if (npOpen) { nowCmd(c); return; }
  if (inNav) { navCmd(c); return; }
  if (!pages.empty()) { pageCmd(pages.back(), c); return; }
  if (tab == T_LISTEN) listenCmd(c); else if (tab == T_FAV) favCmd(c); else if (tab == T_SEARCH) searchCmd(c); else libCmd(lib, c);
}

#ifndef COUCHTUNES_WEBOS
// ---- controllers (computer version): the same buttons as the web version's pad support
static std::vector<SDL_GameController*> gPads; static bool needTextScale = false;
static void padsRefresh() {
  for (auto* c : gPads) SDL_GameControllerClose(c);
  gPads.clear(); padKind = 0;
  for (int i = 0; i < SDL_NumJoysticks(); i++) if (SDL_IsGameController(i)) if (SDL_GameController* c = SDL_GameControllerOpen(i)) {
    gPads.push_back(c);
    SDL_GameControllerType t = SDL_GameControllerGetType(c);
    std::string nm = SDL_GameControllerName(c) ? SDL_GameControllerName(c) : ""; for (auto& ch : nm) ch = (char)tolower((unsigned char)ch);
    bool psName = nm.find("playstation") != std::string::npos || nm.find("dualshock") != std::string::npos || nm.find("dualsense") != std::string::npos || nm.find("ps4") != std::string::npos || nm.find("ps5") != std::string::npos || nm.find("ps3") != std::string::npos || nm.find("wireless controller") != std::string::npos;
    int k = (t == SDL_CONTROLLER_TYPE_PS3 || t == SDL_CONTROLLER_TYPE_PS4 || t == SDL_CONTROLLER_TYPE_PS5 || SDL_GameControllerGetVendor(c) == 0x054c || psName) ? 2 : 1;
    if (!padKind || k == 2) padKind = k;
  }
}
static bool padPoll(SDL_Window* win) {   // returns true while any button is held (so the idle throttle stays off)
  static std::map<std::string, Uint32> held;
  bool focus = (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS) != 0, any = false;
  auto btn = [&](SDL_GameControllerButton b) { for (auto* c : gPads) if (SDL_GameControllerGetButton(c, b)) return true; return false; };
  auto axis = [&](SDL_GameControllerAxis x) { int m = 0; for (auto* c : gPads) { int v = SDL_GameControllerGetAxis(c, x); if (std::abs(v) > std::abs(m)) m = v; } return m; };
  Uint32 now = SDL_GetTicks();
  auto pulse = [&](const char* name, bool down, bool repeat, const std::function<void()>& fn) {
    if (down) any = true;
    if (!focus) { if (down) held[name] = 0xFFFFFFFFu; else held.erase(name); return; }   // a window that is not in front ignores the pad
    if (!down) { held.erase(name); return; }
    auto it = held.find(name);
    if (it == held.end()) { held[name] = now + 380; lastInputPad = true;
#ifndef COUCHTUNES_WEBOS
      setCursorHidden(true);
#endif
      fn(); }
    else if (repeat && it->second != 0xFFFFFFFFu && now >= it->second) { it->second = now + 110; fn(); }
  };
  int ax = axis(SDL_CONTROLLER_AXIS_LEFTX), ay = axis(SDL_CONTROLLER_AXIS_LEFTY);
  bool lt = axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 12000, rt = axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 12000;
  auto cmd = [](Cmd c) { return [c] { hits.clear(); doCmd(c); }; };
  bool kbCtx = loginOpen || (!settingsOpen && !keysOpen && !quitOpen && tab == T_SEARCH && pages.empty() && !npOpen && !inNav);
  pulse("left", btn(SDL_CONTROLLER_BUTTON_DPAD_LEFT) || ax < -19000, true, cmd(Cmd::Left));
  pulse("right", btn(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || ax > 19000, true, cmd(Cmd::Right));
  pulse("up", btn(SDL_CONTROLLER_BUTTON_DPAD_UP) || ay < -19000, true, cmd(Cmd::Up));
  pulse("down", btn(SDL_CONTROLLER_BUTTON_DPAD_DOWN) || ay > 19000, true, cmd(Cmd::Down));
  pulse("a", btn(SDL_CONTROLLER_BUTTON_A), false, cmd(Cmd::Ok));
  pulse("b", btn(SDL_CONTROLLER_BUTTON_B), false, cmd(Cmd::Back));
  pulse("x", btn(SDL_CONTROLLER_BUTTON_X), kbCtx, [&] { if (kbCtx && kbTgt) { if (!lBusy) sqBack(); } else { hits.clear(); doCmd(Cmd::PlayPause); } });
  pulse("y", btn(SDL_CONTROLLER_BUTTON_Y), false, [&] { if (kbCtx) skCaps = !skCaps; else { hits.clear(); doCmd(Cmd::Red); } });
  pulse("start", btn(SDL_CONTROLLER_BUTTON_START), false, cmd(Cmd::Red));
  pulse("stick", btn(SDL_CONTROLLER_BUTTON_LEFTSTICK) || btn(SDL_CONTROLLER_BUTTON_RIGHTSTICK), false, cmd(Cmd::PlayPause));
  pulse("select", btn(SDL_CONTROLLER_BUTTON_BACK), kbCtx, [&] { if (kbCtx && kbTgt) { std::string& T = *kbTgt; if (!T.empty() && T.back() != ' ') { T += ' '; typed(); } } });
  pulse("lb", btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER), false, cmd(Cmd::Prev));
  pulse("rb", btn(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER), false, cmd(Cmd::Next));
  pulse("lt", lt, true, [] { player.seekBy(-setSkipB); });
  pulse("rt", rt, true, [] { player.seekBy(setSkipF); });
  return any;
}
#endif

// ---------------------------------------------------------------- main

static bool savePng(const char* path) {
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_ARGB8888);
  if (!s) return false;
  SDL_RenderReadPixels(R, nullptr, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch);
  bool ok = IMG_SavePNG(s, path) == 0;
  SDL_FreeSurface(s);
  return ok;
}

static void setupViews() {
  rows.clear();
  rows.push_back({"Recently played", albumFeed("recent", "", 30)});
  rows.push_back({"Recently added", albumFeed("newest", "", 30)});
  rows.push_back({"Most played", albumFeed("frequent", "", 30)});
  rows.push_back({"Random picks", albumFeed("random", "", 30)});
  for (auto& r : rows) feedMore(r.feed);
  lib.secs = {{"Albums", "", 'a', nullptr, nullptr}, {"Artists", "", 'r', nullptr, nullptr}, {"Songs", "", 's', nullptr, nullptr}, {"Playlists", "", 'p', nullptr, nullptr}};
  fav.fav = true; fav.secs = {{"Albums", "", 'a', nullptr, nullptr}, {"Artists", "", 'r', nullptr, nullptr}, {"Songs", "", 's', nullptr, nullptr}};
  loadGenres(); loadRadios();
}

int main(int argc, char** argv) {
  const char *cfgArg = nullptr, *shot = nullptr, *script = nullptr; int shotFrames = 90;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--config") && i + 1 < argc) cfgArg = argv[++i];
    else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
    else if (!strcmp(argv[i], "--script") && i + 1 < argc) script = argv[++i];
    else if (!strcmp(argv[i], "--frames") && i + 1 < argc) shotFrames = atoi(argv[++i]);
  }
  SDL_setenv("SDL_WEBOS_ACCESS_POLICY_KEYS_BACK", "true", 1);   // ask webOS to deliver the Back key to the app
  curl_global_init(CURL_GLOBAL_DEFAULT);
  #ifndef COUCHTUNES_WEBOS
  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
  SDL_Init(SDL_INIT_GAMECONTROLLER);
#endif
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
  IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_WEBP);
  if (!ftInit()) { fprintf(stderr, "FreeType init failed\n"); return 1; }
  int mixFlags = Mix_Init(MIX_INIT_MP3 | MIX_INIT_OGG | MIX_INIT_FLAC | MIX_INIT_OPUS);
  bool audioOk = Mix_OpenAudio(44100, MIX_DEFAULT_FORMAT, 2, 2048) == 0;

  SDL_Window* win;
  if (shot) win = SDL_CreateWindow("Couchtunes", 0, 0, W, H, 0);
  else {
#ifdef COUCHTUNES_WEBOS
    SDL_DisplayMode m; int w = W, h = H;
    if (SDL_GetDesktopDisplayMode(0, &m) == 0 && m.w > 0) { w = m.w; h = m.h; }
    win = SDL_CreateWindow("Couchtunes", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, w, h, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALLOW_HIGHDPI);
#else
    // on a computer it opens full screen without a title bar, like the Electron app; F11 switches to a window and back (--windowed starts in one)
    bool windowed = false; for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--windowed")) windowed = true;
    win = SDL_CreateWindow("Couchtunes", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1600, 900, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (windowed ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP));
#endif
  }
  if (!win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 1; }
#ifndef COUCHTUNES_WEBOS
  padsRefresh();
  for (const char* b : std::initializer_list<const char*>{SDL_GetBasePath(), "assets/", "native/assets/"}) { if (!b) continue; if (SDL_Surface* ic = IMG_Load((std::string(b) + "icon.png").c_str())) { SDL_SetWindowIcon(win, ic); SDL_FreeSurface(ic); break; } }
#endif
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
  R = SDL_CreateRenderer(win, -1, shot ? SDL_RENDERER_SOFTWARE : (SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC));
  if (!R) R = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  SDL_RenderSetLogicalSize(R, W, H);
#ifndef COUCHTUNES_WEBOS
  applyTextScale();
#endif

  {  // fonts live next to the binary
    std::vector<std::string> dirs;
    if (const char* e = getenv("COUCHTUNES_FONTS")) dirs.push_back(std::string(e) + "/");
    dirs.push_back("");
    if (const char* b = SDL_GetBasePath()) dirs.push_back(b);
    dirs.push_back("assets/"); dirs.push_back("native/assets/");
    for (auto& d : dirs) { FT_Face f; if (!FT_New_Face(g_ft, (d + "Inter-Regular.ttf").c_str(), 0, &f)) { FT_Done_Face(f); fontDir = d; break; } }
    if (!F(26, 0)) { fprintf(stderr, "fonts not found\n"); return 1; }
  }

  bool haveCfg = loadConfig(cfgArg); stateLoad();
  if (savedLoginSet) { cfg.server = savedLogin[0]; cfg.user = savedLogin[1]; cfg.password = savedLogin[2]; haveCfg = true; }
  darkTheme = !savedTheme.empty() ? savedTheme == "dark" : cfg.theme == "dark";
#ifndef COUCHTUNES_WEBOS
  if (savedTheme == "auto" || (savedTheme.empty() && cfg.theme != "dark" && cfg.theme != "light")) { themeMode = 2; darkTheme = systemDark(); } else themeMode = darkTheme ? 1 : 0;
#endif
  setTheme(darkTheme); makeBackground();
  if (haveCfg) { signedIn = true; setupViews(); }
  else { loginOpen = true; lf[0] = "http://"; }

  SDL_Texture* splashTex = nullptr; Uint32 splashT0 = SDL_GetTicks();
#ifdef COUCHTUNES_WEBOS
  if (!getenv("COUCHTUNES_NOSPLASH")) { SDL_Surface* sf = IMG_Load((fontDir + "splash.png").c_str()); if (sf) { splashTex = SDL_CreateTextureFromSurface(R, sf); SDL_FreeSurface(sf); } }
#endif
  std::vector<std::string> steps;
  if (script) { std::stringstream ss(script); std::string t; while (std::getline(ss, t, ',')) steps.push_back(t); }
  size_t stepAt = 0; int lastStepFrame = 0;

  Uint32 last = SDL_GetTicks(), fpsT = last; int fpsN = 0, fps = 0; int mouseX = -1, mouseY = -1;
  Uint32 lastInT = last;   // last remote, key or mouse event: after a while with nothing happening the screen is redrawn only about 10 times a second
  while (!quitReq) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      if (keysOpen && e.type != SDL_KEYDOWN && e.type != SDL_KEYUP && e.type != SDL_MOUSEMOTION && e.type != SDL_WINDOWEVENT && e.type != SDL_FINGERMOTION && e.type != SDL_TEXTEDITING) {   // for the key readout: anything else the TV sends when a button is pressed
        lastEvDbg = "event type " + std::to_string((int)e.type);
        if (e.type == SDL_JOYBUTTONDOWN) lastEvDbg += " (joystick button " + std::to_string((int)e.jbutton.button) + ")";
        else if (e.type == SDL_CONTROLLERBUTTONDOWN) lastEvDbg += " (controller button " + std::to_string((int)e.cbutton.button) + ")";
        else if (e.type == SDL_MOUSEBUTTONDOWN) lastEvDbg += " (mouse button " + std::to_string((int)e.button.button) + ")";
        else if (e.type == SDL_TEXTINPUT) lastEvDbg += std::string(" (text '") + e.text.text + "')";
        else if (e.type == SDL_USEREVENT || e.type >= SDL_USEREVENT) lastEvDbg += " (user)";
      }
      if (e.type == SDL_KEYDOWN || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEWHEEL || e.type == SDL_TEXTINPUT || e.type == SDL_QUIT || e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_JOYBUTTONDOWN || e.type == SDL_CONTROLLERAXISMOTION
          || (e.type == SDL_MOUSEMOTION && (e.motion.xrel || e.motion.yrel))) lastInT = SDL_GetTicks();   // only real input wakes the screen; the TV's housekeeping events must not
#ifndef COUCHTUNES_WEBOS
      if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED && themeMode == 2) applyThemeMode(2);
      if (e.type == SDL_CONTROLLERDEVICEADDED || e.type == SDL_CONTROLLERDEVICEREMOVED) padsRefresh();
      if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_RESIZED || e.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED)) needTextScale = true;
      if (e.type == SDL_KEYDOWN || e.type == SDL_MOUSEBUTTONDOWN) lastInputPad = false;
      // The pointer hides while keys or a pad are used and returns when the mouse moves, clicks or scrolls
      if (e.type == SDL_KEYDOWN || e.type == SDL_TEXTINPUT || e.type == SDL_CONTROLLERBUTTONDOWN) setCursorHidden(true);
      else if ((e.type == SDL_MOUSEMOTION && (e.motion.xrel || e.motion.yrel)) || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEWHEEL) setCursorHidden(false);
#endif
      if (e.type == SDL_QUIT) { if (quitOpen) quitReq = true; else { hits.clear(); doCmd(Cmd::Back); } }
      else if (e.type == SDL_KEYDOWN) {
#ifndef COUCHTUNES_WEBOS
        if (e.key.keysym.sym == SDLK_F11 || (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT))) { bool wasFs = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0; SDL_SetWindowFullscreen(win, wasFs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP); if (wasFs) { SDL_SetWindowSize(win, 1600, 900); SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED); } continue; }
#endif
#ifndef COUCHTUNES_WEBOS
        {   // computer keyboard: typing into the login form and the search box, plus shortcuts
          SDL_Keycode ks = e.key.keysym.sym; bool ctrl = e.key.keysym.mod & KMOD_CTRL, shift = e.key.keysym.mod & KMOD_SHIFT;
          if (loginOpen && !lBusy) {
            if (ks == SDLK_BACKSPACE) { std::string& T = lf[lfSel]; while (!T.empty() && (T.back() & 0xC0) == 0x80) T.pop_back(); if (!T.empty()) T.pop_back(); continue; }
            if (ks == SDLK_TAB) { lfSel = (lfSel + (shift ? 2 : 1)) % 3; lRow = lfSel; kbTgt = &lf[lfSel]; continue; }
            if (ks == SDLK_RETURN || ks == SDLK_KP_ENTER) { if (lfSel < 2 && lRow <= 2) { lfSel++; lRow = lfSel; kbTgt = &lf[lfSel]; } else loginTry(); continue; }
            if (ks == SDLK_SPACE) continue;   // the text-input event types the space
          }
          bool searchTyping = !loginOpen && !settingsOpen && !keysOpen && !quitOpen && tab == T_SEARCH && pages.empty() && !npOpen && !inNav;
          if (keysOpen && ks == SDLK_TAB) { keysTab = !keysTab; continue; }
          if (searchTyping && ks == SDLK_SPACE) continue;   // the text-input event types the space
          // the same shortcuts as the web version: Ctrl+Space, Ctrl+Left / Right and Ctrl+Enter work everywhere, even while typing
          if (ctrl && !shift && !quitOpen && !(e.key.keysym.mod & KMOD_ALT)) {
            Cmd cc = ks == SDLK_SPACE ? Cmd::PlayPause : ks == SDLK_LEFT ? Cmd::Prev : ks == SDLK_RIGHT ? Cmd::Next : (ks == SDLK_RETURN || ks == SDLK_KP_ENTER) ? Cmd::Red : Cmd::None;
            if (cc != Cmd::None) { hits.clear(); if (cc == Cmd::Red && (keysOpen || loginOpen || settingsOpen)) continue; doCmd(cc); continue; }
          }
          // ? or F1 shows the shortcuts (not while typing)
          bool typingNow = loginOpen || searchTyping;
          if ((ks == SDLK_F1 || (!typingNow && !settingsOpen && !quitOpen && (ks == SDLK_QUESTION || (ks == SDLK_SLASH && shift)))) && !quitOpen) { keysOpen = !keysOpen; continue; }
          // single keys when nothing is being typed: K play / pause, N Now Playing, comma / period previous / next, Shift+Left / Right previous / next
          if (!typingNow && !ctrl && !quitOpen && !keysOpen && !loginOpen) {
            if (!shift) {
              Cmd cc = ks == SDLK_k ? Cmd::PlayPause : ks == SDLK_n ? Cmd::Red : ks == SDLK_COMMA ? Cmd::Prev : ks == SDLK_PERIOD ? Cmd::Next : Cmd::None;
              if (cc != Cmd::None) { hits.clear(); if (cc == Cmd::Red && settingsOpen) continue; doCmd(cc); continue; }
            } else if (ks == SDLK_RIGHT || ks == SDLK_LEFT) { hits.clear(); doCmd(ks == SDLK_RIGHT ? Cmd::Next : Cmd::Prev); continue; }
          }
        }
#endif
        if (e.key.keysym.sym == SDLK_BACKSPACE && tab == T_SEARCH && pages.empty() && !npOpen) { sqBack(); continue; }
        Cmd c = cmdOf(e.key.keysym); if (keysOpen) lastKeyDbg = lastKey + " scancode " + std::to_string((int)e.key.keysym.scancode);
        { hits.clear(); if (c == Cmd::None) { if (getenv("COUCHTUNES_DEBUG")) say("Unmapped key: " + lastKey + " scancode " + std::to_string((int)e.key.keysym.scancode)); continue; } doCmd(c); }
      } else if (e.type == SDL_TEXTINPUT && loginOpen && !lBusy) { std::string& T = lf[lfSel]; if (T.size() < 200) T += e.text.text; if (lRow == 3 || lRow == 4) lRow = lfSel;
      } else if (e.type == SDL_TEXTINPUT && !loginOpen && !settingsOpen && !keysOpen && !quitOpen && tab == T_SEARCH && pages.empty() && !npOpen) { sq += e.text.text; typed(); sRow = 0;
      } else if (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN) {
        int ww = W, wh = H; SDL_GetWindowSize(win, &ww, &wh); if (ww < 1) ww = W; if (wh < 1) wh = H;
        float lx = (e.type == SDL_MOUSEMOTION ? e.motion.x : e.button.x) * (float)W / ww, ly = (e.type == SDL_MOUSEMOTION ? e.motion.y : e.button.y) * (float)H / wh;
        bool moved = (int)lx != mouseX || (int)ly != mouseY; mouseX = (int)lx; mouseY = (int)ly;
        if (e.type == SDL_MOUSEBUTTONDOWN || moved) {
          for (int i = (int)hits.size() - 1; i >= 0; i--) {
            auto& h = hits[i]; SDL_Point p{mouseX, mouseY};
            if (SDL_PointInRect(&p, &h.r)) { auto f = h.f; hits.clear(); f(); if (e.type == SDL_MOUSEBUTTONDOWN) doCmd(Cmd::Ok); break; }
          }
        }
      } else if (e.type == SDL_MOUSEWHEEL) {
        hits.clear(); for (int k = 0; k < 2; k++) doCmd(e.wheel.y > 0 ? Cmd::Up : Cmd::Down);
      }
    }
    if (script && stepAt < steps.size() && frameNo - lastStepFrame > 25) {
      const std::string& s = steps[stepAt++]; lastStepFrame = frameNo;
      if (s == "R") doCmd(Cmd::Right); else if (s == "L") doCmd(Cmd::Left); else if (s == "U") doCmd(Cmd::Up); else if (s == "D") doCmd(Cmd::Down);
      else if (s == "OK") doCmd(Cmd::Ok); else if (s == "B") doCmd(Cmd::Back);
      else if (s.rfind("TAB", 0) == 0) { pages.clear(); setTab(atoi(s.c_str() + 3)); navSel = tab; inNav = false; }
      else if (s == "NAV") inNav = true;
      else if (s == "PLAY") { Song t; t.id = "x1"; t.title = "Test song"; t.artist = "Artist"; t.cover = "al3"; t.albumId = "al3"; t.duration = 60; player.play({t}, 0); }
      else if (s == "NP") doCmd(Cmd::Red);
      else if (s == "SEEK") player.seekBy(20); else if (s == "PAUSE") player.toggle();
      else if (s == "LOG") fprintf(stderr, "LOG t=%u playing=%d flac=%d loading=%d el=%.1f err=%s\n", SDL_GetTicks(), (int)player.playing, (int)player.flacOn, (int)player.loading, player.elapsed(), player.error.c_str());
      else if (s == "WAIT") SDL_Delay(getenv("WAITMS") ? atoi(getenv("WAITMS")) : 150);
      else if (s == "KEYS") { keysOpen = true; }
#ifndef COUCHTUNES_WEBOS
      else if (s == "KEYTAB") { keysTab = 1; padKind = 2; } else if (s == "KEYTABX") { keysTab = 1; padKind = 1; }
#endif
      else if (s == "SYM") { skMode = 1; }
      else if (s == "DARK") { darkTheme = !darkTheme; setTheme(darkTheme); makeBackground(); }
    }
#ifndef COUCHTUNES_WEBOS
    if (padPoll(win)) lastInT = SDL_GetTicks();
    if (needTextScale) { needTextScale = false; applyTextScale(); }
#endif
    Uint32 now = SDL_GetTicks(); float dt = (now - last) / 1000.0f; last = now; if (dt > 0.1f) dt = 0.1f;
    fpsN++; if (now - fpsT >= 1000) { fps = fpsN; fpsN = 0; fpsT = now; }
    gdt = dt; textBudget = 3; pumpMain(); pumpCovers(); player.update();
    if (const Song* cs = player.cur()) { static std::string lastCur; if (lastCur != cs->id) { lastCur = cs->id; askCover(cs->cover, 641, false); } }   // the player cover is ready before it is opened
    { static std::string lastPre; const Song* cs = player.cur();   // neighbours too: their cover and lyrics are ready before skipping
      if (cs && !cs->radio && lastPre != cs->id) { lastPre = cs->id;
        for (int d = -1; d <= 1; d++) { int j = player.idx + d; if (j < 0 || j >= (int)player.queue.size()) continue; const Song& n = player.queue[j];
          if (n.radio) continue; if (d) askCover(n.cover, 641, false); lyAsk(n.id, n.artist, n.title); } } }
    bool idleNow = signedIn && !loginOpen && frameNo > 60 && coversPending.load() == 0;   // extra preparation only once the covers on screen have arrived
    if (idleNow) prewarm();
    if (idleNow && frameNo % 2 == 1) {   // the lyrics of the playing song: build the layout and render the lines near the current one, so opening the lyrics view does not stall
      const Song* cs = player.cur(); auto it = cs && !cs->radio ? lyrics.find(cs->id) : lyrics.end();
      if (it != lyrics.end() && it->second.state == 2 && !it->second.lines.empty()) {
        if (lyv.id != cs->id) lyBuild(*cs, it->second);
        else {
          const Lyr& L = it->second; double tt = player.elapsed() + L.offset; int cur = 0;
          if (L.synced) { for (int i = 0; i < (int)L.lines.size(); i++) if (L.lines[i].t <= tt) cur = i; else break; }
          Font* lf = F(37, 2); int made = 0;
          for (auto& r : lyv.rows) { if (made >= 2) break; if (r.kind != 0 || r.i < cur - 3 || r.i > cur + 9) continue;
            for (auto& w : r.wrap) { size_t b0 = textCache.size(); text(lf, w, SDL_Color{255, 255, 255, 255}, 0); if (textCache.size() != b0) made++; } }
        }
      }
    }
    if (idleNow && frameNo % 2 == 0) {   // render the card texts of every row ahead of time (shaping Arabic and Latin text is slow on the TV), a few per frame
      int budget = 3; Font* ft = F(22, 0); Font* fs = F(20, 0); Font* fr = F(30, 2);
      for (auto& row : rows) { if (budget <= 0) break; size_t b0 = textCache.size(); text(fr, row.title, TH.fg, 0); if (textCache.size() != b0) budget--;
        int n = std::min<int>(10, (int)row.feed->items.size());
        for (int i = 0; i < n && budget > 0; i++) { auto& c = row.feed->items[i]; b0 = textCache.size(); text(ft, c.title, TH.fg, 236); if (textCache.size() != b0) budget--; b0 = textCache.size(); text(fs, c.sub, TH.fg3, 236); if (textCache.size() != b0) budget--; } }
    }
    if (idleNow && frameNo % 12 == 0) for (auto& row : rows) { int n = std::min<int>(9, (int)row.feed->items.size()); for (int i = 0; i < n; i++) askCover(row.feed->items[i].cover, 360, row.feed->items[i].kind == 'r'); }   // the first cards of every Listen now row load before they are scrolled to

    hits.clear();
    SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
    SDL_RenderCopy(R, bgTex, nullptr, nullptr);
    {
      auto drawTab = [&] { if (tab == T_LISTEN) drawListen(dt); else if (tab == T_FAV) drawFav(dt); else if (tab == T_SEARCH) drawSearch(dt); else drawLibView(lib, dt); };
      float pe = 1; if (pa.active) { pe = pa.tw.get(nowSec()); if (nowSec() - pa.tw.t0 > pa.tw.dur) pa.active = false; }
      if (!pa.active) { if (!pages.empty()) drawPage(pages.back(), dt, pages.size() - 1); else drawTab(); }
      else {
        // pages slide over the one below like a stack: the page below drifts left and dims, the top one carries a soft shadow
        bool push = pa.dir > 0; float covered = push ? pe : 1 - pe;
        int underX = -(int)(0.22f * W * covered), topX = push ? (int)((1 - pe) * W) : (int)(pe * W);
        { SDL_Rect vp{underX, 0, W - underX, H}; SDL_RenderSetViewport(R, &vp);
          if (push) { if (pages.size() >= 2) drawPage(pages[pages.size() - 2], dt, pages.size() - 2); else drawTab(); }
          else { if (!pages.empty()) drawPage(pages.back(), dt, pages.size() - 1); else drawTab(); }
          SDL_RenderSetViewport(R, nullptr); }
        hits.clear();
        fillA(0, 0, W, H, {0, 0, 0, 255}, (int)(70 * covered));
        { SDL_Rect vp{topX, 0, W - topX, H}; SDL_RenderSetViewport(R, &vp);
          shadowCss(0, 0, W, H, W, H, 0, 70, (int)(120 * (push ? pe : 1 - pe * 0.4f)));
          SDL_RenderCopy(R, bgTex, nullptr, nullptr);
          if (push) drawPage(pages.back(), dt, pages.size() - 1); else drawPage(pa.leaving, dt, (size_t)-1);
          SDL_RenderSetViewport(R, nullptr); }
        if (!push) hits.clear();
      }
      drawNav(dt);
    }
    npE += ((npOpen ? 1.f : 0.f) - npE) * std::min(1.0f, dt * 11); if (npOpen && npE > 0.998f) npE = 1; if (!npOpen && npE < 0.004f) { npE = 0; if (npMode) resetNpModes(); }
    if (npE > 0) {   // the player slides up over the page like the original's panel
      if (npOpen) hits.clear();
      int dy = (int)((1 - npE) * H * 1.02f);
      if (dy > 0) { SDL_Rect vp{0, dy, W, H - dy}; SDL_RenderSetViewport(R, &vp); }
      drawNow(dt);
      if (dy > 0) SDL_RenderSetViewport(R, nullptr);
    }
    if (loginOpen) { hits.clear(); SDL_RenderCopy(R, bgTex, nullptr, nullptr); drawLogin(dt); }
    else drawSettings(dt);
    drawKeys(dt); drawQuit(dt);
    if (splashTex) {   // same red note splash the TV shows while launching, held a moment, then fading out
      // the splash stays until the first screen is complete (data, covers and text), at least 0.9 s and at most 8 s
      Uint32 nowT = SDL_GetTicks();
      if (!splashRelease) {   // (at least 1.9 s)
        bool ready = loginOpen || (signedIn && !rows.empty() && !rows[0].feed->items.empty() && coversPending.load() == 0 && frameNo - textDeferredFrame > 4);
        if ((ready && nowT - splashT0 > 1900) || nowT - splashT0 > 8000) splashRelease = nowT;
      }
      float a = !splashRelease ? 1.f : 1.f - (nowT - splashRelease) / 400.f;
      if (a <= 0) { SDL_DestroyTexture(splashTex); splashTex = nullptr; }
      else { SDL_SetTextureAlphaMod(splashTex, (Uint8)(255 * a)); SDL_SetTextureBlendMode(splashTex, SDL_BLENDMODE_BLEND); SDL_RenderCopy(R, splashTex, nullptr, nullptr); }
    }
    if (SDL_GetTicks() < toastUntil) {
      int tw = textW(F(26, 1), toast) + 60; rr((W - tw) / 2, 940, tw, 64, 32, {30, 30, 32, 255}, 230); drawText(F(26, 1), toast, W / 2, 981, {255, 255, 255, 255}, 0, 1);
    }
    if (!audioOk || !(mixFlags & MIX_INIT_MP3)) drawText(F(20, 0), std::string(audioOk ? "" : "audio device failed. ") + ((mixFlags & MIX_INIT_MP3) ? "" : "mp3 decoder missing"), 20, H - 16, {250, 36, 60, 255});
    if (perfShow) { static float worst = 0, avg = 0; static Uint32 wT = 0; float ft = dt * 1000.f; avg += (ft - avg) * 0.05f; if (ft > worst || SDL_GetTicks() - wT > 2000) { worst = ft; wT = SDL_GetTicks(); }
      char pb[120]; snprintf(pb, sizeof pb, "%d fps   %.0f ms avg   %.0f ms worst   covers loading %d%s", fps, avg, worst, coversPending.load(), gThrottled ? "   idle" : ""); int tw = textW(F(20, 1), pb) + 28; rr(W - tw - 20, 16, tw, 40, 12, {0, 0, 0, 255}, 170); drawText(F(20, 1), pb, W - tw - 6, 43, {255, 255, 255, 255}); }
    if (getenv("COUCHTUNES_DEBUG")) drawText(F(18, 0), std::to_string(fps) + " fps  " + lastKey, W - 20, H - 14, TH.fg2, 0, 2);
    SDL_RenderPresent(R);
    frameNo++;
    if (!shot) {   // idle: nothing pressed for a while and nothing that needs smooth motion on screen, so sleep (any key wakes it at once)
      bool smooth = splashTex || coversPending.load() > 0 || frameNo - textDeferredFrame < 30 || (npE > 0 && (npMode == 2 || player.radioOn)) || SDL_GetTicks() < toastUntil || loginOpen || gWave;
      gWave = false; gThrottled = false;
      if (!smooth && SDL_GetTicks() - lastInT > 2500) { gThrottled = true; SDL_Event ev; if (SDL_WaitEventTimeout(&ev, 90)) SDL_PushEvent(&ev); }
    }
    if (shot && frameNo >= shotFrames && (!script || stepAt >= steps.size())) { savePng(shot); quitReq = true; }
    if (shot) SDL_Delay(16);
  }
  player.stopMusic();
  Mix_CloseAudio(); IMG_Quit(); SDL_Quit(); curl_global_cleanup();
  _exit(0);
}
