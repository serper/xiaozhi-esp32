// Host tests of audio/shadow_gate.h (shadow uplink gate). Built by test_shadow_gate.py.
// Everything here is synthetic: VAD sequences stand for scenarios, not for physical evidence.
#include "audio/shadow_gate.h"

#include <cassert>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace shadowgate;

constexpr uint32_t kChunk = 512;  // AFE fetch chunk of this board (32 ms)
constexpr int64_t kChunkUs = 32000;

struct Rec {
    std::vector<Event> ev;
    void operator()(const Event& e) { ev.push_back(e); }
    size_t Count(uint8_t kind, int policy = -2) const {
        size_t n = 0;
        for (auto& e : ev)
            n += e.kind == kind && (policy == -2 || e.policy == policy);
        return n;
    }
    const Event* First(uint8_t kind, int policy) const {
        for (auto& e : ev)
            if (e.kind == kind && e.policy == policy)
                return &e;
        return nullptr;
    }
    const Event* Last(uint8_t kind, int policy) const {
        const Event* r = nullptr;
        for (auto& e : ev)
            if (e.kind == kind && e.policy == policy)
                r = &e;
        return r;
    }
};

// Independent checker of the simulated transmitter, run after every chunk: one delivery per
// slot at most, strictly increasing delivered frame numbers, no frame delivered twice, drops only
// of VAD-off frames while the gate is closed, delay <= kMaxDelayFrames, rewinds only over
// silenced frames.
struct Checker {
    struct P {
        int64_t last_delivered = -1;
        std::map<uint64_t, uint8_t> seen;  // frame -> last observed state
        std::map<uint64_t, int> deliveries;
        uint64_t prev_next = 0;
        bool was_open = false;
    };
    std::array<P, kPolicies> p{};
    uint64_t drops = 0, rewinds = 0, deliveries = 0;

    void Check(const Core& core) {
        const uint64_t n = core.frames();
        const uint64_t lo = n > 20 ? n - 20 : 0;
        for (size_t i = 0; i < kPolicies; ++i) {
            auto& q = p[i];
            assert(core.lag(i) <= kMaxDelayFrames);
            if (core.next(i) < q.prev_next) {
                ++rewinds;
                for (uint64_t x = core.next(i); x < q.prev_next; ++x) {
                    assert(q.seen.count(x) && q.seen[x] == kSilenced);  // only silenced frames
                    assert(core.frame_state(i, x) == kPending);
                }
            }
            int new_deliveries = 0;
            for (uint64_t x = lo; x < n; ++x) {
                const uint8_t st = core.frame_state(i, x);
                const uint8_t before = q.seen.count(x) ? q.seen[x] : uint8_t(kPending);
                if (st != before) {
                    if (st == kDelivered) {
                        ++new_deliveries;
                        ++deliveries;
                        assert(++q.deliveries[x] == 1);
                        assert(int64_t(x) > q.last_delivered);
                        q.last_delivered = int64_t(x);
                    } else if (st == kDropped) {
                        ++drops;
                        assert(!core.frame_vad(x));  // never a VAD-on frame
                        assert(!core.open(i));       // closed at the slot (decisions precede it)
                    }
                }
                q.seen[x] = st;
            }
            assert(new_deliveries <= 1);  // cadence: one frame per 60 ms slot
            q.prev_next = core.next(i);
            q.was_open = core.open(i);
            while (!q.seen.empty() && q.seen.begin()->first + 40 < n)
                q.seen.erase(q.seen.begin());
        }
    }
};

// Drives a Core with one VAD value per 32 ms chunk; state per chunk; ref age per chunk.
struct Sim {
    Core core;
    Counters c;
    Rec rec;
    Checker chk;
    int64_t t = 0;
    void Step(bool vad, bool speaking = true, uint32_t ref_age = kRefAgeCapMs) {
        t += kChunkUs;
        core.Chunk(t, kChunk, vad, speaking, ref_age, c, rec);
        chk.Check(core);
    }
    void Run(int chunks, bool vad, bool speaking = true, uint32_t ref_age = kRefAgeCapMs) {
        for (int i = 0; i < chunks; ++i)
            Step(vad, speaking, ref_age);
    }
};

static int Chunks(int ms) { return (ms + 31) / 32; }

