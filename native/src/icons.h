// Icons: the same SVG paths the web app uses, rasterised once (with supersampling) into white textures that can be tinted.
#pragma once
#include <SDL.h>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace icons {
struct P { float x, y; };
struct Sub { std::vector<P> pts; bool closed = false; };
struct Shape { std::string d; bool fill; bool stroke; float sw; };
enum Id { Play, Pause, Next, Prev, Shuffle, Repeat, Repeat1, Heart, HeartFill, ChevDown, ChevRight, ChevLeft, Search, Sliders, Plus, List, Quote, Close, Speaker, Backspace, Check, Keyboard, Radio };

static std::string circle(float cx, float cy, float r) {
  char b[160]; snprintf(b, sizeof b, "M%g %gA%g %g 0 1 0 %g %gA%g %g 0 1 0 %g %gz", cx - r, cy, r, r, cx + r, cy, r, r, cx - r, cy); return b;
}
static std::string rrect(float x, float y, float w, float h, float r) {
  char b[300]; snprintf(b, sizeof b, "M%g %gh%gA%g %g 0 0 1 %g %gv%gA%g %g 0 0 1 %g %gh%gA%g %g 0 0 1 %g %gv%gA%g %g 0 0 1 %g %gz",
    x + r, y, w - 2 * r, r, r, x + w, y + r, h - 2 * r, r, r, x + w - r, y + h, -(w - 2 * r), r, r, x, y + h - r, -(h - 2 * r), r, r, x + r, y);
  return b;
}
static std::vector<Shape> shapes(Id id) {
  const char* H = "M19 14c1.5-1.46 3-3.2 3-5.5A5.5 5.5 0 0 0 16.5 3c-1.76 0-3 .5-4.5 2-1.5-1.5-2.74-2-4.5-2A5.5 5.5 0 0 0 2 8.5c0 2.3 1.5 4.04 3 5.5l7 7z";
  switch (id) {
    case Play: return {{"M7.8 5.8v12.4l11-6.2z", true, true, 3}};
    case Pause: return {{rrect(6, 4.3, 4.8, 15.4, 1.8), true, false, 0}, {rrect(13.2, 4.3, 4.8, 15.4, 1.8), true, false, 0}};
    case Next: return {{"M3.1 6.8v10.4l8.8-5.2zM12.1 6.8v10.4l8.8-5.2z", true, true, 2.2f}};
    case Prev: return {{"M20.9 6.8v10.4l-8.8-5.2zM11.9 6.8v10.4l-8.8-5.2z", true, true, 2.2f}};
    case Shuffle: return {{"M16 3h5v5M4 20 21 3M21 16v5h-5M15 15l6 6M4 4l5 5", false, true, 2}};
    case Repeat: return {{"m17 2 4 4-4 4M3 11v-1a4 4 0 0 1 4-4h14M7 22l-4-4 4-4M21 13v1a4 4 0 0 1-4 4H3", false, true, 2}};
    case Repeat1: return {{"m17 2 4 4-4 4M3 11v-1a4 4 0 0 1 4-4h14M7 22l-4-4 4-4M21 13v1a4 4 0 0 1-4 4H3M11 10h1v4", false, true, 2}};
    case Heart: return {{H, false, true, 2}};
    case HeartFill: return {{H, true, true, 2}};
    case ChevDown: return {{"m6 9 6 6 6-6", false, true, 2.2f}};
    case ChevRight: return {{"m9 5 7 7-7 7", false, true, 2.4f}};
    case ChevLeft: return {{"m15 5-7 7 7 7", false, true, 2.4f}};
    case Search: return {{circle(11, 11, 7.5), false, true, 2}, {"m21 21-4.6-4.6", false, true, 2}};
    case Sliders: return {{"M4 21v-7M4 10V3M12 21v-9M12 8V3M20 21v-5M20 12V3M1 14h6M9 8h6M17 16h6", false, true, 2}};
    case Plus: return {{"M12 5v14M5 12h14", false, true, 2.2f}};
    case List: return {{"M8 6h13M8 12h13M8 18h13M3 6h.01M3 12h.01M3 18h.01", false, true, 2}};
    case Quote: return {{"M6 3.5h12a3 3 0 0 1 3 3v8a3 3 0 0 1-3 3h-8l-5 4v-4.2A3 3 0 0 1 3 14.5v-8a3 3 0 0 1 3-3z", false, true, 2},
                        {circle(9, 9.3, 1.3), true, true, 1.6f}, {"M10.3 9.4c0 1.6-.7 2.7-2 3.3", false, true, 1.6f},
                        {circle(14.6, 9.3, 1.3), true, true, 1.6f}, {"M15.9 9.4c0 1.6-.7 2.7-2 3.3", false, true, 1.6f}};
    case Close: return {{"M18 6 6 18M6 6l12 12", false, true, 2.2f}};
    case Keyboard: return {{rrect(2.5f, 5.5f, 19, 13, 2.6f), false, true, 2}, {"M6.5 10h.01M10 10h.01M14 10h.01M17.5 10h.01M7 14.5h10", false, true, 2}};
    case Radio: return {{rrect(3, 8, 18, 12, 2.5f), false, true, 1.8f}, {"M7 8 17 3", false, true, 1.8f}, {circle(9, 14, 2.6f), false, true, 1.8f}, {"M15 12.5h3M15 15.5h3", false, true, 1.8f}};
    case Check: return {{"m5 12 5 5L20 7", false, true, 2.4f}};
    case Backspace: return {{"M21 4H8l-7 8 7 8h13a2 2 0 0 0 2-2V6a2 2 0 0 0-2-2zM18 9l-6 6M12 9l6 6", false, true, 2}};
    case Speaker: return {{"M11 5 6 9H2v6h4l5 4V5zM15.5 8.5a5 5 0 0 1 0 7M19 5a10 10 0 0 1 0 14", false, true, 2}};
  }
  return {};
}

