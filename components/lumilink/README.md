# Pulse 手机互联

Pulse 主工具栏提供「谱架投屏」。「设置 → 手机互联」管理设备配对、剪贴板、消息和传输任务。选择文件后可右键「发送到手机」。点按来件通知可确认接收并选择保存位置。

## 隔离预览

运行预览目录中的 `Open-Pulse-Review.cmd`。预览使用同目录的 `review-profile`、自有样例目录和 `127.0.0.1:39637`。其中的扫码数据仅供本机联调。后台在这个模式下禁用 Windows 剪贴板访问、屏幕捕获和全局快捷键。关闭预览窗口即可结束预览。

真机扫码联调可用 `Open-Pulse-Review.cmd -LanAddress <电脑局域网IPv4>`。联调版打开「设置 → 手机互联」，在指定的局域网地址上监听端口 `39638`。它使用 `review-profile/PhoneLinkLan` 下的单独身份，支持扫码、文件和消息。手机既有配对可继续用于原正式实例。

若验证老手机重连，可同时指定 `-BorrowPairingFrom <现有 LumiLink 身份目录>`。该模式在原端口 `39537` 使用只读身份和信任记录，诊断与文件临时数据写入 `review-profile/PhoneLinkReconnect`。

## 从源码构建

- 在 x64 Visual Studio 开发命令行中配置 Pulse，启用 `-DPULSE_WITH_PHONE_LINK=ON`。构建 `pulse` 时，CMake 用组件指定的 Rust 工具链生成同目录的 `Pulse.Link.exe`。可用 `-DPULSE_PHONE_LINK_CARGO=<cargo.exe 路径>` 指定本地 Cargo。
- Windows 10/11 的发行构建与安装包会包含后台。隔离预览可启用 `-DPULSE_PHONE_LINK_REVIEW_ONLY=ON`，主程序仅接受预览启动器指定的配置目录。在 `components/lumilink` 运行 `cargo test --locked --tests` 可执行后台回归。

正常构建可在停用「手机互联」期间选用已有 LumiLink 状态目录。重新启用时，后台读取原 Windows 身份及信任，并要求身份目录未被另一实例占用。继续使用原手机配对还需要保持原局域网地址和监听端口。
