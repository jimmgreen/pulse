# 用插件定制 Pulse 工作台

从[我的工作台](../sdk/native/samples/workbench-customizer/README.md)试起。使用配套的 Windows x64 宿主。SDK ZIP 中附带插件源码。可以使用单独提供的 `workbench-customizer.pulse-ext`，也可以按下文命令自行编译打包。

1. 在 **设置 → 插件中心** 打开 **从文件安装…**，选择插件包，审查来源和资源声明后安装。对未签名的本地示例，优先使用[独立测试库与配置](extensions-sdk-quickstart.md)。如果要在日常配置中测试自己信任的代码，需在 **插件中心 → 开发者 → 开发者模式** 确认并重启，再从文件安装。未签名的包不能覆盖已签名的插件。
2. 启用插件并重启 Pulse。在普通文件夹按 **Ctrl+Alt+F8**，搜索 `select.all` 并确认，即可全选当前视图。按 **Ctrl+Alt+F9** 打开目录面板，输入文件名的一部分即可筛选。侧栏还能切换单双窗格、浏览设置。快捷键以用户当前绑定为准。
3. 在 **插件中心 → 插件设置 → 我的工作台** 调整是否显示已选数量、点击计数时的操作、双窗格的排列方向和目录面板排序。四项偏好由宿主保存到插件自己的设置中。

如果只想调整颜色、图标或分栏布局，可以直接使用[主题和布局包](extensions-themes.md)。解压后在 `examples/themes` 下选一套示例，保留清单旁的 `icons` 和 `wall` 目录，按需修改并打包。

## 选择扩展入口

| 你想做的事 | 推荐入口 | 具体起点 |
| --- | --- | --- |
| 添加右键命令、工具栏按钮或快捷键 | `pulse.commands`、`contributes.commands` | 注册命令时指定选择条件和快捷键。工具栏尊重用户取消固定的选择 |
| 复用 Pulse 的命令、选项和设置 | `pulse.palette` | 枚举窗口当前可用的操作，读取选中状态和快捷键。涉及确认的操作交给宿主 |
| 自定义标签、分栏、视图、分组和多选 | `pulse.actions`、`pulse.context` | [工作区工具](../sdk/native/samples/workspace-tools/README.md)、[按条件选择](../sdk/native/samples/view-selection/README.md) |
| 提供侧栏树、状态提示、托盘入口、通知和选择器 | `pulse.sidebar`、`pulse.statusbar`、`pulse.tray`、`pulse.workbench`、`pulse.pickers`、`pulse.icons` | 点击状态项打开自己的操作列表。通过事件刷新，停用时注销 |
| 增加停靠面板、可交互列表和表单 | `pulse.ui.model`、`pulse.ui.mount`、`pulse.ui.data`、`pulse.ui.events`、`pulse.dialogs` | 使用下面的目录绑定，或者为远端数据实现自己的分页提供者 |
| 定制外观、图标、布局和文件关联 | `contributes.themes`、`iconThemes`、`layouts`、`fileHandlers`、`pulse.associations` | [主题与布局](extensions-themes.md)。遵循用户的默认程序选择 |
| 扩展详情列、角标、行样式、文件预览与缩略图 | `pulse.columns`、`pulse.decorators`、`pulse.preview` | 从 `file-columns` 模板开始。重解析工作放到进程外，预览回调遵守取消信号 |
| 查询 Pulse 搜索、挂载虚拟目录和调用外壳操作 | `pulse.search`、`pulse.vfs`、`pulse.shell` | 用宿主查询服务和提供者接口，按当前版本判断功能是否存在 |
| 批量更名、复制、移动、回收与比较 | `pulse.files`、`pulse.directories`、`pulse.fileops`、`pulse.fileevents`、`pulse.staging` | [更名预览和撤销](../sdk/native/samples/rename-selection/README.md)、[后台目录比较](../sdk/native/samples/tree-compare/README.md) |
| 保存插件偏好并提供设置页 | `pulse.settings.pages`、`pulse.resources` | 声明 `settings.own`。写入时检查版本冲突，避免覆盖其他窗口的改动 |
| 后台任务、跨插件通信、诊断与 AI 工具 | `pulse.tasks`、`pulse.dispatch`、`pulse.messaging`、`pulse.diagnostics`、`pulse.ai.tools` | 耗时工作交给任务，界面更新投递回所属窗口。AI 工具沿用宿主的交互确认 |

## 查看当前宿主和构建示例

在 Windows x64 的 MSVC 开发者终端中解压 SDK，进入解压目录。使用 C++20、CMake 和 Ninja。以下命令均在 SDK 根目录执行。