// Echo residual without intervention: VAD bursts shorter than 300 ms never open any policy.
static void TestEchoResidual() {
    Sim s;
    s.Run(10, false);
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> on(1, 8), off(4, 20);  // 32..256 ms on, 128..640 ms off
    int bursts = 0;
    for (int b = 0; b < 400; ++b) {
        s.Run(on(rng), true, true, 10);
        s.Run(off(rng), false, true, 10);
        ++bursts;
    }
    assert(s.rec.Count(kOpen) == 0);
    assert(s.c.runs.load() == uint32_t(bursts));
    for (auto& e : s.rec.ev)
        if (e.kind == kRun)
            assert(e.b == 1000 && e.d == 10 && e.a >= 32 && e.a <= 256);
    for (size_t i = 0; i < kPolicies; ++i)
        assert(s.core.lag(i) == 0 && s.c.p[i].dropped.load() == 0);
    std::printf("echo residual: %d bursts <= 256 ms, %u s speaking, opens 0/0/0: ok\n", bursts,
                s.c.speaking_ms.load() / 1000);
}

// Near voice during playback: 1.2 s of VAD. Persistence, coverage, simulated latency and the
// recovery of the delay are checked separately.
static void TestNearVoice() {
    Sim s;
    s.Run(20, false);
    s.Run(Chunks(1200), true);
    for (int p = 0; p < 3; ++p) {
        auto* o = s.rec.First(kOpen, p);
        assert(o != nullptr);
        assert(o->a == (p == 0 ? 320u : 512u));          // detector persistence (chunk-rounded)
        assert((o->flags & kFlagCovered) && o->l == 0);  // coverage of the start (with lead)
        assert(o->c >= o->b - 2 && o->c <= o->b - 1);    // simulated delay (frames)
        assert(o->c <= kMaxDelayFrames);
        assert(s.core.open(p) && s.core.lag(p) == o->c);  // delay constant while open
    }
    s.Run(Chunks(600) - 1, false);
    for (int p = 0; p < 3; ++p)
        assert(s.core.open(p));
    s.Run(1, false);
    for (int p = 0; p < 3; ++p) {
        assert(!s.core.open(p));
        auto* cl = s.rec.First(kClose, p);
        assert(cl && cl->reason == kVadOff);
    }
    s.Run(Chunks(2000), false);
    for (int p = 0; p < 3; ++p) {
        assert(s.core.lag(p) == 0);  // recovery of the delay
        assert(s.rec.First(kLagClear, p) != nullptr);
        assert(s.c.p[p].dropped.load() > 0);
    }
    std::printf(
        "near voice: persistence 320/512/512 ms, covered, delay %u/%u/%u frames, recovered: ok\n",
        unsigned(s.rec.First(kOpen, 0)->c), unsigned(s.rec.First(kOpen, 1)->c),
        unsigned(s.rec.First(kOpen, 2)->c));
}

// Short commands: 400 ms of speech opens only the 300 ms policy (documented risk for 500 ms).
static void TestShortCommands() {
    Sim s;
    s.Run(20, false);
    s.Run(Chunks(400), true);
    s.Run(40, false);
    assert(s.rec.Count(kOpen, 0) == 1 && s.rec.Count(kOpen, 1) == 0 && s.rec.Count(kOpen, 2) == 0);
    Sim l;
    l.Run(20, false);
    l.Run(Chunks(520), true);
    assert(l.rec.Count(kOpen, 1) == 1 && l.rec.Count(kOpen, 2) == 1);
    std::printf("short commands: 400 ms opens 300 only; 520 ms opens all: ok\n");
}

// Soft / intermittent voice: VAD on 160 ms, off 64 ms. Without bridging no run reaches 300 ms;
// the 96 ms bridge joins them and opens.
static void TestSoftIntermittent() {
    Sim s;
    s.Run(20, false);
    for (int k = 0; k < 8; ++k) {
        s.Run(5, true);
        s.Run(2, false);
    }
    assert(s.rec.Count(kOpen, 0) == 0 && s.rec.Count(kOpen, 1) == 0);
    assert(s.rec.Count(kOpen, 2) == 1);
    Sim g;
    g.Run(20, false);
    for (int k = 0; k < 8; ++k) {
        g.Run(5, true);
        g.Run(4, false);
    }
    assert(g.rec.Count(kOpen) == 0);
    std::printf("soft/intermittent: 160/64 ms opens bridged only; 160/128 ms opens none: ok\n");
}

