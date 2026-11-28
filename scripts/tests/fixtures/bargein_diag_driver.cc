// Host tests of audio/bargein_diag.h (barge-in diagnostics). Built by test_bargein_diag.py.
#include "audio/bargein_diag.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace bargein;

static std::vector<int16_t> Noise(size_t n, unsigned seed, int amplitude) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> d(-amplitude, amplitude);
    std::vector<int16_t> v(n);
    for (auto& x : v)
        x = int16_t(d(rng));
    return v;
}

static void TestEnergyAndDb() {
    // RMS of known signals: square wave of amplitude A -> mean square A^2.
    for (int a : {1, 100, 1000, 10000, 32767}) {
        uint64_t s = 0;
        for (int i = 0; i < 1600; ++i)
            s += uint64_t(int64_t(i % 2 ? a : -a) * (i % 2 ? a : -a));
        assert(MeanSquare(s, 1600) == uint32_t(a) * uint32_t(a));
    }
    // dB: full scale 0 dB, -6.02 dB per halving, silence floor, monotonic.
    assert(DbFs10(1073741824u) == 0);
    assert(DbFs10(1073741824u / 4) == -60);
    assert(DbFs10(0) == kSilenceDb10);
    assert(DbFs10(1) == -903);
    int prev = kSilenceDb10;
    for (uint32_t m = 1; m < 1073741824u; m = m * 3 + 1) {
        assert(DbFs10(m) >= prev);
        prev = DbFs10(m);
    }
    // Saturation: full negative scale over a whole frame does not overflow.
    std::vector<int16_t> mics(320, int16_t(-32768)), ref(160, int16_t(-32768));
    FrameRing ring;
    FrameAggregator agg;
    for (int b = 0; b < 10; ++b)
        agg.AddBlock(mics.data(), ref.data(), 160, 10000 * (b + 1), true, 0, ring);
    FrameRing::Record r;
    assert(ring.Head() == 1 && ring.Read(0, r) == FrameRing::Got::Ok);
    Frame f = UnpackFrame(r);
    assert(f.mic1 == 1073741824u && f.mic2 == 1073741824u && f.ref == 1073741824u);
    assert(DbFs10(f.ref) == 0 && f.blocks == 10 && !f.gap && f.end_us == 100000);
    std::printf("energy: ok\n");
}

static void TestAggregatorFlags() {
    FrameRing ring;
    FrameAggregator agg;
    std::vector<int16_t> mics(320, 0), ref(160, 0);
    for (int i = 0; i < 160; ++i) {
        mics[2 * i] = 1000;
        mics[2 * i + 1] = 0;
        ref[i] = int16_t(i % 2 ? 300 : -300);
    }
    for (int b = 0; b < 20; ++b)
        agg.AddBlock(mics.data(), ref.data(), 160, 10000 * (b + 1), b != 13, b == 4 ? 7 : 0, ring);
    FrameRing::Record r;
    assert(ring.Head() == 2);
    ring.Read(0, r);
    Frame a = UnpackFrame(r);
    ring.Read(1, r);
    Frame b = UnpackFrame(r);
    assert(a.mic1 == 1000000 && a.mic2 == 0 && a.ref == 90000 && a.ref_missing == 7 && !a.gap);
    assert(b.gap && b.ref_missing == 0 && b.end_us == 200000);
    std::printf("aggregator: ok\n");
}

using R48 = Ring<4, 8>;
using R24 = Ring<2, 4>;

static void TestRingWrapAndLoss() {
    R48 ring;
    for (uint32_t i = 0; i < 20; ++i)
        ring.Push({i, i * 2, i * 3, i * 4});
    R48::Record r;
    assert(ring.Head() == 20);
    for (uint32_t i = 0; i < 12; ++i)
        assert(ring.Read(i, r) == R48::Got::Lost);  // overwritten: never shown as silence
    for (uint32_t i = 12; i < 20; ++i) {
        assert(ring.Read(i, r) == R48::Got::Ok);
        assert(r[0] == i && r[3] == i * 4);
    }
    assert(ring.Read(20, r) == R48::Got::Pending);  // not yet written
    // index wrap-around of the 32-bit global counter
    R24 w;
    // fill up to just below 2^31 pushes is impractical; emulate by many pushes on a tiny ring
    for (uint32_t i = 0; i < 100000; ++i)
        w.Push({i, ~i});
    R24::Record x;
    assert(w.Read(99999, x) == R24::Got::Ok && x[0] == 99999 && x[1] == ~99999u);
    assert(w.Read(99995, x) == R24::Got::Lost);
    std::printf("ring: ok\n");
}

