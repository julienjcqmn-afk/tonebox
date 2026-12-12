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

  std::printf("Saving in the project\n");
  auto mb = saveTakeState(take, start, session.editsToJson());
  Audio back; juce::int64 bstart = 0; juce::String json;
  check(loadTakeState(mb.getData(), int(mb.getSize()), back, bstart, json), "saved state loads", double(mb.getSize()));
  check(bstart == start && back.samples == take.samples && back.sample_rate == take.sample_rate, "audio + position restored exactly");
  check(editsFromJson(json).notes.at(session.notes().at(1).id).pitch_shift == 2, "edits restored");
  check(!loadTakeState(mb.getData(), int(mb.getSize()) / 2, back, bstart, json), "a truncated save is refused, not misread");
  check(!loadTakeState("garbage!", 8, back, bstart, json), "junk state is refused");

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
