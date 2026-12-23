// Text rendering with FreeType + HarfBuzz: Arabic shaping and right-to-left runs.
// Replaces SDL2_ttf, whose build on the TV has no shaping support.
#pragma once
#include <SDL.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include <hb.h>
#include <hb-ft.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdint>

struct Font { FT_Face face = nullptr; hb_font_t* hb = nullptr; int px = 0; int ascent = 0, descent = 0, height = 0; Font* fb = nullptr; float sc = 1.f; };   // ascent, descent, height are in pixels of the rendered text; sc is how many of those make one layout pixel (the text is drawn at the screen's own resolution)

static FT_Library g_ft;
static bool ftInit() { return FT_Init_FreeType(&g_ft) == 0; }

static Font* fontOpen(const std::string& path, int px, int wght = 0) {
  FT_Face face;
  if (FT_New_Face(g_ft, path.c_str(), 0, &face)) return nullptr;
  if (wght) {   // variable font: pick the weight on its first axis
    FT_MM_Var* mm = nullptr;
    if (FT_Get_MM_Var(face, &mm) == 0 && mm) {
      std::vector<FT_Fixed> co(mm->num_axis);
      for (FT_UInt i = 0; i < mm->num_axis; i++) co[i] = mm->axis[i].def;
      if (mm->num_axis) co[0] = (FT_Fixed)wght << 16;
      FT_Set_Var_Design_Coordinates(face, mm->num_axis, co.data());
      FT_Done_MM_Var(g_ft, mm);
    }
  }
  FT_Set_Pixel_Sizes(face, 0, px);
  Font* f = new Font; f->face = face; f->px = px;
  f->hb = hb_ft_font_create_referenced(face);
  hb_ft_font_set_load_flags(f->hb, FT_LOAD_DEFAULT);
  f->ascent = (int)(face->size->metrics.ascender >> 6);
  f->descent = (int)(-face->size->metrics.descender >> 6);
  f->height = f->ascent + f->descent + 2;
  return f;
}
// Glyphs missing from the main font (Arabic, for instance) come from the fallback font.
static void fontSetFallback(Font* f, Font* fb) {
  f->fb = fb;
  if (fb) { f->ascent = std::max(f->ascent, fb->ascent); f->descent = std::max(f->descent, fb->descent); f->height = f->ascent + f->descent + 2; }
}

static std::vector<uint32_t> utf8cps(const std::string& s) {
  std::vector<uint32_t> o;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = s[i]; uint32_t cp; int n;
    if (c < 0x80) { cp = c; n = 1; } else if ((c >> 5) == 6) { cp = c & 31; n = 2; }
    else if ((c >> 4) == 14) { cp = c & 15; n = 3; } else if ((c >> 3) == 30) { cp = c & 7; n = 4; } else { i++; continue; }
    for (int k = 1; k < n && i + k < s.size(); k++) cp = (cp << 6) | (s[i + k] & 63);
    o.push_back(cp); i += n;
  }
  return o;
}

// 1 = strong right-to-left, 0 = strong left-to-right, -1 = neutral (space, punctuation)
static int cpDir(uint32_t c) {
  if ((c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF)) {
    if (c >= 0x0660 && c <= 0x0669) return 0;            // Arabic-Indic digits are laid out left to right
    if (c >= 0x064B && c <= 0x065F) return -2;           // combining marks follow their base letter
    return 1;
  }
  if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x00C0) return (c >= 0x2000 && c <= 0x206F) ? -1 : 0;
  return -1;
}

struct Run { size_t a, b; bool rtl; };

