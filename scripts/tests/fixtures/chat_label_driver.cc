// Host investigation of the subtitle (chat message) label of the default message style, as
// LcdDisplay::SetupUI builds it (single line, LV_LABEL_LONG_SCROLL_CIRCULAR, fixed-height bottom
// bar), with the real LVGL renderer, the real text font of the board (font_noto_sans_basic_16_4)
// and, optionally, the real face renderers drawing behind it.
//
// Usage: chat_label <base|classic|oval> <scenario> [args]
// Prints "METRIC key value" and "CASE ..." lines; writes PPM crops when CAPTURE_DIR is set.
#include <lvgl.h>
#include <src/misc/lv_text_private.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "display/expression/eyes_renderer.h"
#include "display/expression/oval_renderer.h"
#include "single_line_text.h"

extern "C" const lv_font_t font_noto_sans_basic_16_4;

static uint16_t g_fb[240 * 240];
static uint8_t g_buf[240 * 20 * 2];  // the firmware's partial buffer: 20 lines
static uint64_t g_flush_px = 0;
static void FlushCb(lv_display_t* d, const lv_area_t* a, uint8_t* px) {
    const int w = a->x2 - a->x1 + 1, h = a->y2 - a->y1 + 1;
    const uint16_t* src = reinterpret_cast<const uint16_t*>(px);
    for (int y = 0; y < h; ++y)
        std::memcpy(&g_fb[(a->y1 + y) * 240 + a->x1], &src[y * w], w * 2);
    g_flush_px += static_cast<uint64_t>(w) * h;
    lv_display_flush_ready(d);
}

#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            std::exit(1);                                                              \
        }                                                                              \
    } while (0)

struct Ui {
    lv_display_t* disp = nullptr;
    lv_obj_t* screen = nullptr;
    lv_obj_t* container = nullptr;
    lv_obj_t* bottom_bar = nullptr;
    lv_obj_t* label = nullptr;
    expr::FaceRenderer* face = nullptr;
    expr::ExpressionModel model;
    uint32_t now = 0;
    lv_color_t bg, fg;
};

