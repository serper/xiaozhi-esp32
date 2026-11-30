// Host tests of audio/turn_diag.h (end-of-turn trace). Built by test_turn_diag.py.
// Everything here is synthetic: the scenarios stand for timelines, not for physical evidence.
#include "audio/turn_diag.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace turndiag;

#define CHECK(...)                                                                      \
    do {                                                                                \
        if (!(__VA_ARGS__)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
            std::exit(1);                                                               \
        }                                                                               \
    } while (0)

namespace {

constexpr int64_t kT0 = 1000000000;  // 1000 s after boot: away from 0
constexpr int64_t kBlockUs = 10000;  // 10 ms input blocks (160 frames)
constexpr size_t kFrames = 160;
int rx_task_a, rx_task_b;  // stand-ins for receive task handles

double ExactDb(const std::vector<int16_t>& v, size_t stride, size_t offset) {
    double s = 0;
    size_t n = 0;
    for (size_t i = offset; i < v.size(); i += stride) {
        s += double(v[i]) * double(v[i]);
        ++n;
    }
    return 10.0 * std::log10(s / double(n) / 1073741824.0);
}

int16_t Sine(double amp, double f, size_t i) {
    return int16_t(std::lround(amp * std::sin(2.0 * M_PI * f * double(i) / 16000.0)));
}

struct Lines {
    std::vector<std::string> v;
    void operator()(const char* s) { v.emplace_back(s); }
    size_t Count(const std::string& prefix) const {
        size_t n = 0;
        for (auto& l : v)
            n += l.rfind(prefix, 0) == 0;
        return n;
    }
    const std::string* Find(const std::string& prefix, size_t nth = 0) const {
        for (auto& l : v)
            if (l.rfind(prefix, 0) == 0 && nth-- == 0)
                return &l;
        return nullptr;
    }
};

long Field(const std::string& line, const std::string& key) {
    const auto p = line.find(" " + key + "=");
    CHECK(p != std::string::npos);
    return std::strtol(line.c_str() + p + key.size() + 2, nullptr, 10);
}

std::vector<std::string> Values(const std::string& line) {
    std::vector<std::string> out;
    const auto p = line.find(" v=");
    CHECK(p != std::string::npos);
    std::string cur;
    for (size_t i = p + 3; i <= line.size(); ++i) {
        if (i == line.size() || line[i] == ',') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += line[i];
        }
    }
    return out;
}

void Reset() {
    g_td.store(nullptr);
    g_state.store(0);
    g_last_rx_ms.store(0);
    g_close_mark.store(0);
    g_broker_down_ms.store(0);
    g_foreign.store(0);
    g_local_owner.store(nullptr);
}

