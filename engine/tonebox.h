// Tonebox engine: note-based pitch / timing / formant / volume editing of single-voice audio.
// Pipeline: analyze() -> detect_notes() -> (user edits) -> render().
#pragma once
#include <map>
#include <string>
#include <vector>

namespace tonebox {

// ---------- audio ----------
struct Audio {
  int sample_rate = 44100;
  std::vector<double> samples;  // mono, -1..1
  double seconds() const { return sample_rate ? double(samples.size()) / sample_rate : 0.0; }
};
Audio read_wav(const std::string& path);                  // PCM 16/24/32 or float32; channels mixed to mono
void write_wav(const std::string& path, const Audio& a);  // 24-bit PCM

// ---------- analysis (WORLD vocoder) ----------
struct Analysis {
  int sample_rate = 0;
  double frame_period_ms = 5.0;
  int fft_size = 0;
  std::vector<double> f0;                      // Hz per frame, 0 = unvoiced
  std::vector<std::vector<double>> spectrum;   // smooth spectral envelope (power) per frame
  std::vector<std::vector<double>> aperiodic;  // aperiodicity per frame
  std::vector<double> energy_db;               // loudness per frame
  std::vector<double> level_fix_db;            // resynthesis level correction per frame
  Audio source;                                // original audio (used for untouched regions)
  size_t frames() const { return f0.size(); }
  double frame_seconds() const { return frame_period_ms / 1000.0; }
};
struct AnalyzeOptions {
  double f0_floor = 50.0;    // lowest pitch to look for (Hz)
  double f0_ceil = 1100.0;   // highest pitch (Hz)
  double frame_period_ms = 5.0;
};
Analysis analyze(const Audio& audio, const AnalyzeOptions& opt = {});

// ---------- notes ----------
struct Note {
  int id = 0;
  int start = 0, end = 0;     // frame range [start, end)
  double pitch = 0;           // "pitch center" as MIDI note number (fractional: 60.3 = C4 +30 cents)
  double drift = 0;           // slow pitch wander (std dev, semitones)
  double vibrato_depth = 0;   // peak-to-peak vibrato (semitones)
  double vibrato_rate = 0;    // Hz
};
std::vector<Note> detect_notes(const Analysis& a);
double hz_to_midi(double hz);
double midi_to_hz(double midi);
std::string note_name(double midi);  // "C#4 +12c"

// Per-frame pitch split of one note: midi(t) = pitch + drift(t) + vibrato(t)
struct PitchParts { std::vector<double> drift, vibrato; };
PitchParts split_pitch(const Analysis& a, const Note& n);

// ---------- edits ----------
struct NoteEdit {
  double pitch_shift = 0;   // semitones added to the note's pitch
  double drift = 1;         // 1 = keep, 0 = straighten, >1 = exaggerate
  double vibrato = 1;       // 1 = keep, 0 = remove, 2 = double
  double formant = 0;       // semitones: + = smaller/brighter voice, - = bigger/darker
  double gain_db = 0;       // volume change
  double time_shift = 0;    // seconds the note moves (+ = later)
  double stretch = 1;       // note length factor
  bool is_identity() const {
    return pitch_shift == 0 && drift == 1 && vibrato == 1 && formant == 0 && gain_db == 0 &&
           time_shift == 0 && stretch == 1;
  }
};
struct Edits {
  std::map<int, NoteEdit> notes;   // by note id
  double transition_ms = 40;       // how smoothly edits fade in/out at note edges
};
Audio render(const Analysis& a, const std::vector<Note>& notes, const Edits& edits);

// Correct every note to the nearest note of a key/scale. amount 0..1 (1 = exactly in tune),
// drift = how much pitch wander to keep (1 = all, 0 = straight).
Edits tune_to_scale(const std::vector<Note>& notes, const std::string& key, const std::string& scale,
                    double amount = 1.0, double drift = 1.0);

}  // namespace tonebox
