/*
 * Host contract tests for Pro PK_PAGE_MAIN incremental glance-card updates.
 */

#include "app_ui.h"
#include "app_ui_internal.h"
#include "app_ports.h"
#include "app_font_cjk.h"
#include "ui_theme.h"

#include <stdio.h>
#include <string.h>

/* ==========================================================================
 * Minimal LVGL + Port Stubs
 * ========================================================================== */

static lv_obj_t g_objs[UI_STUB_MAX_OBJS];
static lv_obj_t *g_active_screen;
static unsigned g_clean_calls;
static unsigned g_create_calls;
static unsigned g_label_set_calls;
static unsigned g_image_set_calls;

static int8_t g_stub_rssi = -60;
static bool g_stub_rssi_ok = true;

static void reset_lvgl_pool(void)
{
    memset(g_objs, 0, sizeof(g_objs));
    g_active_screen = NULL;
    g_clean_calls = 0;
    g_create_calls = 0;
    g_label_set_calls = 0;
    g_image_set_calls = 0;
}

static lv_obj_t *alloc_obj(lv_obj_t *parent)
{
    for (int i = 0; i < UI_STUB_MAX_OBJS; i++) {
        if (!g_objs[i].in_use) {
            memset(&g_objs[i], 0, sizeof(g_objs[i]));
            g_objs[i].in_use = true;
            g_objs[i].parent = parent;
            if (parent && parent->child_count < UI_STUB_MAX_CHILDREN) {
                parent->children[parent->child_count++] = &g_objs[i];
            }
            g_create_calls++;
            return &g_objs[i];
        }
    }
    return NULL;
}

static void free_children_recursive(lv_obj_t *obj)
{
    if (!obj) {
        return;
    }
    for (int i = 0; i < obj->child_count; i++) {
        lv_obj_t *ch = obj->children[i];
        if (ch) {
            free_children_recursive(ch);
            ch->in_use = false;
            obj->children[i] = NULL;
        }
    }
    obj->child_count = 0;
}

lv_color_t lv_color_hex(uint32_t hex) { return hex; }
lv_obj_t *lv_obj_create(lv_obj_t *parent) { return alloc_obj(parent); }
lv_obj_t *lv_label_create(lv_obj_t *parent) { return alloc_obj(parent); }
lv_obj_t *lv_image_create(lv_obj_t *parent) { return alloc_obj(parent); }
lv_obj_t *lv_arc_create(lv_obj_t *parent) { return alloc_obj(parent); }

void lv_obj_clean(lv_obj_t *obj)
{
    g_clean_calls++;
    free_children_recursive(obj);
}

lv_obj_t *lv_obj_get_child(const lv_obj_t *obj, int32_t idx)
{
    if (!obj || idx < 0 || idx >= obj->child_count) {
        return NULL;
    }
    return obj->children[idx];
}

void lv_obj_set_pos(lv_obj_t *obj, int x, int y) { if (obj) { obj->x = x; obj->y = y; } }
void lv_obj_set_size(lv_obj_t *obj, int w, int h) { if (obj) { obj->w = w; obj->h = h; } }
void lv_obj_set_width(lv_obj_t *obj, int w) { if (obj) { obj->w = w; } }
void lv_obj_set_height(lv_obj_t *obj, int h) { if (obj) { obj->h = h; } }
void lv_obj_add_flag(lv_obj_t *obj, int flag) { if (obj && flag == LV_OBJ_FLAG_HIDDEN) obj->hidden = true; }
void lv_obj_clear_flag(lv_obj_t *obj, int flag) { if (obj && flag == LV_OBJ_FLAG_HIDDEN) obj->hidden = false; }
void lv_obj_remove_style(lv_obj_t *obj, const void *style, int selector) { (void)obj; (void)style; (void)selector; }

void lv_obj_set_style_bg_color(lv_obj_t *obj, lv_color_t color, int selector)
{
    (void)selector;
    if (obj) {
        obj->bg_color = color;
    }
}

void lv_obj_set_style_bg_opa(lv_obj_t *obj, int opa, int selector) { (void)obj; (void)opa; (void)selector; }

