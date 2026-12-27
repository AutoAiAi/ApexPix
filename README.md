# 3A 全能看图王（ApexPix）

**所有图片，一个窗口。**

JPG、RAW、HEIC、PSD 直接打开，CorelDRAW CDR、Illustrator AI、PDF 也能完整渲染。双栏缩略图、顺手翻页，所有文件都在本机处理。

**官网：** https://autoaiai.com/apexpix/  
**下载最新版：** https://github.com/AutoAiAi/ApexPix/releases

![3A 全能看图王界面](docs/preview.png)

## 三步开始

1. **指向文件夹**：拖入文件或选择文件夹，缩略图墙立即铺开，不用等待导入。
2. **查看**：双击进入全屏，滚轮缩放；PSD、RAW 无需先转成 JPG。
3. **翻页浏览**：方向键切换，空格看下一张，也可以开启幻灯片播放整个文件夹。

## 一个窗口，打开各种图片

- **常见格式**：JPG、PNG、GIF、WebP、BMP、TIFF、ICO、SVG 双击即可查看。
- **相机 RAW**：CR2、NEF、ARW、DNG、ORF、RAF、RW2 等直接读取，无需预处理。
- **HEIC · AVIF**：手机拍摄的新格式直接打开，不用转成 JPG。
- **PSD 预览**：设计稿打开即看，不用等 Photoshop，也不用先导出。
- **大图依旧流畅**：1 亿像素全景图、超长截图完整铺开，不卡顿。
- **动图会动**：GIF、动画 WebP 逐帧播放。

## CDR · AI · PDF：设计稿和文档直接看

CorelDRAW CDR、Illustrator AI、PDF、EPS 全部在本机渲染，不用安装 CorelDRAW 或 Acrobat。

### CorelDRAW（CDR）完整矢量预览

内置 CorelDRAW 官方开源解码器 libcdr，支持老式 RIFF（CDR2–CDR13）与新版 ZIP（X4+）容器，路径、矩形、椭圆、多边形、渐变、虚线描边、中文竖排文字和嵌入位图都能绘制。

- **多页稿件**：侧栏显示页面缩略图，`PgUp` / `PgDn` 翻页。
- **中文字号修正**：中文文本使用 CorelDRAW 的 Asian 字号，标题不再被放大 5 倍。
- **智能取景**：对象坐标超出页面时按内容范围取景，避免出现白纸。
- **快速缩略图**：直接读取文件内嵌的 `previews/thumbnail.png`，约 60ms 出缩略图。

> 说明：CDR 的封套、透视、立体化等效果对象只显示基础轮廓；加密 CDR 退回内嵌缩略图。

![CDR 预览](docs/fmt_cdr.png)

### Illustrator（AI）整页矢量渲染

- **新版 AI**：默认兼容 PDF，直接走内置 PDF 渲染器，路径、文字、渐变、透明度和嵌入图像清晰显示。
- **老版 AI 3.0 / 3.2 与 CorelDRAW 6 导出稿**：内置 PostScript 解释器处理旧式 procset 和短算子，畸形文件也能容错绘制。
- **与 PDF 相同的体验**：侧栏缩略图、滚轮/键盘缩放平移、另存为和裁剪都可用。

> 说明：AI 只渲染页面内容，画板外对象、图层和可编辑文本不会显示。

### PDF 完整页面渲染

不依赖 pdfium，自行解析对象、内容流和字体，逐操作符重绘整页：矢量路径、真实文本、渐变、平铺图案、软蒙版、16 种混合模式以及 CMYK→sRGB。

- **页面与书签**：侧栏显示页面缩略图和层级书签，点击书签跳页，`PgUp` / `PgDn` 翻页。
- **印刷级色彩**：CMYK / Lab / 专色按声明的色彩空间转换；内嵌四通道 JPEG 经 ICC 转 sRGB，避免偏色。
- **中文排版**：Type0（Identity-H + ToUnicode）和内嵌字宽逐字推进，标题和正文对齐。
- **不会白屏**：加密文件或交叉引用损坏时自动退回内嵌位图预览。

