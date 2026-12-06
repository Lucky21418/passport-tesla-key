[English](session-fail-disc-duration-attribution.md) · **简体中文**

# 首次会话耗时、SESSION_FAIL 与 DISC(22) 归因证据（官方基础版 vs Pro）

- 目标分支基线：`ac272e89bddfa8b1d707e3b4fb457f9a3ffbe9ec`（已接受的第 1 类官方基础版 `fix/connect-ready-gating`）
- 只读 Pro 参考：`6fd63d9ab8397cfe524ed3abd3248c994fab53d3`（`feature/tesla-key-pro`）
- 未接受的前序尝试（非父提交，仅作只读核对边界）：`54a0b95f77032cba6c7c735ed998e1814c23c054`（`fix/session-fail-disc-attribution`）

本文档记录在 `ac272e89` 上对照源码、协议状态机、仓内日志现状及 Pro `6fd63d9` 所作的独立核实结论。由于当前源码差异与现有日志无法支撑「基础版首次会话约 45 秒 vs Pro 约 8.7 秒」的确定性机制归因，本提交不作猜测式代码修改。

---

## 1. 已在本尖独立核实的 `SESSION_FAIL`（约每 2 秒一次）归因

在 `ac272e89` 上已独立核实：

1. 在配对第 3 步（`app->page == PK_PAGE_PAIR`、`app->pair_step == 3 && !app->approved`、`s_wire_txns[0].action == PK_ACTION_ADDKEY && s_wire_txns[0].addkey_transmitted`），[`poll_pair_step3_status()`](../../main/port_ble.c#L2204-L2231) 每 `2000u` ms 调用一次 `send_domain_session_request(PK_VEHICLE_PAIR_CANDIDATE, PK_PROTO_DOMAIN_VEHICLE_SECURITY)`（`main/port_ble.c:2216-2220`）。
2. 在用户刷 NFC 卡且车端把候选公钥写入白名单前，车端回复的 `Signatures.SessionInfo` 状态不是 `OK`；[`pk_proto_session_apply_info()`](../../components/tesla_key/src/pk_proto_tx.c#L51-L75) 会拒绝所有 `info.status != Signatures_Session_Info_Status_SESSION_INFO_STATUS_OK` 的响应（如 `components/tesla_key/proto/generated/signatures.pb.h:38-39` 中定义的 `SESSION_INFO_STATUS_KEY_NOT_ON_WHITELIST = 1`）。
3. [`pk_session_apply()`](../../components/tesla_key/src/pk_session.c#L176-L253) 返回 `false`，且不消耗握手上下文、不污染已有会话状态（`components/tesla_key/src/pk_session.c:250-253`）。
4. [`handle_rx_frame()`](../../main/port_ble.c#L1890-L1897) 在 `!session_ok && rmsg.has_session_info` 时写入 `diag_event(DIAG_SESSION_FAIL, (uint8_t)rmsg.from_domain, 0, 0, 0)`；与此同时 `s_wire_txns[0]` 仍保持激活，第 3 步每 2000 ms 的探测继续运行，直到收到 `SESSION_INFO_STATUS_OK`。
5. 诊断粒度补充说明：在 `ac272e89` 上 `DIAG_SESSION_FAIL` 固定记录 `(dom, 0, 0, 0)`，尚未在 `code`/`aux` 中区分 `info.status` 或失败子原因。

---

## 2. 已在本尖独立核实的双域成功后 `DISC(reason 22)` 归因

在 `ac272e89`（且 Pro `6fd63d9` 完全一致）上已独立核实：

1. 在配对第 4 步（`app->pair_step == 4`），当 `s_wire_txns[0].pair_vcsec_ok` 与 `s_wire_txns[0].pair_infotain_ok` 均为 `true` 时，[`advance_pairing_from_session()`](../../main/port_ble.c#L1594-L1605) 调用 `pk_app_pair_verify(app, &v)`。
2. [`pk_app_pair_verify()`](../../components/tesla_key/src/pk_pair.c#L286-L352) 持久化新车辆并切换 `app->vehicle = new_slot`、`app->page = PK_PAGE_CARS`，随后无条件调用 [`pk_app_pair_release_radio(app)`](../../components/tesla_key/src/pk_pair.c#L57-L79)（`pk_pair.c:346`）。
3. `pk_app_pair_release_radio()` 调用 `app->hal.ble->disconnect(app->hal.ble_ctx, PK_VEHICLE_PAIR_CANDIDATE)`（`pk_pair.c:66-68`），经 `disconnect_slot()`（`components/tesla_key/src/pk_ble_adapter.c:184-202`）进入 [`radio_disconnect()`](../../main/port_ble.c#L1162-L1194) 并执行 `ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM)`（`main/port_ble.c:1188-1190`）。
4. NimBLE 上报 `BLE_GAP_EVENT_DISCONNECT`，其 HCI 原因为 `0x16`（十进制 `22`，Connection Terminated By Local Host），由 `main/port_ble.c:751` 记录为 `diag_event(DIAG_DISC, 0, 0, event->disconnect.reason, 0)`。这是本机主动断开，不是对端断开。
5. [`maybe_update_ble_conn_params()`](../../main/port_ble.c#L2073-L2108) 在入口处直接跳过 `active_slot == PK_VEHICLE_PAIR_CANDIDATE`（`main/port_ble.c:2082-2085`）；因此 `s_conn_ready_ms` 后 `1500u` ms 的等待（`main/port_ble.c:2090-2092`）从未作用于候选链路，也与此次 `DISC(22)` 无关。
6. 只读参考 Pro 尖 `6fd63d9` 执行完全相同的 `pk_app_pair_verify() -> pk_app_pair_release_radio() -> radio_disconnect() -> ble_gap_terminate()` 本地断开逻辑，且第 3/4 步探测间隔同样为 `2000u` ms。

---

## 3. 源码与状态机对照：基础版（`ac272e89`）vs Pro（`6fd63d9`）首次会话耗时

外部黑盒材料：基础版首次会话约 45 秒，Pro 约 8.7 秒（只能作材料，不能直接当成原因）。

### 3.1 双方完全一致的 BLE、配对、扫描、会话与计时路径

逐一比对 `ac272e89` 与 `6fd63d9` 之间全部 46 个存在差异的文件，下列链路在两树中**完全一致**：

- **配对与候选链路生命周期**：`port_ble_start_candidate_pairing()`、`start_addkey_txn()`、`start_pair_verify_txn()`、`poll_pair_ble_connect()`（`2000u`）、`poll_pair_step3_status()`（第 3/4 步均为 `2000u`）、`advance_pairing_from_session()`、`pk_app_pair_verify()` 与 `pk_app_pair_release_radio()` 完全一致；两者均未提升 `PK_VEHICLE_PAIR_CANDIDATE`，也均未在第 4 步换域或连接事件中额外刷新 `last_approval_probe_ms`。
- **扫描、建链、GATT 与重连**：`radio_connect_once()`（`dparams.itvl = (app && app->ap) ? 0x0060 : 0x0030`、`dparams.window = 0x0030`、`PK_RECONNECT_SCAN_MS = 10000u`）、`ble_gap_connect(..., 3000, ...)`、服务/特征/CCCD 发现、`ble_gattc_exchange_mtu()`、`gatt_write_framed()`、`poll_selected_vehicle_scan()`、`pk_app_start_reconnect()`、`pk_app_reconnect_attempt()` 以及 `pk_policy.h` 全部计时常量（`PK_PAIR_APPROVAL_MS = 60000u`、`PK_PAIR_VERIFY_MS = 25000u`、`PK_RECONNECT_SCAN_MS = 10000u`、`PK_RECONNECT_COMFORT_TOTAL_MS = 20000u`）完全一致。
- **会话加解密、连接参数更新、NVS、黑盒与主循环**：`pk_session.c`、`pk_proto_tx.c`、`maybe_update_ble_conn_params()`（`s_conn_ready_ms` 后 `1500u` ms 等待）、`port_nvs.c`、`diag_log.c`、`main.c` 与 `sdkconfig.defaults` 完全一致。
- **两树共有的配对后扫描重启现象**：`pk_app_pair_verify()` 调用 `pk_app_pair_release_radio()` 启动 `connect_once(app->vehicle, PK_RECONNECT_SCAN_MS)`（`pk_pair.c:76`）后，`poll_selected_vehicle_scan()`（`port_ble.c:2254-2267`）会在随后轮询中发现 `app->vehicle != s_last_observed_vehicle`，并调用 `pk_app_start_reconnect(app, false)` -> `pk_app_reconnect_attempt()` -> `radio_connect_once()`，取消并立即重启 `ble_gap_disc`。该路径在 `ac272e89` 与 `6fd63d9` 中完全相同，不能解释基础版慢于 Pro。

### 3.2 `ac272e89` 与 `6fd63d9` 在 BLE/会话路径上的实际代码差异

两树在 BLE/会话路径上仅存在 `ac272e89` 引入的第 1 类 VCSEC 会话门控（`fix/connect-ready-gating`）及 Pro 第 17 项充电口/哨兵状态解析差异：

1. **刚配对成功后的同启动重连（`ks->vcsec.valid == true`）**：
   在 `pk_app_pair_verify()` 中，`nvs_port_prepare()`（`main/port_nvs.c:571`）抓取 `s_tx.new_key = s_keys[PK_VEHICLE_PAIR_CANDIDATE]`，`nvs_port_commit()`（`main/port_nvs.c:667`）将其写入 `s_keys[new_slot]`，RAM 中保留了 `vcsec.valid == true`。因此槽位 0 重连进入 [`handle_ble_connected_event()`](../../main/port_ble.c#L2187-L2201) 时，`ac272e89` 与 `6fd63d9` 均走 `if (ks && ks->vcsec.valid)` 分支，同样在本次连接事件内调用 `pk_app_set_connected(app, true)` 与 `start_background_status_probe()`（仅调用顺序前后不同，耗时差为 0 ms）。
2. **冷启动或会话已被清除后的连接（`ks->vcsec.valid == false`）**：
   `6fd63d9` 在 `handle_ble_connected_event()` 末尾直接调用 `pk_app_set_connected(app, true)`（不等待 VCSEC `SessionInfo` 完成）；`ac272e89` 则调用 `request_session_if_idle(slot, PK_PROTO_DOMAIN_VEHICLE_SECURITY)`（`main/port_ble.c:2199`），推迟到 [`apply_rx_session_info()`](../../main/port_ble.c#L1802-L1812) 收到 VCSEC `SessionInfo(STATUS_OK)` 后再置 `pk_app_set_connected(app, true)`。在正常链路上这只相差 1 次 VCSEC `SessionInfo` 往返（数百毫秒），不足以产生约 36 秒（`45 s - 8.7 s`）的差距；且如果这次单次 `SessionInfo` 请求丢包未回，两树在已连已存槽位上均没有周期性重发 VCSEC `SessionInfo` 的定时器（`poll_vcsec_reconcile()` 要求 `app->connected && ks->vcsec.valid`），`ac272e89` 会一直保持 `!app->connected` 直到断链重连，而不是在约 45 秒完成。
3. **其余差异**：`radio_has_session()`、`radio_can_handshake_on_demand()`、`PK_ERR_WAIT_SESSION`、`pk_app_apply_vcsec_charge_port()`、UI 排版/字库、死符号清理及第 17 项状态规则，均不参与配对阶段或首次 VCSEC 会话建立的耗时路径。

### 3.3 仓内日志现状

仓库内没有任何来自约 45 秒基础版实测或约 8.7 秒 Pro 实测的 `bblog` 黑盒转储（`diag: rec ...`）或串口带时间戳日志。

### 3.4 结论：暂不猜测式改代码

鉴于 `ac272e89` 与 `6fd63d9` 在配对、扫描、GATT、会话加解密、重连及连接参数更新路径上完全一致，且 `ac272e89` 的 VCSEC 会话门控在 `!ks->vcsec.valid` 时最多只差 1 次 `SessionInfo` RTT（配对后同启动重连因继承 `ks->vcsec.valid == true` 甚至差 0 ms），在缺少双方实测日志的情况下无法负责任地归因出约 45 秒与约 8.7 秒差距的代码机制。

因此，本单严格按规则不修改固件行为：不加入候选链路提升（`promote_candidate`），不修改 `poll_pair_step3_status()` / `last_approval_probe_ms`，不修改 `maybe_update_ble_conn_params()` 的 1.5 秒等待，也不削弱已接受的 `ac272e89` 第 1 类连接指示门控合同。

---

## 4. 下刀前必须补齐的明确未决问题

1. **成对实测黑盒与串口日志**：提供基础版（约 45 秒）与 Pro（约 8.7 秒）两条链路各自的完整 `diag: rec ...`（覆盖 `DIAG_BOOT`、`DIAG_SCAN`、`DIAG_CONN`、`DIAG_MTU`、`DIAG_SESSION_FAIL`、`DIAG_SESSION`、`DIAG_DISC`、`DIAG_FAULT`、`DIAG_TX_FAIL` 与 `uptime_ms`）及串口时间戳，并明确「首次会话」的起止事件口径。
2. **约 36 秒差值落点**：基于上述日志确认耗时差异究竟落在哪一段：
   - 第 3 步等待刷卡与车端白名单同步（`DIAG_SESSION_FAIL` 每 2000 ms 一次，预算 `PK_PAIR_APPROVAL_MS = 60000` ms）；
   - `DISC(22)` 之后的扫描重连（`PK_RECONNECT_SCAN_MS = 10000` ms 窗口对抗特斯拉约 9 s 间歇广播及多轮间隔）；
   - 继承候选 `ks->vcsec` 重连后是否触发车端会话 `FAULT` / 重新握手；还是
   - 冷启动 `!ks->vcsec.valid` 下首包 `SessionInfo` 丢失或失败。
3. **实测构建版本确认**：确认约 45 秒黑盒记录对应的基础版精确提交 SHA（是 `ac272e89bddfa8b1d707e3b4fb457f9a3ffbe9ec` 还是更早提交）。
4. **诊断细分需求**：拿到实测日志后再评估是否需要一个独立、边界明确的诊断增强提交，将 `fail_reason` 与 `Signatures_SessionInfo.status` 写入 `DIAG_SESSION_FAIL` 的 `code`/`aux`。