// ---- a small SVG path reader (M L H V C A Z, absolute and relative)
static void arcTo(std::vector<P>& out, P a, float rx, float ry, float phiDeg, bool large, bool sweep, P b) {
  if (rx == 0 || ry == 0 || (a.x == b.x && a.y == b.y)) { out.push_back(b); return; }
  float phi = phiDeg * 3.14159265f / 180, cp = cosf(phi), sp = sinf(phi);
  float dx = (a.x - b.x) / 2, dy = (a.y - b.y) / 2;
  float x1 = cp * dx + sp * dy, y1 = -sp * dx + cp * dy;
  rx = fabsf(rx); ry = fabsf(ry);
  float lam = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
  if (lam > 1) { float s = sqrtf(lam); rx *= s; ry *= s; }
  float num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1, den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
  float co = den == 0 ? 0 : sqrtf(std::max(0.f, num / den)); if (large == sweep) co = -co;
  float cxp = co * rx * y1 / ry, cyp = -co * ry * x1 / rx;
  float cx = cp * cxp - sp * cyp + (a.x + b.x) / 2, cy = sp * cxp + cp * cyp + (a.y + b.y) / 2;
  auto ang = [](float ux, float uy, float vx, float vy) { float d = atan2f(ux * vy - uy * vx, ux * vx + uy * vy); return d; };
  float th1 = ang(1, 0, (x1 - cxp) / rx, (y1 - cyp) / ry);
  float dth = ang((x1 - cxp) / rx, (y1 - cyp) / ry, (-x1 - cxp) / rx, (-y1 - cyp) / ry);
  if (!sweep && dth > 0) dth -= 6.2831853f; else if (sweep && dth < 0) dth += 6.2831853f;
  int n = std::max(8, (int)(fabsf(dth) * 8));
  for (int i = 1; i <= n; i++) { float t = th1 + dth * i / n, ex = rx * cosf(t), ey = ry * sinf(t); out.push_back({cp * ex - sp * ey + cx, sp * ex + cp * ey + cy}); }
}
static std::vector<Sub> parsePath(const std::string& d) {
  std::vector<Sub> subs; const char* p = d.c_str(); char cmd = 0; P cur{0, 0}, start{0, 0};
  auto num = [&](float& v) {
    while (*p == ' ' || *p == ',') p++;
    char* e; v = strtof(p, &e); if (e == p) return false; p = e; return true;
  };
  auto flag = [&](bool& f) { while (*p == ' ' || *p == ',') p++; if (*p != '0' && *p != '1') return false; f = *p == '1'; p++; return true; };
  while (*p) {
    while (*p == ' ' || *p == ',') p++;
    if (!*p) break;
    if (isalpha((unsigned char)*p)) { cmd = *p++; if (cmd == 'z' || cmd == 'Z') { if (!subs.empty()) { subs.back().closed = true; cur = start; } continue; } }
    bool rel = islower((unsigned char)cmd); char C = (char)toupper((unsigned char)cmd);
    float a, b, c, e2, f2, g;
    if (C == 'M') { if (!num(a) || !num(b)) break; cur = rel ? P{cur.x + a, cur.y + b} : P{a, b}; start = cur; subs.push_back({{cur}, false}); cmd = rel ? 'l' : 'L'; }
    else if (C == 'L') { if (!num(a) || !num(b)) break; cur = rel ? P{cur.x + a, cur.y + b} : P{a, b}; subs.back().pts.push_back(cur); }
    else if (C == 'H') { if (!num(a)) break; cur.x = rel ? cur.x + a : a; subs.back().pts.push_back(cur); }
    else if (C == 'V') { if (!num(a)) break; cur.y = rel ? cur.y + a : a; subs.back().pts.push_back(cur); }
    else if (C == 'C') {
      if (!num(a) || !num(b) || !num(c) || !num(e2) || !num(f2) || !num(g)) break;
      P p0 = cur, p1 = rel ? P{cur.x + a, cur.y + b} : P{a, b}, p2 = rel ? P{cur.x + c, cur.y + e2} : P{c, e2}, p3 = rel ? P{cur.x + f2, cur.y + g} : P{f2, g};
      for (int i = 1; i <= 16; i++) { float t = i / 16.f, u = 1 - t;
        subs.back().pts.push_back({u * u * u * p0.x + 3 * u * u * t * p1.x + 3 * u * t * t * p2.x + t * t * t * p3.x, u * u * u * p0.y + 3 * u * u * t * p1.y + 3 * u * t * t * p2.y + t * t * t * p3.y}); }
      cur = p3;
    } else if (C == 'A') {
      bool la, sw; float rx, ry, rot, ex, ey;
      if (!num(rx) || !num(ry) || !num(rot) || !flag(la) || !flag(sw) || !num(ex) || !num(ey)) break;
      P to = rel ? P{cur.x + ex, cur.y + ey} : P{ex, ey};
      arcTo(subs.back().pts, cur, rx, ry, rot, la, sw, to); cur = to;
    } else break;
  }
  return subs;
}

