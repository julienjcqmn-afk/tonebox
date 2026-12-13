// Measures how clean pitch changes sound (artefacts / warble), to compare renderer versions.
//   quality [voice.wav ...]
// 1) Synthetic voice with jitter, shimmer and breath: a note moved +2 semitones is compared with the same
//    voice synthesised 2 semitones higher (log-spectral distance, dB: lower = closer to the real thing),
//    separately for the steady middle and the note edges.
// 2) Each real recording given: every note +2 semitones, analysed again, every note -2, compared with the
//    original over the sung parts (round trip: artefacts of both passes add up).
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <random>
#include "../engine/tonebox.h"
#include "../engine/fft.h"

using namespace tonebox;

#include <cstdlib>
#include <functional>
static Audio voice(const std::function<double(double)>& shift_at, unsigned seed) {
  const int fs = 44100; const double dur = 2.6;
  Audio a; a.sample_rate = fs; a.samples.assign(size_t(dur * fs), 0);
  std::mt19937 rng(seed); std::normal_distribution<double> n01(0, 1);
  // two notes, A3 then C4 (legato, 60 ms glide), natural micro-variation
  std::vector<double> phase(80, 0);
  double jit = 0, shim = 0;
  std::mt19937 nrng(seed + 1);  // breath noise: same in every version
  for (size_t i = 0; i < a.samples.size(); ++i) {
    const double t = double(i) / fs;
    double midi = -1, env = 0;
    if (t >= 0.1 && t < 2.4) {
      midi = t < 1.2 ? 57 : t < 1.26 ? 57 + 3 * (t - 1.2) / 0.06 : 60;
      env = std::min({1.0, (t - 0.1) / 0.03, (2.4 - t) / 0.05});
    }
    // jitter/shimmer as slow random walks (same sequence in every version)
    jit = 0.999 * jit + 0.0004 * n01(rng); shim = 0.999 * shim + 0.004 * n01(rng);
    const double breath = 0.01 * std::normal_distribution<double>(0, 1)(nrng);
    if (midi < 0) { a.samples[i] = 0.2 * breath * 0.1; continue; }
    // the edited version: the pitch path Tonebox means to produce
    double m = midi + shift_at(t);
    const double f0 = 440 * std::pow(2.0, (m - 69) / 12) * (1 + jit);
    double v = 0;
    for (int h = 1; h < 80 && h * f0 < 8000; ++h) {
      phase[size_t(h)] += 2 * M_PI * h * f0 / fs;
      const double f = h * f0;
      const double F[3] = {730, 1090, 2440}, B[3] = {90, 110, 170}, G[3] = {1.0, 0.5, 0.25};
      double amp = 0; for (int k = 0; k < 3; ++k) amp += G[k] / (1 + std::pow((f - F[k]) / B[k], 2));
      v += (amp / (1 + f / 3000.0) + 0.002) * std::sin(phase[size_t(h)]);
    }
    a.samples[i] = 0.25 * env * (1 + shim) * v + 0.25 * env * breath;
  }
  return a;
}

// mean log-spectral distance (dB) between x and ref over [t0, t1), 100..5000 Hz, ignoring bins more
// than 50 dB under the frame's peak in ref
static double lsd(const std::vector<double>& x, const std::vector<double>& ref, int fs, double t0, double t1) {
  const int N = 2048, H = 512; detail::FFT fft(N);
  std::vector<std::complex<double>> A(N), B(N);
  double sum = 0; int cnt = 0;
  for (long s = long(t0 * fs); s + N < long(t1 * fs) && s + N < long(x.size()) && s + N < long(ref.size()); s += H) {
    for (int i = 0; i < N; ++i) { double w = 0.5 - 0.5 * std::cos(2 * M_PI * i / N); A[i] = x[size_t(s + i)] * w; B[i] = ref[size_t(s + i)] * w; }
    fft.run(A, false); fft.run(B, false);
    const int k0 = int(100.0 * N / fs), k1 = int(5000.0 * N / fs);
    double peak = 0; for (int k = k0; k < k1; ++k) peak = std::max(peak, std::abs(B[k]));
    if (peak <= 1e-6) continue;
    double d = 0; int n = 0;
    for (int k = k0; k < k1; ++k) {
      const double fl = peak * 0.00316;  // -50 dB
      const double a = 20 * std::log10(std::abs(A[k]) + fl), b = 20 * std::log10(std::abs(B[k]) + fl);
      d += (a - b) * (a - b); ++n;
    }
    sum += std::sqrt(d / n); ++cnt;
  }
  return cnt ? sum / cnt : 0;
}

