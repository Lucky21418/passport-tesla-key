/*
 * Host tests for power-key active screen-off and user-initiated deep sleep.
 *
 * Short press while awake → same screen-off as the 30 s idle timeout.
 * Long press (PK_POWER_SLEEP_HOLD_MS) while awake → user deep sleep request
 * (not shutdown; PK_POWER_OFF_HOLD_MS stays unwired). First cycle after
 * screen-off only wakes. Protected driving BLE is not torn down.
 */

#include "pk_app.h"
#include "pk_app_internal.h"
#include "pk_ble_adapter.h"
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

static void test_short_press_screens_off_no_deep_sleep(void)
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
    expect(!pk_app_should_deep_sleep(&app),
           "short: comfort screen-off does not deep sleep");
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
           "long: comfort may deep sleep on explicit user request");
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
    expect(g_writes == 0, "wake2: no vehicle command");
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

static void test_auto_screen_off_policy_unchanged(void)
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
    expect(!pk_app_should_deep_sleep(&app),
           "auto: comfort still stays out of deep sleep after auto screen-off");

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

int main(void)
{
    test_short_press_screens_off_no_deep_sleep();
    test_long_press_user_deep_sleep_no_shutdown();
    test_first_cycle_after_screen_off_only_wakes();
    test_active_screen_off_preserves_drive_ble();
    test_auto_screen_off_policy_unchanged();

    if (g_fail) {
        fprintf(stderr, "test_power_key_sleep: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("test_power_key_sleep: ok\n");
    return 0;
}
