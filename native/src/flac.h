// FLAC playback without SDL_mixer's FLAC support (the TV's SDL_mixer has none): dr_flac decodes in memory, and SDL_mixer's
// music hook pulls the PCM, converts it to the mixer's channels and rate, and handles pause and seeking.
#pragma once
#include <SDL2/SDL.h>
#include <SDL2/SDL_mixer.h>
#include <atomic>
#include <mutex>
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

  bool open(const std::string& data) {
    close();
    f = drflac_open_memory(data.data(), data.size(), nullptr);
    if (!f) return false;
    int hz; Uint16 fm; int ch; if (Mix_QuerySpec(&hz, &fm, &ch) == 0) return close(), false;
    outHz = hz; outFmt = fm; outCh = ch;
    if (fm != AUDIO_S16SYS) return close(), false;
    src.assign(8192 * 2, 0); srcN = 0; srcPos = 0; eof = false; done = false; paused = false;
    Mix_HookMusic(&FlacTrack::hook, this);
    return true;
  }
  void close() {
    Mix_HookMusic(nullptr, nullptr);
    std::lock_guard<std::mutex> g(mu);
    if (f) { drflac_close(f); f = nullptr; }
  }
  double lengthSeconds() const { return f && f->sampleRate ? (double)f->totalPCMFrameCount / f->sampleRate : 0; }
  void seek(double sec) {
    std::lock_guard<std::mutex> g(mu);
    if (!f) return;
    drflac_uint64 fr = (drflac_uint64)(std::max(0.0, sec) * f->sampleRate);
    if (f->totalPCMFrameCount && fr >= f->totalPCMFrameCount) fr = f->totalPCMFrameCount - 1;
    drflac_seek_to_pcm_frame(f, fr); srcN = 0; srcPos = 0; eof = false;
  }

  // pull more source frames; keeps whatever is left after srcPos
  void refill() {
    size_t keep = srcN > (size_t)srcPos ? srcN - (size_t)srcPos : 0;
    if (keep && (size_t)srcPos > 0) memmove(src.data(), src.data() + (size_t)srcPos * 2, keep * 2 * sizeof(short));
    srcPos -= (double)(size_t)srcPos; srcN = keep;
    size_t want = 4096; if (src.size() < (srcN + want) * 2) src.resize((srcN + want) * 2);
    if (eof) return;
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
      if (t->srcPos + 1 >= (double)t->srcN) { t->refill(); if (t->srcPos + 1 >= (double)t->srcN) { if (t->eof) break; } }
      size_t p = (size_t)t->srcPos; double fr = t->srcPos - (double)p;
      size_t q = p + 1 < t->srcN ? p + 1 : p;
      for (int c = 0; c < t->outCh; c++) {
        int sc = c < 2 ? c : 1;
        double v = t->src[p * 2 + sc] * (1 - fr) + t->src[q * 2 + sc] * fr;
        out[i * t->outCh + c] = (short)v;
      }
      t->srcPos += step;
    }
    if (i < frames) { SDL_memset(out + (size_t)i * t->outCh, 0, (size_t)(frames - i) * t->outCh * sizeof(short)); t->done = true; }
  }
};
