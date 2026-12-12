# Repository Guidelines

## 多任务协作与版本管理（写入前必读）

- 本机唯一日常开发、集成、构建和打包入口为 `D:\pulse` 的 `main`。其他机器以 `git worktree list` 首项的 `main` 为准。旧目录、主题分支、旁路构建和已安装程序只供核对，不能按目录名、修改时间或版本号猜测主线。
- 开工先在仓库根目录运行 `python scripts/pulse_workspace.py status`，核对路径、分支、HEAD、`version.txt`、已有改动和占用。发现目录或分支不对、合并未完成、索引锁或冲突时先停写，核实原因。禁止自行删锁、切分支、重置、清理、暂存他人工作或把旧目录整份复制回来。
- 默认复用主目录。未经用户明确同意，不新增仓库副本、源码镜像、工作树、分支、根目录文件夹或旁边的 `pulse-*` 目录。确需隔离且经同意时，用 `codex/<任务名>` 和 Codex 的标准工作树目录，记录基准提交、负责人、回合入目标和收尾方式。获准的分支按约定单独核对，禁止绕过检查在主目录切分支。
- 写前用唯一任务名一次登记计划修改的文件或最小子目录，例如 `python scripts/pulse_workspace.py claim picker-1211-a src/ui/folder_picker_view.cpp src/bench/file_picker_view_test.cpp build`。构建、测试共用输出、打包分别占用对应的 `build`、测试输出路径和 `dist`。本地化修改同时登记 catalog 和生成文件。新增范围用新的任务名补充登记。主代理统一登记并分配互不重叠的范围。
- 登记被拒时先做无重叠的工作。已有修改先核对归属和差异，等待交接或取得明确授权后再接手，禁止为通过检查而清空现场。登记只协调遵守本规则的任务，不会阻止编辑器或其他进程写入。完成、取消或交接时用 `python scripts/pulse_workspace.py release picker-1211-a` 释放自己的登记。不要释放仍在使用的登记。遗留登记须核实原任务已结束后处理。
- 中间文件、截图、日志、样本和临时脚本都放在 `bench_data/<任务名>/`，同一任务复用同一目录。正式设计稿放在 `docs/design/`。不要把备份、补丁、测试数据或构建产物散落在仓库根目录。清理只处理本任务确认可丢弃的产物。收起工作树须经授权，验证已合入、无未提交或未跟踪工作，并检查忽略文件，禁止强制移除。
- 编辑前和提交前复核 HEAD、目标文件差异及暂存区。发生变化时重新比对并验证受影响部分。只提交本任务明确路径，优先 `git commit --only -m "..." -- <路径>`，禁止全仓暂存、覆盖他人暂存或顺手合并其他分支。同一文件混入他人改动时先协调拆分。除非另有指示，不推送、不打标签、不改版本、不安装、不发布。
- 构建前确认 CMake 缓存的源目录与当前主目录一致，不并发写同一构建目录。出包前核对提交、未提交差异、版本和所有组件来源，不能拿其他目录的旧二进制补包。交接说明路径、分支、提交、实际验证和遗留事项。

## 强约束：不要偷懒，不要作弊

- 对已授权的批量任务，一批完成并通过相关验证后，直接按优先级开展下一批，不以等待用户发送“继续”作为默认停点。维护已完成、待做、阻塞清单；单项受阻时先做其他独立项。范围内任务完成、用户叫停，或剩余工作确实需要用户决定或授权时再停。
- 不得以计划、文档、扩展名清单、编译成功或模拟结果冒充功能交付。按影响范围验证真实生产路径；记录命令、样本、失败、结果及未验证边界。不得伪造、挑选有利测量、删除失败用例或降低断言来制造通过。
- 宣称提速必须有同条件的新旧对照，区分后台请求、解码耗时和窗口首显。未测、未改善或退化要如实说明。不为凑批次数修改无证据的问题。
- 视频优化以播放正常、预览流畅为验收前提。缩略图速度不可代替播放验收；涉及共享资源时，在后台抽帧负载下核对播放出帧、时钟、暂停和跳转，披露首帧或卡顿回退。不要用降低播放画质、帧率或关闭音轨换取跑分。
- 连续执行不等于扩大授权：不得因此覆盖用户文件、安装发布、打断用户桌面或跳过必要审批。

