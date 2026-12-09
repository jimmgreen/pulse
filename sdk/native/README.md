# Pulse 原生 SDK 1.0.0 Release

## Windows x64 快速入口

先看[插件可定制的功能与边界](../../docs/extensions-native-platform.md)。从 [我的工作台](samples/workbench-customizer/README.md) 开始。使用 [pulse.palette](include/pulse/palette.h) 发现内置命令、设置和用户快捷键，通过 [PaletteClient](include/pulse/palette.hpp) 读取当前状态并按需调用。插件还可以用命令、侧栏、状态栏和工作区事件组合自己的界面。用 [Tree Compare](samples/tree-compare/README.md) 在后台比较两个文件夹。

本 SDK 提供可信 Windows x64 DLL 的版本化 C ABI 和可选的 C++ 封装。开发者在 DLL 内实现自己的算法，使用宿主公开接口创建页面和请求文件服务。DLL 与宿主在同一进程运行，拥有相同的系统权限。资源声明用于安装时展示。`pulse.actions` V2–V4 的列表、筛选、分组、跨窗格操作和工作区订阅会检查相应声明。

当前交付是源码 SDK，不含宿主程序、私有头、内部库或安装器。包作者工具支持主 DLL 及已声明的依赖文件、内容寻址安装、显式启用、签名校验与升级回退；实际运行需要支持该契约的 Pulse 宿主。更完整的接口覆盖仍在扩展。可执行增强包仅使用 C++ 原生 SDK；JSON 清单和声明 UI 是宿主元数据。JavaScript runtime 已移除。

## 按任务找接口

在 SDK 根目录运行以下离线命令。它们读取随包的接口目录和示例，无需加载 DLL。

```powershell
python tools/extensions/pulse_ext.py --json capabilities
python tools/extensions/pulse_ext.py --json capabilities --interface pulse.commands
python tools/extensions/pulse_ext.py --json capabilities --keyword folder-compare
python tools/extensions/pulse_ext.py --json capabilities --keyword operations.own
```

`interfaces` 列出服务名、版本、稳定层级、公开头和操作。`cppWorkflows` 提供最低接口版本 `minimumVersion`、资源声明 `resources`、用法 `usage` 和可选示例 `sample`。MCP 的 `native_sdk_describe` 也提供这些工作流。运行时仍须检查宿主查询结果、当前视图、插件启用状态和权限。

## 开始

**最快的路径**：`pulse_ext.py new` 默认生成 [quickstart](../../examples/native/quickstart/README.md) 模板。它基于两个可选的纯头文件 C++20 层：

- `pulse/app.hpp`：继承 `pulse::sdk::App`、文件末尾写 `PULSE_APP(类名)`，入口、接口查询、生命周期、异常隔离都已写好；提供 `Command(...).Run(...)`、`Toast`、`Alert/Confirm/Ask`、`RunTask`、`Settings()`（带版本检查的键值设置）、`SettingsPage`（控件自动加载与保存）和 `Tr(简, 繁, 英)`（跟随 Pulse 语言，菜单标题自动切换）。
- `pulse/kit.hpp`：`Page`、`Section`、`SwitchRow`、`ChoiceRow`、`FolderField`、`Notice`、`Empty`、`Facts` 等 Pulse 风格组件，只由公开控件组成，和 Pulse 自带设置页的层级、间距、边框一致。

两者只调用公开 C 接口，不改变 ABI，也不需要新宿主；某个可选接口不存在时返回 `PULSE_ERROR_UNAVAILABLE`。

公开头位于 `include/pulse`；头文件是字段、函数签名和结构布局的事实来源。接口摘要见 [机器清单](api-catalog.json)，上手见 [快速开始](../../docs/extensions-sdk-quickstart.md)。当前具有 UI 模型、数据、挂载、目录/上下文、文件操作、设置和线程派发服务。

不写代码的**主题包与布局包**（`contributes.themes` / `contributes.layouts`，配色令牌、强调色和窗口布局）见 [主题包与布局包](../../docs/extensions-themes.md)。

原生包的 manifest、生成哈希、显式安装/启用、升级和回退流程见 [Native DLL packages](../../docs/native-packages.md)。`native-manifest` 只生成声明；`install`、`enable`、`rollback` 要求 `--allow-native` 明确确认同进程代码执行。首次安装默认禁用，升级保持启用状态；新 DLL 哈希仍需确认，运行中的实例需重启后应用升级或回退。单包可携带入口 DLL、最多 63 个私有 DLL 或资源文件；每文件校验 SHA-256，升级和回退切换整个包版本。详见打包文档的 files 与 --file。SDK/API 发现与验证不授予执行权限。

使用 `pack MANIFEST --output PACKAGE.pulse-ext` 生成可分发的 v2 原生包；其中包含 manifest、绑定哈希的 metadata、入口 DLL 及可选 `native.files` 声明的私有 DLL 和资源。`verify PACKAGE.pulse-ext` 校验而不执行，`install PACKAGE.pulse-ext --allow-native` 从同一份已验证快照写入内容寻址存储。直接 manifest 安装仍可用于开发；旧声明式执行字段会明确报错。

从仓库根目录或解压 SDK 根目录可直接创建独立工程、自动发现 MSVC x64 工具链完成构建、离线打包并执行零 GUI 契约与生命周期冒烟验证（无需预先手动激活 `vcvars64.bat` 或启动 GUI `pulse.exe`）：

```powershell
python tools/extensions/pulse_ext.py --json new C:/PulseAuthor/my-rename --id com.example.rename --name "Example Rename" --template rename-panel
python tools/extensions/pulse_ext.py --json build C:/PulseAuthor/my-rename --config Release
python tools/extensions/pulse_ext.py --json test C:/PulseAuthor/my-rename --smoke-commands --strict-resources
python tools/extensions/test_native_sdk.py --sdk-root "$PWD" --work "$PWD/verification"
```

**多语言文本（strings.tsv）**：工程根目录放一个 UTF-8 制表符分隔表，表头 `key	zh-CN	zh-TW	en`，每行一个键；`zh-CN` 必填，繁体或英文留空时回落到简体。占位符写 `{0}`…`{9}`，三种语言须使用同一组；`\t`、`\n`、`\\` 为转义，`#` 开头为注释。`pulse_ext build`（以及 `dev`）在编译前自动生成 `strings.gen.hpp`，也可单独运行 `pulse_ext strings <工程> [--check]`。生成的头在 `strings` 命名空间里为每个键提供一个返回 `LocalText` 的函数，有占位符的键带对应个数的参数：

```cpp
#include "strings.gen.hpp"
Command("demo.copy", strings::CopyPath()).Run(...);           // 菜单标题跟随 Pulse 语言
Toast(strings::Moved(name, target).Get(CurrentLanguage()));  // {0}{1} 依次替换
```

表格有误（键不是合法 C++ 标识符、重复、占位符不一致、超过 4096 条或 1 MiB）时返回 `invalid_strings` 并指出行号；`--check` 发现头文件过期返回 `strings_stale`。生成的头首行记录表格的 SHA-256，换行风格或 BOM 变化不算过期。

**无界面宿主**：Windows SDK 压缩包在 `bin/pulse_plugin_harness.exe` 附带预编译的无界面宿主（manifest `prebuilt` 列出用途、架构与字节数），解压后 `pulse_ext test` 直接可用，不需要先编译 Pulse 仓库。也可以用 `--harness` 或环境变量 `PULSE_PLUGIN_HARNESS` 指定其他构建。

面向 AI 编码代理（Antigravity、Claude Code、Cursor、Codex）的五步闭环剧本、ABI 黄金法则、`resources` 映射表与故障排查见 `sdk/native/AGENTS.md`，配套代理技能见 `sdk/native/skills/pulse-plugin-author/SKILL.md`，stdio MCP 配置模板见 `sdk/native/mcp.example.json`。对于解析不受信任输入或需要崩溃/内存隔离的场景，推荐采用 `sdk/native/samples/sandboxed-worker` 演示的 Stage D 进程外模式：主进程内仅保留轻薄的 `pulse.commands` + `pulse.tasks` 桥接 DLL，通过 `native.files` 携带零 GUI 依赖的辅助 `worker.exe`，并在受限 Win32 Job Object（`ActiveProcessLimit = 1`、进程内存上限、`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`、`PROCESS_CREATION_CHILD_PROCESS_RESTRICTED`、显式单管道句柄继承）中以帧式命名管道完成计算与合作取消。

示例仅链接自身代码和系统 CRT，不链接 Pulse 内部库。`PulsePluginEntryV1` 是插件入口，`PulsePluginSdkPreview` 是必需的预览号导出，按 `size/version` 协商 `PulseHostV1` 和 `PulsePluginV1`。公开结构仅含固定宽度字段、借用字符串和函数指针，不传 STL 对象或跨 CRT 释放内存。

**SDK 1.0.0 Release 与信任边界**。当前 PULSE_SDK_PREVIEW 和 sdkPreview 均为 0。宿主还支持预览 3。PulsePluginSdkPreview 仍是必需导出。Windows 在 LoadLibraryExW 中先执行 DllMain 和 TLS 回调，版本检查不能替代来源验证。原生插件与宿主共享用户权限。

```cpp
PULSE_PLUGIN_SDK_PREVIEW()
extern "C" __declspec(dllexport) PulseStatus PULSE_CALL PulsePluginEntryV1(const PulseHostV1* host, PulsePluginV1* out) { /* ... */ }
```

## 文件操作

优先查询 `PulseFileOpsV5`。旧宿主可按需回退到 V4 及以下版本。以下按用途说明现状，不按版本演进组织：

| 用途 | 函数 | 输入 |
|---|---|---|
| 当前选择复制/移动、移到回收站 | `submit` | 当前宿主选择与操作类型 |
| 当前选择传输到已打开目录 | `submit_to_directory` | 目标目录 handle |
| 任意已打开目录中的普通文件传输 | `submit_entries` | 源 handle、当前 snapshot、entry IDs、目标 handle |
| 当前快照中的目录树复制 | `submit_directory_tree` | 源 handle、snapshot、目录 entry、目标 handle |
| 查询/取消及逐文件结果 | `get`、`cancel`、`get_item` | 请求 ID；文件项索引和输出缓冲区 |

普通文件批次最多 64 项；目录树最多 128 个目录、512 个文件与 1 MiB 路径计划。源来自宿主捕获的选择或当前目录快照。树复制创建同名新根目录，包含空目录；已有目标拒绝，暂不支持合并、覆盖、目录树移动、永久删除和 UNC 传输。reparse、EFS、稀疏、离线及命名流等不支持项会拒绝。

耗时准备与 I/O 在 worker，提交后须等待原生确认。请求被接受不表示操作已完成；用请求 ID 查询并区分等待确认、执行中、成功、失败、部分完成和取消。确认前关闭目录或刷新快照会使准备失效；任务接受后按请求 ID 查询/取消。取消可能留下已提交文件和空目录，不是事务回滚。

