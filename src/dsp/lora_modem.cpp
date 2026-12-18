#include "lora_modem.h"
#include <complex>
#include <algorithm>
#include <cmath>
#include <deque>

namespace lora {

static constexpr int OS = 4;  // receiver oversampling (samples per chip)

// ------------------------------------------------------------------ helpers
static std::vector<cf> makeUpchirp(int N) {
  std::vector<cf> u(N);
  for (int n = 0; n < N; n++) {
    double ph = M_PI * ((double)n * n / N - n);
    u[n] = cf((float)std::cos(ph), (float)std::sin(ph));
  }
  return u;
}

// ------------------------------------------------------------------ modulator
Modulator::Modulator(const Params& p, double fs, double f_off) : p_(p), fs_(fs), foff_(f_off) {}

double Modulator::frameSeconds(int len) const {
  int nsym = symbolCount(len, p_.cr, p_.crc, p_);
  return (p_.preamble + 4.25 + p_.extraSyncSymbols() + nsym) * p_.symbolTime();
}

// ModStream: the frame's symbol list, then samples generated on demand. Within a symbol the
// frequency rises (or falls) linearly with the sample index until it wraps, so each sample
// follows from the last by two complex multiplies: z[n+1] = z[n]*s[n], s[n+1] = s[n]*r, with s
// and r recomputed exactly at every symbol start and every wrap. This matches a per-sample
// cos/sin of the integrated phase to float precision (checked for SF5-12, 7.8-500 kHz).
ModStream::ModStream(const Params& p, double fs, double f_off, const uint8_t* payload, int len)
    : p_(p), fs_(fs), foff_(f_off) {
  const int N = p_.N();
  std::vector<uint16_t> data = encode(payload, len, p_);
  for (int i = 0; i < p_.preamble; i++) syms_.push_back({0, false, (double)N});
  syms_.push_back({(p_.sync >> 4) * 8, false, (double)N});
  syms_.push_back({(p_.sync & 0xF) * 8, false, (double)N});
  syms_.push_back({0, true, (double)N});
  syms_.push_back({0, true, (double)N});
  syms_.push_back({0, true, N / 4.0});
  for (int i = 0; i < p_.extraSyncSymbols(); i++) syms_.push_back({0, false, (double)N});
  for (uint16_t v : data) syms_.push_back({(int)v, false, (double)N});
  spc_ = fs_ / p_.bw;
  double chips = 0;
  for (auto& s : syms_) chips += s.chips;
  // count exactly as read() steps: a sample belongs to the frame while t < end - 1e-9
  total_ = 0;
  double pos = 0;
  for (auto& s : syms_) {
    double end = pos + s.chips;
    while (total_ / spc_ < end - 1e-9) total_++;
    pos = end;
  }
  (void)chips;
}

size_t ModStream::read(cf* out, size_t max) {
  const int N = p_.N();
  const double bw = p_.bw;
  const double dt = 1.0 / fs_;
  const double df_up = bw / N / spc_;           // Hz per sample along an up-chirp
  size_t n = 0;
  while (n < max && sym_ < syms_.size()) {
    const Sym& s = syms_[sym_];
    double sym_end = chip_pos_ + s.chips;
    double t_chips = sample_idx_ / spc_;        // time of this sample in chips
    if (t_chips >= sym_end - 1e-9) {            // next symbol
      chip_pos_ = sym_end;
      sym_++;
      fresh_ = true;
      continue;
    }
    double c = t_chips - chip_pos_;             // chips into this symbol, 0 <= c < N
    double u = s.down ? c : c + s.v;            // position in the chirp, mod N
    if (u >= N) u -= N;                         // == fmod(c + v, N): c + v < 2N, and exact
    if (fresh_ || u < prev_u_) {                // symbol start or frequency wrap
      double f = (s.down ? (0.5 - u / N) : (u / N - 0.5)) * bw + foff_;
      step_ = std::polar(1.0, 2 * M_PI * f * dt);
      rot_ = std::polar(1.0, 2 * M_PI * (s.down ? -df_up : df_up) * dt);
      z_ /= std::abs(z_);                       // keep |z| = 1 over long frames
      fresh_ = false;
    }
    prev_u_ = u;
    out[n++] = cf((float)z_.real(), (float)z_.imag());
    z_ *= step_;
    step_ *= rot_;
    sample_idx_++;
  }
  return n;
}

std::vector<cf> Modulator::modulate(const uint8_t* payload, int len) {
  ModStream st(p_, fs_, foff_, payload, len);
  std::vector<cf> out(st.totalSamples());
  size_t n = st.read(out.data(), out.size());
  out.resize(n);
  return out;
}

// ------------------------------------------------------------------ sync + demod on a buffer
struct SyncResult {
  bool ok = false;
  int phase = 0;
  double cfo = 0;          // bins (integer + fractional)
  long data0 = 0;          // index (in 1x samples of this phase) of first data symbol
  int pre_len = 0;
  int ref_bin = 0;         // where the (corrected) preamble lands: defines symbol value 0
};

class Demod {
public:
  explicit Demod(const Params& p) : p_(p), N_(p.N()), fft_(p.N()), uc_(makeUpchirp(p.N())), buf_(p.N()) {}