// m1/m2/ref energies per bin against an exact computation; levels from full scale to -80 dBFS.
void TestEnergy() {
    auto s = std::make_unique<State>();
    struct Case {
        double a1, a2, ar;
    } cases[] = {{32767, 16384, 0}, {3277, 1000, 10000}, {33, 104, 3.3}, {0, 0, 0}};
    int64_t t = kT0;
    size_t idx = 0;
    for (const auto& c : cases) {
        std::vector<int16_t> mics, ref;
        for (int blk = 0; blk < 10; ++blk) {  // exactly one 100 ms bin
            std::array<int16_t, kFrames * 2> m{};
            std::array<int16_t, kFrames> r{};
            for (size_t i = 0; i < kFrames; ++i, ++idx) {
                m[2 * i] = Sine(c.a1, 440, idx);
                m[2 * i + 1] = Sine(c.a2, 1000, idx);
                r[i] = Sine(c.ar, 300, idx);
            }
            mics.insert(mics.end(), m.begin(), m.end());
            ref.insert(ref.end(), r.begin(), r.end());
            t += kBlockUs;
            s->OnInputBlock(m.data(), r.data(), kFrames, t - 1);  // block end inside the bin
        }
        BinRing<kInWords>::Words w{};
        CHECK(s->input.Read(BinOf(t - 1), w) == BinRing<kInWords>::kOk);
        CHECK(w[kInSamples] == 1600);
        const double e[3] = {c.a1 ? ExactDb(mics, 2, 0) : -999, c.a2 ? ExactDb(mics, 2, 1) : -999,
                             c.ar >= 1 ? ExactDb(ref, 1, 0) : -999};
        for (int k = 0; k < 3; ++k) {
            const int db = DbFs(MeanSquare(w[k], w[kInSamples]));
            if (e[k] < -99) {
                CHECK(db == -99 || db < -85);
            } else {
                if (std::fabs(db - e[k]) > 1.0)
                    std::fprintf(stderr, "k=%d db=%d exact=%.2f\n", k, db, e[k]);
                CHECK(std::fabs(db - e[k]) <= 1.0);
            }
        }
    }
    // A full-scale square wave reads 0 dBFS and never overflows a bin of 11 blocks.
    auto q = std::make_unique<State>();
    std::array<int16_t, kFrames * 2> m{};
    std::array<int16_t, kFrames> r{};
    for (size_t i = 0; i < kFrames; ++i)
        m[2 * i] = m[2 * i + 1] = r[i] = (i & 1) ? int16_t(-32768) : int16_t(32767);
    const int64_t base = int64_t(BinOf(kT0) + 1) * kBinUs;
    for (int blk = 0; blk < 11; ++blk)
        q->OnInputBlock(m.data(), r.data(), kFrames, base + blk * 9000);
    BinRing<kInWords>::Words w{};
    CHECK(q->input.Read(BinOf(base), w) == BinRing<kInWords>::kOk);
    CHECK(w[kInSamples] == 11 * kFrames);
    CHECK(DbFs(MeanSquare(w[kInM1], w[kInSamples])) == 0);
    CHECK(DbFs(MeanSquare(w[kInRef], w[kInSamples])) == 0);
    std::printf("energy: ok (full scale .. -80 dBFS within 1 dB; 11-block bin)\n");
}

void TestAfe() {
    auto s = std::make_unique<State>();
    std::vector<int16_t> out(512);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = Sine(1000, 500, i);
    const int64_t base = int64_t(BinOf(kT0) + 1) * kBinUs;
    s->OnAfeOutput(base + 1000, out.data(), out.size(), true);
    s->OnAfeOutput(base + 33000, out.data(), out.size(), false);
    s->OnAfeReset(base + 50000);
    s->OnAfeOutput(base + 65000, out.data(), out.size(), true);
    s->OnAfeOutput(base + 101000, out.data(), out.size(), true);  // next bin
    BinRing<kAfeWords>::Words w{};
    CHECK(s->afe.Read(BinOf(base), w) == BinRing<kAfeWords>::kOk);
    CHECK(w[kAfeSamples] == 3 * 512 && w[kAfeChunks] == 3 && w[kAfeResets] == 1);
    CHECK(w[kAfeVadSamples] / kSamplesPerMs == 64);
    CHECK(std::abs(DbFs(MeanSquare(w[kAfeOut], w[kAfeSamples])) -
                   int(std::lround(ExactDb(out, 1, 0)))) <= 1);
    CHECK(s->afe.Read(BinOf(base) + 1, w) == BinRing<kAfeWords>::kOk && w[kAfeChunks] == 1);
    std::printf("afe: ok (energy, VAD ms, chunks, resets per bin)\n");
}

