#include "Editor.h"
#include <cmath>

namespace tonebox {

namespace colours {
const juce::Colour bg{0xff15171c}, row{0xff1b1e24}, blackRow{0xff171a1f}, grid{0xff262a32}, cRow{0xff2c313b},
    text{0xffc9ced8}, dim{0xff7d8594}, blob{0xff2fb3a0}, blobSel{0xffffb02e}, curve{0xff5d6575}, edited{0xfff4f6fa},
    panel{0xff1c1f25}, playhead{0xffff5a5a};
}

// A moved note becomes steady and in tune (user decision): its slow wander is straightened, unless
// the user set the wander themselves. Moved back home, it gets its natural wander back.
static void pitchMoved(NoteEdit& e) {
  if (std::fabs(e.pitch_shift) > 1e-9) { if (e.drift == 1) e.drift = 0; }
  else if (e.drift == 0) e.drift = 1;
}

// ======================= PianoRoll =======================
PianoRoll::PianoRoll(Session& s) : session_(s) { setWantsKeyboardFocus(true); refresh(); }

void PianoRoll::refresh() {
  bool first = analysis_ == nullptr;
  analysis_ = session_.analysis(); notes_ = session_.notes();
  if (drag_ == Drag::none) edits_ = session_.edits();  // never yank a note out from under the mouse
  std::set<int> keep; for (int id : selected_) for (auto& n : notes_) if (n.id == id) keep.insert(id);
  selected_ = keep;
  if (first && analysis_) fitToContent();
  repaint();
}

void PianoRoll::fitToContent() {
  if (!analysis_) return;
  t0_ = 0; t1_ = std::max(1.0, analysis_->frames() * analysis_->frame_seconds());
  double lo = 1e9, hi = -1e9;
  for (auto& n : notes_) { lo = std::min(lo, n.pitch); hi = std::max(hi, n.pitch); }
  if (lo > hi) { lo = 55; hi = 67; }
  p0_ = std::floor(lo) - 5; p1_ = std::ceil(hi) + 5;
  repaint();
}

void PianoRoll::setPlayhead(double s) { if (std::fabs(s - playhead_) > 1e-4) { playhead_ = s; repaint(); } }

float PianoRoll::xOf(double s) const { return keyboardWidth + float((s - t0_) / (t1_ - t0_)) * (getWidth() - keyboardWidth); }
double PianoRoll::secOf(float x) const { return t0_ + (x - keyboardWidth) / std::max(1.0f, float(getWidth() - keyboardWidth)) * (t1_ - t0_); }
float PianoRoll::yOf(double m) const { return float((p1_ - m) / (p1_ - p0_)) * getHeight(); }
double PianoRoll::midiOf(float y) const { return p1_ - y / std::max(1, getHeight()) * (p1_ - p0_); }

double PianoRoll::displayedPitch(const Note& n) const {
  auto it = edits_.notes.find(n.id);
  return n.pitch + (it != edits_.notes.end() ? it->second.pitch_shift : 0);
}

std::pair<double, double> PianoRoll::noteSeconds(const Note& n) const {
  double fs = analysis_ ? analysis_->frame_seconds() : 0.005, shift = 0, stretch = 1;
  if (auto it = edits_.notes.find(n.id); it != edits_.notes.end()) { shift = it->second.time_shift; stretch = it->second.stretch; }
  const double s = n.start * fs + shift;
  return {s, s + (n.end - n.start) * fs * stretch};
}

juce::Rectangle<float> PianoRoll::blobRect(const Note& n) const {
  const auto [s, e] = noteSeconds(n); const double m = displayedPitch(n);
  float semitone = yOf(0) - yOf(1), h = n.small ? 0.5f : 0.9f;  // small bits ("all" level): thinner blobs
  return {xOf(s), yOf(m) - semitone * h / 2, std::max(3.0f, xOf(e) - xOf(s)), semitone * h};
}

const Note* PianoRoll::noteAt(juce::Point<float> p, bool* edge) const {
  for (auto it = notes_.rbegin(); it != notes_.rend(); ++it) {
    auto r = blobRect(*it).expanded(0, 2);
    if (r.contains(p)) { if (edge) *edge = p.x > r.getRight() - 7; return &*it; }
  }
  return nullptr;
}

void PianoRoll::paint(juce::Graphics& g) {
  using namespace colours;
  g.fillAll(bg);
  static const bool black[12] = {0, 1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 0};
  static const char* names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
  for (int m = int(std::floor(p0_)); m <= int(std::ceil(p1_)); ++m) {
    float y0 = yOf(m + 0.5), y1 = yOf(m - 0.5);
    g.setColour(m % 12 == 0 ? cRow : black[((m % 12) + 12) % 12] ? blackRow : row);
    g.fillRect(juce::Rectangle<float>(keyboardWidth, y0, float(getWidth()), y1 - y0));
    g.setColour(grid); g.drawHorizontalLine(int(y1), keyboardWidth, float(getWidth()));
    // keyboard strip
    g.setColour(black[((m % 12) + 12) % 12] ? juce::Colour(0xff2a2e36) : juce::Colour(0xffd9dde4));
    g.fillRect(juce::Rectangle<float>(0, y0, keyboardWidth - 2.0f, y1 - y0).reduced(0, 0.5f));
    if (m % 12 == 0 && y1 - y0 > 7) {
      g.setColour(juce::Colour(0xff3a404c)); g.setFont(10.0f);
      g.drawText(juce::String(names[0]) + juce::String(m / 12 - 1), juce::Rectangle<float>(2, y0, keyboardWidth - 6, y1 - y0),
                 juce::Justification::centredRight);
    }
  }
  g.setFont(10.0f);
  if (!grid_.empty()) {
    // the project's bars and beats: beats faint, bars stronger with their number on top. Zoomed out,
    // beats are left out and only every 2nd/4th/... bar is numbered so it stays readable.
    double beat_px = 1e9, bar_px = 1e9;
    for (size_t i = 1; i < grid_.lines.size(); ++i) {
      const double px = (grid_.lines[i].t - grid_.lines[i - 1].t) / (t1_ - t0_) * (getWidth() - keyboardWidth);
      beat_px = std::min(beat_px, px);
    }
    { double last = -1; for (auto& l : grid_.lines) if (l.bar) {
        if (last >= 0) bar_px = std::min(bar_px, (l.t - last) / (t1_ - t0_) * (getWidth() - keyboardWidth));
        last = l.t; } }
    int every = 1; while (every < 256 && bar_px * every < 28) every *= 2;
    const juce::Colour beatC = juce::Colour(0xff2a2f38), barC = juce::Colour(0xff4a5260);
    for (auto& l : grid_.lines) {
      if (l.t < t0_ - 1e-9 || l.t > t1_ + 1e-9) continue;
      const float x = xOf(l.t);
      if (!l.bar) { if (beat_px >= 7) { g.setColour(beatC); g.drawVerticalLine(int(x), 14, float(getHeight())); } continue; }
      const bool labelled = ((l.number - 1) % every + every) % every == 0;
      if (!labelled && bar_px < 5) continue;
      g.setColour(barC); g.drawVerticalLine(int(x), 0, float(getHeight()));
      if (labelled) { g.setColour(text); g.setFont(juce::FontOptions(11.5f, juce::Font::bold)); g.drawText(juce::String(l.number), int(x) + 4, 2, 40, 13, juce::Justification::left); }
    }
    g.setFont(10.0f);
  } else {  // no tempo from the host: seconds
    double step = (t1_ - t0_) > 20 ? 5 : (t1_ - t0_) > 6 ? 1 : 0.5;
    for (double s = std::ceil(t0_ / step) * step; s <= t1_; s += step) {
      float x = xOf(s); g.setColour(grid); g.drawVerticalLine(int(x), 0, float(getHeight()));
      g.setColour(dim); g.drawText(juce::String(s, step < 1 ? 1 : 0) + "s", int(x) + 3, 2, 40, 12, juce::Justification::left);
    }
  }
  if (!analysis_) {
    g.setColour(dim); g.setFont(15.0f);
    g.drawText(session_.state() == Session::State::failed ? "Could not analyse this audio" : "Analysing...",
               getLocalBounds(), juce::Justification::centred);
    return;
  }
  const double fs = analysis_->frame_seconds();
  // original pitch (grey): the voice's pitch curve, or each chord note's own line
  juce::Path orig;
  if (!analysis_->f0.empty()) {
    bool pen = false;
    for (size_t i = 0; i < analysis_->f0.size(); ++i) {
      double f = analysis_->f0[i];
      if (f <= 0) { pen = false; continue; }
      juce::Point<float> p(xOf(i * fs), yOf(hz_to_midi(f)));
      if (!pen) orig.startNewSubPath(p); else orig.lineTo(p);
      pen = true;
    }
  } else {
    for (auto& n : notes_) {
      bool pen = false;
      for (size_t k = 0; k < n.track.size(); ++k) {
        if (n.track[k] <= 0) { pen = false; continue; }
        juce::Point<float> p(xOf((n.start + double(k)) * fs), yOf(n.track[k]));
        if (!pen) orig.startNewSubPath(p); else orig.lineTo(p);
        pen = true;
      }
    }
  }
  g.setColour(curve); g.strokePath(orig, juce::PathStrokeType(1.2f));
  // blobs and the edited pitch curve on top
  for (auto& n : notes_) {
    auto r = blobRect(n); bool sel = selected_.count(n.id) > 0;
    float alpha = analysis_->mode == Mode::chords ? juce::jlimit(0.35f, 0.82f, 0.82f + float(n.level_db) / 40.0f) : 0.82f;
    if (n.small && !sel) alpha *= 0.55f;
    g.setColour((sel ? blobSel : blob).withAlpha(alpha)); g.fillRoundedRectangle(r, std::min(6.0f, r.getHeight() / 2));
    g.setColour((sel ? blobSel : blob).brighter(0.4f)); g.drawRoundedRectangle(r, std::min(6.0f, r.getHeight() / 2), 1.0f);
    auto it = edits_.notes.find(n.id); NoteEdit e = it != edits_.notes.end() ? it->second : NoteEdit{};
    PitchParts parts = split_pitch(*analysis_, n);
    juce::Path p; bool started = false;
    double len = n.end - n.start;
    for (int k = 0; k < int(len); ++k) {
      if (size_t(k) >= n.track.size() || n.track[size_t(k)] <= 0) { started = false; continue; }
      double m = n.pitch + e.pitch_shift + e.drift * parts.drift[k] + e.vibrato * parts.vibrato[k];
      double s = n.start * fs + e.time_shift + k * fs * e.stretch;
      juce::Point<float> pt(xOf(s), yOf(m));
      if (!started) p.startNewSubPath(pt); else p.lineTo(pt);
      started = true;
    }
    g.setColour(edited.withAlpha(0.9f)); g.strokePath(p, juce::PathStrokeType(1.4f));
    if (!n.small && r.getWidth() > 46 && r.getHeight() > 10) {
      g.setColour(juce::Colour(0xff0d1013)); g.setFont(juce::jmin(12.0f, r.getHeight() - 1));
      g.drawText(note_name(displayedPitch(n)), r.reduced(5, 0), juce::Justification::centredLeft, false);
    }
  }
  if (drag_ == Drag::marquee) { g.setColour(blobSel.withAlpha(0.15f)); g.fillRect(marquee_); g.setColour(blobSel); g.drawRect(marquee_); }
  if (playhead_ >= 0) { g.setColour(playhead); g.fillRect(juce::Rectangle<float>(xOf(playhead_) - 1, 0, 2, float(getHeight()))); }
}

void PianoRoll::mouseMove(const juce::MouseEvent& e) {
  bool edge = false; auto* n = noteAt(e.position, &edge);
  setMouseCursor(!n ? juce::MouseCursor::NormalCursor : edge ? juce::MouseCursor::LeftRightResizeCursor : juce::MouseCursor::DraggingHandCursor);
}

void PianoRoll::mouseDown(const juce::MouseEvent& e) {
  grabKeyboardFocus();
  bool edge = false; const Note* n = noteAt(e.position, &edge);
  dragStart_ = e.position; moved_ = false;
  if (!n) {
    if (!e.mods.isShiftDown()) setSelection({});
    drag_ = Drag::marquee; marquee_ = {}; return;
  }
  if (e.mods.isShiftDown() || e.mods.isCommandDown()) {
    auto s = selected_; if (s.count(n->id)) s.erase(n->id); else s.insert(n->id); setSelection(s);
  } else if (!selected_.count(n->id)) setSelection({n->id});
  if (playOnClick && e.getNumberOfClicks() == 1) {  // hear the note just clicked, as it sounds now
    const auto [s, e] = noteSeconds(*n); session_.previewRange(s, e);
  }
  const bool chords = analysis_ && analysis_->mode == Mode::chords;  // timing edits are voice-only
  drag_ = edge && !chords ? Drag::stretch : Drag::move; dragAnchor_ = n->id;
  dragOrigin_.clear(); for (int id : selected_) dragOrigin_[id] = edits_.notes.count(id) ? edits_.notes[id] : NoteEdit{};
}

void PianoRoll::mouseDrag(const juce::MouseEvent& e) {
  if (!analysis_) return;
  auto d = e.position - dragStart_;
  if (!moved_ && d.getDistanceFromOrigin() < 3) return;
  moved_ = true;
  if (drag_ == Drag::marquee) {
    marquee_ = juce::Rectangle<float>(dragStart_, e.position);
    std::set<int> s; for (auto& n : notes_) if (marquee_.intersects(blobRect(n))) s.insert(n.id);
    setSelection(s); return;
  }
  const Note* anchor = nullptr; for (auto& n : notes_) if (n.id == dragAnchor_) anchor = &n;
  if (!anchor) return;
  double dSemis = midiOf(e.position.y) - midiOf(dragStart_.y), dSec = secOf(e.position.x) - secOf(dragStart_.x);
  const double fs = analysis_->frame_seconds();
  if (drag_ == Drag::move) {
    // pitch snaps the anchor note to whole semitones (hold Alt for free movement); time moves freely
    double base = anchor->pitch + dragOrigin_[dragAnchor_].pitch_shift, target = base + dSemis;
    if (!e.mods.isAltDown()) target = std::round(target);
    double delta = target - base;
    bool timeMove = (std::fabs(d.x) > std::fabs(d.y) * 1.5 || e.mods.isCommandDown()) && analysis_->mode != Mode::chords;
    for (auto& [id, orig] : dragOrigin_) {
      NoteEdit& ne = editFor(id); ne.pitch_shift = orig.pitch_shift + delta; ne.drift = orig.drift;
      if (std::fabs(delta) > 1e-9) pitchMoved(ne);
      ne.time_shift = timeMove ? orig.time_shift + dSec : orig.time_shift;
    }
  } else {
    double len = (anchor->end - anchor->start) * fs;
    for (auto& [id, orig] : dragOrigin_) editFor(id).stretch = juce::jlimit(0.25, 4.0, orig.stretch + dSec / len);
  }
  repaint();
}

void PianoRoll::mouseUp(const juce::MouseEvent&) {
  bool wasEdit = moved_ && (drag_ == Drag::move || drag_ == Drag::stretch);
  drag_ = Drag::none; repaint();
  if (wasEdit && onEdited) onEdited();
}

void PianoRoll::mouseDoubleClick(const juce::MouseEvent& e) {
  if (auto* n = noteAt(e.position)) {  // snap this note's centre exactly onto the nearest semitone
    NoteEdit& ne = editFor(n->id); ne.pitch_shift = std::round(n->pitch + ne.pitch_shift) - n->pitch; pitchMoved(ne);
    repaint(); if (onEdited) onEdited();
  }
}

void PianoRoll::mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w) {
  if (e.mods.isCommandDown()) {  // zoom time around the mouse
    double at = secOf(e.position.x), f = std::pow(0.85, w.deltaY * 4);
    t0_ = at - (at - t0_) * f; t1_ = at + (t1_ - at) * f;
  } else if (e.mods.isAltDown()) {  // zoom pitch
    double at = midiOf(e.position.y), f = std::pow(0.85, w.deltaY * 4);
    p0_ = at - (at - p0_) * f; p1_ = at + (p1_ - at) * f;
  } else {  // scroll
    double dt = -(w.deltaX) * (t1_ - t0_) * 0.5, dp = w.deltaY * (p1_ - p0_) * 0.3;
    t0_ += dt; t1_ += dt; p0_ += dp; p1_ += dp;
  }
  // keep the view sane: 50 ms .. 1 hour wide, 3 .. 96 semitones tall (no collapsed or flipped ranges)
  auto limitSpan = [](double& lo, double& hi, double minW, double maxW) {
    double mid = (lo + hi) / 2, w = juce::jlimit(minW, maxW, std::isfinite(hi - lo) ? hi - lo : maxW);
    lo = mid - w / 2; hi = mid + w / 2;
  };
  limitSpan(t0_, t1_, 0.05, 3600); limitSpan(p0_, p1_, 3, 96);
  repaint();
}

