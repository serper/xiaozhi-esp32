#pragma once
// EyesRenderer: draws an expr::EyeParams with nine persistent LVGL objects.
//
// All objects are created once (Create). Apply() only touches LVGL for the properties that
// changed since the last call, so an unchanged face invalidates nothing and a blink only
// invalidates the two eye boxes. No PNG, no canvas, no lv_anim, no layers or opacity (those
// allocate a buffer per frame), and no allocation after Create(): every property that Apply()
// can change is given a value in Create(), so LVGL never has to grow a style later.
//
// Objects: one transparent container and, for each eye, a body (rounded rectangle), a pupil, a
// top lid and a bottom lid (a rectangle). The top lid is a plain object without style that draws
// its own shape in LV_EVENT_DRAW_MAIN: a rectangle down to the higher corner plus one triangle
// for the slant (lv_line could not be used: LVGL's wide skewed lines cut their ends with the
// normal of the line, which removes most of a band that is wider than it is long). The lids use
// the background colour, so the screen behind the eyes has to be a plain colour.
//
// Thread contract: every call must be made with the display lock held (the LVGL task or a
// holder of the display lock), like any other LVGL call.
#include <lvgl.h>

#include <cstdint>

#include "display/expression/expression_model.h"

namespace expr {

struct EyeColors {
    lv_color_t background;
    lv_color_t pupil;
    lv_color_t palette[7];  // indexed by Palette
};

// What one eye looks like in pixels. A pure function of EyeParams, so it can be tested and
// compared without LVGL.
struct EyeLayout {
    int16_t body_x = 0, body_y = 0, body_w = 0, body_h = 0, radius = 0;
    bool pupil_visible = false;
    int16_t pupil_x = 0, pupil_y = 0, pupil_d = 0;  // relative to the body
    bool lid_top_visible = false;
    int16_t lt_left = 0, lt_right = 0;  // lid edge at the left and right side, relative to the body
    bool lid_bottom_visible = false;
    int16_t lb_y = 0, lb_h = 0;  // relative to the body
    Palette palette = Palette::kNormal;

    bool operator==(const EyeLayout& o) const;
    bool operator!=(const EyeLayout& o) const { return !(*this == o); }
};

EyeLayout ComputeEyeLayout(const EyeParams& p, bool left_eye);

struct RendererStats {
    uint32_t applies = 0;         // Apply() calls
    uint32_t props_set = 0;       // LVGL setter calls made
    uint32_t groups_skipped = 0;  // property groups left alone because nothing changed
};

class EyesRenderer {
public:
    static constexpr int kObjectCount = 9;

    // Creates the container at `index` among the children of `parent`. Returns false if LVGL
    // could not allocate an object; nothing is left half-built in that case.
    bool Create(lv_obj_t* parent, int32_t index, const EyeColors& colors);
    bool created() const { return container_ != nullptr; }

    void Apply(const EyeParams& params);
    void SetVisible(bool visible);
    bool visible() const;
    void SetColors(const EyeColors& colors);

    lv_obj_t* container() const { return container_; }
    const RendererStats& stats() const { return stats_; }
    uint32_t object_count() const { return created() ? kObjectCount : 0; }

private:
    struct Eye {
        lv_obj_t* body = nullptr;
        lv_obj_t* pupil = nullptr;
        lv_obj_t* lid_top = nullptr;
        lv_obj_t* lid_bottom = nullptr;
        EyeLayout applied;
        const EyeColors* colors = nullptr;  // read by the lid's draw callback
        lv_color_t body_color;
        bool have_applied = false;
    };

    bool CreateEye(Eye& eye, bool left);
    void ApplyEye(Eye& eye, const EyeLayout& layout);
    void Paint(Eye& eye, const EyeLayout& layout, bool force);
    static void DrawTopLid(lv_event_t* e);

    lv_obj_t* container_ = nullptr;
    Eye eyes_[2];
    EyeColors colors_{};
    RendererStats stats_;
};

}  // namespace expr
