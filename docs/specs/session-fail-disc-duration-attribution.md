**English** · [简体中文](session-fail-disc-duration-attribution.zh_CN.md)

# First-Session Duration, SESSION_FAIL, and DISC(22) Attribution (BASIC vs Pro)

- Target branch baseline: `ac272e89bddfa8b1d707e3b4fb457f9a3ffbe9ec` (`fix/connect-ready-gating`, accepted Category-1 official BASIC)
- Read-only Pro reference: `6fd63d9ab8397cfe524ed3abd3248c994fab53d3` (`feature/tesla-key-pro`)
- Rejected prior attempt (not an ancestor; inspected read-only): `54a0b95f77032cba6c7c735ed998e1814c23c054` (`fix/session-fail-disc-attribution`)

This record documents the independent source-tree, protocol state-machine, and log-availability verification on `ac272e89` against `6fd63d9`. No firmware behavior is modified here because no in-tree code path or captured log explains the reported black-box duration gap (~45 s vs ~8.7 s).

---

## 1. Verified Attribution of `SESSION_FAIL` (~every 2 s)

Confirmed on `ac272e89`:

1. During pairing Step 3 (`app->page == PK_PAGE_PAIR`, `app->pair_step == 3 && !app->approved`, `s_wire_txns[0].action == PK_ACTION_ADDKEY && s_wire_txns[0].addkey_transmitted`), [`poll_pair_step3_status()`](../../main/port_ble.c#L2204-L2231) calls `send_domain_session_request(PK_VEHICLE_PAIR_CANDIDATE, PK_PROTO_DOMAIN_VEHICLE_SECURITY)` once every `2000u` ms (`main/port_ble.c:2216-2220`).
2. When the vehicle replies with `Signatures.SessionInfo` before the user taps the NFC card and the vehicle adds the candidate public key to its whitelist, [`pk_proto_session_apply_info()`](../../components/tesla_key/src/pk_proto_tx.c#L51-L75) rejects any `info.status != Signatures_Session_Info_Status_SESSION_INFO_STATUS_OK` (for example `SESSION_INFO_STATUS_KEY_NOT_ON_WHITELIST = 1` defined in `components/tesla_key/proto/generated/signatures.pb.h:38-39`).
3. [`pk_session_apply()`](../../components/tesla_key/src/pk_session.c#L176-L253) returns `false` without consuming the handshake or polluting session state (`components/tesla_key/src/pk_session.c:250-253`).
4. [`handle_rx_frame()`](../../main/port_ble.c#L1890-L1897) sees `!session_ok && rmsg.has_session_info` and records `diag_event(DIAG_SESSION_FAIL, (uint8_t)rmsg.from_domain, 0, 0, 0)` while `s_wire_txns[0]` remains active, so the 2000 ms Step-3 probe continues until `SESSION_INFO_STATUS_OK` arrives.
5. Note on diagnostic detail in `ac272e89`: `DIAG_SESSION_FAIL` logs `(dom, 0, 0, 0)` and does not record `info.status` or a sub-reason code in `code`/`aux`.

---

## 2. Verified Attribution of `DISC(reason 22)` After Dual-Domain Verification

Confirmed on `ac272e89` (and identical in Pro `6fd63d9`):

1. In pairing Step 4 (`app->pair_step == 4`), once both `s_wire_txns[0].pair_vcsec_ok` and `s_wire_txns[0].pair_infotain_ok` become `true`, [`advance_pairing_from_session()`](../../main/port_ble.c#L1594-L1605) invokes `pk_app_pair_verify(app, &v)`.
2. [`pk_app_pair_verify()`](../../components/tesla_key/src/pk_pair.c#L286-L352) persists the verified vehicle, sets `app->vehicle = new_slot`, transitions `app->page = PK_PAGE_CARS`, and unconditionally calls [`pk_app_pair_release_radio(app)`](../../components/tesla_key/src/pk_pair.c#L57-L79) (`pk_pair.c:346`).
3. `pk_app_pair_release_radio()` invokes `app->hal.ble->disconnect(app->hal.ble_ctx, PK_VEHICLE_PAIR_CANDIDATE)` (`pk_pair.c:66-68`), which calls `disconnect_slot()` (`components/tesla_key/src/pk_ble_adapter.c:184-202`) and [`radio_disconnect()`](../../main/port_ble.c#L1162-L1194) -> `ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM)` (`main/port_ble.c:1188-1190`).
4. NimBLE emits `BLE_GAP_EVENT_DISCONNECT` with HCI reason `0x16` (decimal `22`, Connection Terminated By Local Host), recorded at `main/port_ble.c:751` (`diag_event(DIAG_DISC, 0, 0, event->disconnect.reason, 0)`).
5. [`maybe_update_ble_conn_params()`](../../main/port_ble.c#L2073-L2108) explicitly returns early when `active_slot == PK_VEHICLE_PAIR_CANDIDATE` (`main/port_ble.c:2082-2085`). The 1500 ms wait after `s_conn_ready_ms` (`main/port_ble.c:2090-2092`) never runs on the candidate link and does not cause `DISC(22)`.
6. Pro reference `6fd63d9` performs the exact same local `pk_app_pair_verify() -> pk_app_pair_release_radio() -> radio_disconnect() -> ble_gap_terminate()` disconnect and the exact same 2000 ms Step 3/4 probe interval.

---

## 3. Source-Tree and State-Machine Comparison: BASIC (`ac272e89`) vs Pro (`6fd63d9`) First-Session Duration

Black-box report provided as input material (not a root cause by itself): BASIC first session ~45 s vs Pro ~8.7 s.

### 3.1 Identical BLE, Pairing, Scan, Session, and Timing Paths

Comparing all 46 files that differ between `ac272e89` and `6fd63d9`:

- **Pairing and candidate link lifecycle**: `port_ble_start_candidate_pairing()`, `start_addkey_txn()`, `start_pair_verify_txn()`, `poll_pair_ble_connect()` (`2000u`), `poll_pair_step3_status()` (`2000u` in Step 3 and Step 4), `advance_pairing_from_session()`, `pk_app_pair_verify()`, and `pk_app_pair_release_radio()` are identical. Neither `ac272e89` nor `6fd63d9` promotes `PK_VEHICLE_PAIR_CANDIDATE` or refreshes `last_approval_probe_ms` on VCSEC-to-Infotainment transition or connect.
- **Scan, connect, GATT, and reconnect**: `radio_connect_once()` (`dparams.itvl = (app && app->ap) ? 0x0060 : 0x0030`, `dparams.window = 0x0030`, `PK_RECONNECT_SCAN_MS = 10000u`), `ble_gap_connect(..., 3000, ...)`, service/char/CCCD discovery, `ble_gattc_exchange_mtu()`, `gatt_write_framed()`, `poll_selected_vehicle_scan()`, `pk_app_start_reconnect()`, `pk_app_reconnect_attempt()`, and all `pk_policy.h` constants (`PK_PAIR_APPROVAL_MS = 60000u`, `PK_PAIR_VERIFY_MS = 25000u`, `PK_RECONNECT_SCAN_MS = 10000u`, `PK_RECONNECT_COMFORT_TOTAL_MS = 20000u`) are identical.
- **Session crypto, connection parameter update, NVS, diagnostics, and main loop**: `pk_session.c`, `pk_proto_tx.c`, `maybe_update_ble_conn_params()` (`1500u` wait after `s_conn_ready_ms`), `port_nvs.c`, `diag_log.c`, `main.c`, and `sdkconfig.defaults` are identical.
- **Shared post-pair scan restart in both trees**: right after `pk_app_pair_verify()` calls `pk_app_pair_release_radio()` -> `connect_once(app->vehicle, PK_RECONNECT_SCAN_MS)` (`pk_pair.c:76`), `poll_selected_vehicle_scan()` (`port_ble.c:2254-2267`) observes `app->vehicle != s_last_observed_vehicle` and calls `pk_app_start_reconnect(app, false)` -> `pk_app_reconnect_attempt()` -> `radio_connect_once()`, which cancels and immediately restarts `ble_gap_disc`. Because this occurs identically in both `ac272e89` and `6fd63d9`, it does not differentiate BASIC from Pro.

### 3.2 Actual BLE/Session Code Differences Between `ac272e89` and `6fd63d9`

The only BLE/session differences between `ac272e89` and `6fd63d9` come from `ac272e89`'s Category-1 VCSEC-session readiness gating (`fix/connect-ready-gating`) and Pro's Item 17 (`charge_port`/`sentry` state parsing):

1. **Immediate post-pair reconnect (`ks->vcsec.valid == true`)**:
   During `pk_app_pair_verify()`, `nvs_port_prepare()` (`main/port_nvs.c:571`) snapshots `s_tx.new_key = s_keys[PK_VEHICLE_PAIR_CANDIDATE]` and `nvs_port_commit()` (`main/port_nvs.c:667`) copies it into `s_keys[new_slot]`, preserving `vcsec.valid == true` in RAM. Therefore, when slot 0 connects on the same boot, [`handle_ble_connected_event()`](../../main/port_ble.c#L2187-L2201) takes the `if (ks && ks->vcsec.valid)` branch in both `ac272e89` and `6fd63d9`: both call `pk_app_set_connected(app, true)` and `start_background_status_probe()` in the same event handler (only their internal call order differs, 0 ms timing impact).
2. **Cold boot or cleared session (`ks->vcsec.valid == false`)**:
   `6fd63d9` calls `pk_app_set_connected(app, true)` unconditionally at the end of `handle_ble_connected_event()`, before VCSEC `SessionInfo` completes. `ac272e89` instead calls `request_session_if_idle(slot, PK_PROTO_DOMAIN_VEHICLE_SECURITY)` (`main/port_ble.c:2199`) and defers `pk_app_set_connected(app, true)` until [`apply_rx_session_info()`](../../main/port_ble.c#L1802-L1812) validates VCSEC `SessionInfo(STATUS_OK)`. On a healthy link, that adds one VCSEC `SessionInfo` round-trip (hundreds of milliseconds), not ~36 s (`45 s - 8.7 s`). Furthermore, if that single `SessionInfo` request receives no valid reply, neither `ac272e89` nor `6fd63d9` runs a periodic VCSEC `SessionInfo` retry timer on an already-connected saved slot (`poll_vcsec_reconcile()` requires `app->connected && ks->vcsec.valid`), so `ac272e89` would stay `!app->connected` until link disconnect rather than completing at ~45 s.
3. **Other differences**: `radio_has_session()`, `radio_can_handshake_on_demand()`, `PK_ERR_WAIT_SESSION`, `pk_app_apply_vcsec_charge_port()`, UI layout/fonts, dead-symbol removal, and Item-17 state rules do not execute during pairing or initial VCSEC session establishment.

### 3.3 Log Availability

There are no captured `bblog` dumps (`diag: rec ...`) or serial logs in the repository for either the ~45 s BASIC run or the ~8.7 s Pro run.

### 3.4 Verdict: No Speculative Code Change

Because all pairing, scanning, GATT, session-crypto, reconnect, and connection-parameter-update paths are identical between `ac272e89` and `6fd63d9`, and the `ac272e89` VCSEC-session readiness gate accounts for at most one `SessionInfo` RTT when `!ks->vcsec.valid` (and 0 ms immediately post-pair when `ks->vcsec.valid == true`), the source tree plus absent logs cannot establish why the black-box BASIC run took ~45 s vs Pro ~8.7 s.

Accordingly, no firmware behavior is changed here: `promote_candidate` is not added, `poll_pair_step3_status()` / `last_approval_probe_ms` is not altered, `maybe_update_ble_conn_params()` (1500 ms wait) is not altered, and the Category-1 readiness contract from `ac272e89` is preserved intact.

---

## 4. Open Questions Required Before Any Targeted Code Change

1. **Paired black-box logs (`bblog` + serial timestamps)**: Capture the full `diag: rec ...` sequence (`DIAG_BOOT`, `DIAG_SCAN`, `DIAG_CONN`, `DIAG_MTU`, `DIAG_SESSION_FAIL`, `DIAG_SESSION`, `DIAG_DISC`, `DIAG_FAULT`, `DIAG_TX_FAIL`) with `uptime_ms` and serial timestamps from both the ~45 s BASIC run and the ~8.7 s Pro run, along with the exact start and end events used to define "first session".
2. **Phase breakdown of the ~36 s delta**: Identify from those logs which interval differed:
   - Step 3 NFC-tap / whitelist propagation (`DIAG_SESSION_FAIL` every 2000 ms up to `PK_PAIR_APPROVAL_MS = 60000` ms);
   - Post-`DISC(22)` scan and reconnect (`PK_RECONNECT_SCAN_MS = 10000` ms windows against Tesla ~9 s sporadic advertising, including multi-attempt gaps);
   - Vehicle-side session fault/resync after reconnecting with inherited `ks->vcsec`; or
   - Cold-boot `!ks->vcsec.valid` handshake loss/retry.
3. **Exact tested BASIC commit**: Confirm whether the ~45 s observation was captured on `ac272e89bddfa8b1d707e3b4fb457f9a3ffbe9ec` or an earlier BASIC commit.
4. **Diagnostic granularity**: After inspecting the real logs, decide whether a separate, scoped diagnostic enhancement is needed on `ac272e89` to record `fail_reason` and `Signatures_SessionInfo.status` inside `DIAG_SESSION_FAIL` (`code`/`aux`).