// The bottom bar and label exactly as LcdDisplay::SetupUI (default style, !MULTILINE).
static void Build(Ui& u, const std::string& mode) {
    u.disp = lv_display_create(240, 240);
    lv_display_set_color_format(u.disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(u.disp, g_buf, nullptr, sizeof(g_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(u.disp, FlushCb);
    lv_timer_pause(lv_display_get_refr_timer(u.disp));
    const bool dark =
        mode == "oval";  // expressions-2 draws light on black; the others: light theme
    u.bg = dark ? lv_color_black() : lv_color_white();
    u.fg = dark ? lv_color_hex(0xF5F5F5) : lv_color_black();
    const lv_font_t* text_font = &font_noto_sans_basic_16_4;
    const int spacing = 2;  // LvglTheme::spacing_
    u.screen = lv_screen_active();
    lv_obj_set_style_text_font(u.screen, text_font, 0);
    lv_obj_set_style_text_color(u.screen, u.fg, 0);
    lv_obj_set_style_bg_color(u.screen, u.bg, 0);
    u.container = lv_obj_create(u.screen);
    lv_obj_set_size(u.container, 240, 240);
    lv_obj_set_style_radius(u.container, 0, 0);
    lv_obj_set_style_pad_all(u.container, 0, 0);
    lv_obj_set_style_border_width(u.container, 0, 0);
    lv_obj_set_style_bg_color(u.container, u.bg, 0);

    u.bottom_bar = lv_obj_create(u.screen);
    lv_obj_set_size(u.bottom_bar, 240, text_font->line_height + spacing * 8);
    lv_obj_set_style_radius(u.bottom_bar, 0, 0);
    lv_obj_set_style_bg_color(u.bottom_bar, u.bg, 0);
    lv_obj_set_style_text_color(u.bottom_bar, u.fg, 0);
    lv_obj_set_style_pad_all(u.bottom_bar, 0, 0);
    lv_obj_set_style_pad_left(u.bottom_bar, spacing * 4, 0);
    lv_obj_set_style_pad_right(u.bottom_bar, spacing * 4, 0);
    lv_obj_set_style_border_width(u.bottom_bar, 0, 0);
    lv_obj_set_scrollbar_mode(u.bottom_bar, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(u.bottom_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    u.label = lv_label_create(u.bottom_bar);
    lv_label_set_text(u.label, "");
    lv_obj_set_width(u.label, 240 - spacing * 8);
    lv_label_set_long_mode(u.label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(u.label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(u.label, u.fg, 0);
    lv_obj_align(u.label, LV_ALIGN_CENTER, 0, 0);
    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(u.label, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(u.label, lv_anim_speed_clamped(60, 300, 60000), LV_PART_MAIN);
    lv_obj_add_flag(u.bottom_bar, LV_OBJ_FLAG_HIDDEN);

    if (mode == "classic" || mode == "oval") {
        expr::EyeColors c{};
        c.background = u.bg;
        c.pupil = u.bg;
        for (auto& p : c.palette)
            p = dark ? lv_color_hex(0x00E676) : lv_color_black();
        c.sad = c.palette[0];
        if (mode == "oval")
            u.face = new expr::OvalEyesRenderer();
        else
            u.face = new expr::EyesRenderer();
        CHECK(u.face->Create(u.screen, 1, c));  // behind the bars, as ExpressionDisplay does
        u.model.OnDeviceState(kDeviceStateSpeaking, 0);  // speaking: the face moves every frame
        u.model.Step(0);
        u.face->Apply(u.model.params(), expr::Mood::kNeutral);
    }
}

// LcdDisplay::SetChatMessage (default style).
static void SetChatMessage(Ui& u, const char* content) {
    lv_anim_delete(u.label, nullptr);
    lv_label_set_text(u.label, content);
    if (content == nullptr || content[0] == '\0')
        lv_obj_add_flag(u.bottom_bar, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_remove_flag(u.bottom_bar, LV_OBJ_FLAG_HIDDEN);
}

static void Frames(Ui& u, uint32_t ms, uint32_t step = 50) {
    for (uint32_t t = 0; t < ms; t += step) {
        lv_tick_inc(step);
        u.now += step;
        if (u.face) {
            u.model.Step(u.now);
            u.face->Apply(u.model.params(), expr::Mood::kNeutral);
        }
        lv_timer_handler();
        lv_refr_now(u.disp);
    }
}

static void WriteCrop(const char* name, int y0, int y1) {
    const char* dir = std::getenv("CAPTURE_DIR");
    if (!dir)
        return;
    FILE* f = std::fopen((std::string(dir) + "/" + name + ".ppm").c_str(), "wb");
    CHECK(f);
    std::fprintf(f, "P6\n240 %d\n255\n", y1 - y0);
    for (int y = y0; y < y1; ++y)
        for (int x = 0; x < 240; ++x) {
            const uint16_t p = g_fb[y * 240 + x];
            const uint8_t rgb[3] = {uint8_t(((p >> 11) & 31) * 255 / 31),
                                    uint8_t(((p >> 5) & 63) * 255 / 63),
                                    uint8_t((p & 31) * 255 / 31)};
            std::fwrite(rgb, 1, 3, f);
        }
    std::fclose(f);
}

// Decode UTF-8; count code points, invalid sequences and code points the font has no glyph for.
struct TextInfo {
    uint32_t bytes = 0, cps = 0, invalid = 0, missing = 0, newlines = 0;
    std::string missing_list;
};
static TextInfo Inspect(const std::string& s) {
    TextInfo t;
    t.bytes = s.size();
    for (size_t i = 0; i < s.size();) {
        uint32_t i32 = static_cast<uint32_t>(i);
        const uint32_t cp = lv_text_encoded_next(s.c_str(), &i32);
        if (i32 == i) {
            ++t.invalid;
            ++i;
            continue;
        }
        i = i32;
        ++t.cps;
        if (cp == '\n') {
            ++t.newlines;
            continue;
        }
        if (cp == '\r' || cp == '\t')
            continue;
        lv_font_glyph_dsc_t g;
        if (!lv_font_get_glyph_dsc(&font_noto_sans_basic_16_4, &g, cp, 0) ||
            g.resolved_font != &font_noto_sans_basic_16_4) {
            ++t.missing;
            char buf[16];
            std::snprintf(buf, sizeof(buf), "U+%04X ", cp);
            if (t.missing_list.size() < 120)
                t.missing_list += buf;
        }
    }
    return t;
}

// Geometry of the label against the bar, and what is on screen.
struct Shown {
    int32_t bar_h, label_h, label_y, line_h, lines, first_line_visible_pct;
    uint32_t ink_px;  // pixels differing from the bar background
    int ink_rows;
};
static Shown Measure(Ui& u) {
    lv_obj_update_layout(u.screen);
    Shown s{};
    s.bar_h = lv_obj_get_content_height(u.bottom_bar);
    s.label_h = lv_obj_get_height(u.label);
    s.label_y = lv_obj_get_y(u.label);
    s.line_h = lv_font_get_line_height(&font_noto_sans_basic_16_4);
    s.lines = (s.label_h + 1) / s.line_h;
    const int32_t a = s.label_y > 0 ? s.label_y : 0,
                  b = s.label_y + s.line_h < s.bar_h ? s.label_y + s.line_h : s.bar_h;
    s.first_line_visible_pct = b > a ? (100 * (b - a)) / s.line_h : 0;
    lv_area_t bar;
    lv_obj_get_coords(u.bottom_bar, &bar);
    const uint16_t bg = lv_color_to_u16(u.bg);
    for (int y = bar.y1; y <= bar.y2; ++y) {
        bool row = false;
        for (int x = 0; x < 240; ++x)
            if (g_fb[y * 240 + x] != bg) {
                ++s.ink_px;
                row = true;
            }
        s.ink_rows += row;
    }
    return s;
}

static std::string Repeat(const std::string& unit, size_t n) {
    std::string s;
    while (s.size() < n)
        s += unit;
    s.resize(n);
    // never cut a UTF-8 sequence
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80)
        s.pop_back();
    if (!s.empty() && static_cast<unsigned char>(s.back()) >= 0xC0)
        s.pop_back();
    return s;
}

static std::string Normalised(const std::string& s) {  // candidate fix, for comparison only
    std::string o;
    bool space = false;
    for (char c : s) {
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            space = true;
            continue;
        }
        if (space && !o.empty())
            o += ' ';
        space = false;
        o += c;
    }
    return o;
}

static Shown RunCase(Ui& u, const std::string& name, const std::string& text, bool capture) {
    const TextInfo ti = Inspect(text);
    lv_mem_monitor_t m0{}, m1{};
    lv_mem_monitor(&m0);
    std::vector<char> src(text.begin(), text.end());
    src.push_back('\0');
    SetChatMessage(u, src.data());
    // The label owns a copy: destroying the caller's buffer changes nothing on screen.
    CHECK(lv_label_get_text(u.label) != src.data());
    std::memset(src.data(), 'X', src.size() - 1);
    lv_obj_invalidate(u.screen);
    Frames(u, 100);
    const Shown at0 = Measure(u);
    if (capture)
        WriteCrop((name + "-t0").c_str(), 240 - at0.bar_h - 8, 240);
    Frames(u, 2500);  // the scroll animation starts after 1 s
    const Shown at2 = Measure(u);
    if (capture)
        WriteCrop((name + "-t2500").c_str(), 240 - at2.bar_h - 8, 240);
    lv_mem_monitor(&m1);
    const lv_anim_t* an = lv_anim_get(u.label, nullptr);
    const int32_t dist = an ? std::abs(an->end_value - an->start_value) : 0;
    const uint32_t dur =
        an ? lv_anim_resolve_speed(an->duration, an->start_value, an->end_value) : 0;
    std::printf(
        "CASE %-28s bytes=%u cps=%u invalid=%u missing_glyphs=%u newlines=%u | bar_h=%d label_h=%d "
        "lines=%d "
        "label_y=%d first_line_visible=%d%% | ink_px=%u ink_rows=%d (t=2.6 s: %u) | scroll=%s "
        "%dpx/%ums | "
        "label_heap=+%d B %s\n",
        name.c_str(), ti.bytes, ti.cps, ti.invalid, ti.missing, ti.newlines, at0.bar_h, at0.label_h,
        at0.lines, at0.label_y, at0.first_line_visible_pct, at0.ink_px, at0.ink_rows, at2.ink_px,
        an ? (an->exec_cb ? "yes" : "?") : "no", dist, dur, int(m0.free_size) - int(m1.free_size),
        ti.missing_list.c_str());
    std::printf(
        "METRIC %s.first_line_visible_pct %d\nMETRIC %s.label_lines %d\nMETRIC %s.missing_glyphs "
        "%u\n",
        name.c_str(), at0.first_line_visible_pct, name.c_str(), at0.lines, name.c_str(),
        ti.missing);
    return at0;
}

int main(int argc, char** argv) {
    CHECK(argc >= 3);
    lv_init();
    Ui u;
    const std::string mode = argv[1], scenario = argv[2];
    Build(u, mode);
    Frames(u, 200);
    if (scenario == "matrix") {
        const std::string ascii = "The quick brown fox jumps over the lazy dog 0123456789. ";
        const std::string accents = "Mañana: ¿qué tiempo hará en Lérida? Ahí, según él, llueve. ";
        const std::string unicode = "Привет мир — Ελληνικά — 中文测试 — ★☆→ — ";
        const std::string emoji = "Hola 😀👍🏽🎉 adiós 🚀 ";
        const std::string incident =
            "el paquistaní Muhammad Zeeshan Ali.\n\nUn jurado federal de EE.UU. declaró a Huawei "
            "culpable de "
            "fraude, robo de secretos comerciales y evasión de sanciones a Irán.";
        struct C {
            std::string name, text;
        } cases[] = {
            {"ascii-100", Repeat(ascii, 100)},
            {"ascii-500", Repeat(ascii, 500)},
            {"ascii-1000", Repeat(ascii, 1000)},
            {"ascii-2000", Repeat(ascii, 2000)},
            {"ascii-100-nl", Repeat(ascii.substr(0, 40) + "\n", 100)},
            {"ascii-500-nl", Repeat(ascii.substr(0, 40) + "\n", 500)},
            {"ascii-1000-nl", Repeat(ascii.substr(0, 40) + "\n", 1000)},
            {"ascii-2000-nl", Repeat(ascii.substr(0, 40) + "\n", 2000)},
            {"accents-500", Repeat(accents, 500)},
            {"unicode-200", Repeat(unicode, 200)},
            {"emoji-100", Repeat(emoji, 100)},
            {"one-newline", "Primera frase.\nSegunda frase."},
            {"double-newline", "Primera frase.\n\nSegunda frase."},
            {"incident", incident},
            {"incident-normalised", Normalised(incident)},
        };
        for (const C& c : cases) {
            const Shown sh = RunCase(u, c.name, c.text,
                                     c.name.rfind("incident", 0) == 0 ||
                                         c.name == "double-newline" || c.name == "ascii-2000" ||
                                         c.name == "unicode-200" || c.name == "emoji-100");
            // What LcdDisplay does with the raw text: one line unless it has line breaks.
            const bool breaks = c.text.find('\n') != std::string::npos;
            CHECK(breaks ? (sh.lines >= 2 && sh.first_line_visible_pct < 100)
                         : (sh.lines == 1 && sh.first_line_visible_pct == 100));
        }
    } else if (scenario == "fragments") {
        // Are the dots on the bar pieces of the real letters? Render the incident text clipped (as
        // on the device) and unclipped (same label, tall bar), and compare pixel by pixel.
        const char* text =
            "el paquistan\xC3\xAD Muhammad Zeeshan Ali.\n\nUn jurado federal de EE.UU. "
            "declar\xC3\xB3 a Huawei culpable de fraude, robo de secretos comerciales y "
            "evasi\xC3\xB3n "
            "de sanciones a Ir\xC3\xA1n.";
        lv_obj_set_style_anim_duration(u.label, 0, LV_PART_MAIN);
        lv_label_set_long_mode(u.label,
                               LV_LABEL_LONG_CLIP);  // freeze the scroll: compare a still frame
        SetChatMessage(u, text);
        lv_obj_invalidate(u.screen);
        Frames(u, 100);
        lv_obj_update_layout(u.screen);
        lv_area_t bar, lab;
        lv_obj_get_coords(u.bottom_bar, &bar);
        lv_obj_get_coords(u.label, &lab);
        std::vector<uint16_t> clipped(g_fb, g_fb + 240 * 240);
        const int32_t bar_y1 = bar.y1, bar_y2 = bar.y2, lab_y1 = lab.y1;
        // Unclipped: the same label in a bar tall enough for its three lines, same x and same
        // lines.
        const int32_t extra = lv_obj_get_height(u.label) - lv_obj_get_content_height(u.bottom_bar);
        lv_obj_set_height(u.bottom_bar, lv_obj_get_height(u.bottom_bar) + extra + 4);
        lv_obj_invalidate(u.screen);
        Frames(u, 100);
        lv_obj_update_layout(u.screen);
        lv_area_t lab2;
        lv_obj_get_coords(u.label, &lab2);
        const uint16_t bg = lv_color_to_u16(u.bg);
        uint32_t ink = 0, match = 0;
        for (int32_t y = bar_y1; y <= bar_y2; ++y) {
            const int32_t ly = y - lab_y1;  // row inside the label
            if (ly < 0 || ly >= lv_area_get_height(&lab2))
                continue;
            for (int x = 0; x < 240; ++x) {
                const uint16_t a = clipped[y * 240 + x];
                if (a == bg)
                    continue;
                ++ink;
                match += g_fb[(lab2.y1 + ly) * 240 + x] == a;
            }
        }
        std::printf("METRIC fragments.ink_px %u\nMETRIC fragments.matching_full_text_px %u\n", ink,
                    match);
        CHECK(ink > 0 && match == ink);
    } else if (scenario == "normalized") {
        // The production normalisation (single_line_text.h) in front of the real label: every text
        // ends up on one fully visible line; a text without breaks is passed through untouched and
        // draws exactly as before.
        struct C {
            const char* name;
            std::string text;
        } cases[] = {
            {"lf", "Primera frase.\nSegunda frase."},
            {"crlf", "Primera frase.\r\nSegunda frase."},
            {"cr", "Primera frase.\rSegunda frase."},
            {"tab", "Columna\tvalor\tunidad"},
            {"empty-paragraphs", "\n\nUno.\n\n\n\nDos.\n\n"},
            {"utf8", "Mañana en Lérida:\n\n¿lloverá? Según él, sí.\r\nПривет — 中文 😀"},
            {"incident",
             "el paquistan\xC3\xAD Muhammad Zeeshan Ali.\n\nUn jurado federal de EE.UU. "
             "declar\xC3\xB3 a Huawei "
             "culpable de fraude, robo de secretos comerciales y evasi\xC3\xB3n de sanciones a "
             "Ir\xC3\xA1n."},
            {"long-2000-lf",
             Repeat("Linea de prueba con acentos: camion, avion, cancion.\n", 2000)},
        };
        std::string scratch;
        for (const C& c : cases) {
            const std::string before = c.text;
            const char* shown = spuc::ToSingleLine(c.text.c_str(), scratch);
            CHECK(c.text == before);  // the input is not modified
            CHECK(std::strpbrk(shown, "\r\n\t") == nullptr);
            const std::string name = std::string("norm-") + c.name;
            const Shown sh = RunCase(
                u, name, shown, std::string(c.name) == "incident" || std::string(c.name) == "utf8");
            CHECK(sh.lines == 1 && sh.first_line_visible_pct == 100);
            // Same visible characters, in the same order, apart from the breaks.
            std::string a, b;
            for (char ch : before)
                if (ch != ' ' && !spuc::IsLineBreakOrTab(ch))
                    a += ch;
            for (const char* p = shown; *p; ++p)
                if (*p != ' ')
                    b += *p;
            CHECK(a == b);
        }
        // Text without breaks: same pointer, same pixels as the raw path.
        const std::string plain =
            "Son las tres y diez. Mañana, ¿lloverá en Lérida? Según el pronóstico, no.";
        CHECK(spuc::ToSingleLine(plain.c_str(), scratch) == plain.c_str());
        SetChatMessage(u, plain.c_str());
        lv_obj_invalidate(u.screen);
        Frames(u, 100);
        std::vector<uint16_t> raw(g_fb, g_fb + 240 * 240);
        SetChatMessage(u, "");
        Frames(u, 100);
        SetChatMessage(u, spuc::ToSingleLine(plain.c_str(), scratch));
        lv_obj_invalidate(u.screen);
        Frames(u, 100);
        lv_area_t bar;
        lv_obj_get_coords(u.bottom_bar, &bar);
        bool same = true;
        for (int y = bar.y1; y <= bar.y2; ++y)
            for (int x = 0; x < 240; ++x)
                same = same && raw[y * 240 + x] == g_fb[y * 240 + x];
        CHECK(same);
        std::printf("METRIC normalized.plain_text_identical_pixels 1\n");
    } else if (scenario == "logtexts") {
        CHECK(argc == 4);
        FILE* f = std::fopen(argv[3], "rb");
        CHECK(f);
        std::string all;
        char b[4096];
        size_t n;
        while ((n = std::fread(b, 1, sizeof b, f)) > 0)
            all.append(b, n);
        std::fclose(f);
        size_t start = 0, idx = 0, multi = 0, missing = 0, invalid = 0, clipped = 0;
        while (start < all.size()) {
            const size_t end = all.find('\0', start);
            const std::string t = all.substr(start, end - start);
            start = end + 1;
            const TextInfo ti = Inspect(t);
            SetChatMessage(u, t.c_str());
            Frames(u, 50);
            const Shown s = Measure(u);
            missing += ti.missing > 0;
            invalid += ti.invalid > 0;
            multi += ti.newlines > 0;
            if (s.first_line_visible_pct < 100) {
                ++clipped;
                std::printf("CLIPPED #%zu bytes=%u newlines=%u lines=%d first_line_visible=%d%%\n",
                            idx, ti.bytes, ti.newlines, s.lines, s.first_line_visible_pct);
            }
            ++idx;
        }
        std::printf(
            "METRIC log.texts %zu\nMETRIC log.with_newlines %zu\nMETRIC log.with_missing_glyphs "
            "%zu\n"
            "METRIC log.invalid_utf8 %zu\nMETRIC log.clipped %zu\n",
            idx, multi, missing, invalid, clipped);
    } else {
        std::fprintf(stderr, "unknown scenario\n");
        return 2;
    }
    std::printf("scenario %s ok\n", scenario.c_str());
    return 0;
}