  // peak bin of a window dechirped with conj(up) (or up, if down=true)
  int peak(const cf* z, size_t stride, bool down, float* pmax = nullptr, float* pmean = nullptr) {
    for (int n = 0; n < N_; n++) buf_[n] = z[n * stride] * (down ? uc_[n] : std::conj(uc_[n]));
    fft_.forward(buf_.data());
    int k = 0; float m = -1, sum = 0;
    for (int i = 0; i < N_; i++) {
      float a = std::norm(buf_[i]); sum += a;
      if (a > m) { m = a; k = i; }
    }
    if (pmax) *pmax = m;
    if (pmean) *pmean = (sum - m) / (N_ - 1);
    return k;
  }

  // Synchronise on phase ph of a 4x buffer. z points at y4[ph], stride 4, len1 samples at 1x.
  bool sync(const cf* z, long len1, SyncResult& r) {
    const int N = N_;
    long nwin = len1 / N;
    if (nwin < 8) return false;
    std::vector<int> pk(nwin);
    std::vector<float> q(nwin);
    for (long i = 0; i < nwin; i++) {
      float m, mean;
      pk[i] = peak(z + (size_t)i * N * OS, OS, false, &m, &mean);
      q[i] = m / (mean + 1e-12f);
    }
    // longest run of (almost) equal bins with decent quality
    int best = 0; long bi = -1;
    for (long i = 0; i < nwin;) {
      long j = i;
      while (j + 1 < nwin && q[j + 1] > 4 && ((pk[j + 1] - pk[i] + N) % N <= 1 || (pk[i] - pk[j + 1] + N) % N <= 1)) j++;
      if (q[i] > 4 && j - i + 1 > best) { best = (int)(j - i + 1); bi = i; }
      i = j + 1;
    }
    if (best < 5) return false;
    std::vector<int> hist(N, 0);
    for (long i = bi; i < bi + best; i++) hist[pk[i]]++;
    int ku = (int)(std::max_element(hist.begin(), hist.end()) - hist.begin());
    long t0 = bi * N - ku;
    if (t0 < 0) t0 += N;
    // find the SFD (first window where downchirp energy dominates)
    int kd = -1; long sfd = 0;
    for (int w = 0; w < best + 8; w++) {
      long s = t0 + (long)w * N;
      if (s + N > len1) break;
      float mu, md;
      peak(z + (size_t)s * OS, OS, false, &mu);
      int k = peak(z + (size_t)s * OS, OS, true, &md);
      if (md > 2 * mu) { kd = k; sfd = s; break; }
    }
    if (kd < 0) return false;
    int kdw = kd < N / 2 ? kd : kd - N;
    double c_int = kdw / 2.0;
    long shift = std::lround(c_int);
    t0 += shift; sfd += shift;
    // fractional CFO from preamble phase progression at bin 0 after integer correction
    std::complex<double> acc(0, 0);
    cf prev; bool have = false;
    for (int k = 1; k < best - 2; k++) {
      long s = t0 + (long)k * N;
      if (s < 0 || s + N > len1) continue;
      for (int n = 0; n < N; n++) {
        double ph = -2 * M_PI * c_int * (double)(s + n) / N;
        buf_[n] = z[(size_t)(s + n) * OS] * std::conj(uc_[n]) * cf((float)std::cos(ph), (float)std::sin(ph));
      }
      fft_.forward(buf_.data());
      cf v = buf_[0];
      if (have) acc += std::complex<double>(v * std::conj(prev));
      prev = v; have = true;
    }
    double frac = std::arg(acc) / (2 * M_PI);
    r.ok = true;
    r.cfo = c_int + frac;
    r.data0 = sfd + 2 * N + N / 4 + (long)p_.extraSyncSymbols() * N;
    r.pre_len = best;
    // The preamble *is* symbol 0. Measure where it lands after the same correction used for
    // data symbols, accumulating power over the preamble, and reference data bins to it.
    // This absorbs any +-1 bin integer ambiguity between timing and CFO near half-bin offsets.
    std::vector<float> acc_pw(N, 0.f);
    for (int k = 1; k < best - 2; k++) {
      long s = t0 + (long)k * N;
      if (s < 0 || s + N > len1) continue;
      for (int n = 0; n < N; n++) {
        double ph = -2 * M_PI * r.cfo * (double)(s + n) / N;
        buf_[n] = z[(size_t)(s + n) * OS] * std::conj(uc_[n]) * cf((float)std::cos(ph), (float)std::sin(ph));
      }
      fft_.forward(buf_.data());
      for (int i = 0; i < N; i++) acc_pw[i] += std::norm(buf_[i]);
    }
    r.ref_bin = (int)(std::max_element(acc_pw.begin(), acc_pw.end()) - acc_pw.begin());
    return true;
  }

