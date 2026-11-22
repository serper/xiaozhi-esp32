// 2K.5 review: deterministic semantics of the production screen model
// (main/display/screen_updates.h). A "frame" is one ApplyTo() call, as the LVGL task does from
// its 50 ms timer; between frames any sequence of writes can happen (LVGL busy).
// Checks, per scenario: what is drawn per frame, that the final screen equals applying every
// write in order, that an older alert is never drawn after a newer one, that every alert is
// drawn at least once unless a newer alert superseded it before it was drawn, the coalesced()
// count, and that the structure stays bounded.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

static int64_t g_now = 0;
static int64_t esp_timer_get_time() { return ++g_now; }
struct Glyph {
    int v = 0;
};
#include "display/screen_updates.h"

struct Screen {  // what the display shows
    std::string status, emotion, chat, notification;
    bool operator==(const Screen&) const = default;
};
struct FakeDisplay {
    Screen s;
    std::vector<std::string> log;
    int glyph_calls = 0;
    void SetStatus(const char* v) {
        s.status = v;
        s.notification.clear();  // SetStatus hides a notification
        log.push_back(std::string("status:") + v);
    }
    void ShowNotification(const char* v, int) {
        s.notification = v;
        log.push_back(std::string("notification:") + v);
    }
    bool SetEmotion(const char* v) {
        s.emotion = v;
        log.push_back(std::string("emotion:") + v);
        return true;
    }
    void SetChatMessage(const char*, const char* v) {
        s.chat = v;
        log.push_back(std::string("chat:") + v);
    }
    void ClearChatMessages() {
        s.chat.clear();
        log.push_back("clear");
    }
    void RemoveChatMessage(const char*, const char* v) {
        if (s.chat == v)
            s.chat.clear();
        log.push_back(std::string("remove:") + v);
    }
    bool AddTextGlyphs(const std::vector<Glyph>&, uint8_t) {
        ++glyph_calls;
        return true;
    }
};

struct Harness {
    ScreenUpdates<Glyph> model;
    FakeDisplay display;    // drawn through the model
    FakeDisplay reference;  // every write applied immediately, in order
    std::vector<int> alerts_drawn;
    int alerts_written = 0;
    int frames = 0;
    void Alert(int k) {
        const std::string text = "alert " + std::to_string(k);
        model.SetStatus("error");
        model.SetEmotion("sad");
        model.SetChatMessage("system", text.c_str());
        model.Barrier();
        reference.SetStatus("error");
        reference.SetEmotion("sad");
        reference.SetChatMessage("system", text.c_str());
        alerts_written = k;
    }
    void Subtitle(const std::string& t) {
        model.AddTextGlyphs({Glyph{1}}, 4);
        model.SetChatMessage("assistant", t.c_str());
        reference.SetChatMessage("assistant", t.c_str());
    }
    void Emotion(const char* e) {
        model.SetEmotion(e);
        reference.SetEmotion(e);
    }
    void Status(const char* st) {
        model.SetStatus(st);
        reference.SetStatus(st);
    }
    void Dismiss() {
        model.SetStatus("standby");
        model.SetEmotion("neutral");
        model.SetChatMessage("system", "");
        reference.SetStatus("standby");
        reference.SetEmotion("neutral");
        reference.SetChatMessage("system", "");
    }
    void Close() {  // FinishAudioChannelClosed + Idle visuals with an error shown (skipped)
        model.SetChatMessage("system", "");
        reference.SetChatMessage("system", "");
    }
    void NewSession() {  // Connecting visuals
        model.SetStatus("connecting");
        model.SetEmotion("neutral");
        model.SetChatMessage("system", "");
        reference.SetStatus("connecting");
        reference.SetEmotion("neutral");
        reference.SetChatMessage("system", "");
    }
    bool Frame() {
        const size_t before = display.log.size();
        const bool drawn = model.ApplyTo(&display) != 0;
        if (drawn)
            ++frames;
        for (size_t i = before; i < display.log.size(); ++i)
            if (display.log[i].rfind("chat:alert ", 0) == 0)
                alerts_drawn.push_back(std::stoi(display.log[i].substr(11)));
        return drawn;
    }
    void Drain() {
        while (Frame()) {
        }
    }
};

