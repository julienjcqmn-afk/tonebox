#include "Session.h"
#include "Log.h"

namespace tonebox {

Session::Session() : juce::Thread("Tonebox session") { startThread(juce::Thread::Priority::low); }

Session::~Session() {
  *alive_ = false;
  signalThreadShouldExit(); wake_.signal(); stopThread(30000);
}

void Session::setAudio(Audio audio) {
  { std::lock_guard<std::mutex> l(mutex_); pendingAudio_ = std::move(audio); pendingLoader_ = nullptr; audioWanted_ = true; }
  state_ = State::analysing; wake_.signal();
}

void Session::setAudioLoader(std::function<Audio()> loader) {
  { std::lock_guard<std::mutex> l(mutex_); pendingLoader_ = std::move(loader); audioWanted_ = true; }
  state_ = State::analysing; wake_.signal();
}

std::shared_ptr<const Analysis> Session::analysis() const { std::lock_guard<std::mutex> l(mutex_); return analysis_; }
std::vector<Note> Session::notes() const { std::lock_guard<std::mutex> l(mutex_); return notes_; }
Edits Session::edits() const { std::lock_guard<std::mutex> l(mutex_); return edits_; }

void Session::setEdits(const Edits& e) {
  bool reanalyse = false;
  { std::lock_guard<std::mutex> l(mutex_);
    // Re-analyse only if the result would differ: e.g. "automatic" already chose chords and the
    // user (or a restored project) now says chords: same notes, the edits stay valid.
    const bool same = e.analysis_mode == analysedMode_ || (e.analysis_mode != Mode::automatic && analysis_ && analysis_->mode == e.analysis_mode);
    reanalyse = !same && !audio_.samples.empty();
    edits_ = e;
    if (same) analysedMode_ = e.analysis_mode;
    if (reanalyse) { pendingAudio_ = audio_; pendingLoader_ = nullptr; audioWanted_ = true; } }
  if (reanalyse) state_ = State::analysing;
  renderWanted_ = true; wake_.signal();
}
void Session::setEditsFromJson(const juce::String& json) { setEdits(editsFromJson(json)); }
juce::String Session::editsToJson() const { return tonebox::editsToJson(edits()); }

void Session::notifyChange() {
  std::weak_ptr<bool> alive = alive_;
  juce::MessageManager::callAsync([this, alive] { if (auto a = alive.lock(); a && *a && onChange) onChange(); });
}

void Session::run() {
  while (!threadShouldExit()) {
    wake_.wait(200);
    Audio audio; bool newAudio = false;
    std::function<Audio()> loader;
    { std::lock_guard<std::mutex> l(mutex_);
      if (audioWanted_) { audio = std::move(pendingAudio_); loader = std::move(pendingLoader_); pendingLoader_ = nullptr; audioWanted_ = false; newAudio = true; } }
    if (newAudio && loader) {
      try { audio = loader(); }
      catch (const std::exception& e) { tbLog(juce::String("load failed: ") + e.what()); state_ = State::failed; notifyChange(); continue; }
      catch (...) { tbLog("load failed (unknown)"); state_ = State::failed; notifyChange(); continue; }
    }
    if (newAudio) {
      // play the original right away while the analysis runs
      std::atomic_store(&rendered_, std::shared_ptr<const Audio>(std::make_shared<Audio>(audio)));
      try {
        AnalyzeOptions opt; { std::lock_guard<std::mutex> l(mutex_); opt.mode = edits_.analysis_mode; }
        auto an = std::make_shared<Analysis>(analyze(audio, opt));
        auto ns = detect_notes(*an);
        { std::lock_guard<std::mutex> l(mutex_);
          // other kind of analysis (voice <-> chords): other notes, so the old note edits don't apply
          if (analysis_ && analysis_->mode != an->mode) edits_.notes.clear();
          analysis_ = an; notes_ = std::move(ns); audio_ = audio; analysedMode_ = opt.mode; }
        std::atomic_store(&rendered_, std::shared_ptr<const Audio>(std::make_shared<Audio>(an->source)));
        state_ = State::ready; renderWanted_ = true;
        tbLog("analysis ok: " + juce::String(audio.samples.size()) + " samples @ " + juce::String(audio.sample_rate) + " Hz, "
              + juce::String(audio.channel_count()) + " ch, " + juce::String(int(notes_.size())) + " notes, mode " + mode_name(an->mode)
              + " (polyphony " + juce::String(an->polyphony, 2) + ")");
      } catch (const std::exception& e) { tbLog(juce::String("analysis failed: ") + e.what()); state_ = State::failed; }
      catch (...) { tbLog("analysis failed (unknown)"); state_ = State::failed; }
      notifyChange();
    }
    if (renderWanted_.exchange(false) && state_ == State::ready) {
      rendering_ = true;
      std::shared_ptr<const Analysis> an; std::vector<Note> ns; Edits e;
      { std::lock_guard<std::mutex> l(mutex_); an = analysis_; ns = notes_; e = edits_; }
      try { std::atomic_store(&rendered_, std::shared_ptr<const Audio>(std::make_shared<Audio>(render(*an, ns, e)))); }
      catch (...) {}
      rendering_ = false;
      notifyChange();
    }
  }
}

juce::String editsToJson(const Edits& e) {
  auto* root = new juce::DynamicObject(); juce::Array<juce::var> list;
  root->setProperty("transition_ms", e.transition_ms);
  root->setProperty("mode", juce::String(mode_name(e.analysis_mode)));
  for (auto& [id, n] : e.notes) {
    if (n.is_identity()) continue;
    auto* o = new juce::DynamicObject();
    o->setProperty("id", id); o->setProperty("pitch_shift", n.pitch_shift); o->setProperty("drift", n.drift);
    o->setProperty("vibrato", n.vibrato); o->setProperty("formant", n.formant); o->setProperty("gain_db", n.gain_db);
    o->setProperty("time_shift", n.time_shift); o->setProperty("stretch", n.stretch);
    list.add(juce::var(o));
  }
  root->setProperty("notes", list);
  return juce::JSON::toString(juce::var(root), true);
}

Edits editsFromJson(const juce::String& json) {
  Edits e; auto v = juce::JSON::parse(json);
  if (!v.isObject()) return e;
  e.transition_ms = juce::jlimit(5.0, 500.0, double(v.getProperty("transition_ms", 60.0)));
  e.analysis_mode = mode_from_name(v.getProperty("mode", "automatic").toString().toStdString());
  if (auto* list = v.getProperty("notes", {}).getArray())
    for (auto& n : *list) {
      NoteEdit ne;
      auto num = [&](const char* k, double d) { auto x = n.getProperty(k, d); return x.isDouble() || x.isInt() ? double(x) : d; };
      ne.pitch_shift = num("pitch_shift", 0); ne.drift = num("drift", 1); ne.vibrato = num("vibrato", 1);
      ne.formant = juce::jlimit(-12.0, 12.0, num("formant", 0)); ne.gain_db = juce::jlimit(-60.0, 24.0, num("gain_db", 0));
      ne.time_shift = juce::jlimit(-10.0, 10.0, num("time_shift", 0)); ne.stretch = juce::jlimit(0.1, 10.0, num("stretch", 1));
      ne.pitch_shift = juce::jlimit(-48.0, 48.0, ne.pitch_shift);
      e.notes[int(n.getProperty("id", 0))] = ne;
    }
  return e;
}

}  // namespace tonebox