  // Demodulate count symbols starting at r.data0. Returns false if buffer too short.
  // Tracks the residual offset symbol by symbol: transmitters drift (crystal warming during
  // the packet) and a fraction of a bin is enough to flip symbols, which CR 4/5 cannot correct.
  // A timing slip looks the same after dechirping, so this follows both.
  bool symbols(const cf* z, long len1, const SyncResult& r, int first, int count,
               std::vector<uint16_t>& out, double* snr_lin_acc = nullptr) {
    const int N = N_;
    double trk = 0;                       // residual offset in bins, added to r.cfo
    for (int k = first; k < first + count; k++) {
      long s = r.data0 + (long)k * N;
      if (s < 0 || s + N > len1) return false;
      const double c = r.cfo + trk;
      for (int n = 0; n < N; n++) {
        double ph = -2 * M_PI * c * (double)(s + n) / N;
        buf_[n] = z[(size_t)(s + n) * OS] * std::conj(uc_[n]) * cf((float)std::cos(ph), (float)std::sin(ph));
      }
      fft_.forward(buf_.data());
      int kk = 0; float m = -1, sum = 0;
      for (int i = 0; i < N; i++) { float a = std::norm(buf_[i]); sum += a; if (a > m) { m = a; kk = i; } }
      out.push_back((uint16_t)((kk - r.ref_bin + N) % N));
      float q = m / ((sum - m) / (N - 1) + 1e-12f);
      if (snr_lin_acc) *snr_lin_acc += q;
      // Fractional position of the peak (Jacobsen's estimator), then a gentle loop update.
      if (q > 8) {
        std::complex<double> a(buf_[(kk + N - 1) % N]), b(buf_[kk]), d(buf_[(kk + 1) % N]);
        std::complex<double> den = 2.0 * b - a - d;
        if (std::abs(den) > 1e-12) {
          double delta = std::real((a - d) / den);
          delta = std::max(-0.5, std::min(0.5, delta));
          trk += 0.25 * delta;
        }
      }
    }
    return true;
  }

