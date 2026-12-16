// ltecal: measure the AD9361's reference-oscillator (XO) error against LTE base stations,
// and optionally correct it.
//
// LTE eNodeBs must hold their carrier within +-0.05 ppm and are usually GPS-locked, so they
// make a good frequency reference where GSM (kalibrate) is gone, e.g. North America.
//
// Method, at 1.92 MSPS (the 128-point OFDM grid of the central 6 resource blocks):
//  1. Scan the 100 kHz carrier raster of the chosen bands. At each frequency, look for the
//     primary synchronisation signal (PSS, 3 Zadoff-Chu roots) with an FFT correlator over a
//     grid of coarse frequency offsets wide enough for the crystal's tolerance. A cell counts
//     when its PSS shows up twice, 5 ms apart.
//  2. On each cell found, record ~200 ms and measure the residual offset from the cyclic
//     prefix of every OFDM symbol (unambiguous to +-7.5 kHz), re-acquiring the PSS timing
//     every 5 ms (the sample clock drifts too), then refine it with the PSS phase from one
//     half-frame to the next.
//  3. The crystal error is -offset/carrier. With --apply, write the corrected XO frequency
//     to the AD9361 driver and measure the best cell again to confirm.
//
// Output: one line per event, for scripts (api_controller.sh turns them into MQTT topics):
//   XO now=<Hz>
//   PROGRESS done=<n> total=<n> freq=<MHz>
//   CELL freq=<MHz> band=<n> nid2=<0..2> corr=<0..1> cfo_hz=<Hz> ppm=<ppm> std_ppm=<ppm>
//   RESULT ppm=<ppm> cells=<n> spread_ppm=<ppm> xo_now=<Hz> xo_new=<Hz>
//   APPLIED xo=<Hz>      VERIFY ppm=<ppm>      NONE <why>      ERROR <why>
#include "dsp/fft.h"
#include "sdr/SdrDevice.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

using cf = std::complex<float>;
using cd = std::complex<double>;

namespace {

constexpr double FS = 1.92e6;     // LTE 1.4 MHz numerology
constexpr int NSYM = 128;         // OFDM useful length at FS
constexpr int HALF = 9600;        // 5 ms half-frame (one PSS each)
constexpr int SLOT = 960;         // 0.5 ms, 7 symbols with normal CP (10 + 6 x 9 samples)
constexpr int PSS_IN_HALF = 832;  // the PSS (last symbol of slot 0) starts this far into its half-frame
constexpr int BLOCK = 20480;      // samples per RX refill: 10.7 ms, enough for two PSS
constexpr int L = 4096;           // correlator FFT size
constexpr double BIN = FS / L;    // 468.75 Hz
constexpr int SHIFT_STEP = 9;     // coarse offset grid: 9 bins = 4.2 kHz (< 0.4 dB loss)
constexpr float THRESH = 0.16f;   // normalised PSS correlation for a detection
constexpr float THRESH2 = 0.11f;  // ... and for its repeat 5 ms away

struct Band { int id; double lo, hi; };
// Downlink ranges (MHz) of FDD bands below 2.7 GHz. TDD bands use a different PSS position.
const Band BANDS[] = {
  {71, 617, 652}, {12, 729, 746}, {13, 746, 756}, {14, 758, 768}, {28, 758, 803}, {20, 791, 821},
  {26, 859, 869}, {5, 869, 894}, {8, 925, 960}, {3, 1805, 1880}, {2, 1930, 1990}, {25, 1930, 1995},
  {4, 2110, 2155}, {66, 2110, 2200}, {1, 2110, 2170}, {7, 2620, 2690},
};

// Common carrier centres (MHz), tried before the rest of the raster so a scan usually
// finds enough cells in seconds: US/Canada (Verizon 13, FirstNet 14, AT&T/T-Mobile 12,
// band 5 and 71 blocks), then European and Asia-Pacific ones.
const double LIKELY[] = {
  751.0, 763.0, 731.5, 739.0, 737.5, 734.0, 742.0, 744.0, 881.5, 876.5, 885.0, 887.5, 891.5, 871.5,
  627.5, 632.5, 634.5, 637.5, 642.5, 647.5, 2115.0, 2125.0, 2140.0, 2145.0, 2120.0, 1935.0, 1945.0,
  1950.0, 1965.0, 1975.0, 1982.5, 796.0, 806.0, 816.0, 937.5, 947.5, 955.0, 773.0, 783.0, 793.0,
  1815.0, 1835.0, 1850.0, 1870.0, 2132.5, 2152.5, 2160.0, 2630.0, 2655.0, 2680.0,
};

volatile std::sig_atomic_t g_stop = 0;
void onSignal(int) { g_stop = 1; }

double nowSec() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Time-domain PSS for N_ID_2 = 0..2 (3GPP 36.211 6.11.1), unit energy.
std::vector<cf> pssTime(int nid2) {
  static const int U[3] = {25, 29, 34};
  std::vector<cd> X(NSYM, cd(0, 0));
  for (int n = 0; n < 62; n++) {
    double a = n <= 30 ? -M_PI * U[nid2] * n * (n + 1) / 63.0 : -M_PI * U[nid2] * (n + 1) * (n + 2) / 63.0;
    int k = n <= 30 ? n - 31 : n - 30;    // subcarriers -31..-1, +1..+31 (DC unused)
    X[(k + NSYM) % NSYM] = std::polar(1.0, a);
  }
  std::vector<cf> x(NSYM);
  double e = 0;
  std::vector<cd> tmp(NSYM);
  for (int t = 0; t < NSYM; t++) {
    cd s = 0;
    for (int b = 0; b < NSYM; b++)
      if (X[b] != cd(0, 0)) s += X[b] * std::polar(1.0, 2 * M_PI * b * t / NSYM);
    tmp[t] = s;
    e += std::norm(s);
  }
  for (int t = 0; t < NSYM; t++) x[t] = cf(tmp[t] / std::sqrt(e));
  return x;
}

struct Hit { float metric = 0; int t = -1; int nid2 = -1; int shift = 0; };

class Correlator {
public:
  Correlator() : fft_(L) {
    for (int n = 0; n < 3; n++) {
      pss_[n] = pssTime(n);
      std::vector<cf> b(L, cf(0, 0));
      std::copy(pss_[n].begin(), pss_[n].end(), b.begin());
      fft_.forward(b.data());
      for (auto& v : b) v = std::conj(v);
      P_[n] = std::move(b);
    }
  }

