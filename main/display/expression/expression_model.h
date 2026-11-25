#pragma once
// ExpressionModel: the decision and animation logic of the face shown on a small LCD.
//
// Pure C++: no LVGL, no ESP-IDF, no audio, no heap. The caller feeds it events and the clock
// (milliseconds, wrapping uint32_t), and reads back an EyeParams value to draw. Everything is
// integer arithmetic (no float: on the ESP32-S3 a task that touches the FPU is pinned to its
// core). It is meant to be driven from one task only (the LVGL task); it has no locks.
//
//   events ──► ExpressionModel ──► EyeParams (+ which layer is shown) ──► a renderer
//
// What it decides:
//  - which Visual is shown, by priority: Error > Notification > System > Speaking > Thinking >
//    Listening > Connecting > Idle (a higher priority is shown at once; going down waits for a
//    minimum dwell so the face does not flicker);
//  - "Thinking", inferred from the conversation (the user's transcript arrived while Listening
//    and no assistant output has started yet), with a timeout and several cancellations. The
//    server's "thinking" emotion is only an extra trigger, never the only one;
//  - a mood (happy, sad...) taken from the server's emotion names, which expires;
//  - blinks, small eye movements and the transitions between looks;
//  - when the next Step() is needed, so a static face costs no refresh;
//  - which layer is on screen (the eyes, or a scene requested for later extensions such as a
//    Home Assistant page; scenes never replace a conversation or an error).
#include <cstdint>

#include "device_state.h"

namespace expr {

enum class Visual : uint8_t {
    kIdle,
    kConnecting,
    kListening,
    kThinking,
    kSpeaking,
    kNotification,
    kSystem,
    kError,
};

enum class Mood : uint8_t {
    kNeutral,
    kHappy,
    kSad,
    kAngry,
    kSurprised,
    kConfused,
    kSleepy,
    kLoving,
};

enum class Palette : uint8_t {
    kNormal,
    kListening,
    kThinking,
    kSpeaking,
    kNotice,
    kSystem,
    kError
};

enum class Layer : uint8_t { kEyes, kScene };

enum class Role : uint8_t { kUser, kAssistant, kSystem };

// Geometry in pixels of a 240 x 240 screen, centred horizontally. lid_* are the covered fraction
// of the eye (0 open, 255 fully covered); tilt is the eyebrow slant in 1/64 steps (negative:
// outer corners down), mirrored on the other eye.
struct EyeParams {
    int16_t eye_w = 0;
    int16_t eye_h = 0;
    int16_t radius = 0;
    int16_t spacing = 0;   // distance between the two eye centres
    int16_t center_y = 0;  // eye centre
    int16_t pupil_dx = 0;
    int16_t pupil_dy = 0;
    int16_t pupil_r = 0;
    uint8_t lid_top = 0;
    uint8_t lid_bottom = 0;
    int8_t tilt = 0;
    Palette palette = Palette::kNormal;

    bool operator==(const EyeParams& o) const {
        return eye_w == o.eye_w && eye_h == o.eye_h && radius == o.radius && spacing == o.spacing &&
               center_y == o.center_y && pupil_dx == o.pupil_dx && pupil_dy == o.pupil_dy &&
               pupil_r == o.pupil_r && lid_top == o.lid_top && lid_bottom == o.lid_bottom &&
               tilt == o.tilt && palette == o.palette;
    }
    bool operator!=(const EyeParams& o) const { return !(*this == o); }
};

struct Config {
    uint16_t frame_ms = 50;  // animation step: 20 FPS
    uint16_t min_dwell_ms = 150;
    uint16_t transition_ms = 180;
    uint16_t error_transition_ms = 100;
    uint32_t thinking_timeout_ms = 15000;
    uint32_t error_max_ms = 30000;  // an error face is cleared by a new activity or this
    uint32_t mood_ttl_ms = 8000;
    uint16_t flourish_ms = 1200;  // a notification is a short flourish, never a takeover
    uint32_t scene_max_ttl_ms = 600000;
    uint16_t blink_min_ms = 2500;
    uint16_t blink_max_ms = 6000;  // 0 disables blinking
    uint16_t saccade_min_ms = 4000;
    uint16_t saccade_max_ms = 9000;  // 0 disables the small eye movements
    bool continuous_motion = true;   // speaking pulse, thinking drift, system look-around
};

struct StepResult {
    bool eyes_changed = false;   // EyeParams differs from the one returned last time
    bool layer_changed = false;  // layer() differs from the one returned last time
};

struct Stats {
    uint32_t steps = 0;
    uint32_t eye_changes = 0;
    uint32_t blinks = 0;
    uint32_t thinking_started = 0;
    uint32_t thinking_timeouts = 0;
    uint32_t thinking_cancelled = 0;
    uint32_t unknown_emotions = 0;
    uint32_t notifications_suppressed = 0;
    uint32_t scenes_rejected = 0;
};

class ExpressionModel {
public:
    static constexpr uint32_t kNever = 0xFFFFFFFFu;

