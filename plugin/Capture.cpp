#include "Capture.h"
#include <algorithm>
#include <thread>

namespace tonebox {

void Capture::arm(double sampleRate, double maxSeconds, int channels) {
  // already armed/recording, or a finished take not collected yet (takeFinished() runs within 0.1 s)
  if (mode_.load() != Mode::idle) return;
  if (!(sampleRate >= 8000 && sampleRate <= 768000)) return;
  maxSeconds = std::clamp(maxSeconds, 1.0, 3600.0);
  // the audio thread never touches buf_ while idle/armed/done, so it is safe to (re)allocate here
  sr_ = sampleRate;
  buf_.assign(size_t(std::clamp(channels, 1, 2)), std::vector<float>(static_cast<size_t>(std::max(1.0, sampleRate * maxSeconds)), 0.0f));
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
  // (normally well under a millisecond); if it is somehow still there, try again at the next timer tick
  for (int i = 0; i < 50 && inProcess_.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  if (inProcess_.load()) return false;
  const auto n = size_t(std::min<juce::int64>(written_.load(), juce::int64(buf_.empty() ? 0 : buf_[0].size())));
  out = Audio{}; out.sample_rate = int(std::lround(sr_));
  // a mono source on a stereo track arrives as two equal sides: keep it as one
  bool same = buf_.size() < 2 || std::equal(buf_[0].begin(), buf_[0].begin() + juce::int64(n), buf_[1].begin());
  if (same) { if (!buf_.empty()) out.samples.assign(buf_[0].begin(), buf_[0].begin() + juce::int64(n)); }
  else {
    std::vector<std::vector<double>> ch;
    for (auto& b : buf_) ch.emplace_back(b.begin(), b.begin() + juce::int64(n));
    out.set_channels(std::move(ch));
  }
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
      const int bc = int(buf_.size());
      const juce::int64 cap = juce::int64(buf_[0].size());
      for (int i = 0; i < n; ++i) {
        const juce::int64 pos = base + i;
        if (pos < 0 || pos >= cap) continue;  // before the start, or buffer full
        if (bc == 1) {  // mono take: mix whatever comes in
          float s = 0; for (int c = 0; c < ch; ++c) s += buffer.getSample(c, i);
          buf_[0][size_t(pos)] = s / float(ch);
        } else {        // stereo take: a mono input fills both sides
          for (int c = 0; c < bc; ++c) buf_[size_t(c)][size_t(pos)] = buffer.getSample(std::min(c, ch - 1), i);
        }
        hi = std::max(hi, pos + 1);
      }
      written_.store(hi);
    }
    inProcess_.store(false);
    return;  // while recording you hear the input itself
  }
  inProcess_.store(false);

  if (!playing) { session.mixPreview(buffer, sampleRate); return; }  // stopped: the input, plus a note preview
  session.stopPreview();
  auto take = session.rendered();
  if (!take || take->samples.empty() || take->sample_rate != int(std::lround(sampleRate))) return;
  const juce::int64 offset = songSample - playStart_.load(), len = juce::int64(take->samples.size());
  if (offset + n <= 0 || offset >= len) return;  // block is outside the take: pass through
  // stereo take -> left/right as recorded; mono take -> the same on every output; stereo take on a
  // mono output -> the mix
  const int tc = take->channel_count();
  for (int c = 0; c < ch; ++c) {
    const auto& x = ch == 1 ? take->samples : take->channel(std::min(c, tc - 1));
    for (int i = 0; i < n; ++i) {
      const juce::int64 pos = offset + i;
      if (pos >= 0 && pos < len) buffer.setSample(c, i, float(x[size_t(pos)]));
    }
  }
}

// ---- state: "TBX1", version, then gzip-compressed: start, rate, count, [v2: channel count],
//      float samples (v1: mono; v2: channel after channel), edits json, end marker ----
juce::MemoryBlock saveTakeState(const Audio& take, juce::int64 startSample, const juce::String& editsJson) {
  juce::MemoryBlock mb;
  {
    juce::MemoryOutputStream raw(mb, false);
    raw.writeInt(0x31584254);  // "TBX1"
    raw.writeInt(2);
    juce::GZIPCompressorOutputStream z(raw, 6);
    z.writeInt64(startSample); z.writeInt(take.sample_rate); z.writeInt64(juce::int64(take.samples.size()));
    const int nc = take.channel_count(); z.writeInt(nc);
    for (int c = 0; c < nc; ++c) for (double s : take.channel(c)) z.writeFloat(float(s));
    z.writeString(editsJson);
    z.writeInt(0x21444E45);  // end marker "END!": detects truncated state
    z.flush();
  }
  return mb;
}

bool loadTakeState(const void* data, int size, Audio& take, juce::int64& startSample, juce::String& editsJson) {
  juce::MemoryInputStream raw(data, size_t(size), false);
  if (size < 8 || raw.readInt() != 0x31584254) return false;
  const int version = raw.readInt();
  if (version != 1 && version != 2) return false;
  juce::GZIPDecompressorInputStream z(raw);
  // decode into locals: the outputs are only touched once the whole state has been read and checked
  const juce::int64 start = z.readInt64();
  const int rate = z.readInt();
  const juce::int64 count = z.readInt64();
  if (rate < 8000 || rate > 768000 || count < 0 || count > juce::int64(rate) * 60 * 60) return false;  // sanity: <= 1 hour
  const int nc = version >= 2 ? z.readInt() : 1;
  if (nc < 1 || nc > 2) return false;
  // grow while reading, so damaged data claiming a huge take fails at its real end instead of
  // allocating gigabytes first
  std::vector<std::vector<double>> ch(static_cast<size_t>(nc));
  for (auto& c : ch) {
    c.reserve(static_cast<size_t>(std::min<juce::int64>(count, juce::int64(1) << 22)));
    for (juce::int64 i = 0; i < count; ++i) {
      if ((i & 4095) == 0 && z.isExhausted()) return false;
      c.push_back(z.readFloat());
    }
  }
  const juce::String json = z.readString();
  if (z.readInt() != 0x21444E45) return false;
  take = Audio{}; take.sample_rate = rate;
  if (nc == 1) take.samples = std::move(ch[0]); else take.set_channels(std::move(ch));
  startSample = start; editsJson = json;
  return true;
}

}  // namespace tonebox