int main(int argc, char** argv) {
  const double amount = std::getenv("TB_SHIFT") ? std::atof(std::getenv("TB_SHIFT")) : 2.0;
  // ---- synthetic ----
  double mid = 0, edge = 0, base_mid = 0, on = 0, tr = 0; const int seeds = 3;
  for (unsigned seed = 1; seed <= unsigned(seeds); ++seed) {
    Audio src = voice([](double) { return 0.0; }, seed);
    Analysis an = analyze(src, {Mode::voice}); auto notes = detect_notes(an);
    Edits e; const Note* moved = nullptr;
    for (const Note& n : notes) if (n.start * an.frame_seconds() < 0.6) { e.notes[n.id].pitch_shift = amount; e.notes[n.id].drift = 1; moved = &n; }
    // the ideal: the same voice, following the pitch path the renderer intends (glide at the edges)
    const double fsec = an.frame_seconds(), ramp = std::max(1.0, e.transition_ms / 1000.0 / fsec / 2);
    const int mode = std::getenv("TB_EDGE") ? std::atoi(std::getenv("TB_EDGE")) : 1;
    Audio ideal = voice([&](double t) {
      if (!moved) return 0.0;
      double w = detail::edge_weight(t / fsec, moved->start, moved->end, ramp);
      if (mode != 0) { w = std::clamp(2 * w - 1, 0.0, 1.0); w = 0.5 - 0.5 * std::cos(M_PI * w); }
      return amount * w; }, seed);
    Audio out = render(an, notes, e);
    mid += lsd(out.samples, ideal.samples, 44100, 0.35, 1.0);
    edge += 0.5 * (lsd(out.samples, ideal.samples, 44100, 0.08, 0.28) + lsd(out.samples, ideal.samples, 44100, 1.08, 1.35));
    on += lsd(out.samples, ideal.samples, 44100, 0.08, 0.28); tr += lsd(out.samples, ideal.samples, 44100, 1.08, 1.35);
    base_mid += lsd(src.samples, voice([](double) { return 0.0; }, seed + 100).samples, 44100, 0.35, 1.0);  // two different takes, for scale
  }
  std::printf("synthetic: moved note vs ideal: middle %.2f dB, edges %.2f dB   (two different takes of the same note: %.2f dB)\n",
              mid / seeds, edge / seeds, base_mid / seeds);
  std::printf("           start of the note %.2f dB, into the next note %.2f dB\n", on / seeds, tr / seeds);

  // ---- real recordings: warble added by a +2 move ----
  // per note: the harmonics' loudness, every 10 ms (40 ms Hann, Goertzel at h * f0); warble = how much
  // it wobbles 4..30 times a second (log amplitude minus its 250 ms moving average), in dB RMS.
  auto warble = [](const std::vector<double>& x, int fs, const std::vector<double>& f0, double fsec, int f_a, int f_b, double ratio) {
    const int hop = fs / 100, W = int(0.04 * fs);
    std::vector<std::vector<double>> amp(10);
    for (long c = long(f_a * fsec * fs); c + W / 2 < long(f_b * fsec * fs) && c + W / 2 < long(x.size()); c += hop) {
      if (c - W / 2 < 0) continue;
      const size_t fr = size_t(c / (fsec * fs)); if (fr >= f0.size() || f0[fr] <= 0) return -1.0;
      const double base = f0[fr] * ratio;
      for (int h = 1; h <= 10; ++h) {
        const double w0 = 2 * M_PI * h * base / fs; double re = 0, im = 0;
        for (int i = -W / 2; i < W / 2; ++i) { double w = 0.5 + 0.5 * std::cos(M_PI * i / (W / 2.0)); re += w * x[size_t(c + i)] * std::cos(w0 * i); im += w * x[size_t(c + i)] * std::sin(w0 * i); }
        amp[size_t(h - 1)].push_back(20 * std::log10(std::sqrt(re * re + im * im) + 1e-9));
      }
    }
    double tot = 0; int cnt = 0;
    for (auto& v : amp) {
      if (v.size() < 30) return -1.0;
      for (size_t i = 12; i + 12 < v.size(); ++i) { double m = 0; for (size_t k = i - 12; k <= i + 12; ++k) m += v[k]; m /= 25; tot += (v[i] - m) * (v[i] - m); ++cnt; }
    }
    return cnt ? std::sqrt(tot / cnt) : -1.0;
  };
  double wo = 0, wn = 0; int wc = 0;
  for (int i = 1; i < argc; ++i) {
    Audio src = read_wav(argv[i]);
    Analysis a1 = analyze(src, {Mode::voice}); auto n1 = detect_notes(a1);
    Edits up; for (const Note& n : n1) { up.notes[n.id].pitch_shift = amount; up.notes[n.id].drift = 1; }
    Audio u = render(a1, n1, up);
    const int edge = int(0.06 / a1.frame_seconds());
    for (const Note& n : n1) {
      if ((n.end - n.start) * a1.frame_seconds() < 0.4) continue;
      double o = warble(src.samples, src.sample_rate, a1.f0, a1.frame_seconds(), n.start + edge, n.end - edge, 1.0);
      double w = warble(u.samples, src.sample_rate, a1.f0, a1.frame_seconds(), n.start + edge, n.end - edge, std::pow(2.0, amount / 12));
      if (o < 0 || w < 0) continue;
      wo += o; wn += w; ++wc;
    }
  }
  if (wc) std::printf("real recordings: harmonic wobble in %d notes: original %.2f dB, moved %+.0f st %.2f dB (added: %+.2f dB)\n", wc, wo / wc, amount, wn / wc, (wn - wo) / wc);

  // ---- real recordings: round trip ----
  double rt = 0; int files = 0;
  for (int i = 1; i < argc; ++i) {
    Audio src = read_wav(argv[i]);
    Analysis a1 = analyze(src, {Mode::voice}); auto n1 = detect_notes(a1);
    Edits up; for (const Note& n : n1) { up.notes[n.id].pitch_shift = 2; up.notes[n.id].drift = 1; }
    Audio u = render(a1, n1, up);
    Analysis a2 = analyze(u, {Mode::voice}); auto n2 = detect_notes(a2);
    Edits dn; for (const Note& n : n2) { dn.notes[n.id].pitch_shift = -2; dn.notes[n.id].drift = 1; }
    Audio back = render(a2, n2, dn);
    // compare over the notes' spans only
    double d = 0; int c = 0;
    for (const Note& n : n1) {
      double t0 = n.start * a1.frame_seconds(), t1 = n.end * a1.frame_seconds();
      if (t1 - t0 < 0.15) continue;
      d += lsd(back.samples, src.samples, src.sample_rate, t0, t1); ++c;
    }
    if (c) { rt += d / c; ++files; }
  }
  if (files) std::printf("real recordings (%d): round trip +2/-2 vs original: %.2f dB\n", files, rt / files);
  return 0;
}
