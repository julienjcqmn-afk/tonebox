// Automated listening tests: a synthetic singing voice with known notes, then every edit type is
// applied, the result re-analyzed, and the measured change compared with what was asked for.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <random>
#include <stdexcept>
#include "../engine/tonebox.h"
#include "../engine/grid.h"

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

// a sung line from pieces (start, end, MIDI, level); pieces that touch are sung legato (no fade between)
struct Sung { double t0, t1, midi, level; };
static Audio sing(const std::vector<Sung>& ss, double dur, unsigned seed = 11) {
  const int fs = 44100; Audio v; v.sample_rate = fs; v.samples.assign(size_t(dur * fs), 0);
  std::vector<double> ph(80, 0); std::mt19937 rng(seed); std::normal_distribution<double> nz(0, 1);
  auto touches = [&](double t, bool end) { for (auto& q : ss) if (std::fabs((end ? q.t1 : q.t0) - t) < 1e-9) return true; return false; };
  for (size_t i = 0; i < v.samples.size(); ++i) {
    double t = double(i) / fs, midi = -1, env = 0, lvl = 0;
    for (auto& q : ss) if (t >= q.t0 && t < q.t1) {
      midi = q.midi; lvl = q.level; env = 1;
      if (!touches(q.t0, true)) env = std::min(env, (t - q.t0) / 0.01);
      if (!touches(q.t1, false)) env = std::min(env, (q.t1 - t) / 0.01);
    }
    if (midi < 0) { v.samples[i] = 1e-4 * nz(rng); continue; }
    double f0 = midi_to_hz(midi), x = 0;
    for (int h = 1; h < 80 && h * f0 < 8000; ++h) { ph[size_t(h)] += 2 * M_PI * h * f0 / fs; x += vowel(h * f0) * std::sin(ph[size_t(h)]); }
    v.samples[i] = 0.25 * lvl * env * x + 1e-4 * nz(rng);
  }
  return v;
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
// spectral centroid (300-3000 Hz) of the harmonics of a note: tracks the formants
static double envelope_centroid(const Audio& x, double t0, double t1, double midi) {
  const double f0 = midi_to_hz(midi); double num = 0, den = 0;
  size_t a = size_t(t0 * x.sample_rate), b = size_t(t1 * x.sample_rate);
  for (int h = 1; h * f0 < 3000; ++h) {
    double f = h * f0; if (f < 300) continue;
    double re = 0, im = 0;
    for (size_t i = a; i < b; ++i) {
      double w = 0.5 - 0.5 * std::cos(2 * M_PI * double(i - a) / double(b - a));
      re += w * x.samples[i] * std::cos(2 * M_PI * f * double(i) / x.sample_rate);
      im -= w * x.samples[i] * std::sin(2 * M_PI * f * double(i) / x.sample_rate);
    }
    double m = std::sqrt(re * re + im * im); num += f * m; den += m;
  }
  return num / den;
}
static double snr_db(const std::vector<double>& ref, const std::vector<double>& y, double t0, double t1, int fs) {
  double s = 0, e = 0;
  for (size_t i = size_t(t0 * fs); i < size_t(t1 * fs) && i < ref.size() && i < y.size(); ++i) { s += ref[i] * ref[i]; e += (ref[i] - y[i]) * (ref[i] - y[i]); }
  return 10 * std::log10(s / (e + 1e-30));
}

// ---------- synthetic piano-ish tones for chords mode ----------
struct Tone { double t0, t1, midi; double gain = 1; };
static Audio synth_piano(const std::vector<Tone>& tones, double dur) {
  const int fs = 44100; Audio a; a.sample_rate = fs; a.samples.assign(size_t(dur * fs), 0);
  std::mt19937 rng(11); std::normal_distribution<double> noise(0, 1);
  for (const Tone& t : tones) {
    const double f0 = midi_to_hz(t.midi), B = 0.0002;  // slight string stiffness: upper partials a bit sharp
    for (int h = 1; h <= 30 && h * f0 < 9000; ++h) {
      double fh = h * f0 * std::sqrt(1 + B * h * h), amp = 0.18 * t.gain / h, decay = 1.2 + 0.25 * h, ph = h * 1.3;
      for (size_t i = size_t(t.t0 * fs); i < size_t(t.t1 * fs) && i < a.samples.size(); ++i) {
        double u = double(i) / fs - t.t0, env = std::min(1.0, u / 0.005) * std::exp(-decay * u) * std::min(1.0, (t.t1 - double(i) / fs) / 0.05);
        a.samples[i] += amp * env * std::sin(2 * M_PI * fh * u + ph);
      }
    }
  }
  for (double& v : a.samples) v += 1e-4 * noise(rng);
  return a;
}
static std::vector<double> notes_in(const std::vector<Note>& ns, const Analysis& a, double t) {
  std::vector<double> v;
  for (const Note& n : ns) if (n.start * a.frame_seconds() <= t && t < n.end * a.frame_seconds()) v.push_back(std::round(n.pitch));
  std::sort(v.begin(), v.end()); return v;
}
static std::string list(const std::vector<double>& v) { std::string s; for (double m : v) s += note_name(m).substr(0, note_name(m).find(' ')) + " "; return s; }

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

  std::printf("Note detection (%zu notes found, mode %s, polyphony %.2f)\n", notes.size(), mode_name(a.mode), a.polyphony);
  check(a.mode == Mode::voice, "solo voice is analysed in voice mode", a.polyphony, 0);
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
    double ratio = envelope_centroid(r.audio, 2.5, 2.9, notes[4].pitch) / envelope_centroid(voice, 2.5, 2.9, notes[4].pitch);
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

  std::printf("Natural sound\n");
  { // a barely-there edit still runs the whole resynthesis: it must give back (almost) the same waveform
    NoteEdit e; e.gain_db = 0.001; Edits ed; ed.notes[3] = e; Audio r = render(a, notes, ed);
    double snr = snr_db(voice.samples, r.samples, 1.40, 1.70, 44100);
    check(snr > 40, "untouched resynthesis = original waveform (SNR dB)", snr, 40); }
  { // moving a note doesn't click: no jump at the note edges bigger than the voice's own
    NoteEdit e; e.pitch_shift = 3; Edits ed; ed.notes[3] = e; Audio r = render(a, notes, ed);
    double maxd = 0, maxo = 0;
    for (size_t i = size_t(1.30 * 44100); i < size_t(1.80 * 44100); ++i) {
      maxd = std::max(maxd, std::fabs(r.samples[i] - r.samples[i - 1])); maxo = std::max(maxo, std::fabs(voice.samples[i] - voice.samples[i - 1])); }
    check(maxd < maxo * 1.6, "no clicks around a moved note (max step vs original)", maxd, maxo); }
  { // a straightened (moved) note keeps its natural start: the first 30 ms keep the original wander
    NoteEdit e; e.pitch_shift = 1; e.drift = 0; auto r = edit_and_reanalyze(a, notes, 2, e); const Note* n = note_at(r.notes, r.an, 0.95);
    check(n && std::fabs(n->pitch - (notes[1].pitch + 1)) < 0.2, "moved + straightened note lands on its new pitch", n ? n->pitch : 0, notes[1].pitch + 1); }

  { // Smoothness: the glide into a moved note's new pitch is quick at 20 ms and gentle at 250 ms, and the
    // note still reaches its new pitch even when the glide asked for is longer than the note (1 s on 0.4 s)
    auto shift_at = [&](double ms, double t) {
      NoteEdit e; e.pitch_shift = 3; Edits ed; ed.notes[3] = e; ed.transition_ms = ms;
      Audio r = render(a, notes, ed); Analysis ra = analyze(r, {Mode::voice});
      const size_t f = size_t(t / ra.frame_seconds());
      return ra.f0[f] > 0 && a.f0[f] > 0 ? 12 * std::log2(ra.f0[f] / a.f0[f]) : -99.0;
    };
    const double quick = shift_at(20, 1.40), gentle = shift_at(250, 1.40), mid_gentle = shift_at(250, 1.55), mid_long = shift_at(1000, 1.55);
    std::printf("  50 ms into the note: %.2f st (quick), %.2f st (gentle); middle: %.2f (gentle), %.2f (1 s asked)\n", quick, gentle, mid_gentle, mid_long);
    check(quick > 2.7, "quick setting: at the new pitch 50 ms in", quick, 3);
    check(gentle < 2.0 && gentle > 0.1, "gentle setting: still gliding 50 ms in", gentle, 1);
    check(std::fabs(mid_gentle - 3) < 0.15 && std::fabs(mid_long - 3) < 0.15, "both reach the new pitch in the middle, even a too-long glide", mid_long, 3); }

  std::printf("Stereo\n");
  { Audio st; st.sample_rate = 44100;
    std::vector<double> L = voice.samples, R(voice.samples.size());
    for (size_t i = 0; i < R.size(); ++i) R[i] = 0.6 * voice.samples[i] + (i >= 20 ? 0.3 * voice.samples[i - 20] : 0);  // different, correlated
    st.set_channels({L, R});
    Analysis sa = analyze(st); auto sn = detect_notes(sa);
    NoteEdit e; e.pitch_shift = 2; Edits ed; ed.notes[3] = e; Audio out = render(sa, sn, ed);
    check(out.channel_count() == 2, "stereo in -> stereo out", out.channel_count(), 2);
    bool same = true; for (size_t i = 0; i < size_t(1.2 * 44100); ++i) if (out.channel(0)[i] != L[i] || out.channel(1)[i] != R[i]) { same = false; break; }
    check(same, "both channels untouched before the edit", same, 1);
    Audio left; left.sample_rate = 44100; left.samples = out.channel(0); Audio right; right.sample_rate = 44100; right.samples = out.channel(1);
    for (auto* ch : {&left, &right}) {
      Analysis ca = analyze(*ch, {Mode::voice}); auto cn = detect_notes(ca); const Note* n = note_at(cn, ca, 1.55);
      check(n && std::fabs(n->pitch - 62) < 0.1, ch == &left ? "left channel note moved +2" : "right channel note moved +2", n ? n->pitch : 0, 62);
    }
    double ratio = rms_db(right, 1.4, 1.7) - rms_db(left, 1.4, 1.7), was = 0;
    { Audio l0, r0; l0.sample_rate = r0.sample_rate = 44100; l0.samples = L; r0.samples = R; was = rms_db(r0, 1.4, 1.7) - rms_db(l0, 1.4, 1.7); }
    check(std::fabs(ratio - was) < 0.5, "left/right balance kept (dB)", ratio, was); }

  std::printf("Hard-to-find vocal notes\n");
  { // a fast run (4 x 90 ms), then a very quiet phrase after a loud one
    const int fs = 44100; Audio v; v.sample_rate = fs; v.samples.assign(size_t(2.6 * fs), 0);
    struct S { double t0, t1, midi, level; };
    std::vector<S> ss = {{0.10, 0.19, 60, 1}, {0.19, 0.28, 62, 1}, {0.28, 0.37, 64, 1}, {0.37, 0.46, 65, 1},
                         {0.70, 1.30, 67, 1}, {1.60, 2.00, 62, 0.06}, {2.05, 2.45, 64, 0.06}};
    std::vector<double> ph(80, 0); std::mt19937 rng(5); std::normal_distribution<double> nz(0, 1);
    for (size_t i = 0; i < v.samples.size(); ++i) {
      double t = double(i) / fs, midi = -1, env = 0, lvl = 0;
      for (auto& q : ss) if (t >= q.t0 && t < q.t1) { midi = q.midi; lvl = q.level; env = std::min({1.0, (t - q.t0) / 0.01, (q.t1 - t) / 0.01}); }
      if (midi < 0) { v.samples[i] = 1e-4 * nz(rng); continue; }
      double f0 = midi_to_hz(midi), x = 0;
      for (int h = 1; h < 80 && h * f0 < 8000; ++h) { ph[size_t(h)] += 2 * M_PI * h * f0 / fs; x += vowel(h * f0) * std::sin(ph[size_t(h)]); }
      v.samples[i] = 0.25 * lvl * env * x + 1e-4 * nz(rng);
    }
    Analysis va = analyze(v); auto vn = detect_notes(va);
    int found = 0; const char* names[] = {"run note 1", "run note 2", "run note 3", "run note 4", "long note", "quiet note 1 (-24 dB)", "quiet note 2 (-24 dB)"};
    for (size_t k = 0; k < ss.size(); ++k) {
      const Note* n = note_at(vn, va, (ss[k].t0 + ss[k].t1) / 2);
      bool ok = n && std::fabs(n->pitch - ss[k].midi) < 0.3; found += ok;
      char what[80]; std::snprintf(what, sizeof what, "%s found (%s)", names[k], note_name(ss[k].midi).c_str());
      check(ok, what, n ? n->pitch : 0, ss[k].midi);
    }
    check(int(vn.size()) == int(ss.size()), "no extra notes", double(vn.size()), double(ss.size())); }

  std::printf("Chords\n");
  { const std::vector<Tone> tones = {{0.10, 1.20, 60}, {0.10, 1.20, 64}, {0.10, 1.20, 67},           // C major
                                     {1.40, 2.50, 57}, {1.40, 2.50, 60}, {1.40, 2.50, 64}, {1.40, 2.50, 69},  // A minor, 4 notes
                                     {2.70, 3.30, 62}};                                            // a single D4
    Audio pia = synth_piano(tones, 3.5);
    write_wav("test-chords.wav", pia);
    Analysis ca = analyze(pia); auto cn = detect_notes(ca);
    std::printf("  (%zu notes, mode %s, polyphony %.2f)\n", cn.size(), mode_name(ca.mode), ca.polyphony);
    check(ca.mode == Mode::chords, "chords are analysed in chords mode", ca.polyphony, 0.3);
    auto c1 = notes_in(cn, ca, 0.6), c2 = notes_in(cn, ca, 1.9), c3 = notes_in(cn, ca, 3.0);
    std::printf("  heard: [%s] [%s] [%s]\n", list(c1).c_str(), list(c2).c_str(), list(c3).c_str());
    check(c1 == std::vector<double>{60, 64, 67}, "C major chord: C4 E4 G4", double(c1.size()), 3);
    check(c2 == std::vector<double>{57, 60, 64, 69}, "A minor chord: A3 C4 E4 A4", double(c2.size()), 4);
    check(c3 == std::vector<double>{62}, "single D4", double(c3.size()), 1);
    check(cn.size() == 8, "exactly the 8 notes played (no pieces or flickers)", double(cn.size()), 8);
    int e4 = 0; for (const Note& n : cn) if (std::round(n.pitch) == 64 && n.start * ca.frame_seconds() < 0.6) e4 = n.id;
    if (e4) {
      NoteEdit e; e.pitch_shift = 1; Edits ed; ed.notes[e4] = e;
      Audio out = render(ca, cn, ed); Analysis ra = analyze(out, {Mode::chords}); auto rn = detect_notes(ra);
      auto m1 = notes_in(rn, ra, 0.6), m2 = notes_in(rn, ra, 1.9);
      std::printf("  after moving E4 up: [%s] [%s]\n", list(m1).c_str(), list(m2).c_str());
      check(m1 == std::vector<double>{60, 65, 67}, "E4 moved to F4 inside the chord; C4 and G4 stay", double(m1.size()), 3);
      check(m2 == c2, "next chord untouched", double(m2.size()), double(c2.size()));
      bool same = true; for (size_t i = size_t(2.0 * 44100); i < out.samples.size(); ++i) if (out.samples[i] != pia.samples[i]) { same = false; break; }
      check(same, "audio after the edited chord bit-identical", same, 1);
      double d = rms_db(out, 0.3, 1.0) - rms_db(pia, 0.3, 1.0);
      check(std::fabs(d) < 1.0, "chord loudness kept after the move (dB)", d, 0);
      // the whole chord up a whole step: C major -> D major (the notes share many harmonics)
      Edits all; for (const Note& n : cn) if (n.start * ca.frame_seconds() < 0.6) all.notes[n.id].pitch_shift = 2;
      Audio o2 = render(ca, cn, all); Analysis r2 = analyze(o2, {Mode::chords}); auto n2 = detect_notes(r2);
      auto d1 = notes_in(n2, r2, 0.6);
      std::printf("  whole chord up 2: [%s]\n", list(d1).c_str());
      check(d1 == std::vector<double>{62, 66, 69}, "whole C major chord moved to D major", double(d1.size()), 3);
    } else check(false, "E4 in the first chord to edit", 0, 1);
    // quick melody notes over a held chord, 9 dB quieter: real notes, they must all be kept
    { std::vector<Tone> mt = {{0.1, 3.0, 60}, {0.1, 3.0, 64}, {0.1, 3.0, 67}};
      const double mel[] = {72, 74, 76, 77, 79, 81, 79, 76};  // C5 and G5 double chord notes an octave up
      for (int i = 0; i < 8; ++i) mt.push_back({0.5 + 0.25 * i, 0.5 + 0.25 * i + 0.2, mel[i], 0.35});
      Audio ma = synth_piano(mt, 3.2); Analysis man = analyze(ma); auto mn = detect_notes(man);
      write_wav("test-melody.wav", ma);
      // the first one (C5, exactly an octave over the held C4 and quieter) has no harmonic of its own:
      // reported, not required
      int found = 0; bool c5 = false;
      for (int i = 0; i < 8; ++i) {
        auto v = notes_in(mn, man, 0.5 + 0.25 * i + 0.1);
        bool hit = std::count(v.begin(), v.end(), mel[i]) > 0;
        if (i == 0) c5 = hit; else found += hit;
      }
      auto held = notes_in(mn, man, 0.4);
      std::printf("  melody over held chord: %d of 7 melody notes (+ octave-doubled C5: %s), held [%s]\n", found, c5 ? "found" : "missed", list(held).c_str());
      check(man.mode == Mode::chords, "chord + melody analysed in chords mode", man.polyphony, 0.3);
      check(found == 7, "quick quieter melody notes over a held chord all kept", found, 7);
      check(held == std::vector<double>{60, 64, 67}, "held chord C4 E4 G4 found", double(held.size()), 3);
      int whole = 0; for (const Note& n : mn) if ((n.end - n.start) * man.frame_seconds() > 2.6) ++whole;
      check(whole == 3, "the held chord notes are each one whole note (not cut in pieces)", whole, 3);
      check(mn.size() == 10, "nothing else: 3 held + 7 melody notes", double(mn.size()), 10);
      // the same an octave lower (C3 E3 G3 under C5..): low chords are harder; reported, not required
      std::vector<Tone> lt = {{0.1, 3.0, 48}, {0.1, 3.0, 52}, {0.1, 3.0, 55}};
      for (int i = 0; i < 8; ++i) lt.push_back({0.5 + 0.25 * i, 0.5 + 0.25 * i + 0.2, mel[i], 0.35});
      Audio la = synth_piano(lt, 3.2); Analysis lan = analyze(la, {Mode::chords}); auto ln = detect_notes(lan);
      int lwhole = 0; for (const Note& n : ln) if ((n.end - n.start) * lan.frame_seconds() > 2.6) ++lwhole;
      std::printf("  low chord C3 E3 G3 + melody: %zu notes, %d whole held, at 0.4 s [%s], at 2.8 s [%s], auto mode %s\n", ln.size(), lwhole,
                  list(notes_in(ln, lan, 0.4)).c_str(), list(notes_in(ln, lan, 2.8)).c_str(), mode_name(analyze(la).mode)); }
  }

  std::printf("Bars and beats grid\n");
  {
    auto bars = [](const Grid& g) { std::vector<std::pair<double, int>> v; for (auto& l : g.lines) if (l.bar) v.push_back({l.t, l.number}); return v; };
    auto near = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
    // 120 BPM 4/4, clip starts at 2 s (= bar 2) and lasts 4 s
    Grid g = make_grid({{0, 0}, {0.5, 1}}, {{4, 4, 0}}, 2.0, 4.0);
    auto b = bars(g);
    check(b.size() == 3 && near(b[0].first, 0) && b[0].second == 2 && near(b[1].first, 2) && b[1].second == 3 && near(b[2].first, 4) && b[2].second == 4,
          "120 BPM 4/4: bars 2, 3, 4 at 0, 2, 4 s into the clip", double(b.size()), 3);
    check(g.lines.size() == 9 && near(g.lines[1].t, 0.5) && g.lines[1].beat == 2, "beats every half second", double(g.lines.size()), 9);
    check(near(g.bpm, 120) && g.numerator == 4 && g.denominator == 4, "label: 120 BPM 4/4", g.bpm, 120);
    // tempo change: 120 until 4 s (quarter 8), then 60
    Grid t = make_grid({{0, 0}, {4, 8}, {5, 9}}, {{4, 4, 0}}, 0, 10);
    auto tb = bars(t);
    check(tb.size() == 4 && near(tb[2].first, 4) && near(tb[3].first, 8), "tempo change: bar 3 at 4 s, bar 4 at 8 s (60 BPM)", tb.size() > 3 ? tb[3].first : 0, 8);
    // 4/4 then 3/4 from bar 3 (quarter 8): bars at quarters 0, 4, 8, 11, 14 (120 BPM: 0, 2, 4, 5.5, 7 s)
    Grid m = make_grid({{0, 0}, {0.5, 1}}, {{4, 4, 0}, {3, 4, 8}}, 0, 7.2);
    auto mb = bars(m);
    bool ok = mb.size() == 5;
    const double want[] = {0, 2, 4, 5.5, 7};
    for (size_t i = 0; ok && i < 5; ++i) ok = near(mb[i].first, want[i]) && mb[i].second == int(i) + 1;
    check(ok, "4/4 then 3/4: bars 1-5 at 0, 2, 4, 5.5, 7 s", double(mb.size()), 5);
    int beats_in_bar4 = 0; for (auto& l : m.lines) if (l.number == 4) ++beats_in_bar4;
    check(beats_in_bar4 == 3, "a 3/4 bar has 3 beats", beats_in_bar4, 3);
    // 6/8 at 120 BPM (quarter = 0.5 s): eighth-note beats every 0.25 s, bars every 1.5 s
    Grid e = make_grid({{0, 0}, {0.5, 1}}, {{6, 8, 0}}, 0, 3.0);
    auto eb = bars(e);
    check(eb.size() == 3 && near(eb[1].first, 1.5) && near(e.lines[1].t, 0.25), "6/8: bars every 1.5 s, beats every 0.25 s", eb.size() > 1 ? eb[1].first : 0, 1.5);
    // clip starting one bar before the song's bar 1 (a pickup): bar 0, then bar 1
    Grid p = make_grid({{1, 0}, {1.5, 1}}, {{4, 4, 0}}, -1.0, 3.0);
    auto pb = bars(p);
    check(pb.size() == 2 && pb[0].second == 0 && near(pb[1].first, 2) && pb[1].second == 1, "a clip starting before bar 1 counts bar 0 then bar 1", pb.size() > 1 ? pb[1].second : -1, 1);
    // nothing usable from the host: no grid (the seconds ruler stays)
    check(make_grid({{0, 0}}, {}, 0, 5).empty() && make_grid({{0, 0}, {0, 1}}, {}, 0, 5).empty() && make_grid({{0, 0}, {100, 1}}, {}, 0, 5).empty(),
          "bad tempo info gives no grid", 0, 0);
    check(make_grid({{0, 0}, {0.5, 1}}, {}, 0, INFINITY).empty() && make_constant_grid(120, 0, 4, 0, 0, 0, 0, 5).empty()
          && make_constant_grid(120, 4, 4, NAN, 0, 0, 0, 5).empty(), "endless clip or broken play-head info gives no grid", 0, 0);
    // record-first mode: only a tempo and the play head position. 100 BPM, at 10 s the play head was at quarter
    // 16.667 in a bar that started at quarter 16 (bar 5); clip starts at 9.6 s (= quarter 16)
    Grid c = make_constant_grid(100, 4, 4, 10.0, 10.0 / 0.6, 16.0, 9.6, 3.0);
    auto cb = bars(c);
    check(!cb.empty() && near(cb[0].first, 0) && cb[0].second == 5 && cb.size() == 2 && near(cb[1].first, 2.4) && cb[1].second == 6,
          "play-head tempo only: bar 5 at the clip start, bar 6 at 2.4 s", cb.empty() ? 0 : cb[0].second, 5);
  }

  std::printf("Detail levels (Simple / More / All)\n");
  { Audio v = synth_voice(); Analysis va = analyze(v);
    auto ns = detect_notes(va, Detail::simple), nn = detect_notes(va, Detail::normal), na = detect_notes(va, Detail::all);
    std::printf("  synthetic voice: simple %zu, more %zu, all %zu notes\n", ns.size(), nn.size(), na.size());
    check(ns.size() <= nn.size() && nn.size() <= na.size(), "simple <= more <= all (voice)", double(na.size() - ns.size()), 0);
    // a 45 ms flick up to D4 inside a held A3: More folds it into the A3, All shows it as a small blob
    Audio f = sing({{0.10, 0.60, 57, 1}, {0.60, 0.645, 62, 1}, {0.645, 1.20, 57, 1}}, 1.4);
    Analysis fa = analyze(f, {Mode::voice});
    auto fn = detect_notes(fa, Detail::normal), fl = detect_notes(fa, Detail::all), fs = detect_notes(fa, Detail::simple);
    auto has_d4 = [](const std::vector<Note>& v, bool* small) { for (auto& n : v) if (std::fabs(n.pitch - 62) < 1.2) { if (small) *small = n.small; return true; } return false; };
    bool small = false;
    std::printf("  flick: simple %zu, more %zu, all %zu notes\n", fs.size(), fn.size(), fl.size());
    check(!has_d4(fn, nullptr), "More: 45 ms flick is not a note of its own", double(fn.size()), 1);
    check(has_d4(fl, &small) && small, "All: the flick is there, as a small blob", small, 1);
    check(!has_d4(fs, nullptr) && fs.size() <= fn.size(), "Simple: no flick, no more notes than More", double(fs.size()), double(fn.size()));
    bool normal_small = false; for (auto& n : nn) normal_small |= n.small;
    check(!normal_small, "More marks nothing as small", normal_small, 0);
    // edits move along to the notes in the same place
    const Note* c4 = note_at(nn, va, 1.55);
    if (c4) {
      std::map<int, NoteEdit> ed; ed[c4->id].pitch_shift = 2;
      for (auto lvl : {Detail::simple, Detail::all}) {
        auto other = lvl == Detail::simple ? ns : na;
        auto moved = carry_edits(nn, ed, other);
        const Note* t = note_at(other, va, 1.55); int edited = 0;
        for (auto& [id, e] : moved) if (!e.is_identity()) ++edited;
        check(t && moved.count(t->id) && moved[t->id].pitch_shift == 2,
              lvl == Detail::simple ? "edit carried to the same note at Simple" : "edit carried to the same note at All", t ? t->pitch : 0, 60);
        check(edited >= 1 && edited <= 2, "and to nothing far away", edited, 1);
      }
      auto back = carry_edits(na, carry_edits(nn, ed, na), nn);
      check(back.count(c4->id) && back[c4->id].pitch_shift == 2, "More -> All -> More keeps the edit on its note", double(back.size()), 1);
    } else check(false, "C4 note at 1.55 s to edit", 0, 1);
    // chords
    const std::vector<Tone> tones = {{0.10, 1.20, 60}, {0.10, 1.20, 64}, {0.10, 1.20, 67}, {1.40, 2.50, 57}, {1.40, 2.50, 60},
                                     {1.40, 2.50, 64}, {1.40, 2.50, 69}, {2.70, 3.30, 62}};
    Audio pia = synth_piano(tones, 3.5); Analysis ca = analyze(pia, {Mode::chords});
    auto cs = detect_notes(ca, Detail::simple), cn = detect_notes(ca, Detail::normal), cl = detect_notes(ca, Detail::all);
    std::printf("  chords: simple %zu, more %zu, all %zu notes\n", cs.size(), cn.size(), cl.size());
    check(cs.size() == 8 && cn.size() == 8, "clear chords: Simple and More both find the 8 notes", double(cs.size()), 8);
    check(cl.size() >= cn.size(), "All finds at least as many", double(cl.size()), double(cn.size()));
    int big = 0; for (auto& n : cl) if (!n.small) ++big;
    check(big >= 8, "All: the 8 real notes are full blobs", big, 8);
    check(detail_from_name(detail_name(Detail::all)) == Detail::all && detail_from_name("x") == Detail::normal, "detail names round-trip", 1, 1);
  }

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
