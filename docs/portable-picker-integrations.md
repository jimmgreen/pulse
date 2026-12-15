# Pulse：便携式、显式文件选择接入

这是应用主动调用选择器的接口，不会拦截任意应用，不需要改注册表。`PulsePick.exe` 只返回选择结果，不写用户选中的文件。请指定自己信任的本地 `pulse.exe`；不要使用从项目、文档或工作区下载的运行时路径。未附带 Pulse 运行时或第三方软件。

## 构建与协议

- CMake 目标 `pulse_picker_cli` 输出 `PulsePick.exe`；按需构建 `pulse_picker_matrix_desktop` 输出 `PickerMatrixDesktop.exe`，不在默认构建中。原 C++ 接口 `Pick(runtime, owner, options)` 保留；`PickCancelable` 增加一个借用的事件句柄，调用期间必须有效。
- 运行例（PowerShell；将盘符路径替换为自己的）：

```powershell
& 'D:\kit\CLI\x64\PulsePick.exe' open --runtime 'D:\Pulse\pulse.exe' --directory 'D:\Projects' --multi --filter '工程' '*.step;*.stp'
& 'D:\kit\CLI\x64\PulsePick.exe' folder --runtime 'D:\Pulse\pulse.exe' --directory 'D:\Projects'
& 'D:\kit\CLI\x64\PulsePick.exe' save --runtime 'D:\Pulse\pulse.exe' --directory 'D:\Projects' --name '零件' --filter 'STEP' '*.step;*.stp' --ext step
```

- stdout 是一条 UTF-8 兼容的 JSON（非 ASCII 字符用 JSON 转义）。`version:1`；`status` 为 `accepted`、`cancelled`、`unsupported` 或 `failed`；`error` 为数字，`filterIndex` 从 **0** 开始，非接受时为 `null`，`paths` 为空。退出码：0 接受，1 取消，2 参数错误，3 运行失败，4 不支持。**同时检查退出码、状态和路径**，然后让应用自己执行打开或保存。Open 的筛选是建议，不是安全边界。
- 只有启动方拥有专用 stdin 管道时才传 `--watch-stdin`：保持写端打开；关闭写端或写入取消信号时请求取消。不要用 `communicate()` 提前关闭管道。用户关闭窗口和父端取消都不应自动再弹第二个对话框。这个 CLI 没有 owner HWND，不提供跨进程的全应用模态锁；应用若必须要拥有者模态，应使用本机 C++ 接口。

## FreeCAD

仅显式的 **Pulse Picker** 工作台命令。将包中 `FreeCAD/Mod/PulsePicker` 整个目录复制到所选 FreeCAD 用户数据目录的 `Mod/PulsePicker`（若已有同名版本请先备份，不覆盖）。可用 FreeCAD Python 控制台 `App.getUserAppDataDir()` 查看该目录。另建 `PulsePicker/picker.json`（此处没有 `Mod` 前缀）：

```json
{"runtime":"D:\\Pulse\\pulse.exe"}
```

重启 FreeCAD，切换到 **Pulse Picker** 工作台。从菜单执行 Open Documents with Pulse / Save Document As with Pulse。打开仅接受 `.FCStd` 文档；保存由 FreeCAD `saveAs` 完成。取消不改变当前项目；如果保存期间活动文档已切换，不写文件。内置 `Std_Open`、Ctrl+O、Ctrl+Shift+S 不会被此插件重绑。卸载只需关闭 FreeCAD 后移除自己添加的模块和配置。

## VS Code（候选，不能据此宣称工作台实机验收通过）

用于本地 Windows 桌面和本地 `file:` 工作区；不适用 Remote/WSL/容器、浏览器版或 ARM64。若评估候选，使用临时 VS Code 配置，选择 **Extensions: Install from VSIX...** 安装包内 VSIX；或将源码及匹配的 `bin/{x64,x86}/PulsePick.exe` 放进测试扩展目录。只在 **User Settings** 配置 `pulsePicker.runtime`，不是项目 `.vscode/settings.json`。保留 VS Code 的信任/安全检查。

从命令面板运行 `Pulse: Open Local Files...` 或 `Pulse: Open Local Folder in New Window...`。前者以 `vscode.open` 打开返回的文件，后者以 `vscode.openFolder(...,{forceNewWindow:true})` 请求新窗口。未改 VS Code 自带的 Open Folder、快捷键和原生文件选择设置。要验收后一项：从工作区 A 选不同的 B，等新窗口的 Explorer 根目录确为 B，打开 B 的唯一标记文件并核对内容；取消时 A 和已打开文档不变。stock Open Folder 单独记录窗口家族与结果。仅 API 调用成功不算新窗口已经打开。

## 可重复验收（Windows x64；本地 Python 3.9+，无需 pip）

将下面的路径替换为实际解压目录。`--scratch` 应是可写的现有目录。工具创建专属临时子目录，启动新建的**非输入** Win32 桌面；从不切换桌面，不部署系统组件。若 GUI 不能工作，保留失败或未验结果，不关闭浏览器沙箱，不在正使用的桌面上自动点按。可选 `--managed` 需要已安装 .NET Framework 4.x 的编译器及 WPF/WinForms 程序集；不会安装任何系统功能。

```powershell
$kit='D:\kit'; $rt='D:\Pulse\pulse.exe'; $scratch='D:\QA-temp'
py -3 "$kit\QA\portable_picker_matrix.py" --runtime $rt --helper "$kit\CLI\x64\PulsePick.exe" --scratch $scratch --managed
py -3 "$kit\QA\portable_picker_matrix.py" --runtime $rt --helper "$kit\CLI\x86\PulsePick.exe" --scratch $scratch
py -3 "$kit\QA\freecad_picker_acceptance.py" --freecad 'D:\PortableFreeCAD\bin\freecad.exe' --runtime $rt --helper "$kit\CLI\x64\PulsePick.exe" --plugin "$kit\FreeCAD\Mod\PulsePicker" --scratch $scratch
```

如果有可信的本机 x64 Node.js 18+，还可以复跑 VS Code API **替身**合同。它加载真实扩展代码、启动真实 Pulse 选择器，但不会创建 VS Code 工作台：

```powershell
py -3 "$kit\QA\vscode_picker_api_acceptance.py" --node (Get-Command node.exe).Source --runtime $rt --helper "$kit\CLI\x64\PulsePick.exe" --source "$kit\VSCode\source" --scratch $scratch
```

首项把成功的原生返回标为 `windows-native`，不是接管。FreeCAD 工具只在它自己的用户目录发现工作台、创建 17.5 长度的测试盒子、另存并重开；对照命令为真实 `Std_Open`。标准输出是 JSON，检查 `cases` 的 `surface`、`pass` 以及进程退出码。某个工作区/机器的绿灯不能替代另一台 Windows 机器的验收。

**Edge 的人工闭环**：在独立测试桌面/机器的 Edge 中打开 `QA/Edge/edge-check.html`，选择同目录的 `pulse-edge-probe.txt` 并再按取消。本页不联网；名字、长度、逐字节内容和 cancel 只证实网页回传，窗口属于 Pulse 还是 Windows，须另行观察记录。访问了页面、启动了浏览器或向 DOM 填入文件路径均不算通过。