## 工作范围与执行方式

- 以用户当前请求和本次改动为边界，保留已有未提交修改，不顺手重构或修复无关问题。
- 简单修改、构建和已有命令验证直接完成，不启动子代理。仅在复杂工作存在可独立并行的明确子任务时使用代理。
- 子代理使用 `fork_turns="none"` 或等效的不继承上下文选项；工作包只包含目标、目录、相关文件或符号、修改边界、约束和验收条件。禁止递归委派，返修复用原代理，主代理不重复执行已委派工作。
- 优先用 `rg` 定位，再读取必要代码段；审查从本次 diff 和验证结果开始，避免重复全面扫描。工具输出保留结论和诊断所需内容。
- 完成后简要汇报改动、实际验证结果和未解决问题；不要把编译成功等同于功能验证通过。

## Project Structure & Module Organization

Pulse is a Windows C++20 file manager using Win32, Direct2D, and DirectComposition:

- `src/app/` owns state, navigation, preferences, and the main window; `src/ui/` owns rendering, layouts, Fluent controls, thumbnails, and drag/drop.
- `src/fs/` and `src/ops/` provide directory snapshots and asynchronous operations.
- `src/index/`, `src/preview_host/`, and `src/shell_host/` isolate search, previews, and Shell COM; protocols live in `src/ipc/`.
- `src/bench/` contains benchmarks/tests, `assets/` contains SVGs, and `bench_data/` contains generated fixtures.

Keep implementation inside the owning module. Do not move blocking filesystem, preview-provider, or Shell work onto the UI thread.

Split features into focused `.h/.cpp` files instead of growing unrelated logic in `app_main.cpp` or another catch-all. Reuse existing models, helpers, controls, layout primitives, and tokens. Keep interaction, spacing, colors, states, and naming consistent.

## 主窗口与文件对话框共用浏览组件

- 修改侧边栏位置、文件选择、分组、滚动、悬停、表头菜单和媒体列时，先查 `src/app/browser_*.h`、`src/ui/browser_*.h` 及现有渲染器。共用规则只维护一份。通过宿主适配器传入可用操作和偏好写入方式，不把主窗口的 `AppState` 或设置写入逻辑带进对话框。
- 对话框保留调用方的根目录和可见性限制、筛选、多选许可、文件名、重名确认、提交与取消。修改共用行为时，按影响范围同时验证主窗口和对话框。改动共享位置协议时，覆盖旧宿主回退、空数据与失效发布者。

## Build, Test, and Development Commands

Use an x64 Visual Studio developer prompt with MSVC, CMake 3.25+, and Ninja:

以下为按需选择的命令，不是每次任务必须依次执行的清单：

```powershell
# 默认：仅构建受影响的目标，此处以主程序为例
cmake --build build --target pulse
# 仅涉及对应模块时运行；必要时先构建对应测试目标
.\build\pulse_preview_test.exe
.\build\pulse_ops_test.exe
# 仅确有全量构建需求时使用
.\build_release.bat
```

`build_release.bat` builds `pulse_package` (the programs the installer ships, no tests); build one target during iteration, and build test programs by name. For the optional headless suite, configure with `-DPULSE_WITH_SELFTEST=ON`, then run `pulse.exe --selftest` and explicitly wait for it to exit.

`build_installer.bat` builds Release and packs `dist\PulseSetup-<version>.exe` with the Pulse setup (`src/setup` bootstrapper + `tools/pack_installer/pack_installer.py`, via `scripts/pack_setup.bat`; needs Python 3). `/skipbuild` packs the existing `build` folder; `build_win81_installer.bat` packs `build-win81` as `-win81`. The installer requires admin, optionally registers and starts the `PulseIndex` service for full-disk MFT/USN indexing, and removes it on uninstall. Crash logs live in `%LOCALAPPDATA%\Pulse` (`pulse_crash.log`, `pulse_shell_host.log`) so installed copies under Program Files can write them.

