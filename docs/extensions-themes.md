# 主题包与布局包

主题包、图标主题包和布局包都可以是**只有一个 manifest.json（外加可选的壁纸图片和 SVG 图标）的声明式包**：不运行代码，只描述配色、图标和窗口布局；也可以写进已有原生扩展的 manifest（见文末「规则」）。它们与原生包共用同一套 manifest、打包、签名、安装和商店流程（见[打包与签名](native-packages.md)）。manifest 的字段以 [`schemas/extensions/manifest.schema.json`](../schemas/extensions/manifest.schema.json) 为准，TypeScript 类型见 [`sdk/typescript/manifest.generated.d.ts`](../sdk/typescript/manifest.generated.d.ts)（`ThemeContribution`、`LayoutContribution`）。

完整示例是 Pulse 的三套官方主题，每套都同时有浅色和深色外观（`accentDark`、`variantNames`），并各带一张按外观区分的壁纸、一套文件图标（`iconTheme`）和一套随主题提供的布局：

- [`tide`](../examples/themes/tide/manifest.json)（雾潮：晨雾 / 夜潮，雾蓝与深海、壁纸铺底加半透明磨砂面板（`effect: none` + `panelTransparency` + `wallpaperBlur`）、柔和对比度、胶囊标签页，侧栏通顶的单栏布局）
- [`oat`](../examples/themes/oat/manifest.json)（燕麦：燕麦 / 可可，纸面实色、描边选中、牛皮纸文件夹，无标签页、一行标题栏、图标网格、大字号）
- [`aurora`](../examples/themes/aurora/manifest.json)（极光：晨曦 / 极夜，冷光亚克力透出极光壁纸、下划线标签页，分栏视图 `column_view`、底部命令行和暂存架）

更早的单外观示例（`graphite`、`finder-style`、`mist`、`ink`、`abyss`）仍然可以照着写，但官方主题已由上面三套取代。

## 最快的开始方式

1. 在 Pulse 里打开 **设置 › 外观 › 主题包**，选 **导出当前配色为主题模板…**，然后选一个文件夹。Pulse 会生成 `我的主题/manifest.json`。模板里写着浅色和深色两套外观的全部颜色令牌，取值就是窗口当前显示的颜色（包括当前主题包和强调色）。
2. 用开发模式启动一个隔离的 Pulse。之后每次保存 manifest，窗口都会立即换色，不需要重启：

   ```powershell
   $env:PULSE_TEST_DATA_DIR = "C:\PulseAuthor\theme-data"   # 已存在的空文件夹，与日常配置隔离
   & "C:\Program Files\Pulse\pulse.exe" --test-instance --extension-dev "C:\PulseAuthor\我的主题\manifest.json"
   ```

   如果开发模式下还没在设置里选过主题，Pulse 会直接显示正在编辑的这个包的第一个主题。
3. 校验并打包：

   ```powershell
   python tools/extensions/pulse_ext.py --json validate "C:\PulseAuthor\我的主题\manifest.json"
   python tools/extensions/pulse_ext.py --json pack "C:\PulseAuthor\我的主题\manifest.json" --output graphite.pulse-ext
   ```

   安装到 Pulse 需要发布者签名，流程与其他包一样。

## contributes.themes

```json
"showcase": { "category": "theme" },
"contributes": {
  "themes": [{
    "id": "graphite",
    "name": { "zh": "青灰", "en": "Slate" },
    "base": "system",
    "accent": "#4A63D8",
    "light": { "background": "#EEEEF1", "text": "#1F2329", "fillHover": "#1F23290D" },
    "dark":  { "background": "#15171A", "surfaceCard": "#22262B" },
    "layout": "compact"
  }]
}
```

