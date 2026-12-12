// Small in-place radix-2 FFT (complex), enough for Tonebox's STFTs. Size must be a power of two.
#pragma once
#include <cmath>
#include <complex>
#include <vector>

namespace tonebox::detail {

class FFT {
 public:
  explicit FFT(int n) : n_(n), rev_(size_t(n)), tw_(size_t(n / 2)) {
    int bits = 0; while ((1 << bits) < n) ++bits;
    for (int i = 0; i < n; ++i) {
      int r = 0; for (int b = 0; b < bits; ++b) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
      rev_[size_t(i)] = r;
    }
    for (int k = 0; k < n / 2; ++k) tw_[size_t(k)] = std::polar(1.0, -2 * M_PI * k / n);
  }
  int size() const { return n_; }
  // forward: X[k] = sum x[n] e^{-2 pi i kn/N}; inverse includes the 1/N
  void run(std::vector<std::complex<double>>& x, bool inverse) const {
    for (int i = 0; i < n_; ++i) if (i < rev_[size_t(i)]) std::swap(x[size_t(i)], x[size_t(rev_[size_t(i)])]);
    for (int len = 2; len <= n_; len <<= 1) {
      const int half = len / 2, step = n_ / len;
      for (int i = 0; i < n_; i += len)
        for (int k = 0; k < half; ++k) {
          std::complex<double> w = tw_[size_t(k * step)]; if (inverse) w = std::conj(w);
          auto u = x[size_t(i + k)], v = x[size_t(i + k + half)] * w;
          x[size_t(i + k)] = u + v; x[size_t(i + k + half)] = u - v;
        }
    }
    if (inverse) for (auto& v : x) v /= double(n_);
  }

 private:
  int n_;
  std::vector<int> rev_;
  std::vector<std::complex<double>> tw_;
};

}  // namespace tonebox::detail