bool PianoRoll::keyPressed(const juce::KeyPress& k) {
  if (k == juce::KeyPress('a', juce::ModifierKeys::commandModifier, 0)) {
    std::set<int> s; for (auto& n : notes_) s.insert(n.id); setSelection(s); return true;
  }
  if (k == juce::KeyPress::upKey || k == juce::KeyPress::downKey) {
    double d = (k == juce::KeyPress::upKey ? 1 : -1) * (k.getModifiers().isAltDown() ? 0.1 : 1.0);
    for (int id : selected_) { NoteEdit& ne = editFor(id); ne.pitch_shift += d; pitchMoved(ne); }
    repaint(); if (onEdited) onEdited(); return true;
  }
  if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey) {
    for (int id : selected_) edits_.notes.erase(id);
    repaint(); if (onEdited) onEdited(); return true;
  }
  return false;
}

// ======================= EditorComponent =======================
// Smoothness knob (0..100 %) <-> how long a moved note glides into its new pitch: 20 ms (snappy,
// robotic) to 250 ms (gentle), even steps to the ear (exponential)
static double smoothToMs(double v) { return 20.0 * std::pow(250.0 / 20.0, v / 100.0); }
static double msToSmooth(double ms) { return std::clamp(100.0 * std::log(ms / 20.0) / std::log(250.0 / 20.0), 0.0, 100.0); }

