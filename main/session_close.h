#pragma once

// Explicit, verifiable closing of the audio session and the protocol.
//
// Pure logic shared by Application and the host tests. Nothing here sleeps, waits for
// a fixed time or blocks: every step is a task scheduled on the main loop, and each
// step reports its result through a callback that also runs on the main loop.
//
// Env (copyable handle, all methods are called on the main task):
//   DeviceState state();            bool channel_open();     // false without a protocol
//   bool protocol_present();        void stop_notification();
//   void close_channel();           void reset_protocol();   // destroys the protocol
//   bool set_idle();                void schedule(std::function<void()>);
//   void note(session_close::Note);

#include <cstdint>
#include <functional>
#include <utility>

#include "device_state.h"

namespace session_close {

// What the network-disconnected handler may do. Without a protocol an "active" state is
// inconsistent: it is reported and repaired, never dereferenced.
enum class DisconnectAction : uint8_t {
    None,
    CloseChannel,  // protocol present: close the audio channel (existing behaviour)
    RecoverIdle,   // protocol gone while a session state is still shown
};

inline DisconnectAction OnNetworkDisconnected(DeviceState state, bool has_protocol) {
    if (state != kDeviceStateConnecting && state != kDeviceStateListening &&
        state != kDeviceStateSpeaking) {
        return DisconnectAction::None;
    }
    return has_protocol ? DisconnectAction::CloseChannel : DisconnectAction::RecoverIdle;
}

enum class Verdict : uint8_t {
    Closed,     // the session is over and the state is consistent
    ForceIdle,  // channel closed but the state still shows a session: move to Idle
    Failed,     // still open, or a state that must not be interrupted
};

inline Verdict VerifyClosed(DeviceState state, bool channel_open) {
    if (channel_open) {
        return Verdict::Failed;
    }
    switch (state) {
        case kDeviceStateIdle:
        case kDeviceStateStarting:  // no session exists yet
            return Verdict::Closed;
        case kDeviceStateConnecting:
        case kDeviceStateListening:
        case kDeviceStateSpeaking:
            return Verdict::ForceIdle;
        default:  // Notifying (must have been stopped), Activating, Upgrading, ...
            return Verdict::Failed;
    }
}

// The protocol may only be destroyed while no session can be using it.
inline bool CanReleaseProtocol(DeviceState state) {
    return state == kDeviceStateIdle || state == kDeviceStateStarting;
}

enum class Note : uint8_t {
    ForcedIdle,                // channel was closed but the state lagged behind
    CloseFailed,               // session could not be closed; nothing was destroyed
    ReleaseRefusedState,       // a session started again before the release
    ReleaseRefusedChannelOpen, // the channel was reopened before the release
    ReleaseIncomplete,         // the protocol is still present after the release
};

// Step 1: close the audio session without destroying the protocol. `done(true)` runs on
// the main loop after the close callbacks that the close itself queued, once the state
// is consistent. `done(false)` leaves the protocol and the audio path untouched.
template <class Env>
void CloseSession(Env env, std::function<void(bool)> done) {
    if (env.state() == kDeviceStateNotifying) {
        env.stop_notification();
    }
    if (env.channel_open()) {
        env.close_channel();  // queues the "channel closed -> Idle" task
    }
    // Queued after the task above (FIFO), so it observes its effect.
    env.schedule([env, done = std::move(done)]() mutable {
        switch (VerifyClosed(env.state(), env.channel_open())) {
            case Verdict::Closed:
                done(true);
                break;
            case Verdict::ForceIdle:
                env.note(Note::ForcedIdle);
                done(env.set_idle());
                break;
            default:
                env.note(Note::CloseFailed);
                done(false);
                break;
        }
    });
}

// Step 2: destroy the protocol, only if the state still allows it. `done(false)` means
// nothing was destroyed. `done(true)` runs on the main loop after the destruction.
template <class Env>
void ReleaseProtocol(Env env, std::function<void(bool)> done) {
    if (!CanReleaseProtocol(env.state())) {
        env.note(Note::ReleaseRefusedState);
        done(false);
        return;
    }
    if (env.channel_open()) {
        env.note(Note::ReleaseRefusedChannelOpen);
        done(false);
        return;
    }
    env.reset_protocol();
    env.schedule([env, done = std::move(done)]() mutable {
        const bool released = !env.protocol_present();
        if (!released) {
            env.note(Note::ReleaseIncomplete);
        }
        done(released);
    });
}

}  // namespace session_close