static void TestConcurrentEvents() {
    auto buffers = std::make_unique<Buffers>();
    g_buffers.store(buffers.get());
    constexpr int kThreads = 4, kPer = 5000;
    std::vector<std::thread> th;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> ok{0}, lost{0}, torn{0};
    std::thread reader([&] {
        uint32_t cursor = 0;
        while (!stop.load()) {
            const uint32_t head = buffers->events.Head();
            while (cursor != head) {
                if (head - cursor > EventRing::kCapacity) {
                    lost += head - cursor - EventRing::kCapacity;
                    cursor = head - EventRing::kCapacity;
                    continue;
                }
                EventRing::Record r;
                auto got = buffers->events.Read(cursor, r);
                if (got == EventRing::Got::Pending)
                    break;
                ++cursor;
                if (got == EventRing::Got::Lost) {
                    ++lost;
                    continue;
                }
                const Event e = UnpackEvent(r);
                // consistency: aux32 encodes (thread << 16 | n), t_us = aux32 * 3
                if (e.t_us != int64_t(e.aux32) * 3 || e.kind != kVad || e.aux16 != (e.aux32 >> 16))
                    ++torn;
                else
                    ++ok;
            }
        }
    });
    for (int t = 0; t < kThreads; ++t)
        th.emplace_back([t] {
            for (int n = 0; n < kPer; ++n) {
                const uint32_t v = (uint32_t(t) << 16) | uint32_t(n);
                RecordEvent(int64_t(v) * 3, kVad, uint16_t(t), v);
            }
        });
    for (auto& x : th)
        x.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop = true;
    reader.join();
    assert(torn == 0);
    assert(ok + lost == uint64_t(kThreads) * kPer);
    assert(buffers->events.Head() == uint32_t(kThreads * kPer));
    g_buffers.store(nullptr);
    // producers before allocation are counted, never crash
    const uint32_t before = g_counters.not_ready.load();
    RecordEvent(1, kState);
    OnUplink(nullptr, 0, 0);
    assert(g_counters.not_ready.load() == before + 2);
    std::printf("events: ok=%llu lost=%llu\n", (unsigned long long)ok.load(),
                (unsigned long long)lost.load());
}

static std::vector<int16_t> Delayed(const std::vector<int16_t>& x, int lag, unsigned seed,
                                    int noise) {
    // mic[n] = 0.5 * ref[n - lag] + noise
    std::vector<int16_t> y(x.size());
    auto nz = Noise(x.size(), seed, noise);
    for (size_t n = 0; n < x.size(); ++n) {
        const int64_t src = int64_t(n) - lag;
        const int v = (src >= 0 && src < int64_t(x.size()) ? x[src] / 2 : 0) + nz[n];
        y[n] = int16_t(std::clamp(v, -32768, 32767));
    }
    return y;
}

static void TestDelay() {
    std::vector<float> scratch(kMaxLags);
    DelayConfig c;  // -32..160, window 1024
    const auto ref = Noise(kSnapshotLength, 1, 8000);
    for (int lag : {-20, -1, 0, 1, 17, 48, 120, 159}) {
        const auto mic = Delayed(ref, lag, 2, 300);
        auto e =
            EstimateDelay(ref.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size());
        std::printf("lag %d -> %d pk=%.3f 2nd=%.3f flags=%u\n", lag, e.lag, e.peak, e.second,
                    e.flags);
        assert(e.lag == lag && (e.flags & DelayEstimate::kValid) && e.peak > 0.9f);
    }
    // inverted polarity still found (|r|)
    {
        auto mic = Delayed(ref, 30, 3, 300);
        for (auto& v : mic)
            v = int16_t(v == -32768 ? 32767 : -v);
        auto e =
            EstimateDelay(ref.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size());
        assert(e.lag == 30 && (e.flags & DelayEstimate::kValid));
    }
    // peak at the range end -> edge, not valid (widen the range offline)
    {
        const auto mic = Delayed(ref, 160, 4, 300);
        auto e =
            EstimateDelay(ref.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size());
        assert(e.lag == 160 && (e.flags & DelayEstimate::kEdge) &&
               !(e.flags & DelayEstimate::kValid));
        DelayConfig wide = c;
        wide.max_lag = 400;
        e = EstimateDelay(ref.data(), mic.data(), ref.size(), wide, scratch.data(), scratch.size());
        assert(e.lag == 160 && (e.flags & DelayEstimate::kValid));
    }
    // uncorrelated -> low signal (peak below threshold), not valid
    {
        const auto mic = Noise(ref.size(), 99, 8000);
        auto e =
            EstimateDelay(ref.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size());
        assert(!(e.flags & DelayEstimate::kValid) && (e.flags & DelayEstimate::kLowSignal) &&
               e.peak < 0.3f);
    }
    // silent reference -> low signal
    {
        std::vector<int16_t> quiet(ref.size(), 0);
        const auto mic = Noise(ref.size(), 5, 8000);
        auto e =
            EstimateDelay(quiet.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size());
        assert(e.ref_db10 == kSilenceDb10 && (e.flags & DelayEstimate::kLowSignal));
    }
    // periodic reference (period 50 samples) -> several equal peaks -> ambiguous
    {
        std::vector<int16_t> tone(ref.size());
        for (size_t n = 0; n < tone.size(); ++n)
            tone[n] = int16_t(8000 * std::sin(2 * M_PI * double(n) / 50.0));
        const auto mic = Delayed(tone, 20, 6, 100);
        auto e =
            EstimateDelay(tone.data(), mic.data(), tone.size(), c, scratch.data(), scratch.size());
        assert((e.flags & DelayEstimate::kAmbiguous) && !(e.flags & DelayEstimate::kValid));
    }
    // two echo paths of similar strength -> ambiguous
    {
        auto mic = Delayed(ref, 10, 7, 100);
        const auto late = Delayed(ref, 90, 8, 0);
        for (size_t n = 0; n < mic.size(); ++n)
            mic[n] = int16_t(std::clamp(int(mic[n]) + late[n], -32768, 32767));
        auto e =
            EstimateDelay(ref.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size());
        assert(e.flags & DelayEstimate::kAmbiguous);
    }
    // bad arguments are rejected
    {
        DelayConfig bad = c;
        bad.max_lag = 2000;
        auto e =
            EstimateDelay(ref.data(), ref.data(), ref.size(), bad, scratch.data(), scratch.size());
        assert(e.flags == DelayEstimate::kBadArgs);
        e = EstimateDelay(ref.data(), ref.data(), ref.size(), c, scratch.data(), 10);
        assert(e.flags == DelayEstimate::kBadArgs);
    }
    // the Kconfig extremes fit the snapshot
    DelayConfig ext = c;
    ext.min_lag = -256;
    ext.max_lag = 768;
    assert(DelaySamplesNeeded(ext) == kSnapshotLength && size_t(768 + 256 + 1) == kMaxLags);
    std::printf("delay: ok\n");
}