static void setupSlider(juce::Slider& s, juce::Label& l, const juce::String& name, double lo, double hi, double step,
                        const juce::String& suffix, juce::Component& parent) {
  s.setSliderStyle(juce::Slider::LinearHorizontal); s.setTextBoxStyle(juce::Slider::TextBoxRight, false, 64, 20);
  s.setRange(lo, hi, step); s.setTextValueSuffix(suffix); parent.addAndMakeVisible(s);
  l.setText(name, juce::dontSendNotification); l.setColour(juce::Label::textColourId, colours::dim); parent.addAndMakeVisible(l);
}

EditorComponent::EditorComponent(Session& s) : session_(s), roll_(s) {
  laf_.setColourScheme(juce::LookAndFeel_V4::getMidnightColourScheme());
  laf_.setColour(juce::Slider::thumbColourId, colours::blobSel);
  laf_.setColour(juce::Slider::trackColourId, colours::blob);
  laf_.setColour(juce::TextButton::buttonColourId, juce::Colour(0xff2a2f38));
  setLookAndFeel(&laf_);
  addAndMakeVisible(roll_);
  title_.setText("TONEBOX", juce::dontSendNotification); title_.setFont(juce::FontOptions(20.0f, juce::Font::bold));
  title_.setColour(juce::Label::textColourId, colours::blobSel); addAndMakeVisible(title_);
  for (auto* l : {&status_, &selectionInfo_}) { l->setColour(juce::Label::textColourId, colours::text); addAndMakeVisible(*l); }
  setupSlider(drift_, driftL_, "Pitch drift", 0, 200, 1, " %", *this);
  setupSlider(vibrato_, vibratoL_, "Vibrato", 0, 200, 1, " %", *this);
  setupSlider(formant_, formantL_, "Formant", -12, 12, 0.1, " st", *this);
  setupSlider(gain_, gainL_, "Volume", -24, 12, 0.1, " dB", *this);
  setupSlider(amount_, amountL_, "Tuning amount", 0, 100, 1, " %", *this);
  amount_.setValue(100, juce::dontSendNotification);
  setupSlider(smooth_, smoothL_, "Smoothness (all notes)", 0, 100, 1, " %", *this);
  smooth_.setValue(msToSmooth(60), juce::dontSendNotification);
  smooth_.setTooltip("How gently moved notes glide into their new pitch: low = snappy, high = gentle (like a slow retune speed)");
  smooth_.onValueChange = [this] { roll_.liveEdits().transition_ms = smoothToMs(smooth_.getValue()); };
  smooth_.onDragEnd = [this] { commit(); };
  drift_.onValueChange = [this] { applyToSelection([v = drift_.getValue() / 100](NoteEdit& e) { e.drift = v; }); };
  vibrato_.onValueChange = [this] { applyToSelection([v = vibrato_.getValue() / 100](NoteEdit& e) { e.vibrato = v; }); };
  formant_.onValueChange = [this] { applyToSelection([v = formant_.getValue()](NoteEdit& e) { e.formant = v; }); };
  gain_.onValueChange = [this] { applyToSelection([v = gain_.getValue()](NoteEdit& e) { e.gain_db = v; }); };
  for (auto* sl : {&drift_, &vibrato_, &formant_, &gain_}) sl->onDragEnd = [this] { commit(); };
  tuneL_.setText("Key and scale", juce::dontSendNotification); tuneL_.setColour(juce::Label::textColourId, colours::dim);
  addAndMakeVisible(tuneL_);
  const char* keys[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
  for (int i = 0; i < 12; ++i) key_.addItem(keys[i], i + 1);
  key_.setSelectedId(1); addAndMakeVisible(key_);
  int sid = 1; for (auto* sc : {"major", "minor", "chromatic", "pentatonic", "minor-pentatonic", "blues"}) scale_.addItem(sc, sid++);
  scale_.setSelectedId(1); addAndMakeVisible(scale_);
  addAndMakeVisible(snap_); addAndMakeVisible(reset_); addAndMakeVisible(tune_);
  modeL_.setText("Detect", juce::dontSendNotification); modeL_.setColour(juce::Label::textColourId, colours::dim);
  addAndMakeVisible(modeL_);
  mode_.addItem("Automatic", 1); mode_.addItem("Voice", 2); mode_.addItem("Chords", 3);
  mode_.setTooltip("Voice: one note at a time (vocals, solo instruments). Chords: several notes at once (piano, guitar).");
  mode_.setSelectedId(1, juce::dontSendNotification); addAndMakeVisible(mode_);
  detailL_.setText("Notes", juce::dontSendNotification); detailL_.setColour(juce::Label::textColourId, colours::dim);
  addAndMakeVisible(detailL_);
  detail_.addItem("Simple", 1); detail_.addItem("More", 2); detail_.addItem("All + blobs", 3);
  detail_.setTooltip("Simple: fewer, longer notes. More: every clear note. All: every note plus the short and faint bits "
                     "(slides, breaths, fragments) as small blobs. Your edits move along to the notes in the same place.");
  detail_.setSelectedId(2, juce::dontSendNotification); addAndMakeVisible(detail_);
  detail_.onChange = [this] {
    const Detail want = detail_.getSelectedId() == 1 ? Detail::simple : detail_.getSelectedId() == 3 ? Detail::all : Detail::normal;
    if (want == session_.edits().detail) return;
    Edits e = roll_.liveEdits(); e.detail = want; session_.setEdits(e); roll_.setSelection({});
  };
  play_.setToggleState(true, juce::dontSendNotification); play_.setColour(juce::ToggleButton::textColourId, colours::text);
  play_.onClick = [this] { roll_.playOnClick = play_.getToggleState(); if (!roll_.playOnClick) session_.stopPreview(); };
  addAndMakeVisible(play_);
  mode_.onChange = [this] {
    const Mode want = mode_.getSelectedId() == 3 ? Mode::chords : mode_.getSelectedId() == 2 ? Mode::voice : Mode::automatic;
    if (want == session_.edits().analysis_mode) return;
    auto apply = [this, want] { Edits e = roll_.liveEdits(); e.analysis_mode = want; session_.setEdits(e); roll_.setSelection({}); };
    bool hasEdits = false; for (auto& [id, ne] : roll_.liveEdits().notes) if (!ne.is_identity()) hasEdits = true;
    if (!hasEdits) { apply(); return; }
    juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "Detect notes again?",
        "If the notes come out different, your note edits on this clip are cleared.", "Detect again", "Cancel", this,
        juce::ModalCallbackFunction::create([this, apply](int ok) {
          if (ok) apply();
          else { const Mode m = session_.edits().analysis_mode; mode_.setSelectedId(m == Mode::chords ? 3 : m == Mode::voice ? 2 : 1, juce::dontSendNotification); }
        }));
  };
  snap_.onClick = [this] {
    auto notes = session_.notes();
    applyToSelection([&](NoteEdit&) {});
    for (int id : roll_.selection()) for (auto& n : notes) if (n.id == id) {
      NoteEdit& e = roll_.liveEdits().notes[id]; e.pitch_shift = std::round(n.pitch + e.pitch_shift) - n.pitch; pitchMoved(e);
    }
    commit();
  };
  reset_.onClick = [this] { for (int id : roll_.selection()) roll_.liveEdits().notes.erase(id); commit(); updatePanel(); };
  tune_.onClick = [this] {
    Edits t = tune_to_scale(session_.notes(), key_.getText().toStdString(), scale_.getText().toStdString(),
                            amount_.getValue() / 100.0, 1.0);
    for (auto& [id, ne] : t.notes) {
      NoteEdit& e = roll_.liveEdits().notes[id];
      e.pitch_shift = ne.pitch_shift; pitchMoved(e);
    }
    commit();
  };
  roll_.onSelection = [this] { updatePanel(); };
  roll_.onEdited = [this] { commit(); };
  session_.onChange = [this] { roll_.refresh(); updatePanel(); };
  updatePanel(); startTimerHz(10);
  setSize(1100, 620);
}