| 字段 | 必填 | 说明 |
|---|---|---|
| `id` | 是 | 包内唯一，ASCII 字母、数字和 `._-`。用户的选择保存为 `包 id/主题 id`。 |
| `name` | 是 | 纯文本，或 `{ "zh", "en", "tw" }`。繁体留空时由简体自动转换。 |
| `base` | 否 | `system`（默认，跟随 Windows）、`light` 或 `dark`。选 `light`/`dark` 时，用户选中这个主题会同时切换到对应的浅色或深色。 |
| `accent` | 否 | `#RRGGBB`。主题生效期间替换强调色（按钮、选中、指示条）。 |
| `accentDark` | 否 | `#RRGGBB`。深色外观下的强调色；浅色外观继续用 `accent`。必须同时写 `accent`。Pulse 1.0.63 起支持，旧版本会拒绝写了这一项的主题。 |
| `variantNames` | 否 | `{ "light": …, "dark": … }`，两项都要写，各自是纯文本或 `{ "zh", "en", "tw" }`。`base` 为 `system` 的主题在主题弹窗的卡片上显示这两个名字（如“晨雾 · 夜潮”），代替“浅色和深色”。Pulse 1.0.63 起支持。 |
| `light` / `dark` | 否 | 各外观下的颜色令牌，`#RRGGBB` 或带透明度的 `#RRGGBBAA`。没写的令牌沿用 Pulse 自己的颜色，所以可以只改几项。 |
| `metrics` | 否 | 可选几何指标（100% 缩放 DIP）：`radiusWindow`（0–24）、`radiusControl`（0–16）、`radiusFlyout`（0–20）、`focusRing`（1–4）、`scrollbarWidth`（2–12）；省略字段保持默认。 |
| `wallpaper` | 否 | 包内的相对路径（`.png` / `.jpg` / `.jpeg` / `.webp`），或 `{ "light": …, "dark": … }` 按外观分开。主题生效期间替换窗口背景图，切回其他主题后恢复用户自己的设置。 |
| `material` | 否 | 窗口材质预设：`effect`（`none` / `acrylic-material` / `mica` / `mica-alt` / `liquid-glass`）、`panelTransparency`（0–90）、`wallpaperBlur`（0–40）、`frameTransparency`（0–100；壁纸铺底时，主题写了大于 10 的值会让标题栏和工具栏这几行的遮罩变薄、向下渐变到正文，壁纸从窗口顶部透出来；用户为其他材质调的值不影响壁纸铺底），只写要改的几项。 |
| `appearance` | 否 | 主题的外观默认值，即 **主题弹窗 › 微调** 的起点：`contrast`（`soft` / `standard` / `high`）、`selection`（`bar` 色条 / `fill` 填充 / `outline` 描边）、`tabs`（`card` 卡片 / `line` 下划线 / `pill` 胶囊）、`icons`（`twoTone` 双色或单色，`stroke` 命令图标线宽 1.25–2.25，按 0.25 取整）。只写要改的几项；用户在微调里改过的项优先，重新选这个主题时回到主题的默认值。 |
| `layout` | 否 | 同一个包里 `contributes.layouts` 某一项的 id。用户选中主题时，Pulse 会说明这套布局会改变几项设置，确认后才应用。 |
| `iconTheme` | 否 | 同一个包里 `contributes.iconThemes` 某一项的 id。选中主题时文件和文件夹图标随之换成这一套；换到别的主题时恢复，除非用户之后在 **主题弹窗 › 组合 › 文件图标** 里另选了图标。主题图标覆盖到的文件夹不再显示内容预览缩略图。 |

`accent`、`light`、`dark`、`metrics`、`wallpaper`、`material`、`appearance` 至少要有一项。每个包最多 8 个主题。用户在 **设置 › 外观 › 主题包** 里选择。

选择 `material.effect: "liquid-glass"` 后，可以用 `material.glass` 描述玻璃效果。所有字段都可选；只有空的 `glass: {}` 不构成主题。参见 [Mist 的完整配方](../examples/themes/mist/manifest.json)。

| 字段 | 可用值 |
|---|---|
| `style` | `clear`、`balanced`、`frosted` 或 `prism` |
| `opacity`、`frost` | 整数 0–100 |
| `thickness`、`dispersion`、`glare` | 整数，分别为 6–64、0–50、0–120 |
| `ior`、`angle` | 折射率 1.05–2.40；角度为整数 −180–180 |
| `tint` | `#RRGGBB` 或 `#RRGGBBAA`；也可以分别为 `light` 和 `dark` 指定颜色（至少指定一项） |

### 颜色令牌

