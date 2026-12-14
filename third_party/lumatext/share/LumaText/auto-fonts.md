# Windows x64 自动选字体

## 快速试用

在 SDK 的 `bin` 目录启动 `lumatext_compare.exe`。两栏默认共用自动选择的字体和排版，顶部显示中西文首选字体及来源。左栏使用上一版 4× Box，右栏使用新的轮廓面积积分。取消“同布局对照”可以恢复左栏的微软雅黑基线。

SDK 不附带、下载或注册字体。使用自己可用的字体文件即可，应用可保留一套共享副本。不需要为每个程序复制字体。

| 检测到的可选字体 | 简体中文和全角标点 | 西文和半角数字 |
| --- | --- | --- |
| 苹方和 SF Pro | PingFang SC | SF Pro |
| 只有苹方 | PingFang SC | Segoe UI |
| 只有 SF Pro | 微软雅黑 | SF Pro |
| 都没有 | 微软雅黑 | Segoe UI |

表格按系统已有微软雅黑和 Segoe UI 说明。常用 UI 字号优先选择 SF Pro Text，也识别 SF Pro、部分 San Francisco 家族名和 SF Pro Display。缺少首选系统字体时会查询其他已安装字体，例如 SimSun 或 Arial。缺少某个字形时会为整个字素簇尝试备用字体，包括 Segoe UI Emoji 和 Segoe UI Symbol。所有字体均无法覆盖时，布局返回 `LT_E_FONT_UNAVAILABLE`，调用方可保留原有绘制路径。

## 检测目录

每种文字独立选取首个可用来源。默认顺序如下。

1. 应用 EXE 旁的 `Fonts`，与进程当前工作目录无关。
2. 当前用户的 `%LOCALAPPDATA%\LumaText\Fonts`，可由多个接入应用共用。
3. DirectWrite 能找到且可以读取本地文件的已安装字体。
4. 已安装的 Windows 备用字体。

目录内支持直接放置文件，也会检查 `PingFang`、`SF Pro`、`SFPro` 三个子目录。例如采用共享目录时，可以这样组织文件。

```text
%LOCALAPPDATA%\LumaText\Fonts\
    PingFang\
        PingFang.ttc
    SF Pro\
        SF-Pro-Text-Regular.otf
        SF-Pro-Text-Bold.otf
```

文件名仅作示例。检测按字体内部家族名、样式、字形覆盖和字重识别，支持 TTF、OTF、TTC、OTC 和可变字体的常用整百 `wght` 实例。使用常规宽度的直立样式。选择同一来源的相近字重，不会跨目录拼接同一家族的不同版本。目录扫描只在创建字体集合时进行，替换文件后应重启应用，或重新创建上下文和字体集合。

## 接入单行布局

在 CMake 中用 `find_package(LumaText 0.1 CONFIG REQUIRED)` 和 `target_link_libraries(your_target PRIVATE LumaText::D2D)`。将 SDK 根目录加入 `CMAKE_PREFIX_PATH`，运行时将 `bin/lumatext.dll` 放在 EXE 旁。请配套更新头文件、导入库和 DLL。

```cpp
#include <lumatext/lumatext.hpp>

// 在应用初始化时调用一次，将 fonts 保存在上下文旁。
lt_result prepare_fonts(lt_context* context, LumaText::FontCascade& fonts) {
  return lt_font_cascade_create_auto(context, nullptr, fonts.put());
}

// 用同一个 context 创建 frame 和 layout。可在布局参数不变时复用 layout。
lt_result draw_title(lt_context* context, lt_font_cascade* fonts, lt_frame* frame) {
  constexpr wchar_t title[] = L"文件管理 2026 · Quick Look";
  auto line = LumaText::Descriptor<lt_text_layout_desc>();
  line.text = title;
  line.text_length = static_cast<uint32_t>(sizeof(title) / sizeof(wchar_t) - 1);
  line.locale = "zh-CN";
  line.max_width = 640;
  line.base_style = LumaText::Descriptor<lt_text_style>();
  line.base_style.cascade = fonts;
  line.base_style.font_size = 14;
  line.base_style.weight = 400;
  LumaText::TextLayout layout;
  auto result = lt_text_layout_create(context, &line, layout.put());
  if (result != LT_OK) return result;

  auto draw = LumaText::Descriptor<lt_draw_text_desc>();
  draw.foreground = {0.1f, 0.1f, 0.1f, 1.0f};
  draw.background_type = LT_BACKGROUND_TRANSPARENT;
  return lt_frame_draw_text_layout(frame, layout.get(), &draw);
}
```

自动集合使用设计单位排版。以自动集合为基础样式时，省略 `render_config` 和 `profile` 默认启用 CoreText 近似模式。显式提供绘制配置时保留调用方的设置，如需该模式请加 `LT_RENDER_CONFIG_CORETEXT`。已有手动集合和 `IDWriteTextLayout` 接口保留原有选字方式。后者在 DirectWrite 创建布局时已确定字体。

在 CoreText 近似模式下，默认的 `LT_RASTER_FILTER_DEFAULT` 选择轮廓面积积分。已有应用如果显式指定了 Box 或 Mitchell，可把 `raster_filter` 改为 `LT_RASTER_FILTER_DEFAULT` 或 `LT_RASTER_FILTER_AREA` 来使用新路径。需要保留上一版效果时选 `LT_RASTER_FILTER_BOX`。

如果目标是本次采集的 AppKit 窗口，可以先把 `LT_RENDER_CONFIG_CORETEXT` 放进 profile 的浅色和深色配置，再在深色配置上加 `LT_RENDER_CONFIG_HALF_FLOAT_BLEND`。对单行不透明文字使用真实不透明纯色背景。透明材质、普通离屏位图及未知底色保留原来的配置。窗口选项的采集范围见[同字体对照](coretext-27.md)。

## 指定目录和读取结果

```cpp
auto options = LumaText::Descriptor<lt_auto_font_desc>();
options.font_directory = LR"(D:\MyFonts)";
auto result = lt_font_cascade_create_auto(context, &options, fonts.put());
if (result != LT_OK) return result;
auto info = LumaText::Descriptor<lt_auto_font_info>();
result = lt_font_cascade_get_auto_info(fonts.get(), &info);
```

`font_directory` 替换前两个搜索目录，保留已安装字体检测。设置 `options.flags = LT_AUTO_FONT_SKIP_INSTALLED_APPLE` 可跳过已安装苹果字体的查找，保留系统备用字体。`info.cjk_family` 和 `info.latin_family` 是借用的首选家族名，未找到时为空指针。对应的 `cjk_source` 和 `latin_source` 分别报告目录、共享目录、已安装或系统回退。具体字形仍受字体覆盖范围影响。

CoreText 近似模式不保证与 macOS 逐像素相同。字体版本、字重、光学字号和屏幕缩放都会影响结果。
