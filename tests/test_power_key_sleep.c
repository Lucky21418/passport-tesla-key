/*
 * Host tests for power-key active screen-off and user-initiated deep sleep.
 *
 * Short press while awake → same screen-off as the 30 s idle timeout.
 * Long press (PK_POWER_SLEEP_HOLD_MS) while awake → user deep sleep request
 * (not shutdown; PK_POWER_OFF_HOLD_MS stays unwired). First cycle after
 * screen-off only wakes. Protected driving BLE is not torn down.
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

    /* Fresh screen-off, then a long power hold must still only wake. */
    pk_app_sleep(&app);
    app.user_deep_sleep_request = false;
    expect(pk_app_button_edge(&app, 3000, PK_KEY_POWER, PK_EDGE_PRESS) == PK_OK,
           "wake2: power press on dark screen");
    expect(pk_app_tick(&app, 3000 + PK_POWER_SLEEP_HOLD_MS + 100) == PK_OK,
           "wake2: tick past sleep hold while waking");
    expect(app.awake, "wake2: long hold on dark screen stays awake");
    expect(!app.user_deep_sleep_request,
           "wake2: wake-cycle long hold does not request deep sleep");
    expect(pk_app_button_edge(&app, 3000 + PK_POWER_SLEEP_HOLD_MS + 150,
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

int main(void)
{
    test_short_press_screens_off_allows_deep_sleep();
    test_long_press_user_deep_sleep_no_shutdown();
    test_first_cycle_after_screen_off_only_wakes();
    test_after_power_wake_next_short_screens_off();
    test_after_power_wake_next_long_deep_sleep();
    test_active_screen_off_preserves_drive_ble();
    test_auto_screen_off_both_profiles_may_deep_sleep();
    test_status_down_alias_via_adapter();
    test_status_down_direct_edge_short_and_wake();
    test_power_edge_api_still_reaches_sm();

    if (g_fail) {
        fprintf(stderr, "test_power_key_sleep: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("test_power_key_sleep: ok\n");
    return 0;
}
