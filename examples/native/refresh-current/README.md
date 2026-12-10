# refresh-current：外部改动后刷新当前目录

这个示例演示 `pulse.directories` V2 的 `refresh_current`：扩展完成自己的复制、下载或云盘同步后，请宿主异步重新枚举当前标签页，不要求用户按 F5。

## 它解决什么

`pulse.directories` V1 的 `refresh` 只刷新插件自己打开的快照；`pulse.context` 的通知也不会告诉插件“宿主列表已经重新枚举完成”。V2 增加宿主当前目录刷新，并明确区分三个阶段：

| 阶段 | 含义 |
|---|---|
| 调用返回 `PULSE_OK` | 宿主已接受请求，或已加入尚未开始枚举的 pass；**列表还没有更新**。 |
| 完成回调 `status == PULSE_OK` | 新列表已应用；`rows` 是刷新后的行数。 |
| 完成回调 `PULSE_ERROR_STATE` | 请求在完成前过期：标签页、路径或导航版本已变化，或宿主取消了该 pass。 |
| 完成回调 `PULSE_ERROR_LOAD` | 枚举失败，`system_error` 是 Win32 错误码。 |

旧宿主没有 V2 时，调用返回 `PULSE_ERROR_UNAVAILABLE`。示例选择提示用户按 F5，而不是把功能静默成“看起来成功”。

### 取消与停止

- 插件主动 `CancelRefresh`：不再投递该请求的完成回调；立即返回 `PULSE_OK` 表示已抑制，`PULSE_ERROR_STATE` 表示宿主已不认识该请求。
- 导航/路径/revision 过期：如果扩展仍存活，完成回调收到 `PULSE_ERROR_STATE`。
- 扩展停止或附件关闭：所有待完成回调直接抑制，不会再调用扩展代码。

## 调用约束

- 只能用 `CurrentFolder()` 得到、由 `pulse.context` 观察到的 `FolderContext`；`directory` 必须等于所属窗口当前活动标签页的真实目录，`navigation_revision` 必须是最新值，且该标签页已完成首次列举（仍在加载或没有已应用快照时返回 `PULSE_ERROR_STATE`）。
- 回调在 owner UI 线程运行；`cancel` 只抑制该请求的回调，不会回滚已经应用的列表。
- 宿主不改变导航历史、排序、视图、分组或文件夹优先设置，并尽量保持选中项和滚动位置。
- 同一标签的请求在 pass 尚未开始枚举时可以合并；一旦开始枚举，后到请求会启动新的 pass，所有等待者按最新应用的列表完成。不要在完成回调里无条件再次调用，否则会形成刷新循环。
- `flags` 当前必须为 0；需要 `files.readDirectory` 能力，读取上下文还需要 `context.read`。

## 构建

```powershell
python tools/extensions/pulse_ext.py --json build examples/native/refresh-current --config Release
python tools/extensions/pulse_ext.py --json test examples/native/refresh-current --smoke-commands --strict-resources
```

真实宿主验收可参考 `scripts/test_directory_refresh.ps1`：它用隔离 profile 安装一个测试 DLL，覆盖普通刷新、外部新增/删除/重命名、同路径双窗格、快速切换、过期版本、选中/滚动保持、第二个窗口隔离、取消和连续请求合并。
