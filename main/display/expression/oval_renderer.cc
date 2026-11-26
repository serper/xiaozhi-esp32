#include "display/expression/oval_renderer.h"

namespace expr {

namespace {

constexpr int kScreen = 240;
constexpr int kSub = 4;  // vertical sub-rows per pixel row

uint32_t ISqrt(uint32_t v) {
    uint32_t r = 0, bit = 1u << 30;
    while (bit > v)
        bit >>= 2;
    while (bit != 0) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

// Horizontal span [l, r) of an ellipse (centre cx, semi-axes ax, by; all 1/256 px) at height y.
// Returns false if the row misses it.
bool Span(int32_t cx, int32_t cy, int32_t ax, int32_t by, int32_t y, int32_t* l, int32_t* r) {
    const int32_t dy = y - cy;
    if (by <= 0 || ax <= 0 || dy <= -by || dy >= by)
        return false;
    const uint32_t s = ISqrt(static_cast<uint32_t>(by) * static_cast<uint32_t>(by) -
                             static_cast<uint32_t>(dy * dy));
    const int32_t half = static_cast<int32_t>((static_cast<int64_t>(ax) * s) / by);
    *l = cx - half;
    *r = cx + half;
    return true;
}

// Overlap of pixel column x ([x, x + 1) px) with span [l, r), in 1/256.
inline int32_t Overlap(int32_t x, int32_t l, int32_t r) {
    const int32_t x0 = x << 8, x1 = x0 + 256;
    const int32_t a = l > x0 ? l : x0;
    const int32_t b = r < x1 ? r : x1;
    return b > a ? b - a : 0;
}

}  // namespace

void BuildCoverageLut(lv_color_t c, uint16_t lut[256]) {
    for (int a = 0; a < 256; ++a) {
        const uint32_t r = (static_cast<uint32_t>(c.red) * a + 127) / 255;
        const uint32_t g = (static_cast<uint32_t>(c.green) * a + 127) / 255;
        const uint32_t b = (static_cast<uint32_t>(c.blue) * a + 127) / 255;
        lut[a] = static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    }
}

uint32_t RasterizeOvalEye(const EyeLayout& l, const uint16_t lut[256], uint16_t* out,
                          int stride_px) {
    const int32_t w = l.body_w, h = l.body_h;
    if (w <= 0 || h <= 0)
        return 0;
    // Eye ellipse fills the body box.
    const int32_t ecx = w * 128, ecy = h * 128, eax = w * 128, eby = h * 128;
    // Pupil disc.
    const int32_t pr = l.pupil_d * 128;
    const int32_t pcx = l.pupil_x * 256 + pr, pcy = l.pupil_y * 256 + pr;
    const bool pupil = l.pupil_visible && pr > 0;
    for (int32_t y = 0; y < h; ++y) {
        uint16_t* row = out + y * stride_px;
        int32_t el[kSub], er[kSub], pl[kSub], pp[kSub];
        bool eh[kSub], ph[kSub];
        int32_t lo = w, hi = 0;  // pixel range touched by the eye in this row
        bool any = false;
        for (int k = 0; k < kSub; ++k) {
            const int32_t sy = y * 256 + (2 * k + 1) * 256 / (2 * kSub);
            eh[k] = Span(ecx, ecy, eax, eby, sy, &el[k], &er[k]);
            ph[k] = pupil && Span(pcx, pcy, pr, pr, sy, &pl[k], &pp[k]);
            if (eh[k]) {
                any = true;
                const int32_t a = el[k] >> 8, b = (er[k] + 255) >> 8;
                if (a < lo)
                    lo = a;
                if (b > hi)
                    hi = b;
            }
        }
        // Lids: fraction of the row left open (1/256).
        int32_t open_bottom = 256;
        if (l.lid_bottom_visible)
            open_bottom = y < l.lb_y ? 256 : 0;
        // Top lid: the edge runs from lt_left (x = 0) to lt_right (x = w). Rows entirely above
        // it are closed, rows entirely below it are open; only the rows it crosses are per pixel.
        bool lid_row = false;
        if (l.lid_top_visible) {
            const int32_t e_min = (l.lt_left < l.lt_right ? l.lt_left : l.lt_right) * 256;
            const int32_t e_max = (l.lt_left < l.lt_right ? l.lt_right : l.lt_left) * 256;
            if ((y + 1) * 256 <= e_min)
                open_bottom = 0;  // fully under the lid
            else if (y * 256 < e_max)
                lid_row = true;
        }
        if (!any || open_bottom == 0) {
            for (int32_t x = 0; x < w; ++x)
                row[x] = lut[0];
            continue;
        }
        if (lo < 0)
            lo = 0;
        if (hi > w)
            hi = w;
        for (int32_t x = 0; x < lo; ++x)
            row[x] = lut[0];
        for (int32_t x = hi; x < w; ++x)
            row[x] = lut[0];
        // Pixels fully inside the eye in all sub-rows, and away from the pupil, are solid.
        int32_t in_l = 0, in_r = w;
        for (int k = 0; k < kSub; ++k) {
            if (!eh[k]) {
                in_l = w;
                in_r = 0;
                break;
            }
            const int32_t a = (el[k] + 255) >> 8, b = er[k] >> 8;
            if (a > in_l)
                in_l = a;
            if (b < in_r)
                in_r = b;
        }
        int32_t p_l = w, p_r = 0;  // pixels the pupil touches in this row
        for (int k = 0; k < kSub; ++k) {
            if (!ph[k])
                continue;
            const int32_t a = pl[k] >> 8, b = (pp[k] + 255) >> 8;
            if (a < p_l)
                p_l = a;
            if (b > p_r)
                p_r = b;
        }
        for (int32_t x = lo; x < hi; ++x) {
            if (!lid_row && x >= in_l && x < in_r && (x < p_l || x >= p_r)) {
                row[x] = lut[255];
                continue;
            }
            int32_t eye = 0, pup = 0;
            for (int k = 0; k < kSub; ++k) {
                if (eh[k])
                    eye += Overlap(x, el[k], er[k]);
                if (ph[k])
                    pup += Overlap(x, pl[k], pp[k]);
            }
            // eye, pup: 0..256*kSub. Open fraction = eye minus the part hidden by the pupil.
            int32_t a = eye - (eye * pup) / (256 * kSub);  // 0..1024
            if (lid_row) {
                // Lid edge at the pixel centre, in 1/256 px; the pixel below it is open.
                const int32_t edge =
                    l.lt_left * 256 + ((l.lt_right - l.lt_left) * (2 * x + 1) * 128) / w;
                int32_t open = (y + 1) * 256 - edge;
                open = open < 0 ? 0 : (open > 256 ? 256 : open);
                a = (a * open) >> 8;
            }
            row[x] = lut[(a * 255 + 512) / (256 * kSub)];
        }
    }
    return static_cast<uint32_t>(w * h);
}

OvalEyesRenderer::~OvalEyesRenderer() { Destroy(); }

void OvalEyesRenderer::Destroy() {
    if (container_ != nullptr)
        lv_obj_delete(container_);
    container_ = nullptr;
    for (Eye& e : eyes_) {
        if (e.buf != nullptr)
            lv_draw_buf_destroy(e.buf);
        e = Eye();
    }
}

lv_color_t OvalEyesRenderer::ColourFor(Palette palette, Mood mood) const {
    const bool conversation = palette == Palette::kListening || palette == Palette::kThinking ||
                              palette == Palette::kSpeaking;
    if (mood == Mood::kSad && conversation)
        return colors_.sad;
    const unsigned i = static_cast<unsigned>(palette);
    return colors_.palette[i < 7 ? i : 0];
}

bool OvalEyesRenderer::Create(lv_obj_t* parent, int32_t index, const EyeColors& colors) {
    if (container_ != nullptr || parent == nullptr)
        return false;
    colors_ = colors;
    container_ = lv_obj_create(parent);
    if (container_ == nullptr)
        return false;
    lv_obj_remove_style_all(container_);
    lv_obj_remove_flag(container_,
                       static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_set_pos(container_, 0, 0);
    lv_obj_set_size(container_, kScreen, kScreen);
    lv_obj_set_style_bg_color(container_, lv_color_black(), 0);  // always black, whatever the theme
    lv_obj_set_style_bg_opa(container_, LV_OPA_COVER, 0);
    for (Eye& e : eyes_) {
        e.buf = lv_draw_buf_create(kMaxEyeW, kMaxEyeH, LV_COLOR_FORMAT_RGB565, 0);
        e.image = e.buf != nullptr ? lv_image_create(container_) : nullptr;
        if (e.image == nullptr) {
            Destroy();
            return false;
        }
        lv_memzero(e.buf->data, e.buf->data_size);
        lv_obj_remove_flag(
            e.image, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        e.buf->header.w = 8;
        e.buf->header.h = 8;
        lv_image_set_src(e.image, e.buf);
        lv_obj_set_pos(e.image, 0, 0);
        lv_obj_add_flag(e.image, LV_OBJ_FLAG_HIDDEN);
        e.colour = lv_color_black();
        BuildCoverageLut(e.colour, e.lut);
    }
    lv_obj_move_to_index(container_, index);
    return true;
}

void OvalEyesRenderer::ApplyEye(Eye& e, const EyeLayout& l, lv_color_t colour, bool force) {
    const bool same_colour = lv_color_eq(colour, e.colour);
    if (!force && e.have_applied && same_colour && l == e.applied) {
        ++stats_.groups_skipped;
        return;
    }
    if (!same_colour) {
        BuildCoverageLut(colour, e.lut);
        e.colour = colour;
    }
    const bool resized =
        !e.have_applied || l.body_w != e.applied.body_w || l.body_h != e.applied.body_h;
    stats_.pixels_rastered += RasterizeOvalEye(l, e.lut, reinterpret_cast<uint16_t*>(e.buf->data),
                                               static_cast<int>(e.buf->header.stride / 2));
    if (resized) {
        e.buf->header.w = static_cast<uint32_t>(l.body_w);
        e.buf->header.h = static_cast<uint32_t>(l.body_h);
        lv_image_set_src(e.image, e.buf);  // new size; invalidates the old and the new area
        ++stats_.props_set;
    } else {
        lv_obj_invalidate(e.image);  // same box, new pixels
        ++stats_.props_set;
    }
    if (!e.have_applied || l.body_x != e.applied.body_x || l.body_y != e.applied.body_y) {
        lv_obj_set_pos(e.image, l.body_x, l.body_y);
        ++stats_.props_set;
    }
    if (!e.have_applied) {
        lv_obj_remove_flag(e.image, LV_OBJ_FLAG_HIDDEN);
        ++stats_.props_set;
    }
    e.applied = l;
    e.have_applied = true;
}

void OvalEyesRenderer::Apply(const EyeParams& p, Mood mood) {
    ++stats_.applies;
    if (!created())
        return;
    last_params_ = p;
    last_mood_ = mood;
    have_last_ = true;
    const lv_color_t colour = ColourFor(p.palette, mood);
    ApplyEye(eyes_[0], ComputeEyeLayout(p, true), colour, false);
    ApplyEye(eyes_[1], ComputeEyeLayout(p, false), colour, false);
}

void OvalEyesRenderer::SetVisible(bool visible) {
    if (!created() || visible == this->visible())
        return;
    if (visible)
        lv_obj_remove_flag(container_, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(container_, LV_OBJ_FLAG_HIDDEN);
    ++stats_.props_set;
}

bool OvalEyesRenderer::visible() const {
    return created() && !lv_obj_has_flag(container_, LV_OBJ_FLAG_HIDDEN);
}

void OvalEyesRenderer::SetColors(const EyeColors& colors) {
    colors_ = colors;  // the background stays black: the scene does not follow the theme
    if (!created() || !have_last_)
        return;
    const lv_color_t colour = ColourFor(last_params_.palette, last_mood_);
    ApplyEye(eyes_[0], eyes_[0].applied, colour, false);
    ApplyEye(eyes_[1], eyes_[1].applied, colour, false);
}

}  // namespace expr
