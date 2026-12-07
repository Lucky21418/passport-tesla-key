#include "pk_app_internal.h"
#include "pk_risk.h"

#include <string.h>

/*
 * Raw PRESS / RELEASE arbitration on a monotonic watermark.
 *
 * Contract: 500 ms long press on all pages (1200 ms for horn confirmation);
 * 300 ms click/double window on secondary pages (short = act, double = back /
 * offline->cars). On PK_PAGE_MAIN, double-click reuse is removed so short-●
 * commits immediately on release without a 300 ms PK_DOUBLE_MS wait; long-●
 * opens PK_PAGE_CARS when stationary (or read-only PK_PAGE_STATUS when in
 * known motion).
 *
 * Adapters feed only PK_EDGE_PRESS / PK_EDGE_RELEASE. Cooked BSP single/double/
 * long events are not consumed here. An invalid ADC reading is not a press.
 */

#define PK_HORN_CONFIRM_HOLD_MS 1200u

static bool setting_is_dangerous(pk_setting_id_t key)
{
    return key == PK_SETTING_VENT || key == PK_SETTING_PORT ||
           key == PK_SETTING_RESET || key == PK_SETTING_HORN;
}

/* Charge port and sentry share one in-page confirm/cancel editor:
 * field (index 0), save (1), cancel (2). Short ● on the field or Save
 * saves/sends once. Short or long ● on cancel only exits. */
static bool command_confirm_editor_open(const pk_app_t *app)
{
    return app && app->page == PK_PAGE_SETTINGS && app->edit_open &&
           (app->edit_key == PK_SETTING_PORT || app->edit_key == PK_SETTING_SENTRY);
}

static bool confirm_editor_focus_cancel(const pk_app_t *app)
{
    return command_confirm_editor_open(app) && app->editor_index == 2;
}

static pk_ms_t dot_hold_threshold_ms(const pk_app_t *app)
{
    if (app && app->page == PK_PAGE_SETTINGS && !app->edit_open &&
        app->focus == PK_SETTING_HORN) {
        return PK_HORN_CONFIRM_HOLD_MS;
    }
    return PK_MAIN_HOLD_MS;
}

static void confirm_editor_short(pk_app_t *app)
{
    if (confirm_editor_focus_cancel(app)) {
        pk_app_cancel_editor(app);
        return;
    }
    /* Field or Save: short ● saves/sends once. */
    if (app->edit_key == PK_SETTING_PORT) {
        (void)pk_app_commit_port_editor(app);
        return;
    }
    (void)pk_app_save_editor(app);
}

static void confirm_editor_long(pk_app_t *app)
{
    if (confirm_editor_focus_cancel(app)) {
        pk_app_cancel_editor(app);
        return;
    }
    /* Long press is not a send condition on this editor, including a
     * failed hold past the short-press window. */
}

static void page_back(pk_app_t *app)
{
    app->horn_confirm_armed = false;
    if (app->edit_open) {
        pk_app_cancel_editor(app);
        return;
    }
    switch (app->page) {
    case PK_PAGE_SETTINGS:
        (void)pk_app_navigate(app, PK_PAGE_MAIN);
        break;
    case PK_PAGE_STATUS:
        pk_app_exit_status(app);
        break;
    case PK_PAGE_CARS:
        (void)pk_app_navigate(app, PK_PAGE_MAIN);
        break;
    case PK_PAGE_VIN:
    case PK_PAGE_PAIR:
        pk_app_pair_cancel(app);
        (void)pk_app_navigate(app, PK_PAGE_CARS);
        break;
    case PK_PAGE_DELETE_CONFIRM:
        (void)pk_app_navigate(app, PK_PAGE_CARS);
        break;
    case PK_PAGE_RESET_CONFIRM:
        (void)pk_app_navigate(app, PK_PAGE_SETTINGS);
        break;
    case PK_PAGE_WAIT:
    case PK_PAGE_RESULT:
        pk_app_exit_wait(app);
        break;
    default:
        (void)pk_app_navigate(app, PK_PAGE_MAIN);
        break;
    }
}

