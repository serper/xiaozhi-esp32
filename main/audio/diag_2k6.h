#pragma once
// 2K.6d-diag (CONFIG_SPUC_DIAG_2K6): bounded timeline around a session close from Speaking whose
// AFE reset is served late (>= CONFIG_SPUC_DIAG_2K6_TRIGGER_MS, 120 ms by default) or that loses
// an MMR block, to tell apart why audio_afe stops making progress during long LVGL refreshes.
// 2K.6d (after the 2K.6c stage 1 session: a 138 ms close with one MMR drop stayed below 150 ms)
// adds the drop trigger and ingress-wait / MMR-drop events; ring, FSM and budget are unchanged.
//
// Always recorded (task context only, never from inside the kernel):
//  - AFE reset request (origin + audio_afe state via eTaskGetState) / busy try / served;
//  - audio_afe code-region markers: kAfeActive wait enter/exit, credit (kFetchWake) wait
//    enter/exit and vendor fetch enter/exit. They tell WHERE audio_afe is in its loop, not its
//    scheduler state (inside fetch it may be blocked, ready or running);
//  - LVGL refresh / flush-wait boundaries and device state transitions.
// Only with CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS (stage 2): the 2K.6 kernel trace hook set
// (switch-in with effective priority, Ready, blocking on queue receive / event group / delay /
// notify, priority inheritance, failed mutex takes). The 2K.6b additions (suspend/resume,
// queue send/peek, delay-until) are removed: 2K.6b hit the SMP scheduler assert
// prvSelectHighestPriorityTaskSMP (tasks.c:3642) after 542 s and their safety is not settled
// (docs/esp32s3-n16r8-dual-mic-phase2k6c-assert.md).
// Kept from 2K.6b: exactly-once dumps (ARMED -> POSTROLL -> FROZEN -> DUMPING -> DONE ->
// ARMED | EXHAUSTED), the close-origin trigger filter, the request anchor kept outside the
// ring, the 1024-event ring and the quiet (Idle, <= 40 lines/s) dump.
// Pure model here (host-tested, also under ThreadSanitizer through Recorder); adapter in
// boards/.../diag_2k6_trace.cc, kernel macros in audio/diag_2k6_kernel_hooks.h.
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace diag2k6 {

enum Kind : uint8_t {
    kSwitchIn = 1,         // aux = effective priority, obj = TCB
    kReady = 2,            // tracked task moved to a ready list (unblock, resume, re-queue)
    kBlockQueue = 3,       // obj = queue / semaphore / mutex (receive, send or peek)
    kBlockEventGroup = 4,  // obj = event group, aux = low byte of the awaited bits
    kBlockDelay = 5,
    kBlockNotify = 6,
    kInherit = 7,      // obj = holder TCB, aux = inherited priority, core = mutexes held
    kDisinherit = 8,   // obj = holder TCB, aux = new priority
    kTakeFailed = 9,   // tracked task's mutex take timed out; obj = mutex, core = holder id
    kAfeRequest = 10,  // aux = Origin, core = AfeState of audio_afe at the request
    kAfeBusy = 11,     // reset deferred: input lock busy
    kAfeServed = 12,   // obj = latency µs, aux = Origin of the oldest request
    kLvRefrStart = 13,
    kLvRefrReady = 14,
    kLvFlushWaitStart = 15,
    kLvFlushWaitFinish = 16,
    kTrigger = 17,  // obj = latency µs that started the post-roll, aux = Origin
    kSuspend = 18,  // 2K.6b only (hook removed in 2K.6c); kept for old dumps
    kResume = 19,   // 2K.6b only (hook removed in 2K.6c); kept for old dumps
    kState = 20,    // device state transition: core = from, aux = to
    // audio_afe code-region markers (task context, recorded by audio_afe itself)
    kAfeActiveWaitEnter = 21,  // before xEventGroupWaitBits(kAfeActive)
    kAfeLoop = 22,             // that wait returned (top of an iteration)
    kAfeCreditWaitEnter = 23,  // before xEventGroupWaitBits(kFetchWake): nothing readable
    kAfeCreditWaitExit = 24,
    kAfeFetchEnter = 25,  // vendor fetch_with_delay()
    kAfeFetchExit = 26,
    // reset path / capture side (task context, only when they happen)
    kMmrDrop = 27,           // audio_input: MMR queue full, aux = blocks dropped, obj = depth
    kIngressWaitEnter = 28,  // afe_ingress starts waiting for a pending reset/control
    kIngressWaitExit = 29,   // obj = wait µs, aux = reason bits (1 reset, 2 control)
};

// Why a capture was triggered (kTrigger.core).
enum TriggerReason : uint8_t {
    kTriggerLatency = 1,  // close reset served >= threshold
    kTriggerDrop = 2,     // MMR drop while a close reset was pending or just after a close
};

// Task identities of interest (index into the tracked table); others are kOther with the
// TCB address in obj (resolved by name when dumping).
enum TaskId : uint8_t {
    kAfe = 0,
    kIngress,
    kLvgl,
    kMain,
    kInput,
    kOutput,
    kOpus,
    kIdle0,
    kIdle1,
    kEspTimer,
    kWifi,
    kTit,
    kMqtt,
    kTracked,  // count
    kOther = 0x3f,
    kNoTask = 0xff,
};
inline constexpr const char* kTrackedNames[kTracked] = {
    "audio_afe", "afe_ingress", "taskLVGL",  "main", "audio_input", "audio_output", "opus_codec",
    "IDLE0",     "IDLE1",       "esp_timer", "wifi", "tiT",         "mqtt_task"};

// Tasks whose switch-ins / inheritance are always stored, wherever they run.
constexpr bool OfInterest(uint8_t id) { return id <= kOpus; }
// Ready/blocking points are only stored for these.
constexpr bool StateTracked(uint8_t id) {
    return id == kAfe || id == kIngress || id == kLvgl || id == kMain;
}
// Switch-in filter: tasks of interest anywhere, any task on audio_afe's core (its CPU
// occupancy is what A/A-PI need). afe_core < 0 (not seen yet) keeps everything.
constexpr bool KeepSwitch(uint8_t id, unsigned core, int afe_core) {
    return OfInterest(id) || afe_core < 0 || int(core) == afe_core;
}
// Inheritance filter: only boosts of tasks of interest (the 2K.6 dumps were dominated by
// wifi/lwip internal mutex boosts).
constexpr bool KeepInherit(uint8_t holder_id) { return OfInterest(holder_id); }

// audio_afe state sampled (eTaskGetState) when a reset is requested.
enum AfeState : uint8_t {
    kAfeRunning = 0,
    kAfeReady = 1,
    kAfeBlocked = 2,  // includes indefinite waits on an object (eTaskGetState semantics)
    kAfeSuspended = 3,
    kAfeDeleted = 4,
    kAfeUnknown = 5,
};

// Why a reset was requested, decided at the request (never from the state seen when it is
// finally served).
enum Origin : uint8_t {
    kOriginOther = 0,
    kOriginClose = 1,       // session close from Speaking (Speaking -> Listening/Idle chain)
    kOriginOpen = 2,        // Idle/Connecting -> Listening, -> Connecting (incl. hello timeout)
    kOriginSpeakStart = 3,  // Listening -> Speaking
    kOriginAfeSelf = 4,     // requested by audio_afe itself (wake-word detection)
};
inline constexpr const char* kOriginNames[] = {"other", "close", "open", "speak", "afe"};

// Device state values (main/device_state.h), duplicated to keep this header free of
// application includes; checked by the host tests.
namespace state {
inline constexpr int kIdle = 3, kConnecting = 4, kListening = 5, kSpeaking = 6;
}

// Tracks the last device-state transitions to attribute a reset request to its origin.
// A close context opens on Speaking -> Listening/Idle and survives the immediate
// Listening -> Idle of a goodbye; any other transition or kCloseWindowUs ends it.
class SessionContext {
public:
    static constexpr int64_t kCloseWindowUs = 5'000'000;
    void OnTransition(int from, int to, int64_t now_us) {
        if (from == state::kSpeaking && (to == state::kListening || to == state::kIdle)) {
            close_since_us_ = now_us;
        } else if (!(close_since_us_ >= 0 && from == state::kListening && to == state::kIdle)) {
            close_since_us_ = -1;
        }
        last_from_ = from;
        last_to_ = to;
        last_change_us_ = now_us;
    }
    Origin Classify(bool from_afe_task, int64_t now_us) const {
        if (from_afe_task)
            return kOriginAfeSelf;
        if (close_since_us_ >= 0 && now_us - close_since_us_ <= kCloseWindowUs)
            return kOriginClose;
        if (last_to_ == state::kConnecting ||
            (last_to_ == state::kListening &&
             (last_from_ == state::kIdle || last_from_ == state::kConnecting)) ||
            (last_from_ == state::kConnecting && last_to_ == state::kIdle))
            return kOriginOpen;
        if (last_to_ == state::kSpeaking)
            return kOriginSpeakStart;
        return kOriginOther;
    }
    int State() const { return last_to_; }
    int64_t CloseSinceUs() const { return close_since_us_; }
    int64_t LastChangeUs() const { return last_change_us_; }

private:
    int last_from_ = -1, last_to_ = -1;
    int64_t last_change_us_ = 0;
    int64_t close_since_us_ = -1;
};

// Oldest pending reset request (mirrors diag2k2::Pending: latency is measured from the
// oldest request), kept outside the ring so the episode start survives a ring overflow.
struct Anchor {
    uint32_t t_us = 0;
    uint8_t origin = kOriginOther, afe_state = kAfeUnknown, occupant = kNoTask, occupant_prio = 0;
    uint8_t mask = 0;  // bit per Origin of every request coalesced into this reset
    bool valid = false;
};
class PendingReset {
public:
    void Request(const Anchor& a) {
        if (!current_.valid) {
            current_ = a;
            current_.valid = true;
            current_.mask = 0;
        }
        current_.mask |= uint8_t(1u << a.origin);
    }
    const Anchor& Current() const { return current_; }
    // Returns the anchor of the reset just served (valid=false if none was pending).
    Anchor Served() {
        Anchor a = current_;
        current_ = Anchor{};
        return a;
    }

private:
    Anchor current_;
};
// Only resets whose oldest request was a close from Speaking may start a capture.
constexpr bool ShouldTrigger(const Anchor& a, uint32_t latency_us, uint32_t threshold_us) {
    return a.valid && a.origin == kOriginClose && latency_us >= threshold_us;
}
// An MMR drop belongs to a close if the oldest pending reset is a close, or the close context
// started at most kDropWindowUs ago (the 2K.6c drop came 3 ms after its 138 ms reset was served).
inline constexpr int64_t kDropWindowUs = 2'000'000;
constexpr bool DropInClose(const Anchor& pending, int64_t close_since_us, int64_t now_us) {
    return (pending.valid && pending.origin == kOriginClose) ||
           (close_since_us >= 0 && now_us >= close_since_us &&
            now_us - close_since_us <= kDropWindowUs);
}

struct Event {
    uint32_t t_us = 0;  // esp_timer µs, low 32 bits
    uint32_t obj = 0;
    uint8_t kind = 0, id = kNoTask, core = 0, aux = 0;
};
static_assert(sizeof(Event) == 12, "compact event");

#ifdef ESP_PLATFORM
#define DIAG2K6_HOT __attribute__((always_inline)) inline  // stays in the IRAM caller
#else
#define DIAG2K6_HOT inline
#endif

// Storage only: a circular buffer keeping the newest N events. Whether it may be written
// is decided by Capture (below); the ring itself has no armed/frozen notion.
template <size_t N>
class Ring {
public:
    static constexpr size_t kCapacity = N;
    DIAG2K6_HOT void Push(const Event& e) {
        events_[(head_ + size_) % N] = e;
        if (size_ == N) {
            head_ = (head_ + 1) % N;
            ++overwritten_;
        } else {
            ++size_;
        }
    }
    void Clear() {
        head_ = size_ = 0;
        overwritten_ = 0;
    }
    size_t Size() const { return size_; }
    uint32_t Overwritten() const { return overwritten_; }
    const Event& At(size_t i) const { return events_[(head_ + i) % N]; }

private:
    std::array<Event, N> events_{};
    size_t head_ = 0, size_ = 0;
    uint32_t overwritten_ = 0;
};

// One capture at a time, each dumped exactly once:
//   OFF -Arm-> ARMED -Trigger-> POSTROLL -(post events or post time)-> FROZEN
//   FROZEN -BeginDump-> DUMPING -EndDump-> DONE -Advance-> ARMED (budget left, ring cleared)
//                                                       \-> EXHAUSTED (terminal)
// Only ARMED/POSTROLL record; FROZEN/DUMPING/DONE keep the ring immutable; nothing ever
// leaves EXHAUSTED, so a dumped ring cannot be printed again.
enum class Phase : uint8_t { kOff, kArmed, kPostRoll, kFrozen, kDumping, kDone, kExhausted };
inline constexpr const char* kPhaseNames[] = {"off",     "armed", "post",     "frozen",
                                              "dumping", "done",  "exhausted"};

template <size_t N, size_t PostEvents, uint32_t PostUs>
class Capture {
public:
    static constexpr size_t kCapacity = N;
    static constexpr size_t kPostEvents = PostEvents;
    static constexpr uint32_t kPostUs = PostUs;
    static_assert(PostEvents < N, "post-roll must leave pre-trigger history");

    constexpr explicit Capture(uint32_t budget = 1) : budget_(budget) {}
    bool Recording() const { return phase_ == Phase::kArmed || phase_ == Phase::kPostRoll; }
    DIAG2K6_HOT void Record(const Event& e) {
        if (!Recording())
            return;
        ring_.Push(e);
        if (phase_ == Phase::kPostRoll &&
            (++post_ >= PostEvents || uint32_t(e.t_us - trigger_t_) >= PostUs))
            phase_ = Phase::kFrozen;
    }
    void Arm() {
        if (phase_ == Phase::kOff)
            phase_ = budget_ > 0 ? Phase::kArmed : Phase::kExhausted;
    }
    // Starts the post-roll; false unless ARMED (one capture at a time).
    bool Trigger(uint32_t t_us) {
        if (phase_ != Phase::kArmed)
            return false;
        phase_ = Phase::kPostRoll;
        trigger_t_ = t_us;
        post_ = 0;
        return true;
    }
    bool BeginDump() {
        if (phase_ != Phase::kFrozen)
            return false;
        phase_ = Phase::kDumping;
        return true;
    }
    void EndDump() {
        if (phase_ != Phase::kDumping)
            return;
        ++dumps_;
        phase_ = Phase::kDone;
    }
    void Advance() {
        if (phase_ != Phase::kDone)
            return;
        ring_.Clear();
        post_ = 0;
        phase_ = dumps_ < budget_ ? Phase::kArmed : Phase::kExhausted;
    }
    Phase GetPhase() const { return phase_; }
    uint32_t Dumps() const { return dumps_; }
    uint32_t TriggerUs() const { return trigger_t_; }
    const Ring<N>& Events() const { return ring_; }

private:
    Ring<N> ring_;
    Phase phase_ = Phase::kOff;
    uint32_t budget_;
    uint32_t dumps_ = 0;
    uint32_t trigger_t_ = 0;
    size_t post_ = 0;
};

// Capture + its lock + the lock-free "recording" flag read first by every probe. The lock
// policy provides DIAG2K6_HOT Enter()/Exit() (device: portMUX spinlock with
// portENTER_CRITICAL_SAFE, valid in task, ISR and kernel-critical context; host tests: a
// spinlock on std::atomic_flag, run under ThreadSanitizer). Recording state changes only under
// the lock; the dumped ring is read without it because no writer touches it outside
// ARMED/POSTROLL.
template <class CaptureT, class Lock>
class Recorder {
public:
    constexpr explicit Recorder(uint32_t budget) : cap_(budget) {}
    DIAG2K6_HOT bool Recording() const { return recording_.load(std::memory_order_relaxed); }
    DIAG2K6_HOT void Put(const Event& e) {
        lock_.Enter();
        cap_.Record(e);
        recording_.store(cap_.Recording(), std::memory_order_relaxed);
        lock_.Exit();
    }
    void Arm() {
        lock_.Enter();
        cap_.Arm();
        recording_.store(cap_.Recording(), std::memory_order_relaxed);
        lock_.Exit();
    }
    bool Trigger(uint32_t t_us) {
        lock_.Enter();
        const bool fired = cap_.Trigger(t_us);
        lock_.Exit();
        return fired;
    }
    struct Snapshot {
        Phase phase;
        uint32_t dumps;
        size_t fill;
    };
    Snapshot Snap() {
        lock_.Enter();
        const Snapshot s{cap_.GetPhase(), cap_.Dumps(), cap_.Events().Size()};
        lock_.Exit();
        return s;
    }
    // FROZEN -> DUMPING exactly once; then print(ring) runs without the lock (immutable ring),
    // then DONE -> ARMED (ring cleared) or EXHAUSTED. False if nothing is frozen.
    template <class Print>
    bool DumpIfFrozen(Print&& print) {
        lock_.Enter();
        const bool begin = cap_.BeginDump();
        lock_.Exit();
        if (!begin)
            return false;
        print(cap_.Events(), cap_.TriggerUs(), cap_.Dumps());
        lock_.Enter();
        cap_.EndDump();
        cap_.Advance();
        recording_.store(cap_.Recording(), std::memory_order_relaxed);
        lock_.Exit();
        return true;
    }

private:
    CaptureT cap_;
    Lock lock_;
    std::atomic<bool> recording_{false};
};

#ifdef ESP_PLATFORM
// --- adapter API (boards/.../diag_2k6_trace.cc) ---
void Start();                               // starts the idle-priority dumper
void Poll();                                // from the D2K2 reporter: resolve tracked task handles
void Report(char* line, size_t size);       // per-window scheduler aggregates
void ReportExtra(char* line, size_t size);  // origins, stacks, heap
void OnDeviceState(int from, int to);       // DeviceStateMachine::TransitionTo (any task)
void AfeRequest();                          // ResetInputSession(): origin decided here
void AfeBusy();                             // ApplyPendingReset(): input lock busy
void AfeServed(int64_t latency_us);
void AfeLoop();           // top of each ProcessingTask iteration (aggregate + kAfeLoop)
void AfeMark(Kind kind);  // audio_afe code-region markers (kAfe*WaitEnter/Exit, kAfeFetch*)
void MmrDrop(uint32_t blocks, uint32_t depth);      // audio_input, only when blocks were dropped
void IngressWait(bool enter, uint32_t reason = 0);  // afe_ingress; duration measured here
void LvEvent(Kind kind);                            // LVGL task: refresh / flush-wait boundaries
#endif

}  // namespace diag2k6
