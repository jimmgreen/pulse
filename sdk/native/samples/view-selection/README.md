# 按当前列表选文件

此示例只依赖 Pulse 公开头文件。打开普通目录，选中一个有扩展名的文件，执行“选中同扩展名的文件”。例如选中 `a.JPG`，当前列表里的 `a.JPG` 和 `b.jpg` 都会选中。英文扩展名忽略大小写，单独的 `.gitignore` 视为没有扩展名。

在文件夹空白处或文件的右键菜单执行“选中空文件”，可选中大小为零的普通文件。目录和重解析点会被跳过。两个命令都只改变 Pulse 选区。无匹配、扫描中途切换目录、超过 4096 个匹配项时，原选区保持不变。

## 编译

在 SDK 根目录的 x64 Visual Studio 开发终端执行以下命令。界面文字维护在本目录的 `strings.tsv`，改动后重新生成头文件。

```powershell
$sample = "sdk/native/samples/view-selection"
python tools/extensions/pulse_ext.py --json strings $sample
cmake -S $sample -B "$sample/build" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$sample/build"
```

打包请使用 [作者快速开始](../../../../docs/extensions-sdk-quickstart.md) 中的 `native-manifest`、`pack` 和 `verify` 命令。DLL 为 `pulse_view_selection.dll`。复制示例创建自己的包时请更换清单中的包 ID 和名称。

## 验证

使用带新版 `pulse_plugin_harness.exe` 的 SDK。在独立目录准备 `a.JPG`、`b.jpg` 和 `c.csv` 三个可见文件后运行以下命令。

```powershell
$dir = "C:/PulseAuthor/fixture"
python tools/extensions/pulse_ext.py --json test $sample --library "$sample/build/pulse_view_selection.dll" --directory $dir --selection "$dir/a.JPG" --invoke-command same-extension
```

检查返回的 `harness.actionView`。测试目录有 3 行，按 UTF-8 文件名字节升序排列，预期 `selectedRows` 为 `[0, 1]`，`selectionUpdates` 为 1。这个无界面测试不会改变正在运行的 Pulse 窗口。真实窗口的行号遵循该窗口当前的排序、筛选和折叠状态。

## 改写规则

修改 [plugin.cpp](plugin.cpp) 中传入 `Select` 的判断函数即可。例如按 `item.size_bytes` 选大文件，按 `item.modified_filetime` 选最近修改的文件，或根据 `item.Selected()` 保留已有选择。判断函数运行在 UI 线程，只使用条目中已加载的数据。需要读取文件内容时，用 [Actions V2](../../include/pulse/actions.h) 分页复制元数据，把耗时任务交给工作线程，再回到 UI 线程核对版本并应用选择。