static void short_action(pk_app_t *app, const pk_intent_t *intent, pk_ms_t t)
{
    switch (app->page) {
    case PK_PAGE_MAIN:
        if (app->vehicle == PK_VEHICLE_NONE) {
            (void)pk_app_navigate(app, PK_PAGE_CARS);
            return;
        }
        if (intent) {
            (void)pk_app_commit(app, intent, t);
        }
        break;
    case PK_PAGE_OFFLINE:
        if (intent) {
            (void)pk_app_commit(app, intent, t);
        }
        break;
    case PK_PAGE_SETTINGS:
        if (app->edit_open) {
            if (command_confirm_editor_open(app)) {
                confirm_editor_short(app);
            } else {
                (void)pk_app_editor_select(app);
            }
        } else if (app->focus == PK_SETTING_PORT) {
            /* STITCH C06: open in-page OPEN/CLOSE selector (initially unset, 0 writes, no wake). */
            app->horn_confirm_armed = false;
            (void)pk_app_activate_setting(app, PK_SETTING_PORT);
        } else if (setting_is_dangerous(app->focus)) {
            /* A short tap must not open a closure, charge port, or honk.
             * For horn (STITCH C07), short tap arms confirmation for a new 1.2s hold. */
            if (app->focus == PK_SETTING_HORN) {
                app->horn_confirm_armed = true;
                pk_app_set_msg(app, PK_MSG_HOLD_HORN);
            } else {
                pk_app_set_msg(app, PK_MSG_HOLD_DANGER);
            }
        } else {
            app->horn_confirm_armed = false;
            (void)pk_app_activate_setting(app, app->focus);
        }
        break;
    case PK_PAGE_STATUS:
        if (app->connected && !app->has_pending) {
            pk_app_open_status(app, app->origin);
        } else {
            pk_app_exit_status(app);
        }
        break;
    case PK_PAGE_WAIT:
    case PK_PAGE_RESULT:
        pk_app_exit_wait(app);
        break;
    default:
        if (intent) {
            (void)pk_app_commit(app, intent, t);
        }
        break;
    }
}

/* Long press is deliberately reserved for high-consequence or mode-changing
 * actions; it never means "back". Back is a double click. */
static void long_action(pk_app_t *app)
{
    if (app->page == PK_PAGE_MAIN) {
        app->horn_confirm_armed = false;
        if (pk_app_known_motion(app)) {
            pk_app_open_status(app, PK_ORIGIN_DRIVING);
        } else {
            (void)pk_app_navigate(app, PK_PAGE_CARS);
        }
        return;
    }
    if (command_confirm_editor_open(app)) {
        confirm_editor_long(app);
        return;
    }
    if (app->page == PK_PAGE_SETTINGS && !app->edit_open &&
        setting_is_dangerous(app->focus)) {
        if (app->focus == PK_SETTING_HORN) {
            if (!app->horn_confirm_armed) {
                pk_app_set_msg(app, PK_MSG_HOLD_HORN);
                return;
            }
            app->horn_confirm_armed = false;
        }
        (void)pk_app_activate_setting(app, app->focus);
        return;
    }
    if (app->page == PK_PAGE_PAIR || app->page == PK_PAGE_VIN) {
        pk_app_pair_cancel(app);
        (void)pk_app_navigate(app, PK_PAGE_CARS);
    }
}

static void double_action(pk_app_t *app)
{
    app->horn_confirm_armed = false;
    if (app->page == PK_PAGE_OFFLINE) {
        (void)pk_app_navigate(app, PK_PAGE_CARS);
        return;
    }
    page_back(app);
}

static void commit_dot_click(pk_app_t *app, pk_ms_t t)
{
    pk_arbiter_t *k = &app->keys;
    pk_intent_t intent;

    if (!k->has_intent) {
        if (app->page == PK_PAGE_MAIN && !app->connected &&
            app->vehicle != PK_VEHICLE_NONE) {
            (void)pk_app_start_reconnect(app, true);
        }
        return;
    }
    intent = k->intent;
    k->has_intent = false;
    short_action(app, &intent, t);
}

