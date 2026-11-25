// Host tests of expr::ExpressionModel. Built by scripts/tests/test_expression_model.py with
// sanitizers; prints one line per failed check and exits non-zero if any failed.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "display/expression/expression_model.h"

using namespace expr;

static int g_fail = 0;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_fail;                                                                  \
        }                                                                              \
    } while (0)

// ---- allocation counter: the model must never touch the heap ----
static size_t g_allocs = 0;
static bool g_count = false;
void* operator new(size_t n) {
    if (g_count)
        ++g_allocs;
    void* p = std::malloc(n ? n : 1);
    if (!p)
        std::abort();
    return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

static Config Quiet() {  // no blink, no eye movement: params are a pure function of the look
    Config c;
    c.blink_max_ms = 0;
    c.saccade_max_ms = 0;
    c.continuous_motion = false;
    return c;
}

// Fixed-rate stepping, as a renderer would do while animating.
static uint32_t Run(ExpressionModel& m, uint32_t now, uint32_t ms, uint32_t step = 50) {
    const uint32_t end = now + ms;
    while (static_cast<int32_t>(end - now) > 0) {
        now += step;
        m.Step(now);
    }
    return now;
}

static void Set(ExpressionModel& m, uint32_t& now, DeviceState s, uint32_t settle = 300) {
    m.OnDeviceState(s, now);
    m.Step(now);
    now = Run(m, now, settle);
}

static void CheckInvariants(const EyeParams& p) {
    CHECK(p.eye_w >= 8 && p.eye_w <= 120);
    CHECK(p.eye_h >= 4 && p.eye_h <= 140);
    CHECK(p.spacing >= p.eye_w);
    CHECK(p.spacing + p.eye_w <= 240);  // both eyes inside the screen
    CHECK(p.center_y - p.eye_h / 2 >= 0 && p.center_y + p.eye_h / 2 <= 240);
    CHECK(p.radius >= 0 && p.radius <= (p.eye_w < p.eye_h ? p.eye_w : p.eye_h) / 2);
    CHECK(p.pupil_r >= 0 && p.pupil_r <= (p.eye_w < p.eye_h ? p.eye_w : p.eye_h) / 2);
    CHECK(p.pupil_dx >= -(p.eye_w / 2) && p.pupil_dx <= p.eye_w / 2);
    CHECK(p.pupil_dy >= -(p.eye_h / 2) && p.pupil_dy <= p.eye_h / 2);
    CHECK(p.tilt >= -64 && p.tilt <= 64);
}

static void TestStateMapping() {
    struct Case {
        DeviceState s;
        Visual v;
    } cases[] = {
        {kDeviceStateIdle, Visual::kIdle},
        {kDeviceStateUnknown, Visual::kIdle},
        {kDeviceStateConnecting, Visual::kConnecting},
        {kDeviceStateListening, Visual::kListening},
        {kDeviceStateSpeaking, Visual::kSpeaking},
        {kDeviceStateNotifying, Visual::kNotification},
        {kDeviceStateStarting, Visual::kSystem},
        {kDeviceStateWifiConfiguring, Visual::kSystem},
        {kDeviceStateActivating, Visual::kSystem},
        {kDeviceStateUpgrading, Visual::kSystem},
        {kDeviceStateAudioTesting, Visual::kSystem},
        {kDeviceStateFatalError, Visual::kError},
    };
    for (const Case& c : cases) {
        ExpressionModel m(Quiet(), 7);
        uint32_t now = 1000;
        m.Step(now);
        Set(m, now, c.s);
        CHECK(m.visual() == c.v);
    }
}

static void TestPriorities() {
    // Error beats everything and is immediate.
    {
        ExpressionModel m(Quiet(), 3);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateSpeaking);
        CHECK(m.visual() == Visual::kSpeaking);
        m.OnEmotion("warning", now);
        m.Step(now);  // same instant: no dwell going up
        CHECK(m.visual() == Visual::kError);
        // Moving to Idle (the application does it together with the alert) keeps the error.
        m.OnDeviceState(kDeviceStateIdle, now);
        now = Run(m, now, 300);
        CHECK(m.visual() == Visual::kError);
        // The "neutral" the application sends when it dismisses the alert clears it.
        m.OnEmotion("neutral", now);
        now = Run(m, now, 300);
        CHECK(m.visual() == Visual::kIdle);
    }
    // A new activity clears an error; so does the safety limit.
    {
        ExpressionModel m(Quiet(), 3);
        uint32_t now = 0;
        m.Step(now);
        m.OnEmotion("cloud_off", now);
        now = Run(m, now, 200);
        CHECK(m.visual() == Visual::kError);
        Set(m, now, kDeviceStateConnecting);
        CHECK(m.visual() == Visual::kConnecting);
        m.OnEmotion("cancel", now);
        m.Step(now);
        CHECK(m.visual() == Visual::kError);
        now = Run(m, now, m.config().error_max_ms - 100);
        CHECK(m.visual() == Visual::kError);
        now = Run(m, now, 500);
        CHECK(m.visual() == Visual::kConnecting);
    }
    // Fatal error is sticky whatever the emotions say.
    {
        ExpressionModel m(Quiet(), 3);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateFatalError);
        m.OnEmotion("neutral", now);
        now = Run(m, now, 60000);
        CHECK(m.visual() == Visual::kError);
    }
    // Notification: a flourish when idle, ignored (and counted) during a conversation or error.
    {
        ExpressionModel m(Quiet(), 3);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateIdle);
        m.OnNotification(30000, now);
        now = Run(m, now, 100);
        CHECK(m.visual() == Visual::kNotification);
        now = Run(m, now, m.config().flourish_ms);
        CHECK(m.visual() == Visual::kIdle);
        Set(m, now, kDeviceStateListening);
        m.OnNotification(3000, now);
        now = Run(m, now, 100);
        CHECK(m.visual() == Visual::kListening);
        CHECK(m.stats().notifications_suppressed == 1);
        Set(m, now, kDeviceStateNotifying);
        CHECK(m.visual() == Visual::kNotification);
    }
    // System states rank below a notification and above the conversation looks.
    CHECK(ExpressionModel::Priority(Visual::kError) <
          ExpressionModel::Priority(Visual::kNotification));
    CHECK(ExpressionModel::Priority(Visual::kNotification) <
          ExpressionModel::Priority(Visual::kSystem));
    CHECK(ExpressionModel::Priority(Visual::kSystem) <
          ExpressionModel::Priority(Visual::kSpeaking));
    CHECK(ExpressionModel::Priority(Visual::kSpeaking) <
          ExpressionModel::Priority(Visual::kThinking));
    CHECK(ExpressionModel::Priority(Visual::kThinking) <
          ExpressionModel::Priority(Visual::kListening));
    CHECK(ExpressionModel::Priority(Visual::kListening) <
          ExpressionModel::Priority(Visual::kConnecting));
    CHECK(ExpressionModel::Priority(Visual::kConnecting) <
          ExpressionModel::Priority(Visual::kIdle));
}

