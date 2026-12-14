# 全能看图王（Universal Image Viewer）

用 **C++17 + Win32 API + GDI+ / WIC** 从零手写的图片查看器，无任何第三方框架依赖，编译产物是单个 exe，双击即用。

当前进度：**第四阶段 —— 矢量与工程格式已接入解码链路**：SVG / PSD / PSB / EXR / DXF 自研解码，**PDF 自研页面渲染（矢量 + 文本 + 图像 + 渐变）**，**EPS / 老式 AI 自研 PostScript 解释**，**CDR 内置 libcdr 完整矢量预览**。

---

## 界面一览

![有图状态](docs/preview.png)

- 顶部工具栏：打开图片 / 打开文件夹 / 上一张 / 下一张 / 播放暂停 / 缩放 / 适应 / 旋转 / 裁剪 / 另存为 / 信息 / 侧边栏 / **设置** / 全屏
- 打开方式分开：**「打开图片」只加载选中的那一个文件**，不去枚举它所在的整个文件夹；要看整个文件夹才点「打开文件夹」
- 左侧栏按内容自动出现：单张图片时隐藏，不占画面；**多页文档（PDF / CDR）显示页码预览栏**，每页一张缩略图、下面标页码，点一下跳页，当前页高亮描边；PDF 带大纲时多出「页面 / 书签」页签，书签按层级缩进、点标题跳页；右上角 `×` 可随时关掉侧栏；打开文件夹时仍是缩略图文件列表（名称 + 体积 + 排序）
- 中央画布：透明棋盘格 + 投影，滚轮缩放、拖拽平移、裁剪框选
- 设置面板：工具栏齿轮图标打开，样式参照 2345 看图王——左侧「常规设置 / 习惯设置 / 文件关联 / 幻灯片」四页，右侧开关、单选、下拉、步进与关联表格，底部「恢复本页默认 / 恢复全部默认 / 应用 / 取消 / 确定」。改动即时生效，「确定 / 应用」才写盘；「取消」回到打开面板前的状态
- 底部状态栏：文件名、尺寸、体积、格式、动图帧号、第几张 / 总数、缩放比例

### 设置面板

左上角齿轮按钮打开，模态浮在窗口上，点面板外或右上角 `×` 关闭，`Esc` 也算取消；「确定 / 应用」才把改动落地并写盘。

- **常规设置**：默认皮肤下显示缩略图栏；启用多帧图片查看工具（GIF / 动图 WebP）；鼠标指针移到画面左右两侧点击翻页；RAW 文件按原图解码（会慢）；按 EXIF 拍摄方向智能旋转（只影响显示，不改原图）；全屏背景「透明（桌面壁纸）/ 不透明（纯黑）」；图片量化尺寸「缩小到最佳尺寸（长边 4096，RAW 未开原图时 2400）/ 对原图编辑」；文件夹穿透「记住选择 / 自动下一个文件夹 / 本文件夹循环」
- **习惯设置**：窗口总在最前；允许打开多个看图窗口（关闭后单实例，再次打开文件会转给已开窗口）；旋转「改原图（转像素，另存时写出）/ 仅视图」；PSD 打开模式「默认高速 / 强制高速 / 强制兼容（用内嵌合成预览）」；另存自动重命名（带时间戳）；双击「全屏切换 / 返回图片列表」；鼠标滚轮总开关 + 翻页 / 缩放 / 上下移动；截图快捷键 `Ctrl+Alt+字母`（字母可下拉选 A~D，触发后整屏截图进剪贴板）
- **文件关联**：格式关联表（9 种格式的勾选 + 当前默认应用），勾选「开启格式关联保护功能」后可「应用到已勾选的格式」——只写 `HKCU\Software\Classes`（当前用户），不动 HKLM；还有「提示关联格式 / 不再弹提示」；缩略图预览按格式开关（AI / PSD / PSB / PDF / TBI / TIF / RAW / WEBP）与缩略图格式角标
- **幻灯片**：顺序 / 随机、循环、倒序、间隔 1~120 秒（± 步进）、过渡效果（无 / 淡入淡出）、播放背景（纯黑 / 深灰 / 白色）与预览框；面板里可直接「开始播放」，看图时 `F5` 开始/停止，`Esc` 退出

