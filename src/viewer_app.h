#pragma once

#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <commdlg.h>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <memory>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>

#include "anim_decoder.h"
#include "exif_reader.h"
#include "image_doc.h"
#include "pdf_renderer.h"
#include "dxf_renderer.h"

struct CadScene;

#define WM_APP_THUMB (WM_APP + 11)

enum BtnId {
    B_NONE = 0,
    B_OPEN_FILE,
    B_OPEN_DIR,
    B_PREV,
    B_NEXT,
    B_PLAY,
    B_ZOOM_OUT,
    B_ZOOM_RESET,
    B_ZOOM_IN,
    B_FIT,
    B_ROTATE,
    B_ROTATE_CCW,
    B_CROP,
    B_SAVEAS,
    B_INFO,
    B_DELETE,
    B_REVEAL,
    B_SIDEBAR,
    B_SETTINGS,
    B_FULLSCREEN,
    B_TOPMOST,   // 标题栏图钉（置顶）
    B_WALLMOTION, // 标题栏动态桌面（置顶和皮肤中间）
    B_DWGPLUG,   // 标题栏 DWG 插件入口
    B_SKIN,      // 标题栏皮肤（动态桌面右边）
    B_EDIT,      // 标题栏编辑（用 AiPhoto 打开，仅在支持的类型下出现）
    B_MENU,      // 标题栏菜单
    B_SHARE,     // 标题栏分享（复制到剪贴板）
    B_MIN,
    B_MAX,
    B_CLOSE,
    B_MORE,      // 底部「更多」
    B_PRINT,
    B_FAV
};

enum IconId {
    IC_NONE = 0,
    IC_IMAGE,
    IC_FOLDER,
    IC_CHEV_LEFT,
    IC_CHEV_RIGHT,
    IC_MINUS,
    IC_PLUS,
    IC_FIT,
    IC_ROTATE,
    IC_PANEL,
    IC_EXPAND,
    IC_PLAY,
    IC_PAUSE,
    IC_INFO,
    IC_CROP,
    IC_SAVE,
    IC_SORT,
    IC_MORE,
    IC_CHECK,
    IC_ZOOM_IN,
    IC_ZOOM_OUT,
    IC_PREV_CIRCLE,
    IC_NEXT_CIRCLE,
    IC_ROT_LEFT,
    IC_TRASH,
    IC_COLLAPSE,
    IC_GEAR,
    IC_PIN,
    IC_HAMBURGER,
    IC_SHARE,
    IC_CLOSE,
    IC_MAXIMIZE,
    IC_RESTORE,
    IC_HEART,
    IC_HEART_ON,
    IC_PRINT,
    IC_SKIN,   // 皮肤：半明半暗的圆
    IC_EDIT,   // 编辑：铅笔
    IC_WALLMOTION  // 动态桌面：显示器 + 播放/动态波纹
};

// 设置窗口里的控件（同一套矩形给绘制和命中测试共用）
enum SetId {
    SETID_NONE = 0,
    SETID_TAB0 = 100,
    SETID_TAB1,
    SETID_TAB2,
    SETID_TAB3,
    SETID_TAB4,
    SETID_CLOSE = 200,
    SETID_RESET_PAGE,
    SETID_RESET_ALL,
    SETID_OK,
    SETID_CANCEL,
    SETID_APPLY,
    SETID_OPT_BASE = 1000  // 具体选项以此偏移
};

// 设置项：常规
enum {
    OPT_SIDEBAR_AUTO = 1,
    OPT_PAGE_CARDS,
    OPT_FS_BG_BLACK,
    OPT_FS_BG_GRAY,
    OPT_WRAP_LOOP,
    OPT_WRAP_STOP,
    OPT_ANIM_AUTO,
    OPT_ZOOM_HQ,
    // 习惯
    OPT_TOPMOST,
    OPT_DBL_FULL,
    OPT_WHEEL_ZOOM,
    OPT_WHEEL_PAGE,
    OPT_WHEEL_MOVE,
    OPT_OPEN_DEFAULTAPPS,
    // 常规（按参考图补齐）
    OPT_MULTIFRAME,
    OPT_POINTER_PAGE,
    OPT_RAW_FULL,
    OPT_SMART_ROTATE,
    OPT_FS_TRANS,
    OPT_FS_OPAQUE,
    OPT_SCALE_FIT,
    OPT_SCALE_FULL,
    OPT_FOLDER_REMEMBER,
    OPT_FOLDER_NEXT,
    OPT_FOLDER_LOOP,
    // 习惯（补齐）
    OPT_MULTI_WINDOW,
    OPT_ROT_ORIGINAL,
    OPT_ROT_VIEW,
    OPT_PSD_DEFAULT,
    OPT_PSD_FAST,
    OPT_PSD_COMPAT,
    OPT_AUTO_RENAME,
    OPT_DBL_MANAGE,
    OPT_WHEEL_ON,
    OPT_SHOT_KEY,
    OPT_SHOT_KEY_CHAR,
    // 文件关联
    OPT_ASSOC_ALL,
    OPT_ASSOC_HINT,
    OPT_ASSOC_PROTECT,
    OPT_ASSOC_REMEMBER,
    OPT_BADGE,
    OPT_ASSOC_APPLY,
    OPT_ASSOC_CLEAR,
    // 幻灯片
    OPT_SLIDE_SEQ,
    OPT_SLIDE_RAND,
    OPT_SLIDE_LOOP,
    OPT_SLIDE_REVERSE,
    OPT_SLIDE_MINUS,
    OPT_SLIDE_PLUS,
    OPT_SLIDE_EFFECT,
    OPT_SLIDE_BG,
    // 文件关联表格行（36 个扩展名）
    OPT_ASSOC_ROW0 = 300,    OPT_THUMB_PREV0 = 400,  // 8 个缩略图预览开关
    OPT_SLIDE_START = 440,
    // 关于页
    OPT_ABOUT_UPDATE = 460,
    OPT_ABOUT_SITE,
    OPT_ABOUT_GROUP,
    OPT_ABOUT_AIPHOTO,
    OPT_ABOUT_DWG,
    // 常规页顶部：界面语言
    OPT_LANG = 470
};