// Head of the queue with VAD on while the incoming frame has VAD off: never dropped; the delay
// only decreases once the head is VAD off.
static void TestHeadVadIncomingSilent() {
    Sim s;
    const int p = 1;
    s.Run(20, false);
    s.Run(Chunks(1500), true);
    const uint32_t d0 = s.core.lag(p);
    assert(d0 >= 9);
    // close after 600 ms of silence; the queue still holds the tail of the speech
    while (s.core.open(p))
        s.Step(false);
    int head_on_slots = 0, head_off_slots = 0;
    for (int k = 0; k < Chunks(1500) && s.core.lag(p) > 0; ++k) {
        const uint64_t frames_before = s.core.frames();
        const uint64_t head = s.core.next(p);
        const uint32_t lag_before = s.core.lag(p);
        const bool head_vad = s.core.frame_vad(head);
        s.Step(false);
        if (s.core.frames() == frames_before)
            continue;  // no slot in this chunk
        if (head_vad) {
            ++head_on_slots;
            assert(s.core.frame_state(p, head) == kDelivered);
            assert(s.core.lag(p) == lag_before);  // nothing dropped: delay unchanged
        } else {
            ++head_off_slots;
            assert(s.core.frame_state(p, head) == kDropped);
            assert(s.core.lag(p) + 1 == lag_before || s.core.lag(p) == 0);
        }
    }
    assert(head_on_slots > 0 && head_off_slots > 0 && s.core.lag(p) == 0);
    std::printf("head VAD on, incoming silent: %d slots kept, %d dropped, delay %u -> 0: ok\n",
                head_on_slots, head_off_slots, d0);
}

// Reopenings after a close. While the delay is still pending, or shortly after it cleared, the
// lead frames before the new run can have been dropped from the head (they were VAD off): the
// opening is then reported uncovered with the lost frames. Once the dropped frames are older than
// the lead, a new opening rewinds over silenced frames and keeps the start.
static void TestReopen() {
    int pending = 0, pending_uncovered = 0, cleared = 0, cleared_uncovered = 0;
    int first_safe_gap = -1;
    for (int gap_ms = 0; gap_ms <= 1600; gap_ms += 32) {
        Sim s;
        const int p = 0;
        s.Run(20, false);
        s.Run(Chunks(1200), true);
        while (s.core.open(p))
            s.Step(false);
        s.Run(Chunks(gap_ms), false);
        const bool delayed_before = s.core.lag(p) > 0;
        const size_t opens = s.rec.Count(kOpen, p);
        s.Run(Chunks(600), true);
        assert(s.rec.Count(kOpen, p) == opens + 1);
        const Event* o = s.rec.Last(kOpen, p);
        const bool cov = o->flags & kFlagCovered;
        assert(cov == (o->l == 0));
        assert(o->l <= o->b);
        if (delayed_before) {
            ++pending;
            pending_uncovered += !cov;
        } else {
            ++cleared;
            cleared_uncovered += !cov;
        }
        if (cov && first_safe_gap < 0)
            first_safe_gap = gap_ms;
        if (gap_ms >= 900)
            assert(cov);  // dropped frames are older than the lead by then
        s.Run(Chunks(3000), false);
        assert(s.core.lag(p) == 0);
    }
    assert(pending > 0 && pending_uncovered == pending && cleared > 0);
    std::printf(
        "reopen: %d with delay pending (all uncovered: lead dropped), %d after clear (%d "
        "uncovered), covered from a %d ms gap: ok\n",
        pending, cleared, cleared_uncovered, first_safe_gap);
}

// Listening and Idle: never gated, no runs or openings; Speaking exit closes open gates; the
// delay keeps being recovered (observed) in Listening; live frames in Listening are delivered.
static void TestStateChanges() {
    Sim s;
    s.Run(Chunks(2000), true, false);
    assert(s.rec.Count(kOpen) == 0 && s.c.runs.load() == 0 && s.c.speaking_ms.load() == 0);
    for (size_t i = 0; i < kPolicies; ++i)
        assert(s.core.frame_state(i, s.core.frames() - 1) == kDelivered);
    for (int k = 0; k < 30; ++k) {
        s.Run(3, true, true);
        s.Run(3, true, false);
    }
    assert(s.rec.Count(kOpen) == 0);
    assert(s.c.speak_starts.load() == 30 && s.rec.Count(kSpeakStart) == 30 &&
           s.rec.Count(kSpeakEnd) == 30);
    s.Run(Chunks(700), true, true);
    assert(s.core.open(0) && s.core.open(1));
    s.Step(true, false);  // Speaking ends during the run
    assert(!s.core.open(0) && !s.core.open(1) && !s.core.open(2));
    const Event& end = s.rec.ev[s.rec.ev.size() - 1];
    assert(end.kind == kSpeakEnd && end.b == 7 && end.c > 0);
    assert(s.rec.Last(kClose, 0)->reason == kStateExit);
    s.Run(Chunks(1500), false, false);
    bool listening_clear = false;
    for (size_t i = 0; i < kPolicies; ++i)
        assert(s.core.lag(i) == 0);
    for (auto& e : s.rec.ev)
        listening_clear |= e.kind == kLagClear && (e.flags & kFlagListening);
    assert(listening_clear);
    // Speaking -> Listening -> Speaking with VAD continuously on: a run never crosses an exit
    Sim r;
    r.Run(20, false);
    r.Run(Chunks(256), true, true);
    r.Run(2, true, false);
    r.Run(Chunks(256), true, true);
    assert(r.rec.Count(kOpen) == 0);
    std::printf(
        "state changes: Listening untouched, toggles 0 opens, exit closes (mask 7), delay "
        "recovered "
        "in Listening, runs split by exits: ok\n");
}

