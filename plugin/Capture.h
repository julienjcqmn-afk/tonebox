#pragma once
// "Record first" mode for hosts without ARA (Ableton Live, or Logic as a normal effect).
// Record: the plugin captures its input while the song plays, keyed to the song position.
// Afterwards it plays the edited take back at the same song position (outside the take it passes audio through).
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>
#include <juce_audio_basics/juce_audio_basics.h>
#include "Session.h"

namespace tonebox {

class Capture {
 public:
  enum class Mode { idle, armed, recording, done };

  // ---- message thread ----
  // Prepare a buffer for up to maxSeconds of 1 or 2 channels; recording starts at the next block where
  // the song is playing.
  void arm(double sampleRate, double maxSeconds, int channels = 2);
  // Stop recording now (or cancel if nothing was recorded yet).
  void stop();
  // If a take has finished, hand it over (once). Returns true with the audio and its song start position.
  bool takeFinished(Audio& out, juce::int64& startSample);
  Mode mode() const { return mode_.load(); }
  double recordedSeconds() const { return sr_ > 0 ? double(written_.load()) / sr_ : 0; }

  // Where the take starts in the song (samples) and which session plays it back.
  void setPlayback(juce::int64 startSample) { playStart_.store(startSample); }
  juce::int64 playbackStart() const { return playStart_.load(); }

  // ---- audio thread ----
  // In-place: records the input while recording; otherwise replaces the input with the session's
  // rendered take wherever the song position is inside the take.
  void process(juce::AudioBuffer<float>& buffer, bool playing, juce::int64 songSample, double sampleRate, const Session& session) noexcept;

 private:
  std::vector<std::vector<float>> buf_;  // one per recorded channel
  double sr_ = 0;
  std::atomic<Mode> mode_{Mode::idle};
  std::atomic<bool> inProcess_{false};
  std::atomic<juce::int64> recStart_{0}, written_{0}, playStart_{0};
};

// Saving the take + edits inside the host project (plugin state).
juce::MemoryBlock saveTakeState(const Audio& take, juce::int64 startSample, const juce::String& editsJson);
bool loadTakeState(const void* data, int size, Audio& take, juce::int64& startSample, juce::String& editsJson);

}  // namespace tonebox