void TestNet() {
    auto s = std::make_unique<State>();
    const int64_t base = int64_t(BinOf(kT0) + 1) * kBinUs;
    s->OnRx(&rx_task_a, base + 5000, 100, 0);
    s->OnRx(&rx_task_a, base + 65000, 120, 0);
    s->OnRx(&rx_task_a, base + 125000, 90, 0);  // bin +1, gap 60 ms from the previous bin
    s->OnRx(&rx_task_a, base + 425000, 80, 0);  // bin +4, gap 300 ms
    BinRing<kNetWords>::Words w{};
    CHECK(s->rx.Read(BinOf(base), w) == BinRing<kNetWords>::kOk);
    CHECK(w[kNetCount] == 2 && w[kNetBytes] == 220 && w[kNetMaxGap] == 60);
    CHECK((w[kNetExtra] & 0xFFFF) == 5 && (w[kNetExtra] >> 16) == 65);
    CHECK(s->rx.Read(BinOf(base) + 1, w) == BinRing<kNetWords>::kOk && w[kNetMaxGap] == 60);
    CHECK(s->rx.Read(BinOf(base) + 2, w) == BinRing<kNetWords>::kEmpty);
    CHECK(s->rx.Read(BinOf(base) + 4, w) == BinRing<kNetWords>::kOk && w[kNetMaxGap] == 300);
    CHECK(s->rx_total.load() == 4 && s->rx_bytes.load() == 390);
    s->OnSend(base + 10000, 40, true);
    s->OnSend(base + 70000, 40, false);
    CHECK(s->up.Read(BinOf(base), w) == BinRing<kNetWords>::kOk);
    CHECK(w[kNetCount] == 2 && w[kNetExtra] == 1 && s->up_fail.load() == 1);
    std::printf("net: ok (rx/up counts, bytes, gaps across bins, offsets, failures)\n");
}

void TestRingSemantics() {
    BinRing<2, 8> r;
    BinRing<2, 8>::Words w{};
    CHECK(r.Read(5, w) == BinRing<2, 8>::kEmpty);
    r.Publish(5, {1, 2});
    CHECK(r.Read(5, w) == BinRing<2, 8>::kOk && w[0] == 1 && w[1] == 2);
    CHECK(r.Read(13, w) == BinRing<2, 8>::kEmpty);  // same slot, older content
    r.Publish(13, {3, 4});
    CHECK(r.Read(5, w) == BinRing<2, 8>::kExpired);
    r.Publish(13, {5, 6});  // update of the current bin
    CHECK(r.Read(13, w) == BinRing<2, 8>::kOk && w[0] == 5);
    SpscRing<Event, 4> q;
    Event e;
    for (int i = 0; i < 6; ++i) {
        e.t_us = i;
        q.Push(e);
    }
    CHECK(q.dropped() == 2 && q.pending() == 4);
    CHECK(q.Peek(e) && e.t_us == 0);
    q.Drop();
    CHECK(q.Peek(e) && e.t_us == 1 && q.pending() == 3);
    CHECK(AgeMs(1000, 0) == kNone && AgeMs(1000, 400) == 600 && AgeMs(400, 1000) == 0);
    CHECK(AgeMs(5, 0xFFFFFFF0u) == 21);  // modular wrap
    std::printf("ring: ok (empty/expired/update, SPSC drop, modular age)\n");
}

// One writer publishing bins (words derived from the bin), one reader checking consistency.
void TestSeqlockConcurrent() {
    auto r = std::make_unique<BinRing<4, 16>>();
    std::atomic<uint32_t> latest{0};
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (uint32_t bin = 1; bin < 200000; ++bin) {
            for (uint32_t k = 0; k < 3; ++k)
                r->Publish(bin, {bin, bin * 3 + k, ~bin, k});
            latest.store(bin, std::memory_order_release);
        }
        stop.store(true);
    });
    uint64_t ok = 0, torn = 0, other = 0;
    std::mt19937 rng(7);
    while (!stop.load()) {
        const uint32_t l = latest.load(std::memory_order_acquire);
        if (l < 20)
            continue;
        const uint32_t bin = l - (rng() % 12);
        BinRing<4, 16>::Words w{};
        const auto res = r->Read(bin, w);
        if (res == BinRing<4, 16>::kOk) {
            CHECK(w[0] == bin && w[2] == ~bin && w[3] < 3 && w[1] == bin * 3 + w[3]);
            ++ok;
        } else if (res == BinRing<4, 16>::kTorn) {
            ++torn;
        } else {
            ++other;
        }
    }
    writer.join();
    CHECK(ok > 0);
    std::printf("seqlock: ok (%llu consistent reads, %llu torn, %llu expired/empty)\n",
                (unsigned long long)ok, (unsigned long long)torn, (unsigned long long)other);
}