static void TestThinking() {
    // Primary path: the transcript of the user while Listening, with no server emotion at all.
    {
        ExpressionModel m(Quiet(), 5);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateListening);
        CHECK(m.visual() == Visual::kListening);
        m.OnTranscript(Role::kUser, false, now);  // a cleared line is not speech
        now = Run(m, now, 100);
        CHECK(m.visual() == Visual::kListening);
        m.OnTranscript(Role::kUser, true, now);
        m.Step(now);
        CHECK(m.visual() == Visual::kThinking && m.thinking());
        // The assistant starts: back to the listening look; Speaking takes over with its state.
        now = Run(m, now, 400);
        m.OnTranscript(Role::kAssistant, true, now);
        now = Run(m, now, 300);
        CHECK(m.visual() == Visual::kListening && !m.thinking());
    }
    // Ignored outside Listening.
    {
        ExpressionModel m(Quiet(), 5);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateIdle);
        m.OnTranscript(Role::kUser, true, now);
        Set(m, now, kDeviceStateSpeaking);
        m.OnTranscript(Role::kUser, true, now);
        CHECK(!m.thinking());
        CHECK(m.visual() == Visual::kSpeaking);
    }
    // Timeout: exact, counted, and the face returns to listening.
    {
        ExpressionModel m(Quiet(), 5);
        uint32_t now = 100;
        m.Step(now);
        Set(m, now, kDeviceStateListening);
        const uint32_t t0 = now;
        m.OnTranscript(Role::kUser, true, t0);
        m.Step(t0);
        m.Step(t0 + 14999);
        CHECK(m.thinking());
        m.Step(t0 + 15000);
        CHECK(!m.thinking());
        CHECK(m.stats().thinking_timeouts == 1);
        m.Step(t0 + 15200);
        CHECK(m.visual() == Visual::kListening);
    }
    // Cancellation: the user talks again, an explicit cancel, Speaking, leaving Listening.
    {
        ExpressionModel m(Quiet(), 5);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateListening);
        m.OnTranscript(Role::kUser, true, now);
        m.OnVoiceActivity(true, now);
        CHECK(!m.thinking() && m.stats().thinking_cancelled == 1);
        m.OnTranscript(Role::kUser, true, now);
        m.CancelThinking(now);
        CHECK(!m.thinking() && m.stats().thinking_cancelled == 2);
        m.OnTranscript(Role::kUser, true, now);
        m.OnDeviceState(kDeviceStateSpeaking, now);
        CHECK(!m.thinking());
        Set(m, now, kDeviceStateListening);
        m.OnTranscript(Role::kUser, true, now);
        m.OnDeviceState(kDeviceStateIdle, now);
        CHECK(!m.thinking());
        // Re-entering Listening never starts in Thinking.
        Set(m, now, kDeviceStateListening);
        CHECK(!m.thinking() && m.visual() == Visual::kListening);
    }
    // The server emotion is an extra trigger only while Listening, and has no effect elsewhere.
    {
        ExpressionModel m(Quiet(), 5);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateSpeaking);
        m.OnEmotion("thinking", now);
        CHECK(!m.thinking());
        Set(m, now, kDeviceStateListening);
        m.OnEmotion("thinking", now);
        CHECK(m.thinking());
    }
}