令牌名以 [`src/ui/theme_tokens.h`](../src/ui/theme_tokens.h) 为唯一来源（共 38 项）。schema、TypeScript 类型和 Python 校验器里的令牌名单由测试保证与它一致。以后只会在末尾新增令牌，已有名字不会改。

| 令牌 | 用在哪里 |
|---|---|
| `background` | 窗口最底层 |
| `surfaceTitle` / `surfaceSheet` / `surfaceCard` / `surfaceFlyout` / `surfacePaneInactive` | 标题栏；工具栏、侧边栏和状态栏共用的底板；窗格、详情和对话框卡片；菜单和浮层；非激活分栏底色 |
| `text` / `textSecondary` / `textDisabled` | 正文、次要文字、不可用文字 |
| `fillHover` / `fillPressed` | 指针悬停、按下 |
| `fillSelected` / `fillSelectedInactive` | 侧边栏、标签和分段控件的选中；没有焦点的分栏里的选中 |
| `listSelectedStart` / `listSelectedEnd` / `listSelectedOutline` | 文件列表选中的渐变（左深右浅）和描边 |
| `fillInput` / `fillInputHover` / `fillInputFocus` / `fillInputDisabled` / `strokeInputBottom` | 输入框、地址栏、搜索框及禁用底色 |
| `strokeCard` / `strokeDivider` | 卡片和控件边框、分隔线 |
| `headerBackground` / `tabBackground` / `tabActiveBackground` / `statusBackground` / `addressBackground` | 列标题、标签页、当前标签页、状态栏、地址栏 |
| `scrollbarThumb` | 滚动条 |
| `accentHover` / `accentPressed` / `accentText` | 强调色悬停/按下态与强调按钮文字（未显式指定时从强调色自动派生） |
| `danger` / `success` / `warning` / `info` | 危险、成功、警告、提示语义状态色 |
| `iconFolder` / `iconFile` | 没有系统图标时的文件夹和文件图形 |

窗口材质（Mica、亚克力）会与底板颜色混合，所以屏幕上的颜色会比写的值略透。高对比度模式下 Pulse 不使用主题包。

## contributes.iconThemes

图标主题替换文件和文件夹图标，用户在 **设置 › 外观 › 图标主题** 里选择（与配色主题互相独立）。每个包最多 8 个（与主题个数上限相同，合集里每个主题可以各带一套）。

```json
"iconThemes": [{
  "id": "line",
  "name": { "zh": "线性图标", "en": "Line icons" },
  "base": "fallback",
  "defaultFolder": "icons/folder.svg",
  "defaultFile": "icons/file.svg",
  "fileExtensions": { ".md": "icons/markdown.svg", ".zip": "icon:archive" },
  "folderNames": { "src": "icons/folder-code.svg" }
}]
```

| 字段 | 说明 |
|---|---|
| `base` | `fallback`（默认）：自带图标的文件（`.exe`、`.ico`、`.lnk`、`.cur`、`.ani`、`.scr`、`.url`）没被明确写到时仍显示它们自己的图标；`replace`：这些文件也用 `defaultFile`。 |
| `defaultFile` / `defaultFolder` / `defaultFolderOpen` | 兜底图标。匹配顺序：文件按 `fileNames` → `fileExtensions`（最长后缀优先，如 `.tar.gz`）→ `defaultFile`；文件夹按 `folderNames` → `defaultFolderOpen`（展开时）→ `defaultFolder`。都没写到的继续用系统图标。 |
| `fileExtensions` | 小写扩展名（以 `.` 开头）到图标，最多 256 项。 |
| `fileNames` / `folderNames` | 完整文件名、文件夹名到图标，各最多 128 项。 |

图标写成包内相对路径的 `.svg`，或 `icon:<id>` 引用 `contributes.icons` 里声明的图标或内置图标。至少要写一项映射或兜底。

## contributes.layouts

布局就是 **设置 › 界面布局 › 导出方案** 导出的界面方案，内联在 `profile` 里：

```json
"layouts": [{
  "id": "compact",
  "name": { "zh": "紧凑", "en": "Compact" },
  "profile": { "pulseUiProfile": 1, "base": "standard", "ui_commands": 1, "row_height": 28, "ui_spacing": 2 }
}]
```

