// Automated listening tests: a synthetic singing voice with known notes, then every edit type is
// applied, the result re-analyzed, and the measured change compared with what was asked for.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <stdexcept>
#include "../engine/tonebox.h"

using namespace tonebox;
static int failures = 0;
static void check(bool ok, const char* what, double got, double want) {
  std::printf("  %s %-52s got %8.3f  want %8.3f\n", ok ? "PASS" : "FAIL", what, got, want);
  if (!ok) ++failures;
}

// ---------- synthetic voice (additive harmonics shaped by an "ah" vowel; independent of WORLD) ----------
struct Seg { double t0, t1, midi_from, midi_to, vib_pp, vib_hz, drift_pp, drift_hz; };
static double vowel(double f) {
  const double F[3] = {730, 1090, 2440}, B[3] = {90, 110, 170}, G[3] = {1.0, 0.5, 0.25};
  double a = 0; for (int k = 0; k < 3; ++k) a += G[k] / (1 + std::pow((f - F[k]) / B[k], 2));
  return a / (1 + f / 3000.0) + 0.002;
}
static Audio synth_voice() {
  const int fs = 44100; const double dur = 3.3;
  // truth: 1) A3 with vibrato  2) glide up into a drifting C4  3)+4) C4 twice with a dip  5) E4 30 cents flat
  std::vector<Seg> segs = {{0.10, 0.70, 57, 57, 0.5, 5.5, 0.1, 0.8}, {0.70, 1.20, 60, 60, 0.0, 0, 0.6, 1.5},
                           {1.35, 1.75, 60, 60, 0.0, 0, 0.0, 0}, {1.80, 2.20, 60, 60, 0.0, 0, 0.0, 0},
                           {2.35, 3.00, 63.7, 63.7, 0.15, 6.0, 0.0, 0}};
  Audio a; a.sample_rate = fs; a.samples.assign(size_t(dur * fs), 0);
  std::vector<double> phase(80, 0); std::mt19937 rng(7); std::normal_distribution<double> noise(0, 1);
  double prev_midi = 57;
  for (size_t i = 0; i < a.samples.size(); ++i) {
    double t = double(i) / fs, midi = -1, env = 0;
    for (const Seg& s : segs) if (t >= s.t0 && t < s.t1) {
      double u = t - s.t0;
      midi = s.midi_from + s.vib_pp / 2 * std::sin(2 * M_PI * s.vib_hz * u) + s.drift_pp / 2 * std::sin(2 * M_PI * s.drift_hz * u);
      env = std::min({1.0, u / 0.02, (s.t1 - t) / 0.03});
    }
    if (t >= 0.70 && t < 0.75) { midi = 57 + 3 * (t - 0.70) / 0.05; env = 1; }  // 50 ms glide A3 -> C4
    if (midi < 0) { a.samples[i] = 1e-4 * noise(rng); continue; }
    prev_midi = midi;
    double f0 = 440 * std::pow(2.0, (prev_midi - 69) / 12), v = 0;
    for (int h = 1; h < 80 && h * f0 < 8000; ++h) { phase[h] += 2 * M_PI * h * f0 / fs; v += vowel(h * f0) * std::sin(phase[h]); }
    a.samples[i] = 0.25 * env * v + 1e-4 * noise(rng);
  }
  return a;
}

// ---------- helpers ----------
static const Note* note_at(const std::vector<Note>& ns, const Analysis& a, double sec) {
  for (const Note& n : ns) if (n.start * a.frame_seconds() <= sec && sec < n.end * a.frame_seconds()) return &n;
  return nullptr;
}
static double rms_db(const Audio& x, double t0, double t1) {
  double s = 0; size_t a = size_t(t0 * x.sample_rate), b = size_t(t1 * x.sample_rate);
  for (size_t i = a; i < b && i < x.samples.size(); ++i) s += x.samples[i] * x.samples[i];
  return 10 * std::log10(s / double(b - a) + 1e-20);
}
static double envelope_centroid(const Analysis& a, double t0, double t1) {  // 300-3000 Hz
  double num = 0, den = 0; int f0 = int(t0 / a.frame_seconds()), f1 = int(t1 / a.frame_seconds());
  for (int f = f0; f < f1; ++f) for (int b = 0; b < int(a.spectrum[f].size()); ++b) {
    double hz = double(b) * a.sample_rate / a.fft_size;
    if (hz < 300 || hz > 3000) continue;
    num += hz * a.spectrum[f][b]; den += a.spectrum[f][b];
  }
  return num / den;
}
struct Result { Audio audio; Analysis an; std::vector<Note> notes; };
static Result edit_and_reanalyze(const Analysis& a, const std::vector<Note>& notes, int id, NoteEdit e) {
  Edits ed; ed.notes[id] = e; Result r; r.audio = render(a, notes, ed); r.an = analyze(r.audio); r.notes = detect_notes(r.an);
  return r;
}