static void TestSnapshotProducer() {
    Snapshot<1000> s;
    std::vector<int16_t> mics(320), ref(160);
    for (int i = 0; i < 160; ++i) {
        mics[2 * i] = int16_t(i);
        ref[i] = int16_t(-i);
    }
    s.AddBlock(mics.data(), ref.data(), 160, true, 1);  // not requested: ignored
    assert(!s.Ready());
    s.Request();
    for (int b = 0; b < 3; ++b)
        s.AddBlock(mics.data(), ref.data(), 160, true, b);
    s.AddBlock(mics.data(), ref.data(), 160, false, 99);  // discontinuity: restart
    assert(s.restarts() == 1 && !s.Ready());
    for (int b = 0; b < 6; ++b)
        s.AddBlock(mics.data(), ref.data(), 160, true, 1000 + b);
    assert(s.Ready() && s.end_us() == 1005 && s.mic()[161] == 1 && s.ref()[161] == -1);
    s.AddBlock(mics.data(), ref.data(), 160, true, 5000);  // ready: not overwritten
    assert(s.end_us() == 1005);
    s.Release();
    assert(!s.Ready());
    std::printf("snapshot: ok\n");
}

static void TestHistoryBins() {
    FrameRing frames;
    UplinkRing uplink;
    // 100 ms frames ending at k*100 ms with mean square = k; a gap of missing frames 41..44
    for (uint32_t k = 1; k <= 80; ++k) {
        if (k >= 41 && k <= 44)
            continue;
        Frame f;
        f.end_us = int64_t(k) * 100000 - 1;
        f.mic1 = k;
        f.blocks = 10;
        frames.Push(Pack(f));
    }
    // uplink packets every 60 ms with mean square 1000
    for (uint32_t i = 0; i < 140; ++i) {
        const int64_t t = int64_t(i) * 60000;
        uplink.Push({Lo(t), Hi(t), 1000, 960});
    }
    auto ft = [](const FrameRing::Record& r) { return Join(r[0], r[1]); };
    const int64_t event = 4600000;  // 4.6 s: bins cover [1.6 s, 4.6 s)
    auto b =
        ExtractBins(frames, event, 30, 100000, ft, [](const FrameRing::Record& r) { return r[2]; });
    assert(b.count == 30 && b.lost == 0);
    for (size_t i = 0; i < 30; ++i) {
        const uint32_t k = uint32_t(17 + i);  // frame ending at (17+i)*100 ms - 1 us
        if (k >= 41 && k <= 44)
            assert(b.present[i] == 0);  // no data, not silence
        else
            assert(b.present[i] == 1 && b.mean_square[i] == k);
    }
    auto u = ExtractBins(
        uplink, event, 30, 100000, [](const UplinkRing::Record& r) { return Join(r[0], r[1]); },
        [](const UplinkRing::Record& r) { return r[2]; });
    for (size_t i = 0; i < 30; ++i)
        assert(u.present[i] >= 1 && u.present[i] <= 2 && u.mean_square[i] == 1000);
    // older than the ring: reported as lost/absent
    FrameRing small;
    for (uint32_t k = 1; k <= 400; ++k) {
        Frame f;
        f.end_us = int64_t(k) * 100000;
        f.mic1 = 5;
        small.Push(Pack(f));
    }
    auto old = ExtractBins(small, 10000000, 30, 100000, ft,
                           [](const FrameRing::Record& r) { return r[2]; });
    for (size_t i = 0; i < 30; ++i)
        assert(old.present[i] == 0);
    std::printf("history: ok\n");
}

static void TestStopContext() {
    const uint32_t c = PackStopContext(123, 7, 2, false, true);
    assert((c & 0xFFFF) == 123 && ((c >> 16) & 0xFF) == 7 && ((c >> 24) & 0xF) == 2);
    assert(!(c & (1u << 28)) && (c & (1u << 31)));
    const uint32_t s = PackStopContext(999999, 999, 99, true, false);
    assert((s & 0xFFFF) == 0xFFFF && ((s >> 16) & 0xFF) == 0xFF && ((s >> 24) & 0xF) == 0xF);
    assert((s & (1u << 28)) && !(s & (1u << 31)));
    std::printf("context: ok\n");
}