设置存在 `%APPDATA%\全能看图王\settings.ini`，删掉即回到默认。无界面自检：`全能看图王.exe --settings-dump` 导出当前设置，`--settings-layout` 导出四页控件矩形。

---

## 前三阶段：动图、EXIF、文件操作、裁剪与全屏工具条

### 1. 动图播放（GIF / 动画 WebP）

![GIF 动图](docs/gif_anim.png)

- 打开即自动播放，工具栏出现「暂停」按钮，状态栏显示 `动图 7/12`
- 逐帧按各自延时切换（GIF 读 `/grctlext/Delay`，0/10ms 按浏览器规则当 100ms）
- 空格键或按钮暂停/继续，切图时自动停止并释放解码器
- 动画 WebP 走系统 WIC WebP 解码器，同样支持逐帧播放

![WebP 动图](docs/webp_anim.png)

### 2. EXIF 信息面板

![EXIF 面板](docs/exif_panel.png)

- 按 `I` 或点工具栏信息按钮，右侧浮出信息卡
- 基础信息：尺寸 / 格式 / 体积 / 帧数 / 旋转角
- 拍摄信息：相机、镜头、光圈、快门、ISO、焦距（含 35mm 等效）、曝光补偿、拍摄时间、作者、版权、软件、GPS 经纬度
- 无元数据时明确提示「该文件不含拍摄元数据（EXIF）」
- WIC 把 EXIF 有理数打包成 64 位整数（低 32 位分子 / 高 32 位分母），已按此解包，因此 `f/7.1`、`1/160 秒` 显示正确

### 3. 列表排序与文件操作

- 侧栏右上角排序按钮：按名称 / 大小 / 修改时间，升序或降序，排序后保持当前选中项
- 行上右键菜单：打开、在资源管理器中显示、复制完整路径、重命名、删除到回收站、设为桌面壁纸
- `F2` 就地重命名（回车确认、Esc 取消，深色输入框）
- `Delete` 删除到回收站（带确认，可撤销）

### 4. 裁剪与另存为

![裁剪模式](docs/crop_mode.png)

- 按 `C` 或点裁剪按钮进入裁剪模式：拖动框选，选区外压暗、三分构图线、四角手柄、实时显示裁剪像素尺寸
- `Enter` 或双击确认 → 弹出另存为对话框（PNG / JPEG / BMP），默认文件名带 `_裁剪`
- `Esc` 退出裁剪模式
- `Ctrl+S` 整图另存为（带上当前旋转角度）
- 裁剪按「显示态」换算到原图像素，旋转 90°/180°/270° 后裁剪结果方向正确

### 5. 全屏底部浮动工具条

- 全屏后工具栏隐藏，鼠标移到画面下方（图片底边以下或屏幕底部）时，底部浮出圆角深色工具条，移开自动隐藏
- 左起：信息；分隔；适应窗口、1:1、缩小、放大、上一张、下一张、逆时针旋转、顺时针旋转、删除、裁剪；分隔；资源管理器定位、退出全屏
- 按钮悬停有圆形高亮，无图或上一张/下一张不可用时自动置灰
- 双击工具条区域不会误触「退出全屏」

---

## 第四阶段：矢量与工程格式

外网取不到 pdfium / tinyexr / libjxl（GitHub 与 jsdelivr 均不通），所以 SVG / PSD / PDF / EPS / EXR / DXF 都由自己写的解析器完成。CDR 的对象模型闭源且依赖压缩流，自己重写不现实，于是直接内置了 CorelDRAW 官方的开源解码器 **libcdr**（MPL 2.0）与它依赖的 **librevenge**，静态编译进 exe——依旧是单文件、零第三方运行时。

### 1. SVG —— 自研子集渲染器

