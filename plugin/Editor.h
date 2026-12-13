// Tonebox editor UI: a piano roll with note "blobs" over the pitch curve, plus a side panel.
// Works on a Session, so it is shared by the ARA plugin and the test harness.
#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include <set>
#include "Session.h"
#include "../engine/grid.h"

namespace tonebox {

class PianoRoll : public juce::Component {
 public:
  explicit PianoRoll(Session& s);
  void refresh();                         // notes/analysis changed
  void setPlayhead(double seconds);       // -1 = hidden
  void setGrid(const Grid& g) { if (g != grid_) { grid_ = g; repaint(); } }  // the project's bars and beats
  std::set<int> selection() const { return selected_; }
  void setSelection(std::set<int> s) { selected_ = std::move(s); repaint(); if (onSelection) onSelection(); }
  void fitToContent();
  std::function<void()> onSelection, onEdited;
  Edits& liveEdits() { return edits_; }
  bool playOnClick = true;  // clicking a note plays it (as it sounds now)

  void paint(juce::Graphics&) override;
  void mouseDown(const juce::MouseEvent&) override;
  void mouseDrag(const juce::MouseEvent&) override;
  void mouseUp(const juce::MouseEvent&) override;
  void mouseDoubleClick(const juce::MouseEvent&) override;
  void mouseMove(const juce::MouseEvent&) override;
  void mouseWheelMove(const juce::MouseEvent&, const juce::MouseWheelDetails&) override;
  bool keyPressed(const juce::KeyPress&) override;

 private:
  static constexpr int keyboardWidth = 44;
  float xOf(double sec) const; double secOf(float x) const;
  float yOf(double midi) const; double midiOf(float y) const;
  juce::Rectangle<float> blobRect(const Note& n) const;
  const Note* noteAt(juce::Point<float> p, bool* onRightEdge = nullptr) const;
  NoteEdit& editFor(int id) { return edits_.notes[id]; }
  double displayedPitch(const Note& n) const;
  std::pair<double, double> noteSeconds(const Note& n) const;  // where the note sounds now (after time edits)

  Session& session_;
  std::vector<Note> notes_;
  std::shared_ptr<const Analysis> analysis_;
  Edits edits_;
  std::set<int> selected_;
  double t0_ = 0, t1_ = 4, p0_ = 48, p1_ = 72, playhead_ = -1;
  Grid grid_;

  enum class Drag { none, move, stretch, marquee } drag_ = Drag::none;
  juce::Point<float> dragStart_; juce::Rectangle<float> marquee_;
  std::map<int, NoteEdit> dragOrigin_;
  int dragAnchor_ = 0; bool moved_ = false;
};

class EditorComponent : public juce::Component, private juce::Timer {
 public:
  explicit EditorComponent(Session& s);
  ~EditorComponent() override;
  void resized() override;
  void paint(juce::Graphics&) override;
  void setPlayhead(double seconds) { roll_.setPlayhead(seconds); }
  void setGrid(const Grid& g);  // bars and beats of the host project (empty: a seconds ruler)
  PianoRoll& roll() { return roll_; }

 private:
  void timerCallback() override;
  void updatePanel();
  void applyToSelection(const std::function<void(NoteEdit&)>& f);
  void commit();

  Session& session_;
  PianoRoll roll_;
  juce::Label title_, status_, selectionInfo_;
  juce::Slider drift_, vibrato_, formant_, gain_, amount_, smooth_;
  juce::Label driftL_, vibratoL_, formantL_, gainL_, amountL_, tuneL_, smoothL_;
  juce::TextButton snap_{"Snap to semitone"}, reset_{"Reset notes"}, tune_{"Tune all notes"};
  juce::ComboBox key_, scale_, mode_, detail_;
  juce::Label modeL_, detailL_;
  juce::ToggleButton play_{"Play a note when I click it"};
  juce::String gridInfo_;
  juce::LookAndFeel_V4 laf_;
};

}  // namespace tonebox