static std::vector<Run> bidiRuns(const std::vector<uint32_t>& cp, bool& baseRtl) {
  baseRtl = false;
  for (auto c : cp) { int d = cpDir(c); if (d == 1) { baseRtl = true; break; } if (d == 0) break; }
  std::vector<int> dir(cp.size());
  int prev = baseRtl ? 1 : 0;
  for (size_t i = 0; i < cp.size(); i++) { int d = cpDir(cp[i]); if (d == -2) d = prev; dir[i] = d; if (d >= 0) prev = d; }
  // neutrals take the direction of their neighbours when both agree, otherwise the base direction
  for (size_t i = 0; i < cp.size(); i++) if (dir[i] == -1) {
    size_t j = i; while (j < cp.size() && dir[j] == -1) j++;
    int l = i ? dir[i - 1] : (baseRtl ? 1 : 0), r = j < cp.size() ? dir[j] : (baseRtl ? 1 : 0);
    int d = (l == r) ? l : (baseRtl ? 1 : 0);
    for (size_t k = i; k < j; k++) dir[k] = d;
    i = j - 1;
  }
  std::vector<Run> runs;
  for (size_t i = 0; i < cp.size();) { size_t j = i; while (j < cp.size() && dir[j] == dir[i]) j++; runs.push_back({i, j, dir[i] == 1}); i = j; }
  if (baseRtl) std::reverse(runs.begin(), runs.end());
  return runs;
}

struct Shaped { hb_buffer_t* buf; bool rtl; Font* font; };

static SDL_Surface* renderText(Font* f, const std::string& utf8, SDL_Color col) {
  std::vector<uint32_t> cp = utf8cps(utf8);
  if (cp.empty()) return nullptr;
  bool baseRtl; std::vector<Run> runs = bidiRuns(cp, baseRtl);
  std::vector<Shaped> sh;
  int total = 0;
  for (auto& r : runs) {
    Font* rf = f;
    if (f->fb) { for (size_t k = r.a; k < r.b; k++) if (cp[k] > 32 && !FT_Get_Char_Index(f->face, cp[k])) { rf = f->fb; break; } }
    hb_buffer_t* b = hb_buffer_create();
    hb_buffer_add_utf32(b, cp.data(), (int)cp.size(), (unsigned)r.a, (int)(r.b - r.a));
    hb_buffer_set_direction(b, r.rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_guess_segment_properties(b);
    hb_buffer_set_direction(b, r.rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_shape(rf->hb, b, nullptr, 0);
    unsigned n; hb_glyph_position_t* p = hb_buffer_get_glyph_positions(b, &n);
    for (unsigned i = 0; i < n; i++) total += p[i].x_advance >> 6;
    sh.push_back({b, r.rtl, rf});
  }
  int W = total + 4, H = f->height;
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, W > 0 ? W : 1, H, 32, SDL_PIXELFORMAT_ARGB8888);
  if (!s) { for (auto& x : sh) hb_buffer_destroy(x.buf); return nullptr; }
  SDL_FillRect(s, nullptr, 0);
  int pen = 2, base = f->ascent + 1;
  for (auto& x : sh) {
    unsigned n; hb_glyph_info_t* gi = hb_buffer_get_glyph_infos(x.buf, &n);
    hb_glyph_position_t* gp = hb_buffer_get_glyph_positions(x.buf, &n);
    for (unsigned i = 0; i < n; i++) {
      if (!FT_Load_Glyph(x.font->face, gi[i].codepoint, FT_LOAD_RENDER)) {
        FT_GlyphSlot g = x.font->face->glyph; FT_Bitmap& bm = g->bitmap;
        int gx = pen + (gp[i].x_offset >> 6) + g->bitmap_left, gy = base - (gp[i].y_offset >> 6) - g->bitmap_top;
        for (unsigned yy = 0; yy < bm.rows; yy++) for (unsigned xx = 0; xx < bm.width; xx++) {
          int px = gx + (int)xx, py = gy + (int)yy;
          if (px < 0 || py < 0 || px >= s->w || py >= s->h) continue;
          unsigned a = bm.pixel_mode == FT_PIXEL_MODE_MONO ? ((bm.buffer[yy * bm.pitch + (xx >> 3)] >> (7 - (xx & 7))) & 1 ? 255 : 0) : bm.buffer[yy * bm.pitch + xx];
          if (!a) continue;
          Uint32* d = (Uint32*)((Uint8*)s->pixels + py * s->pitch) + px;
          unsigned o = (*d >> 24) + a; if (o > 255) o = 255;
          *d = (o << 24) | (col.r << 16) | (col.g << 8) | col.b;
        }
      }
      pen += gp[i].x_advance >> 6;
    }
    hb_buffer_destroy(x.buf);
  }
  return s;
}
