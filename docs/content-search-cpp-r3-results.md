# R3：保留 C++，优化内容增强包（2026-12-01）

## 决策与改动

上一轮在真实包内对比了 Rust 和相同算法的 C++，Rust 没达到替换门槛。本轮改的是工作树中的默认 C++ 实现，文件名索引、缓存数据库格式和增强包协议均未改变。测试包未安装或发布。

- [文本读取器](../src/index/text_task_reader.cpp)：C 区域设置下，对不存在大小写变体的查询（例如纯汉字）直接查找；对含英文字母的不区分大小写查询，x64 先成批筛选可能的首尾，再逐字验证。其他区域设置遵从原 CRT 大小写规则。主、备解码器复用文件读取区，只各自保留最多 4 个未完成字节。
- [持久内容索引](../src/index/content_index.cpp)：同步匹配直接读当前 SQLite 行；单条正文达到 8 MiB 队列预算时，保持行有效直到该 worker 结束，再读取下一行。不需要给约 16 MiB 的正文再分配一份同等大小的字符串。能并行的较小正文仍由各自任务持有，不把数据库游标借给后续异步扫描。

## 同机、同负载，新旧对照

|指标|旧 C++|新 C++|口径|
|---|---:|---:|---|
|ASCII 末命中，首条正确 IPC p95|28.627 ms|12.846 ms|约 4 MiB、热查询，30 对|
|中文、不区分大小写、末命中，首条正确 IPC p95|38.311 ms|25.402 ms|同上|
|96 个小文件，首条正确 IPC p95|3.899 ms|6.049 ms|区间跨零，不宣称改善或等效|
|窗口重复查询，首次绘出正确片段 p50 / p95|149.204 / 227.988 ms|143.051 / 201.303 ms|每版 30 次；四份各约 1 MiB 文本|
|每个新窗口的首个查询，绘出正确片段 p50 / p95|179.991 / 205.724 ms|182.899 / 210.377 ms|每版仅 6 次，未改善|
|即时搜索峰值总工作集：ASCII / 中英混合|14.50 / 14.13 MiB|13.57 / 12.86 MiB|8 文件、每个约 4 MiB，各 6 个配对、中位数|
|读取持久库大正文，峰值总工作集|76.85 MiB|60.89 MiB|同一数据库，10 对，单进程峰值的中位数|
|同一缓存查询，峰值提交量 / 完成时间中位数|68.01 MiB / 674.91 ms|52.01 MiB / 549.81 ms|结果、顺序、行号与片段核对|

IPC 首条指正确文件、行号和完整片段到达客户端，不是窗口绘制。窗口对照用独立桌面的真实 Pulse 窗口和实际增强包；计时到绘制函数返回，不含物理显示器刷新。六组交替 AB/BA，共 72 个查询，未剔除失败轮；72 个均正确。窗口数字是该语料的观察值，没有把后台两个预注册指标的统计结论外推到 UI。

内存是 Windows 记录的独立 Pulse.Content 进程峰值，不是私有工作集、整个 Pulse 进程树的总和或文件名索引服务常驻内存。无强制清空工作集；即时查询结束后 1 秒两版均约 11 MiB。没有测冷磁盘、用户整个磁盘或长期运行。缓存基准刻意含两条大正文，普通小文件不会各省 16 MiB。

## 准确性、负面结果和后续优先级

- 同一读取器测试：旧/新/独立回退副本各 47/47；涵盖中文、UTF-8/UTF-16/GB18030、多字节跨块、大小写、错误和取消。覆盖首尾筛选误报、所有 SIMD 起点及余数。功能目标是保持准确性，未把固定语料的正确率写作真实用户的召回率。
- 真实增强包 30 对、840/840 个 IPC 查询符合预期，60/60 个进程正常退出。最终合并包再验 14/14，并核对 DOCX 与三种文本编码的实际路径、行号、片段；25/25 退出协议场景通过，无强杀。持久缓存 A/B 核对升降序、结果上限、零命中和取消，最终解包版也单独通过同组断言。
- 小文件没有稳定收益，40 字节 UTF-16 的读取器微测为 106.5 → 191 微秒；中文区分大小写的 IPC 对照也未证明变快。窗口首次查询未改善。没有以编译成功或平均值掩盖这些结果。
- 单次混合目录验收里，文本首条 252 ms，DOCX 正文正确但约 10.03 秒才返回。该次 Office 通道在提取阶段用 9.77 秒、匹配仅 11 微秒。这不是 DOCX 快了的证据。在最终包上用同一 DOCX 单独连续复查四次，首个正确片段分别在 1088、141、1366、115 ms 返回。未复现 10 秒，但热轮仍可达 1.37 秒。每次匹配只用 9–29 微秒；四次都启动了文档子进程。原慢样本中等待子进程响应 9.19 秒（含枚举，不能与提取时间相加）。[单 DOCX 复查及分段数据](../bench_data/content-search-cpp-r3/bench/docxdiag-a8960445/stage-compare.json)。后续优先定位提取延迟波动，不将单次观测归因于语言、磁盘或某一解码器。

## 本机复核

在仓库根目录运行；性能对照固定同期输入，仅隔离替换相应部件，最终合并包另做功能与窗口验收。重复执行会写新运行目录。原始记录与未安装的本地包位于 bench_data：

- [预注册 IPC A/B 报告及命令](../bench_data/content-search-cpp-r3/bench/IPC-REPORT.md)；[逐次原始帧、配对统计](../bench_data/content-search-cpp-r3/bench/formal-e47612f5)。
- [即时进程工作集和提交量](../bench_data/content-search-cpp-r3/memory/20261201-221544-cf1546be/summary.json)；[读取器基线、候选、回退及微基准](../bench_data/content-search-cpp-r3/algorithm/VERIFICATION.txt)。
- [缓存 A/B 原始样本](../bench_data/content-search-cpp-r3/cached/db-run/measure-43ee2d41/samples.jsonl)；命令：`python -I scripts/bench_content_cached_body.py --A bench_data/content-search-cpp-r3/cached/baseline --B bench_data/content-search-cpp-r3/cached/candidate --run bench_data/content-search-cpp-r3/cached/db-run --repeat 10`（退出 0）。[最终包单独复核](../bench_data/content-search-cpp-r3/cached/db-run/measure-77cb9662/samples.jsonl)。
- [窗口配对原始输出、日志、图片](../bench_data/content-search-rust-p2/ui/run-7b9c8389b9)；`python -I tools/content_match_ui_experiment/run.py measure CppR3Before CppR3After`（退出 0）。沿用既有实验目录名，两个载荷都是 C++。
- [最终包与文档/退出验证](../bench_data/content-search-cpp-r3/bench/FINAL-CHECKS.md)；[本地增强包](../bench_data/content-search-cpp-r3/bench/Final/content-pack-1.0.62)。