  // Strongest normalised PSS correlation in x over all roots and coarse offsets.
  // all_out (optional): best hit of every (root, offset) pair, strongest first.
  Hit search(const std::vector<cf>& x, int max_shift, std::vector<Hit>* all_out = nullptr) {
    const int n = (int)x.size();
    std::vector<double> cum(n + 1, 0.0);
    for (int i = 0; i < n; i++) cum[i + 1] = cum[i] + std::norm(x[i]);
    Hit best;
    std::vector<Hit> all;
    std::vector<cf> X(L), Y(L);
    for (int start = 0; start + NSYM <= n; start += L - NSYM + 1) {
      for (int i = 0; i < L; i++) X[i] = start + i < n ? x[start + i] : cf(0, 0);
      fft_.forward(X.data());
      const int valid = std::min(L - NSYM + 1, n - NSYM + 1 - start);
      for (int nid2 = 0; nid2 < 3; nid2++) {
        const cf* P = P_[nid2].data();
        int idx = 0;
        for (int s = -max_shift; s <= max_shift; s += SHIFT_STEP, idx++) {
          // Y = X shifted down s bins (removes an offset of s*BIN) times conj(PSS spectrum)
          for (int k = 0; k < L; k++) Y[k] = X[(k + s + L) % L] * P[k];
          ifft(Y.data());
          const size_t slot = (size_t)nid2 * 1000 + idx;
          if (all.size() <= slot) all.resize(slot + 1);
          for (int t = 0; t < valid; t++) {
            double e = cum[start + t + NSYM] - cum[start + t];
            if (e <= 1e-12) continue;
            float m = (float)(std::norm(Y[t]) / e);
            if (m > all[slot].metric) all[slot] = Hit{m, start + t, nid2, s};
            if (m > best.metric) best = Hit{m, start + t, nid2, s};
          }
        }
      }
    }
    if (all_out) {
      all_out->clear();
      for (auto& h : all)
        if (h.t >= 0) all_out->push_back(h);
      std::sort(all_out->begin(), all_out->end(), [](const Hit& a, const Hit& b) { return a.metric > b.metric; });
    }
    return best;
  }

  // Normalised correlation (and its complex value) at sample t after removing offset f_hz.
  const std::vector<cf>& pss(int nid2) const { return pss_[nid2]; }

