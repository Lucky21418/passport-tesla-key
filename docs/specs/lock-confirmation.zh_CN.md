[English](lock-confirmation.md) · **简体中文**

# LOCK-CONFIRMATION 合同（官方基础版第 3 类移植到 Pro）

- 基线（Pro）：`6988c4b7ecd9e2ccd7096b30c916c243263da810`（`fix/session-fail-disc-attribution-duration-pro`）
- 官方基础版对照：`5c7b39bbea0e46d2b7181d90414531bb1672cd22`（`fix/lock-confirmation-busy-gate`）
- 范围：官方基础版第 3 类移植——核验不占发令门闩（`app->busy`），核验期内再次发令须先取消在途观测、作废旧事务、重跑全部安全门并串行发送。

---

## 1. 两阶段分离：命令发送窗口 vs. 核验观测窗口

命令后锁态核验（`PK_PENDING_LOCK_VERIFY` 与 `PK_PENDING_UNLOCK_VERIFY`）分为两个职责与门闩所有权完全分离的阶段：

1. **命令发送窗口（`PK_PENDING_COMMAND`、`PK_PENDING_QUALIFICATION`、`PK_PENDING_WAKE_THEN`）**：
   - 占用发令门闩（`app->busy == true`）。
   - 该窗口内任何再按或叠加车控意图必须继续拒收（`PK_MSG_BUSY_NO_QUEUE`）。
   - 不排队、不覆盖在途命令事务、不自动补发。

2. **核验观测窗口（`PK_PENDING_LOCK_VERIFY`、`PK_PENDING_UNLOCK_VERIFY`）**：
   - 仅在上一条 `PK_ACTION_LOCK` 或 `PK_ACTION_UNLOCK` 命令已达终态（`PK_CMD_RESULT_ACCEPTED`、`PK_CMD_RESULT_REJECTED`、`PK_CMD_RESULT_UNCONFIRMED` 或已连接态命令超时），且后续只读 `PK_ACTION_VCSEC_GET_STATUS_ONCE`（`PK_LOCK_VERIFY_MS = 3000 ms`）尚未更新观察结果期间进入。
   - **不占用发令门闩（`app->busy == false`）**。
   - 不乐观翻转 `app->vcsec_lock_state`，不伪造 `app->vcsec_status_valid`。
   - 在完成、超时、断连或被取消前，仍通过 `app->has_pending == true` 禁止深睡。

*（注：Pro 第 5 类的后台静默跟读探针 `PK_PENDING_STATUS` 且 `app->status_silent == true` 仍保持不占 `app->busy` 的现有行为；非静默 `PK_PENDING_STATUS` 仍拒收车控命令提交。）*

---

## 2. 核验期可再发的显式合同边界

1. **边界 1 — 命令发送窗口内再按仍拒收**：
   - 只要命令仍处于 `PK_PENDING_COMMAND`（包括核验期串行再发刚刚开启的新命令发送窗口），再按必须继续拒收（`PK_MSG_BUSY_NO_QUEUE`）。

2. **边界 2 — 取消在途观测、作废旧事务、重跑安全门后串行再发**：
   - 当用户在 `PK_PENDING_LOCK_VERIFY` 或 `PK_PENDING_UNLOCK_VERIFY` 期间发起新命令：
     1. **先重跑安全门**：在替代在途核验之前，必须先重跑 `pk_app_guard()`（含 `D07`–`D09`、连接/配对检查、行驶禁止、`PK_ACTION_UNLOCK` 资格、驻车新鲜度与先查后行资格门、功能能力/充电枪/洗车模式/空调前置检查）。若安全门拒收，则不发令、直接返回 `false`，且保留当前核验继续等待。
     2. **取消在途观测并作废旧事务**：调用 `pk_ble_invalidate_in_flight(app)`（执行 `cancel(verify_txn_id)` 与 `cancel(0)`），清空核验挂起态（`has_pending = false`、`lock_fsm = PK_LOCK_FSM_IDLE`），并通过 `pk_session_cancel_request()` 在 `pk_session_ctx_t` 中作废已取消事务的 `req_id` 与请求归因记录，确保旧事务的任何迟到回包、迟到 fault 或被动观察回包都不能完成新事务或回写旧核验结论。
     3. **串行再发**：分配新的 `app->serial++` 事务号，关闭发令门闩（`pk_app_set_busy(app, true)`），随后在传输层串行发送新命令（或按安全门要求进入先查后行资格读取 / 显式唤醒阶段）。

3. **边界 3 — 仅限上一命令已终态、观察尚未更新的那一次**：
   - 核验期可再发严格限定于上一条 `LOCK`/`UNLOCK` 命令已经终态、且核验观察结果尚未到达更新的那一段窗口。
   - 一旦核验观察返回并完成更新（`pk_app_lock_packet()`、`pk_app_vcsec_status()`、`pk_app_vcsec_status_observed()`）或超时，`pk_app_bump_generation()` 立即使更新前捕获的旧按键意图失效，防止观察已更新 `vcsec_lock_state` 后旧手势仍被提交。

---

## 3. 保留的安全与协议不变量

- **D07–D09、驻车资格、移动禁止、AddKey 门禁**：完整保留，核验期再发必重跑全部门禁。
- **第 1 类连接指示合同**：`app->connected` 仍严格与当前 BLE 链路上的有效 VCSEC 会话绑定。
- **第 2 类时长归因**：原样保留，不做改动。
- **不排队、不覆盖、不自动补发、不乐观翻转**：通过先显式取消并作废旧核验事务、再串行发令保持 VCSEC 单事务在途；核验超时仍不清除已确认锁态。