![SVG 渲染](docs/fmt_svg.png)

手写 XML 解析 + 图形构建 + GDI+ 光栅化，覆盖日常图标的绝大多数写法：

- 图形：`path`（M/L/H/V/C/S/Q/T/A/Z，含相对指令、隐式 lineto、弧转贝塞尔）、`rect`（含 rx/ry 圆角）、`circle`、`ellipse`、`line`、`polyline`、`polygon`、`use`、`text` / `tspan`
- 样式：`fill` / `stroke` / 宽度 / 透明度、`fill-rule`、`opacity`、`font-family/size`、`text-anchor`、`display:none`，支持 `style="k:v"` 覆盖与沿树继承
- 颜色：`#rgb`、`#rrggbb`、`rgb()`、`rgba()`、45 个命名色、`none`
- 长度：px / pt / pc / mm / cm / in / em / ex / %
- 变换：`translate` / `scale` / `rotate(a cx cy)` / `matrix` / `skewX` / `skewY`，按书写顺序复合
- 渐变：`linearGradient` / `radialGradient` 多 stop（含 `stop-opacity`），`userSpaceOnUse` 与 `objectBoundingBox` 两种坐标
- 裁剪：`clip-path="url(#id)"`，矩形 / 圆 / 椭圆 / path 都能裁，作用在组或单个图元上
- `viewBox` + `preserveAspectRatio`（默认 xMidYMid meet，`none` 时按轴拉伸），按 width/height 输出，矢量放大不糊

### 2. PSD / PSB —— 合成图解码

![PSD 合成图](docs/fmt_psd.png)

读文件末尾的合并图像数据（不展开图层），自己解析头部与全部跳段：

- 压缩：raw、RLE（PackBits，PSB 走 32 位行计数）、ZIP、带预测的 ZIP
- 色彩模式：RGB / 灰度 / 索引色（取调色板）/ CMYK / Lab
- 位深：8 / 16 / 32 位浮点，PSB 的 64 位段长度
- alpha 通道按预乘 BGRA 输出，与其余解码器一致

### 3. PDF —— 自研页面渲染器（完整预览）

![PDF 预览](docs/fmt_pdf.png)

不依赖 pdfium，自己解对象结构、解内容流、按操作符重绘整页：