static void TestDwell() {
    ExpressionModel m(Quiet(), 9);
    uint32_t now = 0;
    m.Step(now);
    Set(m, now, kDeviceStateIdle);
    m.OnDeviceState(kDeviceStateListening, now);  // an upgrade is shown at once
    m.Step(now);
    CHECK(m.visual() == Visual::kListening);
    m.OnDeviceState(kDeviceStateIdle, now + 30);
    m.Step(now + 100);
    CHECK(m.visual() == Visual::kListening);  // a downgrade waits for the minimum dwell
    CHECK(m.NextWakeDelay(now + 100) <= 50);
    m.Step(now + 160);
    CHECK(m.visual() == Visual::kIdle);
}

static void TestEmotionsAndMood() {
    ExpressionModel m(Quiet(), 11);
    uint32_t now = 0;
    m.Step(now);
    Set(m, now, kDeviceStateSpeaking);
    const EyeParams neutral = m.params();
    m.OnEmotion("happy", now);
    now = Run(m, now, 400);
    CHECK(m.params().lid_bottom > neutral.lid_bottom);  // smile
    CHECK(m.mood(now) == Mood::kHappy);
    m.OnEmotion("angry", now);
    now = Run(m, now, 400);
    CHECK(m.params().tilt > 0);
    m.OnEmotion("sad", now);
    now = Run(m, now, 400);
    CHECK(m.params().tilt < 0);
    // It expires by itself.
    now = Run(m, now, m.config().mood_ttl_ms + 400);
    CHECK(m.mood(now) == Mood::kNeutral);
    CHECK(m.params() == neutral);
    // Unknown names are counted, never fatal, and do not clear an error.
    m.OnEmotion("error", now);
    m.OnEmotion("no_such_emotion", now);
    m.OnEmotion(nullptr, now);
    CHECK(m.stats().unknown_emotions == 1);
    m.Step(now);
    CHECK(m.visual() == Visual::kError);
    // Alert icons that only describe a system activity never clear an error either.
    m.OnEmotion("cloud_download", now);
    m.Step(now);
    CHECK(m.visual() == Visual::kError);
    // A mood is not applied to the idle face.
    ExpressionModel idle(Quiet(), 11);
    uint32_t t = 0;
    idle.Step(t);
    const EyeParams base = idle.params();
    idle.OnEmotion("angry", t);
    t = Run(idle, t, 400);
    CHECK(idle.params() == base);
}

