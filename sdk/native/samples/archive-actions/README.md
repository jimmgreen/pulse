# 归档操作

在 Pulse 的本地目录中选中测试文件，右键打开“归档”菜单。也可以在 Pulse 中使用下列快捷键。

| 菜单 | 快捷键 | 选区 |
| --- | --- | --- |
| 归档 › 新建 › 压缩… | Ctrl+Alt+G | 1 至 4096 个文件或文件夹，可混选 |
| 归档 › 解压 › 解压到… | Ctrl+Alt+U | 1 至 64 个压缩文件，示例匹配 `.7z`、`.zip`、`.rar`、`.tar`、`.gz`、`.tgz`、`.bz2` 和 `.xz` |

两个命令都只请求官方 7-Zip 插件（`pulse.7zip`）打开对话框。请核对选项和目标位置，确认后才会执行。取消对话框即可放弃操作。服务接受请求仅表示已收到打开对话框的请求，示例不会静默压缩、解压或报告文件操作成功。

插件在启动时注册命令，仅声明 `context.read`，供 `ArchiveClient` 核对当前选区。宿主需要支持 `pulse.messaging` V2，官方 7-Zip 插件需要提供 `pulse.archive.dialog.v1`。首次使用时请启用该插件，在同一窗口打开一次它的设置页以激活服务。服务发现只查询已激活的插件。服务恢复后可以直接重试。切换选区导致请求失败时，请重新选择后再试。

## 本地构建与检查

在 x64 Visual Studio 开发者终端进入本目录执行以下命令。修改 `strings.tsv` 后先去掉第一条命令的 `--check` 重新生成译文头文件。

```powershell
python ../../../../tools/extensions/native_strings.py . --check
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target pulse_archive_actions
```

生成的 `build/pulse_archive_actions.dll` 可配合本目录的 `manifest.json` 按 [SDK 指南](../../README.md) 打包。验证时先取消两个对话框并检查测试目录未变化，再切换简体中文、繁體中文和 English 核对菜单。旧版宿主可能把两级菜单显示为一个标题。