// ---------------------------------------------------------------- revision 2
static void TestMicStats() {
    // frame k: mic1 = DC 100 + square +-1000 (k even) / +-10 (k odd); mic2 = -50 constant
    FrameRing ring;
    FrameAggregator agg;
    std::vector<int16_t> mics(320), ref(160, 0);
    for (int k = 0; k < 4; ++k) {
        const int a = k % 2 ? 10 : 1000;
        for (int i = 0; i < 160; ++i) {
            mics[2 * i] = int16_t(100 + (i % 2 ? a : -a));
            mics[2 * i + 1] = -50;
        }
        for (int b = 0; b < 10; ++b)
            agg.AddBlock(mics.data(), ref.data(), 160, 100000 * k + 10000 * (b + 1), true, 0, ring);
    }
    FrameRing::Record r;
    assert(ring.Head() == 4 && ring.Read(0, r) == FrameRing::Got::Ok);
    const Frame f0 = UnpackFrame(r);
    assert(f0.sum1 == 1600 * 100 && f0.sum2 == -1600 * 50);
    const auto s = ExtractMicStats(ring, 0, 1000000);
    assert(s.frames == 4 && s.lost == 0);
    assert(std::fabs(s.mean[0] - 100) < 1e-9 && std::fabs(s.mean[1] + 50) < 1e-9);
    // AC = average of the per-frame variances: (1000^2 + 10^2) / 2
    assert(std::fabs(s.ac[0] - (1000000.0 + 100.0) / 2) < 2);
    assert(std::fabs(s.ac_min[0] - 100.0) < 2);  // quietest frame
    assert(s.ac[1] < 1 && std::fabs(s.ms[1] - 2500) < 1);
    assert(DbFs10d(s.ms[1]) == DbFs10(2500u));
    // window bounds: only the frames ending in [from, to)
    const auto w = ExtractMicStats(ring, 150000, 310000);
    assert(w.frames == 2);
    // level conversion round trip
    for (int db10 : {-800, -600, -450, -400, -200, 0})
        assert(std::abs(DbFs10(MeanSquareAtDb10(db10)) - db10) <= 1);
    std::printf("mic stats: ok\n");
}

static void TestPreEmphasisAndGate() {
    std::vector<int16_t> in{1000, 1000, 1000, -32768, 32767, 0}, out(in.size());
    PreEmphasis(in.data(), out.data(), in.size(), 31130);
    assert(out[0] == 1000 && out[1] == 50 && out[2] == 50);  // DC removed after the first sample
    assert(out[3] == -32768 && out[4] == 32767);             // saturated, never wrapped
    std::vector<float> scratch(kMaxLags);
    std::vector<int16_t> work(2 * kSnapshotLength);
    DelayConfig c;
    c.preemphasis_q15 = 31130;
    const auto ref = Noise(kSnapshotLength, 11, 8000);
    const auto mic = Delayed(ref, 25, 12, 300);
    // pre-emphasis requires the work buffer
    auto e = EstimateDelay(ref.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size());
    assert(e.flags == DelayEstimate::kBadArgs);
    e = EstimateDelay(ref.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size(),
                      work.data(), work.size());
    assert(e.lag == 25 && (e.flags & DelayEstimate::kValid));
    // quiet reference: gated before the lag loop, no edge artifact
    std::vector<int16_t> quiet(kSnapshotLength, 3);
    e = EstimateDelay(quiet.data(), mic.data(), ref.size(), c, scratch.data(), scratch.size(),
                      work.data(), work.size());
    assert(e.flags == (DelayEstimate::kLowSignal | DelayEstimate::kSkipped) && e.peak == 0);
    // loud reference, silent microphone: no correlation -> low signal, not edge
    std::vector<int16_t> zero(kSnapshotLength, 0);
    DelayConfig r1;
    e = EstimateDelay(ref.data(), zero.data(), ref.size(), r1, scratch.data(), scratch.size());
    assert((e.flags & DelayEstimate::kLowSignal) && !(e.flags & DelayEstimate::kEdge) &&
           !(e.flags & DelayEstimate::kSkipped));
    // invalid parameters
    DelayConfig bad = c;
    bad.guard = -1;
    assert(EstimateDelay(ref.data(), mic.data(), ref.size(), bad, scratch.data(), scratch.size(),
                         work.data(), work.size())
               .flags == DelayEstimate::kBadArgs);
    std::printf("pre-emphasis/gate: ok\n");
}

// Speech-like test signal: pulse train (f0 ~ 125 Hz, slow jitter) through two resonators
// (500 Hz and 1500 Hz, r = 0.85). A strictly periodic pulse train keeps a second peak one
// pitch period away whatever the estimator (a structural limit, see the evaluation tool).
static std::vector<int16_t> Voiced(size_t n, unsigned seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<double> nz(0, 1);
    const double rr = 0.85, w1 = 2 * M_PI * 500.0 / 16000, w2 = 2 * M_PI * 1500.0 / 16000;
    double a1 = 0, a2 = 0, b1 = 0, b2 = 0, period = 128, phase = 0;
    std::vector<int16_t> v(n);
    for (size_t i = 0; i < n; ++i) {
        period = std::clamp(period + 0.05 * nz(rng), 110.0, 150.0);
        phase += 1;
        double x = 0.01 * nz(rng);
        if (phase >= period) {
            phase -= period;
            x += 1;
        }
        const double ya = x + 2 * rr * std::cos(w1) * a1 - rr * rr * a2;
        a2 = a1;
        a1 = ya;
        const double yb = x + 2 * rr * std::cos(w2) * b1 - rr * rr * b2;
        b2 = b1;
        b1 = yb;
        v[i] = int16_t(std::clamp((ya + 0.5 * yb) * 2000, -32768.0, 32767.0));
    }
    return v;
}