## Coding Style & Naming Conventions

Use four-space indentation, same-line braces, and comments only for non-obvious behavior. Use `PascalCase` for types/functions, `snake_case` for data, and lowercase namespaces. Prefer RAII, immutable values, generation cancellation, and existing helpers. `/W4`, `/permissive-`, `/utf-8`, and C++20 are enabled; new warnings are defects.

## Testing Guidelines

Tests are custom `[PASS]/[FAIL]` executables. Put preview cases in `src/bench/preview_test_main.cpp`, operation cases in `src/bench/ops_test_main.cpp`, and model cases in `src/app/selftest_1b2.cpp`. Cover success, cancellation, stale results, UNC/long paths, and cleanup only as relevant to the change. Keep fixtures in `bench_data/`; use isolated fixtures and do not modify the user's files or preferences for testing.

新增回归用例应复现本次 bug 或验证关键边界，不为低风险改动机械增加测试。测试失败时保留错误信息，区分本次回归、既有问题和环境限制；未经验证不推断根因。不为得到通过结果擅自删除或弱化测试；用户明确要求删除时，同时清理仅为该测试服务的代码，避免留下依赖旧数据的虚假通过。

## Production-Ready Verification

默认按本次改动的影响范围验证，禁止每次修复新 bug 都重跑全部历史测试：

- 只构建受影响的目标，只运行与本次 bug 及其直接依赖相关的测试；不默认运行 `build_release.bat`、完整 `pulse.exe --selftest` 或所有测试程序。
- 优先使用测试筛选或独立测试目标。相关用例无法单独运行时，使用最小可行的定向验证并说明限制，不因测试打包在一起就自动运行完整套件。
- 只有公共底层改动有证据影响多个模块、影响范围经定向检查后仍无法可靠界定，或用户明确要求时，才扩大测试范围；运行前说明具体原因和拟增加的检查，优先扩到受影响模块，不直接跳到完整回归。完整回归不是每次修复的完成条件。
- 相关检查通过后停止验证；仅在后续改动、新失败或未解决的相关风险出现时重跑受影响的检查。不因无关历史失败自动扩展修复范围。
- 纯文档或规则修改只检查内容和差异，不构建、不运行功能测试。

Verify both function and design within this scope; do not stop at a successful compile for functional changes. Fix regressions caused by the current change and repeat the affected checks. Exercise loading, empty, error, cancellation, rapid-switching, theme, DPI, and narrow-layout states only when relevant. Do not approve visible UI changes with clipping, overlap, inconsistent controls, or unexplained fallback behavior. Report the checks actually run and any relevant verification limits; do not describe skipped or deleted tests as passed.

## Commit & Pull Request Guidelines

Use imperative, scoped commit subjects such as `preview: decode UTF-16 BE text`. When a pull request is requested, explain behavior and risk, list actual test results, and link issues when available. For visible UI changes, include before/after screenshots when capture is available; otherwise disclose the visual verification limit. Do not expand testing solely to fill a PR template.

## UI 文字（l10n）

界面文字的唯一来源是 `tools/l10n/catalog.tsv`（name / id_name / id / zh / en / tw）。新增或修改文字只改 catalog，然后运行 `python tools/l10n/gen_strings.py` 重新生成 `string_ids.h`、`localization.h` 的 StringId 枚举、`strings.rcinc`、`strings_zh_tw.rcinc`、`zh_hant_table.inc`；这些生成文件不要手改（CI 的 gen_strings.py --check 会拦截）。tw 列留空时由 OpenCC（版本锁定在 tools/l10n/requirements.txt，s2twp 台湾用词）生成。产品代码取文字用 `l10n::Get(l10n::StringId::X)`，不要再写 `l10n::Pick(L"中文", L"英文")`（CI 的 check_no_pick.py 会拦截）；运行时拼接的片段继续用 `l10n::Cn` / `HantText` 做简→繁转换。后台进程新增提示语要同时在 `src/common/service_text.cpp` 补英文（check_service_text.py 检查）。现有 id 永不改号（测试依赖 id 区间）。
