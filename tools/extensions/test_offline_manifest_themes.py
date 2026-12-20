"""Theme and layout packs in the offline manifest validator (contributes.themes / layouts)."""
import json
from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import offline_manifest

ROOT = Path(__file__).resolve().parents[2]


def pack(themes=None, layouts=None, native=False, category="theme"):
    root = {"apiVersion": 1, "id": "com.example.graphite", "name": "Graphite", "showcase": {"category": category}}
    contributes = {}
    if layouts is not None:
        contributes["layouts"] = layouts
    if themes is not None:
        contributes["themes"] = themes
    root["contributes"] = contributes
    if native:
        root["native"] = {"version": 1, "architecture": "windows-x64", "library": "a.dll", "sha256": "a" * 64}
    return offline_manifest.validate_manifest_bytes(json.dumps(root).encode("utf-8"))


THEME = {"id": "graphite", "name": {"zh": "石墨", "en": "Graphite"}, "base": "light", "accent": "#4A63D8",
         "light": {"background": "#EEEEF1", "text": "#1F2329", "fillHover": "#1F23290D"}}
LAYOUT = {"id": "main", "name": "Compact", "profile": {"pulseUiProfile": 1, "base": "standard"}}


ORIGINAL_30_TOKENS = (
    "background", "text", "textSecondary", "textDisabled",
    "fillHover", "fillPressed", "fillSelected", "fillSelectedInactive",
    "listSelectedStart", "listSelectedEnd", "listSelectedOutline", "fillInput",
    "fillInputHover", "fillInputFocus", "strokeCard", "strokeDivider",
    "strokeInputBottom", "surfaceTitle", "surfaceSheet", "surfaceCard",
    "surfaceFlyout", "danger", "iconFolder", "iconFile",
    "scrollbarThumb", "headerBackground", "tabBackground", "tabActiveBackground",
    "statusBackground", "addressBackground",
)

NEW_8_TOKENS = (
    "surfacePaneInactive", "fillInputDisabled", "accentHover", "accentPressed",
    "accentText", "success", "warning", "info",
)


class ThemeTokens(unittest.TestCase):
    def test_first_30_tokens_immutable_and_8_appended(self):
        self.assertEqual(len(offline_manifest.THEME_TOKENS), 38)
        self.assertEqual(offline_manifest.THEME_TOKENS[:30], ORIGINAL_30_TOKENS)
        self.assertEqual(offline_manifest.THEME_TOKENS[30:], NEW_8_TOKENS)

    def test_token_list_matches_the_host_header(self):
        header = (ROOT / "src" / "ui" / "theme_tokens.h").read_text(encoding="utf-8")
        body = header[header.index("kThemeTokenNames[] = {"):]
        body = body[:body.index("};")]
        self.assertEqual(offline_manifest.THEME_TOKENS, tuple(re.findall(r'^\s*"(\w+)",', body, re.M)))

    def test_token_list_matches_the_schema(self):
        schema = json.loads((ROOT / "schemas" / "extensions" / "manifest.schema.json").read_text(encoding="utf-8"))
        names = schema["$defs"]["themeColors"]["propertyNames"]["enum"]
        self.assertEqual(tuple(names), offline_manifest.THEME_TOKENS)

    def test_metric_bounds_match_schema_and_host_header(self):
        schema = json.loads((ROOT / "schemas" / "extensions" / "manifest.schema.json").read_text(encoding="utf-8"))
        props = schema["$defs"]["themeMetrics"]["properties"]
        self.assertEqual(set(props.keys()), set(offline_manifest.THEME_METRIC_BOUNDS.keys()))
        for name, (lo, hi) in offline_manifest.THEME_METRIC_BOUNDS.items():
            self.assertEqual(props[name]["type"], "number")
            self.assertEqual(props[name]["minimum"], lo)
            self.assertEqual(props[name]["maximum"], hi)

        header = (ROOT / "src" / "ui" / "theme_tokens.h").read_text(encoding="utf-8")
        expected_consts = {
            "radiusWindow": ("kThemeMetricRadiusWindowMin", "kThemeMetricRadiusWindowMax"),
            "radiusControl": ("kThemeMetricRadiusControlMin", "kThemeMetricRadiusControlMax"),
            "radiusFlyout": ("kThemeMetricRadiusFlyoutMin", "kThemeMetricRadiusFlyoutMax"),
            "focusRing": ("kThemeMetricFocusRingMin", "kThemeMetricFocusRingMax"),
            "scrollbarWidth": ("kThemeMetricScrollbarWidthMin", "kThemeMetricScrollbarWidthMax"),
        }
        for name, (min_sym, max_sym) in expected_consts.items():
            lo, hi = offline_manifest.THEME_METRIC_BOUNDS[name]
            self.assertRegex(header, rf"inline constexpr float {min_sym}\s*=\s*{lo}\.0f;")
            self.assertRegex(header, rf"inline constexpr float {max_sym}\s*=\s*{hi}\.0f;")


