# R4：Office 正文、窗口片段与端到端代价

接续 [R3 内容搜索](content-search-cpp-r3-results.md)。本轮不切 Rust，也没有修改数据库、文件名索引服务或已安装软件。以下区分提取器、增强包 IPC 和窗口，不能相互替代。

## 修正了什么

旧包能找到 DOCX 文件和正确的行号，但遇到 Word 将一段话拆成多个格式片段（run），例如命中词后有不同字体的后半句，会在 XML 节点边界提前结束。对固定的第 2 行语料，旧包六次都丢掉末尾两个 run；新包六次都返回了完整一行，且没有混入第 3 行。PPTX 的同段 DrawingML 文字同样受益。

[增量匹配器](../src/index/office_snippet_match.h)只消费追加的 UTF-16 单元，用前缀表保留跨 run 的部分匹配。命中后，继续读到本行末尾，或读够实际 240 单元显示窗口和代理对边界所需的一个单元。空查询的完整提取不提前结束。[OOXML 解析器](../src/index/office_ooxml.cpp)将已校验的命名空间/节点映射为简短枚举；不再在每个元素上复制标签字符串，仅在正文增长时检查匹配。保留 Windows OPC 和 XmlLite、Strict/Transitional 规则、DTD 禁止、读取和输出预算。没有自行实现解压器，也没有增加跨查询正文缓存。

## 同机固定输入的结果

| 测试 | 同一基线 → 候选 | 可以得出的结论 |
|---|---:|---|
| OOXML 定向回归（同一新版断言） | 14/19 → 19/19 | 原先五处片段失败消除；回退后复现原结果 |
| 独立分段匹配对照，4,500 组 | 错误片段 1,271 → 0 | 固定随机种子、3 种区域设置，调用实际产品 MakeCachedContentHit 取完整正文作为对照；不是对用户文件的召回率估计 |
| 29,000 个 run 的 DOCX：全文解析中位数 | 14.90 → 12.64 ms | 输出哈希一致，解析下降 15%；不含启动、IPC、窗口 |
| 同一 DOCX：长词未命中时的解析中位数 | 15.86 → 12.85 ms | 下降 19% |
| 6 份 DOCX 同次搜索，IPC 完成中位数 | 125.6 → 122.8 ms | 仅 3/6 对更快，未过预设提速门槛 |
| 约 36 万字符、7,651 个 run，末命中/复查/未命中 | 42.6 → 44.4 ms | 综合端到端未改善，不能称 Office 整体更快 |

实际增强包拆包后，6 对 AB/BA，168 次真实 IPC。旧包 78/84，唯一不符的场景是跨 run 的完整片段；新包 84/84。核对了 DOCX、XLSX、PPTX、损坏 ZIP 和正常兄弟文件同时存在、取消及下一次成功查询。12/12 进程正常关闭，无观察到的子进程残留。单进程工作集基本不变：内容宿主峰值中位数约 12.31 → 12.33 MiB，采样到的单个文档子进程约 11.69 → 11.66 MiB；不是同时进程总和。

此前约 10 秒的单例仍是真实记录。本轮分段实验的小 DOCX 有 3 个 ZIP 条目，首次枚举成本主要在 OPC 获得枚举器，而非逐条处理；将小包预读到内存并没有改善冷进程的枚举时间（5.153 → 5.150 ms），因此未纳入。没有刷系统文件缓存，也没有证明已经消除秒级长尾。

## 可复核的本机证据

- [19 项定向用例、提取时间、原始哈希及回退记录](../bench_data/content-search-office-r4/ooxml/VERIFICATION.txt)；[源代码回归](../src/bench/office_ooxml_test.cpp)。
- [4,500 组对照的测试源码与新旧输出](../bench_data/content-search-office-r4/window-oracle)。同一可执行文件用 old 参数检查旧立即终止策略，退出 1；不用参数检查新策略，退出 0。包含大小写、长短行、重叠词、换行、UTF-16 边界和重复输入。
- [预先固定的指标与语料](../bench_data/content-search-office-r4/bench/PREREGISTRATION.txt)；[真实 IPC 报告与逐场景结果](../bench_data/content-search-office-r4/bench/runs/OfficeFinal-paired/REPORT.md)。
- [私有链接输入](../bench_data/content-search-office-r4/link/OfficeFinal/build-evidence.json)；[实际解包校验](../bench_data/content-search-office-r4/bench/packages/OfficeFinal/verify.log)。本地增强包未安装、未签名发布。

## 真实窗口核对

在隔离桌面启动真实 Pulse 窗口，把完全相同 SHA-256 的 run-edge.docx 交给各自的增强包，通过应用内高级搜索查询。两个版本都返回一个文件和 L2，但旧结果行是“段首：蓝色河岸证据”，新结果行是“段首：蓝色河岸证据 之后的第一段文字 以及最后一段文字。”。[实际结果行及进程状态](../bench_data/content-search-office-r4/ui/run-1796194928007966400/observed.json)；[旧窗口帧](../bench_data/content-search-office-r4/ui/run-1796194928007966400/Old/frame-0.png)、[新窗口帧](../bench_data/content-search-office-r4/ui/run-1796194928007966400/New/frame-0.png)。在 1600×900 的原生“内容”视图中核对了实际帧，新行末尾的句号可见；默认窄名称列仍会按列宽裁切。这是功能对照，不判断窗口速度。

## 第二项产品取舍：不推迟并行解析器的启动

另做了一个独立候选：同一查询中让小 OOXML 优先复用已启动的解析器，只有等待达到 64 ms 才额外开槽。不跨查询保留子进程或缓存正文。**该候选没有合入。** 对照是上文已修复正确性的 OfficeFinal，不与上文 R3 样本混算。

8 对、336 次真实 IPC，小批量的配对完成时间和同时驻留内存有改善，但只有 6/8 对方向一致，没过预先要求的 7/8；部分短查询的工作集采样也不足。按配对中位数，1 大 + 5 小文档完成时间慢 15.0%，12 个大文档慢 23.8%。候选有一次大 DOCX 超时并丢掉本该返回的结果。测试期间本机有其他编译，不能把某次超时直接归因于调度；也不能据此放行。两个版本均有一次查询终态后 500 ms 仍观测到子进程，16 个宿主在关闭后均正常退出、无最终残留。未挑时段补跑，未把这些数字计为交付版的节省。

[对照报告、配对结果与负面案例](../bench_data/content-search-office-r4/bench/fanout/runs/Fanout64-paired/REPORT.md)；[预设取舍门槛](../bench_data/content-search-office-r4/bench/fanout/PREREGISTRATION.txt)。工作树的 document_reader.cpp 与试验前字节哈希仍相同。交付的是 [OfficeFinal 测试包](../bench_data/content-search-office-r4/bench/packages/OfficeFinal/content-pack-1.0.62)，不是 Fanout64。