static void TestRevisionOnVoicedSignal() {
    // Low-frequency voiced signal: revision 1 rejects as ambiguous (wide main lobe), the
    // pre-emphasized estimate finds the known delay. Two-path echo and noise included.
    std::vector<float> scratch(kMaxLags);
    std::vector<int16_t> work(2 * kSnapshotLength);
    DelayConfig r1, r2;
    r2.guard = 48;
    r2.preemphasis_q15 = 31130;
    int r1_valid_ok = 0, r2_valid_ok = 0, r2_false = 0, total = 0;
    for (int lag : {0, 12, 37, 90, 150}) {
        for (unsigned seed = 1; seed <= 4; ++seed) {
            const auto ref = Voiced(kSnapshotLength, seed);
            auto mic = Delayed(ref, lag, seed + 100, 200);
            const auto refl = Delayed(ref, lag + 30, seed + 200, 0);  // 0.5 x 0.5 reflection
            for (size_t n = 0; n < mic.size(); ++n)
                mic[n] = int16_t(std::clamp(int(mic[n]) + refl[n] / 2, -32768, 32767));
            const auto a = EstimateDelay(ref.data(), mic.data(), ref.size(), r1, scratch.data(),
                                         scratch.size());
            const auto b = EstimateDelay(ref.data(), mic.data(), ref.size(), r2, scratch.data(),
                                         scratch.size(), work.data(), work.size());
            r1_valid_ok += (a.flags & DelayEstimate::kValid) && std::abs(a.lag - lag) <= 2;
            const bool bv = b.flags & DelayEstimate::kValid;
            r2_valid_ok += bv && std::abs(b.lag - lag) <= 2;
            r2_false += bv && std::abs(b.lag - lag) > 2;
            ++total;
        }
    }
    std::printf("voiced: r1 valid+correct %d/%d, r2 %d/%d (false %d)\n", r1_valid_ok, total,
                r2_valid_ok, total, r2_false);
    assert(r2_false == 0);
    assert(r2_valid_ok >= 14 && r2_valid_ok > r1_valid_ok);
    std::printf("revision on voiced: ok\n");
}

static void TestArmedSnapshot() {
    Snapshot<480> s;
    std::vector<int16_t> mics(320, 1), ref(160, 2);
    assert(s.Request(1000));
    assert(!s.Request(1000));  // one request at a time: never accumulates
    s.AddBlock(mics.data(), ref.data(), 160, true, 1, 999);  // below the arm level: wait
    s.AddBlock(mics.data(), ref.data(), 160, true, 2, 10);
    assert(!s.Ready());
    assert(s.Cancel());  // not filling yet: withdrawn
    assert(!s.Cancel());
    s.AddBlock(mics.data(), ref.data(), 160, true, 3, 5000);  // idle: ignored
    assert(!s.Ready());
    assert(s.Request(1000));
    s.AddBlock(mics.data(), ref.data(), 160, true, 4, 1000);  // armed: starts filling
    assert(!s.Cancel());                                      // filling: cannot cancel
    s.AddBlock(mics.data(), ref.data(), 160, true, 5, 0);     // keeps filling through a pause
    s.AddBlock(mics.data(), ref.data(), 160, true, 6, 0);
    assert(s.Ready() && s.end_us() == 6);
    s.Release();
    assert(s.Request(0));  // arm 0 = immediate (revision 1 behaviour)
    for (int b = 0; b < 3; ++b)
        s.AddBlock(mics.data(), ref.data(), 160, true, 10 + b);
    assert(s.Ready() && s.end_us() == 12);
    // the aggregator exposes the last block's reference energy for arming
    FrameRing ring;
    FrameAggregator agg;
    std::vector<int16_t> r3(160, 300);
    agg.AddBlock(mics.data(), r3.data(), 160, 1, true, 0, ring);
    assert(agg.LastBlockRefMeanSquare() == 90000);
    std::printf("armed snapshot: ok\n");
}

