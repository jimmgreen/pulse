# Pulse Git 增强包

## 用户入口

在 **扩展商店 → 发现 → Git 源代码管理** 按需下载；电脑仍需有 Git for Windows，Pulse 不捆绑它。没有增强包时不探测仓库、不启动 Git，也不显示 Git 操作、状态项或来源管理窗口。卸载不清除已配置的 Git 项目、排序、术语偏好和仓库内容。安装后，Pulse 刷新当前视图，不必重新创建已有项目。

## 边界

- `Pulse.Git.dll` 提供仓库发现、状态查询和解析、暂存、历史、分支、同步、冲突、文件摘要，以及源代码管理窗口、分支弹窗和 Git 专用操作确认。它由版本匹配的增强包提供，而非主程序或选择器链接。
- 主程序保留商店入口、权限校验、通用界面上的状态投影和消息接线。数据在短生命周期的回调中按值拷贝，窗口记忆由包持有；运行中的 Git 操作阻止卸载。独立的第三方文件选择器不加载 Git 包，也不探测仓库快捷位置。
- 不移除 OneDrive 和 SVN 共享的文件状态样式或帮助函数。旧偏好和命令 ID 仍保留，以便重装后恢复个人设置。

## 本地验收与交付

`cmake --build build --target pulse pulse_git_pack pulse_git_pack_test pulse_git_pack_ui_test`。实包测试用隔离配置、正式生成的 LZMS 和一次性仓库验证缺包、安装、真实状态、卸载、损坏拒绝。独立窗口测试在不切换过去的私有 Windows 桌面调用真实 Git 窗口、弹窗和重复加载。结构检查：

```powershell
python -B scripts/check_git_pack_boundary.py --build-dir build
pwsh -NoProfile -File scripts/check_content_pack.ps1 -Key git -BuildDir build -PackDir build/git-pack -ExpectedChannel windows -HostPath build/pulse.exe
```

正式发版先签名 DLL，再重新生成对应渠道的包与主程序哈希。发布的 LZMS 必须与同一构建配套，不能换用旧版执行器资产或手工用同名包覆盖。Windows、Win8.1 产物各自匹配。公网下载和 Win8.1 实机需在正式候选另验。