// Producers on their own threads (input, afe, rx, up, ctrl, local) and the reporter on another.
void TestConcurrentProducers() {
    Reset();
    auto s = std::make_unique<State>();
    auto rep = std::make_unique<Reporter>();
    g_td.store(s.get());
    std::atomic<bool> stop{false};
    std::vector<std::thread> th;
    th.emplace_back([&] {
        std::array<int16_t, kFrames * 2> m{};
        std::array<int16_t, kFrames> r{};
        for (int i = 0; i < 20000; ++i)
            s->OnInputBlock(m.data(), r.data(), kFrames, kT0 + i * kBlockUs);
    });
    th.emplace_back([&] {
        std::vector<int16_t> o(512, 100);
        for (int i = 0; i < 6000; ++i)
            s->OnAfeOutput(kT0 + i * 32000, o.data(), o.size(), i % 3 == 0);
    });
    th.emplace_back([&] {
        for (int i = 0; i < 3000; ++i)
            OnRx(&rx_task_a, kT0 + i * 60000, 100);
    });
    th.emplace_back([&] {
        for (int i = 0; i < 3000; ++i)
            s->OnSend(kT0 + i * 60000, 40, true);
    });
    th.emplace_back([&] {
        for (int i = 0; i < 400; ++i) {
            OnCtrl(kT0 + i * 500000, i % 4 == 0 ? kTtsStop : kSentence, 12, kStateSpeaking);
            std::this_thread::yield();
        }
    });
    static int owner;
    SetLocalOwner(&owner);
    th.emplace_back([&] {
        for (int i = 0; i < 400; ++i) {
            OnState(&owner, kT0 + i * 500000 + 1000, kStateSpeaking, kStateListening, 2);
            std::this_thread::yield();
        }
    });
    std::thread reporter([&] {
        Lines out;
        int64_t now = kT0;
        while (!stop.load()) {
            now += 5000000;
            rep->Run(*s, now, out);
            out.v.clear();
        }
    });
    for (auto& t : th)
        t.join();
    stop.store(true);
    reporter.join();
    g_td.store(nullptr);
    std::printf("concurrency: ok (6 producers + reporter)\n");
}

