// Tonebox engine: note-based pitch / timing / formant / volume editing.
// Pipeline: analyze() -> detect_notes() -> (user edits) -> render().
//
// Two modes, picked automatically (or forced):
//  - voice:  one note at a time (vocals, solo instruments). Pitch from the Harvest tracker; edits are
//            rendered by moving the original waveform period by period (PSOLA), so the voice keeps
//            its own sound, breath and character.
//  - chords: several notes at once (piano, guitar, harmonies). Every note is found in the spectrum;
//            an edited note's harmonics are lifted out, shifted and put back (phase-locked spectral
//            shifting). Timing and formant edits are voice-mode only.
// Audio may be stereo: analysis runs on the mono mix, every edit is applied to each channel alike.
#pragma once
#include <map>
#include <string>
#include <vector>

namespace tonebox {

// ---------- audio ----------
struct Audio {
  int sample_rate = 44100;
  std::vector<double> samples;                // mono mix, -1..1 (analysis uses this)
  std::vector<std::vector<double>> channels;  // the channels themselves when there are 2+ (empty = mono)
  double seconds() const { return sample_rate ? double(samples.size()) / sample_rate : 0.0; }
  int channel_count() const { return channels.empty() ? 1 : int(channels.size()); }
  const std::vector<double>& channel(int c) const { return channels.empty() ? samples : channels[size_t(c)]; }
  void set_channels(std::vector<std::vector<double>> chans);  // fills channels (if 2+) and the mono mix
};
Audio read_wav(const std::string& path);                  // PCM 16/24/32 or float32/64, any channel count
void write_wav(const std::string& path, const Audio& a);  // 24-bit PCM, all channels

// ---------- notes ----------
struct Note {
  int id = 0;
  int start = 0, end = 0;     // frame range [start, end)
  double pitch = 0;           // "pitch center" as MIDI note number (fractional: 60.3 = C4 +30 cents)
  double drift = 0;           // slow pitch wander (std dev, semitones)
  double vibrato_depth = 0;   // peak-to-peak vibrato (semitones)
  double vibrato_rate = 0;    // Hz
  std::vector<double> track;  // this note's pitch per frame (MIDI) over [start, end); 0 = no pitch heard
  double level_db = 0;        // how loud the note is (for drawing)
  bool small = false;         // a short or faint bit only shown at the "all" detail level (drawn as a small blob)
};
// ---------- analysis ----------
enum class Mode { automatic, voice, chords };
const char* mode_name(Mode m);
Mode mode_from_name(const std::string& s);

struct Analysis {
  Mode mode = Mode::voice;      // what was used (never automatic)
  int sample_rate = 0;
  double frame_period_ms = 5.0;
  std::vector<double> f0;          // voice mode: Hz per frame, 0 = unvoiced (empty in chords mode)
  std::vector<double> energy_db;   // loudness per frame
  std::vector<double> marks;       // voice mode: analysis pitch marks (sample positions, one per period)
  double polyphony = 0;            // share of sounding time with 2+ notes at once (decides the mode)
  std::vector<Note> chord_notes;   // chords mode: the notes found while deciding the mode
  Audio source;                    // original audio (used for untouched regions)
  size_t frames() const { return energy_db.size(); }
  double frame_seconds() const { return frame_period_ms / 1000.0; }
};
struct AnalyzeOptions {
  Mode mode = Mode::automatic;
  double f0_floor = 50.0;    // lowest pitch to look for (Hz)
  double f0_ceil = 1100.0;   // highest pitch (Hz)
};
Analysis analyze(const Audio& audio, const AnalyzeOptions& opt = {});

// How many notes to show: simple = fewer, longer notes (small wobbles merged); normal = the tuned
// default; all = every note plus the short and faint bits (breaths, slides, fragments) as small blobs.
enum class Detail { simple, normal, all };
const char* detail_name(Detail d);
Detail detail_from_name(const std::string& s);

std::vector<Note> detect_notes(const Analysis& a, Detail d = Detail::normal);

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
  double formant = 0;       // semitones: + = smaller/brighter voice, - = bigger/darker (voice mode)
  double gain_db = 0;       // volume change
  double time_shift = 0;    // seconds the note moves (+ = later; voice mode)
  double stretch = 1;       // note length factor (voice mode)
  bool is_identity() const {
    return pitch_shift == 0 && drift == 1 && vibrato == 1 && formant == 0 && gain_db == 0 &&
           time_shift == 0 && stretch == 1;
  }
};
struct Edits {
  std::map<int, NoteEdit> notes;   // by note id
  double transition_ms = 60;       // how smoothly edits fade in/out at note edges
  Mode analysis_mode = Mode::automatic;  // what the user picked: automatic, voice or chords
  Detail detail = Detail::normal;        // how many notes to show (note ids depend on it)
};
// After the notes were found again (other detail level): the edits of the old notes, moved onto the new
// notes in the same place (most overlap in time, near in pitch). New notes with no counterpart get none.
std::map<int, NoteEdit> carry_edits(const std::vector<Note>& from, const std::map<int, NoteEdit>& edits,
                                    const std::vector<Note>& to);
