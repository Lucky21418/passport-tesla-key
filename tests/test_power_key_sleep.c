/*
 * Host tests for power-key screen-off, user deep sleep, and M12 soft-off.
 *
 * Short press while awake → same screen-off as the 30 s idle timeout.
 * Hold to PK_POWER_SLEEP_HOLD_MS (and release before 2000 ms) → user deep
 * sleep, not shutdown. Hold to PK_POWER_OFF_HOLD_MS → soft-off (powered_off).
 * After soft-off, short press stays off; hold PK_POWER_ON_HOLD_MS powers on.
 * First cycle after screen-off/sleep only wakes (C11), even at 2000 ms.
 * Protected driving BLE is not torn down by screen-off/sleep.
 *
 * Board left power key is pure hardware (unobservable). Product fallback
 * is ▼ on PK_PAGE_STATUS, which aliases the same power state machine.
 */

#include "pk_app.h"
#include "pk_app_internal.h"
#include "pk_ble_adapter.h"
#include "pk_btn_adapter.h"
#include "pk_policy.h"
#include "pk_power.h"

#include <stdio.h>

static int g_fail;
static unsigned g_writes;
static unsigned g_disconnects;

static void expect(int cond, const char *name)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", name);
        g_fail++;
    }
}

static pk_err_t record_write(void *ctx, const pk_ble_frame_t *frame)
{
    (void)ctx;
    (void)frame;
    g_writes++;
    return PK_OK;
}

static pk_err_t fake_connect(void *ctx, int slot, pk_ms_t budget)
{
    (void)ctx;
    (void)slot;
    (void)budget;
    return PK_OK;
}

static pk_err_t fake_disconnect(void *ctx, int slot)
{
    (void)ctx;
    (void)slot;
    g_disconnects++;
    return PK_OK;
}

static pk_err_t fake_cancel(void *ctx, pk_id_t txn)
{
    (void)ctx;
    (void)txn;
    return PK_OK;
}

static void setup(pk_app_t *app, pk_ble_adapter_t *ad)
{
    pk_app_init(app, PK_VEHICLE_NONE, false);
    pk_ble_adapter_init(ad);
    ad->radio.write_once = record_write;
    ad->radio.connect_once = fake_connect;
    ad->radio.disconnect = fake_disconnect;
    ad->radio.cancel = fake_cancel;
    pk_ble_adapter_attach(app, ad);
    app->now = 1000;
    app->last_activity = 1000;
    app->awake = true;
    app->power = PK_POWER_COMFORT;
    app->connected = true;
    g_writes = 0;
    g_disconnects = 0;
}