static int failures = 0;
#define CHECK(c)                                                            \
    do {                                                                    \
        if (!(c)) {                                                         \
            std::printf("FAIL %s:%d %s\n", scenario.c_str(), __LINE__, #c); \
            ++failures;                                                     \
        }                                                                   \
    } while (0)

static void Report(const std::string& scenario, Harness& h) {
    std::printf("scenario=%s frames=%d coalesced=%u alerts_drawn=", scenario.c_str(), h.frames,
                h.model.coalesced());
    for (int a : h.alerts_drawn)
        std::printf("%d,", a);
    std::printf(" final=%s|%s|%s\n", h.display.s.status.c_str(), h.display.s.emotion.c_str(),
                h.display.s.chat.c_str());
}

int main() {
    {
        const std::string scenario = "two_alerts";  // 1. two alerts before the next frame
        Harness h;
        h.Alert(1);
        h.Alert(2);
        h.Drain();
        CHECK((h.alerts_drawn == std::vector<int>{1, 2}));  // both shown, in order
        CHECK(h.display.s == h.reference.s);
        CHECK(h.model.coalesced() == 0);
        Report(scenario, h);
    }
    {
        const std::string scenario = "two_alerts_subtitle";  // 2. ... then a subtitle
        Harness h;
        h.Alert(1);
        h.Alert(2);
        h.Subtitle("after");
        h.Drain();
        // The older alert is folded under the newer one (counted); the newer is shown for a
        // frame, then the subtitle.
        CHECK((h.alerts_drawn == std::vector<int>{2}));
        CHECK(h.display.s == h.reference.s);
        CHECK(h.display.s.chat == "after");
        CHECK(h.model.coalesced() >= 1);
        Report(scenario, h);
    }
    {
        const std::string scenario = "alert_close_alert";  // 3.
        Harness h;
        h.Alert(1);
        h.Close();
        h.Alert(2);
        h.Drain();
        CHECK((h.alerts_drawn == std::vector<int>{1, 2}));
        CHECK(h.display.s == h.reference.s);
        Report(scenario, h);
    }
    {
        const std::string scenario = "saturation";  // 4. both batches full while LVGL is busy
        Harness h;
        for (int k = 1; k <= 1000; ++k) {
            h.Alert(k);
            h.Subtitle("sub " + std::to_string(k));
            h.Emotion(k % 2 ? "happy" : "sad");
        }
        h.Drain();
        CHECK(h.frames == 2);  // bounded: at most two batches whatever was written
        CHECK((h.alerts_drawn == std::vector<int>{1000}));  // the newest alert
        CHECK(h.display.s == h.reference.s);
        CHECK(h.model.coalesced() >= 999);
        Report(scenario, h);
    }
    {
        const std::string scenario = "dismiss_before_frame";  // 5. reconnect + DismissAlert
        Harness h;
        h.Alert(1);
        h.Dismiss();
        h.Drain();
        CHECK((h.alerts_drawn == std::vector<int>{1}));  // the alert was on screen one frame
        CHECK(h.display.s == h.reference.s);
        CHECK(h.display.s.status == "standby");
        Report(scenario, h);
    }
    {
        const std::string scenario = "alert_then_new_session";  // 6. generation change
        Harness h;
        h.Alert(1);
        h.Close();
        h.NewSession();
        h.Subtitle("new");
        h.Drain();
        CHECK((h.alerts_drawn == std::vector<int>{1}));
        CHECK(h.display.s == h.reference.s);
        CHECK(h.display.s.chat == "new");
        Report(scenario, h);
    }
    {
        const std::string scenario = "notification_vs_status";
        Harness h;
        h.model.ShowNotification("note", 3000);
        h.reference.ShowNotification("note", 3000);
        h.Status("listening");  // hides the notification
        h.Drain();
        CHECK(h.display.s == h.reference.s);
        h.Status("speaking");
        h.model.ShowNotification("later", 3000);
        h.reference.ShowNotification("later", 3000);
        h.Drain();
        CHECK(h.display.s == h.reference.s);
        Report(scenario, h);
    }
    {
        const std::string scenario = "random";  // property test over random interleavings
        std::mt19937 rng(20251120);
        for (int run = 0; run < 2000; ++run) {
            Harness h;
            int next_alert = 0;
            for (int op = 0; op < 40; ++op) {
                switch (rng() % 8) {
                    case 0:
                        h.Alert(++next_alert);
                        break;
                    case 1:
                        h.Subtitle("s" + std::to_string(op));
                        break;
                    case 2:
                        h.Emotion(op % 2 ? "happy" : "sad");
                        break;
                    case 3:
                        h.Dismiss();
                        break;
                    case 4:
                        h.Close();
                        break;
                    case 5:
                        h.NewSession();
                        break;
                    default:
                        h.Frame();
                        break;
                }
            }
            h.Drain();
            CHECK(h.display.s == h.reference.s);  // same final screen as drawing every write
            for (size_t i = 1; i < h.alerts_drawn.size(); ++i)
                CHECK(h.alerts_drawn[i] > h.alerts_drawn[i - 1]);  // never an older alert later
            // The newest alert written is always drawn.
            if (next_alert > 0)
                CHECK(!h.alerts_drawn.empty() && h.alerts_drawn.back() == next_alert);
        }
        std::printf("scenario=random runs=2000\n");
    }
    std::printf("failures=%d\n", failures);
    return failures != 0;
}