void pk_keys_commit_click_if_due(pk_app_t *app, pk_ms_t t)
{
    pk_arbiter_t *k;

    if (!app) {
        return;
    }
    k = &app->keys;
    if (!k->deadline_valid || k->down || !pk_time_before(k->deadline, t)) {
        return;
    }
    k->deadline_valid = false;
    commit_dot_click(app, t);
}

void pk_keys_dot_press(pk_app_t *app, pk_ms_t t)
{
    pk_arbiter_t *k;

    if (!app) {
        return;
    }
    /* Soft-off blocks ● entirely: not a wake, not discovery, not power-on.
     * Only the logical power path (PK_KEY_POWER / STATUS ▼) can clear
     * powered_off after PK_POWER_ON_HOLD_MS. */
    if (app->powered_off) {
        return;
    }
    k = &app->keys;
    if (k->down) {
        return;
    }
    k->second = (app->page != PK_PAGE_MAIN) &&
                k->deadline_valid && !pk_time_before(k->deadline, t);
    k->deadline_valid = false;
    k->down = true;
    k->down_at = t;
    k->consumed = false;
    k->exit_cycle = false;
    k->wake_cycle = false;
    app->last_activity = t;

    if (!app->awake || app->consume_as_wake_only) {
        app->awake = true;
        app->user_deep_sleep_request = false;
        k->consumed = true;
        k->wake_cycle = true;
        if (app->hal.backlight && app->hal.backlight->set_awake) {
            (void)app->hal.backlight->set_awake(app->hal.backlight_ctx, true);
        }
        return;
    }
    pk_app_set_msg(app, PK_MSG_PRESSED);

    if (app->page == PK_PAGE_WAIT || app->page == PK_PAGE_RESULT) {
        k->exit_cycle = true;
        return;
    }
    if (app->page == PK_PAGE_OFFLINE) {
        k->has_intent = true;
        k->intent = pk_app_make_intent(app, PK_ACTION_RECONNECT);
        return;
    }
    if (app->busy) {
        k->consumed = true;
        pk_app_set_msg(app, PK_MSG_BUSY_NO_QUEUE);
        return;
    }
    if (app->page == PK_PAGE_MAIN && !app->connected &&
        app->vehicle != PK_VEHICLE_NONE) {
        k->has_intent = false;
        pk_app_set_msg(app, PK_MSG_RECONNECT_FIRST);
        return;
    }

    k->has_intent = true;
    k->intent = pk_app_make_intent(app, app->page == PK_PAGE_MAIN
                                            ? pk_app_primary(app)
                                            : PK_ACTION_SELECT);
}

void pk_keys_dot_release(pk_app_t *app, pk_ms_t t)
{
    pk_arbiter_t *k;
    pk_ms_t held;

    if (!app) {
        return;
    }
    k = &app->keys;
    app->last_activity = t;
    if (!k->down) {
        return;
    }
    held = t - k->down_at;
    if (k->exit_cycle && !k->consumed) {
        pk_app_exit_wait(app);
    } else if (!k->consumed && k->second) {
        double_action(app);
        k->consumed = true;
    } else if (!k->consumed && held >= dot_hold_threshold_ms(app)) {
        long_action(app);
        k->consumed = true;
    } else if (!k->consumed &&
               app->page == PK_PAGE_SETTINGS && !app->edit_open &&
               app->focus == PK_SETTING_HORN && held >= PK_MAIN_HOLD_MS) {
        /* Aborted horn confirmation hold (>=500ms, <1200ms): never fall back to short-click arming. */
        app->horn_confirm_armed = false;
        pk_app_set_msg(app, PK_MSG_HOLD_HORN);
        k->consumed = true;
    } else if (!k->consumed) {
        if (app->page == PK_PAGE_MAIN) {
            commit_dot_click(app, t);
            k->consumed = true;
        } else {
            k->deadline = t + PK_DOUBLE_MS;
            k->deadline_valid = true;
        }
    }
    k->down = false;
    k->second = false;
    k->exit_cycle = false;
    if (k->wake_cycle) {
        app->consume_as_wake_only = false;
    }
    k->wake_cycle = false;
}