- 文件结构：顺序扫描 `num gen obj`，`/Length` 校验失败则搜 `endstream`；解 `/ObjStm` 对象流；交叉引用损坏也能读
- 滤镜链：FlateDecode（zlib 流式）/ ASCII85 / ASCIIHex / RunLength / LZW，外加 PNG 预测器（1-4）与 TIFF 预测器（2）
- 图形：`m/l/c/v/y/h/re` 构路径，`f/F/f*/S/s/B/B*/b/b*` 填充与描边，奇偶/非零两种填充规则，线宽、端点、虚线、`W/W* n` 裁剪（区域求交，设备空间保存）
- 颜色：`g/G/rg/RG/k/K/cs/sc/scn/CS/SC/SCN`，按声明的颜色空间换算 —— DeviceGray / DeviceRGB / DeviceCMYK / ICCBased（按 `/N` 通道数）/ Indexed（查调色板）/ Separation 与 DeviceN（按 tint transform 求值，专色不再偏色）/ Lab
- 渐变：`sh` 与 PatternType 2 着色图案，ShadingType 2（轴）与 3（径），Function Type 0/2/3（采样 / 指数 / 分段拼接），图案矩阵按「图案空间 → 页面默认空间」换算
- 图案填充：PatternType 1 平铺图案，按 `/BBox` + `/XStep` / `/YStep` 网格铺贴 `/XObject` 表单，逐瓦片裁剪，图案矩阵同样按页面默认空间换算
- 文本：Type0（Identity-H + ToUnicode + `/W` 字宽）、简单字体（`/Encoding /Differences` 字形名反查）、Type3 按字宽占位；字号由文本矩阵承担，逐字推进不错位
- 图像：DCTDecode 走 WIC，其余原始采样支持 1/2/4/8/16 位、Gray/RGB/CMYK/Indexed、`/Decode` 反相
- 透明度：`/ExtGState` 的 `/ca`、`/CA` 常量透明度（填充 / 描边 / 文本 / 图像 / 渐变都生效）；混色走设备空间（非线性），与 PDF 规范一致
- 软蒙版：图像 `/SMask`、表单 `/SMask`（投影、羽化）——灰度图像蒙版直接按亮度当 alpha，表单先渲染到离屏层再逐像素乘 alpha 贴回；带透明度的文本改走「字形转路径 + 单次填充」，避免 GDI+ 半透明文本被重复合成
- 位图色域：内嵌 JPEG 若是四分量（Adobe CMYK，印刷厂图册基本都是），不交给系统直接转 RGB，而是取 WIC 的原生 Cmyk32 样本、按 Adobe APP14 反相还原，再用内嵌 ICC 描述文件经 lcms2 转 sRGB（没有 ICC 时退回 C/M/Y/K 公式），底色不会发白、亮部不会发黑
- 混合模式：`/BM` 全 16 种——Normal / Multiply / Screen / Overlay / Darken / Lighten / ColorDodge / ColorBurn / HardLight / SoftLight / Difference / Exclusion 以及非可分离的 Hue / Saturation / Color / Luminosity。做法是每个绘制操作先画到离屏层，再按 W3C/PDF 合成公式逐像素混合回页面，只扫层里有内容的包围盒
- 页面：`/Root → /Pages → Kids` 递归收集整棵页树（优先用 trailer 的 `/Root` 定位 Catalog，页树里重复引用同一页只算一次），继承 MediaBox / CropBox / Resources / Rotate / UserUnit，支持 `/Rotate` 90/180/270
- 书签：解析 `/Outlines` 的 `/Title /First /Next /Parent` 层级树，目标页从 `/Dest`（含 `/Names /Dests` 名字树、具名目标）或 `/A /GoTo` 里取，侧栏「书签」页签可直接跳页
- 翻页：多页文档用 `PgUp` / `PgDn`、工具栏左右箭头或在侧栏点页码 / 书签跳页（状态栏显示「第 n / N 页」），`←` / `→` 在文件夹模式下切换文件
- 打不开时（加密、结构异常）自动退回内嵌位图，不会白屏

![AI 预览](docs/fmt_ai.png)

**AI**：Illustrator 默认存成 PDF 兼容格式，直接复用上面的渲染器整页输出。

平铺图案与多页（自测文档，第 1 页含 24×24 圆点与 16×16 斜线两种瓦片）：

![PDF 平铺图案](docs/fmt_pdf_pattern.png)

半透明填充与文本、图像 `/SMask` 亮度蒙版、表单 `/SMask` 羽化投影（自测文档）：

![PDF 透明度](docs/fmt_pdf_alpha.png)

16 种 `/BM` 混合模式逐格对照（背衬 0.25/0.50/0.75，源色 0.75/0.50/0.25）：

![PDF 混合模式](docs/fmt_pdf_blend.png)

### 4. EPS / PS —— PostScript 解释器（Level 1/2 子集）

![EPS 预览](docs/fmt_eps.png)

