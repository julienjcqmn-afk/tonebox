// Chords mode: find several notes at once, and move single notes inside a chord.
//
// Finding notes (per STFT frame, iterative "estimate and subtract", after Klapuri 2006):
//   whiten the spectrum, score every candidate pitch by the weighted sum of its harmonics, take the
//   best, remove its harmonics from the spectrum (only as much as a smooth harmonic envelope
//   allows, so a note an octave up keeps its share), repeat. Frame results are then linked into
//   notes over time, short and weak ones dropped, repeated attacks split.
//
// Moving a note: in every frame, the bins around each of its harmonics are shared out between
// all notes that claim them; the edited note's share is taken out of the mix, moved to the new
// harmonic positions with phase-locked shifting (each harmonic keeps a running phase offset, so
// it sounds at exactly the new frequency) and added back. Everything else stays where it was.
#include <algorithm>
#include <cmath>
#include <complex>
#include <map>
#include <numeric>
#include "fft.h"
#include "tonebox.h"

namespace tonebox {
namespace {

using cd = std::complex<double>;

struct Stft {
  int N = 4096, H = 512, bins = 2049;
  double bin_hz = 0;
};

Stft stft_for(const Analysis& a) {
  Stft s;
  if (a.sample_rate > 60000) { s.N = 8192; s.H = 1024; }
  s.bins = s.N / 2 + 1; s.bin_hz = double(a.sample_rate) / s.N;
  return s;
}

std::vector<double> hann(int n) {
  std::vector<double> w(static_cast<size_t>(n));
  for (int i = 0; i < n; ++i) w[size_t(i)] = 0.5 - 0.5 * std::cos(2 * M_PI * i / n);
  return w;
}

// Frame f is centred on sample f*H.
void frame_spectrum(const std::vector<double>& x, long centre, const std::vector<double>& win, const detail::FFT& fft,
                    std::vector<cd>& buf) {
  const int N = fft.size(); const long start = centre - N / 2, n = long(x.size());
  for (int i = 0; i < N; ++i) {
    long k = start + i;
    buf[size_t(i)] = (k >= 0 && k < n) ? x[size_t(k)] * win[size_t(i)] : 0.0;
  }
  fft.run(buf, false);
}

struct Pick { double midi, salience; };

// Peak positions (fractional bins) of a note's harmonics h = 1.. up to top_hz. Real strings are a
// little sharp up high, so each harmonic is looked for where the previous ones point to.
std::vector<double> follow_harmonics(const std::vector<double>& mag, double f0, double bin_hz, double top_hz, int max_h = 60) {
  std::vector<double> out; const int bins = int(mag.size());
  double step = f0 / bin_hz, last = 0;
  for (int h = 1; h <= max_h; ++h) {
    double expect = h == 1 ? step : last + step;
    if (expect * bin_hz >= top_hz) break;
    double tol = std::max(1.5, expect * 0.006);
    int lo = std::max(1, int(std::floor(expect - tol))), hi = std::min(bins - 2, int(std::ceil(expect + tol)));
    if (lo > hi) break;
    int bk = lo; for (int k = lo; k <= hi; ++k) if (mag[size_t(k)] > mag[size_t(bk)]) bk = k;
    double pc = bk;
    double l = mag[size_t(bk - 1)], m = mag[size_t(bk)], r = mag[size_t(bk + 1)], den = l - 2 * m + r;
    if (den < 0 && m > l && m >= r) pc = bk + std::clamp(0.5 * (l - r) / den, -0.5, 0.5);
    else pc = expect;  // no peak here: keep to the expected place
    out.push_back(pc);
    // learn the spacing from what was found (only from real peaks, and only a little at a time)
    if (h >= 2 && pc != expect) step = std::clamp(0.7 * step + 0.3 * (pc - last), f0 / bin_hz * 0.98, f0 / bin_hz * 1.06);
    last = pc;
  }
  return out;
}

}  // namespace

// ======================= detection =======================
std::vector<Note> detail::detect_chord_notes(const Analysis& a, bool hold_notes, Detail detail_level) {
  // detail levels: simple = longer notes only, pieces joined across longer gaps, more flickers dropped;
  // all = short and faint notes kept too (marked small); ghosts (overtones) are dropped at every level
  const bool simple = detail_level == Detail::simple, all = detail_level == Detail::all;
  const double min_len_s = simple ? 0.15 : all ? 0.035 : 0.07, floor_share = simple ? 0.06 : all ? 0.012 : 0.03;
  const int join_gap = simple ? 16 : 8;
  if (a.sample_rate < 8000 || a.source.samples.empty()) return {};
  const Stft st = stft_for(a);
  const auto& x = a.source.samples;
  const int frames = int(a.frames());
  const detail::FFT fft(st.N);
  const auto win = hann(st.N);
  std::vector<cd> buf(static_cast<size_t>(st.N));

  // candidate pitches (0.2 semitone grid) and their harmonic search ranges
  struct Cand { double midi, f0; std::vector<std::pair<int, int>> range; std::vector<double> weight; };
  std::vector<Cand> cands;
  const double top_hz = std::min(a.sample_rate / 2.0 - 4 * st.bin_hz, 9000.0);
  for (double m = 28; m <= 100.001; m += 0.2) {
    Cand c; c.midi = m; c.f0 = midi_to_hz(m);
    if (c.f0 * 2 > top_hz) break;
    for (int h = 1; h <= 14 && h * c.f0 < top_hz; ++h) {
      double centre = h * c.f0 / st.bin_hz, tol = std::max(1.0, h * c.f0 * 0.012 / st.bin_hz);
      c.range.push_back({std::max(1, int(std::floor(centre - tol))), std::min(st.bins - 1, int(std::ceil(centre + tol)))});
      c.weight.push_back((c.f0 + 52.0) / (h * c.f0 + 320.0));
    }
    cands.push_back(std::move(c));
  }
  if (cands.empty() || frames == 0) return {};

  const double peak_db = *std::max_element(a.energy_db.begin(), a.energy_db.end());
  std::vector<std::vector<Pick>> picks(static_cast<size_t>(frames));
  std::vector<double> mag(static_cast<size_t>(st.bins)), Y(size_t(st.bins)), pre(size_t(st.bins) + 1), S(cands.size());
  double global_max = 0;
  // per frame and candidate: how strongly that pitch sounds, before any note is taken out, and only
  // where its fundamental is really there (0 otherwise). Lets a held note continue under louder ones.
  std::vector<std::vector<float>> hold(static_cast<size_t>(frames));
  auto has_fundamental = [&](const Cand& c) {
    for (int k = c.range[0].first; k <= c.range[0].second; ++k) if (Y[size_t(k)] > 0) return true;
    return false;
  };
  for (int f = 0; f < frames; ++f) {
    if (a.energy_db[size_t(f)] < peak_db - 55) continue;
    frame_spectrum(x, long(f) * st.H, win, fft, buf);
    for (int k = 0; k < st.bins; ++k) mag[size_t(k)] = std::sqrt(std::abs(buf[size_t(k)]));  // compressed magnitude
    // whitening: subtract a local average (removes broadband noise and the overall tilt)
    pre[0] = 0; for (int k = 0; k < st.bins; ++k) pre[size_t(k) + 1] = pre[size_t(k)] + mag[size_t(k)];
    // divide by the local average (~ +-200 Hz): flattens formants and the overall tilt, so every
    // harmonic peak counts about the same, wherever the voice/instrument happens to resonate
    const int R = int(std::lround(200.0 / st.bin_hz)) + 3;
    double floor_ = 0; for (int k = 0; k < st.bins; ++k) floor_ += mag[size_t(k)];
    floor_ = 0.3 * floor_ / st.bins + 1e-9;
    for (int k = 0; k < st.bins; ++k) {
      int lo = std::max(0, k - R), hi = std::min(st.bins - 1, k + R);
      double mean = (pre[size_t(hi) + 1] - pre[size_t(lo)]) / (hi - lo + 1);
      Y[size_t(k)] = std::max(0.0, mag[size_t(k)] / (mean + floor_) - 1.5);
    }
    double first = 0; std::vector<double> picked_hz; int rejected = 0;
    for (int it = 0; it < 6 + rejected && it < 10; ++it) {
      size_t best = 0; double bs = -1;
      for (size_t c = 0; c < cands.size(); ++c) {
        double s = 0; const Cand& cd_ = cands[c];
        for (size_t h = 0; h < cd_.range.size(); ++h) {
          double m = 0; for (int k = cd_.range[h].first; k <= cd_.range[h].second; ++k) m = std::max(m, Y[size_t(k)]);
          s += cd_.weight[h] * m;
        }
        S[c] = s; if (s > bs) { bs = s; best = c; }
      }
      if (it == 0) {
        auto& hf = hold[size_t(f)]; hf.assign(cands.size(), 0.0f);
        for (size_t c = 0; c < cands.size(); ++c) if (has_fundamental(cands[c])) hf[c] = float(S[c]);
      }
      // Prefer a lower pitch that explains the same peaks: if f0/m (m = 2..6) scores nearly as
      // well, the peaks are its upper harmonics (a high "note" made of a lower note's overtones).
      for (bool lowered = true; lowered;) {
        lowered = false;
        for (int m = 2; m <= 6 && !lowered; ++m) {
          double sub_midi = cands[best].midi - 12 * std::log2(double(m));
          long si = long(std::lround((sub_midi - cands[0].midi) / 0.2));
          if (si < 0 || si >= long(cands.size())) continue;
          size_t sb = size_t(si);  // best of the 3 grid points around it
          for (long d = -1; d <= 1; ++d) if (si + d >= 0 && si + d < long(cands.size()) && S[size_t(si + d)] > S[sb]) sb = size_t(si + d);
          // ...but only if that lower note can actually be heard (its own fundamental is there):
          // otherwise it's the shared overtones of a chord (C4 + G4 look like C3's 2nd and 3rd)
          if (S[sb] >= 0.75 * bs && has_fundamental(cands[sb])) { best = sb; bs = S[sb]; lowered = true; }
        }
      }
      if (bs <= 0 || (it > 0 && bs < 0.15 * first)) break;
      if (it == 0) first = bs;
      // A pitch that is a whole multiple of a note already found (octave, octave + fifth, ...) has all
      // its harmonics on top of that note's: what's left of them is usually that note's own timbre.
      // It only counts when it is clearly strong in its own right.
      // Where the overtones of two found notes meet (C4 x4 = F4 x3 = C6), they add up and look even
      // stronger, so the bar is higher there.
      int ghost = 0;
      for (double p : picked_hz) {
        double r = cands[best].f0 / p, m = std::round(r);
        if (m >= 2 && std::fabs(r / m - 1) < 0.02) ++ghost;
      }
      if (ghost && bs < (ghost >= 2 ? 0.8 : 0.5) * first) {  // not a note: clear its fundamental and look again
        const auto& r0 = cands[best].range[0];
        for (int k = std::max(1, r0.first - 1); k <= std::min(st.bins - 1, r0.second + 1); ++k) Y[size_t(k)] = 0;
        ++rejected; continue;
      }
      // precise pitch from the actual harmonic peaks (parabolic interpolation on the magnitude)
      double est = 0, wsum = 0;
      for (size_t h = 0; h < cands[best].range.size() && h < 6; ++h) {
        const auto& rg = cands[best].range[h];
        int bk = rg.first; for (int k = rg.first; k <= rg.second; ++k) if (mag[size_t(k)] > mag[size_t(bk)]) bk = k;
        if (bk <= 0 || bk + 1 >= st.bins || Y[size_t(bk)] <= 0) continue;
        double l = mag[size_t(bk - 1)], m = mag[size_t(bk)], r = mag[size_t(bk + 1)], den = l - 2 * m + r;
        double pc = bk + (den < 0 ? std::clamp(0.5 * (l - r) / den, -0.5, 0.5) : 0.0);
        double fh = pc * st.bin_hz / double(h + 1);
        if (std::fabs(hz_to_midi(fh) - cands[best].midi) > 0.25) continue;
        est += Y[size_t(bk)] * fh; wsum += Y[size_t(bk)];
      }
      double midi = wsum > 0 ? hz_to_midi(est / wsum) : cands[best].midi;
      picks[size_t(f)].push_back({midi, bs});
      picked_hz.push_back(midi_to_hz(midi));
      global_max = std::max(global_max, bs);
      // subtract every harmonic (up to the top, following the stretch of real strings) down to a
      // smooth envelope over about an octave of neighbours, so a note an octave up keeps what sticks out
      const auto pk = follow_harmonics(Y, midi_to_hz(midi), st.bin_hz, top_hz);
      std::vector<double> amp(pk.size());
      for (size_t h = 0; h < pk.size(); ++h) {
        int b0 = int(std::lround(pk[h])); double m = 0;
        for (int k = std::max(1, b0 - 1); k <= std::min(st.bins - 1, b0 + 1); ++k) m = std::max(m, Y[size_t(k)]);
        amp[h] = m;
      }
      for (size_t h = 0; h < pk.size(); ++h) {
        const double hn = double(h + 1);
        size_t qlo = size_t(std::max(1.0, std::floor(hn / 1.41))) - 1, qhi = std::min(pk.size() - 1, size_t(std::ceil(hn * 1.41)) - 1);
        qlo = std::min(qlo, h > 0 ? h - 1 : 0); qhi = std::max(qhi, std::min(pk.size() - 1, h + 1));
        double sum = 0; int cnt = 0;
        for (size_t q = qlo; q <= qhi; ++q) { sum += amp[q]; ++cnt; }
        double smooth = std::min(amp[h], sum / cnt), keep = amp[h] > 0 ? 1 - smooth / amp[h] : 1;
        if (h == 0) keep = 0;  // the fundamental belongs to this note
        int b0 = int(std::lround(pk[h]));
        for (int k = std::max(1, b0 - 3); k <= std::min(st.bins - 1, b0 + 3); ++k) Y[size_t(k)] *= keep;
      }
    }
  }
  if (global_max <= 0) return {};

  // ---- link frame picks into notes ----
  struct Open { std::vector<double> midi, sal; int start, last; double peak; int picked; double last_pitch; };
  std::vector<Open> open, done;
  const int max_gap = 5;
  const double hold_ratio = 0.3;
  const int min_len = std::max(all ? 2 : 3, int(std::lround(min_len_s / a.frame_seconds())));
  const int normal_len = std::max(3, int(std::lround(0.07 / a.frame_seconds())));
  for (int f = 0; f < frames; ++f) {
    std::vector<Pick> ps;
    for (auto& p : picks[size_t(f)]) if (p.salience > (all ? 0.012 : 0.02) * global_max) ps.push_back(p);
    std::vector<bool> used(ps.size(), false);
    // match strongest open notes first
    std::vector<size_t> order(open.size()); std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t i, size_t j) { return open[i].sal.back() > open[j].sal.back(); });
    for (size_t oi : order) {
      Open& o = open[oi]; double cur = o.midi.back(); long bi = -1; double bd = 0.6;
      for (size_t k = 0; k < ps.size(); ++k) if (!used[k] && std::fabs(ps[k].midi - cur) < bd) { bd = std::fabs(ps[k].midi - cur); bi = long(k); }
      if (bi >= 0) {
        for (int g = o.last + 1; g < f; ++g) { o.midi.push_back(0); o.sal.push_back(0); }  // gap
        o.midi.push_back(ps[size_t(bi)].midi); o.sal.push_back(ps[size_t(bi)].salience); o.last = f; used[size_t(bi)] = true;
        o.peak = std::max(o.peak, ps[size_t(bi)].salience); ++o.picked; o.last_pitch = ps[size_t(bi)].midi;
      }
    }
    // Notes not picked this frame (louder notes on top) that still clearly sound are held: only
    // established notes (picked for a while), lowest first, never on an overtone of another sounding
    // note (an overtone's own "fundamental" is always there) and never twice on one pitch.
    if (hold_notes && !hold[size_t(f)].empty()) {
      std::vector<double> sounding;
      for (auto& o : open) if (o.last == f) sounding.push_back(o.midi.back());
      for (size_t k = 0; k < ps.size(); ++k) if (!used[k]) sounding.push_back(ps[k].midi);
      std::vector<size_t> low(open.size()); std::iota(low.begin(), low.end(), 0);
      std::sort(low.begin(), low.end(), [&](size_t i, size_t j) { return open[i].midi.back() < open[j].midi.back(); });
      for (size_t oi : low) {
        Open& o = open[oi];
        if (o.last == f || o.picked < min_len) continue;
        const double cur = o.midi.back() > 0 ? o.midi.back() : o.last_pitch;
        bool overtone_or_twice = false;
        for (double p : sounding) {
          if (std::fabs(cur - p) < 0.6) overtone_or_twice = true;
          for (int m = 2; m <= 8 && !overtone_or_twice; ++m) if (std::fabs(cur - p - 12 * std::log2(double(m))) < 0.5) overtone_or_twice = true;
        }
        if (overtone_or_twice) continue;
        long ci = long(std::lround((cur - cands[0].midi) / 0.2)); double hs = 0;
        for (long d = -1; d <= 1; ++d) if (ci + d >= 0 && ci + d < long(cands.size())) hs = std::max(hs, double(hold[size_t(f)][size_t(ci + d)]));
        if (hs >= hold_ratio * o.peak && hs >= 0.02 * global_max) {
          for (int g = o.last + 1; g < f; ++g) { o.midi.push_back(0); o.sal.push_back(0); }
          o.midi.push_back(cur); o.sal.push_back(std::min(hs, o.peak)); o.last = f;
          sounding.push_back(cur);
        }
      }
    }
    for (size_t k = 0; k < ps.size(); ++k) if (!used[k]) open.push_back({{ps[k].midi}, {ps[k].salience}, f, f, ps[k].salience, 1, ps[k].midi});
    for (size_t i = 0; i < open.size();) {
      if (f - open[i].last > max_gap) { done.push_back(std::move(open[i])); open.erase(open.begin() + long(i)); }
      else ++i;
    }
  }
  for (auto& o : open) done.push_back(std::move(o));

  // ---- split repeated attacks, filter, build notes ----
  const double fsec = a.frame_seconds();
  std::vector<Note> notes;
  auto emit = [&](const Open& o, int s, int e) {  // [s, e) indexes into o
    while (e > s && o.sal[size_t(e - 1)] <= 0) --e;
    if (e - s < min_len) return;
    double mean = 0; int cnt = 0;
    for (int i = s; i < e; ++i) if (o.sal[size_t(i)] > 0) { mean += o.sal[size_t(i)]; ++cnt; }
    if (!cnt || mean / cnt < floor_share * global_max) return;
    Note n; n.start = o.start + s; n.end = o.start + e;
    n.track.assign(o.midi.begin() + s, o.midi.begin() + e);
    // chord instruments hold a steady pitch: readings pulled off by other notes' overtones (more than
    // a third of a semitone from the note's typical pitch) are replaced, then a light median filter
    { std::vector<double> v; for (double m : n.track) if (m > 0) v.push_back(m);
      if (!v.empty()) {
        std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end()); const double med = v[v.size() / 2];
        for (double& m : n.track) if (m > 0 && std::fabs(m - med) > 0.35) m = med;
        std::vector<double> t = n.track;
        for (size_t i = 0; i < t.size(); ++i) {
          if (n.track[i] <= 0) continue;
          std::vector<double> w; for (long k = long(i) - 2; k <= long(i) + 2; ++k) if (k >= 0 && k < long(t.size()) && t[size_t(k)] > 0) w.push_back(t[size_t(k)]);
          std::nth_element(w.begin(), w.begin() + long(w.size() / 2), w.end()); n.track[i] = w[w.size() / 2];
        }
      } }
    n.level_db = 20 * std::log10(mean / cnt / global_max);
    n.small = all && (e - s < normal_len || mean / cnt < 0.03 * global_max);
    notes.push_back(std::move(n));
  };
  for (auto& o : done) {
    const int len = int(o.sal.size()); int s = 0;
    for (int i = 4; i < len; ++i) {
      if (i - s < min_len + 3) continue;  // the piece before a split must be a whole note
      // a new attack: salience jumps up after having sagged
      double before = *std::max_element(o.sal.begin() + std::max(s, i - 12), o.sal.begin() + i - 2);
      double dip = *std::min_element(o.sal.begin() + i - 3, o.sal.begin() + i);
      if (dip < 0.4 * before && o.sal[size_t(i)] > 2.5 * dip && o.sal[size_t(i)] > 0.7 * before) {
        int at = int(std::min_element(o.sal.begin() + i - 3, o.sal.begin() + i) - o.sal.begin());
        if (at - s < min_len) continue;
        emit(o, s, at); s = at;
      }
    }
    emit(o, s, len);
  }
  // join pieces of one note: same pitch, a short gap, and no clearly louder new strike
  std::sort(notes.begin(), notes.end(), [](const Note& p, const Note& q) { return p.start < q.start; });
  auto mean_pitch = [](const Note& n) { double m = 0; int c = 0; for (double v : n.track) if (v > 0) { m += v; ++c; } return c ? m / c : 0.0; };
  for (bool merged = true; merged;) {
    merged = false;
    for (size_t i = 0; i < notes.size() && !merged; ++i) for (size_t j = 0; j < notes.size() && !merged; ++j) {
      if (i == j) continue;
      Note& p = notes[i]; Note& q = notes[j];
      int gap = q.start - p.end;
      if (gap < -2 || gap > join_gap || std::fabs(mean_pitch(p) - mean_pitch(q)) > 0.5 || q.level_db > p.level_db + 6) continue;
      int e = std::max(p.end, q.end);
      std::vector<double> t(size_t(e - p.start), 0.0);
      for (int f = p.start; f < p.end; ++f) t[size_t(f - p.start)] = p.track[size_t(f - p.start)];
      for (int f = std::max(q.start, p.start); f < q.end; ++f) if (q.track[size_t(f - q.start)] > 0) t[size_t(f - p.start)] = q.track[size_t(f - q.start)];
      p.track = std::move(t); p.end = e; p.level_db = std::max(p.level_db, q.level_db); p.small = p.small && q.small;
      notes.erase(notes.begin() + long(j)); merged = true;
    }
  }
  // drop flickers: very short notes much quieter than what sounds with them (attack noise, release)
  { std::vector<Note> keep;
    for (const Note& n : notes) {
      double louder = -200, holder = -200;  // holder: loudest note that holds on all around it
      const int len = n.end - n.start;
      for (const Note& o : notes) {
        if (&o == &n || o.start >= n.end || o.end <= n.start) continue;
        louder = std::max(louder, o.level_db);
        if (o.start <= n.start && o.end >= n.end && (o.end - o.start) >= 3 * len) holder = std::max(holder, o.level_db);
      }
      // a brief, faint blip inside a long held note: beating between close overtones, not a note
      const bool flicker = (len * fsec < (simple ? 0.25 : 0.15) && n.level_db < louder - (simple ? 6 : 8)) ||
                           (len * fsec < 0.3 && n.level_db < holder - (simple ? 9 : 12));
      if (flicker && !all) continue;
      keep.push_back(n);
      if (flicker) keep.back().small = true;
    }
    notes = std::move(keep); }
  // drop ghosts: an octave/twelfth/two octaves above a far stronger note that covers it
  std::vector<bool> drop(notes.size(), false);
  for (size_t i = 0; i < notes.size(); ++i) for (size_t j = 0; j < notes.size(); ++j) {
    if (i == j) continue;
    const Note& g = notes[i]; const Note& b = notes[j];
    if (b.start > g.start + 2 || b.end < g.end - 2) continue;
    double mi = 0, mj = 0; int ci = 0, cj = 0;
    for (double v : g.track) if (v > 0) { mi += v; ++ci; }
    for (double v : b.track) if (v > 0) { mj += v; ++cj; }
    if (!ci || !cj) continue;
    double iv = mi / ci - mj / cj;
    bool harmonic = std::fabs(iv - 12) < 0.5 || std::fabs(iv - 19.02) < 0.5 || std::fabs(iv - 24) < 0.5;
    if (harmonic && g.level_db < b.level_db - 14) drop[i] = true;
  }
  // a short note sitting where the overtones of two longer notes meet (C6 over C4 + F4: every one of
  // its harmonics is theirs too) is those overtones adding up, unless it is about as loud as they are
  for (size_t i = 0; i < notes.size(); ++i) {
    const Note& g = notes[i]; const double gp = mean_pitch(g);
    int parents = 0; double loudest = -1e9;
    for (size_t j = 0; j < notes.size(); ++j) {
      if (i == j || drop[j]) continue;
      const Note& b = notes[j];
      if (b.start > g.start + 2 || b.end < g.end - 2 || (b.end - b.start) < 2 * (g.end - g.start)) continue;
      const double r = std::pow(2.0, (gp - mean_pitch(b)) / 12), m = std::round(r);
      if (m >= 2 && m <= 8 && std::fabs(12 * std::log2(r / m)) < 0.6) { ++parents; loudest = std::max(loudest, b.level_db); }
    }
    if (parents >= 2 && g.level_db < loudest - 6) drop[i] = true;
  }
  std::vector<Note> out;
  for (size_t i = 0; i < notes.size(); ++i) if (!drop[i]) out.push_back(std::move(notes[i]));
  std::sort(out.begin(), out.end(), [](const Note& p, const Note& q) { return p.start != q.start ? p.start < q.start : p.track[0] < q.track[0]; });
  for (size_t k = 0; k < out.size(); ++k) {
    out[k].id = int(k) + 1;
    double lvl = out[k].level_db; const bool sm = out[k].small; fill_stats(a, out[k]); out[k].level_db = lvl; out[k].small = sm;
  }
  return out;
}