Audio render(const Analysis& a, const std::vector<Note>& notes, const Edits& edits);

// Correct every note to the nearest note of a key/scale. amount 0..1 (1 = exactly in tune),
// drift = how much pitch wander to keep in the notes that move (1 = all, 0 = straight).
Edits tune_to_scale(const std::vector<Note>& notes, const std::string& key, const std::string& scale,
                    double amount = 1.0, double drift = 1.0);

// ---------- internals shared by the engine files ----------
namespace detail {
// Settings of the voice note finder (tuned on real singing; adjustable for experiments)
struct VoiceParams {
  // defaults tuned on the vocadito set (40 solo singers, 2237 hand-marked notes): vs the first version
  // more sung notes found (86.5% vs 84.7%) with fewer false ones
  int algo = 1;                  // 0 = rules, 1 = optimal piecewise-flat fit (dynamic programming)
  double penalty = 8.0;          // cost of one more note in the fit (semitones^2 x frames)
  double min_piece_s = 0.03;     // shortest piece the fit may make
  double min_note_s = 0.08;      // shorter pieces join their closest neighbour
  double note_gate_db = 20;      // drop notes whose loudest frame is this far below the loud parts nearby
  double note_gate_win_s = 0.3;  // how far "nearby" reaches
  double bridge_s = 0.025;       // unvoiced gaps (consonants) up to this long don't end a phrase
  double attack_db = 6;          // rules mode: a dip+rise this deep starts a new note at the same pitch
  double confirm_s = 0.03, split_st = 0.75;          // rules mode only
  bool glide_rule = false; double glide_st = 1.0, glide_max_s = 0.16;
  double keep_isolated_s = 0.035;  // a lone voiced bit this long is still a note
  double small_s = 0, small_db = 0;  // "all" level: notes shorter than this / this far under the loud parts nearby are marked small
};
extern VoiceParams voice_params;   // the "normal" level
VoiceParams voice_params_for(Detail d);
std::vector<Note> detect_voice_notes(const Analysis& a);
std::vector<Note> detect_voice_notes(const Analysis& a, const VoiceParams& P);
// hold: let sounding notes continue under louder ones (off for the quick "is this chords?" check,
// where a solo voice's overtones would otherwise look like several notes)
std::vector<Note> detect_chord_notes(const Analysis& a, bool hold = true, Detail d = Detail::normal);
void fill_stats(const Analysis& a, Note& n);
Audio render_voice(const Analysis& a, const std::vector<Note>& notes, const Edits& edits);
Audio render_chords(const Analysis& a, const std::vector<Note>& notes, const Edits& edits);
double edge_weight(double f, double s, double e, double ramp);
}  // namespace detail

}  // namespace tonebox
