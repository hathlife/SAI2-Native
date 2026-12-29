"""Static invariants for PE-fingerprinted SAI2 capability profiles."""

from __future__ import annotations

import json
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PROFILES = REPO / "apps" / "sai2" / "profiles"


class SflProfileTests(unittest.TestCase):
    def test_sfl_layout_contract_stays_app_owned(self) -> None:
        runtime_boundary = (REPO / "runtime" / "include" / "application_runtime.hpp").read_text(
            encoding="utf8"
        )
        app_header = (REPO / "apps" / "sai2" / "sai2_sfl_layout.hpp").read_text(encoding="utf8")
        self.assertNotIn("SflWindowInfoLayout", runtime_boundary)
        self.assertNotIn("sfl_window_info_layout", runtime_boundary)
        self.assertNotIn("sfl_wininfo_flags_offset", runtime_boundary)
        self.assertNotIn("sfl_wininfo_fullscreen_offset", runtime_boundary)
        self.assertNotIn("evaluate_sai2_sfl_fullscreen_stage2", runtime_boundary)
        self.assertNotIn("SflMenuLayout", runtime_boundary)
        self.assertNotIn("sfl_menu_layout", runtime_boundary)
        self.assertNotIn("sfl_other_menu_id", runtime_boundary)
        self.assertIn("struct SflWindowInfoLayout", app_header)
        self.assertIn("get_sai2_sfl_window_info_layout", app_header)
        self.assertIn("evaluate_sai2_sfl_fullscreen_stage2", app_header)
        self.assertIn("struct SflMenuLayout", app_header)
        self.assertIn("get_sai2_sfl_menu_layout", app_header)

    def test_every_supported_profile_has_the_validated_sfl_layout(self) -> None:
        files = sorted(PROFILES.glob("sai2_*.json"))
        self.assertGreaterEqual(len(files), 2)
        for path in files:
            with self.subTest(profile=path.name):
                profile = json.loads(path.read_text(encoding="utf8"))
                self.assertEqual(profile["schema_version"], 2)
                self.assertEqual(profile["sfl_layout_supported"], "1")
                self.assertEqual(profile["sfl_wininfo_style_offset"], "0xc0")
                self.assertEqual(profile["sfl_caption_box_mask"], "0x00030000")
                self.assertEqual(profile["sfl_placement_mask"], "0x21000000")
                self.assertEqual(profile["sfl_wininfo_flags_offset"], "0xdc")
                self.assertEqual(profile["sfl_wininfo_fullscreen_flag_mask"], "0x02")
                self.assertEqual(profile["sfl_wininfo_fullscreen_offset"], "0xe2")
                other_id = int(profile["sfl_other_menu_id"], 0)
                self.assertGreaterEqual(other_id, 0x20000)
                self.assertLessEqual(other_id, 0x27FFF)

    def test_known_profile_fingerprints_are_distinct_and_named_by_timestamp(self) -> None:
        expected = {
            "sai2_6b1540f5.json": ("0x6b1540f5", "0x00534000", "0x200a8", "0x488d40"),
            "sai2_6b28887b.json": ("0x6b28887b", "0x00536000", "0x200aa", "0x48ae40"),
        }
        for filename, (timestamp, size_of_image, other_menu_id, builtin_table_rva) in expected.items():
            profile = json.loads((PROFILES / filename).read_text(encoding="utf8"))
            self.assertEqual(profile["pe_timestamp"], timestamp)
            self.assertEqual(profile["size_of_image"], size_of_image)
            self.assertEqual(profile["sfl_other_menu_id"], other_menu_id)
            self.assertEqual(profile["text_tool_semantic_supported"], "1")
            self.assertEqual(profile["text_tool_builtin_table_rva"], builtin_table_rva)
            self.assertEqual(profile["text_tool_builtin_count"], "10")
            self.assertEqual(profile["text_tool_type_offset"], "0x1c")
            self.assertEqual(profile["text_tool_type_id"], "5")
            self.assertEqual(profile["text_tool_name"], "newtext")
            self.assertEqual(len(profile["sha256"]), 64)

    def test_text_tool_semantic_layout_stays_app_owned(self) -> None:
        runtime_boundary = (REPO / "runtime" / "include" / "application_runtime.hpp").read_text(
            encoding="utf8"
        )
        self.assertNotIn("TextToolSemanticLayout", runtime_boundary)
        self.assertNotIn("text_tool_builtin_table_rva", runtime_boundary)

    def test_host_menu_strings_exist_in_all_four_locales(self) -> None:
        required_keys = (
            "recomp_hud_hide_bar",
            "recomp_menu_ime",
            "recomp_menu_language",
            "recomp_menu_diag",
            "recomp_menu_show_top_toolbar",
            "recomp_restore_toolbar_title",
            "recomp_restore_toolbar_message",
            "recomp_toast_fullscreen_mode2_hint",
        )
        res_root = REPO / "android" / "app" / "src" / "main" / "res"
        for values_dir in ("values", "values-ja", "values-zh-rCN", "values-zh-rTW"):
            xml_text = (res_root / values_dir / "strings_recomp.xml").read_text(encoding="utf8")
            for key in required_keys:
                with self.subTest(locale=values_dir, key=key):
                    self.assertIn(f'name="{key}"', xml_text)

    def test_recomp_native_bridge_external_funs_have_jvmstatic(self) -> None:
        bridge = (
            REPO
            / "android"
            / "app"
            / "src"
            / "main"
            / "kotlin"
            / "com"
            / "recomp"
            / "host"
            / "RecompNativeBridge.kt"
        ).read_text(encoding="utf8")
        lines = bridge.splitlines()
        for idx, line in enumerate(lines):
            if "external fun " in line:
                prev = lines[idx - 1].strip() if idx > 0 else ""
                with self.subTest(line=line.strip()):
                    self.assertEqual(prev, "@JvmStatic")

    def test_android_kotlin_host_layer_has_no_sai2_coupling(self) -> None:
        host_dir = REPO / "android" / "app" / "src" / "main" / "kotlin" / "com" / "recomp" / "host"
        sai2_kotlin_dir = REPO / "apps" / "sai2" / "android" / "kotlin" / "com" / "recomp" / "host" / "sai2"
        manifest = json.loads((REPO / "apps" / "sai2" / "manifest.json").read_text(encoding="utf8"))

        self.assertEqual(manifest["android"]["kotlinSrcDir"], "android/kotlin")
        self.assertEqual(
            manifest["android"]["hostAdapterClass"],
            "com.recomp.host.sai2.Sai2TargetHostAdapter",
        )
        self.assertFalse(
            (host_dir / "StylusSlotOverrideSettings.kt").exists(),
            "StylusSlotOverrideSettings.kt must live under apps/sai2/android/kotlin/",
        )
        for expected_file in (
            "Sai2TargetHostAdapter.kt",
            "Sai2CertificateManager.kt",
            "Sai2StylusSlotOverrideUi.kt",
            "StylusSlotOverrideSettings.kt",
        ):
            self.assertTrue(
                (sai2_kotlin_dir / expected_file).is_file(),
                f"Missing isolated SAI2 Kotlin file: {expected_file}",
            )

        forbidden_tokens = (
            "sai2.exe",
            "librecomp_sai2.so",
            "PaintTool SAI",
            ".slc",
            "StylusSlotOverride",
            "sai2/i18n",
            "sai2_zh_cn.lpk",
            "sai2_zh_tw.lpk",
            "nativeLoadRealSai2",
            "nativeLaunchRealSai2Entry",
            "nativeGetSai2LifecycleState",
            "nativeIsSai2TextToolActive",
            "nativeSetStylusSlotOverride",
            "nativeGetStylusSlotOverrideState",
            "com.recomp.host.sai2",
            "Sai2TargetHostAdapter",
            "ACTION_CERTIFICATE",
            "ACTION_RESTART_SAI2",
            "REQ_IMPORT_CERTIFICATE",
        )
        generic_host_files = (
            "RecompGameActivity.kt",
            "RecompTargetHostAdapter.kt",
            "SafDialogBridge.kt",
            "LocaleShellController.kt",
            "HostChromeSettings.kt",
        )
        for filename in generic_host_files:
            content = (host_dir / filename).read_text(encoding="utf8")
            for token in forbidden_tokens:
                with self.subTest(file=filename, token=token):
                    self.assertNotIn(token, content)


if __name__ == "__main__":
    unittest.main()