static void TestVad() {
    VadAccumulator a;
    uint32_t rises = 0, on_ms = 0;
    a.OnEvent(1000000, true);
    a.OnEvent(1300000, false);
    a.OnEvent(2000000, true);
    a.Take(2500000, rises, on_ms);  // open interval counted up to now
    assert(rises == 2 && on_ms == 800 && a.on());
    a.OnEvent(2600000, false);
    a.Take(3000000, rises, on_ms);
    assert(rises == 0 && on_ms == 100 && !a.on());
    a.Take(4000000, rises, on_ms);
    assert(rises == 0 && on_ms == 0);

    auto buffers = std::make_unique<Buffers>();
    // VAD on at 0.95 s, off 1.25 s, on 1.72 s (last 3 s before 3.0 s = bins from 0.0 s)
    buffers->events.PushShared(Pack(Event{-50000, kVad, 0, 0}));  // known state before
    buffers->events.PushShared(Pack(Event{950000, kVad, 1, 0}));
    buffers->events.PushShared(Pack(Event{1000000, kState, 6, 0}));  // other kinds ignored
    buffers->events.PushShared(Pack(Event{1250000, kVad, 0, 0}));
    buffers->events.PushShared(Pack(Event{1720000, kVad, 1, 0}));
    buffers->events.PushShared(Pack(Event{3100000, kVad, 0, 0}));  // after the end: ignored
    const auto t = ExtractVad(buffers->events, 3000000, 30, 100000);
    const std::string got(t.v.data());
    assert(got.size() == 30);
    assert(got == std::string(9, '0') + "1111" + std::string(4, '0') + std::string(13, '1'));
    // no VAD event before the window left in the ring: unknown until the first one
    Buffers fresh;
    fresh.events.PushShared(Pack(Event{2500000, kVad, 1, 0}));
    const std::string u(ExtractVad(fresh.events, 3000000, 30, 100000).v.data());
    assert(u == std::string(25, '?') + std::string(5, '1'));
    std::printf("vad: ok\n");
}

// ---------------------------------------------------------------- revision 3
static void TestOnsetDetector() {
    static_assert(kOnsetActiveMeanSquare == 107374);
    assert(std::abs(DbFs10(kOnsetActiveMeanSquare) + 400) <= 1);
    OnsetDetector d;
    const uint32_t loud = kOnsetActiveMeanSquare, quiet = kOnsetActiveMeanSquare - 1;
    int64_t t = 1000000;
    auto block = [&](uint32_t ref, uint32_t epoch) {
        const auto o = d.Update(t, t + 10000, ref, epoch);
        t += 10000;
        return o;
    };
    // insufficient signal never fires
    for (int i = 0; i < 100; ++i)
        assert(!block(quiet, 0).fired);
    // first active block since the codec started (before any AFE): never_active, no AFE flag
    auto o = block(loud, 0);
    assert(o.fired && o.never_active && o.silence_ms == kOnsetNeverActive && !o.first_since_afe);
    assert(o.t_us == t - 10000);
    for (int i = 0; i < 50; ++i)
        assert(!block(loud, 0).fired);  // continuous playback: no new onset
    // AFE created: the next active block is "first since AFE", even without a pause
    o = block(loud, 1);
    assert(o.fired && o.first_since_afe && !o.never_active && o.silence_ms == 0 &&
           o.afe_epoch == 1);
    assert((o.flags() & 0xFF) == 1 && (o.flags() & 0x100) && !(o.flags() & 0x200));
    // short pause (290 ms): resumption not detected; >= 300 ms: detected with its length
    for (int i = 0; i < 29; ++i)
        block(quiet, 1);
    assert(!block(loud, 1).fired);
    for (int i = 0; i < 30; ++i)
        block(quiet, 1);
    o = block(loud, 1);
    assert(o.fired && !o.first_since_afe && o.silence_ms == 300);
    // long pause (45 min of reference silence) is reported in ms
    t += int64_t(45) * 60 * 1000000;
    o = block(loud, 1);
    assert(o.fired && o.silence_ms >= 45u * 60 * 1000 && o.silence_ms < 45u * 60 * 1000 + 400);
    // a second AFE instance marks the next onset again
    for (int i = 0; i < 40; ++i)
        block(quiet, 2);
    o = block(loud, 2);
    assert(o.fired && o.first_since_afe && o.afe_epoch == 2);
    std::printf("onset detector: ok\n");
}

static Event OnsetEvent(int64_t t, bool first_afe, uint32_t silence_ms = 1000) {
    return {t, kPlayOnset, PackOnsetFlags(1, first_afe, false), silence_ms};
}

static void TestOnsetClassifier() {
    OnsetClassifier c;
    c.OnState(1000000, 3);  // idle
    c.OnState(2000000, 4);  // connecting: session 1
    c.OnState(3000000, 5);
    c.OnState(4000000, 6);  // speaking: turn 1
    auto o = c.Classify(OnsetEvent(9000000, true));
    assert(o.cls == kAfeFirst && o.session == 1 && o.turn == 1 && o.turn_dt_ms == 5000 &&
           o.state == 6);
    o = c.Classify(OnsetEvent(9500000, false));
    assert(o.cls == kResume);
    c.OnState(10000000, 5);
    c.OnState(11000000, 6);  // turn 2
    o = c.Classify(OnsetEvent(12000000, false));
    assert(o.cls == kTurnFirst && o.turn == 2 && o.turn_dt_ms == 1000);
    assert(c.Classify(OnsetEvent(12500000, false)).cls == kResume);
    c.OnState(20000000, 3);  // idle: session over
    c.OnState(21000000, 5);  // listening straight from idle: session 2
    c.OnState(22000000, 6);
    o = c.Classify(OnsetEvent(23000000, false));
    assert(o.cls == kSessionFirst && o.session == 2 && o.turn == 3);
    // Listening <-> Speaking inside a session does not open a new session
    c.OnState(24000000, 5);
    c.OnState(25000000, 6);
    assert(c.Classify(OnsetEvent(26000000, false)).cls == kTurnFirst);
    // an onset outside Speaking (e.g. a notification) still gets a class and its state
    c.OnState(27000000, 5);
    o = c.Classify(OnsetEvent(28000000, false));
    assert(o.cls == kResume && o.state == 5);
    assert(std::string(OnsetClassName(kAfeFirst)) == "afe" &&
           std::string(OnsetClassName(kResume)) == "resume");
    std::printf("onset classifier: ok\n");
}

