# Pulse 预览对标和增强优先级

对标日期：2026-12-09。以本地 1.0.63 工作树为准；三方项目作为功能参照，没有用不同硬件的数字作速度排名。

| 参照 | Pulse 已有 | 还缺什么 |
|---|---|---|
| [QL-Win QuickLook 插件目录](https://github.com/QL-Win/QuickLook/wiki/Available-Plugins) | Native SDK 能在快速预览、详情面板及支持的缩略图入口注册提供器；已有 SQLite、图片、Office、PDF、归档及纯文本等原生路线。 | 插件生态覆盖比 Pulse 更广。可首选 Parquet / Arrow IPC / DuckDB 的只读数据预览插件，复用现有表格；不为少用格式增大主程序。 |
| [PowerToys Peek](https://learn.microsoft.com/en-us/windows/powertoys/peek) | 已有内置 SQLite 表、ZIP 浏览及文本回退等路线。 | Peek 文档明确规定交互区域内方向键留给内容、Alt+方向键用于切换文件。Pulse 适合继续核对列表、搜索结果和固定窗口里这些按键的一致性。 |
| [SumatraPDF 导航](https://www.sumatrapdfreader.org/docs/Scrolling-and-zooming) | 原生 PDF 引擎已支持多页、页缩略图、有书签时的目录、缩放、查找和复制当前页文字。不需要换引擎或再做一套目录。 | 单页 PDF 以前走普通位图分支；查找范围超过 200 页或文字预算时没有提示，扫描件与普通无匹配难分辨。精确命中框和按需续查已补齐，见第二批回归。 |
| [QuickLook OfficeViewer](https://github.com/QL-Win/QuickLook.Plugin.OfficeViewer) | 原生 Office 路径能快速显示内容，系统预览处理器可作为高保真路线。 | 应明确原生阅读版与高保真版的区别。先以 Office 自身导出为参照测脚注、分页、嵌入图表和字体；没有经过对照不把能打开等同为无损还原。 |

## 第一批：补 PDF 查找的可用性

- 标准快速预览中的原生单页 PDF 进入分页阅读器，使用同一套 Ctrl+F 和复制当前页文字；保留详情栏单页缩略图原路径，不把 Shell 缩略图当正文。
- PDF 查找区分未就绪、文字读取失败、全文本没有命中、无可搜索文字和部分文字覆盖。PDFium 的预算和取消规则保留，不加入 OCR，也不在 UI 线程解码。
- 加密与损坏/不支持的 PDF 使用不同提示，不请求密码、不改文件、不增加外部执行链。
- Windows 回归：`pulse_preview_command_test`、`pulse_preview_perf_property_test`；界面使用 `python -I scripts/test_preview_pdf_find.py --exe build-themes-st/pulse.exe --out <新目录>`。界面脚本仅使用合成输入和隔离配置。

## 后续排序

1. PDF 精确匹配高亮和按需续查。先对扫描 PDF 及 201/1000 页大小样本做取消、换文件、延迟和内存回归。
2. Office 保真验收，以及“原生阅读／系统版式”的清楚入口。以 Office 导出的 PDF 或人工检视作为参考，不要求阅读重排结果逐像素一致。
3. 提供最小数据预览插件样例，再按用户使用率增加格式。读取和解析在隔离宿主中，限行数与文件大小，不在主进程引入全量数据库运行时。

## 第二批（1/2）：PDF 当前命中的精确高亮

本地实现已通过 Windows 验收。按 Ctrl+F 后直接在当前命中文字上绘制标记；用下一匹配切换同一页的两个命中，核对字形位置与截图。PDFium 在隔离预览宿主按需提供当前命中页的归一化坐标；坐标缺失、预算之外、不可映射时保留原有整页提示。命中滚出视野时尝试把字形带入视口，当前验收未覆盖所有旋转和复杂裁剪文件。

真实预览宿主 IPC 回归通过；实际 Quick Look 窗口回归 7/7 并正常退出。原始截图和日志见 `bench_data/preview-pdf-geometry-confirmed-0267c668`。初次增量构建混入了旧的窗口结构对象，重新编译直接依赖后退出正常。未发布。

## 第二批（2/2）：长 PDF 按需续查

- 前 200 页仍是首批上限。当前范围未命中，或已走到最后一个已知命中时，按 Enter / F3 或点查找栏右侧继续。宿主每批最多 32 页，读到下一批命中即停；整份可读取正文都查完后才显示无匹配。扫描件不做 OCR，读不全的页不会被当作完整覆盖。
- 窗口只保留首批正文和当前词的后续命中位置，不累计后续各批正文。Esc 关闭查找，修改搜索词或换文件会丢弃旧查询的续查状态；关闭查找不再派发后续批次，同一文件已发出的单个批次可正常结束。切文件继续使用原有预览宿主的旧请求取消机制。
- 实际 Windows 窗口两次独立运行均为 16/16、退出码 0。实测第 201 页可续查并精确高亮；第 1,000 页可到达，没有提前回到第一页；修改搜索词、Esc 和切换文件未出现旧命中。首轮测试曾因共享窗口继承上一个用例的全局搜索词而误判 Esc，隔离前置状态后保留并强化断言，两次复测通过。
- 千页合成样本从发起续查至末页已渲染且字形可用：750 / 812 ms；Pulse 主进程累计 CPU 时间各 31 ms。主进程私有内存从约 238 MiB 到采样峰值约 291–292 MiB，含渲染和缩略图开销；该预览宿主自身的采样峰值约 35 MiB。持续保留的正文不超过初始 200 页。不是实际长文档、老电脑、UNC 或 Windows 8.1 的速度保证。
- 回归：`python -I scripts/test_preview_pdf_find.py --exe build-themes-st/pulse.exe --out <新目录>`；窗口日志及对照截图在 `bench_data/preview-pdf-continue-confirmed-79eaea1d-1`、`-2`。同一构建的 `pulse_preview_perf_property_test`（真实 IPC 游标与精确字形）、`pulse_preview_command_test`、`tools/l10n/gen_strings.py --check` 均通过。没有安装、上传或发版。

## 第三批：Office 版式与正文保真

以 Word、PowerPoint、Excel 自己导出的参考 PDF 为准，使用同一组本地合成文件对照这轮修改前后的 Quick Look 富内容请求。没有用普通缩略图替代阅读器，也没有用“能打开”推断“原样显示”。

| 场景 | Office 导出 | Pulse 本轮结果 |
|---|---|---|
| DOCX 正文中的脚注 | 第一页有脚注标记和文字 | 旧宿主能读正文但丢脚注；新宿主在正文加 `[1]`，末尾显示对应脚注。验证的是文字关联，不是 Word 的页内编排。 |
| DOCX 手动分页 | 页前、页后锚点分属第 1 / 第 2 页 | 阅读版保持正文顺序并继续重排，不伪造 Word 页码；有分页需求走系统版式或 Word。 |
| XLSX 内嵌柱状图 | 一页同时有数据和图表标题 | 两版原生表格均能读单元格，仍不绘制图表。系统版式入口已明确命名；下一节确认此样本在系统处理器中也只显示图表外框。 |
| PPTX 原生文字框 | 单页有正文标记 | 两版富内容均保留该标记。PowerPoint 的自动插图表接口在本机失败，改用 Excel 图表样本；不据此宣称 PPTX 图表或复杂动画已经验证。 |

- 脚注只读取文档内关联的 XML，不访问外部目标；按首次引用编号并去重，使用现有正文格式显示。单部件 4 MiB、最多 512 条、每条文字 4,096 个 UTF-16 单元；不保证 Word 自定义编号、原页位置、尾注或脚注中的富媒体。[Microsoft 的 DOCX 脚注结构说明](https://learn.microsoft.com/en-us/dotnet/api/documentformat.openxml.wordprocessing.footnote?view=openxml-3.0.1)。
- Quick Look 标题栏与折叠菜单使用清楚的“阅读版／系统版式”命名，表格仍叫“表格”；详情栏的系统版式开关与标题栏用法一致。保持现有优先级，不自动启动外部 Office。
- 正常激活的 Windows Quick Look 窗口 3/3，已实测 Word 系统预览覆盖层呈现并可切回阅读版。探针早期安全模式或不激活窗口会使覆盖层禁用/隐藏，均未当作系统版式通过。没有逐像素比对系统覆盖层与 Word PDF。
- 可复跑：`scripts/test_preview_office_fixtures.ps1` 生成素材及参考 PDF，`scripts/test_preview_office_fidelity.py` 对照旧新 IPC 和实际窗口。记录、截图：`bench_data/office-fidelity-ab-e2ae8ecf/active-6b90219b`。预览命令回归、本地化检查通过，未安装或发布。

## 第四批：Excel 嵌入图表的系统版式验证

同一份 XLSX 三方对照：

- Pulse「表格」：显示数据 2、7、3，不显示图表。
- Pulse「系统版式」：Excel 预览处理器已加载并呈现；单元格和图表圆角外框可见，但标题、数据轴和柱形均未显示。先用 PrintWindow 获得同样结果，随后用无遮挡的实际合成画面排除单纯截图漏层。
- Excel 本体导出 PDF：标题、网格线、图例及三根彩色柱形均存在。

实际窗口流程 4/4（原生表格、处理器像素、合成像素、切回原生表格）；这不等于图表保真通过。截图并排见 `bench_data/office-fidelity-ab-e2ae8ecf/excel-proof-2d7addfe/excel-reference.png` 和同目录 `excel-system-composed-overview.png`。复测脚本：`python -I scripts/test_preview_excel_system.py --exe build-themes-st/pulse.exe --fixture <合成 XLSX> --out <新目录>`。

结论只覆盖这个工作簿和本机 Office。尚未覆盖 Excel 本体另存的样本和其他图表类型。需要看完整图表时，点现有「用 Excel 打开」。本批添加的是验收和取证，不修改产品渲染，不安装或发布。

### Windows 资源管理器对照

在 Windows 原生文件资源管理器中选中同一份 `reference-5439c3ed/chart-fixture.xlsx`，通过预览窗格查看 `Sheet`。窗格能读出 `SeriesAnchor` 和 2、7、3，但同样只显示图表外框，标题、坐标轴和柱形缺失。将右侧窗格从约 340 加宽到约 730 截图像素后仍是空框，排除仅因初始窗格过窄。Excel 本体导出的参考 PDF 同时显示标题和三根彩色柱形。

本样本的空框不是 Pulse 独有；未据此推断每种 Excel 版本或图表都如此。暂无证据支持为了该样本修改 Pulse 的嵌入或窗口布局；完整图表继续用「用 Excel 打开」。本次没有修改产品代码或默认文件管理器设置。

## 第五批：Native SDK 数据预览样例

`sdk/native/samples/parquet-preview/` 增加 .parquet 预览参考实现。DLL 只注册公开 SDK 接口和转发表格数据；PyArrow 在带时间、内存与子进程限制的独立助手中运行，不链接进 Pulse。表格复用现有 Quick Look，插件表格状态栏显示所选文件的真实扩展名，明确标注被截断的结果。预览的「源码」切换显示样例转换出的 CSV，不是 Parquet 二进制原文。

- 当前只预览前 64 行、最多 24 个支持的标量列。单元格显示文本上限 192 字节；后续行、跳过的列和被裁短的值不会被标为完整。拒绝超过 256 MiB 的文件和过大的页脚。不会把助手的资源隔离等同于权限沙盒。
- 实际 Windows Quick Look 3/3：Zstd 多行组文件显示正确，中文、引号、逗号、换行标记、空值可见；同一份 130 行素材只展示前 64 行；换到损坏文件没有沿用旧表格。合法、损坏文件的 SHA-256 在测试前后均不变。结果及截图见 `bench_data/parquet-qa-802d4f5a/acceptance-2aeb0d5e`。
- 这是开发样例：构建使用明确指定的本机 Python 3.14 和独立 PyArrow 依赖目录，非可直接分发的安装包。同一构建中助手解析错误会结束请求，不影响主程序；没有安装到正式配置或发版。更多类型前优先评估可分发的固定依赖助手和大样本开销。

## 第六批：Parquet 免安装 QA 包

新增可选 `PULSE_PARQUET_PORTABLE=ON` 和离线打包脚本 `sdk/native/samples/parquet-preview/pack_portable.py`。便携 DLL 只从自身旁边定位运行时，保留预览助手的时间、内存和进程限制，不回退到系统 Python，不在预览时下载依赖。构建输入固定为 [CPython 3.14.11 Windows x64 嵌入包](https://www.python.org/downloads/release/python-31411/) 和 [PyArrow 26.0.1 对应 wheel](https://pypi.org/project/pyarrow/26.0.1/#files)，严格校验 SHA-256，保留上游许可和声明。篡改输入被拒绝，未生成 ZIP。

- 本机测试 ZIP：`bench_data/parquet-portable-73d46/Pulse-Parquet-Preview-x64-local-qa.zip`，42,588,692 字节；解压 114,318,133 字节；SHA-256 `9110a604644579a06cedf9cd280262ca8cf8ec85c790c66e2dd3ecb4e2c09ce9`。
- 按样例 README 命令移动到带中文和空格的另一目录。应用进程 PATH 仅保留系统目录，PYTHONHOME/PYTHONPATH 指向无效位置；确认解释器和 PyArrow 来自解压目录。实际 Quick Look 3/3，进程退出 0；另有独立解析三项通过：Snappy 完整小表、Gzip 宽表 24 列及多字节裁剪、损坏文件无表格输出。证据位于同一 QA 根目录的 `移动验证 2/预览结果`。小样本首张表格两次分别 187、890 ms，不是同条件基准，不据此宣称提速。
- 这是本地 QA ZIP，不可直接当作签名 `.pulse-ext` 安装。当前正式插件包只接受平铺文件，而 PyArrow 与嵌入运行时使用子目录。没有修改主程序、包格式或公开发布；尚未做全新 Windows 机、Win8.1/ARM64、接近输入上限的大样本或签名安装验证。正式分发前优先验证较小的自包含助手，保留每个文件的完整性检查，不为此放宽现有插件包路径规则。
