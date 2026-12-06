**English** · [简体中文](session-fail-disc-duration-attribution.zh_CN.md)

# First-Session Duration, SESSION_FAIL, and DISC(22) Attribution (Pro vs BASIC)

- Target branch baseline (Pro): `43d690303b1abc7eb5c3d276e59f16da7b82fa6e` (`fix/connect-ready-gating-pro`, accepted Category-1 Pro)
- Official BASIC reference: `ac272e89bddfa8b1d707e3b4fb457f9a3ffbe9ec` (`fix/connect-ready-gating`, accepted Category-1 BASIC) and `0458888886af5453e0e907d8567e0e307773ba73` (`fix/session-fail-disc-attribution-duration`, accepted Category-2 BASIC attribution)
- Pre-Category-1 Pro reference: `6fd63d9ab8397cfe524ed3abd3248c994fab53d3` (`feature/tesla-key-pro`)

This record documents the independent source-tree, protocol state-machine, and log-availability verification performed on the Pro baseline `43d690303b1abc7eb5c3d276e59f16da7b82fa6e`. No firmware behavior is modified here because no in-tree code path or captured log explains the reported black-box duration gap (~45 s BASIC vs ~8.7 s Pro).

---

## 1. Verified Attribution of `SESSION_FAIL` (~Every 2 s) on Pro (`43d6903`)

Confirmed on `43d6903`:

1. When [`pk_app_pair_next()`](../../components/tesla_key/src/pk_pair.c#L206-L270) advances from Step 2 to Step 3 (`L215-L250`), it binds the candidate radio (`PK_VEHICLE_PAIR_CANDIDATE`), submits `PK_ACTION_ADDKEY`, sets `app->pair_step = 3`, and sets `app->pair_deadline = app->now + PK_PAIR_APPROVAL_MS` (`60000u` ms in [`pk_policy.h`](../../components/tesla_key/include/pk_policy.h#L31)).
2. Once `AddKey` is transmitted, either [`start_addkey_txn()`](../../main/port_ble.c#L859-L905) (`L899-L900`) or [`handle_ble_connected_event()`](../../main/port_ble.c#L2154-L2208) (`L2179-L2180`) sets `txn->addkey_transmitted = true` and records `txn->last_approval_probe_ms`.
3. On every main-loop poll, `port_ble_poll()` (`main/port_ble.c:2482-2491`) invokes [`poll_pair_step3_status()`](../../main/port_ble.c#L2210-L2237). While `app->page == PK_PAGE_PAIR`, `app->pair_step == 3 && !app->approved`, `pk_time_before(now, app->pair_deadline)`, candidate GATT is ready (`active_slot == PK_VEHICLE_PAIR_CANDIDATE`), and `s_wire_txns[0].action == PK_ACTION_ADDKEY && s_wire_txns[0].addkey_transmitted`, `poll_pair_step3_status()` calls `send_domain_session_request(PK_VEHICLE_PAIR_CANDIDATE, PK_PROTO_DOMAIN_VEHICLE_SECURITY)` once every `2000u` ms (`main/port_ble.c:2222-2226`). (In Step 4, `L2227-L2236` also probes VCSEC/Infotainment every `2000u` ms until both domains succeed.)
4. Before the user taps the NFC card and the vehicle adds the candidate public key to its whitelist, the vehicle replies with `Signatures.SessionInfo` carrying a non-OK status (such as `Signatures_Session_Info_Status_SESSION_INFO_STATUS_KEY_NOT_ON_WHITELIST = 1` in [`signatures.pb.h`](../../components/tesla_key/proto/generated/signatures.pb.h#L37-L40)).
5. In [`handle_rx_frame()`](../../main/port_ble.c#L1850-L2077), [`pk_session_accept_pre_session_pair()`](../../components/tesla_key/src/pk_session.c#L494-L535) only matches `CommandStatus` + `WhitelistOperationStatus` (`pk_session.c:527`), so a `SessionInfo` frame falls through to `pk_proto_parse_routable()` (`main/port_ble.c:1886`) and [`apply_rx_session_info()`](../../main/port_ble.c#L1760-L1823) (`L1896`).
6. `apply_rx_session_info()` invokes [`pk_session_apply()`](../../components/tesla_key/src/pk_session.c#L176-L274) (`L1787`), which calls [`pk_proto_session_apply_info()`](../../components/tesla_key/src/pk_proto_tx.c#L51-L137) (`pk_session.c:250`). `pk_proto_session_apply_info()` rejects any `info.status != Signatures_Session_Info_Status_SESSION_INFO_STATUS_OK` (or invalid pubkey length) at `pk_proto_tx.c:72-75` and returns `false`. `pk_session_apply()` returns `false` without consuming the handshake or polluting session state (`pk_session.c:250-253`).
7. `handle_rx_frame()` sees `!session_ok && rmsg.has_session_info` and records `diag_event(DIAG_SESSION_FAIL, (uint8_t)rmsg.from_domain, 0, 0, 0)` (`main/port_ble.c:1896-1902`). Because `s_wire_txns[0]` stays active, the `2000u` ms Step-3 probe keeps repeating until `SESSION_INFO_STATUS_OK` (or `WhitelistOperationStatus` success) arrives or `pair_deadline` expires.
8. Diagnostic detail note on `43d6903`: `DIAG_SESSION_FAIL` records `(dom, 0, 0, 0)` and does not store `info.status` or a failure sub-reason in `code`/`aux`.

---

## 2. Verified Attribution of `DISC(reason 22)` After Dual-Domain Verification on Pro (`43d6903`)

Confirmed on `43d6903`:

1. In pairing Step 4 (`app->pair_step == 4`), once VCSEC `SessionInfo(STATUS_OK)` (`pair_vcsec_ok = true`, which triggers Infotainment `SessionInfoRequest` at `main/port_ble.c:1591-1595`) and Infotainment `SessionInfo(STATUS_OK)` (`pair_infotain_ok = true`, `L1596-L1598`) both succeed, `apply_rx_session_info()` calls [`advance_pairing_from_session()`](../../main/port_ble.c#L1575-L1611) -> `pk_app_pair_verify(app, &v)` (`main/port_ble.c:1599-1610`).
2. [`pk_app_pair_verify()`](../../components/tesla_key/src/pk_pair.c#L286-L352) persists the verified vehicle (`pk_pair.c:314`), sets `app->vehicle = new_slot` when `!had_active_car` (`pk_pair.c:332-340`), switches `app->page = PK_PAGE_CARS` (`pk_pair.c:342`), and unconditionally calls [`pk_app_pair_release_radio(app)`](../../components/tesla_key/src/pk_pair.c#L57-L79) (`pk_pair.c:346`).
3. `pk_app_pair_release_radio()` calls `app->hal.ble->disconnect(app->hal.ble_ctx, PK_VEHICLE_PAIR_CANDIDATE)` (`pk_pair.c:66-68`), which routes through `disconnect_slot()` (`components/tesla_key/src/pk_ble_adapter.c:184-202`) into [`radio_disconnect()`](../../main/port_ble.c#L1162-L1194) and executes `ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM)` (`main/port_ble.c:1188-1190`).
4. NimBLE subsequently delivers `BLE_GAP_EVENT_DISCONNECT` in [`ble_gap_event_cb()`](../../main/port_ble.c#L746-L776) with HCI reason `0x16` (decimal `22`, Connection Terminated By Local Host), logged at `main/port_ble.c:751` as `diag_event(DIAG_DISC, 0, 0, event->disconnect.reason, 0)`. This is a local host-initiated active disconnect, not a vehicle-initiated disconnect.
5. [`maybe_update_ble_conn_params()`](../../main/port_ble.c#L2079-L2114) returns early at `L2088-L2091` whenever `active_slot == PK_VEHICLE_NONE || active_slot == PK_VEHICLE_PAIR_CANDIDATE`. Therefore, the `1500u` ms wait after `s_conn_ready_ms` (`main/port_ble.c:2096-2098`) never executes on the candidate link and does not cause `DISC(22)`.

---

## 3. Source-Tree and State-Machine Comparison: Pro (`43d6903`) vs BASIC (`ac272e89`) First-Session Duration

Black-box input material (not a root cause by itself): BASIC first session ~45 s vs Pro ~8.7 s.

### 3.1 Identical BLE, Pairing, Scan, Session, Readiness-Gate, and Timing Paths

Comparing all 41 files that differ between Pro `43d6903` and accepted official BASIC `ac272e89`:

- **Pairing and candidate link lifecycle**: `port_ble_start_candidate_pairing()`, `start_addkey_txn()`, `start_pair_verify_txn()`, `poll_pair_ble_connect()` (`2000u`), `poll_pair_step3_status()` (`2000u` in Step 3 and Step 4), `advance_pairing_from_session()`, `pk_app_pair_verify()`, and `pk_app_pair_release_radio()` are identical. Neither `43d6903` nor `ac272e89` promotes `PK_VEHICLE_PAIR_CANDIDATE` in place or refreshes `last_approval_probe_ms` on connect or domain transition.
- **Scan, connect, GATT, and reconnect**: `radio_connect_once()` (`dparams.itvl = (app && app->ap) ? 0x0060 : 0x0030`, `dparams.window = 0x0030`, `PK_RECONNECT_SCAN_MS = 10000u`), `ble_gap_connect(..., 3000, ...)`, service/characteristic/CCCD discovery, `ble_gattc_exchange_mtu()`, `gatt_write_framed()`, `poll_selected_vehicle_scan()`, `pk_app_start_reconnect()`, `pk_app_reconnect_attempt()`, and all `pk_policy.h` BLE/pairing timing constants (`PK_PAIR_APPROVAL_MS = 60000u`, `PK_PAIR_VERIFY_MS = 25000u`, `PK_RECONNECT_SCAN_MS = 10000u`, `PK_RECONNECT_COMFORT_TOTAL_MS = 20000u`) are identical.
- **Shared post-pair scan restart in both trees**: right after `pk_app_pair_verify()` calls `pk_app_pair_release_radio()` -> `connect_once(app->vehicle, PK_RECONNECT_SCAN_MS)` (`pk_pair.c:76`), [`poll_selected_vehicle_scan()`](../../main/port_ble.c#L2260-L2273) observes `app->vehicle != s_last_observed_vehicle` and calls `pk_app_start_reconnect(app, false)` -> `pk_app_reconnect_attempt()` -> `radio_connect_once()`, which cancels and immediately restarts `ble_gap_disc`. Because this occurs identically in both `43d6903` and `ac272e89`, it does not differentiate Pro from BASIC.
- **Category-1 VCSEC readiness gate and NVS session inheritance**: both `43d6903` (`fix/connect-ready-gating-pro`) and `ac272e89` (`fix/connect-ready-gating`) contain the identical Category-1 readiness gate:
  - Immediately post-pair on the same boot, `nvs_port_prepare()` (`main/port_nvs.c:571`) snapshots `s_tx.new_key = s_keys[PK_VEHICLE_PAIR_CANDIDATE]` and `nvs_port_commit()` (`main/port_nvs.c:667`) copies it to `s_keys[new_slot]`, preserving `vcsec.valid == true` in RAM. Thus [`handle_ble_connected_event()`](../../main/port_ble.c#L2193-L2207) takes the `if (ks && ks->vcsec.valid)` branch in both trees (`L2195-L2201`), calling `pk_app_set_connected(app, true)` and `start_background_status_probe()` directly on connect.
  - On cold boot or cleared session (`!ks->vcsec.valid`), both trees call `request_session_if_idle(slot, PK_PROTO_DOMAIN_VEHICLE_SECURITY)` (`L2205`) and defer `pk_app_set_connected(app, true)` until [`apply_rx_session_info()`](../../main/port_ble.c#L1807-L1817) receives VCSEC `SessionInfo(STATUS_OK)`. (Even when compared against pre-Category-1 Pro `6fd63d9`, immediate post-pair reconnect differed by 0 ms because `ks->vcsec.valid == true`, and cold-boot `!ks->vcsec.valid` differed by at most one VCSEC `SessionInfo` round-trip of a few hundred milliseconds, not ~36 s; moreover, `poll_vcsec_reconcile()` at `main/port_ble.c:2446-2480` requires `app->connected && ks->vcsec.valid`, so neither tree runs a ~45 s periodic `SessionInfo` recovery loop on a connected saved slot.)
- **Session crypto, connection parameter update, diagnostics, main loop, and SDK config**: `pk_session.c`, `pk_proto_tx.c`, `maybe_update_ble_conn_params()` (`1500u` ms wait after `s_conn_ready_ms`), `port_nvs.c`, `diag_log.c`, `main.c`, and `sdkconfig.defaults` are functionally identical.

### 3.2 Actual Code Differences Between `43d6903` (Pro) and `ac272e89` (BASIC)

The only differences between `43d6903` and `ac272e89` are:

1. **Item-17 `charge_port` / `sentry` state updates in `main/port_ble.c` (28 lines)**: `handle_vcsec_msg()` (`L1269-L1301`), `apply_infotain_caps()` (`L1402-L1410`), and the `handle_rx_frame()` observation track (`L2039`) apply `charge_port` and `ClosuresState` fields. None of these execute during pairing or initial VCSEC `SessionInfo` establishment.
2. **Pro UI, controls, and capability helpers**: `PK_ACTION_CHARGING_AMPS`, `charge_port` / `sentry` editors, `horn_confirm_armed`, `PK_PAGE_OFFLINE` body spec, `pk_app_request_charge_state_probe()` / `pk_app_request_closures_state_probe()`, `PK_POWER_SLEEP_HOLD_MS` comment wording, font glyphs, and dead-symbol cleanup. None of these run in pairing, scanning, GATT setup, or initial VCSEC session handshake.

### 3.3 Log Availability in Repository

There are no captured `bblog` dumps (`diag: rec ...`) or serial timestamp logs in the repository for either the ~45 s BASIC run or the ~8.7 s Pro run. (The only `bblog` mention in the tree is a 20-byte coalesced-frame test-vector comment referencing `passport-pro-bblog-20261203-2137.bin` in `tests/test_tesla_key_contract.c:4685,5360`, which holds no session or pairing duration trace.)

### 3.4 Verdict: No Speculative Firmware Change

Because all BLE, pairing, scanning, GATT, session-crypto, reconnect, connection-parameter-update, and Category-1 VCSEC readiness-gating paths are identical between Pro `43d6903` and BASIC `ac272e89` (and pre-gate `6fd63d9` differed by 0 ms immediately post-pair and at most one `SessionInfo` RTT on cold boot), the source tree plus absent logs cannot establish why the reported black-box BASIC run took ~45 s vs Pro ~8.7 s.

Accordingly, no firmware behavior is changed on this branch: the 1500 ms wait in `maybe_update_ble_conn_params()` is not altered, `promote_candidate` is not added, `poll_pair_step3_status()` / `last_approval_probe_ms` is not altered, and the Category-1 readiness contract accepted in `43d6903` is preserved intact.

---

## 4. Open Questions Required Before Any Targeted Code Change

1. **Paired black-box logs (`bblog` + serial timestamps)**: Capture the complete `diag: rec ...` sequence (`DIAG_BOOT`, `DIAG_SCAN`, `DIAG_CONN`, `DIAG_MTU`, `DIAG_SESSION_FAIL`, `DIAG_SESSION`, `DIAG_DISC`, `DIAG_FAULT`, `DIAG_TX_FAIL`) with `uptime_ms` and serial timestamps from both the ~45 s BASIC run and the ~8.7 s Pro run, and specify the exact start/end events used to measure "first session".
2. **Phase breakdown of the ~36 s delta**: Determine from those paired logs which segment accounts for the ~36 s difference:
   - Step 3 NFC-tap / whitelist propagation (`DIAG_SESSION_FAIL` every `2000u` ms up to `PK_PAIR_APPROVAL_MS = 60000u` ms);
   - Post-`DISC(22)` scan and reconnect (`PK_RECONNECT_SCAN_MS = 10000u` ms against Tesla ~9 s sporadic advertising, including multi-attempt gaps);
   - Vehicle-side session fault/resync after reconnecting with inherited `ks->vcsec`; or
   - Cold-boot `!ks->vcsec.valid` handshake loss/retry.
3. **Exact tested commits**: Confirm the exact commit SHAs used for both the ~45 s BASIC run and the ~8.7 s Pro run (whether they were `ac272e89` / `43d6903` or earlier tips such as `47fd967` / `6fd63d9`).
4. **Diagnostic granularity**: Once real logs are inspected, decide whether a separate, scoped diagnostic enhancement is needed to encode `fail_reason` and `Signatures_SessionInfo.status` in `DIAG_SESSION_FAIL` (`code`/`aux`).