- 路径：`moveto/lineto/curveto/rmoveto/rlineto/rcurveto/closepath/arc/arcn/rectfill/rectstroke`
- 状态：`gsave/grestore/translate/scale/rotate/concat/initmatrix`、`setlinewidth/setdash`、`clip/eoclip`
- 颜色：`setgray/setrgbcolor/sethsbcolor/setcmykcolor`
- 文本：`findfont/scalefont/setfont/show`，字体名映射到系统字体（Helvetica→Arial、Times→Times New Roman、Courier→Consolas 等），逐行量宽推进
- 语言：`def/load/begin/end/if/ifelse/for/repeat/dup/pop/exch/index` 与常用算术比较
- AI 3.x 老版 procset：裸词（不带斜杠的可执行名）先查用户字典再当算子执行，`bdef/ldef/xdef/m/c/f/g` 这层绑定才生效；配 `stopped/where/transform/itransform/pathbbox/matrix/currentmatrix/setmatrix/copy/roll/get/put/forall/length`，Illustrator 3.0/3.2 与 CorelDRAW 6 导出的 `%!PS-Adobe-2.0 EPSF-1.2` 能画全（ILLUSTAR 人物库 101 份 EPS 实测 101/101 出图）
- 畸形/半成品 AI 容错：Corel 6 导出的稿子常把编码数组用 `TE` 收尾、不给 `]`，且 procset 只留 `%%IncludeResource` 声明不内嵌（Ghostscript 直接 `undefined in Adobe_packedarray`）。词法层遇到未闭合容器内的 `%%` / `%AI` 结构注释按隐式结束处理，并对 AI 短算子 `m/l/L/c/C/v/y/f/F/S/s/B/b/n/k/K/g/w/d/J/j/M/i/u` 做标准算子兜底 —— ILLUSTAR 风景库 42 份无缩略图的 FJ 稿实测 42/42 出图
- 版面：读 `%%BoundingBox` / `%%HiResBoundingBox` 定尺寸；遇到 `FlateDecode`、ASCII85、`%%BeginBinary` 等二进制内容则退回内嵌预览

### 5. EXR —— HDR 扫描线解码

![EXR HDR](docs/fmt_exr.png)

- 压缩：NONE / RLE / ZIPS / ZIP（EXR 特有的「分半重排 + 差分预测」预处理已按规范还原）
- 通道：HALF / FLOAT / UINT，RGB / RGBA / 单通道 Y
- 输出 8 位预览：Reinhard 色调映射 + 2.2 伽马，高光不再一片死白

### 6. DXF —— CAD 简易预览

![DXF 预览](docs/fmt_dxf.png)

按组码解析 `ENTITIES` 段，自动算包围盒并适配画布（深色底 + ACI 索引色）：

- 实体：`LINE`、`CIRCLE`、`ARC`、`LWPOLYLINE`、`POLYLINE`（含 VERTEX 序列与闭合标志）、`ELLIPSE`、`TEXT` / `MTEXT`
- DXF 的 Y 轴朝上，渲染时翻转坐标系，文字再翻一次保证正着读

### 7. CDR —— CorelDRAW 完整矢量预览

![CDR 预览（顶固合格证）](docs/fmt_cdr.png)

内置 **libcdr 0.1.9 + librevenge 0.0.7 + lcms2**（CorelDRAW 官方开源解码器，MPL 2.0），自己编译成静态库链进 exe。libcdr/librevenge 按 XNoda 的方案打过补丁：**去掉 boost 与 ICU 两个重量级依赖**（X6 样式 JSON 改用 jsmn 解析、本地代码页用 `MultiByteToWideChar`），并补上 **CJK(farEast) 字号修正**——CorelDRAW 给每段文字存 Latin 与 Asian 两套字号，上游只读 Latin，会把中文标题画成 5 倍大；现在含中日韩字符的 run 用 Asian 字号（实测「极光系列功能介绍」从 30.5pt 修正为 6pt，与 XNoda 输出逐字节一致）：

- 容器：老式 RIFF（CDR2 ~ CDR13）与新版 ZIP（X4 以后，`mimetype` 为 `application/x-vnd.corel.zcf.draw.document+zip`）都能读
- 图元：`drawPath` 的 M/L/C/Z 路径（CDR 的曲线已烘焙，无需变换矩阵）、矩形、椭圆、多边形、折线、连接线
- 填充：纯色 + 线性/径向渐变（`svg:linearGradient` 的 offset / stop-color / stop-opacity、`draw:angle`），奇偶/非零填充规则
- 描边：线宽、端点 butt/round/square、连接 miter/round/bevel、虚线（`draw:stroke-dash` 的段长与间隔）
- 文本：`fo:font-size`（pt）、`fo:color`、`style:font-name`（缺失字体自动回退到雅黑/黑体）、段落对齐 start/center/end，中文与竖排文字正常
- 位图：文档里的 `office:binary-data` 嵌入位图按目标框缩放绘制
- 取景：CorelDRAW 的对象坐标是「文档绝对坐标」，常常落在 libcdr 给出的页面框之外。渲染时先量出内容包围盒，内容基本在页面内就按页面取景（等同打印区域），内容明显跑到页面外则按内容取景，避免出现一张白纸
- 多页文档按 `pageIndex` 逐页渲染，翻页沿用 `PgUp` / `PgDn`
- 列表缩略图走快速通道：新版 CDR 里 CorelDRAW 自带 `previews/thumbnail.png`，用 zlib 直接解出来（约 60ms），不必为每张图跑一遍完整解析