逐文件结果用 `get.total_items` 遍历；`get_item` 先传空缓冲区读取 `path_bytes`，再分配含 NUL 的 UTF-8 路径缓冲区读取。全部终态文件结果读完后释放保留结果；空文件树在终态查询时消费。完整结构见 [fileops.h](include/pulse/fileops.h)。manifest 的 resources 用于安装时展示声明能力，不作为逐次调用授权；宿主仍验证句柄、快照、启用状态与实例生命周期。同进程 DLL 拥有整个进程的权限。

## 已提供的接口

`pulse.ui.model` V1 是唯一 UI 接口，提供 create/update/subscribe_command/set_states/get_state/unsubscribe/close，公开 39 种通用控件（含 `PULSE_UI_MODEL_CANVAS` 2D 矢量绘图画布）。其中 `LIST`（内联单选列表）、`SIDEBAR_ITEM`（导航行）、`BREADCRUMB`（路径段）、`COMMAND_SEARCH`（搜索框）、`SIDEBAR_SECTION`（可折叠分组）、`FILE_ROW`（文件行）、`STATUS_BAR`（底部状态条）使用 Pulse 主界面同一套绘制。标题栏按钮、暂存托盘、驱动器卡片、窗格标题和静态 Tooltip 节点仍是宿主内部外壳模型。选择列表使用 Select 或 List，大数据列表使用 VirtualList。公开编号保留空洞，不能用 COUNT 遍历有效控件；机器清单的 nodeTypes 是有效集合。控件 `glyph` 字段支持 `"icon:<name>"` 或 `"icon:#<id>"` 直接渲染内置或插件注册的矢量图标。

排版与呈现：Text 的 `role` 可取 `body`、`caption`、`section`、`bodyStrong`（14 半粗）、`subtitle`（20 半粗）、`title`（28 半粗）、`code`（13 等宽），`kind` 取 `default`、`secondary`、`accent`、`success`、`warning`、`danger`，颜色随浅色/深色主题解析。`PulseUiModelTree.extras` 按节点 ID 附加可选呈现属性，不改变 `PulseUiModelNode` 记录布局：`padding`（Stack/Grid/Group 内边距 0–48 DIP，带边框 Group 默认 16×12）、`tooltip`（非容器控件悬停提示，最多 256 UTF-8 字节，约 0.5 秒后显示）、`pointer_state`（仅 Canvas，宿主按脚本 viewBox 单位写入 `"move X Y"`、`"leave"`，并在命令回调前写入 `"click X Y"`；键盘激活报告中心点）。不使用 extras 时把 `size` 设为 `PULSE_UI_MODEL_TREE_SIZE_V1`，旧版宿主仍可接受；`ModelTree::Build` 自动处理。水平 Stack 中未设宽度约束的 Breadcrumb 按文字宽度排列。

结构提交同步复制，通过临时内存 DOM 验证，不经 JSON 文本传输。最多 384 个节点、深度 12、128 个状态键（`set_states` 与本地 action 单批最多 64 个）、单字符串 4096 UTF-8 字节、总 UTF-8 预算 256 KiB（262144 字节）；另支持最多 256 个原生命令 ID、64 个本地 action、128 个菜单项（深度 4）与 4096 行数据（深度 8）。更新保留已有状态和仍声明的命令订阅。宿主窗口面板可绑定目录、视图模式、选区摘要和本插件的传输状态。输入事件、挂载与分页数据分别使用 events、mount、data。预览 2 插件须用正式版头文件重新编译。

`pulse.ui.mount` 可将同一面板移至独立窗口、侧栏、底部或主工作区，保留原有 HWND、状态、订阅与数据绑定。V2 增加了停靠位置和可用位置查询，V3 增加了窗口尺寸、定位、激活和拖放。每个宿主窗口可同时停靠最多 8 个插件面板，主工作区仍为单槽。窄布局可能退回独立窗口，请通过 `get` 或 `subscribe` 读取实际位置、DIP 尺寸、DPI、主题和焦点。参见[目录工作台示例](../../examples/native/directory-workbench/README.md)。

`pulse.ui.data` V1 注册插件数据提供者，绑定上述模型中已有的空 `virtualList` / `tree` / `dataTable`，复用共享渲染器和数据控制器。支持显式刷新、游标分页、稳定 ID 增量及取消；工作线程通过 `publish` 同步复制并排队数据，`PULSE_OK` 不代表已显示。每实例最多 16 个提供者和 16 个绑定，单页 1–256 个顶层行，累计显示最多 4096 行，控制器队列最多 64 页。绑定不会自动请求，模型成功更新后需重新绑定。完整线程、版本、状态和关闭规则见 原生数据视图（本页） 与 [公开头](include/pulse/ui_data.h)。已绑定宿主数据源的控件不能重复绑定插件提供者。

`pulse.files` V1 的六项业务操作为当前目录、分页列表、准备重命名、确认提交重命名、查询本包任务、取消本包任务。另有请求取消函数。列表单页至多 256 项，重命名至多 64 项，计划 60 秒有效且一次使用，至多四个活动计划。宿主仍验证实例生命周期、当前目录与快照，提交必须经过原生确认；返回接受请求或任务 ID 不代表文件操作成功。可信 DLL 本身仍能调用 OS，这些约束只适用于宿主服务。

`pulse.fileops` V2 保留 V1 的 `submit` / `get` / `cancel` 前缀并追加 `submit_to_directory`。显式目标先由 `pulse.directories` V1 异步打开；传输使用同一 attachment 的 `PulseDirectoryId`，需要 `files.transferToDirectory`、`files.readDirectory`、`operations.own`。只接受当前 1–64 个普通文件，复用原生确认和受控引擎；目标已有同名项时整请求失败、不覆盖。原生受理请求的任务终态保留到终态 `get` 消费或 attachment 关闭，单 attachment 上限 32 项；不受普通任务最近 16 项历史淘汰影响。准备/确认期间关闭目标会取消请求，任务提交后关闭目标不取消任务；仍可凭请求 ID 查询和取消。示例见 [directory-transfer](../../examples/native/directory-transfer/README.md)，目录枚举的 UNC 支持不扩展为传输保证。

`pulse.directories` V1 提供绝对盘符/UNC 目录的只读不可变快照、显式偏移分页、合并失效 watch 和普通打开路由。每 attachment 最多 4 个目录、32 个请求、8 个 watch；快照最多 65536 行/16 MiB UTF-8 名称，超限失败而不截断。对应的安装能力声明为 `files.readDirectory`、`files.watchDirectory`、`files.open`；成功打开条目只表示路由接受。watch READY 后须刷新，后续失效/overflow 重刷，不将通知当成精确 journal。

`pulse.context` V1 的 `get` / `subscribe` 观察所属宿主已加载摘要，不枚举文件或完整选择。`get` 同步回调，`subscribe` 初始延后并按 30 ms 合并，最多 16 个订阅；读取和订阅对应安装能力声明 `context.read`、`context.events`。目录/快照/条目 ID 均限定 owner，所有目录/context 调用及回调在 UI 线程。资源声明最多 15 项。具体接口的检查规则见下文。完整借用、版本、取消与使用示意见 原生目录与上下文（本页）；这不开放任意 UI 模型 `context.*` resolver、桌面挂载或通用文件写入。

`pulse.resources` V1 提供四项业务操作：对不透明目录条目的 stat、本包 settings_get / settings_set、当前 owner/principal 的 audit_list。设置写入必须提交 expected_version，冲突返回 version_conflict 且不覆盖；取消未完成请求不回滚已提交设置。与 `pulse.files` V1 合计十项资源业务操作；受控选择复制/移动另见 `pulse.fileops`，不表示搜索、预览、标签等其他宿主模块已经开放。

目录分析示例已经由主代理进行真实宿主验收：18 PASS、三张应用内截图、三个原文件保持不变，验证 CAS 版本竞争与重新读取。仓库证据为 `build-extensions/native-inspector-ui-01/report.json`；资源模型测试 36 PASS，日志 `build-extensions/native-resources-test-01.log`。这些测试日志和用户隔离配置不随源码 SDK 分发。此证据不扩大为全模型交互验收。

<a id="rename-selection"></a>
## 批量改名与撤销

[选区编号示例](samples/rename-selection/README.md) 使用 [RenameBatch](include/pulse/rename.hpp) 将选区映射到宿主签发的条目句柄。清单声明 `context.read`、`files.readCurrentDirectory`、`files.renameCurrentDirectory` 和 `operations.own`。把 `pulse::sdk::RenameBatch batch_` 和 `uint64_t last_task_ = 0` 保存在插件实例，停止时调用 `batch_.Cancel()`。

```cpp
// 在命令回调中使用 Selection。函数只生成新文件名，不能返回路径。
const auto accepted = batch_.Preview(*this, selection,
    [](const pulse::sdk::SelectedItem& item, size_t index) {
        return std::to_string(index + 1) + "_" + item.name;
    }, [this](const pulse::sdk::FilesReplyData& preview) {
        if (preview.status != PULSE_OK) return;
        // 此处可先展示 preview.plan.rows。Commit 会再打开 Pulse 原生复核。
        const auto review = batch_.Commit([this](const pulse::sdk::FilesReplyData& result) {
            if (result.status == PULSE_OK && result.task.terminal && result.task.completed)
                last_task_ = result.task.task_id;
        });
        if (review != PULSE_OK) batch_.Cancel();
    });
if (accepted != PULSE_OK) return;
```

- 只接受同一普通目录中 1 至 64 个选中文件。按选区顺序调用转换函数，序号从零开始。也可传同长度的 `std::vector<std::string>`。回调运行在 UI 线程，耗时计算应在后台提前完成。
- 助手异步翻页查找条目，目录或选区已改变时拒绝提交。预览不改文件。每份计划最多保留 60 秒，每个窗口的同一插件最多保留四份。V2 的 `DiscardRenamePlan` 可立即释放未提交的计划，助手取消或替换预览时会自动尝试释放。V1 宿主按原期限回收。
- `Busy()` 表示助手正在处理请求。立即返回错误时不会再回调。异步错误可读取 `reply.error`。确认后助手跟踪任务至终态，检查 `task.completed` 及 `task.items`。取消已执行的任务可能保留部分结果。
- `Files()->SupportsRenameUndo()` 为真时，可用 `batch_.PreviewUndo(*this, last_task_, callback)` 准备反向预览。回调成功后仍需显式 `Commit`。仅限当前插件会话在原目录中完整成功的改名，最多追溯最近 32 个提交，宿主可能更早回收记录。跳过未变化行，反向预览中的 `entry` 为空。复核拒绝后可重新预览。成功提交撤销后原任务不可重复撤销，撤销任务本身也不会生成重做计划。
- 宿主在后台核对文件和父目录的身份以及原名称占用情况。`stale_reference` 表示目标已失效，`rename_conflict` 表示存在命名冲突。遇到错误应让用户重新核对目录。此功能不会撤销其他插件、复制、删除或任意历史操作。

<a id="operation-queue"></a>
## 订阅本插件的文件操作队列

`pulse.fileops` V5 在 UI 线程提供 [OperationQueueClient](include/pulse/operation_queue.hpp)。在清单声明 `operations.own`。队列只包含本次会话通过 `FileOps()` 提交且未消费的复制、移动、回收和目录树复制请求。批量改名由 `RenameBatch` 跟踪，后台任务另用 `pulse.tasks`。