void pk_keys_tick(pk_app_t *app, pk_ms_t t)
{
    pk_arbiter_t *k;

    if (!app) {
        return;
    }
    k = &app->keys;
    if (k->down && !k->consumed && !k->exit_cycle &&
        (t - k->down_at) >= dot_hold_threshold_ms(app)) {
        long_action(app);
        k->consumed = true;
        k->deadline_valid = false;
    }
    pk_keys_commit_click_if_due(app, t);
}

bool pk_side_press(pk_app_t *app, pk_key_id_t key, pk_ms_t t)
{
    pk_action_t action;

    if (!app) {
        return false;
    }
    app->last_activity = t;
    /* STATUS ▼ aliases power even when waking from screen-off so the
     * first cycle is the power wake-only path (C11) and release clears
     * the power latch. Soft-off also uses this alias for power-on hold. */
    if (app->page == PK_PAGE_STATUS && key == PK_KEY_DOWN) {
        app->power_alias_down = true;
        pk_power_press(app, t);
        return false;
    }
    /* Soft-off: ▲ / non-STATUS ▼ must not restore UI. Power-on remains
     * only via the logical power path above (or PK_KEY_POWER). */
    if (app->powered_off) {
        return false;
    }
    if (!app->awake || app->consume_as_wake_only) {
        app->awake = true;
        app->user_deep_sleep_request = false;
        app->side.active = true;
        app->side.key = key;
        app->side.at = t;
        app->side.consumed = true;
        if (app->hal.backlight && app->hal.backlight->set_awake) {
            (void)app->hal.backlight->set_awake(app->hal.backlight_ctx, true);
        }
        return false;
    }
    if (app->side.active) {
        return false;
    }
    if (app->page != PK_PAGE_MAIN) {
        app->side.active = true;
        app->side.key = key;
        app->side.at = t;
        app->side.consumed = true;
        if (app->page == PK_PAGE_STATUS) {
            if (key == PK_KEY_UP && !pk_app_known_motion(app)) {
                (void)pk_app_navigate(app, PK_PAGE_CARS);
            }
            return false;
        }
        if (app->page == PK_PAGE_QUALIFICATION_OFFER) {
            if (app->offer_focus == PK_OFFER_CHECK) {
                app->offer_focus = PK_OFFER_CANCEL;
            } else if (app->offer_focus == PK_OFFER_CANCEL) {
                app->offer_focus = PK_OFFER_CHECK;
            } else if (app->offer_focus == PK_OFFER_WAKE) {
                app->offer_focus = PK_OFFER_BACK;
            } else {
                app->offer_focus = PK_OFFER_WAKE;
            }
        } else if (app->page == PK_PAGE_SETTINGS) {
            app->horn_confirm_armed = false;
            pk_app_settings_arrow(app, key == PK_KEY_UP ? -1 : 1);
        } else if (app->page == PK_PAGE_OFFLINE) {
            /* STITCH C07: keep ▲ flash / ▼ horn keybindings on offline page,
             * disabled with honest reconnect prompt and no queueing. */
            pk_app_set_msg(app, PK_MSG_RECONNECT_FIRST);
        } else if (app->page == PK_PAGE_CARS) {
            /* Short ▼ on a deletable stored car is deferred to release so
             * long ▼ can open delete confirm without stealing down-nav. */
            if (key == PK_KEY_DOWN &&
                app->car_focus >= 0 &&
                pk_store_slot_used(&app->store, app->car_focus) &&
                pk_app_management_allowed(app, PK_MGMT_DELETE,
                                          app->car_focus == app->vehicle, NULL)) {
                app->side.consumed = false;
            } else {
                pk_app_list_arrow(app, key);
            }
        } else if (app->page == PK_PAGE_DELETE_CONFIRM) {
            app->delete_focus = app->delete_focus ? 0 : 1;
        } else if (app->page == PK_PAGE_RESET_CONFIRM) {
            app->reset_focus = app->reset_focus ? 0 : 1;
        } else if (app->page == PK_PAGE_LOGS) {
            if (key == PK_KEY_UP && app->log_focus > 0) {
                app->log_focus--;
            } else if (key == PK_KEY_DOWN) {
                app->log_focus++;
            }
        } else if (app->page == PK_PAGE_VIN) {
            if (key == PK_KEY_DOWN) {
                pk_app_pair_cancel(app);
                (void)pk_app_navigate(app, PK_PAGE_CARS);
            }
        } else if (app->page == PK_PAGE_PAIR) {
            if (key == PK_KEY_DOWN) {
                pk_app_pair_cancel(app);
                (void)pk_app_navigate(app, PK_PAGE_CARS);
            } else if (key == PK_KEY_UP && app->pair_step == 2 && !app->enrollment_sent) {
                app->pair_step = 1;
            }
        } else {
            pk_app_set_msg(app, PK_MSG_SIDE_NOT_ON_MAIN);
        }
        return false;
    }

    if (app->vehicle == PK_VEHICLE_NONE) {
        app->side.active = true;
        app->side.key = key;
        app->side.at = t;
        app->side.consumed = true;
        pk_app_set_msg(app, PK_MSG_NO_TARGET);
        return false;
    }
    if (!app->connected) {
        app->side.active = true;
        app->side.key = key;
        app->side.at = t;
        app->side.consumed = true;
        pk_app_set_msg(app, PK_MSG_RECONNECT_FIRST);
        return false;
    }
    action = (key == PK_KEY_UP) ? PK_ACTION_FRUNK_OPEN : PK_ACTION_TRUNK_MOVE;
    app->side.active = true;
    app->side.key = key;
    app->side.at = t;
    app->side.intent = pk_app_make_intent(app, action);
    /* The commit gate owns park qualification; holding decides the action, and
     * a missing/stale grant starts one read and replays the frozen intent. */
    app->side.consumed = false;
    pk_app_set_msg(app, key == PK_KEY_UP ? PK_MSG_HOLD_FRUNK : PK_MSG_HOLD_TRUNK);
    return true;
}

