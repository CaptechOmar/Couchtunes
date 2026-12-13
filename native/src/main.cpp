// Couchtunes native: a C++/SDL2 client for Navidrome / Subsonic servers for LG webOS (and desktop, for development).
// Draws everything itself, so there is no browser engine in the way.
#include <SDL.h>
#include <SDL_image.h>
#include <SDL_mixer.h>
#include <unistd.h>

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

struct Card { char kind = 'a'; std::string id, title, sub, cover; };     // a album, r artist, p playlist
struct Song { std::string id, title, artist, album, albumId, cover; int duration = 0, track = 0; bool starred = false; };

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
static Font* F(int px, int weight = 0) {
  std::string k = std::to_string(px) + "/" + std::to_string(weight);
  auto it = fonts.find(k); if (it != fonts.end()) return it->second;
  static const char* names[3] = {"Inter-Regular.ttf", "Inter-SemiBold.ttf", "Inter-Bold.ttf"};
  Font* f = fontOpen(fontDir + names[weight], px);
  static const int arW[3] = {400, 600, 700};   // Arabic text uses Playpen Sans Arabic, at the weight of the style
  Font* fb = fontOpen(fontDir + "PlaypenSansArabic.ttf", px, arW[weight]);
  if (!f) f = fb;
  if (f && fb && f != fb) fontSetFallback(f, fb);
  return fonts[k] = f;
}

struct Tex { SDL_Texture* t = nullptr; SDL_Texture* blur = nullptr; int w = 0, h = 0; int used = 0; };

