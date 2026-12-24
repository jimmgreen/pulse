# Pulse 介绍网站

这个分支只放网站，由 GitHub Pages 发布到 https://jimmgreen.github.io/pulse/ 。软件源码在 `main` 分支。

- `index.html`：网站本体，单个文件，由 `src/` 构建生成，不要手改。
- `share.jpg`：分享到社交平台时的预览图。
- `src/`：网站源码。

## 重新构建

需要 Python，以及 `pip install pypinyin fonttools brotli pillow`。

1. 解压 npm 包 `@fluentui/svg-icons`，记下其中 `icons` 文件夹的路径。
2. 下载 Noto Sans SC 可变字体，生成 900 字重：`python -m fontTools.varLib.instancer noto.ttf wght=900 -o black.ttf`
3. 设置环境变量 `FLUENT_ICONS`（图标文件夹）和 `HEAD_FONT`（`black.ttf` 的路径），在 `src/` 里运行 `python build.py`。
4. `build.py` 会把结果写到上一级的 `index.html`，提交并推送即可更新网站。

标题字体 Noto Sans SC 使用 SIL OFL 1.1，图标 Fluent UI System Icons 使用 MIT，许可全文在 `licenses/`。