class ThemePacks(unittest.TestCase):
    def test_theme_pack_accepted(self):
        self.assertTrue(pack([THEME])["valid"])
        self.assertTrue(pack([dict(THEME, layout="main")], layouts=[LAYOUT])["valid"])

    def test_new_visual_tokens_accepted(self):
        light_new = {
            "surfacePaneInactive": "#0000009B",
            "fillInputDisabled": "#F2F5F0A6",
            "accentHover": "#106EBE",
            "accentPressed": "#005A9E",
            "accentText": "#FFFFFF",
            "success": "#0F7B0F",
            "warning": "#9D5D00",
            "info": "#005FB8",
        }
        dark_new = {
            "surfacePaneInactive": "#FFFFFFB8",
            "fillInputDisabled": "#FFFFFF0B",
            "accentHover": "#77B7F7",
            "accentPressed": "#4A90D9",
            "accentText": "#000000",
            "success": "#6CCB5F",
            "warning": "#FCE100",
            "info": "#60CDFF",
        }
        theme = {"id": "extended", "name": "Extended", "light": light_new, "dark": dark_new}
        result = pack([theme])
        self.assertTrue(result["valid"], result["error"])

    def test_invalid_themes_rejected(self):
        cases = [
            ([dict(THEME, light={"nope": "#000000"})], "unknown theme token"),
            ([dict(THEME, light={"text": "black"})], "must be #RRGGBB"),
            ([dict(THEME, light={"success": "#12345"})], "must be #RRGGBB"),
            ([dict(THEME, accent="#4A63D8FF")], "accent must be #RRGGBB"),
            ([dict(THEME, base="sepia")], "base must be"),
            ([dict(THEME, layout="missing")], "layout must name"),
            ([{"id": "bare", "name": "Bare"}], "sets an accent or colors"),
            ([{"id": "bare", "name": "Bare", "light": {}}], "sets an accent or colors"),
            ([{"id": "bare", "name": "Bare", "metrics": {}}], "sets an accent or colors"),
            ([THEME, THEME], "duplicate theme id"),
            ([dict(THEME, extra=1)], "unexpected or malformed field"),
            ([], "1-8 themes"),
        ]
        for themes, message in cases:
            result = pack(themes)
            self.assertFalse(result["valid"], message)
            self.assertIn(message, result["error"])

    def test_native_can_coexist_with_themes_and_layouts(self):
        res_theme = pack([THEME], native=True)
        self.assertTrue(res_theme["valid"], res_theme["error"])
        res_layout = pack(None, layouts=[LAYOUT], native=True, category="layout")
        self.assertTrue(res_layout["valid"], res_layout["error"])
        res_both = pack([dict(THEME, layout="main")], layouts=[LAYOUT], native=True, category="utility")
        self.assertTrue(res_both["valid"], res_both["error"])

    def test_theme_metrics_accepted(self):
        min_bounds = {
            "radiusWindow": 0,
            "radiusControl": 0,
            "radiusFlyout": 0,
            "focusRing": 1,
            "scrollbarWidth": 2,
        }
        max_bounds = {
            "radiusWindow": 24,
            "radiusControl": 16,
            "radiusFlyout": 20,
            "focusRing": 4,
            "scrollbarWidth": 12,
        }
        fractional = {
            "radiusWindow": 12.5,
            "radiusControl": 6.5,
            "focusRing": 1.5,
        }
        for metrics in (min_bounds, max_bounds, fractional, {}):
            result = pack([dict(THEME, metrics=metrics)])
            self.assertTrue(result["valid"], f"{metrics}: {result['error']}")

        metrics_only = {"id": "sharp", "name": "Sharp", "metrics": {"radiusWindow": 0, "radiusControl": 2}}
        result = pack([metrics_only])
        self.assertTrue(result["valid"], result["error"])

    def test_theme_metrics_boundary_and_type_errors_rejected(self):
        cases = [
            ({"radiusWindow": -0.1}, "radiusWindow must be a number in [0, 24]"),
            ({"radiusWindow": 24.1}, "radiusWindow must be a number in [0, 24]"),
            ({"radiusControl": -1}, "radiusControl must be a number in [0, 16]"),
            ({"radiusControl": 17}, "radiusControl must be a number in [0, 16]"),
            ({"radiusFlyout": -0.5}, "radiusFlyout must be a number in [0, 20]"),
            ({"radiusFlyout": 20.5}, "radiusFlyout must be a number in [0, 20]"),
            ({"focusRing": 0.5}, "focusRing must be a number in [1, 4]"),
            ({"focusRing": 4.5}, "focusRing must be a number in [1, 4]"),
            ({"scrollbarWidth": 1.9}, "scrollbarWidth must be a number in [2, 12]"),
            ({"scrollbarWidth": 12.1}, "scrollbarWidth must be a number in [2, 12]"),
            ({"focusRing": True}, "focusRing must be a number in [1, 4]"),
            ({"radiusControl": "8"}, "radiusControl must be a number in [0, 16]"),
            ({"unknownMetric": 4}, "expected an object containing only"),
            ([1, 2], "expected an object containing only"),
            ("bad", "expected an object containing only"),
        ]
        for metrics, message in cases:
            result = pack([dict(THEME, metrics=metrics)])
            self.assertFalse(result["valid"], f"should reject {metrics}")
            self.assertIn(message, result["error"])

    def test_layout_pack_accepted(self):
        self.assertTrue(pack(None, layouts=[LAYOUT], category="layout")["valid"])

    def test_accent_dark_and_variant_names(self):
        both = dict(THEME, base="system", accentDark="#56C7BA",
                    variantNames={"light": {"zh": "晨雾", "en": "Mist"}, "dark": "Tide"})
        self.assertTrue(pack([both])["valid"])
        no_accent = {k: v for k, v in both.items() if k != "accent"}
        cases = ((dict(both, accentDark="#56C7BA80"), "accentDark must be #RRGGBB"),
                 (no_accent, "accentDark needs accent"),
                 (dict(both, variantNames={"light": "Mist"}), "variantNames must set both"),
                 (dict(both, variantNames={"light": "Mist", "dark": "Tide", "high": "X"}), "variantNames must set both"),
                 (dict(both, variantNames={"light": {"zh": "晨雾"}, "dark": "Tide"}), "variantNames must set both"))
        for bad, message in cases:
            result = pack([bad])
            self.assertFalse(result["valid"], bad)
            self.assertIn(message, result["error"])

    def test_icon_theme_count(self):
        # One icon theme per theme in a bundle: the published official bundle has five; at most eight.
        def with_icon_themes(n):
            root = {"apiVersion": 1, "id": "com.example.graphite", "name": "Graphite", "showcase": {"category": "theme"},
                    "contributes": {"iconThemes": [{"id": f"i{k}", "name": "I", "defaultFolder": "icons/folder.svg"}
                                                   for k in range(n)]}}
            return offline_manifest.validate_manifest_bytes(json.dumps(root).encode("utf-8"))
        self.assertTrue(with_icon_themes(5)["valid"])
        self.assertTrue(with_icon_themes(8)["valid"])
        result = with_icon_themes(9)
        self.assertFalse(result["valid"])
        self.assertIn("1-8 icon themes", result["error"])

    def test_theme_appearance(self):
        look = {"contrast": "soft", "selection": "fill", "tabs": "pill", "icons": {"twoTone": False, "stroke": 1.6}}
        only = {"id": "a", "name": "Look", "appearance": look}
        self.assertTrue(pack([only])["valid"])
        self.assertTrue(pack([dict(THEME, appearance={"tabs": "line"})])["valid"])
        for bad in ({}, {"tabs": "round"}, {"contrast": 1}, {"icons": {"stroke": 3}}, {"icons": {"twoTone": 1}},
                    {"icons": {"glow": True}}, {"blur": 1}):
            self.assertFalse(pack([{"id": "a", "name": "Look", "appearance": bad}])["valid"], bad)

    def test_theme_icon_theme_reference(self):
        icons = [{"id": "files", "name": "Files", "defaultFolder": "icons/folder.svg"}]

        def with_icons(theme, icon_themes):
            root = {"apiVersion": 1, "id": "com.example.graphite", "name": "Graphite",
                    "showcase": {"category": "theme"}, "contributes": {"themes": [theme]}}
            if icon_themes is not None:
                root["contributes"]["iconThemes"] = icon_themes
            return offline_manifest.validate_manifest_bytes(json.dumps(root).encode("utf-8"))

        self.assertTrue(with_icons(dict(THEME, iconTheme="files"), icons)["valid"])
        for bad, icon_themes in (("other", icons), ("files", None), (3, icons)):
            result = with_icons(dict(THEME, iconTheme=bad), icon_themes)
            self.assertFalse(result["valid"], bad)
            self.assertIn("iconTheme must name one of contributes.iconThemes", result["error"])

    def test_glass_recipe(self):
        base = {"id": "glass", "name": "Glass"}
        def accepts(material, **other):
            return pack([dict(base, material=material, **other)])["valid"]

        # A present but empty recipe is not a theme contribution on its own.
        self.assertFalse(accepts({"glass": {}}))
        self.assertTrue(accepts({"glass": {}}, accent="#123456"))
        self.assertTrue(accepts({"effect": "liquid-glass", "glass": {}}))
        self.assertFalse(accepts({"glass": {}, "unexpected": True}))
        for style in ("clear", "balanced", "frosted", "prism"):
            self.assertTrue(accepts({"glass": {"style": style}}))
        for key, (lo, hi) in offline_manifest.THEME_GLASS_INT_BOUNDS.items():
            for value in (lo, float(hi)):
                self.assertTrue(accepts({"glass": {key: value}}), (key, value))
            for value in (lo - 1, hi + 1, lo + 0.5, False, str(lo)):
                self.assertFalse(accepts({"glass": {key: value}}), (key, value))
        for tint in ("#AABBCC", "#AABBCC80", {"light": "#ABCDEF"}, {"dark": "#01234567"}):
            self.assertTrue(accepts({"glass": {"tint": tint}}))
        for value in (1.05, 2.4):
            self.assertTrue(accepts({"glass": {"ior": value}}))
        for glass in (None, [], {"style": "bad"}, {"ior": 1.04}, {"ior": 2.41}, {"ior": True},
                      {"ior": "1.5"}, {"unknown": 0}, {"tint": {}}, {"tint": {"auto": "#AABBCC"}},
                      {"tint": {"light": "red"}}, {"tint": "#ABC"}, {"tint": "#AABBCC\n"}):
            self.assertFalse(accepts({"effect": "liquid-glass", "glass": glass}), glass)

    def test_glass_recipe_matches_schema(self):
        defs = json.loads((ROOT / "schemas/extensions/manifest.schema.json").read_text(encoding="utf-8"))["$defs"]
        material = defs["themeMaterial"]["properties"]
        self.assertEqual(set(material["effect"]["enum"]), offline_manifest.THEME_MATERIAL_EFFECTS)
        self.assertEqual(material["glass"]["$ref"], "#/$defs/themeGlass")
        glass = defs["themeGlass"]["properties"]
        self.assertFalse(defs["themeGlass"]["additionalProperties"])
        self.assertEqual(set(glass), {"style", "ior", "tint", *offline_manifest.THEME_GLASS_INT_BOUNDS})
        self.assertEqual(tuple(glass["style"]["enum"]), offline_manifest.THEME_GLASS_STYLES)
        for key, (lo, hi) in offline_manifest.THEME_GLASS_INT_BOUNDS.items():
            self.assertEqual(glass[key], {"type": "integer", "minimum": lo, "maximum": hi})
        self.assertEqual(glass["ior"], {"type": "number", "minimum": 1.05, "maximum": 2.40})

    def test_appearance_choices_match_schema(self):
        schema = json.loads((ROOT / "schemas" / "extensions" / "manifest.schema.json").read_text(encoding="utf-8"))
        props = schema["$defs"]["themeAppearance"]["properties"]
        for name, choices in offline_manifest.THEME_APPEARANCE_CHOICES.items():
            self.assertEqual(tuple(props[name]["enum"]), choices)
        self.assertEqual(props["icons"]["properties"]["stroke"]["minimum"], 1.25)
        self.assertEqual(props["icons"]["properties"]["stroke"]["maximum"], 2.25)

    def test_theme_icon_tones(self):
        tones = {"nav": "#5EA8FF", "danger": "#FF7A85"}
        self.assertTrue(pack([dict(THEME, appearance={"icons": {"tones": tones}})])["valid"])
        props = json.loads((ROOT / "schemas" / "extensions" / "manifest.schema.json").read_text(encoding="utf-8"))
        names = props["$defs"]["themeAppearance"]["properties"]["icons"]["properties"]["tones"]["properties"]
        self.assertEqual(tuple(names), offline_manifest.THEME_ICON_TONES)
        for bad in ({}, {"nav": "#5EA8FF80"}, {"nav": "blue"}, {"glow": "#5EA8FF"}, {"nav": 1}, []):
            result = pack([dict(THEME, appearance={"icons": {"tones": bad}})])
            self.assertFalse(result["valid"], bad)
            self.assertIn("icons.tones", result["error"])

    def test_layout_optional_extensions(self):
        ok = dict(LAYOUT, optionalExtensions=["com.example.git", "com.example.words"])
        self.assertTrue(pack(None, layouts=[ok], category="layout")["valid"])
        for bad in ("com.example.git", ["com.example.git", "com.example.git"], ["bad id"], [""], [3],
                    ["p%d" % i for i in range(9)]):
            result = pack(None, layouts=[dict(LAYOUT, optionalExtensions=bad)], category="layout")
            self.assertFalse(result["valid"], bad)
            self.assertIn("optionalExtensions", result["error"])
        self.assertFalse(pack(None, layouts=[dict(LAYOUT, extra=1)], category="layout")["valid"])

    def test_layout_profile_keys_match_the_host(self):
        # Every key the host reads from a profile is documented in layout-profile.schema.json, and nothing else.
        schema = json.loads((ROOT / "schemas" / "extensions" / "layout-profile.schema.json").read_text(encoding="utf-8"))
        documented = set(schema["properties"])
        source = (ROOT / "src" / "app" / "app_commands.cpp").read_text(encoding="utf-8")
        reader = source[source.index("bool ReadUiProfileInto("):]
        reader = reader[:reader.index("\n}\n")]
        apply = source[source.index("void ApplyUiProfile("):]
        apply = apply[:apply.index("\n}\n")]
        read = set(re.findall(r'L"([a-z_]+)"', reader)) | set(re.findall(r'Extract\w+\(text, L"([a-z_]+)"', apply))
        read |= {"panes"} if "UiProfilePanes(text)" in apply else set()
        read |= {"column_view"} if "UiProfileColumnView(text)" in apply else set()
        if "UiProfileGroup(text)" in apply:
            group = source[source.index("UiProfileGroup(const std::wstring& text)"):]
            group = group[:group.index("\n}\n")]
            read.update(re.findall(r'Extract\w+\(text, L"([a-z_]+)"', group))
        read |= {"pulseUiProfile", "base"}  # UiProfileBase
        self.assertEqual(documented, read)

    def test_examples_are_valid(self):
        for manifest in sorted((ROOT / "examples" / "themes").glob("*/manifest.json")):
            result = offline_manifest.validate_manifest_bytes(manifest.read_bytes())
            self.assertTrue(result["valid"], (manifest.parent.name, result["error"]))


if __name__ == "__main__":
    unittest.main()