static std::map<std::string, Tex> textCache;
static Tex text(Font* f, const std::string& s, SDL_Color c, int maxW = 0) {
  if (s.empty() || !f) return {};
  std::string k = std::to_string((uintptr_t)f) + "|" + std::to_string(maxW) + "|" + std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b) + "|" + s;
  auto it = textCache.find(k);
  if (it != textCache.end()) return it->second;
  if (textCache.size() > 900) { for (auto& e : textCache) SDL_DestroyTexture(e.second.t); textCache.clear(); }
  std::string base = s, shown = s;
  SDL_Surface* sf = renderText(f, shown, c);
  while (sf && maxW && sf->w > maxW && !base.empty()) {
    SDL_FreeSurface(sf);
    size_t n = base.size() - 1;
    while (n > 0 && (base[n] & 0xC0) == 0x80) n--;
    base.resize(n);
    while (!base.empty() && base.back() == ' ') base.pop_back();
    shown = base + "\xE2\x80\xA6";
    sf = renderText(f, shown, c);
  }
  if (!sf) return {};
  Tex t; t.t = SDL_CreateTextureFromSurface(R, sf); t.w = sf->w; t.h = sf->h;
  SDL_SetTextureBlendMode(t.t, SDL_BLENDMODE_BLEND);
  SDL_FreeSurface(sf);
  textCache[k] = t;
  return t;
}
static int textW(Font* f, const std::string& s) { return text(f, s, {255, 255, 255, 255}).w; }
// y is the text baseline; align: 0 left, 1 centre, 2 right
static void drawText(Font* f, const std::string& s, int x, int base, SDL_Color c, int maxW = 0, int align = 0, int alpha = 255) {
  Tex t = text(f, s, c, maxW);
  if (!t.t) return;
  int dx = align == 1 ? x - t.w / 2 : (align == 2 ? x - t.w : x);
  SDL_Rect d{dx, base - f->ascent - 1, t.w, t.h};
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

struct CoverData { SDL_Surface* sf = nullptr; SDL_Surface* tiny = nullptr; };
static std::mutex coverMu;
static std::map<std::string, CoverData> coverReady;
static std::set<std::string> coverAsked;
static std::map<std::string, Tex> coverTex;

// Average the cover down to 64x36 and blur it a few times; stretched with linear filtering it makes a smooth background.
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
static std::string coverKey(const std::string& id, int size, bool round) { return id + "#" + std::to_string(size) + (round ? "c" : "r"); }
static void askCover(const std::string& id, int size, bool circle) {
  if (id.empty()) return;
  std::string k = coverKey(id, size, circle);
  if (coverAsked.count(k)) return;
  coverAsked.insert(k);
  pool.push([=] {
    std::string body; CoverData cd;
    if (httpGet(apiUrl("getCoverArt", "id=" + urlEnc(id) + "&size=" + std::to_string(size)), body)) {
      SDL_Surface* raw = IMG_Load_RW(SDL_RWFromConstMem(body.data(), (int)body.size()), 1);
      if (raw) {
        SDL_Surface* s = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ARGB8888, 0); SDL_FreeSurface(raw);
        if (s) {
          if (size >= 500) {   // a tiny copy, stretched over the screen, becomes the blurred Now Playing background
            cd.tiny = blurredTiny(s);
          }
          roundCorners(s, circle ? std::min(s->w, s->h) / 2.0f : std::min(s->w, s->h) * 0.06f);
          cd.sf = s;
        }
      }
    }
    std::lock_guard<std::mutex> l(coverMu);
    coverReady[k] = cd;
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

// ---------------------------------------------------------------- player

struct Player {
  std::vector<Song> queue, orig; int idx = -1;
  Mix_Music* mus = nullptr; std::string data;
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
  void stopMusic() { if (mus) { Mix_HaltMusic(); Mix_FreeMusic(mus); mus = nullptr; } data.clear(); playing = paused = false; }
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
  void start(int i) {
    if (i < 0 || i >= (int)queue.size()) { stopMusic(); idx = -1; loading = false; return; }
    stopMusic(); idx = i; loading = true; error.clear();
    int my = ++token; std::string id = queue[i].id;
    pool.push([this, my, id] {
      std::string body; long code = 0;
      bool ok = httpGet(apiUrl("stream", "id=" + urlEnc(id) + "&format=mp3&maxBitRate=320"), body, &code);
      postMain([this, my, ok, code, body = std::move(body)]() mutable {
        if (my != token) return;
        loading = false;
        if (!ok) { error = "Could not load the song (" + std::to_string(code) + ")"; return; }
        data = std::move(body);
        mus = Mix_LoadMUS_RW(SDL_RWFromConstMem(data.data(), (int)data.size()), 0);
        if (!mus) error = std::string("Cannot play this format: ") + Mix_GetError();
        else if (Mix_PlayMusic(mus, 1) != 0) error = std::string("Audio error: ") + Mix_GetError();
        else { playing = true; paused = false; startedAt = SDL_GetTicks(); pausedTotal = 0; }
      });
    });
  }
  void update() {
    if (playing && !paused && !Mix_PlayingMusic()) {
      playing = false;
      if (repeat == 2) start(idx);
      else if (idx + 1 < (int)queue.size()) start(idx + 1);
      else if (repeat == 1) start(0);
      else { idx = idx; }
    }
  }
  void toggle() {
    if (!playing) return;
    if (paused) { Mix_ResumeMusic(); pausedTotal += SDL_GetTicks() - pausedAt; paused = false; }
    else { Mix_PauseMusic(); pausedAt = SDL_GetTicks(); paused = true; }
  }
  void next() { if (idx >= 0) start(idx + 1 < (int)queue.size() ? idx + 1 : (repeat == 1 ? 0 : -1)); }
  void prev() { if (idx >= 0) start(elapsed() > 4 ? idx : std::max(0, idx - 1)); }
  void seekBy(double d) {
    if (!playing || !mus) return;
    double pos = std::max(0.0, elapsed() + d); const Song* c = cur(); if (c && c->duration && pos > c->duration - 1) pos = c->duration - 1;
    if (Mix_SetMusicPosition(pos) == 0) {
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

// ---------------------------------------------------------------- UI state

enum Tab { T_LISTEN, T_NOW, T_LIB, T_FAV };
static int tab = T_LISTEN, navSel = 0;
static bool npOpen = false; static float npE = 0;
static bool inNav = false, quitReq = false;
static std::string toast; static Uint32 toastUntil = 0;
static void say(const std::string& s) { toast = s; toastUntil = SDL_GetTicks() + 2400; }

enum class Cmd { None, Left, Right, Up, Down, Ok, Back, PlayPause, Next, Prev };
struct Hit { SDL_Rect r; std::function<void()> f; };
static std::vector<Hit> hits;
static void addHit(int x, int y, int w, int h, std::function<void()> f) { hits.push_back({{x, y, w, h}, std::move(f)}); }

// ---- Listen now
struct Row { std::string title; std::shared_ptr<CardFeed> feed; float x = 0; };
static std::vector<Row> rows; static int lr = 0, lc = 0; static float listenScroll = 0;

// ---- Library and Favorites
struct Section { std::string label, genre; char type; std::shared_ptr<CardFeed> cf; std::shared_ptr<SongFeed> sf; };
struct LibView { bool fav = false; std::vector<Section> secs; int side = 0; bool grid = false; int sel = 0, col = 0; float scroll = 0, sideScroll = 0; };
static LibView lib, fav;
static void ensureSection(LibView& v, int i) {
  Section& s = v.secs[i];
  if (s.cf || s.sf) return;
  switch (s.type) {
    case 'a': s.cf = v.fav ? starredCards(false) : albumFeed("newest"); break;
    case 'r': s.cf = v.fav ? starredCards(true) : artistFeed(); break;
    case 's': s.sf = v.fav ? starredSongs() : songFeed(); break;
    case 'p': s.cf = playlistFeed(); break;
    case 'g': s.cf = albumFeed("byGenre", "&genre=" + urlEnc(s.genre)); break;
  }
  if (s.cf) feedMore(s.cf); if (s.sf) feedMore(s.sf);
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

// ---- pages (album, artist, playlist) opened on top of a tab
struct Page { char kind = 'a'; Card card; std::vector<Song> songs; std::vector<Card> cards; bool loaded = false; int focus = 2, col = 0; float scroll = 0; std::string meta; std::vector<std::string> titleLines, subLines; int dur = 0; };
static std::vector<Page> pages;

static void openCard(const Card& c) {
  Page p; p.kind = c.kind; p.card = c;
  p.focus = c.kind == 'r' ? 0 : 2;
  p.titleLines = wrapText(F(52, 2), c.title, 1000, 2);
  pages.push_back(p);
  std::string id = c.id; char kind = c.kind;
  pool.push([id, kind] {
    std::string err; Page res; res.loaded = true;
    if (kind == 'a') {
      J r = apiCall("getAlbum", "id=" + urlEnc(id), &err); if (!err.empty()) { postMain([err] { status = err; }); return; }
      const J& a = r["album"];
      for (auto* s : a["song"].list()) if (s->t == J::Obj) res.songs.push_back(songOf(*s));
      res.card.sub = a["artist"].str();
      std::string g = a["genre"].str(); int y = (int)a["year"].num();
      res.meta = g + (g.size() && y ? " \xC2\xB7 " : "") + (y ? std::to_string(y) : "");
      res.dur = (int)a["duration"].num();
    } else if (kind == 'p') {
      J r = apiCall("getPlaylist", "id=" + urlEnc(id), &err); if (!err.empty()) { postMain([err] { status = err; }); return; }
      for (auto* s : r["playlist"]["entry"].list()) if (s->t == J::Obj) res.songs.push_back(songOf(*s));
    } else {
      J r = apiCall("getArtist", "id=" + urlEnc(id), &err); if (!err.empty()) { postMain([err] { status = err; }); return; }
      for (auto* a : r["artist"]["album"].list()) if (a->t == J::Obj) res.cards.push_back(cardAlbum(*a));
    }
    postMain([id, res]() mutable {
      for (auto& p : pages) if (p.card.id == id && !p.loaded) {
        p.songs = res.songs; p.cards = res.cards; p.loaded = true; p.meta = res.meta; p.dur = res.dur;
        if (!res.card.sub.empty()) p.card.sub = res.card.sub;
        if (p.kind == 'a') { p.subLines = wrapText(F(40, 1), p.card.sub, 1000, 2); }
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
  int tgt = inNav ? navSel : (tab < 4 ? tab : 0);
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
    drawText(F(titlePx - 2, 0), c.sub, tx, y + cover + (titlePx > 21 ? 65 : 63), TH.fg3, cover, circle ? 1 : 0);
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
static void drawSongRow(const Song& s, int x, int y, int w, int h, bool foc, int heartFocus, bool showAlbum, int num, bool playingNow) {
  float fa = anim("s" + std::to_string(animCtx) + s.id, foc);
  bool hi = fa > 0.5f;
  if (fa > 0.01f) { int gx = (int)(w * 0.0125f * fa + 0.5f), gy = (int)(h * 0.0125f * fa + 0.5f); shadowCss(x - gx, y - gy, w + 2 * gx, h + 2 * gy, (int)(w * 1.025f), (int)(h * 1.025f), 10, 32, (int)(71 * fa)); rr(x - gx, y - gy, w + 2 * gx, h + 2 * gy, 18, TH.focus, (int)(255 * fa)); }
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
  int right = x + w - (num >= 0 ? 55 : 48);
  drawText(F(26, 0), s.title, tx, cy - 2, playingNow ? ACCENT : tc, (showAlbum ? 520 : right - tx - 260));
  drawText(F(21, 0), s.artist, tx, cy + 26, sc, showAlbum ? 520 : right - tx - 260);
  if (showAlbum) drawText(F(24, 0), s.album, x + 674, cy + 8, TH.fg2, 450);
  int hx = right - 4 - 62, dx = hx - 42;
  drawText(F(24, 0), mmss(s.duration), dx, cy + 8, TH.fg2, 0, 2);
  bool hf = foc && heartFocus == 1;
  if (hf) rr(hx - 26, cy - 26, 52, 52, 14, {0, 0, 0, 255}, 22);
  icon(s.starred ? icons::HeartFill : icons::Heart, hx, cy, 32, s.starred ? ACCENT : sc);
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
  for (int i = 0; i < n; i++) {
    int y = 176 + i * 65 - ssy + (i >= fixedN ? 64 : 0);
    if (i == fixedN) drawText(F(20, 1), "GENRE", 90, y - 28, TH.fg3);
    bool foc = i == v.side && !inNav;
    float fa = anim("side" + std::to_string(i), foc && !v.grid), fb = anim("sideb" + std::to_string(i), foc && v.grid);
    if (fa > 0.01f) { shadowCss(68, y, 382, 62, 382, 62, 8, 24, (int)(64 * fa)); rr(68, y, 382, 62, 14, TH.focus, (int)(255 * fa)); }
    if (fb > 0.01f) rr(68, y, 382, 62, 14, {255, 255, 255, 255}, (int)((darkTheme ? 26 : 90) * fb));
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
    drawGrid(s.cf->items, s.cf, 500, 233, 5, 276, 359, 250, v.sel, v.grid && !inNav, v.scroll, dt, s.label, 500, 110,
             [&v](int i) { v.grid = true; v.sel = i; inNav = false; }, isRound && !v.fav);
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

static void drawPage(Page& p, float dt) {
  size_t pi = pages.size() - 1;
  animCtx = 5000 + (int)pages.size();
  if (p.kind == 'r') {
    int cols = 6;
    SDL_Rect clip{0, 100, W, H - 100}; SDL_RenderSetClipRect(R, &clip);
    float want = p.focus >= cols ? (p.focus / cols) * 359 - 40 : 0; p.scroll += (want - p.scroll) * std::min(1.0f, dt * 12); int sy = (int)p.scroll;
    drawCover(p.card.cover, 68, 150 - sy, 220, 220, 360, true);
    drawText(F(56, 2), p.card.title, 330, 250 - sy, TH.fg, 1400);
    drawText(F(28, 0), p.card.sub, 330, 300 - sy, TH.fg2);
    drawText(F(30, 2), "Albums", 68, 450 - sy, TH.fg);
    for (int i = 0; i < (int)p.cards.size(); i++) {
      int x = 68 + (i % cols) * 276, y = 480 + (i / cols) * 359 - sy;
      if (y > H || y + 359 < 100) continue;
      bool foc = !inNav && i == p.focus;
      cardAt(p.cards[i], x, y, 250, animC(p.cards[i], foc), 22);
      int ii = i; addHit(x, y, 250, 250, [pi, ii] { if (pi < pages.size()) { pages[pi].focus = ii; inNav = false; } });
    }
    if (!p.loaded) drawText(F(26, 0), "Loading\xE2\x80\xA6", 68, 520, TH.fg3);
    SDL_RenderSetClipRect(R, nullptr);
    return;
  }
  // album or playlist
  drawCover(p.card.cover, 68, 154, 615, 615, 640, false, 14);
  int rowH = 95, top0 = 590;
  float want = 0; (void)top0;
  int sy = (int)p.scroll;
  SDL_Rect clip{700, 110, W - 700, H - 110}; SDL_RenderSetClipRect(R, &clip);
  int x = 758, base = 192 - sy;
  for (size_t i = 0; i < p.titleLines.size(); i++) { drawText(F(52, 2), p.titleLines[i], x, base, TH.fg, 1020); if (i + 1 < p.titleLines.size()) base += 58; }
  if (p.kind == 'a') {
    auto lines = wrapText(F(40, 1), p.card.sub, 1000, 2);
    base += 62;
    for (size_t i = 0; i < lines.size(); i++) { drawText(F(40, 1), lines[i], x, base, TH.fg3, 1020); if (i + 1 < lines.size()) base += 52; }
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
    int bx = 68 + textW(F(30, 2), "Songs") + 36;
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
    case Cmd::Right: if (favSec == 0) { if (favIdx < 1) favIdx++; } else if (favSec == 1) { if (favCol < 1) favCol++; } else if (favIdx % FAV_COLS < FAV_COLS - 1 && favIdx + 1 < n) favIdx++; break;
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
      else if (favSec == 1) { if (favCol == 1) starSong(favd.songs[favIdx]); else player.play(std::vector<Song>(favd.songs.begin() + favIdx, favd.songs.end()), 0); }
      else openCard(favSec == 2 ? favd.albums[favIdx] : favd.artists[favIdx]);
      break;
    case Cmd::Back: inNav = true; break;
    default: break;
  }
}

static int npCol2 = 0;
static int npRow = 1, npCol = 2;
// one of the player's buttons: a soft white square when focused, or a light key when switched on (Shuffle, Repeat, Lyrics, Up next)
static void npButton(const std::string& key, icons::Id id, int cx, int cy, int box, int iconSz, bool focused, bool key_, bool on, SDL_Color ic, int iconAlpha) {
  float fa = anim("npk" + key, focused);
  SDL_Color white{255, 255, 255, 255};
  int r = key_ ? 10 : 20;
  if (key_ && on) {
    int rr_ = 10 + (int)(6 * fa);   // switched on: rounder when hovered or focused
    rr(cx - box / 2, cy - box / 2, box, box, rr_, {180, 187, 189, 255}, 255);
    ic = {42, 50, 53, 255}; iconAlpha = 255;
  } else if (fa > 0.01f) rr(cx - box / 2, cy - box / 2, box, box, r, white, (int)(56 * fa));
  icon(id, cx, cy, iconSz, ic, iconAlpha);
}
static void drawNow(float dt) {
  (void)dt;
  const Song* s = player.cur();
  fillA(0, 0, W, H, {40, 40, 44, 255});
  Tex* c = s ? coverGet(s->cover, 640) : nullptr;
  if (c && c->blur) { SDL_Rect d{0, 0, W, H}; SDL_RenderCopy(R, c->blur, nullptr, &d); }
  fillA(0, 0, W, H, {0, 0, 0, 255}, 70);
  SDL_Color white{255, 255, 255, 255};
  { float fa = anim("npback", npRow == -1);
    if (fa > 0.01f) rr(56 - 30, 56 - 30, 60, 60, 20, white, (int)(56 * fa));
    icon(icons::ChevDown, 56, 56, 34, white);
    addHit(16, 16, 80, 80, [] { npRow = -1; }); }
  if (!s) { drawText(F(36, 1), "Nothing is playing", W / 2, H / 2, white, 0, 1, 200); return; }
  // the cover grows to full size when music plays and shrinks a little when paused, with a small bounce
  bool running = player.playing && !player.paused;
  float sc = spr("npart", running ? 1.0f : 0.86f, 170, 15);
  float pf = std::max(0.f, std::min(1.f, (sc - 0.86f) / 0.14f));
  int aw = (int)(584 * sc), ax = 630 - aw / 2, ay = 557 - aw / 2;
  shadowCss(ax, ay, aw, aw, 584, 584, 14, 36, (int)(89 * (1 - pf)));
  shadowCss(ax, ay, aw, aw, 584, 584, 30, 80, (int)(127 * pf));
  drawCover(s->cover, ax, ay, aw, aw, 640, false, 20);
  drawText(F(44, 2), s->title, 998, 396, white, 760);
  drawText(F(32, 0), s->artist, 998, 442, white, 760, 0, 190);
  drawText(F(26, 0), s->album, 998, 479, white, 760, 0, 140);
  double e = player.elapsed(); double d = s->duration > 0 ? s->duration : 1;
  drawText(F(22, 0), mmss(e), 998, 520, white, 0, 0, 180); drawText(F(22, 0), mmss(d), 1748, 520, white, 0, 2, 180);
  int bx = 1053, bw = 640, by = 506;
  float th = spr("npbar", npRow == 0 ? 21.f : 12.f, 520, 26);   // swells when focused, with a hint of overshoot
  int bh = std::max(4, (int)th); rr(bx, by + 7 - bh / 2, bw, bh, bh / 2, white, 64);
  int fw = (int)(bw * std::min(1.0, e / d)); if (fw > 0) rr(bx, by + 7 - bh / 2, std::max(fw, bh), bh, bh / 2, white, 255);
  addHit(bx, by - 14, bw, 40, [] { npRow = 0; });
  SDL_Color dim{255, 255, 255, 255};
  struct B { icons::Id id; int x, box, sz; bool key, on; int a; };
  B bs[5] = {{icons::Shuffle, 1028, 50, 33, true, player.shuffle, 166}, {icons::Prev, 1174, 97, 69, false, false, 255},
             {player.paused || !player.playing ? icons::Play : icons::Pause, 1347, 113, 84, false, false, 255},
             {icons::Next, 1521, 97, 69, false, false, 255}, {player.repeat == 2 ? icons::Repeat1 : icons::Repeat, 1669, 50, 33, true, player.repeat != 0, 166}};
  for (int i = 0; i < 5; i++) {
    npButton("c" + std::to_string(i), bs[i].id, bs[i].x, 616, bs[i].box, bs[i].sz, npRow == 1 && npCol == i, bs[i].key, bs[i].on, dim, bs[i].a);
    int ii = i; addHit(bs[i].x - 48, 568, 96, 96, [ii] { npRow = 1; npCol = ii; });
  }
  icons::Id ids[3] = {s->starred ? icons::HeartFill : icons::Heart, icons::Quote, icons::List};
  int xs2[3] = {1027, 1099, 1171};
  for (int i = 0; i < 3; i++) {
    npButton("r" + std::to_string(i), ids[i], xs2[i], 727, 50, 33, npRow == 2 && npCol2 == i, i > 0, false, (i == 0 && s->starred) ? SDL_Color{255, 90, 110, 255} : white, 255);
    int ii = i; addHit(xs2[i] - 36, 691, 72, 72, [ii] { npRow = 2; npCol2 = ii; });
  }
  if (player.loading) drawText(F(24, 0), "Loading\xE2\x80\xA6", 998, 790, white, 0, 0, 180);
  if (!player.error.empty()) drawText(F(24, 0), player.error, 998, 790, {255, 140, 150, 255}, 760);
}

// ---------------------------------------------------------------- input

static std::string lastKey;
static Cmd cmdOf(const SDL_Keysym& k) {
  lastKey = std::string(SDL_GetKeyName(k.sym)) + " (" + std::to_string((int)k.sym) + ")";
  if (k.scancode == SDL_SCANCODE_AC_BACK || (int)k.scancode == 482) return Cmd::Back;
  switch (k.sym) {
    case SDLK_LEFT: return Cmd::Left; case SDLK_RIGHT: return Cmd::Right; case SDLK_UP: return Cmd::Up; case SDLK_DOWN: return Cmd::Down;
    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SELECT: return Cmd::Ok;
    case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_AC_BACK: case 461: return Cmd::Back;
    case SDLK_SPACE: case SDLK_AUDIOPLAY: case SDLK_MEDIASELECT: return Cmd::PlayPause;
    case SDLK_AUDIONEXT: case SDLK_AUDIOFASTFORWARD: return Cmd::Next;
    case SDLK_AUDIOPREV: case SDLK_AUDIOREWIND: return Cmd::Prev;
    default: break;
  }
  return Cmd::None;
}

static void setTab(int t) {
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
      if (c == Cmd::Ok && navSel >= 4) { say(navSel == 4 ? "Search is coming soon" : "Settings are coming soon"); break; }
      if (navSel == T_NOW) { setTab(T_NOW); break; }
      if (navSel < 4 && (c == Cmd::Ok || navSel != tab || !pages.empty())) { if (navSel != tab || c == Cmd::Ok) pages.clear(); setTab(navSel); }
      inNav = false;
      break;
    case Cmd::Back:
      if (!pages.empty()) pages.pop_back();
      else if (SDL_GetTicks() < exitArmUntil) quitReq = true;
      else { exitArmUntil = SDL_GetTicks() + 2500; say("Press Back again to exit"); }
      break;
    default: break;
  }
}

static void playFromPage(Page& p, bool shuf) { if (!p.songs.empty()) player.play(p.songs, shuf ? (int)(player.rng() % p.songs.size()) : 0, shuf); }

static void pageCmd(Page& p, Cmd c) {
  if (p.kind == 'r') {
    int cols = 6, n = (int)p.cards.size();
    switch (c) {
      case Cmd::Left: if (p.focus % cols) p.focus--; break;
      case Cmd::Right: if (p.focus % cols < cols - 1 && p.focus + 1 < n) p.focus++; break;
      case Cmd::Up: if (p.focus >= cols) p.focus -= cols; else inNav = true; break;
      case Cmd::Down: if (p.focus + cols < n) p.focus += cols; break;
      case Cmd::Ok: if (p.focus < n) openCard(p.cards[p.focus]); break;
      case Cmd::Back: pages.pop_back(); break;
      default: break;
    }
    return;
  }
  int n = (int)p.songs.size();
  switch (c) {
    case Cmd::Up: if (p.focus >= 3) p.focus--; else if (p.focus == 2) p.focus = 0; else inNav = true; p.col = 0; break;
    case Cmd::Down: if (p.focus < 2 && n) p.focus = 2; else if (p.focus >= 2 && p.focus - 2 + 1 < n) p.focus++; p.col = 0; break;
    case Cmd::Left: if (p.focus == 1) p.focus = 0; else if (p.focus >= 2 && p.col > 0) p.col--; else if (p.focus >= 2) {} break;
    case Cmd::Right: if (p.focus == 0) p.focus = 1; else if (p.focus >= 2 && p.col < 1) p.col++; break;
    case Cmd::Ok:
      if (p.focus == 0) playFromPage(p, false);
      else if (p.focus == 1) playFromPage(p, true);
      else if (p.focus >= 2 && p.focus - 2 < n) { if (p.col == 1) starSong(p.songs[p.focus - 2]); else player.play(p.songs, p.focus - 2); }
      break;
    case Cmd::Back: pages.pop_back(); break;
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
      case Cmd::Right: if (v.col < 1) v.col++; break;
      case Cmd::Ok: if (v.sel < n) { if (v.col == 1) starSong(s.sf->items[v.sel]); else player.play(std::vector<Song>(s.sf->items.begin() + v.sel, s.sf->items.end()), 0); } break;
      case Cmd::Back: v.grid = false; break;
      default: break;
    }
    return;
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
  switch (c) {
    case Cmd::Back: npOpen = false; break;
    case Cmd::Up: if (!s) { npOpen = false; break; } if (npRow > -1) npRow--; break;
    case Cmd::Down: if (!s) break; if (npRow < 2) npRow++; break;
    case Cmd::Left:
      if (npRow == 0) player.seekBy(-10); else if (npRow == 1 && npCol > 0) npCol--; else if (npRow == 2 && npCol2 > 0) npCol2--; break;
    case Cmd::Right:
      if (npRow == 0) player.seekBy(10); else if (npRow == 1 && npCol < 4) npCol++; else if (npRow == 2 && npCol2 < 2) npCol2++; break;
    case Cmd::Ok:
      if (npRow == -1) { npOpen = false; }
      else if (npRow == 0) player.toggle();
      else if (npRow == 1) {
        if (npCol == 0) { player.setShuffle(!player.shuffle); }
        else if (npCol == 1) player.prev(); else if (npCol == 2) player.toggle(); else if (npCol == 3) player.next();
        else player.repeat = (player.repeat + 1) % 3;
      } else if (npRow == 2 && s) {
        if (npCol2 == 0) { if (player.idx >= 0) starSong(player.queue[player.idx]); }
        else say(npCol2 == 1 ? "Lyrics are coming soon" : "The queue is coming soon");
      }
      break;
    default: break;
  }
}

static void doCmd(Cmd c) {
  if (c == Cmd::PlayPause) { player.toggle(); return; }
  if (c == Cmd::Next) { player.next(); return; }
  if (c == Cmd::Prev) { player.prev(); return; }
  if (npOpen) { nowCmd(c); return; }
  if (inNav) { navCmd(c); return; }
  if (!pages.empty()) { pageCmd(pages.back(), c); return; }
  if (tab == T_LISTEN) listenCmd(c); else if (tab == T_FAV) favCmd(c); else libCmd(lib, c);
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

static void setupViews() {
  rows.clear();
  rows.push_back({"Recently played", albumFeed("recent", "", 30)});
  rows.push_back({"Recently added", albumFeed("newest", "", 30)});
  rows.push_back({"Most played", albumFeed("frequent", "", 30)});
  rows.push_back({"Random picks", albumFeed("random", "", 30)});
  for (auto& r : rows) feedMore(r.feed);
  lib.secs = {{"Albums", "", 'a', nullptr, nullptr}, {"Artists", "", 'r', nullptr, nullptr}, {"Songs", "", 's', nullptr, nullptr}, {"Playlists", "", 'p', nullptr, nullptr}};
  fav.fav = true; fav.secs = {{"Albums", "", 'a', nullptr, nullptr}, {"Artists", "", 'r', nullptr, nullptr}, {"Songs", "", 's', nullptr, nullptr}};
  loadGenres();
}

int main(int argc, char** argv) {
  const char *cfgArg = nullptr, *shot = nullptr, *script = nullptr; int shotFrames = 90;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--config") && i + 1 < argc) cfgArg = argv[++i];
    else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
    else if (!strcmp(argv[i], "--script") && i + 1 < argc) script = argv[++i];
    else if (!strcmp(argv[i], "--frames") && i + 1 < argc) shotFrames = atoi(argv[++i]);
  }
  setenv("SDL_WEBOS_ACCESS_POLICY_KEYS_BACK", "true", 1);   // ask webOS to deliver the Back key to the app
  curl_global_init(CURL_GLOBAL_DEFAULT);
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
  IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_WEBP);
  if (!ftInit()) { fprintf(stderr, "FreeType init failed\n"); return 1; }
  int mixFlags = Mix_Init(MIX_INIT_MP3 | MIX_INIT_OGG | MIX_INIT_FLAC | MIX_INIT_OPUS);
  bool audioOk = Mix_OpenAudio(44100, MIX_DEFAULT_FORMAT, 2, 2048) == 0;

  SDL_Window* win;
  if (shot) win = SDL_CreateWindow("Couchtunes", 0, 0, W, H, 0);
  else {
    SDL_DisplayMode m; int w = W, h = H;
    if (SDL_GetDesktopDisplayMode(0, &m) == 0 && m.w > 0) { w = m.w; h = m.h; }
    win = SDL_CreateWindow("Couchtunes", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, w, h, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALLOW_HIGHDPI);
  }
  if (!win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 1; }
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
  R = SDL_CreateRenderer(win, -1, shot ? SDL_RENDERER_SOFTWARE : (SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC));
  if (!R) R = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  SDL_RenderSetLogicalSize(R, W, H);

  {  // fonts live next to the binary
    std::vector<std::string> dirs;
    if (const char* e = getenv("COUCHTUNES_FONTS")) dirs.push_back(std::string(e) + "/");
    dirs.push_back("");
    if (const char* b = SDL_GetBasePath()) dirs.push_back(b);
    dirs.push_back("assets/"); dirs.push_back("native/assets/");
    for (auto& d : dirs) { FT_Face f; if (!FT_New_Face(g_ft, (d + "Inter-Regular.ttf").c_str(), 0, &f)) { FT_Done_Face(f); fontDir = d; break; } }
    if (!F(26, 0)) { fprintf(stderr, "fonts not found\n"); return 1; }
  }

  bool haveCfg = loadConfig(cfgArg);
  darkTheme = cfg.theme == "dark"; setTheme(darkTheme); makeBackground();
  if (haveCfg) setupViews(); else status = cfgError;

  std::vector<std::string> steps;
  if (script) { std::stringstream ss(script); std::string t; while (std::getline(ss, t, ',')) steps.push_back(t); }
  size_t stepAt = 0; int lastStepFrame = 0;

  Uint32 last = SDL_GetTicks(), fpsT = last; int fpsN = 0, fps = 0; int mouseX = -1, mouseY = -1;
  while (!quitReq) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      if (e.type == SDL_QUIT) { if (!pages.empty() || npOpen || !inNav) { hits.clear(); doCmd(Cmd::Back); } else if (SDL_GetTicks() < exitArmUntil) quitReq = true; else { hits.clear(); doCmd(Cmd::Back); } }
      else if (e.type == SDL_KEYDOWN) {
        Cmd c = cmdOf(e.key.keysym);
        if (c == Cmd::Back && e.key.keysym.sym == SDLK_ESCAPE && inNav && pages.empty() && !npOpen) quitReq = true;
        else { hits.clear(); if (c == Cmd::None) { if (getenv("COUCHTUNES_DEBUG")) say("Unmapped key: " + lastKey + " scancode " + std::to_string((int)e.key.keysym.scancode)); continue; } doCmd(c); }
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
      else if (s == "DARK") { darkTheme = !darkTheme; setTheme(darkTheme); makeBackground(); }
    }
    Uint32 now = SDL_GetTicks(); float dt = (now - last) / 1000.0f; last = now; if (dt > 0.1f) dt = 0.1f;
    fpsN++; if (now - fpsT >= 1000) { fps = fpsN; fpsN = 0; fpsT = now; }
    gdt = dt; pumpMain(); pumpCovers(); player.update();

    hits.clear();
    SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
    SDL_RenderCopy(R, bgTex, nullptr, nullptr);
    {
      if (!pages.empty()) drawPage(pages.back(), dt);
      else if (tab == T_LISTEN) drawListen(dt);
      else if (tab == T_FAV) drawFav(dt);
      else drawLibView(lib, dt);
      drawNav(dt);
    }
    npE += ((npOpen ? 1.f : 0.f) - npE) * std::min(1.0f, dt * 11); if (npOpen && npE > 0.998f) npE = 1; if (!npOpen && npE < 0.004f) npE = 0;
    if (npE > 0) {   // the player slides up over the page like the original's panel
      if (npOpen) hits.clear();
      int dy = (int)((1 - npE) * H * 1.02f);
      if (dy > 0) { SDL_Rect vp{0, dy, W, H - dy}; SDL_RenderSetViewport(R, &vp); }
      drawNow(dt);
      if (dy > 0) SDL_RenderSetViewport(R, nullptr);
    }
    if (!haveCfg) {
      int y = 250;
      drawText(F(32, 1), status, 120, 200, {250, 36, 60, 255}, W - 240);
      drawText(F(26, 0), "Create one of these files with your server details:", 120, y, TH.fg);
      for (auto& p : configPaths(cfgArg)) { y += 40; drawText(F(24, 0), p, 150, y, TH.fg2, W - 300); }
      drawText(F(24, 0), "{\"server\": \"https://music.example.com\", \"user\": \"name\", \"password\": \"secret\"}", 120, y + 70, TH.fg, W - 240);
    }
    if (SDL_GetTicks() < toastUntil) {
      int tw = textW(F(26, 1), toast) + 60; rr((W - tw) / 2, 940, tw, 64, 32, {30, 30, 32, 255}, 230); drawText(F(26, 1), toast, W / 2, 981, {255, 255, 255, 255}, 0, 1);
    }
    if (!audioOk || !(mixFlags & MIX_INIT_MP3)) drawText(F(20, 0), std::string(audioOk ? "" : "audio device failed. ") + ((mixFlags & MIX_INIT_MP3) ? "" : "mp3 decoder missing"), 20, H - 16, {250, 36, 60, 255});
    if (getenv("COUCHTUNES_DEBUG")) drawText(F(18, 0), std::to_string(fps) + " fps  " + lastKey, W - 20, H - 14, TH.fg2, 0, 2);
    SDL_RenderPresent(R);
    frameNo++;
    if (shot && frameNo >= shotFrames && (!script || stepAt >= steps.size())) { savePng(shot); quitReq = true; }
    if (shot) SDL_Delay(16);
  }
  player.stopMusic();
  Mix_CloseAudio(); IMG_Quit(); SDL_Quit(); curl_global_cleanup();
  _exit(0);
}
