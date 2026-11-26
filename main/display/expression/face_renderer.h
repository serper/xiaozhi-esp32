#pragma once
// FaceRenderer: what ExpressionDriver needs from a renderer of the face. Two implementations:
//   EyesRenderer      expressions-1: nine LVGL objects (rounded rectangles, theme colours).
//   OvalEyesRenderer  expressions-2: true ellipses rasterised into two persistent RGB565 images
//                     on a black scene (CONFIG_SPUC_EXPRESSIONS_OVAL).
// Every call must be made with the display lock held (the LVGL task or a holder of the lock).
#include <lvgl.h>

#include <cstdint>

#include "display/expression/expression_model.h"

namespace expr {

struct EyeColors {
    lv_color_t background;
    lv_color_t pupil;
    lv_color_t palette[7];  // indexed by Palette
    lv_color_t sad;         // used by renderers that tint a sad mood (OvalEyesRenderer)
};

struct RendererStats {
    uint32_t applies = 0;          // Apply() calls
    uint32_t props_set = 0;        // LVGL setter calls made
    uint32_t groups_skipped = 0;   // property groups left alone because nothing changed
    uint32_t pixels_rastered = 0;  // pixels written by our own rasteriser (OvalEyesRenderer)
};

class FaceRenderer {
public:
    virtual ~FaceRenderer() = default;
    // Creates the objects at `index` among the children of `parent`, once. Returns false if LVGL
    // could not allocate; nothing is left half-built in that case.
    virtual bool Create(lv_obj_t* parent, int32_t index, const EyeColors& colors) = 0;
    virtual bool created() const = 0;
    // `mood` is the model's current mood; a renderer may ignore it.
    virtual void Apply(const EyeParams& params, Mood mood) = 0;
    virtual void SetVisible(bool visible) = 0;
    virtual bool visible() const = 0;
    virtual void SetColors(const EyeColors& colors) = 0;
    virtual lv_obj_t* container() const = 0;
    virtual const RendererStats& stats() const = 0;
    virtual uint32_t object_count() const = 0;
};

}  // namespace expr
