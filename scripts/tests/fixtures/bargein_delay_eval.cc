// Offline evaluation of the barge-in delay estimator (audio/bargein_diag.h, used unchanged).
// Host only, synthetic signals only (no recorded audio):
//   reference = speech-like signal (glottal pulse train through three formant resonators,
//               unvoiced noise bursts, pauses), normalized to -22 dBFS on active speech;
//   echo      = loudspeaker high-pass (350 Hz) + optional soft clip, then an echo path:
//               delay d + optional discrete reflection + optional decaying diffuse tail;
//   mic       = echo at a target level + low-frequency-heavy noise at a target level.
// Each configuration sees exactly the same snapshots. Metrics among snapshots that pass the
// estimator's own reference-energy gate: valid, valid and correct (|lag - d| <= 4), valid but
// wrong (false), argmax correct (valid or not), host time per estimate.
// Usage: bargein_delay_eval [--quick]
#include "audio/bargein_diag.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using bargein::DelayConfig;
using bargein::DelayEstimate;

namespace {
constexpr int kFs = 16000;

struct Biquad {
    double b0, b1, b2, a1, a2, z1 = 0, z2 = 0;
    double operator()(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};
Biquad BandPass(double f, double q) {
    const double w = 2 * M_PI * f / kFs, al = std::sin(w) / (2 * q), a0 = 1 + al;
    return {al / a0, 0, -al / a0, -2 * std::cos(w) / a0, (1 - al) / a0};
}
Biquad HighPass(double f, double q) {
    const double w = 2 * M_PI * f / kFs, al = std::sin(w) / (2 * q), c = std::cos(w), a0 = 1 + al;
    return {(1 + c) / 2 / a0, -(1 + c) / a0, (1 + c) / 2 / a0, -2 * c / a0, (1 - al) / a0};
}

struct Rng {
    std::mt19937 g;
    explicit Rng(unsigned s) : g(s) {}
    double U(double a, double b) { return std::uniform_real_distribution<double>(a, b)(g); }
    double N() { return std::normal_distribution<double>(0, 1)(g); }
};

std::vector<double> Speech(size_t n, Rng& rng) {
    std::vector<double> s(n, 0.0);
    size_t i = 0;
    while (i < n) {
        const double r = rng.U(0, 1);
        if (r < 0.2) {  // pause
            i += size_t(rng.U(0.08, 0.35) * kFs);
            continue;
        }
        if (r < 0.35) {  // unvoiced
            const size_t len = size_t(rng.U(0.03, 0.09) * kFs);
            auto bp = BandPass(rng.U(3000, 5000), 1.0);
            for (size_t k = 0; k < len && i < n; ++k, ++i)
                s[i] = 0.5 * bp(rng.N());
            continue;
        }
        const size_t len = size_t(rng.U(0.08, 0.25) * kFs);  // voiced
        double f0 = rng.U(95, 230), phase = 0;
        Biquad f1 = BandPass(rng.U(300, 850), 5), f2 = BandPass(rng.U(900, 2300), 8),
               f3 = BandPass(rng.U(2400, 3200), 10);
        for (size_t k = 0; k < len && i < n; ++k, ++i) {
            f0 = std::clamp(f0 * (1 + 0.0004 * rng.N()), 80.0, 260.0);
            phase += f0 / kFs;
            double pulse = 0;
            if (phase >= 1) {
                phase -= 1;
                pulse = 1;
            }
            const double env = std::sin(M_PI * double(k) / double(len));
            const double x = pulse * 30 + 0.02 * rng.N();
            s[i] = env * (f1(x) + 0.6 * f2(x) + 0.3 * f3(x));
        }
    }
    return s;
}

double ActiveRms(const std::vector<double>& v) {
    double e = 0;
    size_t c = 0;
    for (double x : v)
        if (std::fabs(x) > 1e-4)
            e += x * x, ++c;
    return c ? std::sqrt(e / double(c)) : 1;
}

struct Scene {
    const char* name;
    double echo_dbfs, noise_dbfs;
    double reflection_gain;  // discrete reflection 30 samples after the direct path (0 = none)
    double tail_drr_db;      // direct-to-diffuse ratio; > 60 = no tail
    double clip;             // soft-clip drive (0 = linear)
};

struct Signals {
    std::vector<int16_t> ref, mic;
};

Signals Make(const Scene& sc, int delay, size_t total, unsigned seed) {
    Rng rng(seed);
    std::vector<double> ref = Speech(total, rng);
    const double g = std::pow(10, -22.0 / 20) * 32768 / ActiveRms(ref);
    for (auto& x : ref)
        x *= g;
    Biquad hp = HighPass(350, 0.7);
    std::vector<double> spk(total);
    for (size_t i = 0; i < total; ++i) {
        double y = hp(ref[i]);
        if (sc.clip > 0)
            y = std::tanh(sc.clip * y / 32768) * 32768 / sc.clip;
        spk[i] = y;
    }
    // echo path: sparse taps
    std::vector<std::pair<int, double>> taps{{0, 1.0}};
    if (sc.reflection_gain > 0)
        taps.push_back({30, sc.reflection_gain});
    if (sc.tail_drr_db < 60) {
        std::vector<double> tail;
        double e = 0;
        for (int k = 40; k < 440; ++k) {
            tail.push_back(rng.N() * std::exp(-double(k - 40) / 120.0));
            e += tail.back() * tail.back();
        }
        const double gain = std::pow(10, -sc.tail_drr_db / 20) / std::sqrt(e);
        for (int k = 40; k < 440; ++k)
            taps.push_back({k, tail[size_t(k - 40)] * gain});
    }
    std::vector<double> echo(total, 0.0);
    for (const auto& [k, a] : taps)
        for (size_t i = 0; i + size_t(delay + k) < total; ++i)
            echo[i + size_t(delay + k)] += a * spk[i];
    const double ge = std::pow(10, sc.echo_dbfs / 20) * 32768 / ActiveRms(echo);
    std::vector<double> noise(total);
    double lp = 0, ne = 0;
    for (auto& x : noise) {
        const double w = rng.N();
        lp = 0.97 * lp + 0.03 * w;
        x = lp * 6 + 0.3 * w;
        ne += x * x;
    }
    const double gn = std::pow(10, sc.noise_dbfs / 20) * 32768 / std::sqrt(ne / double(total));
    Signals s{std::vector<int16_t>(total), std::vector<int16_t>(total)};
    for (size_t i = 0; i < total; ++i) {
        s.ref[i] = int16_t(std::clamp(std::lround(ref[i]), -32768l, 32767l));
        s.mic[i] = int16_t(std::clamp(std::lround(echo[i] * ge + noise[i] * gn), -32768l, 32767l));
    }
    return s;
}

struct Named {
    const char* name;
    DelayConfig c;
};

struct Tally {
    int gated = 0, valid = 0, ok = 0, false_valid = 0, argmax_ok = 0;
    double ns = 0;
    int runs = 0;
    std::vector<int> lags;  // valid estimates
    // Largest share of valid estimates within +-4 samples of a common lag (consensus).
    double Concentration() const {
        if (lags.empty())
            return 0;
        size_t best = 0;
        for (int c : lags) {
            size_t n = 0;
            for (int l : lags)
                n += std::abs(l - c) <= 4;
            best = std::max(best, n);
        }
        return 100.0 * double(best) / double(lags.size());
    }
};

}  // namespace

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    const int trials = quick ? 60 : 400;
    const size_t total = size_t(kFs) * (quick ? 8 : 24);
    DelayConfig r1;  // revision 1: guard 8, no pre-emphasis
    DelayConfig g48 = r1;
    g48.guard = 48;
    DelayConfig pre = r1;
    pre.preemphasis_q15 = 31130;
    DelayConfig r2 = pre;
    r2.guard = 48;
    const Named configs[] = {{"r1", r1}, {"guard48", g48}, {"preemph", pre}, {"r2", r2}};
    const Scene scenes[] = {
        {"snr+10 direct", -32, -42, 0, 99, 0},
        {"measured direct", -41, -42, 0, 99, 0},
        {"measured reflection0.7", -41, -42, 0.7, 99, 0},
        {"measured diffuse-3dB+clip", -41, -42, 0, -3, 2},
        {"snr-5 diffuse+3dB", -47, -42, 0, 3, 0},
        {"noise-free direct", -41, -80, 0, 99, 0},
    };
    const int delays[] = {0, 8, 40, 100, 150, 300};  // 300 is outside -32..160
    std::vector<float> scratch(bargein::kMaxLags);
    std::vector<int16_t> work(2 * bargein::kSnapshotLength);
    std::printf("%-27s %5s | %-8s gate%% valid%% ok%% false%% argmax%% conc%% | ns/est\n", "scene",
                "d", "config");
    double sum_ok[4] = {0, 0, 0, 0}, sum_false[4] = {0, 0, 0, 0};
    int cells = 0;
    unsigned seed = 1;
    for (const auto& sc : scenes) {
        for (int d : delays) {
            const Signals s = Make(sc, d, total, seed++);
            std::mt19937 pick(seed * 7919u);
            std::uniform_int_distribution<size_t> pos(0, total - bargein::kSnapshotLength - 1);
            std::vector<size_t> at(static_cast<size_t>(trials));
            for (auto& a : at)
                a = pos(pick);
            for (size_t ci = 0; ci < 4; ++ci) {
                Tally t;
                for (size_t a : at) {
                    const auto t0 = std::chrono::steady_clock::now();
                    const auto e = bargein::EstimateDelay(
                        s.ref.data() + a, s.mic.data() + a, bargein::kSnapshotLength, configs[ci].c,
                        scratch.data(), scratch.size(), work.data(), work.size());
                    t.ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - t0)
                                       .count());
                    ++t.runs;
                    if (e.flags & DelayEstimate::kSkipped)
                        continue;
                    ++t.gated;
                    const bool right = std::abs(e.lag - d) <= 4;
                    const bool valid = e.flags & DelayEstimate::kValid;
                    t.valid += valid;
                    t.ok += valid && right;
                    t.false_valid += valid && !right;
                    t.argmax_ok += right;
                    if (valid)
                        t.lags.push_back(e.lag);
                }
                auto pc = [&](int x) { return t.gated ? 100.0 * x / t.gated : 0.0; };
                std::printf("%-27s %5d | %-8s %4.0f %6.0f %4.0f %6.0f %7.0f %6.0f | %6.0f\n",
                            sc.name, d, configs[ci].name, 100.0 * t.gated / trials, pc(t.valid),
                            pc(t.ok), pc(t.false_valid), pc(t.argmax_ok), t.Concentration(),
                            t.ns / t.runs);
                if (d <= 150) {
                    sum_ok[ci] += pc(t.ok);
                    sum_false[ci] += pc(t.false_valid);
                }
            }
            if (d <= 150)
                ++cells;
        }
    }
    std::printf("\nmean over in-range cells (%d): valid-and-correct / valid-but-wrong\n", cells);
    for (size_t ci = 0; ci < 4; ++ci)
        std::printf("  %-8s %5.1f%% / %4.1f%%\n", configs[ci].name, sum_ok[ci] / cells,
                    sum_false[ci] / cells);
    // host time: full estimate (white-noise reference, never gated) vs the gated fast path
    {
        std::mt19937 g(4242);
        std::uniform_int_distribution<int> u(-8000, 8000);
        std::vector<int16_t> loud(bargein::kSnapshotLength), mic(bargein::kSnapshotLength);
        for (size_t i = 0; i < loud.size(); ++i) {
            loud[i] = int16_t(u(g));
            mic[i] = int16_t(i >= 40 ? loud[i - 40] / 4 + u(g) / 16 : 0);
        }
        std::vector<int16_t> quiet(bargein::kSnapshotLength, 0);
        for (size_t ci = 0; ci < 4; ++ci) {
            double full = 0, gated = 0;
            const int n = quick ? 50 : 500;
            for (int i = 0; i < n; ++i) {
                auto t0 = std::chrono::steady_clock::now();
                auto e = bargein::EstimateDelay(loud.data(), mic.data(), bargein::kSnapshotLength,
                                                configs[ci].c, scratch.data(), scratch.size(),
                                                work.data(), work.size());
                auto t1 = std::chrono::steady_clock::now();
                auto q = bargein::EstimateDelay(quiet.data(), mic.data(), bargein::kSnapshotLength,
                                                configs[ci].c, scratch.data(), scratch.size(),
                                                work.data(), work.size());
                auto t2 = std::chrono::steady_clock::now();
                full += double((t1 - t0).count());
                gated += double((t2 - t1).count());
                if ((e.flags & DelayEstimate::kSkipped) || !(q.flags & DelayEstimate::kSkipped) ||
                    e.lag != 40)
                    return 2;
            }
            std::printf("host time %-8s full %.0f ns, gated %.0f ns\n", configs[ci].name, full / n,
                        gated / n);
        }
    }
    // machine-readable summary for the unit test
    std::printf(
        "SUMMARY r1_ok=%.1f r2_ok=%.1f r1_false=%.1f r2_false=%.1f g48_ok=%.1f pre_ok=%.1f\n",
        sum_ok[0] / cells, sum_ok[3] / cells, sum_false[0] / cells, sum_false[3] / cells,
        sum_ok[1] / cells, sum_ok[2] / cells);
    return 0;
}
