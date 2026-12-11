// Analysis with the WORLD vocoder (Harvest pitch, CheapTrick envelope, D4C aperiodicity)
// and note detection on top of the pitch curve.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <stdexcept>
#include "tonebox.h"
#include "world/cheaptrick.h"
#include "world/d4c.h"
#include "world/harvest.h"
#include "world/synthesis.h"

namespace tonebox {

double hz_to_midi(double hz) { return 69.0 + 12.0 * std::log2(hz / 440.0); }
double midi_to_hz(double m) { return 440.0 * std::pow(2.0, (m - 69.0) / 12.0); }

std::string note_name(double midi) {
  static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
  int n = int(std::lround(midi)); int cents = int(std::lround((midi - n) * 100));
  char buf[32]; std::snprintf(buf, sizeof buf, "%s%d %+dc", names[((n % 12) + 12) % 12], n / 12 - 1, cents);
  return buf;
}

Analysis analyze(const Audio& audio, const AnalyzeOptions& opt) {
  if (!(opt.frame_period_ms > 0) || audio.sample_rate < 8000) throw std::invalid_argument("bad analysis settings or sample rate");
  if (audio.samples.size() < size_t(audio.sample_rate / 10)) throw std::invalid_argument("audio too short to analyse (< 0.1 s)");
  Analysis a; a.sample_rate = audio.sample_rate; a.frame_period_ms = opt.frame_period_ms; a.source = audio;
  const int n = int(audio.samples.size()), fs = audio.sample_rate;
  HarvestOption ho; InitializeHarvestOption(&ho);
  ho.f0_floor = opt.f0_floor; ho.f0_ceil = opt.f0_ceil; ho.frame_period = opt.frame_period_ms;
  const int frames = GetSamplesForHarvest(fs, n, opt.frame_period_ms);
  std::vector<double> t(frames); a.f0.assign(frames, 0);
  Harvest(audio.samples.data(), n, fs, &ho, t.data(), a.f0.data());

  CheapTrickOption co; InitializeCheapTrickOption(fs, &co); co.f0_floor = opt.f0_floor;
  co.fft_size = GetFFTSizeForCheapTrick(fs, &co); a.fft_size = co.fft_size;
  const int bins = a.fft_size / 2 + 1;
  a.spectrum.assign(frames, std::vector<double>(bins)); a.aperiodic.assign(frames, std::vector<double>(bins));
  std::vector<double*> sp(frames), ap(frames);
  for (int i = 0; i < frames; ++i) { sp[i] = a.spectrum[i].data(); ap[i] = a.aperiodic[i].data(); }
  CheapTrick(audio.samples.data(), n, fs, t.data(), a.f0.data(), frames, &co, sp.data());
  D4COption dop; InitializeD4COption(&dop);
  D4C(audio.samples.data(), n, fs, t.data(), a.f0.data(), frames, a.fft_size, &dop, ap.data());

  // loudness per frame: RMS of the waveform around the frame centre
  a.energy_db.assign(frames, -120);
  const int half = int(fs * opt.frame_period_ms / 1000.0);
  for (int i = 0; i < frames; ++i) {
    long c = std::lround(t[i] * fs); double s = 0; int cnt = 0;
    for (long k = std::max(0L, c - half); k < std::min<long>(n, c + half); ++k, ++cnt) s += audio.samples[k] * audio.samples[k];
    a.energy_db[i] = cnt ? 10 * std::log10(s / cnt + 1e-12) : -120;
  }
  // The pitch tracker also "hears" pitch in near-silence (breaths, room noise, fade-outs).
  // Frames far below the loudest part are treated as unvoiced.
  double peak = *std::max_element(a.energy_db.begin(), a.energy_db.end());
  const double gate = std::max(peak - 35.0, -70.0);
  for (int i = 0; i < frames; ++i) if (a.energy_db[i] < gate) a.f0[i] = 0;

  // The vocoder's resynthesis is not exactly level-matched to the original (often ~1-2 dB off).
  // Resynthesize once without edits and store a smooth per-frame correction, so edited notes
  // come out at the original loudness and crossfades are seamless.
  std::vector<double> y(n, 0);
  std::vector<const double*> csp(frames), cap(frames);
  for (int i = 0; i < frames; ++i) { csp[i] = sp[i]; cap[i] = ap[i]; }
  Synthesis(a.f0.data(), frames, csp.data(), cap.data(), a.fft_size, opt.frame_period_ms, fs, n, y.data());
  std::vector<double> fix(frames, 0);
  for (int i = 0; i < frames; ++i) {
    long c = std::lround(t[i] * fs); double so = 0, sy = 0;
    for (long k = std::max(0L, c - 2 * half); k < std::min<long>(n, c + 2 * half); ++k) {
      so += audio.samples[k] * audio.samples[k]; sy += y[k] * y[k];
    }
    fix[i] = (a.energy_db[i] > gate && sy > 0 && so > 0) ? std::clamp(10 * std::log10(so / sy), -12.0, 12.0) : 0;
  }
  a.level_fix_db.assign(frames, 0);
  for (int i = 0; i < frames; ++i) {  // smooth over ~50 ms
    double s = 0; int cnt = 0;
    for (int k = std::max(0, i - 5); k <= std::min(frames - 1, i + 5); ++k, ++cnt) s += fix[k];
    a.level_fix_db[i] = s / cnt;
  }
  return a;
}

// ---------- notes ----------
static double median(std::vector<double> v) {
  if (v.empty()) return 0;
  size_t m = v.size() / 2; std::nth_element(v.begin(), v.begin() + m, v.end());
  return v[m];
}

static void fill_stats(const Analysis& a, Note& n) {
  std::vector<double> mid;
  int len = n.end - n.start, skip = int(len * 0.15);
  for (int i = n.start + skip; i < n.end - skip; ++i) if (a.f0[i] > 0) mid.push_back(hz_to_midi(a.f0[i]));
  if (mid.empty()) for (int i = n.start; i < n.end; ++i) if (a.f0[i] > 0) mid.push_back(hz_to_midi(a.f0[i]));
  n.pitch = median(mid);
  PitchParts p = split_pitch(a, n);
  double sd = 0, sv = 0; int cnt = 0, crossings = 0;
  for (size_t i = size_t(skip); i + size_t(skip) < p.drift.size(); ++i) {
    sd += p.drift[i] * p.drift[i]; sv += p.vibrato[i] * p.vibrato[i]; ++cnt;
    if (i > size_t(skip) && (p.vibrato[i - 1] < 0) != (p.vibrato[i] < 0)) ++crossings;
  }
  if (cnt) {
    n.drift = std::sqrt(sd / cnt);
    n.vibrato_depth = 2 * std::sqrt(2.0) * std::sqrt(sv / cnt);  // sine peak-to-peak from RMS
    n.vibrato_rate = crossings / 2.0 / (cnt * a.frame_seconds());
  }
}

PitchParts split_pitch(const Analysis& a, const Note& n) {
  int len = n.end - n.start; PitchParts p; p.drift.assign(len, 0); p.vibrato.assign(len, 0);
  std::vector<double> dev(len, 0); std::vector<char> ok(len, 0);
  for (int i = 0; i < len; ++i) if (a.f0[n.start + i] > 0) { dev[i] = hz_to_midi(a.f0[n.start + i]) - n.pitch; ok[i] = 1; }
  // fill unvoiced gaps by interpolation so the smoothing doesn't see jumps
  for (int i = 0, last = -1; i < len; ++i) if (ok[i]) {
    if (last < 0) for (int k = 0; k < i; ++k) dev[k] = dev[i];
    else for (int k = last + 1; k < i; ++k) dev[k] = dev[last] + (dev[i] - dev[last]) * (k - last) / double(i - last);
    last = i;
    if (i == len - 1) {}
  }
  int lastv = -1; for (int i = 0; i < len; ++i) if (ok[i]) lastv = i;
  if (lastv >= 0) for (int k = lastv + 1; k < len; ++k) dev[k] = dev[lastv];
  // drift = slow part (moving average ~ 1/3 s, slower than any vibrato), vibrato = the rest
  const int w = std::max(1, int(std::lround(0.09 / a.frame_seconds())));  // ~one vibrato cycle
  for (int i = 0; i < len; ++i) {
    int lo = std::max(0, i - w), hi = std::min(len - 1, i + w); double s = 0;
    for (int k = lo; k <= hi; ++k) s += dev[k];
    p.drift[i] = s / (hi - lo + 1); p.vibrato[i] = dev[i] - p.drift[i];
  }
  return p;
}

std::vector<Note> detect_notes(const Analysis& a) {
  const int N = int(a.frames()); const double fsec = a.frame_seconds();
  const int min_len = std::max(2, int(0.1 / fsec)), confirm = std::max(2, int(0.04 / fsec));
  std::vector<double> midi(N, 0);
  for (int i = 0; i < N; ++i) if (a.f0[i] > 0) midi[i] = hz_to_midi(a.f0[i]);
  // smoothed pitch (median over ~45 ms of voiced frames)
  std::vector<double> sm(N, 0);
  for (int i = 0; i < N; ++i) if (a.f0[i] > 0) {
    std::vector<double> v;
    for (int k = std::max(0, i - 4); k <= std::min(N - 1, i + 4); ++k) if (a.f0[k] > 0) v.push_back(midi[k]);
    sm[i] = median(v);
  }
  std::vector<std::pair<int, int>> segs;
  int i = 0;
  while (i < N) {
    if (a.f0[i] <= 0) { ++i; continue; }
    int run_end = i;  // voiced run, bridging unvoiced gaps up to 15 ms
    while (run_end < N) {
      if (a.f0[run_end] > 0) { ++run_end; continue; }
      int g = run_end; while (g < N && a.f0[g] <= 0 && g - run_end <= 3) ++g;
      if (g < N && a.f0[g] > 0 && g - run_end <= 3) run_end = g; else break;
    }
    // split the run at pitch changes and at new attacks
    int seg_start = i;
    std::vector<double> ref;
    for (int k = i; k < run_end; ++k) {
      if (a.f0[k] <= 0) continue;
      double r = ref.empty() ? sm[k] : median(std::vector<double>(ref.end() - std::min<size_t>(ref.size(), 40), ref.end()));
      bool split = false; int at = k;
      if (!ref.empty() && std::fabs(sm[k] - r) > 0.75 && k + confirm < run_end) {
        bool held = true; double target = sm[k + confirm];
        for (int q = k; q <= k + confirm; ++q) if (a.f0[q] > 0 && std::fabs(sm[q] - r) <= 0.75) { held = false; break; }
        if (held && std::fabs(target - r) > 0.75) {
          // split where the glide crosses halfway between the old and the new pitch
          double halfway = (r + target) / 2; at = k;
          for (int q = k; q <= k + confirm; ++q) if (a.f0[q] > 0 && (sm[q] - halfway) * (r - halfway) <= 0) { at = q; break; }
          split = true;
        }
      }
      if (!split && k - seg_start > min_len && k >= 8) {  // same pitch, new attack: dip then rise in loudness
        double dip = *std::min_element(a.energy_db.begin() + k - 6, a.energy_db.begin() + k);
        double before = *std::max_element(a.energy_db.begin() + std::max(seg_start, k - 20), a.energy_db.begin() + k - 6);
        if (before - dip > 6 && a.energy_db[k] - dip > 6) {
          at = int(std::min_element(a.energy_db.begin() + k - 6, a.energy_db.begin() + k) - a.energy_db.begin());
          split = true;
        }
      }
      if (split && at - seg_start >= min_len) { segs.push_back({seg_start, at}); seg_start = at; ref.clear(); }
      ref.push_back(sm[k]);
    }
    segs.push_back({seg_start, run_end});
    i = run_end;
  }
  // merge segments that are too short into the closest neighbour (in pitch)
  std::vector<Note> notes;
  for (auto& s : segs) { Note n; n.start = s.first; n.end = s.second; fill_stats(a, n); notes.push_back(n); }
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t k = 0; k < notes.size(); ++k) {
      if (notes[k].end - notes[k].start >= min_len) continue;
      long best = -1; double bd = 1e9;
      if (k > 0 && notes[k - 1].end == notes[k].start) { bd = std::fabs(notes[k - 1].pitch - notes[k].pitch); best = long(k) - 1; }
      if (k + 1 < notes.size() && notes[k + 1].start == notes[k].end && std::fabs(notes[k + 1].pitch - notes[k].pitch) < bd) best = long(k) + 1;
      if (best < 0) { notes.erase(notes.begin() + k); changed = true; break; }  // isolated blip
      if (k > 0 && k + 1 < notes.size() && notes[k - 1].end == notes[k].start && notes[k + 1].start == notes[k].end) {
        // a glide between two notes: give each side its half, split where the pitch crosses the midpoint
        double mid = (notes[k - 1].pitch + notes[k + 1].pitch) / 2; int at = (notes[k].start + notes[k].end) / 2;
        for (int f = notes[k].start; f < notes[k].end; ++f)
          if (a.f0[f] > 0 && (hz_to_midi(a.f0[f]) - mid) * (notes[k - 1].pitch - mid) <= 0) { at = f; break; }
        notes[k - 1].end = at; notes[k + 1].start = at;
        notes.erase(notes.begin() + k); changed = true; break;
      }
      Note& t = notes[best]; t.start = std::min(t.start, notes[k].start); t.end = std::max(t.end, notes[k].end);
      notes.erase(notes.begin() + k); changed = true; break;
    }
  }
  for (size_t k = 0; k < notes.size(); ++k) { notes[k].id = int(k) + 1; fill_stats(a, notes[k]); }
  return notes;
}

}  // namespace tonebox