// A Speaking turn: TTS packets every 60 ms, sentences, then the downlink stops 800 ms before the
// tts stop; Listening; an STT 6 s later. Then an uninterrupted Speaking for 25 s (control
// anchors). Reporter every 5 s.
void TestScenario() {
    Reset();
    auto s = std::make_unique<State>();
    auto rep = std::make_unique<Reporter>();
    g_td.store(s.get());
    static int main_task, other_task;
    Lines out;
    int64_t now = kT0;
    int64_t next_report = kT0 + 5000000;
    std::array<int16_t, kFrames * 2> m{};
    std::array<int16_t, kFrames> r{};
    std::vector<int16_t> o(160, 0);
    size_t idx = 0;
    bool speaking = false, rx_on = false;
    int64_t last_rx = 0;
    auto step = [&](int64_t until) {
        for (; now < until; now += kBlockUs) {
            for (size_t i = 0; i < kFrames; ++i, ++idx) {
                m[2 * i] = Sine(speaking ? 300 : 30, 200, idx);
                m[2 * i + 1] = Sine(speaking ? 280 : 28, 200, idx);
                r[i] = Sine(speaking && rx_on ? 8000 : 0, 300, idx);
            }
            s->OnInputBlock(m.data(), r.data(), kFrames, now);
            s->OnAfeOutput(now + 32000, o.data(), o.size(), false);
            if (now % 60000 == 0) {
                s->OnSend(now, 40, true);
                if (rx_on) {
                    last_rx = now + 3000;
                    OnRx(&rx_task_a, last_rx, 120);
                }
            }
            if (now >= next_report) {
                rep->Run(*s, now, out);
                next_report += 5000000;
            }
        }
    };
    // A transition from another task before the owner is registered is never queued and does
    // not take the ownership (the activation task can change the state early in the boot).
    OnState(&other_task, now, 1, 9, 2);
    CHECK(s->local.pending() == 0 && g_foreign.load() == (0x100u | 9));
    SetLocalOwner(&main_task);
    OnState(&main_task, now, 9, kStateIdle, 2);
    step(kT0 + 2000000);
    OnState(&main_task, now, kStateIdle, kStateListening, 2);
    step(kT0 + 3000000);
    OnCtrl(now, kTtsStart, 0, kStateListening);
    OnState(&main_task, now + 20000, kStateListening, kStateSpeaking, 2);
    speaking = rx_on = true;
    OnCtrl(now + 30000, kSentence, 42, kStateSpeaking);
    step(kT0 + 9000000);
    OnCtrl(now, kSentence, 57, kStateSpeaking);
    const int64_t sent_t = now;
    step(kT0 + 10600000);
    rx_on = false;  // downlink stops 1.2 s before the tts stop
    step(kT0 + 11800000);
    const int64_t stop_t = now, rx_before_stop = last_rx;
    OnCtrl(stop_t, kTtsStop, 0, kStateSpeaking);
    OnState(&other_task, stop_t + 5000, kStateSpeaking, kStateSpeaking, 2);  // foreign: not queued
    OnState(&main_task, stop_t + 40000, kStateSpeaking, kStateListening, 2);
    speaking = false;
    step(kT0 + 17800000);
    OnCtrl(now, kStt, 10, kStateListening);
    step(kT0 + 20000000);
    // Uninterrupted Speaking, 25 s.
    OnCtrl(now, kTtsStart, 0, kStateListening);
    OnState(&main_task, now + 20000, kStateListening, kStateSpeaking, 2);
    speaking = rx_on = true;
    step(kT0 + 46000000);
    rep->Run(*s, now, out);
    step(kT0 + 52000000);
    rep->Run(*s, now, out);

    // Events: in time order, foreign transition not queued but stored.
    CHECK(out.Count("td-ev ") >= 10);
    CHECK(g_foreign.load() == (0x100u | kStateSpeaking));
    for (auto& l : out.v) {
        CHECK(l.size() < 400);
        CHECK(l.find("text") == std::string::npos);
    }
    // First snapshot: the stop merged with the end of Speaking (why = 1 | 8).
    const std::string* snap = nullptr;
    for (size_t n = 0; const std::string* l = out.Find("td-snap ", n); ++n)
        if (snap == nullptr && (Field(*l, "why") & kWhyStop))
            snap = l;
    CHECK(snap != nullptr);
    if (std::getenv("TD_DUMP"))
        for (auto& l : out.v)
            std::printf("%s\n", l.c_str());
    CHECK(Field(*snap, "t") == stop_t);
    CHECK(Field(*snap, "why") == (kWhyStop | kWhySpkEnd));
    CHECK(Field(*snap, "st") == kStateSpeaking);
    const long rxage = long((stop_t - rx_before_stop) / 1000);
    CHECK(Field(*snap, "rxage") == rxage);
    CHECK(Field(*snap, "rx1s") == 0);
    CHECK(Field(*snap, "gap2s") >= rxage);
    CHECK(std::labs(Field(*snap, "spk") - (11800 - 3020)) <= 1);
    const auto sent = snap->substr(snap->find(" sent=") + 6);
    CHECK(std::strtol(sent.c_str(), nullptr, 10) == (stop_t - sent_t) / 1000);
    CHECK(sent.find("/57/") != std::string::npos);
    // Series follow the header, 41 values each; rx is zero after the downlink stop.
    size_t at = 0;
    for (size_t i = 0; i < out.v.size(); ++i)
        if (&out.v[i] == snap)
            at = i;
    const char* names[] = {"td-m1 ", "td-m2 ", "td-rf ", "td-out ", "td-vad ", "td-rx ", "td-up "};
    for (int k = 0; k < 7; ++k) {
        const auto& l = out.v[at + 1 + k];
        CHECK(l.rfind(names[k], 0) == 0);
        const auto v = Values(l);
        CHECK(v.size() == kPreBins + kPostBins + 1);
        for (auto& x : v)
            CHECK(!x.empty() && x != "e" && x != "?");
    }
    {
        const auto rx = Values(out.v[at + 6]);
        CHECK(rx[kPreBins] == "0" && rx[kPreBins - 9] == "0" && rx[kPreBins - 20] != "0");
        const auto rf = Values(out.v[at + 3]);
        CHECK(std::stoi(rf[kPreBins - 20]) > -20 && std::stoi(rf[kPreBins]) == -99);
        const auto m1 = Values(out.v[at + 1]);
        CHECK(std::stoi(m1[kPreBins - 20]) > std::stoi(m1[kPreBins + 5]) + 15);
    }
    // The STT has its own snapshot; the long Speaking gets control anchors (why = 32).
    bool stt = false;
    size_t control = 0;
    for (size_t n = 0; const std::string* l = out.Find("td-snap ", n); ++n) {
        stt |= Field(*l, "why") == kWhyStt;
        if (Field(*l, "why") == kWhyControl) {
            ++control;
            CHECK(Field(*l, "st") == kStateSpeaking && Field(*l, "spk") >= 3000);
            CHECK(Field(*l, "rx1s") >= 15);
            const long sent_age = std::strtol(l->c_str() + l->find(" sent=") + 6, nullptr, 10);
            CHECK(sent_age >= 0);  // the context is never from after the anchor
        }
    }
    CHECK(stt);
    CHECK(control >= 2);
    const auto& c = rep->counters();
    CHECK(c.late == 0 && c.full == 0 && c.torn == 0 && c.merged >= 1);
    CHECK(out.Count("td t=") >= 10);
    g_td.store(nullptr);
    std::printf("scenario: ok (stop+spk_end merged, rxage %ld ms, %zu control windows, STT)\n",
                Field(*snap, "rxage"), control);
}