> 说明：PDF 为只读预览，不修改文档内容；扫描件显示其内嵌图像。

![PDF 预览](docs/fmt_pdf.png)

### 同一套内置解码链还支持

**EPS / PS**（PostScript 子集解释器）、**SVG**（矢量图标与图形）、**PSD / PSB**（合成图预览）、**DXF**（CAD 线稿）、**EMF / WMF**（系统矢量）、**EXR**（HDR 扫描线）。

![EPS 预览](docs/fmt_eps.png)

## 隐私：图片留在本机

- **本地解码**：格式解析、缩放、转码全部在本机完成，不经过服务器。
- **只读取你选择的文件夹**：不扫描全盘，不建立云端图库。
- **无广告干扰**：没有推荐位和会员弹窗，打开就是图片。
- **不上传图片**：所有浏览和处理都在本地进行。

## 日常工具

- **EXIF 信息**：按 `I` 查看相机、镜头、光圈、快门、ISO、焦距、拍摄时间、GPS 等元数据。
- **裁剪与另存**：按 `C` 进入裁剪模式，支持 PNG / JPEG / BMP 另存。
- **文件整理**：`F2` 就地重命名，`Delete` 删除到回收站，右键可定位到资源管理器或设为桌面壁纸。
- **全屏工具条**：`F` / `F11` 进入全屏，鼠标移到底部呼出悬浮工具条。
- **幻灯片**：顺序/随机、循环、倒序、间隔和淡入淡出过渡。
- **打印预览**：纸张、方向、页边距、多页合一、颜色模式等设置，并调用系统打印。
- **文件关联与缩略图**：常见格式一键关联，资源管理器显示缩略图和格式角标。
- **自动更新**：从 GitHub Releases 获取新版本，支持多线程分块下载与断点续传。

## 支持格式一览

| 类别 | 格式 |
| --- | --- |
| 常见图片 | JPG / JPEG / PNG / GIF / WebP / BMP / TIFF / ICO / AVIF / HEIC / HEIF / JPEG XR / QOI |
| 动图 | GIF 动画、动画 WebP |
| 相机 RAW | CR2 / NEF / ARW / DNG / ORF / RAF / RW2 / SRW / NRW / PEF / CR3 / X3F 等 30+ 种 |
| 设计与矢量 | CDR / AI / PDF / EPS / PS / SVG / EMF / WMF |
| 工程与图像 | PSD / PSB / EXR / DXF |

## 下载与安装

1. 打开 [Releases](https://github.com/AutoAiAi/ApexPix/releases) 下载最新的 `ApexPix-x.x.x-win-x64.exe`。
2. 双击安装，按提示完成即可使用。
3. 安装时可选择是否关联图片文件。

系统要求：Windows 10 / 11（64 位）。安装包约 4.4 MB，单文件绿色运行，无需账号。

## 开源协议

本项目主程序自有代码采用 **GNU Affero General Public License v3.0（AGPLv3）** 开源，许可证全文见 [LICENSE](LICENSE)。

- 你可以自由使用、修改和分发本软件；分发修改版本，或通过网络向用户提供服务时，须按 AGPLv3 同样开源对应的完整源代码。
- **闭源组件（不在 AGPLv3 开源范围）**：DWG 解码内核（dwg-kernel）及其编译产物 DWG 打开插件（`ApexPixDwg.dll`）为独立闭源组件，源码不公开，仅以预编译二进制插件形式在 Releases 单独提供；主程序仅在运行时动态加载该插件并调用其公开 C 接口。详见 [NOTICE.md](NOTICE.md)。
- 本软件按“现状”提供，不附带任何明示或暗示的担保。
- `third_party/` 中的第三方组件仍遵循各自的许可协议。

## 官网

了解更多信息与最新动态：  
**https://autoaiai.com/apexpix/**