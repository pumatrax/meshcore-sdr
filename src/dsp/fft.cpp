#include "fft.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace dsp {

FFT::FFT(int n) : n_(n), log2n_(0) {
  if (n < 2 || (n & (n - 1))) {   // a programming error: the modem only asks for 2^SF sizes
    fprintf(stderr, "FFT size %d is not a power of two\n", n);
    abort();
  }
  while ((1 << log2n_) < n) log2n_++;
  tw_.resize(n / 2);
  for (int k = 0; k < n / 2; k++) {
    double a = -2.0 * M_PI * k / n;
    tw_[k] = cf((float)std::cos(a), (float)std::sin(a));
  }
  rev_.resize(n);
  for (int i = 0; i < n; i++) {
    uint32_t r = 0;
    for (int b = 0; b < log2n_; b++) if (i & (1 << b)) r |= 1u << (log2n_ - 1 - b);
    rev_[i] = r;
  }
}

void FFT::forward(cf* x) const {
  for (int i = 0; i < n_; i++) {
    uint32_t r = rev_[i];
    if (r > (uint32_t)i) std::swap(x[i], x[r]);
  }
  for (int len = 2; len <= n_; len <<= 1) {
    int half = len >> 1, step = n_ / len;
    for (int i = 0; i < n_; i += len) {
      for (int j = 0; j < half; j++) {
        cf t = x[i + j + half] * tw_[j * step];
        cf u = x[i + j];
        x[i + j] = u + t;
        x[i + j + half] = u - t;
      }
    }
  }
}

}  // namespace dsp
