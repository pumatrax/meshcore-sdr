// Minimal radix-2 complex FFT (sizes 2^5 .. 2^12), precomputed twiddles.
#pragma once
#include <complex>
#include <vector>
#include <cstdint>

namespace dsp {

using cf = std::complex<float>;

class FFT {
public:
  explicit FFT(int n);
  int size() const { return n_; }
  // in-place forward transform
  void forward(cf* x) const;
private:
  int n_, log2n_;
  std::vector<cf> tw_;
  std::vector<uint32_t> rev_;
};

}  // namespace dsp
