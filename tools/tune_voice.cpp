// Experiment tool: analyse WAVs once, then run the voice note finder with several settings.
//   tune_voice OUTDIR settings.txt a.wav b.wav ...   (settings: one line per set: name key=value ...)
#include <cstdio>
#include <fstream>
#include <sstream>
#include <filesystem>
#include "../engine/tonebox.h"
#include "../third_party/json.hpp"
using namespace tonebox;
int main(int argc, char** argv) {
  if (argc < 4) return 2;
  std::vector<std::pair<std::string, detail::VoiceParams>> sets;
  std::ifstream sf(argv[2]); std::string line;
  while (std::getline(sf, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream is(line); std::string name, kv; is >> name; detail::VoiceParams p;
    while (is >> kv) {
      auto eq = kv.find('='); std::string k = kv.substr(0, eq); double v = std::stod(kv.substr(eq + 1));
      if (k == "min") p.min_note_s = v; else if (k == "confirm") p.confirm_s = v; else if (k == "bridge") p.bridge_s = v;
      else if (k == "split") p.split_st = v; else if (k == "glide") p.glide_rule = v != 0; else if (k == "glide_st") p.glide_st = v;
      else if (k == "glide_max") p.glide_max_s = v; else if (k == "iso") p.keep_isolated_s = v; else if (k == "attack") p.attack_db = v;
      else if (k == "algo") p.algo = int(v); else if (k == "pen") p.penalty = v; else if (k == "piece") p.min_piece_s = v; else if (k == "ngate") p.note_gate_db = v; else if (k == "gwin") p.note_gate_win_s = v;
    }
    sets.push_back({name, p});
  }
  for (int i = 3; i < argc; ++i) {
    Analysis a = analyze(read_wav(argv[i]), {Mode::voice});
    std::string base = std::filesystem::path(argv[i]).stem().string();
    for (auto& [name, p] : sets) {
      detail::voice_params = p; auto notes = detect_notes(a);
      nlohmann::json j; j["notes"] = nlohmann::json::array();
      for (auto& n : notes) j["notes"].push_back({{"start", n.start * a.frame_seconds()}, {"end", n.end * a.frame_seconds()}, {"pitch", n.pitch}});
      std::filesystem::create_directories(std::string(argv[1]) + "/" + name);
      std::ofstream(std::string(argv[1]) + "/" + name + "/" + base + ".json") << j.dump();
    }
    { nlohmann::json c; c["fsec"] = a.frame_seconds(); std::vector<double> m; for (double f : a.f0) m.push_back(f > 0 ? hz_to_midi(f) : 0);
      c["curve"] = m; std::ofstream(std::string(argv[1]) + "/" + base + ".curve.json") << c.dump(); }
    std::fprintf(stderr, ".");
  }
  return 0;
}
