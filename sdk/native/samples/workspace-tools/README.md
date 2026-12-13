# 多窗格工具示例

这个 Windows x64 插件只读取 Pulse 已加载的列表并更改视图。启用后在工具栏建议添加一个统计按钮，并提供两个右键菜单命令。

- **查看各窗格项目数** 每个窗格只取一行，用返回的总数显示所有可见项目。星号标记焦点窗格，短横线代表暂时不可读。按钮由用户决定是否保留。
- **切换 CSV 筛选** 在空筛选与 `*.csv` 间切换，保留用户已有的其他筛选。
- **按文件大小区间分组** 在详情视图显示“大小区间”列后使用，按空文件、不超过 1 MiB、超过 1 MiB 三种规则归类。取消分组用 Pulse 的标准分组菜单。

使用 `pulse.actions` V4 时，插件订阅标签、布局、焦点与目录变化。焦点窗格加载中或没有可读目录时，它会禁用筛选和分组，目录就绪后恢复。V3 宿主按点击时的状态检查，缺少 V3 时跳过注册。资源声明和接口的关系见 [SDK 指南](../../README.md#workspace-sdk)。

使用 x64 Visual Studio 开发者终端，在示例目录运行以下命令。翻译来自 `strings.tsv`，修改后先执行第一条命令。

```powershell
python ../../../../tools/extensions/native_strings.py .
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

`manifest.json` 是生成本机清单的模板。首次加载前请核对来源，并确认宿主版本提供以上接口。
