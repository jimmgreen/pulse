# Notepad++ · Pulse Picker（可选插件）

为 **Notepad++ 的插件菜单**增加 `Open...`、`Save As...`。不会替换默认文件菜单、重绑快捷键、注册 COM 或扫描其他进程。适用于宿主有公开插件接口，但自动接管不能确定的情况。

## 构建与试用

- 在对应的 MSVC x86 / x64 开发环境中构建 `pulse_notepadpp_picker`：`cmake --build build-x86 --target pulse_notepadpp_picker` 或 `cmake --build build --target pulse_notepadpp_picker`。这是单独的可选目标，不会随构建自动安装。
- 选择与**编辑器位数**一致的 DLL。先关闭测试用的 Notepad++，放到它的 `plugins/PulsePickerNpp/PulsePickerNpp.dll`；在同目录创建 `PulsePickerNpp.ini`。非 ASCII 路径推荐用带 BOM 的 UTF-16 LE 保存。

  ```ini
  [Pulse]
  Runtime=D:\your-trusted-build\pulse.exe
  ```

  `Runtime` 必须是**受信任的本地 Pulse 实际运行程序**的完整绝对路径，不是安装器、快捷方式或环境变量。两种位数的插件均已用同一个 64 位工作树宿主实测。不要从正在打开的项目或不可信文档读取这个设置。
- 重启测试副本，选择「插件 → Pulse Picker → Open... / Save As...」。若要撤回，关闭该副本并移除本插件目录。日常安装和系统登记均无须更改。

## 行为边界

插件经 `../native-picker/external_picker.h` 调用已有 Pulse 选择器客户端。取消不再调用另一个选择器，失败与取消分开。接受后经公开的 Notepad++ `NPPM_DOOPEN` 或 `NPPM_SAVECURRENTFILEAS` 交还给编辑器，后者负责解码、编码和写盘；Save 提交前还要核对仍是原标签页。现有文件的覆盖确认不由插件跳过。

实测 Notepad++ **8.9.9.1** 官方便携版 x86 与 x64：打开文件、另存新文件、分别取消，逐字节核验另存结果。此证据不适用于内置 Ctrl+O、所有版本、覆盖已存在文件或其他程序。未验证的运行包不要自动登记为支持。

其他有官方插件入口的原生桌面软件可链接静态目标 `pulse_external_picker`，在自己的 UI 线程将真实 owner HWND、可信 runtime 和选项传给 `pulse::external_picker::Pick`。仅对 `Accepted` 处理返回路径，`Cancelled` 应直接收束；需要宿主自己处理写盘失败。此接口不是让任意第三方软件自动接入的系统设置。
