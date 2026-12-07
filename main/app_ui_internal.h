#ifndef APP_UI_INTERNAL_H
#define APP_UI_INTERNAL_H

#include "app_icons.h"
#include "lvgl.h"
#include "pk_app_internal.h"
#include <stdbool.h>

typedef enum {
    APP_UI_MAIN_MODE_NONE = 0,
    APP_UI_MAIN_MODE_OFFLINE_IDLE,
    APP_UI_MAIN_MODE_OFFLINE_CONN,
    APP_UI_MAIN_MODE_MOVING,
    APP_UI_MAIN_MODE_UNLOCK,
    APP_UI_MAIN_MODE_QUERY,
    APP_UI_MAIN_MODE_LOCK,
} app_ui_main_mode_t;

typedef struct {
    app_ui_main_mode_t mode;
    app_icon_id_t      ico;
    bool               alert;
    const char        *title;
    const char        *sub;
} app_ui_main_glance_t;

typedef struct {
    lv_obj_t           *body;
    lv_obj_t           *hold_arc;
    lv_obj_t           *hold_time_lbl;
    pk_action_t         hold_rendered_act;
    lv_obj_t           *settings_rows[7];
    pk_setting_id_t     settings_row_ids[7];
    int                 settings_row_count;
    int                 settings_rendered_start;
    bool                settings_rendered_quick;
    pk_msg_id_t         settings_rendered_msg;
    uint32_t            settings_rendered_state_sig;
    bool                main_rendered;
    bool                main_low_battery;
    app_ui_main_mode_t  main_mode;
    lv_obj_t           *main_glance_ico_box;
    lv_obj_t           *main_glance_ico;
    lv_obj_t           *main_glance_title;
    lv_obj_t           *main_glance_sub;
    app_icon_id_t       main_glance_ico_id;
    bool                main_glance_alert;
    char                main_glance_title_txt[32];
    char                main_glance_sub_txt[PK_MSG_LEN];
} app_ui_ctx_t;

int app_ui_settings_window_start(int focus);
void app_ui_main_glance_spec(const pk_app_t *app, app_ui_main_glance_t *out);

void app_ui_render_hold_gauge(app_ui_ctx_t *ctx, pk_action_t act,
                              pk_ms_t elapsed, pk_ms_t total, const char *cancel_hint);
void app_ui_render_page_main(app_ui_ctx_t *ctx, const pk_app_t *app);
void app_ui_render_page_cars(lv_obj_t *body, const pk_app_t *app);
void app_ui_render_page_settings(app_ui_ctx_t *ctx, const pk_app_t *app);
void app_ui_render_page_status(lv_obj_t *body, const pk_app_t *app);
void app_ui_render_page_vin(lv_obj_t *body, const pk_app_t *app);
void app_ui_render_page_pair(lv_obj_t *body, const pk_app_t *app);
void app_ui_render_page_offline(lv_obj_t *body, const pk_app_t *app);
void app_ui_render_page_wait_or_result(lv_obj_t *body, const pk_app_t *app);
void app_ui_render_page_dialog(lv_obj_t *body, const pk_app_t *app);
void app_ui_render_page_logs(lv_obj_t *body, const pk_app_t *app);

#endif /* APP_UI_INTERNAL_H */
