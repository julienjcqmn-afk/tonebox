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
#include <juce_audio_basics/juce_audio_basics.h>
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
  // A different analysis_mode re-analyses (and drops note edits). A different detail level finds the
  // notes again and moves the edits onto the new notes, unless idsMatchDetail says the note ids in e
  // already belong to e.detail (a restored project).
  void setEdits(const Edits& e, bool idsMatchDetail = false);
  void setEditsFromJson(const juce::String& json);  // used when Logic restores a project
  juce::String editsToJson() const;

  // Audio thread: latest rendered audio (nullptr until the first render is done). Lock-free.
  std::shared_ptr<const Audio> rendered() const { return std::atomic_load(&rendered_); }
  bool renderPending() const { return renderWanted_.load() || rendering_.load(); }
  bool findingNotes() const { return redetecting_.load(); }

  // Note preview: play one stretch of the current render (seconds in the clip), e.g. the note just
  // clicked, even while the song is stopped. Message thread.
  void previewRange(double startSeconds, double endSeconds);
  void stopPreview() const { pvActive_.store(false); }  // any thread
  // Audio thread: add the preview to buf (if one is playing at this sample rate) and move it on. Never
  // blocks or allocates. Returns true if it added something.
  bool mixPreview(juce::AudioBuffer<float>& buf, double sampleRate) const noexcept;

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
  std::atomic<bool> renderWanted_{false}, rendering_{false}, redetecting_{false};
  Detail detectedDetail_ = Detail::normal;  // the level notes_ were found at
  bool redetectWanted_ = false, redetectRemap_ = true;
  // Per level, the notes and edits it had when it was left, so going back and forth between levels
  // loses nothing; enteredEdits_ = the edits right when the current level was entered (to see what
  // the user changed since). Cleared by a new analysis.
  struct LevelMemory { std::vector<Note> notes; std::map<int, NoteEdit> edits; };
  std::map<Detail, LevelMemory> levelMemory_;
  std::map<int, NoteEdit> enteredEdits_;
  std::map<int, NoteEdit> moveEdits(Detail to, const std::vector<Note>& toNotes);  // mutex held
  // preview: pvInUse_ is a try-lock. The writer (message thread) switches the preview off, then takes
  // the lock (waiting at most one audio block) before it touches the buffers; an audio thread that
  // finds it taken simply skips the preview for that block
  std::vector<float> pv_[2]; int pvChannels_ = 1, pvRate_ = 0;
  mutable std::atomic<juce::int64> pvPos_{0};
  std::atomic<juce::int64> pvLen_{0};
  mutable std::atomic<bool> pvActive_{false}, pvInUse_{false};
  juce::WaitableEvent wake_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

juce::String editsToJson(const Edits& e);
Edits editsFromJson(const juce::String& json);

}  // namespace tonebox