static void soft_off_via_power(pk_app_t *app, pk_ms_t t0)
{
    expect(pk_app_button_edge(app, t0, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "helper: power press");
    expect(pk_app_tick(app, t0 + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "helper: tick 2 s");
    expect(pk_app_button_edge(app, t0 + PK_POWER_OFF_HOLD_MS + 20,
                              PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "helper: power release");
    expect(app->powered_off && !app->awake, "helper: soft-off latched");
}

static void expect_still_soft_off(pk_app_t *app, const char *tag)
{
    expect(app->powered_off && !app->awake, tag);
    expect(g_writes == 0, "still-off: no vehicle command");
}

static void feed_adapter_key(pk_btn_adapter_t *btn, pk_ms_t *t_io, int key_mv)
{
    pk_ms_t t = *t_io;
    expect(pk_btn_adapter_feed_mv(btn, t, 2898, true) == PK_OK,
           "adapter: idle before key");
    t += 10;
    for (; t <= *t_io + 10 + (pk_ms_t)PK_BSP_BTN_CONFIRM_MS + 10; t += 10) {
        expect(pk_btn_adapter_feed_mv(btn, t, key_mv, true) == PK_OK,
               "adapter: hold key mv");
    }
    expect(pk_btn_adapter_feed_mv(btn, t, 2898, true) == PK_OK,
           "adapter: release to idle");
    *t_io = t + 10;
}

static void test_short_press_screens_off_allows_deep_sleep(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    expect(pk_app_button_edge(&app, 1000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "short: power press accepted");
    expect(app.awake, "short: still awake while held briefly");
    expect(!app.user_deep_sleep_request, "short: no deep-sleep request on press");
    expect(pk_app_button_edge(&app, 1200, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "short: power release accepted");
    expect(!app.awake, "short: release enters screen-off");
    expect(!app.user_deep_sleep_request, "short: does not request deep sleep");
    expect(pk_app_should_deep_sleep(&app),
           "short: comfort screen-off may deep sleep without user flag");
    expect(g_writes == 0, "short: no vehicle command");
    expect(g_disconnects == 0, "short: no BLE disconnect");
    expect(app.connected, "short: link stays up after screen-off");
}

static void test_long_press_user_deep_sleep_no_shutdown(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    expect(pk_app_button_edge(&app, 1000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "long: power press accepted");
    expect(pk_app_tick(&app, 1000 + PK_POWER_SLEEP_HOLD_MS) == PK_OK,
           "long: tick at sleep-hold threshold");
    expect(!app.awake, "long: enters screen-off for deep sleep");
    expect(app.user_deep_sleep_request, "long: sets user deep-sleep request");
    expect(pk_app_should_deep_sleep(&app),
           "long: comfort still deep sleeps on explicit user request");
    expect(g_writes == 0, "long: no vehicle command");
    expect(g_disconnects == 0, "long: no BLE disconnect");
    /* Release after long commit must not re-wake or clear the request. */
    expect(pk_app_button_edge(&app, 1000 + PK_POWER_SLEEP_HOLD_MS + 50,
                              PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "long: release after commit accepted");
    expect(!app.awake, "long: release does not re-wake");
    expect(app.user_deep_sleep_request, "long: request survives release");
    expect(PK_POWER_SLEEP_HOLD_MS != PK_POWER_OFF_HOLD_MS,
           "long: sleep hold is not the 2 s shutdown threshold");
    expect(PK_POWER_SLEEP_HOLD_MS == PK_MAIN_HOLD_MS,
           "long: sleep hold matches main long-press contract");
}

static void test_first_cycle_after_screen_off_only_wakes(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    pk_app_sleep(&app);
    expect(!app.awake, "wake1: start screen-off");

    expect(pk_app_button_edge(&app, 2000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "wake1: power press");
    expect(app.awake && app.consume_as_wake_only,
           "wake1: short power press wakes and arms wake-only");
    expect(!app.user_deep_sleep_request, "wake1: wake clears deep-sleep request");
    expect(pk_app_button_edge(&app, 2100, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "wake1: power release");
    expect(app.awake, "wake1: release does not re-screen-off");
    expect(!app.consume_as_wake_only,
           "wake1: latch clears when the wake cycle ends");
    expect(g_writes == 0, "wake1: no vehicle command on wake cycle");

    /* Fresh screen-off, then a 2000 ms hold must still only wake (C11). */
    pk_app_sleep(&app);
    app.user_deep_sleep_request = false;
    app.powered_off = false;
    expect(pk_app_button_edge(&app, 3000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "wake2: power press on dark screen");
    expect(pk_app_tick(&app, 3000 + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "wake2: tick at 2 s shutdown threshold while waking");
    expect(app.awake, "wake2: 2 s hold on dark screen stays awake");
    expect(!app.user_deep_sleep_request,
           "wake2: wake-cycle hold does not request deep sleep");
    expect(!app.powered_off, "wake2: wake-cycle hold does not shut down");
    expect(pk_app_button_edge(&app, 3000 + PK_POWER_OFF_HOLD_MS + 50,
                              PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "wake2: release");
    expect(app.awake, "wake2: still awake after wake-cycle release");
    expect(!app.consume_as_wake_only, "wake2: latch cleared after release");
    expect(g_writes == 0, "wake2: no vehicle command");
}

static void test_after_power_wake_next_short_screens_off(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    pk_app_sleep(&app);
    expect(pk_app_button_edge(&app, 2000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "next-short: wake press");
    expect(pk_app_button_edge(&app, 2100, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "next-short: wake release");
    expect(app.awake && !app.consume_as_wake_only,
           "next-short: screen on and latch clear");

    expect(pk_app_button_edge(&app, 3000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "next-short: second press");
    expect(pk_app_button_edge(&app, 3200, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "next-short: second release");
    expect(!app.awake, "next-short: screens off");
    expect(!app.user_deep_sleep_request, "next-short: no deep sleep");
    expect(g_writes == 0, "next-short: no vehicle command");
}

static void test_after_power_wake_next_long_deep_sleep(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    pk_app_sleep(&app);
    expect(pk_app_button_edge(&app, 2000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "next-long: wake press");
    expect(pk_app_button_edge(&app, 2100, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "next-long: wake release");
    expect(app.awake && !app.consume_as_wake_only,
           "next-long: screen on and latch clear");

    expect(pk_app_button_edge(&app, 3000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "next-long: second press");
    expect(pk_app_tick(&app, 3000 + PK_POWER_SLEEP_HOLD_MS) == PK_OK,
           "next-long: tick");
    expect(!app.awake, "next-long: screens off");
    expect(app.user_deep_sleep_request, "next-long: user deep sleep");
    expect(g_writes == 0, "next-long: no vehicle command");
    expect(PK_POWER_SLEEP_HOLD_MS != PK_POWER_OFF_HOLD_MS,
           "next-long: not shutdown threshold");
}

static void test_active_screen_off_preserves_drive_ble(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    app.moving = true;
    app.connected = true;
    expect(pk_app_button_edge(&app, 1000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "drive: press");
    expect(pk_app_button_edge(&app, 1100, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "drive: short release screens off");
    expect(!app.awake, "drive: screen-off while moving");
    expect(app.connected, "drive: BLE link not torn down by screen-off");
    expect(g_disconnects == 0, "drive: no disconnect on screen-off");
    expect(!pk_app_should_deep_sleep(&app),
           "drive: moving vetoes deep sleep after short press");

    app.awake = true;
    app.last_activity = 2000;
    app.now = 2000;
    app.user_deep_sleep_request = false;
    expect(pk_app_button_edge(&app, 2000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "drive: long press");
    expect(pk_app_tick(&app, 2000 + PK_POWER_SLEEP_HOLD_MS) == PK_OK,
           "drive: long tick");
    expect(!app.awake, "drive: long press still blanks the screen");
    expect(app.user_deep_sleep_request, "drive: request is recorded");
    expect(!pk_app_should_deep_sleep(&app),
           "drive: moving still vetoes user deep sleep");
    expect(app.connected && g_disconnects == 0,
           "drive: protected link survives long press");
}

static void test_auto_screen_off_both_profiles_may_deep_sleep(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    app.power = PK_POWER_COMFORT;
    app.last_activity = 1000;
    expect(pk_app_tick(&app, 1000 + PK_SCREEN_MS) == PK_OK, "auto: tick at 30 s");
    expect(!app.awake, "auto: 30 s idle still screens off");
    expect(!app.user_deep_sleep_request,
           "auto: experience-first auto path does not set user request");
    expect(pk_app_should_deep_sleep(&app),
           "auto: comfort may deep sleep after auto screen-off");

    app.awake = true;
    app.last_activity = 5000;
    app.now = 5000;
    app.power = PK_POWER_ENDURANCE;
    expect(pk_app_tick(&app, 5000 + PK_SCREEN_MS) == PK_OK, "auto: endurance tick");
    expect(!app.awake, "auto: endurance also auto screens off");
    expect(!app.user_deep_sleep_request, "auto: endurance auto has no user flag");
    expect(pk_app_should_deep_sleep(&app),
           "auto: endurance may deep sleep after auto screen-off as before");
}

/* Fallback gesture: STATUS ▼ through the ADC adapter path (not direct
 * PK_KEY_POWER inject). Board left power key cannot be observed. */
static void test_status_down_alias_via_adapter(void)
{
    pk_app_t app;
    pk_ble_adapter_t ble;
    pk_btn_adapter_t btn;
    pk_ms_t t;

    setup(&app, &ble);
    pk_btn_adapter_init(&btn, &app);
    app.page = PK_PAGE_STATUS;
    app.origin = PK_ORIGIN_LIST;

    /* Stable idle then ▼ window (~599 mV) for CONFIRM_MS. */
    t = 1000;
    expect(pk_btn_adapter_feed_mv(&btn, t, 2898, true) == PK_OK, "alias: idle");
    for (t = 1010; t <= 1010 + (pk_ms_t)PK_BSP_BTN_CONFIRM_MS + 10; t += 10) {
        expect(pk_btn_adapter_feed_mv(&btn, t, 599, true) == PK_OK, "alias: hold ▼");
    }
    expect(app.power_alias_down && app.power_down,
           "alias: STATUS ▼ entered power SM via adapter");
    expect(app.awake, "alias: still awake while held short");

    /* Release to idle >= 1900 for HOLD_MS. */
    for (; t <= 1200 + (pk_ms_t)PK_BSP_BTN_HOLD_MS + 20; t += 10) {
        expect(pk_btn_adapter_feed_mv(&btn, t, 2898, true) == PK_OK, "alias: release");
    }
    expect(!app.awake, "alias: short STATUS ▼ screens off");
    expect(!app.user_deep_sleep_request, "alias: short has no deep sleep");
    expect(!app.power_alias_down && !app.power_down, "alias: alias cleared");
    expect(g_writes == 0, "alias: no vehicle command");

    /* Wake with STATUS ▼, release, then long STATUS ▼ → user deep sleep. */
    {
        pk_ms_t wake_t = t + 50;
        pk_ms_t end = wake_t + (pk_ms_t)PK_BSP_BTN_CONFIRM_MS + 10;
        for (t = wake_t; t <= end; t += 10) {
            expect(pk_btn_adapter_feed_mv(&btn, t, 599, true) == PK_OK, "alias: wake ▼");
        }
        expect(app.awake && app.consume_as_wake_only, "alias: wake-only first cycle");
        end = t + (pk_ms_t)PK_BSP_BTN_HOLD_MS + 20;
        for (; t <= end; t += 10) {
            expect(pk_btn_adapter_feed_mv(&btn, t, 2898, true) == PK_OK, "alias: wake release");
        }
        expect(app.awake && !app.consume_as_wake_only, "alias: latch clear after wake");
    }

    {
        pk_ms_t long_t = t + 50;
        pk_ms_t end = long_t + (pk_ms_t)PK_BSP_BTN_CONFIRM_MS + 10;
        for (t = long_t; t <= end; t += 10) {
            expect(pk_btn_adapter_feed_mv(&btn, t, 599, true) == PK_OK, "alias: long press");
        }
        expect(app.power_alias_down && app.power_down, "alias: long armed");
        expect(pk_app_tick(&app, long_t + PK_POWER_SLEEP_HOLD_MS + 40) == PK_OK,
               "alias: long tick");
        expect(!app.awake && app.user_deep_sleep_request,
               "alias: long STATUS ▼ requests deep sleep");
        expect(g_writes == 0, "alias: long no vehicle command");
    }
}

static void test_status_down_direct_edge_short_and_wake(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    app.page = PK_PAGE_STATUS;

    expect(pk_app_button_edge(&app, 1000, PK_KEY_DOWN, PK_EDGE_PRESS) == PK_OK,
           "status▼: press");
    expect(app.power_alias_down, "status▼: aliased");
    expect(pk_app_button_edge(&app, 1100, PK_KEY_DOWN, PK_EDGE_RELEASE) == PK_OK,
           "status▼: release");
    expect(!app.awake, "status▼: short screens off");
    expect(!app.user_deep_sleep_request, "status▼: no deep sleep");
    expect(g_writes == 0, "status▼: no command");

    expect(pk_app_button_edge(&app, 2000, PK_KEY_DOWN, PK_EDGE_PRESS) == PK_OK,
           "status▼: wake press");
    expect(app.awake && app.consume_as_wake_only, "status▼: wake-only");
    expect(pk_app_button_edge(&app, 2100, PK_KEY_DOWN, PK_EDGE_RELEASE) == PK_OK,
           "status▼: wake release");
    expect(app.awake && !app.consume_as_wake_only, "status▼: no re-sleep on wake release");
}


static void test_hold_2000ms_shuts_down(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    expect(pk_app_button_edge(&app, 1000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "off2s: press");
    expect(pk_app_tick(&app, 1000 + PK_POWER_SLEEP_HOLD_MS) == PK_OK,
           "off2s: tick at sleep hold");
    expect(!app.awake && app.user_deep_sleep_request && !app.powered_off,
           "off2s: 500 ms is deep sleep, not yet shutdown");
    expect(pk_app_tick(&app, 1000 + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "off2s: tick at shutdown hold");
    expect(app.powered_off, "off2s: 2000 ms shuts down");
    expect(!app.awake, "off2s: screen stays off");
    expect(!app.user_deep_sleep_request,
           "off2s: shutdown clears deep-sleep request");
    expect(g_writes == 0, "off2s: no vehicle command");
    expect(g_disconnects == 0, "off2s: no polite BLE disconnect");
    expect(pk_app_button_edge(&app, 1000 + PK_POWER_OFF_HOLD_MS + 50,
                              PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "off2s: release");
    expect(app.powered_off && !app.awake, "off2s: stays soft-off after release");
}

static void test_after_power_wake_next_2000ms_shuts_down(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    pk_app_sleep(&app);
    expect(pk_app_button_edge(&app, 2000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "next-off: wake press");
    expect(pk_app_button_edge(&app, 2100, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "next-off: wake release");
    expect(app.awake && !app.consume_as_wake_only, "next-off: latch clear");

    expect(pk_app_button_edge(&app, 3000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "next-off: second press");
    expect(pk_app_tick(&app, 3000 + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "next-off: tick 2 s");
    expect(app.powered_off && !app.awake, "next-off: shuts down without function key");
    expect(g_writes == 0, "next-off: no vehicle command");
}

static void test_status_down_2000ms_shuts_down_direct_and_adapter(void)
{
    pk_app_t app;
    pk_ble_adapter_t ble;
    pk_btn_adapter_t btn;
    pk_ms_t t;

    setup(&app, &ble);
    app.page = PK_PAGE_STATUS;

    expect(pk_app_button_edge(&app, 1000, PK_KEY_DOWN, PK_EDGE_PRESS) == PK_OK,
           "status-off: direct press");
    expect(app.power_alias_down, "status-off: aliased");
    expect(pk_app_tick(&app, 1000 + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "status-off: direct tick 2 s");
    expect(app.powered_off && !app.awake, "status-off: direct path shuts down");
    expect(g_writes == 0, "status-off: no command");
    expect(pk_app_button_edge(&app, 1000 + PK_POWER_OFF_HOLD_MS + 40,
                              PK_KEY_DOWN, PK_EDGE_RELEASE) == PK_OK,
           "status-off: direct release");

    /* Power on, then STATUS ▼ via adapter to 2000 ms. */
    expect(pk_app_button_edge(&app, 4000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "status-off: power-on press");
    expect(pk_app_tick(&app, 4000 + PK_POWER_ON_HOLD_MS) == PK_OK,
           "status-off: power-on tick");
    expect(!app.powered_off && app.awake, "status-off: powered on");
    expect(pk_app_button_edge(&app, 4000 + PK_POWER_ON_HOLD_MS + 40,
                              PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "status-off: power-on release");

    pk_btn_adapter_init(&btn, &app);
    app.page = PK_PAGE_STATUS;
    t = 5000;
    expect(pk_btn_adapter_feed_mv(&btn, t, 2898, true) == PK_OK, "status-off: idle");
    for (t = 5010; t <= 5010 + (pk_ms_t)PK_BSP_BTN_CONFIRM_MS + 10; t += 10) {
        expect(pk_btn_adapter_feed_mv(&btn, t, 599, true) == PK_OK,
               "status-off: adapter ▼");
    }
    expect(app.power_alias_down && app.power_down, "status-off: adapter armed");
    expect(pk_app_tick(&app, t + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "status-off: adapter tick 2 s");
    expect(app.powered_off && !app.awake, "status-off: adapter path shuts down");
    expect(g_writes == 0, "status-off: adapter no command");
}

static void test_after_shutdown_short_stays_off_hold_powers_on(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_ms_t t0 = 1000;
    pk_ms_t t_off = t0 + PK_POWER_OFF_HOLD_MS;
    pk_ms_t t_short = t_off + 100;
    pk_ms_t t_on = t_short + 200;

    setup(&app, &ad);
    expect(pk_app_button_edge(&app, t0, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "soft: press to shut down");
    expect(pk_app_tick(&app, t_off) == PK_OK, "soft: tick");
    expect(pk_app_button_edge(&app, t_off + 20, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "soft: release after shutdown");
    expect(app.powered_off && !app.awake, "soft: soft-off latched");

    expect(pk_app_button_edge(&app, t_short, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "soft: short press");
    expect(pk_app_button_edge(&app, t_short + 100, PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "soft: short release");
    expect(app.powered_off && !app.awake,
           "soft: short press does not return to normal use");
    expect(g_writes == 0, "soft: no vehicle command");

    expect(pk_app_button_edge(&app, t_on, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "soft: power-on press");
    expect(pk_app_tick(&app, t_on + PK_POWER_ON_HOLD_MS) == PK_OK,
           "soft: power-on at 0.5 s");
    expect(!app.powered_off && app.awake, "soft: hold 0.5 s powers on");
    /* Continuing the same hold past 2 s must not re-shutdown. */
    expect(pk_app_tick(&app, t_on + PK_POWER_OFF_HOLD_MS + 100) == PK_OK,
           "soft: tick past 2 s after power-on");
    expect(!app.powered_off && app.awake,
           "soft: no re-shutdown before a new powered-on gesture");
    expect(pk_app_button_edge(&app, t_on + PK_POWER_OFF_HOLD_MS + 150,
                              PK_KEY_POWER, PK_EDGE_RELEASE) == PK_OK,
           "soft: release after power-on");
    expect(!app.powered_off && app.awake, "soft: stays on after release");
}

static void test_shutdown_while_driving_no_command_no_polite_disconnect(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    setup(&app, &ad);
    app.moving = true;
    app.connected = true;
    expect(pk_app_button_edge(&app, 1000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "drive-off: press");
    expect(pk_app_tick(&app, 1000 + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "drive-off: tick 2 s");
    expect(app.powered_off && !app.awake, "drive-off: shuts down while moving");
    expect(app.connected && g_disconnects == 0,
           "drive-off: no polite disconnect on shutdown path");
    expect(g_writes == 0, "drive-off: no vehicle command");
    expect(!pk_app_should_deep_sleep(&app),
           "drive-off: moving still vetoes deep sleep");
}

static void test_power_edge_api_still_reaches_sm(void)
{
    pk_app_t app;
    pk_ble_adapter_t ble;
    pk_btn_adapter_t btn;

    setup(&app, &ble);
    pk_btn_adapter_init(&btn, &app);
    expect(pk_btn_adapter_power_edge(&btn, 1000, PK_EDGE_PRESS) == PK_OK,
           "power_edge: press");
    expect(app.power_down, "power_edge: SM armed");
    expect(pk_btn_adapter_power_edge(&btn, 1200, PK_EDGE_RELEASE) == PK_OK,
           "power_edge: release");
    expect(!app.awake, "power_edge: short screens off");
}


static void test_soft_off_dot_and_up_short_stay_off(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_ms_t t;
    pk_page_t page;

    setup(&app, &ad);
    soft_off_via_power(&app, 1000);
    page = app.page;

    t = 3200;
    expect(pk_app_button_edge(&app, t, PK_KEY_DOT, PK_EDGE_PRESS) == PK_OK,
           "dot-short: press");
    expect(pk_app_button_edge(&app, t + 100, PK_KEY_DOT, PK_EDGE_RELEASE) == PK_OK,
           "dot-short: release");
    expect_still_soft_off(&app, "dot-short: stays soft-off");
    expect(app.page == page, "dot-short: page unchanged");

    t = 3500;
    expect(pk_app_button_edge(&app, t, PK_KEY_UP, PK_EDGE_PRESS) == PK_OK,
           "up-short: press");
    expect(pk_app_button_edge(&app, t + 100, PK_KEY_UP, PK_EDGE_RELEASE) == PK_OK,
           "up-short: release");
    expect_still_soft_off(&app, "up-short: stays soft-off");
    expect(app.page == page, "up-short: page unchanged");

    /* Non-STATUS ▼ must also stay off (STATUS ▼ is the power alias). */
    expect(app.page != PK_PAGE_STATUS, "down-short: not on STATUS");
    t = 3800;
    expect(pk_app_button_edge(&app, t, PK_KEY_DOWN, PK_EDGE_PRESS) == PK_OK,
           "down-short: press");
    expect(pk_app_button_edge(&app, t + 100, PK_KEY_DOWN, PK_EDGE_RELEASE) == PK_OK,
           "down-short: release");
    expect_still_soft_off(&app, "down-short: stays soft-off");
    expect(app.page == page, "down-short: page unchanged");
}

static void test_soft_off_dot_and_up_hold_do_not_power_on(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_ms_t t;

    setup(&app, &ad);
    soft_off_via_power(&app, 1000);

    t = 4000;
    expect(pk_app_button_edge(&app, t, PK_KEY_DOT, PK_EDGE_PRESS) == PK_OK,
           "dot-hold: press");
    expect(pk_app_tick(&app, t + PK_POWER_ON_HOLD_MS) == PK_OK,
           "dot-hold: tick 0.5 s");
    expect_still_soft_off(&app, "dot-hold: 0.5 s does not power on");
    expect(pk_app_tick(&app, t + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "dot-hold: tick 2 s");
    expect_still_soft_off(&app, "dot-hold: 2 s does not power on");
    expect(pk_app_button_edge(&app, t + PK_POWER_OFF_HOLD_MS + 50,
                              PK_KEY_DOT, PK_EDGE_RELEASE) == PK_OK,
           "dot-hold: release");
    expect_still_soft_off(&app, "dot-hold: still soft-off after release");

    t = 7000;
    expect(pk_app_button_edge(&app, t, PK_KEY_UP, PK_EDGE_PRESS) == PK_OK,
           "up-hold: press");
    expect(pk_app_tick(&app, t + PK_POWER_ON_HOLD_MS) == PK_OK,
           "up-hold: tick 0.5 s");
    expect_still_soft_off(&app, "up-hold: 0.5 s does not power on");
    expect(pk_app_tick(&app, t + PK_POWER_OFF_HOLD_MS) == PK_OK,
           "up-hold: tick 2 s");
    expect_still_soft_off(&app, "up-hold: 2 s does not power on");
    expect(pk_app_button_edge(&app, t + PK_POWER_OFF_HOLD_MS + 50,
                              PK_KEY_UP, PK_EDGE_RELEASE) == PK_OK,
           "up-hold: release");
    expect_still_soft_off(&app, "up-hold: still soft-off after release");
}

static void test_soft_off_adapter_dot_and_up_stay_off(void)
{
    pk_app_t app;
    pk_ble_adapter_t ble;
    pk_btn_adapter_t btn;
    pk_ms_t t = 5000;
    pk_page_t page;

    setup(&app, &ble);
    soft_off_via_power(&app, 1000);
    page = app.page;
    pk_btn_adapter_init(&btn, &app);

    /* Established ladder voltages: ● ~303 mV, ▲ ~4 mV, idle 2898 mV. */
    feed_adapter_key(&btn, &t, 303);
    expect_still_soft_off(&app, "adapter-dot: stays soft-off");
    expect(app.page == page, "adapter-dot: page unchanged");

    feed_adapter_key(&btn, &t, 4);
    expect_still_soft_off(&app, "adapter-up: stays soft-off");
    expect(app.page == page, "adapter-up: page unchanged");
}

static void test_soft_off_drive_and_vin_function_keys_stay_off(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_ms_t t;

    /* Driving: deep sleep vetoed, MCU keeps running — soft-off must still
     * refuse ● / ▲ wakes. */
    setup(&app, &ad);
    app.moving = true;
    soft_off_via_power(&app, 1000);
    expect(app.moving && app.powered_off && !app.awake,
           "drive: soft-off while moving");
    t = 3500;
    expect(pk_app_button_edge(&app, t, PK_KEY_DOT, PK_EDGE_PRESS) == PK_OK,
           "drive-dot: press");
    expect(pk_app_button_edge(&app, t + 80, PK_KEY_DOT, PK_EDGE_RELEASE) == PK_OK,
           "drive-dot: release");
    expect_still_soft_off(&app, "drive-dot: stays soft-off");
    expect(g_disconnects == 0, "drive-dot: no polite disconnect");
    t = 3700;
    expect(pk_app_button_edge(&app, t, PK_KEY_UP, PK_EDGE_PRESS) == PK_OK,
           "drive-up: press");
    expect(pk_app_button_edge(&app, t + 80, PK_KEY_UP, PK_EDGE_RELEASE) == PK_OK,
           "drive-up: release");
    expect_still_soft_off(&app, "drive-up: stays soft-off");
    expect(g_disconnects == 0, "drive-up: no polite disconnect");

    /* VIN page: soft-off must not leave VIN; ● / ▲ must not brighten. */
    setup(&app, &ad);
    app.page = PK_PAGE_VIN;
    soft_off_via_power(&app, 1000);
    expect(app.page == PK_PAGE_VIN && app.powered_off && !app.awake,
           "vin: soft-off keeps VIN");
    t = 3500;
    expect(pk_app_button_edge(&app, t, PK_KEY_DOT, PK_EDGE_PRESS) == PK_OK,
           "vin-dot: press");
    expect(pk_app_button_edge(&app, t + 80, PK_KEY_DOT, PK_EDGE_RELEASE) == PK_OK,
           "vin-dot: release");
    expect_still_soft_off(&app, "vin-dot: stays soft-off");
    expect(app.page == PK_PAGE_VIN, "vin-dot: still VIN");
    t = 3700;
    expect(pk_app_button_edge(&app, t, PK_KEY_UP, PK_EDGE_PRESS) == PK_OK,
           "vin-up: press");
    expect(pk_app_button_edge(&app, t + 80, PK_KEY_UP, PK_EDGE_RELEASE) == PK_OK,
           "vin-up: release");
    expect_still_soft_off(&app, "vin-up: stays soft-off");
    expect(app.page == PK_PAGE_VIN, "vin-up: still VIN");
}

static void test_soft_off_double_dot_does_not_wake(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_ms_t t;
    pk_page_t page;

    setup(&app, &ad);
    soft_off_via_power(&app, 1000);
    page = app.page;
    t = 4000;
    expect(pk_app_button_edge(&app, t, PK_KEY_DOT, PK_EDGE_PRESS) == PK_OK,
           "dbl: first press");
    expect(pk_app_button_edge(&app, t + 50, PK_KEY_DOT, PK_EDGE_RELEASE) == PK_OK,
           "dbl: first release");
    expect(pk_app_button_edge(&app, t + 100, PK_KEY_DOT, PK_EDGE_PRESS) == PK_OK,
           "dbl: second press");
    expect(pk_app_button_edge(&app, t + 150, PK_KEY_DOT, PK_EDGE_RELEASE) == PK_OK,
           "dbl: second release");
    expect_still_soft_off(&app, "dbl: discovery path does not wake");
    expect(app.page == page, "dbl: page unchanged");
}

int main(void)
{
    test_short_press_screens_off_allows_deep_sleep();
    test_long_press_user_deep_sleep_no_shutdown();
    test_hold_2000ms_shuts_down();
    test_first_cycle_after_screen_off_only_wakes();
    test_after_power_wake_next_short_screens_off();
    test_after_power_wake_next_long_deep_sleep();
    test_after_power_wake_next_2000ms_shuts_down();
    test_active_screen_off_preserves_drive_ble();
    test_auto_screen_off_both_profiles_may_deep_sleep();
    test_status_down_alias_via_adapter();
    test_status_down_direct_edge_short_and_wake();
    test_status_down_2000ms_shuts_down_direct_and_adapter();
    test_after_shutdown_short_stays_off_hold_powers_on();
    test_shutdown_while_driving_no_command_no_polite_disconnect();
    test_power_edge_api_still_reaches_sm();
    test_soft_off_dot_and_up_short_stay_off();
    test_soft_off_dot_and_up_hold_do_not_power_on();
    test_soft_off_adapter_dot_and_up_stay_off();
    test_soft_off_drive_and_vin_function_keys_stay_off();
    test_soft_off_double_dot_does_not_wake();

    if (g_fail) {
        fprintf(stderr, "test_power_key_sleep: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("test_power_key_sleep: ok\n");
    return 0;
}