  float at(const std::vector<cf>& x, int t, int nid2, double f_hz, cd* c_out = nullptr) const {
    if (t < 0 || t + NSYM > (int)x.size()) return 0;
    cd c = 0;
    double e = 0;
    const double w = -2 * M_PI * f_hz / FS;
    for (int i = 0; i < NSYM; i++) {
      cd v = cd(x[t + i]) * std::polar(1.0, w * (t + i));
      c += v * std::conj(cd(pss_[nid2][i]));
      e += std::norm(v);
    }
    if (c_out) *c_out = c;
    return e > 1e-12 ? (float)(std::norm(c) / e) : 0.f;
  }

private:
  void ifft(cf* x) const {
    for (int i = 0; i < L; i++) x[i] = std::conj(x[i]);
    fft_.forward(x);
    const float k = 1.0f / L;
    for (int i = 0; i < L; i++) x[i] = std::conj(x[i]) * k;
  }
  dsp::FFT fft_;
  std::vector<cf> pss_[3], P_[3];
};

// Strongest normalised PSS correlation over the first half-frame of x after removing f_hz.
float bestPssMetric(const std::vector<cf>& pss, const std::vector<cf>& x, double f_hz) {
  const int n = std::min<int>((int)x.size(), HALF + NSYM + 4);
  std::vector<cf> y(n);
  const double w = -2 * M_PI * f_hz / FS;
  for (int i = 0; i < n; i++) y[i] = cf(cd(x[i]) * std::polar(1.0, w * i));
  float best = 0;
  double e = 0;
  for (int i = 0; i < NSYM; i++) e += std::norm(y[i]);
  for (int t = 0; t + NSYM <= n; t++) {
    if (t) e += std::norm(y[t + NSYM - 1]) - std::norm(y[t - 1]);
    cf c = 0;
    for (int i = 0; i < NSYM; i++) c += y[t + i] * std::conj(pss[i]);
    if (e > 1e-12) best = std::max(best, (float)(std::norm(c) / e));
  }
  return best;
}

struct Measurement {
  bool ok = false;
  double cfo_hz = 0;    // carrier offset seen at baseband (tower - our LO)
  double std_hz = 0;    // 1-sigma uncertainty estimate
  int halves = 0;
};

// Fine offset of a detected cell. x: contiguous capture; nid2 / coarse_hz from the detector.
Measurement measure(const Correlator& cor, const std::vector<cf>& xin, int nid2, double coarse_hz) {
  Measurement r;
  const int n = (int)xin.size();
  // Remove the coarse offset once, with a phase that follows the absolute sample index.
  std::vector<cf> x(n);
  {
    const double w = -2 * M_PI * coarse_hz / FS;
    for (int i = 0; i < n; i++) x[i] = cf(cd(xin[i]) * std::polar(1.0, w * i));
  }
  // First PSS in the first half-frame.
  int pos = -1;
  float bm = 0;
  for (int t = 0; t <= HALF && t + NSYM <= n; t++) {
    float m = cor.at(x, t, nid2, 0);
    if (m > bm) { bm = m; pos = t; }
  }
  if (pos < 0 || bm < THRESH2) return r;

  cd R = 0;                            // cyclic-prefix correlation, all symbols
  std::vector<double> per_half;        // CP estimate of each half-frame
  std::vector<std::pair<double, cd>> pss_c;   // (sample index, PSS correlation)
  for (; pos + NSYM + 2 < n; pos += HALF) {
    // Re-acquire the timing (the sample clock drifts with the same crystal error).
    int bt = pos;
    float best = -1;
    cd bc = 0;
    for (int d = -2; d <= 2; d++) {
      cd c;
      float m = cor.at(x, pos + d, nid2, 0, &c);
      if (m > best) { best = m; bt = pos + d; bc = c; }
    }
    pos = bt;
    if (best < THRESH2 * 0.5f) continue;
    pss_c.push_back({(double)pos, bc});
    const int hs = pos - PSS_IN_HALF;
    if (hs < 0 || hs + HALF + NSYM > n) continue;
    cd Rh = 0;
    for (int s = 0; s < 10; s++) {
      for (int l = 0; l < 7; l++) {
        const int cp_start = hs + s * SLOT + (l == 0 ? 0 : 138 + (l - 1) * 137);
        const int cpl = l == 0 ? 10 : 9;
        for (int k = 2; k < cpl; k++)   // skip the first CP samples: delay spread
          Rh += cd(x[cp_start + k]) * std::conj(cd(x[cp_start + k + NSYM]));
      }
    }
    R += Rh;
    per_half.push_back(-std::arg(Rh) * FS / (2 * M_PI * NSYM));
  }
  if (per_half.size() < 4) return r;
  double cp_hz = -std::arg(R) * FS / (2 * M_PI * NSYM);
  double mean = 0, var = 0;
  for (double v : per_half) mean += v;
  mean /= per_half.size();
  for (double v : per_half) var += (v - mean) * (v - mean);
  var /= (per_half.size() - 1);
  double cp_std = std::sqrt(var / per_half.size());

  // Refine with the PSS phase from one half-frame to the next (ambiguous at 200 Hz, which
  // the cyclic-prefix estimate resolves when it is good to a few tens of Hz).
  double fine = cp_hz, fine_std = cp_std;
  if (pss_c.size() >= 8 && cp_std < 25) {
    std::vector<double> tt, ph;
    double prev = 0;
    for (size_t i = 0; i < pss_c.size(); i++) {
      double t = pss_c[i].first;
      double p = std::arg(pss_c[i].second * std::polar(1.0, -2 * M_PI * cp_hz * t / FS));
      if (i) {
        while (p - prev > M_PI) p -= 2 * M_PI;
        while (p - prev < -M_PI) p += 2 * M_PI;
      }
      prev = p;
      tt.push_back(t / FS);
      ph.push_back(p);
    }
    // least-squares slope
    double mt = 0, mp = 0;
    for (size_t i = 0; i < tt.size(); i++) { mt += tt[i]; mp += ph[i]; }
    mt /= tt.size(); mp /= ph.size();
    double sxx = 0, sxy = 0;
    for (size_t i = 0; i < tt.size(); i++) { sxx += (tt[i] - mt) * (tt[i] - mt); sxy += (tt[i] - mt) * (ph[i] - mp); }
    double slope = sxy / sxx;                       // rad/s
    double res = 0;
    for (size_t i = 0; i < tt.size(); i++) { double e = ph[i] - (mp + slope * (tt[i] - mt)); res += e * e; }
    double sig = std::sqrt(res / (tt.size() - 2));  // rad
    double delta = slope / (2 * M_PI);
    double delta_std = sig / std::sqrt(sxx) / (2 * M_PI);
    if (std::fabs(delta) < 60 && delta_std < cp_std) { fine = cp_hz + delta; fine_std = delta_std; }
  }
  // The coarse grid leaves at most ~2.2 kHz; more means this was a false (aliased) peak.
  r.ok = std::fabs(fine) < 3000 && fine_std < 60;
  r.cfo_hz = coarse_hz + fine;
  r.std_hz = fine_std;
  r.halves = (int)per_half.size();
  return r;
}

// Synthetic LTE-like downlink (random QPSK on 120 subcarriers, normal CP, PSS in the last
// symbol of slots 0 and 10) with a known carrier offset and noise, to check the detector
// and the measurement without a radio.
std::vector<cf> synthLte(int nid2, double cfo_hz, double snr_db, int nsamp, int start_off) {
  dsp::FFT f(NSYM);
  std::vector<cf> pss = pssTime(nid2);
  std::vector<cf> x;
  unsigned rng = 12345;
  auto urand = [&]() { rng = rng * 1103515245u + 12345u; return (rng >> 8) / 16777216.0; };
  for (int slot = 0; (int)x.size() < nsamp + start_off + SLOT; slot++) {
    for (int l = 0; l < 7; l++) {
      std::vector<cf> sym(NSYM);
      if (l == 6 && slot % 10 == 0) {
        for (int i = 0; i < NSYM; i++) sym[i] = pss[i] * std::sqrt((float)NSYM) * 0.7f;
      } else {
        std::vector<cf> X(NSYM, cf(0, 0));
        for (int k = -60; k <= 60; k++) {
          if (!k) continue;
          X[(k + NSYM) % NSYM] = cf(urand() < 0.5 ? -1.f : 1.f, urand() < 0.5 ? -1.f : 1.f) * 0.7071f;
        }
        for (auto& v : X) v = std::conj(v);
        f.forward(X.data());
        for (int i = 0; i < NSYM; i++) sym[i] = std::conj(X[i]) / std::sqrt((float)NSYM);
      }
      const int cpl = l == 0 ? 10 : 9;
      for (int i = NSYM - cpl; i < NSYM; i++) x.push_back(sym[i]);
      x.insert(x.end(), sym.begin(), sym.end());
    }
  }
  std::vector<cf> out(nsamp);
  const double nsd = std::pow(10.0, -snr_db / 20.0);
  for (int i = 0; i < nsamp; i++) {
    double u1 = std::max(urand(), 1e-12), u2 = urand();
    double r = nsd * std::sqrt(-std::log(u1));   // complex Gaussian, unit variance per sample
    cd nz = std::polar(r, 2 * M_PI * u2);
    out[i] = cf(cd(x[i + start_off]) * std::polar(0.3, 2 * M_PI * cfo_hz * i / FS) + nz * 0.3);
  }
  return out;
}

// The PSS (a Zadoff-Chu sequence) trades frequency offset for timing: an offset a couple
// of subcarriers off can still correlate well. Try the strongest few (root, offset) pairs
// and keep the one whose fine measurement is self-consistent.
bool detectAndMeasure(const Correlator& cor_c, const std::vector<cf>& det, const std::vector<cf>& cap,
                      int max_shift, Hit* hit, Measurement* meas) {
  Correlator& cor = const_cast<Correlator&>(cor_c);
  std::vector<Hit> all;
  Hit best = cor.search(det, max_shift, &all);
  if (best.metric < THRESH) return false;
  bool found = false;
  int tried = 0;
  for (const Hit& h : all) {
    if (h.metric < std::max(THRESH, 0.6f * best.metric) || tried >= 4) break;
    tried++;
    // its repeat 5 ms later (or earlier) must be there too
    const double coarse = h.shift * BIN;
    int t2 = h.t + HALF + NSYM <= (int)det.size() ? h.t + HALF : h.t - HALF;
    float m2 = 0;
    for (int d = -2; d <= 2; d++) m2 = std::max(m2, cor.at(det, t2 + d, h.nid2, coarse));
    if (m2 < THRESH2) continue;
    Measurement m = measure(cor, cap, h.nid2, coarse);
    if (!m.ok) continue;
    // The cyclic prefix only knows the offset modulo one subcarrier (15 kHz), and the PSS
    // half-correlates a few subcarriers off: a carrier 100-300 kHz away can pass as a clean
    // cell. Check whole-subcarrier alternatives; the true one correlates best.
    const float m0 = bestPssMetric(cor.pss(h.nid2), cap, m.cfo_hz);
    bool alias = false;
    for (int k = -15; k <= 15 && !alias; k++)
      if (k && bestPssMetric(cor.pss(h.nid2), cap, m.cfo_hz + k * 15000.0) > m0 * 1.05f) alias = true;
    if (alias) continue;
    if (!found || m.std_hz < meas->std_hz) { *hit = h; *meas = m; found = true; }
  }
  return found;
}

int selftest() {
  Correlator cor;
  int fails = 0;
  const double cfos[] = {0, 1234.5, -7321.0, 18000.0, -23456.7};
  const double snrs[] = {10, 3, 0};
  for (double snr : snrs) {
    for (double cfo : cfos) {
      for (int nid2 = 0; nid2 < 3; nid2++) {
        std::vector<cf> det = synthLte(nid2, cfo, snr, BLOCK, 3000 + 777 * nid2);
        std::vector<cf> cap = synthLte(nid2, cfo, snr, BLOCK * 19, 3000 + 777 * nid2);
        Hit h;
        Measurement m;
        bool got = detectAndMeasure(cor, det, cap, (int)std::ceil(30e-6 * 880e6 / BIN), &h, &m);
        bool ok = got && h.nid2 == nid2 && std::fabs(m.cfo_hz - cfo) < 20;
        if (!ok) fails++;
        printf("SELFTEST snr=%.0f cfo=%.1f nid2=%d -> det=%.2f nid2=%d coarse=%.0f meas=%.2f std=%.2f %s\n", snr, cfo,
               nid2, h.metric, h.nid2, h.shift * BIN, m.cfo_hz, m.std_hz, ok ? "ok" : "FAIL");
      }
    }
  }
  printf("SELFTEST %s (%d failures)\n", fails ? "FAILED" : "passed", fails);
  return fails ? 1 : 0;
}

void usage(const char* p) {
  fprintf(stderr,
          "usage: %s [--bands 5,13,12,14,71] [--freq MHz]... [--max-cells N] [--time-limit s]\n"
          "          [--meas-ms ms] [--gain dB|agc] [--ppm-range ppm] [--apply] [-u uri]\n"
          "Measure the AD9361 XO error against LTE base stations. Default bands: 5,13,12,14,71 (US).\n",
          p);
}

int bandOf(double mhz) {
  for (const Band& b : BANDS)
    if (mhz >= b.lo && mhz <= b.hi) return b.id;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  std::vector<int> bands = {5, 13, 12, 14, 71};
  std::vector<double> freqs;
  int max_cells = 4;
  double time_limit = 300, meas_ms = 200, ppm_range = 20;
  double gain = 40;
  bool apply = false, verbose = false;
  std::string uri = "local:", dump;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) { usage(argv[0]); exit(2); }
      return argv[++i];
    };
    if (a == "--bands") {
      bands.clear();
      std::string s = next();
      for (size_t p = 0; p < s.size();) {
        size_t q = s.find(',', p);
        if (q == std::string::npos) q = s.size();
        if (q > p) bands.push_back(atoi(s.substr(p, q - p).c_str()));
        p = q + 1;
      }
    } else if (a == "--freq") freqs.push_back(atof(next()));
    else if (a == "--max-cells") max_cells = std::max(1, atoi(next()));
    else if (a == "--time-limit") time_limit = atof(next());
    else if (a == "--meas-ms") meas_ms = std::max(60.0, atof(next()));
    else if (a == "--ppm-range") ppm_range = std::max(2.0, atof(next()));
    else if (a == "--gain") { std::string g = next(); gain = g == "agc" ? -100 : atof(g.c_str()); }
    else if (a == "--apply") apply = true;
    else if (a == "-v" || a == "--verbose") verbose = true;
    else if (a == "--selftest") return selftest();
    else if (a == "--file") {   // analyse a --dump recording: --file path MHz
      const char* path = next();
      double mhz = atof(next());
      FILE* f = fopen(path, "rb");
      if (!f) { printf("ERROR cannot read %s\n", path); return 1; }
      std::vector<cf> cap;
      cf buf[4096];
      size_t n;
      while ((n = fread(buf, sizeof(cf), 4096, f)) > 0) cap.insert(cap.end(), buf, buf + n);
      fclose(f);
      Correlator cor;
      std::vector<cf> det(cap.begin(), cap.begin() + std::min<size_t>(cap.size(), BLOCK));
      const int max_shift = (int)std::ceil(ppm_range * 1e-6 * mhz * 1e6 / BIN);
      std::vector<Hit> all;
      Hit b = cor.search(det, max_shift, &all);
      printf("FILE best metric=%.3f nid2=%d t=%d coarse=%.0f (max_shift=%d)\n", b.metric, b.nid2, b.t, b.shift * BIN, max_shift);
      for (size_t i = 0; i < all.size() && i < 5; i++)
        printf("  cand metric=%.3f nid2=%d t=%d coarse=%.0f\n", all[i].metric, all[i].nid2, all[i].t, all[i].shift * BIN);
      Hit h; Measurement m;
      if (detectAndMeasure(cor, det, cap, max_shift, &h, &m))
        printf("CELL nid2=%d cfo_hz=%.2f ppm=%.4f std_hz=%.2f halves=%d\n", h.nid2, m.cfo_hz, -m.cfo_hz / (mhz * 1e6) * 1e6, m.std_hz, m.halves);
      else printf("NONE\n");
      return 0;
    }
    else if (a == "--dump") dump = next();   // with --freq: save 200 ms of cf32 samples
    else if (a == "-u") uri = next();
    else { usage(argv[0]); return a == "-h" || a == "--help" ? 0 : 2; }
  }
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);

  // Frequencies to try: explicit ones, else the 100 kHz raster of each band (centres at
  // least 0.7 MHz in from the band edges), in the order given, without repeats.
  std::vector<double> plan;
  size_t n_likely = 0;   // plan[0..n_likely) are the common carrier centres
  {
    std::set<long> seen;
    auto add = [&](double mhz) {
      long k = std::lround(mhz * 10);
      if (seen.insert(k).second) plan.push_back(k / 10.0);
    };
    if (!freqs.empty()) {
      for (double f : freqs) add(f);
    } else {
      for (double f : LIKELY) {
        for (int id : bands)
          for (const Band& b : BANDS)
            if (b.id == id && f >= b.lo + 0.7 && f <= b.hi - 0.7) add(f);
      }
      n_likely = plan.size();
      for (int id : bands) {
        bool known = false;
        for (const Band& b : BANDS) {
          if (b.id != id) continue;
          known = true;
          for (long k = std::lround((b.lo + 0.7) * 10); k <= std::lround((b.hi - 0.7) * 10); k++) add(k / 10.0);
        }
        if (!known) printf("ERROR unknown band %d\n", id);
      }
    }
  }
  if (plan.empty()) { printf("ERROR nothing to scan\n"); return 2; }

  sdr::SdrDevice dev;
  sdr::SdrConfig cfg;
  cfg.uri = uri;
  cfg.sample_rate = FS;
  cfg.if_offset = 0;
  cfg.rf_bandwidth = 1.4e6;
  cfg.rx_gain_db = gain;
  cfg.rx_block = BLOCK;
  cfg.kernel_buffers = 2;
  std::string err;
  if (!dev.open(cfg, err)) { printf("ERROR %s\n", err.c_str()); return 1; }
  const long long xo_now = dev.xoCorrection();
  printf("XO now=%lld\n", xo_now);
  if (xo_now <= 0) { printf("ERROR cannot read xo_correction\n"); return 1; }

  Correlator cor;
  std::vector<cf> blk, cap;
  auto tune = [&](double mhz) -> bool {
    if (!dev.setFrequency(mhz * 1e6)) return false;
    // Drop what was queued before the retune (kernel buffers + the one being filled).
    for (int i = 0; i < 3; i++)
      if (!dev.readBlock(blk)) return false;
    return true;
  };
  // Contiguous capture. flush: first drop the blocks queued while we were busy (the DMA
  // overruns while the detector runs, so they end in a gap).
  auto capture = [&](int nblocks, bool flush = false) -> bool {
    for (int i = 0; flush && i < 3; i++)
      if (!dev.readBlock(blk)) return false;
    cap.clear();
    for (int i = 0; i < nblocks; i++) {
      if (!dev.readBlock(blk)) return false;
      cap.insert(cap.end(), blk.begin(), blk.end());
    }
    return true;
  };

  if (!dump.empty()) {
    if (!tune(plan[0]) || !capture(19)) { printf("ERROR RX read failed\n"); return 1; }
    FILE* f = fopen(dump.c_str(), "wb");
    if (!f) { printf("ERROR cannot write %s\n", dump.c_str()); return 1; }
    fwrite(cap.data(), sizeof(cf), cap.size(), f);
    fclose(f);
    double pw = 0;
    for (auto& v : cap) pw += std::norm(v);
    printf("DUMP %s freq=%.1f samples=%zu power_dbfs=%.1f\n", dump.c_str(), plan[0], cap.size(),
           10 * std::log10(pw / cap.size() + 1e-20));
    return 0;
  }

  struct Cell { double mhz; int nid2; float corr; double cfo, ppm, std_ppm; };
  std::vector<Cell> cells;
  // Snapshot of the cells for scripts: CELLS [{...},...]
  auto printCells = [&]() {
    std::string j = "[";
    char b[256];
    for (size_t k = 0; k < cells.size(); k++) {
      const Cell& c = cells[k];
      snprintf(b, sizeof b, "%s{\"freq\":%.1f,\"band\":%d,\"nid2\":%d,\"corr\":%.2f,\"cfo_hz\":%.1f,\"ppm\":%.4f,\"std_ppm\":%.4f}",
               k ? "," : "", c.mhz, bandOf(c.mhz), c.nid2, c.corr, c.cfo, c.ppm, c.std_ppm);
      j += b;
    }
    printf("CELLS %s]\n", j.c_str());
  };
  const double t0 = nowSec();
  const int meas_blocks = (int)std::ceil(meas_ms * 1e-3 * FS / BLOCK);
  for (size_t i = 0; i < plan.size() && !g_stop; i++) {
    const double mhz = plan[i];
    // Enough once the common centres are done and three or more cells agree.
    if (i >= n_likely && cells.size() >= 3) {
      double lo = 1e9, hi = -1e9;
      for (auto& c : cells) { lo = std::min(lo, c.ppm); hi = std::max(hi, c.ppm); }
      if (hi - lo < 0.1) break;
    }
    // Skip the raster right beside a strong cell already measured: tuned a few 100 kHz off
    // a carrier, its PSS still half-correlates (Zadoff-Chu offset/timing ambiguity).
    bool near = false;
    for (auto& c : cells)
      if (std::fabs(c.mhz - mhz) < 0.95 && c.corr >= 0.5f) near = true;
    if (near) continue;
    if (nowSec() - t0 > time_limit) { printf("NONE time limit reached\n"); break; }
    if (i % 10 == 0) printf("PROGRESS done=%zu total=%zu freq=%.1f\n", i, plan.size(), mhz);
    if (!tune(mhz) || !capture(1)) { printf("ERROR RX read failed\n"); return 1; }
    const int max_shift = (int)std::ceil(ppm_range * 1e-6 * mhz * 1e6 / BIN);
    Hit first = cor.search(cap, max_shift);
    if (verbose) {
      double pw = 0;
      for (auto& v : cap) pw += std::norm(v);
      printf("TRY freq=%.1f samples=%zu power_dbfs=%.1f best=%.3f nid2=%d t=%d coarse=%.0f\n", mhz, cap.size(),
             10 * std::log10(pw / std::max<size_t>(1, cap.size()) + 1e-20), first.metric, first.nid2, first.t, first.shift * BIN);
    }
    if (first.metric < THRESH) continue;
    std::vector<cf> det = cap;
    if (!capture(meas_blocks, true)) { printf("ERROR RX read failed\n"); return 1; }
    Hit h;
    Measurement m;
    if (!detectAndMeasure(cor, det, cap, max_shift, &h, &m)) {
      if (verbose) printf("TRY freq=%.1f detected but not measured\n", mhz);
      continue;
    }
    Cell c{mhz, h.nid2, h.metric, m.cfo_hz, -m.cfo_hz / (mhz * 1e6) * 1e6, m.std_hz / (mhz * 1e6) * 1e6};
    // A real cell measures to ~0.001 ppm and within the crystal's range; aliases do not.
    if (std::fabs(c.ppm) > ppm_range || c.std_ppm > 0.02) {
      if (verbose) printf("TRY freq=%.1f rejected ppm=%.3f std_ppm=%.4f\n", mhz, c.ppm, c.std_ppm);
      continue;
    }
    // One carrier seen from neighbouring raster points: keep its best-correlating one.
    bool merged = false;
    for (auto& o : cells) {
      if (std::fabs(o.mhz - c.mhz) < 0.95) {
        if (c.corr > o.corr) o = c;
        merged = true;
      }
    }
    if (!merged) cells.push_back(c);
    printf("CELL freq=%.1f band=%d nid2=%d corr=%.2f cfo_hz=%.1f ppm=%.4f std_ppm=%.4f\n", c.mhz, bandOf(c.mhz),
           c.nid2, c.corr, c.cfo, c.ppm, c.std_ppm);
    printCells();
    if ((int)cells.size() >= max_cells) break;
  }
  if (!g_stop) printf("PROGRESS done=%zu total=%zu freq=0\n", plan.size(), plan.size());
  if (g_stop) { printf("NONE stopped\n"); return 3; }
  if (cells.empty()) { printf("NONE no LTE cells found\n"); return 2; }

  auto median = [](std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.size() % 2 ? v[v.size() / 2] : 0.5 * (v[v.size() / 2 - 1] + v[v.size() / 2]);
  };
  std::vector<double> p;
  for (auto& c : cells) p.push_back(c.ppm);
  // Drop cells that disagree with the rest (a misdetection, or a badly-kept small cell).
  if (p.size() >= 3) {
    const double m0 = median(p);
    std::vector<Cell> keep;
    for (auto& c : cells) {
      if (std::fabs(c.ppm - m0) <= 0.3) keep.push_back(c);
      else printf("DROP freq=%.1f ppm=%.4f (median %.4f)\n", c.mhz, c.ppm, m0);
    }
    if (keep.size() != cells.size()) { cells = keep; printCells(); }
    p.clear();
    for (auto& c : cells) p.push_back(c.ppm);
  }
  std::sort(p.begin(), p.end());
  const double med = median(p);
  const double spread = p.back() - p.front();
  // The driver assumes the reference is xo_now; it is really xo_now * (1 + error).
  const long long xo_new = std::llround(xo_now * (1.0 + med * 1e-6));
  printf("RESULT ppm=%.4f cells=%zu spread_ppm=%.4f xo_now=%lld xo_new=%lld\n", med, cells.size(), spread, xo_now,
         xo_new);

  if (apply) {
    if (!dev.setXoCorrection(xo_new)) { printf("ERROR cannot write xo_correction\n"); return 1; }
    printf("APPLIED xo=%lld\n", dev.xoCorrection());
    // Confirm on the strongest cell.
    const Cell* b = &cells[0];
    for (auto& c : cells)
      if (c.corr > b->corr) b = &c;
    if (tune(b->mhz) && capture(meas_blocks)) {
      const int max_shift = (int)std::ceil(3.0 * 1e-6 * b->mhz * 1e6 / BIN) + SHIFT_STEP;
      Hit h = cor.search(std::vector<cf>(cap.begin(), cap.begin() + std::min<size_t>(cap.size(), BLOCK)), max_shift);
      if (h.metric >= THRESH2) {
        Measurement m = measure(cor, cap, h.nid2, h.shift * BIN);
        if (m.ok) printf("VERIFY ppm=%.4f freq=%.1f\n", -m.cfo_hz / (b->mhz * 1e6) * 1e6, b->mhz);
      }
    }
  }
  return 0;
}
