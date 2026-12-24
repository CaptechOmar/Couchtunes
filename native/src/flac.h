// FLAC playback without SDL_mixer's FLAC support (the TV's SDL_mixer has none): dr_flac decodes in memory, and SDL_mixer's
// music hook pulls the PCM, converts it to the mixer's channels and rate, and handles pause and seeking.
#pragma once
#include <SDL2/SDL.h>
#include <SDL2/SDL_mixer.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include "net.h"
#include <vector>
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#include "dr_flac.h"

struct FlacTrack {
  drflac* f = nullptr; std::mutex mu;
  std::atomic<bool> paused{false}, done{false};
  int outHz = 44100, outCh = 2; Uint16 outFmt = AUDIO_S16SYS;
  std::vector<short> src;       // decoded, interleaved stereo at the file's rate
  size_t srcN = 0;              // frames in src
  double srcPos = 0;            // position inside src, in frames
  bool eof = false;

  static bool looksLikeFlac(const std::string& d) { return d.size() > 4 && d.compare(0, 4, "fLaC") == 0; }

  // the song may still be downloading: decoding only runs while at least MARGIN bytes beyond the read position have arrived
  static constexpr size_t MARGIN = 384 * 1024;
  std::shared_ptr<ByteStream> st; size_t rpos = 0; bool starved = false;

  static size_t onRead(void* ud, void* out, size_t n) {
    FlacTrack* t = (FlacTrack*)ud; std::lock_guard<std::mutex> g(t->st->m);
    const std::string& b = t->st->buf; if (t->rpos >= b.size()) return 0;
    size_t k = std::min(n, b.size() - t->rpos); memcpy(out, b.data() + t->rpos, k); t->rpos += k; return k;
  }
  static drflac_bool32 onSeek(void* ud, int off, drflac_seek_origin o) {
    FlacTrack* t = (FlacTrack*)ud; std::lock_guard<std::mutex> g(t->st->m);
    long long p = (o == DRFLAC_SEEK_SET ? 0 : (long long)t->rpos) + off;
    if (p < 0 || (!t->st->done && (size_t)p > t->st->buf.size()) || (t->st->done && (size_t)p > t->st->buf.size())) return DRFLAC_FALSE;
    t->rpos = (size_t)p; return DRFLAC_TRUE;
  }
  static drflac_bool32 onTell(void* ud, drflac_int64* pos) { *pos = (drflac_int64)((FlacTrack*)ud)->rpos; return DRFLAC_TRUE; }
  bool enough() {   // can the decoder safely run?
    if (!st) return false; if (st->done) return true;
    return st->size() >= rpos + MARGIN;
  }

  bool open(const std::string& data) {   // whole file already in memory
    auto s = std::make_shared<ByteStream>(); s->buf = data; s->done = true; return openStream(s);
  }
  bool openStream(std::shared_ptr<ByteStream> s) {
    close(); st = s; rpos = 0; starved = false;
    f = drflac_open(&FlacTrack::onRead, &FlacTrack::onSeek, &FlacTrack::onTell, this, nullptr);
    if (!f) { st.reset(); return false; }
    int hz; Uint16 fm; int ch; if (Mix_QuerySpec(&hz, &fm, &ch) == 0) return close(), false;
    outHz = hz; outCh = ch; outFmt = fm;
    if (fm != AUDIO_S16SYS) return close(), false;
    src.assign(8192 * 2, 0); srcN = 0; srcPos = 0; eof = false; done = false; paused = false;
    Mix_HookMusic(&FlacTrack::hook, this);
    return true;
  }
  void close() {
    Mix_HookMusic(nullptr, nullptr);
    std::lock_guard<std::mutex> g(mu);
    if (f) { drflac_close(f); f = nullptr; }
    if (st) { st->abort = true; st.reset(); }
  }
  double lengthSeconds() const { return f && f->sampleRate ? (double)f->totalPCMFrameCount / f->sampleRate : 0; }
  bool seek(double sec) {
    std::lock_guard<std::mutex> g(mu);
    if (!f) return false;
    drflac_uint64 fr = (drflac_uint64)(std::max(0.0, sec) * f->sampleRate);
    if (f->totalPCMFrameCount && fr >= f->totalPCMFrameCount) fr = f->totalPCMFrameCount - 1;
    if (!st->done && f->totalPCMFrameCount) {   // only inside what has been downloaded so far
      long long tot = st->total; if (tot <= 0) return false;
      double frac = (double)fr / (double)f->totalPCMFrameCount;
      if ((size_t)(frac * (double)tot * 1.02) + MARGIN > st->size()) return false;
    }
    bool ok = drflac_seek_to_pcm_frame(f, fr); srcN = 0; srcPos = 0; eof = false; return ok;
  }

  // pull more source frames; keeps whatever is left after srcPos
  void refill() {
    size_t keep = srcN > (size_t)srcPos ? srcN - (size_t)srcPos : 0;
    if (keep && (size_t)srcPos > 0) memmove(src.data(), src.data() + (size_t)srcPos * 2, keep * 2 * sizeof(short));
    srcPos -= (double)(size_t)srcPos; srcN = keep;
    size_t want = 4096; if (src.size() < (srcN + want) * 2) src.resize((srcN + want) * 2);
    starved = false;
    if (eof) return;
    if (!enough()) { starved = true; return; }
    std::vector<short> tmp(want * f->channels);
    drflac_uint64 got = drflac_read_pcm_frames_s16(f, want, tmp.data());
    if (got == 0) { eof = true; return; }
    for (drflac_uint64 i = 0; i < got; i++) {
      short l = tmp[i * f->channels], r = f->channels > 1 ? tmp[i * f->channels + 1] : l;
      src[(srcN + i) * 2] = l; src[(srcN + i) * 2 + 1] = r;
    }
    srcN += (size_t)got;
  }

  static void hook(void* ud, Uint8* stream, int len) {
    FlacTrack* t = (FlacTrack*)ud; short* out = (short*)stream; int frames = len / (int)sizeof(short) / t->outCh;
    std::lock_guard<std::mutex> g(t->mu);
    if (!t->f || t->paused) { SDL_memset(stream, 0, len); return; }
    double step = (double)t->f->sampleRate / t->outHz; int i = 0;
    for (; i < frames; i++) {
      if (t->srcPos + 1 >= (double)t->srcN) { t->refill(); if (t->srcPos + 1 >= (double)t->srcN) { if (t->eof || t->starved) break; } }
      size_t p = (size_t)t->srcPos; double fr = t->srcPos - (double)p;
      size_t q = p + 1 < t->srcN ? p + 1 : p;
      for (int c = 0; c < t->outCh; c++) {
        int sc = c < 2 ? c : 1;
        double v = t->src[p * 2 + sc] * (1 - fr) + t->src[q * 2 + sc] * fr;
        out[i * t->outCh + c] = (short)v;
      }
      t->srcPos += step;
    }
    if (i < frames) { SDL_memset(out + (size_t)i * t->outCh, 0, (size_t)(frames - i) * t->outCh * sizeof(short)); if (t->eof) t->done = true; }
  }
};