真实生产文件（顶固的合格证 / 展厅物料 / 标签、2026 物料的展板与不干胶）实测通过，含渐变填充的 CorelDRAW 剪贴画同样完整成图：

![CDR 渐变](docs/fmt_cdr_gradient.png)

矢量图标类稿件（路径 + 纯色块，内容居中于页面）：

![CDR 矢量图标](docs/fmt_cdr_card.png)

---

## 格式支持状态

解码采用**可插拔多后端**，按魔数 + 扩展名依次分发：内置 QOI → EMF/WMF → SVG → PSD/PSB → EXR → DXF → **PDF 页面渲染** → **PS/EPS 解释** → **CDR 矢量渲染（内置 libcdr）** → 内嵌位图预览 → 系统 WIC（光栅 + RAW 兜底）。

### ✅ 已支持

| 类别 | 格式 |
| --- | --- |
| 光栅 | JPG / JPEG / PNG / BMP / GIF / TIFF / ICO / CUR / DDS / WebP / AVIF / HEIC / HEIF / JPEG XR |
| 内置解码器 | **QOI**、**SVG**、**PSD / PSB**、**PDF**、**EXR**、**DXF**（均为自研实现）、**CDR**（内置 libcdr） |
| 矢量 | **EMF / WMF**（GDI+ 栅格化）、**SVG**（自研子集渲染）、**PDF**（自研页面渲染）、**EPS / PS**（自研 PostScript 子集）、**AI**（PDF 兼容版复用 PDF 渲染）、**CDR**（libcdr 解析 + GDI+ 完整矢量） |
| 工程 / 容器 | **PSD / PSB**（合并图）、**AI**（PDF 兼容格式）、**CDR**（RIFF + ZIP 两种容器，完整矢量、多页、嵌入位图） |
| 动图 | **GIF 动画**、**动画 WebP**（逐帧播放） |
| RAW | ARW / CR2 / CR3 / NEF / NRW / ORF / PEF / RAF / RW2 / SRW / X3F / DNG 等 30+ 种 |

> 系统级能力来自 WIC 编解码器枚举：本机已安装 HEIF、WebP、Raw Image 扩展。未安装相应扩展时对应格式自动不可用，其余不受影响。

### ⚠️ 已知限制

1. **CDR** 的图案填充、封套/透视变形、阴影与立体化等「效果」类对象不重绘（libcdr 只吐出基础图元），这类稿件会显示基础轮廓而不是最终特效；加密 CDR 退回内嵌缩略图
2. **JPEG XL** 暂不支持：libjxl 下载不通，WIC 也无 JXL 解码器
3. **PDF** 不含图案蒙版与加密文档（加密文档退回内嵌位图）；`/BM` 在嵌套的带混合模式表单里只作用外层（离屏层不递归）；页面只认 `/Rotate` 与 `/CropBox`；四分量 JPEG 走内嵌 ICC 转 sRGB，ICC 缺失或损坏时退回近似公式，专色仍可能与印刷稿有细微差异
4. **EPS / PS** 遇到二进制或压缩内联数据（`FlateDecode` / ASCII85 / `%%BeginBinary`）不做解释，退回内嵌预览
5. PSD 只读合并图，不含图层叠加与蒙版运算
6. SVG 不含滤镜 / 蒙版 / 图案填充 / 虚线 / 位图 `<image>` 引用

