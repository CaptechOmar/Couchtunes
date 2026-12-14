// Live internet radio: a curl thread feeds raw MP3 bytes into a buffer; SDL_mixer's music hook decodes them (minimp3) and resamples to the mixer rate.
#pragma once
#include <SDL.h>
#include <SDL_mixer.h>
#include <curl/curl.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

struct RadioStream {
  std::mutex mu; std::vector<unsigned char> buf; size_t pos = 0;
  std::atomic<bool> stopFlag{false}, started{false}, failed{false}, ended{false}, paused{false}, resync{false}, rebuf{true};
  std::atomic<int> kbps{128};
  std::atomic<int> gen{0};
  mp3dec_t dec; std::vector<short> src; double srcPos = 0; int srcHz = 44100, outHz = 44100, outCh = 2;

  struct Ctx { RadioStream* r; int my; };
  static size_t onData(char* p, size_t sz, size_t n, void* ud) {
    Ctx* cx = (Ctx*)ud; RadioStream* r = cx->r; if (r->stopFlag || r->gen != cx->my) return 0;   // a stale thread from an earlier station must never feed the buffer
    std::lock_guard<std::mutex> l(r->mu);
    r->buf.insert(r->buf.end(), (unsigned char*)p, (unsigned char*)p + sz * n);
    if (r->buf.size() > (6u << 20) && r->pos > (1u << 20)) { r->buf.erase(r->buf.begin(), r->buf.begin() + r->pos); r->pos = 0; }
    return sz * n;
  }
  static void hook(void* ud, Uint8* out, int len) { ((RadioStream*)ud)->fill((short*)out, len / (2 * (int)sizeof(short))); }

  bool decodeMore() {   // one MP3 frame into src; false = nothing available yet
    unsigned char* p; size_t avail;
    std::lock_guard<std::mutex> l(mu);
    if (pos >= buf.size()) return false;
    p = buf.data() + pos; avail = buf.size() - pos;
    short pcm[MINIMP3_MAX_SAMPLES_PER_FRAME]; mp3dec_frame_info_t info;
    int n = mp3dec_decode_frame(&dec, p, (int)std::min<size_t>(avail, 1 << 20), pcm, &info);
    if (info.frame_bytes == 0) { if (avail > (1u << 18)) pos = buf.size() - 1; return false; }   // not enough data (or junk): wait
    pos += info.frame_bytes;
    if (n <= 0) return true;
    if (!started && getenv("COUCHTUNES_DEBUG")) fprintf(stderr, "radio: decoding %d Hz, %d ch\n", info.hz, info.channels);
    srcHz = info.hz; started = true; if (info.bitrate_kbps > 0) kbps = info.bitrate_kbps;
    for (int i = 0; i < n; i++) { short a = pcm[i * info.channels], b = info.channels > 1 ? pcm[i * info.channels + 1] : a; src.push_back(a); src.push_back(b); }
    return true;
  }
  void fill(short* out, int frames) {
    if (paused) { memset(out, 0, frames * 4); return; }
    if (resync) { std::lock_guard<std::mutex> l(mu); pos = buf.size(); src.clear(); srcPos = 0; mp3dec_init(&dec); resync = false; rebuf = true; }
    if (rebuf) {   // (re)fill a cushion of about 3 s so a slow network gives one short pause, not stutter
      size_t avail; { std::lock_guard<std::mutex> l(mu); avail = buf.size() - std::min(pos, buf.size()); }
      size_t need = std::max<size_t>(24000, (size_t)kbps * 125 * 3);
      if (avail < need && !ended) { memset(out, 0, frames * 4); return; }
      rebuf = false;
    }
    double step = (double)srcHz / outHz;
    for (int f = 0; f < frames; f++) {
      size_t i = (size_t)srcPos;
      while ((i + 2) * 2 > src.size()) { if (!decodeMore()) break; }
      if ((i + 2) * 2 > src.size()) { memset(out + f * 2, 0, (frames - f) * 4); rebuf = true; return; }   // buffering: silence
      double fr = srcPos - i;
      out[f * 2] = (short)(src[i * 2] + (src[(i + 1) * 2] - src[i * 2]) * fr);
      out[f * 2 + 1] = (short)(src[i * 2 + 1] + (src[(i + 1) * 2 + 1] - src[i * 2 + 1]) * fr);
      srcPos += step;
      if (srcPos > 4096) { size_t drop = (size_t)srcPos; src.erase(src.begin(), src.begin() + drop * 2); srcPos -= drop; }
    }
  }
  void start(const std::string& url, bool insecure) {
    stop();
    { std::lock_guard<std::mutex> l(mu); buf.clear(); pos = 0; src.clear(); srcPos = 0; }
    mp3dec_init(&dec); stopFlag = false; started = false; failed = false; ended = false; paused = false; resync = false; rebuf = true;
    int my = ++gen; int freq = 44100, ch = 2; Uint16 fmt = 0; Mix_QuerySpec(&freq, &fmt, &ch); outHz = freq; outCh = ch;
    std::thread([this, url, insecure, my] {
      CURL* c = curl_easy_init(); if (!c) { failed = true; return; }
      curl_easy_setopt(c, CURLOPT_URL, url.c_str()); curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onData); Ctx cx{this, my}; curl_easy_setopt(c, CURLOPT_WRITEDATA, &cx);
      curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L); curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L); curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(c, CURLOPT_USERAGENT, "Couchtunes");
      curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 100L); curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);
      if (insecure) { curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L); }
      else for (const char* ca : {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/certs/ca-bundle.crt", "/etc/pki/tls/certs/ca-bundle.crt"}) { FILE* f = fopen(ca, "r"); if (f) { fclose(f); curl_easy_setopt(c, CURLOPT_CAINFO, ca); break; } }
      CURLcode rc = curl_easy_perform(c); long hc = 0; curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &hc); curl_easy_cleanup(c);
      if (gen == my && !stopFlag) { if (rc != CURLE_OK || hc >= 400) failed = true; else ended = true; }
    }).detach();
    Mix_HookMusic(hook, this);
  }
  void stop() { stopFlag = true; ++gen; Mix_HookMusic(nullptr, nullptr); }
};
