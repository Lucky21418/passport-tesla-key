[English](session-fail-disc-duration-attribution.md) · **简体中文**

# 首次会话耗时、SESSION_FAIL 与 DISC(22) 归因（Pro 对照基础版）

- 目标分支基线（Pro）：`43d690303b1abc7eb5c3d276e59f16da7b82fa6e`（`fix/connect-ready-gating-pro`，已接受 Pro 第 1 类修改）
- 官方基础版参考：`ac272e89bddfa8b1d707e3b4fb457f9a3ffbe9ec`（`fix/connect-ready-gating`，已接受官方基础版第 1 类修改）及 `0458888886af5453e0e907d8567e0e307773ba73`（`fix/session-fail-disc-attribution-duration`，已接受官方基础版第 2 类归因）
- 第 1 类门控前 Pro 参考：`6fd63d9ab8397cfe524ed3abd3248c994fab53d3`（`feature/tesla-key-pro`）

本记录用于在 Pro 基线 `43d690303b1abc7eb5c3d276e59f16da7b82fa6e` 上独立核实代码路径、协议状态机与仓内日志证据。由于当前源码与仓内日志均无法归因出外部黑盒现象中的首次会话耗时差（基础版约 45 秒对 Pro 约 8.7 秒），本单不猜测式修改任何固件行为。

---

## 1. 在 Pro 树（`43d6903`）上核实的 `SESSION_FAIL`（约每 2 秒一次）机制

