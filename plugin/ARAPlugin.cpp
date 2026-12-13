// Tonebox as an ARA plugin (Logic Pro: AU with ARA; also VST3+ARA hosts).
// Each ARA audio modification (= one clip's editable version) owns a Session. The playback renderer
// plays the Session's latest render; the editor shows the clip selected in the host.
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "Editor.h"
#include "Session.h"
#include "Log.h"
#include "Capture.h"

using namespace juce;

namespace tonebox {

// ---------- model ----------
class ToneboxModification final : public ARAAudioModification, private ARAAudioSource::Listener {
 public:
  ToneboxModification(ARAAudioSource* source, ARA::ARAAudioModificationHostRef ref, const ARAAudioModification* clone)
      : ARAAudioModification(source, ref, clone) {
    if (clone) session.setEdits(static_cast<const ToneboxModification*>(clone)->session.edits());
    source->addListener(this);
    tbLog("modification created for '" + String(source->getName() ? source->getName() : "?") + "': " + String(source->getSampleCount())
          + " samples, " + String(source->getChannelCount()) + " ch, " + String(source->getSampleRate()) + " Hz, access "
          + (source->isSampleAccessEnabled() ? "on" : "off"));
    if (source->isSampleAccessEnabled()) loadAudio();
  }
  ~ToneboxModification() override { getAudioSource()->removeListener(this); }

  Session session;

 private:
  void didEnableAudioSourceSamplesAccess(ARAAudioSource*, bool enable) override {
    tbLog(String("sample access ") + (enable ? "enabled" : "disabled"));
    if (enable && session.state() != Session::State::ready && session.state() != Session::State::analysing) loadAudio();
  }

  void loadAudio() {
    auto* src = getAudioSource();
    // The host reader is created here on the message thread (safest for all hosts) and deleted there too.
    std::shared_ptr<ARAAudioSourceReader> reader(new ARAAudioSourceReader(src),
        [](ARAAudioSourceReader* r) { MessageManager::callAsync([r] { delete r; }); });
    session.setAudioLoader([src, reader] {
      // read the whole clip (non-realtime background thread), every channel
      const auto len = int(src->getSampleCount()); const int ch = int(src->getChannelCount());
      if (ch < 1 || len < 1) throw std::runtime_error("empty audio source");
      AudioBuffer<float> buf(ch, len);
      // hosts may briefly withhold samples (e.g. while still setting up): retry for up to ~10 s
      bool ok = false;
      for (int attempt = 0; attempt < 40 && !ok; ++attempt) {
        if (attempt) Thread::sleep(250);
        ok = reader->isValid() && reader->read(&buf, 0, len, 0, true, true);
        if (!ok && (attempt == 0 || attempt % 8 == 7)) tbLog("read attempt " + String(attempt + 1) + " failed (reader valid: " + (reader->isValid() ? "yes" : "no") + ")");
      }
      if (!ok) throw std::runtime_error("could not read audio from the host");
      Audio a; a.sample_rate = int(std::lround(src->getSampleRate()));
      std::vector<std::vector<double>> chans(static_cast<size_t>(ch), std::vector<double>(size_t(len)));
      for (int c = 0; c < ch; ++c) { const float* p = buf.getReadPointer(c); for (int i = 0; i < len; ++i) chans[size_t(c)][size_t(i)] = p[i]; }
      a.set_channels(std::move(chans));
      tbLog("read ok: " + String(len) + " samples");
      return a;
    });
  }
};

// ---------- playback ----------
class ToneboxPlaybackRenderer final : public ARAPlaybackRenderer {
 public:
  using ARAPlaybackRenderer::ARAPlaybackRenderer;
  void prepareToPlay(double sr, int, int ch, AudioProcessor::ProcessingPrecision, AlwaysNonRealtime) override {
    sampleRate = sr; numChannels = ch;
  }
  bool processBlock(AudioBuffer<float>& buffer, AudioProcessor::Realtime, const AudioPlayHead::PositionInfo& pos) noexcept override {
    buffer.clear();
    if (!pos.getIsPlaying()) {
      // stopped: only a note preview sounds (each clip's once, even if several regions show it)
      const ToneboxModification* seen[64]; int nSeen = 0;
      for (auto* region : getPlaybackRegions()) {
        auto* mod = region->getAudioModification<ToneboxModification>();
        if (std::find(seen, seen + nSeen, mod) != seen + nSeen) continue;
        if (nSeen < 64) seen[nSeen++] = mod;
        mod->session.mixPreview(buffer, sampleRate);
      }
      return true;
    }
    for (auto* region : getPlaybackRegions()) region->getAudioModification<ToneboxModification>()->session.stopPreview();
    const auto n = buffer.getNumSamples();
    const auto block = Range<int64>::withStartAndLength(pos.getTimeInSamples().orFallback(0), n);
    bool ok = true;
    for (auto* region : getPlaybackRegions()) {
      auto* mod = region->getAudioModification<ToneboxModification>();
      auto audio = mod->session.rendered();  // lock-free snapshot of the latest render
      if (!audio) continue;
      if (audio->sample_rate != int(std::lround(sampleRate))) { ok = false; continue; }  // TODO: resample
      const auto play = region->getSampleRange(sampleRate, ARAPlaybackRegion::IncludeHeadAndTail::no);
      auto range = block.getIntersectionWith(play);
      if (range.isEmpty()) continue;
      const int64 offset = region->getStartInAudioModificationSamples() - play.getStart();
      // stereo clip -> left/right as they are; mono clip -> the same on every output; stereo clip on a
      // mono output -> the mix
      const int srcCh = audio->channel_count(), outCh = buffer.getNumChannels();
      const int64 n = int64(audio->samples.size());
      for (int c = 0; c < outCh; ++c) {
        const auto& x = outCh == 1 ? audio->samples : audio->channel(std::min(c, srcCh - 1));
        for (int64 s = range.getStart(); s < range.getEnd(); ++s) {
          const int64 src = s + offset;
          if (src >= 0 && src < n) buffer.addSample(c, int(s - block.getStart()), float(x[size_t(src)]));
        }
      }
    }
    return ok;
  }
  using ARAPlaybackRenderer::processBlock;

