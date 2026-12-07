#include "pk_app.h"
#include "pk_app_internal.h"
#include "pk_ble_adapter.h"
#include "pk_copy.h"
#include "pk_feedback.h"
#include "pk_plan.h"
#include "pk_power.h"
#include "pk_risk.h"
#include "pk_session.h"
#include "pk_btn_adapter.h"
#include "pk_protocol.h"
#include "pk_store.h"
#include "../main/key_guard.h"

#include <pb_encode.h>
#include "car_server.pb.h"

#include <stdio.h>
#include <string.h>

/* Internal helper, compiled from components/tesla_key/src/pk_pb.c. Declared here
 * to pin the exact AAD bytes for the official protocol.md metadata vector. */
extern bool pk_proto_compute_cmd_metadata_hash(pk_proto_domain_t domain, const char *vin,
                                               const uint8_t epoch[16], uint32_t expires_at,
                                               uint32_t counter, uint32_t flags,
                                               uint8_t aad_out[32]);
extern bool pk_proto_compute_resp_metadata_hash(pk_proto_domain_t from_domain, const char *vin,
                                                uint32_t counter, uint32_t flags,
                                                const uint8_t req_id[17], uint32_t fault,
                                                uint8_t aad_out[32]);

static int g_fail;

static void expect(int cond, const char *name)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", name);
        g_fail++;
    }
}

static int hex_nib(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t hex_decode(const char *hex, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (hex[0] && hex[1] && n < cap) {
        int hi = hex_nib(hex[0]);
        int lo = hex_nib(hex[1]);
        if (hi < 0 || lo < 0) {
            return 0;
        }
        out[n++] = (uint8_t)((hi << 4) | lo);
        hex += 2;
    }
    return n;
}

static const char *VIN_A = "5YJ3E1EA1PF000001";

static int add_and_select(pk_app_t *app, const char *vin)
{
    int slot;

    if (!pk_store_add_verified(&app->store, vin, PK_STORE_CRASH_NONE)) {
        return -1;
    }
    slot = pk_store_find_vin(&app->store, vin);
    if (slot < 0) {
        return -1;
    }
    if (!pk_app_select_vehicle(app, slot)) {
        return -1;
    }
    return slot;
}

static pk_err_t fake_write(void *ctx, const pk_ble_frame_t *frame)
{
    (void)ctx;
    (void)frame;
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
    return PK_OK;
}

static pk_err_t fake_cancel(void *ctx, pk_id_t txn)
{
    (void)ctx;
    (void)txn;
    return PK_OK;
}

static bool fake_has_session(void *ctx, int slot, pk_domain_t domain);

static void attach_radio(pk_app_t *app, pk_ble_adapter_t *ad)
{
    pk_ble_adapter_init(ad);
    ad->radio.write_once = fake_write;
    ad->radio.connect_once = fake_connect;
    ad->radio.disconnect = fake_disconnect;
    ad->radio.cancel = fake_cancel;
    ad->radio.has_session = fake_has_session;
    pk_ble_adapter_attach(app, ad);
}

static void grant_park(pk_app_t *app)
{
    memset(&app->grant, 0, sizeof(app->grant));
    app->has_grant = true;
    app->grant.scope = pk_app_scope(app);
    app->grant.until = app->now + PK_PARK_LEASE_MS;
    app->grant.received = app->now;
    app->grant.proof = true;
    app->grant.parked = true;
    app->grant.speed_present = true;
}

static void test_unwired_not_success(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_err_t err;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    expect(add_and_select(&app, VIN_A) >= 0, "add current car");
    pk_app_set_connected(&app, true);
    pk_ble_adapter_init(&ad);
    pk_ble_adapter_attach(&app, &ad);
    err = pk_ble_send_once(&app, PK_DOMAIN_VCSEC, PK_ACTION_LOCK, 5000);
    expect(err == PK_ERR_NOT_WIRED, "unwired send is NOT_WIRED");
}

static void test_p16_reboot_releases_candidate(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_err_t rc;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    expect(add_and_select(&app, VIN_A) >= 0, "add current car");
    pk_app_set_connected(&app, true);
    attach_radio(&app, &ad);
    rc = app.hal.ble->connect_once(app.hal.ble_ctx, PK_VEHICLE_PAIR_CANDIDATE, 1000);
    expect(rc == PK_OK, "candidate connect");
    app.pair_radio_held = true;
    app.pair_scope.vehicle = PK_VEHICLE_PAIR_CANDIDATE;
    pk_app_reboot(&app);
    expect(app.pair_radio_held == false, "P1-6 pair_radio_held cleared");
    expect(ad.connected_slot != PK_VEHICLE_PAIR_CANDIDATE,
           "P1-6 adapter not left on candidate");
    expect(app.connected == false, "reboot leaves app unconnected");
}

static void test_connect_none_invalid(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(app.hal.ble->connect_once(app.hal.ble_ctx, PK_VEHICLE_NONE, 1000)
               == PK_ERR_INVALID,
           "connect_once(NONE) is invalid");
}

static void test_protocol_crypto_and_wire(void)
{
    char ble_name[PK_PROTO_BLE_NAME_BUF];
    uint8_t priv_a[32], pub_a[65];
    uint8_t priv_b[32], pub_b[65];
    uint8_t key_ab[16], key_ba[16];
    uint8_t seed_a[32], seed_b[32];
    uint8_t sess_info[128];
    uint8_t challenge[16];
    uint8_t tag[32];
    uint8_t routing_addr[16];
    uint8_t uuid[16];
    uint8_t nonce[12];
    uint8_t req_id[17];
    uint8_t inner[64];
    uint8_t routable_buf[512];
    uint8_t framed_buf[520];
    size_t inner_len, routable_len, framed_len;
    pk_proto_session_t client_sess;
    pk_rx_framer_t framer;
    pk_proto_routable_t parsed_msg;
    pk_proto_vcsec_resp_t vcsec_resp;
    pk_proto_carserver_resp_t cs_resp;
    int i;

    /* 1. Official protocol.md test vector: VIN 5YJS0000000000000 -> S1a87a5a75f3df858C */
    expect(pk_proto_vin_to_ble_name("5YJS0000000000000", ble_name), "vin_to_ble_name ok");
    expect(strcmp(ble_name, "S1a87a5a75f3df858C") == 0, "vin_to_ble_name matches official vector");
    expect(pk_proto_vin_to_ble_name("5YJSA1E26HF000337", ble_name) &&
           strcmp(ble_name, "S52722d5c20e5e4a2C") == 0, "vin_to_ble_name second vector");

    /* 2. P-256 keygen & ECDH symmetry */
    for (i = 0; i < 32; i++) {
        seed_a[i] = (uint8_t)(i + 1);
        seed_b[i] = (uint8_t)(0xA0 + i);
    }
    expect(pk_proto_p256_keygen(priv_a, pub_a, seed_a), "p256 keygen A");
    expect(pk_proto_p256_keygen(priv_b, pub_b, seed_b), "p256 keygen B");
    expect(pk_proto_ecdh_derive_session_key(priv_a, pub_b, key_ab), "ecdh A->B");
    expect(pk_proto_ecdh_derive_session_key(priv_b, pub_a, key_ba), "ecdh B->A");
    expect(memcmp(key_ab, key_ba, 16) == 0, "ecdh shared session key matches");

    /* 3. SessionInfo HMAC verification & session establishment */
    /* Build a synthetic SessionInfo protobuf from vehicle B:
     * field 1 (counter=10): 0x08 0x0A
     * field 2 (publicKey=65B): 0x12 0x41 <pub_b>
     * field 3 (epoch=16B): 0x1A 0x10 <16B>
     * field 4 (clock_time=1000 fixed32): 0x25 0xE8 0x03 0x00 0x00
     */
    {
        size_t pos = 0;
        sess_info[pos++] = 0x08; sess_info[pos++] = 10;
        sess_info[pos++] = 0x12; sess_info[pos++] = 65;
        memcpy(sess_info + pos, pub_b, 65); pos += 65;
        sess_info[pos++] = 0x1A; sess_info[pos++] = 16;
        for (i = 0; i < 16; i++) { sess_info[pos++] = (uint8_t)(0x30 + i); }
        sess_info[pos++] = 0x25;
        sess_info[pos++] = 0xE8; sess_info[pos++] = 0x03; sess_info[pos++] = 0x00; sess_info[pos++] = 0x00;

        for (i = 0; i < 16; i++) {
            challenge[i] = (uint8_t)(0x50 + i);
            routing_addr[i] = (uint8_t)(0x70 + i);
            uuid[i] = (uint8_t)(0x90 + i);
        }
        for (i = 0; i < 12; i++) {
            nonce[i] = (uint8_t)(0xB0 + i);
        }

        pk_proto_session_apply_t apply = {
            .info = {
                .vin              = VIN_A,
                .challenge        = challenge,
                .challenge_len    = 16u,
                .encoded_info     = sess_info,
                .encoded_info_len = pos,
            },
            .privkey = priv_a,
            .tag     = tag,
            .tag_len = 32u,
            .now_ms  = 1000,
        };
        expect(pk_proto_session_info_tag_compute(key_ba, &apply.info, tag),
               "compute session_info HMAC tag");
        memset(&client_sess, 0, sizeof(client_sess));
        expect(pk_proto_session_apply_info(&client_sess, &apply),
               "apply verified SessionInfo");
        expect(client_sess.valid && client_sess.counter == 10 && client_sess.clock_time == 1000,
               "session state populated");

        /* Tamper with tag -> must reject */
        tag[0] ^= 0xFF;
        expect(!pk_proto_session_apply_info(&client_sess, &apply),
               "tampered SessionInfo tag rejected");
    }

    /* 4. Signed RoutableMessage build + 2-byte BE framing + RxFramer + parse */
    inner_len = pk_proto_encode_action_payload(PK_ACTION_LOCK, NULL, pub_a, inner, sizeof(inner));
    expect(inner_len > 0, "encode LOCK payload");
    {
        pk_proto_signed_req_t req = {
            .route         = { PK_PROTO_DOMAIN_VEHICLE_SECURITY, routing_addr, uuid },
            .vin           = VIN_A,
            .client_pubkey = pub_a,
            .inner_payload = inner,
            .inner_len     = inner_len,
            .nonce         = nonce,
            .now_ms        = 2000,
            .ttl_seconds   = 5u,
        };
        routable_len = pk_proto_build_signed_routable(
            &req, &client_sess, req_id, routable_buf, sizeof(routable_buf));
    }
    expect(routable_len > 0, "build signed RoutableMessage");
    expect(client_sess.counter == 11, "counter incremented to 11");
    expect(req_id[0] == 5, "req_id prefix is SIGNATURE_TYPE_AES_GCM_PERSONALIZED(5)");

    framed_len = pk_proto_frame_wrap(routable_buf, routable_len, framed_buf, sizeof(framed_buf));
    expect(framed_len == routable_len + 2, "frame wrap adds 2-byte BE header");

    pk_rx_framer_init(&framer);
    expect(pk_rx_framer_feed(&framer, framed_buf, 5, 100) == 0, "framer partial chunk 1");
    expect(pk_rx_framer_feed(&framer, framed_buf + 5, framed_len - 5, 200) == 1, "framer complete");
    expect(framer.expected_len == routable_len, "framer length matches");
    expect(pk_proto_parse_routable(framer.buf, framer.expected_len, &parsed_msg), "parse routable");
    expect(parsed_msg.to_domain == PK_PROTO_DOMAIN_VEHICLE_SECURITY, "routable to_domain VCSEC");
    expect(parsed_msg.has_from_routing_addr &&
           memcmp(parsed_msg.from_routing_addr, routing_addr, 16) == 0,
           "routable from_routing_addr preserved");
    expect(PK_PROTO_FLAG_ENCRYPT_RESPONSE == 2u,
           "FLAG_ENCRYPT_RESPONSE mask is 1<<1 == 2");
    expect(parsed_msg.flags == 2u,
           "signed request wire flags are 2, not FLAG_USER_COMMAND");
    {
        /* TLV layout and tag order from official protocol.md "Authorizing commands"
         * (INFOTAINMENT, epoch 4c46...dde6, expires_at 2655, counter 7, flags 2),
         * using the repository's synthetic VIN_A. The expected SHA-256 was computed
         * independently from the documented byte layout. */
        static const uint8_t epoch[16] = {
            0x4c, 0x46, 0x3f, 0x9c, 0xc0, 0xd3, 0xd2, 0x69,
            0x06, 0xe9, 0x82, 0xed, 0x22, 0x4a, 0xdd, 0xe6,
        };
        static const uint8_t expected_aad[32] = {
            0x81, 0xc9, 0xfe, 0x81, 0xe0, 0x64, 0x22, 0xd4,
            0xf9, 0x63, 0xe6, 0x9f, 0xf7, 0xa5, 0xf0, 0xc0,
            0x4b, 0xa6, 0x51, 0xc4, 0xb9, 0x08, 0xa1, 0xbd,
            0xb0, 0xa2, 0xa4, 0xac, 0x4c, 0x53, 0x73, 0x3d,
        };
        uint8_t aad[32];

        expect(pk_proto_compute_cmd_metadata_hash(PK_PROTO_DOMAIN_INFOTAINMENT,
                                                  VIN_A, epoch, 2655u, 7u,
                                                  PK_PROTO_FLAG_ENCRYPT_RESPONSE, aad),
               "compute command metadata hash with flags");
        expect(memcmp(aad, expected_aad, sizeof(aad)) == 0,
               "metadata AAD matches documented TLV layout");
    }

    /* 5. VCSEC VehicleStatus & CarServer VehicleData parsers */
    {
        /* FromVCSECMessage { vehicleStatus(1) { closureStatuses(1) { frontDriverDoor(1)=OPEN(1) }, vehicleLockState(2)=LOCKED(1) } } */
        const uint8_t vcsec_bin[] = { 0x0A, 0x06, 0x0A, 0x02, 0x08, 0x01, 0x10, 0x01 };
        expect(pk_proto_parse_vcsec_response(vcsec_bin, sizeof(vcsec_bin), &vcsec_resp),
               "parse vcsec VehicleStatus");
        expect(vcsec_resp.has_vehicle_status && vcsec_resp.has_lock_state &&
               vcsec_resp.lock_state == PK_LOCK_READ_LOCKED &&
               vcsec_resp.has_closure_statuses &&
               vcsec_resp.closures[PK_CLOSURE_FRONT_LEFT] == PK_CLOSURE_OPEN &&
               vcsec_resp.closures[PK_CLOSURE_FRONT_RIGHT] == PK_CLOSURE_UNKNOWN,
               "vcsec VehicleStatus fields decoded accurately");
    }
    {
        /* Same closures, with vehicleLockState left off the wire.
         * proto3 would decode the missing enum as UNLOCKED(0). */
        const uint8_t omitted[] = { 0x0A, 0x04, 0x0A, 0x02, 0x08, 0x01 };
        /* Field 2 here is frontPassengerDoor, nested inside closureStatuses. */
        const uint8_t nested_door[] = { 0x0A, 0x04, 0x0A, 0x02, 0x10, 0x01 };
        /* Explicit UNLOCKED(0) plus the same open door. */
        const uint8_t explicit_zero[] = { 0x0A, 0x06, 0x0A, 0x02, 0x08, 0x01, 0x10, 0x00 };
        const uint8_t asleep_only[] = { 0x0A, 0x02, 0x18, 0x02 };
        pk_proto_vcsec_resp_t omitted_resp;

        expect(pk_proto_parse_vcsec_response(omitted, sizeof(omitted), &omitted_resp) &&
               omitted_resp.has_vehicle_status && !omitted_resp.has_lock_state &&
               omitted_resp.lock_state == PK_LOCK_READ_UNKNOWN &&
               omitted_resp.has_closure_statuses &&
               omitted_resp.closures[PK_CLOSURE_FRONT_LEFT] == PK_CLOSURE_OPEN,
               "closures-only omitted vehicleLockState is not decoded as UNLOCKED");
        expect(pk_proto_parse_vcsec_response(nested_door, sizeof(nested_door), &omitted_resp) &&
               omitted_resp.has_vehicle_status && !omitted_resp.has_lock_state &&
               omitted_resp.lock_state != PK_LOCK_READ_UNLOCKED &&
               omitted_resp.closures[PK_CLOSURE_FRONT_RIGHT] == PK_CLOSURE_OPEN,
               "closure field 2 is not vehicleLockState");
        expect(pk_proto_parse_vcsec_response(explicit_zero, sizeof(explicit_zero), &omitted_resp) &&
               omitted_resp.has_lock_state &&
               omitted_resp.lock_state == PK_LOCK_READ_UNLOCKED &&
               omitted_resp.closures[PK_CLOSURE_FRONT_LEFT] == PK_CLOSURE_OPEN,
               "explicit vehicleLockState 0 is UNLOCKED");
        expect(pk_proto_parse_vcsec_response(asleep_only, sizeof(asleep_only), &omitted_resp) &&
               omitted_resp.has_vehicle_status && omitted_resp.has_lock_state &&
               omitted_resp.lock_state == PK_LOCK_READ_UNLOCKED &&
               omitted_resp.sleep_status == 2,
               "asleep VehicleStatus with omitted field 2 is proto3 UNLOCKED");
    }
    {
        /* CarServer.Response { actionStatus(1) { result(1)=OK(0) },
         *   vehicleData(2) { drive_state(5) { shift_state(1) { P(2)={} }, speed(102)=0 } } }
         * Tag for field 102 varint: (102 << 3) | 0 = 816 = 0xB0 0x06
         */
        const uint8_t cs_bin[] = {
            0x0A, 0x02, 0x08, 0x00,
            0x12, 0x09, 0x2A, 0x07, 0x0A, 0x02, 0x12, 0x00, 0xB0, 0x06, 0x00
        };
        expect(pk_proto_parse_carserver_response(cs_bin, sizeof(cs_bin), &cs_resp),
               "parse CarServer Response");
        expect(cs_resp.has_action_status && cs_resp.result == 0 &&
               cs_resp.has_vehicle_data && cs_resp.has_drive_state &&
               cs_resp.shift == PK_SHIFT_P && cs_resp.speed_present && cs_resp.speed_mph == 0,
               "CarServer DriveState P and speed=0 decoded accurately");
    }
}

static void test_workflow_closure(void)
{
    pk_app_t app;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    expect(add_and_select(&app, VIN_A) >= 0, "add car A");
    expect(!app.connected && app.page == PK_PAGE_MAIN, "starts offline on MAIN");

    /* Short ● on offline MAIN immediately enters OFFLINE reconnect; double-click ● on
     * PK_PAGE_OFFLINE still opens PK_PAGE_CARS (and long ● on MAIN opens PK_PAGE_CARS). */
    (void)pk_app_button_edge(&app, 100, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 150, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_OFFLINE && app.reconnect.active && !app.keys.deadline_valid,
           "offline MAIN short-click enters OFFLINE immediately without 300ms wait");
    (void)pk_app_button_edge(&app, 250, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 300, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 400, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 450, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS, "offline page double-click opens CARS list");

    /* Navigate to PK_LIST_ADD while offline and press ● -> enters PK_PAGE_VIN */
    app.car_focus = PK_LIST_ADD;
    (void)pk_app_button_edge(&app, 700, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 750, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 750 + PK_DOUBLE_MS + 10);
    expect(app.page == PK_PAGE_VIN && app.ap, "offline select ADD enters VIN page");

    /* Press ▼ on PK_PAGE_VIN -> cancels AP and returns to PK_PAGE_CARS */
    (void)pk_app_button_edge(&app, 750 + PK_DOUBLE_MS + 100, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 750 + PK_DOUBLE_MS + 150, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && !app.ap, "down key on VIN cancels AP and returns to CARS");
}

static void test_nocar_double_click_via_adc_ladder(void)
{
    pk_app_t app;
    pk_btn_adapter_t btn;
    pk_ms_t t;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    pk_btn_adapter_init(&btn, &app);
    expect(app.vehicle == PK_VEHICLE_NONE && app.page == PK_PAGE_MAIN, "starts 0-car on MAIN");

    /* Single-click on middle ● (303 mV) via ADC ladder enters PK_PAGE_CARS immediately
     * on release confirmation without waiting 300 ms PK_DOUBLE_MS. */
    for (t = 100; t <= 260; t += 10) {
        int mv = (t >= 100 && t < 200) ? 303 : 3300;
        (void)pk_btn_adapter_feed_mv(&btn, t, mv, true);
        (void)pk_app_tick(&app, t);
    }
    expect(app.page == PK_PAGE_CARS && !app.keys.deadline_valid,
           "0-car single-click via ADC ladder enters CARS immediately on release");
}

static void test_batch_1_to_3_regressions(void)
{
    pk_app_t app;
    uint8_t pub[65];
    uint8_t wire[128];
    size_t wire_len;

    /* 1. pk_proto_encode_vcsec_add_key produces ToVCSECMessage (outer field 1 = unsignedMessage),
     *    NOT wrapped in UniversalMessage.RoutableMessage.
     */
    memset(pub, 0x22, sizeof(pub));
    pub[0] = 0x04;
    wire_len = pk_proto_encode_vcsec_add_key(pub, PK_PROTO_ROLE_DRIVER,
                                             PK_PROTO_KEY_FORM_UNKNOWN, wire, sizeof(wire));
    expect(wire_len > 70 && wire[0] == 0x0A, "AddKey starts with ToVCSECMessage.unsignedMessage (0x0A)");

    /* 2. pair_step == 2 must not deadlock when pair_unknown_form_supported == PK_CAP_UNKNOWN (c3f36cc). */
    {
        pk_ble_adapter_t ad;
        pk_app_init(&app, PK_VEHICLE_NONE, false);
        attach_radio(&app, &ad);
        app.ap = true;
        expect(pk_app_submit_vin(&app, VIN_A), "submit_vin succeeds");
        expect(pk_app_pair_start(&app, VIN_A, true, true), "pair_start enters step 1");
    }
    expect(app.pair_step == 1, "pair_step starts at 1");
    /* Step 1 -> Step 2 via DOT click */
    (void)pk_app_button_edge(&app, 100, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 150, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 150 + PK_DOUBLE_MS + 10);
    expect(app.pair_step == 2, "DOT click advances step 1 -> step 2");
    expect(app.caps.pair_unknown_form_supported == PK_CAP_UNKNOWN, "unknown form starts PK_CAP_UNKNOWN");
    /* Step 2 -> Step 3 via DOT click even when PK_CAP_UNKNOWN */
    (void)pk_app_button_edge(&app, 600, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 650, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 650 + PK_DOUBLE_MS + 10);
    expect(app.pair_step == 3, "pair_step == 2 advances to step 3 when unknown_form == PK_CAP_UNKNOWN");

    /* 3. Struct-parameter APIs (pk_app_lock_packet, pk_app_status_field, pk_app_pair_verify) */
    {
        pk_lock_packet_t lpkt = {
            .request_id = 0,
            .authenticated = false,
            .correlated = false,
            .adapter_verified = false,
            .lock = PK_LOCK_READ_LOCKED,
            .closures = NULL,
            .closures_complete = false,
            .complete = true,
        };
        pk_scope_t sc = pk_app_scope(&app);
        pk_status_input_t sin = {
            .request_id = 0,
            .scope = &sc,
            .name = "soc",
            .value = 80,
            .present = true,
            .sample_present = true,
            .sampled = 1100,
            .unit_verified = true,
            .clock_verified = false,
        };
        pk_pair_verify_t pv = {
            .request_id = 0,
            .vcsec_authenticated = true,
            .infotainment_authenticated = true,
            .key_matches = true,
            .role_driver = true,
            .identity_binding_verified = true,
        };
        expect(!pk_app_lock_packet(&app, &lpkt), "lock_packet rejects unwired/no-vehicle safely");
        expect(!pk_app_status_field(&app, &sin), "status_field rejects when not on STATUS page");
        expect(!pk_app_pair_verify(&app, &pv), "pair_verify rejects before step 4");
    }
}

static void test_deep_sleep_and_down_shortcut(void)
{
    pk_app_t app;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    expect(add_and_select(&app, VIN_A) >= 0, "add car A for deep sleep & shortcut");

    /* 1. Deep sleep gating */
    app.power = PK_POWER_COMFORT;
    app.awake = false;
    expect(pk_app_should_deep_sleep(&app),
           "comfort screen-off allows deep sleep");

    app.power = PK_POWER_ENDURANCE;
    app.awake = true;
    expect(!pk_app_should_deep_sleep(&app), "awake screen vetoes deep sleep");

    app.awake = false;
    expect(pk_app_should_deep_sleep(&app), "endurance + screen off allows deep sleep");

    app.connected = true;
    app.connected = false;

    app.ap = true;
    expect(!pk_app_should_deep_sleep(&app), "active AP vetoes deep sleep");
    app.ap = false;

    app.page = PK_PAGE_VIN;
    expect(!pk_app_should_deep_sleep(&app), "VIN page vetoes deep sleep");
    app.page = PK_PAGE_MAIN;

    app.page = PK_PAGE_PAIR;
    expect(!pk_app_should_deep_sleep(&app), "PAIR page vetoes deep sleep");
    app.page = PK_PAGE_MAIN;

    app.pair_radio_held = true;
    expect(!pk_app_should_deep_sleep(&app), "pair radio held vetoes deep sleep");
    app.pair_radio_held = false;

    app.has_pending = true;
    expect(!pk_app_should_deep_sleep(&app), "in-flight work vetoes deep sleep");
    app.has_pending = false;

    app.lock_alert_active = true;
    expect(!pk_app_should_deep_sleep(&app), "lock alert vetoes deep sleep");
    app.lock_alert_active = false;

    app.reconnect.active = true;
    expect(!pk_app_should_deep_sleep(&app), "active reconnect vetoes deep sleep");
    app.reconnect.active = false;

    /* 2. ▼ double-click MAIN <-> STATUS shortcut */
    app.awake = true;
    app.page = PK_PAGE_MAIN;
    (void)pk_app_button_edge(&app, 100, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 150, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN, "first ▼ tap stays on MAIN");
    (void)pk_app_button_edge(&app, 250, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 300, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN,
           "▼ no longer doubles as the status shortcut");

    (void)pk_app_button_edge(&app, 500, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 550, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN, "▼ keeps the page unchanged");
}

static void test_power_role_arbiter(void)
{
    pk_app_t app;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.now = 1000;
    app.awake = true;
    app.power = PK_POWER_COMFORT;
    expect(pk_power_role(&app) == PK_POWER_ROLE_ACTIVE, "power: awake is ACTIVE");
    expect(pk_power_screen_timeout(&app) == PK_SCREEN_MS, "power: active screen timeout");
    expect(pk_power_backlight_percent(&app) == app.brightness,
           "power: active uses user brightness");
    expect(!pk_power_should_deep_sleep(&app), "power: active never sleeps");

    app.awake = false;
    expect(pk_power_role(&app) == PK_POWER_ROLE_POCKET,
           "power: comfort screen-off is POCKET");
    expect(pk_power_should_deep_sleep(&app),
           "power: comfort screen-off may deep sleep");

    app.power = PK_POWER_ENDURANCE;
    expect(pk_power_role(&app) == PK_POWER_ROLE_POCKET,
           "power: endurance screen-off is POCKET");
    expect(pk_power_should_deep_sleep(&app), "power: pocket may deep sleep");
    expect(pk_power_policy(PK_POWER_ROLE_POCKET)->allow_deep_sleep,
           "power: pocket policy allows deep sleep");

    app.reconnect.active = true;
    app.power = PK_POWER_COMFORT;
    expect(pk_power_role(&app) == PK_POWER_ROLE_SCAN, "power: reconnect is SCAN");
    expect(!pk_power_should_deep_sleep(&app), "power: scan vetoes deep sleep");
    app.reconnect.active = false;

    app.moving = true;
    app.power = PK_POWER_ENDURANCE;
    expect(pk_power_role(&app) == PK_POWER_ROLE_DRIVE_KEEPALIVE,
           "power: moving is DRIVE_KEEPALIVE");
    expect(!pk_power_should_deep_sleep(&app), "power: drive vetoes deep sleep");
    app.moving = false;

    app.connected = false;

    app.desktop = true;
    app.power = PK_POWER_ENDURANCE;
    expect(pk_power_role(&app) == PK_POWER_ROLE_DESKTOP,
           "power: USB host is DESKTOP");
    expect(pk_power_screen_timeout(&app) == PK_SCREEN_MS,
           "power: desktop keeps full screen timeout");
    expect(!pk_power_should_deep_sleep(&app), "power: desktop vetoes deep sleep");
    app.desktop = false;

    app.ap = true;
    expect(pk_power_role(&app) == PK_POWER_ROLE_DESKTOP, "power: AP is DESKTOP");
    expect(!pk_power_should_deep_sleep(&app), "power: AP vetoes deep sleep");
    app.ap = false;

    app.low_battery = true;
    app.awake = false;
    app.power = PK_POWER_COMFORT;
    expect(pk_power_role(&app) == PK_POWER_ROLE_LOW_BATT,
           "power: low battery is its own role");
    expect(pk_power_screen_timeout(&app) == PK_LOW_BATT_SCREEN_MS,
           "power: low battery short screen");
    expect(pk_power_backlight_percent(&app) == PK_BRIGHTNESS_MIN,
           "power: low battery min backlight");
    expect(pk_power_should_deep_sleep(&app),
           "power: low battery screen-off may deep sleep");
    app.desktop = true;
    expect(!pk_power_should_deep_sleep(&app),
           "power: desktop still vetoes sleep under low battery");
    expect(pk_power_screen_timeout(&app) == PK_SCREEN_MS &&
           pk_power_backlight_percent(&app) == app.brightness,
           "power: desktop keeps full display under low battery");
    app.desktop = false;

    app.moving = true;
    expect(pk_power_role(&app) == PK_POWER_ROLE_LOW_BATT,
           "power: low battery outranks drive role");
    expect(!pk_power_should_deep_sleep(&app),
           "power: keepalive still vetoes sleep under low battery");
    expect(pk_power_screen_timeout(&app) == PK_SCREEN_MS,
           "power: drive keeps full screen timeout under low battery");
    expect(pk_power_backlight_percent(&app) == app.brightness,
           "power: drive keeps readable backlight under low battery");
    app.moving = false;

    app.lock_alert_active = true;
    expect(pk_power_backlight_percent(&app) == 100u,
           "power: lock alert forces full backlight");
    app.lock_alert_active = false;

    expect(pk_power_policy(PK_POWER_ROLE_COUNT) == NULL,
           "power: invalid role has no policy");
    expect(pk_power_policy(PK_POWER_ROLE_LOW_BATT)->allow_deep_sleep &&
           pk_power_policy(PK_POWER_ROLE_LOW_BATT)->min_backlight,
           "power: low battery policy sleeps after dimming");
}

static void test_power_low_battery_sequence(void)
{
    pk_app_t app;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.now = 1000;
    app.ap = true;
    app.reconnect.active = true;
    app.connected = true;
    app.awake = false;

    pk_app_battery(&app, true, 4, true);
    expect(app.low_battery, "low battery: state set");
    expect(!app.ap, "low battery: AP closed first");
    expect(!app.reconnect.active, "low battery: reconnect canceled");
    expect(app.message == PK_MSG_LOW_BATT, "low battery: user message");
    expect(pk_power_role(&app) == PK_POWER_ROLE_LOW_BATT,
           "low battery: role selected");
    expect(pk_power_backlight_percent(&app) == PK_BRIGHTNESS_MIN,
           "low battery: backlight floor");
    expect(pk_power_screen_timeout(&app) == PK_LOW_BATT_SCREEN_MS,
           "low battery: short screen timeout");
    expect(pk_power_should_deep_sleep(&app),
           "low battery: may deep sleep");
}

static void test_power_simulator(void)
{
    pk_power_estimate_t est;
    pk_power_phase_t one_hour_active[] = {
        { PK_POWER_ROLE_ACTIVE, 3600000u }
    };

    expect(pk_power_simulate(one_hour_active, 1u, 500u, &est),
           "sim: one-phase scenario runs");
    expect(est.avg_ua == 25000u, "sim: average current");
    expect(est.days_x100 == 83u, "sim: 500 mAh at 25 mA is about 0.83 day");

    expect(pk_power_common_car_estimate(500u, &est),
           "sim: common car scenario runs");
    expect(est.days_x100 >= 700u,
           "sim: common-car assumption reaches 7 days at 500 mAh (model)");
    expect(pk_power_role_current_ua(PK_POWER_ROLE_POCKET) <
           pk_power_role_current_ua(PK_POWER_ROLE_CONNECTED_IDLE),
           "sim: pocket is cheaper than connected idle");

    expect(!pk_power_simulate(NULL, 0u, 500u, &est),
           "sim: empty scenario rejected");
    expect(!pk_power_simulate(one_hour_active, 1u, 0u, &est),
           "sim: zero capacity rejected");
}

static void test_four_pillar_closures(void)
{
    pk_app_t app;
    pk_pair_verify_t pv = {
        .vcsec_authenticated = true,
        .infotainment_authenticated = true,
        .key_matches = true,
        .role_driver = true,
        .identity_binding_verified = true,
    };

    /* Pillar 1: first paired vehicle activates slot 0; second does not steal focus */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.now = 1000;
    expect(pk_app_enter_vin(&app), "enter vin for first car");
    expect(pk_app_submit_vin(&app, VIN_A), "submit VIN_A");
    expect(pk_app_pair_start(&app, VIN_A, true, true), "pair_start first car");
    expect(pk_app_pair_next(&app), "step 1 -> 2");
    expect(pk_app_pair_next(&app), "step 2 -> 3");
    expect(pk_app_pair_approve(&app, true, app.pair_id, true), "approve first car");
    expect(pk_app_pair_next(&app), "step 3 -> 4");
    pv.request_id = app.pair_id;
    expect(pk_app_pair_verify(&app, &pv), "verify first car");
    expect(app.vehicle == 0 && app.paired, "first paired car activates slot 0");

    /* Pillar 2: background vs manual reconnect page behavior */
    app.page = PK_PAGE_MAIN;
    app.connected = false;
    expect(pk_app_start_reconnect(&app, false), "background reconnect starts");
    expect(app.page == PK_PAGE_MAIN, "background reconnect keeps MAIN page");
    pk_app_cancel_reconnect(&app);
    expect(pk_app_start_reconnect(&app, true), "manual reconnect starts");
    expect(app.page == PK_PAGE_OFFLINE, "manual reconnect enters OFFLINE page");
    pk_app_cancel_reconnect(&app);

    /* Pillar 3: status timeout stays on STATUS, and connected short-click ● refreshes */
    app.connected = true;
    app.page = PK_PAGE_MAIN;
    pk_app_open_status(&app, PK_ORIGIN_DRIVING);
    expect(app.page == PK_PAGE_STATUS && app.has_pending, "status opened with pending read");
    (void)pk_app_tick(&app, app.pending.deadline + 10);
    expect(app.page == PK_PAGE_STATUS && !app.has_pending &&
               app.message == PK_MSG_STATUS_TIMEOUT,
           "status timeout stays on PK_PAGE_STATUS with timeout msg");
    {
        pk_ms_t t0 = app.now + 100;
        (void)pk_app_button_edge(&app, t0, PK_KEY_DOT, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, t0 + 50, PK_KEY_DOT, PK_EDGE_RELEASE);
        (void)pk_app_tick(&app, t0 + 50 + PK_DOUBLE_MS + 10);
    }
    expect(app.page == PK_PAGE_STATUS && app.has_pending &&
               strcmp(app.status_phase, "loading") == 0,
           "short-click ● on connected STATUS refreshes status read");
}

static void test_stable_branch_five_pillars(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;
    pk_closure_t closures[PK_CLOSURE_COUNT];
    int i;

    /* 1. VCSEC native direct unlock without Infotainment DriveState 2s lease */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "add VIN_A for native unlock");
    pk_app_set_connected(&app, true);
    app.now = 1000;
    expect(!app.has_grant, "no Infotainment grant initially");
    pk_app_vcsec_status(&app, true, PK_LOCK_READ_LOCKED);
    expect(pk_app_can_vcsec_unlock(&app),
           "explicit unlock is allowed when motion is unknown");
    expect(pk_app_primary(&app) == PK_ACTION_UNLOCK, "primary action becomes UNLOCK");
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1100), "commit native UNLOCK without Infotainment wake");
    expect(app.has_pending && app.pending.action == PK_ACTION_UNLOCK, "UNLOCK pending");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "UNLOCK accepted triggers VCSEC readback verify");
    expect(app.has_pending && app.pending.kind == PK_PENDING_UNLOCK_VERIFY,
           "pending UNLOCK_VERIFY");
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    expect(!app.has_pending && app.page == PK_PAGE_MAIN &&
               app.message == PK_MSG_CMD_ACCEPTED,
           "VCSEC readback confirms unlocked inline");

    /* 3. Low-battery (<=5%) stops background auto-reconnect/AP, allows emergency UNLOCK/LOCK & fast sleep */
    pk_app_battery(&app, true, 4, true);
    expect(!pk_app_enter_vin(&app), "low battery blocks SoftAP VIN portal");
    pk_app_set_connected(&app, false);
    expect(!app.reconnect.active, "low battery suppresses background auto-reconnect");
    expect(pk_app_start_reconnect(&app, true), "low battery allows manual emergency reconnect");
    pk_app_set_connected(&app, true);
    pk_app_vcsec_status(&app, true, PK_LOCK_READ_LOCKED);
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 2000), "low battery allows emergency UNLOCK");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true), "emergency UNLOCK accepted");
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    (void)pk_app_tick(&app, app.last_activity + PK_LOW_BATT_SCREEN_MS + 10);
    expect(!app.awake, "low battery sleeps rapidly after 5s");
    pk_app_battery(&app, true, 80, false);

    /* 4a. A dropped LOCK is unknown. Reconnect must not send it again. */
    app.awake = true;
    app.last_activity = app.now;
    pk_app_set_connected(&app, true);
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "commit LOCK");
    pk_app_set_connected(&app, false);
    expect(!app.has_pending && app.message == PK_MSG_LOCK_UNCONFIRMED,
           "LOCK drop ends unconfirmed and does not start a relay");
    pk_app_set_connected(&app, true);
    expect(!app.has_pending && app.message == PK_MSG_ALREADY_CONNECTED,
           "reconnect does not commit a second LOCK");
    pk_app_exit_wait(&app);

    /* 4b. Unclosed closure triggers lock_alert_active & stays awake */
    pk_app_set_connected(&app, true);
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "commit LOCK for closure alert test");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true), "start lock verify");
    for (i = 0; i < PK_CLOSURE_COUNT; i++) {
        closures[i] = PK_CLOSURE_CLOSED;
    }
    closures[PK_CLOSURE_FRONT_LEFT] = PK_CLOSURE_OPEN;
    {
        pk_lock_packet_t pkt = {
            .request_id = app.pending.id,
            .authenticated = true,
            .correlated = true,
            .adapter_verified = true,
            .lock = PK_LOCK_READ_LOCKED,
            .closures = closures,
            .closures_complete = true,
            .complete = true,
        };
        expect(pk_app_lock_packet(&app, &pkt), "lock verify packet processed");
    }
    expect(app.lock_alert_active && app.awake && strstr(app.message_extra, "前左未关") != NULL,
           "unclosed front-left door activates full-brightness red alert");
    (void)pk_app_tick(&app, app.last_activity + PK_LOW_BATT_SCREEN_MS + 10);
    expect(app.awake && app.lock_alert_active, "screen stays awake during alert notice window");
    pk_app_exit_wait(&app);

    /* 5. BLE slots full fast-fail + single-car skips redundant car selection */
    pk_app_ble_slots_full(&app);
    expect(app.message == PK_MSG_BLE_SLOTS_FULL && !app.reconnect.active,
           "NONCONN slots-full stops scan and sets prompt");
    /* 5. Connected MAIN double-tap no longer jumps to STATUS; first release fires
     *    primary immediately and STATUS is entered via long-● -> CARS -> PK_LIST_STATUS. */
    app.page = PK_PAGE_MAIN;
    app.connected = true;
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    {
        pk_ms_t t0 = app.now + 100;
        (void)pk_app_button_edge(&app, t0, PK_KEY_DOT, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, t0 + 40, PK_KEY_DOT, PK_EDGE_RELEASE);
        expect(app.page == PK_PAGE_MAIN && app.has_pending &&
               app.pending.kind == PK_PENDING_COMMAND && app.pending.action == PK_ACTION_LOCK &&
               !app.keys.deadline_valid,
               "connected MAIN single-click commits LOCK immediately on release");
        (void)pk_app_button_edge(&app, t0 + 120, PK_KEY_DOT, PK_EDGE_PRESS);
        expect(app.page == PK_PAGE_MAIN && app.message == PK_MSG_BUSY_NO_QUEUE,
               "second rapid press on MAIN stays rejected while busy, not opening STATUS");
        (void)pk_app_button_edge(&app, t0 + 160, PK_KEY_DOT, PK_EDGE_RELEASE);
    }
}