  int N() const { return N_; }

private:
  Params p_;
  int N_;
  dsp::FFT fft_;
  std::vector<cf> uc_, buf_;
};

// Try all 4 phases: sync + header. Returns best phase result.
static bool syncHeader(Demod& dm, const std::vector<cf>& y4, size_t len4, const Params& p,
                       SyncResult& best, HeaderInfo& hdr, std::vector<uint16_t>& hdr_syms) {
  double best_q = -1;
  for (int ph = 0; ph < OS; ph++) {
    long len1 = (long)((len4 - ph) / OS);
    SyncResult r;
    if (!dm.sync(y4.data() + ph, len1, r)) continue;
    std::vector<uint16_t> hs;
    double q = 0;
    if (!dm.symbols(y4.data() + ph, len1, r, 0, 8, hs, &q)) continue;
    std::vector<uint8_t> left;
    HeaderInfo h = decodeHeader(hs.data(), p, left);
    if (h.ok) q += 1e9;                       // a valid header always wins
    if (q > best_q) { best_q = q; best = r; best.phase = ph; hdr = h; hdr_syms = hs; }
  }
  return best_q >= 0;
}

bool demodBuffer(const std::vector<cf>& y4, const Params& p, RxPacket& out) {
  Demod dm(p);
  SyncResult r; HeaderInfo h; std::vector<uint16_t> hs;
  if (!syncHeader(dm, y4, y4.size(), p, r, h, hs) || !h.ok) return false;
  int nsym = symbolCount(h.len, h.cr, h.has_crc, p);
  long len1 = (long)((y4.size() - r.phase) / OS);
  double snr = 0;
  std::vector<uint16_t> raw;
  if (!dm.symbols(y4.data() + r.phase, len1, r, 0, nsym, raw, &snr)) return false;
  DecodeResult d = decode(raw, p);
  out.payload = d.payload; out.crc_ok = d.crc_ok; out.cr = d.cr;
  out.cfo_hz = (float)(r.cfo * p.bw / p.N());
  out.snr_db = (float)(10 * std::log10(std::max(1e-9, snr / std::max(1, nsym))) - 10 * std::log10((double)p.N()));
  return d.header_ok;
}

// ------------------------------------------------------------------ streaming receiver
struct Receiver::Impl {
  Params p;
  double fs, foff;
  Callback cb;
  int D;                               // decimation fs -> 4*bw
  int N;
  // mixer
  cf rot{1, 0}, step;
  int renorm = 0;
  // FIR decimator
  std::vector<float> h;
  std::vector<cf> hist;                // circular history for FIR
  size_t hpos = 0;
  int dcount = 0;
  // 4x capture buffer
  std::vector<cf> cap;                 // samples at 4/chip
  uint64_t cap_base = 0;               // absolute 4x index of cap[0]
  uint64_t n4 = 0;                     // absolute count of 4x samples produced
  // detection
  Demod dm;
  std::vector<cf> win1;                // current 1x detection window
  std::deque<std::pair<int, float>> recent;
  float noise_pow = 1e-6f;
  enum State { SEARCH, PREAMBLE, HEADER, PAYLOAD } st = SEARCH;
  uint64_t pkt_start4 = 0;             // absolute 4x index where packet buffer starts
  int pre_bin = 0, pre_windows = 0;
  uint64_t need4 = 0;                  // absolute 4x index we need before next step
  SyncResult sr;
  HeaderInfo hdr;
  std::vector<uint16_t> hdr_syms;
  float* noise_out;
  bool capture = false;

