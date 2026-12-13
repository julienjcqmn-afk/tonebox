// Rendering. Untouched regions keep the original samples (bit-exact), edited regions are crossfaded in.
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include "tonebox.h"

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

}  // namespace

// Raised-cosine fade weight: 0 outside [s, e), ramps over `ramp` frames at each edge.
double detail::edge_weight(double f, double s, double e, double ramp) {
  if (f < s - ramp || f >= e + ramp) return 0;
  double w = 1;
  if (f < s + ramp) w = std::min(w, (f - (s - ramp)) / (2 * ramp));
  if (f > e - ramp) w = std::min(w, ((e + ramp) - f) / (2 * ramp));
  w = std::clamp(w, 0.0, 1.0);
  return 0.5 - 0.5 * std::cos(M_PI * w);
}

Audio render(const Analysis& a, const std::vector<Note>& notes, const Edits& edits) {
  bool any = false;
  for (auto& [id, ne] : edits.notes) if (!ne.is_identity()) any = true;
  if (!any || a.frames() == 0 || notes.empty()) return a.source;  // nothing (editable) to change
  return a.mode == Mode::chords ? detail::render_chords(a, notes, edits) : detail::render_voice(a, notes, edits);
}

// Voice: TD-PSOLA. Grains of two periods, cut around the analysis pitch marks, are laid down again
// one *new* period apart (higher pitch = closer together). Each grain keeps the voice's own
// waveform, so the timbre, breath and attack stay natural. Unvoiced parts are copied as they are.
// Formant shifts squeeze or stretch the grains themselves; timing edits repeat or skip grains.
Audio detail::render_voice(const Analysis& a, const std::vector<Note>& notes, const Edits& edits) {
  const int N = int(a.frames()), fs = a.sample_rate, nch = a.source.channel_count();
  const double fsec = a.frame_seconds(), spf = fsec * fs, ramp = std::max(1.0, edits.transition_ms / 1000.0 / fsec / 2);
  const long len = long(a.source.samples.size());
  const auto& marks = a.marks;
  if (marks.size() < 3) return a.source;

  bool timing = false;
  for (auto& [id, ne] : edits.notes) if (ne.time_shift != 0 || ne.stretch != 1) timing = true;

  // Per input frame: pitch change (semitones), formant (semitones), gain (dB), and how "edited" it is.
  std::vector<double> dpitch(static_cast<size_t>(N), 0), dform(size_t(N), 0), dgain(size_t(N), 0), touched(size_t(N), 0);
  for (const Note& n : notes) {
    auto it = edits.notes.find(n.id);
    if (it == edits.notes.end() || it->second.is_identity()) continue;
    const NoteEdit& e = it->second;
    PitchParts p = split_pitch(a, n);
    // straightening leaves the note's natural attack (first 50 ms) and release (last 30 ms) alone
    const double att = 0.05 / fsec, rel = 0.03 / fsec;
    // a glide longer than half the note would never reach the new pitch: keep it within the note
    const double nramp = std::max(1.0, std::min(ramp, 0.5 * (n.end - n.start)));
    for (int f = std::max(0, int(n.start - nramp)); f < std::min(N, int(n.end + nramp)); ++f) {
      const double w = edge_weight(f, n.start, n.end, nramp);
      if (w <= 0) continue;
      // first half of the edge: fade from the original into the (not yet moved) resynthesis, which
      // is practically identical to it; second half: glide the pitch. So two copies at different
      // pitches are never mixed (that mix is what sounds phasey/warbly).
      const double wm = std::min(1.0, 2 * w);
      double wp = std::clamp(2 * w - 1, 0.0, 1.0); wp = 0.5 - 0.5 * std::cos(M_PI * wp);
      double inner = 0;
      if (f >= n.start && f < n.end) {
        size_t k = size_t(f - n.start);
        double shape = std::clamp(std::min((f - n.start) / att, (n.end - 1 - f) / rel), 0.0, 1.0);
        shape = 0.5 - 0.5 * std::cos(M_PI * shape);
        inner = (e.drift - 1) * p.drift[k] * shape + (e.vibrato - 1) * p.vibrato[k];
      }
      dpitch[size_t(f)] += wp * (e.pitch_shift + inner);
      dform[size_t(f)] += wp * e.formant;
      dgain[size_t(f)] += wp * e.gain_db;
      touched[size_t(f)] = std::max(touched[size_t(f)], wm);
    }
  }
  auto at = [&](const std::vector<double>& v, double fr) {
    fr = std::clamp(fr, 0.0, double(N - 1)); int i0 = int(fr), i1 = std::min(N - 1, i0 + 1);
    return v[size_t(i0)] + (v[size_t(i1)] - v[size_t(i0)]) * (fr - i0);
  };
  auto voiced = [&](double fr) {
    int i = std::clamp(int(std::lround(fr)), 0, N - 1);
    return i < int(a.f0.size()) && a.f0[size_t(i)] > 0;
  };

  TimeMap tm = build_time_map(notes, edits, N, fsec);
  const long out_len = timing ? std::max(1L, long(std::lround(tm.out.back() * spf))) : len;
  std::vector<std::vector<double>> y(static_cast<size_t>(nch), std::vector<double>(size_t(out_len), 0.0));

  // synthesis marks: start where the first analysis mark is, then step one (new) period at a time
  double t_out = marks[0];
  size_t k = 0;
  const double min_half = fs / 1200.0, max_half = fs * 0.025;
  while (t_out < out_len) {
    const double fr_out = t_out / spf;
    const double t_in = timing ? tm.to_input(fr_out) * spf : t_out;
    const double fr = t_in / spf;
    // the analysis marks around t_in (marks are sorted; walk from the last one)
    while (k + 1 < marks.size() && marks[k + 1] <= t_in) ++k;
    const bool v = voiced(fr);
    const double r = v ? std::pow(2.0, at(dpitch, fr) / 12) : 1.0;  // pitch ratio
    const double q = std::pow(2.0, at(dform, fr) / 12);             // formant ratio
    const double g = std::pow(10.0, at(dgain, fr) / 20) * (v ? q / r : 1.0);  // keep the level
    // Lowering the pitch (fewer, longer cycles than the input has): blend the two cycles around t_in
    // by where t_in lies between them, so skipping cycles doesn't step. Otherwise, and for noise, the
    // nearest grain (blending two noise grains would thin them out).
    size_t ms[2]; double mw[2]; int count = 1;
    {
      const size_t k0 = std::clamp<size_t>(k, 1, marks.size() - 2), k1 = std::clamp<size_t>(k + 1, 1, marks.size() - 2);
      const double span = marks[k1] - marks[k0];
      const double alpha = span > 0 ? std::clamp((t_in - marks[k0]) / span, 0.0, 1.0) : 0.0;
      // (measured: blending helps when lowering, where cycles get skipped; when raising, the nearest
      // cycle measured cleaner)
      if (v && r < 1 - 1e-9 && k1 != k0 && alpha > 1e-6 && alpha < 1 - 1e-6) { ms[0] = k0; ms[1] = k1; mw[0] = 1 - alpha; mw[1] = alpha; count = 2; }
      else { ms[0] = alpha < 0.5 ? k0 : k1; mw[0] = 1; }
    }
    double step = 0;
    for (int gi = 0; gi < count; ++gi) {
      const size_t m = ms[gi];
      const double left = std::clamp(marks[m] - marks[m - 1], min_half, max_half);
      const double right = std::clamp(marks[m + 1] - marks[m], min_half, max_half);
      step += mw[gi] * right;
      const double gw = g * mw[gi];
      // grain: input [mark - left, mark + right], read q times faster (formant), Hann on each side
      const long o0 = long(std::ceil(t_out - left / q)), o1 = long(std::floor(t_out + right / q));
      for (long o = std::max(0L, o0); o <= std::min(out_len - 1, o1); ++o) {
        const double u = (o - t_out) * q;  // offset in the input
        const double w = u < 0 ? 0.5 + 0.5 * std::cos(M_PI * u / left) : 0.5 + 0.5 * std::cos(M_PI * u / right);
        const double src = marks[m] + u; const long s0 = long(std::floor(src));
        if (s0 < 1 || s0 + 2 >= len) continue;
        const double t = src - s0;
        // cubic (Catmull-Rom) between samples: keeps the highs that straight-line interpolation dulls
        const double c0 = -0.5 * t * (1 - t) * (1 - t), c1 = 1 - 2.5 * t * t + 1.5 * t * t * t,
                     c2 = t * (0.5 + 2 * t - 1.5 * t * t), c3 = -0.5 * t * t * (1 - t);
        for (int c = 0; c < nch; ++c) {
          const auto& x = a.source.channel(c);
          y[size_t(c)][size_t(o)] += gw * w * (c0 * x[size_t(s0 - 1)] + c1 * x[size_t(s0)] + c2 * x[size_t(s0 + 1)] + c3 * x[size_t(s0 + 2)]);
        }
      }
    }
    t_out += step / r;  // next synthesis mark: one new period later
  }

  Audio out; out.sample_rate = fs;
  if (timing) { out.set_channels(std::move(y)); return out; }  // timing edits: everything is resynthesized

  // No timing edits: keep the original audio where nothing changed, crossfade into the edited parts.
  std::vector<std::vector<double>> chans(static_cast<size_t>(nch));
  for (int c = 0; c < nch; ++c) chans[size_t(c)] = a.source.channel(c);
  for (long s = 0; s < len; ++s) {
    const double w = at(touched, s / spf);
    if (w <= 0) continue;
    for (int c = 0; c < nch; ++c) chans[size_t(c)][size_t(s)] = w * y[size_t(c)][size_t(s)] + (1 - w) * chans[size_t(c)][size_t(s)];
  }
  out.set_channels(std::move(chans));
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
    NoteEdit ne; ne.pitch_shift = (best - n.pitch) * amount;
    if (std::fabs(ne.pitch_shift) > 1e-4) { ne.drift = drift; e.notes[n.id] = ne; }
  }
  return e;
}

}  // namespace tonebox