static void test_real_vehicle_ux_and_park_fixes(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "add VIN_A");
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;

    /* 1. Flash & Honk work without Infotainment park lease when not moving */
    expect(pk_app_guard(&app, PK_ACTION_FLASH, NULL) == NULL,
           "FLASH allowed without park lease when stationary");
    expect(pk_app_guard(&app, PK_ACTION_HONK, NULL) == NULL,
           "HONK allowed without park lease when stationary");

    /* 2. Omitted speed is not zero. A present 0 with P qualifies for 60s. */
    expect(pk_app_request_qualification(&app, false, false), "start qualification");
    {
        pk_qualify_sample_t s = {
            .request_id = app.pending.id,
            .scope = app.pending.scope,
            .shift = PK_SHIFT_P,
            .speed_present = false,
            .speed_float_present = false,
            .sample_present = true,
            .sample = app.now,
            .clock_verified = true,
            .adapter_verified = true,
        };
        expect(!pk_app_qualification_result(&app, &s),
               "proto3 omitted speed is not a stopped proof");
    }
    expect(!pk_app_parked(&app), "omitted speed leaves park unproven");
    expect(pk_app_request_qualification(&app, false, false), "retry qualification");
    {
        pk_qualify_sample_t s = {
            .request_id = app.pending.id,
            .scope = app.pending.scope,
            .shift = PK_SHIFT_P,
            .speed_present = true,
            .speed = 0,
            .sample_present = true,
            .sample = app.now,
            .clock_verified = true,
            .adapter_verified = true,
        };
        expect(pk_app_qualification_result(&app, &s),
               "present zero speed with P qualifies as parked");
    }
    expect(pk_app_parked(&app), "parked lease active immediately");
    pk_app_tick(&app, app.now + 10000);
    expect(pk_app_parked(&app), "parked lease survives 10s (< 60s)");

    /* 3. Clean LOCK with omitted closureStatuses does NOT trigger red alert & auto-returns to MAIN */
    app.page = PK_PAGE_MAIN;
    app.vcsec_status_valid = false;
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "commit LOCK");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "LOCK accepted -> start verify");
    {
        pk_closure_t cls[PK_CLOSURE_COUNT] = {0};
        pk_lock_packet_t pkt = {
            .request_id = app.pending.id,
            .authenticated = true,
            .correlated = true,
            .adapter_verified = true,
            .lock = PK_LOCK_READ_LOCKED,
            .closures = cls,
            .closures_complete = false,
            .complete = true,
        };
        expect(pk_app_lock_packet(&app, &pkt), "lock verify packet accepted");
    }
    expect(!app.lock_alert_active && app.page == PK_PAGE_MAIN &&
               !app.result_auto_return && app.message == PK_MSG_LOCK_CONFIRMED,
           "confirmed clean LOCK stays inline on MAIN with no alert");
    pk_app_primary(&app);
    expect(pk_app_primary(&app) == PK_ACTION_UNLOCK,
           "clean LOCK leaves UNLOCK as primary action");
}

static void test_park_requires_explicit_p(void)
{
    static const pk_shift_t bad_shifts[] = { PK_SHIFT_ABSENT, PK_SHIFT_INVALID };
    size_t i;

    for (i = 0; i < sizeof(bad_shifts) / sizeof(bad_shifts[0]); i++) {
        pk_app_t app;
        pk_ble_adapter_t ad;
        pk_qualify_sample_t s;

        pk_app_init(&app, PK_VEHICLE_NONE, false);
        attach_radio(&app, &ad);
        expect(add_and_select(&app, VIN_A) >= 0, "park gate: add VIN_A");
        pk_app_set_connected(&app, true);
        pk_app_tick(&app, 1000);
        app.awake = true;

        expect(pk_app_request_qualification(&app, false, false),
               "park gate: start qualification");
        memset(&s, 0, sizeof(s));
        s.request_id = app.pending.id;
        s.scope = app.pending.scope;
        s.shift = bad_shifts[i];
        s.speed_present = true;
        s.speed = 0;
        s.sample_present = true;
        s.sample = app.now;
        s.clock_verified = true;
        s.adapter_verified = true;

        expect(!pk_app_qualification_result(&app, &s),
               "shift absent/invalid must not qualify as parked");
        expect(!pk_app_parked(&app), "park gate stays closed for unknown shift");
    }
}

static size_t build_session_info(uint8_t *out, size_t cap,
                                 const uint8_t vehicle_pub[PK_PROTO_PUBKEY_LEN],
                                 uint32_t counter,
                                 const uint8_t epoch[PK_PROTO_EPOCH_LEN],
                                 uint32_t clock_time)
{
    size_t pos = 0;

    if (!out || !vehicle_pub || !epoch ||
        cap < 2u + 2u + PK_PROTO_PUBKEY_LEN + 2u + PK_PROTO_EPOCH_LEN + 5u) {
        return 0;
    }
    out[pos++] = 0x08; /* counter (test values stay < 128) */
    out[pos++] = (uint8_t)counter;
    out[pos++] = 0x12; /* public key */
    out[pos++] = PK_PROTO_PUBKEY_LEN;
    memcpy(out + pos, vehicle_pub, PK_PROTO_PUBKEY_LEN);
    pos += PK_PROTO_PUBKEY_LEN;
    out[pos++] = 0x1A; /* epoch */
    out[pos++] = PK_PROTO_EPOCH_LEN;
    memcpy(out + pos, epoch, PK_PROTO_EPOCH_LEN);
    pos += PK_PROTO_EPOCH_LEN;
    out[pos++] = 0x25; /* clock_time fixed32 */
    out[pos++] = (uint8_t)(clock_time & 0xFFu);
    out[pos++] = (uint8_t)((clock_time >> 8) & 0xFFu);
    out[pos++] = (uint8_t)((clock_time >> 16) & 0xFFu);
    out[pos++] = (uint8_t)((clock_time >> 24) & 0xFFu);
    return pos;
}

static bool apply_session_info(pk_session_ctx_t *ctx, pk_proto_session_t *sess,
                               const uint8_t priv_a[PK_PROTO_PRIVKEY_LEN],
                               const uint8_t vehicle_pub[PK_PROTO_PUBKEY_LEN],
                               const uint8_t session_key[PK_PROTO_SESSION_KEY_LEN],
                               uint32_t counter, uint32_t clock_time,
                               const uint8_t epoch[PK_PROTO_EPOCH_LEN],
                               const uint8_t request_uuid[PK_PROTO_UUID_LEN],
                               bool has_request_uuid,
                               const uint8_t challenge[PK_PROTO_UUID_LEN],
                               int slot, pk_ms_t now)
{
    uint8_t info[128];
    uint8_t tag[32];
    size_t info_len;
    pk_proto_routable_t rmsg;
    pk_session_apply_t in;
    pk_proto_session_info_msg_t msg;

    info_len = build_session_info(info, sizeof(info), vehicle_pub, counter, epoch, clock_time);
    if (info_len == 0) {
        return false;
    }
    msg = (pk_proto_session_info_msg_t){
        .vin              = VIN_A,
        .challenge        = challenge,
        .challenge_len    = PK_PROTO_UUID_LEN,
        .encoded_info     = info,
        .encoded_info_len = info_len,
    };
    if (!pk_proto_session_info_tag_compute(session_key, &msg, tag)) {
        return false;
    }
    memset(&rmsg, 0, sizeof(rmsg));
    if (info_len > sizeof(rmsg.session_info_bytes)) {
        return false;
    }
    rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
    rmsg.has_session_info = true;
    memcpy(rmsg.session_info_bytes, info, info_len);
    rmsg.session_info_len = info_len;
    rmsg.has_session_info_tag = true;
    memcpy(rmsg.session_info_tag, tag, sizeof(tag));
    rmsg.session_info_tag_len = sizeof(tag);
    if (has_request_uuid) {
        rmsg.has_request_uuid = true;
        memcpy(rmsg.request_uuid, request_uuid, PK_PROTO_UUID_LEN);
    }
    in = (pk_session_apply_t){
        .slot    = slot,
        .domain  = PK_PROTO_DOMAIN_VEHICLE_SECURITY,
        .vin     = VIN_A,
        .privkey = priv_a,
        .rmsg    = &rmsg,
        .now_ms  = now,
        .session_now_ms = now,
    };
    return pk_session_apply(ctx, &in, sess);
}

static void test_session_core_attribution_and_resync(void)
{
    uint8_t priv_a[32], pub_a[65];
    uint8_t priv_b[32], pub_b[65];
    uint8_t priv_b2[32], pub_b2[65];
    uint8_t key_ab[16], key_ab2[16];
    uint8_t seed[32];
    uint8_t epoch[16], epoch2[16];
    uint8_t hs_uuid[16], req_uuid[16], wrong_uuid[16];
    pk_session_ctx_t ctx;
    pk_proto_session_t sess;
    pk_proto_routable_t rmsg;
    int i;

    for (i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(i + 1);
    }
    expect(pk_proto_p256_keygen(priv_a, pub_a, seed), "session: client keygen");
    for (i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(0xA0 + i);
    }
    expect(pk_proto_p256_keygen(priv_b, pub_b, seed), "session: vehicle keygen");
    for (i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(0x40 + i);
    }
    expect(pk_proto_p256_keygen(priv_b2, pub_b2, seed), "session: second vehicle keygen");
    expect(pk_proto_ecdh_derive_session_key(priv_a, pub_b, key_ab),
           "session: ECDH client/vehicle");
    expect(pk_proto_ecdh_derive_session_key(priv_a, pub_b2, key_ab2),
           "session: ECDH client/second vehicle");
    for (i = 0; i < 16; i++) {
        epoch[i] = (uint8_t)(0x10 + i);
        epoch2[i] = (uint8_t)(0x80 + i);
        hs_uuid[i] = (uint8_t)(0x30 + i);
        req_uuid[i] = (uint8_t)(0x50 + i);
        wrong_uuid[i] = (uint8_t)(0x70 + i);
    }

    /* 1. A recent handshake UUID can authenticate an unattributed SessionInfo. */
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                              epoch, req_uuid, false, hs_uuid, 1, 1100),
           "session: handshake UUID applies SessionInfo");
    expect(sess.valid && sess.counter == 10 && sess.clock_time == 1000,
           "session: state populated on apply");
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                               epoch, req_uuid, false, hs_uuid, 1, 1200),
           "session: handshake is consumed after apply");

    /* 2. Wrong UUID, stale challenge and wrong slot are rejected. */
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                               epoch, wrong_uuid, true, wrong_uuid, 1, 1100),
           "session: unknown request UUID rejected");
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                              epoch, hs_uuid, false, hs_uuid, 1, 1100),
           "session: rejected attribution keeps the handshake");
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                               epoch, hs_uuid, false, hs_uuid, 1, 5000),
           "session: stale handshake rejected");
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                               epoch, hs_uuid, false, hs_uuid, 2, 1100),
           "session: handshake bound to slot");

    /* 3. Signed request UUID may authenticate; unsigned may only correlate. */
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 1000);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                              epoch, req_uuid, true, req_uuid, 1, 1100),
           "session: signed request UUID applies SessionInfo");
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                               epoch, req_uuid, true, req_uuid, 1, 1150),
           "session: signed challenge is one-shot");
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 1000);
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, wrong_uuid, false, 1100);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                              epoch, req_uuid, true, req_uuid, 1, 1200),
           "session: unsigned probe does not erase signed challenge");
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, false, 1000);
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                               epoch, req_uuid, true, req_uuid, 1, 1100),
           "session: unsigned request UUID cannot authenticate SessionInfo");

    /* 4. Reply correlation uses the last request for this slot/domain. */
    pk_session_init(&ctx);
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 1000);
    memset(&rmsg, 0, sizeof(rmsg));
    rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
    rmsg.has_request_uuid = true;
    memcpy(rmsg.request_uuid, req_uuid, PK_PROTO_UUID_LEN);
    expect(pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: matching request UUID correlates");
    rmsg.has_request_uuid = false;
    expect(pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: absent request UUID correlates to live request");
    rmsg.has_request_uuid = true;
    memcpy(rmsg.request_uuid, wrong_uuid, PK_PROTO_UUID_LEN);
    expect(!pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: wrong request UUID rejected");
    memcpy(rmsg.request_uuid, req_uuid, PK_PROTO_UUID_LEN);
    expect(!pk_session_correlate(&ctx, 2, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: correlation bound to slot");
    rmsg.from_domain = PK_PROTO_DOMAIN_INFOTAINMENT;
    expect(!pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: correlation bound to domain");
    rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
    memcpy(rmsg.request_uuid, req_uuid, PK_PROTO_UUID_LEN);
    rmsg.has_request_uuid = true;
    expect(pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: correlation restored after domain check");

    /* 5. Resync faults drop session and attribution; a fresh SessionInfo wins. */
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                              epoch, req_uuid, false, hs_uuid, 1, 1100),
           "session: prepare fault session");
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 1100);
    expect(pk_session_clear_on_fault(&ctx, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &sess,
                                     PK_PROTO_FAULT_INCORRECT_EPOCH, false),
           "session: resync fault clears session");
    expect(!sess.valid, "session: cleared session invalid");
    expect(!pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: resync fault clears attribution");

    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                              epoch, req_uuid, false, hs_uuid, 1, 1100),
           "session: prepare fresh-session fault");
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 2000);
    expect(!pk_session_clear_on_fault(&ctx, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &sess,
                                      PK_PROTO_FAULT_INCORRECT_EPOCH, true),
           "session: fresh SessionInfo keeps session");
    expect(sess.valid, "session: fresh session remains valid");
    expect(!pk_session_handshake_recent(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                        2000, 4000),
           "session: fault clears handshake even with fresh session");

    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 2000);
    expect(!pk_session_clear_on_fault(&ctx, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &sess,
                                      PK_PROTO_FAULT_BUSY, false),
           "session: busy is not a resync fault");
    expect(sess.valid, "session: busy keeps session");
    expect(pk_session_clear_on_fault(&ctx, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &sess,
                                     PK_PROTO_FAULT_UNKNOWN_KEY, false),
           "session: key fault clears session");
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    sess.valid = true;
    expect(pk_session_clear_on_fault(&ctx, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &sess,
                                     PK_PROTO_FAULT_INSUFFICIENT_PRIVILEGES, false),
           "session: privilege fault clears session");
    sess.valid = true;
    expect(pk_session_clear_on_fault(&ctx, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &sess,
                                     PK_PROTO_FAULT_REQUIRES_RESPONSE_ENCRYPTION, false),
           "session: response-encryption fault clears session");

    /* 6. Epoch/counter monotonicity and public-key replacement. */
    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 1000,
                              epoch, req_uuid, false, hs_uuid, 1, 1100),
           "session: counter baseline");
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1200);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 9, 1100,
                              epoch, req_uuid, false, hs_uuid, 1, 1300),
           "session: lower counter accepted without regression");
    expect(sess.counter == 10, "session: counter never regresses");
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1400);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 1, 1200,
                              epoch2, req_uuid, false, hs_uuid, 1, 1500),
           "session: new epoch accepted");
    expect(sess.counter == 1, "session: new epoch resets counter");
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1600);
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b2, key_ab2, 2, 1300,
                               epoch2, req_uuid, false, hs_uuid, 1, 1700),
           "session: vehicle public-key replacement rejected");
    expect(sess.valid && memcmp(sess.vehicle_pubkey, pub_b, PK_PROTO_PUBKEY_LEN) == 0,
           "session: rejected replacement keeps old key and validity");

    memset(&sess, 0, sizeof(sess));
    memcpy(sess.epoch, epoch, PK_PROTO_EPOCH_LEN);
    memcpy(sess.vehicle_pubkey, pub_b, PK_PROTO_PUBKEY_LEN);
    sess.valid = false;
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1800);
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b2, key_ab2, 2, 1300,
                               epoch2, req_uuid, false, hs_uuid, 1, 1900),
           "session: rejected replacement on empty validity");
    expect(!sess.valid, "session: rejection does not set valid");

    /* 7. A dropped link forgets attribution but keeps the stored session. */
    pk_session_init(&ctx);
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 1000);
    pk_session_on_disconnect(&ctx, 1);
    expect(!pk_session_handshake_recent(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                        1100, 4000),
           "session: disconnect clears handshake");
    expect(!pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: disconnect clears request attribution");

    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 1000);
    pk_session_on_disconnect(&ctx, PK_VEHICLE_NONE);
    expect(!pk_session_handshake_recent(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                        1100, 4000),
           "session: disconnect-all clears handshake");
    expect(!pk_session_correlate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg),
           "session: disconnect-all clears attribution");
}

static void test_session_fault_gate(void)
{
    uint8_t uuid[16], route[16], wrong_route[16];
    pk_session_ctx_t ctx;
    pk_proto_routable_t rmsg;
    int i;

    for (i = 0; i < 16; i++) {
        uuid[i] = (uint8_t)(0x20 + i);
        route[i] = (uint8_t)(0x40 + i);
        wrong_route[i] = (uint8_t)(0x60 + i);
    }
    memset(&rmsg, 0, sizeof(rmsg));
    rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
    rmsg.has_request_uuid = true;
    memcpy(rmsg.request_uuid, uuid, sizeof(uuid));
    rmsg.has_to_routing_addr = true;
    memcpy(rmsg.to_routing_addr, route, sizeof(route));

    pk_session_init(&ctx);
    expect(pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                 1000, 1000, true, 1, 2000, uuid, route,
                                 PK_ACTION_STATUS_READ,
                                 PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: live matching txn accepted");
    expect(!pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                  3000, 3000, true, 1, 2000, uuid, route,
                                  PK_ACTION_STATUS_READ,
                                  PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: expired txn rejected");
    expect(!pk_session_fault_gate(&ctx, 2, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                  1000, 1000, true, 1, 2000, uuid, route,
                                  PK_ACTION_STATUS_READ,
                                  PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: wrong txn slot rejected");
    memcpy(rmsg.request_uuid, wrong_route, sizeof(uuid));
    expect(!pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                  1000, 1000, true, 1, 2000, uuid, route,
                                  PK_ACTION_STATUS_READ,
                                  PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: wrong txn UUID rejected");
    memcpy(rmsg.request_uuid, uuid, sizeof(uuid));
    expect(pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                 1000, 1000, true, 1, 2000, uuid, route,
                                 PK_ACTION_STATUS_READ,
                                 PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, true),
           "gate: fresh session accepted");

    /* No-UUID status fault25 needs the txn routing address. */
    rmsg.has_request_uuid = false;
    expect(pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                 1000, 1000, true, 1, 2000, uuid, route,
                                 PK_ACTION_STATUS_READ,
                                 PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: matching routing address attributes uuidless fault25");
    expect(!pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                  1000, 1000, true, 1, 2000, uuid, wrong_route,
                                  PK_ACTION_STATUS_READ,
                                  PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: wrong routing address rejected");
    rmsg.has_to_routing_addr = false;
    expect(!pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                  1000, 1000, true, 1, 2000, uuid, route,
                                  PK_ACTION_STATUS_READ,
                                  PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: absent routing address cannot attribute uuidless fault25");

    /* A live handshake can attribute a no-UUID fault without an active txn. */
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, uuid, 1000);
    expect(pk_session_fault_gate(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, &rmsg,
                                 1000, 1100, false, 1, 0, uuid, route,
                                 PK_ACTION_STATUS_READ,
                                 PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false),
           "gate: live handshake attributes no-UUID fault");
}

static void test_session_sync_timestamp(void)
{
    uint8_t priv_a[32], pub_a[65], priv_b[32], pub_b[65];
    uint8_t key_ab[16], seed[32], epoch[16], uuid[16];
    uint8_t info[128], tag[32];
    size_t info_len;
    pk_proto_session_info_msg_t msg;
    pk_proto_routable_t rmsg;
    pk_session_apply_t in;
    pk_session_ctx_t ctx;
    pk_proto_session_t sess;
    int i;

    for (i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(i + 3);
    }
    expect(pk_proto_p256_keygen(priv_a, pub_a, seed), "sync: client keygen");
    for (i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(0x90 + i);
    }
    expect(pk_proto_p256_keygen(priv_b, pub_b, seed), "sync: vehicle keygen");
    expect(pk_proto_ecdh_derive_session_key(priv_a, pub_b, key_ab), "sync: ECDH");
    for (i = 0; i < 16; i++) {
        epoch[i] = (uint8_t)(0x20 + i);
        uuid[i] = (uint8_t)(0x60 + i);
    }
    info_len = build_session_info(info, sizeof(info), pub_b, 10, epoch, 1000);
    expect(info_len > 0, "sync: build SessionInfo");
    msg = (pk_proto_session_info_msg_t){
        .vin = VIN_A,
        .challenge = uuid,
        .challenge_len = PK_PROTO_UUID_LEN,
        .encoded_info = info,
        .encoded_info_len = info_len,
    };
    expect(pk_proto_session_info_tag_compute(key_ab, &msg, tag), "sync: compute tag");
    memset(&rmsg, 0, sizeof(rmsg));
    expect(info_len <= sizeof(rmsg.session_info_bytes), "sync: info_len fits");
    rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
    rmsg.has_session_info = true;
    memcpy(rmsg.session_info_bytes, info, info_len);
    rmsg.session_info_len = info_len;
    rmsg.has_session_info_tag = true;
    memcpy(rmsg.session_info_tag, tag, sizeof(tag));
    rmsg.session_info_tag_len = sizeof(tag);

    pk_session_init(&ctx);
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, uuid, 1000);
    memset(&sess, 0, sizeof(sess));
    in = (pk_session_apply_t){
        .slot = 1,
        .domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY,
        .vin = VIN_A,
        .privkey = priv_a,
        .rmsg = &rmsg,
        .now_ms = 1100,
        .session_now_ms = 900,
    };
    expect(pk_session_apply(&ctx, &in, &sess), "sync: apply SessionInfo");
    expect(sess.sync_local_ms == 900 && sess.clock_time == 1000,
           "sync: app watermark stored separately from challenge time");
}

static void test_session_fault_attribution(void)
{
    uint8_t hs_uuid[16], req_uuid[16], wrong_uuid[16];
    pk_session_ctx_t ctx;
    pk_proto_routable_t rmsg;
    int i;

    for (i = 0; i < 16; i++) {
        hs_uuid[i] = (uint8_t)(0x10 + i);
        req_uuid[i] = (uint8_t)(0x40 + i);
        wrong_uuid[i] = (uint8_t)(0x80 + i);
    }
    memset(&rmsg, 0, sizeof(rmsg));
    rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
    rmsg.has_request_uuid = true;
    memcpy(rmsg.request_uuid, hs_uuid, PK_PROTO_UUID_LEN);

    pk_session_init(&ctx);
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                    &rmsg, 1100),
           "fault: handshake UUID correlates");
    memcpy(rmsg.request_uuid, wrong_uuid, PK_PROTO_UUID_LEN);
    expect(!pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                     &rmsg, 1100),
           "fault: wrong UUID rejected");
    memcpy(rmsg.request_uuid, hs_uuid, PK_PROTO_UUID_LEN);
    expect(!pk_session_fault_matches(&ctx, 2, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                     &rmsg, 1100),
           "fault: wrong slot rejected");
    rmsg.from_domain = PK_PROTO_DOMAIN_INFOTAINMENT;
    expect(!pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                     &rmsg, 1100),
           "fault: wrong domain rejected");
    rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
    expect(!pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                     &rmsg, 5001),
           "fault: stale handshake rejected");

    rmsg.has_request_uuid = false;
    expect(pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                    &rmsg, 1100),
           "fault: no UUID can use a live handshake");

    pk_session_init(&ctx);
    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, req_uuid, true, 1000);
    rmsg.has_request_uuid = true;
    memcpy(rmsg.request_uuid, req_uuid, PK_PROTO_UUID_LEN);
    expect(pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                    &rmsg, 1100),
           "fault: signed request UUID correlates");
    rmsg.has_request_uuid = false;
    expect(!pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                     &rmsg, 1100),
           "fault: no UUID cannot use a command request");

    pk_session_note_request(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, wrong_uuid, false, 1200);
    rmsg.has_request_uuid = true;
    memcpy(rmsg.request_uuid, req_uuid, PK_PROTO_UUID_LEN);
    expect(!pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                     &rmsg, 1300),
           "fault: old signed fault is stale after an unsigned probe");
    memcpy(rmsg.request_uuid, wrong_uuid, PK_PROTO_UUID_LEN);
    expect(pk_session_fault_matches(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY,
                                    &rmsg, 1300),
           "fault: current unsigned request correlates");
}

static void test_session_and_fault_contract(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;
    pk_proto_session_t sess;

    expect(pk_proto_fault_needs_resync(PK_PROTO_FAULT_INVALID_SIGNATURE) &&
           pk_proto_fault_needs_resync(PK_PROTO_FAULT_INVALID_COUNTER) &&
           pk_proto_fault_needs_resync(PK_PROTO_FAULT_INCORRECT_EPOCH) &&
           pk_proto_fault_needs_resync(PK_PROTO_FAULT_TIME_EXPIRED) &&
           pk_proto_fault_needs_resync(PK_PROTO_FAULT_TTL_TOO_LONG) &&
           pk_proto_fault_needs_resync(PK_PROTO_FAULT_REPEATED_COUNTER),
           "resync-able faults classified");
    expect(pk_proto_fault_is_key_error(PK_PROTO_FAULT_UNKNOWN_KEY) &&
           pk_proto_fault_is_key_error(PK_PROTO_FAULT_INACTIVE_KEY) &&
           pk_proto_fault_is_key_error(PK_PROTO_FAULT_INVALID_KEY_HANDLE),
           "key faults classified");
    expect(!pk_proto_fault_needs_resync(PK_PROTO_FAULT_INSUFFICIENT_PRIVILEGES),
           "privilege fault is not a session resync");

    memset(&sess, 0, sizeof(sess));
    sess.valid = true;
    sess.counter = 9;
    pk_proto_session_clear(&sess);
    expect(!sess.valid && sess.counter == 0, "session clear drops validity/counter");

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "fault: add VIN_A");
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.vcsec_status_valid = true;
    app.vcsec_lock_state = PK_LOCK_READ_LOCKED;
    app.page = PK_PAGE_MAIN;

    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "fault: commit LOCK");
    expect(app.has_pending && app.busy, "fault: LOCK pending");
    pk_app_protocol_fault(&app, PK_PROTO_FAULT_INCORRECT_EPOCH, true);
    expect(!app.has_pending && !app.busy && app.page == PK_PAGE_RESULT,
           "fault clears pending and lands on RESULT");
    expect(app.message == PK_MSG_AUTH_UNCONFIRMED, "resync fault surfaces auth-unconfirmed");
    expect(!app.vcsec_status_valid, "fault invalidates stale VCSEC snapshot");

    pk_app_protocol_fault(&app, PK_PROTO_FAULT_UNKNOWN_KEY, true);
    expect(app.message == PK_MSG_NEED_APPROVAL, "unknown key asks for re-authorization");
}


static void test_direct_toggle_inline_feedback(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;
    pk_closure_t cls[PK_CLOSURE_COUNT];

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "toggle: add VIN_A");
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.page = PK_PAGE_SETTINGS;
    memset(&app.grant, 0, sizeof(app.grant));
    app.has_grant = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.until = app.now + 60000;
    app.grant.received = app.now;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.speed_present = true;

    app.caps.sentry_known = true;
    app.caps.sentry_armed = false;
    expect(!pk_app_activate_setting(&app, PK_SETTING_SENTRY) &&
           app.page == PK_PAGE_SETTINGS && app.edit_open &&
           app.edit_key == PK_SETTING_SENTRY &&
           app.draft.bool_enabled == PK_CAP_UNKNOWN,
           "sentry opens edit mode instead of blind toggle");
    app.draft.bool_enabled = PK_CAP_YES;
    expect(pk_app_save_editor(&app), "sentry saves explicit enable");
    expect(app.has_pending && app.pending.action == PK_ACTION_SET_SENTRY &&
           app.draft.bool_enabled == PK_CAP_YES,
           "sentry target is explicit enable");

    app.has_pending = false;
    app.busy = false;
    app.page = PK_PAGE_SETTINGS;
    memset(&app.pending, 0, sizeof(app.pending));
    pk_ble_release_in_flight(&app);
    memset(&app.grant, 0, sizeof(app.grant));
    app.has_grant = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.until = app.now + 60000;
    app.grant.received = app.now;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.speed_present = true;

    app.caps.port_open = PK_CAP_YES;
    expect(!pk_app_activate_setting(&app, PK_SETTING_PORT) &&
           app.page == PK_PAGE_SETTINGS && app.edit_open &&
           app.edit_key == PK_SETTING_PORT &&
           app.draft.bool_enabled == PK_CAP_UNKNOWN && !app.has_pending,
           "port opens explicit OPEN/CLOSE selector instead of blind toggle");

    app.has_pending = false;
    app.busy = false;
    app.page = PK_PAGE_MAIN;
    memset(&app.pending, 0, sizeof(app.pending));
    pk_ble_release_in_flight(&app);
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "commit LOCK");
    expect(app.page == PK_PAGE_MAIN, "LOCK keeps main page (no WAIT)");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "LOCK accepted starts verify");
    expect(app.page == PK_PAGE_MAIN && app.pending.kind == PK_PENDING_LOCK_VERIFY,
           "verify stays inline");
    memset(cls, 0, sizeof(cls));
    {
        pk_lock_packet_t pkt = {
            .request_id = app.pending.id,
            .authenticated = true,
            .correlated = true,
            .adapter_verified = true,
            .lock = PK_LOCK_READ_LOCKED,
            .closures = cls,
            .closures_complete = true,
            .complete = true,
        };
        expect(pk_app_lock_packet(&app, &pkt), "clean LOCK verified");
    }
    expect(app.page == PK_PAGE_MAIN && !app.lock_alert_active &&
           app.message == PK_MSG_LOCK_CONFIRMED,
           "clean LOCK result stays inline");
}

static pk_ble_frame_t g_cap_frame;
static int g_cap_writes;
static pk_err_t g_cap_write_rc = PK_OK;

static bool fake_has_session(void *ctx, int slot, pk_domain_t domain)
{
    (void)ctx;
    (void)slot;
    (void)domain;
    return true;
}

static uint16_t g_test_mtu = 247;

static bool fake_get_mtu(void *ctx, uint16_t *out)
{
    (void)ctx;
    if (!out) {
        return false;
    }
    *out = g_test_mtu;
    return true;
}

static pk_err_t capture_write(void *ctx, const pk_ble_frame_t *frame)
{
    (void)ctx;
    g_cap_frame = *frame;
    g_cap_writes++;
    return g_cap_write_rc;
}

static void test_check_before_act_and_lease_origin(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;
    pk_qualify_sample_t s;
    uint8_t expected[64];
    size_t expected_len;

    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "add VIN_A for precheck");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;

    intent = pk_app_make_intent(&app, PK_ACTION_FRUNK_OPEN);
    expect(pk_app_commit(&app, &intent, app.now),
           "park-gated gesture with no grant starts a check instead of refusing");
    expect(app.has_deferred && app.pending.kind == PK_PENDING_QUALIFICATION,
           "gesture is frozen behind exactly one qualification read");
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_GET_QUALIFICATION,
           "only the drive-state read is sent");

    expected_len = pk_proto_encode_status_section(2, expected, sizeof(expected));
    expect(expected_len == g_cap_frame.payload_len &&
           memcmp(expected, g_cap_frame.payload, expected_len) == 0,
           "qualification reads one DriveState section, not a combined batch");

    s = (pk_qualify_sample_t){
        .request_id = app.pending.id,
        .scope = app.pending.scope,
        .shift = PK_SHIFT_P,
        .speed_present = true,
        .speed = 0,
        .sample_present = true,
        .sample = (int64_t)app.now - 1000,
        .clock_verified = true,
        .adapter_verified = true,
    };
    expect(pk_app_qualification_result(&app, &s),
           "a recent section timestamp proves P");
    expect(app.grant.until == app.now + PK_PARK_LEASE_MS,
           "grant lease starts at receipt, not at the section timestamp");
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_FRUNK_OPEN,
           "the frozen gesture is replayed after P is proven");
}


static void test_check_before_act_from_side_and_settings(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_qualify_sample_t s;
    pk_ms_t t;

    /* Side-key frunk: the gesture must start the check, not be refused by a
     * pre-commit guard. */
    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "side precheck: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.page = PK_PAGE_MAIN;

    (void)pk_side_press(&app, PK_KEY_UP, app.now);
    t = app.now + PK_DANGER_HOLD_MS + 1;
    pk_app_tick(&app, t);
    pk_side_tick(&app, t);
    expect(app.has_deferred && app.pending.kind == PK_PENDING_QUALIFICATION,
           "side-key park action starts a qualification read");
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_GET_QUALIFICATION,
           "side-key park action sends only the qualification read");

    s = (pk_qualify_sample_t){
        .request_id = app.pending.id,
        .scope = app.pending.scope,
        .shift = PK_SHIFT_P,
        .speed_present = true,
        .speed = 0,
        .sample_present = true,
        .sample = (int64_t)app.now,
        .clock_verified = true,
        .adapter_verified = true,
    };
    expect(pk_app_qualification_result(&app, &s), "side precheck: P accepted");
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_FRUNK_OPEN,
           "side-key gesture replays after P is proven");

    /* Settings window-vent: same single-gate rule. */
    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "settings precheck: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.page = PK_PAGE_SETTINGS;

    expect(pk_app_activate_setting(&app, PK_SETTING_VENT),
           "settings park action starts a check instead of refusing");
    expect(app.has_deferred && app.pending.kind == PK_PENDING_QUALIFICATION,
           "settings park action freezes behind one read");
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_GET_QUALIFICATION,
           "settings park action sends only the qualification read");

    /* Direct sentry toggle uses the same commit gate. */
    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "sentry precheck: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.page = PK_PAGE_SETTINGS;
    app.caps.sentry_known = true;
    app.caps.sentry_armed = false;

    (void)pk_app_activate_setting(&app, PK_SETTING_SENTRY);
    app.draft.bool_enabled = PK_CAP_YES;
    expect(pk_app_save_editor(&app),
           "sentry save commits directly without a park precheck");
    expect(app.has_pending && app.pending.kind == PK_PENDING_COMMAND &&
           app.pending.action == PK_ACTION_SET_SENTRY,
           "sentry toggle sends without freezing behind a qualification read");
    expect(!app.has_deferred, "sentry toggle has no deferred gesture");
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_SET_SENTRY,
           "sentry toggle sends exactly one command");
}