  Impl(const Params& p_, double fs_, double foff_, Callback cb_, float* nout)
      : p(p_), fs(fs_), foff(foff_), cb(std::move(cb_)), N(p_.N()), dm(p_), noise_out(nout) {
    D = (int)std::lround(fs / (p.bw * OS));
    if (D < 1) D = 1;
    double w = -2 * M_PI * foff / fs;
    step = cf((float)std::cos(w), (float)std::sin(w));
    int taps = 8 * D + 1;
    h.resize(taps);
    double fc = 0.6 * p.bw / fs, sum = 0;
    for (int i = 0; i < taps; i++) {
      double m = i - (taps - 1) / 2.0;
      double s = m == 0 ? 1.0 : std::sin(2 * M_PI * fc * m) / (2 * M_PI * fc * m);
      double ham = 0.54 - 0.46 * std::cos(2 * M_PI * i / (taps - 1));
      h[i] = (float)(s * ham); sum += h[i];
    }
    for (auto& v : h) v = (float)(v / sum);
    hist.assign(taps, cf(0, 0));
    win1.reserve(N);
  }

  size_t capIndex(uint64_t abs4) const { return (size_t)(abs4 - cap_base); }

  void trimCapture(uint64_t keep_from) {
    if (keep_from <= cap_base) return;
    size_t drop = (size_t)(keep_from - cap_base);
    if (drop > cap.size()) drop = cap.size();
    if (drop < 65536 && drop < cap.size() / 2) return;   // amortise erase cost
    cap.erase(cap.begin(), cap.begin() + drop);
    cap_base += drop;
  }

  void toSearch() {
    st = SEARCH;
    recent.clear();
    win1.clear();
  }

  void onWindow(uint64_t win_end4) {
    float m, mean;
    int k = dm.peak(win1.data(), 1, false, &m, &mean);
    float q = m / (mean + 1e-12f);
    float pw = 0;
    for (auto& v : win1) pw += std::norm(v);
    pw /= N;
    if (st == SEARCH) {
      noise_pow = 0.99f * noise_pow + 0.01f * std::min(pw, noise_pow * 4);
      if (noise_out) *noise_out = 10 * std::log10(noise_pow + 1e-20f);
      recent.emplace_back(k, q);
      if (recent.size() > 5) recent.pop_front();
      if (recent.size() == 5) {
        bool ok = true;
        int b0 = recent.front().first;
        for (auto& e : recent) {
          int dd = (e.first - b0 + N) % N;
          if (e.second < 10 || !(dd <= 1 || dd >= N - 1)) { ok = false; break; }
        }
        if (ok) {
          st = PREAMBLE;
          pre_bin = b0; pre_windows = 5;
          // Start the packet buffer 2 symbols before the first of the 5 detection windows.
          // Saturate: right after the receiver starts there may be less history than that.
          uint64_t back = (uint64_t)7 * N * OS;
          pkt_start4 = win_end4 > back ? win_end4 - back : 0;
          if (pkt_start4 < cap_base) pkt_start4 = cap_base;
        }
      }
    } else if (st == PREAMBLE) {
      int dd = (k - pre_bin + N) % N;
      if ((dd <= 1 || dd >= N - 1) && q > 4) {
        if (++pre_windows > 300) toSearch();          // stuck on a CW carrier etc.
      } else {
        // preamble over: need sync(2) + SFD(2.25) + header(8) + margin
        st = HEADER;
        need4 = win_end4 + (uint64_t)((14 + p.extraSyncSymbols()) * N * OS);
      }
    }
  }

  // The packet buffer must lie inside the capture; otherwise give up on this packet.
  bool packetInCapture() const { return pkt_start4 >= cap_base && pkt_start4 - cap_base <= cap.size(); }

  void tryHeader() {
    if (!packetInCapture()) { toSearch(); return; }
    size_t off = capIndex(pkt_start4);
    std::vector<cf> seg(cap.begin() + off, cap.end());
    if (!syncHeader(dm, seg, seg.size(), p, sr, hdr, hdr_syms) || !hdr.ok) {
      toSearch();
      return;
    }
    int nsym = symbolCount(hdr.len, hdr.cr, hdr.has_crc, p);
    // absolute 4x index of the end of the last symbol (+1 symbol margin)
    uint64_t data0_4 = pkt_start4 + (uint64_t)sr.data0 * OS + sr.phase;
    need4 = data0_4 + (uint64_t)(nsym + 1) * N * OS;
    st = PAYLOAD;
  }

