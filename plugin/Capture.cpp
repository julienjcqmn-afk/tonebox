#include "Capture.h"
#include <algorithm>
#include <thread>

namespace tonebox {

void Capture::arm(double sampleRate, double maxSeconds) {
  // already armed/recording, or a finished take not collected yet (takeFinished() runs within 0.1 s)
  if (mode_.load() != Mode::idle) return;
  if (!(sampleRate >= 8000 && sampleRate <= 768000)) return;
  maxSeconds = std::clamp(maxSeconds, 1.0, 3600.0);
  // the audio thread never touches buf_ while idle/armed/done, so it is safe to (re)allocate here
  sr_ = sampleRate;
  buf_.assign(size_t(std::max(1.0, sampleRate * maxSeconds)), 0.0f);
  written_.store(0);
  mode_.store(Mode::armed);
}

void Capture::stop() {
  Mode m = Mode::armed;
  if (mode_.compare_exchange_strong(m, Mode::idle)) return;  // nothing recorded yet: cancel
  m = Mode::recording;
  mode_.compare_exchange_strong(m, Mode::done);
}

bool Capture::takeFinished(Audio& out, juce::int64& startSample) {
  if (mode_.load() != Mode::done) return false;
  // the audio thread may still be inside the block in which it saw "recording": wait for it to leave
  for (int i = 0; i < 1000 && inProcess_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const auto n = size_t(std::min<juce::int64>(written_.load(), juce::int64(buf_.size())));
  out = Audio{}; out.sample_rate = int(std::lround(sr_));
  out.samples.assign(buf_.begin(), buf_.begin() + juce::int64(n));
  startSample = recStart_.load();
  buf_.clear(); buf_.shrink_to_fit();
  mode_.store(Mode::idle);
  return true;
}

void Capture::process(juce::AudioBuffer<float>& buffer, bool playing, juce::int64 songSample, double sampleRate,
                      const Session& session) noexcept {
  inProcess_.store(true);
  const int n = buffer.getNumSamples(), ch = buffer.getNumChannels();
  Mode m = mode_.load();
  if (m == Mode::armed && playing) {
    recStart_.store(songSample); written_.store(0);
    Mode expect = Mode::armed;
    if (mode_.compare_exchange_strong(expect, Mode::recording)) m = Mode::recording; else m = expect;
  }
  if (m == Mode::recording) {
    if (!playing) {  // transport stopped: the take is finished
      Mode expect = Mode::recording; mode_.compare_exchange_strong(expect, Mode::done);
    } else if (ch > 0) {
      const juce::int64 base = songSample - recStart_.load();
      juce::int64 hi = written_.load();
      for (int i = 0; i < n; ++i) {
        const juce::int64 pos = base + i;
        if (pos < 0 || pos >= juce::int64(buf_.size())) continue;  // before the start, or buffer full
        float s = 0; for (int c = 0; c < ch; ++c) s += buffer.getSample(c, i);
        buf_[size_t(pos)] = s / float(ch);
        hi = std::max(hi, pos + 1);
      }
      written_.store(hi);
    }
    inProcess_.store(false);
    return;  // while recording you hear the input itself
  }
  inProcess_.store(false);

  if (!playing) return;  // stopped: pass the input through
  auto take = session.rendered();
  if (!take || take->samples.empty() || take->sample_rate != int(std::lround(sampleRate))) return;
  const juce::int64 offset = songSample - playStart_.load(), len = juce::int64(take->samples.size());
  if (offset + n <= 0 || offset >= len) return;  // block is outside the take: pass through
  for (int i = 0; i < n; ++i) {
    const juce::int64 pos = offset + i;
    if (pos < 0 || pos >= len) continue;
    const float v = float(take->samples[size_t(pos)]);
    for (int c = 0; c < ch; ++c) buffer.setSample(c, i, v);
  }
}

// ---- state: "TBX1", version, start, rate, count, float samples, edits json; gzip-compressed ----
juce::MemoryBlock saveTakeState(const Audio& take, juce::int64 startSample, const juce::String& editsJson) {
  juce::MemoryBlock mb;
  {
    juce::MemoryOutputStream raw(mb, false);
    raw.writeInt(0x31584254);  // "TBX1"
    raw.writeInt(1);
    juce::GZIPCompressorOutputStream z(raw, 6);
    z.writeInt64(startSample); z.writeInt(take.sample_rate); z.writeInt64(juce::int64(take.samples.size()));
    for (double s : take.samples) z.writeFloat(float(s));
    z.writeString(editsJson);
    z.writeInt(0x21444E45);  // end marker "END!": detects truncated state
    z.flush();
  }
  return mb;
}

bool loadTakeState(const void* data, int size, Audio& take, juce::int64& startSample, juce::String& editsJson) {
  juce::MemoryInputStream raw(data, size_t(size), false);
  if (size < 8 || raw.readInt() != 0x31584254 || raw.readInt() != 1) return false;
  juce::GZIPDecompressorInputStream z(raw);
  startSample = z.readInt64();
  const int rate = z.readInt();
  const juce::int64 count = z.readInt64();
  if (rate < 8000 || rate > 768000 || count < 0 || count > juce::int64(rate) * 60 * 60) return false;  // sanity: <= 1 hour
  take = Audio{}; take.sample_rate = rate; take.samples.resize(size_t(count));
  for (auto& s : take.samples) s = z.readFloat();
  editsJson = z.readString();
  return z.readInt() == 0x21444E45;
}

}  // namespace tonebox