// Many anchors at once: the queue holds 4, at most 2 dumps per report, old ones are late.
void TestAnchorLimits() {
    Reset();
    auto s = std::make_unique<State>();
    auto rep = std::make_unique<Reporter>();
    g_td.store(s.get());
    Lines out;
    for (int i = 0; i < 6; ++i)
        OnCtrl(kT0 + i * 1500000, kTtsStop, 0, kStateSpeaking);
    rep->Run(*s, kT0 + 9000000, out);
    CHECK(rep->counters().made == 4 && rep->counters().full == 2);
    CHECK(rep->counters().dumped == 2 && rep->anchors() == 2);
    rep->Run(*s, kT0 + 30000000, out);  // far too late for the remaining two
    CHECK(rep->counters().late == 2 && rep->anchors() == 0);
    // Merging: two stops 0.5 s apart give one anchor.
    auto rep2 = std::make_unique<Reporter>();
    OnCtrl(kT0 + 40000000, kTtsStop, 0, kStateSpeaking);
    OnCtrl(kT0 + 40500000, kStt, 4, kStateListening);
    rep2->Run(*s, kT0 + 42000000, out);
    CHECK(rep2->counters().made == 1 && rep2->counters().merged == 1);
    CHECK(out.Find("td-snap ") != nullptr);
    g_td.store(nullptr);
    std::printf("anchors: ok (queue 4, 2 dumps per report, late, merge)\n");
}

