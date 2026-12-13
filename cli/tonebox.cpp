// Command-line front end for the Tonebox engine (the plugin will use the same engine).
//   tonebox analyze in.wav [notes.json] [--mode automatic|voice|chords]
//   tonebox render  in.wav edits.json out.wav [--mode ...]
//   tonebox tune    in.wav out.wav --key C --scale major [--amount 1] [--drift 0] [--mode ...]
#include <cstdio>
#include <fstream>
#include <iostream>
#include "../engine/tonebox.h"
#include "../third_party/json.hpp"

using namespace tonebox;
using json = nlohmann::json;

static void print_notes(const Analysis& a, const std::vector<Note>& notes) {
  std::printf("%-4s %8s %8s  %-12s %7s %9s %8s\n", "id", "start", "length", "note", "drift", "vibrato", "rate");
  for (const Note& n : notes)
    std::printf("%-4d %7.3fs %7.3fs  %-12s %6.2fst %8.2fst %6.1fHz\n", n.id, n.start * a.frame_seconds(),
                (n.end - n.start) * a.frame_seconds(), note_name(n.pitch).c_str(), n.drift, n.vibrato_depth, n.vibrato_rate);
}

static json notes_json(const Analysis& a, const std::vector<Note>& notes) {
  json j; j["frame_seconds"] = a.frame_seconds(); j["mode"] = mode_name(a.mode); j["polyphony"] = a.polyphony;
  j["channels"] = a.source.channel_count(); j["notes"] = json::array();
  for (const Note& n : notes)
    j["notes"].push_back({{"id", n.id}, {"start", n.start * a.frame_seconds()}, {"end", n.end * a.frame_seconds()},
                          {"pitch", n.pitch}, {"name", note_name(n.pitch)}, {"drift", n.drift},
                          {"vibrato_depth", n.vibrato_depth}, {"vibrato_rate", n.vibrato_rate}, {"track", n.track}, {"level_db", n.level_db}});
  std::vector<double> curve; for (double f : a.f0) curve.push_back(f > 0 ? hz_to_midi(f) : 0);
  j["pitch_curve"] = curve;
  return j;
}

static Edits edits_from_json(const json& j) {
  Edits e; e.transition_ms = j.value("transition_ms", 60.0);
  for (const json& n : j.at("notes")) {
    NoteEdit ne;
    ne.pitch_shift = n.value("pitch_shift", 0.0); ne.drift = n.value("drift", 1.0); ne.vibrato = n.value("vibrato", 1.0);
    ne.formant = n.value("formant", 0.0); ne.gain_db = n.value("gain_db", 0.0);
    ne.time_shift = n.value("time_shift", 0.0); ne.stretch = n.value("stretch", 1.0);
    e.notes[n.at("id").get<int>()] = ne;
  }
  return e;
}

int main(int argc, char** argv) {
  try {
    std::vector<std::string> a(argv + 1, argv + argc);
    auto opt = [&](const std::string& k, const std::string& d) {
      for (size_t i = 0; i + 1 < a.size(); ++i) if (a[i] == k) return a[i + 1];
      return d;
    };
    AnalyzeOptions ao; ao.mode = mode_from_name(opt("--mode", "automatic"));
    const Detail detail = detail_from_name(opt("--detail", "normal"));
    if (a.size() >= 2 && a[0] == "analyze") {
      Analysis an = analyze(read_wav(a[1]), ao); auto notes = detect_notes(an, detail);
      std::printf("mode: %s (polyphony %.2f), %d channel(s)\n", mode_name(an.mode), an.polyphony, an.source.channel_count());
      print_notes(an, notes);
      if (a.size() >= 3 && a[2].rfind("--", 0) != 0) std::ofstream(a[2]) << notes_json(an, notes).dump(1);
      return 0;
    }
    if (a.size() >= 4 && a[0] == "render") {
      Analysis an = analyze(read_wav(a[1]), ao); auto notes = detect_notes(an, detail);
      json ej; std::ifstream(a[2]) >> ej;
      write_wav(a[3], render(an, notes, edits_from_json(ej)));
      return 0;
    }
    if (a.size() >= 3 && a[0] == "tune") {
      Analysis an = analyze(read_wav(a[1]), ao); auto notes = detect_notes(an, detail);
      Edits e = tune_to_scale(notes, opt("--key", "C"), opt("--scale", "major"), std::stod(opt("--amount", "1")),
                              std::stod(opt("--drift", "0")));
      write_wav(a[2], render(an, notes, e));
      std::printf("tuned %zu of %zu notes\n", e.notes.size(), notes.size());
      return 0;
    }
    std::fprintf(stderr, "usage:\n  tonebox analyze in.wav [notes.json]\n  tonebox render in.wav edits.json out.wav\n"
                         "  tonebox tune in.wav out.wav --key C --scale major [--amount 1] [--drift 0]\n  (all take --mode automatic|voice|chords and --detail simple|normal|all)\n");
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
}