EditorComponent::~EditorComponent() { session_.onChange = nullptr; setLookAndFeel(nullptr); }

void EditorComponent::applyToSelection(const std::function<void(NoteEdit&)>& f) {
  for (int id : roll_.selection()) f(roll_.liveEdits().notes[id]);
  roll_.repaint();
}

void EditorComponent::commit() { session_.setEdits(roll_.liveEdits()); }

void EditorComponent::updatePanel() {
  auto sel = roll_.selection(); bool any = !sel.empty();
  for (juce::Component* c : std::initializer_list<juce::Component*>{&drift_, &vibrato_, &formant_, &gain_, &snap_, &reset_})
    c->setEnabled(any);
  auto an = session_.analysis();
  if (an && an->mode == Mode::chords) formant_.setEnabled(false);  // formant edits are voice-only
  { const Mode m = session_.edits().analysis_mode; mode_.setSelectedId(m == Mode::chords ? 3 : m == Mode::voice ? 2 : 1, juce::dontSendNotification); }
  { const Detail d = session_.edits().detail; detail_.setSelectedId(d == Detail::simple ? 1 : d == Detail::all ? 3 : 2, juce::dontSendNotification); }
  if (!smooth_.isMouseButtonDown()) smooth_.setValue(msToSmooth(session_.edits().transition_ms), juce::dontSendNotification);
  if (any) {
    NoteEdit e = roll_.liveEdits().notes.count(*sel.begin()) ? roll_.liveEdits().notes[*sel.begin()] : NoteEdit{};
    drift_.setValue(e.drift * 100, juce::dontSendNotification); vibrato_.setValue(e.vibrato * 100, juce::dontSendNotification);
    formant_.setValue(e.formant, juce::dontSendNotification); gain_.setValue(e.gain_db, juce::dontSendNotification);
    selectionInfo_.setText(juce::String(int(sel.size())) + (sel.size() == 1 ? " note selected" : " notes selected"), juce::dontSendNotification);
  } else selectionInfo_.setText("Click a note to edit it", juce::dontSendNotification);
}