// ======================= rendering =======================
Audio detail::render_chords(const Analysis& a, const std::vector<Note>& notes, const Edits& edits) {
  const Stft st = stft_for(a);
  const int frames = int(a.frames()), nch = a.source.channel_count();
  const long len = long(a.source.samples.size());
  const double ramp = std::max(1.0, edits.transition_ms / 1000.0 / a.frame_seconds() / 2);

  // per edited note: shift (semitones) and gain (dB) per frame, plus where anything changes
  struct Ed { const Note* n; std::vector<double> shift, gain; int f0, f1; };
  std::vector<Ed> eds; std::vector<double> touched(static_cast<size_t>(frames), 0);
  for (const Note& n : notes) {
    auto it = edits.notes.find(n.id);
    if (it == edits.notes.end()) continue;
    const NoteEdit& e = it->second;
    if (e.pitch_shift == 0 && e.drift == 1 && e.vibrato == 1 && e.gain_db == 0) continue;  // timing/formant: voice only
    PitchParts p = split_pitch(a, n);
    const double nramp = std::max(1.0, std::min(ramp, 0.5 * (n.end - n.start)));  // reach the new pitch even on short notes
    Ed d; d.n = &n; d.f0 = std::max(0, int(n.start - nramp)); d.f1 = std::min(frames, int(n.end + nramp) + 1);
    d.shift.assign(size_t(d.f1 - d.f0), 0); d.gain.assign(size_t(d.f1 - d.f0), 0);
    for (int f = d.f0; f < d.f1; ++f) {
      double w = edge_weight(f, n.start, n.end, nramp), inner = 0;
      if (f >= n.start && f < n.end) { size_t k = size_t(f - n.start); inner = (e.drift - 1) * p.drift[k] + (e.vibrato - 1) * p.vibrato[k]; }
      d.shift[size_t(f - d.f0)] = w * (e.pitch_shift + inner); d.gain[size_t(f - d.f0)] = w * e.gain_db;
      touched[size_t(f)] = std::max(touched[size_t(f)], w);
    }
    eds.push_back(std::move(d));
  }
  Audio out = a.source;
  if (eds.empty()) return out;

  // pitch of any note at a frame (also just outside it, for the fade-in/out)
  auto pitch_at = [](const Note& n, int f) {
    if (n.track.empty()) return n.pitch;
    int k = std::clamp(f - n.start, 0, int(n.track.size()) - 1);
    if (n.track[size_t(k)] > 0) return n.track[size_t(k)];
    for (int d = 1; d < int(n.track.size()); ++d) {  // nearest frame with a pitch
      if (k - d >= 0 && n.track[size_t(k - d)] > 0) return n.track[size_t(k - d)];
      if (k + d < int(n.track.size()) && n.track[size_t(k + d)] > 0) return n.track[size_t(k + d)];
    }
    return n.pitch;
  };

  const detail::FFT fft(st.N);
  auto win = hann(st.N);
  // STFT frames run at hop H = one analysis frame
  std::vector<std::vector<double>> outc(static_cast<size_t>(nch), std::vector<double>(size_t(len), 0.0));
  std::vector<double> norm(static_cast<size_t>(len), 0.0);
  std::map<std::pair<size_t, int>, double> phase;  // (edited note, harmonic) -> running phase offset
  std::vector<std::vector<cd>> X(static_cast<size_t>(nch), std::vector<cd>(size_t(st.N))), X0;
  std::vector<std::vector<cd>> Yc(static_cast<size_t>(nch), std::vector<cd>(size_t(st.N)));
  std::vector<double> tot(static_cast<size_t>(st.bins)), magm(size_t(st.bins));
  const double top_hz = a.sample_rate / 2.0 - 4 * st.bin_hz;
  const int HW = 3;  // bins either side of a harmonic that belong to it
  auto claim = [&](double centre, int k) { return std::max(0.0, 1.0 - std::fabs(k - centre) / (HW + 0.5)); };
  // which frames to process: around the edited ones, plus one window either side
  std::vector<char> active(static_cast<size_t>(frames), 0);
  const int span = st.N / st.H;
  for (int f = 0; f < frames; ++f) if (touched[size_t(f)] > 0)
    for (int g = std::max(0, f - span); g <= std::min(frames - 1, f + span); ++g) active[size_t(g)] = 1;

  for (int f = 0; f < frames; ++f) {
    if (!active[size_t(f)]) continue;
    for (int c = 0; c < nch; ++c) frame_spectrum(a.source.channel(c), long(f) * st.H, win, fft, X[size_t(c)]);
    X0 = X;  // every share is taken from the frame as it was (several edited notes may share a bin)
    // mono magnitude, to find the harmonic peaks
    for (int k = 0; k < st.bins; ++k) { cd s = 0; for (int c = 0; c < nch; ++c) s += X[size_t(c)][size_t(k)]; magm[size_t(k)] = std::abs(s); }
    // every note sounding here claims the bins around its harmonics
    std::fill(tot.begin(), tot.end(), 0.0);
    std::vector<std::pair<const Note*, std::vector<double>>> sounding;  // note, harmonic centres (bins)
    for (const Note& n : notes) {
      bool edited = false; for (auto& d : eds) if (d.n == &n && f >= d.f0 && f < d.f1) edited = true;
      if (!edited && (f < n.start || f >= n.end)) continue;
      double f0 = midi_to_hz(pitch_at(n, f));
      std::vector<double> centres = follow_harmonics(magm, f0, st.bin_hz, top_hz);
      for (double pc : centres)
        for (int k = std::max(0, int(pc) - HW); k <= std::min(st.bins - 1, int(pc) + HW + 1); ++k) tot[size_t(k)] += claim(pc, k);
      sounding.push_back({&n, std::move(centres)});
    }
    for (int c = 0; c < nch; ++c) std::fill(Yc[size_t(c)].begin(), Yc[size_t(c)].end(), cd(0));
    for (size_t ei = 0; ei < eds.size(); ++ei) {
      const Ed& d = eds[ei];
      if (f < d.f0 || f >= d.f1) continue;
      const std::vector<double>* centres = nullptr;
      for (auto& s : sounding) if (s.first == d.n) centres = &s.second;
      if (!centres) continue;
      const double shift = d.shift[size_t(f - d.f0)], g = std::pow(10.0, d.gain[size_t(f - d.f0)] / 20);
      const double ratio = std::pow(2.0, shift / 12);
      for (size_t h = 0; h < centres->size(); ++h) {
        const double pc = (*centres)[h], target = pc * ratio, df_hz = (target - pc) * st.bin_hz;
        double& ph = phase[{ei, int(h)}];
        ph += 2 * M_PI * df_hz * st.H / a.sample_rate;
        const cd rot = std::polar(g, ph);
        const int move = int(std::lround(target - pc));
        for (int k = std::max(0, int(pc) - HW); k <= std::min(st.bins - 1, int(pc) + HW + 1); ++k) {
          double own = claim(pc, k) / (tot[size_t(k)] + 1e-9);
          if (own <= 0) continue;
          for (int c = 0; c < nch; ++c) {
            cd part = own * X0[size_t(c)][size_t(k)];
            X[size_t(c)][size_t(k)] -= part;  // lift it out of the mix
            int kk = k + move;
            if (kk > 0 && kk < st.bins - 1) Yc[size_t(c)][size_t(kk)] += part * rot;  // and put it back, moved
          }
        }
      }
    }
    // resynthesize this frame: what's left + the moved parts (Hann synthesis window, normalized below)
    for (int c = 0; c < nch; ++c) {
      auto& Z = X[size_t(c)];
      for (int k = 0; k < st.bins; ++k) Z[size_t(k)] += Yc[size_t(c)][size_t(k)];
      for (int k = 1; k < st.N / 2; ++k) Z[size_t(st.N - k)] = std::conj(Z[size_t(k)]);
      Z[0] = Z[0].real(); Z[size_t(st.N / 2)] = Z[size_t(st.N / 2)].real();
      fft.run(Z, true);
      const long start = long(f) * st.H - st.N / 2;
      for (int i = 0; i < st.N; ++i) {
        long s = start + i; if (s < 0 || s >= len) continue;
        outc[size_t(c)][size_t(s)] += Z[size_t(i)].real() * win[size_t(i)];
        if (c == 0) norm[size_t(s)] += win[size_t(i)] * win[size_t(i)];
      }
    }
  }
  // Unchanged frames rebuild the original exactly (Hann in, Hann out, divided by the window sum),
  // so the processed stretch can simply replace the original: outside it nothing is touched.
  const double spf = a.frame_seconds() * a.sample_rate;
  std::vector<std::vector<double>> chans(static_cast<size_t>(nch));
  for (int c = 0; c < nch; ++c) chans[size_t(c)] = a.source.channel(c);
  for (long s = 0; s < len; ++s) {
    int fi = std::min(frames - 1, int(std::lround(s / spf)));
    if (!active[size_t(fi)] || norm[size_t(s)] < 1e-3) continue;
    for (int c = 0; c < nch; ++c) chans[size_t(c)][size_t(s)] = outc[size_t(c)][size_t(s)] / norm[size_t(s)];
  }
  out.set_channels(std::move(chans));
  return out;
}

}  // namespace tonebox
