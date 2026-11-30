#ifndef RECEIVE_GATE_H
#define RECEIVE_GATE_H

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>

// Lets callbacks that run on another task (a transport's receive task) use an
// owner object only while the owner is alive, without tying the owner's
// lifetime to those tasks.
//
// The gate is shared (std::shared_ptr) by the owner and by every callback, so
// it outlives both. A callback opens an Entry; owner() is non-null only if the
// gate was still open, and then the owner cannot be destroyed until the Entry
// ends. The owner calls Close() in its destructor: afterwards no Entry gets the
// owner, and every Entry that got it has ended (happens-before the return).
//
// Close() waits only for sections that are already inside the gate; time a
// callback spends outside an Entry (blocked in recv(), in a sink that does not
// use the owner, or not scheduled at all) never delays it.
template <typename Owner>
class ReceiveGate {
public:
    explicit ReceiveGate(Owner* owner) : owner_(owner) {}
    ReceiveGate(const ReceiveGate&) = delete;
    ReceiveGate& operator=(const ReceiveGate&) = delete;

    class Entry {
    public:
        explicit Entry(ReceiveGate& gate) : gate_(gate) {
            // Dekker with Close(): publish the entry, then re-check the flag (seq_cst).
            gate_.active_.fetch_add(1, std::memory_order_seq_cst);
            if (gate_.closed_.load(std::memory_order_seq_cst)) {
                gate_.active_.fetch_sub(1, std::memory_order_seq_cst);
                return;
            }
            owner_ = gate_.owner_;
        }
        ~Entry() {
            if (owner_ != nullptr) {
                gate_.active_.fetch_sub(1, std::memory_order_seq_cst);
            }
        }
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;

        Owner* owner() const { return owner_; }

    private:
        ReceiveGate& gate_;
        Owner* owner_ = nullptr;
    };

    // Owner only, never from inside an Entry. Idempotent. Returns false if a
    // section was still inside the gate after wait_ms: the caller must not free
    // the owner then.
    bool Close(int wait_ms) {
        closed_.store(true, std::memory_order_seq_cst);
        const TickType_t limit = pdMS_TO_TICKS(wait_ms);
        TickType_t waited = 0;
        while (active_.load(std::memory_order_seq_cst) != 0 && waited < limit) {
            vTaskDelay(1);
            ++waited;
        }
        return active_.load(std::memory_order_seq_cst) == 0;
    }

    bool closed() const { return closed_.load(std::memory_order_seq_cst); }

private:
    Owner* const owner_;
    std::atomic<int> active_{0};
    std::atomic<bool> closed_{false};
};

#endif  // RECEIVE_GATE_H
