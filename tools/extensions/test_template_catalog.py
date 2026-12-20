import json
from pathlib import Path
import tempfile
import unittest
import template_catalog as catalog


class TemplateCatalogTests(unittest.TestCase):
    def fixture(self, root, names):
        (root / "catalog.json").write_text(json.dumps({"formatVersion": 1, "templates": names}), encoding="utf-8")

    def test_repository_catalog_matches_all_inputs(self):
        values = catalog.all_templates()
        self.assertEqual(tuple(values), catalog.names())
        self.assertEqual(len(values), len(catalog.names()))
        self.assertIn("inspector", catalog.names())
        self.assertIn("directory-transfer", values)
        self.assertTrue(all(isinstance(value, dict) for value in values.values()))

    def test_duplicate_and_path_identifiers_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for names in (["x", "x"], ["../outside"], ["C:\\outside"], [""], ["中文"], ["x" * 65], []):
                self.fixture(root, names)
                with self.subTest(names=names), self.assertRaises(ValueError):
                    catalog.names(root)

    def test_unknown_template_never_opens_a_manifest(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root, ["valid"])
            with self.assertRaisesRegex(ValueError, "Unknown template"):
                catalog.load("../outside", root)

    def test_catalog_version_and_unknown_fields_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for value in ({"formatVersion": True, "templates": ["x"]}, {"formatVersion": 1, "templates": ["x"], "execute": True}):
                (root / "catalog.json").write_text(json.dumps(value), encoding="utf-8")
                with self.assertRaises(ValueError):
                    catalog.names(root)

    def test_duplicate_json_keys_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "catalog.json"
            path.write_text('{"formatVersion":1,"formatVersion":1,"templates":["x"]}', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Duplicate"):
                catalog.names(path.parent)

    def test_manifest_bytes_and_object_type_bounded(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root, ["x"])
            (root / "x").mkdir()
            path = root / "x/manifest.json"
            for raw in (b" " * 65537, b"[]", b'{"x":NaN}'):
                path.write_bytes(raw)
                with self.assertRaises(ValueError):
                    catalog.load("x", root)

    def test_native_discovery_rejects_corrupt_or_oversized_catalog(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = root / "sdk/native/api-catalog.json"
            path.parent.mkdir(parents=True)
            item = dict(name="pulse.test", version=1, header="include/pulse/test.h")
            for text in ('{"interfaces":[],"interfaces":[]}', " " * (1024 * 1024 + 1), "[]", "[" * 2048,
                         json.dumps(dict(interfaces=[item, item])), json.dumps(dict(interfaces=[None])),
                         json.dumps(dict(interfaces=[dict(item, operations=[{}])]))):
                path.write_text(text, encoding="utf-8")
                with self.subTest(prefix=text[:40]), self.assertRaises(ValueError):
                    catalog.capabilities(root)

    def test_version_gates_and_required_resources(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            native = root / "sdk/native"
            headers = native / "include/pulse"
            headers.mkdir(parents=True)
            for name in ("app", "workspace", "folder_compare", "archive", "messaging", "operation_queue"):
                (headers / (name + ".hpp")).touch()
            entries = [dict(name="pulse." + name, version=1, header=f"include/pulse/{name}.h")
                       for name in ("actions", "messaging", "fileops")]
            path = native / "api-catalog.json"
            path.write_text(json.dumps(dict(interfaces=entries)), encoding="utf-8")
            self.assertEqual(catalog.capabilities(root)["cppWorkflows"], [])
            for service, version in zip(entries, (3, 2, 5)):
                service["version"] = version
            path.write_text(json.dumps(dict(interfaces=entries)), encoding="utf-8")
            workflows = {item["name"]: item for item in catalog.capabilities(root)["cppWorkflows"]}
            self.assertEqual(workflows["archive-actions"]["minimumVersion"], 2)
            self.assertEqual(workflows["folder-compare"]["resources"],
                             ["context.read", "files.readCurrentDirectory", "files.readDirectory"])
            self.assertEqual([item["name"] for item in catalog.capabilities(root, keyword="operations.own")["cppWorkflows"]],
                             ["operation-queue"])
            for broken in (dict(interfaces=entries, abiVersion=False), dict(interfaces=entries, sdkPreview="bad"),
                           dict(interfaces=[dict(entries[0], operations=["view_read", "view_read"])])):
                path.write_text(json.dumps(broken), encoding="utf-8")
                with self.assertRaises(ValueError):
                    catalog.capabilities(root)

    def test_sdk_root_controls_helpers_and_samples_for_older_distributions(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            native = root / "sdk/native"
            native.mkdir(parents=True)
            service = dict(name="pulse.commands", version=1, header="include/pulse/commands.h")
            (native / "api-catalog.json").write_text(json.dumps(dict(interfaces=[service])), encoding="utf-8")
            report = catalog.capabilities(root)
            self.assertEqual(report["interfaces"][0]["version"], 1)
            self.assertEqual(report["cppWorkflows"], [])
            self.assertEqual(report["referenceSamples"], [])
            (native / "include/pulse").mkdir(parents=True)
            (native / "include/pulse/shortcut.hpp").touch()
            (native / "include/pulse/archive.hpp").touch()
            self.assertEqual([item["name"] for item in catalog.capabilities(root)["cppWorkflows"]], ["shortcut"])
            self.assertEqual(catalog.capabilities(root, keyword="archive")["interfaces"], [])


if __name__ == "__main__":
    unittest.main()