 private:
  double sampleRate = 44100; int numChannels = 2;
};

// ---------- document controller (also stores edits in the host project) ----------
class ToneboxDocumentController final : public ARADocumentControllerSpecialisation {
 public:
  ToneboxDocumentController(const ARA::PlugIn::PlugInEntry* entry, const ARA::ARADocumentControllerHostInstance* host)
      : ARADocumentControllerSpecialisation(entry, host) { tbLog("ARA document created"); }

 protected:
  ARAAudioModification* doCreateAudioModification(ARAAudioSource* s, ARA::ARAAudioModificationHostRef ref,
                                                  const ARAAudioModification* clone) noexcept override {
    return new ToneboxModification(s, ref, clone);
  }
  ARAPlaybackRenderer* doCreatePlaybackRenderer() noexcept override { return new ToneboxPlaybackRenderer(getDocumentController()); }

  bool doStoreObjectsToStream(ARAOutputStream& out, const ARAStoreObjectsFilter* filter) noexcept override {
    const auto& mods = filter->getAudioModificationsToStore<ToneboxModification>();
    if (!out.writeInt(1) || !out.writeInt64(int64(mods.size()))) return false;  // format version 1
    for (auto* m : mods)
      if (!out.writeString(m->getPersistentID()) || !out.writeString(m->session.editsToJson())) return false;
    return true;
  }
  bool doRestoreObjectsFromStream(ARAInputStream& in, const ARARestoreObjectsFilter* filter) noexcept override {
    if (in.readInt() != 1) return false;
    const auto count = in.readInt64();
    for (int64 i = 0; i < count && !in.failed(); ++i) {
      const String id = in.readString(), json = in.readString();
      if (auto* m = filter->getAudioModificationToRestoreStateWithID<ToneboxModification>(id.getCharPointer()))
        m->session.setEditsFromJson(json);
    }
    return !in.failed();
  }
};

// ---------- processor + editor ----------
class ToneboxProcessor final : public AudioProcessor, public AudioProcessorARAExtension, private Timer {
 public:
  ToneboxProcessor()
      : AudioProcessor(BusesProperties().withInput("Input", AudioChannelSet::stereo(), true)
                                        .withOutput("Output", AudioChannelSet::stereo(), true)) {
    tbLog("plugin instance created (Tonebox build " __DATE__ " " __TIME__ ")");
    startTimerHz(10);  // collects finished takes (record-first mode)
  }
  ~ToneboxProcessor() override { stopTimer(); }
  const String getName() const override { return "Tonebox"; }
  void prepareToPlay(double sr, int block) override {
    tbLog(String("prepareToPlay ") + String(sr) + " Hz, host: " + PluginHostType().getHostDescription() + ", format: "
          + getWrapperTypeDescription(wrapperType) + ", ARA bound: " + (isBoundToARA() ? "yes" : "no")
          + ", playback role: " + (isPlaybackRenderer() ? "yes" : "no") + ", editor role: " + (isEditorView() ? "yes" : "no"));
    sampleRate.store(sr);
    prepareToPlayForARA(sr, block, getMainBusNumOutputChannels(), getProcessingPrecision());
  }
  void releaseResources() override { releaseResourcesForARA(); }
  bool isBusesLayoutSupported(const BusesLayout& l) const override {
    auto o = l.getMainOutputChannelSet(); return (o == AudioChannelSet::mono() || o == AudioChannelSet::stereo()) && l.getMainInputChannelSet() == o;
  }
  void processBlock(AudioBuffer<float>& buffer, MidiBuffer& midi) override {
    ScopedNoDenormals nd;
    bool isPlaying = false; int64 songSample = 0;
    if (auto* ph = getPlayHead()) if (auto p = ph->getPosition()) {
      songSeconds.store(p->getTimeInSeconds().orFallback(-1)); isPlaying = p->getIsPlaying(); playing.store(isPlaying);
      songSample = p->getTimeInSamples().orFallback(0);
      // tempo + bar position, for the bar grid in record-first mode (ARA mode reads Logic's tempo map)
      const auto bpm = p->getBpm(); const auto ts = p->getTimeSignature(); const auto ppq = p->getPpqPosition();
      const auto sec = p->getTimeInSeconds(); const auto barPpq = p->getPpqPositionOfLastBarStart();
      if (bpm && ts && ppq && sec) {
        hostBpm.store(*bpm); hostNum.store(ts->numerator); hostDen.store(ts->denominator);
        hostPpq.store(*ppq); hostSec.store(*sec); hostBarPpq.store(barPpq ? *barPpq : 0.0);
        hostTempoKnown.store(true);
      }
    }
    if (isBoundToARA()) {
      if (!processBlockForARA(buffer, isRealtime(), getPlayHead())) processBlockBypassed(buffer, midi);
      return;
    }
    for (int c = getTotalNumInputChannels(); c < buffer.getNumChannels(); ++c) buffer.clear(c, 0, buffer.getNumSamples());
    capture.process(buffer, isPlaying, songSample, sampleRate.load(), session);  // record-first mode
  }
  using AudioProcessor::processBlock;
  double getTailLengthSeconds() const override {
    double t = 0; getTailLengthSecondsForARA(t); return t;
  }
  bool acceptsMidi() const override { return false; }
  bool producesMidi() const override { return false; }
  int getNumPrograms() override { return 1; }
  int getCurrentProgram() override { return 0; }
  void setCurrentProgram(int) override {}
  const String getProgramName(int) override { return {}; }
  void changeProgramName(int, const String&) override {}