// Audio interruptions and P4 episodes.
static void TestDiscontinuities() {
    Sim s;
    s.Run(20, false);
    s.Run(Chunks(256), true);
    s.core.Discontinuity(s.t, 0, s.c, s.rec);  // AFE reset served (P4 episode) mid-run
    s.Run(Chunks(256), true);
    assert(s.rec.Count(kOpen) == 0);  // 256 + 256 ms but split by the reset
    s.Run(Chunks(100), true);
    assert(s.rec.Count(kOpen, 0) == 1);
    assert(s.c.disc.load() == 1 && s.rec.Count(kDisc) == 1);
    // reset and output reset while a delay is pending: the delay line keeps its order
    const uint32_t lag = s.core.lag(0);
    assert(lag > 0);
    s.core.Discontinuity(s.t, 0, s.c, s.rec);
    s.core.OutputReset();  // the real output buffer is cleared: partial frame discarded
    s.Run(Chunks(3000), false);
    for (size_t i = 0; i < kPolicies; ++i)
        assert(s.core.lag(i) == 0);
    // the device wrapper turns a 250 ms fetch gap into a discontinuity
    Engine e;
    g_speaking.store(true);
    int64_t t = 1000000;
    for (int i = 0; i < 5; ++i)
        e.OnChunk(t += kChunkUs, kChunk, true);
    e.OnChunk(t += 250000, kChunk, true);
    assert(e.counters().disc.load() == 1);
    Event ev;
    bool gap = false;
    while (e.events().Pop(ev))
        gap |= ev.kind == kDisc && ev.a == 250;
    assert(gap);
    g_speaking.store(false);
    e.OnChunk(t += kChunkUs, kChunk, false);
    e.OnAfeReset(t);
    assert(e.counters().disc.load() == 1);  // outside Speaking: not counted
    std::printf(
        "discontinuities: reset splits runs, delay line survives resets, 250 ms gap detected: "
        "ok\n");
}

// Coverage of the start against the frame model, every phase of the run start versus frame
// boundaries and several run lengths: covered openings have every frame from the run start minus
// the lead delivered, in order, after the opening.
static void TestCoverage() {
    int scenarios = 0, covered = 0;
    for (int run_ms : {320, 400, 512, 600, 700, 900, 1500}) {
        for (int offset = 0; offset < 30; ++offset) {
            Sim s;
            const int p = 1;
            s.Run(25 + offset, false);
            const uint64_t start_pos = s.core.position();
            s.Run(Chunks(run_ms), true);
            s.Run(Chunks(3000), false);
            ++scenarios;
            const Event* o = s.rec.First(kOpen, p);
            if (run_ms < 512) {
                assert(o == nullptr);
                continue;
            }
            assert(o != nullptr && (o->flags & kFlagCovered));
            ++covered;
            const uint64_t lead = uint64_t(kOnsetLeadMs) * kSamplesPerMs;
            const uint64_t e = s.core.FrameOf(start_pos - lead);
            const uint64_t last_run =
                s.core.FrameOf(start_pos + uint64_t(Chunks(run_ms)) * kChunk - 1);
            for (uint64_t x = e; x <= last_run; ++x)
                assert(s.core.frame_state(p, x) == kDelivered ||
                       x + kHistFrames <= s.core.frames());  // older history overwritten
        }
    }
    assert(covered == 7 * 30 - 2 * 30);
    std::printf("coverage: %d scenarios, %d openings, all covered and delivered in order: ok\n",
                scenarios, covered);
}