- `profile.pulseUiProfile` 必须为 1，`base` 是起点（`zen` 专注、`standard` 标准、`pro` 工作台）。其余键与导出方案的键相同，可以只写要改的几项。宿主会校正每个值的范围，并忽略不认识的键。
- 全部键、取值范围和说明见 `schemas/extensions/layout-profile.schema.json`（TypeScript 里是 `LayoutProfile`，编辑器可以补全）。常用的有：
  - `panes`：`single` 单栏、`two-vertical` 左右双栏、`two-horizontal` 上下双栏；不写就保持当前分栏。
  - `column_view`：窗口里的文件夹按分栏视图显示（`true`）或不按分栏（`false`）；从这些标签页打开的新标签页跟着它们。不写就保持当前视图。Pulse 1.0.63 起支持。
  - `sidebar_lite_shown` 保存精简侧边栏中显式显示的分区位掩码。请与 `sidebar_hidden` 一起使用 Pulse 导出的数值。缺少 `sidebar_hidden` 时宿主忽略这一项。
  - `default_group`：文件夹打开时的分组，`none` / `name` / `date` / `type` / `size`，与 **分组 › 应用到所有文件夹** 相同；`date` 时文件夹单独成组排在前面，文件按修改时间分组。Pulse 1.0.63 起支持，旧版本保持原来的分组。
  - `ui_address_title`：地址栏并入标题栏（`ui_address_in_title`，且不显示标签页）时，当前文件夹显示为大标题，路径以小字排在下面；路径各段照常可以点击、拖放，点标题进入路径编辑。Pulse 1.0.63 起支持，旧版本忽略这一项。
  - `ui_panel_cards`：壁纸铺底（`material.effect` 为 `none` 且有壁纸）时，侧边栏、地址栏、文件列表和详情各成一张卡片，卡片之间透出壁纸；`ui_sidebar_full` 同时打开时侧边栏卡片从窗口顶端开始。Pulse 1.0.63 起支持，旧版本忽略这一项。
  - `default_view`：文件夹打开时的视图，`details` 详细信息、`icons` 中图标、`large-icons` 大图标（`large-icons` 从 Pulse 1.0.63 起支持，旧版本保持当前视图）。
  - `ui_font_scale`：界面字号百分比，`90` / `100` / `112` / `125`，与 **设置 › 界面字号** 相同。Pulse 1.0.63 起支持。
  - `favorites_bar` / `favorites_bar_icon_only`：命令栏下方的收藏栏，以及是否只显示图标。
  - `ui_extension_dock`：扩展面板（`pulse.ui.mount` 的 SIDEBAR）放在窗格右侧（0）或下方（1）。
  - `ui_status_items`：内置状态栏项目 `ai`、`count`、`git`、`sel`、`undo`，前面加 `-` 表示隐藏。扩展的项目（`pulse.statusbar` 添加的，或 `contributes.statusItems` 声明的）排在它们后面：`ext:<项目 id>`（最多 8 个）按列出的顺序排在前面，`-ext:<项目 id>` 隐藏它，没列出的照常显示在最后。例如 `count,sel,git,ext:git.ahead,ext:words,undo,-ai`。
- `optionalExtensions`（可选，最多 8 个包 id）：布局为这些扩展的按钮、状态项和面板留了位置。应用对话框会列出每个扩展已启用还是未启用；Pulse 不会因此安装或启用它们，扩展启用后由它自己添加内容。
- `profile` 序列化后不超过 16384 字节，每个包最多 8 个布局。
- 也可以单独发布布局包（`showcase.category` 设为 `layout`）。**设置 › 界面布局 › 导入** 能直接读取这种包的 manifest。
- **编辑布局 › 导出为主题包** 会把当前窗口布局导出成这样一个包。

## 规则

- 声明了 `layouts` 或 `themes` 的包既可以作为纯声明式包分发，也可以与 `native` 共存于同一个原生扩展包中（原生 DLL 的签名/开发者模式安装确认与布局应用确认弹窗保持原有安全边界不变）。
- 主题只改颜色、强调色和可选几何指标，布局只改界面布局的设置。纯声明式包不运行代码、不读写文件，也不改变其他包的内容。
- 主题包被停用或卸载后，Pulse 回到自己的配色；用户保存的选择会保留，重新启用后自动恢复。