void EditorComponent::setGrid(const Grid& g) {
  roll_.setGrid(g);
  gridInfo_ = g.empty() ? juce::String() : juce::String(int(std::lround(g.bpm))) + " BPM " + juce::String(g.numerator) + "/" + juce::String(g.denominator);
}

void EditorComponent::timerCallback() {
  juce::String s;
  switch (session_.state()) {
    case Session::State::empty: s = "Waiting for audio"; break;
    case Session::State::analysing: s = "Analysing..."; break;
    case Session::State::failed: s = "Analysis failed"; break;
    case Session::State::ready: {
      auto an = session_.analysis();
      s = session_.findingNotes() ? juce::String("Finding notes...") : session_.renderPending() ? juce::String("Rendering...")
                                   : juce::String(int(session_.notes().size())) + " notes" + (an ? (an->mode == Mode::chords ? ", chords" : ", voice") : "")
                                     + (an && an->source.channel_count() > 1 ? ", stereo" : "")
                                     + (gridInfo_.isEmpty() ? juce::String() : ", " + gridInfo_);
      break;
    }
  }
  status_.setText(s, juce::dontSendNotification);
}

void EditorComponent::paint(juce::Graphics& g) {
  g.fillAll(colours::bg);
  g.setColour(colours::panel); g.fillRect(getLocalBounds().removeFromRight(260));
}