// 设置里「格式关联」表支持的行数，和 app_core.cpp 里的 kAssocExts 保持一致
constexpr int kAssocCount = 37;

struct AppSettings {
    // 常规
    bool sidebarAuto = true;
    bool pageCards = true;
    bool multiframe = true;    // 多帧图片查看工具（动图播放）
    bool pointerPaging = false;// 鼠标指针移到画面左右边缘点击翻页
    bool rawFull = false;      // RAW 按原图解码（慢）
    bool smartRotate = true;   // 按 EXIF 拍摄方向自动旋转显示
    int fsBg = 1;              // 0 透明（显示桌面壁纸）1 不透明（纯黑）
    int imageScale = 0;        // 0 缩小到最佳尺寸 1 按原图
    bool folderRemember = false;
    int folderFlow = 2;        // 1 自动下一个文件夹 2 本文件夹循环
    bool animAuto = true;
    bool zoomHq = true;
    // 习惯
    bool alwaysOnTop = false;
    int skin = 0;             // 皮肤 0 浅色 1 深色 2 跟随系统
    bool multiWindow = true;
    int rotateMode = 1;        // 0 旋转原图片 1 仅旋转视图
    int psdMode = 0;           // 0 默认高速 1 强制高速 2 强制兼容
    bool autoRename = true;
    int dblAction = 0;         // 0 全屏/窗口切换 1 返回文件列表
    bool wheelOn = true;
    int wheelMode = 0;         // 0 缩放 1 翻页 2 上下移动
    bool shotKey = false;      // Ctrl+Alt+A 复制当前图片到剪贴板
    int shotKeyChar = 0;       // 0=A 1=B 2=C 3=D
    // 文件关联
    bool assocHint = true;
    bool assocProtect = false;
    bool assocRemember = false;
    bool assocPick[kAssocCount] = {
        true, true, true, true, true, true, true, true, true, true, true, true,
        true, true, true, true, true, true, true, true, true, true, true, true,
        true, true, true, true, true, true, true, true, true, true, true, true,
        true};
    bool thumbPrev[8] = {true, true, true, true, true, true, true, true};
    bool badge = true;
    // 幻灯片
    int slideOrder = 0;        // 0 顺序 1 随机
    bool slideLoop = true;
    bool slideReverse = false;
    int slideInterval = 3;     // 1~120 秒
    int slideEffect = 0;       // 0 无 1 淡入淡出
    int slideBg = 0;           // 0 纯黑 1 深灰 2 白色
    int lang = 0;              // 0 简体中文 1 English
};

struct Button {
    int id = B_NONE;
    RECT rc{0, 0, 0, 0};
    std::wstring text;
    int icon = IC_NONE;
    bool primary = false;
    bool toggle = false;
    bool active = false;
    bool enabled = true;
    bool round = false;  // 完全圆角（纯图标按钮）
};

struct FileItem {
    std::wstring name;
    std::wstring path;
    unsigned long long size = 0;
    unsigned long long mtime = 0;  // FILETIME 合成值，用于排序
};

struct ThumbInfo {
    Gdiplus::Bitmap* bmp = nullptr;
    std::vector<BYTE> px;
    int w = 0;
    int h = 0;
};

namespace UI {

inline Gdiplus::Color Col(COLORREF c, BYTE a = 255) {
    return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c));
}

// 调色板：这些是运行期变量（不是编译期常量），皮肤切换时整体重设。
// 变量名与调用点 UI::Col(UI::kBg) 保持一致，绘制代码无需改动。
// 初值为浅色（参照 2345 看图王），保证首次绘制前配色正确。
inline COLORREF kBg = RGB(255, 255, 255), kBar = RGB(255, 255, 255),
                kPanel = RGB(250, 250, 251), kCanvas = RGB(255, 255, 255),
                kStatus = RGB(255, 255, 255), kBorder = RGB(233, 234, 236);
inline COLORREF kText = RGB(43, 46, 51), kTextBtn = RGB(88, 93, 101),
                kTextDim = RGB(132, 137, 145), kTextFaint = RGB(186, 189, 195);
inline COLORREF kAccent = RGB(58, 132, 255), kAccentHover = RGB(84, 150, 255),
                kAccentPress = RGB(40, 112, 232);
inline COLORREF kHover = RGB(240, 241, 243), kPressed = RGB(228, 230, 234),
                kActive = RGB(232, 240, 255), kSelected = RGB(234, 242, 255),
                kRowHover = RGB(245, 246, 248), kThumbBg = RGB(242, 243, 246);
inline COLORREF kCheckA = RGB(248, 248, 250), kCheckB = RGB(240, 241, 244);

enum SkinMode { SKIN_LIGHT = 0, SKIN_DARK = 1, SKIN_FOLLOW = 2 };

// 按模式重设调色板；返回实际生效是否为深色（跟随系统时由系统主题决定）。
bool ApplySkin(int mode);
// 取某模式当前实际是否深色（不重设调色板，用于判断 DWM 标题栏配色）。
bool IsDarkSkin(int mode);

}  // namespace UI

class ViewerApp {
public:
    static ViewerApp& Get();

