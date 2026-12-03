# Pulse 手机互联实施计划

> 实施按 Superpowers 的独立任务和先写回归测试流程执行。设计稿位于本工作树的 `docs/superpowers/specs/2026-12-03-lumilink-integration-design.md`。

目标是在独立 Pulse 1.0.61 构建中接入现有 LumiLink 1.2.1。主界面只常驻谱架投屏，设置管理配对、剪贴板和任务，文件发送从右键进入。Android 继续使用已有协议和身份。

- Pulse 和后台最初在单独工作区联调，后台源码位于 `components/lumilink`。预览配置、构建产物与用户身份数据分开保存。
- 使用同一个由用户选定的旧身份目录接管既有配对，先检查同目录的单实例占用。测试用独立状态、回环地址和合成数据，避免实际剪贴板和全局快捷键。运行中的 Pulse、LumiLink、手机、注册表和防火墙由正式切换另行处理。
- Windows 10/11 x64，普通权限当前用户会话。可选 CMake 开关 `PULSE_WITH_PHONE_LINK`。以测试目录的夹带构建交付，无需改动系统安装。

## 本机接口

单次请求与响应均为 4 字节小端长度 + UTF-8 JSON，最大 512 KiB，字段固定。请求 `{"version":1,"id":1,"command":{"action":"snapshot"}}`。响应 `{"version":1,"id":1,"ok":true,"data":{}}`，失败用 `ok:false,error`。ID 为非零 u32，失败与成功分别报告。快照沿用现有 Rust Model 的键，剪贴板正文、消息记录和二维码按显式操作取得，普通快照仅给状态。文件任务携带会话及 ID，配对确认携带当前请求 ID。订阅可由最佳可用的有界状态观察实现。

C++ 给 Rust 的启动参数为 `--pulse-host --pulse-pipe PIPE --pulse-client PULSE_EXE --state DIR [--bind IP] [--port N]`。隔离集成测试传 `--pulse-test --bind 127.0.0.1`，禁用系统剪贴板、真实捕获与全局快捷键。管道名 `\\.\pipe\Pulse.LumiLink.` 前缀，后缀由客户端对会话和用户数据目录推导。管道拒绝远端，连接校验进程、同一用户与会话。后台与 Pulse 连接断开后，停止投屏，已确认的文件可继续。

命令组如下。

- `snapshot` 返回模型快照。 `watch` 可用时返回有变更的模型快照。
- `open_pairing` 返回 `data.pair`，其中 `uri` 为现有配对 URI，`qr` 为现有 SVG data URL，`matrix` 为二维码每行 0/1 字符串组成的数组。 `confirm_pairing` 带 `request_id` 和 `accept`，`close_pairing`、`disconnect`、`revoke`、`ping`。
- `queue_files` 带 `session` 和 `paths` 数组。 `file_accept` 带 `session,id,path`，`file_reject`、`file_cancel`、`file_retry` 带 `session,id`。
- `set_clipboard` 带 `enabled` 布尔值。 `refresh_clipboard`、`clipboard_full`、`copy_clipboard`。
- `score_select`、`score_stop`、`score_resume`。UI 从按钮发起时先让出窗口。
- `send` 带 `text`，`messages` 返回会话内记录，`shutdown` 有界收尾。

## 任务

### 1. Rust 独立后台

- [x] 为本机命令添加独立后台进程回归。
- [x] 在 `main.rs` 加显式托管入口。用 `pulse_link.rs` 管理协议与本机管道，把命令转交已有 Win32 事件循环，在 `ui.rs` 和 `ui/model.rs` 复用现有处理。托管路径直接运行桌面后台，按明确请求构造二维码和文本。
- [x] `cargo test --offline --locked --tests` 验证 Rust 单元和隔离进程测试。

### 2. Pulse 本机客户端

- [x] 定义可以独立运行的编码和错误处理测试。
- [x] 在 `src/app/phone_link_client.h/.cpp` 实现 `pulse::phone_link::Client`，后台队列调用，核对出入端，预期程序路径为同目录的 `Pulse.Link.exe`。兼容同会话重开，支持隔离配置和普通关闭。
- [x] 测试 Unicode 参数、请求关联、回复大小和退出。

### 3. Pulse 界面入口

- [x] 验证命令注册和菜单位置，覆盖组件关闭和无有效选择。
- [x] 增加一个原生「谱架投屏」入口、文件右键和「设置 → 手机互联」。共用本机客户端。遵循现有本地化目录，原生页面支持扫码、逐项收件、进度与取消、保护文本同步、投屏控制。
- [x] 编译 `pulse`，运行受影响的菜单、配置和客户端回归。

### 4. 状态、并发和交付

- [x] 以合成数据复现队列截断、源文件同尺寸替换和剪贴板策略边界，再收紧到设计的行为。
- [x] 构建隔离配套二进制，测试合成身份目录接管、命令可达、后台关闭、配对确认匹配和 TLS 回环。预览目录内只有二进制、启动器、说明和预览配置。
- [x] 把预览二进制和启动说明放入独立预览目录。

真机配对、前台界面、系统剪贴板和投屏选区在实际使用环境中的验收待后续操作。