void lv_obj_set_style_border_color(lv_obj_t *obj, lv_color_t color, int selector)
{
    (void)selector;
    if (obj) {
        obj->border_color = color;
    }
}

void lv_obj_set_style_border_width(lv_obj_t *obj, int w, int selector) { (void)selector; if (obj) obj->border_width = w; }
void lv_obj_set_style_border_side(lv_obj_t *obj, int side, int selector) { (void)obj; (void)side; (void)selector; }
void lv_obj_set_style_radius(lv_obj_t *obj, int r, int selector) { (void)obj; (void)r; (void)selector; }
void lv_obj_set_style_pad_all(lv_obj_t *obj, int p, int selector) { (void)obj; (void)p; (void)selector; }
void lv_obj_set_style_text_font(lv_obj_t *obj, const lv_font_t *f, int selector) { (void)obj; (void)f; (void)selector; }
void lv_obj_set_style_text_color(lv_obj_t *obj, lv_color_t color, int selector) { (void)obj; (void)color; (void)selector; }
void lv_obj_set_style_text_align(lv_obj_t *obj, int align, int selector) { (void)obj; (void)align; (void)selector; }

void lv_obj_set_style_image_recolor(lv_obj_t *obj, lv_color_t color, int selector)
{
    (void)selector;
    if (obj) {
        obj->recolor = color;
    }
}

void lv_obj_set_style_image_recolor_opa(lv_obj_t *obj, int opa, int selector) { (void)obj; (void)opa; (void)selector; }
void lv_obj_set_style_arc_width(lv_obj_t *obj, int w, int selector) { (void)obj; (void)w; (void)selector; }
void lv_obj_set_style_arc_color(lv_obj_t *obj, lv_color_t color, int selector) { (void)obj; (void)color; (void)selector; }

void lv_label_set_text(lv_obj_t *obj, const char *text)
{
    g_label_set_calls++;
    if (obj) {
        snprintf(obj->text, sizeof(obj->text), "%s", text ? text : "");
    }
}

void lv_label_set_long_mode(lv_obj_t *obj, int mode) { (void)obj; (void)mode; }

void lv_image_set_src(lv_obj_t *obj, const void *src)
{
    g_image_set_calls++;
    if (obj) {
        obj->img_src = src;
    }
}

void lv_arc_set_rotation(lv_obj_t *obj, int angle) { (void)obj; (void)angle; }
void lv_arc_set_bg_angles(lv_obj_t *obj, int start, int end) { (void)obj; (void)start; (void)end; }
void lv_arc_set_range(lv_obj_t *obj, int min, int max) { (void)obj; (void)min; (void)max; }
void lv_arc_set_value(lv_obj_t *obj, int val) { if (obj) obj->arc_value = val; }

int lv_font_get_glyph_width(const lv_font_t *f, uint32_t cp, uint32_t cp_next)
{
    (void)f;
    (void)cp_next;
    return cp < 0x80u ? 7 : 12;
}

int lv_font_get_line_height(const lv_font_t *f) { (void)f; return 14; }
void lv_screen_load(lv_obj_t *scr) { g_active_screen = scr; }

const lv_font_t *app_font_cjk_12(void) { static const lv_font_t f = { 12 }; return &f; }
const lv_font_t *app_font_cjk_16(void) { static const lv_font_t f = { 16 }; return &f; }

static lv_image_dsc_t g_icon_dscs[APP_ICON_COUNT];
const lv_image_dsc_t *app_icon_dsc(app_icon_id_t id)
{
    if ((unsigned)id >= (unsigned)APP_ICON_COUNT) {
        return &g_icon_dscs[0];
    }
    g_icon_dscs[id].id = (int)id;
    return &g_icon_dscs[id];
}

const lv_image_dsc_t *app_vin_qr_dsc(void)
{
    static const lv_image_dsc_t qr = { 99 };
    return &qr;
}

bool app_ports_ble_rssi(int8_t *out_rssi)
{
    if (!g_stub_rssi_ok || !out_rssi) {
        return false;
    }
    *out_rssi = g_stub_rssi;
    return true;
}

