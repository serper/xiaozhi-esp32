#pragma once
// 2K.5 (CONFIG_SPUC_MAIN_LVGL_UI_CONTENT): latest-value model of the screen content written by
// the application, so that no writer ever waits for the LVGL lock. Writers (main task, protocol
// callbacks) only take a short internal mutex; whoever holds the display lock (the LVGL task's
// 50 ms timer of 2K.4, or a non-blocking try of the main task) draws it with ApplyTo().
//
// The default message style shows one status label (or a notification over it), one emotion
// and one chat line. Each is a register: only its latest value is visible, so content that is
// overwritten before it was drawn can be coalesced (counted in coalesced()). Two refinements:
//  - status vs notification share the label: the later one decides which is shown;
//  - an alert is a barrier: writes made after it go to a second batch, drawn at the next apply,
//    so the alert is on screen for at least one LVGL frame. At most two batches exist. When
//    both are alerts and more content arrives, the older alert batch is folded under the newer
//    one (the newer alert wins every field it writes) and the new content takes the second
//    batch: the most recent alert is always shown, an older one never overwrites it. Memory is
//    bounded: two batches of five strings and one glyph payload each.
// coalesced() counts values superseded before they were drawn: a pending status,
// notification, emotion or non-empty chat text replaced by another write, and each alert
// batch folded under a newer alert.
// Lock order: the display lock may be held while taking mutex_ (ApplyTo); never the reverse.
// mutex_ is held only to copy/move strings and the batch structure: no display calls, no
// waits; glyph payloads are copied before taking it and a drawn batch is destroyed after
// releasing it (slots are moved-from, so recycling them frees nothing of size).
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef ESP_PLATFORM
#include <esp_timer.h>
#endif

template <class Glyph>
class ScreenUpdates {
public:
    // --- writers: any task, never wait for the display ---
    void SetStatus(const char* status) {
        std::lock_guard lock(mutex_);
        auto& b = Writable();
        Overwrite(b.has_status && b.status != status);
        b.has_status = true;
        b.status = status ? status : "";
        b.status_order = ++order_;
    }
    void ShowNotification(const char* text, int duration_ms = 3000) {
        std::lock_guard lock(mutex_);
        auto& b = Writable();
        Overwrite(b.has_notification);
        b.has_notification = true;
        b.notification = text ? text : "";
        b.notification_ms = duration_ms;
        b.notification_order = ++order_;
    }
    void ShowNotification(const std::string& text, int duration_ms = 3000) {
        ShowNotification(text.c_str(), duration_ms);
    }
    bool SetEmotion(const char* emotion) {
        std::lock_guard lock(mutex_);
        auto& b = Writable();
        Overwrite(b.has_emotion && b.emotion != emotion);
        b.has_emotion = true;
        b.emotion = emotion ? emotion : "";
        return true;
    }
    // Staged for the next SetChatMessage, which draws it right before the text (as the
    // original AddTextGlyphs + SetChatMessage pair). Empty glyphs are meaningful (they release
    // the dynamic glyph cache), so they are kept too.
    bool AddTextGlyphs(const std::vector<Glyph>& glyphs, uint8_t bpp) {
        std::vector<Glyph> copy = glyphs;  // allocation outside the mutex
        std::lock_guard lock(mutex_);
        staged_glyphs_.swap(copy);  // the previous payload is freed after unlocking
        staged_bpp_ = bpp;
        has_staged_glyphs_ = true;
        return true;
    }
    void SetChatMessage(const char* role, const char* content) {
        std::lock_guard lock(mutex_);
        auto& b = Writable();
        Overwrite(b.chat == Chat::Set && !b.chat_content.empty());
        b.chat = Chat::Set;
        b.chat_role = role ? role : "";
        b.chat_content = content ? content : "";
        b.has_glyphs = has_staged_glyphs_;
        if (has_staged_glyphs_) {
            b.glyphs = std::move(staged_glyphs_);
            b.bpp = staged_bpp_;
            staged_glyphs_.clear();
            has_staged_glyphs_ = false;
        }
    }
    void ClearChatMessages() {
        std::lock_guard lock(mutex_);
        auto& b = Writable();
        Overwrite(b.chat == Chat::Set && !b.chat_content.empty());
        b.chat = Chat::Clear;
        b.has_glyphs = false;
    }
    // Removes `content` if it is what the chat line shows when drawn (the original compares
    // with the label). Against a pending write it is resolved here.
    void RemoveChatMessage(const char* role, const char* content) {
        std::lock_guard lock(mutex_);
        auto& b = Writable();
        const std::string text = content ? content : "";
        if (b.chat == Chat::Set) {
            if (b.chat_content == text) {
                b.chat_content.clear();  // the label would become empty
                b.has_glyphs = false;
            }
            return;
        }
        if (b.chat == Chat::Clear)
            return;
        b.chat = Chat::RemoveIf;
        b.chat_role = role ? role : "";
        b.chat_content = text;
        b.has_glyphs = false;
    }
    // Marks the content written so far as an alert: later writes go to the next batch.
    void Barrier() {
        std::lock_guard lock(mutex_);
        if (count_ > 0)
            batch_[(head_ + count_ - 1) % 2].barrier = true;
    }