static void test_stale_park_grant_rechecks(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;

    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "stale grant: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 10000);
    app.awake = true;
    grant_park(&app);
    app.grant.received = app.now - (PK_PARK_FRESH_MS + 1u);

    expect(pk_app_parked(&app), "old proof still inside the display lease");
    expect(!pk_app_park_fresh(&app), "old proof is not fresh for a real action");

    intent = pk_app_make_intent(&app, PK_ACTION_FRUNK_OPEN);
    expect(pk_app_commit(&app, &intent, app.now),
           "stale park proof starts a fresh check");
    expect(app.has_deferred && app.pending.kind == PK_PENDING_QUALIFICATION,
           "action waits for the fresh drive read");
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_GET_QUALIFICATION,
           "only a fresh qualification read is sent");
}


static void test_stale_vehicle_sample_rejected(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_qualify_sample_t s;

    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "stale sample: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 10000);
    app.awake = true;
    expect(pk_app_request_qualification(&app, false, false),
           "transaction proof: start qualification");
    s = (pk_qualify_sample_t){
        .request_id = app.pending.id,
        .scope = app.pending.scope,
        .shift = PK_SHIFT_P,
        .speed_present = true,
        .speed = 0,
        .sample_present = true,
        /* Wall-clock age is not part of the proof; the reply is bound to the
         * one-shot request above. A stale wall-clock stamp must not reject it. */
        .sample = (int64_t)app.now - 60000, /* wall-clock age is ignored */
        .clock_verified = true,
        .adapter_verified = true,
    };
    expect(pk_app_qualification_result(&app, &s),
           "a live correlated reply qualifies regardless of wall-clock age");
    expect(pk_app_parked(&app), "transaction-bound P proof opens the gate");
}

static void test_status_reads_one_section_per_request(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    uint8_t expected[64];
    size_t expected_len;
    int section;

    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "add VIN_A for status");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);

    pk_app_open_status(&app, PK_ORIGIN_LIST);
    for (section = 0; section < PK_STATUS_SECTION_COUNT; section++) {
        expected_len = pk_proto_encode_status_section(section, expected, sizeof(expected));
        expect(g_cap_writes == section + 1 &&
               g_cap_frame.action == PK_ACTION_STATUS_READ &&
               g_cap_frame.payload_len == expected_len &&
               memcmp(g_cap_frame.payload, expected, expected_len) == 0,
               "status request carries exactly one VehicleData section");
        if (section + 1 < PK_STATUS_SECTION_COUNT) {
            expect(pk_app_status_advance(&app), "status advances to the next section");
            pk_app_status_pump(&app);
        } else {
            expect(!pk_app_status_advance(&app), "last section completes the page");
        }
    }
    expect(!app.has_pending && strcmp(app.status_phase, "complete") == 0,
           "status page completes after the last section");
}

static void test_plan_contract(void)
{
    const pk_plan_t *plan;
    int section;
    int action;

    expect(pk_plan_deadline(PK_PLAN_STATUS_SECTION) == PK_STATUS_READ_MS,
           "plan: status deadline");
    expect(pk_plan_deadline(PK_PLAN_QUALIFY) == PK_QUALIFICATION_READ_MS,
           "plan: qualification deadline");
    expect(pk_plan_deadline(PK_PLAN_WAKE_THEN_READ) == PK_WAKE_THEN_READ_MS,
           "plan: wake deadline");
    expect(pk_plan_deadline(PK_PLAN_COMMAND) == PK_COMMAND_WAIT_MS,
           "plan: command deadline");
    expect(pk_plan_deadline(PK_PLAN_LOCK_VERIFY) == PK_LOCK_VERIFY_MS,
           "plan: lock verify deadline");
    expect(pk_plan_deadline(PK_PLAN_UNLOCK_VERIFY) == PK_LOCK_VERIFY_MS,
           "plan: unlock verify deadline");
    expect(pk_plan_deadline(PK_PLAN_PAIR_VERIFY) == PK_PAIR_VERIFY_MS,
           "plan: pair verify deadline");
    expect(pk_plan_get(PK_PLAN_COUNT) == NULL, "plan: invalid kind has no row");

    for (section = 0; section < PK_STATUS_SECTION_COUNT; section++) {
        plan = pk_plan_get(PK_PLAN_STATUS_SECTION);
        expect(plan != NULL, "plan: status row present");
        expect(pk_plan_status_section(section).max_request_bytes > 0 &&
               pk_plan_status_section(section).max_response_bytes > 0,
               "plan: status section has byte budgets");
        expect(pk_plan_status_section_fits(section, PK_PLAN_MTU_FALLBACK),
               "plan: status section fits the protocol MTU");
        expect(!pk_plan_status_section_fits(section, 23),
               "plan: status section cannot fit an unnegotiated MTU");
    }
    expect(pk_plan_status_section(-1).max_response_bytes == 0 &&
           pk_plan_status_section(PK_STATUS_SECTION_COUNT).max_response_bytes == 0,
           "plan: invalid section has no budget");
    expect(!pk_plan_fits_mtu(NULL, PK_PLAN_MTU_FALLBACK),
           "plan: null plan never fits");

    expect(pk_plan_for_action(PK_ACTION_LOCK)->kind == PK_PLAN_COMMAND,
           "plan: command action maps to command row");
    expect(pk_plan_for_action(PK_ACTION_STATUS_READ)->kind == PK_PLAN_STATUS_SECTION,
           "plan: status read maps to status row");
    expect(pk_plan_for_action(PK_ACTION_GET_QUALIFICATION)->kind == PK_PLAN_QUALIFY,
           "plan: qualification maps to qualify row");
    expect(pk_plan_for_action(PK_ACTION_VCSEC_WAKE_ONCE)->kind == PK_PLAN_WAKE_THEN_READ,
           "plan: wake maps to wake row");
    expect(pk_plan_for_action(PK_ACTION_PAIR_VERIFY_VCSEC)->kind == PK_PLAN_PAIR_VERIFY,
           "plan: pair verify maps to pair row");
    expect(pk_plan_request_fits(PK_ACTION_LOCK, 128) &&
           !pk_plan_request_fits(PK_ACTION_LOCK, 129),
           "plan: command request cap enforced");
    expect(pk_plan_request_fits(PK_ACTION_VCSEC_WAKE_ONCE, 32) &&
           !pk_plan_request_fits(PK_ACTION_VCSEC_WAKE_ONCE, 33),
           "plan: wake request cap enforced");

    expect(!pk_plan_replay_allowed(PK_ACTION_LOCK), "plan: lock is not auto-replayed");
    expect(!pk_plan_replay_allowed(PK_ACTION_UNLOCK),
           "plan: risky unlock never replays");
    expect(!pk_plan_replay_allowed(PK_ACTION_FRUNK_OPEN),
           "plan: dangerous frunk never replays");
    for (action = PK_ACTION_NONE; action <= PK_ACTION_PAIR_VERIFY_INFOTAINMENT; action++) {
        expect(!pk_plan_replay_allowed((pk_action_t)action),
               "plan: no action is product-replayed");
    }
}

static void setup_status_planner_test(pk_app_t *app, pk_ble_adapter_t *ad, bool with_mtu)
{
    g_cap_writes = 0;
    pk_app_init(app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(ad);
    ad->radio.write_once = capture_write;
    ad->radio.connect_once = fake_connect;
    ad->radio.disconnect = fake_disconnect;
    ad->radio.cancel = fake_cancel;
    ad->radio.has_session = fake_has_session;
    if (with_mtu) {
        ad->radio.get_mtu = fake_get_mtu;
    }
    pk_ble_adapter_attach(app, ad);
    expect(add_and_select(app, VIN_A) >= 0, "status planner: add VIN_A");
    ad->connected_slot = app->vehicle;
    pk_app_set_connected(app, true);
    pk_app_vcsec_status(app, false, PK_LOCK_READ_LOCKED);
    pk_app_tick(app, 1000);
}

static void test_status_fault25_skips_section(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    uint8_t expected[64];
    uint8_t first_step;
    size_t expected_len;

    g_test_mtu = 247;
    setup_status_planner_test(&app, &ad, false);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(g_cap_writes == 1 && app.status_step == 0 &&
           app.has_pending && app.pending.kind == PK_PENDING_STATUS,
           "fault25: first status section sent");

    first_step = app.status_step;
    pk_app_protocol_fault(&app, PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false);
    expect(app.has_pending && app.pending.kind == PK_PENDING_STATUS,
           "fault25: page remains pending");
    expect(app.status_skip_mask & (uint8_t)(1u << first_step),
           "fault25: failed section marked skipped");
    expect(app.status_step > first_step && app.status_need_send,
           "fault25: next section queued instead of retrying");
    expect(app.page == PK_PAGE_STATUS, "fault25: does not jump to result page");

    expected_len = pk_proto_encode_status_section((int)app.status_step,
                                                  expected, sizeof(expected));
    pk_app_status_pump(&app);
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_STATUS_READ &&
           g_cap_frame.payload_len == expected_len &&
           memcmp(g_cap_frame.payload, expected, expected_len) == 0,
           "fault25: next request carries a different section");

    while (app.has_pending) {
        uint8_t step = app.status_step;
        pk_app_protocol_fault(&app, PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false);
        if (app.has_pending) {
            expect(app.status_step > step, "fault25: never retries the same section");
            pk_app_status_pump(&app);
        }
    }
    expect(app.status_skip_mask == (uint8_t)((1u << PK_STATUS_SECTION_COUNT) - 1u),
           "fault25: every rejected section recorded");
    expect(strcmp(app.status_phase, "too_large") == 0 && !app.has_pending,
           "fault25: page ends as too_large");
}

static void test_status_timeout_no_retry(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    int writes;

    g_test_mtu = 247;
    setup_status_planner_test(&app, &ad, false);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(app.has_pending && app.pending.kind == PK_PENDING_STATUS,
           "timeout: status pending");
    writes = g_cap_writes;
    pk_app_tick(&app, app.pending.deadline + 1);
    expect(!app.has_pending, "timeout: pending cleared");
    expect(strcmp(app.status_phase, "timeout") == 0,
           "timeout: status phase reports timeout");
    expect(app.message == PK_MSG_STATUS_TIMEOUT, "timeout: status message");
    expect(g_cap_writes == writes, "timeout: no retry write");
}

static void test_status_out_of_order_rejected(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_status_input_t in;
    pk_scope_t bad_scope;
    pk_id_t request_id;
    uint8_t step;

    g_test_mtu = 247;
    setup_status_planner_test(&app, &ad, false);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    request_id = app.pending.id;
    step = app.status_step;

    in = (pk_status_input_t){
        .request_id = request_id + 1u,
        .scope = &app.pending.scope,
        .name = "range",
        .value = 1,
        .present = true,
        .sample_present = true,
        .sampled = app.now,
        .unit_verified = true,
        .clock_verified = true,
    };
    expect(!pk_app_status_field(&app, &in), "order: wrong request id rejected");
    expect(app.field_count == 0 && app.status_step == step,
           "order: rejected reply does not mutate status");

    bad_scope = app.pending.scope;
    bad_scope.session++;
    in.request_id = request_id;
    in.scope = &bad_scope;
    expect(!pk_app_status_field(&app, &in), "order: wrong scope rejected");
    expect(app.field_count == 0, "order: wrong scope adds no field");

    in.scope = &app.pending.scope;
    expect(pk_app_status_field(&app, &in), "order: matching reply accepted");
    expect(app.field_count == 1, "order: matching reply stored");
}

static void test_status_mtu_paging(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    uint8_t expected[64];
    size_t expected_len;

    g_test_mtu = 130; /* payload 127: only closures/tires budgets fit */
    setup_status_planner_test(&app, &ad, true);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(app.has_pending && app.status_step == 3,
           "mtu: first fitting section is closures");
    expected_len = pk_proto_encode_status_section(3, expected, sizeof(expected));
    expect(g_cap_writes == 1 && g_cap_frame.payload_len == expected_len &&
           memcmp(g_cap_frame.payload, expected, expected_len) == 0,
           "mtu: request skips oversized sections");
    expect(pk_app_status_advance(&app), "mtu: advances to next fitting section");
    pk_app_status_pump(&app);
    expect(app.status_step == 4 && g_cap_writes == 2,
           "mtu: tires section follows");
    expect(!pk_app_status_advance(&app) &&
           strcmp(app.status_phase, "complete") == 0,
           "mtu: page completes when no section fits");

    g_test_mtu = 80; /* payload 77: no section budget fits */
    setup_status_planner_test(&app, &ad, true);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(!app.has_pending && g_cap_writes == 0 &&
           strcmp(app.status_phase, "too_large") == 0,
           "mtu: no fitting section rejects the read without writing");
    g_test_mtu = 247;
}

static void test_status_mtu_shrink_during_pump(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    g_test_mtu = 247;
    setup_status_planner_test(&app, &ad, true);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(g_cap_writes == 1 && app.status_step == 0,
           "mtu shrink: first section sent at full MTU");
    expect(pk_app_status_advance(&app) && app.status_need_send,
           "mtu shrink: next section queued");

    g_test_mtu = 80;
    pk_app_status_pump(&app);
    expect(!app.has_pending &&
           strcmp(app.status_phase, "too_large") == 0 &&
           app.message == PK_MSG_RESPONSE_TOO_LARGE,
           "mtu shrink: blocked write terminates as too_large");
    expect(g_cap_writes == 1, "mtu shrink: no write attempted for a non-fitting section");
    expect((app.status_too_large_mask & (uint8_t)(1u << 1)) == 0,
           "mtu shrink: temporary block is not learned as vehicle fault25");
    g_test_mtu = 247;
    pk_app_exit_status(&app);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(app.status_step == 0 && g_cap_writes == 2,
           "mtu shrink: re-open retries the section after MTU recovery");
}

static void test_status_learned_fault25(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    int writes_before;

    g_test_mtu = 247;
    setup_status_planner_test(&app, &ad, false);
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(app.status_step == 0, "learned fault25: starts at section 0");
    pk_app_protocol_fault(&app, PK_PROTO_FAULT_RESPONSE_MTU_EXCEEDED, false);
    expect(app.status_too_large_mask & 0x01u,
           "learned fault25: section 0 excluded for this connection");

    pk_app_exit_status(&app);
    writes_before = g_cap_writes;
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(app.status_step == 1 && g_cap_writes == writes_before + 1,
           "learned fault25: re-open skips the excluded section");

    pk_app_set_connected(&app, false);
    expect(app.status_too_large_mask == 0,
           "learned fault25: reconnect clears the learned exclusions");
    g_test_mtu = 247;
}

static void test_plaintext_vehicledata_parses_to_p(void)
{
    /* RoutableMessage payload 2 (VehicleData) -> field 5 (DriveState) ->
     * oneof shift field 1, value 2 = P. This is the plaintext shape a vehicle
     * that ignores FLAG_ENCRYPT_RESPONSE returns; it must parse without AES. */
    static const uint8_t k_drive_p[] = { 0x12, 0x06, 0x2A, 0x04, 0x0A, 0x02, 0x12, 0x00 };
    static const uint8_t k_drive_absent[] = { 0x12, 0x02, 0x2A, 0x00 };
    pk_proto_carserver_resp_t r;

    expect(pk_proto_parse_carserver_response(k_drive_p, sizeof(k_drive_p), &r),
           "plaintext VehicleData parses");
    expect(r.has_vehicle_data && r.has_drive_state && r.shift == PK_SHIFT_P,
           "plaintext drive state carries an explicit P");
    expect(pk_proto_parse_carserver_response(k_drive_absent, sizeof(k_drive_absent), &r) &&
           r.has_drive_state && r.shift == PK_SHIFT_ABSENT,
           "absent shift stays ABSENT and cannot qualify");
}

static void test_core_key_stays_on_vcsec(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;

    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "core-key VIN");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;

    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "lock commit");
    expect(g_cap_writes == 1 && g_cap_frame.domain == PK_DOMAIN_VCSEC &&
           g_cap_frame.action == PK_ACTION_LOCK,
           "lock uses VCSEC only, never Infotainment");

    /* Fresh app for unlock: the lock above still owns the VCSEC slot. */
    g_cap_writes = 0;
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "core-key VIN 2");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);

    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, app.now), "unlock commit");
    expect(g_cap_writes == 1 && g_cap_frame.domain == PK_DOMAIN_VCSEC &&
           g_cap_frame.action == PK_ACTION_UNLOCK,
           "unlock uses VCSEC only, never Infotainment");
}

/* Expected contract row for every public action. The table is intentionally
 * explicit so a new action cannot silently inherit a default. */
static const struct {
    pk_action_t action;
    pk_risk_t risk;
    bool moving_blocked;
} k_expected_risk[] = {
    { PK_ACTION_NONE, PK_RISK_RISKY, false },
    { PK_ACTION_LOCK, PK_RISK_SAFE, false },
    { PK_ACTION_UNLOCK, PK_RISK_RISKY, true },
    { PK_ACTION_FRUNK_OPEN, PK_RISK_DANGEROUS, true },
    { PK_ACTION_TRUNK_MOVE, PK_RISK_DANGEROUS, true },
    { PK_ACTION_CLIMATE_ON, PK_RISK_RISKY, false },
    { PK_ACTION_PRECONDITION_MAX_ON, PK_RISK_RISKY, false },
    { PK_ACTION_CHARGE_PORT_OPEN, PK_RISK_DANGEROUS, true },
    { PK_ACTION_CHARGE_PORT_CLOSE, PK_RISK_DANGEROUS, true },
    { PK_ACTION_WINDOW_VENT, PK_RISK_DANGEROUS, true },
    { PK_ACTION_FLASH, PK_RISK_RISKY, true },
    { PK_ACTION_HONK, PK_RISK_RISKY, true },
    { PK_ACTION_SET_SENTRY, PK_RISK_RISKY, true },
    { PK_ACTION_SET_SEAT_HEAT, PK_RISK_RISKY, false },
    { PK_ACTION_SET_STEERING_HEAT, PK_RISK_RISKY, false },
    { PK_ACTION_GET_QUALIFICATION, PK_RISK_SAFE, false },
    { PK_ACTION_VCSEC_WAKE_ONCE, PK_RISK_SAFE, false },
    { PK_ACTION_VCSEC_GET_STATUS_ONCE, PK_RISK_SAFE, false },
    { PK_ACTION_STATUS_READ, PK_RISK_SAFE, false },
    { PK_ACTION_ADDKEY, PK_RISK_RISKY, false },
    { PK_ACTION_SELECT, PK_RISK_SAFE, false },
    { PK_ACTION_RETURN_MAIN, PK_RISK_SAFE, false },
    { PK_ACTION_RECONNECT, PK_RISK_SAFE, false },
    { PK_ACTION_NO_TARGET, PK_RISK_RISKY, false },
    { PK_ACTION_PAIR_VERIFY_VCSEC, PK_RISK_RISKY, false },
    { PK_ACTION_PAIR_VERIFY_INFOTAINMENT, PK_RISK_RISKY, false },
};

static void test_feedback_state_machine(void)
{
    pk_app_t app;

    expect(pk_feedback_state(NULL) == PK_FEEDBACK_IDLE,
           "feedback: null app is idle");
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.page = PK_PAGE_MAIN;
    app.message = PK_MSG_EMPTY;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_IDLE,
           "feedback: idle main is idle");

    app.page = PK_PAGE_WAIT;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_PROGRESS,
           "feedback: wait page is progress");

    app.page = PK_PAGE_RESULT;
    app.message = PK_MSG_CMD_REJECTED;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_FAILURE,
           "feedback: rejected is failure");

    app.message = PK_MSG_SENT_WAIT;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_PROGRESS,
           "feedback: sent-wait is progress");
    app.message = PK_MSG_LOCK_VERIFYING;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_PROGRESS,
           "feedback: lock verifying is progress");

    app.message = PK_MSG_CMD_ACCEPTED;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_UNVERIFIED,
           "feedback: accepted-but-unverified is not success");
    app.message = PK_MSG_LOCK_CONFIRMED;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_SUCCESS,
           "feedback: lock confirmed is success");
    app.message = PK_MSG_NEED_APPROVAL;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_FAILURE,
           "feedback: card approval request is failure");
    app.message = PK_MSG_RESPONSE_TOO_LARGE;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_FAILURE,
           "feedback: oversized response is failure");

    app.message = PK_MSG_EMPTY;
    app.has_pending = true;
    app.pending.kind = PK_PENDING_COMMAND;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_PROGRESS,
           "feedback: pending command is progress");
    app.has_pending = false;
    app.pending.kind = PK_PENDING_NONE;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_IDLE,
           "feedback: empty result is idle");

    app.page = PK_PAGE_WAIT;
    app.message = PK_MSG_CMD_REJECTED;
    expect(pk_feedback_state(&app) == PK_FEEDBACK_FAILURE,
           "feedback: failure outranks the wait surface");
}

static void test_feedback_classification(void)
{
    static const pk_msg_id_t k_failures[] = {
        PK_MSG_CMD_REJECTED, PK_MSG_CMD_TIMEOUT, PK_MSG_CMD_UNCONFIRMED,
        PK_MSG_LOCK_UNCONFIRMED, PK_MSG_LOCK_NO_LINK, PK_MSG_LOCK_UNLOCKED,
        PK_MSG_WAKE_FAIL, PK_MSG_WAKE_TIMEOUT, PK_MSG_AUTH_REJECTED,
        PK_MSG_AUTH_UNCONFIRMED, PK_MSG_NEED_APPROVAL, PK_MSG_RESPONSE_TOO_LARGE,
    };
    size_t i;

    for (i = 0; i < sizeof(k_failures) / sizeof(k_failures[0]); i++) {
        expect(pk_msg_is_failure(k_failures[i]), "feedback: failure classified");
    }
    expect(!pk_msg_is_failure(PK_MSG_EMPTY), "feedback: empty is not failure");
    expect(!pk_msg_is_failure(PK_MSG_SENT_WAIT), "feedback: pending is not failure");
    expect(!pk_msg_is_failure(PK_MSG_CMD_ACCEPTED), "feedback: accepted is not failure");
    expect(!pk_msg_is_failure(PK_MSG_LOCK_CONFIRMED), "feedback: confirmed is not failure");
}

static void test_risk_contract(void)
{
    const unsigned n = (unsigned)(sizeof(k_expected_risk) / sizeof(k_expected_risk[0]));
    unsigned i;
    bool every_action_covered = true;

    expect(n == (unsigned)PK_ACTION_PAIR_VERIFY_INFOTAINMENT + 1u,
           "risk table has one row per action");

    for (i = 0; i < n; i++) {
        pk_action_t a = k_expected_risk[i].action;
        pk_risk_t r = k_expected_risk[i].risk;
        unsigned class_hold = (r == PK_RISK_SAFE)
                                  ? 0u
                                  : (r == PK_RISK_RISKY ? PK_MAIN_HOLD_MS
                                                        : PK_DANGER_HOLD_MS);
        unsigned action_hold = (a == PK_ACTION_SELECT ||
                                a == PK_ACTION_RETURN_MAIN ||
                                a == PK_ACTION_RECONNECT)
                                   ? PK_MAIN_HOLD_MS
                                   : class_hold;

        expect(pk_action_risk(a) == r, "action risk class is pinned");
        expect(pk_risk_name(r)[0] != 'u', "risk class has a known name");
        expect(pk_action_is_park_gated(a) == (r == PK_RISK_DANGEROUS),
               "park gate derives from risk class");
        expect(!pk_risk_replay_allowed(pk_action_risk(a)),
               "no risk class is product-replayed");
        expect(pk_risk_hold_ms(r) == class_hold, "class hold is pinned");
        expect(pk_action_moving_blocked(a) == k_expected_risk[i].moving_blocked,
               "moving block is pinned");
        expect(pk_action_hold_ms(a) == action_hold, "gesture hold is pinned");
    }

    for (int a = PK_ACTION_NONE; a <= PK_ACTION_PAIR_VERIFY_INFOTAINMENT; a++) {
        unsigned matches = 0;
        for (i = 0; i < n; i++) {
            if ((int)k_expected_risk[i].action == a) {
                matches++;
            }
        }
        if (matches != 1) {
            every_action_covered = false;
        }
    }
    expect(every_action_covered, "every action has exactly one risk row");

    expect(!pk_risk_park_gated(PK_RISK_SAFE) && !pk_risk_park_gated(PK_RISK_RISKY) &&
           pk_risk_park_gated(PK_RISK_DANGEROUS),
           "only dangerous actions need park evidence");
    expect(!pk_risk_replay_allowed(PK_RISK_SAFE) &&
           !pk_risk_replay_allowed(PK_RISK_RISKY) &&
           !pk_risk_replay_allowed(PK_RISK_DANGEROUS),
           "SAFE is not a product replay right");

    /* Regression pins: trunk is a closure and must stay P-gated. */
    expect(pk_action_risk(PK_ACTION_TRUNK_MOVE) == PK_RISK_DANGEROUS,
           "trunk is dangerous");
    expect(pk_action_is_park_gated(PK_ACTION_TRUNK_MOVE),
           "trunk park gate is not lost");
    expect(pk_action_hold_ms(PK_ACTION_TRUNK_MOVE) == PK_DANGER_HOLD_MS,
           "trunk keeps the danger hold");
    expect(pk_action_hold_ms(PK_ACTION_LOCK) == 0, "safe command needs no hold");
    expect(pk_action_hold_ms(PK_ACTION_RETURN_MAIN) == PK_MAIN_HOLD_MS,
           "UI navigation keeps the base long-press");
}

/* A dropped link never re-sends LOCK, UNLOCK, or a closure. */
static void test_replay_is_lock_only(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "replay: add VIN_A");
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.last_activity = app.now;
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "replay: commit LOCK");
    pk_app_set_connected(&app, false);
    expect(!app.has_pending && app.message == PK_MSG_LOCK_UNCONFIRMED,
           "LOCK drop is unconfirmed and is not replayed");
    pk_app_set_connected(&app, true);
    expect(!app.has_pending, "reconnect does not restore the LOCK");

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "replay: add VIN_A 2");
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.last_activity = app.now;
    pk_app_vcsec_status(&app, true, PK_LOCK_READ_LOCKED);
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, app.now), "replay: commit UNLOCK");
    pk_app_set_connected(&app, false);
    expect(!app.has_pending, "risky UNLOCK pending is dropped");
    pk_app_set_connected(&app, true);
    expect(!app.has_pending, "reconnect does not restore the UNLOCK");

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    attach_radio(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "replay: add VIN_A 3");
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.last_activity = app.now;
    grant_park(&app);
    app.grant.received = app.now;
    intent = pk_app_make_intent(&app, PK_ACTION_TRUNK_MOVE);
    expect(pk_app_commit(&app, &intent, app.now), "replay: commit TRUNK");
    expect(app.has_pending && app.pending.action == PK_ACTION_TRUNK_MOVE,
           "replay: TRUNK owns the pending slot");
    pk_app_set_connected(&app, false);
    expect(!app.has_pending, "dangerous TRUNK pending is dropped");
    pk_app_set_connected(&app, true);
    expect(!app.has_pending, "reconnect does not restore the TRUNK");
}

/* Byte-level compliance against the canonical vectors in teslamotors/vehicle-command
 * pkg/protocol/protocol.md (Test keys, Handshake, Authorizing commands). These pin
 * ECDH->K, HMAC session-info key, handshake tag, metadata AAD and AES-GCM, which a
 * self-consistent test cannot catch (wrong tag values, endianness, signature type). */
static void test_official_protocol_vectors(void)
{
    uint8_t c_priv[PK_PROTO_PRIVKEY_LEN];
    uint8_t v_pub[PK_PROTO_PUBKEY_LEN];
    uint8_t k[PK_PROTO_SESSION_KEY_LEN];
    uint8_t sik[32], tag[32];
    uint8_t si[96], meta[64], aad[32], nonce[PK_PROTO_NONCE_LEN];
    uint8_t pt[8], ct[8], gtag[PK_PROTO_TAG_LEN];
    uint8_t challenge[PK_PROTO_UUID_LEN];
    uint8_t expect_buf[32];
    size_t n;
    pk_proto_session_info_msg_t msg;

    /* K = SHA1(Sx)[:16] from official client c and vehicle V. */
    expect(hex_decode("2538cdc29a97c19c1e99a637d6cf4f8c970c118b56ede1e6323e6d162c4b30db",
                      c_priv, sizeof(c_priv)) == sizeof(c_priv), "vec: decode client priv");
    expect(hex_decode("04c7a1f47138486aa4729971494878d33b1a24e39571f748a6e16c5955b3d877d3a6aaa0e955166474af5d32c410f439a2234137ad1bb085fd4e8813c958f11d97",
                      v_pub, sizeof(v_pub)) == sizeof(v_pub), "vec: decode vehicle pub");
    expect(pk_proto_ecdh_derive_session_key(c_priv, v_pub, k), "vec: ECDH derive K");
    expect(hex_decode("1b2fce19967b79db696f909cff89ea9a", expect_buf, sizeof(expect_buf)) == 16 &&
           memcmp(k, expect_buf, 16) == 0,
           "vec: K == SHA1(Sx)[:16]");

    /* SESSION_INFO_KEY = HMAC-SHA256(K, "session info"). */
    pk_proto_hmac_sha256(k, 16, (const uint8_t *)"session info", 12, sik);
    expect(hex_decode("fceb679ee7bca756fcd441bf238bf2f338629b41d9eb9c67be1b32c9672ce300",
                      expect_buf, sizeof(expect_buf)) == 32 &&
           memcmp(sik, expect_buf, 32) == 0,
           "vec: SESSION_INFO_KEY");

    /* Handshake tag = HMAC-SHA256(SESSION_INFO_KEY, metadata || SessionInfo). */
    n = hex_decode("0806124104c7a1f47138486aa4729971494878d33b1a24e39571f748a6e16c5955b3d877d3a6aaa0e955166474af5d32c410f439a2234137ad1bb085fd4e8813c958f11d971a104c463f9cc0d3d26906e982ed224adde6255a0a0000",
                   si, sizeof(si));
    expect(n == 92, "vec: decode SessionInfo");
    expect(hex_decode("1588d5a30eabc6f8fc9a951b11f6fd11", challenge, sizeof(challenge)) == sizeof(challenge),
           "vec: decode challenge");
    msg = (pk_proto_session_info_msg_t){
        .vin = "5YJ30123456789ABC",
        .challenge = challenge,
        .challenge_len = sizeof(challenge),
        .encoded_info = si,
        .encoded_info_len = n,
    };
    expect(pk_proto_session_info_tag_compute(k, &msg, tag), "vec: compute session info tag");
    expect(hex_decode("996c1fe38331be138f8039c194b14db2198846ed7d8251e6749284d7b32ea002",
                      expect_buf, sizeof(expect_buf)) == 32 &&
           memcmp(tag, expect_buf, 32) == 0,
           "vec: handshake tag");

    /* Command AES-GCM: AAD = SHA256(metadata); deterministic ciphertext/tag. */
    n = hex_decode("000105010103021135594a333031323334353637383941424303104c463f9cc0d3d26906e982ed224adde6040400000a5f050400000007070400000002ff",
                   meta, sizeof(meta));
    expect(n > 0, "vec: decode command metadata");
    pk_proto_sha256(meta, n, aad);
    expect(hex_decode("54785b6878a51a70acaf240199f92f482962a73a8c3170bfd2a94b1715d127b9",
                      expect_buf, sizeof(expect_buf)) == 32 &&
           memcmp(aad, expect_buf, 32) == 0,
           "vec: AAD == SHA256(metadata)");
    expect(hex_decode("dbf79447fa156674dae1caed", nonce, sizeof(nonce)) == sizeof(nonce), "vec: decode nonce");
    expect(hex_decode("120452020801", pt, sizeof(pt)) == 6, "vec: decode plaintext");
    expect(pk_proto_aes128_gcm_encrypt(k, nonce, aad, 32, pt, 6, ct, gtag), "vec: AES-GCM encrypt");
    expect(hex_decode("38038e8c0f2e", expect_buf, sizeof(expect_buf)) == 6 &&
           memcmp(ct, expect_buf, 6) == 0,
           "vec: AES-GCM ciphertext");
    expect(hex_decode("c228e0ff64991481db3a7bbc133696c5", expect_buf, sizeof(expect_buf)) == 16 &&
           memcmp(gtag, expect_buf, 16) == 0,
           "vec: AES-GCM tag");

    /* Item 14: FLAG_ENCRYPT_RESPONSE is bit 1 (wire value 2). Request AAD omits
     * TAG_FLAGS when flags are 0. Response AAD always includes TAG_FLAGS, including
     * the all-zero flags field. Layouts are the official command metadata above,
     * plus the documented response metadata tags (0, 1, 2, 5, 7, 8, 9, 0xFF). */
    {
        static const char *vin = "5YJ30123456789ABC";
        static const uint8_t epoch[16] = {
            0x4c, 0x46, 0x3f, 0x9c, 0xc0, 0xd3, 0xd2, 0x69,
            0x06, 0xe9, 0x82, 0xed, 0x22, 0x4a, 0xdd, 0xe6,
        };
        uint8_t req_id[17];
        uint8_t meta_flags2[80], meta_omit[80], meta_keep0[80];
        uint8_t hash_flags2[32], hash_omit[32], hash_keep0[32], got[32];
        uint8_t pt_local[6], ct_local[6], tag_local[16], nonce_local[12], plain[6];
        size_t n_flags2, n_omit, n_keep0, plain_len;
        pk_proto_routable_t msg;
        pk_proto_session_t sess;
        pk_proto_decrypt_t dec;

        n_flags2 = hex_decode(
            "000105010103021135594a333031323334353637383941424303104c463f9cc0d3d26906e982ed224adde6040400000a5f050400000007070400000002ff",
            meta_flags2, sizeof(meta_flags2));
        n_omit = hex_decode(
            "000105010103021135594a333031323334353637383941424303104c463f9cc0d3d26906e982ed224adde6040400000a5f050400000007ff",
            meta_omit, sizeof(meta_omit));
        n_keep0 = hex_decode(
            "000105010103021135594a333031323334353637383941424303104c463f9cc0d3d26906e982ed224adde6040400000a5f050400000007070400000000ff",
            meta_keep0, sizeof(meta_keep0));
        expect(n_flags2 == 62u && n_omit == 56u && n_keep0 == 62u,
               "vec: request metadata lengths for flags 2, omitted 0, and explicit 0");
        expect(pk_proto_sha256(meta_flags2, n_flags2, hash_flags2) &&
               pk_proto_sha256(meta_omit, n_omit, hash_omit) &&
               pk_proto_sha256(meta_keep0, n_keep0, hash_keep0),
               "vec: hash request flag layouts");
        expect(pk_proto_compute_cmd_metadata_hash(PK_PROTO_DOMAIN_INFOTAINMENT, vin, epoch,
                                                  2655u, 7u, 2u, got) &&
               memcmp(got, hash_flags2, 32) == 0 &&
               hex_decode("54785b6878a51a70acaf240199f92f482962a73a8c3170bfd2a94b1715d127b9",
                          expect_buf, sizeof(expect_buf)) == 32 &&
               memcmp(got, expect_buf, 32) == 0,
               "request AAD encodes FLAG_ENCRYPT_RESPONSE as wire value 2");
        expect(pk_proto_compute_cmd_metadata_hash(PK_PROTO_DOMAIN_INFOTAINMENT, vin, epoch,
                                                  2655u, 7u, 0u, got) &&
               memcmp(got, hash_omit, 32) == 0 &&
               memcmp(got, hash_keep0, 32) != 0,
               "request AAD omits TAG_FLAGS when flags are 0");

        expect(hex_decode("05c228e0ff64991481db3a7bbc133696c5", req_id, sizeof(req_id)) == 17u,
               "vec: decode response request-hash");
        n_keep0 = hex_decode(
            "000109010103021135594a3330313233343536373839414243050400000007070400000000081105c228e0ff64991481db3a7bbc133696c5090400000000ff",
            meta_keep0, sizeof(meta_keep0));
        n_omit = hex_decode(
            "000109010103021135594a3330313233343536373839414243050400000007081105c228e0ff64991481db3a7bbc133696c5090400000000ff",
            meta_omit, sizeof(meta_omit));
        expect(n_keep0 == 63u && n_omit == 57u, "vec: response metadata lengths");
        expect(pk_proto_sha256(meta_keep0, n_keep0, hash_keep0) &&
               pk_proto_sha256(meta_omit, n_omit, hash_omit) &&
               memcmp(hash_keep0, hash_omit, 32) != 0,
               "vec: hash response flag layouts");
        expect(pk_proto_compute_resp_metadata_hash(PK_PROTO_DOMAIN_INFOTAINMENT, vin,
                                                   7u, 0u, req_id, 0u, got) &&
               memcmp(got, hash_keep0, 32) == 0 &&
               memcmp(got, hash_omit, 32) != 0,
               "response AAD includes TAG_FLAGS even when flags are 0");

        expect(hex_decode("dbf79447fa156674dae1caed", nonce_local, sizeof(nonce_local)) == 12u,
               "vec: decode response nonce");
        expect(hex_decode("120452020801", pt_local, sizeof(pt_local)) == 6u,
               "vec: decode response plaintext");
        expect(pk_proto_aes128_gcm_encrypt(k, nonce_local, hash_keep0, 32,
                                           pt_local, 6, ct_local, tag_local),
               "vec: encrypt with zero-flags response AAD");
        memset(&msg, 0, sizeof(msg));
        msg.has_from_domain = true;
        msg.from_domain = PK_PROTO_DOMAIN_INFOTAINMENT;
        msg.flags = 0u;
        msg.signed_message_fault = 0;
        msg.has_payload_bytes = true;
        msg.payload_len = 6u;
        memcpy(msg.payload_bytes, ct_local, 6);
        msg.has_sig_data = true;
        msg.has_aes_gcm_resp = true;
        msg.resp_counter = 7u;
        msg.resp_nonce_len = PK_PROTO_NONCE_LEN;
        memcpy(msg.resp_nonce, nonce_local, PK_PROTO_NONCE_LEN);
        msg.resp_tag_len = PK_PROTO_TAG_LEN;
        memcpy(msg.resp_tag, tag_local, PK_PROTO_TAG_LEN);
        memset(&sess, 0, sizeof(sess));
        sess.valid = true;
        memcpy(sess.session_key, k, PK_PROTO_SESSION_KEY_LEN);
        dec = (pk_proto_decrypt_t){
            .sess = &sess,
            .vin = vin,
            .req_id = req_id,
        };
        plain_len = 0u;
        expect(pk_proto_decrypt_routable_payload(&msg, &dec, plain, sizeof(plain), &plain_len) &&
               plain_len == 6u && memcmp(plain, pt_local, 6) == 0,
               "decrypt accepts response AAD that includes zero TAG_FLAGS");
        expect(pk_proto_aes128_gcm_encrypt(k, nonce_local, hash_omit, 32,
                                           pt_local, 6, ct_local, tag_local),
               "vec: encrypt with omitted-flags response AAD");
        memcpy(msg.payload_bytes, ct_local, 6);
        memcpy(msg.resp_tag, tag_local, PK_PROTO_TAG_LEN);
        expect(!pk_proto_decrypt_routable_payload(&msg, &dec, plain, sizeof(plain), &plain_len),
               "decrypt rejects response AAD that omits zero TAG_FLAGS");
    }
}

