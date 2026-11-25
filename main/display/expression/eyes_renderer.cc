#include "display/expression/eyes_renderer.h"

namespace expr {

namespace {

constexpr int kScreen = 240;

int32_t Clamp32(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : (v > hi ? hi : v); }

lv_color_t PaletteColor(const EyeColors& c, Palette p) {
    const unsigned index = static_cast<unsigned>(p);
    return c.palette[index < 7 ? index : 0];
}

void MakePassive(lv_obj_t* obj) {
    lv_obj_remove_flag(
        obj, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE |
                                        LV_OBJ_FLAG_SCROLL_ELASTIC | LV_OBJ_FLAG_SNAPPABLE));
}

}  // namespace

bool EyeLayout::operator==(const EyeLayout& o) const {
    return body_x == o.body_x && body_y == o.body_y && body_w == o.body_w && body_h == o.body_h &&
           radius == o.radius && pupil_visible == o.pupil_visible && pupil_x == o.pupil_x &&
           pupil_y == o.pupil_y && pupil_d == o.pupil_d && lid_top_visible == o.lid_top_visible &&
           lt_left == o.lt_left && lt_right == o.lt_right &&
           lid_bottom_visible == o.lid_bottom_visible && lb_y == o.lb_y && lb_h == o.lb_h &&
           palette == o.palette;
}

EyeLayout ComputeEyeLayout(const EyeParams& p, bool left_eye) {
    EyeLayout l;
    const int32_t half = p.spacing / 2;
    const int32_t centre_x = left_eye ? kScreen / 2 - half : kScreen / 2 + half;
    const int32_t w = p.eye_w, h = p.eye_h;
    l.body_w = static_cast<int16_t>(w);
    l.body_h = static_cast<int16_t>(h);
    l.body_x = static_cast<int16_t>(centre_x - w / 2);
    l.body_y = static_cast<int16_t>(p.center_y - h / 2);
    l.radius = p.radius;
    l.palette = p.palette;

    l.pupil_d = static_cast<int16_t>(2 * p.pupil_r);
    l.pupil_visible = p.pupil_r >= 2;
    l.pupil_x = static_cast<int16_t>(w / 2 - p.pupil_r + p.pupil_dx);
    l.pupil_y = static_cast<int16_t>(h / 2 - p.pupil_r + p.pupil_dy);

    const int32_t lb = h * p.lid_bottom / 255;
    l.lid_bottom_visible = lb > 0;
    l.lb_h = static_cast<int16_t>(lb);
    l.lb_y = static_cast<int16_t>(h - lb);

    // Top lid: the edge of the covered part, a straight line that may be slanted. A positive tilt
    // lowers the inner corner (the one towards the nose); a negative one lowers the outer corner.
    const int32_t cover = h * p.lid_top / 255;
    const int32_t drop = w * p.tilt / 64;  // total height difference across the eye
    int32_t e_left = left_eye ? cover - drop / 2 : cover + drop / 2;
    int32_t e_right = left_eye ? cover + drop / 2 : cover - drop / 2;
    e_left = Clamp32(e_left, 0, h);
    e_right = Clamp32(e_right, 0, h);
    l.lid_top_visible = e_left > 0 || e_right > 0;
    if (l.lid_top_visible) {
        l.lt_left = static_cast<int16_t>(e_left);
        l.lt_right = static_cast<int16_t>(e_right);
    }
    return l;
}

