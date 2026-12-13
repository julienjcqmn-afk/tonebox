#pragma once
// Tiny diagnostics log: ~/Library/Logs/Tonebox.log on Mac, %APPDATA%\Tonebox\Tonebox.log on Windows,
// ~/.Tonebox.log elsewhere. Thread-safe, append-only.
#include <juce_core/juce_core.h>
namespace tonebox {
inline void tbLog(const juce::String& msg) {
  static juce::CriticalSection lock;
  const juce::ScopedLock l(lock);
#if JUCE_MAC
  auto f = juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile("Library/Logs/Tonebox.log");
#elif JUCE_WINDOWS
  auto f = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("Tonebox/Tonebox.log");
  f.getParentDirectory().createDirectory();
#else
  auto f = juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile(".Tonebox.log");
#endif
  if (f.getSize() > 2 * 1024 * 1024) f.deleteFile();  // keep it small
  f.appendText(juce::Time::getCurrentTime().toString(true, true, true, true) + "  " + msg + "\n", false, false, "\n");
}
}  // namespace tonebox
