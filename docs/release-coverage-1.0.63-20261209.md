# Pulse 1.0.63 变更对照（补全版）

核对基线：`v1.0.62` → `e9dfa0e`（上一轮测试包的源码提交）。这段范围共 185 个提交（含合并）；正式日志按用户可感知行为归并而非逐提交抄录。补充或拆写 47 条细目，并将独立插件从原摘要拆开；两国语言均为 78 条。

| 模块 | 对照入口 | 交付边界 |
| --- | --- | --- |
| 小文件复制、整树重试与撤销 | `docs/small-file-copy-merge-20261209.md`、`docs/small-file-copy-tree-remainder-20261209.md`、`19274c9` | 本地固定 NTFS 定向回归；不是 NAS、进程重启或字节级续传。 |
| 查重、后台配额与安全复核 | `46ce2bb`、`ca316b9`、`docs/recycle-quota-async-20261209.md` | 回收和撤销规则保留；性能数来自合成目录或配对试验。 |
| 正文搜索、Office 缓存和大型名称索引 | `docs/content-search-cpp-r3-results.md`、`docs/content-search-office-r4-results.md`、`docs/content-search-session-office-reuse.md`、`docs/index-map-residency.md` | 分别核对即时匹配、OOXML、会话复用和名称索引，不把核内耗时写成全场景性能。 |
| Office/PDF 版式与查找、归档预览 | `docs/preview-competitive-audit-20261209.md`、`7522343`、`0466f9d`、`2e09804` | Parquet 暂停，不计入主包；系统预览能力依赖机器。 |
| 布局、主题、右键与分栏 | `5b7170d`、`3815571`、`a968eec`、`19231ab`、`b8b59d7`、`19274c9` | 用应用内徽章版日志呈现，不把主题/显卡的表现泛化到所有设备。 |
| 玻璃、窗口与内存 | `1f28c7c`、`f7f953c`、`4537893`、`6bdba0d` | 涉及材质、悬停成本、空闲搜索窗口及诊断采样，不宣称已解决所有长时内存反馈。 |
| 对话框、升级、定位与诊断 | `df01889`、`e5ea38f`、`ea9fd6d`、`docs/release-issue-triage-20261209.md` | 保留 x86；原设备、真实 Excel、天正及 AMD 实机仍需复测。 |
| 7-Zip 与程序坞 | `79dabb7`、`bfaa2d4`、`d036353`、`306fd85`、`225fe7a`、`5c70d57`、`7f314be`、`932f3c1` | 需安装测试 ZIP 中相应 .pulse-ext，不能把主程序升级视为插件已更新。 |
| 增强商店、插件和 SDK | `7459f87`、`112456a`、`e5dde7d`、`28d0d92`、`sdk/native/api-catalog.json` | 接口适用范围以 SDK 合同及宿主授权为准。 |

未计入：旧工作区尚未合并的文件、暂停的 Parquet 实验、只改回归工具不改变功能的提交、未复现的 SMB 大文件／虚拟内存盘／原报告压缩问题。本轮只更新说明和重打包，不更换配套插件二进制，不发布。