static void test_session_info_clock_rollback_rejected(void)
{
    uint8_t priv_a[32], pub_a[65];
    uint8_t priv_b[32], pub_b[65];
    uint8_t key_ab[16];
    uint8_t epoch[16], hs_uuid[16];
    uint8_t seed[32];
    pk_session_ctx_t ctx;
    pk_proto_session_t sess;
    int i;

    for (i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(i + 1);
    }
    expect(pk_proto_p256_keygen(priv_a, pub_a, seed), "rollback: client keygen");
    for (i = 0; i < 32; i++) {
        seed[i] = (uint8_t)(0xA0 + i);
    }
    expect(pk_proto_p256_keygen(priv_b, pub_b, seed), "rollback: vehicle keygen");
    expect(pk_proto_ecdh_derive_session_key(priv_a, pub_b, key_ab), "rollback: ECDH");
    for (i = 0; i < 16; i++) {
        epoch[i] = (uint8_t)(0x10 + i);
        hs_uuid[i] = (uint8_t)(0x30 + i);
    }

    pk_session_init(&ctx);
    memset(&sess, 0, sizeof(sess));
    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1000);
    expect(apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 10, 2000,
                              epoch, hs_uuid, false, hs_uuid, 1, 1100),
           "rollback: baseline SessionInfo applies");
    expect(sess.clock_time == 2000u && sess.counter == 10u,
           "rollback: baseline clock and counter");

    pk_session_note_handshake(&ctx, 1, PK_PROTO_DOMAIN_VEHICLE_SECURITY, hs_uuid, 1200);
    expect(!apply_session_info(&ctx, &sess, priv_a, pub_b, key_ab, 11, 1500,
                               epoch, hs_uuid, false, hs_uuid, 1, 1300),
           "rollback: same-epoch clock regression discarded");
    expect(sess.clock_time == 2000u && sess.counter == 10u && sess.valid,
           "rollback: rejected SessionInfo leaves session untouched");
}

/* Build the window_test.go starting point: counter 100, bits 0 and 5 set
 * (counters 99 and 94 already seen). */
static void seed_window_100_bits_0_and_5(pk_proto_rx_window_t *w)
{
    pk_proto_rx_window_init(w);
    expect(pk_proto_rx_window_accept(w, 94u), "window seed: 94");
    expect(pk_proto_rx_window_accept(w, 99u), "window seed: 99");
    expect(pk_proto_rx_window_accept(w, 100u), "window seed: 100 with bits 0 and 5");
}

static void test_response_counter_reuse_rejected(void)
{
    /* Official vehicle-command windowSize is 32 (crypto.go). The product
     * window matches that width: in-window reorder is accepted once, and
     * age > 32 is rejected without changing the window. */
    pk_proto_rx_window_t w;

    expect(PK_PROTO_RX_WINDOW_SIZE == 32u, "counter: official window width is 32");

    pk_proto_rx_window_init(&w);
    expect(pk_proto_rx_window_accept(&w, 0u), "counter: 0 accepted");
    expect(!pk_proto_rx_window_accept(&w, 0u), "counter: duplicate 0 rejected");
    expect(pk_proto_rx_window_accept(&w, 1u), "counter: 1 accepted");
    expect(!pk_proto_rx_window_accept(&w, 0u), "counter: A-B-A replay 0->1->0 rejected");
    expect(!pk_proto_rx_window_accept(NULL, 9u), "counter: null rejected");

    pk_proto_rx_window_init(&w);
    expect(pk_proto_rx_window_accept(&w, 100u), "counter: 100 accepted");
    expect(pk_proto_rx_window_accept(&w, 68u), "counter: in-window age=32 accepted");
    expect(!pk_proto_rx_window_accept(&w, 68u), "counter: duplicate age=32 rejected");
    expect(!pk_proto_rx_window_accept(&w, 67u), "counter: out-of-window age=33 rejected");
    expect(pk_proto_rx_window_accept(&w, 69u), "counter: in-window reorder age=31 accepted");

    pk_proto_rx_window_init(&w);
    expect(pk_proto_rx_window_accept(&w, 100u), "counter: fresh 100");
    expect(!pk_proto_rx_window_accept(&w, 67u), "counter: age=33 leaves window unchanged");
    expect(pk_proto_rx_window_accept(&w, 68u), "counter: age=32 still accepted after outside reject");

    pk_proto_rx_window_init(&w);
    expect(pk_proto_rx_window_accept(&w, 100u), "counter: shift source 100");
    expect(pk_proto_rx_window_accept(&w, 132u), "counter: forward shift of 32 accepted");
    expect(!pk_proto_rx_window_accept(&w, 100u), "counter: previous high marked seen at age=32");
    expect(pk_proto_rx_window_accept(&w, 131u), "counter: unseen age=1 accepted after shift 32");
    expect(!pk_proto_rx_window_accept(&w, 99u), "counter: age=33 rejected after shift 32");

    pk_proto_rx_window_init(&w);
    expect(pk_proto_rx_window_accept(&w, 100u), "counter: jump source 100");
    expect(pk_proto_rx_window_accept(&w, 500u), "counter: jump past window accepted");
    expect(!pk_proto_rx_window_accept(&w, 100u), "counter: pre-jump value rejected");
    expect(pk_proto_rx_window_accept(&w, 499u), "counter: age=1 after clearing jump accepted");
    expect(pk_proto_rx_window_accept(&w, 468u), "counter: age=32 after clearing jump accepted");
    expect(!pk_proto_rx_window_accept(&w, 467u), "counter: age=33 after clearing jump rejected");

    seed_window_100_bits_0_and_5(&w);
    expect(!pk_proto_rx_window_accept(&w, 100u), "counter: equal counter rejected");
    expect(!pk_proto_rx_window_accept(&w, 99u), "counter: in-window already-seen 99 rejected");
    expect(!pk_proto_rx_window_accept(&w, 3u), "counter: age far outside window rejected");
    expect(pk_proto_rx_window_accept(&w, 98u), "counter: in-window unseen 98 accepted");
    expect(!pk_proto_rx_window_accept(&w, 94u), "counter: already-seen 94 rejected");

    seed_window_100_bits_0_and_5(&w);
    expect(pk_proto_rx_window_accept(&w, 101u), "counter: forward +1 accepted");
    expect(!pk_proto_rx_window_accept(&w, 100u), "counter: previous high rejected after +1");
    expect(!pk_proto_rx_window_accept(&w, 99u), "counter: already-seen 99 rejected after +1");
    expect(pk_proto_rx_window_accept(&w, 95u), "counter: unseen gap 95 accepted after +1");

    seed_window_100_bits_0_and_5(&w);
    expect(pk_proto_rx_window_accept(&w, 103u), "counter: forward +3 accepted");
    expect(!pk_proto_rx_window_accept(&w, 100u), "counter: previous high rejected after +3");
    expect(!pk_proto_rx_window_accept(&w, 94u), "counter: already-seen 94 rejected after +3");
    expect(pk_proto_rx_window_accept(&w, 97u), "counter: unseen 97 accepted after +3");

    seed_window_100_bits_0_and_5(&w);
    expect(pk_proto_rx_window_accept(&w, 500u), "counter: window_test jump to 500 accepted");
    expect(!pk_proto_rx_window_accept(&w, 100u), "counter: old high rejected after jump to 500");
    expect(!pk_proto_rx_window_accept(&w, 94u), "counter: old seen bit rejected after jump to 500");
    expect(pk_proto_rx_window_accept(&w, 468u), "counter: age=32 accepted after jump to 500");
    expect(!pk_proto_rx_window_accept(&w, 467u), "counter: age=33 rejected after jump to 500");
}

static void test_wake_then_and_toggle_ack(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;

    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "wake: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.page = PK_PAGE_SETTINGS;
    app.vcsec_status_valid = true;
    app.vcsec_asleep = true;
    app.caps.climate_on = PK_CAP_NO;

    g_cap_writes = 0;
    expect(pk_app_activate_setting(&app, PK_SETTING_FLASH),
           "wake: infotainment gesture accepted");
    expect(app.has_pending && app.pending.kind == PK_PENDING_WAKE_THEN && app.has_deferred,
           "wake: infotainment command freezes behind one wake");
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_VCSEC_WAKE_ONCE,
           "wake: only a VCSEC wake is sent");

    app.pending.qphase = 1;
    app.pending.deadline = app.now - 1;
    pk_app_tick(&app, app.now);
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_FLASH,
           "wake: frozen intent replays after settle");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "wake: replayed command completes");
    /* ACK is terminal for the app: no timer-based readback blocks the next
     * gesture. State is refreshed on the next explicit read. */
    expect(!app.busy && !app.has_pending && app.message == PK_MSG_CMD_ACCEPTED,
           "wake: ACK completes without a timer readback");

    /* VCSEC actions work asleep and never take the wake path. */
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, app.now), "wake: lock commits");
    expect(app.pending.kind == PK_PENDING_COMMAND && g_cap_frame.action == PK_ACTION_LOCK,
           "wake: VCSEC command skips the wake");

    /* Toggle readback: ACK alone is not completion. */
    app.page = PK_PAGE_SETTINGS;
    app.message = PK_MSG_EMPTY;
    app.has_pending = true;
    app.busy = true;
    app.pending.kind = PK_PENDING_COMMAND;
    app.pending.action = PK_ACTION_SET_SENTRY;
    app.pending.bool_enabled = PK_CAP_YES;
    app.pending.id = app.serial;
    app.pending.scope = pk_app_scope(&app);
    app.pending.deadline = app.now + 5000;
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "sentry: ACK handled");
    expect(!app.has_pending && !app.busy && app.message == PK_MSG_CMD_ACCEPTED,
           "sentry: ACK is terminal, no timer readback");
}

static void test_vent_gesture_keeps_settings_page(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_qualify_sample_t s;

    /* Long-press the dangerous vent row: the page must stay in SETTINGS. */
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "vent gesture: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_VENT;

    g_cap_writes = 0;
    pk_app_button_edge(&app, 2000, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 2500); /* 500 ms long action */
    expect(app.page == PK_PAGE_SETTINGS, "vent gesture: page kept after long action");
    expect(app.has_deferred, "vent gesture: vent froze behind qualification");
    s = (pk_qualify_sample_t){
        .request_id = app.pending.id,
        .scope = app.pending.scope,
        .shift = PK_SHIFT_P,
        .speed_present = true,
        .speed = 0,
        .sample_present = true,
        .sample = app.now,
        .clock_verified = true,
        .adapter_verified = true,
    };
    expect(pk_app_qualification_result(&app, &s), "vent gesture: P proves");
    expect(app.page == PK_PAGE_SETTINGS, "vent gesture: page kept after replay");
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_WINDOW_VENT,
           "vent gesture: vent sent after proof");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "vent gesture: ack");
    expect(app.page == PK_PAGE_SETTINGS, "vent gesture: page kept after ack");
    pk_app_button_edge(&app, 2700, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 3000);
    expect(app.page == PK_PAGE_SETTINGS, "vent gesture: page kept after release/deadline");
}

static void test_second_press_long_never_returns(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;

    /* Short tap (hold hint) then a second press inside 180 ms that becomes a
     * long press: second-press state must not turn the release into "back". */
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "second press: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_VENT;

    pk_app_button_edge(&app, 2000, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_button_edge(&app, 2050, PK_KEY_DOT, PK_EDGE_RELEASE); /* short tap */
    pk_app_button_edge(&app, 2100, PK_KEY_DOT, PK_EDGE_PRESS);   /* within window */
    pk_app_tick(&app, 2650); /* long action fires on second press */
    expect(app.page == PK_PAGE_SETTINGS, "second press: page kept after long on second press");
    pk_app_button_edge(&app, 2750, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 3000);
    expect(app.page == PK_PAGE_SETTINGS, "second press: release did not act as back");
}

static void test_page_authority(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_intent_t intent;
    pk_qualify_sample_t s;

    /* Frunk from MAIN that fails its check stays on MAIN. */
    pk_app_init(&app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(&ad);
    ad.radio.write_once = capture_write;
    ad.radio.connect_once = fake_connect;
    ad.radio.disconnect = fake_disconnect;
    ad.radio.cancel = fake_cancel;
    ad.radio.has_session = fake_has_session;
    pk_ble_adapter_attach(&app, &ad);
    expect(add_and_select(&app, VIN_A) >= 0, "authority: add VIN_A");
    ad.connected_slot = app.vehicle;
    pk_app_set_connected(&app, true);
    pk_app_tick(&app, 1000);
    app.awake = true;
    app.page = PK_PAGE_MAIN;
    intent = pk_app_make_intent(&app, PK_ACTION_FRUNK_OPEN);
    expect(pk_app_commit(&app, &intent, app.now), "authority: frunk freezes behind check");
    expect(app.has_deferred, "authority: frunk deferred");
    s = (pk_qualify_sample_t){
        .request_id = app.pending.id,
        .scope = app.pending.scope,
        .shift = PK_SHIFT_D,
        .sample_present = true,
        .sample = app.now,
        .clock_verified = true,
        .adapter_verified = true,
    };
    expect(!pk_app_qualification_result(&app, &s), "authority: D is not parked");
    expect(app.page == PK_PAGE_MAIN, "authority: failed check keeps MAIN");
    expect(!app.has_deferred, "authority: failed check drops the gesture");

    /* Status entered from MAIN returns to MAIN; entered from CARS returns to CARS. */
    app.moving = false;
    app.page = PK_PAGE_MAIN;
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(app.page == PK_PAGE_STATUS, "authority: status opened");
    pk_app_exit_status(&app);
    expect(app.page == PK_PAGE_MAIN, "authority: status from MAIN returns MAIN");
    app.page = PK_PAGE_CARS;
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    pk_app_exit_status(&app);
    expect(app.page == PK_PAGE_CARS, "authority: status from CARS returns CARS");

    /* Silent probe completion never moves the page. */
    app.page = PK_PAGE_SETTINGS;
    app.status_silent = true;
    app.status_step = 3;
    app.has_pending = true;
    app.pending.kind = PK_PENDING_STATUS;
    app.pending.id = app.serial;
    app.pending.scope = pk_app_scope(&app);
    app.pending.deadline = app.now + 5000;
    (void)pk_app_status_advance(&app);
    expect(app.page == PK_PAGE_SETTINGS, "authority: probe leaves the page");

    /* Takeover captures the interrupted page; nested presentation keeps it. */
    app.page = PK_PAGE_SETTINGS;
    pk_app_present_modal(&app, PK_PAGE_RESULT);
    expect(app.page == PK_PAGE_RESULT && app.modal_return_page == PK_PAGE_SETTINGS,
           "authority: modal captured SETTINGS");
    pk_app_present_modal(&app, PK_PAGE_RESULT);
    expect(app.modal_return_page == PK_PAGE_SETTINGS, "authority: nested modal keeps capture");
    pk_app_exit_wait(&app);
    expect(app.page == PK_PAGE_SETTINGS, "authority: dismiss returns to capture");

    /* A connection event repairs only the OFFLINE flow page. */
    app.page = PK_PAGE_SETTINGS;
    pk_app_set_connected(&app, false);
    pk_app_set_connected(&app, true);
    expect(app.page == PK_PAGE_SETTINGS, "authority: connect does not move SETTINGS");
    app.page = PK_PAGE_OFFLINE;
    pk_app_set_connected(&app, false);
    pk_app_set_connected(&app, true);
    expect(app.page == PK_PAGE_MAIN, "authority: connect completes the OFFLINE flow");
}

static void test_preset_vin_skips_softap(void)
{
    pk_app_t app;

    /* A preset VIN is already submitted: pair directly, no SoftAP portal. */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.now = 1000;
    memcpy(app.vin, VIN_A, PK_VIN_BUF);
    app.has_vin = true;
    expect(pk_app_enter_vin(&app), "preset VIN enters pairing");
    expect(!app.ap, "preset VIN does not open the SoftAP portal");
    expect(app.page == PK_PAGE_PAIR && app.pair_step == 1,
           "preset VIN goes straight to PAIR step 1");
    expect(app.pair_deadline > app.now, "preset VIN sets the approval deadline");

    /* Preset VIN already in the store: add-car returns to the list, no re-pair. */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.now = 1000;
    expect(pk_store_add_verified(&app.store, VIN_A, PK_STORE_CRASH_NONE),
           "store already holds VIN_A");
    memcpy(app.vin, VIN_A, PK_VIN_BUF);
    app.has_vin = true;
    expect(pk_app_enter_vin(&app), "stored preset VIN enter");
    expect(app.page == PK_PAGE_CARS && !app.ap,
           "stored preset VIN shows the car list without SoftAP");

    /* Without a preset the Wi-Fi VIN portal remains the entry path. */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.now = 1000;
    expect(pk_app_enter_vin(&app), "no preset enters VIN portal");
    expect(app.ap && app.page == PK_PAGE_VIN,
           "no preset opens the SoftAP VIN page");
}

static void test_sentry_idle_and_defrost_mode(void)
{
    pk_proto_carserver_resp_t r;

    /* ClosuresState.sentry_mode_state = Idle(2): Sentry is enabled but not
     * armed yet. It must count as "on" or the toggle keeps sending on. */
    {
        const uint8_t idle[] = { 0x0A, 0x00, 0x12, 0x07, 0x4A, 0x05,
                                 0x9A, 0x01, 0x02, 0x12, 0x00 };
        memset(&r, 0, sizeof(r));
        expect(pk_proto_parse_carserver_response(idle, sizeof(idle), &r),
               "sentry idle: parse");
        expect(r.has_closures_state && r.sentry_present && r.sentry_armed,
               "sentry idle(2) counts as enabled");
    }
    {
        const uint8_t off[] = { 0x0A, 0x00, 0x12, 0x07, 0x4A, 0x05,
                                0x9A, 0x01, 0x02, 0x0A, 0x00 };
        memset(&r, 0, sizeof(r));
        expect(pk_proto_parse_carserver_response(off, sizeof(off), &r),
               "sentry off: parse");
        expect(r.has_closures_state && r.sentry_present && !r.sentry_armed,
               "sentry off(1) counts as disabled");
    }

    /* ClimateState.DefrostMode = Max(3) is the real max-defrost state. */
    {
        const uint8_t max[] = { 0x0A, 0x00, 0x12, 0x07, 0x22, 0x05,
                                0x9A, 0x02, 0x02, 0x1A, 0x00 };
        memset(&r, 0, sizeof(r));
        expect(pk_proto_parse_carserver_response(max, sizeof(max), &r),
               "defrost max: parse");
        expect(r.has_climate_state && r.is_preconditioning_present &&
               r.is_preconditioning,
               "DefrostMode Max(3) counts as preconditioning on");
    }
    {
        const uint8_t off[] = { 0x0A, 0x00, 0x12, 0x07, 0x22, 0x05,
                                0x9A, 0x02, 0x02, 0x0A, 0x00 };
        memset(&r, 0, sizeof(r));
        expect(pk_proto_parse_carserver_response(off, sizeof(off), &r),
               "defrost off: parse");
        expect(r.has_climate_state && r.is_preconditioning_present &&
               !r.is_preconditioning,
               "DefrostMode Off(1) counts as preconditioning off");
    }
}

static void feed_adc_span(pk_app_t *app, pk_btn_adapter_t *btn,
                          pk_ms_t start_ms, pk_ms_t end_ms,
                          int mv, bool valid)
{
    pk_ms_t t;
    for (t = start_ms; t < end_ms; t += 5u) {
        (void)pk_btn_adapter_feed_mv(btn, t, mv, valid);
        (void)pk_app_tick(app, t);
    }
}

static void setup_connected_main_for_keys(pk_app_t *app, pk_ble_adapter_t *ad,
                                          pk_btn_adapter_t *btn)
{
    g_cap_writes = 0;
    g_cap_write_rc = PK_OK;
    pk_app_init(app, PK_VEHICLE_NONE, true);
    pk_ble_adapter_init(ad);
    ad->radio.write_once = capture_write;
    ad->radio.connect_once = fake_connect;
    ad->radio.disconnect = fake_disconnect;
    ad->radio.cancel = fake_cancel;
    ad->radio.has_session = fake_has_session;
    pk_ble_adapter_attach(app, ad);
    expect(add_and_select(app, VIN_A) >= 0, "optE: add VIN_A");
    ad->connected_slot = app->vehicle;
    pk_app_set_connected(app, true);
    pk_app_tick(app, 1000);
    app->awake = true;
    app->page = PK_PAGE_MAIN;
    pk_btn_adapter_init(btn, app);
}

/* Command confirm/cancel editors: short ● on the field or Save sends. */
static void focus_editor_save(pk_app_t *app)
{
    app->editor_index = 1;
    app->editing = false;
}

static void short_dot_at(pk_app_t *app, pk_ms_t press_at)
{
    (void)pk_app_button_edge(app, press_at, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(app, press_at + 80u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(app, press_at + 80u + PK_DOUBLE_MS + 10u);
}

static void test_double_click_option_e_regressions(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* 0. Pure 3-sample median filter rejects single-sample spikes and
     * preserves invalid when < 2 samples are valid. */
    {
        bool valid = false;
        expect(pk_btn_median3(303, 3300, 305, &valid) == 305 && valid,
               "optE: median3 rejects single high spike");
        expect(pk_btn_median3(-1, 303, 307, &valid) == 305 && valid,
               "optE: median3 averages 2 valid samples");
        expect(pk_btn_median3(-1, -1, 303, &valid) == -1 && !valid,
               "optE: median3 stays invalid when < 2 valid");
    }

    /* 1. Fast double-click on secondary pages (PK_PAGE_CARS): 60 ms and 90 ms
     * physical release gaps must produce a double-click (CARS -> MAIN), never
     * a single click or long press; on PK_PAGE_MAIN, first tap commits immediately. */
    {
        const pk_ms_t gaps[2] = { 60u, 90u };
        size_t i;
        for (i = 0; i < 2; i++) {
            pk_ms_t t = 1100u;
            pk_ms_t gap = gaps[i];
            setup_connected_main_for_keys(&app, &ad, &btn);
            app.page = PK_PAGE_CARS;
            app.car_focus = PK_LIST_STATUS;
            feed_adc_span(&app, &btn, t, t + 100u, 303, true);          t += 100u;
            feed_adc_span(&app, &btn, t, t + gap, 2950, true);          t += gap;
            feed_adc_span(&app, &btn, t, t + 100u, 303, true);          t += 100u;
            feed_adc_span(&app, &btn, t, t + 500u, 2950, true);
            expect(app.page == PK_PAGE_MAIN && g_cap_writes == 0,
                   "optE: fast double-click (60/90 ms gap) on CARS returns MAIN without opening STATUS");
        }
    }

    /* 2. Slow double-click: 220 ms and 260 ms physical release gaps on
     * SETTINGS must return to MAIN without splitting into two single clicks. */
    {
        const pk_ms_t gaps[2] = { 220u, 260u };
        size_t i;
        for (i = 0; i < 2; i++) {
            pk_ms_t t = 1100u;
            pk_ms_t gap = gaps[i];
            setup_connected_main_for_keys(&app, &ad, &btn);
            app.page = PK_PAGE_SETTINGS;
            app.focus = PK_SETTING_BRIGHTNESS;
            feed_adc_span(&app, &btn, t, t + 100u, 303, true);          t += 100u;
            feed_adc_span(&app, &btn, t, t + gap, 2950, true);          t += gap;
            feed_adc_span(&app, &btn, t, t + 100u, 303, true);          t += 100u;
            feed_adc_span(&app, &btn, t, t + 500u, 2950, true);
            expect(app.page == PK_PAGE_MAIN && !app.edit_open && g_cap_writes == 0,
                   "optE: slow double-click (220/260 ms gap) returns MAIN without click");
        }
    }

    /* 3. Main-loop stall (~70 ms) after first release: 5 ms samples buffered
     * in pk_btn_sample_ring_t are drained with their real timestamps before
     * pk_app_tick(late_now), so double-click still wins even when late_now > deadline. */
    {
        pk_btn_sample_ring_t ring;
        pk_btn_sample_t samp;
        pk_ms_t t;
        pk_ms_t late_now;

        setup_connected_main_for_keys(&app, &ad, &btn);
        app.page = PK_PAGE_SETTINGS;
        app.focus = PK_SETTING_BRIGHTNESS;
        pk_btn_ring_init(&ring);

        /* First press (1100..1180) and release (1180..1240 -> RELEASE at 1220, deadline=1520). */
        feed_adc_span(&app, &btn, 1100u, 1460u, 303, false); /* unused */
        setup_connected_main_for_keys(&app, &ad, &btn);
        app.page = PK_PAGE_SETTINGS;
        app.focus = PK_SETTING_BRIGHTNESS;
        feed_adc_span(&app, &btn, 1100u, 1180u, 303, true);
        feed_adc_span(&app, &btn, 1180u, 1460u, 2950, true);
        expect(app.keys.deadline_valid, "optE stall: deadline armed after first release");

        /* Main loop stalls for 70 ms (1460..1535) while 5 ms timer buffers
         * the second press starting at t=1460 (confirms at t=1500 <= deadline 1520). */
        for (t = 1460u; t <= 1535u; t += 5u) {
            (void)pk_btn_ring_push(&ring, t, 303, true);
        }
        late_now = 1535u; /* past deadline 1520 */
        while (pk_btn_ring_pop(&ring, &samp)) {
            (void)pk_btn_adapter_feed_mv(&btn, samp.ts_ms, samp.mv, samp.valid);
        }
        (void)pk_app_tick(&app, late_now);
        /* Release second press */
        feed_adc_span(&app, &btn, 1540u, 1620u, 2950, true);
        expect(app.page == PK_PAGE_MAIN && !app.edit_open && g_cap_writes == 0,
               "optE: 70 ms main-loop stall after release still recognizes double-click");
    }

    /* 4. ● release sweeping through ▼ window (600 mV for 15 ms) must not emit
     * PK_KEY_DOWN; an 80 ms cross-window glitch while holding ● is absorbed by
     * the 120 ms cross-window lock. */
    {
        setup_connected_main_for_keys(&app, &ad, &btn);
        app.page = PK_PAGE_SETTINGS;
        app.focus = PK_SETTING_BRIGHTNESS;
        feed_adc_span(&app, &btn, 1100u, 1200u, 303, true);
        /* 80 ms cross-window glitch into ▼ (600 mV) then back to ● (303 mV) */
        feed_adc_span(&app, &btn, 1200u, 1280u, 600, true);
        feed_adc_span(&app, &btn, 1280u, 1340u, 303, true);
        expect(app.focus == PK_SETTING_BRIGHTNESS && !app.side.active,
               "optE: 80 ms cross-window glitch absorbed by 120 ms lock");
        /* Release sweeping through ▼ for 15 ms then idle 2950 mV */
        feed_adc_span(&app, &btn, 1340u, 1355u, 600, true);
        feed_adc_span(&app, &btn, 1355u, 1450u, 2950, true);
        expect(app.focus == PK_SETTING_BRIGHTNESS && !app.side.active,
               "optE: release sweep through DOWN window emits no DOWN key");
    }

    /* 5. Invalid/failed ADC readings (60 ms) during ● hold must NOT release ●
     * early; 120 ms keep-alive holds the key and 500 ms long press still fires. */
    {
        setup_connected_main_for_keys(&app, &ad, &btn);
        feed_adc_span(&app, &btn, 1100u, 1300u, 303, true);
        feed_adc_span(&app, &btn, 1300u, 1360u, -1, false);
        expect(app.keys.down, "optE: 60 ms invalid ADC does not release DOT early");
        feed_adc_span(&app, &btn, 1360u, 1750u, 303, true);
        expect(app.page == PK_PAGE_CARS,
               "optE: DOT long-press still fires after 60 ms invalid ADC glitch");
    }

    /* 6. Physical 430 ms hold (< 500 ms) must be a single-click, not inflated
     * by +80 ms into a 500 ms long-press. */
    {
        setup_connected_main_for_keys(&app, &ad, &btn);
        pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
        feed_adc_span(&app, &btn, 1100u, 1530u, 303, true);  /* 430 ms physical hold */
        feed_adc_span(&app, &btn, 1530u, 1600u, 2950, true); /* immediate commit on release */
        expect(app.page == PK_PAGE_MAIN && g_cap_writes == 1 &&
               g_cap_frame.action == PK_ACTION_LOCK,
               "optE: 430 ms physical hold commits single-click LOCK on release, not 500 ms hold");
    }

    /* 7. Background park-grant expiry during an active double-click window
     * on secondary pages (PK_PAGE_CARS) must not clear deadline_valid. */
    {
        setup_connected_main_for_keys(&app, &ad, &btn);
        grant_park(&app);
        app.grant.until = 1300u; /* expires mid-double-click window */
        app.page = PK_PAGE_CARS;
        app.car_focus = PK_LIST_STATUS;
        feed_adc_span(&app, &btn, 1100u, 1180u, 303, true);
        feed_adc_span(&app, &btn, 1180u, 1360u, 2950, true); /* grant expires at 1300 */
        expect(!app.has_grant && app.keys.deadline_valid,
               "optE: background grant expiry preserves active double-click deadline");
        feed_adc_span(&app, &btn, 1360u, 1440u, 303, true);
        feed_adc_span(&app, &btn, 1440u, 1520u, 2950, true);
        expect(app.page == PK_PAGE_MAIN,
               "optE: double-click completes across background grant expiry");
    }
}

static void drain_ring_with_wake_guard(key_guard_t *guard, pk_btn_sample_ring_t *ring,
                                       pk_btn_adapter_t *btn, pk_app_t *app,
                                       int live_mv, pk_ms_t live_now_ms)
{
    pk_btn_sample_t samp;
    bool drained = false;

    while (guard->armed && pk_btn_ring_pop(ring, &samp)) {
        bool released = (samp.valid && samp.mv >= PK_BTN_MV_RELEASED_MIN);
        drained = true;
        (void)key_guard_consume(guard, released, (int64_t)samp.ts_ms * 1000);
    }
    if (!drained && guard->armed) {
        bool released = (live_mv >= PK_BTN_MV_RELEASED_MIN);
        (void)key_guard_consume(guard, released, (int64_t)live_now_ms * 1000);
    }
    while (pk_btn_ring_pop(ring, &samp)) {
        if (guard->armed) {
            bool released = (samp.valid && samp.mv >= PK_BTN_MV_RELEASED_MIN);
            (void)key_guard_consume(guard, released, (int64_t)samp.ts_ms * 1000);
            continue;
        }
        (void)pk_btn_adapter_feed_mv(btn, samp.ts_ms, samp.mv, samp.valid);
    }
    (void)pk_app_tick(app, live_now_ms);
}

static void test_deep_sleep_wake_guard_ring_replay(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    pk_btn_sample_ring_t ring;
    key_guard_t guard;
    pk_ms_t t;

    /* 1. Disconnected with saved car: key held during bsp_button_init(), then
     * released within the last 320 ms before main loop starts. Ring holds
     * historical press + release; live ADC already reads 2950 mV (released).
     * Guard must swallow historical press+release and NOT trigger reconnect. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_set_connected(&app, false);
    pk_app_cancel_reconnect(&app);
    app.page = PK_PAGE_MAIN;
    pk_btn_ring_init(&ring);
    memset(&guard, 0, sizeof(guard));
    key_guard_arm(&guard, 1000LL * 1000, 10000LL * 1000);
    key_guard_sync_released(&guard, false); /* still held at bsp_button_init */

    for (t = 1100u; t < 1250u; t += 5u) {
        (void)pk_btn_ring_push(&ring, t, 303, true);
    }
    for (t = 1250u; t < 1300u; t += 5u) {
        (void)pk_btn_ring_push(&ring, t, 2950, true);
    }
    drain_ring_with_wake_guard(&guard, &ring, &btn, &app, 2950, 1300u);
    (void)pk_app_tick(&app, 1700u); /* past 300 ms single-click deadline */
    expect(!guard.armed && !app.reconnect.active && app.page == PK_PAGE_MAIN &&
           !app.keys.deadline_valid && g_cap_writes == 0,
           "wake-guard: pre-loop release in ring does not replay click or reconnect");

    /* 2. Connected with saved car: same pre-loop press + release in ring must
     * NOT commit a main-screen LOCK/UNLOCK write. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_btn_ring_init(&ring);
    memset(&guard, 0, sizeof(guard));
    key_guard_arm(&guard, 1000LL * 1000, 10000LL * 1000);
    key_guard_sync_released(&guard, false);

    for (t = 1100u; t < 1250u; t += 5u) {
        (void)pk_btn_ring_push(&ring, t, 303, true);
    }
    for (t = 1250u; t < 1300u; t += 5u) {
        (void)pk_btn_ring_push(&ring, t, 2950, true);
    }
    drain_ring_with_wake_guard(&guard, &ring, &btn, &app, 2950, 1300u);
    (void)pk_app_tick(&app, 1700u);
    expect(!guard.armed && g_cap_writes == 0 && app.page == PK_PAGE_MAIN,
           "wake-guard: pre-loop release in ring does not commit main-screen action");

    /* 3. Still held entering main loop: guard stays armed, swallows held
     * samples, and disarms cleanly on subsequent release without emitting click. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_btn_ring_init(&ring);
    memset(&guard, 0, sizeof(guard));
    key_guard_arm(&guard, 1000LL * 1000, 10000LL * 1000);
    key_guard_sync_released(&guard, false);

    for (t = 1100u; t < 1250u; t += 5u) {
        (void)pk_btn_ring_push(&ring, t, 303, true);
    }
    drain_ring_with_wake_guard(&guard, &ring, &btn, &app, 303, 1250u);
    expect(guard.armed && g_cap_writes == 0,
           "wake-guard: still-held wake key stays armed");
    for (t = 1255u; t < 1310u; t += 5u) {
        (void)pk_btn_ring_push(&ring, t, 2950, true);
    }
    drain_ring_with_wake_guard(&guard, &ring, &btn, &app, 2950, 1310u);
    (void)pk_app_tick(&app, 1700u);
    expect(!guard.armed && g_cap_writes == 0 && app.page == PK_PAGE_MAIN,
           "wake-guard: subsequent release disarms without emitting click");
}

static void test_command_observation_decoupling(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    pk_intent_t intent;

    /* 1. Fault classification: BUSY / TIMEOUT preserve known vcsec_status_valid;
     * auth/counter/resync faults invalidate it. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
    expect(app.vcsec_status_valid && pk_app_primary(&app) == PK_ACTION_UNLOCK,
           "decouple: initial authenticated LOCKED selects UNLOCK");

    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1100u), "decouple: UNLOCK commits");
    pk_app_protocol_fault_ex(&app, PK_PROTO_FAULT_BUSY, true, true);
    expect(!app.has_pending && !app.busy && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "decouple: FAULT_BUSY ends txn but preserves known VCSEC lock state");

    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1150u), "decouple: UNLOCK commits before priv fault");
    pk_app_protocol_fault_ex(&app, PK_PROTO_FAULT_INSUFFICIENT_PRIVILEGES, true, true);
    expect(!app.has_pending && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "decouple: INSUFFICIENT_PRIVILEGES preserves known VCSEC lock state");

    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1180u), "decouple: UNLOCK commits before unauth busy");
    pk_app_protocol_fault_ex(&app, PK_PROTO_FAULT_BUSY, true, false);
    expect(!app.has_pending && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "decouple: unauthenticated non-resync outer fault preserves known VCSEC lock state");

    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1200u), "decouple: UNLOCK commits before counter fault");
    pk_app_protocol_fault_ex(&app, PK_PROTO_FAULT_INVALID_COUNTER, true, true);
    expect(!app.vcsec_status_valid && app.vcsec_lock_state == PK_LOCK_READ_UNKNOWN &&
           pk_app_primary(&app) == PK_ACTION_VCSEC_GET_STATUS_ONCE,
           "decouple: INVALID_COUNTER invalidates lock state and primary is read-only query, not LOCK");

    /* 2. UNLOCK timeout starts a read-only verify. A missing reply keeps the
     * last confirmed lock and stays unconfirmed; it does not become 查锁态. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1100u), "decouple: UNLOCK commits for timeout test");
    pk_app_tick(&app, 1100u + PK_COMMAND_WAIT_MS + 10u);
    expect(app.has_pending && app.pending.kind == PK_PENDING_UNLOCK_VERIFY &&
           app.pending.action == PK_ACTION_VCSEC_GET_STATUS_ONCE,
           "decouple: UNLOCK timeout symmetrically starts read-only unlock verify");
    pk_app_tick(&app, 1100u + PK_COMMAND_WAIT_MS + 10u + PK_LOCK_VERIFY_MS + 10u);
    expect(!app.has_pending && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_LOCKED &&
           app.message == PK_MSG_CMD_UNCONFIRMED &&
           pk_app_primary(&app) == PK_ACTION_UNLOCK,
           "decouple: UNLOCK verify timeout keeps confirmed LOCKED and primary is not 查锁态");

    /* 3. Comfort toggles: sentry/port refuse UNKNOWN, and ACCEPTED never optimistically
     * flips caps without a vehicle observation. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.caps.climate_on = PK_CAP_UNKNOWN;
    app.caps.preconditioning = PK_CAP_UNKNOWN;
    app.caps.sentry_known = false;
    app.caps.port_open = PK_CAP_UNKNOWN;
    expect(!pk_app_activate_setting(&app, PK_SETTING_SENTRY) &&
               app.edit_open && app.edit_key == PK_SETTING_SENTRY &&
               app.draft.bool_enabled == PK_CAP_UNKNOWN && !app.has_pending,
           "decouple: sentry opens unselected editor without sending");
    expect(!pk_app_activate_setting(&app, PK_SETTING_PORT) &&
               app.edit_open && app.edit_key == PK_SETTING_PORT &&
               app.draft.bool_enabled == PK_CAP_UNKNOWN && !app.has_pending,
           "decouple: port opens unselected editor without sending");

    app.caps.sentry_known = true;
    app.caps.sentry_armed = false;
    (void)pk_app_activate_setting(&app, PK_SETTING_SENTRY);
    app.draft.bool_enabled = PK_CAP_YES;
    expect(pk_app_save_editor(&app),
           "decouple: sentry save sends when explicitly selected");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "decouple: sentry ACCEPTED completes txn");
    expect(!app.caps.sentry_armed,
           "decouple: ACCEPTED does not optimistically flip sentry_armed");

    /* 4. In-flight busy press does not kill observation or send a 2nd command. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1100u) && g_cap_writes == 1,
           "decouple: first UNLOCK sent");
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(!pk_app_commit(&app, &intent, 1200u) && app.message == PK_MSG_BUSY_NO_QUEUE &&
           g_cap_writes == 1 && app.vcsec_status_valid,
           "decouple: busy press rejected without killing observation or double-sending");

    /* 5. Session-level rx_window & passive observation track:
     * pk_session_accept_observation_rx rejects plaintext and resets rx_window
     * on conn_gen change. */
    {
        pk_session_ctx_t sctx;
        pk_proto_session_t sess;
        pk_proto_routable_t rmsg;
        pk_session_obs_in_t obs;
        uint8_t plain[32];
        size_t plen = 0;
        pk_evidence_t ev = PK_EVIDENCE_UNKNOWN;
        uint8_t dummy[4] = { 1, 2, 3, 4 };

        pk_session_init(&sctx);
        pk_session_set_conn_gen(&sctx, 7u);
        memset(&sess, 0, sizeof(sess));
        sess.valid = true;
        memset(&rmsg, 0, sizeof(rmsg));
        rmsg.has_from_domain = true;
        rmsg.from_domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY;
        rmsg.has_payload_bytes = true;
        memcpy(rmsg.payload_bytes, dummy, sizeof(dummy));
        rmsg.payload_len = sizeof(dummy);
        obs = (pk_session_obs_in_t){
            .slot = 0, .conn_gen = 7u, .domain = PK_PROTO_DOMAIN_VEHICLE_SECURITY,
            .vin = VIN_A, .sess = &sess, .rmsg = &rmsg,
        };
        expect(!pk_session_accept_observation_rx(&sctx, &obs, plain, sizeof(plain), &plen, &ev),
               "decouple: passive observation rejects unauthenticated plaintext");
        expect(pk_session_rx_window(&sctx, PK_PROTO_DOMAIN_VEHICLE_SECURITY) != NULL &&
               pk_session_rx_window(&sctx, PK_PROTO_DOMAIN_INFOTAINMENT) != NULL,
               "decouple: session exposes per-domain rx_window");
    }

    /* 6. Connected, unparked, unknown lock state with PK_MSG_RECONNECTED:
     * primary is PK_ACTION_VCSEC_GET_STATUS_ONCE and main subtitle never tells
     * the user to lock the car. */
    {
        const char *sub;
        setup_connected_main_for_keys(&app, &ad, &btn);
        app.message = PK_MSG_RECONNECTED;
        app.vcsec_status_valid = false;
        app.vcsec_lock_state = PK_LOCK_READ_UNKNOWN;
        app.has_grant = false;
        expect(app.connected && !pk_app_parked(&app) &&
               pk_app_primary(&app) == PK_ACTION_VCSEC_GET_STATUS_ONCE,
               "decouple: connected unparked unknown-lock primary is read-only query");
        sub = pk_copy_unknown_lock_subtitle(app.message);
        expect(sub && strstr(sub, "查锁态") != NULL &&
               strstr(sub, "锁车") == NULL && strstr(sub, "闭锁") == NULL,
               "decouple: PK_MSG_RECONNECTED subtitle prompts lock-status check, never lock");
        sub = pk_copy(PK_MSG_RECONNECTED);
        expect(sub && strstr(sub, "查锁态") != NULL &&
               strstr(sub, "锁车") == NULL && strstr(sub, "闭锁") == NULL,
               "decouple: PK_MSG_RECONNECTED copy itself never prompts lock");
    }

    /* 7. Partial VehicleStatus with PK_LOCK_READ_UNKNOWN must NOT clobber
     * already-known vcsec_status_valid / vcsec_lock_state. */
    {
        setup_connected_main_for_keys(&app, &ad, &btn);
        pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
        pk_app_vcsec_status(&app, true, PK_LOCK_READ_UNKNOWN);
        expect(app.vcsec_status_valid && app.vcsec_lock_state == PK_LOCK_READ_LOCKED &&
               app.vcsec_asleep,
               "decouple: missing-field VehicleStatus preserves known lock state");
    }

    /* 8. Local verify timeout, a failed follow-up GET_STATUS, and an unknown
     * lock packet keep a confirmed lock. A complete VehicleStatus that omits
     * field 2 is proto3 UNLOCKED. Explicit zero still means unlocked. */
    {
        const uint8_t omitted[] = { 0x0A, 0x02, 0x18, 0x02 };
        const uint8_t explicit_zero[] = { 0x0A, 0x02, 0x10, 0x00 };
        pk_proto_vcsec_resp_t parsed;
        bool shown_unlocked;

        setup_connected_main_for_keys(&app, &ad, &btn);
        pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
        intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
        expect(pk_app_commit(&app, &intent, 1100u), "decouple: LOCK commits for verify timeout");
        expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
               "decouple: LOCK accept starts verify");
        pk_app_tick(&app, app.pending.deadline + 1u);
        shown_unlocked = app.vcsec_status_valid &&
                         app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED;
        expect(!app.has_pending && app.message == PK_MSG_LOCK_UNCONFIRMED &&
               shown_unlocked && pk_app_primary(&app) == PK_ACTION_LOCK,
               "decouple: LOCK verify timeout keeps confirmed UNLOCKED");

        setup_connected_main_for_keys(&app, &ad, &btn);
        pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
        intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
        expect(pk_app_commit(&app, &intent, 1100u), "decouple: UNLOCK commits before GET_STATUS failure");
        g_cap_write_rc = PK_ERR_UNKNOWN;
        pk_app_tick(&app, 1100u + PK_COMMAND_WAIT_MS + 10u);
        g_cap_write_rc = PK_OK;
        expect(!app.has_pending && app.vcsec_status_valid &&
               app.vcsec_lock_state == PK_LOCK_READ_LOCKED &&
               app.message == PK_MSG_CMD_UNCONFIRMED &&
               pk_app_primary(&app) == PK_ACTION_UNLOCK,
               "decouple: GET_STATUS send failure keeps confirmed LOCKED");

        setup_connected_main_for_keys(&app, &ad, &btn);
        pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
        intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
        expect(pk_app_commit(&app, &intent, 1100u), "decouple: LOCK commits for unknown packet");
        expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
               "decouple: verify pending for unknown packet");
        {
            pk_lock_packet_t pkt;
            memset(&pkt, 0, sizeof(pkt));
            pkt.request_id = app.pending.id;
            pkt.authenticated = true;
            pkt.correlated = true;
            pkt.adapter_verified = true;
            pkt.lock = PK_LOCK_READ_UNKNOWN;
            pkt.complete = true;
            expect(pk_app_lock_packet(&app, &pkt), "decouple: unknown lock packet is handled");
        }
        expect(app.message == PK_MSG_LOCK_UNCONFIRMED && app.vcsec_status_valid &&
               app.vcsec_lock_state == PK_LOCK_READ_LOCKED &&
               pk_app_primary(&app) == PK_ACTION_UNLOCK,
               "decouple: unknown lock packet does not clear confirmed LOCKED");

        setup_connected_main_for_keys(&app, &ad, &btn);
        pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
        expect(pk_proto_parse_vcsec_response(omitted, sizeof(omitted), &parsed) &&
               parsed.has_lock_state && parsed.lock_state == PK_LOCK_READ_UNLOCKED &&
               parsed.sleep_status == 2,
               "decouple: complete status with omitted field 2 parses as UNLOCKED");
        pk_app_vcsec_status(&app, parsed.sleep_status == 2, parsed.lock_state);
        shown_unlocked = app.vcsec_status_valid &&
                         app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED;
        expect(shown_unlocked && app.vcsec_asleep &&
               pk_app_primary(&app) == PK_ACTION_LOCK,
               "decouple: complete omitted field 2 updates a confirmed lock to UNLOCKED");

        pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNKNOWN);
        app.vcsec_status_valid = false;
        app.vcsec_lock_state = PK_LOCK_READ_UNKNOWN;
        app.vcsec_asleep = false;
        pk_app_vcsec_status(&app, parsed.sleep_status == 2, parsed.lock_state);
        shown_unlocked = app.vcsec_status_valid &&
                         app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED;
        expect(shown_unlocked && app.vcsec_asleep &&
               pk_app_primary(&app) == PK_ACTION_LOCK,
               "decouple: complete omitted field 2 creates a usable UNLOCKED state");

        expect(pk_proto_parse_vcsec_response(explicit_zero, sizeof(explicit_zero), &parsed) &&
               parsed.has_lock_state && parsed.lock_state == PK_LOCK_READ_UNLOCKED,
               "decouple: explicit zero parses as UNLOCKED");
        pk_app_vcsec_status(&app, false, parsed.lock_state);
        shown_unlocked = app.vcsec_status_valid &&
                         app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED;
        expect(shown_unlocked && pk_app_primary(&app) == PK_ACTION_LOCK,
               "decouple: explicit vehicleLockState 0 is a real unlocked observation");
    }
}

static void grant_parked_for_keys(pk_app_t *app)
{
    pk_qualify_sample_t s;

    expect(pk_app_request_qualification(app, false, false),
           "measured-lock: start qualification");
    memset(&s, 0, sizeof(s));
    s.request_id = app->pending.id;
    s.scope = app->pending.scope;
    s.shift = PK_SHIFT_P;
    s.speed_present = true;
    s.speed = 0;
    s.sample_present = true;
    s.sample = app->now;
    s.clock_verified = true;
    s.adapter_verified = true;
    expect(pk_app_qualification_result(app, &s) && pk_app_parked(app),
           "measured-lock: qualified parked (P, speed 0)");
}

static void test_vcsec_measured_2026_lock_state_default(void)
{
    /* 2026 captured, already-authenticated GET_STATUS payloads.
     * Official vcsec.proto still places vehicleLockState at field 2 with
     * proto3 default UNLOCKED(0). These frames omit field 2 but already
     * carry sleep/presence, so the default is a usable lock observation.
     * Unmodeled VehicleStatus fields 7 and 8 are present and ignored. */
    static const uint8_t base_20[] = {
        0x0a, 0x12, 0x0a, 0x02, 0x28, 0x01, 0x18, 0x01,
        0x20, 0x02, 0x38, 0x01, 0x42, 0x06, 0x08, 0x02, 0x10, 0x01, 0x18, 0x01
    };
    static const uint8_t base_16[] = {
        0x0a, 0x0e, 0x18, 0x01, 0x20, 0x02, 0x38, 0x01,
        0x42, 0x06, 0x08, 0x02, 0x10, 0x01, 0x18, 0x01
    };
    static const uint8_t pro_20[] = {
        0x0a, 0x12, 0x0a, 0x02, 0x38, 0x01, 0x18, 0x01,
        0x20, 0x02, 0x38, 0x01, 0x42, 0x06, 0x08, 0x02, 0x10, 0x01, 0x18, 0x01
    };
    static const uint8_t explicit_locked[] = {
        0x0a, 0x06, 0x10, 0x01, 0x18, 0x01, 0x20, 0x02
    };
    static const uint8_t explicit_unlocked[] = {
        0x0a, 0x06, 0x10, 0x00, 0x18, 0x01, 0x20, 0x02
    };
    static const uint8_t command_status_ok[] = {
        0x22, 0x02, 0x08, 0x00
    };
    static const uint8_t empty_status[] = {
        0x0a, 0x00
    };
    static const uint8_t unknown_fields_only[] = {
        0x0a, 0x0a, 0x38, 0x01, 0x42, 0x06, 0x08, 0x02, 0x10, 0x01, 0x18, 0x01
    };
    static const uint8_t presence_only[] = {
        0x0a, 0x02, 0x20, 0x02
    };
    pk_proto_vcsec_resp_t vr;
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    const uint8_t *measured[3];
    const char *measured_name[3];
    size_t measured_len[3];
    size_t i;

    measured[0] = base_20;
    measured[1] = base_16;
    measured[2] = pro_20;
    measured_len[0] = sizeof(base_20);
    measured_len[1] = sizeof(base_16);
    measured_len[2] = sizeof(pro_20);
    measured_name[0] = "base 20-byte";
    measured_name[1] = "base 16-byte";
    measured_name[2] = "pro 20-byte";

    for (i = 0; i < 3; i++) {
        char msg[128];

        memset(&vr, 0, sizeof(vr));
        snprintf(msg, sizeof(msg), "measured %s parses as VehicleStatus", measured_name[i]);
        expect(pk_proto_parse_vcsec_response(measured[i], measured_len[i], &vr), msg);
        snprintf(msg, sizeof(msg), "measured %s has usable UNLOCKED lock state", measured_name[i]);
        expect(vr.has_vehicle_status && vr.has_lock_state &&
               vr.lock_state == PK_LOCK_READ_UNLOCKED &&
               vr.sleep_status == 1, msg);
    }

    expect(pk_proto_parse_vcsec_response(base_20, sizeof(base_20), &vr) &&
           vr.has_closure_statuses &&
           vr.closures[PK_CLOSURE_REAR] == PK_CLOSURE_OPEN &&
           vr.charge_port == PK_CLOSURE_UNKNOWN &&
           vr.closures[PK_CLOSURE_FRONT_LEFT] == PK_CLOSURE_UNKNOWN,
           "measured base 20-byte keeps rearTrunk OPEN");
    expect(pk_proto_parse_vcsec_response(base_16, sizeof(base_16), &vr) &&
           !vr.has_closure_statuses &&
           vr.sleep_status == 1 &&
           vr.has_lock_state && vr.lock_state == PK_LOCK_READ_UNLOCKED,
           "measured base 16-byte has no closures and stays UNLOCKED");
    expect(pk_proto_parse_vcsec_response(pro_20, sizeof(pro_20), &vr) &&
           vr.has_closure_statuses &&
           vr.charge_port == PK_CLOSURE_OPEN &&
           vr.closures[PK_CLOSURE_REAR] == PK_CLOSURE_UNKNOWN,
           "measured pro 20-byte keeps chargePort OPEN");

    expect(pk_proto_parse_vcsec_response(explicit_locked, sizeof(explicit_locked), &vr) &&
           vr.has_lock_state && vr.lock_state == PK_LOCK_READ_LOCKED &&
           vr.sleep_status == 1,
           "control: explicit field 2 LOCKED stays LOCKED");
    expect(pk_proto_parse_vcsec_response(explicit_unlocked, sizeof(explicit_unlocked), &vr) &&
           vr.has_lock_state && vr.lock_state == PK_LOCK_READ_UNLOCKED &&
           vr.sleep_status == 1,
           "control: explicit field 2 UNLOCKED(0) stays UNLOCKED");
    expect(pk_proto_parse_vcsec_response(command_status_ok, sizeof(command_status_ok), &vr) &&
           !vr.has_vehicle_status && !vr.has_lock_state &&
           vr.lock_state == PK_LOCK_READ_UNKNOWN &&
           vr.has_command_status,
           "control: non-VehicleStatus commandStatus does not invent lock state");
    expect(pk_proto_parse_vcsec_response(empty_status, sizeof(empty_status), &vr) &&
           vr.has_vehicle_status && !vr.has_lock_state &&
           vr.lock_state == PK_LOCK_READ_UNKNOWN,
           "control: empty VehicleStatus does not invent UNLOCKED");
    expect(pk_proto_parse_vcsec_response(unknown_fields_only, sizeof(unknown_fields_only), &vr) &&
           vr.has_vehicle_status && !vr.has_lock_state &&
           vr.lock_state == PK_LOCK_READ_UNKNOWN,
           "control: unmodeled fields 7/8 alone do not invent lock state");
    expect(pk_proto_parse_vcsec_response(presence_only, sizeof(presence_only), &vr) &&
           vr.has_vehicle_status && vr.has_lock_state &&
           vr.lock_state == PK_LOCK_READ_UNLOCKED &&
           vr.sleep_status == 0,
           "control: presence-only complete observation defaults to UNLOCKED");

    /* Connected + qualified park + known UNLOCKED lock must select LOCK,
     * not another GET_STATUS_ONCE. */
    for (i = 0; i < 3; i++) {
        char msg[128];

        setup_connected_main_for_keys(&app, &ad, &btn);
        grant_parked_for_keys(&app);
        expect(pk_proto_parse_vcsec_response(measured[i], measured_len[i], &vr),
               "measured frame parses before primary-action check");
        pk_app_vcsec_status(&app, vr.sleep_status == 2, vr.lock_state);
        snprintf(msg, sizeof(msg),
                 "measured %s sets vcsec_status_valid UNLOCKED", measured_name[i]);
        expect(app.connected && pk_app_parked(&app) &&
               app.vcsec_status_valid && !app.vcsec_asleep &&
               app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED, msg);
        snprintf(msg, sizeof(msg),
                 "measured %s primary action is LOCK, not GET_STATUS_ONCE",
                 measured_name[i]);
        expect(pk_app_primary(&app) == PK_ACTION_LOCK, msg);
    }

    setup_connected_main_for_keys(&app, &ad, &btn);
    grant_parked_for_keys(&app);
    expect(pk_proto_parse_vcsec_response(explicit_locked, sizeof(explicit_locked), &vr) &&
           vr.lock_state == PK_LOCK_READ_LOCKED, "explicit LOCKED control parses");
    pk_app_vcsec_status(&app, vr.sleep_status == 2, vr.lock_state);
    expect(app.vcsec_status_valid && app.vcsec_lock_state == PK_LOCK_READ_LOCKED &&
           pk_app_primary(&app) == PK_ACTION_UNLOCK,
           "control: explicit LOCKED primary action is UNLOCK");
}

static void test_disconnect_preserves_confirmed_lock_state(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* 1. Confirmed LOCKED -> BLE disconnect preserves LOCKED */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
    expect(app.connected && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "disc: pre-condition confirmed LOCKED");
    pk_app_set_connected(&app, false);
    expect(!app.connected && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "disc: BLE disconnect preserves confirmed LOCKED");

    /* 2. Confirmed UNLOCKED -> BLE disconnect preserves UNLOCKED */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    expect(app.connected && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED,
           "disc: pre-condition confirmed UNLOCKED");
    pk_app_set_connected(&app, false);
    expect(!app.connected && app.vcsec_status_valid &&
           app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED,
           "disc: BLE disconnect preserves confirmed UNLOCKED");
}

static void test_vcsec_omitted_closure_and_sleep_defaults(void)
{
    pk_proto_vcsec_resp_t vr;
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* 1. closureStatuses present on wire with ONLY rearTrunk=OPEN (tag 5 = 1);
     * all other closure enums genuinely omitted -> must be PK_CLOSURE_UNKNOWN,
     * NOT PK_CLOSURE_CLOSED (0). */
    static const uint8_t wire_partial_closures[] = {
        0x0a, 0x04, /* VehicleStatus (field 1, len 4) */
        0x0a, 0x02, /* closureStatuses (field 1, len 2) */
        0x28, 0x01  /* rearTrunk (field 5) = OPEN (1) */
    };
    expect(pk_proto_parse_vcsec_response(wire_partial_closures,
                                         sizeof(wire_partial_closures), &vr) &&
           vr.has_vehicle_status && vr.has_closure_statuses &&
           vr.closures[PK_CLOSURE_REAR] == PK_CLOSURE_OPEN &&
           vr.closures[PK_CLOSURE_FRONT_LEFT] == PK_CLOSURE_UNKNOWN &&
           vr.closures[PK_CLOSURE_FRONT_RIGHT] == PK_CLOSURE_UNKNOWN &&
           vr.closures[PK_CLOSURE_REAR_LEFT] == PK_CLOSURE_UNKNOWN &&
           vr.closures[PK_CLOSURE_REAR_RIGHT] == PK_CLOSURE_UNKNOWN &&
           vr.closures[PK_CLOSURE_FRONT] == PK_CLOSURE_UNKNOWN &&
           vr.charge_port == PK_CLOSURE_UNKNOWN,
           "item13: omitted closure enums in closureStatuses stay UNKNOWN, not CLOSED");

    /* 2. Explicit frontDriverDoor=CLOSED(0) on wire is PK_CLOSURE_CLOSED,
     * while omitted frontTrunk and chargePort remain PK_CLOSURE_UNKNOWN. */
    static const uint8_t wire_explicit_closed_door[] = {
        0x0a, 0x04, /* VehicleStatus (field 1, len 4) */
        0x0a, 0x02, /* closureStatuses (field 1, len 2) */
        0x08, 0x00  /* frontDriverDoor (field 1) = CLOSED (0) */
    };
    expect(pk_proto_parse_vcsec_response(wire_explicit_closed_door,
                                         sizeof(wire_explicit_closed_door), &vr) &&
           vr.has_closure_statuses &&
           vr.closures[PK_CLOSURE_FRONT_LEFT] == PK_CLOSURE_CLOSED &&
           vr.closures[PK_CLOSURE_FRONT] == PK_CLOSURE_UNKNOWN &&
           vr.charge_port == PK_CLOSURE_UNKNOWN,
           "item13: explicit wire CLOSED(0) is CLOSED while omitted closures stay UNKNOWN");

    /* 3. VehicleStatus omitting vehicleSleepStatus (field 3) -> sleep_status==0
     * (UNKNOWN, neither AWAKE=1 nor ASLEEP=2) and never treated as asleep. */
    static const uint8_t wire_omit_sleep[] = {
        0x0a, 0x02, /* VehicleStatus (field 1, len 2) */
        0x10, 0x01  /* vehicleLockState (field 2) = LOCKED (1), field 3 omitted */
    };
    expect(pk_proto_parse_vcsec_response(wire_omit_sleep,
                                         sizeof(wire_omit_sleep), &vr) &&
           vr.has_vehicle_status && vr.sleep_status == 0 &&
           vr.sleep_status != 1 && vr.sleep_status != 2,
           "item13: omitted vehicleSleepStatus stays UNKNOWN(0), neither AWAKE nor ASLEEP");

    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, vr.sleep_status == 2, vr.lock_state);
    expect(app.vcsec_status_valid && !app.vcsec_asleep &&
           app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "item13: omitted vehicleSleepStatus never marks vehicle asleep");
}

