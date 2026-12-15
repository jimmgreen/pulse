# Pulse 手机与便携设备：发版验收

## 必须满足

1. 手机文件经剪贴板、拖放或目标窗格导入电脑时，不能因为任务失败、不完整或结果未知而删除设备源。安全导入是复制，不是“已经移动”。已经核对电脑副本之前，不建议用户在手机上清理源文件。
2. 只有实际完成结果才能进完成记录。Windows 没有提供总量或工作点时，显示不确定进度，不用 0% 充当状态。系统中止、明确取消、部分完成分别记录；失败、取消与不确定结果不能标成完整成功。
3. 任何恢复或重试必须等待设备和目录重新确认。连接断开后，不复用旧连接对象 ID，不盲目覆盖名字相同的电脑文件，不自动重发删除。
4. 手机不是带盘符的本地磁盘。当前目录筛选只查已经列出的名称，不等同于递归搜索；不要显示或宣传手机已经加入本地索引。只有明确触发的预览才可从设备读取文件，且应只读、可取消、限额。

## Windows 接口的证据边界

- [IFileOperation::PerformOperations](https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifileoperation-performoperations) 返回成功并不能排除操作被中止；同时检查 [GetAnyOperationsAborted](https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifileoperation-getanyoperationsaborted) 和 [PostCopyItem](https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifileoperationprogresssink-postcopyitem) 的实际结果。单个文件夹成功回调不能代替核对其所有子项。
- [UpdateProgress](https://learn.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-ifileoperationprogresssink-updateprogress) 报告的是工作点，不是已校验的字节。目标文件夹出现、日志写「完成」、大小或时间相符，都不等同于内容校验。
- [DoDragDrop](https://learn.microsoft.com/en-us/windows/win32/api/ole2/nf-ole2-dodragdrop) 的允许效果和 [Shell 剪贴板格式](https://learn.microsoft.com/en-us/windows/win32/shell/clipboard) 会影响对端是否移动或清理源。复制保护必须体现在发出的效果和返回结果中，不能只改界面文字。
- [WPD Delete](https://learn.microsoft.com/en-us/windows/win32/api/portabledeviceapi/nf-portabledeviceapi-iportabledevicecontent-delete) 按对象 ID 删除，不提供按内容版本比较后原子删除的参数。不能把“刚核对过”当成自动删源的保证。

## 真机门槛

用独立电脑测试目录、手机上新建的专用合成目录，以及准确的候选程序和组件哈希。不得用客户文件、客户的回收站或日常目录。

| 场景 | 验收 |
| --- | --- |
| Android MTP 解锁、锁屏、重新连接；iPhone/PTP 信任和取消信任 | 可打开的路径与只读能力正确；断开的目录显示状态，不显示成真正的空目录；旧连接结果不覆盖新连接。 |
| 同一设备目录两个窗格、快速切标签、两个连接同时出现或消失 | 每个窗格完成自己的请求；旧监听注销；重连后的列表自动刷新。 |
| 一层与多层文件夹、空目录、零字节文件、Unicode、不同大小测试文件 | 电脑端实际存在的路径、字节数和 SHA-256 与先前记录的合成源一致；手机源仍在。 |
| 手机剪贴板、拖入 Pulse、从 Pulse 拖到资源管理器、普通本地剪切对照 | 手机数据不声明可移动；取消不改两端；普通电脑文件仍可移动。 |
| 同名、保留两份、取消、磁盘满、传输中断线、忽略或中止 | 保留既有目标和设备源；区分已经验证、仅写入未核对、未完成。未支持的重试不显示成断点续传。 |
| Ctrl+K 与当前目录筛选、只读设备与上下文菜单 | 当前范围不误导；悬停不额外访问手机；显式操作仍可用。 |

## 证据级别

- 单元与模拟回归验证应用策略和故障路径；使用 Windows 本地 PIDL 的 IFileOperation 或 OLE 回归验证系统接口交互。两者都不替代 Android MTP / iPhone PTP 真机。
- 本轮拖放定向回归从 4/9 到 9/9，普通拖放套件 142/142。模拟目录重连、双窗格和多选已有定向覆盖。
- 进度及旧系统宿主版本的候选组合补丁已通过定向编译与回归。目标源文件有其他未提交的工作时，不把候选补丁当成主线或安装包。逐文件内容核对和可恢复传输不能仅凭本轮日志宣称已交付。