static void TestIdleCostsNothing() {
    ExpressionModel m(Config(), 42);  // default config: blinks and eye movements on
    uint32_t now = 5000;
    m.OnDeviceState(kDeviceStateIdle, now);
    m.Step(now);
    const uint32_t start = now;
    uint32_t steps = 0, changes = 0, longest_gap = 0, last = now;
    while (now - start < 60000) {
        const uint32_t d = m.NextWakeDelay(now);
        if (d == ExpressionModel::kNever)
            break;
        now += d ? d : 1;
        const StepResult r = m.Step(now);
        ++steps;
        if (r.eyes_changed)
            ++changes;
        if (now - last > longest_gap)
            longest_gap = now - last;
        last = now;
    }
    // 60 s at 20 FPS would be 1200 steps. Only blinks and small eye movements wake the face.
    CHECK(steps < 200);
    CHECK(longest_gap >= 1000);
    CHECK(m.stats().blinks >= 8 && m.stats().blinks <= 24);
    std::printf("idle 60 s: %u steps, %u changed frames, %u blinks, longest quiet gap %u ms\n",
                steps, changes, static_cast<unsigned>(m.stats().blinks), longest_gap);
}

static void TestWakeSemantics() {
    // Static face with nothing scheduled: never.
    {
        ExpressionModel m(Quiet(), 1);
        uint32_t now = 0;
        m.OnDeviceState(kDeviceStateIdle, now);
        m.Step(now);
        now = Run(m, now, 500);
        CHECK(m.NextWakeDelay(now) == ExpressionModel::kNever);
        m.OnEmotion("happy", now);  // an event pending: step now
        CHECK(m.NextWakeDelay(now) == 0);
    }
    // Continuous motion while speaking costs a frame interval; the governor can slow or stop it.
    {
        Config c = Quiet();
        c.continuous_motion = true;
        ExpressionModel m(c, 1);
        uint32_t now = 0;
        m.Step(now);
        Set(m, now, kDeviceStateSpeaking, 600);
        CHECK(m.NextWakeDelay(now) == 50);
        m.SetFrameInterval(100);
        m.Step(now);
        CHECK(m.NextWakeDelay(now) == 100);
        m.SetContinuousMotion(false);
        m.Step(now);
        now = Run(m, now, 400);
        CHECK(m.NextWakeDelay(now) == ExpressionModel::kNever);
        // The speaking pulse really moves the eyes.
        ExpressionModel p(c, 1);
        uint32_t t = 0;
        p.Step(t);
        Set(p, t, kDeviceStateSpeaking, 600);
        int distinct = 0;
        EyeParams prev = p.params();
        for (int i = 0; i < 40; ++i) {
            t += 50;
            if (p.Step(t).eyes_changed)
                ++distinct;
        }
        CHECK(distinct >= 20);
        (void)prev;
        // The pulse is small: +-5 px around the speaking look, never a jump.
        int lo = 1000, hi = -1000;
        for (int i = 0; i < 28; ++i) {
            t += 50;
            p.Step(t);
            if (p.params().eye_h < lo)
                lo = p.params().eye_h;
            if (p.params().eye_h > hi)
                hi = p.params().eye_h;
        }
        CHECK(hi - lo >= 8 && hi - lo <= 12);
    }
}