static void test_pro_p00_flash_and_horn_d09_matrix(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    pk_intent_t intent;

    /* 1. Motion unknown (fresh connect, no park lease) -> FLASH & HONK allowed */
    setup_connected_main_for_keys(&app, &ad, &btn);
    expect(app.motion == PK_MOTION_UNKNOWN && !pk_app_parked(&app),
           "pro-p00: pre-condition motion unknown");
    intent = pk_app_make_intent(&app, PK_ACTION_FLASH);
    expect(pk_app_commit(&app, &intent, 1100u) && g_cap_writes == 1 &&
           g_cap_frame.action == PK_ACTION_FLASH,
           "pro-p00: FLASH commits single-shot when motion unknown");
    /* Busy / no-queue while in-flight */
    intent = pk_app_make_intent(&app, PK_ACTION_HONK);
    expect(!pk_app_commit(&app, &intent, 1150u) && app.message == PK_MSG_BUSY_NO_QUEUE &&
           g_cap_writes == 1,
           "pro-p00: HONK rejected with BUSY_NO_QUEUE while FLASH in-flight");

    setup_connected_main_for_keys(&app, &ad, &btn);
    intent = pk_app_make_intent(&app, PK_ACTION_HONK);
    expect(pk_app_commit(&app, &intent, 1100u) && g_cap_writes == 1 &&
           g_cap_frame.action == PK_ACTION_HONK,
           "pro-p00: HONK commits single-shot when motion unknown");

    /* 2. Known motion -> FLASH & HONK blocked with PK_MSG_MOVING (0 writes) */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.motion = PK_MOTION_TENDENCY;
    app.moving = true;
    intent = pk_app_make_intent(&app, PK_ACTION_FLASH);
    expect(!pk_app_commit(&app, &intent, 1100u) && app.message == PK_MSG_MOVING &&
           g_cap_writes == 0,
           "pro-p00: FLASH blocked on known motion");
    intent = pk_app_make_intent(&app, PK_ACTION_HONK);
    expect(!pk_app_commit(&app, &intent, 1100u) && app.message == PK_MSG_MOVING &&
           g_cap_writes == 0,
           "pro-p00: HONK blocked on known motion");

    /* 3. Qualified parked -> FLASH & HONK allowed */
    setup_connected_main_for_keys(&app, &ad, &btn);
    grant_park(&app);
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_FLASH);
    expect(pk_app_commit(&app, &intent, 1100u) && g_cap_writes == 1 &&
           g_cap_frame.action == PK_ACTION_FLASH,
           "pro-p00: FLASH commits single-shot when qualified parked");

    setup_connected_main_for_keys(&app, &ad, &btn);
    grant_park(&app);
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_HONK);
    expect(pk_app_commit(&app, &intent, 1100u) && g_cap_writes == 1 &&
           g_cap_frame.action == PK_ACTION_HONK,
           "pro-p00: HONK commits single-shot when qualified parked");

    /* 4. Offline -> FLASH & HONK disabled with PK_MSG_RECONNECT_FIRST (0 writes) */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_set_connected(&app, false);
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_FLASH);
    expect(!pk_app_commit(&app, &intent, 1100u) && app.message == PK_MSG_RECONNECT_FIRST &&
           g_cap_writes == 0,
           "pro-p00: FLASH blocked offline with RECONNECT_FIRST");
    intent = pk_app_make_intent(&app, PK_ACTION_HONK);
    expect(!pk_app_commit(&app, &intent, 1100u) && app.message == PK_MSG_RECONNECT_FIRST &&
           g_cap_writes == 0,
           "pro-p00: HONK blocked offline with RECONNECT_FIRST");
}

static void test_pro_p00_flash_horn_stitch_c07_keys(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* 1. Flash via key state machine: single short tap sends once; in-flight no queue */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_FLASH;
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1200u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 1200u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_FLASH,
           "c07: flash short-press sends single PK_ACTION_FLASH");
    /* In-flight press does not queue */
    (void)pk_app_button_edge(&app, 1600u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1700u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 1700u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 1 && app.message == PK_MSG_BUSY_NO_QUEUE,
           "c07: in-flight flash press does not queue");

    /* 2. Horn via key state machine: must arm via short press, then new 1.2s hold */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_HORN;
    /* Unarmed 1.2s hold must NOT send */
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 1100u + 1250u);
    (void)pk_app_button_edge(&app, 2400u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0 && !app.horn_confirm_armed && app.message == PK_MSG_HOLD_HORN,
           "c07: unarmed 1.2s horn hold does not send");
    /* Short press arms confirmation with 0 writes */
    (void)pk_app_button_edge(&app, 2500u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2600u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 2600u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 0 && app.horn_confirm_armed && app.message == PK_MSG_HOLD_HORN,
           "c07: horn short-press arms confirmation with 0 writes");
    /* Hold < 1.2s (1000 ms) must NOT send */
    (void)pk_app_button_edge(&app, 3000u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 3000u + 1000u);
    (void)pk_app_button_edge(&app, 4000u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 4000u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 0, "c07: horn hold under 1.2s does not send");
    /* Arrow away cancels confirmation */
    (void)pk_app_button_edge(&app, 4500u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 4550u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(!app.horn_confirm_armed && g_cap_writes == 0,
           "c07: arrow navigation cancels horn confirmation");
    /* Re-focus horn, arm via short press, then new 1.2s hold sends once */
    app.focus = PK_SETTING_HORN;
    (void)pk_app_button_edge(&app, 5000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 5100u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 5100u + PK_DOUBLE_MS + 10u);
    expect(app.horn_confirm_armed && g_cap_writes == 0, "c07: horn re-armed");
    (void)pk_app_button_edge(&app, 5500u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 5500u + 1200u);
    (void)pk_app_button_edge(&app, 6750u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_HONK && !app.horn_confirm_armed,
           "c07: armed 1.2s horn hold sends single PK_ACTION_HONK");

    /* 3. Known motion blocks both flash and horn through key paths */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.motion = PK_MOTION_TENDENCY;
    app.moving = true;
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_FLASH;
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1200u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 1200u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 0 && app.message == PK_MSG_MOVING,
           "c07: known motion blocks flash via key path");
    app.focus = PK_SETTING_HORN;
    (void)pk_app_button_edge(&app, 2000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2100u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 2100u + PK_DOUBLE_MS + 10u);
    (void)pk_app_button_edge(&app, 2500u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 2500u + 1200u);
    (void)pk_app_button_edge(&app, 3750u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0 && app.message == PK_MSG_MOVING,
           "c07: known motion blocks horn via key path");

    /* 4. Offline page keeps ▲ flash / ▼ horn keys disabled with RECONNECT_FIRST */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_set_connected(&app, false);
    app.page = PK_PAGE_OFFLINE;
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1200u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0 && app.message == PK_MSG_RECONNECT_FIRST && !app.has_pending,
           "c07: offline UP (flash) disabled with RECONNECT_FIRST and no queue");
    (void)pk_app_button_edge(&app, 1500u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2800u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0 && app.message == PK_MSG_RECONNECT_FIRST && !app.has_pending,
           "c07: offline DOWN (horn) disabled with RECONNECT_FIRST and no queue");
}

static void test_pro_p00_flash_horn_user_entry_nav(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    int count = 0;
    const pk_setting_id_t *list = pk_app_quick_settings(&count);
    bool has_flash = false, has_horn = false, has_unscoped = false;
    int i;

    for (i = 0; i < count; i++) {
        if (list[i] == PK_SETTING_FLASH) has_flash = true;
        if (list[i] == PK_SETTING_HORN) has_horn = true;
        if (list[i] == PK_SETTING_CLIMATE || list[i] == PK_SETTING_DEFOG ||
            list[i] == PK_SETTING_VENT || list[i] == PK_SETTING_SEAT ||
            list[i] == PK_SETTING_STEERING) {
            has_unscoped = true;
        }
    }
    expect(count == 9 && has_flash && has_horn && !has_unscoped,
           "c07-entry: settings list includes FLASH, HORN, SENTRY, and PORT without unrelated Pro rows");

    /* Real user path: MAIN -> 500ms hold DOT -> CARS -> UP -> SETTINGS -> short DOT -> DOWN x2 -> FLASH -> short DOT */
    setup_connected_main_for_keys(&app, &ad, &btn);
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS);
    (void)pk_app_button_edge(&app, 1650u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS,
           "c07-entry: 500ms hold on MAIN opens CARS");
    (void)pk_app_button_edge(&app, 1700u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1750u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(app.car_focus == PK_LIST_SETTINGS,
           "c07-entry: UP from car slot 0 wraps to PK_LIST_SETTINGS");
    (void)pk_app_button_edge(&app, 1800u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1850u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 1850u + PK_DOUBLE_MS + 10u);
    expect(app.page == PK_PAGE_SETTINGS && app.focus == PK_SETTING_BRIGHTNESS,
           "c07-entry: selecting PK_LIST_SETTINGS opens SETTINGS at BRIGHTNESS");

    (void)pk_app_button_edge(&app, 2200u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2250u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 2300u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2350u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.focus == PK_SETTING_FLASH,
           "c07-entry: DOWN x2 reaches PK_SETTING_FLASH without direct focus assignment");

    (void)pk_app_button_edge(&app, 2400u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2500u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 2500u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_FLASH,
           "c07-entry: navigated FLASH short-press sends single PK_ACTION_FLASH");

    /* Complete in-flight flash, then DOWN x1 -> HORN -> short DOT arm -> 1.2s DOT hold */
    (void)pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true);
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 3000u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3050u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.focus == PK_SETTING_HORN,
           "c07-entry: DOWN x1 from FLASH reaches PK_SETTING_HORN");

    (void)pk_app_button_edge(&app, 3200u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3300u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 3300u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 0 && app.horn_confirm_armed,
           "c07-entry: navigated HORN short-press arms confirmation with 0 writes");

    (void)pk_app_button_edge(&app, 4000u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 4000u + 1200u);
    (void)pk_app_button_edge(&app, 5250u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_HONK && !app.horn_confirm_armed,
           "c07-entry: navigated HORN armed 1.2s hold sends single PK_ACTION_HONK");
}

