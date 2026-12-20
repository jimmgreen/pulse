"""Bounded template and native SDK discovery shared by the CLI and author MCP."""
import json
from pathlib import Path
import stat

DIRECTORY = Path(__file__).resolve().parents[2] / "examples/native"


def read_json(path, limit):
    with path.open("rb") as stream:
        raw = stream.read(limit + 1)
    if len(raw) > limit:
        raise ValueError("Catalog input exceeds its byte limit")

    def unique(items):
        result = {}
        for key, value in items:
            if key in result:
                raise ValueError("Duplicate catalog JSON key: " + key)
            result[key] = value
        return result

    try:
        return json.loads(raw.decode("utf-8"), object_pairs_hook=unique,
            parse_constant=lambda value: (_ for _ in ()).throw(ValueError("Invalid catalog JSON constant: " + value)))
    except RecursionError as error:
        raise ValueError("Catalog JSON is nested too deeply") from error


def names(directory=DIRECTORY):
    catalog = read_json(directory / "catalog.json", 4096)
    if not isinstance(catalog, dict) or set(catalog) != {"formatVersion", "templates"} or type(catalog["formatVersion"]) is not int or catalog["formatVersion"] != 1:
        raise ValueError("Unsupported template catalog")
    values = catalog["templates"]
    allowed = set("abcdefghijklmnopqrstuvwxyz0123456789-_")
    if not isinstance(values, list) or not 1 <= len(values) <= 32 or any(
        not isinstance(name, str) or not 1 <= len(name) <= 64 or not set(name) <= allowed for name in values):
        raise ValueError("Invalid template identifiers")
    if len(set(values)) != len(values):
        raise ValueError("Duplicate template identifiers")
    return tuple(values)


def load(name, directory=DIRECTORY):
    if name not in names(directory):
        raise ValueError("Unknown template")
    manifest = read_json(directory / name / "manifest.json", 65536)
    if not isinstance(manifest, dict):
        raise ValueError("Template manifest must be an object")
    return manifest


def all_templates(directory=DIRECTORY):
    return {name: load(name, directory) for name in names(directory)}