    int Run(HINSTANCE hInst, const wchar_t* cmdLine);
    ~ViewerApp();
    LRESULT OnMessage(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK StaticWndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    static LRESULT CALLBACK RenameEditProc(HWND h, UINT m, WPARAM w, LPARAM l);

private:
    void OnCreate();
    void OnPaint();
    void OnSize(int w, int h);
    void UpdateDpi(UINT dpi);
    void RebuildFonts();
    void Layout();
    void ApplyTitle();
    void ToggleFullscreen();

    void PaintFrame(Gdiplus::Graphics& g, int w, int h);
    void PaintToolbar(Gdiplus::Graphics& g);
    void PaintButton(Gdiplus::Graphics& g, const Button& b);
    void PaintSidebar(Gdiplus::Graphics& g);
    void PaintCanvas(Gdiplus::Graphics& g);
    void PaintCadOverlay(Gdiplus::Graphics& g);
    int CadHitTest(int x, int y) const;
    void CadActivate(int idx);
    bool CadScreenToWorld(int x, int y, double& wx, double& wy) const;
    bool CadWorldToScreen(double wx, double wy, float& sx, float& sy) const;
    void ClearCad();
    void PaintEmptyState(Gdiplus::Graphics& g);
    void PaintStatus(Gdiplus::Graphics& g);
    void PaintInfoPanel(Gdiplus::Graphics& g);
    void PaintCropOverlay(Gdiplus::Graphics& g);
    void PaintRenameBox(Gdiplus::Graphics& g);
    void PaintFsBar(Gdiplus::Graphics& g);
    void LayoutFsBar();
    void DrawIcon(Gdiplus::Graphics& g, int icon, const Gdiplus::RectF& r, Gdiplus::Color c, float stroke);

    void OnMouseMove(int x, int y);
    void OnMouseLeave();
    void OnLButtonDown(int x, int y);
    void OnLButtonUp(int x, int y);
    void OnDblClick(int x, int y);
    void OnRButtonDown(int x, int y);
    void OnWheel(int x, int y, int delta);
    void OnKeyDown(WPARAM vk, bool ctrl);
    void OnDrop(HDROP h);
    void OnThumbTick();
    void OnAnimTimer();

    int HitTest(int x, int y) const;
    const Button* FindButton(int id) const;
    int RowAt(int x, int y) const;
    int RowHeight() const { return S(58); }
    // 页码卡片比文件行高；书签是单行文字
    int RowH() const { return MarksTab() ? S(38) : (PagesMode() ? (cfg_.pageCards ? S(188) : S(58)) : RowHeight()); }
    void ClampScroll();
    void EnsureVisible(int index);
    void Activate(int id);

    void OpenFileDialog();
    void OpenFolderDialog();
    void ShowMainMenu(POINT screenPt, bool above = false);
    void ShowSkinMenu(POINT screenPt);
    void ApplySkin();          // 依据 cfg_.skin 重设调色板 + DWM 标题栏

    // ---- 用 AiPhoto 编辑 ----
    bool CanEditInAiPhoto() const;      // 当前文件是不是 AiPhoto 能打开的类型
    std::wstring FindAiPhoto() const;   // 已安装则返回 AiPhoto.exe 全路径，否则空
    void EditInAiPhoto();               // 启动编辑；没装就提示下载最新版
    void InstallAiPhoto();              // 现下现装：多线程下载安装包 → 运行安装器
    void PrintCurrent();                 // 打开打印预览
    void PrintPreviewClose();
    void PrintPreviewGo(int delta);
    void PrintPreviewLayout();           // 算纸面位置 / 重建预览图
    void PrintPreviewRebuild();
    void PrintPreviewReset();            // 重算总张数并夹紧当前页
    int PrintOptionCount(int opt) const;         // 下拉项数量（0纸张 1方向 2边距 3缩放 4每张纸 5颜色 6范围）
    int PrintOptionCurrent(int opt) const;       // 当前选中项
    const wchar_t* PrintOptionLabel(int opt, int idx) const;
    RECT PrintDropRect(int opt) const;           // 下拉列表矩形
    int PrintDropItemAt(int x, int y, int opt) const;
    void PrintSetSetting(int opt, int val);      // 从下拉菜单选中 -1 关闭下拉
    void PrintPaperMm(float* wmm, float* hmm) const;
    int PrintNup() const;
    int PrintTotalSheets() const;
    void DrawPrintSheet(Gdiplus::Graphics& g, int sheetIndex, float sw, float sh);
    void PrintNow();                     // 真正出纸
    void PaintPrintPreview(Gdiplus::Graphics& g);
    // ---- PDF 打印设置窗口（参考 Windows 经典打印对话框）----
    struct PdfPrintJob {
        std::vector<int> pages;           // 本张纸上的源页（0 起，-1 表示空白）
        bool tile = false;                // 海报：本张只画其中一块
        int tileCol = 0, tileRow = 0, tileCols = 1, tileRows = 1;
    };
    void PdfPrintOpen();
    void PdfPrintClose();
    void PdfPrintLayout();
    void PdfPrintRebuildJobs();
    void PdfPrintClearPreview();
    void PdfPrintEnsurePreview();
    void PdfPrintRebuildPreview();
    void PdfPrintPreviewGo(int delta);
    int PdfPrintHitTest(int x, int y);
    void PdfPrintClick(int id);
    void PdfPrintBeginEdit(int field);
    void PdfPrintCommitEdit();
    void PdfPrintOnChar(wchar_t ch);
    bool PdfPrintPrinterDialog(bool advanced);
    void PdfPrintNow();
    void PdfPrintDrawSheet(Gdiplus::Graphics& g, int jobIndex, float sw, float sh, bool forOutput);
    Gdiplus::Bitmap* PdfPrintGetPageBitmap(int pageIndex, int maxDim, bool cache, bool* owned);
    void PdfPrintPageSizeMm(int pageIndex, float* wmm, float* hmm) const;
    void PdfPrintJobPaperMm(const PdfPrintJob& job, float* wmm, float* hmm) const;
    int PdfPrintJobOrient(const PdfPrintJob& job) const;   // 0 纵向 1 横向
    int PdfPrintJobPaperIndex(const PdfPrintJob& job) const;
    float PdfPrintScaleForJob(const PdfPrintJob& job, int* basisPage = nullptr) const;
    void PaintPdfPrint(Gdiplus::Graphics& g);
    // ---- CAD 打印图纸（参考 CAD 打印设置：打印/份数/页面/批量/确认 + 平移/缩放/框选/全图/图层/线宽/黑白彩色）----
    void CadPrintOpen();
    void CadPrintClose();
    void CadPrintLayout();
    void CadPrintRebuildLayers();
    void PaintCadPrint(Gdiplus::Graphics& g);
    int CadPrintHitTest(int x, int y);
    void CadPrintClick(int id);
    bool CadPrintGetPrinterDC(PRINTDLGW& pd, HDC& hdc, bool& fromPd);
    void CadPrintChoosePrinter();
    void CadPrintConfirm();
    void CadPrintBatch();
    bool CadPrintRegion(double* x0, double* y0, double* x1, double* y1) const;
    void CadPrintScreenToWorld(int x, int y, double& wx, double& wy) const;
    void CadPrintDrawSheet(Gdiplus::Graphics& g, const CadScene& scene, float pageW, float pageH,
                           const std::set<std::string>& hidden, bool useClip,
                           const RECT* viewport = nullptr, float lineRefW = 0.0f);
    unsigned long long CadPrintViewCacheKey(const RECT& vis) const;
    Gdiplus::Bitmap* CadPrintEnsureViewBitmap(const RECT& vis, unsigned long long key);
    void CadPrintReleaseViewCache();
    void CadPrintZoomAt(int x, int y, float factor);
    int PrintHitTest(int x, int y) const;  // 1 打印 2 关闭 3 上一页 4 下一页 10~16 设置项
    Gdiplus::Bitmap* PrintSourcePage(int pageIndex, bool* owned);
    bool IsFavorite(const std::wstring& path) const;
    void ToggleFavorite();
    void OpenPath(const std::wstring& path);
    void LoadSingleFile(const std::wstring& path);
    void LoadFolder(const std::wstring& dir, const std::wstring& focusPath,
                    bool pagingImagesOnly = false);
    void LoadIndex(int index);
    void StepImage(int delta);
    void SwitchPage(int delta);
    void JumpToPage(int index);

    // 侧栏内容：单文件打开时没有列表；多页文档改为页码列表
    bool PagesMode() const { return doc_.Valid() && doc_.pageCount > 1 && files_.size() <= 1; }
    bool MarksTab() const { return sideTab_ == 1 && !bookmarks_.empty(); }
    int ListCount() const {
        if (MarksTab()) return (int)bookmarks_.size();
        return PagesMode() ? doc_.pageCount : (int)files_.size();
    }
    int SideHeadH() const { return S(56) + (bookmarks_.empty() ? 0 : S(34)); }
    // 侧栏宽度：默认 268，可拖动分隔条调整
    int SideWidth() const {
        int d = sideWidth_ > 0 ? sideWidth_ : S(268);
        int hi = W_ / 2;
        if (hi > S(560)) hi = S(560);
        if (d < S(180)) d = S(180);
        if (d > hi) d = hi;
        return d;
    }
    bool OnSideSplit(int x, int y) const {
        if (fullscreen_ || !sidebar_ || setOpen_) return false;
        POINT p{x, y};
        return PtInRect(&rcSideSplit_, p) != 0;
    }
    void LoadBookmarks();
    void JumpToBookmark(int index);
    void UpdateSidebarAuto();
    void ClearThumbs();

    void FitView();
    void ApplyCadSavedView();
    void SetZoom(float z, POINT anchor);
    void ScheduleVectorUpgrade();
    void UpgradeVectorResolution();
    void ScheduleDisplayCache();
    void BuildDisplayCache();
    void ReleaseDisplayCache();
    void BuildCadCache();
    void ReleaseCadCache();
    void RequestCadCache(float cacheZoom, int bw, int bh, bool viewMode, float panX, float panY);
    void CadCacheWorkerMain();
    void ApplyCadCacheResult();
    void CancelCadRender();
    void StopCadRender();
    void ClampPan();
    void DownscaleDoc(int maxDim);
    Gdiplus::RectF ImageRect() const;

    // ---- 连续阅读（多页 PDF：整本竖排，滚动查看） ----
    void ContClear();                    // 丢弃缓存的页面位图
    void ContReload();                   // 打开新文档后重设状态
    float ContPageW() const;             // 一页的显示宽度（像素）
    float ContPageH() const;             // 一页的显示高度（像素）
    float ContGap() const;
    float ContTop() const;
    float ContContentH() const;          // 全部页面 + 间距的总高度
    float ContMaxScroll() const;
    float ContPageY(int page) const;     // 页顶相对画布顶端的 y（含滚动）
    void ContClampScroll();
    void ContClampPan();
    void ContSyncPage();                 // 按滚动位置更新当前页
    void ContJumpTo(int page);
    void ContScrollBy(float dy);
    void ContUpdateZoom(int pct);
    void ContRequest(int page);          // 申请后台渲染某页
    void ContTick();                     // 定时器里逐页渲染
    void ContPaint(Gdiplus::Graphics& g);
    bool ContMode() const { return cont_; }
    void EnsureCurrentPagePixels();       // 保存/复制前把可见页解码进 doc_.bmp

    ThumbInfo* GetThumb(int index);
    void RequestThumb(int index);
    ThumbInfo* GetPageThumb(int page);
    void RequestPageThumb(int page);

    std::wstring FormatSize(unsigned long long n) const;

    // ---- 动图 ----
    void ResetAnimation();
    void StartAnimTimer();
    void StopAnimTimer();
    void TogglePlay();

    // ---- EXIF ----
    void ToggleInfo();
    void RefreshExif();

    // ---- 设置面板 ----
    void LoadSettings();
    void SaveSettings();
    void OpenSettings();
    void CloseSettings(bool apply);
    void ApplySettings();
    void LayoutSettings();
    void PaintSettings(Gdiplus::Graphics& g);
    void ClickSetting(int id);
    int FindSetting(int x, int y) const;
    int SettingOptAt(int x, int y) const;
    void ScrollSettings(int dy);
    void ApplyAssociation(bool on);
    std::wstring DefaultAppForExt(const wchar_t* ext) const;
    // ---- 关于（软件更新 / 官网 / 交流群）----
    void OpenAbout();
    void CloseAbout();
    void LayoutAbout();
    void PaintAbout(Gdiplus::Graphics& g);
    int AboutHitTest(int x, int y) const;
    void AboutAction(int id);
    struct SetItem {
        int id = SETID_NONE;
        int kind = 0;  // 0 提示文字 1 分组标题 2 复选 3 单选 4 按钮 5 说明 6 分类项
                       // 7 步进减 8 步进加 9 下拉 10 关联表行 11 预览框 12 表格头
        RECT rc{0, 0, 0, 0};
        std::wstring text;   // 标题 / 副文本
        std::wstring text2;  // 右侧值（下拉当前值 / 默认应用 / 步进数值）
    };

    // ---- 排序 / 文件操作 ----
    void ApplySort();
    void ShowSortMenu(POINT screenPt);
    void ShowRowMenu(int index, POINT screenPt);
    void BeginRename(int index);
    void CommitRename(bool accept);
    void DeleteFileAt(int index);

    // ---- 裁剪 / 另存为 ----
    void ToggleCrop();
    RECT CropSelClient() const;
    void SaveCropped();
    void SaveCurrentAs();
    bool PromptSavePath(std::wstring& outPath, const wchar_t* defName);

    int S(int v) const { return MulDiv(v, (int)dpi_, 96); }
    float SF(float v) const { return v * ui_; }
    void Invalidate() { InvalidateRect(hwnd_, nullptr, FALSE); }
    void InvalidateCanvas();
    void InvalidateSide();

    HINSTANCE inst_ = nullptr;
    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    float ui_ = 1.0f;

    int W_ = 0, H_ = 0;
    RECT rcToolbar_{}, rcSide_{}, rcCanvas_{}, rcStatus_{}, rcInfo_{};
    RECT rcSideSplit_{};      // 侧栏右边缘的拖拽条
    int sideWidth_ = 0;       // 0 = 默认宽度
    bool sideDrag_ = false;
    RECT rcSortBtn_{}, rcRenameBox_{};
    RECT rcSideClose_{}, rcSideTabA_{}, rcSideTabB_{};
    RECT rcArrowL_{}, rcArrowR_{};   // 画布左右悬浮翻页按钮
    RECT rcBar_{};                    // 底部工具条
    bool faved_ = false;
    std::vector<Button> buttons_;
    std::vector<Button> fsButtons_;  // 全屏底部浮动工具条
    RECT rcFsBar_{};
    bool fsShow_ = false;
    bool fsNearL_ = false;  // 全屏：鼠标贴近画面左侧/右侧才浮出翻页箭头
    bool fsNearR_ = false;
    int hover_ = B_NONE;
    int press_ = B_NONE;
    int hoverRow_ = -1;
    int hoverSort_ = false;
    int sideHover_ = 0;  // 1 关闭 / 2 页面页签 / 3 书签页签
    bool tracking_ = false;

    Gdiplus::FontFamily* family_ = nullptr;
    Gdiplus::Font* fBody_ = nullptr;
    Gdiplus::Font* fSmall_ = nullptr;
    Gdiplus::Font* fTiny_ = nullptr;
    Gdiplus::Font* fTitle_ = nullptr;
    Gdiplus::Font* fBold_ = nullptr;

    std::wstring folder_;
    std::vector<FileItem> files_;
    int sel_ = -1;
    int scroll_ = 0;
    bool sidebar_ = false;  // 打开文件夹 / 多页文档时才自动出现
    bool sideAuto_ = false;  // 侧栏「该不该显示」由内容决定，切换内容时才改变
    int sideTab_ = 0;        // 0 = 页面 / 文件列表，1 = PDF 书签
    std::vector<PdfBookmark> bookmarks_;
    std::wstring bookmarksFor_;

    ImageDoc doc_;
    // 大图显示缓存：按当前缩放预缩小的位图，避免每次重绘都对几千万像素做双三次重采样
    Gdiplus::Bitmap* dispCache_ = nullptr;
    std::vector<BYTE> dispCachePx_;
    unsigned long long dispCacheGen_ = 0;
    int dispCacheW_ = 0, dispCacheH_ = 0;
    // CAD 矢量场景的离屏位图缓存（当前缩放），重绘/悬停工具条时直接贴图，不必重画几十万图元
    Gdiplus::Bitmap* cadCache_ = nullptr;
    const CadScene* cadCacheScene_ = nullptr;
    int cadCacheW_ = 0, cadCacheH_ = 0;
    float cadCacheZoom_ = 0.0f;
    // 超高倍缩放时不再缓存整张超大图，而是按当前视口+留边以矢量分辨率渲染快照（位图与屏幕 1:1）
    bool cadCacheView_ = false;
    float cadCachePanX_ = 0.0f, cadCachePanY_ = 0.0f;
    // 后台线程按最新缩放重建 CAD 离屏缓存；交互期间先拉伸旧缓存，停止操作后再替换为清晰版本
    float cadCacheWantZoom_ = 0.0f;
    bool cadCacheWantView_ = false;
    float cadCacheWantPanX_ = 0.0f, cadCacheWantPanY_ = 0.0f;
    int cadCacheWantW_ = 0, cadCacheWantH_ = 0;
    bool cadCachePending_ = false;
    std::thread cadRenderThread_;
    std::mutex cadRenderMu_;
    std::condition_variable cadRenderCv_;
    bool cadRenderStop_ = false;
    bool cadRenderJob_ = false;
    // 新缩放/平移到来时置位，后台正在渲染的旧帧会在循环中尽快中止
    std::atomic<bool> cadRenderCancel_{false};
    uint64_t cadRenderJobGen_ = 0;
    std::shared_ptr<CadScene> cadRenderScene_;
    float cadRenderZoom_ = 1.0f;
    int cadRenderBaseW_ = 0, cadRenderBaseH_ = 0;
    bool cadRenderView_ = false;
    float cadRenderPanX_ = 0.0f, cadRenderPanY_ = 0.0f;
    struct CadRenderResult {
        Gdiplus::Bitmap* bmp = nullptr;
        std::shared_ptr<CadScene> scene;
        float zoom = 1.0f;
        int w = 0, h = 0;
        bool view = false;
        float panX = 0.0f, panY = 0.0f;
    };
    std::mutex cadResultMu_;
    CadRenderResult cadRenderResult_;
    float zoom_ = 1.0f;
    bool fit_ = true;
    double panX_ = 0.0;
    double panY_ = 0.0;

    bool dragging_ = false;
    POINT dragOrigin_{};
    double dragPanX_ = 0.0;
    double dragPanY_ = 0.0;

    bool fullscreen_ = false;
    WINDOWPLACEMENT place_{};
    LONG_PTR styleSaved_ = 0;

    std::unordered_map<std::wstring, ThumbInfo*> thumbs_;
    std::deque<int> pendingThumbs_;
    bool thumbPosted_ = false;
    // 多页文档的页码缩略图（键为页号）
    std::unordered_map<int, ThumbInfo*> pageThumbs_;
    std::deque<int> pendingPages_;

    // 连续阅读状态
    bool cont_ = false;                  // 多页 PDF 走连续竖排
    int contPct_ = 100;                  // 100 = 适应宽度
    float contScroll_ = 0.0f;
    float contPanX_ = 0.0f;              // 放大后页面左右偏移
    int contRenderW_ = 0;                // 缓存位图按这个像素宽度渲染
    int contPixPage_ = -1;               // doc_.bmp 目前是哪一页
    struct ContPage {
        Gdiplus::Bitmap* bmp = nullptr;
        std::vector<BYTE> px;
    };
    std::unordered_map<int, ContPage*> contPages_;
    std::deque<int> contPending_;
    UINT_PTR contTimer_ = 0;
    UINT_PTR hqTimer_ = 0;              // 单页 PDF 放大后高分辨率重渲染的去抖定时器
    float dragScroll_ = 0.0f;            // 连续模式下拖动起点对应的滚动量
    int hoverPdf_ = 0;                   // 1 减号 / 2 加号
    RECT rcPdfPill_{}, rcPdfMinus_{}, rcPdfPlus_{};  // 标题栏中间「− 1/17 +」
    std::wstring pageThumbPath_;

    // ---- CAD 矢量显示与简单工具（DXF/DWG）----
    std::shared_ptr<CadScene> cad_;      // 非空表示当前以 CAD 矢量方式显示
    bool cadMeasureOn_ = false;          // 测量工具
    int cadHover_ = 0;                   // 悬浮按钮 1..6
    std::vector<std::pair<double, double>> cadMeasure_;  // 测量点（世界坐标，最多 2 个）
    bool cadHasCur_ = false;
    double cadCurX_ = 0, cadCurY_ = 0;   // 鼠标当前位置（世界坐标）
    bool cadSnapActive_ = false;         // 测量吸附到边/端点
    double cadSnapX_ = 0, cadSnapY_ = 0;
    RECT rcCadBar_{}, rcCadBtn_[6]{};

    // ---- CAD「打印图纸」窗口状态 ----
    bool cadPrintOpen_ = false;
    int cadPrintTool_ = 0;              // 0 平移 1 缩放 2 框选
    int cadPrintPop_ = -1;              // -1 无 / 0 打印设置 / 1 份数 / 2 页面设置 / 3 批量 / 4 图层
    bool cadPrintLwPanel_ = true;
    bool cadPrintLwOn_ = true;
    bool cadPrintMono_ = false;
    float cadPrintLwScale_ = 1.0f;
    bool cadPrintClipValid_ = false;
    double cadPrintClipX0_ = 0, cadPrintClipY0_ = 0, cadPrintClipX1_ = 0, cadPrintClipY1_ = 0;
    float cadPrintViewZoom_ = 1.0f;
    float cadPrintPanX_ = 0.0f, cadPrintPanY_ = 0.0f;
    bool cadPrintDragging_ = false;
    int cadPrintDragMode_ = 0;          // 1 平移 / 2 缩放 / 3 框选
    POINT cadPrintDragStart_{}, cadPrintDragLast_{}, cadPrintBoxEnd_{};
    float cadPrintDragZoom0_ = 1.0f;
    int cadPrintHover_ = 0, cadPrintPress_ = 0;
    RECT cadPrintBtnRc_[16]{};
    RECT cadPrintLwRc_{}, cadPrintLwMinusRc_{}, cadPrintLwPlusRc_{}, cadPrintLwCloseRc_{};
    RECT cadPrintPopRc_{};
    RECT cadPrintPopItemRc_[16]{};
    int cadPrintPopItemCount_ = 0;
    RECT cadPrintPaperRc_{}, cadPrintPrintableRc_{};
    Gdiplus::Bitmap* cadPrintViewBmp_ = nullptr;   // 打印预览当前可视区缓存（悬停/弹层不重绘矢量）
    unsigned long long cadPrintViewKey_ = 0;
    int cadPrintViewW_ = 0, cadPrintViewH_ = 0;
    int cadPrintHeaderH_ = 0, cadPrintToolbarH_ = 0, cadPrintWsTop_ = 0;
    std::vector<CadLayerInfo> cadPrintLayers_;
    int cadPrintLayerScroll_ = 0;
    std::wstring cadPrintPrinter_;
    std::vector<BYTE> cadPrintDevMode_;
    int printCopies_ = 1;

    std::wstring errMsg_;

    // 动图状态
    AnimDecoder anim_;
    bool isAnim_ = false;
    bool animPlaying_ = false;
    int animFrame_ = 0;
    UINT_PTR animTimer_ = 0;

    // EXIF 面板
    bool infoOn_ = false;
    std::vector<ExifEntry> exif_;
    std::wstring exifFor_;

    // 排序
    int sortMode_ = 0;  // 0 名称 1 大小 2 时间
    bool sortAsc_ = true;

    // 重命名
    HWND editRename_ = nullptr;
    int renameIndex_ = -1;

    // 裁剪
    bool cropOn_ = false;
    bool cropDragging_ = false;
    POINT cropA_{}, cropB_{};
    bool cropHasSel_ = false;

    // 设置
    AppSettings cfg_;
    AppSettings cfgBackup_;
    bool setOpen_ = false;
    int setTab_ = 0;
    int setHover_ = SETID_NONE;
    int setPress_ = SETID_NONE;
    std::vector<SetItem> setItems_;
    RECT rcSetCard_{}, rcSetTitle_{}, rcSetClose_{};
    RECT rcSetBody_{};        // 设置页可滚动的内容区
    int setScroll_ = 0;       // 内容纵向滚动量
    int setContentH_ = 0;     // 内容总高度
    RECT rcSetNav_[5]{};
    RECT rcSetPreview_{};
    // 关于弹层（深色小窗，样式参考 3A 桌面整理）
    bool aboutOpen_ = false;
    int aboutHover_ = 0;
    int aboutPress_ = 0;
    RECT rcAboutCard_{}, rcAboutClose_{}, rcAboutCheck_{}, rcAboutSite_{}, rcAboutGroup_{};
    std::wstring aboutBuildDate_;
    // 幻灯片
    bool slideOn_ = false;
    UINT_PTR slideTimer_ = 0;
    ULONGLONG slideLast_ = 0;
    Gdiplus::Bitmap* slidePrev_ = nullptr;
    int slideFade_ = 0;  // 0~100 淡入进度
    void StartSlideshow();
    void StopSlideshow();
    void OnSlideTimer();
    void SlideAdvance();
    void CopyCurrentToClipboard();
    void CaptureScreen();
    bool OpenNextFolder(int dir);
    Gdiplus::Bitmap* Wallpaper();
    Gdiplus::Bitmap* wallpaper_ = nullptr;
    std::wstring wallpaperPath_;

    // ---- 打印预览 ----
    bool printOpen_ = false;
    int printSrcPages_ = 1;                   // 源文档页数
    int printPages_ = 1;                      // 预览/输出张数（多联一页时少于源页数）
    int printPage_ = 0;                       // 当前预览张
    int printPaper_ = 0;                      // 0 A4 1 A3 2 A5 3 Letter
    int printOrient_ = 0;                     // 0 纵向 1 横向
    int printMargin_ = 2;                     // 0 无 1 窄 2 标准 3 宽
    int printScaleMode_ = 0;                  // 0 适应页面 1 填满页面（居中裁切）
    int printNupIdx_ = 0;                     // 0 1页 1 2页 2 4页 3 6页
    int printGray_ = 0;                       // 0 彩色 1 黑白
    int printRange_ = 0;                      // 0 全部页面 1 仅当前页
    Gdiplus::Bitmap* printSheet_ = nullptr;   // 纸面预渲染（白纸 + 图）
    int printSheetPage_ = -1, printSheetPxW_ = 0, printSheetPxH_ = 0;
    RECT rcPrintPaper_{}, rcPrintB1_{}, rcPrintB2_{}, rcPrintPrev_{}, rcPrintNext_{};
    RECT rcPrintPanel_{}, rcPrintOpt_[7]{};
    int printHover_ = 0, printPress_ = 0;
    int printDrop_ = -1;                      // 当前展开的打印选项下拉列表

    // ---- PDF 打印设置窗口 ----
    bool pdfPrintOpen_ = false;
    std::vector<std::wstring> pdfPrintPrinters_;
    std::wstring pdfPrintPrinter_;
    std::vector<BYTE> pdfPrintDevMode_;
    std::vector<std::pair<float, float>> pdfPrintPageSizes_;  // 每页尺寸 mm（已含旋转）
    std::vector<PdfPrintJob> pdfPrintJobs_;
    bool pdfPrintRangeValid_ = true;
    int pdfPrintCopies_ = 1;
    int pdfPrintFocus_ = 0;                   // 0 无 1 份数 2 页码 3 自定义比例
    std::wstring pdfPrintEdit_;
    bool pdfPrintEditAll_ = false;            // 编辑框刚获得焦点：下次输入替换原内容
    bool pdfPrintGray_ = false;
    bool pdfPrintSaver_ = false;
    int pdfPrintRange_ = 0;                   // 0 全部 1 当前页 2 自定义
    std::wstring pdfPrintPagesText_;
    bool pdfPrintMore_ = false;               // 「更多选项」子菜单
    int pdfPrintSubset_ = 0;                  // 0 全部 1 奇数页 2 偶数页
    int pdfPrintSizeMode_ = 0;                // 0 大小 1 海报 2 多页 3 小册子
    int pdfPrintScaleMode_ = 0;               // 0 适合 1 实际大小 2 缩小过大 3 自定义
    double pdfPrintScalePct_ = 100.0;
    bool pdfPrintPaperByPdf_ = false;
    int pdfPrintOrientMode_ = 0;              // 0 自动 1 纵向 2 横向
    int pdfPrintNup_ = 1;                     // 1 2 4 6 9 16
    int pdfPrintPosterGrid_ = 2;              // 2 / 3 / 4
    bool pdfPrintPosterCut_ = true;
    int pdfPrintAnnot_ = 0;                   // 0 文档和标记 1 文档 2 仅标记
    int pdfPrintPaper_ = 0;                   // 0 A4 1 A3 2 A5 3 Letter
    int pdfPrintComboDrop_ = 0;               // 0 无 1 打印机 2 注释
    bool pdfPrintPaperPop_ = false;           // 页面设置纸张弹窗
    std::wstring pdfPrintHint_;
    int pdfPrintPreviewPage_ = 0;             // 当前预览的是第几份打印张（jobs 下标）
    std::unordered_map<int, std::shared_ptr<Gdiplus::Bitmap>> pdfPrintPageCache_;
    Gdiplus::Bitmap* pdfPrintSheet_ = nullptr;
    int pdfPrintSheetJob_ = -1, pdfPrintSheetPxW_ = 0, pdfPrintSheetPxH_ = 0;
    int pdfPrintHover_ = 0, pdfPrintPress_ = 0;
    int pdfPrintLeftW_ = 0, pdfPrintRightX_ = 0, pdfPrintRightW_ = 0;
    int pdfPrintYPages_ = 0, pdfPrintYSize_ = 0, pdfPrintYOrient_ = 0;
    int pdfPrintPrinterCount_ = 0;
    RECT pdfPrintRcPrinter_{}, pdfPrintRcProp_{}, pdfPrintRcAdv_{}, pdfPrintRcHelp_{};
    RECT pdfPrintRcCopies_{}, pdfPrintRcCopiesUp_{}, pdfPrintRcCopiesDown_{};
    RECT pdfPrintRcGray_{}, pdfPrintRcSaver_{};
    RECT pdfPrintRcRangeAll_{}, pdfPrintRcRangeCur_{}, pdfPrintRcRangeCustom_{};
    RECT pdfPrintRcPagesEdit_{}, pdfPrintRcMore_{};
    RECT pdfPrintRcMode_[4]{};
    RECT pdfPrintRcFit_{}, pdfPrintRcActual_{}, pdfPrintRcShrink_{}, pdfPrintRcCustom_{};
    RECT pdfPrintRcScaleEdit_{}, pdfPrintRcPaperByPdf_{};
    RECT pdfPrintRcPoster_[3]{}, pdfPrintRcPosterCut_{}, pdfPrintRcNup_[6]{};
    RECT pdfPrintRcOrient_[3]{};
    RECT pdfPrintRcAnnot_{}, pdfPrintRcAnnotBtn_{};
    RECT pdfPrintRcPageSetup_{}, pdfPrintRcPrint_{}, pdfPrintRcCancel_{};
    RECT pdfPrintRcPrev_{}, pdfPrintRcNext_{}, pdfPrintRcPaper_{};
    RECT pdfPrintRcPrinterItem_[32]{};
    RECT pdfPrintRcAnnotItem_[3]{};
    RECT pdfPrintRcPaperItem_[4]{};
    RECT pdfPrintRcPrinterDrop_{}, pdfPrintRcAnnotDrop_{}, pdfPrintRcPaperPop_{};
    RECT pdfPrintRcMorePop_{}, pdfPrintRcMoreItem_[3]{};
    // 弹窗几何与标题栏
    int pdfPrintDlgX_ = 0, pdfPrintDlgY_ = 0, pdfPrintDlgW_ = 0, pdfPrintDlgH_ = 0;
    int pdfPrintTitleH_ = 0;
    RECT pdfPrintRcClose_{}, pdfPrintRcTitle_{};
    bool pdfPrintDragging_ = false;
    bool pdfPrintMoved_ = false;
    POINT pdfPrintDragOff_{};

    // ---- 自动更新（GitHub Release，做法参考 AiPhoto）----
    void StartUpdateCheck(bool manual);   // 后台查最新版
    void StartUpdateDownload(bool silent = false);  // 后台下载安装包
    void ApplyUpdateNow(bool silent = false);       // 启动新版本覆盖自身并重启
    void UpdLoadPending();                // 启动时看有没有「已下载待安装」
    void UpdSavePending();
    void UpdClearPending();
    void UpdLayout();
    void PaintUpdateCard(Gdiplus::Graphics& g);
    int UpdHitTest(int x, int y) const;   // 1 主按钮 2 次按钮
    void UpdAction(int which);

    int updState_ = 0;  // 0 隐藏 1 检查中 2 有新版本 3 下载中 4 已下载 5 已是最新 6 出错
    bool updManual_ = false;
    int updTries_ = 0;  // pending 安装重试次数，防止无限重启
    std::wstring updVersion_, updNotes_, updError_, updPackage_, updFileName_;
bool updInstaller_ = false;  // 待装资源是 Inno Setup 安装包
    bool updPending_ = false;    // 启动时从 pending 恢复的待安装包（需先对比最新版本）
    volatile LONG updPct_ = 0;
    volatile LONG updBusy_ = 0;
    int updHover_ = 0, updPress_ = 0;
    UINT_PTR updTimer_ = 0;       // 下载进度轮询
    UINT_PTR updCheckTimer_ = 0;  // 启动后延迟自动检查
    RECT rcUpdCard_{}, rcUpdB1_{}, rcUpdB2_{};
};