```cpp
// 将 pulse::sdk::OperationQueueClient::Subscription events_ 存为成员。
if (auto* queue = OperationQueue()) {
    const auto status = queue->Subscribe([this](const PulseFileOperationQueueEvent& event) {
        // 每次收到完整快照。回调结束前复制需要保留的条目。
        rows_.clear();  // std::vector<PulseFileOperationQueueEntry> rows_
        if (event.count) rows_.assign(event.entries, event.entries + event.count);
    }, events_);
    if (status != PULSE_OK) return status;
}
```

首次通知延后送达，空队列也会通知。后续合并新增、变化和移除，按提交顺序返回。每个会话最多 8 个订阅、32 个未消费请求。停止时调用 `events_.Reset()`，回调内也可以退订。缺少 V5 时，`OperationQueue()` 返回空指针，原先的 `FileOps()` 仍按 V1 至 V4 协商。

`List(rows)` 与 `Peek(id, status)` 不消费结果。使用 `Cancel(id)` 请求取消，再等终态。读完结果后用 `Release(id)` 释放名额，未读取的目录树明细也会丢弃。旧版 `Get` 仍会消费普通终态，目录树有逐项结果时读取最后一项才消费。避免对同一请求使用两个独立的消费方。

<a id="workspace-sdk"></a>

## 多窗格、文件写入与插件协作

[多窗格工具示例](samples/workspace-tools/README.md) 可直接编译，演示工具栏统计、筛选、自定义分组和按焦点窗格状态启用命令。

这些接口保留了 Preview 3 的布局。加载时按需查询，旧宿主缺少相应版本时隐藏依赖它的功能。独立测试工具可验证 V2 目录夹具，多窗格、OLE 和插件间通信需要真实的 Pulse 窗口会话。

| 要做的事 | 公开入口 | 运行条件 |
|---|---|---|
| 查看其他标签或分栏 | [App::Workspace()](include/pulse/workspace.hpp) 的 `ReadTab` 和 `ReadPane` | UI 线程，声明 `context.read`、`files.readDirectory` |
| 订阅整个窗口的变化 | `WorkspaceClient::Subscribe` | UI 线程，除跨窗格读取的两项声明外，还需 `context.events` |
| 修改当前列表 | `WorkspaceClient::SetFilter` 和 `SetGroup` | UI 线程，声明 `context.read`、`files.readCurrentDirectory` |
| 写入文件、生成目录树或批量改属性 | [FileWriter](include/pulse/file_writer.hpp) | 本地盘，`RunTask` 工作线程 |
| 浮窗和分区拖放 | [PanelClient](include/pulse/panel.hpp) | `pulse.ui.mount` V3，自己的插件面板 |
| 调用其他插件或订阅事件 | [Messaging](include/pulse/messaging.hpp) | `pulse.messaging` V1/V2，同一窗口、不同插件包 |

### 读取后台标签，操作当前列表

```cpp
// App 子类的命令回调。每次读取一个标签页和其中一个窗格的第一页。
auto* workspace = Workspace();
if (!workspace) return;
pulse::sdk::WorkspaceTab tab;
pulse::sdk::ActionViewPage rows;
if (workspace->ReadTab(0, tab) != PULSE_OK || tab.panes.empty()) return;
if (workspace->ReadPane(tab.tab, 0, rows) != PULSE_OK) return;
for (const auto& row : rows.items) {
    if (row.Selected()) { /* row.name 和 rows.directory 已复制 */ }
}
```

索引从零开始。用 `tab.tab_count` 遍历同一窗口，`tab.panes` 的顺序与 `pane_focus` 一致。虚拟路径、搜索结果和加载中的目录不返回路径。每页最多 256 行，后续页传入 `rows.revision` 和 `rows.NextOffset()`。每个会话保留一个只读窗格游标和一个当前列表游标，两者不可互换。大目录通过 `Post` 分批读取。遇到 `PULSE_ERROR_STATE` 应重新读取并让用户核对目标。

修改当前列表时先用 `Actions()->ViewRead(page)` 读取新的版本号。调用 `workspace->SetFilter(page.revision, ".csv")` 使用主窗口的名称或标签语法，空字符串清空筛选，最多 511 个 UTF-16 码元。用户正在编辑筛选框时请求会被拒绝。成功后重新读取，再用 `SetGroup(page.revision, PULSE_ACTION_GROUP_SIZE)` 等选择内置分组。内置分组沿用 Pulse 的文件夹偏好。

自定义分组通过 `App::AddColumn` 注册。例如列 ID 为 `category`，提供程序按自己的规则给 `ColumnText::group_label` 填入分组名。详情视图中此列可见时调用 `SetGroup(page.revision, PULSE_ACTION_GROUP_COLUMN, "category")`。宿主只按本插件的列 ID 匹配，列值由现有列提供程序在后台计算。切换分组可能引发异步重排。

### 订阅工作区变化

`pulse.actions` V4 允许插件跟踪当前窗口的所有标签，包括后台标签。保留 `pulse::sdk::WorkspaceSubscription observation_` 成员，在 `OnStop` 中调用 `observation_.Reset()`。可在回调里取消订阅。旧宿主回退到 V3 时仍可按需读取，`SupportsEvents()` 返回 false。

```cpp
// 在 OnStart 中注册。SyncCommands 见 workspace-tools 示例。
if (auto* w = Workspace(); w && w->SupportsEvents()) {
    const auto status = w->Subscribe([this](const PulseActionWorkspaceEvent& e) {
        SyncCommands(e.active_tab);
    }, observation_, PULSE_WORKSPACE_TABS | PULSE_WORKSPACE_LAYOUT |
                     PULSE_WORKSPACE_FOCUS | PULSE_WORKSPACE_DIRECTORY);
    if (status != PULSE_OK) return status;
}
```

默认监听标签、布局、焦点、目录、选区与视图六类变化。每个会话最多 16 个订阅。首次通知在稍后的 UI 线程回调中带 `PULSE_WORKSPACE_INITIAL`，后续按掩码合并变化。中间状态可能被合并。事件只给出变化类别、序号和标签提示。初始通知、标签结构变化或同时涉及多个标签时，`changed_tab` 为 `UINT32_MAX`。没有活动标签时 `active_tab` 也为该值。需要目录和行数据时重新调用 `ReadTab` 或 `ReadPane`。不要把 `sequence` 当分页版本号。

### 创建、写入与批量属性

在 UI 线程复制 `*Staging()`、用户选择的目标目录和待写入内容。在 `RunTask` 回调中调用 `FileWriter::Create(progress, staging, destination, name)` 创建空文件，或使用 `WriteText` / `Write` 多传入字符串或字节跨度。仅接受单个新文件名。先在宿主暂存目录生成文件，提交按现有传输流程处理，等待终态后返回 `result.state`。检查 `completed`、`system_error` 和 `error` 了解部分成功与失败原因。

生成整个目录树时，把相对路径与内容交给 `WriteBatch`。它会创建缺失的父目录。只需创建文件夹时可用 `FileWriter::CreateFolder(progress, staging, destination, "report/empty")`。

```cpp
// 在 RunTask 的工作线程里执行。entries 持有路径及内容的副本。
using namespace pulse::sdk;
const FileWriteEntry entries[] = {
    FileWriteEntry::Directory("report/empty"),
    FileWriteEntry::Text("report/result.csv", "name,count\nA,2\n"),
    FileWriteEntry::Text("README.txt", "Open report/result.csv")
};
const auto result = FileWriter::WriteBatch(progress, staging, destination, entries);
return result.state;
```

二进制内容用 `FileWriteEntry::Binary(path, bytes)`。每批最多 4096 个顶层项，拒绝绝对路径、父级跳转、重复项和文件与目录的名称冲突。整批准备成功后提交一次，由宿主确认和处理目标重名。准备失败不会提交。传输开始后取消或失败可能保留已交付的部分，不能依靠自动回滚。`completed` 优先采用宿主传输计数，成功但未提供计数时使用顶层项数。

批量改属性前向用户确认，并在 UI 线程复制明确的选区。工作线程调用 `FileWriter::SetAttributes(progress, selection, FILE_ATTRIBUTE_READONLY, FILE_ATTRIBUTE_ARCHIVE)` 会设置只读并清除存档位。仅支持同目录普通单链接文件，可设置或清除只读、隐藏和存档。属性直接写入文件，取消或失败时已完成项会保留。

### 面板布局和拖放

通过 `PanelClient::TryQuery(HostApi())` 获取客户端并用 `SupportsV3()` 探测。继承的挂载接口支持窗口、侧栏、底部停靠和工作区。用 `GetBounds` 读取外框，`SetWindowBounds` 只允许调整独立窗口，左上角用屏幕像素，宽高用 DIP。保存布局可用已有的插件设置接口。工作区同时仅容纳一个面板。调用 `Activate` 时宿主仍会检查前台状态。

`RegisterDropTarget(panel, handler, target, region)` 将客户区 DIP 矩形注册为文件接收区。省略矩形则覆盖整板。每个面板最多 16 个目标，重叠时优先最近注册的命中矩形。持有 `PanelClient::DropTarget` 至功能关闭。回调接收 ENTER、OVER、LEAVE 和 DROP，仅 DROP 提供文件路径，最多 256 项。需要异步处理时先复制路径。返回 `PULSE_UI_DROP_COPY` 表示接受，返回 `PULSE_UI_DROP_NONE` 拒绝。宿主不会自动移动或复制文件。

<a id="folder-compare"></a>
### 对比两个窗格并选择不同项

使用 [folder_compare.hpp](include/pulse/folder_compare.hpp)，声明 `context.read`、`files.readCurrentDirectory`、`files.readDirectory`。宿主需要 `pulse.actions` V3 或更高版本。活动标签须恰有两个已加载的普通目录。比较范围是筛选和分组折叠后的列表，包含屏幕之外的行。每侧最多 16,384 行。

```cpp
// App subclass members, owner UI thread.
pulse::sdk::FolderCompare comparison;
void StartComparison() {
    if (comparison.Begin(HostApi()) == PULSE_OK) ReadNextPage();
}
void ReadNextPage() {
    if (comparison.Ready()) {
        // Present comparison.Rows() and comparison.SelectionCount() to the user.
        return;
    }
    if (comparison.Step(128) == PULSE_OK &&
        Post([this] { ReadNextPage(); }) != PULSE_OK) comparison.Cancel();
}
```

一次 `Step` 读一页，大小 1–256。进度见 `Scanned()` 和 `Total()`。同名配对用 Windows 序号比较并忽略大小写，同侧名称冲突会放弃本次对比。结果分为仅本侧、仅对侧、本侧更新、对侧更新、不同和相同。相同仅说明类型、重解析标志、大小和修改时间等所比较的元数据一致。不会读文件内容或递归比较子目录。

用户复核后调用一次 `SelectDifferences()`，将焦点窗格的选区替换为本侧有差异的行。没有差异则保留选区，超过 4,096 行会整批拒绝。提交前复核标签、窗格、两侧游标和视图状态，宿主在应用时再次核对焦点侧。切换焦点、刷新或其他扫描都可能使游标失效。失败、取消、选取或再次开始后丢弃旧的 `Rows()` 引用。停用时调用 `Cancel()`。

### 快捷键与多级菜单