  // ARA mode: edits live in the ARA document. Record-first mode: the take + edits are saved here.
  void getStateInformation(MemoryBlock& out) override {
    std::lock_guard<std::mutex> l(takeMutex);
    if (take) out = saveTakeState(*take, capture.playbackStart(), session.editsToJson());
  }
  void setStateInformation(const void* data, int size) override {
    Audio a; int64 start = 0; String json;
    if (!loadTakeState(data, size, a, start, json)) { if (size > 0) tbLog("saved take could not be read"); return; }
    tbLog("restored take: " + String(a.samples.size()) + " samples, " + String(a.channel_count()) + " ch");
    useTake(std::move(a), start);
    session.setEditsFromJson(json);
  }
  bool hasEditor() const override { return true; }
  AudioProcessorEditor* createEditor() override;

  bool hasTake() const { std::lock_guard<std::mutex> l(takeMutex); return take != nullptr; }
  double takeSeconds() const { std::lock_guard<std::mutex> l(takeMutex); return take ? double(take->samples.size()) / take->sample_rate : 0; }

  std::atomic<double> songSeconds{-1};
  // what the host's play head last said about tempo (record-first mode's bar grid)
  std::atomic<bool> hostTempoKnown{false};
  std::atomic<double> hostBpm{120}, hostPpq{0}, hostSec{0}, hostBarPpq{0};
  std::atomic<int> hostNum{4}, hostDen{4};
  std::atomic<bool> playing{false};
  std::atomic<double> sampleRate{44100};
  Session session;
  Capture capture;
  static constexpr double maxTakeSeconds = 8 * 60;