    bool Pending() const { return pending_.load(std::memory_order_acquire); }
    uint32_t coalesced() const { return coalesced_.load(std::memory_order_relaxed); }

    // --- drawer: display lock held by the caller (recursive), any task ---
    // Draws the oldest batch; returns the time its first write was made (0 if nothing).
    template <class Display>
    int64_t ApplyTo(Display* display) {
        Batch b;
        {
            std::lock_guard lock(mutex_);
            if (count_ == 0)
                return 0;
            b = std::move(batch_[head_]);
            batch_[head_] = Batch{};
            head_ = (head_ + 1) % 2;
            --count_;
            pending_.store(count_ > 0, std::memory_order_release);
        }
        if (b.chat != Chat::None && b.has_glyphs)
            display->AddTextGlyphs(b.glyphs, b.bpp);
        switch (b.chat) {
            case Chat::Set:
                display->SetChatMessage(b.chat_role.c_str(), b.chat_content.c_str());
                break;
            case Chat::Clear:
                display->ClearChatMessages();
                break;
            case Chat::RemoveIf:
                display->RemoveChatMessage(b.chat_role.c_str(), b.chat_content.c_str());
                break;
            case Chat::None:
                break;
        }
        if (b.has_status)
            display->SetStatus(b.status.c_str());
        // SetStatus hides a notification shown before it, so only a later one is drawn.
        if (b.has_notification && (!b.has_status || b.notification_order > b.status_order))
            display->ShowNotification(b.notification.c_str(), b.notification_ms);
        if (b.has_emotion)
            display->SetEmotion(b.emotion.c_str());
        return b.first_us;
    }

private:
    enum class Chat : uint8_t { None, Set, Clear, RemoveIf };
    struct Batch {
        bool has_status = false, has_notification = false, has_emotion = false;
        bool has_glyphs = false, barrier = false;
        Chat chat = Chat::None;
        std::string status, notification, emotion, chat_role, chat_content;
        int notification_ms = 0;
        uint32_t status_order = 0, notification_order = 0;
        std::vector<Glyph> glyphs;
        uint8_t bpp = 0;
        int64_t first_us = 0;
    };

    // The batch a write goes to: the newest one, or a new one after an alert barrier. With two
    // alert batches queued, the older is folded under the newer first (see the header).
    Batch& Writable() {
        if (count_ == 2 && batch_[(head_ + 1) % 2].barrier) {
            Fold(batch_[head_], std::move(batch_[(head_ + 1) % 2]));
            count_ = 1;
            coalesced_.fetch_add(1, std::memory_order_relaxed);
        }
        if (count_ == 0 || batch_[(head_ + count_ - 1) % 2].barrier) {
            auto& b = batch_[(head_ + count_) % 2];
            b = Batch{};
            b.first_us = esp_timer_get_time();
            ++count_;
            pending_.store(true, std::memory_order_release);
            return b;
        }
        return batch_[(head_ + count_ - 1) % 2];
    }
    // Every field written by `newer` replaces the one in `older` (both are alerts).
    static void Fold(Batch& older, Batch&& newer) {
        if (newer.has_status) {
            older.has_status = true;
            older.status = std::move(newer.status);
            older.status_order = newer.status_order;
        }
        if (newer.has_notification) {
            older.has_notification = true;
            older.notification = std::move(newer.notification);
            older.notification_ms = newer.notification_ms;
            older.notification_order = newer.notification_order;
        }
        if (newer.has_emotion) {
            older.has_emotion = true;
            older.emotion = std::move(newer.emotion);
        }
        if (newer.chat == Chat::RemoveIf && older.chat == Chat::Set) {
            if (older.chat_content == newer.chat_content) {
                older.chat_content.clear();
                older.has_glyphs = false;
            }
        } else if (newer.chat == Chat::RemoveIf && older.chat == Chat::Clear) {
            // already empty
        } else if (newer.chat != Chat::None) {
            older.chat = newer.chat;
            older.chat_role = std::move(newer.chat_role);
            older.chat_content = std::move(newer.chat_content);
            older.has_glyphs = newer.has_glyphs;
            older.glyphs = std::move(newer.glyphs);
            older.bpp = newer.bpp;
        }
        older.barrier = true;
    }
    void Overwrite(bool lost) {
        if (lost)
            coalesced_.fetch_add(1, std::memory_order_relaxed);
    }

    std::mutex mutex_;
    Batch batch_[2];
    uint32_t order_ = 0;
    unsigned head_ = 0, count_ = 0;
    std::vector<Glyph> staged_glyphs_;
    uint8_t staged_bpp_ = 0;
    bool has_staged_glyphs_ = false;
    std::atomic<bool> pending_{false};
    std::atomic<uint32_t> coalesced_{0};
};
