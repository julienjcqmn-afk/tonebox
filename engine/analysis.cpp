// Analysis: mode choice, voice pitch (WORLD's Harvest tracker), pitch marks, and voice-note detection.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <atomic>
#include <thread>
#include <stdexcept>
#include "tonebox.h"
#include "world/harvest.h"

namespace tonebox {

double hz_to_midi(double hz) { return 69.0 + 12.0 * std::log2(hz / 440.0); }
double midi_to_hz(double m) { return 440.0 * std::pow(2.0, (m - 69.0) / 12.0); }

std::string note_name(double midi) {
  static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
  int n = int(std::lround(midi)); int cents = int(std::lround((midi - n) * 100));
  char buf[32]; std::snprintf(buf, sizeof buf, "%s%d %+dc", names[((n % 12) + 12) % 12], n / 12 - 1, cents);
  return buf;
}

const char* mode_name(Mode m) { return m == Mode::chords ? "chords" : m == Mode::voice ? "voice" : "automatic"; }
Mode mode_from_name(const std::string& s) { return s == "chords" ? Mode::chords : s == "voice" ? Mode::voice : Mode::automatic; }

// Pitch marks: one position per period in voiced parts (at the same point of each cycle: the
// waveform's peak), every 5 ms elsewhere. PSOLA cuts its grains around these.
static std::vector<double> pitch_marks(const std::vector<double>& x, int fs, const std::vector<double>& f0, double fsec) {
  std::vector<double> marks;
  const long n = long(x.size()); if (n == 0) return marks;
  auto f0_at = [&](double pos) {
    double fr = pos / fs / fsec; long i = long(fr);
    if (i < 0 || i + 1 >= long(f0.size())) return i >= 0 && i < long(f0.size()) ? f0[size_t(i)] : 0.0;
    double a = f0[size_t(i)], b = f0[size_t(i + 1)];
    if (a > 0 && b > 0) return a + (b - a) * (fr - double(i));
    return fr - double(i) < 0.5 ? a : b;
  };
  const double unvoiced_step = fs * 0.005;
  // Each new mark is placed where the waveform best repeats the previous cycle (cross-correlation,
  // refined between samples), so marks sit on the same point of every cycle: what keeps the
  // re-built note smooth. Only the first mark of a voiced stretch is found from the waveform peak.
  auto correlate = [&](double from, long lag, long half) {
    double xy = 0, xx = 0, yy = 0;
    const long c = long(std::lround(from));
    for (long i = -half; i <= half; ++i) {
      const long p0 = c + i, p1 = c + lag + i;
      if (p0 < 0 || p1 < 0 || p0 >= n || p1 >= n) continue;
      const double u = x[size_t(p0)], v = x[size_t(p1)];
      xy += u * v; xx += u * u; yy += v * v;
    }
    return xx > 0 && yy > 0 ? xy / std::sqrt(xx * yy) : 0.0;
  };
  double p = 0; bool prev_voiced = false;
  std::vector<double> period;  // per mark: the cycle length (0 = unvoiced)
  while (p < n) {
    double f = f0_at(p);
    if (f > 0) {
      const double T = fs / f;
      double m;
      period.push_back(T);
      if (prev_voiced && !marks.empty()) {
        const double last = marks.back();
        const long lo = std::max(2L, long(std::floor(0.8 * T))), hi = long(std::ceil(1.2 * T)), half = long(T * 0.75);
        long best = long(std::lround(T)); double bc = -2;
        std::vector<double> cc(size_t(hi - lo + 1));
        for (long L = lo; L <= hi; ++L) { cc[size_t(L - lo)] = correlate(last, L, half); if (cc[size_t(L - lo)] > bc) { bc = cc[size_t(L - lo)]; best = L; } }
        double frac = 0;
        if (best > lo && best < hi) {
          const double l = cc[size_t(best - 1 - lo)], c = cc[size_t(best - lo)], r = cc[size_t(best + 1 - lo)], den = l - 2 * c + r;
          if (den < 0) frac = std::clamp(0.5 * (l - r) / den, -0.5, 0.5);
        }
        m = bc > 0.5 ? last + double(best) + frac : last + T;  // no clear repeat (noisy): one period on
      } else {  // first voiced mark: the biggest peak in the coming period
        const long lo = std::max(0L, long(p)), hi = std::min(n - 1, long(p + T));
        long best = lo; for (long k = lo; k <= hi; ++k) if (x[size_t(k)] > x[size_t(best)]) best = k;
        m = double(best);
        if (!marks.empty() && m <= marks.back() + 0.5 * T) m = marks.back() + T;
      }
      marks.push_back(m); p = m + T; prev_voiced = true;
      // the next step starts from the mark itself, not from p (p only decides voiced/unvoiced)
    } else {
      marks.push_back(p); period.push_back(0); p += unvoiced_step; prev_voiced = false;
    }
  }
  // Grains must be centred on the voice's pulse (the loudest point of each cycle) for the formant and
  // level to come out right. Per voiced stretch: where is the pulse relative to each mark? Smooth that
  // over ~11 cycles and move the marks by it: centred on the pulse, still evenly spaced.
  for (size_t i = 0; i < marks.size();) {
    if (period[i] <= 0) { ++i; continue; }
    size_t j = i; while (j < marks.size() && period[j] > 0) ++j;  // voiced run [i, j)
    std::vector<double> off(j - i, 0.0);
    for (size_t k = i; k < j; ++k) {
      const double T = period[k];
      const long lo = std::max(0L, long(std::floor(marks[k] - 0.5 * T))), hi = std::min(n - 1, long(std::ceil(marks[k] + 0.5 * T)));
      long best = lo; for (long q = lo; q <= hi; ++q) if (x[size_t(q)] > x[size_t(best)]) best = q;
      double d = double(best) - marks[k];
      off[k - i] = d;
    }
    // circular-safe smoothing is not needed: offsets stay within +-T/2 and change slowly; a median
    // over 11 cycles ignores the odd jump between two similar peaks
    std::vector<double> sm(off.size());
    for (size_t k = 0; k < off.size(); ++k) {
      std::vector<double> w;
      for (long q = long(k) - 5; q <= long(k) + 5; ++q) if (q >= 0 && q < long(off.size())) w.push_back(off[size_t(q)]);
      std::nth_element(w.begin(), w.begin() + long(w.size() / 2), w.end());
      sm[k] = w[w.size() / 2];
    }
    // smooth the median once more (3-cycle average) so consecutive marks never jump
    for (size_t k = i; k < j; ++k) {
      double a = 0; int c = 0;
      for (long q = long(k - i) - 1; q <= long(k - i) + 1; ++q) if (q >= 0 && q < long(sm.size())) { a += sm[size_t(q)]; ++c; }
      marks[k] += a / c;
    }
    i = j;
  }
  // keep them strictly increasing (a shifted mark can't pass a neighbouring unvoiced one)
  for (size_t k = 1; k < marks.size(); ++k) if (marks[k] <= marks[k - 1] + 1) marks[k] = marks[k - 1] + 1;
  return marks;
}

static void compute_energy(Analysis& a) {
  const auto& x = a.source.samples; const int fs = a.sample_rate; const long n = long(x.size());
  const int frames = int(std::ceil(double(n) / (fs * a.frame_seconds()))) + 1;
  const int half = int(fs * a.frame_seconds());
  a.energy_db.assign(size_t(frames), -120);
  for (int i = 0; i < frames; ++i) {
    long c = std::lround(i * a.frame_seconds() * fs); double s = 0; int cnt = 0;
    for (long k = std::max(0L, c - half); k < std::min<long>(n, c + half); ++k, ++cnt) s += x[size_t(k)] * x[size_t(k)];
    a.energy_db[size_t(i)] = cnt ? 10 * std::log10(s / cnt + 1e-12) : -120;
  }
}

Analysis analyze(const Audio& audio, const AnalyzeOptions& opt) {
  if (audio.sample_rate < 8000) throw std::invalid_argument("bad sample rate");
  if (audio.samples.size() < size_t(audio.sample_rate / 10)) throw std::invalid_argument("audio too short to analyse (< 0.1 s)");
  Analysis a; a.sample_rate = audio.sample_rate; a.source = audio;

  // Chords first: its note finder also tells how often several notes sound at once.
  if (opt.mode != Mode::voice) {
    Analysis c; c.mode = Mode::chords; c.sample_rate = audio.sample_rate; c.source = audio;
    c.frame_period_ms = 1000.0 * 512 / audio.sample_rate * (audio.sample_rate > 60000 ? 2 : 1);  // ~11.6 ms
    compute_energy(c);
    // automatic: decide on notes found without holding; the chords analysis itself then holds
    c.chord_notes = detail::detect_chord_notes(c, opt.mode == Mode::chords);
    // count how many notes sound per frame; a note at a whole multiple of another one's pitch
    // (octave, octave + fifth...) is left out here: a single voice's harmonics can look like that
    std::vector<int> count(c.frames() + 1, 0);
    for (size_t i = 0; i < c.chord_notes.size(); ++i) {
      const Note& n = c.chord_notes[i];
      for (int f = n.start; f < n.end && f < int(count.size()); ++f) {
        bool overtone = false;
        for (size_t j = 0; j < c.chord_notes.size() && !overtone; ++j) {
          const Note& o = c.chord_notes[j];
          if (j == i || f < o.start || f >= o.end || o.pitch >= n.pitch) continue;
          double r = midi_to_hz(n.pitch) / midi_to_hz(o.pitch), m = std::round(r);
          overtone = m >= 2 && std::fabs(r / m - 1) < 0.02;
        }
        if (!overtone) ++count[size_t(f)];
      }
    }
    long one = 0, many = 0; for (int k : count) { if (k >= 1) ++one; if (k >= 2) ++many; }
    c.polyphony = one ? double(many) / double(one) : 0;
    if (opt.mode == Mode::chords) return c;
    if (c.polyphony > 0.3) { c.chord_notes = detail::detect_chord_notes(c); return c; }
    a.polyphony = c.polyphony;
  }

  // Voice: Harvest pitch tracking at 5 ms.
  a.mode = Mode::voice; a.frame_period_ms = 5.0;
  const int n = int(audio.samples.size()), fs = audio.sample_rate;
  HarvestOption ho; InitializeHarvestOption(&ho);
  ho.f0_floor = opt.f0_floor; ho.f0_ceil = opt.f0_ceil; ho.frame_period = a.frame_period_ms;
  const int frames = GetSamplesForHarvest(fs, n, a.frame_period_ms);
  a.f0.assign(size_t(frames), 0);
  // Harvest is slow (~0.4 s of work per second of audio), but each stretch of audio can be tracked
  // on its own: cut it into pieces with 1 s of overlap, track them in parallel, keep each piece's middle.
  {
    const int piece_frames = int(10.0 / (a.frame_period_ms / 1000.0)), pad = int(1.0 / (a.frame_period_ms / 1000.0));
    const int pieces = std::max(1, (frames + piece_frames - 1) / piece_frames);
    const int threads = std::max(1, std::min<int>(pieces, int(std::thread::hardware_concurrency())));
    std::atomic<int> next{0};
    auto work = [&] {
      for (int p; (p = next++) < pieces;) {
        const int f0i = p * piece_frames, f1i = std::min(frames, f0i + piece_frames);
        const int g0 = std::max(0, f0i - pad), g1 = std::min(frames, f1i + pad);
        const long s0 = long(std::lround(g0 * a.frame_period_ms / 1000.0 * fs));
        const long s1 = std::min<long>(n, long(std::lround(g1 * a.frame_period_ms / 1000.0 * fs)) + 1);
        if (s1 - s0 < fs / 20) continue;
        const int fr = GetSamplesForHarvest(fs, int(s1 - s0), a.frame_period_ms);
        std::vector<double> t(static_cast<size_t>(fr)), f(static_cast<size_t>(fr));
        Harvest(audio.samples.data() + s0, int(s1 - s0), fs, &ho, t.data(), f.data());
        for (int k = f0i; k < f1i; ++k) { int local = k - g0; if (local >= 0 && local < fr) a.f0[size_t(k)] = f[size_t(local)]; }
      }
    };
    std::vector<std::thread> pool; for (int i = 1; i < threads; ++i) pool.emplace_back(work);
    work(); for (auto& th : pool) th.join();
  }
  compute_energy(a);
  a.energy_db.resize(size_t(frames), -120);
  // The tracker also "hears" pitch in near-silence (breath noise, room tone). Frames far below the
  // loud parts are unvoiced. The level is judged against the loud parts *nearby* (2 s around), so a
  // quiet line in a song with loud parts elsewhere is still found.
  const double fsec = a.frame_seconds();
  const int win = int(1.0 / fsec);
  std::vector<double> local_peak(static_cast<size_t>(frames), -120);
  { std::vector<double> e = a.energy_db;  // running max over +-1 s (two passes of a block max are plenty here)
    for (int i = 0; i < frames; ++i) {
      double m = -120; for (int k = std::max(0, i - win); k <= std::min(frames - 1, i + win); k += 4) m = std::max(m, e[size_t(k)]);
      local_peak[size_t(i)] = m;
    } }
  double peak = *std::max_element(a.energy_db.begin(), a.energy_db.end());
  for (int i = 0; i < frames; ++i) {
    double gate = std::max({local_peak[size_t(i)] - 40.0, peak - 60.0, -75.0});
    if (a.energy_db[size_t(i)] < gate) a.f0[size_t(i)] = 0;
  }
  a.marks = pitch_marks(audio.samples, fs, a.f0, fsec);
  return a;
}

// ---------- notes ----------
static double median(std::vector<double> v) {
  if (v.empty()) return 0;
  size_t m = v.size() / 2; std::nth_element(v.begin(), v.begin() + m, v.end());
  return v[m];
}

void detail::fill_stats(const Analysis& a, Note& n) {
  std::vector<double> mid;
  int len = n.end - n.start, skip = int(len * 0.15);
  if (int(n.track.size()) != len) n.track.resize(size_t(std::max(0, len)), 0.0);
  for (int i = skip; i < len - skip; ++i) if (n.track[size_t(i)] > 0) mid.push_back(n.track[size_t(i)]);
  if (mid.empty()) for (double m : n.track) if (m > 0) mid.push_back(m);
  n.pitch = median(mid);
  PitchParts p = split_pitch(a, n);
  double sd = 0, sv = 0; int cnt = 0, crossings = 0;
  n.drift = n.vibrato_depth = n.vibrato_rate = 0;
  for (size_t i = size_t(skip); i + size_t(skip) < p.drift.size(); ++i) {
    sd += p.drift[i] * p.drift[i]; sv += p.vibrato[i] * p.vibrato[i]; ++cnt;
    if (i > size_t(skip) && (p.vibrato[i - 1] < 0) != (p.vibrato[i] < 0)) ++crossings;
  }
  if (cnt) {
    n.drift = std::sqrt(sd / cnt);
    n.vibrato_depth = 2 * std::sqrt(2.0) * std::sqrt(sv / cnt);  // sine peak-to-peak from RMS
    n.vibrato_rate = crossings / 2.0 / (cnt * a.frame_seconds());
  }
  double e = -120; for (int f = n.start; f < n.end && f < int(a.energy_db.size()); ++f) e = std::max(e, a.energy_db[size_t(f)]);
  if (a.mode == Mode::voice) n.level_db = e;
}

PitchParts split_pitch(const Analysis& a, const Note& n) {
  int len = n.end - n.start; PitchParts p;
  if (len <= 0) return p;
  p.drift.assign(size_t(len), 0); p.vibrato.assign(size_t(len), 0);
  std::vector<double> dev(len, 0); std::vector<char> ok(len, 0);
  for (int i = 0; i < len && i < int(n.track.size()); ++i) if (n.track[size_t(i)] > 0) { dev[size_t(i)] = n.track[size_t(i)] - n.pitch; ok[size_t(i)] = 1; }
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

const char* detail_name(Detail d) { return d == Detail::simple ? "simple" : d == Detail::all ? "all" : "normal"; }
Detail detail_from_name(const std::string& s) { return s == "simple" ? Detail::simple : s == "all" ? Detail::all : Detail::normal; }

std::vector<Note> detect_notes(const Analysis& a, Detail d) {
  if (a.mode == Mode::chords)  // the analysis already found the normal-level notes while deciding the mode
    return d == Detail::normal && !a.chord_notes.empty() ? a.chord_notes : detail::detect_chord_notes(a, true, d);
  return detail::detect_voice_notes(a, detail::voice_params_for(d));
}

std::map<int, NoteEdit> carry_edits(const std::vector<Note>& from, const std::map<int, NoteEdit>& edits,
                                    const std::vector<Note>& to) {
  std::map<int, NoteEdit> out;
  if (edits.empty()) return out;
  for (const Note& n : to) {
    const int len = std::max(1, n.end - n.start);
    const Note* best = nullptr; int best_ov = 0;
    for (const Note& o : from) {
      auto it = edits.find(o.id);
      if (it == edits.end() || it->second.is_identity()) continue;
      const int ov = std::min(n.end, o.end) - std::max(n.start, o.start);
      if (ov <= 0 || std::fabs(o.pitch - n.pitch) > 1.0) continue;  // other place, or another note of a chord
      // the overlap must be a real part of one of the two (not a glide's edge touching the next note)
      if (ov < 0.4 * len && ov < 0.4 * std::max(1, o.end - o.start)) continue;
      if (ov > best_ov) { best_ov = ov; best = &o; }
    }
    if (best) out[n.id] = edits.at(best->id);
  }
  return out;
}

detail::VoiceParams detail::voice_params;

detail::VoiceParams detail::voice_params_for(Detail d) {
  VoiceParams p = voice_params;
  if (d == Detail::simple) {  // fewer, longer notes: a note change must be big and held; short bits join a neighbour
    p.penalty *= 4; p.min_piece_s = std::max(p.min_piece_s, 0.06); p.min_note_s = std::max(p.min_note_s, 0.18);
    p.note_gate_db = std::min(p.note_gate_db, 14.0); p.keep_isolated_s = std::max(p.keep_isolated_s, 0.12);
    p.attack_db = std::max(p.attack_db, 10.0);
  } else if (d == Detail::all) {  // everything with a pitch: short fragments and faint bits too (marked small)
    p.penalty *= 0.4; p.min_piece_s = std::min(p.min_piece_s, 0.02); p.min_note_s = std::min(p.min_note_s, 0.03);
    p.note_gate_db = std::max(p.note_gate_db, 40.0); p.keep_isolated_s = std::min(p.keep_isolated_s, 0.015);
    p.attack_db = std::min(p.attack_db, 4.0);
    p.small_s = voice_params.min_note_s; p.small_db = voice_params.note_gate_db;
  }
  return p;
}

std::vector<Note> detail::detect_voice_notes(const Analysis& a) { return detect_voice_notes(a, voice_params); }

// Voice notes: cut the pitch curve into notes at pitch changes and at new attacks.
std::vector<Note> detail::detect_voice_notes(const Analysis& a, const VoiceParams& P) {
  const int N = int(a.f0.size()); const double fsec = a.frame_seconds();
  // short notes count (fast runs, rap/ad-libs): 60 ms is enough to be a note; a change of pitch
  // must hold 30 ms to start a new one
  const int min_len = std::max(2, int(P.min_note_s / fsec)), confirm = std::max(2, int(P.confirm_s / fsec));
  const int bridge = std::max(0, int(std::lround(P.bridge_s / fsec)));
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
    int run_end = i;  // voiced run, bridging unvoiced gaps up to 25 ms
    while (run_end < N) {
      if (a.f0[run_end] > 0) { ++run_end; continue; }
      int g = run_end; while (g < N && a.f0[g] <= 0 && g - run_end <= bridge) ++g;
      if (g < N && a.f0[g] > 0 && g - run_end <= bridge) run_end = g; else break;
    }
    if (P.algo == 1) {
      // Optimal fit of flat pieces to the (smoothed) pitch: minimise the squared distance of each
      // frame to its piece's mean, plus a penalty per piece. Glides get cut at their middle.
      std::vector<int> vf; std::vector<double> y;
      for (int k = i; k < run_end; ++k) if (a.f0[k] > 0) { vf.push_back(k); y.push_back(sm[k]); }
      const int m = int(y.size()), Lmin = std::max(2, int(std::lround(P.min_piece_s / fsec)));
      std::vector<double> s1(size_t(m) + 1, 0), s2(size_t(m) + 1, 0);
      for (int q = 0; q < m; ++q) { s1[size_t(q) + 1] = s1[size_t(q)] + y[size_t(q)]; s2[size_t(q) + 1] = s2[size_t(q)] + y[size_t(q)] * y[size_t(q)]; }
      auto cost = [&](int p0, int p1) { double n = p1 - p0, a1 = s1[size_t(p1)] - s1[size_t(p0)]; return s2[size_t(p1)] - s2[size_t(p0)] - a1 * a1 / n; };
      std::vector<double> best(size_t(m) + 1, 1e300); std::vector<int> from(size_t(m) + 1, 0); best[0] = 0;
      for (int q = 1; q <= m; ++q) {
        int lo = std::max(0, q - 4000);  // pieces up to 20 s
        for (int p0 = lo; p0 <= q - std::min(Lmin, q); ++p0) {
          if (p0 > 0 && p0 < Lmin) continue;
          double c = best[size_t(p0)] + cost(p0, q) + P.penalty;
          if (c < best[size_t(q)]) { best[size_t(q)] = c; from[size_t(q)] = p0; }
        }
      }
      std::vector<int> cuts; for (int q = m; q > 0; q = from[size_t(q)]) cuts.push_back(q);
      std::reverse(cuts.begin(), cuts.end());
      int prev = i;
      for (int q : cuts) {
        int endf = q >= m ? run_end : vf[size_t(q)];
        if (endf <= prev) continue;
        // same pitch, new attack ("la-la-la" on one note): split at a loudness dip followed by a rise
        int p0 = prev;
        if (P.attack_db > 0)
          for (int k = prev + min_len; k < endf - min_len / 2; ++k) {
            if (k < 8 || k - p0 < std::max(min_len, 7)) continue;
            double dip = *std::min_element(a.energy_db.begin() + k - 6, a.energy_db.begin() + k);
            double before = *std::max_element(a.energy_db.begin() + std::max(p0, k - 20), a.energy_db.begin() + k - 6);
            if (before - dip > P.attack_db && a.energy_db[size_t(k)] - dip > P.attack_db) {
              int at = int(std::min_element(a.energy_db.begin() + k - 6, a.energy_db.begin() + k) - a.energy_db.begin());
              if (at - p0 >= min_len) { segs.push_back({p0, at}); p0 = at; }
            }
          }
        segs.push_back({p0, endf});
        prev = endf;
      }
      i = run_end;
      continue;
    }
    // split the run at pitch changes and at new attacks
    int seg_start = i;
    std::vector<double> ref;
    for (int k = i; k < run_end; ++k) {
      if (a.f0[k] <= 0) continue;
      double r = ref.empty() ? sm[k] : median(std::vector<double>(ref.end() - std::min<size_t>(ref.size(), 40), ref.end()));
      bool split = false; int at = k;
      if (!ref.empty() && std::fabs(sm[k] - r) > P.split_st && k + confirm < run_end) {
        bool held = true; double target = sm[k + confirm];
        for (int q = k; q <= k + confirm; ++q) if (a.f0[q] > 0 && std::fabs(sm[q] - r) <= P.split_st) { held = false; break; }
        if (held && std::fabs(target - r) > P.split_st) {
          // split where the glide crosses halfway between the old and the new pitch
          double halfway = (r + target) / 2; at = k;
          for (int q = k; q <= k + confirm; ++q) if (a.f0[q] > 0 && (sm[q] - halfway) * (r - halfway) <= 0) { at = q; break; }
          split = true;
        }
      }
      if (!split && k - seg_start > std::max(min_len, 7) && k >= 8) {  // same pitch, new attack: dip then rise in loudness
        double dip = *std::min_element(a.energy_db.begin() + k - 6, a.energy_db.begin() + k);
        double before = *std::max_element(a.energy_db.begin() + std::max(seg_start, k - 20), a.energy_db.begin() + k - 6);
        if (before - dip > P.attack_db && a.energy_db[k] - dip > P.attack_db) {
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
  auto make = [&](int s0, int s1) {
    Note n; n.start = s0; n.end = s1; n.track.assign(size_t(s1 - s0), 0.0);
    for (int f = s0; f < s1; ++f) if (a.f0[size_t(f)] > 0) n.track[size_t(f - s0)] = midi[size_t(f)];
    fill_stats(a, n); return n;
  };
  std::vector<Note> notes;
  for (auto& s : segs) notes.push_back(make(s.first, s.second));
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t k = 0; k < notes.size(); ++k) {
      if (notes[k].id == -1) continue;
      // a "note" that is really a slide (pitch keeps moving by over a semitone, short) is no note
      bool glide = false;
      { const auto& t = notes[k].track; std::vector<double> v; for (double m : t) if (m > 0) v.push_back(m);
        if (P.glide_rule && v.size() >= 4 && (notes[k].end - notes[k].start) * fsec < P.glide_max_s) {
          size_t q = std::max<size_t>(1, v.size() / 4);
          double head = median(std::vector<double>(v.begin(), v.begin() + long(q))), tail = median(std::vector<double>(v.end() - long(q), v.end()));
          glide = std::fabs(tail - head) > P.glide_st;
        } }
      if (!glide && notes[k].end - notes[k].start >= min_len) continue;
      long best = -1; double bd = 1e9;
      if (k > 0 && notes[k - 1].end == notes[k].start) { bd = std::fabs(notes[k - 1].pitch - notes[k].pitch); best = long(k) - 1; }
      if (k + 1 < notes.size() && notes[k + 1].start == notes[k].end && std::fabs(notes[k + 1].pitch - notes[k].pitch) < bd) best = long(k) + 1;
      if (best < 0) {  // isolated: keep it if it is a real (if short) sung note, drop blips
        if (P.keep_isolated_s > 0 && notes[k].end - notes[k].start >= std::max(2, int(P.keep_isolated_s / fsec))) { notes[k].id = -1; continue; }
        notes.erase(notes.begin() + k); changed = true; break;
      }
      if (k > 0 && k + 1 < notes.size() && notes[k - 1].end == notes[k].start && notes[k + 1].start == notes[k].end) {
        // a glide between two notes: give each side its half, split where the pitch crosses the midpoint
        double mid = (notes[k - 1].pitch + notes[k + 1].pitch) / 2; int at = (notes[k].start + notes[k].end) / 2;
        for (int f = notes[k].start; f < notes[k].end; ++f)
          if (a.f0[f] > 0 && (hz_to_midi(a.f0[f]) - mid) * (notes[k - 1].pitch - mid) <= 0) { at = f; break; }
        notes[k - 1] = make(notes[k - 1].start, at); notes[k + 1] = make(at, notes[k + 1].end);
        notes.erase(notes.begin() + k); changed = true; break;
      }
      Note& t = notes[size_t(best)]; t = make(std::min(t.start, notes[k].start), std::max(t.end, notes[k].end));
      notes.erase(notes.begin() + k); changed = true; break;
    }
  }
  if (P.note_gate_db > 0 && !notes.empty()) {
    // breaths, consonants and fading ends can carry a pitch too; real notes are near the phrase's level
    const int win = int(P.note_gate_win_s / fsec); std::vector<Note> keep;
    for (auto& n : notes) {
      double own = -120, around = -120;
      for (int f = n.start; f < n.end && f < int(a.energy_db.size()); ++f) own = std::max(own, a.energy_db[size_t(f)]);
      for (int f = std::max(0, n.start - win); f < std::min(int(a.energy_db.size()), n.end + win); ++f) around = std::max(around, a.energy_db[size_t(f)]);
      if (own < around - P.note_gate_db) continue;
      n.small = (P.small_db > 0 && own < around - P.small_db) || (P.small_s > 0 && (n.end - n.start) * fsec < P.small_s);
      keep.push_back(n);
    }
    notes = std::move(keep);
  }
  for (size_t k = 0; k < notes.size(); ++k) { notes[k].id = int(k) + 1; const bool sm = notes[k].small; fill_stats(a, notes[k]); notes[k].small = sm; }
  return notes;
}

}  // namespace tonebox
