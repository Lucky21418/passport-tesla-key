#!/usr/bin/env python3
"""Static contracts for the deep-sleep key-wake guard wiring in main.c."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]


def read(relative_path: str) -> str:
    return (ROOT / relative_path).read_text(encoding="utf-8")


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\b{re.escape(name)}\s*\([^;]*?\)\s*\{{", source)
    if not match:
        raise AssertionError(f"function not found: {name}")
    start = match.end() - 1
    depth = 0
    for index in range(start, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start + 1:index]
    raise AssertionError(f"function is unterminated: {name}")


class KeyWakeGuardWiringTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.main = read("main/main.c")

    def test_wake_guard_gates_button_polling_in_main_loop(self) -> None:
        self.assertIn("bsp_button_init(NULL, NULL)", self.main)
        guard_body = function_body(self.main, "poll_key_wake_guard")
        self.assertIn("key_guard_consume(", guard_body)
        self.assertIn("app_ports_pop_button_sample(", guard_body)
        self.assertLess(guard_body.index("app_ports_pop_button_sample("),
                        guard_body.index("bsp_button_read_mv("))
        main_body = function_body(self.main, "app_main")
        self.assertLess(main_body.index("poll_key_wake_guard()"),
                        main_body.index("pk_btn_adapter_feed_mv("))

    def test_unknown_lock_state_main_ui_copy(self) -> None:
        ui = read("main/app_ui.c")
        pages = read("main/app_ui_pages.c")
        footer_body = function_body(ui, "footer_for_main")
        self.assertIn("PK_ACTION_VCSEC_GET_STATUS_ONCE", footer_body)
        self.assertLess(footer_body.index("PK_ACTION_VCSEC_GET_STATUS_ONCE"),
                        footer_body.index("!pk_app_parked("))
        self.assertIn("● 查锁态", footer_body)
        self.assertIn("锁态未确认", footer_body)

        main_page = function_body(pages, "app_ui_render_page_main")
        self.assertIn("PK_ACTION_VCSEC_GET_STATUS_ONCE", main_page)
        branch = main_page[main_page.index("PK_ACTION_VCSEC_GET_STATUS_ONCE"):]
        branch = branch[:branch.index("} else {")]
        self.assertIn("锁态未确认", branch)
        self.assertIn("查锁态", branch)
        self.assertIn("pk_copy_unknown_lock_subtitle(app->message)", branch)
        self.assertNotIn("闭锁", branch)
        self.assertNotIn("锁车", branch)

        copy_src = read("components/tesla_key/src/pk_copy.c")
        m = re.search(r'\[PK_MSG_RECONNECTED\]\s*=\s*"([^"]+)"', copy_src)
        self.assertIsNotNone(m)
        self.assertIn("查锁态", m.group(1))
        self.assertNotIn("锁车", m.group(1))
        self.assertNotIn("闭锁", m.group(1))

    def test_pro_low_severity_main_ui_and_footer_honesty(self) -> None:
        ui = read("main/app_ui.c")
        pages = read("main/app_ui_pages.c")

        main_page = function_body(pages, "app_ui_render_page_main")
        no_veh = main_page[main_page.index("app->vehicle == PK_VEHICLE_NONE"):]
        no_veh = no_veh[:no_veh.index("if (!app->connected)")]
        self.assertNotIn("前备箱", no_veh)
        self.assertNotIn("后备箱", no_veh)
        self.assertIn("不可用", no_veh)
        self.assertIn("进入车辆列表", no_veh)

        unconn = main_page[main_page.index("if (!app->connected)"):]
        unconn = unconn[:unconn.index("if (app->moving)")]
        self.assertNotIn("前备箱", unconn)
        self.assertNotIn("后备箱", unconn)
        self.assertIn("不可用", unconn)
        self.assertIn("重新连接", unconn)

        util = read("components/tesla_key/src/pk_util.c")
        self.assertIn("PK_PAGE_OFFLINE", ui)
        self.assertIn("pk_app_offline_footer_spec()", ui)
        self.assertIn("▲ 闪灯", util)
        self.assertIn("● 重连", util)
        self.assertIn("长▼ 鸣笛", util)

        footer_body = function_body(ui, "footer_for_main")
        self.assertIn("pk_app_known_motion(app)", footer_body)
        km_branch = footer_body[footer_body.index("if (known_motion)"):]
        km_branch = km_branch[:km_branch.index("prim = pk_app_primary(app);")]
        self.assertNotIn("长按●设置", km_branch)

        unparked = footer_body[footer_body.index("if (!pk_app_parked(app))"):]
        unparked = unparked[:unparked.index("if (prim == PK_ACTION_UNLOCK)",
                                           unparked.index("}") + 1)]
        self.assertIn("prim == PK_ACTION_UNLOCK", unparked)
        self.assertIn("● 开锁", unparked)
        self.assertIn("▲ 不可用", unparked)
        self.assertIn("▼ 不可用", unparked)

    def test_offline_page_body_and_footer_single_source(self) -> None:
        ui = read("main/app_ui.c")
        pages = read("main/app_ui_pages.c")
        util = read("components/tesla_key/src/pk_util.c")

        footer_body = function_body(ui, "footer_for_page")
        self.assertIn("case PK_PAGE_OFFLINE:", footer_body)
        self.assertIn("pk_app_offline_footer_spec()", footer_body)
        static_table = re.search(r"k_static_footers\[\]\s*=\s*\{(.*?)\};", footer_body, re.S)
        self.assertIsNotNone(static_table)
        self.assertNotIn("PK_PAGE_OFFLINE", static_table.group(1))

        offline_body = function_body(pages, "app_ui_render_page_offline")
        self.assertIn("pk_app_offline_body_spec()", offline_body)
        self.assertIn("spec->top", offline_body)
        self.assertIn("spec->mid", offline_body)
        self.assertIn("spec->bot", offline_body)
        self.assertIn("spec->top.enabled ? spec->top.gesture : NULL", offline_body)
        self.assertIn("spec->bot.enabled ? spec->bot.gesture : NULL", offline_body)
        self.assertIn("spec->mid.active_hint", offline_body)
        for forbidden in ("寻车闪灯", "重新连接", "寻车鸣笛", "前备箱", "后备箱", "正在有界扫描..."):
            self.assertNotIn(forbidden, offline_body)

        spec_fn = function_body(util, "pk_app_offline_body_spec")
        self.assertIn("PK_ACTION_FLASH", spec_fn)
        self.assertIn("PK_ACTION_HONK", spec_fn)
        self.assertIn("寻车闪灯", spec_fn)
        self.assertIn("寻车鸣笛", spec_fn)
        self.assertNotIn("前备箱", spec_fn)
        self.assertNotIn("后备箱", spec_fn)

    def test_remaining_identified_copy_pro(self) -> None:
        copy_src = read("components/tesla_key/src/pk_copy.c")
        keys_src = read("components/tesla_key/src/pk_keys.c")
        pages = read("main/app_ui_pages.c")

        m_low = re.search(r'\[PK_MSG_LOW_BATT\]\s*=\s*"([^"]+)"', copy_src)
        self.assertIsNotNone(m_low)
        self.assertEqual(m_low.group(1), "本机电量低，请充电，仍可锁车／开锁")
        self.assertNotIn("启动", m_low.group(1))

        m_horn = re.search(r'\[PK_MSG_HOLD_HORN\]\s*=\s*"([^"]+)"', copy_src)
        self.assertIsNotNone(m_horn)
        self.assertIn("长按", m_horn.group(1))
        self.assertIn("1.2s", m_horn.group(1))

        m_hold = re.search(r'\[PK_MSG_HOLD_DANGER\]\s*=\s*"([^"]+)"', copy_src)
        self.assertIsNotNone(m_hold)
        self.assertEqual(m_hold.group(1), "长按执行")

        self.assertEqual(keys_src.count("PK_MSG_HOLD_HORN"), 3)

        main_page = function_body(pages, "app_ui_render_page_main")
        self.assertIn("本机电量低，请充电，仍可闭锁", main_page)
        self.assertNotIn("启动", main_page)

        fmt_val = function_body(pages, "format_setting_val")
        sentry_blk = fmt_val[fmt_val.index("case PK_SETTING_SENTRY:"):fmt_val.index("case PK_SETTING_PORT:")]
        port_blk = fmt_val[fmt_val.index("case PK_SETTING_PORT:"):fmt_val.index("case PK_SETTING_LOGS:")]
        self.assertIn('"状态未知"', sentry_blk)
        self.assertIn('"状态未知"', port_blk)
        self.assertNotIn("状态未读取", pages)

    def test_home_incremental_update_wiring(self) -> None:
        ui = read("main/app_ui.c")
        pages = read("main/app_ui_pages.c")

        clean_body = function_body(ui, "ui_clean_body")
        self.assertIn("s_ctx.main_rendered = false", clean_body)
        self.assertIn("s_ctx.main_glance_sub = NULL", clean_body)

        update_body = function_body(ui, "app_ui_update")
        self.assertIn("try_update_main_incremental(app)", update_body)
        self.assertLess(update_body.index("try_update_main_incremental(app)"),
                        update_body.rindex("ui_clean_body()"))

        inc_body = function_body(ui, "try_update_main_incremental")
        self.assertIn("app->page != PK_PAGE_MAIN", inc_body)
        self.assertIn("app_ui_main_glance_spec(app, &want)", inc_body)
        self.assertIn("update_icon(", inc_body)
        self.assertIn("lv_label_set_text(s_ctx.main_glance_title", inc_body)
        self.assertIn("lv_label_set_text(s_ctx.main_glance_sub", inc_body)

        main_page = function_body(pages, "app_ui_render_page_main")
        self.assertIn("main_record_glance(", main_page)


if __name__ == "__main__":
    unittest.main()
