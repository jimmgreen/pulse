from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]


def source(path):
    return (ROOT / path).read_text(encoding="utf-8")


class PhoneLinkUiContract(unittest.TestCase):
    def test_score_is_the_only_mobile_action_in_main_chrome(self):
        renderer = source("src/ui/ui_renderer.cpp")
        self.assertEqual(renderer.count("HitTestResult::PhoneLinkScore"), 1)
        self.assertIn("HitTestResult::PhoneLinkScore", source("src/ui/ui_hit_test.cpp"))
        self.assertNotIn("PhoneLinkSend", renderer)
        self.assertIn("PhoneLinkShowScore", source("src/app/app_input.cpp"))

    def test_file_action_uses_same_selection_at_invocation(self):
        commands = source("src/app/app_commands.cpp")
        menu = commands.split("void ShowItemContextMenu", 1)[1].split("namespace {", 1)[0]
        self.assertIn("PhoneLinkFileSelection(s)", menu)
        self.assertIn("!phone_paths.empty()", menu)
        self.assertIn("PhoneLinkSendFiles(s, phone_paths)", menu)
        ui = source("src/app/phone_link_ui.cpp")
        self.assertIn("if (!s.appPrefs.phone_link_enabled)", ui)
        self.assertIn("EntryFullPath(*tab, index)", ui)
        self.assertIn("entry.is_dir", ui)

    def test_settings_has_guarded_page_and_private_data_defaults(self):
        self.assertIn("kSettingsPagePhoneLink", source("src/ui/ui_renderer_internal.h"))
        settings = source("src/app/settings_controller.cpp")
        self.assertRegex(settings, re.compile(r'#ifdef PULSE_WITH_PHONE_LINK\s+if \(name == L"phone-link"\)', re.M))
        self.assertIn("bool phone_link_enabled = false", source("src/app/app_prefs.h"))
        ui = source("src/app/phone_link_ui.cpp")
        self.assertIn("require_existing_state = !", ui)
        self.assertIn('Command("set_clipboard")', ui)
        self.assertIn('find("matrix")', source("src/app/phone_link_ui_model.h"))

    def test_only_main_window_pumps_lifecycle_and_routes_incoming(self):
        main = source("src/app/app_main.cpp")
        self.assertIn("PhoneLinkTick(*s)", main)
        self.assertIn("NIN_BALLOONUSERCLICK", main)
        self.assertIn("PhoneLinkOpenOffer(*s)", main)
        self.assertIn("PhoneLinkStop()", main)
        for host in ("src/app/picker_host_mode.cpp", "src/app/host_window.cpp"):
            self.assertNotIn("PhoneLinkTick", source(host))

    def test_phone_link_uses_the_native_settings_tab(self):
        app = source("src/app/phone_link_ui.cpp")
        self.assertNotIn("DialogBoxIndirectParamW", app)
        self.assertNotIn("OpenPanel(", app)
        self.assertIn("FillPhoneLinkSettings", source("src/app/app_runtime.cpp"))
        self.assertIn("LayoutPhoneLinkSettings", source("src/ui/ui_settings_layout.cpp"))
        self.assertIn("DrawPhoneLinkSettings", source("src/ui/ui_settings_view.cpp"))
        self.assertIn("HitPhoneLinkSettings", source("src/ui/ui_hit_test.cpp"))
        offer = app.split("void PhoneLinkOpenOffer", 1)[1].split("void PhoneLinkDismissTrayOffer", 1)[0]
        self.assertIn("OpenPhoneLinkSettings(s)", offer)
        opener = app.split("void OpenPhoneLinkSettings", 1)[1].split("bool SavePhoneLinkSettings", 1)[0]
        self.assertIn("OpenSettingsTab(s, ui::kSettingsPagePhoneLink)", opener)
        self.assertIn("PhoneLinkTransferOffset", offer)


if __name__ == "__main__":
    unittest.main()