int app_ports_ble_pair_state(const pk_app_t *app) { (void)app; return 0; }

void app_ports_format_masked_vin(const char *vin, char *out, size_t out_len)
{
    (void)vin;
    snprintf(out, out_len, "***0001");
}

/* ==========================================================================
 * Test Helpers & Assertions
 * ========================================================================== */

static int g_fail;

static void expect(int cond, const char *name)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", name);
        g_fail++;
    }
}

typedef struct {
    const void *ico_src;
    uint32_t ico_recolor;
    uint32_t ico_box_bg;
    uint32_t ico_box_border;
    char title[192];
    char sub[192];
    char top_zone_title[192];
    char mid_zone_title[192];
    char bot_zone_title[192];
} glance_snapshot_t;

static lv_obj_t *body_obj(void)
{
    /* app_ui_init creates: child 0 = top_bar, child 1 = body, child 2 = foot */
    return lv_obj_get_child(g_active_screen, 1);
}

static lv_obj_t *foot_obj(void)
{
    return lv_obj_get_child(g_active_screen, 2);
}

static glance_snapshot_t snapshot_main_dom(bool low_battery)
{
    glance_snapshot_t s;
    lv_obj_t *body = body_obj();
    int glance_idx = low_battery ? 1 : 0;
    int top_zone_idx = glance_idx + 1;
    int mid_zone_idx = glance_idx + 2;
    int bot_zone_idx = glance_idx + 3;
    lv_obj_t *card = lv_obj_get_child(body, glance_idx);
    lv_obj_t *ico_box = lv_obj_get_child(card, 0);
    lv_obj_t *ico = lv_obj_get_child(ico_box, 0);
    lv_obj_t *title = lv_obj_get_child(card, 1);
    lv_obj_t *sub = lv_obj_get_child(card, 2);
    lv_obj_t *top_zone = lv_obj_get_child(body, top_zone_idx);
    lv_obj_t *mid_zone = lv_obj_get_child(body, mid_zone_idx);
    lv_obj_t *bot_zone = lv_obj_get_child(body, bot_zone_idx);
    lv_obj_t *top_title = lv_obj_get_child(top_zone, 0);
    lv_obj_t *mid_title = lv_obj_get_child(mid_zone, 0);
    lv_obj_t *bot_title = lv_obj_get_child(bot_zone, 0);

    memset(&s, 0, sizeof(s));
    s.ico_src = ico ? ico->img_src : NULL;
    s.ico_recolor = ico ? ico->recolor : 0;
    s.ico_box_bg = ico_box ? ico_box->bg_color : 0;
    s.ico_box_border = ico_box ? ico_box->border_color : 0;
    snprintf(s.title, sizeof(s.title), "%s", title ? title->text : "");
    snprintf(s.sub, sizeof(s.sub), "%s", sub ? sub->text : "");
    snprintf(s.top_zone_title, sizeof(s.top_zone_title), "%s", top_title ? top_title->text : "");
    snprintf(s.mid_zone_title, sizeof(s.mid_zone_title), "%s", mid_title ? mid_title->text : "");
    snprintf(s.bot_zone_title, sizeof(s.bot_zone_title), "%s", bot_title ? bot_title->text : "");
    return s;
}

static int snapshots_equal(const glance_snapshot_t *a, const glance_snapshot_t *b)
{
    return a->ico_src == b->ico_src &&
           a->ico_recolor == b->ico_recolor &&
           a->ico_box_bg == b->ico_box_bg &&
           a->ico_box_border == b->ico_box_border &&
           strcmp(a->title, b->title) == 0 &&
           strcmp(a->sub, b->sub) == 0 &&
           strcmp(a->top_zone_title, b->top_zone_title) == 0 &&
           strcmp(a->mid_zone_title, b->mid_zone_title) == 0 &&
           strcmp(a->bot_zone_title, b->bot_zone_title) == 0;
}