  void finishPacket() {
    if (!packetInCapture()) { toSearch(); return; }
    size_t off = capIndex(pkt_start4);
    long len4 = (long)(cap.size() - off);
    long len1 = (len4 - sr.phase) / OS;
    const cf* z = cap.data() + off + sr.phase;
    int nsym = symbolCount(hdr.len, hdr.cr, hdr.has_crc, p);
    std::vector<uint16_t> raw;
    double snr = 0;
    RxPacket pk;
    if (dm.symbols(z, len1, sr, 0, nsym, raw, &snr)) {
      DecodeResult d = decode(raw, p);
      if (d.header_ok) {
        pk.payload = std::move(d.payload);
        pk.crc_ok = d.crc_ok;
        pk.cr = d.cr;
        pk.cfo_hz = (float)(sr.cfo * p.bw / N);
        double s = snr / std::max(1, nsym);
        pk.snr_db = (float)(10 * std::log10(std::max(1e-9, s)) - 10 * std::log10((double)N));
        // in-channel power over the data portion
        double pw = 0; long cnt = 0;
        for (long i = sr.data0 * OS; i < std::min(len4, (sr.data0 + (long)(nsym) * N) * OS); i += 7) {
          pw += std::norm(cap[off + i]); cnt++;
        }
        pk.rssi_dbfs = (float)(10 * std::log10(pw / std::max(1L, cnt) + 1e-20));
        double rate4 = p.bw * OS;
        pk.t_start = (double)(pkt_start4 + (uint64_t)std::max(0L, sr.data0 - (long)(sr.pre_len + 4.25 + p.extraSyncSymbols()) * N) * OS) / rate4;
        pk.t_end = (double)(pkt_start4 + (uint64_t)(sr.data0 + (long)nsym * N) * OS) / rate4;
        if (capture) pk.iq.assign(cap.begin() + off, cap.end());
        if (cb) cb(pk);
      }
    }
    // resume searching right after this packet
    uint64_t resume = pkt_start4 + (uint64_t)(sr.data0 + (long)nsym * N) * OS;
    toSearch();
    trimCapture(resume > (uint64_t)N * OS ? resume - (uint64_t)N * OS : 0);
  }

  void push4(cf v) {
    cap.push_back(v);
    uint64_t idx = n4++;
    // 1x detection stream: phase 0 samples
    if ((st == SEARCH || st == PREAMBLE) && (idx % OS) == 0) {
      win1.push_back(v);
      if ((int)win1.size() == N) {
        onWindow(idx + 1);
        win1.clear();
      }
    }
    if (st == HEADER && n4 >= need4) tryHeader();
    if (st == PAYLOAD && n4 >= need4) finishPacket();
    if (st == SEARCH) {
      // keep ~ 8 symbols of history while searching
      uint64_t keep = (uint64_t)8 * N * OS;
      if (n4 > keep) trimCapture(n4 - keep);
    }
  }

  void process(const cf* x, size_t n) {
    const int taps = (int)h.size();
    for (size_t i = 0; i < n; i++) {
      cf v = x[i] * rot;
      rot *= step;
      if (++renorm >= 1024) { rot /= std::abs(rot); renorm = 0; }
      hist[hpos] = v;
      hpos = (hpos + 1) % taps;
      if (++dcount >= D) {
        dcount = 0;
        cf acc(0, 0);
        size_t j = hpos;   // oldest sample
        for (int t = 0; t < taps; t++) {
          acc += hist[j] * h[t];
          if (++j == (size_t)taps) j = 0;
        }
        push4(acc);
      }
    }
  }
};

Receiver::Receiver(const Params& p, double fs, double f_off, Callback cb)
    : d_(new Impl(p, fs, f_off, std::move(cb), &noise_dbfs_)) {}
Receiver::~Receiver() = default;

void Receiver::process(const cf* x, size_t n) { n_in_ += n; d_->process(x, n); }
void Receiver::reset() { d_->toSearch(); }
bool Receiver::busy() const { return d_->st != Impl::SEARCH; }
void Receiver::setCapture(bool on) { d_->capture = on; }

}  // namespace lora
