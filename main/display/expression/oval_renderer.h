#pragma once
// OvalEyesRenderer (expressions-2): true elliptical eyes on a black scene.
//
// LVGL 9.5 has no ellipse primitive: a rounded rectangle clamps its radius to min(w, h) / 2, so a
// tall eye always keeps straight vertical sides; arcs are circular; scaling a circle needs a
// transformed layer per frame; a triangle fan leaves anti-aliasing seams; vector graphics
// (ThorVG) are not built. So each eye is rasterised here, with integer arithmetic only, into a
// persistent RGB565 buffer that LVGL draws as a plain opaque image. That works because the scene
// behind the eyes is always pure black: the pixels around the ellipse, the pupil and the lids are
// black, exactly like the background, so the image needs no alpha channel.
//
// Objects: a full-screen black container and one lv_image per eye (3 persistent objects). The two
// draw buffers (max eye size, RGB565) are created once in Create(). An eye is rasterised again and
// its image invalidated only when its layout changes; a still face costs nothing.
//
// Anti-aliasing: horizontal coverage is exact (span overlap in 1/256 px) and the vertical one comes
// from 4 sub-rows per pixel row; the slanted top lid has a 1 px vertical ramp.
#include <lvgl.h>

#include <cstdint>

#include "display/expression/eyes_renderer.h"
#include "display/expression/face_renderer.h"

namespace expr {

// Rasterises one eye (layout from ComputeEyeLayout) into `out` (`stride_px` pixels per row): the
// ellipse that fills the body box, minus the pupil disc and the lids, in `lut[alpha]` (alpha
// 0..255, lut[0] must be black). Returns the number of pixels written (body_w * body_h).
uint32_t RasterizeOvalEye(const EyeLayout& layout, const uint16_t lut[256], uint16_t* out,
                          int stride_px);

// lut[a] = colour scaled by a / 255, in native RGB565.
void BuildCoverageLut(lv_color_t colour, uint16_t lut[256]);

class OvalEyesRenderer : public FaceRenderer {
public:
    static constexpr int kObjectCount = 3;
    static constexpr int kMaxEyeW = 120;  // the model clamps eye_w to 8..120
    static constexpr int kMaxEyeH = 140;  // and eye_h to 4..140

    ~OvalEyesRenderer() override;
    bool Create(lv_obj_t* parent, int32_t index, const EyeColors& colors) override;
    bool created() const override { return container_ != nullptr; }
    void Apply(const EyeParams& params, Mood mood) override;
    void SetVisible(bool visible) override;
    bool visible() const override;
    void SetColors(const EyeColors& colors) override;
    lv_obj_t* container() const override { return container_; }
    const RendererStats& stats() const override { return stats_; }
    uint32_t object_count() const override { return created() ? kObjectCount : 0; }

    // The colour an eye gets: the palette colour, or the sad tint for a sad mood in a conversation.
    lv_color_t ColourFor(Palette palette, Mood mood) const;

private:
    struct Eye {
        lv_obj_t* image = nullptr;
        lv_draw_buf_t* buf = nullptr;
        EyeLayout applied;
        lv_color_t colour;
        bool have_applied = false;
        uint16_t lut[256];
    };

    void ApplyEye(Eye& eye, const EyeLayout& layout, lv_color_t colour, bool force);
    void Destroy();

    lv_obj_t* container_ = nullptr;
    Eye eyes_[2];
    EyeColors colors_{};
    RendererStats stats_;
    EyeParams last_params_;
    Mood last_mood_ = Mood::kNeutral;
    bool have_last_ = false;
};

}  // namespace expr