bool EyesRenderer::CreateEye(Eye& e, bool left) {
    (void)left;
    e.body = lv_obj_create(container_);
    if (e.body == nullptr)
        return false;
    lv_obj_remove_style_all(e.body);
    MakePassive(e.body);
    lv_obj_set_style_bg_opa(e.body, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(e.body, colors_.palette[0], 0);
    lv_obj_set_style_radius(e.body, 0, 0);
    lv_obj_set_pos(e.body, 0, 0);
    lv_obj_set_size(e.body, 8, 8);

    e.pupil = lv_obj_create(e.body);
    if (e.pupil == nullptr)
        return false;
    lv_obj_remove_style_all(e.pupil);
    MakePassive(e.pupil);
    lv_obj_set_style_bg_opa(e.pupil, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(e.pupil, colors_.pupil, 0);
    lv_obj_set_style_radius(e.pupil, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_pos(e.pupil, 0, 0);
    lv_obj_set_size(e.pupil, 2, 2);

    e.lid_top = lv_obj_create(e.body);
    if (e.lid_top == nullptr)
        return false;
    lv_obj_remove_style_all(e.lid_top);
    MakePassive(e.lid_top);
    lv_obj_set_pos(e.lid_top, 0, 0);
    lv_obj_set_size(e.lid_top, 8, 8);
    e.colors = &colors_;
    lv_obj_add_event_cb(e.lid_top, DrawTopLid, LV_EVENT_DRAW_MAIN, &e);

    e.lid_bottom = lv_obj_create(e.body);
    if (e.lid_bottom == nullptr)
        return false;
    lv_obj_remove_style_all(e.lid_bottom);
    MakePassive(e.lid_bottom);
    lv_obj_set_style_bg_opa(e.lid_bottom, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(e.lid_bottom, colors_.background, 0);
    lv_obj_set_style_radius(e.lid_bottom, 0, 0);
    lv_obj_set_pos(e.lid_bottom, 0, 0);
    lv_obj_set_size(e.lid_bottom, 8, 8);

    lv_obj_add_flag(e.pupil, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(e.lid_top, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(e.lid_bottom, LV_OBJ_FLAG_HIDDEN);
    e.body_color = colors_.palette[0];
    e.have_applied = false;
    return true;
}

bool EyesRenderer::Create(lv_obj_t* parent, int32_t index, const EyeColors& colors) {
    if (container_ != nullptr || parent == nullptr)
        return false;
    colors_ = colors;
    container_ = lv_obj_create(parent);
    if (container_ == nullptr)
        return false;
    lv_obj_remove_style_all(container_);
    MakePassive(container_);
    lv_obj_set_pos(container_, 0, 0);
    lv_obj_set_size(container_, kScreen, kScreen);
    if (!CreateEye(eyes_[0], true) || !CreateEye(eyes_[1], false)) {
        lv_obj_delete(container_);  // deletes the children as well
        container_ = nullptr;
        eyes_[0] = Eye();
        eyes_[1] = Eye();
        return false;
    }
    lv_obj_move_to_index(container_, index);
    return true;
}

void EyesRenderer::Paint(Eye& e, const EyeLayout& l, bool force) {
    const EyeLayout& a = e.applied;
    auto changed = [force](auto now, auto before) { return force || now != before; };

    // Body: geometry and colour.
    if (changed(l.body_x, a.body_x) || changed(l.body_y, a.body_y)) {
        lv_obj_set_pos(e.body, l.body_x, l.body_y);
        ++stats_.props_set;
    } else {
        ++stats_.groups_skipped;
    }
    if (changed(l.body_w, a.body_w) || changed(l.body_h, a.body_h)) {
        lv_obj_set_size(e.body, l.body_w, l.body_h);
        ++stats_.props_set;
    } else {
        ++stats_.groups_skipped;
    }
    if (changed(l.radius, a.radius)) {
        lv_obj_set_style_radius(e.body, l.radius, 0);
        ++stats_.props_set;
    }
    const lv_color_t colour = PaletteColor(colors_, l.palette);
    if (force || !lv_color_eq(colour, e.body_color)) {
        lv_obj_set_style_bg_color(e.body, colour, 0);
        e.body_color = colour;
        ++stats_.props_set;
    }

    // Pupil.
    if (changed(l.pupil_x, a.pupil_x) || changed(l.pupil_y, a.pupil_y)) {
        lv_obj_set_pos(e.pupil, l.pupil_x, l.pupil_y);
        ++stats_.props_set;
    } else {
        ++stats_.groups_skipped;
    }
    if (changed(l.pupil_d, a.pupil_d)) {
        lv_obj_set_size(e.pupil, l.pupil_d, l.pupil_d);
        ++stats_.props_set;
    }
    if (changed(l.pupil_visible, a.pupil_visible)) {
        if (l.pupil_visible)
            lv_obj_remove_flag(e.pupil, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(e.pupil, LV_OBJ_FLAG_HIDDEN);
        ++stats_.props_set;
    }

    // Top lid: the object spans the eye and draws its shape from `applied` (see DrawTopLid), so a
    // new shape only needs a redraw of that object.
    if (changed(l.body_w, a.body_w) || changed(l.body_h, a.body_h)) {
        lv_obj_set_size(e.lid_top, l.body_w, l.body_h);
        ++stats_.props_set;
    }
    if (!force && (l.lt_left != a.lt_left || l.lt_right != a.lt_right) && l.lid_top_visible) {
        lv_obj_invalidate(e.lid_top);
        ++stats_.props_set;
    } else {
        ++stats_.groups_skipped;
    }
    if (changed(l.lid_top_visible, a.lid_top_visible)) {
        if (l.lid_top_visible)
            lv_obj_remove_flag(e.lid_top, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(e.lid_top, LV_OBJ_FLAG_HIDDEN);
        ++stats_.props_set;
    }

    // Bottom lid.
    if (changed(l.lb_y, a.lb_y) || changed(l.body_w, a.body_w)) {
        lv_obj_set_pos(e.lid_bottom, 0, l.lb_y);
        ++stats_.props_set;
    }
    if (changed(l.lb_h, a.lb_h) || changed(l.body_w, a.body_w)) {
        lv_obj_set_size(e.lid_bottom, l.body_w, l.lb_h > 0 ? l.lb_h : 1);
        ++stats_.props_set;
    } else {
        ++stats_.groups_skipped;
    }
    if (changed(l.lid_bottom_visible, a.lid_bottom_visible)) {
        if (l.lid_bottom_visible)
            lv_obj_remove_flag(e.lid_bottom, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(e.lid_bottom, LV_OBJ_FLAG_HIDDEN);
        ++stats_.props_set;
    }
}

// LV_EVENT_DRAW_MAIN of a top lid, during LVGL's render (LVGL task, lock held). Draws the part
// of the eye covered by the lid: a rectangle down to the higher of the two corners and one
// triangle between that level and the slanted edge. The parent body clips the result.
void EyesRenderer::DrawTopLid(lv_event_t* ev) {
    const Eye* e = static_cast<const Eye*>(lv_event_get_user_data(ev));
    if (e == nullptr || !e->have_applied || !e->applied.lid_top_visible)
        return;
    lv_layer_t* layer = lv_event_get_layer(ev);
    lv_area_t box;
    lv_obj_get_coords(e->lid_top, &box);
    const int32_t x0 = box.x1, y0 = box.y1, w = lv_area_get_width(&box);
    const int32_t left = e->applied.lt_left, right = e->applied.lt_right;
    const int32_t high = left < right ? left : right;  // the corner closest to the top
    const lv_color_t colour = e->colors->background;
    if (high > 0) {
        lv_draw_rect_dsc_t rect;
        lv_draw_rect_dsc_init(&rect);
        rect.bg_color = colour;
        rect.bg_opa = LV_OPA_COVER;
        rect.radius = 0;
        lv_area_t a = {x0, y0, x0 + w - 1, y0 + high - 1};
        lv_draw_rect(layer, &rect, &a);
    }
    if (left != right) {
        lv_draw_triangle_dsc_t tri;
        lv_draw_triangle_dsc_init(&tri);
        tri.color = colour;
        tri.opa = LV_OPA_COVER;
        const int32_t top = y0 + (high > 1 ? high - 1 : 0);  // overlap the rectangle by one row
        tri.p[0] = {static_cast<lv_value_precise_t>(x0), static_cast<lv_value_precise_t>(top)};
        tri.p[1] = {static_cast<lv_value_precise_t>(x0 + w), static_cast<lv_value_precise_t>(top)};
        if (left > right)
            tri.p[2] = {static_cast<lv_value_precise_t>(x0),
                        static_cast<lv_value_precise_t>(y0 + left)};
        else
            tri.p[2] = {static_cast<lv_value_precise_t>(x0 + w),
                        static_cast<lv_value_precise_t>(y0 + right)};
        lv_draw_triangle(layer, &tri);
    }
}

void EyesRenderer::ApplyEye(Eye& e, const EyeLayout& layout) {
    if (e.have_applied && layout == e.applied) {
        stats_.groups_skipped += 6;
        return;
    }
    Paint(e, layout, !e.have_applied);
    e.applied = layout;
    e.have_applied = true;
}

void EyesRenderer::Apply(const EyeParams& params) {
    ++stats_.applies;
    if (!created())
        return;
    ApplyEye(eyes_[0], ComputeEyeLayout(params, true));
    ApplyEye(eyes_[1], ComputeEyeLayout(params, false));
}

void EyesRenderer::SetVisible(bool visible) {
    if (!created() || visible == this->visible())
        return;
    if (visible)
        lv_obj_remove_flag(container_, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_add_flag(container_, LV_OBJ_FLAG_HIDDEN);
    ++stats_.props_set;
}

bool EyesRenderer::visible() const {
    return created() && !lv_obj_has_flag(container_, LV_OBJ_FLAG_HIDDEN);
}

void EyesRenderer::SetColors(const EyeColors& colors) {
    colors_ = colors;
    if (!created())
        return;
    for (Eye& e : eyes_) {
        lv_obj_set_style_bg_color(e.pupil, colors_.pupil, 0);
        lv_obj_invalidate(e.lid_top);
        lv_obj_set_style_bg_color(e.lid_bottom, colors_.background, 0);
        const lv_color_t colour =
            PaletteColor(colors_, e.have_applied ? e.applied.palette : Palette::kNormal);
        lv_obj_set_style_bg_color(e.body, colour, 0);
        e.body_color = colour;
        stats_.props_set += 4;
    }
}

}  // namespace expr
