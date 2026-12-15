// A small JSON reader: just enough for Subsonic responses. No dependencies.
#pragma once
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct J {
  enum T { Null, Bool, Num, Str, Arr, Obj } t = Null;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<J> a;
  std::map<std::string, J> o;

  const J& operator[](const std::string& k) const {
    static const J none;
    auto i = o.find(k);
    return i == o.end() ? none : i->second;
  }
  const J& operator[](size_t i) const {
    static const J none;
    return i < a.size() ? a[i] : none;
  }
  std::string str(const std::string& def = "") const { return t == Str ? s : (t == Num ? std::to_string((long long)n) : def); }
  double num(double def = 0) const { return t == Num ? n : (t == Str ? atof(s.c_str()) : def); }
  size_t size() const { return t == Arr ? a.size() : 0; }
  // Subsonic returns a single object instead of an array when there is one item in some servers; treat both as a list.
  std::vector<const J*> list() const {
    std::vector<const J*> r;
    if (t == Arr) for (auto& x : a) r.push_back(&x);
    else if (t == Obj) r.push_back(this);
    return r;
  }
};

namespace jsonimpl {
struct P {
  const char* p; const char* e; bool ok = true;
  void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++; }
  static void utf8(std::string& o, unsigned c) {
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) { o += (char)(0xC0 | (c >> 6)); o += (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) { o += (char)(0xE0 | (c >> 12)); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
    else { o += (char)(0xF0 | (c >> 18)); o += (char)(0x80 | ((c >> 12) & 63)); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
  }
  unsigned hex4() {
    unsigned v = 0;
    for (int i = 0; i < 4 && p < e; i++, p++) { v <<= 4; char c = *p; v |= (c >= '0' && c <= '9') ? c - '0' : (c | 32) - 'a' + 10; }
    return v;
  }
  std::string str() {
    std::string o; p++;                                  // opening quote
    while (p < e && *p != '"') {
      if (*p == '\\' && p + 1 < e) {
        p++;
        switch (*p++) {
          case 'n': o += '\n'; break; case 't': o += '\t'; break; case 'r': o += '\r'; break;
          case 'b': o += '\b'; break; case 'f': o += '\f'; break;
          case 'u': { unsigned c = hex4(); if (c >= 0xD800 && c < 0xDC00 && p + 1 < e && p[0] == '\\' && p[1] == 'u') { p += 2; unsigned d = hex4(); c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); } utf8(o, c); break; }
          default: o += p[-1];
        }
      } else o += *p++;
    }
    if (p < e) p++; else ok = false;
    return o;
  }
  J val() {
    J v; ws();
    if (p >= e) { ok = false; return v; }
    char c = *p;
    if (c == '{') {
      v.t = J::Obj; p++; ws();
      if (p < e && *p == '}') { p++; return v; }
      while (p < e) {
        ws(); if (*p != '"') { ok = false; return v; }
        std::string k = str(); ws();
        if (p >= e || *p != ':') { ok = false; return v; }
        p++; v.o[k] = val(); ws();
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == '}') { p++; break; }
        ok = false; break;
      }
    } else if (c == '[') {
      v.t = J::Arr; p++; ws();
      if (p < e && *p == ']') { p++; return v; }
      while (p < e) {
        v.a.push_back(val()); ws();
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == ']') { p++; break; }
        ok = false; break;
      }
    } else if (c == '"') { v.t = J::Str; v.s = str(); }
    else if (!strncmp(p, "true", p + 4 <= e ? 4 : 0)) { v.t = J::Bool; v.b = true; p += 4; }
    else if (!strncmp(p, "false", p + 5 <= e ? 5 : 0)) { v.t = J::Bool; p += 5; }
    else if (!strncmp(p, "null", p + 4 <= e ? 4 : 0)) { p += 4; }
    else { char* end; v.t = J::Num; v.n = strtod(p, &end); if (end == p) { ok = false; p++; } else p = end; }
    return v;
  }
};
}  // namespace jsonimpl

inline J parse_json(const std::string& text, bool* ok = nullptr) {
  jsonimpl::P p{text.data(), text.data() + text.size()};
  J v = p.val();
  if (ok) *ok = p.ok;
  return v;
}