int main() {
  Audio voice = synth_voice();
  write_wav("test-voice.wav", voice);
  Analysis a = analyze(voice);
  auto notes = detect_notes(a);

  std::printf("Note detection (%zu notes found)\n", notes.size());
  check(notes.size() == 5, "five notes found", double(notes.size()), 5);
  const double truth[5] = {57, 60, 60, 60, 63.7}, starts[5] = {0.10, 0.725, 1.35, 1.80, 2.35};
  for (size_t k = 0; k < notes.size() && k < 5; ++k) {
    char what[80];
    std::snprintf(what, sizeof what, "note %zu pitch (%s)", k + 1, note_name(notes[k].pitch).c_str());
    // note 2 drifts (+-0.3 st); over its length the drift averages about +0.2, so allow that
    check(std::fabs(notes[k].pitch - truth[k]) < (k == 1 ? 0.25 : 0.1), what, notes[k].pitch, truth[k]);
    std::snprintf(what, sizeof what, "note %zu start (s)", k + 1);
    check(std::fabs(notes[k].start * a.frame_seconds() - starts[k]) < 0.04, what, notes[k].start * a.frame_seconds(), starts[k]);
  }
  if (notes.size() != 5) { std::printf("cannot continue without the right notes\n"); return 1; }
  check(notes[0].vibrato_depth > 0.3 && notes[0].vibrato_depth < 0.7, "note 1 vibrato depth (st p-p)", notes[0].vibrato_depth, 0.5);
  check(std::fabs(notes[0].vibrato_rate - 5.5) < 1.0, "note 1 vibrato rate (Hz)", notes[0].vibrato_rate, 5.5);
  check(notes[1].drift > 0.1, "note 2 has drift (st)", notes[1].drift, 0.21);

  std::printf("Untouched audio stays identical\n");
  { Audio same = render(a, notes, Edits{}); bool eq = same.samples == voice.samples;
    check(eq, "no edits -> bit-identical output", eq, 1); }

  std::printf("Pitch\n");
  { NoteEdit e; e.pitch_shift = 2; auto r = edit_and_reanalyze(a, notes, 3, e);
    const Note* n3 = note_at(r.notes, r.an, 1.55); const Note* n1 = note_at(r.notes, r.an, 0.4);
    check(n3 && std::fabs(n3->pitch - 62) < 0.08, "note 3 moved up 2 semitones", n3 ? n3->pitch : 0, 62);
    check(n1 && std::fabs(n1->pitch - notes[0].pitch) < 0.05, "note 1 unchanged", n1 ? n1->pitch : 0, notes[0].pitch);
    bool same_before = true; for (int s = 0; s < int(1.2 * 44100); ++s) if (r.audio.samples[s] != voice.samples[s]) { same_before = false; break; }
    check(same_before, "audio before the edited note bit-identical", same_before, 1); }
  { auto tuned = tune_to_scale(notes, "C", "major"); Result r; r.audio = render(a, notes, tuned); r.an = analyze(r.audio); r.notes = detect_notes(r.an);
    const Note* n5 = note_at(r.notes, r.an, 2.7);
    check(n5 && std::fabs(n5->pitch - 64) < 0.06, "tune to C major: flat E4 -> E4", n5 ? n5->pitch : 0, 64); }

  std::printf("Drift and vibrato\n");
  { NoteEdit e; e.drift = 0; auto r = edit_and_reanalyze(a, notes, 2, e); const Note* n = note_at(r.notes, r.an, 0.95);
    check(n && n->drift < notes[1].drift * 0.35, "note 2 drift straightened", n ? n->drift : 0, 0); }
  { NoteEdit e; e.vibrato = 0; auto r = edit_and_reanalyze(a, notes, 1, e); const Note* n = note_at(r.notes, r.an, 0.4);
    check(n && n->vibrato_depth < notes[0].vibrato_depth * 0.35, "note 1 vibrato removed", n ? n->vibrato_depth : 0, 0); }
  { NoteEdit e; e.vibrato = 2; auto r = edit_and_reanalyze(a, notes, 1, e); const Note* n = note_at(r.notes, r.an, 0.4);
    double want = notes[0].vibrato_depth * 2;
    check(n && std::fabs(n->vibrato_depth - want) < want * 0.3, "note 1 vibrato doubled", n ? n->vibrato_depth : 0, want); }

  std::printf("Formant and volume\n");
  { NoteEdit e; e.formant = 3; auto r = edit_and_reanalyze(a, notes, 5, e);
    double ratio = envelope_centroid(r.an, 2.5, 2.9) / envelope_centroid(a, 2.5, 2.9);
    const Note* n = note_at(r.notes, r.an, 2.7);
    check(ratio > 1.08 && ratio < 1.3, "note 5 formants up ~3 semitones (ratio)", ratio, std::pow(2, 3 / 12.0));
    check(n && std::fabs(n->pitch - notes[4].pitch) < 0.05, "note 5 pitch kept during formant shift", n ? n->pitch : 0, notes[4].pitch); }
  { NoteEdit e; e.gain_db = -6; auto r = edit_and_reanalyze(a, notes, 5, e);
    double d = rms_db(r.audio, 2.5, 2.9) - rms_db(voice, 2.5, 2.9);
    check(std::fabs(d + 6) < 0.5, "note 5 volume -6 dB", d, -6); }
  { NoteEdit e; e.pitch_shift = 1; auto r = edit_and_reanalyze(a, notes, 5, e);
    double d = rms_db(r.audio, 2.5, 2.9) - rms_db(voice, 2.5, 2.9);
    check(std::fabs(d) < 0.5, "pitch edit keeps the original loudness (dB)", d, 0); }

  std::printf("Timing\n");
  { NoteEdit e; e.stretch = 1.5; auto r = edit_and_reanalyze(a, notes, 5, e); const Note* n = note_at(r.notes, r.an, 2.8);
    double want = (notes[4].end - notes[4].start) * a.frame_seconds() * 1.5, got = n ? (n->end - n->start) * r.an.frame_seconds() : 0;
    check(std::fabs(got - want) < 0.05, "note 5 stretched 1.5x (s)", got, want); }
  { NoteEdit e; e.time_shift = 0.1; auto r = edit_and_reanalyze(a, notes, 5, e); const Note* n = note_at(r.notes, r.an, 2.7);
    double want = notes[4].start * a.frame_seconds() + 0.1, got = n ? n->start * r.an.frame_seconds() : 0;
    check(std::fabs(got - want) < 0.03, "note 5 moved 100 ms later (s)", got, want);
    const Note* n1 = note_at(r.notes, r.an, 0.4);
    check(n1 && std::fabs(n1->start * r.an.frame_seconds() - notes[0].start * a.frame_seconds()) < 0.02, "note 1 timing unchanged (s)",
          n1 ? n1->start * r.an.frame_seconds() : 0, notes[0].start * a.frame_seconds()); }

  std::printf("Edge cases\n");
  { Audio silent; silent.sample_rate = 44100; silent.samples.assign(44100, 0.0);
    Analysis sa = analyze(silent); auto sn = detect_notes(sa);
    check(sn.empty(), "silent audio -> no notes", double(sn.size()), 0);
    Edits ed; ed.notes[1].pitch_shift = 3; ed.notes[2].stretch = 2;  // edits for notes that don't exist
    Audio out = render(sa, sn, ed);
    check(out.samples == silent.samples, "edits on silent audio are ignored safely", out.samples == silent.samples, 1); }
  { Audio tiny; tiny.sample_rate = 44100; tiny.samples.assign(400, 0.1); bool threw = false;
    try { analyze(tiny); } catch (const std::invalid_argument&) { threw = true; }
    check(threw, "10 ms clip is refused cleanly (no crash)", threw, 1); }
  { Audio noise; noise.sample_rate = 44100; noise.samples.resize(44100 * 2); std::mt19937 r(3); std::uniform_real_distribution<double> u(-0.3, 0.3);
    for (double& x : noise.samples) x = u(r);
    Analysis na = analyze(noise); auto nn = detect_notes(na); Edits ed; for (auto& n : nn) ed.notes[n.id].pitch_shift = 1;
    Audio out = render(na, nn, ed);
    check(out.samples.size() == noise.samples.size(), "pure noise: analysis + edit run without crashing", double(nn.size()), -1); }

  std::printf("\n%s (%d failure%s)\n", failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
