#pragma once

// Pure decision logic for "hold BOOT to open the Wi-Fi configuration portal".
// No ESP-IDF dependency: the production glue (boot_wifi_config_button.h) and the
// host tests use exactly this code.

#include <cstdint>
#include <functional>
#include <utility>

#include "device_state.h"

namespace spuc::boot_wifi {

struct Timing {
    int64_t debounce_us = 50'000;               // raw level must be stable this long
    int64_t hold_us = 5'000'000;                // continuous stable press needed to trigger
    int64_t max_sample_gap_us = 250'000;        // larger gaps break the continuity of a hold
    int64_t min_trigger_interval_us = 10'000'000;  // no second trigger inside this interval
};

enum class Event : uint8_t {
    None,
    Triggered,   // hold reached, delivered once per physical press
    Suppressed,  // hold reached but too soon after the previous trigger
};

// Debounced long-press detector. Feed it raw samples (true = button pressed) with
// a monotonic timestamp. Properties:
//  - a short press never triggers;
//  - one physical press triggers at most once, however long it is held;
//  - a press that is already held when sampling starts is ignored until released;
//  - contact bounce shorter than `debounce_us` is invisible, both on press and
//    during the hold;
//  - a sampling gap longer than `max_sample_gap_us` restarts the hold measurement
//    because a release could have gone unseen.
class LongPress {
public:
    explicit LongPress(const Timing& timing = Timing()) : timing_(timing) {}

    Event Sample(bool raw_pressed, int64_t now_us) {
        if (!initialized_) {
            initialized_ = true;
            raw_ = stable_ = raw_pressed;
            raw_since_ = press_edge_ = last_sample_ = now_us;
            held_at_start_ = raw_pressed;
            fired_ = false;
            return Event::None;
        }

        const int64_t gap = now_us - last_sample_;
        last_sample_ = now_us;
        if (gap > timing_.max_sample_gap_us) {
            // Continuity lost: restart the debounce and the hold from this sample.
            raw_ = stable_ = raw_pressed;
            raw_since_ = press_edge_ = now_us;
            if (!raw_pressed) {
                held_at_start_ = false;
                fired_ = false;
            }
            return Event::None;
        }

        if (raw_pressed != raw_) {
            raw_ = raw_pressed;
            raw_since_ = now_us;
        }
        if (raw_ != stable_ && now_us - raw_since_ >= timing_.debounce_us) {
            stable_ = raw_;
            if (stable_) {
                press_edge_ = raw_since_;  // first edge of the confirmed press
                fired_ = false;
            } else {
                held_at_start_ = false;
                fired_ = false;
            }
        }

        // The raw level must still be "pressed" at this very sample: while a release is
        // being debounced the button is already up and must not complete the hold.
        if (stable_ && raw_ && !held_at_start_ && !fired_ &&
            now_us - press_edge_ >= timing_.hold_us) {
            fired_ = true;
            if (have_trigger_ && now_us - last_trigger_ < timing_.min_trigger_interval_us) {
                return Event::Suppressed;
            }
            have_trigger_ = true;
            last_trigger_ = now_us;
            return Event::Triggered;
        }
        return Event::None;
    }