static void TestPendingOnsets() {
    PendingOnsets q;
    auto info = [](int64_t t, uint8_t cls) {
        OnsetInfo o;
        o.e = OnsetEvent(t, cls == kAfeFirst);
        o.cls = cls;
        return o;
    };
    for (int i = 0; i < 4; ++i)
        assert(q.Add(info(1000000 * (i + 1), kResume)));
    assert(q.size() == 4);
    assert(!q.Add(info(9000000, kResume)) && q.dropped(kResume) == 1);  // full: resume dropped
    assert(q.Add(info(9500000, kTurnFirst)));                           // replaces oldest resume
    assert(q.size() == 4 && q.dropped(kResume) == 2);
    OnsetInfo out;
    // not mature before t + post + settle (oldest remaining is t = 2 s)
    assert(!q.PopDue(2000000 + kOnsetPostUs + kOnsetSettleUs - 1, out));
    assert(q.PopDue(2000000 + kOnsetPostUs + kOnsetSettleUs, out) && out.e.t_us == 2000000);
    PendingOnsets r;
    r.Add(info(5000000, kSessionFirst));
    assert(!r.PopDue(5000000 + kOnsetPostUs + kOnsetSettleUs - 1, out));
    assert(r.PopDue(5000000 + kOnsetPostUs + kOnsetSettleUs, out) && out.cls == kSessionFirst);
    assert(r.size() == 0 && !r.PopDue(INT64_MAX / 2, out));
    // full of non-resume entries: a new non-resume one is dropped and counted in its class
    PendingOnsets s;
    for (int i = 0; i < 4; ++i)
        s.Add(info(1000000 * (i + 1), kTurnFirst));
    assert(!s.Add(info(9000000, kAfeFirst)) && s.dropped(kAfeFirst) == 1 && s.size() == 4);
    // oldest due first
    assert(s.PopDue(100000000, out) && out.e.t_us == 1000000);
    // retention: the rings outlive the dump deadline
    static_assert(kOnsetRetentionUs < int64_t(FrameRing::kCapacity) * 100000);
    static_assert(kOnsetRetentionUs < int64_t(FetchRing::kCapacity) * 32000);
    static_assert(kOnsetRetentionUs < int64_t(UplinkRing::kCapacity) * 60000);
    std::printf("pending onsets: ok\n");
}

static void TestOnsetWindow() {
    auto buffers = std::make_unique<Buffers>();
    Buffers& b = *buffers;
    // 100 ms frames ending at k*100 ms: mic1 = DC 10 + AC amplitude k, mic2 = 0, ref = k*1000
    for (uint32_t k = 1; k <= 140; ++k) {
        Frame f;
        f.end_us = int64_t(k) * 100000;
        f.blocks = 10;
        f.mic1 = 100 + k * k;
        f.sum1 = 1600 * 10;
        f.ref = k * 1000;
        b.frames.Push(Pack(f));
    }
    // fetches every 32 ms from 0: output energy 5000, trigger 0 then 1 from 10.2 s, volume -30 dB
    for (int64_t t = 0; t < 14000000; t += 32000) {
        FetchRecord r;
        r.t_us = t;
        r.out_mean_square = 5000;
        r.trigger = t >= 10200000 ? 1 : 0;
        r.volume_cdb = -3000;
        b.fetches.Push(Pack(r));
    }
    const int64_t onset = 10000000, end = OnsetWindowEnd(onset);
    auto ft = [](const FrameRing::Record& r) { return Join(r[0], r[1]); };
    const auto ac = ExtractBins(b.frames, end, kOnsetBins, kOnsetBinUs, ft,
                                [](const FrameRing::Record& r) { return FrameAc(r, 0); });
    assert(ac.count == 20 && ac.lost == 0);
    // bin i covers [9.5 s + i*100 ms, ...): holds the frame ending at 9.5 s + i*100 ms
    for (size_t i = 0; i < 20; ++i) {
        const uint32_t k = uint32_t(95 + i);
        assert(ac.present[i] == 1 && ac.mean_square[i] == k * k);  // DC removed
    }
    const auto rf = ExtractBins(b.frames, end, kOnsetBins, kOnsetBinUs, ft,
                                [](const FrameRing::Record& r) { return r[4]; });
    assert(rf.mean_square[5] == 100u * 1000);  // the onset bin
    const auto out = ExtractBins(
        b.fetches, end, kOnsetBins, kOnsetBinUs,
        [](const FetchRing::Record& r) { return Join(r[0], r[1]); },
        [](const FetchRing::Record& r) { return r[2]; });
    for (size_t i = 0; i < 20; ++i)
        assert(out.present[i] >= 3 && out.present[i] <= 4 && out.mean_square[i] == 5000);
    const auto tr = ExtractTrigger(b.fetches, end, kOnsetBins, kOnsetBinUs);
    assert(tr.changes == 1 &&
           std::string(tr.v.data()) == std::string(7, '0') + "1" + std::string(12, '1'));
    const auto vol = ExtractVolume(b.fetches, end, kOnsetBins, kOnsetBinUs);
    for (size_t i = 0; i < 20; ++i)
        assert(vol.db[i] == -30);
    // a change of trigger inside a bin is marked
    FetchRing x;
    for (int i = 0; i < 3; ++i) {
        FetchRecord r;
        r.t_us = 10000000 + i * 30000;
        r.trigger = i == 1 ? 2 : 0;
        x.Push(Pack(r));
    }
    assert(ExtractTrigger(x, end, kOnsetBins, kOnsetBinUs).v[5] == '*');
    // session change inside the window: Speaking -> Listening -> Idle at 10.8 / 11.0 s
    b.events.PushShared(Pack(Event{9000000, kState, 6, 0}));
    b.events.PushShared(Pack(Event{10800000, kState, 5, 0}));
    b.events.PushShared(Pack(Event{11000000, kState, 3, 0}));
    b.events.PushShared(Pack(Event{12000000, kState, 4, 0}));  // after the window
    assert(StatesEntered(b.events, onset - kOnsetPreUs, end) == ((1u << 5) | (1u << 3)));
    // reporter far too late: the frames of the window were overwritten -> absent, counted lost
    for (uint32_t k = 141; k <= 400; ++k) {
        Frame f;
        f.end_us = int64_t(k) * 100000;
        f.blocks = 10;
        b.frames.Push(Pack(f));
    }
    const auto gone = ExtractBins(b.frames, end, kOnsetBins, kOnsetBinUs, ft,
                                  [](const FrameRing::Record& r) { return r[4]; });
    for (size_t i = 0; i < 20; ++i)
        assert(gone.present[i] == 0);
    std::printf("onset window: ok\n");
}

