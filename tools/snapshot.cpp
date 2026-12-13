// Test harness: loads a WAV into a Session, applies an edit, and saves a screenshot of the editor.
//   snapshot in.wav out.png [simple|normal|all]
#include <juce_gui_basics/juce_gui_basics.h>
#include "../plugin/Editor.h"

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  juce::ScopedJuceInitialiser_GUI gui;
  tonebox::Session session;
  session.setAudio(tonebox::read_wav(argv[1]));
  for (int i = 0; i < 600 && session.state() != tonebox::Session::State::ready; ++i) juce::Thread::sleep(50);
  if (session.state() != tonebox::Session::State::ready) { std::fprintf(stderr, "analysis did not finish\n"); return 1; }
  tonebox::EditorComponent editor(session);
  editor.setSize(1100, 620);
  editor.roll().refresh();
  // a project at 96 BPM 4/4 with the clip starting at bar 3 (5 s into the song)
  editor.setGrid(tonebox::make_grid({{0, 0}, {0.625, 1}}, {{4, 4, 0}}, 5.0, session.analysis()->source.seconds()));
  // demo edits: note 3 up 2 semitones, note 5 straightened + selected
  auto e = session.edits(); e.notes[3].pitch_shift = 2; e.notes[5].drift = 0; e.notes[5].vibrato = 0; session.setEdits(e);
  editor.roll().refresh();
  if (argc >= 4) {  // optional detail level: simple | normal | all (the demo edits move along)
    while (session.renderPending()) juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
    auto d = session.edits(); d.detail = tonebox::detail_from_name(argv[3]); session.setEdits(d);
    for (int i = 0; i < 600 && session.findingNotes(); ++i) juce::MessageManager::getInstance()->runDispatchLoopUntil(50);
    editor.roll().refresh();
  }
  editor.roll().setSelection({5}); editor.setPlayhead(1.5);
  juce::MessageManager::getInstance()->runDispatchLoopUntil(300);
  auto img = editor.createComponentSnapshot(editor.getLocalBounds(), true, 1.0f);
  juce::FileOutputStream out{juce::File::getCurrentWorkingDirectory().getChildFile(argv[2])};
  out.setPosition(0); out.truncate();
  juce::PNGImageFormat().writeImageToStream(img, out);
  std::printf("saved %s (%dx%d), %d notes\n", argv[2], img.getWidth(), img.getHeight(), int(session.notes().size()));
  return 0;
}