void EditorComponent::resized() {
  auto r = getLocalBounds(); auto side = r.removeFromRight(260).reduced(14, 12);
  roll_.setBounds(r);
  title_.setBounds(side.removeFromTop(28)); status_.setBounds(side.removeFromTop(20));
  side.removeFromTop(10); selectionInfo_.setBounds(side.removeFromTop(22)); play_.setBounds(side.removeFromTop(24)); side.removeFromTop(4);
  for (auto [l, s] : {std::pair<juce::Label*, juce::Slider*>{&driftL_, &drift_}, {&vibratoL_, &vibrato_}, {&formantL_, &formant_}, {&gainL_, &gain_}}) {
    l->setBounds(side.removeFromTop(18)); s->setBounds(side.removeFromTop(26)); side.removeFromTop(6);
  }
  auto row = side.removeFromTop(28); snap_.setBounds(row.removeFromLeft(row.getWidth() / 2 - 3)); row.removeFromLeft(6); reset_.setBounds(row);
  side.removeFromTop(16); tuneL_.setBounds(side.removeFromTop(18));
  row = side.removeFromTop(26); key_.setBounds(row.removeFromLeft(70)); row.removeFromLeft(6); scale_.setBounds(row);
  side.removeFromTop(6); amountL_.setBounds(side.removeFromTop(18)); amount_.setBounds(side.removeFromTop(26));
  side.removeFromTop(8); tune_.setBounds(side.removeFromTop(30));
  side.removeFromTop(12); smoothL_.setBounds(side.removeFromTop(18)); smooth_.setBounds(side.removeFromTop(26));
  side.removeFromTop(12);
  { auto labels = side.removeFromTop(18), boxes = side.removeFromTop(26); const int w = (boxes.getWidth() - 8) / 2;
    modeL_.setBounds(labels.removeFromLeft(w)); labels.removeFromLeft(8); detailL_.setBounds(labels);
    mode_.setBounds(boxes.removeFromLeft(w)); boxes.removeFromLeft(8); detail_.setBounds(boxes); }
}

}  // namespace tonebox
