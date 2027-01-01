# YACut Brand & Visual Identity (VI)

YACut 采用 **“单图形统一全生态”** 策略：所有产物（SDK / CLI / Agent Plugin / Review Deck）共享同一枚 **暗夜霓虹透玻璃 · 齿孔胶片 75° 斜切错位** 图标，通过横版副标签区分场景。

## 色彩规范（Obsidian Neon Glass · 暗夜玻璃霓虹系）

| 角色 | Token | 色值 | 用途 |
| :--- | :--- | :--- | :--- |
| 暗夜黑曜石底色 | `--yacut-bg-obsidian` | `#141B29` → `#070910` | 主图标圆角方标与金属描边底色 |
| 左段青蓝玻璃光边 | `--yacut-cyan-start` / `--yacut-cyan-end` | `#93C5FD` → `#38BDF8` | 左侧磨砂青蓝玻璃胶片与冷色辉光 |
| 右段橘红品红光边 | `--yacut-neon-start` / `--yacut-neon-end` | `#FF5436` → `#EC4899` | 右侧上移错位玻璃胶片与暖色霓虹切面 |
| 墨黑前景色 | `--yacut-fg-light` | `#181A1F` | 亮底 Wordmark 与纯单色镂空版 |
| 纯白前景色 | `--yacut-fg-dark` | `#F0F6FC` | 暗底 Wordmark 文字 |

## 资产清单

| 文件 | 用途 |
| :--- | :--- |
| [`yacut-icon.svg`](./yacut-icon.svg) | 主品牌圆角方标（`512×512`，G3 135° 渐变底 + 白色左右贯通胶片） |
| [`yacut-icon-square.svg`](./yacut-icon-square.svg) | 无圆角出血母版（`1024×1024`，用于生成 iOS `AppIcon` 等系统自裁切图标） |
| [`yacut-icon-dark.svg`](./yacut-icon-dark.svg) | 暗黑工具反色标（`#14161B` 底 + G3 渐变胶片，适合 CLI / 暗色工具栏） |
| [`yacut-icon-mono.svg`](./yacut-icon-mono.svg) | 纯单色镂空标（`#181A1F`，单色印刷 / 水印 / 极简场景） |
| [`yacut-wordmark-light.svg`](./yacut-wordmark-light.svg) | 亮色模式横版锁排（`YACut · SDK & CLI`） |
| [`yacut-wordmark-dark.svg`](./yacut-wordmark-dark.svg) | 暗色模式横版锁排（`YACut · SDK & CLI`） |
| [`social-preview.png`](./social-preview.png) | GitHub Repository Social Preview（`1280×640`，于 GitHub Settings → Social preview 上传） |

## 产物锁排规范

- 统一使用同一主图标，**不在主图形上叠加齿轮、拼图、终端 `>_` 或星芒等小角标**。
- 横版 Logo 通过右侧等宽副标签区分：`SDK & CLI` / `SDK` / `CLI` / `Plugin` / `Review Deck`。
- 移动端与桌面端已实装路径：
  - iOS：`apps/ios_preview/Assets.xcassets/AppIcon.appiconset/`
  - Android：`proj/Android/app/src/main/res/drawable/ic_launcher_{background,foreground}.xml` 与 `mipmap-anydpi-v26/ic_launcher*.xml`
