// Tests record-first mode by simulating a host: record a take while the "song" plays, edit it,
// play it back at the right song position, save/restore it.   capture_test voice.wav
#include <juce_events/juce_events.h>
#include "../plugin/Capture.h"

using namespace tonebox;
static int failures = 0;
static void check(bool ok, const char* what, double got = 0) {
  std::printf("  %s %-58s %g\n", ok ? "PASS" : "FAIL", what, got);
  if (!ok) ++failures;
}

// Runs the song from `from` for `seconds` in host-sized blocks; input = `in(songSample)`; returns output per song sample.
template <class In>
static std::vector<float> play(Capture& cap, Session& s, double sr, juce::int64 from, double seconds, bool playing, In in) {
  const int block = 512; const juce::int64 total = juce::int64(seconds * sr);
  std::vector<float> out; out.reserve(size_t(total));
  juce::AudioBuffer<float> buf(2, block);
  for (juce::int64 t = 0; t < total; t += block) {
    const int n = int(std::min<juce::int64>(block, total - t));
    buf.setSize(2, n, false, false, true);
    for (int i = 0; i < n; ++i) { float v = in(from + t + i); buf.setSample(0, i, v); buf.setSample(1, i, v); }
    cap.process(buf, playing, from + t, sr, s);
    for (int i = 0; i < n; ++i) out.push_back(buf.getSample(0, i));
  }
  return out;
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  juce::MessageManager::getInstance();
  const Audio voice = read_wav(argv[1]);
  const double sr = voice.sample_rate;
  const juce::int64 songStart = juce::int64(2.0 * sr);  // the vocal starts 2 s into the song
  auto voiceAt = [&](juce::int64 song) { auto p = song - songStart; return p >= 0 && p < juce::int64(voice.samples.size()) ? float(voice.samples[size_t(p)]) : 0.0f; };

  Session session; Capture cap;
  std::printf("Recording\n");
  play(cap, session, sr, 0, 1.0, false, voiceAt);  // stopped: armed later, nothing happens
  cap.arm(sr, 60);
  check(cap.mode() == Capture::Mode::armed, "armed until the song plays");
  // user starts the song at 2.0 s; plays the vocal + 0.5 s; then stops the song
  const double dur = double(voice.samples.size()) / sr + 0.5;
  auto monitor = play(cap, session, sr, songStart, dur, true, voiceAt);
  check(cap.mode() == Capture::Mode::recording, "recording while the song plays");
  check(monitor[1000] == voiceAt(songStart + 1000), "you hear your input while recording");
  play(cap, session, sr, songStart + juce::int64(dur * sr), 0.05, false, voiceAt);
  check(cap.mode() == Capture::Mode::done, "stopping the song ends the take");
  Audio take; juce::int64 start = -1;
  check(cap.takeFinished(take, start), "take handed over");
  check(start == songStart, "take starts where the song was started (samples)", double(start));
  double maxErr = 0;
  for (size_t i = 0; i < voice.samples.size(); ++i) maxErr = std::max(maxErr, std::abs(take.samples[i] - float(voice.samples[i])));
  check(maxErr < 1e-6 && take.samples.size() >= voice.samples.size(), "take equals the recorded vocal", maxErr);
  check(!cap.takeFinished(take, start), "take is handed over only once");

  std::printf("Editing + playback\n");
  cap.setPlayback(start);
  session.setAudio(take);
  for (int i = 0; i < 1200 && session.state() != Session::State::ready; ++i) juce::Thread::sleep(50);
  check(session.state() == Session::State::ready, "analysis finished", double(session.notes().size()));
  auto e = session.edits(); e.notes[session.notes().at(1).id].pitch_shift = 2; session.setEdits(e);
  juce::Thread::sleep(100);
  for (int i = 0; i < 1200 && session.renderPending(); ++i) juce::Thread::sleep(50);
  auto rendered = session.rendered();
  double diff = 0; for (size_t i = 0; i < voice.samples.size(); ++i) diff = std::max(diff, std::abs(rendered->samples[i] - voice.samples[i]));
  check(diff > 0.01, "the edit changed the rendered take", diff);

  const float other = 0.25f;  // what the track plays outside the take
  auto out = play(cap, session, sr, 0, 2.0 + dur + 1.0, true, [&](juce::int64) { return other; });
  double errIn = 0, errOut = 0;
  for (size_t t = 0; t < out.size(); ++t) {
    const juce::int64 p = juce::int64(t) - songStart;
    if (p >= 0 && p < juce::int64(rendered->samples.size())) errIn = std::max(errIn, double(std::abs(out[t] - float(rendered->samples[size_t(p)]))));
    else errOut = std::max(errOut, double(std::abs(out[t] - other)));
  }
  check(errIn < 1e-6, "inside the take: edited vocal, sample-exact in the song", errIn);
  check(errOut < 1e-6, "outside the take: the track passes through", errOut);
  auto stopped = play(cap, session, sr, songStart, 0.2, false, [&](juce::int64) { return other; });
  check(stopped[100] == other, "song stopped: input passes through");
  auto mid = play(cap, session, sr, songStart + juce::int64(1.234 * sr), 0.1, true, [&](juce::int64) { return other; });
  check(mid[7] == float(rendered->samples[size_t(1.234 * sr) + 7]), "starting playback mid-take lands on the right sample");

  std::printf("Note preview (click a note)\n");
  {
    const Note n1 = session.notes().at(1);
    const double fsec = session.analysis()->frame_seconds(), t0 = n1.start * fsec, t1 = n1.end * fsec;
    session.previewRange(t0, t1);
    auto pv = play(cap, session, sr, 0, (t1 - t0) + 0.5, false, [&](juce::int64) { return other; });
    const size_t pre = size_t(0.03 * sr), mid = pre + size_t((t1 - t0) / 2 * sr);
    const double want = other + rendered->samples[size_t((t0 - 0.03) * sr) + mid];
    check(std::abs(pv[mid] - want) < 1e-5, "stopped: the clicked note plays (edited) on top of the input", pv[mid] - other);
    size_t last = 0; for (size_t i = 0; i < pv.size(); ++i) if (std::abs(pv[i] - other) > 1e-6) last = i;
    check(std::abs(double(last) / sr - ((t1 - t0) + 0.09)) < 0.02, "and stops after the note (s)", double(last) / sr);
    check(pv.back() == other, "then only the input again");
    session.previewRange(t0, t1);
    auto during = play(cap, session, sr, songStart, 0.1, true, [&](juce::int64) { return other; });
    auto after = play(cap, session, sr, 0, 0.1, false, [&](juce::int64) { return other; });
    bool quiet = true; for (float v : after) quiet &= v == other;
    check(quiet, "starting the song cuts a preview off");
    session.previewRange(t0, t0);  // empty: nothing
    auto none = play(cap, session, sr, 0, 0.05, false, [&](juce::int64) { return other; });
    quiet = true; for (float v : none) quiet &= v == other;
    check(quiet, "an empty range plays nothing");
  }

  std::printf("Detail levels\n");
  {
    const auto before = session.notes(); const Note small1 = before.at(1);
    // follow the longest note through the levels (a short one may be merged into its neighbour at Simple)
    Note n1 = before.at(0); for (auto& n : before) if (n.end - n.start > n1.end - n1.start) n1 = n;
    { auto e2 = session.edits(); e2.notes[n1.id].pitch_shift = 2; session.setEdits(e2); }
    for (const char* lvl : {"all", "simple", "normal"}) {
      auto d = session.edits(); d.detail = detail_from_name(lvl); session.setEdits(d);
      for (int i = 0; i < 1200 && session.findingNotes(); ++i) juce::Thread::sleep(20);
      for (int i = 0; i < 1200 && session.renderPending(); ++i) juce::Thread::sleep(20);
      const auto ns = session.notes(); const auto ed = session.edits();
      const Note* same = nullptr; int ov = 0;
      for (auto& n : ns) { int o = std::min(n.end, n1.end) - std::max(n.start, n1.start); if (o > ov) { ov = o; same = &n; } }
      char what[96]; std::snprintf(what, sizeof what, "%s: %d notes, the edit moved along to the same note", lvl, int(ns.size()));
      check(same && ed.notes.count(same->id) && ed.notes.at(same->id).pitch_shift == 2, what, double(ns.size()));
    }
    check(session.notes().size() == before.size(), "back at More: the same notes as before", double(session.notes().size()));
    check(session.edits().notes.count(small1.id) && session.edits().notes.at(small1.id).pitch_shift == 2,
          "back at More: the short note's edit is back too", 0);
    auto d = session.edits(); d.detail = Detail::all; session.setEdits(d);
    for (int i = 0; i < 1200 && session.findingNotes(); ++i) juce::Thread::sleep(20);
    const juce::String saved = session.editsToJson();
    check(saved.contains("\"detail\": \"all\""), "the level is saved with the project");
    // reopening: the saved note ids belong to "all", so they are used as they are
    Session s2; s2.setEditsFromJson(saved); s2.setAudio(take);
    for (int i = 0; i < 1200 && (s2.state() != Session::State::ready || s2.findingNotes()); ++i) juce::Thread::sleep(50);
    check(s2.edits().detail == Detail::all && s2.notes().size() == session.notes().size(), "a reopened project finds the notes at its level", double(s2.notes().size()));
    check(s2.edits().notes.size() == session.edits().notes.size() && s2.edits().notes.begin()->first == session.edits().notes.begin()->first,
          "and its edits stay on the same notes");
    d = session.edits(); d.detail = Detail::normal; session.setEdits(d);
    for (int i = 0; i < 1200 && session.findingNotes(); ++i) juce::Thread::sleep(20);
    for (int i = 0; i < 1200 && session.renderPending(); ++i) juce::Thread::sleep(20);
  }

  std::printf("Saving in the project\n");
  auto mb = saveTakeState(take, start, session.editsToJson());
  Audio back; juce::int64 bstart = 0; juce::String json;
  check(loadTakeState(mb.getData(), int(mb.getSize()), back, bstart, json), "saved state loads", double(mb.getSize()));
  check(bstart == start && back.samples == take.samples && back.sample_rate == take.sample_rate, "audio + position restored exactly");
  check(editsFromJson(json).notes.at(session.notes().at(1).id).pitch_shift == 2, "edits restored");
  check(!loadTakeState(mb.getData(), int(mb.getSize()) / 2, back, bstart, json), "a truncated save is refused, not misread");
  check(!loadTakeState("garbage!", 8, back, bstart, json), "junk state is refused");
  {  // damaged data claiming a 1-hour stereo take: refused without trying to hold it all
    juce::MemoryBlock bad;
    { juce::MemoryOutputStream raw(bad, false); raw.writeInt(0x31584254); raw.writeInt(2);
      juce::GZIPCompressorOutputStream z(raw, 6);
      z.writeInt64(0); z.writeInt(192000); z.writeInt64(juce::int64(192000) * 3599); z.writeInt(2);
      for (int i = 0; i < 1000; ++i) z.writeFloat(0.1f);
      z.flush(); }
    Audio keep = back; juce::int64 ks = bstart; juce::String kj = json;
    check(!loadTakeState(bad.getData(), int(bad.getSize()), back, bstart, json), "a save claiming far more audio than it holds is refused");
    check(back.samples == keep.samples && bstart == ks && json == kj, "a refused save leaves what was loaded before alone");
  }

  {  // a project saved by Tonebox before stereo (format 1: mono) still opens
    juce::MemoryBlock old;
    { juce::MemoryOutputStream raw(old, false); raw.writeInt(0x31584254); raw.writeInt(1);
      juce::GZIPCompressorOutputStream z(raw, 6);
      z.writeInt64(start); z.writeInt(take.sample_rate); z.writeInt64(juce::int64(take.samples.size()));
      for (double v : take.samples) z.writeFloat(float(v));
      z.writeString(session.editsToJson()); z.writeInt(0x21444E45); z.flush(); }
    Audio o; juce::int64 os = 0; juce::String oj;
    check(loadTakeState(old.getData(), int(old.getSize()), o, os, oj) && o.samples == take.samples && o.channel_count() == 1,
          "a take saved by the older (mono) version still opens");
  }

  std::printf("Stereo\n");
  {
    // left = the vocal, right = the vocal quieter and a little later: a real stereo recording
    auto L = [&](juce::int64 t) { return voiceAt(t); };
    auto R = [&](juce::int64 t) { return 0.5f * voiceAt(t - 30); };
    Capture sc; Session ss;
    auto playLR = [&](juce::int64 from, double seconds, bool playing, auto inL, auto inR, std::vector<float>* outL, std::vector<float>* outR) {
      const int block = 512; const juce::int64 total = juce::int64(seconds * sr);
      juce::AudioBuffer<float> buf(2, block);
      for (juce::int64 t = 0; t < total; t += block) {
        const int n = int(std::min<juce::int64>(block, total - t));
        buf.setSize(2, n, false, false, true);
        for (int i = 0; i < n; ++i) { buf.setSample(0, i, inL(from + t + i)); buf.setSample(1, i, inR(from + t + i)); }
        sc.process(buf, playing, from + t, sr, ss);
        for (int i = 0; i < n; ++i) { if (outL) outL->push_back(buf.getSample(0, i)); if (outR) outR->push_back(buf.getSample(1, i)); }
      }
    };
    sc.arm(sr, 60, 2);
    playLR(songStart, dur, true, L, R, nullptr, nullptr);
    sc.stop();
    Audio st; juce::int64 sst = 0;
    check(sc.takeFinished(st, sst) && st.channel_count() == 2, "a stereo input gives a stereo take", st.channel_count());
    double eL = 0, eR = 0;
    for (size_t i = 0; i < voice.samples.size(); ++i) {
      eL = std::max(eL, std::abs(st.channel(0)[i] - double(L(songStart + juce::int64(i)))));
      eR = std::max(eR, std::abs(st.channel(1)[i] - double(R(songStart + juce::int64(i)))));
    }
    check(eL < 1e-6 && eR < 1e-6, "left and right recorded separately", std::max(eL, eR));
    sc.setPlayback(sst); ss.setAudio(st);
    for (int i = 0; i < 1200 && ss.state() != Session::State::ready; ++i) juce::Thread::sleep(50);
    auto se = ss.edits(); se.notes[ss.notes().at(1).id].pitch_shift = 2; ss.setEdits(se);
    juce::Thread::sleep(100);
    for (int i = 0; i < 1200 && ss.renderPending(); ++i) juce::Thread::sleep(50);
    auto r = ss.rendered();
    check(r && r->channel_count() == 2, "the edited take is still stereo", r ? r->channel_count() : 0);
    std::vector<float> oL, oR;
    playLR(songStart, dur - 0.5, true, [](juce::int64) { return 0.0f; }, [](juce::int64) { return 0.0f; }, &oL, &oR);
    double pL = 0, pR = 0;
    for (size_t i = 0; i < oL.size(); ++i) {
      pL = std::max(pL, std::abs(double(oL[i]) - r->channel(0)[i]));
      pR = std::max(pR, std::abs(double(oR[i]) - r->channel(1)[i]));
    }
    check(pL < 1e-6 && pR < 1e-6, "playback: left plays left, right plays right", std::max(pL, pR));
    double sumL = 0, sumR = 0; for (size_t i = 0; i < oL.size(); ++i) { sumL += oL[i] * oL[i]; sumR += oR[i] * oR[i]; }
    check(std::abs(10 * std::log10(sumR / sumL) + 6.02) < 0.5, "balance kept (right 6 dB quieter)", 10 * std::log10(sumR / sumL));
    auto smb = saveTakeState(st, sst, ss.editsToJson());
    Audio sb; juce::int64 sbs = 0; juce::String sj;
    check(loadTakeState(smb.getData(), int(smb.getSize()), sb, sbs, sj) && sb.channel_count() == 2 && sb.channel(1).size() == st.channel(1).size(),
          "stereo take saved and restored with both sides");
    double rr = 0; for (size_t i = 0; i < st.channel(1).size(); ++i) rr = std::max(rr, std::abs(sb.channel(1)[i] - st.channel(1)[i]));
    check(rr < 1e-6, "restored right side identical", rr);
    // a mono track: both sides equal -> stored as mono
    sc.arm(sr, 60, 2);
    playLR(songStart, 0.6, true, L, L, nullptr, nullptr); sc.stop();
    Audio mt; juce::int64 ms = 0;
    check(sc.takeFinished(mt, ms) && mt.channel_count() == 1, "same signal on both sides is kept as mono", mt.channel_count());
  }

  std::printf("Cancel / re-record\n");
  cap.arm(sr, 60); cap.stop();
  check(cap.mode() == Capture::Mode::idle, "Cancel before playing records nothing");
  cap.arm(sr, 60);
  play(cap, session, sr, songStart, 0.5, true, voiceAt);
  cap.stop();  // the Stop button while the song still plays
  Audio t2; juce::int64 s2 = 0;
  check(cap.takeFinished(t2, s2) && std::abs(double(t2.samples.size()) / sr - 0.5) < 0.02, "Stop button ends the take", double(t2.samples.size()) / sr);

  std::printf("\n%s (%d failure%s)\n", failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED", failures, failures == 1 ? "" : "s");
  juce::MessageManager::deleteInstance();
  return failures ? 1 : 0;
}