`app.hpp` 提供 `Shortcut("Ctrl+Alt+G")`、`Shortcut('U', ShortcutModifier::Ctrl | ShortcutModifier::Alt)` 和原有数字键码写法。可先用 `ParseShortcut` 校验配置。允许单个 A–Z、0–9（须含 Ctrl 或 Alt）或 F1–F24，修饰键为 Ctrl、Shift、Alt。重复、缺键、越界或未知修饰键会令 `Run` 返回 `PULSE_ERROR_ARGUMENT`。内置按键和用户自定义映射优先，保留菜单入口。

```cpp
using namespace pulse::sdk;
return Command("inspect", "Inspect")
    .Group(menu::Path({"Tools", "Review"}), true)
    .GroupIcon(PULSE_ICON_ARCHIVE).Shortcut("Ctrl+Alt+G")
    .Files(1, 1).Run([](const Selection& items) { /* use the owned selection */ });
```

[menu_path.hpp](include/pulse/menu_path.hpp) 将 2–3 级标题用空格、`›`、空格连接。总长度含分隔符最多 32 个 UTF-8 字节。空格首尾、空段、嵌入分隔符或越界会抛出 `std::invalid_argument`，应在进入 ABI 前处理。只有设置 `PULSE_COMMAND_GROUP_SUBMENU` 的组会按此约定展开。静态命令、运行时命令及动态菜单都可使用该编码。旧宿主显示单个完整组名，普通斜杠组名保持原样。用户选择平铺或隐藏时遵循用户偏好。

### 从其他插件请求 7-Zip 对话框

见 [archive-actions](samples/archive-actions/README.md)。在所属 UI 线程保存一个 [ArchiveClient](include/pulse/archive.hpp)，在 `OnStart` 调用 `Open(HostApi())`。声明 `context.read`。纯命令插件可覆盖 `bool PreloadSettings() const noexcept override { return false; }`，跳过启动时的设置读取。默认仍预加载，选择延后后首次调用 `Settings()` 或创建设置页才会读取。需要设置的插件仍须声明 `settings.own` 并等待 `OnReady`。

在用户调用命令时检查 `Available()` 并传入该命令的 `Selection`。只有同一窗口已激活并提供 `pulse.archive.dialog.v1` 的 `pulse.7zip` 才能接收请求。旧宿主、已禁用或尚未激活的提供者应提示不可用。可在该窗口先打开官方 7-Zip 设置页完成激活。不要在消息回调内嵌套查询服务。

- `Request(ArchiveAction::Compress, selection, done)` 请求“添加到压缩包”，接受 1–4,096 个本地文件或文件夹。
- `Request(ArchiveAction::ExtractTo, selection, done)` 请求选择解压目录，接受 1–64 个受支持的本地压缩文件。
- 立即失败时没有完成回调。成功入队后的回调返回 `PULSE_OK` 表示提供者已接受对话框请求。用户仍可以取消，插件不能据此报告文件处理成功。
- 版本号按插件实例独立计数。客户端核对当前选择，提供者从宿主重新读取选区，并在显示前再次核对。消息只携带版本、操作、数量和选区变化校验值，最多 25 字节。校验值只用于识别变化。路径、密码、目标和压缩参数均由宿主选区与用户决定。
- 每个客户端同时保留一个未完成的请求。调用 `Cancel()` 抑制后续回调，已交给提供者的 UI 仍由用户控制。插件停用时取消请求。

### 工具栏、右键菜单与插件通信

命令可用 `.Toolbar().ContextMenu(false)` 建议固定到工具栏并从右键菜单隐藏。用户移除后不会重新固定。`CommandHandle::SetContextMenu` 可动态改变右键菜单可见性，`SetEnabled(false)` 会保留已固定按钮并阻止执行。旧宿主可能拒绝新标志并返回 `PULSE_ERROR_ARGUMENT`。

在 `OnStart` 中调用 `bus.Open(HostApi())`，将 `Messaging bus` 和每个 `MessageRegistration` 保存在插件实例。服务端用 `RegisterService` 注册，客户端通过 `Call(package, service, payload, reply)` 调用。订阅端使用 `Subscribe(topic, handler, registration, sender)`，发布端使用 `Publish(topic, payload, target)`。可省略事件的包名过滤。未指定服务包时必须只有一个匹配服务。宿主提供发送者身份。返回前复制需要保留的数据。

仅已激活的不同包能通信。`Call` 和 `Publish` 同步运行在 UI 线程。回调中禁止嵌套同步发送，耗时工作交给后台任务。名称限 1 到 64 个 ASCII 字母、数字、点、下划线或连字符。消息与回复各限 64 KiB UTF-8，不含 NUL。每个会话最多 16 个服务、32 个订阅。停止时释放注册对象。

`pulse.messaging` V2 允许发现服务并延后调用。把 `pulse::sdk::MessageRequest request_` 保存在插件实例中。若要启动时查询，用 `Post` 在激活后执行。下面的代码只调用指定包的服务。

```cpp
if (!bus.SupportsV2() || request_.Pending()) return;
std::vector<pulse::sdk::MessageServiceInfo> services;
if (bus.Discover(services, "example.provider", "echo") != PULSE_OK ||
    services.size() != 1) return;
const auto& provider = services.front();
const auto queued = bus.CallAsync(provider.package_id, provider.name, "hello",
    [this](PulseStatus status, std::string_view reply) {
        if (status == PULSE_OK) last_reply_.assign(reply);
    }, request_);
if (queued != PULSE_OK) return;  // 未受理时不会回调
```

`Discover` 按注册顺序返回，包名和服务名均可省略，空结果也可成功。每个调用方最多同时保留 16 个请求。宿主按顺序在之后的 UI 调度周期执行服务和回调，耗时操作仍需 `RunTask`。服务撤销或被替换会得到 `PULSE_ERROR_UNAVAILABLE`。示例的 `last_reply_` 为 `std::string` 成员，回复视图只在回调期间有效。UI 线程上调用 `request_.Cancel()` 或销毁请求可移除排队任务或阻止结果送达，已经运行的服务会继续执行。停止插件前取消未完成请求。缺少 V2 时可继续使用 V1 同步接口。

## 当前列表、行定位和按条件选择（pulse.actions V2，实验）

清单需要同时声明 `"resources": ["context.read", "files.readCurrentDirectory"]`。只在宿主 UI 线程调用。可直接编译 [按扩展名或空文件选择](samples/view-selection/README.md)。

最短用法是在 `App` 子类的命令处理函数里调用 `SelectMatching`。下面的规则选中当前列表中至少 100 MiB 的普通文件。

```cpp
const auto accepted = SelectMatching([](const pulse::sdk::ActionViewItem& item) {
    return !item.Directory() && !item.Reparse() && item.size_bytes >= 100ull * 1024 * 1024;
}, PULSE_ACTION_SELECT_REPLACE, [](PulseStatus result, uint32_t matches) {
    // Completion on the owner thread. matches counts matching rows, including previously selected rows.
});
// If accepted != PULSE_OK, the scan never started and there is no completion callback.
```

调用时锁定当前列表的版本，随后每次 UI 派发处理一页，最多 256 行。判断函数只能做轻量计算，异步使用的数据应按值捕获。匹配超过 4096 项时整批放弃，零匹配时保留原选区。插件停用后不再派发。页面、选区变化或其他扫描使版本失效时，重新读取并由用户决定是否重试。

| C++ 入口 | C 函数 | 行为 |
|---|---|---|
| `Actions()->ViewRead(page)` | `view_read` | 开始读取，返回 `ActionViewPage`。含目录、筛选文本、视图模式、排序方向和列、总行数及文件元数据。包含屏幕外行，排除筛掉和折叠的行。 |
| `Actions()->ViewRead(page, page.revision, page.NextOffset())` | `view_read` | `page.HasMore()` 为真时继续。每个条目的行号为 `page.offset + i`。只有成功读取的新首页会取代该插件之前的读取版本。 |
| `Actions()->ViewReveal(page.revision, row)` | `view_reveal` | 滚动到某行，保留选区。 |
| `Actions()->SelectionApply(page.revision, rows, mode)` | `selection_apply` | 一次替换、追加、移除或切换指定行。行号从 0 开始，最多 4096 个，不能重复或越界。成功后版本失效。仅显式传空行集和 `REPLACE` 可清空选区。 |

`ActionViewItem` 提供 UTF-8 文件名、字节数、Win32 属性、创建/修改/访问时间（UTC FILETIME，0 表示未知）和目录、重解析点、选中、焦点标志。媒体或扩展列排序返回只读的 `PULSE_ACTION_SORT_OTHER`。应用选择时用 `PULSE_ACTION_SELECT_REPLACE`、`PULSE_ACTION_SELECT_ADD`、`PULSE_ACTION_SELECT_REMOVE` 或 `PULSE_ACTION_SELECT_TOGGLE`。

`Actions()` 可能为空。C++ 客户端仅在需要新功能时查询 V2，旧宿主返回 `PULSE_ERROR_UNAVAILABLE`，V1 导航、布局、排序、全选、反选和清空仍可用。未声明所需资源返回 `PULSE_ERROR_PERMISSION`。加载中或版本失效返回 `PULSE_ERROR_STATE`。虚拟视图、搜索结果、设备目录和包含展开子目录条目的详细信息视图暂不支持。原始 C 回调同步执行，期间借用数据，退出回调后再调新接口。C++ 返回的数据由插件持有。

无界面测试需显式传入 `--directory`，只读一次该目录的非隐藏直接子项，最多 8192 项，按 UTF-8 文件名升序模拟单窗格。通过 `harness.actionView` 查看读取页数、选区更新次数、最终行号和最后定位行。真实宿主按实际显示顺序处理，并支持双栏仅显示差异的列表。

## 详细信息列与图标角标（pulse.columns，实验）

`pulse.columns` V1（[公开头](include/pulse/columns.h)）让插件给本地文件夹加只读的“详细信息”列和图标右上角的小角标。`register_column` / `register_badge` 同步复制描述（id 1–64 字节 ASCII、标题 1–64 字节、可选扩展名过滤 `.jpg;.png` 最多 512 字节、宽度 48–480 DIP、左/右对齐、只问文件或文件夹）；每包最多 4 列、4 个角标。宿主只为屏幕上可见的行、在工作线程上每批最多 64 项调用 `query`，结果按路径 + 大小 + 修改时间缓存（每提供者最多 20000 项），`invalidate` 丢掉一项或全部缓存，`set_title` 改标题。单元格文本最长 256 字节，可带 `PULSE_COLUMN_TONE_*` 色调；角标图标用内置名、本包图标名或 `<package>/<name>`。每个文件只画一个角标：按注册顺序（包的启动顺序）第一个返回角标的提供者优先，其余提供者仍会被询问并缓存。

呈现规则：列排在内置列之后，只占名称列的空余宽度，放不下时从最后一列隐藏；不参与排序、不能拖动换位。搜索结果、此电脑、网络路径和虚拟文件系统里不显示。用户在列标题右键菜单里逐个隐藏/显示（标注「扩展列 · 包 id」「图标角标 · 包 id」），拖动分隔线改宽，双击恢复插件给的宽度，偏好跨重启保存。`query` 不能等待 UI 线程；`unregister` 和会话关闭会等正在运行的 `query` 返回后才卸载 DLL。C++ 封装为 `ColumnsClient`，`App` 提供 `AddColumn`、`AddBadge`、`RefreshColumns`、`SetColumnTitle`；示例见 [file-columns](../../examples/native/file-columns/README.md)。无界面宿主 `pulse_ext test` 的报告 `columnProviders` 列出每个提供者和问到的值。