void TestMarks() {
    Reset();
    auto s = std::make_unique<State>();
    auto rep = std::make_unique<Reporter>();
    g_td.store(s.get());
    static int main_task;
    SetLocalOwner(&main_task);
    Lines out;
    OnState(&main_task, kT0, 1, kStateSpeaking, 2);
    MarkClose(kT0 + 100000, kCloseNoBye);
    OnState(&main_task, kT0 + 150000, kStateSpeaking, kStateIdle, 2);
    OnCtrl(kT0 + 90000, kGoodbye, 1, kStateSpeaking);
    MarkBrokerDown(kT0 + 200000);
    rep->Run(*s, kT0 + 5000000, out);
    const std::string* st = out.Find("td-ev t=" + std::to_string(kT0 + 150000));
    CHECK(st != nullptr && Field(*st, "close") == kCloseNoBye);
    CHECK(Field(*st, "cage") >= 46 && Field(*st, "cage") <= 54);  // 50 ms, 4 ms resolution
    CHECK(out.Count("td-mark k=close kind=2") == 1 && out.Count("td-mark k=broker_down") == 1);
    // The goodbye (t=90 ms) is printed before the transition (t=150 ms): merged time order.
    size_t bye = 0, tr = 0;
    for (size_t i = 0; i < out.v.size(); ++i) {
        if (out.v[i].find("k=goodbye") != std::string::npos)
            bye = i;
        if (&out.v[i] == st)
            tr = i;
    }
    CHECK(bye != 0 && bye < tr);
    rep->Run(*s, kT0 + 10000000, out);
    CHECK(out.Count("td-mark k=close") == 1);  // printed once per change
    g_td.store(nullptr);
    std::printf("marks: ok (close kind and age on the transition, goodbye order, broker down)\n");
}

// One writer updating the SAME bin many times (as every producer does inside a 100 ms bin) and
// one reader: an accepted record is always one single update (no mixed words).
void TestSeqlockSameBin() {
    auto r = std::make_unique<BinRing<6, 4>>();
    std::atomic<bool> stop{false};
    std::thread w([&] {
        for (uint32_t k = 1; k < 3000000 && !stop.load(std::memory_order_relaxed); ++k)
            r->Publish(7, {k, k, k, k, k, k});
        stop.store(true);
    });
    uint64_t ok = 0, torn = 0;
    while (!stop.load(std::memory_order_relaxed)) {
        BinRing<6, 4>::Words v{};
        const auto res = r->Read(7, v);
        if (res == BinRing<6, 4>::kOk) {
            for (auto x : v)
                CHECK(x == v[0]);
            ++ok;
        } else {
            torn += res == BinRing<6, 4>::kTorn;
        }
    }
    w.join();
    CHECK(ok > 0);
    std::printf("seqlock same bin: ok (%llu consistent, %llu torn, 0 mixed)\n",
                (unsigned long long)ok, (unsigned long long)torn);
}

