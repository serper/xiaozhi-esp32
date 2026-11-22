// Real LVGL renderer + production board subclass; fake SPI completion and base lifecycle.
#include <lvgl.h>
#include <src/display/lv_display_private.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include "lcd_refresh_suppression.h"
using namespace std::chrono_literals;
static_assert(sizeof(spuc::RefreshSuppressedLcdDisplay) == sizeof(SpiLcdDisplay));
static std::recursive_mutex ui;
static thread_local unsigned ui_depth = 0;
static bool fail_lock = false, render_in_base = false;
static std::atomic<unsigned> ready_calls = 0, swap_calls = 0;
extern "C" void __real_lv_display_flush_ready(lv_display_t*);
extern "C" void __real_lv_display_set_flush_cb(lv_display_t*, lv_display_flush_cb_t);
extern "C" void __real_lv_draw_sw_rgb565_swap(void*, uint32_t);
static uint64_t Hash(const uint8_t* p, size_t n) {
    uint64_t h = 0;
    for (size_t i = 0; i < n; ++i)
        h = h * 131 + p[i];
    return h;
}
struct TestIo {
    struct Transfer {
        lv_display_t* display;
        uint8_t* data;
        size_t size;
        uint64_t hash;
        bool held;
    };
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Transfer> queue;
    unsigned inflight = 0, submitted = 0, finished = 0, replacements = 0;
    bool stop = false, release = false, hold_last = false, armed = false, drain_entered = false,
         fail_drain = false;
    std::thread worker;
    TestIo() : worker([this] { Run(); }) {}
    ~TestIo() {
        Drain();
        {
            std::lock_guard l(mutex);
            stop = true;
        }
        cv.notify_all();
        worker.join();
    }
    void Submit(lv_display_t* d, uint8_t* p, size_t n) {
        std::lock_guard l(mutex);
        assert(!armed);
        ++submitted;
        queue.push_back({d, p, n, Hash(p, n), hold_last && bool(d->flushing_last)});
        cv.notify_all();
    }
    void Run() {
        while (true) {
            Transfer t;
            {
                std::unique_lock l(mutex);
                cv.wait(l, [&] { return stop || !queue.empty(); });
                if (stop && queue.empty())
                    return;
                t = queue.front();
                queue.pop_front();
                ++inflight;
                if (t.held)
                    cv.wait(l, [&] { return release; });
            }
            std::this_thread::sleep_for(100us);
            assert(Hash(t.data, t.size) == t.hash);  // No CPU overwrite/free before DMA finishes.
            lv_display_flush_ready(t.display);
            {
                std::lock_guard l(mutex);
                ++finished;
                --inflight;
            }
            cv.notify_all();
        }
    }
    void Drain() {
        std::unique_lock l(mutex);
        cv.wait(l, [&] { return queue.empty() && inflight == 0; });
    }
};
extern "C" void __wrap_lv_display_flush_ready(lv_display_t* d) {
    assert(d->flushing);
    ++ready_calls;
    __real_lv_display_flush_ready(d);
}
extern "C" void __wrap_lv_draw_sw_rgb565_swap(void* p, uint32_t n) {
    ++swap_calls;
    __real_lv_draw_sw_rgb565_swap(p, n);
}
extern "C" void __wrap_lv_display_set_flush_cb(lv_display_t* d, lv_display_flush_cb_t cb) {
    auto* io = static_cast<TestIo*>(lv_display_get_user_data(d));
    if (d->flush_cb) {
        assert(ui_depth > 0);
        std::lock_guard l(io->mutex);
        assert(io->queue.empty() && io->inflight == 0);
        ++io->replacements;
        io->armed = true;
    }
    __real_lv_display_set_flush_cb(d, cb);
}
int esp_lcd_panel_io_tx_param(TestIo* io, int cmd, const void* p, size_t n) {
    assert(ui_depth > 0 && cmd == -1 && p == nullptr && n == 0);
    {
        std::lock_guard l(io->mutex);
        io->drain_entered = true;
    }
    io->cv.notify_all();
    if (io->fail_drain)
        return ESP_ERR_TIMEOUT;
    io->Drain();
    return ESP_OK;
}
static void NormalFlush(lv_display_t* d, const lv_area_t* a, uint8_t* p) {
    lv_draw_sw_rgb565_swap(p, lv_area_get_size(a));
    static_cast<TestIo*>(lv_display_get_user_data(d))->Submit(d, p, lv_area_get_size(a) * 2);
}
bool SpiLcdDisplay::Lock(int) {
    if (fail_lock)
        return false;
    ui.lock();
    ++ui_depth;
    return true;
}
void SpiLcdDisplay::Unlock() {
    --ui_depth;
    ui.unlock();
}
SpiLcdDisplay::SpiLcdDisplay(TestIo* io, void*, int w, int h, int, int, bool, bool, bool)
    : panel_io_(io), pixels_(240 * 20 * 2) {
    display_ = lv_display_create(w, h);
    lv_display_set_color_format(display_, LV_COLOR_FORMAT_RGB565);
    lv_display_set_user_data(display_, io);
    lv_display_set_buffers(display_, pixels_.data(), nullptr, pixels_.size(),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display_, NormalFlush);
    if (render_in_base) {
        DisplayLockGuard guard(this);
        lv_refr_now(display_);
    }
}
SpiLcdDisplay::~SpiLcdDisplay() {
    panel_io_->Drain();
    DisplayLockGuard guard(this);
    lv_display_delete(display_);
}
static void RenderChanges(SpiLcdDisplay& d, unsigned count) {
    auto* pointer = d.Buffer().data();
    auto size = d.Buffer().size();
    lv_obj_t* label;
    {
        DisplayLockGuard guard(&d);
        label = lv_label_create(lv_display_get_screen_active(d.Handle()));
    }
    for (unsigned i = 0; i < count; ++i) {
        DisplayLockGuard guard(&d);
        auto* screen = lv_display_get_screen_active(d.Handle());
        lv_obj_set_style_bg_color(screen, lv_color_hex(i * 12345), LV_PART_MAIN);
        auto text = std::string(i % 2 ? "listening " : "speaking ") + std::to_string(i);
        lv_label_set_text(label, text.c_str());
        lv_obj_invalidate(screen);
        lv_tick_inc(40);
        lv_refr_now(d.Handle());
        assert(d.Buffer().data() == pointer && d.Buffer().size() == size);
    }
}
int main(int argc, char** argv) {
    assert(argc == 2);
    lv_init();
    std::string scenario = argv[1];
    TestIo io;
    if (scenario == "normal") {
        {
            SpiLcdDisplay d(&io, nullptr, 240, 240, 0, 0, false, false, false);
            RenderChanges(d, 8);
            io.Drain();
            assert(io.submitted > 0 && io.submitted == ready_calls && ready_calls == swap_calls &&
                   !io.armed);
        }
    } else if (scenario == "pending") {
        render_in_base = true;
        io.hold_last = true;
        std::atomic<bool> installed = false;
        std::thread installer([&] {
            spuc::RefreshSuppressedLcdDisplay d(&io, nullptr, 240, 240, 0, 0, false, false, false);
            installed = true;
            auto old = io.submitted;
            auto ready = ready_calls.load();
            RenderChanges(d, 4);
            assert(io.submitted == old && ready_calls > ready && !d.Handle()->flushing);
        });
        {
            std::unique_lock l(io.mutex);
            assert(io.cv.wait_for(l, 5s, [&] { return io.drain_entered; }));
            assert(!installed && io.inflight == 1 && io.finished < io.submitted && !io.armed);
            io.release = true;
        }
        io.cv.notify_all();
        installer.join();
        assert(installed && io.replacements == 1);
    } else if (scenario == "off" || scenario == "transitions") {
        {
            spuc::RefreshSuppressedLcdDisplay d(&io, nullptr, 240, 240, 0, 0, false, false, false);
            auto* callback = d.Handle()->flush_cb;
            RenderChanges(d, scenario == "off" ? 1 : 100);
            assert(ready_calls > 0 && ready_calls == swap_calls && io.submitted == 0 &&
                   io.finished == 0);
            assert(io.replacements == 1 && callback == d.Handle()->flush_cb);
            assert(!d.Handle()->flushing);
        }
    } else if (scenario == "fail-drain" || scenario == "fail-lock") {
        io.fail_drain = scenario == "fail-drain";
        fail_lock = scenario == "fail-lock";
        bool failed = false;
        try {
            spuc::RefreshSuppressedLcdDisplay d(&io, nullptr, 240, 240, 0, 0, false, false, false);
        } catch (const std::runtime_error&) {
            failed = true;
        }
        assert(failed && io.replacements == 0 && !io.armed);
        fail_lock = false;
    } else
        assert(false);
    io.Drain();
    std::cout << scenario << " submitted=" << io.submitted << " ready=" << ready_calls
              << " swaps=" << swap_calls << '\n';
    lv_deinit();
}