void pk_side_release(pk_app_t *app, pk_key_id_t key, pk_ms_t t)
{
    if (!app) {
        return;
    }
    /* STATUS ▼ power alias may be active without side.active. */
    if (key == PK_KEY_DOWN && app->power_alias_down) {
        pk_power_release(app, t);
        return;
    }
    if (!app->side.active || app->side.key != key) {
        return;
    }
    app->last_activity = t;

    if (!app->side.consumed) {
        if (app->page == PK_PAGE_CARS && key == PK_KEY_DOWN) {
            /* Short ▼ on a stored car: move focus down only. */
            pk_app_list_arrow(app, key);
        } else {
            pk_app_set_msg(app, PK_MSG_CANCELLED);
        }
    }
    /* Once sent, a release cannot withdraw the command. */
    app->side.active = false;
    /* A wake-only ▲/▼ cycle after a power-key wake is now complete. */
    if (app->consume_as_wake_only) {
        app->consume_as_wake_only = false;
    }
}

void pk_side_tick(pk_app_t *app, pk_ms_t t)
{
    if (!app) {
        return;
    }
    if (!app->side.active) {
        return;
    }
    if (app->side.consumed) {
        if (app->page == PK_PAGE_SETTINGS && !app->edit_open &&
            t - app->side.at >= 450u) {
            pk_app_settings_arrow(app, app->side.key == PK_KEY_UP ? -1 : 1);
            app->side.at = t - 270u;
        }
        return;
    }
    if (app->page == PK_PAGE_CARS && app->side.key == PK_KEY_DOWN) {
        if (t - app->side.at >= PK_MAIN_HOLD_MS) {
            app->side.consumed = true;
            (void)pk_app_list_begin_delete(app);
        }
        return;
    }
    if (t - app->side.at >= pk_action_hold_ms(app->side.intent.action)) {
        app->side.consumed = true;
        (void)pk_app_commit(app, &app->side.intent, t);
    }
}