    bool pressed() const { return stable_; }
    // True while a press that was already held at start-up is waiting for release.
    bool ignoring_initial_hold() const { return held_at_start_; }
    int64_t held_us(int64_t now_us) const { return stable_ ? now_us - press_edge_ : 0; }

private:
    Timing timing_;
    bool initialized_ = false;
    bool raw_ = false;
    bool stable_ = false;
    bool held_at_start_ = false;
    bool fired_ = false;
    bool have_trigger_ = false;
    int64_t raw_since_ = 0;
    int64_t press_edge_ = 0;
    int64_t last_sample_ = 0;
    int64_t last_trigger_ = 0;
};

enum class Action : uint8_t {
    Enter,           // call WifiBoard::EnterWifiConfigMode()
    AlreadyInConfig, // portal already open (or audio testing inside it)
    Busy,            // transitional or critical state: never interrupt (OTA, activation, ...)
    Invalid,         // no usable state
};

// Which device states may hand over to the existing portal procedure.
// WifiBoard::EnterWifiConfigMode() itself supports Starting, Idle, Listening, Speaking
// and Notifying; it rejects every other state with an error.
inline Action Decide(DeviceState state, bool wifi_config_mode_active) {
    if (wifi_config_mode_active || state == kDeviceStateWifiConfiguring ||
        state == kDeviceStateAudioTesting) {
        return Action::AlreadyInConfig;
    }
    switch (state) {
        case kDeviceStateStarting:
        case kDeviceStateIdle:
        case kDeviceStateListening:
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            return Action::Enter;
        case kDeviceStateConnecting:
        case kDeviceStateActivating:
        case kDeviceStateUpgrading:
            return Action::Busy;
        default:
            return Action::Invalid;
    }
}

inline const char* ActionName(Action action) {
    switch (action) {
        case Action::Enter:
            return "enter";
        case Action::AlreadyInConfig:
            return "already-in-config";
        case Action::Busy:
            return "busy";
        default:
            return "invalid";
    }
}

enum class Note : uint8_t {
    IgnoredBusy,        // an entry sequence is already running
    IgnoredState,       // state does not allow it (OTA, activation, already configuring...)
    CloseFailed,        // session could not be closed: cancelled, nothing destroyed
    ReleaseFailed,      // protocol was not released: cancelled, protocol intact
    PortalStartFailed,  // protocol released but the portal could not start: recover
    Started,
    TimeoutIgnored,     // portal already closed when the timeout fired
    TimeoutClosing,     // portal timed out: back to the saved networks
};

enum class RequestResult : uint8_t { Started, IgnoredBusy, IgnoredState };

// Portal entry sequence, driven entirely by confirmations (no fixed delay):
//   Request -> close audio session (verified) -> release protocol (verified)
//           -> start portal (verified) -> arm timeout.
// A failure before the protocol is released cancels the request and leaves everything
// as it was. Runs on the main task; every Env callback is invoked on the main task.
//
// Env: DeviceState state();  bool config_mode_active();
//      void close_session(std::function<void(bool)>);
//      void release_protocol(std::function<void(bool)>);
//      void start_portal(std::function<void(bool)>);
//      void arm_timeout();  void recover();  void note(Note, DeviceState);
template <class Env>
class PortalEntry {
public:
    explicit PortalEntry(Env& env) : env_(env) {}

    RequestResult Request() {
        const DeviceState state = env_.state();
        if (busy_) {
            env_.note(Note::IgnoredBusy, state);
            return RequestResult::IgnoredBusy;
        }
        if (Decide(state, env_.config_mode_active()) != Action::Enter) {
            env_.note(Note::IgnoredState, state);
            return RequestResult::IgnoredState;
        }
        busy_ = true;
        env_.close_session([this](bool closed) { OnClosed(closed); });
        return RequestResult::Started;
    }

    bool busy() const { return busy_; }

private:
    void OnClosed(bool closed) {
        if (!closed) {
            Cancel(Note::CloseFailed);
            return;
        }
        env_.release_protocol([this](bool released) { OnReleased(released); });
    }

    void OnReleased(bool released) {
        if (!released) {
            Cancel(Note::ReleaseFailed);
            return;
        }
        env_.start_portal([this](bool started) { OnPortal(started); });
    }

    void OnPortal(bool started) {
        if (started) {
            env_.note(Note::Started, env_.state());
            env_.arm_timeout();
            busy_ = false;
            return;
        }
        // The protocol is already gone: restore a consistent device by restarting.
        env_.note(Note::PortalStartFailed, env_.state());
        busy_ = false;
        env_.recover();
    }

    void Cancel(Note reason) {
        env_.note(reason, env_.state());
        busy_ = false;
    }

    Env& env_;
    bool busy_ = false;
};

// Portal timeout: close an unattended portal and retry the saved networks.
// Env: bool config_mode_active();  void stop_portal();  void note(Note, DeviceState);
template <class Env>
bool ClosePortalOnTimeout(Env& env, DeviceState state) {
    if (!env.config_mode_active()) {
        env.note(Note::TimeoutIgnored, state);
        return false;
    }
    env.note(Note::TimeoutClosing, state);
    env.stop_portal();
    return true;
}

}  // namespace spuc::boot_wifi