 private:
  void timerCallback() override {
    Audio a; int64 start = 0;
    if (!capture.takeFinished(a, start)) return;
    if (a.samples.size() < size_t(a.sample_rate / 2)) { tbLog("take too short, ignored"); return; }
    tbLog("take recorded: " + String(a.samples.size()) + " samples, " + String(a.channel_count()) + " ch, from song sample " + String(start));
    session.setEdits({});
    useTake(std::move(a), start);
  }
  void useTake(Audio a, int64 start) {
    { std::lock_guard<std::mutex> l(takeMutex); take = std::make_shared<const Audio>(a); }
    capture.setPlayback(start);
    session.setAudio(std::move(a));
  }
  mutable std::mutex takeMutex;
  std::shared_ptr<const Audio> take;
};

class ToneboxEditor final : public AudioProcessorEditor, public AudioProcessorEditorARAExtension,
                            private ARAEditorView::Listener, private ARAAudioModification::Listener,
                            private ARAPlaybackRegion::Listener, private Timer {
 public:
  explicit ToneboxEditor(ToneboxProcessor& p) : AudioProcessorEditor(&p), AudioProcessorEditorARAExtension(&p), proc(p) {
    if (isARAEditorView()) enterAraMode();
    tbLog(String("editor opened, ARA view: ") + (isARAEditorView() ? "yes" : "no") + ", ARA bound: " + (proc.isBoundToARA() ? "yes" : "no")
          + ", region shown: " + (region ? "yes" : "no"));
    if (!araListening) {  // record-first mode (Ableton Live, or any host without ARA); switches to ARA if the host connects later
      recordButton.onClick = [this] {
        if (proc.capture.mode() == Capture::Mode::idle || proc.capture.mode() == Capture::Mode::done) {
          proc.capture.arm(proc.sampleRate.load(), ToneboxProcessor::maxTakeSeconds, std::max(1, proc.getTotalNumInputChannels()));
        } else proc.capture.stop();
        updateRecordUi();
      };
      recordButton.setColour(TextButton::buttonColourId, Colour(0xff2a2e37));
      infoLabel.setColour(Label::textColourId, Colour(0xffc9ced8));
      addAndMakeVisible(recordButton); addAndMakeVisible(infoLabel);
      recordEditor = std::make_unique<EditorComponent>(proc.session);
      addChildComponent(*recordEditor);
      updateRecordUi();
    }
    setResizable(true, false); setResizeLimits(700, 400, 4000, 2400);
    setSize(1100, 620); startTimerHz(30);
  }
  ~ToneboxEditor() override { detach(); if (araListening) if (auto* v = getARAEditorView()) v->removeListener(this); }

  void paint(Graphics& g) override {
    g.fillAll(Colour(0xff15171c));
    if (editor) return;
    if (recordEditor) {
      if (recordEditor->isVisible()) return;
      g.setColour(Colour(0xffc9ced8)); g.setFont(FontOptions(16.0f));
      g.drawFittedText("1. Put Tonebox on your vocal track.\n2. Press Record above.\n3. Play the song (or the part you want to tune).\n"
                       "4. Stop the song: the notes appear here and you can edit them.\n\n"
                       "Tonebox then plays the edited vocal at the same place in the song. Max 8 minutes per take.",
                       getLocalBounds().withTrimmedTop(44).reduced(40), Justification::centred, 8);
      return;
    }
    g.setColour(Colour(0xffc9ced8)); g.setFont(FontOptions(16.0f));
    g.drawFittedText(isARAEditorView() ? "Click the vocal region in Logic to edit it with Tonebox.\n(The first analysis takes a few seconds.)"
                                       : "Put Tonebox in the first Audio FX slot of an audio track.",
                     getLocalBounds().reduced(30), Justification::centred, 3);
  }
  void resized() override {
    if (editor) editor->setBounds(getLocalBounds());
    if (recordEditor) {
      auto r = getLocalBounds(); auto bar = r.removeFromTop(44).reduced(8, 6);
      recordButton.setBounds(bar.removeFromLeft(120)); bar.removeFromLeft(12); infoLabel.setBounds(bar);
      recordEditor->setBounds(r);
    }
  }

 private:
  // ARA mode: follow the host's region selection. Also called later if the host connects ARA after the window opened.
  void enterAraMode() {
    auto* view = getARAEditorView();
    if (!view || araListening) return;
    araListening = true;
    if (recordEditor) {
      removeChildComponent(recordEditor.get()); recordEditor.reset();
      removeChildComponent(&recordButton); removeChildComponent(&infoLabel);
    }
    view->addListener(this);
    onNewSelection(view->getViewSelection());  // what's selected when the window opens
    if (!region) showFirstRegionInDocument(*view);
    resized(); repaint();
  }
  // nothing selected yet: show the first Tonebox region of the project rather than an empty window
  void showFirstRegionInDocument(ARAEditorView& view) {
    auto* doc = view.getDocumentController()->getDocument<ARADocument>();
    if (!doc) return;
    for (auto* seq : doc->getRegionSequences<ARARegionSequence>())
      for (auto* r : seq->getPlaybackRegions<ARAPlaybackRegion>()) { showRegion(r); return; }
  }
  void onNewSelection(const ARAViewSelection& sel) override {
    const auto& regions = sel.getPlaybackRegions<ARAPlaybackRegion>();
    tbLog("selection: " + String(int(regions.size())) + " region(s)");
    if (regions.empty()) return;  // keep showing the last clip
    showRegion(regions.front());
  }
  void showRegion(ARAPlaybackRegion* newRegion) {
    auto* mod = newRegion->getAudioModification<ToneboxModification>();
    if (newRegion == region) return;
    detach();
    region = newRegion; region->addListener(this);
    if (mod != currentMod) {
      currentMod = mod; currentMod->addListener(this);
      editor = std::make_unique<EditorComponent>(mod->session);
      addAndMakeVisible(*editor);
    } else currentMod->addListener(this);
    resized(); repaint();
  }
  // the host may delete the clip we're showing: drop everything that points at it
  void detach() {
    if (region) region->removeListener(this);
    if (currentMod) currentMod->removeListener(this);
    region = nullptr;
  }
  void willDestroyPlaybackRegion(ARAPlaybackRegion* r) override { if (r == region) { r->removeListener(this); region = nullptr; } }
  void willDestroyAudioModification(ARAAudioModification* m) override {
    if (m != currentMod) return;
    detach(); currentMod->removeListener(this); editor.reset(); currentMod = nullptr; repaint();
  }
  static String mmss(double sec) { const int t = int(sec); return String(t / 60) + ":" + String(t % 60).paddedLeft('0', 2); }
  void updateRecordUi() {
    const auto m = proc.capture.mode();
    String info;
    if (m == Capture::Mode::armed) { recordButton.setButtonText("Cancel"); info = "Ready: start playback in your song, recording starts with it."; }
    else if (m == Capture::Mode::recording) { recordButton.setButtonText("Stop"); info = "Recording " + mmss(proc.capture.recordedSeconds()) + "  (stop the song or press Stop)"; }
    else {
      recordButton.setButtonText(proc.hasTake() ? "Record again" : "Record");
      if (proc.hasTake()) {
        const double sr = proc.sampleRate.load();
        info = "Take: " + mmss(proc.takeSeconds()) + " long, starts at " + mmss(double(proc.capture.playbackStart()) / sr) + " in the song.";
        if (proc.session.state() == Session::State::ready && proc.session.analysis() && proc.session.analysis()->sample_rate != int(std::lround(sr)))
          info += "  The project sample rate changed: playback is off until you record again.";
      } else info = "Press Record, then play your song.";
      if (proc.isBoundToARA())
        info = "Logic connected Tonebox through ARA but not this window: close the Tonebox window and open it again.";
    }
    recordButton.setColour(TextButton::buttonColourId, m == Capture::Mode::recording ? Colour(0xffc0392b) : m == Capture::Mode::armed ? Colour(0xff8a5a00) : Colour(0xff2a2e37));
    infoLabel.setText(info, dontSendNotification);
    const bool show = proc.hasTake() && m != Capture::Mode::recording;
    if (recordEditor->isVisible() != show) { recordEditor->setVisible(show); repaint(); }
  }
  void timerCallback() override {
    if (!araListening && isARAEditorView()) {
      tbLog("ARA connected after the window opened: switching to ARA mode");
      enterAraMode();
    }
    if (araListening && !region && ++idleTicks % 30 == 0)  // the host may add regions after the window opened
      if (auto* view = getARAEditorView()) showFirstRegionInDocument(*view);
    const bool gridTick = ++gridTicks % 15 == 0;  // twice a second: follows tempo edits and moved clips
    if (recordEditor) {
      updateRecordUi();
      const double song = proc.songSeconds.load();
      recordEditor->setPlayhead(song < 0 ? -1 : song - double(proc.capture.playbackStart()) / proc.sampleRate.load());
      if (gridTick && proc.hasTake() && proc.hostTempoKnown.load())
        recordEditor->setGrid(make_constant_grid(proc.hostBpm.load(), proc.hostNum.load(), proc.hostDen.load(), proc.hostSec.load(),
                                                 proc.hostPpq.load(), proc.hostBarPpq.load(),
                                                 double(proc.capture.playbackStart()) / proc.sampleRate.load(), proc.takeSeconds()));
      return;
    }
    if (!editor || !region) return;
    if (gridTick || region != gridRegion) { gridRegion = region; editor->setGrid(araGrid()); }
    double song = proc.songSeconds.load();
    // song time -> time inside the clip being shown
    double t = song < 0 ? -1 : song - region->getStartInPlaybackTime() + region->getStartInAudioModificationTime();
    editor->setPlayhead(t);
  }

  ToneboxProcessor& proc;
  std::unique_ptr<EditorComponent> editor;
  std::unique_ptr<EditorComponent> recordEditor;  // record-first mode only
  TextButton recordButton{"Record"};
  Label infoLabel;
  ToneboxModification* currentMod = nullptr;
  ARAPlaybackRegion* region = nullptr;
  bool araListening = false;
  int idleTicks = 0, gridTicks = 0;
  ARAPlaybackRegion* gridRegion = nullptr;

  // Logic's tempo map and time signatures, as bar/beat lines in the shown clip's own time
  Grid araGrid() const {
    if (!region || !currentMod) return {};
    auto* seq = region->getRegionSequence(); if (!seq) return {};
    auto* mc = seq->getMusicalContext(); if (!mc) return {};
    const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeTempoEntries> tempoReader(mc);
    const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeBarSignatures> sigReader(mc);
    if (!tempoReader) return {};
    std::vector<TempoPoint> tempo; std::vector<BarSignature> sigs;
    for (ARA::ARAInt32 i = 0; i < tempoReader.getEventCount(); ++i) {
      const auto* e = tempoReader.getDataPtrForEvent(i); tempo.push_back({e->timePosition, e->quarterPosition});
    }
    if (sigReader)
      for (ARA::ARAInt32 i = 0; i < sigReader.getEventCount(); ++i) {
        const auto* e = sigReader.getDataPtrForEvent(i); sigs.push_back({int(e->numerator), int(e->denominator), e->position});
      }
    auto* src = currentMod->getAudioSource();
    const double clipStart = region->getStartInPlaybackTime() - region->getStartInAudioModificationTime();
    const double len = src->getSampleRate() > 0 ? double(src->getSampleCount()) / src->getSampleRate() : 0;
    return make_grid(std::move(tempo), std::move(sigs), clipStart, len);
  }
};

AudioProcessorEditor* ToneboxProcessor::createEditor() { return new ToneboxEditor(*this); }

}  // namespace tonebox

const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory() {
  tonebox::tbLog("host asked for the ARA factory");
  return juce::ARADocumentControllerSpecialisation::createARAFactory<tonebox::ToneboxDocumentController>();
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new tonebox::ToneboxProcessor(); }
