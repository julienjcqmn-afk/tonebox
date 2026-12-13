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

void Session::setEdits(const Edits& e, bool idsMatchDetail) {
  bool reanalyse = false;
  { std::lock_guard<std::mutex> l(mutex_);
    // Re-analyse only if the result would differ: e.g. "automatic" already chose chords and the
    // user (or a restored project) now says chords: same notes, the edits stay valid.
    const bool same = e.analysis_mode == analysedMode_ || (e.analysis_mode != Mode::automatic && analysis_ && analysis_->mode == e.analysis_mode);
    reanalyse = !same && !audio_.samples.empty();
    edits_ = e;
    if (same) analysedMode_ = e.analysis_mode;
    if (reanalyse) { pendingAudio_ = audio_; pendingLoader_ = nullptr; audioWanted_ = true; }
    else if (analysis_ && e.detail != detectedDetail_) { redetectWanted_ = true; redetectRemap_ = !idsMatchDetail; redetecting_ = true; } }
  if (reanalyse) state_ = State::analysing;
  renderWanted_ = true; wake_.signal();
}
void Session::setEditsFromJson(const juce::String& json) { setEdits(editsFromJson(json), true); }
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
        AnalyzeOptions opt; Detail detail;
        { std::lock_guard<std::mutex> l(mutex_); opt.mode = edits_.analysis_mode; detail = edits_.detail; }
        auto an = std::make_shared<Analysis>(analyze(audio, opt));
        auto ns = detect_notes(*an, detail);
        { std::lock_guard<std::mutex> l(mutex_);
          detectedDetail_ = detail; redetectWanted_ = edits_.detail != detail; redetectRemap_ = false; redetecting_ = redetectWanted_;
          levelMemory_.clear(); enteredEdits_ = edits_.notes;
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
    // other detail level: find the notes again (no new analysis) and move the edits onto them
    bool redetect = false; Detail detail = Detail::normal; std::shared_ptr<const Analysis> an0;
    { std::lock_guard<std::mutex> l(mutex_);
      if (redetectWanted_ && analysis_ && state_ == State::ready) { redetect = true; detail = edits_.detail; an0 = analysis_; redetectWanted_ = false; } }
    if (redetect) {
      try {
        auto ns = detect_notes(*an0, detail);
        { std::lock_guard<std::mutex> l(mutex_);
          if (analysis_ == an0) {
            if (redetectRemap_) edits_.notes = moveEdits(detail, ns); else levelMemory_.clear();
            notes_ = std::move(ns); detectedDetail_ = detail; redetectRemap_ = true; enteredEdits_ = edits_.notes;
          } }
        tbLog(juce::String("notes found again at level ") + detail_name(detail) + ": " + juce::String(int(notes().size())));
      } catch (...) { tbLog("finding notes again failed"); }
      renderWanted_ = true;
      { std::lock_guard<std::mutex> l(mutex_); redetecting_ = redetectWanted_; }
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

// The edits for the notes of another level. Where the user changed nothing since entering this level,
// the other level gets back exactly the edits it had (if it was shown before); where they changed
// something, those changes are carried over onto the notes in the same place.
std::map<int, NoteEdit> Session::moveEdits(Detail to, const std::vector<Note>& toNotes) {
  auto same = [](const NoteEdit& a, const NoteEdit& b) {
    return a.pitch_shift == b.pitch_shift && a.drift == b.drift && a.vibrato == b.vibrato && a.formant == b.formant &&
           a.gain_db == b.gain_db && a.time_shift == b.time_shift && a.stretch == b.stretch;
  };
  auto get = [](const std::map<int, NoteEdit>& m, int id) { auto it = m.find(id); return it != m.end() ? it->second : NoteEdit{}; };
  std::vector<const Note*> changed;  // current notes whose edit changed since this level was entered
  for (const Note& n : notes_) if (!same(get(edits_.notes, n.id), get(enteredEdits_, n.id))) changed.push_back(&n);
  levelMemory_[detectedDetail_] = {notes_, edits_.notes};
  std::map<int, NoteEdit> carried = carry_edits(notes_, edits_.notes, toNotes), out;
  auto mem = levelMemory_.find(to);
  const bool remembered = mem != levelMemory_.end() && mem->second.notes.size() == toNotes.size();
  for (const Note& n : toNotes) {
    bool touched = false;
    for (const Note* c : changed) if (std::min(n.end, c->end) > std::max(n.start, c->start)) { touched = true; break; }
    if (remembered && !touched) { auto it = mem->second.edits.find(n.id); if (it != mem->second.edits.end()) out[n.id] = it->second; }
    else if (auto it = carried.find(n.id); it != carried.end()) out[n.id] = it->second;
  }
  return out;
}

void Session::previewRange(double t0, double t1) {
  pvActive_.store(false);
  while (pvInUse_.exchange(true)) juce::Thread::yield();  // an audio thread is at most one block in there
  struct Unlock { std::atomic<bool>& f; ~Unlock() { f.store(false); } } unlock{pvInUse_};
  auto audio = rendered();
  if (!audio || audio->samples.empty() || !(t1 > t0)) return;
  const int sr = audio->sample_rate;
  // a little before and after the note, so its start and end are heard; at most 8 s
  const juce::int64 n = juce::int64(audio->samples.size());
  const juce::int64 s0 = std::clamp<juce::int64>(juce::int64((t0 - 0.03) * sr), 0, n);
  const juce::int64 s1 = std::clamp<juce::int64>(juce::int64((std::min(t1, t0 + 8.0) + 0.06) * sr), s0, n);
  const juce::int64 len = s1 - s0;
  if (len <= 0) return;
  pvChannels_ = std::min(2, audio->channel_count()); pvRate_ = sr;
  const juce::int64 fadeIn = std::max<juce::int64>(1, std::min<juce::int64>(sr / 100, len / 4)), fadeOut = std::max<juce::int64>(1, std::min<juce::int64>(sr * 3 / 100, len / 4));
  for (int c = 0; c < pvChannels_; ++c) {
    const auto& x = audio->channel(c);
    pv_[c].resize(size_t(len));
    for (juce::int64 i = 0; i < len; ++i) {
      double g = 1;
      if (i < fadeIn) g = double(i) / fadeIn;
      if (len - 1 - i < fadeOut) g = std::min(g, double(len - 1 - i) / fadeOut);
      pv_[c][size_t(i)] = float(x[size_t(s0 + i)] * g);
    }
  }
  pvLen_.store(len); pvPos_.store(0); pvActive_.store(true);
}

bool Session::mixPreview(juce::AudioBuffer<float>& buf, double sampleRate) const noexcept {
  if (pvInUse_.exchange(true)) return false;  // being refilled, or another audio thread is playing it
  bool added = false;
  if (pvActive_.load() && pvRate_ == int(std::lround(sampleRate))) {
    const juce::int64 len = pvLen_.load(), pos = pvPos_.load();
    const int n = int(std::min<juce::int64>(buf.getNumSamples(), std::max<juce::int64>(0, len - pos)));
    const int outCh = buf.getNumChannels();
    for (int c = 0; c < outCh && n > 0; ++c) {
      // stereo preview -> left/right; mono -> every output; stereo on a mono output -> the mix
      if (outCh == 1 && pvChannels_ == 2) {
        { float* out = buf.getWritePointer(0); for (int i = 0; i < n; ++i) out[i] += 0.5f * (pv_[0][size_t(pos + i)] + pv_[1][size_t(pos + i)]); }
      } else {
        float* out = buf.getWritePointer(c); const float* in = pv_[std::min(c, pvChannels_ - 1)].data() + pos;
        for (int i = 0; i < n; ++i) out[i] += in[i];
      }
    }
    pvPos_.store(pos + n); added = n > 0;
    if (pos + n >= len) pvActive_.store(false);
  }
  pvInUse_.store(false);
  return added;
}

juce::String editsToJson(const Edits& e) {
  auto* root = new juce::DynamicObject(); juce::Array<juce::var> list;
  root->setProperty("transition_ms", e.transition_ms);
  root->setProperty("detail", juce::String(detail_name(e.detail)));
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
  e.detail = detail_from_name(v.getProperty("detail", "normal").toString().toStdString());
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