// rx producers: a handover after a pause is not suspect; a change of task while the previous
// one received < 1 s ago marks the bins around it as suspect, shown as "c" and never valid.
void TestRxOverlap() {
    Reset();
    auto s = std::make_unique<State>();
    auto rep = std::make_unique<Reporter>();
    g_td.store(s.get());
    const int64_t base = int64_t(BinOf(kT0) + 1) * kBinUs;
    for (int i = 0; i < 20; ++i)
        OnRx(&rx_task_a, base + i * 60000, 100);
    OnRx(&rx_task_b, base + 3000000, 100);  // new channel 1.86 s later: plain handover
    CHECK(s->rx_switches.load() == 1 && s->rx_overlaps.load() == 0);
    for (uint32_t b = BinOf(base) - 2; b < BinOf(base) + 40; ++b)
        CHECK(!s->RxSuspect(b));
    const int64_t t2 = base + 3060000;
    OnRx(&rx_task_a, t2, 100);  // the old task again, 60 ms later: overlap
    OnRx(&rx_task_b, t2 + 20000, 100);
    CHECK(s->rx_overlaps.load() == 2);
    CHECK(s->RxSuspect(BinOf(t2) - 1) && s->RxSuspect(BinOf(t2)) && s->RxSuspect(BinOf(t2) + 1));
    for (int i = 1; i < 30; ++i)
        OnRx(&rx_task_b, t2 + 20000 + i * 60000, 100);
    OnCtrl(t2 + 500000, kTtsStop, 0, kStateSpeaking);
    Lines out;
    rep->Run(*s, t2 + 5000000, out);
    const std::string* snap = out.Find("td-snap ");
    CHECK(snap != nullptr);
    CHECK(Field(*snap, "rxc") == 3);
    CHECK(Field(*snap, "rx1s") == -1 && Field(*snap, "gap2s") == -1 && Field(*snap, "rxage") == -1);
    const std::string* rx = nullptr;
    for (auto& l : out.v)
        if (l.rfind("td-rx ", 0) == 0)
            rx = &l;
    CHECK(rx != nullptr);
    size_t c = 0;
    for (auto& v : Values(*rx))
        c += v == "c";
    CHECK(c == 3);
    const std::string* td = out.Find("td t=");
    CHECK(td != nullptr && td->find(" rxsw=3/2") != std::string::npos);
    // Two receive tasks really concurrent: no data race (TSan) and the bins are suspect.
    auto s2 = std::make_unique<State>();
    g_td.store(s2.get());
    std::atomic<int> ready{0};
    auto producer = [&](int* task, int64_t t0) {
        ready.fetch_add(1);  // test harness only
        while (ready.load() < 2) {
        }
        for (int i = 0; i < 20000; ++i)
            OnRx(task, t0 + i * 10, 100);  // both within the same few bins
    };
    std::thread ta(producer, &rx_task_a, base), tb(producer, &rx_task_b, base);
    ta.join();
    tb.join();
    CHECK(s2->rx_total.load() > 0);
    if (s2->rx_switches.load() > 0) {
        CHECK(s2->rx_overlaps.load() > 0 && s2->RxSuspect(BinOf(base)));
    }
    // After the overlap a single writer publishes consistent records again (parity repaired).
    for (int i = 0; i < 5; ++i)
        OnRx(&rx_task_b, base + 400000 + i * 60000, 100);
    BinRing<kNetWords>::Words w{};
    CHECK(s2->rx.Read(BinOf(base + 400000 + 4 * 60000), w) == BinRing<kNetWords>::kOk);
    g_td.store(nullptr);
    std::printf(
        "rx overlap: ok (handover not suspect, overlap -> 3 bins \"c\", metrics -1, "
        "concurrent producers: %lu switches / %lu overlaps)\n",
        (unsigned long)s2->rx_switches.load(), (unsigned long)s2->rx_overlaps.load());
}

void TestUnpublished() {
    Reset();
    static int main_task;
    SetLocalOwner(&main_task);
    OnRx(&rx_task_a, kT0, 10);
    OnCtrl(kT0, kTtsStop, 0, kStateSpeaking);
    OnState(&main_task, kT0, kStateSpeaking, kStateListening, 2);
    CHECK(g_last_rx_ms.load() != 0 && g_state.load() == kStateListening);
    std::printf("unpublished: ok (producers ignore missing buffers)\n");
}

}  // namespace

int main() {
    TestEnergy();
    TestAfe();
    TestNet();
    TestRingSemantics();
    TestSeqlockConcurrent();
    TestConcurrentProducers();
    TestScenario();
    TestAnchorLimits();
    TestMarks();
    TestSeqlockSameBin();
    TestRxOverlap();
    TestUnpublished();
    std::printf("turn diag: all ok\n");
    return 0;
}