static void TestTransitions() {
    ExpressionModel m(Quiet(), 2);
    uint32_t now = 0;
    m.Step(now);
    const int start_h = m.params().eye_h;
    m.OnEmotion("warning", now);
    int prev = start_h, max_step = 0;
    bool monotonic = true;
    uint32_t done_at = 0;
    for (uint32_t t = 10; t <= 300; t += 10) {
        m.Step(now + t);
        const int h = m.params().eye_h;
        if (h > prev)
            monotonic = false;
        if (prev - h > max_step)
            max_step = prev - h;
        if (done_at == 0 && h == 44)
            done_at = t;
        prev = h;
    }
    CHECK(monotonic);
    CHECK(max_step <= 10);  // smooth: no jump at 10 ms steps
    CHECK(prev == 44);      // ends exactly on the target look
    CHECK(done_at >= 90 && done_at <= 110);
    CHECK(m.params().palette == Palette::kError);
}

static void TestScenes() {
    ExpressionModel m(Quiet(), 4);
    uint32_t now = 0;
    m.Step(now);
    Set(m, now, kDeviceStateIdle);
    CHECK(!m.OnSceneRequest(0, 1000, now));  // id 0 is not a scene
    CHECK(m.OnSceneRequest(3, 5000, now));
    StepResult r = m.Step(now);
    CHECK(r.layer_changed && m.layer() == Layer::kScene && m.scene_id() == 3);
    CHECK(m.NextWakeDelay(now) == 5000);  // nothing to animate, only the ttl
    // A conversation takes the screen back at once; the scene returns when the face is idle.
    m.OnDeviceState(kDeviceStateListening, now);
    r = m.Step(now);
    CHECK(r.layer_changed && m.layer() == Layer::kEyes);
    CHECK(!m.OnSceneRequest(4, 1000, now));  // refused while not idle
    CHECK(m.stats().scenes_rejected == 2);
    now = Run(m, now, 300);
    m.OnDeviceState(kDeviceStateIdle, now);
    now = Run(m, now, 400);
    CHECK(m.layer() == Layer::kScene);
    // An error beats a scene.
    m.OnEmotion("warning", now);
    m.Step(now);
    CHECK(m.layer() == Layer::kEyes && m.visual() == Visual::kError);
    m.OnEmotion("neutral", now);
    now = Run(m, now, 400);
    CHECK(m.layer() == Layer::kScene);
    // The ttl ends it, capped to the configured maximum.
    now = Run(m, now, 6000, 500);
    CHECK(m.layer() == Layer::kEyes);
    CHECK(m.OnSceneRequest(9, 0x7FFFFFFFu, now));
    m.OnSceneCancel(now);
    m.Step(now);
    CHECK(m.layer() == Layer::kEyes);
}

static void TestDeterminism() {
    auto trace = [](uint32_t seed) {
        ExpressionModel m(Config(), seed);
        uint32_t now = 0, h = 2166136261u;
        m.OnDeviceState(kDeviceStateIdle, now);
        for (int i = 0; i < 2000; ++i) {
            now += 50;
            m.Step(now);
            const EyeParams& p = m.params();
            h = (h ^ static_cast<uint32_t>(p.eye_h + 7 * p.lid_top + 13 * p.pupil_dx +
                                           31 * p.pupil_dy)) *
                16777619u;
        }
        return h;
    };
    CHECK(trace(5) == trace(5));
    CHECK(trace(5) != trace(6));
}