## 状态栏项（pulse.statusbar，实验）

`pulse.statusbar` V1（[公开头](include/pulse/statusbar.h)）让插件在主窗口状态栏放小的文字/图标项，排在文件夹信息和 Git 标签之后。每个包最多 2 项，按注册顺序显示；窗口变窄时放不下的项整项隐藏。`add_item` 同步复制描述：id 1–64 字节 ASCII（包内唯一）、文字 0–64 字节 UTF-8、提示 0–256 字节、图标（内置名、包内图标名、`<package>/<name>` 或 `#<id>`，可带 `icon:` 前缀）0–96 字节；文字和图标至少要有一个。`tone` 沿用列的色调（默认/弱化/强调/成功/警告/危险）。

`on_click` 可选，在 UI 线程运行；不给就是纯标签，悬停只显示提示。`update_item` 一次替换文字、图标、提示、色调和点击回调（只重绘一次）；`set_visible` 临时隐藏；`remove_item` 会等正在运行的点击回调返回后才返回，回调里也可以移除自己。会话关闭时宿主移除该包的全部项。所有函数只能在 owner UI 线程调用，其他线程调用返回 `PULSE_ERROR_STATE` 并记录诊断。

`pulse/app.hpp` 里用 `AddStatusItem({.id = "sync", .text = "同步中", .icon = "refresh", .on_click = [this] { ... }})`、`UpdateStatusItem(id, spec)`、`SetStatusItemVisible(id, false)`、`RemoveStatusItem(id)`；插件停止时自动移除。底层客户端是 `pulse/client.hpp` 的 `StatusBarClient`（RAII `StatusBarClient::Item`）。

## 目录、选择与文件操作通知（pulse.context / pulse.fileevents，实验）

都是只读通知，回调在 UI 线程运行，插件停止时自动退订。

- 目录切换、选择变化：已有的 `pulse.context` 订阅（宿主按会话节拍合并，首次投递带 `PULSE_CONTEXT_INITIAL`）。`pulse/app.hpp` 提供 `OnFolderChange(fn)`、`OnSelectionChange(fn)`，回调参数 `FolderContext`（目录、单选名称、选中数量、视图、revision）；需要完整选择时调用 `CurrentSelection()`，当前目录用 `CurrentFolder()`。底层客户端是 `pulse/client.hpp` 的 `ContextClient`。
- 文件操作完成：`pulse.fileevents` V1（[公开头](include/pulse/fileevents.h)）。Pulse 自己执行的复制、移动、重命名（含批量）、删除到回收站、永久删除、新建文件夹/文件、从回收站还原、清空回收站，在生效并刷新视图后每个操作发一个事件；撤销/重做和插件通过 `pulse.fileops` 发起的操作也算。只列出真正改变的项，失败、跳过、取消的项不列；Pulse 之外的改动不报告（用 `pulse.directories` 的 watch）。`subscribe(kinds, ...)` 用 `PULSE_FILE_EVENT_MASK(kind)` 过滤，0 表示全部；每个会话最多 8 个订阅；单个事件最多 1024 项，超出时 `total_count > item_count`。路径是 UTF-8 绝对路径，只在回调期间有效。`App::OnFileOperation(fn, kinds)` 的回调参数是拥有所有权的 `FileEvent`（`kind`、`items[{source, destination}]`、`Truncated()`）；底层客户端是 `FileEventsClient`。

## 原生命令与选择

`manifest.json` 支持可选 `contributes.icons`（最多 32 个自定义多图层 SVG Path 矢量图标）与 `contributes.commands`（`id`、`title`、可选 `icon`/`groupIcon`/`primary`/`separatorBefore`/`separatorAfter`/`hidden`/`checked`/`toolbar`/`shortcut` 及 `"background"` 空白目录右键类型，最多 32 项）声明静态元数据，使宿主在零加载状态下于命令面板和右键菜单展示入口，并在首次触发时激活 DLL。动态矢量图标可通过 [icons.h](include/pulse/icons.h) 查询 `pulse.icons` V1/V2 注册/更新/注销（V2 新增 `resolve_icon`，可将本包静态 `contributes.icons`、动态名称、`#id` 或内置图标统一解析为 `PulseIconId`）；动态命令则通过 [commands.h](include/pulse/commands.h) 查询 `pulse.commands` V1/V2，在 `PulsePluginEntryV1` 中注册，支持 `update_command` 与 `set_command_flags`（如 `PULSE_COMMAND_HIDDEN` 动态显隐、`PULSE_COMMAND_CHECKED` 勾选态）且保持命令 ID 与工具栏固定标识不变。图标支持全部 68 个内置 Fluent 矢量图标（`PULSE_ICON_*` `0..67` 或名称）及插件自定义矢量图标。条件支持选择数量范围、文件/目录/空白目录背景（`PULSE_COMMAND_BACKGROUND`）类型以及小写带点扩展名的包含或排除列表。扩展名最多 32 项，每项 32 字节。

命令出现在宿主菜单中，可按稳定标识 `native:package:command` 保存到现有 `toolbar_tools` 工具栏配置。菜单 token 仅当前实例有效，停用或注销后失效。快捷键仅在所属宿主主界面派发，内置快捷键优先，文本编辑器不派发插件快捷键；同 owner 的重复命令标识或快捷键拒绝注册。宿主在调用时重新检查条件，并把最新已加载选择传给命令回调；停用等待在栈回调结束后卸载。

`PulseContextV1.get_selection` 同步回调提供当前目录、条目的绝对路径、名称、目录标志和 `selection_revision`，只读取已加载快照，不访问磁盘。普通目录未选中时成功返回零条，仍含目录。最多4096条、合计4 MiB UTF-8；超限返回 UNAVAILABLE，不截断。加载期间返回 STATE，不支持的虚拟/内容视图返回 STATE 或 UNAVAILABLE。回调字符串和数组仅在回调期间借用，后台任务须先复制；不允许递归读取。停止会抑制后续回调，当前回调可完成。

[sdk/native/samples/archive](samples/archive/plugin.cpp) 是 SDK 多文件归档参考样例，演示“解压到此处”“解压到…”和“添加到压缩包…”命令注册、选择传递、预览读取器（`archive_reader.cpp`）、后台任务（P1.4）、同卷暂存提交（P1.5）、设置页（P1.6）以及本地路径 7z/ZIP 写入参考（P1.10）。主仓库另提供独立官方 `extensions/7zip/` 扩展候选与 [archive-dialog](../../examples/native/archive-dialog/README.md) 脚手架模板，通过 [dialogs.h](include/pulse/dialogs.h)（`pulse.dialogs` V1/V2 宿主自绘 Fluent 模态对话框，支持 `password` 掩码表单、1–3 个底部按钮，V2 新增对话框内命令订阅 `subscribe_command`、动态替换模型 `update_model`、同步读取状态 `get_state` 及嵌套 [pickers.h](include/pulse/pickers.h) 选择器自动父窗口协调）对接归档工作流。


**工具栏按钮（`PULSE_COMMAND_TOOLBAR`）**：命令带上这个标志（manifest `"toolbar": true`，或 `App` 里 `Command(...).Toolbar()`），宿主第一次看到它时自动把命令固定到工具栏一次。每个包最多 2 个；工具栏已满或命令处于 `HIDDEN` 时不固定。用户在「自定义工具栏」里移走后不会再自动加回，之后去掉这个标志也不会取消固定。按钮的启用状态按命令的选择条件实时计算，点击和右键菜单里执行同一个回调。
## 预览提供者（P1.3 已验收）

通过 [preview.h](include/pulse/preview.h) 查询 `pulse.preview` V1，在入口的 owner UI 线程调用 `register_provider` / `unregister_provider`。每实例最多 16 个提供者，扩展名为 2–32 字节的小写带点 ASCII，如 `.7z`、`.rar`。当前 `PULSE_SDK_PREVIEW` 为 `0`。

宿主在后台线程执行提供者，每实例最多同时运行2次；共享 userdata 必须同步，建议每次回调创建独立读取器。此回调不在 UI 线程，禁止直接调用 UI 接口。循环读取时检查 `request->cancelled(request->context)` 并及时返回。宿主在选择变化或停用后丢弃旧结果，等待全部提供者返回后才卸载 DLL；插件若不合作返回，卸载也需继续等待。

`request->publish` 只在当前回调工作线程调用，并在返回前复制借用的数据；一次回调最多成功发布一次，返回 `PULSE_OK` 却没有结果视为失败。不得保存 request、publish/cancel context 到回调结束以后，不得跨 ABI 抛异常。下面是没有条目的有效归档响应，用于说明内存寿命；真实读取示例见 `samples/archive/archive_reader.cpp`：

```cpp
#include <pulse/preview.h>
static PulseStatus PULSE_CALL Preview(void*, const PulsePreviewRequest* request) {
    if (request->cancelled(request->context)) return PULSE_ERROR_STATE;
    PulsePreviewResult result{};
    result.size = sizeof(result);
    result.kind = PULSE_PREVIEW_ARCHIVE;
    result.format = {"7Z", 2};
    // Populate entries from this invocation's reader, checking cancellation.
    // Entry strings/arrays need only remain alive until publish returns.
    return request->publish(request->context, &result);
}
```

归档结果最多4096项，路径合计最多4 MiB UTF-8，每路径最多32768字节，格式名最多128字节；`modified_ticks` 使用 Windows FILETIME。位图为预乘 BGRA，宽高均为1–4096，`stride >= width*4`，`byte_count == stride*height` 且最多16 MiB。提供者只读源文件，不把结果发布当作文件修改。

`PULSE_PREVIEW_UI_MODEL` 结果通过 `model` 借用 `PulseUiModelTree`。宿主在提供者工作线程调用与 `pulse.ui.model` 相同的 `ConvertUiModel` 转换并复制模型，在快速预览与详情窗格使用现有停靠控件显示；支持模型本地状态和动作，沿用 `pulse.ui.model` 预算上限（384 节点、深度 12、128 状态键、单串 4096 字节、总计 256 KiB）及对 `data_source`、`context.*` 绑定、`action.data_operation` 的限制。V1 提供者（或未提供 `on_command` 的 V2 提供者）拒绝声明命令（`command_count > 0` 返回 `PULSE_ERROR_UNAVAILABLE`）；V2 提供者通过 `register_provider_v2` 绑定 `on_command` 后可在 UI 线程接收已声明命令并通过 `set_states` / `update_model` 动态更新预览面板。V2 `PulsePreviewResult` 同时扩展了 `PULSE_PREVIEW_TEXT`、`PULSE_PREVIEW_MARKDOWN`、`PULSE_PREVIEW_TABLE`、`PULSE_PREVIEW_TREE`（≤512 KiB UTF-8）与 `PULSE_PREVIEW_HEX`（≤256 KiB 原始字节），并放行合法 `pulse:vfs:...` 路径参与预览和缩略图生成。

