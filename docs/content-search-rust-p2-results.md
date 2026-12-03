# 内容搜索：Rust 选型实测（P2）

**对象不是整个索引器的重写。** 在临时文件夹正文搜索的生产流式读取器里，只替换“在已经解码的 UTF-16 窗口中定位字面短语”这一步。Win32 文件读取、UTF-8/UTF-16/GB18030 解码、文档宿主、取消和 IPC 保持相同。下列结果不能外推到文件名索引、PDF 解析、所有 Rust 算法或其它机器。

## 对照如何成立

| 代号 | 实际执行的代码 |
| --- | --- |
| A | 当前生产 C++ 搜索 |
| B / C（V1，探索） | 等价的 UTF-16 Horspool 跳表算法，分别由 MSVC C++ / 优化编译的 Rust 静态库执行 |
| B2 / C2（V2，选型） | 在 B/C 前使用完全相同的适用条件。仅长 8–128 的 ASCII 不区分大小写查询、且窗口至少 512 个单元时启用；前 8 个位置便命中则直接返回。其余情况使用原 C++。遇到需要非 ASCII 折叠的字符，按原算法重新确认，不改变编码选择 |

先做 V1 是为了拆开“换算法”和“换语言”。其单字符精确未命中微基准从 A 的 0.79 ms 增至 B/C 的 76.86/83.26 ms，不能不加选择地启用。这一失败保留在 [V1 原始数据](../bench_data/content_match_kernel/timings.txt)。V2 在正式三方比对前冻结，不是看完端到端数据再换工况。V2 的 [差分检查](../bench_data/content_match_kernel_v2/correctness.txt) 覆盖三种 locale，共 152,178 对；三个实现用同一份原文与预期结果。Rust 自身的两个测试也通过。

## 真实增强包，不是只跑内核

实验私有构建使用同一个工作树的 Release 配置和公共对象。各版本均启动真实 `Pulse.Content.exe`；`Pulse.Document.exe` 哈希一致。常规计时包不打诊断标记。每个会话使用私有管道、隔离配置和可重建文件，不修改安装版。

主场景预定为同进程再次搜索约 4 MiB UTF-8 日志末尾的 ASCII 短语。计时从请求开始，到收到**正确文件、行号和完整片段**的第一批 IPC 响应，不是匹配内核耗时，也不叫窗口首显。按 ABC 的六种排列轮换，30 个轮块；各后端每个主要工况各 30 个观测，p95 使用 nearest rank，不剔除慢样本。

| 主场景（毫秒） | 原 C++ A | 同算法 C++ B2 | Rust C2 |
| --- | ---: | ---: | ---: |
| 首个正确结果 p50 | 16.404 | 10.517 | 10.009 |
| 首个正确结果 p95 | 23.828 | **13.493** | 13.721 |
| 最终完成 p95 | 25.061 | 14.683 | 14.671 |

按事先约定，Rust 应相对同算法 C++ 的首个正确结果 p95 至少下降 15%，且差异超过波动。实测 Rust **慢 1.69%**；按轮块配对重采样的收益区间为 **−6.20% 至 +18.62%**。两种候选均优于原算法的这个特定样本；这不是 Rust 独有的收益。进程冷启动首命中 p95 为 A/B2/C2 = 83.577/49.120/534.578 ms，C2 大量小文件完成 p95 也出现上尾升高，不能从热场景推断全局提速。

正式记录含 729 次查询，其中 720 次计时查询均通过文件、行、片段和终态断言。另行保留取消、精确块边界、文档/多编码检查；原块边界样本三版均截短片段，不计作命中提速。B2 的两次关闭响应异常也保留，不将正确返回搜索结果等同于全部正常关闭。首次 smoke 曾在负载下遇到文档提取超时；隔离复测的通过不能删去早期失败。逐次数据见[正式运行](../bench_data/content-search-rust-p2/workloads/20261201-214048-5c64f227)及其中 `manifest.json`、`responses.jsonl`、`processes.jsonl`、`gate.json`。

### 为什么也没有直接把 B2 设为默认

B2 相比 A 的主工况 p95 改善 43.4%，按轮配对的 95% 区间为 36.3%–45.7%。但在应回退至原内核的多编码工况，首次正确结果 p95 从 2.302 升至 4.496 ms，触发既定的防退化标准。这是端到端信号，不是证实 B2 内核导致延迟。故 B2 保留为可复跑候选，不把只在长 ASCII 查询成立的收益报告成发布版普遍提速。[A 与 B2 的单独审查](../bench_data/content-search-rust-p2/ab-review/review.md)

### 窗口是否也变快

真实独立桌面窗口通过正常搜索入口提交查询，等到正确文件、行号和片段就绪，计至 compositor 的渲染调用返回；保存 PNG 在该时间点以后。不是显示器物理呈现时间。四个约 1 MiB 的 UTF-8 文件，每次查询在文件末段命中，六种包顺序轮换。每个后端 6 个新窗口、每窗口 6 条独立短语，共 108 次，完整一轮无缺样。以下是每后端 **30 次同窗口后续查询**：

| 提交至正确结果帧（ms） | A | B2 | C2 |
| --- | ---: | ---: | ---: |
| p50 | 146.790 | 145.457 | 139.708 |
| p95 | 210.312 | **171.043** | 184.987 |

