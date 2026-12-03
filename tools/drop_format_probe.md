# Windows 拖入格式采样

用于外部程序拖到 Pulse 时出现禁止光标、但对话框诊断中没有拖放记录的情况。它是独立观察工具，不安装扩展，也不改变 Pulse 或资源管理器的设置。

启动 DropFormatProbe.exe，从**原来出问题的客户端**拖同一个项目，悬停到采样窗口的文本框，然后按 Esc。禁止光标是预期行为：工具只列举发送方公布的 OLE 格式、存储介质、索引及允许的效果，始终拒绝投放，不请求文件正文。文本框保留最近一次结果；分享前可自行检查自定义格式名称。若始终没有变化，请注明“悬停无记录”，这与“记录了零种格式”不同。可再从资源管理器拖一个本地文件作对照。

x64 VS 开发者命令行编译：

```bat
cl /nologo /std:c++20 /EHsc /MT /O2 /W4 /DUNICODE /D_UNICODE tools\drop_format_probe.cpp /Fe:DropFormatProbe.exe /link ole32.lib shell32.lib user32.lib uuid.lib
```

`--check-shell-item <完整路径>` 使用 Windows Shell 为本地文件或 ZIP 内文件提供的真实 IDataObject，在同一观察窗口上检查列举结果；不模拟第三方原客户端。