static void test_pro_p00_offline_body_spec_and_keys(void)
{
    const pk_offline_body_spec_t *spec = pk_app_offline_body_spec();
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* Offline body key identities and copy must match STITCH C07 (Flash / Reconnect / Horn),
     * not frunk/trunk. */
    expect(spec != NULL, "c07-offline-body: spec non-null");
    expect(spec->top.action == PK_ACTION_FLASH && !spec->top.enabled &&
               strcmp(spec->top.title, "寻车闪灯") == 0 &&
               strcmp(spec->top.gesture, "单击 ▲") == 0 &&
               strcmp(spec->top.status_hint, "请先重连") == 0 &&
               strcmp(spec->top.title, "前备箱") != 0 &&
               strcmp(spec->top.gesture, "长按 ▲") != 0,
           "c07-offline-body: top zone is disabled Flash (寻车闪灯 / 单击 ▲ / 请先重连)");
    expect(spec->mid.action == PK_ACTION_RECONNECT && spec->mid.enabled &&
               strcmp(spec->mid.title, "重新连接") == 0 &&
               strcmp(spec->mid.gesture, "单击 ●") == 0 &&
               strcmp(spec->mid.status_hint, "发起有界扫描连接") == 0,
           "c07-offline-body: mid zone is enabled Reconnect (重新连接 / 单击 ●)");
    expect(spec->bot.action == PK_ACTION_HONK && !spec->bot.enabled &&
               strcmp(spec->bot.title, "寻车鸣笛") == 0 &&
               strcmp(spec->bot.gesture, "长按 ▼") == 0 &&
               strcmp(spec->bot.status_hint, "请先重连") == 0 &&
               strcmp(spec->bot.title, "后备箱") != 0,
           "c07-offline-body: bottom zone is disabled Horn (寻车鸣笛 / 长按 ▼ / 请先重连)");

    /* Offline key presses on ▲ and ▼ must not write or queue. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.connected = false;
    app.page = PK_PAGE_OFFLINE;
    g_cap_writes = 0;

    (void)pk_app_button_edge(&app, 1100u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1180u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0 && app.message == PK_MSG_RECONNECT_FIRST && !app.has_pending,
           "c07-offline-body: offline ▲ short-press disabled with 请先重连, 0 writes, no queue");

    (void)pk_app_button_edge(&app, 1500u, PK_KEY_DOWN, PK_EDGE_PRESS);
    pk_app_tick(&app, 1500u + 1200u);
    (void)pk_app_button_edge(&app, 2750u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0 && app.message == PK_MSG_RECONNECT_FIRST && !app.has_pending,
           "c07-offline-body: offline ▼ long-press disabled with 请先重连, 0 writes, no queue");
}

static void test_pro_p02_no_driving_settings_entry(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* Known motion: real 500ms hold DOT on MAIN opens read-only PK_PAGE_STATUS
     * (never SETTINGS or CARS), and UP on STATUS cannot enter CARS. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.moving = true;
    app.motion = PK_MOTION_TENDENCY;
    app.motion_until = app.now + 30000u;
    app.has_grant = false;
    g_cap_writes = 0;

    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS);
    (void)pk_app_button_edge(&app, 1650u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_STATUS && app.origin == PK_ORIGIN_DRIVING &&
               app.has_pending && app.pending.kind == PK_PENDING_STATUS,
           "p02-no-drive: 500ms hold on MAIN during known motion opens read-only STATUS");
    (void)pk_app_button_edge(&app, 1700u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1740u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_STATUS,
           "p02-no-drive: UP on driving STATUS cannot enter CARS");
    (void)pk_app_button_edge(&app, 1800u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1840u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 1900u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1940u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN,
           "p02-no-drive: double-● on driving STATUS returns to MAIN");

    /* Vehicle management and settings pages remain refused during known motion. */
    expect(!pk_app_navigate(&app, PK_PAGE_SETTINGS) && app.page == PK_PAGE_MAIN &&
               app.message == PK_MSG_DRV_MANAGEMENT,
           "p02-no-drive: PK_PAGE_SETTINGS still refused during known motion");
    expect(!pk_app_navigate(&app, PK_PAGE_CARS) && app.page == PK_PAGE_MAIN &&
               app.message == PK_MSG_DRV_MANAGEMENT,
           "p02-no-drive: PK_PAGE_CARS still refused during known motion");
    expect(!pk_app_navigate(&app, PK_PAGE_VIN) && app.page == PK_PAGE_MAIN &&
               app.message == PK_MSG_DRV_MANAGEMENT,
           "p02-no-drive: PK_PAGE_VIN still refused during known motion");
    expect(!pk_app_navigate(&app, PK_PAGE_PAIR) && app.page == PK_PAGE_MAIN &&
               app.message == PK_MSG_DRV_MANAGEMENT,
           "p02-no-drive: PK_PAGE_PAIR still refused during known motion");
    expect(!pk_app_navigate(&app, PK_PAGE_DELETE_CONFIRM) && app.page == PK_PAGE_MAIN &&
               app.message == PK_MSG_DRV_MANAGEMENT,
           "p02-no-drive: PK_PAGE_DELETE_CONFIRM still refused during known motion");

    /* Driving subtitle only notes closures unavailable, no longer mentioning defog/climate. */
    expect(strcmp(pk_copy(PK_MSG_TRUNK_UNAVAILABLE), "箱盖不可用") == 0 &&
               strstr(pk_copy(PK_MSG_TRUNK_UNAVAILABLE), "除雾请用车内控制") == NULL,
           "p02-no-drive: PK_MSG_TRUNK_UNAVAILABLE states closures unavailable without defog");

    /* Direct activation and action mapping for removed climate/defog settings must not send. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    g_cap_writes = 0;
    expect(pk_setting_action(PK_SETTING_CLIMATE) == PK_ACTION_NONE &&
               pk_setting_action(PK_SETTING_DEFOG) == PK_ACTION_NONE,
           "p02-removed: pk_setting_action returns NONE for CLIMATE and DEFOG");
    expect(!pk_app_activate_setting(&app, PK_SETTING_CLIMATE) &&
               !pk_app_activate_setting(&app, PK_SETTING_DEFOG) &&
               g_cap_writes == 0 && !app.has_pending,
           "p02-removed: direct activation of CLIMATE/DEFOG refused with 0 writes");
}

static void test_pro_charge_port_c06_and_item17(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    int i;

    /* 1. Real navigation: MAIN -> 500ms hold DOT -> CARS -> UP -> SETTINGS -> DOWN x5 -> PORT -> short DOT opens
     * in-page editor with unselected target (PK_CAP_UNKNOWN), 0 writes, no wake.
     * Note: car_wash is intentionally left at default PK_CAP_UNKNOWN (never hand-set to NO). */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.vcsec_status_valid = true;
    app.vcsec_asleep = false;
    app.caps.cable_connected = PK_CAP_NO;
    app.caps.port_open = PK_CAP_NO;
    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.received = app.now;
    app.grant.until = app.now + 30000u;

    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS);
    (void)pk_app_button_edge(&app, 1650u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS, "port-c06: 500ms hold on MAIN opens CARS");
    (void)pk_app_button_edge(&app, 1700u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1750u, PK_KEY_UP, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 1800u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1850u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 1850u + PK_DOUBLE_MS + 10u);
    expect(app.page == PK_PAGE_SETTINGS && app.focus == PK_SETTING_BRIGHTNESS,
           "port-c06: selecting SETTINGS from CARS opens SETTINGS");

    for (i = 0; i < 5; i++) {
        pk_ms_t t = 2200u + (pk_ms_t)(i * 80u);
        (void)pk_app_button_edge(&app, t, PK_KEY_DOWN, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, t + 30u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    }
    expect(app.focus == PK_SETTING_PORT, "port-c06: DOWN x5 reaches PK_SETTING_PORT");

    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 2600u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2640u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 2640u + PK_DOUBLE_MS + 10u);
    expect(app.edit_open && app.edit_key == PK_SETTING_PORT &&
               app.draft.bool_enabled == PK_CAP_UNKNOWN && g_cap_writes == 0 && !app.has_pending,
           "port-c06: short DOT opens unselected OPEN/CLOSE editor with 0 writes and no wake");

    /* Unselected 1.2s hold must not send. */
    (void)pk_app_button_edge(&app, 3000u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 3000u + 1200u);
    (void)pk_app_button_edge(&app, 4250u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0 && !app.has_pending,
           "port-c06: unselected 1.2s hold refuses with 0 writes");

    /* Select OPEN via DOWN -> short DOT on the field sends single CHARGE_PORT_OPEN
     * even with default unassigned car_wash == PK_CAP_UNKNOWN. */
    (void)pk_app_button_edge(&app, 4400u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 4450u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.draft.bool_enabled == PK_CAP_YES, "port-c06: arrow selects explicit OPEN");

    app.grant.received = 4600u;
    app.grant.until = 35000u;
    short_dot_at(&app, 4600u);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_CHARGE_PORT_OPEN &&
               !app.edit_open && !app.editing && app.page == PK_PAGE_SETTINGS,
           "port-c06: short DOT on field after explicit OPEN sends single ChargePortOpen and exits editor");
    (void)pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true);
    if (app.has_pending && app.pending.kind == PK_PENDING_STATUS) {
        (void)pk_app_status_advance(&app);
    }

    /* Reopen port editor -> DOWN x2 selects CLOSE -> DOWN moves to Save -> short DOT sends CHARGE_PORT_CLOSE when port_open == YES. */
    app.caps.port_open = PK_CAP_YES;
    pk_app_tick(&app, 7000u);
    g_cap_writes = 0;
    short_dot_at(&app, 7020u);
    expect(app.edit_open && app.edit_key == PK_SETTING_PORT &&
               app.draft.bool_enabled == PK_CAP_UNKNOWN,
           "port-c06: reopen port editor");
    (void)pk_app_button_edge(&app, 7450u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 7480u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 7530u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 7560u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 7610u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 7640u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.draft.bool_enabled == PK_CAP_NO && app.editor_index == 1 && !app.editing,
           "port-c06: explicit CLOSE is selected and DOWN reaches Save");

    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.received = 7700u;
    app.grant.until = 40000u;
    short_dot_at(&app, 7700u);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_CHARGE_PORT_CLOSE &&
               !app.edit_open,
           "port-c06: short DOT on Save after explicit CLOSE sends single ChargePortClose and exits editor");

    /* Timeout (no response) -> PK_MSG_PORT_UNCONFIRMED and no auto-retry. */
    pk_app_tick(&app, app.pending.deadline + 10u);
    expect(!app.has_pending && g_cap_writes == 1 &&
               app.message == PK_MSG_PORT_UNCONFIRMED &&
               strcmp(pk_copy(app.message), "开启/关闭结果未确认，请先查看充电口") == 0,
           "port-c06: timeout surfaces PK_MSG_PORT_UNCONFIRMED with 0 auto-retries");

    /* 2. D07/D09: known motion and motion unknown block charge port. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.vcsec_status_valid = true;
    app.vcsec_asleep = false;
    app.caps.cable_connected = PK_CAP_NO;
    app.caps.port_open = PK_CAP_NO;
    app.moving = true;
    app.motion = PK_MOTION_TENDENCY;
    app.motion_until = app.now + 30000u;
    app.has_grant = false;
    g_cap_writes = 0;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_OPEN, NULL) != NULL &&
               app.message == PK_MSG_MOVING && g_cap_writes == 0,
           "port-d09: known motion blocks ChargePortOpen");

    app.moving = false;
    app.motion = PK_MOTION_UNKNOWN;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_OPEN, NULL) != NULL &&
               app.message == PK_MSG_UNQUALIFIED && g_cap_writes == 0,
           "port-d09: motion unknown blocks ChargePortOpen until qualified Park");

    /* 3. C06: cable plugged or cable unknown blocks CLOSE; confirmed car wash blocks OPEN. */
    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.received = app.now;
    app.grant.until = app.now + 30000u;
    app.caps.port_open = PK_CAP_YES;
    app.caps.cable_connected = PK_CAP_YES;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_CABLE,
           "port-c06: plugged cable blocks ChargePortClose");
    app.caps.cable_connected = PK_CAP_UNKNOWN;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_CABLE,
           "port-c06: unknown cable blocks ChargePortClose");

    app.caps.port_open = PK_CAP_NO;
    app.caps.car_wash = PK_CAP_YES;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_OPEN, NULL) != NULL &&
               app.message == PK_MSG_CAR_WASH,
           "port-c06: confirmed car wash blocks ChargePortOpen with PK_MSG_CAR_WASH");
    app.caps.car_wash = PK_CAP_UNKNOWN;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_OPEN, NULL) == NULL,
           "port-c06: default unknown car_wash does not block ChargePortOpen");

    /* 4. Item 17: unconfirmed VCSEC status (!vcsec_status_valid) or asleep must report
     * PK_MSG_UNQUALIFIED (never cable/car_wash/already-at-target). */
    app.vcsec_status_valid = false;
    app.vcsec_asleep = false;
    app.caps.port_open = PK_CAP_NO;
    app.caps.cable_connected = PK_CAP_NO;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_UNQUALIFIED,
           "port-item17: !vcsec_status_valid refuses CLOSE with PK_MSG_UNQUALIFIED");
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_OPEN, NULL) != NULL &&
               app.message == PK_MSG_UNQUALIFIED,
           "port-item17: !vcsec_status_valid refuses OPEN with PK_MSG_UNQUALIFIED");

    app.vcsec_status_valid = true;
    app.vcsec_asleep = true;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_UNQUALIFIED,
           "port-item17: asleep refuses CLOSE with PK_MSG_UNQUALIFIED (not cable)");
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_OPEN, NULL) != NULL &&
               app.message == PK_MSG_UNQUALIFIED,
           "port-item17: asleep refuses OPEN with PK_MSG_UNQUALIFIED (not car wash)");

    /* 5. D08: short-confirmed OPEN while asleep uses 1 approved wake -> qualify -> single submit. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_PORT;
    app.vcsec_status_valid = true;
    app.vcsec_asleep = true;
    app.has_grant = false;
    pk_app_begin_editor(&app, PK_SETTING_PORT);
    app.draft.bool_enabled = PK_CAP_YES;
    focus_editor_save(&app);
    g_cap_writes = 0;

    short_dot_at(&app, 2000u);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_VCSEC_WAKE_ONCE &&
               app.has_pending && app.pending.kind == PK_PENDING_WAKE_THEN && app.has_deferred,
           "port-d08: short-confirmed OPEN while asleep starts 1 approved VCSEC wake");

    /* Wake settles -> enters qualification read (does not get blocked by stale vcsec_asleep). */
    app.pending.qphase = 1;
    app.pending.deadline = app.now;
    pk_app_tick(&app, app.now + 1u);
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_GET_QUALIFICATION &&
               app.has_pending && app.pending.kind == PK_PENDING_QUALIFICATION,
           "port-d08: after wake settle, deferred OPEN runs qualification read");

    /* Authenticated Park + zero speed qualification proves awake & parked -> submits ChargePortOpen. */
    {
        pk_qualify_sample_t s;
        memset(&s, 0, sizeof(s));
        s.request_id = app.pending.id;
        s.scope = app.pending.scope;
        s.adapter_verified = true;
        s.clock_verified = true;
        s.sample_present = true;
        s.shift = PK_SHIFT_P;
        s.speed_present = true;
        s.speed = 0;
        expect(pk_app_qualification_result(&app, &s),
               "port-d08: authenticated Park qualification accepted");
        expect(app.vcsec_status_valid && !app.vcsec_asleep &&
                   g_cap_writes == 3 && g_cap_frame.action == PK_ACTION_CHARGE_PORT_OPEN,
               "port-d08: qualification proves awake & submits single ChargePortOpen");
    }

    /* 6. D08: known asleep AND already fresh qualified Park (need_qual == false) for both
     * short-confirmed OPEN and CLOSE must still issue 1 approved wake -> qualify -> submit,
     * without hand-writing pending.qphase. */
    {
        int dir;
        for (dir = 0; dir < 2; dir++) {
            pk_qualify_sample_t s;
            pk_action_t want_act = (dir == 0) ? PK_ACTION_CHARGE_PORT_OPEN
                                              : PK_ACTION_CHARGE_PORT_CLOSE;
            setup_connected_main_for_keys(&app, &ad, &btn);
            app.page = PK_PAGE_SETTINGS;
            app.focus = PK_SETTING_PORT;
            app.vcsec_status_valid = true;
            app.vcsec_asleep = true;
            app.caps.cable_connected = PK_CAP_NO;
            app.caps.port_open = (dir == 0) ? PK_CAP_NO : PK_CAP_YES;
            pk_app_begin_editor(&app, PK_SETTING_PORT);
            app.draft.bool_enabled = (dir == 0) ? PK_CAP_YES : PK_CAP_NO;
            focus_editor_save(&app);
            g_cap_writes = 0;

            /* Fresh Park grant active at commit time (need_qual == false). */
            app.has_grant = true;
            app.grant.proof = true;
            app.grant.parked = true;
            app.grant.scope = pk_app_scope(&app);
            app.grant.received = 2000u;
            app.grant.until = 35000u;
            short_dot_at(&app, 2000u);
            expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_VCSEC_WAKE_ONCE &&
                       app.has_pending && app.pending.kind == PK_PENDING_WAKE_THEN &&
                       app.has_deferred,
                   "port-d08-parked: asleep+fresh-park short DOT starts 1 approved VCSEC wake");

            /* Simulate port_ble.c authenticated VCSEC wake ACK entering settle phase. */
            app.pending.qphase = 1;
            app.pending.deadline = app.now;
            pk_app_tick(&app, app.now + 1u);
            expect(g_cap_writes == 2 && app.has_pending &&
                       app.pending.kind == PK_PENDING_QUALIFICATION &&
                       g_cap_frame.action == PK_ACTION_GET_QUALIFICATION,
                   "port-d08-parked: settle advances to qualification read");

            memset(&s, 0, sizeof(s));
            s.request_id = app.pending.id;
            s.scope = app.pending.scope;
            s.adapter_verified = true;
            s.clock_verified = true;
            s.sample_present = true;
            s.shift = PK_SHIFT_P;
            s.speed_present = true;
            s.speed = 0;
            expect(pk_app_qualification_result(&app, &s),
                   "port-d08-parked: authenticated Park qualification accepted");
            expect(app.vcsec_status_valid && !app.vcsec_asleep &&
                       g_cap_frame.action == want_act,
                   "port-d08-parked: submits single ChargePortOpen/Close after wake+qualify");
        }
    }
}



/*
 * Encode a CarServer Response carrying only VehicleData.ChargeState.
 * Synthetic official-proto payload, not a black-box capture.
 * Official vehicle.proto ChargeState field numbers (re-fetched this ticket):
 *   charging_state = 1 (ChargingState.Unknown=1, Disconnected=2)
 *   conn_charge_cable = 28 (CableType.SNA=1, IEC=2, SAE=3, GB_AC=4, GB_DC=5)
 *   charge_port_door_open = 127
 */
static bool encode_official_charge_state(uint8_t *buf, size_t cap, size_t *written,
                                        bool has_cable, pb_size_t cable_tag,
                                        bool has_charging, pb_size_t charging_tag,
                                        bool door_open)
{
    CarServer_Response enc = CarServer_Response_init_zero;
    pb_ostream_t os;

    if (!buf || !written || cap == 0) {
        return false;
    }
    enc.which_response_msg = CarServer_Response_vehicleData_tag;
    enc.response_msg.vehicleData.has_charge_state = true;
    if (has_cable) {
        enc.response_msg.vehicleData.charge_state.has_conn_charge_cable = true;
        enc.response_msg.vehicleData.charge_state.conn_charge_cable.which_type = cable_tag;
    }
    if (has_charging) {
        enc.response_msg.vehicleData.charge_state.has_charging_state = true;
        enc.response_msg.vehicleData.charge_state.charging_state.which_type = charging_tag;
    }
    enc.response_msg.vehicleData.charge_state.which_optional_charge_port_door_open =
        CarServer_ChargeState_charge_port_door_open_tag;
    enc.response_msg.vehicleData.charge_state.optional_charge_port_door_open
        .charge_port_door_open = door_open;
    os = pb_ostream_from_buffer(buf, cap);
    if (!pb_encode(&os, CarServer_Response_fields, &enc) || os.bytes_written == 0) {
        return false;
    }
    *written = os.bytes_written;
    return true;
}

static void test_charge_port_close_applies_follow_up_status(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    pk_intent_t intent;
    pk_proto_vcsec_resp_t vr;
    pk_proto_carserver_resp_t cr;
    static const uint8_t open_ack[] = { 0x0a, 0x00 };
    /* Measured Pro residual VCSEC VehicleStatus from
     * passport-pro-bblog-20261203-2137.bin (four identical 20-byte frames).
     * chargePort=OPEN, AWAKE, PRESENT; no vehicleLockState; no ChargeState. */
    static const uint8_t pro_20[] = {
        0x0a, 0x12, 0x0a, 0x02, 0x38, 0x01, 0x18, 0x01,
        0x20, 0x02, 0x38, 0x01, 0x42, 0x06, 0x08, 0x02, 0x10, 0x01, 0x18, 0x01
    };
    uint8_t expected[64];
    size_t expected_len;
    pk_page_t page_before;

    /* A. Cable unknown still blocks CLOSE; no CLOSE frame is sent. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    grant_parked_for_keys(&app);
    app.caps.port_open = PK_CAP_YES;
    app.caps.cable_connected = PK_CAP_UNKNOWN;
    g_cap_writes = 0;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_CABLE,
           "close-gap: unknown cable still blocks CLOSE");
    intent = pk_app_make_intent(&app, PK_ACTION_CHARGE_PORT_CLOSE);
    expect(!pk_app_commit(&app, &intent, app.now) && app.message == PK_MSG_CABLE,
           "close-gap: unknown-cable commit is refused");
    pk_app_tick(&app, app.now + 10u);
    expect(g_cap_frame.action != PK_ACTION_CHARGE_PORT_CLOSE,
           "close-gap: unknown cable never sends CHARGE_PORT_CLOSE");

    /* B. Explicitly plugged cable still blocks CLOSE; no CLOSE frame is sent. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    grant_parked_for_keys(&app);
    app.caps.port_open = PK_CAP_YES;
    app.caps.cable_connected = PK_CAP_YES;
    g_cap_writes = 0;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_CABLE,
           "close-gap: plugged cable still blocks CLOSE");
    intent = pk_app_make_intent(&app, PK_ACTION_CHARGE_PORT_CLOSE);
    expect(!pk_app_commit(&app, &intent, app.now) && app.message == PK_MSG_CABLE &&
               g_cap_writes == 0,
           "close-gap: plugged cable sends no frame (including no CLOSE)");

    /* Item 17: unconfirmed or asleep VCSEC must not apply chargePort. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.caps.port_open = PK_CAP_UNKNOWN;
    pk_app_apply_vcsec_charge_port(&app, PK_CLOSURE_OPEN);
    expect(app.caps.port_open == PK_CAP_UNKNOWN &&
               app.caps.cable_connected == PK_CAP_UNKNOWN,
           "close-gap: unconfirmed VCSEC does not apply chargePort");
    pk_app_vcsec_status(&app, true, PK_LOCK_READ_LOCKED);
    app.caps.port_open = PK_CAP_UNKNOWN;
    pk_app_apply_vcsec_charge_port(&app, PK_CLOSURE_OPEN);
    expect(app.vcsec_asleep && app.caps.port_open == PK_CAP_UNKNOWN,
           "close-gap: asleep VCSEC does not apply chargePort");

    /* C. Successful OPEN + this session's real follow-up observations. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    grant_parked_for_keys(&app);
    app.caps.cable_connected = PK_CAP_UNKNOWN;
    app.caps.port_open = PK_CAP_UNKNOWN;
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_PORT;
    pk_app_begin_editor(&app, PK_SETTING_PORT);
    app.draft.bool_enabled = PK_CAP_YES;
    focus_editor_save(&app);
    g_cap_writes = 0;
    app.grant.received = 2000u;
    app.grant.until = 35000u;
    short_dot_at(&app, 2000u);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_CHARGE_PORT_OPEN &&
               app.has_pending && app.pending.kind == PK_PENDING_COMMAND,
           "close-gap: short DOT OPEN is sent");

    memset(&cr, 0, sizeof(cr));
    expect(pk_proto_parse_carserver_response(open_ack, sizeof(open_ack), &cr) &&
               !cr.has_vehicle_data && !cr.has_charge_state &&
               !cr.cable_connected_present && !cr.charge_port_door_open_present,
           "close-gap: measured OPEN ack 0a00 has no ChargeState");
    page_before = app.page;
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "close-gap: OPEN accepted");
    expect(app.caps.port_open == PK_CAP_UNKNOWN &&
               app.caps.cable_connected == PK_CAP_UNKNOWN,
           "close-gap: OPEN accept does not optimistic-write port or cable caps");
    expect(app.page == page_before && !app.edit_open && app.page == PK_PAGE_SETTINGS,
           "close-gap: OPEN exits editor and silent probe stays on settings page");
    pk_app_tick(&app, app.now + 10u);
    expected_len = pk_proto_encode_carserver_get_data(PK_CARSERVER_DATA_CHARGE,
                                                      expected, sizeof(expected));
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_STATUS_READ &&
               expected_len == g_cap_frame.payload_len &&
               memcmp(g_cap_frame.payload, expected, expected_len) == 0,
           "close-gap: after OPEN, silent ChargeState-only probe is sent");

    memset(&vr, 0, sizeof(vr));
    expect(pk_proto_parse_vcsec_response(pro_20, sizeof(pro_20), &vr) &&
               vr.has_vehicle_status && vr.has_closure_statuses &&
               vr.charge_port == PK_CLOSURE_OPEN && vr.sleep_status == 1,
           "close-gap: measured 20-byte VCSEC has chargePort OPEN and AWAKE");
    pk_app_vcsec_status(&app, vr.sleep_status == 2, vr.lock_state);
    pk_app_apply_vcsec_charge_port(&app, vr.charge_port);
    expect(app.caps.port_open == PK_CAP_YES &&
               app.caps.cable_connected == PK_CAP_UNKNOWN,
           "close-gap: 20-byte updates port_open, does not invent cable unplugged");
    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.received = app.now;
    app.grant.until = app.now + 30000u;
    expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_CABLE,
           "close-gap: after real VCSEC only, CLOSE stays blocked on unknown cable");

    /*
     * Synthetic official ChargeState payloads below are NOT black-box frames
     * (the captured session never requested getChargeState). Field numbers
     * follow official vehicle.proto: charging_state = 1 (Disconnected = 2),
     * conn_charge_cable = 28 (SNA = 1, IEC = 2, SAE = 3, GB_AC = 4, GB_DC = 5),
     * charge_port_door_open = 127.
     */
    {
        uint8_t buf[128];
        size_t n = 0;

        expect(encode_official_charge_state(buf, sizeof(buf), &n, true,
                                            CarServer_ChargeState_CableType_SNA_tag,
                                            false, 0, true),
               "close-gap: encode official ChargeState (SNA, door open, no Disconnected)");
        memset(&cr, 0, sizeof(cr));
        expect(pk_proto_parse_carserver_response(buf, n, &cr) &&
                   cr.has_charge_state && !cr.cable_connected_present &&
                   cr.charge_port_door_open_present && cr.charge_port_door_open,
               "close-gap: explicit SNA does not mark cable unplugged");
        pk_app_apply_charge_state(&app, cr.cable_connected_present, cr.cable_connected,
                                  cr.charge_port_door_open_present, cr.charge_port_door_open);
    }
    expect(app.caps.port_open == PK_CAP_YES && app.caps.cable_connected == PK_CAP_UNKNOWN,
           "close-gap: SNA + open door leaves cable unknown, not unplugged");
    if (app.has_pending && app.pending.kind == PK_PENDING_STATUS) {
        (void)pk_app_status_advance(&app);
    }
    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.received = app.now;
    app.grant.until = app.now + 30000u;
    expect(!app.has_pending && pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
               app.message == PK_MSG_CABLE,
           "close-gap: SNA without Disconnected still blocks CLOSE");
    g_cap_writes = 0;
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_PORT;
    app.edit_open = true;
    app.edit_key = PK_SETTING_PORT;
    app.draft.bool_enabled = PK_CAP_NO;
    focus_editor_save(&app);
    {
        pk_ms_t tap_t = app.now + 100u;
        app.has_grant = true;
        app.grant.proof = true;
        app.grant.parked = true;
        app.grant.scope = pk_app_scope(&app);
        app.grant.received = tap_t;
        app.grant.until = tap_t + 30000u;
        short_dot_at(&app, tap_t);
    }
    expect(g_cap_writes == 0 && g_cap_frame.action != PK_ACTION_CHARGE_PORT_CLOSE,
           "close-gap: SNA + open door short DOT does not send CLOSE");
    /* CLOSE refused only because cable is still unknown may arm a silent probe. */
    if (app.has_pending && app.pending.kind == PK_PENDING_STATUS) {
        (void)pk_app_status_advance(&app);
    }

    {
        static const pb_size_t plugged_tags[] = {
            CarServer_ChargeState_CableType_IEC_tag,
            CarServer_ChargeState_CableType_SAE_tag,
            CarServer_ChargeState_CableType_GB_AC_tag,
            CarServer_ChargeState_CableType_GB_DC_tag,
        };
        unsigned i;

        for (i = 0; i < (unsigned)(sizeof(plugged_tags) / sizeof(plugged_tags[0])); i++) {
            uint8_t buf[128];
            size_t n = 0;

            app.caps.cable_connected = PK_CAP_UNKNOWN;
            expect(encode_official_charge_state(buf, sizeof(buf), &n, true, plugged_tags[i],
                                                false, 0, true),
                   "close-gap: encode official ChargeState (IEC/SAE/GB, door open)");
            memset(&cr, 0, sizeof(cr));
            expect(pk_proto_parse_carserver_response(buf, n, &cr) &&
                       cr.has_charge_state && cr.cable_connected_present && cr.cable_connected &&
                       cr.charge_port_door_open_present && cr.charge_port_door_open,
                   "close-gap: IEC/SAE/GB CableType is plugged, not unplugged");
            pk_app_apply_charge_state(&app, cr.cable_connected_present, cr.cable_connected,
                                      cr.charge_port_door_open_present, cr.charge_port_door_open);
            expect(app.caps.port_open == PK_CAP_YES && app.caps.cable_connected == PK_CAP_YES,
                   "close-gap: official CableType IEC/SAE/GB sets cable plugged");
            expect(pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) != NULL &&
                       app.message == PK_MSG_CABLE,
                   "close-gap: official plugged CableType blocks CLOSE");
        }
    }
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_CHARGE_PORT_CLOSE);
    expect(!pk_app_commit(&app, &intent, app.now) && app.message == PK_MSG_CABLE &&
               g_cap_writes == 0,
           "close-gap: official plugged CableType sends no CLOSE");

    {
        uint8_t buf[128];
        size_t n = 0;

        app.caps.cable_connected = PK_CAP_UNKNOWN;
        /* Official ChargingState.Disconnected = 2 at field 1; not a black-box frame. */
        expect(encode_official_charge_state(buf, sizeof(buf), &n, false, 0, true,
                                            CarServer_ChargeState_ChargingState_Disconnected_tag,
                                            true),
               "close-gap: encode official ChargeState (Disconnected, door open)");
        memset(&cr, 0, sizeof(cr));
        expect(pk_proto_parse_carserver_response(buf, n, &cr) &&
                   cr.has_charge_state && cr.charging_state ==
                       (int)CarServer_ChargeState_ChargingState_Disconnected_tag &&
                   cr.cable_connected_present && !cr.cable_connected &&
                   cr.charge_port_door_open_present && cr.charge_port_door_open,
               "close-gap: parsed official Disconnected is port open and cable unplugged");
        pk_app_apply_charge_state(&app, cr.cable_connected_present, cr.cable_connected,
                                  cr.charge_port_door_open_present, cr.charge_port_door_open);
    }
    expect(app.caps.port_open == PK_CAP_YES && app.caps.cable_connected == PK_CAP_NO,
           "close-gap: official ChargingState.Disconnected sets cable unplugged");
    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.received = app.now;
    app.grant.until = app.now + 30000u;
    expect(!app.has_pending && pk_app_guard(&app, PK_ACTION_CHARGE_PORT_CLOSE, NULL) == NULL,
           "close-gap: CLOSE is allowed once port is open and official Disconnected is observed");

    g_cap_writes = 0;
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_PORT;
    app.edit_open = true;
    app.edit_key = PK_SETTING_PORT;
    app.draft.bool_enabled = PK_CAP_NO;
    focus_editor_save(&app);
    {
        pk_ms_t tap_t = app.now + 100u;
        app.has_grant = true;
        app.grant.proof = true;
        app.grant.parked = true;
        app.grant.scope = pk_app_scope(&app);
        app.grant.received = tap_t;
        app.grant.until = tap_t + 30000u;
        short_dot_at(&app, tap_t);
    }
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_CHARGE_PORT_CLOSE,
           "close-gap: after official Disconnected, short DOT CLOSE sends chargePortDoorClose");

    /* Silent-probe status_silent must clear on timeout and on a later full
     * status page, or subsequent status fields would be dropped. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    expect(pk_app_request_charge_state_probe(&app) && app.status_silent &&
               app.has_pending && app.pending.kind == PK_PENDING_STATUS,
           "close-gap: silent probe arms status_silent");
    pk_app_tick(&app, app.pending.deadline);
    expect(!app.status_silent && !app.has_pending,
           "close-gap: probe timeout clears status_silent");
    pk_app_open_status(&app, PK_ORIGIN_LIST);
    expect(app.page == PK_PAGE_STATUS && !app.status_silent &&
               app.has_pending && app.pending.kind == PK_PENDING_STATUS,
           "close-gap: later full status page is not silent");
    {
        pk_scope_t scope = app.pending.scope;
        pk_status_input_t in = {
            .request_id = app.pending.id,
            .scope = &scope,
            .name = "charge_state",
            .value = 2,
            .present = true,
            .sample_present = false,
            .sampled = 0,
            .unit_verified = false,
            .clock_verified = false,
        };
        expect(pk_app_status_field(&app, &in) && app.field_count == 1,
               "close-gap: later full status page still accepts fields");
    }
}

static void test_pro_sentry_c07_and_d09(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    int i;

    /* 1. Real navigation: MAIN -> 500ms hold DOT -> CARS -> UP -> SETTINGS -> DOWN x4 -> SENTRY -> short DOT
     * opens in-page edit mode with unselected draft (PK_CAP_UNKNOWN), 0 writes, no wake.
     * Note: caps.sentry_known is left false (unread) and caps.action[SET_SENTRY] is default UNKNOWN. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.vcsec_status_valid = true;
    app.vcsec_asleep = false;
    app.has_grant = false; /* motion unknown: D09 allows sentry without Park */
    g_cap_writes = 0;

    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS);
    (void)pk_app_button_edge(&app, 1650u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && g_cap_writes == 0,
           "sentry-c07: 500ms hold on MAIN opens CARS with 0 writes (NoWake)");
    (void)pk_app_button_edge(&app, 1700u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1750u, PK_KEY_UP, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 1800u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1850u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 1850u + PK_DOUBLE_MS + 10u);
    expect(app.page == PK_PAGE_SETTINGS && app.focus == PK_SETTING_BRIGHTNESS && g_cap_writes == 0,
           "sentry-c07: selecting SETTINGS from CARS opens SETTINGS with 0 writes (NoWake)");

    for (i = 0; i < 4; i++) {
        pk_ms_t t = 2200u + (pk_ms_t)(i * 70u);
        (void)pk_app_button_edge(&app, t, PK_KEY_DOWN, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, t + 30u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    }
    expect(app.focus == PK_SETTING_SENTRY && g_cap_writes == 0,
           "sentry-c07: DOWN x4 reaches PK_SETTING_SENTRY with 0 writes (NoWake)");

    (void)pk_app_button_edge(&app, 2500u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2580u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 2580u + PK_DOUBLE_MS + 10u);
    expect(app.edit_open && app.edit_key == PK_SETTING_SENTRY &&
               app.draft.bool_enabled == PK_CAP_UNKNOWN && g_cap_writes == 0 && !app.has_pending,
           "sentry-c07: short DOT opens unselected edit mode (0 writes, no wake)");

    /* Attempt to save without selecting enabled true/false -> refused with PK_MSG_EDITOR_INCOMPLETE (not capability/range), 0 writes. */
    short_dot_at(&app, 3000u);
    expect(app.edit_open && app.editor_index == 0 && g_cap_writes == 0 &&
               app.message == PK_MSG_EDITOR_INCOMPLETE &&
               app.message != PK_MSG_EDITOR_RANGE && !app.has_pending,
           "sentry-c07: unselected short DOT on field refused with incomplete-selection copy (never capability/range)");

    /* Long hold on the unselected field must not send either. */
    (void)pk_app_button_edge(&app, 4000u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 4000u + 1200u);
    (void)pk_app_button_edge(&app, 5250u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.edit_open && app.editor_index == 0 && g_cap_writes == 0 && !app.has_pending,
           "sentry-c07: unselected long hold on field does not send");

    /* UP from unselected field reaches Cancel (index 2); long DOT cancels edit mode and discards draft with 0 writes. */
    (void)pk_app_button_edge(&app, 5320u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 5350u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(app.edit_open && app.editor_index == 2 && !app.editing,
           "sentry-c07: UP reaches cancel row");
    (void)pk_app_button_edge(&app, 5400u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 5400u + 1200u);
    (void)pk_app_button_edge(&app, 6650u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(!app.edit_open && app.focus == PK_SETTING_SENTRY && g_cap_writes == 0,
           "sentry-c07: long DOT on cancel exits edit mode and returns to SENTRY row");

    /* Re-open edit mode -> select ON (enabled=true) -> short DOT on the field
     * sends single SetSentryMode(true) in motion-unknown state without requiring
     * Park, and exits the editor. */
    (void)pk_app_button_edge(&app, 6800u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 6880u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 6880u + PK_DOUBLE_MS + 10u);
    (void)pk_app_button_edge(&app, 7300u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 7350u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.draft.bool_enabled == PK_CAP_YES, "sentry-c07: arrow selects explicit ON");
    short_dot_at(&app, 7500u);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_SET_SENTRY &&
               app.pending.bool_enabled == PK_CAP_YES &&
               !app.edit_open && !app.editing && app.page == PK_PAGE_SETTINGS,
           "sentry-c07: short DOT on field sends single SetSentryMode(true) without Park and exits editor");
    (void)pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true);
    expect(app.status_silent && app.has_pending &&
               app.pending.kind == PK_PENDING_STATUS &&
               app.pending.action == PK_ACTION_STATUS_READ &&
               g_cap_frame.action == PK_ACTION_SET_SENTRY,
           "sentry-c07: ON accept arms silent ClosuresState follow-up, not a SET_SENTRY retry");
    pk_app_tick(&app, app.pending.deadline);
    expect(!app.status_silent && !app.has_pending && app.page == PK_PAGE_SETTINGS &&
               !app.edit_open,
           "sentry-c07: closures follow-up timeout does not reissue SET_SENTRY");

    /* Reopen edit mode -> DOWN x2 selects OFF (enabled=false) -> DOWN moves to Save ->
     * short DOT on Save sends single SetSentryMode(false); timeout stays unconfirmed. */
    g_cap_writes = 0;
    {
        pk_ms_t reopen_t = app.now + 100u;
        short_dot_at(&app, reopen_t);
        expect(app.edit_open && app.edit_key == PK_SETTING_SENTRY &&
                   app.draft.bool_enabled == PK_CAP_UNKNOWN,
               "sentry-c07: reopen sentry editor");
        (void)pk_app_button_edge(&app, reopen_t + 400u, PK_KEY_DOWN, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, reopen_t + 430u, PK_KEY_DOWN, PK_EDGE_RELEASE);
        (void)pk_app_button_edge(&app, reopen_t + 480u, PK_KEY_DOWN, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, reopen_t + 510u, PK_KEY_DOWN, PK_EDGE_RELEASE);
        (void)pk_app_button_edge(&app, reopen_t + 560u, PK_KEY_DOWN, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, reopen_t + 590u, PK_KEY_DOWN, PK_EDGE_RELEASE);
        expect(app.draft.bool_enabled == PK_CAP_NO && app.editor_index == 1 && !app.editing,
               "sentry-c07: DOWN reaches Save with explicit OFF selected");
        short_dot_at(&app, reopen_t + 650u);
    }
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_SET_SENTRY &&
               app.pending.bool_enabled == PK_CAP_NO && !app.edit_open,
           "sentry-c07: short DOT on Save sends single SetSentryMode(false) and exits editor");
    pk_app_tick(&app, app.pending.deadline + 10u);
    expect(!app.has_pending && g_cap_writes == 1 && app.message == PK_MSG_CMD_TIMEOUT,
           "sentry-c07: timeout stays unconfirmed with 0 auto-retries");

    /* 2. D09: known motion blocks sentry; observed capability insufficient blocks Save. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.moving = true;
    app.motion = PK_MOTION_TENDENCY;
    app.motion_until = app.now + 30000u;
    pk_app_begin_editor(&app, PK_SETTING_SENTRY);
    app.draft.bool_enabled = PK_CAP_YES;
    g_cap_writes = 0;
    expect(!pk_app_save_editor(&app) && app.message == PK_MSG_MOVING && g_cap_writes == 0,
           "sentry-d09: known motion blocks SetSentryMode");

    app.moving = false;
    app.motion = PK_MOTION_UNKNOWN;
    app.caps.action[PK_ACTION_SET_SENTRY] = PK_CAP_NO;
    expect(!pk_app_save_editor(&app) && app.message == PK_MSG_CAPABILITY && g_cap_writes == 0,
           "sentry-c07: observed capability insufficient blocks Save");

    /* 3. D08: known asleep + motion unknown (no Park required) -> confirmed Save issues 1 wake
     * -> settle replays single SetSentryMode(true) without a 2nd wake. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.vcsec_status_valid = true;
    app.vcsec_asleep = true;
    app.has_grant = false;
    pk_app_begin_editor(&app, PK_SETTING_SENTRY);
    app.draft.bool_enabled = PK_CAP_YES;
    g_cap_writes = 0;
    expect(pk_app_save_editor(&app) && g_cap_writes == 1 &&
               g_cap_frame.action == PK_ACTION_VCSEC_WAKE_ONCE &&
               app.has_pending && app.pending.kind == PK_PENDING_WAKE_THEN && app.has_deferred,
           "sentry-d08: confirmed Save while asleep starts 1 approved VCSEC wake");
    app.pending.qphase = 1;
    app.pending.deadline = app.now;
    pk_app_tick(&app, app.now + 1u);
    expect(g_cap_writes == 2 && g_cap_frame.action == PK_ACTION_SET_SENTRY &&
               app.has_pending && app.pending.kind == PK_PENDING_COMMAND && app.wake_spent,
           "sentry-d08: settle submits single SetSentryMode(true) without a 2nd wake");
}

static void test_pro_low_severity_ui_and_horn_guards(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* 1. No-vehicle MAIN: short click enters PK_PAGE_CARS immediately on release, 0 writes. */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    app.awake = true;
    app.now = 1000u;
    g_cap_writes = 0;
    expect(app.vehicle == PK_VEHICLE_NONE && app.page == PK_PAGE_MAIN,
           "low-sev-1: starts on MAIN with no vehicle");
    (void)pk_app_button_edge(&app, 1000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1060u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && !app.keys.deadline_valid && g_cap_writes == 0,
           "low-sev-1: no-vehicle MAIN short click opens CARS immediately with 0 writes");

    /* 2. Unconnected MAIN: DOT short click initiates reconnect immediately on release,
     *    0 writes, no queued action. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_set_connected(&app, false);
    app.page = PK_PAGE_MAIN;
    app.reconnect.active = false;
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 2100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2160u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_OFFLINE && app.reconnect.active && !app.keys.deadline_valid &&
               g_cap_writes == 0 && !app.has_deferred && !app.has_pending,
           "low-sev-1: unconnected MAIN DOT click starts reconnect immediately with 0 writes and no queue");

    /* 3. Unknown motion + not parked + locked: primary is UNLOCK, DOT submits UNLOCK
     *    immediately on release, no park proof granted, frunk/trunk blocked. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_motion_unknown(&app);
    app.has_grant = false;
    app.vcsec_status_valid = true;
    app.vcsec_lock_state = PK_LOCK_READ_LOCKED;
    expect(!pk_app_known_motion(&app) && !pk_app_parked(&app) &&
               pk_app_primary(&app) == PK_ACTION_UNLOCK,
           "low-sev-2: unknown motion + locked => primary is PK_ACTION_UNLOCK without park");
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 3100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3160u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_UNLOCK &&
               !app.keys.deadline_valid && !pk_app_parked(&app) && !app.has_grant,
           "low-sev-2: DOT click sends UNLOCK immediately on release without granting park");
    app.has_pending = false;
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 4000u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 4000u + 1500u, PK_KEY_UP, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 6000u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 6000u + 1500u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(g_cap_writes == 0,
           "low-sev-2: frunk/trunk remain blocked when motion is unknown");

    /* 4. Known motion: 500ms hold opens read-only STATUS (never CARS/SETTINGS);
     *    UP on STATUS stays on STATUS; double-● returns MAIN. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.moving = true;
    app.motion = PK_MOTION_TENDENCY;
    app.motion_until = app.now + 30000u;
    app.has_grant = false;
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS + 10u);
    (void)pk_app_button_edge(&app, 1100u + PK_MAIN_HOLD_MS + 20u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_STATUS && app.origin == PK_ORIGIN_DRIVING &&
               app.has_pending && app.pending.kind == PK_PENDING_STATUS,
           "low-sev-3: known-motion 500ms hold opens read-only STATUS");
    (void)pk_app_button_edge(&app, 1800u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1840u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_STATUS,
           "low-sev-3: known-motion UP on STATUS stays on STATUS");
    (void)pk_app_button_edge(&app, 2000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2060u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 2120u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2180u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN,
           "low-sev-3: double click on STATUS returns to MAIN");

    /* 5. Horn arming cleared on invalidate, disconnect, sleep; aborted 1000ms hold disarms
     *    and never re-arms after double-click window; genuine short click arms; 1.2s hold sends once. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_HORN;
    app.horn_confirm_armed = true;
    pk_app_invalidate(&app, PK_MSG_SWITCHED);
    expect(!app.horn_confirm_armed, "low-sev-4: pk_app_invalidate clears horn_confirm_armed");

    app.horn_confirm_armed = true;
    pk_app_set_connected(&app, false);
    expect(!app.horn_confirm_armed, "low-sev-4: disconnect clears horn_confirm_armed");

    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_HORN;
    app.horn_confirm_armed = true;
    pk_app_sleep(&app);
    expect(!app.horn_confirm_armed, "low-sev-4: pk_app_sleep clears horn_confirm_armed");

    /* Aborted 1000ms hold while armed must disarm and NOT re-arm after PK_DOUBLE_MS. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_HORN;
    app.horn_confirm_armed = true;
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2100u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 2100u + PK_DOUBLE_MS + 20u);
    expect(g_cap_writes == 0 && !app.horn_confirm_armed,
           "low-sev-4: 1000ms aborted hold disarms and does not re-arm after double-click window");

    /* Genuine short click still arms; subsequent 1.2s hold sends PK_ACTION_HONK once. */
    (void)pk_app_button_edge(&app, 3000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3080u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 3080u + PK_DOUBLE_MS + 20u);
    expect(g_cap_writes == 0 && app.horn_confirm_armed,
           "low-sev-4: genuine short click arms horn confirmation");
    (void)pk_app_button_edge(&app, 4000u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 4000u + 1200u + 10u);
    (void)pk_app_button_edge(&app, 4000u + 1200u + 30u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_HONK && !app.horn_confirm_armed,
           "low-sev-4: armed 1.2s hold sends PK_ACTION_HONK once and disarms");
}

