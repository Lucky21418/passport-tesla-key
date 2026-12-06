**English** · [简体中文](lock-confirmation.zh_CN.md)

# LOCK-CONFIRMATION Contract (Pro Port of Official Basic Edition Category 3)

- Baseline (Pro): `6988c4b7ecd9e2ccd7096b30c916c243263da810` (`fix/session-fail-disc-attribution-duration-pro`)
- Official Basic Edition Reference: `5c7b39bbea0e46d2b7181d90414531bb1672cd22` (`fix/lock-confirmation-busy-gate`)
- Scope: Pro port of Category 3 — Verification does not occupy the command gate (`app->busy`), and re-issuing a command during verification cancels the in-flight observation, invalidates the old transaction, re-runs all safety gates, and sends serially.

---

## 1. Two-Phase Separation: Command Send Window vs. Verification Window

Post-command lock/unlock confirmation (`PK_PENDING_LOCK_VERIFY` and `PK_PENDING_UNLOCK_VERIFY`) is split into two distinct phases with different command-gate ownership:

1. **Command Send Window (`PK_PENDING_COMMAND`, `PK_PENDING_QUALIFICATION`, `PK_PENDING_WAKE_THEN`)**:
   - Occupies the command gate (`app->busy == true`).
   - Any overlapping command or key intent pressed during this window MUST be rejected (`PK_MSG_BUSY_NO_QUEUE`).
   - No command queuing, no overwriting of an active command transaction, and no automatic resend.

2. **Verification Observation Window (`PK_PENDING_LOCK_VERIFY`, `PK_PENDING_UNLOCK_VERIFY`)**:
   - Entered only after the prior `PK_ACTION_LOCK` or `PK_ACTION_UNLOCK` command has reached a terminal outcome (`PK_CMD_RESULT_ACCEPTED`, `PK_CMD_RESULT_REJECTED`, `PK_CMD_RESULT_UNCONFIRMED`, or connected command timeout), while the follow-up read-only `PK_ACTION_VCSEC_GET_STATUS_ONCE` (`PK_LOCK_VERIFY_MS = 3000 ms`) has not yet updated the lock observation.
   - **Does NOT occupy the command gate (`app->busy == false`)**.
   - Does NOT optimistically flip `app->vcsec_lock_state` or fabricate `app->vcsec_status_valid`.
   - Continues to veto deep sleep (`app->has_pending == true`) until completed, timed out, disconnected, or cancelled.

*(Note: Pro's Category-5 silent background follow-up status probes (`PK_PENDING_STATUS` with `app->status_silent == true`) continue to stay off `app->busy`, whereas active non-silent `PK_PENDING_STATUS` continues to reject command commits.)*

---

## 2. Explicit Contract Boundaries for Re-Issuing During Verification

1. **Boundary 1 — Command Send Window Still Rejects**:
   - Pressing again while a command is still inside `PK_PENDING_COMMAND` (including a new command just re-issued during a prior verification window) MUST still be rejected with `PK_MSG_BUSY_NO_QUEUE`.

2. **Boundary 2 — Cancel Observation, Invalidate Old Transaction, Re-Run Safety Gates, Send Serially**:
   - When a user commits a new command during `PK_PENDING_LOCK_VERIFY` or `PK_PENDING_UNLOCK_VERIFY`:
     1. **Re-run safety gates first**: `pk_app_guard()` (`D07`–`D09`, connection/pairing, moving blocks, `PK_ACTION_UNLOCK` eligibility, park freshness / check-before-act qualification, capability/cable/car-wash/climate gates) MUST run before superseding the active verification. If a safety gate rejects the new command, return `false` without sending and keep the active verification running.
     2. **Cancel the in-flight observation and invalidate the old transaction**: call `pk_ble_invalidate_in_flight(app)` (`cancel(verify_txn_id)` and `cancel(0)`), clear the active verification pending state (`has_pending = false`, `lock_fsm = PK_LOCK_FSM_IDLE`), and invalidate the cancelled request identity (`req_id` and active request attribution in `pk_session_ctx_t` via `pk_session_cancel_request()`) so no late reply, late fault, or passive observation from the cancelled transaction can complete the new transaction or surface stale verification results.
     3. **Serial re-send**: allocate a new `app->serial++` transaction ID, close the command gate (`pk_app_set_busy(app, true)`), and send the new command serially (or enter check-before-act qualification / explicit wake-then if required by the safety gate).

3. **Boundary 3 — Strictly Limited to Terminal Prior Command With Un-Updated Observation**:
   - Re-issue during verification applies only after the prior `LOCK`/`UNLOCK` command has reached a terminal state and before the verification observation updates state.
   - Once the verification observation completes (`pk_app_lock_packet()`, `pk_app_vcsec_status()`, `pk_app_vcsec_status_observed()`) or expires, `pk_app_bump_generation()` invalidates any pre-update key-down intent so a gesture captured before the state update cannot fire after the observation has already updated `vcsec_lock_state`.

---

## 3. Preserved Safety and Protocol Invariants

- **D07–D09, Park Qualification, Moving Veto, AddKey Gates**: completely unchanged and always re-evaluated on any command during verification.
- **Category-1 Connected Indicator**: `app->connected` remains strictly bound to an authenticated VCSEC session on the current BLE link.
- **Category-2 Duration Attribution**: preserved untouched.
- **No Queue, No Overwrite, No Auto-Resend, No Optimistic Flip**: single in-flight VCSEC transaction is maintained serially by explicit cancellation and invalidation before starting the new transaction; timeouts still do not clear a previously confirmed lock state.