void pk_power_press(pk_app_t *app, pk_ms_t t)
{
    if (!app) {
        return;
    }
    app->last_activity = t;
    /* Logical power key (STATUS ▼ fallback on this board):
     * short = screen-off (same as 30 s auto);
     * hold to PK_POWER_SLEEP_HOLD_MS = user deep sleep;
     * hold to PK_POWER_OFF_HOLD_MS = soft-off (M12 shutdown).
     * After soft-off, short press stays off; hold PK_POWER_ON_HOLD_MS
     * powers on and cannot re-shutdown on the same hold.
     * The first complete cycle that wakes from screen-off/sleep is
     * wake-only (C11), even if held to 2 s.
     */
    if (app->power_down) {
        return;
    }
    app->power_down = true;
    app->power_at = t;
    if (app->powered_off) {
        /* Soft-off: do not restore UI on press edge. */
        app->power_wake_cycle = false;
        app->power_consumed = false;
        return;
    }
    if (!app->awake || app->consume_as_wake_only) {
        app->awake = true;
        app->user_deep_sleep_request = false;
        app->consume_as_wake_only = true;
        app->power_wake_cycle = true;
        app->power_consumed = true;
        if (app->hal.backlight && app->hal.backlight->set_awake) {
            (void)app->hal.backlight->set_awake(app->hal.backlight_ctx, true);
        }
        return;
    }
    app->power_wake_cycle = false;
    app->power_consumed = false;
}

void pk_power_release(pk_app_t *app, pk_ms_t t)
{
    if (!app) {
        return;
    }
    app->last_activity = t;
    if (!app->power_down) {
        return;
    }
    if (app->powered_off) {
        /* Short press while soft-off: stay off. If power_consumed, the
         * hold already powered on; just clear tracking without re-sleep. */
        app->power_down = false;
        app->power_wake_cycle = false;
        app->power_alias_down = false;
        return;
    }
    if (!app->power_consumed && !app->power_wake_cycle && app->awake) {
        /* Short press while the screen is on: same screen-off as the
         * 30 s idle timeout. Does not request deep sleep or shutdown. */
        pk_app_sleep(app);
        app->power_consumed = true;
    }
    /* Ending the wake-only power cycle clears the latch so the next
     * power gesture (short screen-off / long deep sleep / 2 s shutdown)
     * can run. Do not require a later ▲/●/▼ cycle before power works. */
    if (app->power_wake_cycle) {
        app->consume_as_wake_only = false;
    }
    app->power_down = false;
    app->power_wake_cycle = false;
    app->power_alias_down = false;
}

void pk_power_tick(pk_app_t *app, pk_ms_t t)
{
    pk_ms_t held;

    if (!app || !app->power_down || app->power_consumed ||
        app->power_wake_cycle) {
        return;
    }
    held = t - app->power_at;

    if (app->powered_off) {
        /* Power-on hold. Consume at ON threshold so a continued hold
         * cannot immediately take the shutdown edge before power-on. */
        if (held < (pk_ms_t)PK_POWER_ON_HOLD_MS) {
            return;
        }
        app->powered_off = false;
        app->user_deep_sleep_request = false;
        app->awake = true;
        app->power_consumed = true;
        if (app->hal.backlight && app->hal.backlight->set_awake) {
            (void)app->hal.backlight->set_awake(app->hal.backlight_ctx, true);
        }
        return;
    }

    /* FROM_ON (or sleep-latched mid-hold): allow upgrade while !awake. */
    if (!app->awake && !app->user_deep_sleep_request) {
        return;
    }

    if (held >= (pk_ms_t)PK_POWER_OFF_HOLD_MS) {
        /* Upgrade to soft-off. Distinguishable from deep sleep. */
        app->powered_off = true;
        app->user_deep_sleep_request = false;
        if (app->awake) {
            pk_app_sleep(app);
        }
        app->power_consumed = true;
        return;
    }

    if (held >= (pk_ms_t)PK_POWER_SLEEP_HOLD_MS) {
        /* User-initiated deep sleep. Still subject to
         * pk_power_should_deep_sleep vetoes. Do not set power_consumed
         * yet so continuing the hold can upgrade to shutdown. */
        if (!app->user_deep_sleep_request) {
            app->user_deep_sleep_request = true;
            if (app->awake) {
                pk_app_sleep(app);
            }
        }
    }
}