1. [`pk_app_pair_next()`](../../components/tesla_key/src/pk_pair.c#L206-L270) 在第 2 步进入第 3 步（`L215-L250`）时绑定候选链路（`PK_VEHICLE_PAIR_CANDIDATE`）、提交 `PK_ACTION_ADDKEY`，并设置 `app->pair_step = 3` 与 `app->pair_deadline = app->now + PK_PAIR_APPROVAL_MS`（`60000u` ms，定义于 [`pk_policy.h`](../../components/tesla_key/include/pk_policy.h#L31)）。
2. `AddKey` 发出后，[`start_addkey_txn()`](../../main/port_ble.c#L859-L905)（`L899-L900`）或 [`handle_ble_connected_event()`](../../main/port_ble.c#L2154-L2208)（`L2179-L2180`）置位 `txn->addkey_transmitted = true` 并记录 `txn->last_approval_probe_ms`。
3. 主循环每次调用 `port_ble_poll()`（`main/port_ble.c:2482-2491`）都会进入 [`poll_pair_step3_status()`](../../main/port_ble.c#L2210-L2237)。当 `app->page == PK_PAGE_PAIR`、`app->pair_step == 3 && !app->approved`、`pk_time_before(now, app->pair_deadline)`、候选链路 GATT 就绪（`active_slot == PK_VEHICLE_PAIR_CANDIDATE`）且 `s_wire_txns[0].action == PK_ACTION_ADDKEY && s_wire_txns[0].addkey_transmitted` 时，该函数每 `2000u` ms 调用一次 `send_domain_session_request(PK_VEHICLE_PAIR_CANDIDATE, PK_PROTO_DOMAIN_VEHICLE_SECURITY)`（`main/port_ble.c:2222-2226`）。（进入第 4 步后，`L2227-L2236` 同样每 `2000u` ms 探测未完成的 VCSEC / Infotainment 域。）
4. 在用户刷 NFC 卡并将候选公钥写入车端白名单前，车端回复的 `Signatures.SessionInfo` 携带非 OK 状态（例如 [`signatures.pb.h`](../../components/tesla_key/proto/generated/signatures.pb.h#L37-L40) 中的 `SESSION_INFO_STATUS_KEY_NOT_ON_WHITELIST = 1`）。
5. [`handle_rx_frame()`](../../main/port_ble.c#L1850-L2077) 中，[`pk_session_accept_pre_session_pair()`](../../components/tesla_key/src/pk_session.c#L494-L535) 仅接受 `CommandStatus + WhitelistOperationStatus`（`pk_session.c:527`），因此 `SessionInfo` 会进入 `pk_proto_parse_routable()`（`main/port_ble.c:1886`）与 [`apply_rx_session_info()`](../../main/port_ble.c#L1760-L1823)（`L1896`）。
6. `apply_rx_session_info()` 调用 [`pk_session_apply()`](../../components/tesla_key/src/pk_session.c#L176-L274)（`L1787`）-> [`pk_proto_session_apply_info()`](../../components/tesla_key/src/pk_proto_tx.c#L51-L137)（`pk_session.c:250`）。`pk_proto_session_apply_info()` 在 `pk_proto_tx.c:72-75` 拒绝所有 `info.status != Signatures_Session_Info_Status_SESSION_INFO_STATUS_OK`（或公钥长度非法）的帧并返回 `false`；`pk_session_apply()` 不消费握手也不污染会话状态，直接返回 `false`（`pk_session.c:250-253`）。
7. `handle_rx_frame()` 捕获 `!session_ok && rmsg.has_session_info`，记下 `diag_event(DIAG_SESSION_FAIL, (uint8_t)rmsg.from_domain, 0, 0, 0)` 后返回（`main/port_ble.c:1896-1902`）；由于 `s_wire_txns[0]` 仍激活，第 3 步探测每 2000 ms 重复一次，直到收到 `SESSION_INFO_STATUS_OK`（或 `WhitelistOperationStatus` 成功）或配对超时。
8. 诊断字段注记：在 `43d6903` 中，`DIAG_SESSION_FAIL` 仅写入 `(dom, 0, 0, 0)`，并未在 `code`/`aux` 记录 `info.status` 或失败子原因。

---

## 2. 在 Pro 树（`43d6903`）上核实的双域成功后 `DISC(reason 22)` 归因

1. 配对第 4 步（`app->pair_step == 4`）中，当 VCSEC `SessionInfo(STATUS_OK)`（`pair_vcsec_ok = true` 并随即发起 Infotainment `SessionInfoRequest`，`main/port_ble.c:1591-1595`）与 Infotainment `SessionInfo(STATUS_OK)`（`pair_infotain_ok = true`，`L1596-L1598`）均成功后，`apply_rx_session_info()` 通过 [`advance_pairing_from_session()`](../../main/port_ble.c#L1575-L1611) 调用 `pk_app_pair_verify(app, &v)`（`main/port_ble.c:1599-L1610`）。
2. [`pk_app_pair_verify()`](../../components/tesla_key/src/pk_pair.c#L286-L352) 持久化车辆记录（`pk_pair.c:314`）、在 `!had_active_car` 时选中 `app->vehicle = new_slot`（`pk_pair.c:332-340`）、切到 `PK_PAGE_CARS`（`pk_pair.c:342`），并无条件调用 [`pk_app_pair_release_radio(app)`](../../components/tesla_key/src/pk_pair.c#L57-L79)（`pk_pair.c:346`）。
3. `pk_app_pair_release_radio()` 调用 `app->hal.ble->disconnect(app->hal.ble_ctx, PK_VEHICLE_PAIR_CANDIDATE)`（`pk_pair.c:66-68`），经 `disconnect_slot()`（`components/tesla_key/src/pk_ble_adapter.c:184-202`）进入 [`radio_disconnect()`](../../main/port_ble.c#L1162-L1194)，执行 `ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM)`（`main/port_ble.c:1188-1190`）。
4. NimBLE 随后在 [`ble_gap_event_cb()`](../../main/port_ble.c#L746-L776) 触发 `BLE_GAP_EVENT_DISCONNECT`，HCI 原因为 `0x16`（十进制 `22`，Connection Terminated By Local Host），由 `main/port_ble.c:751` 记录为 `diag_event(DIAG_DISC, 0, 0, event->disconnect.reason, 0)`。因此这次 `DISC(22)` 是**本机主动断开**，不是车端断开。
5. [`maybe_update_ble_conn_params()`](../../main/port_ble.c#L2079-L2114) 在入口 `L2088-L2091` 明确跳过 `active_slot == PK_VEHICLE_NONE || active_slot == PK_VEHICLE_PAIR_CANDIDATE`。因此 `s_conn_ready_ms` 后 `1500u` ms 的空等（`main/port_ble.c:2096-2098`）从未在候选链路上执行，也与这次 `DISC(22)` 无关。

---

## 3. 源码与状态机对照：Pro（`43d6903`）vs 基础版（`ac272e89`）首次会话耗时

外部黑盒材料：基础版首次会话约 45 秒，Pro 约 8.7 秒（仅作输入材料，不能直接当成已判明原因）。

### 3.1 双方完全一致的 BLE、配对、扫描、会话、就绪门控与计时路径

逐一比对 Pro `43d6903` 与已接受官方基础版 `ac272e89` 之间全部 41 个差异文件，下列链路在两树中**完全一致**：

- **配对与候选链路生命周期**：`port_ble_start_candidate_pairing()`、`start_addkey_txn()`、`start_pair_verify_txn()`、`poll_pair_ble_connect()`（`2000u`）、`poll_pair_step3_status()`（第 3/4 步均为 `2000u`）、`advance_pairing_from_session()`、`pk_app_pair_verify()` 与 `pk_app_pair_release_radio()` 完全一致；两者均未就地提升 `PK_VEHICLE_PAIR_CANDIDATE`，也均未在连接或换域时额外刷新 `last_approval_probe_ms`。
- **扫描、建链、GATT 与重连**：`radio_connect_once()`（`dparams.itvl = (app && app->ap) ? 0x0060 : 0x0030`、`dparams.window = 0x0030`、`PK_RECONNECT_SCAN_MS = 10000u`）、`ble_gap_connect(..., 3000, ...)`、服务/特征/CCCD 发现、`ble_gattc_exchange_mtu()`、`gatt_write_framed()`、`poll_selected_vehicle_scan()`、`pk_app_start_reconnect()`、`pk_app_reconnect_attempt()` 以及 `pk_policy.h` 全部 BLE/配对计时常量（`PK_PAIR_APPROVAL_MS = 60000u`、`PK_PAIR_VERIFY_MS = 25000u`、`PK_RECONNECT_SCAN_MS = 10000u`、`PK_RECONNECT_COMFORT_TOTAL_MS = 20000u`）完全一致。
- **两树共有的配对后扫描重启现象**：`pk_app_pair_verify()` 调用 `pk_app_pair_release_radio()` -> `connect_once(app->vehicle, PK_RECONNECT_SCAN_MS)`（`pk_pair.c:76`）后，[`poll_selected_vehicle_scan()`](../../main/port_ble.c#L2260-L2273) 会在随后轮询中发现 `app->vehicle != s_last_observed_vehicle`，并调用 `pk_app_start_reconnect(app, false)` -> `pk_app_reconnect_attempt()` -> `radio_connect_once()`，取消并立即重启 `ble_gap_disc`。该路径在 `43d6903` 与 `ac272e89` 中完全相同，不能解释 Pro 与基础版耗时差。
- **第 1 类 VCSEC 会话门控与 NVS 继承**：`43d6903`（`fix/connect-ready-gating-pro`）与 `ac272e89`（`fix/connect-ready-gating`）目前均已包含完全相同的第 1 类连接指示门控：
  - 刚配对后的同启动重连：`nvs_port_prepare()`（`main/port_nvs.c:571`）抓取 `s_tx.new_key = s_keys[PK_VEHICLE_PAIR_CANDIDATE]`，`nvs_port_commit()`（`main/port_nvs.c:667`）将其写入 `s_keys[new_slot]`，RAM 中保留 `vcsec.valid == true`；因此两树进入 [`handle_ble_connected_event()`](../../main/port_ble.c#L2193-L2207) 时都走 `if (ks && ks->vcsec.valid)` 分支（`L2195-L2201`），当场置位 `pk_app_set_connected(app, true)` 并启动 `start_background_status_probe()`。
  - 冷启动或会话清除后的连接（`!ks->vcsec.valid`）：两树均调用 `request_session_if_idle(slot, PK_PROTO_DOMAIN_VEHICLE_SECURITY)`（`L2205`），并推迟到 [`apply_rx_session_info()`](../../main/port_ble.c#L1807-L1817) 收到 VCSEC `SessionInfo(STATUS_OK)` 后再置位 `pk_app_set_connected(app, true)`。（即便对照第 1 类门控之前的 `6fd63d9`，配对后同启动重连因继承 `ks->vcsec.valid == true` 也是 0 ms 差异，冷启动 `!ks->vcsec.valid` 最多也只差 1 次数百毫秒级的 `SessionInfo` 往返，而非约 36 秒；且 `poll_vcsec_reconcile()` 在 `main/port_ble.c:2446-2480` 要求 `app->connected && ks->vcsec.valid`，两树在已连已存槽位上均无约 45 秒周期性重发 `SessionInfo` 的逻辑。）
- **会话加解密、连接参数更新、黑盒、主循环与 SDK 配置**：`pk_session.c`、`pk_proto_tx.c`、`maybe_update_ble_conn_params()`（`s_conn_ready_ms` 后 `1500u` ms 等待）、`port_nvs.c`、`diag_log.c`、`main.c` 与 `sdkconfig.defaults` 功能上完全一致。

### 3.2 `43d6903`（Pro）与 `ac272e89`（基础版）的实际代码差异

两树之间仅存在以下差异：

1. **`main/port_ble.c` 中的第 17 项 `charge_port` / `sentry` 状态更新（28 行）**：`handle_vcsec_msg()`（`L1269-L1301`）、`apply_infotain_caps()`（`L1402-L1410`）以及 `handle_rx_frame()` 观察轨（`L2039`）增加了充电口与哨兵字段更新，不参与配对或首次 VCSEC `SessionInfo` 建立。
2. **Pro 界面、按键与能力辅助逻辑**：`PK_ACTION_CHARGING_AMPS`、充电口/哨兵编辑器、`horn_confirm_armed`、`PK_PAGE_OFFLINE` 机身文案、`pk_app_request_charge_state_probe()` / `pk_app_request_closures_state_probe()`、`PK_POWER_SLEEP_HOLD_MS` 注释、字库与死符号清理，均不参与配对、扫描、GATT 建链或首次 VCSEC 握手流程。

### 3.3 仓内日志现状

仓库内没有任何来自约 45 秒基础版实测或约 8.7 秒 Pro 实测的 `bblog` 黑盒转储（`diag: rec ...`）或串口带时间戳日志。（仓内唯一提到 `bblog` 文件名的 `tests/test_tesla_key_contract.c:4685,5360` 只是 20 字节粘包单元测试向量的注释引用 `passport-pro-bblog-20261203-2137.bin`，不含配对或首次会话耗时轨迹。）

### 3.4 结论：暂不猜测式改代码

鉴于 Pro `43d6903` 与基础版 `ac272e89` 在配对、扫描、GATT、会话加解密、重连、连接参数更新以及第 1 类 VCSEC 会话门控路径上完全一致（即便对照门控前 `6fd63d9`，配对后同启动重连也差 0 ms、冷启动 `!ks->vcsec.valid` 最多差 1 次 `SessionInfo` RTT），在缺少双方成对实测日志的情况下，无法负责任地归因出约 45 秒与约 8.7 秒差距的源码机制。

因此，本分支不修改任何固件行为：不改动 `maybe_update_ble_conn_params()` 的 1.5 秒等待，不增加 `promote_candidate`，不修改 `poll_pair_step3_status()` / `last_approval_probe_ms`，也不削弱 `43d6903` 已接受的第 1 类连接指示门控合同。

---

## 4. 下刀前必须补齐的明确未决问题

1. **成对实测黑盒与串口日志**：提供基础版（约 45 秒）与 Pro（约 8.7 秒）两条链路各自的完整 `diag: rec ...` 序列（覆盖 `DIAG_BOOT`、`DIAG_SCAN`、`DIAG_CONN`、`DIAG_MTU`、`DIAG_SESSION_FAIL`、`DIAG_SESSION`、`DIAG_DISC`、`DIAG_FAULT`、`DIAG_TX_FAIL` 与 `uptime_ms`）及串口时间戳，并明确「首次会话」的起止事件口径。
2. **约 36 秒差值落点**：基于上述成对日志定位耗时差异究竟发生在哪一段：
   - 第 3 步等待刷卡与车端白名单同步（`DIAG_SESSION_FAIL` 每 `2000u` ms 一次，预算 `PK_PAIR_APPROVAL_MS = 60000u` ms）；
   - `DISC(22)` 之后的扫描重连（`PK_RECONNECT_SCAN_MS = 10000u` ms 窗口对抗特斯拉约 9 秒间歇广播及多轮间隔）；
   - 继承候选 `ks->vcsec` 重连后是否触发车端会话 `FAULT` / 重新握手；还是
   - 冷启动 `!ks->vcsec.valid` 下首包 `SessionInfo` 丢失或失败。
3. **实测构建版本确认**：确认约 45 秒与约 8.7 秒实测分别对应的精确提交 SHA（是否为 `ac272e89` / `43d6903`，还是更早的 `47fd967` / `6fd63d9`）。
4. **诊断细分需求**：拿到实测日志后再评估是否需要一个边界明确的独立诊断增强提交，将 `fail_reason` 与 `Signatures_SessionInfo.status` 写入 `DIAG_SESSION_FAIL` 的 `code`/`aux`。
