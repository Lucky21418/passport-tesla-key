#ifndef UI_STUBS_LVGL_H
#define UI_STUBS_LVGL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t lv_color_t;
typedef struct { int dummy; } lv_font_t;
typedef struct { int id; } lv_image_dsc_t;

#define LV_FONT_MONTSERRAT_20 0

#define LV_OPA_COVER         255
#define LV_BORDER_SIDE_BOTTOM 1
#define LV_BORDER_SIDE_TOP    2
#define LV_TEXT_ALIGN_CENTER  1
#define LV_TEXT_ALIGN_RIGHT   2
#define LV_OBJ_FLAG_HIDDEN    1
#define LV_OBJ_FLAG_SCROLLABLE 2
#define LV_OBJ_FLAG_CLICKABLE 4
#define LV_LABEL_LONG_DOT     1
#define LV_LABEL_LONG_WRAP    2
#define LV_PART_MAIN          0
#define LV_PART_INDICATOR     1
#define LV_PART_KNOB          2

#define UI_STUB_MAX_CHILDREN 32
#define UI_STUB_MAX_OBJS     512

typedef struct lv_obj {
    bool in_use;
    struct lv_obj *parent;
    struct lv_obj *children[UI_STUB_MAX_CHILDREN];
    int child_count;
    uint32_t bg_color;
    uint32_t border_color;
    int border_width;
    uint32_t recolor;
    const void *img_src;
    char text[192];
    int arc_value;
    bool hidden;
    int x, y, w, h;
} lv_obj_t;

lv_color_t lv_color_hex(uint32_t hex);
lv_obj_t *lv_obj_create(lv_obj_t *parent);
lv_obj_t *lv_label_create(lv_obj_t *parent);
lv_obj_t *lv_image_create(lv_obj_t *parent);
lv_obj_t *lv_arc_create(lv_obj_t *parent);
void lv_obj_clean(lv_obj_t *obj);
lv_obj_t *lv_obj_get_child(const lv_obj_t *obj, int32_t idx);
void lv_obj_set_pos(lv_obj_t *obj, int x, int y);
void lv_obj_set_size(lv_obj_t *obj, int w, int h);
void lv_obj_set_width(lv_obj_t *obj, int w);
void lv_obj_set_height(lv_obj_t *obj, int h);
void lv_obj_add_flag(lv_obj_t *obj, int flag);
void lv_obj_clear_flag(lv_obj_t *obj, int flag);
void lv_obj_remove_style(lv_obj_t *obj, const void *style, int selector);
void lv_obj_set_style_bg_color(lv_obj_t *obj, lv_color_t color, int selector);
void lv_obj_set_style_bg_opa(lv_obj_t *obj, int opa, int selector);
void lv_obj_set_style_border_color(lv_obj_t *obj, lv_color_t color, int selector);
void lv_obj_set_style_border_width(lv_obj_t *obj, int w, int selector);
void lv_obj_set_style_border_side(lv_obj_t *obj, int side, int selector);
void lv_obj_set_style_radius(lv_obj_t *obj, int r, int selector);
void lv_obj_set_style_pad_all(lv_obj_t *obj, int p, int selector);
void lv_obj_set_style_text_font(lv_obj_t *obj, const lv_font_t *f, int selector);
void lv_obj_set_style_text_color(lv_obj_t *obj, lv_color_t color, int selector);
void lv_obj_set_style_text_align(lv_obj_t *obj, int align, int selector);
void lv_obj_set_style_image_recolor(lv_obj_t *obj, lv_color_t color, int selector);
void lv_obj_set_style_image_recolor_opa(lv_obj_t *obj, int opa, int selector);
void lv_obj_set_style_arc_width(lv_obj_t *obj, int w, int selector);
void lv_obj_set_style_arc_color(lv_obj_t *obj, lv_color_t color, int selector);
void lv_label_set_text(lv_obj_t *obj, const char *text);
void lv_label_set_long_mode(lv_obj_t *obj, int mode);
void lv_image_set_src(lv_obj_t *obj, const void *src);
void lv_arc_set_rotation(lv_obj_t *obj, int angle);
void lv_arc_set_bg_angles(lv_obj_t *obj, int start, int end);
void lv_arc_set_range(lv_obj_t *obj, int min, int max);
void lv_arc_set_value(lv_obj_t *obj, int val);
int lv_font_get_glyph_width(const lv_font_t *f, uint32_t cp, uint32_t cp_next);
int lv_font_get_line_height(const lv_font_t *f);
void lv_screen_load(lv_obj_t *scr);

#endif
