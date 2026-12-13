// Bars and beats of the host project, as lines in clip time (seconds from the start of the clip).
// Built from the host's tempo map and time signatures (ARA musical context, or the play head in
// record-first mode). Header-only and free of plugin code, so it can be tested on its own.
#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

namespace tonebox {

struct TempoPoint { double seconds, quarter; };          // song time <-> position in quarter notes
struct BarSignature { int numerator, denominator; double quarter; };  // time signature from that quarter on

struct GridLine {
  double t;      // seconds from the start of the clip
  bool bar;      // bar line (else a beat)
  int number;    // bar number as the host counts it (bar 1 starts at quarter 0)
  int beat;      // 1 = the bar's first beat
};

struct Grid {
  std::vector<GridLine> lines;
  double bpm = 0;            // tempo at the clip start (for the label)
  int numerator = 0, denominator = 0;
  bool empty() const { return lines.empty(); }
  bool operator==(const Grid& o) const {
    if (lines.size() != o.lines.size() || bpm != o.bpm || numerator != o.numerator || denominator != o.denominator) return false;
    for (size_t i = 0; i < lines.size(); ++i)
      if (lines[i].t != o.lines[i].t || lines[i].bar != o.lines[i].bar || lines[i].number != o.lines[i].number || lines[i].beat != o.lines[i].beat) return false;
    return true;
  }
  bool operator!=(const Grid& o) const { return !(*this == o); }
};

namespace grid_detail {
// Tempo is constant between two tempo points; before the first and after the last the nearest
// stretch carries on.
inline double quarter_at(const std::vector<TempoPoint>& tp, double s) {
  size_t i = 1;
  while (i + 1 < tp.size() && tp[i].seconds <= s) ++i;
  const TempoPoint &a = tp[i - 1], &b = tp[i];
  return a.quarter + (s - a.seconds) * (b.quarter - a.quarter) / (b.seconds - a.seconds);
}
inline double seconds_at(const std::vector<TempoPoint>& tp, double q) {
  size_t i = 1;
  while (i + 1 < tp.size() && tp[i].quarter <= q) ++i;
  const TempoPoint &a = tp[i - 1], &b = tp[i];
  return a.seconds + (q - a.quarter) * (b.seconds - a.seconds) / (b.quarter - a.quarter);
}
}  // namespace grid_detail

// clip_start: song time (seconds) of the clip's first sample; clip_seconds: its length.
// Returns no lines if the host gave nothing usable.
inline Grid make_grid(std::vector<TempoPoint> tempo, std::vector<BarSignature> sigs, double clip_start, double clip_seconds) {
  using namespace grid_detail;
  Grid g;
  if (!(clip_seconds > 0) || !std::isfinite(clip_seconds) || clip_seconds > 24 * 3600 || !std::isfinite(clip_start)) return g;
  // keep only sane, strictly increasing tempo points
  std::sort(tempo.begin(), tempo.end(), [](const TempoPoint& a, const TempoPoint& b) { return a.seconds < b.seconds; });
  std::vector<TempoPoint> tp;
  for (const auto& p : tempo) {
    if (!std::isfinite(p.seconds) || !std::isfinite(p.quarter)) continue;
    if (!tp.empty() && (p.seconds <= tp.back().seconds || p.quarter <= tp.back().quarter)) continue;
    tp.push_back(p);
  }
  if (tp.size() < 2) return g;
  for (size_t i = 1; i < tp.size(); ++i) {  // 10..1000 BPM, or it's nonsense
    const double bpm = 60.0 * (tp[i].quarter - tp[i - 1].quarter) / (tp[i].seconds - tp[i - 1].seconds);
    if (!(bpm >= 10 && bpm <= 1000)) return g;
  }
  sigs.erase(std::remove_if(sigs.begin(), sigs.end(), [](const BarSignature& b) {
               return b.numerator < 1 || b.numerator > 64 || b.denominator < 1 || b.denominator > 64 || !std::isfinite(b.quarter); }),
             sigs.end());
  std::sort(sigs.begin(), sigs.end(), [](const BarSignature& a, const BarSignature& b) { return a.quarter < b.quarter; });
  if (sigs.empty()) sigs.push_back({4, 4, 0.0});

  const double q0 = quarter_at(tp, clip_start), q1 = quarter_at(tp, clip_start + clip_seconds);
  {  // label: tempo and signature where the clip starts
    const double dq = 1e-3;
    g.bpm = 60.0 * dq / (seconds_at(tp, q0 + dq) - seconds_at(tp, q0));
    const BarSignature* cur = &sigs[0];
    for (const auto& s : sigs) if (s.quarter <= q0 + 1e-9) cur = &s;
    g.numerator = cur->numerator; g.denominator = cur->denominator;
  }

  // Bars run from each signature's position (before the first one, the first signature carries on
  // backwards). Bar index 0 = the first signature's first bar.
  auto bar_len = [](const BarSignature& b) { return b.numerator * 4.0 / b.denominator; };
  std::vector<long> first_index(sigs.size(), 0);  // index of each signature's first bar
  for (size_t i = 1; i < sigs.size(); ++i)
    first_index[i] = first_index[i - 1] + long(std::ceil((sigs[i].quarter - sigs[i - 1].quarter) / bar_len(sigs[i - 1]) - 1e-9));
  auto bar_index_at = [&](double q) {
    size_t i = 0; while (i + 1 < sigs.size() && sigs[i + 1].quarter <= q + 1e-9) ++i;
    return first_index[i] + long(std::floor((q - sigs[i].quarter) / bar_len(sigs[i]) + 1e-9));
  };
  const long bar_of_zero = bar_index_at(0.0);  // host bar 1 starts at quarter 0

  const size_t max_lines = 20000;
  for (size_t i = 0; i < sigs.size() && g.lines.size() < max_lines; ++i) {
    const BarSignature& s = sigs[i];
    const double seg_start = i == 0 ? -1e300 : s.quarter, seg_end = i + 1 < sigs.size() ? sigs[i + 1].quarter : 1e300;
    if (seg_end <= q0 || seg_start >= q1) continue;
    const double bl = bar_len(s), beat = 4.0 / s.denominator;
    long k = long(std::floor((std::max(q0, seg_start) - s.quarter) / bl + 1e-9));
    for (;; ++k) {
      const double bq = s.quarter + k * bl;
      if (bq > q1 + 1e-9 || bq >= seg_end - 1e-9 || g.lines.size() >= max_lines) break;
      const long idx = first_index[i] + k;
      for (int b = 0; b < s.numerator; ++b) {
        const double q = bq + b * beat;
        if (q >= seg_end - 1e-9 || q > q1 + 1e-9) break;
        if (q < q0 - 1e-9) continue;
        g.lines.push_back({seconds_at(tp, q) - clip_start, b == 0, int(idx - bar_of_zero + 1), b + 1});
      }
    }
  }
  return g;
}

// A single tempo and signature (what a plain plugin play head reports), anchored at a known point:
// at song time anchor_seconds the play head was at anchor_quarter, and a bar started at bar_start_quarter.
inline Grid make_constant_grid(double bpm, int numerator, int denominator, double anchor_seconds, double anchor_quarter,
                               double bar_start_quarter, double clip_start, double clip_seconds) {
  if (!(bpm >= 10 && bpm <= 1000) || numerator < 1 || numerator > 64 || denominator < 1 || denominator > 64) return {};
  if (!std::isfinite(anchor_seconds) || !std::isfinite(anchor_quarter) || !std::isfinite(bar_start_quarter)) return {};
  // shift the signature to the bar boundary nearest quarter 0 so bar numbers match the host's
  const double bl = numerator * 4.0 / std::max(1, denominator);
  const double sig_q = bar_start_quarter - std::floor(bar_start_quarter / bl + 1e-9) * bl;
  return make_grid({{anchor_seconds, anchor_quarter}, {anchor_seconds + 60.0 / bpm, anchor_quarter + 1}},
                   {{numerator, denominator, sig_q}}, clip_start, clip_seconds);
}

}  // namespace tonebox