    explicit ExpressionModel(const Config& config = Config(), uint32_t seed = 1);

    // ---- Events. Cheap, never block, never allocate. `now` is a millisecond clock. ----
    // Idempotent: it can be called with the current state on every step.
    void OnDeviceState(DeviceState state, uint32_t now);
    // An emotion name as the display receives it (server "llm" messages and application alerts).
    void OnEmotion(const char* name, uint32_t now);
    // Conversation text. `nonempty` is false when the line was cleared.
    void OnTranscript(Role role, bool nonempty, uint32_t now);
    // Optional, when the voice activity of the user is known.
    void OnVoiceActivity(bool speaking, uint32_t now);
    // A notification was shown for duration_ms.
    void OnNotification(uint32_t duration_ms, uint32_t now);
    // The conversation was aborted or closed: forget "thinking".
    void CancelThinking(uint32_t now);
    void ClearError(uint32_t now);
    // Ask for a scene (1..255) to replace the eyes. Only honoured while the device is idle and
    // there is no error; ttl_ms is capped to scene_max_ttl_ms. 0 is not a valid scene.
    bool OnSceneRequest(uint8_t scene_id, uint32_t ttl_ms, uint32_t now);
    void OnSceneCancel(uint32_t now);

    // ---- Tuning from a renderer that measures its own cost. ----
    void SetFrameInterval(uint16_t frame_ms);
    void SetContinuousMotion(bool on);

    // ---- Advance the animation to `now` and compute what to draw. ----
    StepResult Step(uint32_t now);
    // Milliseconds until the next Step() is needed: 0 if an event is pending, frame_ms while
    // something moves, the time to the next scheduled change when the face is still, kNever if
    // nothing is scheduled.
    uint32_t NextWakeDelay(uint32_t now) const;

    const EyeParams& params() const { return out_; }
    Visual visual() const { return visual_; }
    Layer layer() const { return layer_; }
    uint8_t scene_id() const { return layer_ == Layer::kScene ? scene_id_ : 0; }
    Mood mood(uint32_t now) const;
    bool thinking() const { return thinking_; }
    const Stats& stats() const { return stats_; }
    const Config& config() const { return cfg_; }

    // True for the emotion names the model understands (moods, alert and system names).
    static bool KnowsEmotion(const char* name);
    static const char* VisualName(Visual v);
    // Lower number = higher priority.
    static uint8_t Priority(Visual v);

private:
    struct Timer {
        bool on = false;
        uint32_t at = 0;
    };

    static int32_t Diff(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b); }
    static bool Due(const Timer& t, uint32_t now) { return t.on && Diff(now, t.at) >= 0; }

    uint32_t Rand();
    uint32_t RandRange(uint32_t lo, uint32_t hi);

    Visual Resolve(uint32_t now) const;
    EyeParams Compose(Visual v, Mood m) const;
    EyeParams BaseNow(uint32_t now) const;
    void Expire(uint32_t now);
    void StartTransition(const EyeParams& goal, uint32_t now, uint32_t duration_ms);
    void ApplyOverlays(EyeParams& p, uint32_t now);
    bool SceneAllowed() const;
    bool BlinkAllowed(Visual v) const;
    bool SaccadeAllowed(Visual v) const;
    bool ContinuousVisual(Visual v) const;
    bool InConversation() const;
    void EndSession(uint32_t now);

    Config cfg_;
    uint32_t rng_;

    // Inputs as last seen.
    DeviceState state_ = kDeviceStateUnknown;
    bool thinking_ = false;
    uint32_t thinking_since_ = 0;
    bool error_ = false;
    uint32_t error_since_ = 0;
    Timer flourish_;
    Mood mood_ = Mood::kNeutral;
    uint32_t mood_at_ = 0;
    bool mood_on_ = false;
    uint8_t scene_id_ = 0;
    Timer scene_until_;
    bool wake_now_ = true;

    // Look.
    Visual visual_ = Visual::kIdle;
    uint32_t visual_since_ = 0;
    EyeParams from_;
    EyeParams to_;
    uint32_t trans_t0_ = 0;
    uint32_t trans_ms_ = 0;
    EyeParams out_;
    bool have_out_ = false;
    Layer layer_ = Layer::kEyes;
    Layer reported_layer_ = Layer::kEyes;
    bool initialized_ = false;

    // Overlays.
    Timer next_blink_;
    bool blink_active_ = false;
    bool blink_armed_ = false;
    uint32_t blink_t0_ = 0;
    Timer next_saccade_;
    bool saccade_armed_ = false;
    bool saccade_off_centre_ = false;
    int16_t sac_from_dx_ = 0, sac_from_dy_ = 0, sac_to_dx_ = 0, sac_to_dy_ = 0;
    uint32_t sac_t0_ = 0;
    bool saccade_moving_ = false;

    Stats stats_;
};

}  // namespace expr