def _linked(path):
    return path.is_symlink() or bool(getattr(path.lstat(), "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)


def reference_samples(sdk_root):
    """Reference projects are inspectable examples, never 'new' templates."""
    samples = sdk_root / "sdk/native/samples"
    if not samples.is_dir() or _linked(samples):
        return []
    items = []
    for index, entry in enumerate(samples.iterdir()):
        if index >= 128:
            raise ValueError("Too many SDK sample directory entries")
        if _linked(entry) or not entry.is_dir():
            continue
        if (entry / "CMakeLists.txt").is_file() and (entry / "plugin.cpp").is_file():
            items.append(dict(name=entry.name, path=entry.relative_to(sdk_root).as_posix(),
                              hasManifest=(entry / "manifest.json").is_file(),
                              hasReadme=(entry / "README.md").is_file()))
    return sorted(items, key=lambda item: item["name"])


def _cpp_workflows(native, interfaces, samples):
    # Only describe helpers actually shipped by this SDK. Versions, tiers and
    # service operations always come from api-catalog.json.
    paths = {sample["name"]: sample["path"] for sample in samples}
    workflows = []

    def add(name, service, header, usage, sample=None, *, minimum=1, resources=()):
        header = "include/pulse/" + header
        if (service not in interfaces or interfaces[service]["version"] < minimum
                or not (native / header).is_file() or _linked(native / header)):
            return
        item = dict(name=name, interface=service, header=header, usage=usage,
                    minimumVersion=minimum, resources=list(resources))
        if sample in paths:
            item["sample"] = paths[sample]
        workflows.append(item)

    add("view-selection", "pulse.actions", "app.hpp",
        "App::SelectMatching needs V2. Restart after a stale view revision.", "view-selection",
        minimum=2, resources=("context.read", "files.readCurrentDirectory"))
    add("workspace-tools", "pulse.actions", "workspace.hpp",
        "Use App::Workspace() on V3. V4 subscriptions also need context.events.", "workspace-tools",
        minimum=3, resources=("context.read", "files.readDirectory"))
    add("folder-compare", "pulse.actions", "folder_compare.hpp",
        "FolderCompare::Begin captures two visible panes on V3. Step once per UI turn until Ready(), then read Rows() or SelectDifferences().",
        minimum=3, resources=("context.read", "files.readCurrentDirectory", "files.readDirectory"))
    add("workbench-customizer", "pulse.palette", "palette.hpp",
        "App::Palette lists native actions and settings. Run by semantic id, or invoke a freshly listed choice.",
        "workbench-customizer", resources=("context.read", "operations.own"))
    add("tree-compare", "pulse.tasks", "tree_compare.hpp",
        "Run CompareTrees on a task worker with two selected filesystem roots. Check Complete before consuming differences.",
        "tree-compare", resources=("context.read", "files.readDirectory", "operations.own"))
    add("rename-selection", "pulse.files", "rename.hpp",
        "Keep RenameBatch for Preview and Commit with host confirmation. PreviewUndo needs V2. Cancel in OnStop.", "rename-selection",
        resources=("context.read", "files.readCurrentDirectory", "files.renameCurrentDirectory", "operations.own"))
    add("operation-queue", "pulse.fileops", "operation_queue.hpp",
        "Check App::OperationQueue() for V5. Peek preserves results until Release.",
        minimum=5, resources=("operations.own",))
    add("write-files", "pulse.staging", "file_writer.hpp",
        "Run FileWriter::WriteBatch on a task worker. Cancellation during delivery can leave partial output.",
        resources=("operations.own",))
    add("messaging", "pulse.messaging", "messaging.hpp",
        "Discover and CallAsync need V2. Retain MessageRequest and cancel on the owner UI thread before teardown.",
        minimum=2)
    add("archive-actions", "pulse.messaging", "archive.hpp",
        "Open ArchiveClient on the UI thread. Request a dialog from the optional 7-Zip provider. Cancel in OnStop.", "archive-actions",
        minimum=2, resources=("context.read",))
    add("menu-path", "pulse.commands", "menu_path.hpp",
        "Use Command(...).Group(menu::Path(...), true) for submenus. Older hosts show a single group caption.")
    add("shortcut", "pulse.commands", "shortcut.hpp",
        "Use Command(...).Shortcut(...) to request a keyboard shortcut. Keep the command accessible from the menu.")
    add("archive-preview", "pulse.preview", "app.hpp",
        "Use App::AddPreview for a worker callback. Check cancellation before publishing an archive listing.", "archive")
    add("sandboxed-worker", "pulse.tasks", "worker.hpp",
        "Run WorkerProcess from a task and stage the sidecar executable in native.files.", "sandboxed-worker",
        resources=("operations.own",))
    add("panel", "pulse.ui.mount", "panel.hpp",
        "Use PanelClient::TryQuery(HostApi()) and check support before registering a drop target.")
    return workflows


def _interface_summary(item):
    if (not isinstance(item, dict) or not isinstance(item.get("name"), str) or not item["name"]
            or type(item.get("version")) is not int or item["version"] < 1
            or not isinstance(item.get("header"), str) or not item["header"]):
        raise ValueError("Invalid SDK interface")
    operations = item.get("operations", [])
    if not isinstance(operations, list):
        raise ValueError("Invalid SDK operations")
    names = [op.get("name") if isinstance(op, dict) else op for op in operations]
    if not all(isinstance(name, str) and name for name in names) or len(set(names)) != len(names):
        raise ValueError("Invalid or duplicate SDK operation name")
    return dict(name=item["name"], version=item["version"], header=item["header"],
                documentation=item.get("documentation"), stabilityTier=item.get("stabilityTier"),
                operations=names, entryPoint=f'Host::Query("{item["name"]}", {item["version"]}, table)')


def capabilities(sdk_root, *, interface=None, keyword=None, full_contract=False):
    """Project the local catalog without starting a host or reading header text."""
    native = sdk_root / "sdk/native"
    path = native / "api-catalog.json"
    if not path.is_file() or _linked(path):
        raise ValueError("Expected a regular sdk/native/api-catalog.json in the SDK root")
    catalog = read_json(path, 1024 * 1024)
    entries = catalog.get("interfaces") if isinstance(catalog, dict) else None
    if not isinstance(entries, list) or not 1 <= len(entries) <= 256:
        raise ValueError("Invalid SDK interface list")
    for field, lower_bound in (("sdkPreview", 0), ("abiVersion", 1)):
        if field in catalog and (type(catalog[field]) is not int or catalog[field] < lower_bound):
            raise ValueError("Invalid SDK " + field)
    summaries = [_interface_summary(item) for item in entries]
    services = {item["name"]: item for item in entries}
    if len(services) != len(entries):
        raise ValueError("Duplicate SDK interface")
    if interface is not None and interface not in services:
        raise ValueError("unknown SDK interface")
    samples = reference_samples(sdk_root)
    workflows = _cpp_workflows(native, services, samples)
    if interface is not None:
        summaries = [item for item in summaries if item["name"] == interface]
        workflows = [item for item in workflows if item["interface"] == interface]
    if keyword is not None:
        if not keyword.strip() or len(keyword) > 128:
            raise ValueError("Keyword must contain 1..128 characters")
        term = keyword.strip().casefold()
        direct = {item["name"] for item in summaries if any(
            term in str(value).casefold() for value in (
                item["name"], item["header"], item["stabilityTier"], *item["operations"]))}
        workflows = [item for item in workflows if item["interface"] in direct or
                     any(term in value.casefold() for value in item.values() if isinstance(value, str)) or
                     any(term in resource.casefold() for resource in item["resources"])]
        matches = direct | {item["interface"] for item in workflows}
        summaries = [item for item in summaries if item["name"] in matches]
    if not full_contract and (interface is not None or keyword is not None):
        paths = {item.get("sample") for item in workflows}
        samples = [sample for sample in samples if sample["path"] in paths]
    return dict(sdkVersion=catalog.get("sdkVersion"), channel=catalog.get("channel"),
                acceptedPluginMarkers=catalog.get("acceptedPluginMarkers", []),
                sdkPreview=catalog.get("sdkPreview"), abiVersion=catalog.get("abiVersion"),
                interfaceCount=len(summaries), interfaces=services[interface] if full_contract and interface else summaries,
                cppWorkflows=workflows, referenceSamples=samples)