```powershell
python tools/extensions/pulse_ext.py --json capabilities
python tools/extensions/pulse_ext.py --json capabilities --interface pulse.palette
python tools/extensions/pulse_ext.py --pulse "C:\Path\To\pulse.exe" --json inspect-sdk
$sample = "sdk/native/samples/workbench-customizer"
cmake -S $sample -B build-workbench -G Ninja -DCMAKE_BUILD_TYPE=Release "-DPULSE_SDK_INCLUDE=$PWD/sdk/native/include"
cmake --build build-workbench
$dll = "build-workbench/pulse_workbench_customizer.dll"
python tools/extensions/pulse_ext.py test $sample --library $dll --harness bin/pulse_plugin_harness.exe --smoke-commands --strict-resources
python tools/extensions/pulse_ext.py native-manifest "$sample/manifest.json" --library $dll --output build-workbench/manifest.json
python tools/extensions/pulse_ext.py pack build-workbench/manifest.json --output workbench-customizer.pulse-ext
python tools/extensions/pulse_ext.py verify workbench-customizer.pulse-ext
```

请把示例路径替换成实际的 Pulse 可执行文件路径。离线测试可检查插件注册、资源声明和卸载。实际窗口、用户偏好和内置操作列表需要支持这些接口的 Pulse 宿主。重新分发前使用自己的插件 ID，并遵循[打包和签名说明](native-packages.md)。

## 调用内置操作

在继承 `pulse::sdk::App` 的插件中，从用户操作回调调用以下方法。先检查接口可用性。在 owner UI 线程执行，避免在枚举回调中再次枚举或执行。

```cpp
PulseStatus SelectVisibleItems() {
    auto* actions = Palette();
    if (!actions) return PULSE_ERROR_UNAVAILABLE;
    return actions->Run("select.all");
}
```

- `List(rows)` 要求 `context.read`，执行还要求 `operations.own`。按 `id`、`key` 和 `choiceKey` 匹配，如 `Run("settings.set", "theme", "dark")`。不要用本地化标签或菜单序号标识选项。
- 需要用户挑选的操作先展示 `Enabled()`、`Checked()`、`disabledReason` 和 `shortcut`。保留选中的完整条目，再调用 `Invoke(item)`。同名且没有唯一语义键时，`Run` 会报告参数错误。
- 再次成功枚举或执行后，上一批票据失效。切换目录、改变选区或视图可能返回 `PULSE_ERROR_STATE`，此时刷新列表并让用户重选。取消确认后不要自动重试。成功表示宿主已派发，文件任务完成状态应通过相应服务查询。
- 涉及文件的命令会额外检查声明。打开文件用 `files.open`，重命名用 `files.readCurrentDirectory` 和 `files.renameCurrentDirectory`，复制和移动选区用 `files.transferCurrentSelection`，回收用 `files.deleteCurrentSelection`。完整映射见目录中的 `pulse.palette.additionalActionResources`。缺少声明时条目不可用，原因中列出所需声明。工作台示例没有申请这些写入权限。
- `UserOnly()` 操作保留给用户，包括永久删除等受保护入口。原生 DLL 与宿主共享进程权限。资源声明用于告知用户和校验宿主调用，无法隔离不可信的 DLL。

## 把面板连到当前窗口

完整实现见 [OpenPanel](../sdk/native/samples/workbench-customizer/plugin.cpp)。`HostBinding` 可读取 `context.directory`、`context.selectionCount`、`context.selectionName` 和 `context.viewMode`，需要 `context.read`。`context.transferStatus` 和 `context.transferTask` 需要 `operations.own`，任务按插件和窗口归属检查。

`context.directoryEntries` 还需要 `files.readCurrentDirectory`。它在后台筛选当前目录的已加载快照，按名称排序，支持刷新和下一页。每个列表最多 4096 行，目录更大时先缩小筛选范围。目录变动后丢弃旧游标。每个绑定实例最多保留 4 个目录请求，进程内最多 16 个，收到 `directory_busy` 时可稍后重试。需要扫描完整目录时使用 `pulse.directories`，避免在界面线程递归读取。

窗口关闭或插件停用时，释放面板、订阅、任务和进程句柄。预览模型不能绑定活动窗口。旧的声明式 `workflows` 执行器已移除，交互由原生命令、模型动作和事件完成。

## 兼容性

SDK 1.0.0 使用发布标记 0，保留 `PulsePluginSdkPreview` 导出。配套宿主兼容已审查的 Preview 3，其他预览标记或缺少标记会被拒绝。34 个可查询接口中，12 个已冻结，另 22 个仍需按版本探测。遇到 `PULSE_ERROR_UNAVAILABLE` 或 `PULSE_ERROR_ABI` 时隐藏相应功能或回退到基础命令。逐项版本见[兼容性说明](extensions-sdk-lifecycle-and-support.md)和[机器可读目录](../sdk/native/api-catalog.json)。