// Cadence and order under a random mix of VAD, Speaking/Listening changes, resets and output
// resets, checked by the independent Checker after every chunk.
static void TestCadenceRandom() {
    Sim s;
    std::mt19937 rng(23);
    std::uniform_int_distribution<int> len(1, 40), kind(0, 99);
    bool speaking = true;
    for (int seg = 0; seg < 3000; ++seg) {
        const int k = kind(rng);
        if (k < 3)
            speaking = !speaking;
        else if (k < 5)
            s.core.Discontinuity(s.t, 0, s.c, s.rec);
        else if (k < 6)
            s.core.OutputReset();
        s.Run(len(rng), k % 2 == 0, speaking);
    }
    assert(s.chk.deliveries > 1000 && s.chk.drops > 0 && s.chk.rewinds > 0);
    std::printf(
        "cadence: %llu deliveries, %llu drops (all VAD off, gate closed), %llu rewinds (only "
        "silenced frames), order kept, one per slot, never twice: ok\n",
        (unsigned long long)s.chk.deliveries, (unsigned long long)s.chk.drops,
        (unsigned long long)s.chk.rewinds);
}

static void TestRing() {
    SpscRing<Event, 64> r;
    Event e;
    for (int i = 0; i < 70; ++i) {
        e.a = uint32_t(i);
        r.Push(e);
    }
    assert(r.dropped() == 6);
    for (int i = 0; i < 64; ++i)
        assert(r.Pop(e) && e.a == uint32_t(i));
    assert(!r.Pop(e));
    SpscRing<Event, 64> q;
    constexpr uint32_t kN = 200000;
    std::thread prod([&] {
        Event x;
        for (uint32_t i = 0; i < kN; ++i) {
            x.a = i;
            x.t_us = int64_t(i) * 3;
            while (!q.Push(x)) {
            }
        }
    });
    uint32_t next = 0;
    while (next < kN) {
        if (q.Pop(e)) {
            assert(e.a == next && e.t_us == int64_t(next) * 3);
            ++next;
        }
    }
    prod.join();
    std::printf("ring: order, drops counted, concurrent consumer: ok\n");
}

static void TestReference() {
    g_ref_last_ms.store(kRefNone);
    assert(Engine::RefAgeMs(5000000) == kRefAgeCapMs);  // not observed yet
    std::vector<int16_t> quiet(160, 300), loud(160, 0);
    loud[37] = -400;
    OnReferenceBlock(quiet.data(), quiet.size(), 1000000);
    assert(g_ref_last_ms.load() == kRefNone);
    OnReferenceBlock(loud.data(), loud.size(), 1000000);
    assert(g_ref_last_ms.load() == 1000);
    assert(Engine::RefAgeMs(1250000) == 250);
    assert(Engine::RefAgeMs(900000) == 0);                         // stamp in the future
    assert(Engine::RefAgeMs(1000000 + 61000000) == kRefAgeCapMs);  // capped
    OnReferenceBlock(loud.data(), loud.size(), 500);               // 0 ms maps to 1 (not "none")
    assert(g_ref_last_ms.load() == 1);
    // near the 32-bit millisecond wrap
    const int64_t wrap_us = int64_t(1) << 32;  // 2^32 ms in us / 1000 -> use ms * 1000
    const int64_t before = (wrap_us - 16) * 1000, after = (wrap_us + 16) * 1000;
    OnReferenceBlock(loud.data(), loud.size(), before);
    assert(g_ref_last_ms.load() == 0xFFFFFFF0u);
    assert(Engine::RefAgeMs(after) == 32);
    assert(Engine::RefAgeMs(before + 2000) == 2);
    assert(RefAge(5, 0xFFFFFFFBu) == 10 && RefAge(0x7FFFFFF0u, 0) == kRefAgeCapMs);
    assert(RefAge(100, 200) == 0 && RefAge(100, 100) == 0);
    std::printf("reference age: none, cap, future, 0 -> 1, wrap at 2^32 ms: ok\n");
}

int main() {
    TestEchoResidual();
    TestNearVoice();
    TestShortCommands();
    TestSoftIntermittent();
    TestHeadVadIncomingSilent();
    TestReopen();
    TestStateChanges();
    TestDiscontinuities();
    TestCoverage();
    TestCadenceRandom();
    TestRing();
    TestReference();
    std::printf("Engine size %zu B, Core size %zu B, Event size %zu B\n", sizeof(Engine),
                sizeof(Core), sizeof(Event));
    std::printf("shadow gate: all ok\n");
    return 0;
}
