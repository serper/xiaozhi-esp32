// Host tests of audio/bargein_diag.h (barge-in diagnostics). Built by test_bargein_diag.py.
#include "audio/bargein_diag.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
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

int main() {
    TestEnergyAndDb();
    TestAggregatorFlags();
    TestRingWrapAndLoss();
    TestConcurrentEvents();
    TestDelay();
    TestSnapshotProducer();
    TestHistoryBins();
    TestStopContext();
    std::printf("bargein diag: all ok\n");
}