### 🔜 后续

1. JPEG XL（等可用的解码源）
2. 右键菜单扩展：拖放导出、批量转换


---

## 目录结构

```
全能看图王/
├─ src/
│  ├─ main.cpp            程序入口
│  ├─ viewer_app.h        主窗口类、主题色、控件与状态
│  ├─ app_core.cpp        窗口生命周期、布局、消息、文件/缩放/排序/裁剪逻辑
│  ├─ app_paint.cpp       全部自绘：工具栏/侧栏/画布/状态栏/信息面板/裁剪浮层/矢量图标
│  ├─ image_doc.h/.cpp    多后端分发、WIC 解码、EMF/WMF 栅格化
│  ├─ svg_renderer.h/.cpp 自研 SVG 子集渲染器（XML 解析 / 路径 / 渐变 / 裁剪 / 文本）
│  ├─ psd_decoder.h/.cpp  PSD / PSB 合并图解码（raw / RLE / ZIP）
│  ├─ exr_decoder.h/.cpp  OpenEXR 扫描线解码（NONE / RLE / ZIPS / ZIP）
│  ├─ dxf_renderer.h/.cpp DXF 实体解析与矢量预览
│  ├─ pdf_renderer.h/.cpp 自研 PDF 页面渲染器（对象/内容流/字体/渐变/图案/透明度/混合模式/多页）
│  ├─ ps_renderer.h/.cpp  自研 PostScript 子集解释器（EPS / 老式 AI）
│  ├─ cdr_renderer.h/.cpp CDR 矢量渲染（libcdr 解析 → 显示列表 → GDI+ 直绘）
│  ├─ cdr_preview.h/.cpp  CDR 缩略图快速通道（解 ZIP 里的 previews/thumbnail.png）
│  ├─ embedded_preview.h/.cpp 兜底的内嵌位图提取
│  ├─ anim_decoder.h/.cpp 动图多帧解码（GIF / WebP）
│  ├─ exif_reader.h/.cpp  EXIF / GPS 元数据读取
│  ├─ image_ops.h/.cpp    旋转渲染、编码保存、回收站删除、剪贴板、壁纸
│  ├─ qoi_decoder.h/.cpp  QOI 解码器
│  ├─ app.rc / app.manifest / app.ico
├─ third_party/           CDR 解码依赖（源码随仓库，MPL 2.0）
│  ├─ libcdr/             libcdr 0.1.9（inc / src；含 cdr_json.h + jsmn.h，去 boost/ICU + CJK 字号修正）
│  ├─ librevenge/         librevenge 0.0.7（inc / src；base64 手写替换 boost）
│  ├─ lcms2/              Little-CMS 2（include / src，libcdr 与 PDF 的 CMYK/LAB→RGB）
│  ├─ lib/                build_deps.ps1 产出的 liblcms2.a / librevenge.a / libcdr.a
│  └─ build_deps.ps1      一次性编译三个静态库（改库版本时才需要重跑）
├─ samples/               测试样本（QOI / EMF / WMF / GIF / WebP / SVG / PSD / PDF / 多页+图案 / 透明度 / 混合模式 / AI / EPS / EXR / DXF / JPG）
├─ tools/                 样本生成与无界面自测程序（svg/psd/pdf/eps/exr/dxf/cdr/多页/透明度/混合模式）
├─ bin/全能看图王.exe  编译产物
└─ build.ps1              一键编译
```

## 编译

环境：Windows 10/11 + MinGW-w64（本机为 MSYS2 的 `C:\msys64\mingw64`，g++ 16.2）。

```powershell
.\build.ps1          # 只编译，输出到 bin\
.\build.ps1 -Run     # 编译并启动
```

