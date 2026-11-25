#include "display/expression/expression_model.h"

#include <cstring>

namespace expr {

namespace {

constexpr int kScreen = 240;
constexpr uint32_t kBlinkMs = 160;
constexpr uint32_t kBlinkCloseMs = 70;
constexpr uint32_t kBlinkHoldEndMs = 90;
constexpr uint32_t kSaccadeMs = 80;
constexpr uint32_t kSpeakingPeriodMs = 700;
constexpr uint32_t kThinkingPeriodMs = 1600;
constexpr uint32_t kSystemPeriodMs = 1200;

enum class EmotionClass : uint8_t { kMood, kThinking, kError, kSystem };
struct EmotionEntry {
    const char* name;
    EmotionClass kind;
    Mood mood;
};

// Names the server sends with "llm" messages and names the application uses in alerts. Anything
// else is counted as unknown and ignored.
constexpr EmotionEntry kEmotions[] = {
    {"neutral", EmotionClass::kMood, Mood::kNeutral},
    {"relaxed", EmotionClass::kMood, Mood::kNeutral},
    {"happy", EmotionClass::kMood, Mood::kHappy},
    {"laughing", EmotionClass::kMood, Mood::kHappy},
    {"funny", EmotionClass::kMood, Mood::kHappy},
    {"winking", EmotionClass::kMood, Mood::kHappy},
    {"cool", EmotionClass::kMood, Mood::kHappy},
    {"confident", EmotionClass::kMood, Mood::kHappy},
    {"sad", EmotionClass::kMood, Mood::kSad},
    {"crying", EmotionClass::kMood, Mood::kSad},
    {"angry", EmotionClass::kMood, Mood::kAngry},
    {"surprised", EmotionClass::kMood, Mood::kSurprised},
    {"shocked", EmotionClass::kMood, Mood::kSurprised},
    {"confused", EmotionClass::kMood, Mood::kConfused},
    {"embarrassed", EmotionClass::kMood, Mood::kConfused},
    {"silly", EmotionClass::kMood, Mood::kConfused},
    {"sleepy", EmotionClass::kMood, Mood::kSleepy},
    {"loving", EmotionClass::kMood, Mood::kLoving},
    {"kissy", EmotionClass::kMood, Mood::kLoving},
    {"delicious", EmotionClass::kMood, Mood::kLoving},
    {"thinking", EmotionClass::kThinking, Mood::kNeutral},
    {"warning", EmotionClass::kError, Mood::kNeutral},
    {"cancel", EmotionClass::kError, Mood::kNeutral},
    {"cloud_off", EmotionClass::kError, Mood::kNeutral},
    {"error", EmotionClass::kError, Mood::kNeutral},
    {"circle_xmark", EmotionClass::kError, Mood::kNeutral},
    {"cloud_download", EmotionClass::kSystem, Mood::kNeutral},
    {"download", EmotionClass::kSystem, Mood::kNeutral},
    {"upload", EmotionClass::kSystem, Mood::kNeutral},
    {"link", EmotionClass::kSystem, Mood::kNeutral},
    {"robot_2", EmotionClass::kSystem, Mood::kNeutral},
};

int32_t Clamp32(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Smoothstep on t in [0, 1024].
int32_t Ease(int32_t t) {
    const int64_t t64 = t;
    return static_cast<int32_t>((t64 * t64 * (3 * 1024 - 2 * t64)) / (1024 * 1024));
}

int32_t Lerp(int32_t a, int32_t b, int32_t e) {
    return a + static_cast<int32_t>((static_cast<int64_t>(b - a) * e) / 1024);
}

// Triangle wave in [-amp, amp] with the given period.
int32_t Tri(uint32_t t, uint32_t period, int32_t amp) {
    const uint32_t phase = t % period;
    const uint32_t half = period / 2;
    const uint32_t v = phase < half ? phase : period - phase;  // 0..half
    return static_cast<int32_t>((static_cast<int64_t>(v) * 4 * amp) / period) - amp;
}

void Clamp(EyeParams& p) {
    p.eye_w = static_cast<int16_t>(Clamp32(p.eye_w, 8, 120));
    p.eye_h = static_cast<int16_t>(Clamp32(p.eye_h, 4, 140));
    int32_t spacing_max = kScreen - p.eye_w;
    p.spacing = static_cast<int16_t>(
        Clamp32(p.spacing, p.eye_w + 4, spacing_max < p.eye_w + 4 ? p.eye_w + 4 : spacing_max));
    const int32_t half_h = p.eye_h / 2;
    p.center_y = static_cast<int16_t>(Clamp32(p.center_y, half_h, kScreen - half_h));
    const int32_t min_side = p.eye_w < p.eye_h ? p.eye_w : p.eye_h;
    p.radius = static_cast<int16_t>(Clamp32(p.radius, 0, min_side / 2));
    p.pupil_r = static_cast<int16_t>(Clamp32(p.pupil_r, 0, min_side / 2));
    const int32_t max_dx = p.eye_w / 2 - p.pupil_r;
    const int32_t max_dy = p.eye_h / 2 - p.pupil_r;
    p.pupil_dx = static_cast<int16_t>(
        Clamp32(p.pupil_dx, -(max_dx < 0 ? 0 : max_dx), max_dx < 0 ? 0 : max_dx));
    p.pupil_dy = static_cast<int16_t>(
        Clamp32(p.pupil_dy, -(max_dy < 0 ? 0 : max_dy), max_dy < 0 ? 0 : max_dy));
    p.tilt = static_cast<int8_t>(Clamp32(p.tilt, -64, 64));
}

}  // namespace

ExpressionModel::ExpressionModel(const Config& config, uint32_t seed)
    : cfg_(config), rng_(seed ? seed : 1u) {
    if (cfg_.frame_ms < 10)
        cfg_.frame_ms = 10;
    if (cfg_.blink_max_ms != 0 && cfg_.blink_max_ms < cfg_.blink_min_ms)
        cfg_.blink_max_ms = cfg_.blink_min_ms;
    if (cfg_.saccade_max_ms != 0 && cfg_.saccade_max_ms < cfg_.saccade_min_ms)
        cfg_.saccade_max_ms = cfg_.saccade_min_ms;
}

bool ExpressionModel::KnowsEmotion(const char* name) {
    if (name == nullptr)
        return false;
    for (const EmotionEntry& e : kEmotions) {
        if (std::strcmp(e.name, name) == 0)
            return true;
    }
    return false;
}

const char* ExpressionModel::VisualName(Visual v) {
    switch (v) {
        case Visual::kIdle:
            return "idle";
        case Visual::kConnecting:
            return "connecting";
        case Visual::kListening:
            return "listening";
        case Visual::kThinking:
            return "thinking";
        case Visual::kSpeaking:
            return "speaking";
        case Visual::kNotification:
            return "notification";
        case Visual::kSystem:
            return "system";
        case Visual::kError:
            return "error";
    }
    return "?";
}

uint8_t ExpressionModel::Priority(Visual v) {
    switch (v) {
        case Visual::kError:
            return 0;
        case Visual::kNotification:
            return 1;
        case Visual::kSystem:
            return 2;
        case Visual::kSpeaking:
            return 3;
        case Visual::kThinking:
            return 4;
        case Visual::kListening:
            return 5;
        case Visual::kConnecting:
            return 6;
        case Visual::kIdle:
            return 7;
    }
    return 7;
}

uint32_t ExpressionModel::Rand() {
    uint32_t x = rng_;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_ = x;
    return x;
}

uint32_t ExpressionModel::RandRange(uint32_t lo, uint32_t hi) {
    if (hi <= lo)
        return lo;
    return lo + Rand() % (hi - lo + 1);
}

// ---------------------------------------------------------------------------------- events

void ExpressionModel::EndSession(uint32_t now) {
    (void)now;
    thinking_ = false;
    mood_on_ = false;
}

void ExpressionModel::OnDeviceState(DeviceState state, uint32_t now) {
    if (state == state_)
        return;
    const DeviceState old = state_;
    state_ = state;
    wake_now_ = true;
    (void)old;
    switch (state) {
        case kDeviceStateListening:
            thinking_ = false;  // a new turn
            error_ = false;
            break;
        case kDeviceStateConnecting:
            EndSession(now);
            error_ = false;
            break;
        case kDeviceStateSpeaking:
            thinking_ = false;
            error_ = false;
            break;
        case kDeviceStateIdle:
        case kDeviceStateUnknown:
            // An alert usually arrives together with the move to Idle, so Idle keeps an error.
            EndSession(now);
            break;
        default:
            thinking_ = false;
            break;
    }
}

void ExpressionModel::OnEmotion(const char* name, uint32_t now) {
    if (name == nullptr)
        return;
    const EmotionEntry* entry = nullptr;
    for (const EmotionEntry& e : kEmotions) {
        if (std::strcmp(e.name, name) == 0) {
            entry = &e;
            break;
        }
    }
    if (entry == nullptr) {
        stats_.unknown_emotions++;
        return;
    }
    wake_now_ = true;
    switch (entry->kind) {
        case EmotionClass::kError:
            error_ = true;
            error_since_ = now;
            thinking_ = false;
            break;
        case EmotionClass::kSystem:
            break;  // the device state already shows System; it never clears an error
        case EmotionClass::kThinking:
            if (state_ == kDeviceStateListening && !thinking_) {
                thinking_ = true;
                thinking_since_ = now;
                stats_.thinking_started++;
            }
            break;
        case EmotionClass::kMood:
            error_ = false;  // the application sends "neutral" when it dismisses an alert
            mood_ = entry->mood;
            mood_at_ = now;
            mood_on_ = entry->mood != Mood::kNeutral;
            break;
    }
}

void ExpressionModel::OnTranscript(Role role, bool nonempty, uint32_t now) {
    if (!nonempty)
        return;
    if (role == Role::kUser) {
        if (state_ == kDeviceStateListening) {
            if (!thinking_)
                stats_.thinking_started++;
            thinking_ = true;
            thinking_since_ = now;
            wake_now_ = true;
        }
    } else if (role == Role::kAssistant) {
        if (thinking_) {
            thinking_ = false;
            wake_now_ = true;
        }
    }
}

void ExpressionModel::OnVoiceActivity(bool speaking, uint32_t now) {
    (void)now;
    if (speaking && thinking_) {
        thinking_ = false;
        stats_.thinking_cancelled++;
        wake_now_ = true;
    }
}

void ExpressionModel::CancelThinking(uint32_t now) {
    (void)now;
    if (thinking_) {
        thinking_ = false;
        stats_.thinking_cancelled++;
        wake_now_ = true;
    }
}

void ExpressionModel::ClearError(uint32_t now) {
    (void)now;
    if (error_) {
        error_ = false;
        wake_now_ = true;
    }
}

bool ExpressionModel::InConversation() const {
    return state_ == kDeviceStateListening || state_ == kDeviceStateSpeaking ||
           state_ == kDeviceStateConnecting;
}

void ExpressionModel::OnNotification(uint32_t duration_ms, uint32_t now) {
    if (InConversation() || error_) {
        stats_.notifications_suppressed++;  // the conversation wins; the text is still shown
        return;
    }
    uint32_t d = duration_ms < cfg_.flourish_ms ? duration_ms : cfg_.flourish_ms;
    if (d == 0)
        return;
    flourish_.on = true;
    flourish_.at = now + d;
    wake_now_ = true;
}

bool ExpressionModel::SceneAllowed() const {
    return !error_ && (state_ == kDeviceStateIdle || state_ == kDeviceStateUnknown);
}

bool ExpressionModel::OnSceneRequest(uint8_t scene_id, uint32_t ttl_ms, uint32_t now) {
    if (scene_id == 0 || ttl_ms == 0 || !SceneAllowed()) {
        stats_.scenes_rejected++;
        return false;
    }
    if (ttl_ms > cfg_.scene_max_ttl_ms)
        ttl_ms = cfg_.scene_max_ttl_ms;
    scene_id_ = scene_id;
    scene_until_.on = true;
    scene_until_.at = now + ttl_ms;
    wake_now_ = true;
    return true;
}

void ExpressionModel::OnSceneCancel(uint32_t now) {
    (void)now;
    scene_id_ = 0;
    scene_until_.on = false;
    wake_now_ = true;
}

void ExpressionModel::SetFrameInterval(uint16_t frame_ms) {
    cfg_.frame_ms = frame_ms < 10 ? 10 : (frame_ms > 1000 ? 1000 : frame_ms);
}

void ExpressionModel::SetContinuousMotion(bool on) {
    cfg_.continuous_motion = on;
    wake_now_ = true;
}

// ----------------------------------------------------------------------------- resolution

Mood ExpressionModel::mood(uint32_t now) const {
    return (mood_on_ && Diff(now, mood_at_) < static_cast<int32_t>(cfg_.mood_ttl_ms))
               ? mood_
               : Mood::kNeutral;
}

Visual ExpressionModel::Resolve(uint32_t now) const {
    (void)now;
    if (state_ == kDeviceStateFatalError || error_)
        return Visual::kError;
    if (state_ == kDeviceStateNotifying || flourish_.on)
        return Visual::kNotification;
    switch (state_) {
        case kDeviceStateStarting:
        case kDeviceStateWifiConfiguring:
        case kDeviceStateActivating:
        case kDeviceStateUpgrading:
        case kDeviceStateAudioTesting:
            return Visual::kSystem;
        case kDeviceStateConnecting:
            return Visual::kConnecting;
        case kDeviceStateListening:
            return thinking_ ? Visual::kThinking : Visual::kListening;
        case kDeviceStateSpeaking:
            return Visual::kSpeaking;
        default:
            return Visual::kIdle;
    }
}

EyeParams ExpressionModel::Compose(Visual v, Mood m) const {
    EyeParams p;
    p.eye_w = 64;
    p.eye_h = 84;
    p.radius = 28;
    p.spacing = 112;
    p.center_y = 108;
    p.pupil_r = 14;
    p.palette = Palette::kNormal;
    switch (v) {
        case Visual::kIdle:
            break;
        case Visual::kConnecting:
            p.eye_w = 60;
            p.eye_h = 60;
            p.radius = 30;
            p.pupil_r = 10;
            p.palette = Palette::kSystem;
            break;
        case Visual::kListening:
            p.eye_w = 70;
            p.eye_h = 96;
            p.center_y = 104;
            p.pupil_r = 16;
            p.palette = Palette::kListening;
            break;
        case Visual::kThinking:
            p.eye_h = 76;
            p.pupil_dy = -16;
            p.pupil_dx = 8;
            p.lid_top = 40;
            p.palette = Palette::kThinking;
            break;
        case Visual::kSpeaking:
            p.eye_w = 66;
            p.eye_h = 80;
            p.palette = Palette::kSpeaking;
            break;
        case Visual::kNotification:
            p.eye_w = 72;
            p.eye_h = 100;
            p.lid_bottom = 60;
            p.pupil_r = 18;
            p.palette = Palette::kNotice;
            break;
        case Visual::kSystem:
            p.eye_w = 56;
            p.eye_h = 56;
            p.radius = 28;
            p.pupil_r = 12;
            p.palette = Palette::kSystem;
            break;
        case Visual::kError:
            p.eye_h = 44;
            p.lid_top = 120;
            p.tilt = -20;
            p.palette = Palette::kError;
            break;
    }
    if (v == Visual::kListening || v == Visual::kThinking || v == Visual::kSpeaking) {
        switch (m) {
            case Mood::kNeutral:
                break;
            case Mood::kHappy:
                p.lid_bottom = 110;
                p.eye_h -= 8;
                break;
            case Mood::kSad:
                p.lid_top = static_cast<uint8_t>(p.lid_top > 70 ? p.lid_top : 70);
                p.tilt = -30;
                break;
            case Mood::kAngry:
                p.lid_top = static_cast<uint8_t>(p.lid_top > 60 ? p.lid_top : 60);
                p.tilt = 35;
                break;
            case Mood::kSurprised:
                p.eye_h += 14;
                p.eye_w += 6;
                p.pupil_r -= 4;
                break;
            case Mood::kConfused:
                p.tilt = 15;
                p.pupil_dx += 8;
                break;
            case Mood::kSleepy:
                p.lid_top = static_cast<uint8_t>(p.lid_top > 150 ? p.lid_top : 150);
                break;
            case Mood::kLoving:
                p.lid_bottom = 80;
                p.pupil_r += 4;
                break;
        }
    }
    Clamp(p);
    return p;
}

EyeParams ExpressionModel::BaseNow(uint32_t now) const {
    const int32_t elapsed = Diff(now, trans_t0_);
    if (trans_ms_ == 0 || elapsed >= static_cast<int32_t>(trans_ms_))
        return to_;
    const int32_t t =
        elapsed <= 0 ? 0 : static_cast<int32_t>((static_cast<int64_t>(elapsed) * 1024) / trans_ms_);
    const int32_t e = Ease(t);
    EyeParams p;
    p.eye_w = static_cast<int16_t>(Lerp(from_.eye_w, to_.eye_w, e));
    p.eye_h = static_cast<int16_t>(Lerp(from_.eye_h, to_.eye_h, e));
    p.radius = static_cast<int16_t>(Lerp(from_.radius, to_.radius, e));
    p.spacing = static_cast<int16_t>(Lerp(from_.spacing, to_.spacing, e));
    p.center_y = static_cast<int16_t>(Lerp(from_.center_y, to_.center_y, e));
    p.pupil_dx = static_cast<int16_t>(Lerp(from_.pupil_dx, to_.pupil_dx, e));
    p.pupil_dy = static_cast<int16_t>(Lerp(from_.pupil_dy, to_.pupil_dy, e));
    p.pupil_r = static_cast<int16_t>(Lerp(from_.pupil_r, to_.pupil_r, e));
    p.lid_top = static_cast<uint8_t>(Lerp(from_.lid_top, to_.lid_top, e));
    p.lid_bottom = static_cast<uint8_t>(Lerp(from_.lid_bottom, to_.lid_bottom, e));
    p.tilt = static_cast<int8_t>(Lerp(from_.tilt, to_.tilt, e));
    p.palette = t >= 512 ? to_.palette : from_.palette;
    return p;
}

void ExpressionModel::StartTransition(const EyeParams& goal, uint32_t now, uint32_t duration_ms) {
    from_ = BaseNow(now);
    to_ = goal;
    trans_t0_ = now;
    trans_ms_ = duration_ms;
}

bool ExpressionModel::BlinkAllowed(Visual v) const {
    return v == Visual::kIdle || v == Visual::kListening || v == Visual::kThinking ||
           v == Visual::kSpeaking || v == Visual::kConnecting;
}

bool ExpressionModel::SaccadeAllowed(Visual v) const {
    return v == Visual::kIdle || v == Visual::kListening;
}

bool ExpressionModel::ContinuousVisual(Visual v) const {
    return v == Visual::kSpeaking || v == Visual::kThinking || v == Visual::kSystem;
}

void ExpressionModel::Expire(uint32_t now) {
    if (thinking_ && Diff(now, thinking_since_) >= static_cast<int32_t>(cfg_.thinking_timeout_ms)) {
        thinking_ = false;
        stats_.thinking_timeouts++;
    }
    if (error_ && Diff(now, error_since_) >= static_cast<int32_t>(cfg_.error_max_ms)) {
        error_ = false;
    }
    if (flourish_.on && Due(flourish_, now))
        flourish_.on = false;
    if (mood_on_ && Diff(now, mood_at_) >= static_cast<int32_t>(cfg_.mood_ttl_ms))
        mood_on_ = false;
    if (scene_until_.on && Due(scene_until_, now)) {
        scene_until_.on = false;
        scene_id_ = 0;
    }
}

void ExpressionModel::ApplyOverlays(EyeParams& p, uint32_t now) {
    // Blink.
    if (cfg_.blink_max_ms != 0 && BlinkAllowed(visual_)) {
        if (!blink_armed_) {
            blink_armed_ = true;
            next_blink_.on = true;
            next_blink_.at = now + RandRange(cfg_.blink_min_ms, cfg_.blink_max_ms);
        }
        if (!blink_active_ && Due(next_blink_, now)) {
            blink_active_ = true;
            blink_t0_ = now;
            stats_.blinks++;
        }
    } else {
        blink_active_ = false;
        blink_armed_ = false;
        next_blink_.on = false;
    }
    if (blink_active_) {
        const uint32_t e = static_cast<uint32_t>(Diff(now, blink_t0_));
        if (e >= kBlinkMs) {
            blink_active_ = false;
            next_blink_.on = true;
            next_blink_.at = now + RandRange(cfg_.blink_min_ms, cfg_.blink_max_ms);
        } else {
            int32_t amt;
            if (e < kBlinkCloseMs) {
                amt = static_cast<int32_t>(e * 255 / kBlinkCloseMs);
            } else if (e < kBlinkHoldEndMs) {
                amt = 255;
            } else {
                amt = static_cast<int32_t>((kBlinkMs - e) * 255 / (kBlinkMs - kBlinkHoldEndMs));
            }
            p.lid_top = static_cast<uint8_t>(p.lid_top + ((255 - p.lid_top) * amt) / 255);
            p.lid_bottom = static_cast<uint8_t>(p.lid_bottom + ((255 - p.lid_bottom) * amt) / 255);
        }
    }

    // Small eye movements.
    if (cfg_.saccade_max_ms != 0 && SaccadeAllowed(visual_)) {
        if (!saccade_armed_) {
            saccade_armed_ = true;
            next_saccade_.on = true;
            next_saccade_.at = now + RandRange(cfg_.saccade_min_ms, cfg_.saccade_max_ms);
        }
        if (Due(next_saccade_, now)) {
            sac_from_dx_ = sac_to_dx_;
            sac_from_dy_ = sac_to_dy_;
            if (saccade_off_centre_) {
                sac_to_dx_ = 0;
                sac_to_dy_ = 0;
            } else {
                sac_to_dx_ = static_cast<int16_t>(static_cast<int32_t>(RandRange(0, 20)) - 10);
                sac_to_dy_ = static_cast<int16_t>(static_cast<int32_t>(RandRange(0, 12)) - 6);
            }
            saccade_off_centre_ = !saccade_off_centre_;
            sac_t0_ = now;
            saccade_moving_ = true;
            next_saccade_.at = now + RandRange(cfg_.saccade_min_ms, cfg_.saccade_max_ms);
        }
        int32_t dx = sac_to_dx_, dy = sac_to_dy_;
        if (saccade_moving_) {
            const int32_t e = Diff(now, sac_t0_);
            if (e >= static_cast<int32_t>(kSaccadeMs)) {
                saccade_moving_ = false;
            } else {
                dx = sac_from_dx_ +
                     (sac_to_dx_ - sac_from_dx_) * e / static_cast<int32_t>(kSaccadeMs);
                dy = sac_from_dy_ +
                     (sac_to_dy_ - sac_from_dy_) * e / static_cast<int32_t>(kSaccadeMs);
            }
        }
        p.pupil_dx = static_cast<int16_t>(p.pupil_dx + dx);
        p.pupil_dy = static_cast<int16_t>(p.pupil_dy + dy);
    } else {
        saccade_armed_ = false;
        next_saccade_.on = false;
        saccade_moving_ = false;
        saccade_off_centre_ = false;
        sac_to_dx_ = sac_to_dy_ = sac_from_dx_ = sac_from_dy_ = 0;
    }

    // Continuous motion, switched off by SetContinuousMotion(false).
    if (cfg_.continuous_motion) {
        if (visual_ == Visual::kSpeaking) {
            const int32_t pulse = Tri(now, kSpeakingPeriodMs, 5);
            p.eye_h = static_cast<int16_t>(p.eye_h + pulse);
            p.eye_w = static_cast<int16_t>(p.eye_w - pulse / 2);
        } else if (visual_ == Visual::kThinking) {
            p.pupil_dx = static_cast<int16_t>(p.pupil_dx + Tri(now, kThinkingPeriodMs, 10));
        } else if (visual_ == Visual::kSystem) {
            p.pupil_dx = static_cast<int16_t>(p.pupil_dx + Tri(now, kSystemPeriodMs, 16));
        }
    }
}

// ------------------------------------------------------------------------------------ step

StepResult ExpressionModel::Step(uint32_t now) {
    StepResult result;
    stats_.steps++;
    wake_now_ = false;

    if (!initialized_) {
        initialized_ = true;
        visual_ = Resolve(now);
        visual_since_ = now;
        to_ = from_ = Compose(visual_, mood(now));
        trans_t0_ = now;
        trans_ms_ = 0;
    }

    Expire(now);

    const Visual want = Resolve(now);
    if (want != visual_) {
        if (Priority(want) < Priority(visual_) ||
            Diff(now, visual_since_) >= static_cast<int32_t>(cfg_.min_dwell_ms)) {
            visual_ = want;
            visual_since_ = now;
        }
    }
    const EyeParams goal = Compose(visual_, mood(now));
    if (goal != to_) {
        StartTransition(goal, now,
                        visual_ == Visual::kError ? cfg_.error_transition_ms : cfg_.transition_ms);
    }

    // The layer: a scene only replaces the eyes while the face would be idle anyway.
    const Layer layer = (scene_id_ != 0 && visual_ == Visual::kIdle && want == Visual::kIdle)
                            ? Layer::kScene
                            : Layer::kEyes;
    layer_ = layer;
    if (layer_ != reported_layer_) {
        reported_layer_ = layer_;
        result.layer_changed = true;
    }

    EyeParams p = BaseNow(now);
    ApplyOverlays(p, now);
    Clamp(p);
    if (!have_out_ || p != out_) {
        out_ = p;
        have_out_ = true;
        result.eyes_changed = true;
        stats_.eye_changes++;
    }
    return result;
}

uint32_t ExpressionModel::NextWakeDelay(uint32_t now) const {
    if (wake_now_ || !initialized_)
        return 0;
    auto remaining = [now](const Timer& t) -> uint32_t {
        const int32_t d = Diff(t.at, now);
        return d <= 0 ? 0u : static_cast<uint32_t>(d);
    };
    uint32_t best = kNever;
    auto consider = [&best](uint32_t d) {
        if (d < best)
            best = d;
    };

    if (scene_until_.on)
        consider(remaining(scene_until_));
    if (layer_ == Layer::kScene)
        return best;

    const int32_t trans_elapsed = Diff(now, trans_t0_);
    const bool in_transition = trans_ms_ != 0 && trans_elapsed < static_cast<int32_t>(trans_ms_);
    if (in_transition || blink_active_ || saccade_moving_ ||
        (cfg_.continuous_motion && ContinuousVisual(visual_))) {
        return cfg_.frame_ms;
    }

    const Visual want = Resolve(now);
    if (want != visual_) {
        if (Priority(want) < Priority(visual_))
            return 0;
        const int32_t left = static_cast<int32_t>(cfg_.min_dwell_ms) - Diff(now, visual_since_);
        consider(left <= 0 ? 0u : static_cast<uint32_t>(left));
    }
    const Mood m = mood(now);
    if (Compose(visual_, m) != to_)
        return 0;

    if (next_blink_.on)
        consider(remaining(next_blink_));
    if (next_saccade_.on)
        consider(remaining(next_saccade_));
    if (flourish_.on)
        consider(remaining(flourish_));
    if (thinking_) {
        const int32_t left =
            static_cast<int32_t>(cfg_.thinking_timeout_ms) - Diff(now, thinking_since_);
        consider(left <= 0 ? 0u : static_cast<uint32_t>(left));
    }
    if (error_) {
        const int32_t left = static_cast<int32_t>(cfg_.error_max_ms) - Diff(now, error_since_);
        consider(left <= 0 ? 0u : static_cast<uint32_t>(left));
    }
    if (mood_on_) {
        const int32_t left = static_cast<int32_t>(cfg_.mood_ttl_ms) - Diff(now, mood_at_);
        consider(left <= 0 ? 0u : static_cast<uint32_t>(left));
    }
    return best;
}

}  // namespace expr