### 网格缩略图与 C++ 封装

注册时 `PulsePreviewProvider.flags` 带 `PULSE_PREVIEW_PROVIDER_THUMBNAIL`，同一回调还会为该扩展名的本地文件提供图标/大图标等网格视图的缩略图：此时 `request->purpose == PULSE_PREVIEW_PURPOSE_THUMBNAIL`，`pixels` 是想要的长边像素。缩略图只采用位图结果；返回错误、发布其他种类、被取消，或约 2 秒内拿不到工作槽时，宿主回退到系统缩略图。缩略图调用来自宿主缩略图线程，与预览共用每实例 2 个并发调用，可能连续请求很多文件，请保持快速并勤查取消。宿主会把更大的位图缩小，并按路径、大小、修改时间缓存到内存和磁盘；停用插件后，磁盘里已缓存的缩略图要等文件变化或清理缓存后才会消失。

`flags` 与 `purpose` 都是追加字段：按旧头文件大小注册的描述符仍可注册，只是只提供预览；旧宿主会忽略 `flags`，不会请求缩略图。读 `purpose` 前先确认 `request->size` 覆盖该字段（C++ 封装已处理）。未知 `flags` 位返回 `PULSE_ERROR_ARGUMENT`。

C++ 封装（`pulse/client.hpp`、`pulse/app.hpp`）：

```cpp
PulseStatus OnStart() override {
    return AddPreview(".sketch", [](const pulse::sdk::PreviewContext& request) -> PulseStatus {
        if (request.Cancelled()) return PULSE_ERROR_STATE;
        const uint32_t edge = request.Thumbnail() ? request.Pixels() : 512;
        std::vector<uint8_t> pbgra = RenderSketch(request.Path(), edge);   // 预乘 BGRA
        return request.PublishBitmap(edge, edge, pbgra.data());
    }, PULSE_PREVIEW_PROVIDER_THUMBNAIL);
}
```

`PreviewContext` 还提供 `PublishArchive(format, items)` 和 `PublishModel(tree)`。`App` 停止时自动注销；回调仍在运行时会短暂重试，仍未返回则保留回调数据，避免释放工作线程还在使用的内存。不使用 `App` 时可直接用 `PreviewClient::Register(ext, fn, flags, provider)`。

## 交互式预览视口（pulse.preview.viewport，实验）

`pulse.preview.viewport` V1（[公开头](include/pulse/preview_viewport.h)）允许原生插件通过共享 DirectComposition surface 句柄（由 `DCompositionCreateSurfaceHandle` 创建并绑定到 flip-model 交换链）在快速预览与详情预览内容区下方直接合成交互式视口（如 3D/CAD）。注册、注销及全部会话/宿主回调均在 owner UI 线程运行；后台线程更新须经 `pulse.dispatch` 切回 UI 线程。每实例最多 16 个提供者，可与 `pulse.preview` 共用扩展名；透明 DirectComposition 可用时宿主优先使用视口，不可用或会话创建失败时自动回退到 `pulse.preview`。

## 线程和生命周期

**何时激活**：宿主只在需要时加载并激活 DLL（`activate`，SDK 里就是 `OnStart`）。

- 首次使用 `contributes.commands` 声明的命令、打开本包设置页、需要本包预览或缩略图时激活。
- 没有声明 `contributes.commands` 的包（只放状态栏项、详细信息列、角标或目录/选择/文件操作钩子，或在 `OnStart` 里动态注册命令）在每个主窗口打开约 0.4 秒后激活。
- 声明了 `context.events` 资源的包（要目录/选择/文件操作事件）即使带静态命令，也默认随窗口启动。
- manifest 根字段 `activation` 可以改变默认：`"startup"` 让带静态命令的包也随窗口启动（例如命令 + 状态栏项、详细信息列），`"onDemand"` 让上面两类包只按需启动。
- 激活失败的同一构建不再自动重试；在设置里关闭再打开即可重试。


生命周期、接口查询、UI/资源调用与回调均在拥有页面的宿主 UI 线程。例外是 `pulse.dispatch` 的 post/cancel 和 `pulse.ui.data` 的 publish，可从任意线程调用；`pulse.preview` 提供者及其 publish 在宿主工作线程运行；`pulse.tasks` 的work/report及 `pulse.staging` 除choose_destination外的调用遵守下方各自的worker契约。DLL 不应在该线程执行长时间计算或阻塞 I/O；自行管理的后台线程不能直接调用其他 UI 接口。异步文件回调保证晚于发起函数返回，回复内存仅在回调期间借用。DLL 需自行复制数据；数据提供者请求视图也仅在请求回调期间有效，publish 则在返回前同步复制整页借用数据。

停用时取消未完成请求、撤销订阅并关闭页面。`cancel_request` 抑制尚未派发的回调，不等于取消已经提交的任务；任务应显式调用 `task_cancel`。宿主等活动回调返回后才可卸载 DLL。`destroy` 返回前插件必须结束所有自有线程和回调，不能跨 ABI 抛异常。支持受控关闭，不承诺任意热卸载或对插件崩溃的隔离。

固定错误码和函数的具体借用规则以公开头及机器清单为准。MCP `describe_extension_api` 的 `nativeSdk` 字段及源码包的 `bundle_native_sdk.py describe` 只读提供此原生清单，不接入原生执行或授予权限。另有单独的 原生作者 MCP（本页），可在作者工作目录创建/构建/打包/验证/安装工程并诊断宿主；显式 `allowNative=true` 才能安装/启动原生代码。其 `native_host_run` 只确认宿主启动，不宣称插件加载或 UI 验收成功。`developerFeatures` 描述声明/作者工具契约；当前可查询的原生服务以 `nativeSdk.interfaces` 和公开函数表为准。JavaScript 插件运行层已移除。

## 事件、工作线程与 C++20 便利层

`pulse.ui.events` 订阅状态变化，按键合并为一轮最终值，区分 USER / PROGRAMMATIC，附带单调 revision，不发送初始快照或 IME 预编辑。成功更新树会丢弃旧批次，保留仍存在键和 all-key 订阅，仅删除键的订阅退休；回调内更新树会终止旧批次剩余监听者。回调内写状态在下一轮通知，不递归。

`pulse.dispatch` 提供有界 128 项 worker→UI 投递。回调可能早于 post 返回；cancel 返回 OK 才保证回调不会再开始，STATE 不能作为释放正在运行 userdata 的许可。普通 UI 接口仍不允许后台线程调用。

`client.hpp` 是可选 C++20 层，提供 `Panel`、`Subscription`、`DispatchQueue`、`IconsClient`、`DiagnosticsClient`、`PickerClient`、`DialogSession`、`WorkbenchClient`（均支持 `TryQuery(host)` / `Init(host)` 与移动所有权）以及 `CanvasBuilder`（含 `PointerState`）、`ModelNode::PathRow` / `LabeledField` 和字符串状态读写。`ModelNode` 另有类型化构造（`VStack`、`HStack`、`Card`、`Label`、`Button`、`Toggle`、`Input`、`Search`、`Dropdown`、`ListBox`、`NavItem`、`Crumb`、`Section`、`FileItem`、`StatusBar`）和常用字段简写（`Text`、`Command`、`State`、`Glyph`、`Kind`、`Role`、`Gap`、`Flex`、`Padding`、`Tooltip` 等），无需逐个写 `String(&PulseUiModelNode::text, …)`。functor 与共享生存期留在 DLL，ABI 仍是 C 函数指针和 userdata。RAII 对象在 UI 线程销毁；销毁队列前必须 join 所有生产线程。队列 Close 不替调用者 join，也不承诺恶意或不可取消任务可安全卸载。

[reactive-panel](../../examples/native/reactive-panel/README.md) 使用 std::jthread 合作取消、最新代次与当前输入双重检查。真实宿主验收 9 PASS、两张应用内图、exit 0，仓库证据 `build-extensions/native-reactive-ui-01/report.json`；封装现有 28 项定向生命周期及模型所有权测试。此证据不表示所有宿主能力或全部 UI 模型交互已开放/验收。

### V2 锚定预览与悬停取消

`PulseWorkbenchV2::reveal_path_from_rect` 在原有定位模式之外接受以下模式；`origin_rect` 使用屏幕坐标，接口结构与原有模式 0–2 的值保持不变：

- `PULSE_NAVIGATE_PREVIEW`（3）：调用宿主预览界面，不导航文件标签页。
- `PULSE_NAVIGATE_HOVER_PREVIEW`（4）：使用宿主悬停预览偏好与停留时间，不激活 owner 窗口。
- `PULSE_NAVIGATE_DISMISS_HOVER_PREVIEW`（5）：取消时仍须传入此前悬停请求的同一路径，以免旧取消请求关闭已切换目标的预览。

这三个模式仅用于 V2 的 `reveal_path_from_rect`，不扩展 V1 的 `reveal_path`。成功查询 V2 不代表旧宿主实现了新模式；调用方须处理 `PULSE_ERROR_ARGUMENT` / `PULSE_ERROR_UNAVAILABLE`，不得将请求失败视作已经打开或取消预览。

## 生命周期与崩溃恢复

插件代码在 Pulse 进程执行。激活、UI 与普通服务调用遵守 owner UI 线程；后台算法由插件管理，通过 dispatch 回投。停用时停止发布，撤销订阅，取消后台工作并结束线程，再销毁实例；跨 ABI 不传 STL 对象、不释放对方内存、不传播异常。线程例外以各公开头为准，例如 ui.data.publish 的排队语义。

激活前记录插件 id 与 DLL 哈希；崩溃日志按故障地址归因到已登记 DLL。下次正常启动停用相同构建并提示一次，重新启用会清除崩溃记录。开发重载模式不应用此停用策略。原生崩溃仍会结束整个宿主进程；归因只覆盖已登记插件映像内的故障地址。

## SDK 1.0 的交付范围

UI 已统一为 pulse.ui.model。原生命令贡献与多文件包已提供；插件预览提供者的 archive/bitmap/UI-model 接口及两处宿主预览已验收；宿主可见插件任务已实现接口与源码、真实宿主验收已通过；同卷暂存提交已加入公开接口与样例，P1.5真实宿主验收已通过；插件设置页已接入，P1.6真实宿主验收已通过。样例位于 examples/native 与 sdk/native/samples/archive，压缩包样例包含命令入口、选择上下文及独立归档预览读取器；`verify-archive` 已接入真实解压到私有临时目录并清理的工作流，真实宿主验收已通过；extract-here/extract-to已接入P1.5同卷暂存提交，真实宿主验收已通过；压缩创建已通过P1.10本地路径范围验收。

## Manifest 当前字段