static bool false_has_session_cb(void *ctx, int slot, pk_domain_t domain)
{
    (void)ctx;
    (void)slot;
    (void)domain;
    return false;
}

static bool true_ondemand_cb(void *ctx, int slot, pk_domain_t domain)
{
    (void)ctx;
    (void)slot;
    return (domain == PK_DOMAIN_INFOTAINMENT);
}

static void test_pro_connect_ready_gating(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* 1. Pre-session (!connected) on MAIN: ●, ▲, ▼ visibly reject without busy or waiting;
     *    releasing ● immediately enters OFFLINE reconnect without a 300 ms wait. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_set_connected(&app, false);
    app.page = PK_PAGE_MAIN;
    g_cap_writes = 0;

    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    expect(!app.connected && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-1: MAIN ● while !connected visibly rejects without busy");
    (void)pk_app_button_edge(&app, 1160u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN && app.reconnect.active &&
               app.message == PK_MSG_RECONNECT_RUNNING && !app.keys.deadline_valid,
           "pro-gating-1: MAIN ● release while !connected triggers reconnect handling immediately");

    expect(!pk_side_press(&app, PK_KEY_UP, 1200u) && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-1: MAIN ▲ while !connected visibly rejects without hold gauge or busy");
    pk_side_release(&app, PK_KEY_UP, 1250u);

    expect(!pk_side_press(&app, PK_KEY_DOWN, 1300u) && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-1: MAIN ▼ while !connected visibly rejects without hold gauge or busy");
    pk_side_release(&app, PK_KEY_DOWN, 1350u);

    /* 2. Pre-session (!connected) on SETTINGS: SENTRY, PORT, FLASH visibly reject without
     * opening editor or occupying busy. */
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_SENTRY;
    short_dot_at(&app, 1500u);
    expect(!app.edit_open && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-2: short ● on SENTRY while !connected visibly rejects without opening editor");

    app.focus = PK_SETTING_PORT;
    short_dot_at(&app, 2000u);
    expect(!app.edit_open && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-2: short ● on PORT while !connected visibly rejects without opening editor");

    (void)pk_app_button_edge(&app, 2500u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 2500u + PK_MAIN_HOLD_MS + 10u);
    (void)pk_app_button_edge(&app, 2500u + PK_MAIN_HOLD_MS + 40u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(!app.edit_open && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-2: long ● on PORT while !connected visibly rejects without opening editor");

    app.focus = PK_SETTING_FLASH;
    short_dot_at(&app, 3500u);
    expect(!app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-2: short ● on FLASH while !connected visibly rejects without busy");

    /* 3. Disconnect while already inside SENTRY/PORT editor: field/save commit rejects
     * visibly with PK_MSG_RECONNECT_FIRST even when draft target is PK_CAP_UNKNOWN. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    pk_app_begin_editor(&app, PK_SETTING_PORT);
    pk_app_set_connected(&app, false);
    g_cap_writes = 0;
    expect(!pk_app_commit_port_editor(&app) && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-3: PORT editor commit after disconnect visibly rejects with RECONNECT_FIRST");

    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    pk_app_begin_editor(&app, PK_SETTING_SENTRY);
    pk_app_set_connected(&app, false);
    g_cap_writes = 0;
    expect(!pk_app_save_editor(&app) && !app.busy && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST && g_cap_writes == 0,
           "pro-gating-3: SENTRY editor save after disconnect visibly rejects with RECONNECT_FIRST");

    /* 4. Adapter !sess->valid never reports PK_OK or PK_TX_DELIVERED; on-demand
     * Infotainment returns PK_ERR_WAIT_SESSION with PK_TX_NOT_SENT. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    ad.radio.has_session = false_has_session_cb;
    ad.radio.can_handshake_on_demand = NULL;
    g_cap_writes = 0;
    {
        pk_err_t rc = pk_ble_send_once(&app, PK_DOMAIN_VCSEC, PK_ACTION_LOCK, app.now + 3000u);
        expect(rc == PK_ERR_NOT_WIRED && ad.last_tx_outcome == PK_TX_NOT_SENT && g_cap_writes == 0,
               "pro-gating-4: missing VCSEC session fails closed with NOT_WIRED / NOT_SENT");
    }
    ad.radio.can_handshake_on_demand = true_ondemand_cb;
    {
        pk_err_t rc = pk_ble_send_once(&app, PK_DOMAIN_INFOTAINMENT, PK_ACTION_FLASH, app.now + 3000u);
        expect(rc == PK_ERR_WAIT_SESSION && ad.last_tx_outcome == PK_TX_NOT_SENT,
               "pro-gating-4: on-demand Infotainment without session returns WAIT_SESSION / NOT_SENT");
    }
}


/* Constructed from official teslamotors/vehicle-command proto field numbers:
 *   car_server.proto Response.actionStatus = 1, vehicleData = 2
 *   vehicle.proto VehicleData.closures_state = 9
 *   vehicle.proto ClosuresState.sentry_mode_state = 19
 *   ClosuresState.SentryModeState Off=1 Idle=2 Armed=3 Aware=4 Panic=5 Quiet=6
 * These bytes are not residual frames from passport-pro-bblog-20261203-2137.bin.
 */
static bool encode_official_closures_sentry(uint8_t *buf, size_t cap, size_t *written,
                                            bool include_sentry, pb_size_t sentry_tag)
{
    CarServer_Response enc = CarServer_Response_init_zero;
    pb_ostream_t os;

    if (!buf || !written || cap == 0) {
        return false;
    }
    enc.which_response_msg = CarServer_Response_vehicleData_tag;
    enc.response_msg.vehicleData.has_closures_state = true;
    if (include_sentry) {
        enc.response_msg.vehicleData.closures_state.has_sentry_mode_state = true;
        enc.response_msg.vehicleData.closures_state.sentry_mode_state.which_type = sentry_tag;
    }
    os = pb_ostream_from_buffer(buf, cap);
    if (!pb_encode(&os, CarServer_Response_fields, &enc) || os.bytes_written == 0) {
        return false;
    }
    *written = os.bytes_written;
    return true;
}

static void test_sentry_confirms_from_official_authenticated_state(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    pk_proto_carserver_resp_t cr;
    uint8_t buf[128];
    size_t n = 0;
    uint8_t expected[64];
    size_t expected_len;
    int writes_after_ack;
    /* Official ActionStatus only: field 1, empty (OPERATIONSTATUS_OK). */
    static const uint8_t short_ack[] = { 0x0a, 0x00 };

    /* 1. Short confirmation without official sentry_mode_state must not write
     * On/Off or present a confirmed switch. A silent ClosuresState follow-up
     * may be armed; it is not a SET_SENTRY reissue. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    app.page = PK_PAGE_SETTINGS;
    app.caps.sentry_known = false;
    app.caps.sentry_armed = false;
    expect(!pk_app_activate_setting(&app, PK_SETTING_SENTRY) && app.edit_open,
           "sentry-confirm: unknown state opens editor without sending");
    app.draft.bool_enabled = PK_CAP_YES;
    g_cap_writes = 0;
    expect(pk_app_save_editor(&app), "sentry-confirm: explicit ON is sent");
    expect(app.has_pending && app.pending.kind == PK_PENDING_COMMAND &&
               app.pending.action == PK_ACTION_SET_SENTRY && g_cap_writes == 1 &&
               g_cap_frame.action == PK_ACTION_SET_SENTRY,
           "sentry-confirm: one SET_SENTRY command is on the wire");
    memset(&cr, 0, sizeof(cr));
    expect(pk_proto_parse_carserver_response(short_ack, sizeof(short_ack), &cr) &&
               cr.has_action_status && cr.result == 0 && !cr.has_vehicle_data &&
               !cr.has_closures_state && !cr.sentry_present,
           "sentry-confirm: official short ActionStatus has no field 19");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "sentry-confirm: short ACK is accepted");
    expect(!app.caps.sentry_known && !app.caps.sentry_armed &&
               app.message == PK_MSG_CMD_ACCEPTED && !app.busy,
           "sentry-confirm: short ACK does not invent On/Off or confirmed switch");
    expect(app.has_pending && app.pending.kind == PK_PENDING_STATUS &&
               app.pending.action == PK_ACTION_STATUS_READ && app.status_silent &&
               app.status_step == (uint8_t)PK_STATUS_SECTION_CLOSURES,
           "sentry-confirm: accepted command arms silent ClosuresState probe");
    writes_after_ack = g_cap_writes;
    pk_app_tick(&app, app.now + 10u);
    expected_len = pk_proto_encode_carserver_get_data(PK_CARSERVER_DATA_CLOSURES,
                                                      expected, sizeof(expected));
    expect(g_cap_writes == writes_after_ack + 1 &&
               g_cap_frame.action == PK_ACTION_STATUS_READ &&
               expected_len == g_cap_frame.payload_len &&
               memcmp(g_cap_frame.payload, expected, expected_len) == 0,
           "sentry-confirm: follow-up is ClosuresState-only, not SET_SENTRY");

    /* Previously known Off must also stay Off across a short ACK. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    app.page = PK_PAGE_SETTINGS;
    app.caps.sentry_known = true;
    app.caps.sentry_armed = false;
    (void)pk_app_activate_setting(&app, PK_SETTING_SENTRY);
    app.draft.bool_enabled = PK_CAP_YES;
    expect(pk_app_save_editor(&app), "sentry-confirm: known-off ON is sent");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "sentry-confirm: known-off ACK accepted");
    expect(app.caps.sentry_known && !app.caps.sentry_armed,
           "sentry-confirm: short ACK does not optimistic-write known Off to On");

    /* 2. Authenticated official On/Off (and Idle as on) update product state. */
    n = 0;
    expect(encode_official_closures_sentry(buf, sizeof(buf), &n, true,
                                           CarServer_ClosuresState_SentryModeState_Armed_tag),
           "sentry-confirm: encode official Armed(3)");
    memset(&cr, 0, sizeof(cr));
    expect(pk_proto_parse_carserver_response(buf, n, &cr) &&
               cr.has_closures_state && cr.sentry_present && cr.sentry_armed,
           "sentry-confirm: parsed official Armed is present and on");
    pk_app_apply_sentry_state(&app, cr.has_closures_state, cr.sentry_present, cr.sentry_armed);
    expect(app.caps.sentry_known && app.caps.sentry_armed,
           "sentry-confirm: official Armed updates product state to on");

    n = 0;
    expect(encode_official_closures_sentry(buf, sizeof(buf), &n, true,
                                           CarServer_ClosuresState_SentryModeState_Idle_tag),
           "sentry-confirm: encode official Idle(2)");
    memset(&cr, 0, sizeof(cr));
    expect(pk_proto_parse_carserver_response(buf, n, &cr) &&
               cr.has_closures_state && cr.sentry_present && cr.sentry_armed,
           "sentry-confirm: parsed official Idle counts as on");
    pk_app_apply_sentry_state(&app, cr.has_closures_state, cr.sentry_present, cr.sentry_armed);
    expect(app.caps.sentry_known && app.caps.sentry_armed,
           "sentry-confirm: official Idle updates product state to on");

    n = 0;
    expect(encode_official_closures_sentry(buf, sizeof(buf), &n, true,
                                           CarServer_ClosuresState_SentryModeState_Off_tag),
           "sentry-confirm: encode official Off(1)");
    memset(&cr, 0, sizeof(cr));
    expect(pk_proto_parse_carserver_response(buf, n, &cr) &&
               cr.has_closures_state && cr.sentry_present && !cr.sentry_armed,
           "sentry-confirm: parsed official Off is present and off");
    pk_app_apply_sentry_state(&app, cr.has_closures_state, cr.sentry_present, cr.sentry_armed);
    expect(app.caps.sentry_known && !app.caps.sentry_armed,
           "sentry-confirm: official Off updates product state to off");

    /* 3. Official field missing or not citable stays unknown. A ChargeState-only
     * snapshot (no ClosuresState) must not clear or invent sentry caps. */
    n = 0;
    expect(encode_official_closures_sentry(buf, sizeof(buf), &n, false, 0),
           "sentry-confirm: encode ClosuresState without field 19");
    memset(&cr, 0, sizeof(cr));
    expect(pk_proto_parse_carserver_response(buf, n, &cr) &&
               cr.has_closures_state && !cr.sentry_present,
           "sentry-confirm: parsed ClosuresState has no citable sentry field");
    pk_app_apply_sentry_state(&app, cr.has_closures_state, cr.sentry_present, cr.sentry_armed);
    expect(!app.caps.sentry_known && !app.caps.sentry_armed,
           "sentry-confirm: missing official field keeps unknown, not Off or On");

    app.caps.sentry_known = true;
    app.caps.sentry_armed = true;
    pk_app_apply_sentry_state(&app, false, false, false);
    expect(app.caps.sentry_known && app.caps.sentry_armed,
           "sentry-confirm: snapshot without ClosuresState leaves last sentry caps");

    /* 4. Probe timeout does not reissue SET_SENTRY and does not invent state. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    app.page = PK_PAGE_SETTINGS;
    app.caps.sentry_known = true;
    app.caps.sentry_armed = false;
    (void)pk_app_activate_setting(&app, PK_SETTING_SENTRY);
    app.draft.bool_enabled = PK_CAP_YES;
    g_cap_writes = 0;
    expect(pk_app_save_editor(&app), "sentry-confirm: timeout path sends once");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "sentry-confirm: timeout path ACK");
    expect(app.status_silent && app.has_pending &&
               app.pending.kind == PK_PENDING_STATUS,
           "sentry-confirm: timeout path armed the closures probe");
    pk_app_tick(&app, app.now + 10u);
    writes_after_ack = g_cap_writes;
    expect(g_cap_frame.action == PK_ACTION_STATUS_READ,
           "sentry-confirm: timeout path follow-up is a status read");
    pk_app_tick(&app, app.pending.deadline);
    expect(!app.status_silent && !app.has_pending &&
               app.caps.sentry_known && !app.caps.sentry_armed &&
               g_cap_writes == writes_after_ack &&
               g_cap_frame.action != PK_ACTION_SET_SENTRY,
           "sentry-confirm: timeout does not reissue SET_SENTRY or invent state");
}


static void test_confirm_cancel_focus_and_hold_contract(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    unsigned kind;
    const pk_setting_id_t keys[2] = { PK_SETTING_PORT, PK_SETTING_SENTRY };
    const pk_action_t sent[2] = { PK_ACTION_CHARGE_PORT_OPEN, PK_ACTION_SET_SENTRY };

    for (kind = 0; kind < 2u; kind++) {
        pk_setting_id_t key = keys[kind];
        pk_action_t want = sent[kind];
        const char *label = (key == PK_SETTING_PORT) ? "port" : "sentry";
        char msg[160];

        setup_connected_main_for_keys(&app, &ad, &btn);
        app.vcsec_status_valid = true;
        app.vcsec_asleep = false;
        app.page = PK_PAGE_SETTINGS;
        app.focus = key;
        if (key == PK_SETTING_PORT) {
            app.caps.cable_connected = PK_CAP_NO;
            app.caps.port_open = PK_CAP_NO;
            grant_parked_for_keys(&app);
        } else {
            app.has_grant = false;
        }

        /* Entering the editor, including continuing to hold the entry press, must not send. */
        g_cap_writes = 0;
        (void)pk_app_button_edge(&app, 2000u, PK_KEY_DOT, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, 2080u, PK_KEY_DOT, PK_EDGE_RELEASE);
        pk_app_tick(&app, 2080u + PK_DOUBLE_MS + 10u);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s short DOT on the row opens the editor with 0 writes", label);
        expect(app.edit_open && app.edit_key == key && g_cap_writes == 0 && !app.has_pending, msg);

        pk_app_cancel_editor(&app);
        app.focus = key;
        g_cap_writes = 0;
        (void)pk_app_button_edge(&app, 2500u, PK_KEY_DOT, PK_EDGE_PRESS);
        pk_app_tick(&app, 2500u + 2000u);
        (void)pk_app_button_edge(&app, 4550u, PK_KEY_DOT, PK_EDGE_RELEASE);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s the press that enters the editor never sends, even if held 2s",
                 label);
        expect(g_cap_writes == 0 && !app.has_pending, msg);
        if (app.edit_open) {
            pk_app_cancel_editor(&app);
        }

        pk_app_begin_editor(&app, key);
        app.draft.bool_enabled = PK_CAP_YES;

        /* Focus on the field: a long hold does not send. */
        app.editor_index = 0;
        app.editing = true;
        g_cap_writes = 0;
        (void)pk_app_button_edge(&app, 5000u, PK_KEY_DOT, PK_EDGE_PRESS);
        pk_app_tick(&app, 5000u + 1200u);
        (void)pk_app_button_edge(&app, 6250u, PK_KEY_DOT, PK_EDGE_RELEASE);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s long hold on the field does not send", label);
        expect(g_cap_writes == 0 && !app.has_pending && app.edit_open, msg);

        /* Focus on cancel: short and long both exit and never send. */
        app.editor_index = 2;
        app.editing = false;
        short_dot_at(&app, 6400u);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s short DOT on cancel exits and does not send", label);
        expect(!app.edit_open && g_cap_writes == 0 && !app.has_pending, msg);

        pk_app_begin_editor(&app, key);
        app.draft.bool_enabled = PK_CAP_YES;
        app.editor_index = 2;
        app.editing = false;
        (void)pk_app_button_edge(&app, 7000u, PK_KEY_DOT, PK_EDGE_PRESS);
        pk_app_tick(&app, 7000u + 1200u);
        (void)pk_app_button_edge(&app, 8250u, PK_KEY_DOT, PK_EDGE_RELEASE);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s long hold on cancel exits and does not send", label);
        expect(!app.edit_open && g_cap_writes == 0 && !app.has_pending, msg);

        /* Double-click ● exits the editor and never sends. */
        pk_app_begin_editor(&app, key);
        app.draft.bool_enabled = PK_CAP_YES;
        app.editor_index = 0;
        app.editing = true;
        (void)pk_app_button_edge(&app, 8300u, PK_KEY_DOT, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, 8360u, PK_KEY_DOT, PK_EDGE_RELEASE);
        (void)pk_app_button_edge(&app, 8420u, PK_KEY_DOT, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, 8480u, PK_KEY_DOT, PK_EDGE_RELEASE);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s double DOT exits and does not send", label);
        expect(!app.edit_open && g_cap_writes == 0 && !app.has_pending, msg);

        /* Failed long press on Save (>=500 ms) must not send, and must not
         * fall back to a short-press send on release. */
        pk_app_begin_editor(&app, key);
        app.draft.bool_enabled = PK_CAP_YES;
        focus_editor_save(&app);
        if (key == PK_SETTING_PORT) {
            grant_parked_for_keys(&app);
        }
        g_cap_writes = 0;
        (void)pk_app_button_edge(&app, 8600u, PK_KEY_DOT, PK_EDGE_PRESS);
        pk_app_tick(&app, 8600u + 800u);
        (void)pk_app_button_edge(&app, 9400u, PK_KEY_DOT, PK_EDGE_RELEASE);
        pk_app_tick(&app, 9400u + PK_DOUBLE_MS + 10u);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s failed 800ms hold on Save does not send", label);
        expect(g_cap_writes == 0 && !app.has_pending && app.edit_open &&
                   app.editor_index == 1, msg);

        /* Long hold on Save is not a send condition. */
        if (key == PK_SETTING_PORT) {
            grant_parked_for_keys(&app);
        }
        g_cap_writes = 0;
        (void)pk_app_button_edge(&app, 9800u, PK_KEY_DOT, PK_EDGE_PRESS);
        pk_app_tick(&app, 9800u + 1200u);
        (void)pk_app_button_edge(&app, 11050u, PK_KEY_DOT, PK_EDGE_RELEASE);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s long hold on Save does not send", label);
        expect(g_cap_writes == 0 && !app.has_pending && app.edit_open &&
                   app.editor_index == 1, msg);

        /* Short ● on Save sends exactly once. A subsequent long hold must not
         * send again (long is not a send condition; no follow-up send). */
        if (key == PK_SETTING_PORT) {
            grant_parked_for_keys(&app);
            app.grant.received = 11200u;
            app.grant.until = 40000u;
        }
        g_cap_writes = 0;
        short_dot_at(&app, 11200u);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s short DOT on Save sends exactly once and exits editor", label);
        expect(g_cap_writes == 1 && g_cap_frame.action == want &&
                   !app.edit_open && !app.editing && app.page == PK_PAGE_SETTINGS, msg);

        (void)pk_app_button_edge(&app, 11800u, PK_KEY_DOT, PK_EDGE_PRESS);
        pk_app_tick(&app, 11800u + 1200u);
        (void)pk_app_button_edge(&app, 13050u, PK_KEY_DOT, PK_EDGE_RELEASE);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s long hold after short send does not send again", label);
        expect(g_cap_writes == 1 && g_cap_frame.action == want && !app.edit_open, msg);

        /* Short ● on the field also sends once and exits editor. */
        if (app.has_pending) {
            (void)pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true);
            if (app.has_pending && app.pending.kind == PK_PENDING_STATUS) {
                (void)pk_app_status_advance(&app);
            }
        }
        pk_app_begin_editor(&app, key);
        app.draft.bool_enabled = PK_CAP_YES;
        app.editor_index = 0;
        app.editing = true;
        if (key == PK_SETTING_PORT) {
            grant_parked_for_keys(&app);
            app.grant.received = 13200u;
            app.grant.until = 45000u;
            app.caps.cable_connected = PK_CAP_NO;
            app.caps.port_open = PK_CAP_NO;
        }
        g_cap_writes = 0;
        short_dot_at(&app, 13200u);
        snprintf(msg, sizeof(msg),
                 "confirm-gest:%s short DOT on the field sends exactly once and exits editor", label);
        expect(g_cap_writes == 1 && g_cap_frame.action == want &&
                   !app.edit_open && !app.editing && app.page == PK_PAGE_SETTINGS, msg);
    }
}


static void test_vehicle_list_delete_gesture(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    int focus_after_car;
    const char *VIN_B = "5YJS0000000000000";

    /* 1. Short ▼ on a stored car moves focus down; never opens delete. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    expect(pk_app_navigate(&app, PK_PAGE_CARS) && app.page == PK_PAGE_CARS,
           "list-del-1: open CARS");
    expect(app.car_focus == app.vehicle && app.vehicle >= 0,
           "list-del-1: focus starts on the stored current car");
    (void)pk_app_button_edge(&app, 1200u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1260u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && app.car_focus != app.vehicle,
           "list-del-1: short ▼ stays on CARS and leaves the stored car");
    expect(app.page != PK_PAGE_DELETE_CONFIRM,
           "list-del-1: short ▼ does not open delete confirm");
    focus_after_car = app.car_focus;

    /* 2. Keep walking short ▼ to STATUS then SETTINGS (no ▲ detour). */
    while (app.car_focus != PK_LIST_STATUS && app.page == PK_PAGE_CARS) {
        pk_ms_t t = app.now + 200u;
        app.now = t;
        (void)pk_app_button_edge(&app, t, PK_KEY_DOWN, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, t + 50u, PK_KEY_DOWN, PK_EDGE_RELEASE);
        if (app.car_focus == focus_after_car && app.page == PK_PAGE_CARS) {
            break; /* safety: avoid infinite loop if focus stuck */
        }
        focus_after_car = app.car_focus;
    }
    expect(app.page == PK_PAGE_CARS && app.car_focus == PK_LIST_STATUS,
           "list-del-2: short ▼ reaches STATUS under the stored car");
    (void)pk_app_button_edge(&app, 2200u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2250u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && app.car_focus == PK_LIST_SETTINGS,
           "list-del-2: short ▼ reaches SETTINGS after STATUS");

    /* Short ▲ only moves up; never opens delete. */
    (void)pk_app_button_edge(&app, 2400u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2450u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && app.car_focus == PK_LIST_STATUS,
           "list-del-2: short ▲ moves up without opening delete");

    /* 3. Long ▼ on a stored car opens delete confirm; default cancel;
     *    the entering gesture does not delete the vehicle. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    expect(pk_store_add_verified(&app.store, VIN_B, PK_STORE_CRASH_NONE),
           "list-del-3: add second car");
    expect(pk_app_navigate(&app, PK_PAGE_CARS) && app.page == PK_PAGE_CARS,
           "list-del-3: reopen CARS");
    /* Focus a non-current stored car so delete is clearly local-record only. */
    {
        int other = pk_store_find_vin(&app.store, VIN_B);
        expect(other >= 0 && other != app.vehicle, "list-del-3: other slot ready");
        app.car_focus = other;
    }
    expect(pk_store_count(&app.store) == 2, "list-del-3: two cars before long ▼");
    (void)pk_app_button_edge(&app, 3000u, PK_KEY_DOWN, PK_EDGE_PRESS);
    pk_app_tick(&app, 3000u + PK_MAIN_HOLD_MS + 10u);
    expect(app.page == PK_PAGE_DELETE_CONFIRM && app.delete_focus == 0 &&
               app.delete_target == pk_store_find_vin(&app.store, VIN_B),
           "list-del-3: long ▼ opens delete confirm on cancel by default");
    (void)pk_app_button_edge(&app, 3600u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_DELETE_CONFIRM && app.delete_focus == 0 &&
               pk_store_count(&app.store) == 2,
           "list-del-3: releasing the entering ▼ does not delete or confirm");
    /* Short ● on cancel must leave without deleting. */
    (void)pk_app_button_edge(&app, 3700u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3760u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 3760u + PK_DOUBLE_MS + 10u);
    expect(pk_store_count(&app.store) == 2,
           "list-del-3: short ● on cancel does not delete");

    /* 4. Gate closed (busy): long ▼ does not open delete confirm. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    expect(pk_app_navigate(&app, PK_PAGE_CARS), "list-del-4: open CARS");
    app.car_focus = app.vehicle;
    app.busy = true;
    expect(!pk_app_management_allowed(&app, PK_MGMT_DELETE, true, NULL),
           "list-del-4: busy blocks delete management");
    (void)pk_app_button_edge(&app, 4000u, PK_KEY_DOWN, PK_EDGE_PRESS);
    pk_app_tick(&app, 4000u + PK_MAIN_HOLD_MS + 20u);
    (void)pk_app_button_edge(&app, 4600u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && pk_store_count(&app.store) == 1,
           "list-del-4: long ▼ while busy stays on CARS and does not delete");
    /* With gate closed, short ▼ still navigates (immediate path). */
    app.busy = true;
    app.car_focus = app.vehicle;
    (void)pk_app_button_edge(&app, 4800u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 4850u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && app.car_focus != app.vehicle,
           "list-del-4: short ▼ still moves focus when delete is gated");

    /* Known motion while already on CARS: long ▼ must not enter delete. */
    app.busy = false;
    app.car_focus = app.vehicle;
    app.moving = true;
    app.motion = PK_MOTION_TENDENCY;
    app.motion_until = app.now + 60000u;
    (void)pk_app_button_edge(&app, 5000u, PK_KEY_DOWN, PK_EDGE_PRESS);
    pk_app_tick(&app, 5000u + PK_MAIN_HOLD_MS + 20u);
    (void)pk_app_button_edge(&app, 5600u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS && app.page != PK_PAGE_DELETE_CONFIRM,
           "list-del-4: long ▼ during known motion does not open delete confirm");
}

static pk_id_t g_lconf_cancelled_txns[8];
static int g_lconf_cancel_count;
static int g_lconf_seq;
static int g_lconf_cancel_seq;
static int g_lconf_write_seq;

static pk_err_t lconf_capture_write(void *ctx, const pk_ble_frame_t *frame)
{
    g_lconf_write_seq = ++g_lconf_seq;
    return capture_write(ctx, frame);
}

static pk_err_t lconf_record_cancel(void *ctx, pk_id_t txn)
{
    (void)ctx;
    if (txn != 0 && g_lconf_cancel_count < 8) {
        g_lconf_cancelled_txns[g_lconf_cancel_count++] = txn;
        g_lconf_cancel_seq = ++g_lconf_seq;
    }
    return PK_OK;
}

static void test_lock_confirmation_verify_off_gate(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    pk_intent_t intent;
    pk_id_t cmd1_id;
    pk_id_t verify1_id;
    pk_id_t cmd2_id;
    pk_lock_packet_t pkt;
    pk_closure_t cls[PK_CLOSURE_COUNT];

    /* 1. Boundary 1: Command send window (PK_PENDING_COMMAND) still rejects re-press.
     *    Verification window (PK_PENDING_LOCK_VERIFY) does NOT occupy app.busy,
     *    cancels in-flight observation + invalidates old txn, re-runs safety gates,
     *    and serially sends the next command. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    ad.radio.write_once = lconf_capture_write;
    ad.radio.cancel = lconf_record_cancel;
    g_lconf_cancel_count = 0;
    g_lconf_seq = 0;
    g_lconf_cancel_seq = 0;
    g_lconf_write_seq = 0;
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);

    /* Click ● -> sends LOCK (cmd1) */
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1150u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 1150u + PK_DOUBLE_MS + 10u);
    expect(app.has_pending && app.pending.kind == PK_PENDING_COMMAND &&
           app.pending.action == PK_ACTION_LOCK && app.busy && g_cap_writes == 1,
           "lconf-1: initial LOCK enters PK_PENDING_COMMAND with busy=true");
    cmd1_id = app.pending.id;

    /* Re-press during command send window -> MUST still reject (Boundary 1) */
    (void)pk_app_button_edge(&app, 1500u, PK_KEY_DOT, PK_EDGE_PRESS);
    expect(app.message == PK_MSG_BUSY_NO_QUEUE && g_cap_writes == 1 &&
           app.pending.id == cmd1_id,
           "lconf-1: dot press inside command send window still rejects");
    (void)pk_app_button_edge(&app, 1540u, PK_KEY_DOT, PK_EDGE_RELEASE);
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(!pk_app_commit(&app, &intent, 1600u) && app.message == PK_MSG_BUSY_NO_QUEUE &&
           g_cap_writes == 1 && app.pending.id == cmd1_id,
           "lconf-1: commit inside command send window still rejects");

    /* LOCK ACCEPTED -> enters PK_PENDING_LOCK_VERIFY without holding busy */
    expect(pk_app_command_result(&app, cmd1_id, PK_CMD_RESULT_ACCEPTED, true),
           "lconf-1: LOCK ACCEPTED starts verify");
    expect(app.has_pending && app.pending.kind == PK_PENDING_LOCK_VERIFY &&
           app.lock_fsm == PK_LOCK_FSM_VERIFY && !app.busy &&
           app.vcsec_lock_state == PK_LOCK_READ_UNLOCKED && g_cap_writes == 2,
           "lconf-1: LOCK_VERIFY leaves app.busy=false without optimistic flip");
    verify1_id = app.pending.id;
    expect(verify1_id != cmd1_id, "lconf-1: verify gets fresh txn id");

    /* Click ● during PK_PENDING_LOCK_VERIFY -> cancels verify1, invalidates old txn, sends cmd2 */
    g_lconf_cancel_count = 0;
    g_lconf_cancel_seq = 0;
    g_lconf_write_seq = 0;
    (void)pk_app_button_edge(&app, 1700u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1750u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 1750u + PK_DOUBLE_MS + 10u);
    expect(g_lconf_cancel_count == 1 && g_lconf_cancelled_txns[0] == verify1_id &&
           g_lconf_cancel_seq > 0 && g_lconf_cancel_seq < g_lconf_write_seq,
           "lconf-1: re-send cancels verify1 serially before new write");
    expect(app.has_pending && app.pending.kind == PK_PENDING_COMMAND &&
           app.pending.action == PK_ACTION_LOCK && app.pending.id != verify1_id &&
           app.lock_fsm == PK_LOCK_FSM_LOCK_PENDING && app.busy && g_cap_writes == 3,
           "lconf-1: re-send starts new LOCK command with busy=true");
    cmd2_id = app.pending.id;

    /* Late lock_packet for cancelled verify1_id MUST be rejected */
    memset(cls, 0, sizeof(cls));
    memset(&pkt, 0, sizeof(pkt));
    pkt.request_id = verify1_id;
    pkt.authenticated = true;
    pkt.correlated = true;
    pkt.adapter_verified = true;
    pkt.lock = PK_LOCK_READ_LOCKED;
    pkt.closures = cls;
    pkt.closures_complete = true;
    pkt.complete = true;
    expect(!pk_app_lock_packet(&app, &pkt) && app.has_pending &&
           app.pending.id == cmd2_id && app.busy,
           "lconf-1: late packet for cancelled verify1 does not complete cmd2");

    /* Pressing again while cmd2 is in its command send window MUST reject (Boundary 1) */
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(!pk_app_commit(&app, &intent, 2150u) && app.message == PK_MSG_BUSY_NO_QUEUE &&
           g_cap_writes == 3 && app.pending.id == cmd2_id,
           "lconf-1: re-press inside cmd2 send window rejects");

    /* 2. UNLOCK_VERIFY also leaves busy=false, re-runs D07/D09 safety gates,
     *    and allows serial re-send when safe while rejecting when moving. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    ad.radio.write_once = lconf_capture_write;
    ad.radio.cancel = lconf_record_cancel;
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1100u) && app.busy, "lconf-2: UNLOCK commits");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "lconf-2: UNLOCK ACCEPTED starts unlock verify");
    expect(app.has_pending && app.pending.kind == PK_PENDING_UNLOCK_VERIFY &&
           !app.busy && app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "lconf-2: UNLOCK_VERIFY leaves busy=false without optimistic flip");
    verify1_id = app.pending.id;

    /* D07/D09: Moving during UNLOCK_VERIFY rejects UNLOCK without killing verify1 */
    app.moving = true;
    app.motion = PK_MOTION_TENDENCY;
    app.motion_until = app.now + 10000u;
    g_lconf_cancel_count = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(!pk_app_commit(&app, &intent, 1200u) && app.message == PK_MSG_MOVING &&
           app.has_pending && app.pending.kind == PK_PENDING_UNLOCK_VERIFY &&
           app.pending.id == verify1_id && g_lconf_cancel_count == 0,
           "lconf-2: D07/D09 moving rejects UNLOCK during verify and preserves verify1");

    /* Stationary again -> UNLOCK during UNLOCK_VERIFY cancels verify1 and sends cmd2 */
    pk_app_motion_unknown(&app);
    g_lconf_cancel_count = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_UNLOCK);
    expect(pk_app_commit(&app, &intent, 1300u) && g_lconf_cancel_count == 1 &&
           g_lconf_cancelled_txns[0] == verify1_id && app.has_pending &&
           app.pending.kind == PK_PENDING_COMMAND && app.pending.action == PK_ACTION_UNLOCK &&
           app.pending.id != verify1_id && app.busy,
           "lconf-2: safe UNLOCK during UNLOCK_VERIFY cancels verify1 and sends cmd2");

    /* 3. Park gate + wake-then + Pro cable gate during LOCK_VERIFY re-run safety gates properly */
    setup_connected_main_for_keys(&app, &ad, &btn);
    ad.radio.write_once = lconf_capture_write;
    ad.radio.cancel = lconf_record_cancel;
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, 1100u), "lconf-3: LOCK commits");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "lconf-3: LOCK_VERIFY active");
    verify1_id = app.pending.id;
    g_lconf_cancel_count = 0;
    g_cap_writes = 0;
    /* Pro cable gate during LOCK_VERIFY: refused CLOSE keeps verify1 alive */
    app.has_grant = true;
    app.grant.proof = true;
    app.grant.parked = true;
    app.grant.scope = pk_app_scope(&app);
    app.grant.received = app.now;
    app.grant.until = app.now + 30000u;
    app.caps.port_open = PK_CAP_YES;
    app.caps.cable_connected = PK_CAP_UNKNOWN;
    intent = pk_app_make_intent(&app, PK_ACTION_CHARGE_PORT_CLOSE);
    expect(!pk_app_commit(&app, &intent, 1180u) && app.message == PK_MSG_CABLE &&
           app.has_pending && app.pending.kind == PK_PENDING_LOCK_VERIFY &&
           app.pending.id == verify1_id && g_lconf_cancel_count == 0 && g_cap_writes == 0,
           "lconf-3a: Pro cable gate refusal during LOCK_VERIFY preserves verify1");

    /* No fresh park grant -> FRUNK_OPEN must enter qualification, NOT send FRUNK_OPEN */
    app.has_grant = false;
    pk_grant_clear(&app.grant);
    intent = pk_app_make_intent(&app, PK_ACTION_FRUNK_OPEN);
    expect(pk_app_commit(&app, &intent, 1200u) && g_lconf_cancel_count == 1 &&
           g_lconf_cancelled_txns[0] == verify1_id && app.has_pending &&
           app.pending.kind == PK_PENDING_QUALIFICATION && app.has_deferred &&
           app.deferred.action == PK_ACTION_FRUNK_OPEN && g_cap_writes == 1 &&
           g_cap_frame.action == PK_ACTION_GET_QUALIFICATION,
           "lconf-3: park-gated FRUNK during LOCK_VERIFY cancels verify and runs qualification");

    /* Asleep Infotainment command during LOCK_VERIFY cancels verify and enters wake-then */
    setup_connected_main_for_keys(&app, &ad, &btn);
    ad.radio.write_once = lconf_capture_write;
    ad.radio.cancel = lconf_record_cancel;
    pk_app_vcsec_status(&app, true, PK_LOCK_READ_UNLOCKED);
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, 1100u), "lconf-3b: LOCK commits asleep");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "lconf-3b: LOCK_VERIFY active asleep");
    verify1_id = app.pending.id;
    g_lconf_cancel_count = 0;
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_CLIMATE_ON);
    expect(pk_app_commit(&app, &intent, 1200u) && g_lconf_cancel_count == 1 &&
           g_lconf_cancelled_txns[0] == verify1_id && app.has_pending &&
           app.pending.kind == PK_PENDING_WAKE_THEN && app.has_deferred &&
           app.deferred.action == PK_ACTION_CLIMATE_ON && g_cap_writes == 1 &&
           g_cap_frame.action == PK_ACTION_VCSEC_WAKE_ONCE,
           "lconf-3b: asleep Infotainment cmd during LOCK_VERIFY cancels verify and enters WAKE_THEN");

    /* 4. Boundary 3: Once observation updates while key-down intent is held
     *    before release commits, pre-update key-down intent MUST NOT fire. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, 1100u), "lconf-4: LOCK commits");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "lconf-4: LOCK_VERIFY active");
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 1200u, PK_KEY_DOT, PK_EDGE_PRESS);
    /* Observation arrives while ● is still held and updates lock to LOCKED */
    memset(cls, 0, sizeof(cls));
    memset(&pkt, 0, sizeof(pkt));
    pkt.request_id = app.pending.id;
    pkt.authenticated = true;
    pkt.correlated = true;
    pkt.adapter_verified = true;
    pkt.lock = PK_LOCK_READ_LOCKED;
    pkt.closures = cls;
    pkt.closures_complete = true;
    pkt.complete = true;
    expect(pk_app_lock_packet(&app, &pkt) && app.vcsec_lock_state == PK_LOCK_READ_LOCKED,
           "lconf-4: verify observation completes");
    (void)pk_app_button_edge(&app, 1240u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 1240u + PK_DOUBLE_MS + 10u);
    expect(g_cap_writes == 0 && !app.has_pending &&
           app.message == PK_MSG_LOCK_CONFIRMED,
           "lconf-4: pre-update intent does not fire after observation updates");

    /* 5. Pro silent follow-up probe (PK_PENDING_STATUS && status_silent) still
     *    allows a subsequent user command without BUSY_NO_QUEUE regression, while
     *    non-silent PK_PENDING_STATUS still rejects. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    app.page = PK_PAGE_SETTINGS;
    (void)pk_app_activate_setting(&app, PK_SETTING_SENTRY);
    app.draft.bool_enabled = PK_CAP_YES;
    expect(pk_app_save_editor(&app), "lconf-5: SET_SENTRY sends");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true) &&
           app.has_pending && app.pending.kind == PK_PENDING_STATUS && app.status_silent && !app.busy,
           "lconf-5: SET_SENTRY ACK arms silent ClosuresState probe");
    app.page = PK_PAGE_MAIN;
    g_cap_writes = 0;
    intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
    expect(pk_app_commit(&app, &intent, 1300u) && !app.status_silent &&
           app.pending.kind == PK_PENDING_COMMAND && app.pending.action == PK_ACTION_LOCK &&
           g_cap_writes == 1,
           "lconf-5: silent probe does not block user LOCK");
}

static void test_home_primary_no_double_tap_delay(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;

    /* 1. Connected MAIN primary actions commit IMMEDIATELY on release without
     *    waiting PK_DOUBLE_MS (300 ms): LOCK, UNLOCK, and VCSEC_GET_STATUS_ONCE. */
    {
        static const struct {
            bool valid;
            pk_lock_read_t lock_state;
            pk_action_t expected;
            const char *label;
        } cases[] = {
            { false, PK_LOCK_READ_UNKNOWN,  PK_ACTION_VCSEC_GET_STATUS_ONCE, "unknown->GET_STATUS_ONCE" },
            { true,  PK_LOCK_READ_UNLOCKED, PK_ACTION_LOCK,                  "unlocked->LOCK" },
            { true,  PK_LOCK_READ_LOCKED,   PK_ACTION_UNLOCK,                "locked->UNLOCK" },
        };
        size_t i;
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            setup_connected_main_for_keys(&app, &ad, &btn);
            if (cases[i].valid) {
                pk_app_vcsec_status(&app, false, cases[i].lock_state);
            }
            (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
            expect(g_cap_writes == 0 && app.keys.down, "cat4: press does not prematurely fire");
            (void)pk_app_button_edge(&app, 1150u, PK_KEY_DOT, PK_EDGE_RELEASE);
            expect(g_cap_writes == 1 && g_cap_frame.action == cases[i].expected &&
                   app.has_pending && app.busy && !app.keys.deadline_valid &&
                   app.page == PK_PAGE_MAIN,
                   cases[i].label);
        }
    }

    /* 2. Double-tap ● on connected MAIN: first release fires primary immediately,
     *    second press inside 300 ms is rejected with BUSY_NO_QUEUE (no queue, no
     *    overwrite, no STATUS page jump). */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1150u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_LOCK &&
           app.busy && app.has_pending && app.pending.kind == PK_PENDING_COMMAND,
           "cat4: double-tap first release sends LOCK immediately");
    (void)pk_app_button_edge(&app, 1250u, PK_KEY_DOT, PK_EDGE_PRESS);
    expect(app.message == PK_MSG_BUSY_NO_QUEUE && g_cap_writes == 1 &&
           app.page == PK_PAGE_MAIN && app.keys.consumed,
           "cat4: double-tap second press rejected by command gate");
    (void)pk_app_button_edge(&app, 1300u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 1700u);
    expect(g_cap_writes == 1 && app.page == PK_PAGE_MAIN &&
           app.pending.kind == PK_PENDING_COMMAND,
           "cat4: double-tap never opens STATUS or queues a second command");

    /* 3. Category 3 preservation: during PK_PENDING_LOCK_VERIFY (busy=false),
     *    short ● on MAIN commits immediately on release without 300 ms wait. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
    {
        pk_intent_t intent = pk_app_make_intent(&app, PK_ACTION_LOCK);
        expect(pk_app_commit(&app, &intent, 1100u), "cat4+3: initial LOCK");
        expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
               "cat4+3: enter LOCK_VERIFY (!busy)");
    }
    g_cap_writes = 0;
    (void)pk_app_button_edge(&app, 1200u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1240u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_LOCK &&
           app.pending.kind == PK_PENDING_COMMAND && app.busy && !app.keys.deadline_valid,
           "cat4+3: short ● during LOCK_VERIFY re-sends immediately on release");

    /* 4. Stationary status entry via long-● -> CARS -> PK_LIST_STATUS, and
     *    double-● back to CARS -> double-● back to MAIN. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_vcsec_status(&app, false, PK_LOCK_READ_LOCKED);
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS);
    expect(app.page == PK_PAGE_CARS && g_cap_writes == 0,
           "cat4: stationary MAIN long-● opens CARS without sending command");
    (void)pk_app_button_edge(&app, 1650u, PK_KEY_DOT, PK_EDGE_RELEASE);
    while (app.car_focus != PK_LIST_STATUS) {
        pk_ms_t t = app.now + 100u;
        (void)pk_app_button_edge(&app, t, PK_KEY_DOWN, PK_EDGE_PRESS);
        (void)pk_app_button_edge(&app, t + 40u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    }
    (void)pk_app_button_edge(&app, 2200u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2240u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 2240u + PK_DOUBLE_MS + 10u);
    expect(app.page == PK_PAGE_STATUS && app.origin == PK_ORIGIN_LIST && g_cap_writes == 1,
           "cat4: CARS -> PK_LIST_STATUS opens STATUS");
    (void)pk_app_button_edge(&app, 2700u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2740u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 2820u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2860u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS, "cat4: double-● on STATUS returns to CARS");
    (void)pk_app_button_edge(&app, 3000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3040u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 3120u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3160u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN, "cat4: double-● on CARS returns to MAIN");

    /* 5. Driving MAIN: short-● commits LOCK immediately on release; long-● opens
     *    read-only PK_PAGE_STATUS (never CARS/SETTINGS); double-● returns MAIN. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    app.moving = true;
    app.motion = PK_MOTION_TENDENCY;
    app.motion_until = app.now + 60000u;
    expect(pk_app_primary(&app) == PK_ACTION_LOCK, "cat4 driving: primary is LOCK");
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1140u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_LOCK &&
           !app.keys.deadline_valid,
           "cat4 driving: short-● commits LOCK immediately on release");
    expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
           "cat4 driving: LOCK accepted");
    {
        pk_closure_t cls[PK_CLOSURE_COUNT];
        pk_lock_packet_t pkt;
        size_t i;
        for (i = 0; i < PK_CLOSURE_COUNT; i++) {
            cls[i] = PK_CLOSURE_CLOSED;
        }
        memset(&pkt, 0, sizeof(pkt));
        pkt.request_id = app.pending.id;
        pkt.authenticated = true;
        pkt.correlated = true;
        pkt.adapter_verified = true;
        pkt.lock = PK_LOCK_READ_LOCKED;
        pkt.closures = cls;
        pkt.closures_complete = true;
        pkt.complete = true;
        expect(pk_app_lock_packet(&app, &pkt) && !app.has_pending,
               "cat4 driving: LOCK verify completes");
    }
    (void)pk_app_button_edge(&app, 1300u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_tick(&app, 1300u + PK_MAIN_HOLD_MS);
    expect(app.page == PK_PAGE_STATUS && app.origin == PK_ORIGIN_DRIVING,
           "cat4 driving: long-● opens read-only STATUS");
    (void)pk_app_button_edge(&app, 1850u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 1950u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 1990u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_STATUS, "cat4 driving: UP on STATUS cannot enter CARS");
    (void)pk_app_button_edge(&app, 2100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2140u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 2220u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2260u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_MAIN, "cat4 driving: double-● on STATUS returns MAIN");

    /* 6. Unconnected MAIN (disconnected saved car): long-● opens CARS; short-●
     *    starts reconnect immediately without 300 ms wait. */
    setup_connected_main_for_keys(&app, &ad, &btn);
    pk_app_set_connected(&app, false);
    pk_app_cancel_reconnect(&app);
    app.page = PK_PAGE_MAIN;
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS);
    expect(app.page == PK_PAGE_CARS && !app.reconnect.active,
           "cat4 offline: long-● on MAIN opens CARS directly");

    /* 7. No-vehicle MAIN: short-● or long-● opens CARS immediately with 0 writes. */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    pk_ble_adapter_init(&ad);
    pk_ble_adapter_attach(&app, &ad);
    app.awake = true;
    app.now = 1000u;
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_tick(&app, 1100u + PK_MAIN_HOLD_MS);
    expect(app.page == PK_PAGE_CARS && !app.keys.deadline_valid,
           "cat4 nocar: long-● on MAIN opens CARS directly");
}

