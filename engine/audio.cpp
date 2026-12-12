// Minimal WAV reader/writer, any channel count (RIFF/WAVE: PCM 16/24/32-bit, IEEE float 32/64, WAVE_FORMAT_EXTENSIBLE).
#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <algorithm>
#include <cmath>
#include "tonebox.h"

namespace tonebox {

static uint32_t u32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
static uint16_t u16(const unsigned char* p) { return uint16_t(p[0] | p[1] << 8); }

Audio read_wav(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + path);
  std::vector<unsigned char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (d.size() < 12 || std::memcmp(d.data(), "RIFF", 4) || std::memcmp(d.data() + 8, "WAVE", 4))
    throw std::runtime_error(path + " is not a WAV file");
  int format = 0, channels = 0, rate = 0, bits = 0;
  const unsigned char* data = nullptr; size_t data_len = 0;
  for (size_t pos = 12; pos + 8 <= d.size();) {
    uint32_t len = u32(&d[pos + 4]);
    size_t body = pos + 8, avail = std::min<size_t>(len, d.size() - body);
    if (!std::memcmp(&d[pos], "fmt ", 4) && avail >= 16) {
      format = u16(&d[body]); channels = u16(&d[body + 2]); rate = int(u32(&d[body + 4])); bits = u16(&d[body + 14]);
      if (format == 0xFFFE && avail >= 26) format = u16(&d[body + 24]);  // extensible: real format in SubFormat
    } else if (!std::memcmp(&d[pos], "data", 4)) {
      data = &d[body]; data_len = avail;
    }
    pos = body + len + (len & 1);
  }
  if (!data || !channels || !rate) throw std::runtime_error(path + ": missing fmt or data chunk");
  if (!((format == 1 && (bits == 16 || bits == 24 || bits == 32)) || (format == 3 && (bits == 32 || bits == 64))))
    throw std::runtime_error(path + ": unsupported WAV encoding");
  int bps = bits / 8; size_t n = data_len / (size_t(bps) * channels);
  std::vector<std::vector<double>> ch(static_cast<size_t>(channels), std::vector<double>(n));
  for (size_t i = 0; i < n; ++i) {
    for (int c = 0; c < channels; ++c) {
      const unsigned char* p = data + (i * channels + c) * bps;
      double v;
      if (format == 3) { if (bits == 32) { float x; std::memcpy(&x, p, 4); v = x; } else { double x; std::memcpy(&x, p, 8); v = x; } }
      else if (bits == 16) v = int16_t(u16(p)) / 32768.0;
      else if (bits == 24) v = int32_t((p[0] << 8 | p[1] << 16 | uint32_t(p[2]) << 24)) / 2147483648.0;
      else v = int32_t(u32(p)) / 2147483648.0;
      ch[size_t(c)][i] = v;
    }
  }
  Audio a; a.sample_rate = rate; a.set_channels(std::move(ch));
  return a;
}

void Audio::set_channels(std::vector<std::vector<double>> chans) {
  samples.clear(); channels.clear();
  if (chans.empty()) return;
  size_t n = chans[0].size();
  for (auto& c : chans) n = std::min(n, c.size());
  for (auto& c : chans) c.resize(n);
  if (chans.size() == 1) { samples = std::move(chans[0]); return; }
  samples.assign(n, 0.0);
  for (auto& c : chans) for (size_t i = 0; i < n; ++i) samples[i] += c[i];
  for (double& v : samples) v /= double(chans.size());
  channels = std::move(chans);
}

void write_wav(const std::string& path, const Audio& a) {
  std::ofstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot write " + path);
  auto w32 = [&](uint32_t v) { unsigned char b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}; f.write((char*)b, 4); };
  auto w16 = [&](uint16_t v) { unsigned char b[2] = {uint8_t(v), uint8_t(v >> 8)}; f.write((char*)b, 2); };
  const int nch = a.channel_count(); const size_t n = a.samples.size();
  uint32_t data = uint32_t(n * 3 * size_t(nch));
  f.write("RIFF", 4); w32(36 + data); f.write("WAVEfmt ", 8); w32(16); w16(1); w16(uint16_t(nch));
  w32(uint32_t(a.sample_rate)); w32(uint32_t(a.sample_rate) * 3 * uint32_t(nch)); w16(uint16_t(3 * nch)); w16(24);
  f.write("data", 4); w32(data);
  for (size_t i = 0; i < n; ++i) for (int c = 0; c < nch; ++c) {
    const auto& ch = a.channel(c); double s = i < ch.size() ? ch[i] : 0.0;
    int32_t v = int32_t(std::lround(std::clamp(s, -1.0, 1.0 - 1.0 / 8388608) * 8388608));
    unsigned char b[3] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16)}; f.write((char*)b, 3);
  }
}

}  // namespace tonebox