只接受 `apiVersion`、`id`、`name`、`resources`、`native`、`activation`、`contributes` 和 `showcase`；`activation` 见「线程和生命周期」；旧声明式 `commands`、`toolbar`、`palette`、`workflows`、`panel`、`runtime` 均已移除并明确报错。可选 `contributes.commands` 提供零加载静态命令发现，动态命令通过 `pulse.commands` 在入口注册，模态对话框通过 `pulse.dialogs`（[dialogs.h](include/pulse/dialogs.h)）展示，主页面与设置页由 DLL 通过公开 UI 接口创建。模板可暂不含 `native`，打包前由 `native-manifest` 注入 DLL 哈希和入口信息。可选 `native.files` 声明相邻私有 DLL 和资源的文件名与哈希，使用 `native-manifest --file PATH` 生成；CNG RSA 密钥生成（`package_signing.py keygen`）、整包升级、发布者连续性校验、`package_signing.py rotate` 密钥轮换、回退以及 `pulse_ext.py gc` 孤立版本清理见 [打包文档](../../docs/native-packages.md)。

`pulse.preview.unregister_provider` 分两阶段完成：调用即撤下提供者并取消工作，之后不再开始新请求；仍有回调运行时返回 `PULSE_ERROR_STATE`。此时必须保留 userdata，在 UI 线程重试至 `PULSE_OK` 后释放，或一直保留到 `destroy`。返回 STATE 不表示回调已停止，不得提前释放读取器或回调共享状态。

## 插件后台任务（P1.4 已验收）

[tasks.h](include/pulse/tasks.h) 的 `pulse.tasks` V1 提供 UI 线程 `create/cancel/get/release`。描述符含 `size/title/type/work/user/on_cancel`，title/type 各1–128 UTF-8字节；宿主接纳任务后启动自己的 worker，最多两个并发、16个保留任务，其他任务排队。创建达到上限时可淘汰最早终态记录，任务ID永不复用。

worker收到 `PulseTaskContext` 的 `id/report/cancelled`。`report` 可在任意线程调用，同步复制 `percent`、完成/总项目数、完成/总字节数、`current_item` 与 `error`；百分比为0–100或 `UINT32_MAX`（不确定），完成计数不超过总数，完成计数与确定百分比不得倒退。当前项目最多32768 UTF-8字节，错误最多4096字节。report仅在work返回前有效，自建报告线程必须先结束。

work返回 Completed、Partial、Failed 或 Cancelled；Running/Cancelling由宿主管理，终态不可改写。取消只按准确任务ID发出合作信号，`on_cancel` 在UI线程最多调用一次；清理期间仍可report错误，返回Failed不会被取消标志改成Cancelled。取消不承诺回滚。

`get` 回调只在调用期间借用文本。插件必须保留userdata直到查询观察到终态、release成功或destroy，因为work返回后仍可能待派发取消回调。停用取消队列和在途工作，宿主保持DLL直到worker、取消回调和UI终态处理全部结束。任务桥接及压缩包后台任务已通过真实宿主验收；向用户目标目录发布输出使用下节P1.5暂存接口，当前新增流程的真实宿主验收已通过。

`verify-archive` 的源码已接入 `archive_tasks.h/.cpp`：使用真实7-Zip读取器解压到进程/任务独占临时目录，完成或取消后清理，不向用户目标目录发布输出。提取失败或临时文件清理失败返回Failed并保留错误；取消仍需等待清理结束。真实宿主已验证任务窗口、进度胶囊、成功、失败、中途取消及停用清理；P1.5同卷暂存提交已加入样例，已验收。

P1.4定向验证：`pulse_native_tasks_test` 45项、`external_tasks_test` 49项通过；读取器46项覆盖真实7z/RAR及256 MiB提取，进度按成功WriteFile字节累计，取消后实际文件大小与已报告字节一致。真实宿主 `p14-task-large-accepted` 使用2 GiB提取，验证成功、失败、18%时取消、停用清理及既有操作窗口/进度胶囊；`native_host_diagnose` 返回matched。这些P1.4结果不替代新增P1.5目标输出提交验收。

## 同卷暂存与提交（P1.5 已验收）

公开 [staging.h](include/pulse/staging.h) 的 `pulse.staging` V1 将私有生成目录与用户目标分开。UI线程的 `choose_destination` 显示宿主目录选择器，在同步回调中借用UTF-8路径；取消选择不创建任务。复制路径后才能交给worker。其余 `create/commit/get/cancel/release` 可从worker调用；不要在UI线程自行扫描或写文件。

`create(destination, callback, userdata)` 返回接纳结果，之后在宿主worker回调同卷私有目录及stage ID。回调路径仅在回调期间有效；接纳后即使取消也必须保留userdata并等待回调结束。写入只限该目录，禁止自行把输出移动到目标。写入线程及所有句柄结束后调用 `commit`；接纳不表示用户已确认或文件已交付。宿主检查普通树、展示标准确认并通过普通文件操作处理冲突、取消及撤销记录。`get` 在调用线程同步回调借用状态，必须复制错误文本；区分Completed、Partial、Failed、Cancelled，取消不承诺回滚已经发布的文件。

`cancel` 只发合作取消；已提交后继续每10ms检查取消和 `get`，观察终态后才能 `release`。未提交stage也可release。release返回OK只表示异步清理被接纳，不代表磁盘目录已经删除；清理诊断及卸载等待由宿主生命周期管理。停用后禁止create/commit，但get/cancel/release保留到destroy，宿主等待插件writer退出后才清理剩余目录。Stage ID属于当前实例，最多16个；路径及树预算以公开头为准。

当前发布目标仅支持本地绝对路径（含长路径）；UNC及网络目标尚不支持。宿主通过同卷Move发布stage输出，Replace先保留目标旧版本。生成输出的undo/redo仅限当前会话，不写入持久化历史；redo目标被重新占用时保守失败并保留恢复项，待冲突解除后可重试，不另存新名后继续沿用旧路径历史。

正常stage的release清理与旧版本备份是两条不同生命周期：`.pulse-generated-original-*` 保存Replace前的用户内容，不随stage释放而删除。历史被淘汰或宿主退出后，这些备份可能保留在目标旁供手工恢复；当前不承诺自动垃圾回收或崩溃后恢复历史。不要把保留旧版本误报成stage清理失败，也不要把release接纳当作备份已删除。

归档样例的 `extract-here` 使用归档父目录，`extract-to` 使用宿主目录选择结果，只支持实际读取器支持的 `.7z` / `.rar`。任务先将真实输出写到宿主stage；提取进度映射到0–90%，提交阶段保持90%并说明等待宿主确认和文件操作，只有提交Completed才显示100%。它不把提取成功误报成发布成功；Partial及提交错误保留为终态。`verify-archive` 仍只验证私有临时输出并清理；`compress` 使用已保存格式和级别生成7z/ZIP，再通过同一暂存提交接口发布。P1.5真实宿主已验证选择/确认取消、真实发布、冲突Replace、定位、撤销重做及暂存清理，安装/升级/回退三轮均通过。关闭writer后清理与卸载等待另由暂存生命周期测试覆盖。

P1.5定向证据：`pulse_native_staging_test` 40项、`pulse_generated_output_test` 28项通过；公开头在调用方pack(1)下的ABI布局检查通过。`build-extensions/p15-staging-host-final/profile/{installed,upgraded,rolled-back}/report.txt` 记录真实宿主结果，`staging-confirm.png` 和 `staging-conflict.png` 为应用内帧复制截图。生成文件重做绑定本次撤销的精确回收项，支持同路径多代版本；回执不确定时阻止重复撤销，保留用户重建文件。MCP `native_host_diagnose` 返回 `catalogMatches=true`。

## 插件设置页（P1.6 已验收）

`pulse.settings.pages` V1 的create(title,tree,page)同步复制既有UI-model树，每个包会话最多一页，挂在宿主增强包设置区；所有调用和回调在owner UI线程。V2（`PulseSettingsPagesV2`）在此基础上新增多标签页（最多 6 个标签页，`create_tab`）、页头保存状态胶囊（`set_status`）及实时只读侧边预览面板（`set_side_preview`）。page也是普通panel ID；query仅提供该页专用的 `pulse.ui.model`、`pulse.ui.events` 与 `pulse.ui.data` 表，独立于插件主面板，不提供mount。remove或停用使ID与订阅失效，专用context保留到会话destroy；回调借用文本须立即复制，userdata保留到当前回调返回。

持久化复用 `pulse.resources.settings_get/set`，接纳请求不表示保存成功，只有完成回调可显示Saved。样例以单键 `archive.preferences` 保存版本化值（`1\n格式索引\n级别索引\n目录`，总计最多1024 UTF-8字节），使用expected_version做CAS避免多字段部分保存。version_conflict不覆盖外部修改：重新get版本，保留草稿，明确要求用户再次Save；请求失败提供Reload/Save重试。停用/销毁取消未完成resource请求，不回滚已提交设置。

归档页提供默认解压目录、Browse、压缩格式7z/zip和级别Store/Fast/Normal/Maximum。空目录表示归档所在目录；extract-to使用已保存目录作为宿主选择器初始位置，extract-here仍固定归档父目录。格式和级别用于下一次压缩创建；未保存草稿不影响任务。引擎面板与设置页可独立存在。P1.6已通过真实页面、跨进程持久化、冲突及停用重载验收。

```text
用pulse/settings_pages.h注册每实例一页原生UI-model设置，不另造窗口或HTML控件。
在UI线程create/query/remove，通过专用query取得ui/model/events，保留主面板独立context。
回调借用值及时复制；resource请求userdata保留到完成或取消，销毁前取消请求。
用settings_get/set版本CAS持久化；仅完成回调报告Saved；冲突保留草稿、刷新版本并明确重试。
默认提取目录用于extract-to初始位置，extract-here语义不变；压缩格式/级别用于P1.10真实压缩创建。
验证加载、失败、冲突、停用、重新打开与重启保留，不把独立构建成功当作宿主UI验收。
```

P1.6交付证据：`pulse_native_settings_pages_test` 23项、公开头ABI布局检查通过；`test_native_multifile_ui.py --settings-fixtures` 的 `build-extensions/p16-settings-host-verified` 安装/升级/回退三轮通过。应用内截图覆盖设置入口、浅色页、深色窄页及滚动后Save可达性。目录允许空值或本地绝对路径，拒绝相对/UNC/换行并保留草稿。模型辅助函数只设置适用于该控件的present字段，Stack/ScrollView不能携带text字段，即使空串也会验证失败；参照归档样例的显式Text标签。


## P1.7 C++20 开发便利层（2026-11-08）

包含 `pulse/client.hpp` 即可使用拥有数据的 `ModelNode`、`ModelRow`、`ModelColumn`、`ModelTree`，由构建器填写 present 和数组视图。控件仍是 Pulse 原生模型，宿主保留属性、可访问性标签及状态绑定验证。输入框、下拉框必须提供 text 标签；布局中另有文字标签不能替代它。

```cpp
using namespace pulse::sdk;
using N = PulseUiModelNode;
auto tree = ModelTree(ModelNode(PULSE_UI_MODEL_STACK, "root").Children({
    ModelNode(PULSE_UI_MODEL_TEXT_INPUT, "query")
        .String(&N::text, "Search").String(&N::state, "query")}))
    .State("query", "");
// model 为 Host::Query 得到的 PulseUiModelV1。
uint64_t panel = 0;
auto status = model.create(model.context, View("Example"), &tree.Build(), &panel);
```

构建器拥有字符串及子节点；Build 返回借用视图，只可在所属对象下次修改、Build、移动或销毁之前使用，宿主 create/update 同步复制。复制或移动后重新 Build，禁止缓存旧指针。显式空字符串、false、0、空数组与未设置属性不同。