static void press_arrow_at(pk_app_t *app, pk_key_id_t key, pk_ms_t t)
{
    (void)pk_app_button_edge(app, t, key, PK_EDGE_PRESS);
    (void)pk_app_button_edge(app, t + 30u, key, PK_EDGE_RELEASE);
}

static void test_pro_sentry_port_editor_focus_copy_exit(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    const pk_setting_id_t keys[2] = { PK_SETTING_SENTRY, PK_SETTING_PORT };
    unsigned k;

    for (k = 0; k < 2u; k++) {
        pk_setting_id_t key = keys[k];
        const char *label = (key == PK_SETTING_SENTRY) ? "sentry" : "port";
        char msg[160];
        pk_ms_t t = 2000u;

        setup_connected_main_for_keys(&app, &ad, &btn);
        pk_app_vcsec_status(&app, false, PK_LOCK_READ_UNLOCKED);
        app.page = PK_PAGE_SETTINGS;
        app.focus = key;
        if (key == PK_SETTING_PORT) {
            app.caps.cable_connected = PK_CAP_NO;
            app.caps.port_open = PK_CAP_NO;
            grant_parked_for_keys(&app);
        } else {
            app.caps.sentry_known = false;
            app.caps.sentry_armed = false;
        }

        /* 1. Open editor via real ● -> unselected target, not PK_MSG_PRESSED. */
        g_cap_writes = 0;
        short_dot_at(&app, t);
        t += 500u;
        snprintf(msg, sizeof(msg), "cat5-%s: open editor unselected", label);
        expect(app.edit_open && app.edit_key == key && app.editor_index == 0 &&
                   app.editing && app.draft.bool_enabled == PK_CAP_UNKNOWN &&
                   app.message == PK_MSG_EMPTY && g_cap_writes == 0,
               msg);

        /* 2. Unselected short ● on field refuses with PK_MSG_EDITOR_INCOMPLETE (never RANGE). */
        short_dot_at(&app, t);
        t += 500u;
        snprintf(msg, sizeof(msg), "cat5-%s: unselected field refuses without capability/range copy", label);
        expect(app.edit_open && g_cap_writes == 0 &&
                   app.message == PK_MSG_EDITOR_INCOMPLETE &&
                   app.message != PK_MSG_EDITOR_RANGE &&
                   strstr(pk_copy(app.message), "能力") == NULL,
               msg);

        /* 3. ▲/▼ navigation reaches Cancel (2) and Save (1) and wraps back to field (0). */
        press_arrow_at(&app, PK_KEY_UP, t);
        t += 100u;
        snprintf(msg, sizeof(msg), "cat5-%s: UP from unselected field reaches Cancel (2)", label);
        expect(app.edit_open && app.editor_index == 2 && !app.editing, msg);

        press_arrow_at(&app, PK_KEY_UP, t);
        t += 100u;
        snprintf(msg, sizeof(msg), "cat5-%s: UP from Cancel reaches Save (1)", label);
        expect(app.edit_open && app.editor_index == 1 && !app.editing, msg);

        /* Unselected short ● on Save also refuses with PK_MSG_EDITOR_INCOMPLETE (never RANGE). */
        short_dot_at(&app, t);
        t += 500u;
        snprintf(msg, sizeof(msg), "cat5-%s: unselected Save refuses without capability/range copy", label);
        expect(app.edit_open && app.editor_index == 1 && g_cap_writes == 0 &&
                   app.message == PK_MSG_EDITOR_INCOMPLETE &&
                   app.message != PK_MSG_EDITOR_RANGE,
               msg);

        /* DOWN from Save -> Cancel (2) -> DOWN wraps to Field (0, YES). */
        press_arrow_at(&app, PK_KEY_DOWN, t);
        t += 100u;
        snprintf(msg, sizeof(msg), "cat5-%s: DOWN from Save reaches Cancel (2)", label);
        expect(app.edit_open && app.editor_index == 2 && !app.editing, msg);

        press_arrow_at(&app, PK_KEY_DOWN, t);
        t += 100u;
        snprintf(msg, sizeof(msg), "cat5-%s: DOWN from Cancel wraps to Field ON", label);
        expect(app.edit_open && app.editor_index == 0 && app.editing &&
                   app.draft.bool_enabled == PK_CAP_YES,
               msg);

        /* DOWN -> Field OFF -> DOWN -> Save (1) -> DOWN -> Cancel (2) -> ● cancels with 0 writes. */
        press_arrow_at(&app, PK_KEY_DOWN, t);
        t += 100u;
        expect(app.editor_index == 0 && app.draft.bool_enabled == PK_CAP_NO, msg);
        press_arrow_at(&app, PK_KEY_DOWN, t);
        t += 100u;
        expect(app.editor_index == 1 && !app.editing && app.draft.bool_enabled == PK_CAP_NO, msg);
        press_arrow_at(&app, PK_KEY_DOWN, t);
        t += 100u;
        expect(app.editor_index == 2 && !app.editing, msg);
        short_dot_at(&app, t);
        t += 500u;
        snprintf(msg, sizeof(msg), "cat5-%s: short DOT on navigated Cancel exits with 0 writes", label);
        expect(!app.edit_open && g_cap_writes == 0 && app.page == PK_PAGE_SETTINGS, msg);

        /* 4. Reopen -> select ON via DOWN -> UP x2 reaches Save with YES preserved ->
         * short ● on Save sends once, exits editor, and does NOT optimistically flip state. */
        short_dot_at(&app, t);
        t += 500u;
        press_arrow_at(&app, PK_KEY_DOWN, t);
        t += 100u;
        press_arrow_at(&app, PK_KEY_UP, t);
        t += 100u;
        press_arrow_at(&app, PK_KEY_UP, t);
        t += 100u;
        snprintf(msg, sizeof(msg), "cat5-%s: UP x2 from ON reaches Save with ON preserved", label);
        expect(app.edit_open && app.editor_index == 1 && !app.editing &&
                   app.draft.bool_enabled == PK_CAP_YES,
               msg);

        if (key == PK_SETTING_PORT) {
            app.grant.received = t;
            app.grant.until = t + 30000u;
        }
        g_cap_writes = 0;
        short_dot_at(&app, t);
        t += 500u;
        snprintf(msg, sizeof(msg), "cat5-%s: Save send exits editor without optimistic flip", label);
        expect(g_cap_writes == 1 && !app.edit_open && !app.editing &&
                   app.page == PK_PAGE_SETTINGS &&
                   (key == PK_SETTING_SENTRY ? !app.caps.sentry_known
                                             : app.caps.port_open == PK_CAP_NO),
               msg);

        expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true),
               "cat5: ACCEPTED result");
        snprintf(msg, sizeof(msg), "cat5-%s: ACCEPTED does not optimistically flip and arms probe", label);
        expect(!app.edit_open && app.has_pending && app.pending.kind == PK_PENDING_STATUS &&
                   app.status_silent &&
                   (key == PK_SETTING_SENTRY ? !app.caps.sentry_known
                                             : app.caps.port_open == PK_CAP_NO),
               msg);

        /* Real vehicle observation updates displayed capability state. */
        if (key == PK_SETTING_SENTRY) {
            pk_app_apply_sentry_state(&app, true, true, true);
            expect(app.caps.sentry_known && app.caps.sentry_armed,
                   "cat5-sentry: real ClosuresState observation sets sentry armed");
        } else {
            pk_app_apply_charge_state(&app, true, false, true, true);
            expect(app.caps.port_open == PK_CAP_YES && app.caps.cable_connected == PK_CAP_NO,
                   "cat5-port: real ChargeState observation sets port open");
            if (app.has_pending && app.pending.kind == PK_PENDING_STATUS) {
                (void)pk_app_status_advance(&app);
            }
            /* CLOSE send also exits editor, does not optimistically flip, and arms ChargeState probe on ACCEPTED. */
            short_dot_at(&app, t);
            t += 500u;
            press_arrow_at(&app, PK_KEY_DOWN, t);
            t += 100u;
            press_arrow_at(&app, PK_KEY_DOWN, t);
            t += 100u;
            press_arrow_at(&app, PK_KEY_DOWN, t);
            t += 100u;
            app.grant.scope = pk_app_scope(&app);
            app.grant.received = t;
            app.grant.until = t + 30000u;
            g_cap_writes = 0;
            short_dot_at(&app, t);
            expect(g_cap_writes == 1 && g_cap_frame.action == PK_ACTION_CHARGE_PORT_CLOSE &&
                       !app.edit_open && app.caps.port_open == PK_CAP_YES,
                   "cat5-port: CLOSE send exits editor without optimistic flip");
            expect(pk_app_command_result(&app, app.pending.id, PK_CMD_RESULT_ACCEPTED, true) &&
                       app.has_pending && app.pending.kind == PK_PENDING_STATUS &&
                       app.status_silent && app.caps.port_open == PK_CAP_YES,
                   "cat5-port: CLOSE ACCEPTED does not flip and arms ChargeState probe");
            pk_app_apply_charge_state(&app, true, false, true, false);
            expect(app.caps.port_open == PK_CAP_NO,
                   "cat5-port: real ChargeState observation updates port closed");
        }
    }
}

static void test_offline_reconnect_page_single_source(void)
{
    const pk_offline_body_spec_t *spec = pk_app_offline_body_spec();
    pk_offline_footer_spec_t footer = pk_app_offline_footer_spec();
    pk_app_t app;

    /* 1. Pro offline body spec keeps Flash / Reconnect / Honk (never Frunk/Trunk). */
    expect(spec != NULL, "cat6-pro offline: body spec non-null");
    expect(spec->top.action == PK_ACTION_FLASH && !spec->top.enabled &&
               strcmp(spec->top.title, "寻车闪灯") == 0 &&
               strcmp(spec->top.gesture, "单击 ▲") == 0 &&
               strcmp(spec->top.status_hint, "请先重连") == 0 &&
               spec->top.action != PK_ACTION_FRUNK_OPEN,
           "cat6-pro offline: top zone is disabled Flash");
    expect(spec->mid.action == PK_ACTION_RECONNECT && spec->mid.enabled &&
               strcmp(spec->mid.title, "重新连接") == 0 &&
               strcmp(spec->mid.gesture, "单击 ●") == 0 &&
               strcmp(spec->mid.status_hint, "发起有界扫描连接") == 0 &&
               strcmp(spec->mid.active_hint, "正在有界扫描...") == 0,
           "cat6-pro offline: mid zone is enabled Reconnect");
    expect(spec->bot.action == PK_ACTION_HONK && !spec->bot.enabled &&
               strcmp(spec->bot.title, "寻车鸣笛") == 0 &&
               strcmp(spec->bot.gesture, "长按 ▼") == 0 &&
               strcmp(spec->bot.status_hint, "请先重连") == 0 &&
               spec->bot.action != PK_ACTION_TRUNK_MOVE,
           "cat6-pro offline: bottom zone is disabled Honk");

    /* 2. Footer spec derives from the same body spec and matches each key's enabled state. */
    expect(strcmp(footer.up, spec->top.footer_disabled) == 0 &&
               strcmp(footer.up, "▲ 不可用") == 0 &&
               strcmp(spec->top.footer_enabled, "▲ 闪灯") == 0,
           "cat6-pro offline: footer up derives from disabled Flash zone");
    expect(strcmp(footer.dot, spec->mid.footer_enabled) == 0 &&
               strcmp(footer.dot, "● 重连") == 0,
           "cat6-pro offline: footer dot derives from enabled Reconnect zone");
    expect(strcmp(footer.down, spec->bot.footer_disabled) == 0 &&
               strcmp(footer.down, "▼ 不可用") == 0 &&
               strcmp(spec->bot.footer_enabled, "长▼ 鸣笛") == 0,
           "cat6-pro offline: footer down derives from disabled Honk zone");
    expect(strcmp(footer.sub, spec->footer_sub) == 0 &&
               strcmp(footer.sub, "双击● 打开车辆列表") == 0,
           "cat6-pro offline: footer sub matches double-dot cars shortcut");

    /* 3. Runtime key contract on PK_PAGE_OFFLINE: UP/DOWN never send or queue Flash/Honk;
     *    single-dot reconnects, double-dot opens CARS. */
    pk_app_init(&app, PK_VEHICLE_NONE, false);
    expect(add_and_select(&app, VIN_A) >= 0, "cat6-pro offline: add car");
    app.awake = true;
    app.page = PK_PAGE_OFFLINE;

    (void)pk_app_button_edge(&app, 100u, PK_KEY_UP, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 180u, PK_KEY_UP, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_OFFLINE && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST,
           "cat6-pro offline: UP click on OFFLINE never sends Flash");

    (void)pk_app_button_edge(&app, 2000u, PK_KEY_DOWN, PK_EDGE_PRESS);
    (void)pk_app_tick(&app, 2000u + 1200u);
    (void)pk_app_button_edge(&app, 3250u, PK_KEY_DOWN, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_OFFLINE && !app.has_pending &&
               app.message == PK_MSG_RECONNECT_FIRST,
           "cat6-pro offline: DOWN hold on OFFLINE never sends Honk");

    (void)pk_app_button_edge(&app, 4000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 4040u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_tick(&app, 4040u + PK_DOUBLE_MS + 10u);
    expect(app.page == PK_PAGE_OFFLINE && app.reconnect.active,
           "cat6-pro offline: single ● on OFFLINE starts reconnect");

    (void)pk_app_button_edge(&app, 5000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 5040u, PK_KEY_DOT, PK_EDGE_RELEASE);
    (void)pk_app_button_edge(&app, 5120u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 5160u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(app.page == PK_PAGE_CARS,
           "cat6-pro offline: double ● on OFFLINE opens CARS list");
}

static void test_remaining_identified_copy_pro(void)
{
    pk_app_t app;
    pk_ble_adapter_t ad;
    pk_btn_adapter_t btn;
    const char *low_batt = pk_copy(PK_MSG_LOW_BATT);
    const char *hold_danger = pk_copy(PK_MSG_HOLD_DANGER);
    const char *hold_horn = pk_copy(PK_MSG_HOLD_HORN);

    /* 1. Low-battery copy must drop unsupported vehicle-start wording ("启动"). */
    expect(strcmp(low_batt, "本机电量低，请充电，仍可锁车／开锁") == 0,
           "cat7 pro: PK_MSG_LOW_BATT drops unsupported start wording");
    expect(strstr(low_batt, "启动") == NULL,
           "cat7 pro: PK_MSG_LOW_BATT does not mention vehicle start");
    expect(strcmp(pk_copy_unknown_lock_subtitle(PK_MSG_LOW_BATT),
                  "单击●查锁态 · 长按●列表") == 0,
           "cat7 pro: low-battery message still preserves unknown-lock subtitle fallback");

    pk_app_init(&app, PK_VEHICLE_NONE, false);
    pk_app_battery(&app, true, 4, true);
    expect(app.low_battery && app.message == PK_MSG_LOW_BATT &&
               strstr(pk_copy(app.message), "启动") == NULL,
           "cat7 pro: low-battery entry message excludes vehicle start");

    /* 2. Horn prompt explicitly states 1.2s hold while generic 500ms dangerous rows stay intact. */
    expect(strcmp(hold_horn, "需长按1.2s执行") == 0 &&
               strstr(hold_horn, "1.2s") != NULL,
           "cat7 pro: PK_MSG_HOLD_HORN explicitly states 1.2s hold");
    expect(strcmp(hold_danger, "长按执行") == 0 &&
               strstr(hold_danger, "1.2s") == NULL,
           "cat7 pro: PK_MSG_HOLD_DANGER stays generic for 500ms dangerous rows");

    setup_connected_main_for_keys(&app, &ad, &btn);
    app.page = PK_PAGE_SETTINGS;
    app.focus = PK_SETTING_HORN;

    /* Unarmed long hold emits PK_MSG_HOLD_HORN (1.2s). */
    (void)pk_app_button_edge(&app, 1100u, PK_KEY_DOT, PK_EDGE_PRESS);
    pk_app_tick(&app, 1100u + 1250u);
    (void)pk_app_button_edge(&app, 2400u, PK_KEY_DOT, PK_EDGE_RELEASE);
    expect(!app.horn_confirm_armed && app.message == PK_MSG_HOLD_HORN &&
               strstr(pk_copy(app.message), "1.2s") != NULL,
           "cat7 pro: unarmed horn hold emits 1.2s horn prompt");

    /* Short press arms horn confirmation and emits PK_MSG_HOLD_HORN (1.2s). */
    (void)pk_app_button_edge(&app, 2500u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 2600u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 2600u + PK_DOUBLE_MS + 10u);
    expect(app.horn_confirm_armed && app.message == PK_MSG_HOLD_HORN &&
               strstr(pk_copy(app.message), "1.2s") != NULL,
           "cat7 pro: horn short-press arm emits 1.2s horn prompt");

    /* Aborted >=500ms/<1200ms hold disarms and emits PK_MSG_HOLD_HORN (1.2s). */
    (void)pk_app_button_edge(&app, 3000u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 3800u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 3800u + PK_DOUBLE_MS + 10u);
    expect(!app.horn_confirm_armed && app.message == PK_MSG_HOLD_HORN &&
               strstr(pk_copy(app.message), "1.2s") != NULL,
           "cat7 pro: aborted horn hold emits 1.2s horn prompt");

    /* 500ms dangerous row (RESET) still uses generic PK_MSG_HOLD_DANGER without 1.2s. */
    app.focus = PK_SETTING_RESET;
    (void)pk_app_button_edge(&app, 4200u, PK_KEY_DOT, PK_EDGE_PRESS);
    (void)pk_app_button_edge(&app, 4260u, PK_KEY_DOT, PK_EDGE_RELEASE);
    pk_app_tick(&app, 4260u + PK_DOUBLE_MS + 10u);
    expect(app.message == PK_MSG_HOLD_DANGER &&
               strstr(pk_copy(app.message), "1.2s") == NULL,
           "cat7 pro: 500ms reset row keeps generic PK_MSG_HOLD_DANGER");
}

int main(void)
{
    test_unwired_not_success();
    test_p16_reboot_releases_candidate();
    test_connect_none_invalid();
    test_protocol_crypto_and_wire();
    test_official_protocol_vectors();
    test_workflow_closure();
    test_nocar_double_click_via_adc_ladder();
    test_batch_1_to_3_regressions();
    test_deep_sleep_and_down_shortcut();
    test_power_role_arbiter();
    test_power_low_battery_sequence();
    test_power_simulator();
    test_four_pillar_closures();
    test_stable_branch_five_pillars();
    test_preset_vin_skips_softap();
    test_wake_then_and_toggle_ack();
    test_page_authority();
    test_vent_gesture_keeps_settings_page();
    test_second_press_long_never_returns();
    test_real_vehicle_ux_and_park_fixes();
    test_park_requires_explicit_p();
    test_session_and_fault_contract();
    test_direct_toggle_inline_feedback();
    test_check_before_act_and_lease_origin();
    test_check_before_act_from_side_and_settings();
    test_stale_park_grant_rechecks();
    test_stale_vehicle_sample_rejected();
    test_core_key_stays_on_vcsec();
    test_session_core_attribution_and_resync();
    test_session_info_clock_rollback_rejected();
    test_response_counter_reuse_rejected();
    test_session_fault_attribution();
    test_session_sync_timestamp();
    test_session_fault_gate();
    test_feedback_state_machine();
    test_feedback_classification();
    test_risk_contract();
    test_replay_is_lock_only();
    test_status_reads_one_section_per_request();
    test_plan_contract();
    test_status_fault25_skips_section();
    test_status_timeout_no_retry();
    test_status_out_of_order_rejected();
    test_status_mtu_paging();
    test_status_mtu_shrink_during_pump();
    test_status_learned_fault25();
    test_plaintext_vehicledata_parses_to_p();
    test_sentry_idle_and_defrost_mode();
    test_double_click_option_e_regressions();
    test_deep_sleep_wake_guard_ring_replay();
    test_command_observation_decoupling();
    test_vcsec_measured_2026_lock_state_default();
    test_disconnect_preserves_confirmed_lock_state();
    test_vcsec_omitted_closure_and_sleep_defaults();
    test_pro_p00_flash_and_horn_d09_matrix();
    test_pro_p00_flash_horn_stitch_c07_keys();
    test_pro_p00_flash_horn_user_entry_nav();
    test_pro_p00_offline_body_spec_and_keys();
    test_pro_p02_no_driving_settings_entry();
    test_pro_charge_port_c06_and_item17();
    test_charge_port_close_applies_follow_up_status();
    test_sentry_confirms_from_official_authenticated_state();
    test_pro_sentry_c07_and_d09();
    test_confirm_cancel_focus_and_hold_contract();
    test_vehicle_list_delete_gesture();
    test_pro_low_severity_ui_and_horn_guards();
    test_pro_connect_ready_gating();
    test_lock_confirmation_verify_off_gate();
    test_home_primary_no_double_tap_delay();
    test_pro_sentry_port_editor_focus_copy_exit();
    test_offline_reconnect_page_single_source();
    test_remaining_identified_copy_pro();
    if (g_fail) {
        fprintf(stderr, "%d contract check(s) failed\n", g_fail);
        return 1;
    }
    puts("test_tesla_key_contract: ok");
    return 0;
}