static void init_app_in_mode(pk_app_t *app, int slot, bool connected, bool reconnect_active,
                             bool moving, bool vcsec_valid, pk_lock_read_t lock_state,
                             bool low_battery, pk_msg_id_t msg)
{
    pk_app_init(app, slot, slot != PK_VEHICLE_NONE);
    app->vehicle = slot;
    app->paired = (slot != PK_VEHICLE_NONE);
    app->page = PK_PAGE_MAIN;
    app->awake = true;
    app->connected = connected;
    app->reconnect.active = reconnect_active;
    app->moving = moving;
    app->vcsec_status_valid = vcsec_valid;
    app->vcsec_lock_state = lock_state;
    app->low_battery = low_battery;
    app->battery_known = true;
    app->battery_percent = low_battery ? 8 : 85;
    app->message = msg;
}

static void assert_matches_fresh_render(const pk_app_t *app, const glance_snapshot_t *actual,
                                      const char *label)
{
    app_ui_main_glance_t spec;
    app_ui_main_glance_spec(app, &spec);
    expect(actual->ico_src == app_icon_dsc(spec.ico), label);
    expect(actual->ico_recolor == (spec.alert ? COL_ALERT : COL_WHITE), label);
    expect(actual->ico_box_bg == (spec.alert ? COL_ALERT_BG : COL_GICO_BG), label);
    expect(actual->ico_box_border == (spec.alert ? COL_ALERT : COL_GICO_BORDER), label);
    expect(strcmp(actual->title, spec.title) == 0, label);
    expect(strcmp(actual->sub, spec.sub) == 0, label);
}