脚本把源码复制到纯 ASCII 临时目录编译（MinGW 对中文路径支持不佳），产物再拷回 `bin\`；已加 `-static -static-libgcc -static-libstdc++`，不依赖任何 DLL。

CDR 依赖的三个静态库已随 `third_party\lib\` 提交，直接 `.\build.ps1` 即可；只有换库版本或换编译器时才需要先跑一次 `.\third_party\build_deps.ps1`（会把 lcms2 / librevenge / libcdr 源码编成 `liblcms2.a` / `librevenge.a` / `libcdr.a`）。工具链自动查找 MSYS2 的 ucrt64 / mingw64 / clang64。

## 操作

| 操作 | 效果 |
| --- | --- |
| 拖入文件/文件夹 | 打开并加载 |
| 滚轮（画布上） | 以光标为中心缩放（2%–3200%） |
| 左键拖拽（画布上） | 平移 |
| 双击画布 | 全屏 / 退出全屏 |
| 空格 | 动图暂停 / 继续 |
| ← / → | 上一张 / 下一张（循环） |
| PgUp / PgDn | PDF / CDR 内翻上 / 下一页（单页或无多页时等同切换文件） |
| 0 / 1 | 适应窗口 / 原始 100% |
| + / - | 放大 / 缩小 |
| R | 顺时针旋转 90° |
| Shift + R | 逆时针旋转 90° |
| C | 进入 / 退出裁剪模式 |
| Enter（裁剪中） | 确认裁剪并另存为 |
| I | EXIF 信息面板 |
| F2 | 重命名选中文件 |
| Delete | 删除到回收站 |
| Ctrl+S | 整图另存为 |
| Ctrl+O | 打开图片 |
| F / F11 / Esc | 全屏切换 / 退出全屏 |
| 全屏下鼠标移到底部 | 浮出底部工具条 |

## 已实现的技术点

- **自绘 UI**：控件、矢量图标、滚动条、信息卡、裁剪浮层全由 GDI+ 绘制，双缓冲防闪烁，随 DPI 等比缩放。
- **多后端解码**：`SniffCodec` 按魔数 + 扩展名分发到 QOI / EMF / WMF / SVG / PSD / PDF / PS / EXR / DXF / 内嵌预览 / WIC。
- **PDF 渲染**：自建对象模型与词法器，滤镜链（Flate/A85/Hex/RLE/LZW + PNG/TIFF 预测器），内容流解释成 GDI+ 绘制，文本按 ToUnicode + 字宽逐字推进，渐变按设备像素求参着色；页树整棵收下支持翻页，平铺图案按瓦片裁剪逐块绘制，软蒙版与 16 种混合模式走「离屏层 + 逐像素合成」。
- **PostScript 解释**：栈式解释器 + 字典，路径/颜色/变换/裁剪/文本映射到同一套绘制接口，`%%BoundingBox` 定版面。
- **SVG 渲染**：手写 XML 词法器 + 路径解析（含弧转贝塞尔）+ 变换矩阵复合 + 渐变/裁剪，坐标系统一映射到设备像素。
- **PSD 解码**：按段长度跳读头部，RLE 用 PackBits 逐行还原，ZIP 用 zlib 解压后按规范还原预测差分，平面通道合成预乘 BGRA。
- **EXR 解码**：扫描线块偏移表 → 解压 → 反预测/反重排 → HALF/FLOAT 转 8 位并做 Reinhard 色调映射。
- **内嵌预览**：按 JPEG 标记结构走段（不会被 EXIF 缩略图误导），PNG 走块长度，挑最大一张交 WIC。
- **动图逐帧**：WIC 按帧解码，`SetTimer` 按帧延时驱动，切帧只重绘画布区域。
- **EXIF 读取**：WIC 元数据查询器 + PROPVARIANT 多类型解析（含 64 位打包有理数、GPS 向量）。
- **裁剪合成**：先渲染「显示态」位图（含旋转），再按选区比例裁剪，任意角度方向都正确。
- **缩略图分帧解码**：每次重绘只解码 2 张可见缩略图，长列表不卡顿。
- **深色标题栏**：DWM 沉浸式深色 API，与自绘内容一致。