static float segDist(P p, P a, P b) {
  float dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy;
  float t = l2 > 0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / l2 : 0; t = t < 0 ? 0 : (t > 1 ? 1 : t);
  float qx = a.x + t * dx - p.x, qy = a.y + t * dy - p.y; return sqrtf(qx * qx + qy * qy);
}
struct Compiled { std::vector<Sub> subs; bool fill, stroke; float sw; };
static int winding(const std::vector<Sub>& subs, P p) {
  int w = 0;
  for (auto& s : subs) {
    size_t n = s.pts.size(); if (n < 2) continue;
    for (size_t i = 0; i < n; i++) {
      P a = s.pts[i], b = s.pts[(i + 1) % n];
      if ((a.y <= p.y) != (b.y <= p.y)) { float t = (p.y - a.y) / (b.y - a.y); if (a.x + t * (b.x - a.x) > p.x) w += b.y > a.y ? 1 : -1; }
    }
  }
  return w;
}
static bool hit(const Compiled& c, P p) {
  if (c.fill && winding(c.subs, p) != 0) return true;
  if (c.stroke) {
    float r = c.sw / 2;
    for (auto& s : c.subs) {
      size_t n = s.pts.size();
      if (n == 1 && hypotf(p.x - s.pts[0].x, p.y - s.pts[0].y) <= r) return true;
      for (size_t i = 0; i + 1 < n + (s.closed ? 1 : 0); i++) if (segDist(p, s.pts[i], s.pts[(i + 1) % n]) <= r) return true;
    }
  }
  return false;
}

static std::map<long, SDL_Texture*> cache;
// Pure CPU rasteriser (safe on a worker thread): a white shape with anti-aliased alpha.
static SDL_Surface* raster(Id id, int size) {
  std::vector<Compiled> prims;
  for (auto& sh : shapes(id)) prims.push_back({parsePath(sh.d), sh.fill, sh.stroke, sh.sw});
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, size, size, 32, SDL_PIXELFORMAT_ARGB8888);
  const int SS = size >= 96 ? 3 : 4; float k = 24.0f / size;
  for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) {
    int cov = 0;
    for (int sy = 0; sy < SS; sy++) for (int sx = 0; sx < SS; sx++) {
      P p{(x + (sx + 0.5f) / SS) * k, (y + (sy + 0.5f) / SS) * k};
      for (auto& pr : prims) if (hit(pr, p)) { cov++; break; }
    }
    Uint32 a = cov * 255 / (SS * SS);
    ((Uint32*)((Uint8*)s->pixels + y * s->pitch))[x] = (a << 24) | 0xffffff;
  }
  return s;
}
static SDL_Texture* get(SDL_Renderer* R, Id id, int size) {
  long key = (long)id * 4096 + size;
  auto it = cache.find(key); if (it != cache.end()) return it->second;
  SDL_Surface* s = raster(id, size);
  SDL_Texture* t = SDL_CreateTextureFromSurface(R, s);
  SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
  SDL_FreeSurface(s);
  return cache[key] = t;
}
}  // namespace icons
