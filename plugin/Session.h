// A Session = one audio clip being edited: its analysis, its notes, the user's edits and the
// rendered (edited) audio. Analysis and rendering run on a background thread; the audio thread
// only ever grabs the latest finished render through an atomic shared_ptr (never blocks).
#pragma once
#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include "../engine/tonebox.h"

namespace tonebox {

class Session : private juce::Thread {
 public:
  Session();
  ~Session() override;

  // Start (re)analysing this audio. Safe to call from the message thread.
  void setAudio(Audio audio);
  // Same, but the audio is fetched on the background thread (e.g. reading a track from Logic).
  void setAudioLoader(std::function<Audio()> loader);

  enum class State { empty, analysing, ready, failed };
  State state() const { return state_.load(); }

  // Message thread: copies of the current analysis results (valid when state() == ready).
  std::shared_ptr<const Analysis> analysis() const;
  std::vector<Note> notes() const;

  // Edits: read/modify on the message thread; every change schedules a background re-render.
  Edits edits() const;
  void setEdits(const Edits& e);  // a different analysis_mode re-analyses (and drops note edits)
  void setEditsFromJson(const juce::String& json);  // used when Logic restores a project
  juce::String editsToJson() const;

  // Audio thread: latest rendered audio (nullptr until the first render is done). Lock-free.
  std::shared_ptr<const Audio> rendered() const { return std::atomic_load(&rendered_); }
  bool renderPending() const { return renderWanted_.load() || rendering_.load(); }

  // Called on the message thread whenever analysis or a render finishes.
  std::function<void()> onChange;

 private:
  void run() override;
  void notifyChange();

  mutable std::mutex mutex_;
  Audio pendingAudio_; bool audioWanted_ = false;
  Audio audio_;               // the clip itself, kept for re-analysis when the mode changes
  Mode analysedMode_ = Mode::automatic;  // the mode the user had picked for the current analysis
  std::function<Audio()> pendingLoader_;
  std::shared_ptr<const Analysis> analysis_;
  std::vector<Note> notes_;
  Edits edits_;
  std::shared_ptr<const Audio> rendered_;
  std::atomic<State> state_{State::empty};
  std::atomic<bool> renderWanted_{false}, rendering_{false};
  juce::WaitableEvent wake_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

juce::String editsToJson(const Edits& e);
Edits editsFromJson(const juce::String& json);

}  // namespace tonebox