static void TestFetchRecords() {
    FetchRecord f;
    f.t_us = -5;
    f.out_mean_square = 123;
    f.trigger = -1;
    f.volume_cdb = VolumeToCentiDb(-42.345f);
    f.raw_channels = 2;
    f.raw_present = true;
    f.vad = 1;
    const auto u = UnpackFetch(Pack(f));
    assert(u.t_us == -5 && u.out_mean_square == 123 && u.trigger == -1 && u.volume_cdb == -4235);
    assert(u.raw_channels == 2 && u.raw_present && !u.no_data && u.vad == 1);
    assert(VolumeToCentiDb(std::nanf("")) == kVolumeInvalid);
    assert(VolumeToCentiDb(INFINITY) == kVolumeInvalid);
    auto buffers = std::make_unique<Buffers>();
    g_buffers.store(buffers.get());
    std::vector<int16_t> pcm(512, 100);
    OnFetch(1000, pcm.data(), pcm.size(), 0, -20.0f, false, 0, 0);
    OnFetch(2000, nullptr, 0, 1, std::nanf(""), true, 999, 300);
    FetchRing::Record r;
    assert(buffers->fetches.Head() == 2 && buffers->fetches.Read(0, r) == FetchRing::Got::Ok);
    auto a = UnpackFetch(r);
    assert(a.out_mean_square == 10000 && a.volume_cdb == -2000 && !a.no_data);
    buffers->fetches.Read(1, r);
    a = UnpackFetch(r);
    assert(a.no_data && a.out_mean_square == 0 && a.volume_cdb == kVolumeInvalid && a.raw_present &&
           a.raw_channels == 255 && a.vad == 255);
    // the input samples are never modified
    for (int16_t v : pcm)
        assert(v == 100);
    // AFE creation: epoch and event
    const uint32_t before = g_counters.afe_epoch.load();
    OnAfeCreated(3000);
    assert(g_counters.afe_epoch.load() == before + 1);
    EventRing::Record er;
    assert(buffers->events.Read(buffers->events.Head() - 1, er) == EventRing::Got::Ok);
    const auto e = UnpackEvent(er);
    assert(e.kind == kAfeCreated && e.aux32 == before + 1 && e.t_us == 3000);
    g_buffers.store(nullptr);
    const uint32_t nr = g_counters.not_ready.load();
    OnFetch(1, pcm.data(), pcm.size(), 0, 0, false, 0, 0);
    assert(g_counters.not_ready.load() == nr + 1);
    std::printf("fetch records: ok\n");
}

int main() {
    TestEnergyAndDb();
    TestAggregatorFlags();
    TestRingWrapAndLoss();
    TestConcurrentEvents();
    TestDelay();
    TestSnapshotProducer();
    TestHistoryBins();
    TestStopContext();
    TestMicStats();
    TestPreEmphasisAndGate();
    TestRevisionOnVoicedSignal();
    TestArmedSnapshot();
    TestVad();
    TestOnsetDetector();
    TestOnsetClassifier();
    TestPendingOnsets();
    TestOnsetWindow();
    TestFetchRecords();
    std::printf("bargein diag: all ok\n");
}