首次提交每包只有 6 次，不作发布推断。此前一次运行在 B2 第三个查询未等到正确行而中止，原因未证实，[原失败日志](../bench_data/content-search-rust-p2/ui/run-148e219902/0-B2/window.log)保留，没有并入成功分位数。之后仅补充失败记录、保留当时可链接的窗口对象列表，未放宽断言；[完整 108 次采样](../bench_data/content-search-rust-p2/ui/run-12da83bf4f/samples.json)与[实际 Rust 窗口截图](../bench_data/content-search-rust-p2/ui/run-12da83bf4f/0-C2/frame-2.png)另存。最终不含实验内核的交付包也单独跑了六条窗口查询，[六张结果帧与日志](../bench_data/content-search-rust-p2/ui/run-3d0deb30dd/0-Final/window.log)全部正确。

## 这轮实际进入工作的修复

1. **跨 64 KiB 块的片段上下文。** 原始 4 MiB+3 字节的文件第 42368 行应为 `audit: inventory_revision_z confirmed`，A/B2/C2 都只给出结尾 `confirm`。在看到任何三方正式比较结果前，将同规模的近 EOF 整行样本单独用于计时，同时把原始样本保留为独立断言。修复只在需要时继续读取有限上下文，受到行尾、上下文上限、EOF、编码校验和取消规则约束。相同边界新增 10 项断言原先只通过 2 项，改后 10/10，连同原有共 43/43；真实管道也收到完整的 `confirmed`。
2. **主动关闭响应被截断。** 两次 B2 异常均在已收到 ACK 头后读正文时发生。控制实验在 A/B2 上分别稳定复现：延迟读取 ACK 头或正文，各 0/5。停止处理现在只给该响应有限排空机会；父进程结束或到时仍可取消，不增加正常检索时的轮询。仅改 ACK 的私有对照 25/25。整合候选首轮 24/25：延迟读头和正文各 5/5，但客户端完全不读时有一次约 3.459 秒才自然退出，超过原定 3 秒；未强杀，也不把这次记录成通过。[ACK 原始验证](../bench_data/content-search-rust-p2/ackfix/VERIFICATION.txt)

最终候选 **不链接实验 Rust**，SHA-256 为 `b6943daa48bb2533e9b3c8c67d3389ff2045650d5fdae1eddc38d8a6904d1655`。同一冻结语料的完整一轮真实查询 **11/11**（包括原边界、编码、DOCX、取消），两份 LZMS 资产的官方仓库校验脚本通过。该候选没有安装或发布；前述 A/B2/C2 数据不当作最终包本身的性能指标。[组合包清单](../bench_data/content-search-rust-p2/builds/Final/manifest.json) · [查询结果](../bench_data/content-search-rust-p2/builds/Final/workload-round/summary.json) · [源码回退验证](../bench_data/content-search-rust-p2/delivery/DELIVERY.txt)

上面的组合包另外再按**相同的 3 秒门槛**跑原五种关闭情形各五次：25/25 通过，0 强杀，不读 ACK 的五次为 785–884 ms。初次 24/25 与此次结果分别保存，不用后测覆盖原先的 3.459 秒超时，也不保证所有机器每次都在 3 秒内退出。[独立复测原始记录](../bench_data/content-search-rust-p2/ack-recheck-4ab6459a/rows.json)

## 复跑入口

- [实验匹配代码与生成器](../tools/content_match_experiment/make_reader.py)：在私有目录生成替换翻译单元，不覆盖生产源码。
- [原始与保护版微基准](../tools/content_match_experiment/run_probe.ps1)：分别运行无参数与 `-Guarded`；保留正确性、计时和工具链记录。
- [真实包定向构建](../scripts/build_content_match_experiment.py)：x64 VS 环境中运行默认构建，再运行 `--phase variants --guarded-only` 生成 B2/C2。各版文件、库、哈希和 reader 日志在 [builds](../bench_data/content-search-rust-p2/builds)。
- [实际 IPC 交错驱动](../scripts/bench_content_match_backends.py)和[独立窗口驱动](../tools/content_match_ui_experiment/run.py)；前者不启动 UI，后者通过正常查询分发、结果模型与 compositor 测至渲染调用返回。两类时间分开报告。

要在本机复测**同一批冻结包**，不需要重编：

```powershell
$p = 'D:\pulse\bench_data\content-search-rust-p2\builds'
python -I D:\pulse\scripts\bench_content_match_backends.py --A "$p\A" --B "$p\B2" --C "$p\C2" --repeat 30
```

对这一批旧逻辑的冻结包，驱动会保留已知边界用例失败并返回非零，这是有效记录，不是纯速度测试应忽略的错误。要在 x64 VS 环境为**新的工作树**另做构建，请先设 `$env:PULSE_MATCH_BUILD_TAG='repeat-01'`（用新的标签），输出到 `builds-repeat-01`，避免覆盖冻结证据。修复后再编的 A/B2/C2 不应标为历史同一二进制。

**语言决策：不将 Rust 匹配器设为默认，不增加正式增强包对 Rust 的依赖。** 对性能考察的停点是三方对照与选型，不是完成整个重构，也不是说 Rust 在所有方案上都不会更快。
