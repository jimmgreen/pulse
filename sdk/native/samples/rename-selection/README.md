# 选区批量编号

在普通目录选中 1 至 64 个文件，使用“按选区顺序编号…”。插件按 Pulse 提供的选区顺序给文件名加上 `01_`、`02_` 等前缀，保留完整原名。复核窗口列出新旧名称，只有用户确认才会提交。

同一窗口中，编号全部成功后可在原目录使用“撤销上次编号…”。插件只保留最近一次成功任务的编号。宿主生成反向预览，确认后再改名。文件已被替换、原名被占用、任务记录被回收或插件已重载时，撤销可能不可用。较旧的 V1 宿主只开放编号。

## 本地编译

在 x64 Visual Studio 开发者终端进入本目录，修改翻译后用第一条命令更新头文件。

```powershell
python ../../../../tools/extensions/native_strings.py .
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

先在测试副本上核对选区顺序和结果。插件的四项资源声明及接口用法见 [SDK 指南](../../README.md#rename-selection)。