`Subscription` 管理 UI 订阅，`CommandRegistration::Register` 接受命令描述符与 lambda，移动句柄转移注销责任；回调可自行 Reset，异常不会跨 C ABI。`DispatchQueue` 支持工作线程投递 UI lambda；Close 不负责 join，销毁前必须结束生产线程。

`TaskGroup::Start(title, type, work, on_cancel, &id)` 把 lambda 交给宿主工作线程，out 必须非空；UI 线程调用 Collect 回收已成功 release 的终态任务。CancelAll 只请求取消，不等待完成。未知任务 ID、释放失败仍保留捕获对象；必须等 Collect 清空，或宿主排空工作线程和取消回调后的插件 destroy 才销毁 TaskGroup，禁止回调内销毁组。所有 STL 对象和捕获分配留在 DLL，C ABI 未改变。

压缩包样例的设置树、引擎状态树、UI 订阅、命令和后台任务已迁移；目录工作台的模型与订阅也已迁移。定向 wrapper_test 共 28 项通过。真实宿主证据：`build-extensions/p17-settings-host-final`（安装/升级/回退与设置持久化）、`build-extensions/p17-archive-host`（真实 2 GiB 解压取消、停用排空、发布/冲突/撤销重做）、`build-extensions/p17-workbench-host`（18 项，通过应用内截图核对）。

P1.8 UI API 收敛已完成（SDK 1.0.0 Release）；P1.9 旧压缩下载包已移除；P1.10真实压缩创建已验收，格式和级别为实际任务偏好。本阶段没有引入 JavaScript 运行时。

## ABI 1.0 冻结分层与弃用规则

当前版本为 SDK 1.0.0 Release（`PULSE_SDK_PREVIEW = 0`）；ABI version 1 是入口协议版本。共 **34 个可查询宿主服务接口**（加上核心入口 ABI），在 `api-catalog.json` 中显式划分为两档稳定性层级（完整契约、兼容性矩阵、至少 2 个次版本且 180 天的弃用窗口与迁移剧本见 [生命周期、支持窗口与迁移策略][lifecycle-policy]）：

- **`frozen`（核心入口 ABI + 12 个宿主服务接口）**：核心入口（`PulseHostV1`、`PulsePluginV1`、`PulsePluginEntryV1`、`PulseStringView`、`PulseStatus`）以及 `pulse.files`（V1/V2 前缀演进）、`pulse.resources`、`pulse.dispatch`、`pulse.directories`、`pulse.context`、`pulse.fileops`（V1–V5 前缀演进）、`pulse.commands`（V1–V3 前缀演进，V3 新增 30 ms 弹窗前动态右键菜单钩子 `register_menu_provider` 与 3 次超时 30 秒自动熔断）、`pulse.preview`（V1–V2，V2 新增 `TEXT`/`MARKDOWN`/`TABLE`/`TREE`/`HEX` 富格式预览与交互式 `UI_MODEL` 命令回调）、`pulse.tasks`、`pulse.staging`、`pulse.settings.pages`（V1–V2 前缀演进，V2 新增多标签 `create_tab`、`set_status` 与 `set_side_preview`）、`pulse.dialogs`（V1–V2 前缀演进，V2 新增对话框内命令订阅 `subscribe_command`、`update_model` 与 `get_state`）纳入 1.x 二进制冻结基线，仅允许按结构体前缀追加字段或新增接口名演进。
- **`experimental`（22 个接口）**：`pulse.palette`、`pulse.ui.model`、`pulse.ui.events`、`pulse.ui.data`、`pulse.ui.mount`（V1–V3，支持最多 8 面板停靠容器共存与 32 DIP Tab Strip，单面板零像素变化，`WORKSPACE` 与 legacy 侧栏仍单槽互斥）、`pulse.icons`（V1–V2）、`pulse.diagnostics`（V1–V2，`diagnostics.h` 会话级结构化错误诊断与任意线程限速日志 `log`）、`pulse.pickers`（`pickers.h` 通用打开/保存/选目录及带拼音匹配的 QuickPick）、`pulse.workbench`（V1–V3，胶囊提示、通知卡片、路径定位/受控虚拟导航、锚定预览、内置文本对比与剪贴板写入）、`pulse.tray`、`pulse.search`、`pulse.shell`、`pulse.associations`、`pulse.vfs`（支持 `PULSE_VFS_CAP_SIDEBAR` 侧栏可见）、`pulse.columns`（支持 VFS 与 V2 数值排序/分组）、`pulse.statusbar`（按窗口隔离）、`pulse.fileevents`、`pulse.messaging`（V1/V2 服务、事件、发现和异步调用）、`pulse.actions`（V1–V4 导航、标签、分栏、视图、当前列表分页、选区操作与工作区事件）、`pulse.decorators`（[decorators.h](include/pulse/decorators.h)，行底色/左条、多角标避让、文件名色、行尾双 Pill 与详情面板元数据卡片）、`pulse.sidebar`（[sidebar.h](include/pulse/sidebar.h)，按窗口隔离的自定义侧边栏分区与 2 层树，支持任意线程 `set_item_badge`）、`pulse.ai.tools`（[ai_tools.h](include/pulse/ai_tools.h)，受控 AI 工具 `ext__<pkg>__<id>` 与 150 ms 限时提示词上下文提供者，强制逐次交互确认且自动标注不可信边界）仍处于交互与宿主集成收敛阶段，尚未纳入二进制冻结；查询此类接口时必须处理 `PULSE_ERROR_UNAVAILABLE` / `PULSE_ERROR_ABI`（`TryQuery` 返回 `std::nullopt` / `App` 返回空指针）并优雅回退到 `frozen` 命令/任务流程。此外，`manifest.json` 声明式扩展支持 `contributes.iconThemes`（文件/文件夹 SVG 图标包）以及 `contributes.themes[].{wallpaper, material}`（非侵入式壁纸与材质预设）。

正式基线为 [windows-x64-msvc-1.0.json](abi/windows-x64-msvc-1.0.json)。预览 3 快照保留用于兼容性检查。

[lifecycle-policy]: ../../docs/extensions-sdk-lifecycle-and-support.md

未来1.0在明确支持的 Windows x64/MSVC ABI 范围内保持已发布接口名、版本、错误码和枚举数值，以及类型宽度、对齐、字段顺序/偏移、函数签名、调用约定和所有权/线程/取消语义。既有字段不可删除、重排或改变类型/偏移；仅当接口实现明确支持按调用方 size 读取和写入、忽略未知尾部且验证旧宿主降级时，才允许在尾部追加字段。当前头中存在要求准确 sizeof 的接口，不能仅因有 size 字段就假定支持协商；未验证协商的扩展使用新接口和新结构。破坏性变更必须使用新的接口名，不能仅提高同名接口查询版本来替换旧契约；旧接口继续提供。调用方遵守所查询接口的 size/version 契约，缺少新接口时明确降级或返回 unavailable。未知枚举值必须按各接口契约处理，不能当成功。

弃用须在发布说明和公开文档中标出首次弃用版本、替代接口及迁移步骤；1.x保留旧符号与原有语义，不复用其数值或改变其布局。删除或不兼容变更只能进入另行公布的新主版本，并提供迁移说明和兼容策略。安全修复若迫使限制旧行为，应明确记录限制和影响，不把 ABI 布局通过等同于行为兼容。

在 x64 Visual Studio developer prompt 中运行（仓库可先 call scripts\vcvars.bat x64；源码 SDK 使用已安装的 VS 开发者命令行）：

```text
python tools/extensions/check_native_abi.py check
python tools/extensions/test_native_abi.py
# 仅经人工审查、明确更新预览快照时运行；check 永不覆盖基线
python tools/extensions/check_native_abi.py generate
```

检查器自动遍历 include/pulse/*.h，记录全部当前支持的 C 结构、字段、typedef、函数指针、枚举与公开宏。MSVC 编译并实际运行探针测量 sizeof/alignof/offsetof、字段类型签名及枚举值；在调用方 pack(1) 下包含头文件并检查 pack 恢复。新头、类型、字段（包括尾部）或声明变化必须审查，未知声明语法直接失败，不能静默跳过。日志和完整差异默认写入 build-extensions/p32-abi；--include、--baseline 和 --build-dir 可指定隔离副本。

覆盖边界：这是当前简单 C 声明语法的严格检查，不是通用 C/C++ AST 或完整二进制兼容性证明；不覆盖 .hpp 便利层、DLL 实际导出、运行时能力和行为。数组/位域/union 等新声明须先扩展解析器与回归测试，否则拒绝。函数指针使用编译器规范化签名，同时保留声明 token 和 PULSE_CALL 宏，因此 x64 编译器归一的 __cdecl/__stdcall 源码变更仍会触发审查。参数名、等价 typedef 或宏写法变化也可能触发保守差异；工具链升级若改变 __FUNCSIG__ 文本需人工评估，不能盲目刷新基线。预处理指令本身不构成通用条件编译分析；当前平台的实际布局由探针保证，其他架构、编译器和条件分支不在本快照承诺内。

### P1.10 创建归档

`archive_writer.cpp` 只在插件worker中调用私有7z.dll。输入为本地绝对路径（含宿主提供的扩展盘符路径），stage必须为空；不支持UNC、重解析点和硬链接。限制：256个来源、4096个成员、64层、输入合计4 GiB。创建成功后由tasks/staging完成确认、冲突、撤销重做；writer不自行发布文件。

构建样例时传 `-DPULSE_ARCHIVE_WRITER_TEST=ON`，运行 `archive_writer_test.exe` 验证10个关键用例。真实宿主验收使用 `tools/extensions/test_native_compression.py`（宿主须开启PULSE_WITH_TEST_HOOKS），证据见主路线图P1.10。ZIP内容由Python zipfile独立回读。

## 连续 Slider（需要同步更新宿主）

`PULSE_UI_MODEL_SLIDER` 不改变 C 结构或枚举值。默认未指定 `kind` 的控件仍是旧版离散 `stops` / index。
新宿主支持 `kind="continuous"`：`options` 必须是 `[minimum, maximum]` 两个有限数值字符串，最小值小于最大值，范围在 ±1e9 内；它们不是刻度。必须声明 `state`，其值为范围内的浮点数字符串，禁止同时指定 `stops` 或整数 `value`。`text` 是标签、`helper` 是单位；绘制没有离散点。

可选 `command` 必须是已声明的命令。鼠标拖动以连续位置更新状态；释放（含最终坐标）、捕获丢失或失焦时，宿主先派发状态，再派发一次提交命令。键盘方向键按范围的 1% 调节，Home/End 到边界并提交；拖动中 Escape 恢复起始值后提交。插件应在状态回调做节流预览，在提交命令中持久化，不应每个 pointer move 保存文件。

初始树允许最多 128 个 state；`set_states` 及 local action 的单批更新上限为 64，较多状态分批更新；节点 384、深度 12、单串 4096 字节、总 UTF-8 256 KiB 等其他预算与 `pulse.ui.model` 一致。旧宿主会拒绝新 kind，而不是将连续值解释为旧 index，因此新控件插件应与本次宿主共同交付。