int main(void)
{
    pk_app_t app;
    unsigned prev_clean;
    unsigned prev_create;
    glance_snapshot_t snap;

    /* 1. No-vehicle mode (Pro zones: 不可用 / 进入车辆列表 / 不可用): subtitle updates must be incremental. */
    reset_lvgl_pool();
    init_app_in_mode(&app, PK_VEHICLE_NONE, false, false, false, false,
                     PK_LOCK_READ_UNKNOWN, false, PK_MSG_EMPTY);
    app_ui_init();
    app_ui_update(&app);
    expect(g_clean_calls == 1, "no-car initial render cleans body once");
    snap = snapshot_main_dom(false);
    assert_matches_fresh_render(&app, &snap, "no-car initial matches spec");
    expect(strcmp(snap.sub, "按●进车辆列表添加") == 0, "no-car default subtitle");
    expect(strcmp(snap.top_zone_title, "不可用") == 0, "Pro no-car top zone is 不可用");
    expect(strcmp(snap.mid_zone_title, "进入车辆列表") == 0, "Pro no-car mid zone is 进入车辆列表");
    expect(strcmp(snap.bot_zone_title, "不可用") == 0, "Pro no-car bot zone is 不可用");

    prev_clean = g_clean_calls;
    prev_create = g_create_calls;
    app.message = PK_MSG_NO_TARGET;
    expect(app_ui_needs_update(&app), "no-car message change marks UI dirty");
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "no-car subtitle change does not clean body");
    expect(g_create_calls == prev_create, "no-car subtitle change allocates zero objects");
    snap = snapshot_main_dom(false);
    assert_matches_fresh_render(&app, &snap, "no-car subtitle matches spec");
    expect(strcmp(snap.sub, "未添加车辆") == 0, "no-car updated subtitle text");

    /* 2. Offline idle mode (Pro zones: 不可用 / 重新连接 / 不可用): subtitle + battery updates stay incremental. */
    init_app_in_mode(&app, 0, false, false, false, false,
                     PK_LOCK_READ_UNKNOWN, false, PK_MSG_EMPTY);
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "switch to offline idle rebuilds body once");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;
    snap = snapshot_main_dom(false);
    expect(strcmp(snap.top_zone_title, "不可用") == 0, "Pro offline idle top zone is 不可用");
    expect(strcmp(snap.mid_zone_title, "重新连接") == 0, "Pro offline idle mid zone is 重新连接");
    expect(strcmp(snap.bot_zone_title, "不可用") == 0, "Pro offline idle bot zone is 不可用");

    app.message = PK_MSG_RECONNECT_STOPPED;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "offline idle subtitle change skips clean");
    expect(g_create_calls == prev_create, "offline idle subtitle change skips create");
    snap = snapshot_main_dom(false);
    assert_matches_fresh_render(&app, &snap, "offline idle subtitle matches spec");

    app.battery_percent = 64;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "battery tick on main skips clean");
    expect(g_create_calls == prev_create, "battery tick on main skips create");

    /* 3. Offline idle -> connecting changes mid zone card, so it rebuilds once; subsequent msg updates are incremental. */
    app.reconnect.active = true;
    app.message = PK_MSG_EMPTY;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "offline idle->connecting rebuilds zone card");
    snap = snapshot_main_dom(false);
    expect(strcmp(snap.mid_zone_title, "正在连接") == 0, "offline connecting mid zone updated");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;

    app.message = PK_MSG_RECONNECT_NO_REPLAY;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "offline connecting subtitle change skips clean");
    expect(g_create_calls == prev_create, "offline connecting subtitle change skips create");
    snap = snapshot_main_dom(false);
    expect(strcmp(snap.sub, "重连中，不会补发旧指令") == 0, "offline connecting subtitle text");

    /* 4. Connected unknown-lock query mode (PK_ACTION_VCSEC_GET_STATUS_ONCE). */
    init_app_in_mode(&app, 0, true, false, false, false,
                     PK_LOCK_READ_UNKNOWN, false, PK_MSG_RECONNECTED);
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "entering connected query mode rebuilds once");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;

    app.message = PK_MSG_BUSY_NO_QUEUE;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "query mode subtitle change skips clean");
    expect(g_create_calls == prev_create, "query mode subtitle change skips create");
    snap = snapshot_main_dom(false);
    expect(strcmp(snap.title, "锁态未确认") == 0, "query mode preserves title");
    expect(strcmp(snap.sub, "处理中，不排队") == 0, "query mode updates subtitle");
    expect(strcmp(snap.mid_zone_title, "查锁态") == 0, "query mode preserves mid zone title");

    /* RSSI tier change while connected updates top bar without rebuilding body. */
    g_stub_rssi = -90;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "RSSI tier change on main skips clean");
    expect(g_create_calls == prev_create, "RSSI tier change on main skips create");

    /* 5. Connected unlock mode (PK_ACTION_UNLOCK): message changes are incremental. */
    init_app_in_mode(&app, 0, true, false, false, true,
                     PK_LOCK_READ_LOCKED, false, PK_MSG_EMPTY);
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "entering unlock mode rebuilds once");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;

    app.message = PK_MSG_HOLD_DANGER;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "unlock mode subtitle change skips clean");
    expect(g_create_calls == prev_create, "unlock mode subtitle change skips create");
    snap = snapshot_main_dom(false);
    expect(strcmp(snap.title, "已闭锁") == 0, "unlock mode title");
    expect(strcmp(snap.sub, "长按执行") == 0, "unlock mode subtitle");
    expect(strcmp(snap.mid_zone_title, "开锁") == 0, "unlock mode mid zone");

    /* 6. Connected lock mode (PK_ACTION_LOCK): icon + alert + title + subtitle + parked footer update incrementally. */
    init_app_in_mode(&app, 0, true, false, false, true,
                     PK_LOCK_READ_UNLOCKED, false, PK_MSG_EMPTY);
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "entering lock mode rebuilds once");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;
    snap = snapshot_main_dom(false);
    expect(strcmp(snap.title, "未闭锁") == 0, "lock mode unlocked title");
    expect(snap.ico_src == app_icon_dsc(APP_ICON_LOCK_OPEN), "lock mode unlocked icon");
    expect(snap.ico_recolor == COL_ALERT, "lock mode unlocked alert icon color");
    expect(snap.ico_box_bg == COL_ALERT_BG, "lock mode unlocked alert box bg");
    expect(snap.ico_box_border == COL_ALERT, "lock mode unlocked alert box border");

    app.message = PK_MSG_ALREADY_CONNECTED;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "lock mode subtitle change skips clean");
    expect(g_create_calls == prev_create, "lock mode subtitle change skips create");
    snap = snapshot_main_dom(false);
    expect(strcmp(snap.sub, "已连接，可正常控车") == 0, "lock mode updated subtitle");

    /* Grant parked qualification changes footer incrementally without rebuilding body. */
    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.until = app.now + 60000;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "parked qualification change skips clean");
    expect(g_create_calls == prev_create, "parked qualification change skips create");
    {
        lv_obj_t *foot_up = lv_obj_get_child(foot_obj(), 0);
        expect(foot_up && strcmp(foot_up->text, "▲ 前备箱") == 0,
               "parked qualification updates footer incrementally");
    }

    app.vcsec_status_valid = false;
    app.vcsec_lock_state = PK_LOCK_READ_UNKNOWN;
    app_ui_update(&app); /* transitions to QUERY mode */
    expect(g_clean_calls == prev_clean + 1, "lock->query mode change rebuilds zone card");
    prev_clean = g_clean_calls;

    /* 7. Low-battery toggle rebuilds layout once, then low-battery message updates stay incremental. */
    app.vcsec_status_valid = true;
    app.vcsec_lock_state = PK_LOCK_READ_LOCKED;
    app.low_battery = true;
    app.message = PK_MSG_LOW_BATT;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "low_battery transition rebuilds banner layout");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;
    snap = snapshot_main_dom(true);
    expect(strcmp(snap.sub, "本机电量低，请充电，仍可锁车／开锁") == 0, "low battery subtitle preserved");
    {
        lv_obj_t *banner = lv_obj_get_child(body_obj(), 0);
        lv_obj_t *banner_lbl = lv_obj_get_child(banner, 1);
        expect(banner_lbl && strcmp(banner_lbl->text, "本机电量低，请充电，仍可闭锁") == 0,
               "low battery banner text preserved");
    }

    app.message = PK_MSG_EMPTY;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "low_battery mode subtitle clear skips clean");
    expect(g_create_calls == prev_create, "low_battery mode subtitle clear skips create");

    /* 8. Side hold gauge takeover & cancel back to PK_PAGE_MAIN recovers incremental updates cleanly. */
    app.side.active = true;
    app.side.key = PK_KEY_UP;
    app.side.at = 1000;
    app.now = 1100;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "hold gauge takeover cleans main body");
    prev_clean = g_clean_calls;

    app.side.active = false;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "returning from hold gauge rebuilds main once");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;

    app.message = PK_MSG_CANCELLED;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "main incremental resumes after hold gauge exit");
    expect(g_create_calls == prev_create, "zero allocations after hold gauge exit");

    /* 9. Navigate away to PK_PAGE_CARS and back to PK_PAGE_MAIN -> no dangling ptrs, incremental resumes. */
    app.page = PK_PAGE_CARS;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "navigating to cars cleans body");
    prev_clean = g_clean_calls;

    app.page = PK_PAGE_MAIN;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean + 1, "returning to main rebuilds once");
    prev_clean = g_clean_calls;
    prev_create = g_create_calls;

    app.message = PK_MSG_BUSY_NO_QUEUE;
    app_ui_update(&app);
    expect(g_clean_calls == prev_clean, "incremental resumes after page return");
    expect(g_create_calls == prev_create, "zero allocations after page return");

    /* 10. Verify incremental state in LOCK mode matches a brand-new full render bit-for-bit. */
    {
        glance_snapshot_t inc_snap;
        glance_snapshot_t fresh_snap;
        pk_app_t app_a;

        reset_lvgl_pool();
        init_app_in_mode(&app_a, 0, true, false, false, true,
                         PK_LOCK_READ_UNLOCKED, false, PK_MSG_EMPTY);
        app_ui_init();
        app_ui_update(&app_a);
        app_a.message = PK_MSG_BUSY_NO_QUEUE;
        app_ui_update(&app_a);
        inc_snap = snapshot_main_dom(false);

        reset_lvgl_pool();
        app_ui_init();
        app_ui_update(&app_a);
        fresh_snap = snapshot_main_dom(false);
        expect(snapshots_equal(&inc_snap, &fresh_snap),
               "incremental main DOM matches fresh full render");
    }

    if (g_fail) {
        fprintf(stderr, "test_home_incremental_update: %d failures\n", g_fail);
        return 1;
    }
    puts("home incremental update tests: PASS");
    return 0;
}