static void TestFuzzAndWrap() {
    const DeviceState states[] = {
        kDeviceStateUnknown,    kDeviceStateStarting,     kDeviceStateWifiConfiguring,
        kDeviceStateIdle,       kDeviceStateConnecting,   kDeviceStateListening,
        kDeviceStateSpeaking,   kDeviceStateNotifying,    kDeviceStateUpgrading,
        kDeviceStateActivating, kDeviceStateAudioTesting, kDeviceStateFatalError};
    const char* emotions[] = {"neutral",  "happy",  "sad",      "angry",   "surprised", "confused",
                              "sleepy",   "loving", "thinking", "warning", "cancel",    "cloud_off",
                              "download", "bogus",  "laughing", "relaxed"};
    uint32_t lcg = 12345;
    auto rnd = [&lcg](uint32_t n) {
        lcg = lcg * 1664525u + 1013904223u;
        return (lcg >> 8) % n;
    };
    for (uint32_t seed = 1; seed <= 6; ++seed) {
        ExpressionModel m(Config(), seed);
        uint32_t now = 0xFFFFF000u;  // the clock wraps during the run
        m.Step(now);
        for (int i = 0; i < 60000; ++i) {
            now += 1 + rnd(120);
            switch (rnd(14)) {
                case 0:
                    m.OnDeviceState(states[rnd(12)], now);
                    break;
                case 1:
                    m.OnEmotion(emotions[rnd(16)], now);
                    break;
                case 2:
                    m.OnTranscript(static_cast<Role>(rnd(3)), rnd(2), now);
                    break;
                case 3:
                    m.OnVoiceActivity(rnd(2), now);
                    break;
                case 4:
                    m.OnNotification(rnd(5000), now);
                    break;
                case 5:
                    m.CancelThinking(now);
                    break;
                case 6:
                    m.OnSceneRequest(rnd(4), rnd(4000), now);
                    break;
                case 7:
                    m.OnSceneCancel(now);
                    break;
                case 8:
                    m.SetFrameInterval(20 + rnd(200));
                    break;
                case 9:
                    m.SetContinuousMotion(rnd(2));
                    break;
                case 10:
                    m.ClearError(now);
                    break;
                default:
                    break;
            }
            m.Step(now);
            CheckInvariants(m.params());
            const uint32_t d = m.NextWakeDelay(now);
            CHECK(d == ExpressionModel::kNever || d <= 600000);
            if (g_fail > 20)
                return;
        }
    }
}

static void TestNoHeapAndSize() {
    ExpressionModel m(Config(), 8);
    uint32_t now = 0;
    g_allocs = 0;
    g_count = true;
    m.OnDeviceState(kDeviceStateIdle, now);
    for (int i = 0; i < 20000; ++i) {
        now += 50;
        if (i % 97 == 0)
            m.OnDeviceState(i % 2 ? kDeviceStateListening : kDeviceStateSpeaking, now);
        if (i % 131 == 0)
            m.OnEmotion("happy", now);
        if (i % 211 == 0)
            m.OnTranscript(Role::kUser, true, now);
        if (i % 307 == 0)
            m.OnNotification(2000, now);
        m.Step(now);
        (void)m.NextWakeDelay(now);
    }
    g_count = false;
    CHECK(g_allocs == 0);
    std::printf(
        "sizeof(ExpressionModel) = %zu bytes, sizeof(EyeParams) = %zu, heap allocations = %zu\n",
        sizeof(ExpressionModel), sizeof(EyeParams), g_allocs);
    CHECK(sizeof(ExpressionModel) <= 512);
}

int main() {
    TestStateMapping();
    TestPriorities();
    TestThinking();
    TestDwell();
    TestEmotionsAndMood();
    TestIdleCostsNothing();
    TestWakeSemantics();
    TestTransitions();
    TestScenes();
    TestDeterminism();
    TestFuzzAndWrap();
    TestNoHeapAndSize();
    if (g_fail) {
        std::fprintf(stderr, "%d check(s) failed\n", g_fail);
        return 1;
    }
    std::puts("expression model: all checks passed");
    return 0;
}
