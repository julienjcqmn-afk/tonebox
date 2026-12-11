// Rendering: applies note edits on the WORLD parameters and resynthesizes.
// Untouched regions keep the original samples (bit-exact), edited regions are crossfaded in.
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include "tonebox.h"
#include "world/synthesis.h"

namespace tonebox {

namespace {

// Piecewise-linear, monotonic map between input frames and output frames (for timing edits).
struct TimeMap {
  std::vector<double> in, out;
  double to_input(double o) const {
    if (o <= out.front()) return in.front() + (o - out.front());
    if (o >= out.back()) return in.back() + (o - out.back());
    size_t k = std::upper_bound(out.begin(), out.end(), o) - out.begin();
    double o0 = out[k - 1], o1 = out[k], i0 = in[k - 1], i1 = in[k];
    return o1 > o0 ? i0 + (i1 - i0) * (o - o0) / (o1 - o0) : i0;
  }
};

TimeMap build_time_map(const std::vector<Note>& notes, const Edits& e, int frames, double fsec) {
  TimeMap m; m.in.push_back(0); m.out.push_back(0);
  for (const Note& n : notes) {
    auto it = e.notes.find(n.id);
    double shift = 0, stretch = 1;
    if (it != e.notes.end()) { shift = it->second.time_shift / fsec; stretch = std::max(0.1, it->second.stretch); }
    double os = n.start + shift, oe = os + (n.end - n.start) * stretch;
    // keep the map monotonic: a note may not move before the end of the previous one
    double floor_out = m.out.back(), floor_in = m.in.back();
    if (n.start < floor_in) continue;
    if (os < floor_out) { oe += floor_out - os; os = floor_out; }
    m.in.push_back(n.start); m.out.push_back(os);
    m.in.push_back(n.end); m.out.push_back(oe);
  }
  double tail = m.out.back() - m.in.back();
  m.in.push_back(frames); m.out.push_back(frames + tail);
  return m;
}

// Raised-cosine fade weight: 0 outside [s, e), ramps over `ramp` frames at each edge.
double edge_weight(double f, double s, double e, double ramp) {
  if (f < s - ramp || f >= e + ramp) return 0;
  double w = 1;
  if (f < s + ramp) w = std::min(w, (f - (s - ramp)) / (2 * ramp));
  if (f > e - ramp) w = std::min(w, ((e + ramp) - f) / (2 * ramp));
  w = std::clamp(w, 0.0, 1.0);
  return 0.5 - 0.5 * std::cos(M_PI * w);
}

}  // namespace

Audio render(const Analysis& a, const std::vector<Note>& notes, const Edits& edits) {
  const int N = int(a.frames()), bins = a.fft_size / 2 + 1, fs = a.sample_rate;
  const double fsec = a.frame_seconds(), ramp = std::max(1.0, edits.transition_ms / 1000.0 / fsec / 2);

  bool any = false, timing = false;
  for (auto& [id, ne] : edits.notes) {
    if (!ne.is_identity()) any = true;
    if (ne.time_shift != 0 || ne.stretch != 1) timing = true;
  }
  if (!any || N == 0 || notes.empty()) return a.source;  // nothing (editable) to change

  // Per input frame: pitch delta (semitones), formant (semitones), gain (dB), and "edited" weight.
  std::vector<double> dpitch(N, 0), dform(N, 0), dgain(N, 0), touched(N, 0);
  for (const Note& n : notes) {
    auto it = edits.notes.find(n.id);
    if (it == edits.notes.end() || it->second.is_identity()) continue;
    const NoteEdit& e = it->second;
    PitchParts p = split_pitch(a, n);
    for (int f = std::max(0, int(n.start - ramp)); f < std::min(N, int(n.end + ramp)); ++f) {
      double w = edge_weight(f, n.start, n.end, ramp);
      if (w <= 0) continue;
      double inner = 0;
      if (f >= n.start && f < n.end) {
        int k = f - n.start;
        inner = (e.drift - 1) * p.drift[k] + (e.vibrato - 1) * p.vibrato[k];
      }
      dpitch[f] += w * (e.pitch_shift + inner);
      dform[f] += w * e.formant;
      dgain[f] += w * e.gain_db;
      touched[f] = std::max(touched[f], w);
    }
  }

  // Output frames: map back to input positions, interpolate parameters, apply edits.
  TimeMap tm = build_time_map(notes, edits, N, fsec);
  const int M = timing ? std::max(1, int(std::lround(tm.out.back()))) : N;
  std::vector<double> f0(M, 0);
  std::vector<std::vector<double>> sp(M, std::vector<double>(bins)), ap(M, std::vector<double>(bins));
  std::vector<double> tw(M, 0);
  std::vector<double> warped(bins);
  for (int j = 0; j < M; ++j) {
    double p = timing ? std::clamp(tm.to_input(j), 0.0, double(N - 1)) : j;
    int i0 = int(p), i1 = std::min(N - 1, i0 + 1); double fr = p - i0;
    double dp = dpitch[i0] * (1 - fr) + dpitch[i1] * fr, dfm = dform[i0] * (1 - fr) + dform[i1] * fr;
    double dg = dgain[i0] * (1 - fr) + dgain[i1] * fr;
    if (!a.level_fix_db.empty()) dg += a.level_fix_db[i0] * (1 - fr) + a.level_fix_db[i1] * fr;
    tw[j] = timing ? 1.0 : touched[i0] * (1 - fr) + touched[i1] * fr;
    // pitch: interpolate in semitones between voiced frames; keep voiced/unvoiced of the nearer frame
    int near = fr < 0.5 ? i0 : i1;
    if (a.f0[near] > 0) {
      double m0 = a.f0[i0] > 0 ? hz_to_midi(a.f0[i0]) : hz_to_midi(a.f0[near]);
      double m1 = a.f0[i1] > 0 ? hz_to_midi(a.f0[i1]) : hz_to_midi(a.f0[near]);
      f0[j] = midi_to_hz(m0 * (1 - fr) + m1 * fr + dp);
    }
    for (int b = 0; b < bins; ++b) {
      sp[j][b] = a.spectrum[i0][b] * (1 - fr) + a.spectrum[i1][b] * fr;
      ap[j][b] = a.aperiodic[i0][b] * (1 - fr) + a.aperiodic[i1][b] * fr;
    }
    if (dfm != 0) {  // formant shift: stretch the envelope along frequency
      double r = std::pow(2.0, dfm / 12.0);
      for (int b = 0; b < bins; ++b) {
        double src = b / r; int s0 = int(src);
        warped[b] = s0 + 1 < bins ? sp[j][s0] * (1 - (src - s0)) + sp[j][s0 + 1] * (src - s0) : sp[j][bins - 1] * 1e-3;
      }
      sp[j] = warped;
    }
    if (dg != 0) { double g = std::pow(10.0, dg / 10.0); for (double& v : sp[j]) v *= g; }
  }

  std::vector<const double*> spp(M), app(M);
  for (int j = 0; j < M; ++j) { spp[j] = sp[j].data(); app[j] = ap[j].data(); }
  const int out_len = timing ? int(std::lround(M * fsec * fs)) : int(a.source.samples.size());
  Audio out; out.sample_rate = fs; out.samples.assign(out_len, 0);
  Synthesis(f0.data(), M, spp.data(), app.data(), a.fft_size, a.frame_period_ms, fs, out_len, out.samples.data());
  if (timing) return out;  // timing edits: everything is resynthesized

  // No timing edits: keep the original audio where nothing changed, crossfade into the edited parts.
  const double spf = fsec * fs;
  for (int s = 0; s < out_len; ++s) {
    double fpos = s / spf; int i0 = std::min(N - 1, int(fpos)), i1 = std::min(N - 1, i0 + 1);
    double w = tw[i0] + (tw[i1] - tw[i0]) * (fpos - i0);
    out.samples[s] = w <= 0 ? a.source.samples[s] : w * out.samples[s] + (1 - w) * a.source.samples[s];
  }
  return out;
}

// ---------- scales ----------
Edits tune_to_scale(const std::vector<Note>& notes, const std::string& key, const std::string& scale,
                    double amount, double drift) {
  static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
  static const char* flats[] = {"C", "Db", "D", "Eb", "E", "F", "Gb", "G", "Ab", "A", "Bb", "B"};
  int root = -1;
  for (int k = 0; k < 12; ++k) if (key == names[k] || key == flats[k]) root = k;
  if (root < 0) throw std::runtime_error("unknown key: " + key);
  std::vector<int> steps;
  if (scale == "major") steps = {0, 2, 4, 5, 7, 9, 11};
  else if (scale == "minor") steps = {0, 2, 3, 5, 7, 8, 10};
  else if (scale == "chromatic") steps = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
  else if (scale == "pentatonic") steps = {0, 2, 4, 7, 9};
  else if (scale == "minor-pentatonic") steps = {0, 3, 5, 7, 10};
  else if (scale == "blues") steps = {0, 3, 5, 6, 7, 10};
  else throw std::runtime_error("unknown scale: " + scale);
  Edits e;
  for (const Note& n : notes) {
    double best = 1e9;
    for (int oct = -1; oct <= 11; ++oct) for (int s : steps) {
      double target = 12 * oct + root + s;
      if (std::fabs(target - n.pitch) < std::fabs(best - n.pitch)) best = target;
    }
    NoteEdit ne; ne.pitch_shift = (best - n.pitch) * amount; ne.drift = drift;
    if (std::fabs(ne.pitch_shift) > 1e-4 || drift != 1) e.notes[n.id] = ne;
  }
  return e;
}

}  // namespace tonebox
