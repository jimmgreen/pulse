# Pulse Git 增强包

## 用户入口

在 **扩展商店 → 发现 → Git 源代码管理** 按需下载。增强包不包含 Git for Windows；使用 Git 功能的电脑需自行安装 Git for Windows。未安装增强包时，文件浏览、搜索和 SVN 状态保持可用，不执行 Git 命令，也不自动下载安装。卸载只移除增强包，不清除 Git 项目、术语偏好或仓库内容。

## 构建与交付

- 主程序保留界面、纯状态模型及兼容入口；Git 命令执行器独立为 `Pulse.Git.dll`，主程序和对话框不链接该 DLL。真实 Git 操作须加载与主程序同版本、长度及 SHA-256 匹配的已安装组件。
- `cmake --build build --target pulse pulse_git_pack` 生成对应主程序、`build/git-pack/git-pack-assets.json` 和 `git-<channel>-Pulse.Git.dll.lzms`。安装包及便携包的基础载荷都不捆绑 Git DLL。
- 发版使用现有签名、暂存与发布流程：先签 DLL，再生成 Git 目录和主程序内的哈希。分开校验 Windows 和 Win8.1 渠道；发布给用户的 LZMS 必须与同一构建的主程序一起上线。不要以重打旧主程序、只改版本号或替换同名下载件代替配套出包。
- 本地示例：`pwsh -NoProfile -File scripts/check_content_pack.ps1 -Key git -BuildDir build -PackDir build/git-pack -ExpectedChannel windows -HostPath build/pulse.exe`。该命令验证本地产物，不发布。

## 验收

运行 `pulse_git_pack_test`、`pulse_git_changes_test`、`pulse_git_extended_test`、`pulse_extension_store_layout_test` 和现有内容增强包回归。Git 包专测把真实生成的下载资产经安装器离线安装至独立测试配置，并在新建测试仓库运行 Git，不修改已安装 Pulse。正式候选另外验收：商店线上安装/取消/卸载、现有 Git 项目恢复、多窗口和便携升级，以及真实 Win8.1 环境。已安装的旧增强包在允许自动更新时跟随新版；运行旧主程序不自动降级较新的包。
