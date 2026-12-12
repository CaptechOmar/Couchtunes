// Vector icons rasterised once (with supersampling) into white textures that can be tinted.
#pragma once
#include <SDL.h>
#include <cmath>
#include <map>
#include <vector>

namespace icons {
struct P { float x, y; };
struct Prim { char kind; std::vector<P> pts; float w; };   // 'F' filled polygon, 'L' polyline, 'C' circle ring (pts[0]=centre, w=stroke, r in pts[1].x), 'D' filled disc
enum Id { Play, Pause, Next, Prev, Shuffle, Repeat, Heart, HeartFill, ChevDown, ChevRight, ChevLeft, Search, Sliders, Plus, List, Quote, Check, Star, Minus, Close, Speaker };

static std::vector<Prim> shape(Id id) {
  switch (id) {
    case Play: return {{'F', {{7, 4}, {20, 12}, {7, 20}}, 0}};
    case Pause: return {{'F', {{6, 4}, {10.5f, 4}, {10.5f, 20}, {6, 20}}, 0}, {'F', {{13.5f, 4}, {18, 4}, {18, 20}, {13.5f, 20}}, 0}};
    case Next: return {{'F', {{3, 5}, {12, 12}, {3, 19}}, 0}, {'F', {{11, 5}, {21, 12}, {11, 19}}, 0}};
    case Prev: return {{'F', {{21, 5}, {12, 12}, {21, 19}}, 0}, {'F', {{13, 5}, {3, 12}, {13, 19}}, 0}};
    case Shuffle: return {{'L', {{3, 17}, {8, 17}, {16, 7}, {21, 7}}, 1.8f}, {'L', {{3, 7}, {8, 7}, {10.5f, 10.2f}}, 1.8f}, {'L', {{13.5f, 13.8f}, {16, 17}, {21, 17}}, 1.8f},
                         {'L', {{18.2f, 4.2f}, {21, 7}, {18.2f, 9.8f}}, 1.8f}, {'L', {{18.2f, 14.2f}, {21, 17}, {18.2f, 19.8f}}, 1.8f}};
    case Repeat: return {{'L', {{5, 12}, {5, 10}, {8, 7}, {19, 7}}, 1.8f}, {'L', {{16.5f, 4}, {19.5f, 7}, {16.5f, 10}}, 1.8f},
                         {'L', {{19, 12}, {19, 14}, {16, 17}, {5, 17}}, 1.8f}, {'L', {{7.5f, 14}, {4.5f, 17}, {7.5f, 20}}, 1.8f}};
    case Heart: case HeartFill: {
      std::vector<P> pts;
      for (int i = 0; i < 64; i++) { float t = i / 64.0f * 6.2831853f;
        float x = 16 * powf(sinf(t), 3), y = 13 * cosf(t) - 5 * cosf(2 * t) - 2 * cosf(3 * t) - cosf(4 * t);
        pts.push_back({12 + x * 0.66f, 11.2f - y * 0.66f}); }
      if (id == HeartFill) return {{'F', pts, 0}};
      pts.push_back(pts[0]); return {{'L', pts, 1.8f}};
    }
    case ChevDown: return {{'L', {{5, 9}, {12, 16}, {19, 9}}, 2.2f}};
    case ChevRight: return {{'L', {{9, 5}, {16, 12}, {9, 19}}, 2.2f}};
    case ChevLeft: return {{'L', {{15, 5}, {8, 12}, {15, 19}}, 2.2f}};
    case Search: return {{'C', {{10.5f, 10.5f}, {6.3f, 0}}, 2.0f}, {'L', {{15.3f, 15.3f}, {20.5f, 20.5f}}, 2.0f}};
    case Sliders: return {{'L', {{5, 3}, {5, 21}}, 1.8f}, {'L', {{12, 3}, {12, 21}}, 1.8f}, {'L', {{19, 3}, {19, 21}}, 1.8f},
                          {'L', {{2.5f, 14}, {7.5f, 14}}, 1.8f}, {'L', {{9.5f, 8}, {14.5f, 8}}, 1.8f}, {'L', {{16.5f, 16}, {21.5f, 16}}, 1.8f}};
    case Plus: return {{'L', {{12, 4.5f}, {12, 19.5f}}, 2.0f}, {'L', {{4.5f, 12}, {19.5f, 12}}, 2.0f}};
    case Minus: return {{'L', {{4.5f, 12}, {19.5f, 12}}, 2.0f}};
    case Close: return {{'L', {{5, 5}, {19, 19}}, 2.0f}, {'L', {{19, 5}, {5, 19}}, 2.0f}};
    case Check: return {{'L', {{4.5f, 12.5f}, {9.5f, 17.5f}, {19.5f, 6.5f}}, 2.2f}};
    case List: return {{'L', {{9, 6}, {21, 6}}, 1.9f}, {'L', {{9, 12}, {21, 12}}, 1.9f}, {'L', {{9, 18}, {21, 18}}, 1.9f},
                       {'D', {{4.5f, 6}, {1.1f, 0}}, 0}, {'D', {{4.5f, 12}, {1.1f, 0}}, 0}, {'D', {{4.5f, 18}, {1.1f, 0}}, 0}};
    case Quote: return {{'L', {{6, 3.5f}, {18, 3.5f}, {20.5f, 6}, {20.5f, 14}, {18, 16.5f}, {13.5f, 16.5f}, {9.5f, 20.5f}, {9.5f, 16.5f}, {6, 16.5f}, {3.5f, 14}, {3.5f, 6}, {6, 3.5f}}, 1.8f},
                        {'D', {{9, 9}, {1.5f, 0}}, 0}, {'D', {{15, 9}, {1.5f, 0}}, 0}};
    case Star: {
      std::vector<P> pts;
      for (int i = 0; i < 10; i++) { float a = -1.5707963f + i * 0.6283185f, r = (i % 2) ? 4.9f : 10.5f; pts.push_back({12 + r * cosf(a), 12.8f + r * sinf(a)}); }
      return {{'F', pts, 0}};
    }
    case Speaker: return {{'F', {{3, 9}, {7, 9}, {12, 5}, {12, 19}, {7, 15}, {3, 15}}, 0}, {'L', {{15, 9}, {16.5f, 12}, {15, 15}}, 1.8f}, {'L', {{17.8f, 6.5f}, {20, 12}, {17.8f, 17.5f}}, 1.8f}};
  }
  return {};
}

static float segDist(P p, P a, P b) {
  float dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy;
  float t = l2 > 0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / l2 : 0; t = t < 0 ? 0 : (t > 1 ? 1 : t);
  float qx = a.x + t * dx - p.x, qy = a.y + t * dy - p.y; return sqrtf(qx * qx + qy * qy);
}
static bool inPoly(const std::vector<P>& v, P p) {
  bool in = false;
  for (size_t i = 0, j = v.size() - 1; i < v.size(); j = i++)
    if (((v[i].y > p.y) != (v[j].y > p.y)) && (p.x < (v[j].x - v[i].x) * (p.y - v[i].y) / (v[j].y - v[i].y) + v[i].x)) in = !in;
  return in;
}
static bool hit(const Prim& pr, P p) {
  switch (pr.kind) {
    case 'F': return inPoly(pr.pts, p);
    case 'L': for (size_t i = 0; i + 1 < pr.pts.size(); i++) if (segDist(p, pr.pts[i], pr.pts[i + 1]) <= pr.w / 2) return true; return false;
    case 'C': { float d = hypotf(p.x - pr.pts[0].x, p.y - pr.pts[0].y); return fabsf(d - pr.pts[1].x) <= pr.w / 2; }
    case 'D': return hypotf(p.x - pr.pts[0].x, p.y - pr.pts[0].y) <= pr.pts[1].x;
  }
  return false;
}

static std::map<long, SDL_Texture*> cache;
static SDL_Texture* get(SDL_Renderer* R, Id id, int size) {
  long key = (long)id * 4096 + size;
  auto it = cache.find(key); if (it != cache.end()) return it->second;
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, size, size, 32, SDL_PIXELFORMAT_ARGB8888);
  std::vector<Prim> prims = shape(id);
  const int SS = 3; float k = 24.0f / size;
  for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) {
    int cov = 0;
    for (int sy = 0; sy < SS; sy++) for (int sx = 0; sx < SS; sx++) {
      P p{(x + (sx + 0.5f) / SS) * k, (y + (sy + 0.5f) / SS) * k};
      for (auto& pr : prims) if (hit(pr, p)) { cov++; break; }
    }
    Uint32 a = cov * 255 / (SS * SS);
    ((Uint32*)((Uint8*)s->pixels + y * s->pitch))[x] = (a << 24) | 0xffffff;
  }
  SDL_Texture* t = SDL_CreateTextureFromSurface(R, s);
  SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
  SDL_FreeSurface(s);
  return cache[key] = t;
}
}  // namespace icons
