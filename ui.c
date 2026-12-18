/* ui.c -- 直接往 CHM 自带的 ToolbarWindow32 上加按钮 (不再自建工具条窗口)
 *
 * 为什么能这么做: DLL 已经在宿主进程里, TB_ADDBUTTONS / TB_SETPARENT 都是
 * 进程内的正常调用, 不需要跨进程挂窗口子类化, 也不需要自己画一条浮动条。
 *
 * 三个按钮(翻译 / 原/译 / 设)加在原生工具条按钮的后面, 靠右;
 * 点击通知通过 TB_SETPARENT 转到一个隐藏的消息窗口(Sink)处理,
 * 这样就不用去子类化 hhctrl 的窗口过程, 不会碰坏阅读器自己的消息处理。
 */
#include "common.h"

#ifndef I_IMAGENONE
#define I_IMAGENONE (-2)
#endif
#ifndef BTNS_SHOWTEXT
#define BTNS_SHOWTEXT 0x0040
#endif
#ifndef TBSTYLE_EX_MIXEDBUTTONS
#define TBSTYLE_EX_MIXEDBUTTONS 0x00000008
#endif
#ifndef TBIF_BYINDEX
#define TBIF_BYINDEX 0x80000000
#endif
/* 老一点的 headers 可能缺这些, 补上数值(comctl32 v4.71 起就固定了) */
#ifndef TB_BUTTONCOUNT
#define TB_BUTTONCOUNT (WM_USER + 24)
#endif
#ifndef TB_COMMANDTOINDEX
#define TB_COMMANDTOINDEX (WM_USER + 25)
#endif
#ifndef TB_GETITEMRECT
#define TB_GETITEMRECT (WM_USER + 29)
#endif
#ifndef TB_DELETEBUTTON
#define TB_DELETEBUTTON (WM_USER + 22)
#endif
#ifndef TB_ADDBUTTONSW
#define TB_ADDBUTTONSW (WM_USER + 68)
#endif
#ifndef TB_SETBUTTONINFOW
#define TB_SETBUTTONINFOW (WM_USER + 98)
#endif
#ifndef TB_SETMAXTEXTROWS
#define TB_SETMAXTEXTROWS (WM_USER + 61)
#endif
#ifndef TB_GETEXTENDEDSTYLE
#define TB_GETEXTENDEDSTYLE (WM_USER + 85)
#endif
#ifndef TB_SETEXTENDEDSTYLE
#define TB_SETEXTENDEDSTYLE (WM_USER + 84)
#endif

#define SINK_CLASS L"ChmTransSink"

/* 我们自己三个按钮的命令 id: 用高位, 避开 hhctrl 自己的 id 段 */
#define IDB_TRANSLATE 0x7E01
#define IDB_TOGGLE    0x7E02
#define IDB_SETTINGS  0x7E03
#define IDB_SEP       0x7E00
#define IDB_SEP2      0x7E05
#define IDB_TEST      0x7E04

static HFONT  g_font;
static HBRUSH g_bg;
static HBRUSH g_bgborder;

static void ensure_ui_res(void)
{
    if (!g_font) {
        LOGFONTW lf;
        ZeroMemory(&lf, sizeof(lf));
        lf.lfHeight = -12;
        lf.lfWeight = FW_NORMAL;
        lstrcpyW(lf.lfFaceName, L"Microsoft YaHei UI");
        g_font = CreateFontIndirectW(&lf);
        if (!g_font) g_font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    }
    if (!g_bg) g_bg = CreateSolidBrush(RGB(238, 243, 250));
    if (!g_bgborder) g_bgborder = CreateSolidBrush(RGB(170, 195, 225));
}

static HWND mkbtn_at(HWND p, const WCHAR *txt, int id, int x, int y, int w, int hgt)
{
    HWND b = CreateWindowExW(0, L"BUTTON", txt,
                             WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP,
                             x, y, w, hgt, p, (HMENU)(INT_PTR)id, g_hinst, NULL);
    if (b) SendMessageW(b, WM_SETFONT, (WPARAM)g_font, TRUE);
    return b;
}

static HWND find_child_cls(HWND p, const WCHAR *cls)
{
    if (!p) return NULL;
    return FindWindowExW(p, NULL, cls, NULL);
}

/* ---------------- 隐藏的消息窗: 只用来收按钮点击 ---------------- */

static LRESULT CALLBACK sink_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    Attach *a = (Attach *)GetWindowLongPtrW(h, GWLP_USERDATA);

    switch (m) {
    case WM_CREATE: {
        LPCREATESTRUCTW cs = (LPCREATESTRUCTW)l;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    case WM_COMMAND:
        if (!a) return 0;
        switch (LOWORD(w)) {
        case IDB_TRANSLATE: act_translate(a); return 0;
        case IDB_TOGGLE:    act_toggle(a);    return 0;
        case IDB_SETTINGS:  settings_show(a->hh); return 0;
        case IDB_TEST:      act_net_test(a);  return 0;
        }
        return 0;
    case WM_TR_PROG: {
        WCHAR t[32];
        if (!a) return 0;
        swprintf(t, 32, L"%lu/%lu", (unsigned long)w, (unsigned long)l);
        bar_setstate(a, t);
        return 0;
    }
    case WM_TR_DONE:
        if (a) act_finish(a, (void *)w);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* ---------------- 原生工具条上增删按钮 ---------------- */

static int tb_index(HWND tb, int id)
{
    return (int)(INT_PTR)SendMessageW(tb, TB_COMMANDTOINDEX, (WPARAM)id, 0);
}

static void tb_settext(HWND tb, int id, const WCHAR *txt)
{
    int idx = tb_index(tb, id);
    TBBUTTONINFOW bi;

    if (idx < 0) return;
    ZeroMemory(&bi, sizeof(bi));
    bi.cbSize = sizeof(bi);
    bi.dwMask = TBIF_BYINDEX | TBIF_TEXT;
    bi.pszText = (LPWSTR)txt;
    bi.cchText = lstrlenW(txt);
    SendMessageW(tb, TB_SETBUTTONINFOW, (WPARAM)idx, (LPARAM)&bi);
}


/* ================= 往工具条的 image list 里追加我们自己的图标 =================
 *
 * CHM 工具条上的那些浮动按钮(hhctrl.ocx 自己的"隐藏/上一步/主页/选项"),
 * 图标不是外挂图标库, 而是 hhctrl.ocx 自带的位图条, 由它 TB_SETIMAGELIST
 * 挂成 ToolbarWindow32 的 image list。所以我们不去找资源, 直接:
 *   TB_GETIMAGELIST 拿到同一个 HIMAGELIST
 *   ImageList_AddMasked 追加 3 张图(白色当透明色)
 *   iBitmap = 返回的新索引, 按钮就带图标了, 悬停/禁用状态也跟着走
 * 想让图标更好看, 把 ChmTransIcons.bmp(三个格子横排, 白底=透明)放在 DLL 同目录即可。
 */

#ifndef TB_SETIMAGELIST
#define TB_SETIMAGELIST (WM_USER + 48)
#endif
#ifndef TB_GETIMAGELIST
#define TB_GETIMAGELIST (WM_USER + 49)
#endif
#ifndef TB_SETDISABLEDIMAGELIST
#define TB_SETDISABLEDIMAGELIST (WM_USER + 76)
#endif
#ifndef TB_GETDISABLEDIMAGELIST
#define TB_GETDISABLEDIMAGELIST (WM_USER + 77)
#endif
#ifndef TB_SETHOTIMAGELIST
#define TB_SETHOTIMAGELIST (WM_USER + 80)
#endif
#ifndef TB_GETHOTIMAGELIST
#define TB_GETHOTIMAGELIST (WM_USER + 81)
#endif
#ifndef TB_GETBUTTONW
#define TB_GETBUTTONW (WM_USER + 51)
#endif
#ifndef TB_GETBUTTONTEXTW
#define TB_GETBUTTONTEXTW (WM_USER + 75)
#endif
#ifndef TB_SETBUTTONWIDTH
#define TB_SETBUTTONWIDTH (WM_USER + 59)
#endif
#ifndef TB_SETBUTTONSIZE
#define TB_SETBUTTONSIZE (WM_USER + 31)
#endif
#ifndef TB_GETITEMRECT
#define TB_GETITEMRECT (WM_USER + 29)
#endif

#define ICON_TRANSPARENT RGB(255, 255, 255)
#define ICON_FILE        L"ChmTransIcons.bmp"

static HBITMAP g_strip;          /* 外部图标条(可选) */
static int     g_strip_tried;

/* 尝试加载用户自己的 ChmTransIcons.bmp; 成功返回 1 */
static int strip_load(void)
{
    WCHAR path[MAX_PATH], *p;

    if (!g_strip_tried) {
        g_strip_tried = 1;
        GetModuleFileNameW(g_hinst, path, MAX_PATH);
        p = wcsrchr(path, L'\\');
        if (p) { p[1] = 0; lstrcatW(path, ICON_FILE); }
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            g_strip = (HBITMAP)LoadImageW(NULL, path, IMAGE_BITMAP, 0, 0,
                                          LR_LOADFROMFILE | LR_CREATEDIBSECTION);
        logw(L"[TB] 外部图标条: %ls (%p)", path, (void *)g_strip);
    }
    return g_strip != NULL;
}

/* 从 ChmTransIcons.bmp 里取第 i 格; 没有这个文件就返回 NULL */
static HBITMAP strip_cell(int cx, int cy, int i, HDC hdc)
{
    HBITMAP cell = NULL;
    HDC m1 = NULL, m2 = NULL;
    HGDIOBJ o1, o2;

    if (!strip_load()) return NULL;

    cell = CreateCompatibleBitmap(hdc, cx, cy);
    m1 = CreateCompatibleDC(hdc);
    m2 = CreateCompatibleDC(hdc);
    if (!cell || !m1 || !m2) goto done;
    o1 = SelectObject(m1, g_strip);
    o2 = SelectObject(m2, cell);
    BitBlt(m2, 0, 0, cx, cy, m1, i * cx, 0, SRCCOPY);
    SelectObject(m2, o2);
    SelectObject(m1, o1);
    if (m2) DeleteDC(m2);
    if (m1) DeleteDC(m1);
    m1 = m2 = NULL;
    return cell;
done:
    if (cell) DeleteObject(cell);
    if (m2) DeleteDC(m2);
    if (m1) DeleteDC(m1);
    return NULL;
}


/* ---- hhctrl.ocx 内置工具条位图 ----
 *   #512 = 42 格灰度版  -> CHM 默认态
 *   #513 = 42 格亮色版  -> CHM 悬停态
 *   #108 = 42 格彩色版  -> 旧方案, 留作兜底
 * 三张都是横排、洋红色键。ocx 用 LOAD_LIBRARY_AS_DATAFILE|AS_IMAGE_RESOURCE 挂载,
 * 只读资源、不跑 DllMain、不用管位数。
 */
#ifndef LOAD_LIBRARY_AS_DATAFILE
#define LOAD_LIBRARY_AS_DATAFILE 0x00000002
#endif
#ifndef LOAD_LIBRARY_AS_IMAGE_RESOURCE
#define LOAD_LIBRARY_AS_IMAGE_RESOURCE 0x00000020
#endif

#define HH_BMP_GRAY 512
#define HH_BMP_HOT  513
#define HH_BMP_CLR  108
#define HH_TB_COUNT 42    /* 每张位图横向 42 个图标 */

typedef struct {
    int      id;
    int      tried;
    HBITMAP  hbm;
    int      cw, ch;
    COLORREF key;
} HhStrip;

static HhStrip g_hs[3];        /* 0=512 灰度  1=513 亮色  2=108 彩色 */
static HMODULE g_hhmod;
static int     g_hhmod_tried;

static HMODULE hhctrl_mod(void)
{
    WCHAR path[MAX_PATH];

    if (g_hhmod_tried) return g_hhmod;
    g_hhmod_tried = 1;
    /* 注入在目标进程里, hhctrl.ocx 十有八九已经 mapped——先捡现成的,
     * 这样连 LoadLibraryEx 都不用, 用的也一定是正在画工具条的那个实例 */
    g_hhmod = GetModuleHandleW(L"hhctrl.ocx");
    if (g_hhmod) {
        logw(L"[TB] 复用目标进程已加载的 hhctrl.ocx: %p", (void *)g_hhmod);
        return g_hhmod;
    }
    GetSystemDirectoryW(path, MAX_PATH);
    if (path[0] && path[lstrlenW(path) - 1] != L'\\') lstrcatW(path, L"\\");
    lstrcatW(path, L"hhctrl.ocx");
    g_hhmod = LoadLibraryExW(path, NULL,
                             LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    logw(L"[TB] hhctrl.ocx 当资源模块挂载: %ls -> %p", path, (void *)g_hhmod);
    return g_hhmod;
}

/* which: 0=512 灰度 1=513 亮色 2=108 彩色 */
static HhStrip *hh_strip(int which)
{
    HhStrip *sp;
    BITMAP bm;
    HDC m, sc;
    HGDIOBJ o;

    if (which < 0 || which > 2) return NULL;
    sp = &g_hs[which];
    if (sp->tried) return sp->hbm ? sp : NULL;
    sp->tried = 1;
    sp->id = (which == 0) ? HH_BMP_GRAY : (which == 1 ? HH_BMP_HOT : HH_BMP_CLR);
    if (!hhctrl_mod()) return NULL;

    sp->hbm = (HBITMAP)LoadImageW(g_hhmod, MAKEINTRESOURCEW(sp->id), IMAGE_BITMAP,
                                  0, 0, LR_CREATEDIBSECTION);
    if (!sp->hbm) {
        logw(L"[TB] 取位图资源 #%d 失败, err=%lu", sp->id, (unsigned long)GetLastError());
        return NULL;
    }
    if (!GetObjectW(sp->hbm, sizeof(bm), &bm)) return NULL;
    sp->ch = bm.bmHeight;
    sp->cw = (bm.bmWidth % HH_TB_COUNT == 0) ? bm.bmWidth / HH_TB_COUNT : bm.bmHeight;

    /* 透明色: 取整条位图左上角那个像素, 通常就是洋红 */
    sc = GetDC(NULL);
    m = CreateCompatibleDC(sc);
    o = SelectObject(m, sp->hbm);
    sp->key = GetPixel(m, 0, 0);
    SelectObject(m, o);
    DeleteDC(m);
    ReleaseDC(NULL, sc);
    logw(L"[TB] #%d %dx%d, 按 %d 格算 => 每格 %dx%d; 透明色 RGB(%u,%u,%u)",
         sp->id, bm.bmWidth, bm.bmHeight, HH_TB_COUNT, sp->cw, sp->ch,
         GetRValue(sp->key), GetGValue(sp->key), GetBValue(sp->key));
    if (sp->cw != sp->ch)
        logw(L"[TB] 注意: #%d 每格不是正方形(%d x %d)", sp->id, sp->cw, sp->ch);
    return sp;
}

/* 取 which 号位图的第 idx 格, 等比缩放到 cx*cy 居中, 返回 32bpp DIB */
static HBITMAP hhicon_cell(int which, int idx, int cx, int cy, HDC hdc, COLORREF *outkey)
{
    HhStrip *sp;
    BITMAPINFO bi;
    void *bits = NULL;
    HBITMAP bmp;
    HDC m, sm;
    HGDIOBJ o, ob;
    int sx, dx, dw, dh, i, n, kw, kh;
    DWORD key, *px;
    int kr, kg, kb;

    sp = hh_strip(which);
    if (!sp) return NULL;
    if (idx < 0 || idx >= HH_TB_COUNT) return NULL;
    if (outkey) *outkey = sp->key;
    kw = sp->cw;
    kh = sp->ch;

    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = cx;
    bi.bmiHeader.biHeight = -cy;            /* 负数 = 顶向下 */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    bmp = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp) return NULL;

    kr = GetRValue(sp->key); kg = GetGValue(sp->key); kb = GetBValue(sp->key);
    key = ((DWORD)kr << 16) | ((DWORD)kg << 8) | kb;
    if (bits) {
        px = (DWORD *)bits;
        for (i = 0, n = cx * cy; i < n; i++) px[i] = key;
    }

    m = CreateCompatibleDC(hdc);
    if (!m) { DeleteObject(bmp); return NULL; }
    ob = SelectObject(m, bmp);
    /* 必须两个 DC: 把源位图选进同一个 DC 会把目标 DIB 换掉, 画出来是黑的 */
    sm = CreateCompatibleDC(hdc);
    if (!sm) { SelectObject(m, ob); DeleteDC(m); DeleteObject(bmp); return NULL; }

    /* 等比缩放居中 */
    if (kw * cy >= kh * cx) { dw = cx; dh = (kh * cx + kw / 2) / kw; }
    else                    { dh = cy; dw = (kw * cy + kh / 2) / kh; }
    if (dw > cx) dw = cx;
    if (dh > cy) dh = cy;
    dx = (cx - dw) / 2;
    sx = idx * kw;

    SetStretchBltMode(m, HALFTONE);
    SetBrushOrgEx(m, 0, 0, NULL);
    o = SelectObject(sm, sp->hbm);
    StretchBlt(m, dx, (cy - dh) / 2, dw, dh, sm, sx, 0, kw, kh, SRCCOPY);
    SelectObject(sm, o);
    DeleteDC(sm);
    SelectObject(m, ob);
    DeleteDC(m);

    /* 把接近透明色的过渡像素拧回纯色键, 顺便统计实心像素 */
    if (bits) {
        int opaque = 0;

        px = (DWORD *)bits;
        for (i = 0, n = cx * cy; i < n; i++) {
            DWORD c = px[i];
            int r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
            int d = (r > kr ? r - kr : kr - r) + (g > kg ? g - kg : kg - g) +
                    (b > kb ? b - kb : kb - b);
            if (d < 160) px[i] = key;
            else opaque++;
        }
        logw(L"[TB] #%d 第 %d 格 -> %dx%d, 实心像素 %d/%d", sp->id, idx, cx, cy, opaque, cx * cy);
        if (opaque * 50 < cx * cy)
            logw(L"[TB] 警告: #%d 第 %d 格几乎是空的, 索引可能取偏", sp->id, idx);
    }
    return bmp;
}

/* DIB section 里有 alpha 字节, 交给 ImageList 容易被解释成"全不透明黑";
 * 转成设备相关位图再 AddMasked, 走的是最老实的 色键+mask 路径。 */
static HBITMAP dib_to_ddb(HBITMAP dib, int cx, int cy, HDC hdc)
{
    HBITMAP ddb;
    HDC m1, m2;
    HGDIOBJ o1, o2;

    ddb = CreateCompatibleBitmap(hdc, cx, cy);
    if (!ddb) return NULL;
    m1 = CreateCompatibleDC(hdc);
    m2 = CreateCompatibleDC(hdc);
    if (!m1 || !m2) {
        if (m1) DeleteDC(m1);
        if (m2) DeleteDC(m2);
        DeleteObject(ddb);
        return NULL;
    }
    o1 = SelectObject(m1, dib);
    o2 = SelectObject(m2, ddb);
    BitBlt(m2, 0, 0, cx, cy, m1, 0, 0, SRCCOPY);
    SelectObject(m2, o2);
    SelectObject(m1, o1);
    DeleteDC(m2);
    DeleteDC(m1);
    return ddb;
}

/* 自己画一个字的图标(白底, 黑字), 白底当透明色 */
static HBITMAP glyph_cell(int cx, int cy, const WCHAR *txt, HDC hdc)
{
    HBITMAP bmp;
    HDC m;
    HGDIOBJ o, of;
    HFONT f;
    RECT rc;
    HBRUSH br;

    bmp = CreateCompatibleBitmap(hdc, cx, cy);
    if (!bmp) return NULL;
    m = CreateCompatibleDC(hdc);
    if (!m) { DeleteObject(bmp); return NULL; }
    o = SelectObject(m, bmp);

    rc.left = 0; rc.top = 0; rc.right = cx; rc.bottom = cy;
    br = CreateSolidBrush(ICON_TRANSPARENT);
    FillRect(m, &rc, br);
    DeleteObject(br);

    f = CreateFontW(-(cy - 3), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                    OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                    DEFAULT_PITCH, L"Microsoft YaHei");
    of = SelectObject(m, f);
    SetBkMode(m, TRANSPARENT);
    SetTextColor(m, RGB(0, 0, 0));
    DrawTextW(m, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(m, of);
    DeleteObject(f);
    SelectObject(m, o);
    DeleteDC(m);
    return bmp;
}

/* 建/取工具条的 image list, 并保证我们三张图在里面 */
/* 宿主 image list 里就已经有这 42 张图, 而且已经按当前 DPI 建好了。
 * 直接拿索引用: 零拷贝、尺寸天然对齐、悬停/禁用自动跟着原生按钮走。 */

/* ---------- 把图标列表画成对照表, 存成 bmp, 方便肉眼核对索引 ---------- */
static int bmp_save(const WCHAR *path, void *bits, int w, int h)
{
    BITMAPFILEHEADER fh;
    BITMAPINFOHEADER ih;
    DWORD stride, sz, wr;
    HANDLE ft;

    stride = (((DWORD)w * 3) + 3) & ~3u;
    sz = stride * (DWORD)h;
    ZeroMemory(&ih, sizeof(ih));
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = h;            /* 正数: 底向上, 正好是 DIB section 的内存顺序 */
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = sz;
    ZeroMemory(&fh, sizeof(fh));
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + sz;

    ft = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (ft == INVALID_HANDLE_VALUE) return 0;
    WriteFile(ft, &fh, sizeof(fh), &wr, NULL);
    WriteFile(ft, &ih, sizeof(ih), &wr, NULL);
    WriteFile(ft, bits, sz, &wr, NULL);
    CloseHandle(ft);
    return 1;
}

/* 对照表: 第1行 普通列表, 第2行 hot, 第3行 dis, 第4行 hhctrl #108 的 42 格
 * 每格下面标索引, 打开就能看出"哪个索引是哪张图"、hot 里那几张是不是黑的 */
static void icons_dump(HWND tb)
{
    static int done;
    WCHAR path[MAX_PATH], *p, num[8];
    HIMAGELIST ls[3];
    HhStrip *hs[2];
    int lx[3], ly[3], cn[3];
    int i, r, rows, boxW = 20, boxH = 34, W, H, nbmp = 0;
    BITMAPINFO bi;
    void *bits = NULL;
    HBITMAP cv;
    HDC sc, m, sm;
    HGDIOBJ o, os;
    HFONT fnt, of;

    if (done) return;
    done = 1;

    ls[0] = (HIMAGELIST)SendMessageW(tb, TB_GETIMAGELIST, 0, 0);
    ls[1] = (HIMAGELIST)SendMessageW(tb, TB_GETHOTIMAGELIST, 0, 0);
    ls[2] = (HIMAGELIST)SendMessageW(tb, TB_GETDISABLEDIMAGELIST, 0, 0);
    for (i = 0; i < 3; i++) {
        lx[i] = ly[i] = 16;
        cn[i] = 0;
        if (!ls[i]) continue;
        cn[i] = ImageList_GetImageCount(ls[i]);
        if (cn[i] > 64) cn[i] = 64;
        if (!ImageList_GetIconSize(ls[i], &lx[i], &ly[i])) { lx[i] = 16; ly[i] = 16; }
        if (lx[i] > boxW) boxW = lx[i];
        if (ly[i] + 16 > boxH) boxH = ly[i] + 16;
    }
    hs[0] = hh_strip(0);
    hs[1] = hh_strip(1);
    for (i = 0; i < 2; i++) {
        if (!hs[i]) continue;
        nbmp++;
        if (hs[i]->cw > boxW) boxW = hs[i]->cw;
        if (hs[i]->ch + 16 > boxH) boxH = hs[i]->ch + 16;
    }
    boxW += 14;
    rows = 3 + nbmp;
    W = 8 + HH_TB_COUNT * boxW;
    H = 8 + rows * boxH;

    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    bi.bmiHeader.biCompression = BI_RGB;
    cv = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!cv || !bits) return;

    sc = GetDC(NULL);
    m = CreateCompatibleDC(sc);
    o = SelectObject(m, cv);
    {
        RECT rc;
        HBRUSH b = CreateSolidBrush(RGB(255, 255, 255));
        rc.left = 0; rc.top = 0; rc.right = W; rc.bottom = H;
        FillRect(m, &rc, b);
        DeleteObject(b);
    }
    SetBkMode(m, TRANSPARENT);
    SetTextColor(m, RGB(0, 0, 0));
    fnt = CreateFontW(-11, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                      OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                      DEFAULT_PITCH, L"Arial");
    of = SelectObject(m, fnt);
    sm = CreateCompatibleDC(sc);

    for (r = 0; r < 3; r++) {
        if (!ls[r]) continue;
        for (i = 0; i < cn[r]; i++) {
            int x = 8 + i * boxW, y = 8 + r * boxH;
            RECT rc;
            ImageList_Draw(ls[r], i, m, x + (boxW - lx[r]) / 2, y, ILD_TRANSPARENT);
            wsprintfW(num, L"%d", i);
            rc.left = x; rc.top = y + ly[r] + 1; rc.right = x + boxW; rc.bottom = rc.top + 14;
            DrawTextW(m, num, -1, &rc, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
    }
    for (r = 0; r < 2; r++) {
        int y;
        if (!hs[r]) continue;
        y = 8 + (3 + (r == 0 ? 0 : (hs[0] ? 1 : 0))) * boxH;
        os = SelectObject(sm, hs[r]->hbm);
        for (i = 0; i < HH_TB_COUNT; i++) {
            int x = 8 + i * boxW;
            RECT rc;
            StretchBlt(m, x + (boxW - hs[r]->cw) / 2, y, hs[r]->cw, hs[r]->ch,
                       sm, i * hs[r]->cw, 0, hs[r]->cw, hs[r]->ch, SRCCOPY);
            wsprintfW(num, L"%d", i);
            rc.left = x; rc.top = y + hs[r]->ch + 1; rc.right = x + boxW; rc.bottom = rc.top + 14;
            DrawTextW(m, num, -1, &rc, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(sm, os);
    }
    DeleteDC(sm);
    SelectObject(m, of);
    DeleteObject(fnt);
    SelectObject(m, o);
    DeleteDC(m);
    ReleaseDC(NULL, sc);

    GetModuleFileNameW(g_hinst, path, MAX_PATH);
    p = wcsrchr(path, L'\\');
    if (p) { p[1] = 0; lstrcatW(path, L"ChmTrans-icons.bmp"); }
    logw(L"[TB] 对照表: %ls (%dx%d, 行: 普通/hot/dis/#512/#513) %ls", path, W, H,
         bmp_save(path, bits, W, H) ? L"已写" : L"写失败");
    DeleteObject(cv);
}

/* 把原生按钮的 iBitmap 打出来, 并且把我们三个按钮的最小宽高对齐它们 */
static void tb_fit_buttons(HWND tb)
{
    RECT r;
    int W, H, i, nb;

    nb = (int)(INT_PTR)SendMessageW(tb, TB_BUTTONCOUNT, 0, 0);
    for (i = 0; i < nb && i < 8; i++) {
        TBBUTTON t;
        WCHAR txt[64];
        LRESULT cch;

        ZeroMemory(&t, sizeof(t));
        ZeroMemory(txt, sizeof(txt));
        if (!SendMessageW(tb, TB_GETBUTTON, i, (LPARAM)&t)) continue;
        cch = SendMessageW(tb, TB_GETBUTTONTEXTW, (WPARAM)t.idCommand, 0);
        if (cch > 0 && cch < 64) {
            SendMessageW(tb, TB_GETBUTTONTEXTW, (WPARAM)t.idCommand, (LPARAM)txt);
            txt[cch] = 0;
        }
        logw(L"[TB] 原生按钮%d id=%d iBitmap=%d fsStyle=0x%04x text=%ls",
             i, (int)t.idCommand, (int)t.iBitmap, (unsigned)t.fsStyle, txt);
    }

    if (SendMessageW(tb, TB_GETITEMRECT, 0, (LPARAM)&r)) {
        W = r.right - r.left;
        H = r.bottom - r.top;
        if (W > 8 && W < 240 && H > 8 && H < 160) {
            SendMessageW(tb, TB_SETBUTTONWIDTH, 0, MAKELONG((WORD)W, (WORD)W));
            SendMessageW(tb, TB_SETBUTTONSIZE, 0, MAKELONG((WORD)W, (WORD)H));
            logw(L"[TB] 按钮最小尺寸对齐原生: %dx%d", W, H);
        }
    }
}

static int host_direct(HWND tb, Attach *a, HIMAGELIST il, int cx, int cy)
{
    const int idxtab[4] = {g_cfg.icoTrans, g_cfg.icoToggle, g_cfg.icoSet, g_cfg.icoTest};
    HIMAGELIST hot, dis;
    int n, i;

    n = ImageList_GetImageCount(il);
    if (n < HH_TB_COUNT) return 0;          /* 数量不够, 索引对不上, 别硬用 */

    hot = (HIMAGELIST)SendMessageW(tb, TB_GETHOTIMAGELIST, 0, 0);
    dis = (HIMAGELIST)SendMessageW(tb, TB_GETDISABLEDIMAGELIST, 0, 0);
    for (i = 0; i < 4; i++) {
        if (idxtab[i] >= n) return 0;
        a->img[i] = idxtab[i];
    }
    a->icx = cx;
    a->icy = cy;
    a->imgok = 1;
    logw(L"[TB] 直接用宿主 image list: %dx%d 共 %d 张, 取 %d/%d/%d/%d (hot %d 张, dis %d 张)",
         cx, cy, n, idxtab[0], idxtab[1], idxtab[2], idxtab[3],
         hot ? ImageList_GetImageCount(hot) : -1,
         dis ? ImageList_GetImageCount(dis) : -1);
    return 1;
}

static HIMAGELIST tb_images(HWND tb, Attach *a)
{
    HIMAGELIST il, hot, dis;
    HDC hdc;
    int cx = 16, cy = 16, i;
    static const WCHAR *glyph[4] = {L"\u8bd1", L"\u539f", L"\u8bbe", L"\u6d4b"};
    const int idxtab[4] = {g_cfg.icoTrans, g_cfg.icoToggle, g_cfg.icoSet, g_cfg.icoTest};

    il = (HIMAGELIST)SendMessageW(tb, TB_GETIMAGELIST, 0, 0);
    if (il) {
        if (!ImageList_GetIconSize(il, &cx, &cy)) { cx = 16; cy = 16; }
    } else {
        cx = 16; cy = 16;
        il = ImageList_Create(cx, cy, ILC_COLOR24 | ILC_MASK, 3, 3);
        if (!il) return NULL;
        SendMessageW(tb, TB_SETIMAGELIST, 0, (LPARAM)il);
        logw(L"[TB] 工具条本来没有 image list, 自己建了一个 %dx%d", cx, cy);
    }
    if (a->imgok && a->icx == cx && a->icy == cy) return il;

    /* 1) 首选: 直接复用宿主 image list 里那 42 张现成的图
     *    (零拷贝, 尺寸跟着当前 DPI, 悬停态与原生按钮共用同一张)
     * 2) 宿主列表对不上(数量 < 42)时, 才用用户自己的 ChmTransIcons.bmp
     * 3) 再否则去 hhctrl 资源 #108 里切格子, 最后自绘 */
    if (g_cfg.iconFromHost && host_direct(tb, a, il, cx, cy)) return il;

    hdc = GetDC(NULL);

    hot = (HIMAGELIST)SendMessageW(tb, TB_GETHOTIMAGELIST, 0, 0);
    dis = (HIMAGELIST)SendMessageW(tb, TB_GETDISABLEDIMAGELIST, 0, 0);
    /* 三个列表必须"张数一致、尺寸一致"才能往里追加, 否则我们算出来的 idx
     * 到了 hot/dis 里指向的是别的图(甚至越界), 悬停就会整块变黑。 */
    {
        int n0, n1, n2, ax = 0, ay = 0, bx = 0, by = 0;
        n0 = ImageList_GetImageCount(il);
        n1 = hot ? ImageList_GetImageCount(hot) : -1;
        n2 = dis ? ImageList_GetImageCount(dis) : -1;
        if (hot) ImageList_GetIconSize(hot, &ax, &ay);
        if (dis) ImageList_GetIconSize(dis, &bx, &by);
        logw(L"[TB] list: 普通 %d 张 %dx%d | hot %d 张 %dx%d | dis %d 张 %dx%d",
             n0, cx, cy, n1, ax, ay, n2, bx, by);
        if (hot && (n1 != n0 || ax != cx || ay != cy)) {
            logw(L"[TB] hot 列表不同步(%d vs %d, %dx%d vs %dx%d), 不加, 免得悬停画成黑块",
                 n1, n0, ax, ay, cx, cy);
            hot = NULL;
        }
        if (dis && (n2 != n0 || bx != cx || by != cy)) {
            logw(L"[TB] dis 列表不同步, 不加");
            dis = NULL;
        }
    }

    for (i = 0; i < 4; i++) {
        HBITMAP dib, bmp;
        COLORREF key = ICON_TRANSPARENT;
        const WCHAR *src = L"外部bmp";
        int idx, h1, h2;

        /* 普通态: #512 灰度(CHM 自己也是这张) */
        dib = strip_cell(cx, cy, i, hdc);
        if (!dib) {
            dib = hhicon_cell(0, idxtab[i], cx, cy, hdc, &key);
            src = L"#512灰度";
        }
        if (!dib) {
            dib = hhicon_cell(2, idxtab[i], cx, cy, hdc, &key);
            src = L"#108彩色";
        }
        if (!dib) {
            dib = glyph_cell(cx, cy, glyph[i], hdc);
            key = ICON_TRANSPARENT;
            src = L"自绘";
        }
        if (!dib) { a->imgok = 0; logw(L"[TB] 造图标失败"); ReleaseDC(NULL, hdc); return il; }

        bmp = dib_to_ddb(dib, cx, cy, hdc);
        DeleteObject(dib);
        if (!bmp) { a->imgok = 0; logw(L"[TB] 转 DDB 失败"); ReleaseDC(NULL, hdc); return il; }

        idx = ImageList_AddMasked(il, bmp, key);
        if (idx < 0) { idx = 0; logw(L"[TB] AddMasked 失败 %lu", (unsigned long)GetLastError()); }
        h2 = dis ? ImageList_AddMasked(dis, bmp, key) : -1;
        DeleteObject(bmp);

        /* 悬停态: #513 亮色. 用独立的色键和 DDB, 别和普通态混 */
        h1 = -1;
        if (hot) {
            COLORREF hkey = key;
            HBITMAP hdib = strip_cell(cx, cy, i, hdc);

            if (!hdib) hdib = hhicon_cell(1, idxtab[i], cx, cy, hdc, &hkey);
            if (hdib) {
                HBITMAP hddb = dib_to_ddb(hdib, cx, cy, hdc);
                DeleteObject(hdib);
                if (hddb) {
                    h1 = ImageList_AddMasked(hot, hddb, hkey);
                    DeleteObject(hddb);
                }
            }
            if (h1 < 0) logw(L"[TB] 悬停图标 %d 加不进去, 退回普通图", i);
        }
        logw(L"[TB] 图标 %d (%ls, 源序号 %d): idx=%d hot=%d dis=%d",
             i, src, (int)(i < 4 ? idxtab[i] : 0), idx, h1, h2);
        a->img[i] = idx;
    }
    ReleaseDC(NULL, hdc);
    a->icx = cx;
    a->icy = cy;
    a->imgok = 1;
    logw(L"[TB] 图标就绪 %dx%d", cx, cy);
    return il;
}


static void tb_add_all(Attach *a)
{
    HWND tb = a->hwndTB;
    TBBUTTON b[6];
    int added;
    DWORD ex;

    tb_fit_buttons(tb);
    if (!tb_images(tb, a)) logw(L"[TB] 没有 image list, 按钮只能纯文字");
    icons_dump(tb);

    /* 允许"图文混排": 我们只有文字, 没有位图 */
    ex = (DWORD)SendMessageW(tb, TB_GETEXTENDEDSTYLE, 0, 0);
    SendMessageW(tb, TB_SETEXTENDEDSTYLE, 0, ex | TBSTYLE_EX_MIXEDBUTTONS);
    SendMessageW(tb, TB_SETMAXTEXTROWS, 1, 0);

    ZeroMemory(b, sizeof(b));
    b[0].iBitmap   = I_IMAGENONE;
    b[0].idCommand = IDB_SEP;
    b[0].fsState   = TBSTATE_ENABLED;
    b[0].fsStyle   = BTNS_SEP;
    b[0].iString   = -1;

    b[1].iBitmap   = a->imgok ? a->img[0] : I_IMAGENONE;
    b[1].idCommand = IDB_TRANSLATE;
    b[1].fsState   = TBSTATE_ENABLED;
    b[1].fsStyle   = BTNS_BUTTON | BTNS_AUTOSIZE | BTNS_SHOWTEXT;
    b[1].iString   = (INT_PTR)L"\u7ffb\u8bd1(&T)";

    b[2].iBitmap   = a->imgok ? a->img[1] : I_IMAGENONE;
    b[2].idCommand = IDB_TOGGLE;
    b[2].fsState   = TBSTATE_ENABLED;
    b[2].fsStyle   = BTNS_BUTTON | BTNS_AUTOSIZE | BTNS_SHOWTEXT;
    b[2].iString   = (INT_PTR)L"\u539f/\u8bd1(&R)";

    b[3].iBitmap   = a->imgok ? a->img[2] : I_IMAGENONE;
    b[3].idCommand = IDB_SETTINGS;
    b[3].fsState   = TBSTATE_ENABLED;
    b[3].fsStyle   = BTNS_BUTTON | BTNS_AUTOSIZE | BTNS_SHOWTEXT;
    b[3].iString   = (INT_PTR)L"\u8bbe\u7f6e(&S)";

    /* 三个功能按钮后面再来一条竖线, 然后放"测试" */
    b[4].iBitmap   = I_IMAGENONE;
    b[4].idCommand = IDB_SEP2;
    b[4].fsState   = TBSTATE_ENABLED;
    b[4].fsStyle   = BTNS_SEP;
    b[4].iString   = -1;

    b[5].iBitmap   = a->imgok ? a->img[3] : I_IMAGENONE;
    b[5].idCommand = IDB_TEST;
    b[5].fsState   = TBSTATE_ENABLED;
    b[5].fsStyle   = BTNS_BUTTON | BTNS_AUTOSIZE | BTNS_SHOWTEXT;
    b[5].iString   = (INT_PTR)L"\u6d4b\u8bd5(&Z)";

    added = (int)(INT_PTR)SendMessageW(tb, TB_ADDBUTTONSW, 6, (LPARAM)b);
    logw(L"[TB] tb=%p 加按钮 added=%d 原按钮数=%d",
         (void *)tb, added, (int)(INT_PTR)SendMessageW(tb, TB_BUTTONCOUNT, 0, 0) - added);
    {
        int nb = (int)(INT_PTR)SendMessageW(tb, TB_BUTTONCOUNT, 0, 0), k;
        RECT r0, rn;
        if (nb >= 4 && SendMessageW(tb, TB_GETITEMRECT, 0, (LPARAM)&r0))
            logw(L"[TB] 原生按钮尺寸 %dx%d", r0.right - r0.left, r0.bottom - r0.top);
        for (k = nb - 4; k < nb; k++) {
            if (k < 0 || !SendMessageW(tb, TB_GETITEMRECT, k, (LPARAM)&rn)) continue;
            logw(L"[TB] 我们的按钮%d: x=%d w=%d h=%d", k - (nb - 4),
                 rn.left, rn.right - rn.left, rn.bottom - rn.top);
        }
    }

    /* 我们的按钮可能露在工具条控制区外: 量一下, 只增不减 */
    {
        RECT rc, ir;
        int n;

        GetClientRect(tb, &rc);
        n = tb_index(tb, IDB_TEST);   /* 量最后一个按钮 */
        if (n >= 0 && SendMessageW(tb, TB_GETITEMRECT, (WPARAM)n, (LPARAM)&ir)) {
            if (ir.right > rc.right) {
                int grow = ir.right - rc.right + 6;
                GetWindowRect(tb, &ir);
                SetWindowPos(tb, NULL, 0, 0,
                             (ir.right - ir.left) + grow, ir.bottom - ir.top,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                logw(L"[TB] 工具条太窄, 向右加宽 %d px", grow);
            }
        }
    }
}

static void tb_del_all(Attach *a)
{
    HWND tb = a->hwndTB;

    if (!tb || !IsWindow(tb)) return;
    {
        int ids[6], i, idx;
        ids[0] = IDB_TEST; ids[1] = IDB_SEP2; ids[2] = IDB_SETTINGS;
        ids[3] = IDB_TOGGLE; ids[4] = IDB_TRANSLATE; ids[5] = IDB_SEP;
        for (i = 0; i < 6; i++) {
            idx = tb_index(tb, ids[i]);
            if (idx >= 0) SendMessageW(tb, TB_DELETEBUTTON, (WPARAM)idx, 0);
        }
    }

}

/* ---------------- 子类化工具条的父窗口, 只拦我们那三个 id ----------------
 *
 * 不用 TB_SETPARENT: 那个会把整条工具条的通知都改道, 宿主自己的
 * 后退/前进/主页 按钮就失灵了。这里只挂一个瘦过程的钩子, 认不出的一律
 * CallWindowProc 原样转发, 宿主行为不受影响。
 */

static Attach *att_by_hh(HWND h)
{
    int i;

    for (i = 0; i < g_natt; i++)
        if (g_att[i] && g_att[i]->hh == h) return g_att[i];
    return NULL;
}

static int cmd_dispatch(Attach *a, int id)
{
    switch (id) {
    case IDB_TRANSLATE: act_translate(a); return 1;
    case IDB_TOGGLE:    act_toggle(a);    return 1;
    case IDB_SETTINGS:  settings_show(a->hh); return 1;
    case IDB_TEST:      act_net_test(a);  return 1;
    }
    return 0;
}

static LRESULT CALLBACK sub_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    Attach *a = att_by_hh(h);
    WNDPROC old = a ? a->oldproc : NULL;

    /* 让 hh 的界面线程替我们碰 DOM (mshtml 对象只能在自己线程里用) */
    if (m == WM_TR_DOM) return dom_ui_dispatch(w, l);

    /* 自检线程把结果文字 malloc 出来丢过来, 这里弹窗并释放 */
    if (m == WM_TR_TESTMSG) {
        WCHAR *msg = (WCHAR *)l;
        if (msg) {
            MessageBoxW(h, msg, APP_NAME L" - 自检", MB_ICONINFORMATION | MB_OK);
            free(msg);
        }
        return 0;
    }

    if (a && m == WM_COMMAND && HIWORD(w) == 0) {
        if (cmd_dispatch(a, (int)LOWORD(w))) return 0;
    }
    if (old && old != sub_proc) return CallWindowProcW(old, h, m, w, l);
    return DefWindowProcW(h, m, w, l);
}

static void sub_hook(Attach *a)
{
    HWND target;

    if (!a || !a->hwndTB) return;
    target = GetParent(a->hwndTB);
    if (!target || !IsWindow(target)) return;
    if (a->hsub == target && a->oldproc) return;          /* 已经挂过 */
    a->oldproc = (WNDPROC)SetWindowLongPtrW(target, GWLP_WNDPROC, (LONG_PTR)sub_proc);
    a->hsub = target;
    logw(L"[TB] 子类化通知父窗口 %p, 原过程 %p", (void *)target, (void *)a->oldproc);
}

static void sub_unhook(Attach *a)
{
    if (!a || !a->hsub || !a->oldproc) return;
    if (!IsWindow(a->hsub)) { a->hsub = NULL; a->oldproc = NULL; return; }
    if ((WNDPROC)GetWindowLongPtrW(a->hsub, GWLP_WNDPROC) == sub_proc)
        SetWindowLongPtrW(a->hsub, GWLP_WNDPROC, (LONG_PTR)a->oldproc);
    a->hsub = NULL;
    a->oldproc = NULL;
}

/* ---------------- 对外接口(名字沿用, 内部已换成工具栏按钮) ---------------- */

void bar_register(void)
{
    WNDCLASSEXW wc;

    ensure_ui_res();
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = sink_proc;
    wc.hInstance = g_hinst;
    wc.lpszClassName = SINK_CLASS;
    RegisterClassExW(&wc);
}

HWND bar_create(Attach *a)
{
    HWND sink;

    if (!a || !a->hh || !IsWindow(a->hh)) return NULL;

    /* 不建可见窗口了, 只要一个隐藏的消息接收者 */
    sink = CreateWindowExW(0, SINK_CLASS, L"", 0, 0, 0, 0, 0,
                           HWND_MESSAGE, NULL, g_hinst, a);
    if (!sink) {
        logw(L"[TB] 建消息窗失败 err=%lu", (unsigned long)GetLastError());
        return NULL;
    }
    a->bar = sink;

    if (!a->hwndTB || !IsWindow(a->hwndTB))
        a->hwndTB = find_child_cls(a->hh, L"ToolbarWindow32");
    if (a->hwndTB) {
        sub_hook(a);
        tb_add_all(a);
    } else {
        logw(L"[TB] hh=%p 下没找到 ToolbarWindow32", (void *)a->hh);
    }

    return sink;
}

/* 每 400ms 一拍: 工具条被宿主重建/我们按钮被清掉时补回来 */
void bar_layout(Attach *a)
{
    if (!a) return;
    if (!a->hwndTB || !IsWindow(a->hwndTB)) {
        a->hwndTB = find_child_cls(a->hh, L"ToolbarWindow32");
        if (!a->hwndTB) return;
    }
    if (tb_index(a->hwndTB, IDB_TRANSLATE) < 0 || tb_index(a->hwndTB, IDB_TEST) < 0) {
        logw(L"[TB] 按钮不在了(翻译=%d 测试=%d), 重新加",
             tb_index(a->hwndTB, IDB_TRANSLATE), tb_index(a->hwndTB, IDB_TEST));
        sub_hook(a);
        tb_add_all(a);
    } else if (a->hsub != GetParent(a->hwndTB)) {
        sub_hook(a);      /* 宿主换了工具条/容器 */
    } else if (a->imgok) {
        /* 拖动到另一个 DPI 的显示器时, 图标尺寸会变, 旧索引就糊了: 重建 */
        HIMAGELIST il = (HIMAGELIST)SendMessageW(a->hwndTB, TB_GETIMAGELIST, 0, 0);
        int cx = 0, cy = 0;

        if (il && ImageList_GetIconSize(il, &cx, &cy) &&
            (cx != a->icx || cy != a->icy)) {
            logw(L"[TB] 图标尺寸变了 %dx%d -> %dx%d, 重建按钮", a->icx, a->icy, cx, cy);
            tb_del_all(a);
            tb_add_all(a);
        }
    }
}

void bar_setstate(Attach *a, const WCHAR *txt)
{
    if (!a || !a->hwndTB || !IsWindow(a->hwndTB)) return;
    tb_settext(a->hwndTB, IDB_TOGGLE, txt);
}

void bar_destroy(Attach *a)
{
    if (!a) return;
    tb_del_all(a);
    sub_unhook(a);
    if (a->bar && IsWindow(a->bar)) DestroyWindow(a->bar);
    a->bar = NULL;
}

/* ---------------- 菜单(右键用不上了, 用托盘/设置里改也不合适, 统一走设置窗) ---------------- */

/* ---------------- 设置窗口 ---------------- */

#define ID_S_OK     3001
#define ID_S_CANCEL 3002
#define ID_S_TEST   3003
#define ID_S_CLR    3004
#define E_MODE      3010
#define E_SRC       3011
#define E_DST       3012
#define E_OURL      3013
#define E_OKEY      3014
#define E_AURL      3015
#define E_AKEY      3016
#define E_AMODEL    3017
#define E_APROMPT   3018
#define E_HDRS      3019
#define E_LOG       3020
#define E_PROXY     3021

static HWND s_win;

static void mk_lbl(HWND p, const WCHAR *t, int x, int y, int w)
{
    HWND h = CreateWindowExW(0, L"STATIC", t, WS_CHILD | WS_VISIBLE | SS_LEFT,
                             x, y + 3, w, 18, p, NULL, g_hinst, NULL);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
}

static HWND mk_ed(HWND p, int id, int x, int y, int w, int hgt, DWORD extra)
{
    HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extra,
                             x, y, w, hgt, p, (HMENU)(INT_PTR)id, g_hinst, NULL);
    SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE);
    return h;
}

static void read_ctrls(HWND h)
{
    WCHAR b[1024];

    {
        int sel = (int)SendDlgItemMessageW(h, E_MODE, CB_GETCURSEL, 0, 0);
        g_cfg.mode = (sel == 1) ? 1 : (sel == 2 ? 3 : 0);
    }
    GetDlgItemTextW(h, E_SRC, g_cfg.src, 32);
    GetDlgItemTextW(h, E_DST, g_cfg.dst, 32);
    GetDlgItemTextW(h, E_OURL, g_cfg.onlineUrl, 1024);
    GetDlgItemTextW(h, E_OKEY, g_cfg.outKey, 64);
    GetDlgItemTextW(h, E_AURL, g_cfg.aiUrl, 1024);
    GetDlgItemTextW(h, E_AKEY, g_cfg.aiKey, 256);
    GetDlgItemTextW(h, E_AMODEL, g_cfg.aiModel, 64);
    GetDlgItemTextW(h, E_APROMPT, g_cfg.aiPrompt, 1024);
    /* 多行框里的换行换成 |, 便于存放多条 */
    GetDlgItemTextW(h, E_HDRS, b, 512);
    {
        int i;
        for (i = 0; b[i]; i++) if (b[i] == L'\r' || b[i] == L'\n') b[i] = L'|';
        lstrcpynW(g_cfg.headers, b, 512);
    }
    GetDlgItemTextW(h, E_PROXY, g_cfg.proxy, 256);
    g_cfg.logOn = (int)SendDlgItemMessageW(h, E_LOG, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
    if (!g_cfg.src[0]) lstrcpynW(g_cfg.src, L"en", 32);
    if (!g_cfg.dst[0]) lstrcpynW(g_cfg.dst, L"zh-CN", 32);
}

static LRESULT CALLBACK cfg_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE: {
        HWND c;
        WCHAR b[1024];
        int i;

        mk_lbl(h, L"翻译通道", 12, 16, 70);
        c = CreateWindowExW(WS_EX_CLIENTEDGE, L"COMBOBOX", L"",
                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                            90, 12, 210, 120, h, (HMENU)(INT_PTR)E_MODE, g_hinst, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"在线翻译接口 (GET, 免费可用)");
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"AI 接口 (OpenAI 兼容 chat/completions)");
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"在线接口 + mbedTLS 直连 (不依赖系统 TLS)");
        SendMessageW(c, CB_SETCURSEL,
                     g_cfg.mode == 1 ? 1 : (g_cfg.mode == 3 ? 2 : 0), 0);

        mk_lbl(h, L"源语言", 12, 48, 70);
        mk_ed(h, E_SRC, 90, 44, 90, 22, 0);
        SetDlgItemTextW(h, E_SRC, g_cfg.src);
        mk_lbl(h, L"目标语言", 200, 48, 70);
        mk_ed(h, E_DST, 274, 44, 90, 22, 0);
        SetDlgItemTextW(h, E_DST, g_cfg.dst);

        mk_lbl(h, L"在线接口 URL", 12, 84, 76);
        mk_ed(h, E_OURL, 90, 80, 450, 22, 0);
        SetDlgItemTextW(h, E_OURL, g_cfg.onlineUrl);
        mk_lbl(h, L"(用 {text} {from} {to} 占位)", 90, 106, 470);

        mk_lbl(h, L"返回字段名", 12, 134, 76);
        mk_ed(h, E_OKEY, 90, 130, 180, 22, 0);
        SetDlgItemTextW(h, E_OKEY, g_cfg.outKey);

        mk_lbl(h, L"AI 接口 URL", 12, 166, 76);
        mk_ed(h, E_AURL, 90, 162, 450, 22, 0);
        SetDlgItemTextW(h, E_AURL, g_cfg.aiUrl);

        mk_lbl(h, L"API Key", 12, 198, 76);
        mk_ed(h, E_AKEY, 90, 194, 450, 22, ES_PASSWORD);
        SetDlgItemTextW(h, E_AKEY, g_cfg.aiKey);

        mk_lbl(h, L"模型", 12, 230, 76);
        mk_ed(h, E_AMODEL, 90, 226, 180, 22, 0);
        SetDlgItemTextW(h, E_AMODEL, g_cfg.aiModel);

        mk_lbl(h, L"AI 提示词", 12, 262, 76);
        mk_ed(h, E_APROMPT, 90, 258, 450, 60, ES_MULTILINE | WS_VSCROLL);
        SetDlgItemTextW(h, E_APROMPT, g_cfg.aiPrompt);

        mk_lbl(h, L"额外请求头", 12, 330, 76);
        lstrcpynW(b, g_cfg.headers, 512);
        for (i = 0; b[i]; i++) if (b[i] == L'|') b[i] = L'\r';
        mk_ed(h, E_HDRS, 90, 326, 450, 52, ES_MULTILINE | WS_VSCROLL);
        SetDlgItemTextW(h, E_HDRS, b);
        mk_lbl(h, L"(每行一条, 如 Authorization: Bearer xxx)", 90, 384, 470);

        mk_lbl(h, L"代理(可选)", 12, 412, 76);
        mk_ed(h, E_PROXY, 90, 408, 260, 22, 0);
        SetDlgItemTextW(h, E_PROXY, g_cfg.proxy);
        mk_lbl(h, L"(host:port, 留空则用系统/IE 的)", 356, 412, 200);

        c = CreateWindowExW(0, L"BUTTON", L"输出调试日志 (ChmTransDll.log)",
                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                            90, 438, 300, 22, h, (HMENU)(INT_PTR)E_LOG, g_hinst, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
        SendMessageW(c, BM_SETCHECK, g_cfg.logOn ? BST_CHECKED : BST_UNCHECKED, 0);

        mkbtn_at(h, L"清除缓存", ID_S_CLR, 12, 466, 74, 24);
        mkbtn_at(h, L"测试", ID_S_TEST, 300, 466, 60, 24);
        mkbtn_at(h, L"保存", ID_S_OK, 380, 466, 60, 24);
        mkbtn_at(h, L"取消", ID_S_CANCEL, 460, 466, 80, 24);
        return 0;
    }
    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(h, &rc);
        FillRect((HDC)w, &rc, g_bg);
        return 1;
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)w, TRANSPARENT);
        return (LRESULT)g_bg;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_S_OK:
            read_ctrls(h);
            cfg_save();
            g_log_on = g_cfg.logOn;      /* 立刻生效, 不用重启 */
            logw(L"[C] 设置已保存: 日志=%d 代理=%ls", g_cfg.logOn,
                 g_cfg.proxy[0] ? g_cfg.proxy : L"(系统)");
            DestroyWindow(h);
            return 0;
        case ID_S_TEST: {
            WCHAR buf[2048], err[512];
            read_ctrls(h);
            SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_WAIT));
            if (tr_text(g_cfg.src, g_cfg.dst,
                        L"Hello, world. This is a test sentence for translation.",
                        buf, 2048, err, 512))
                MessageBoxW(h, buf, L"测试成功", MB_ICONINFORMATION);
            else
                MessageBoxW(h, err, L"测试失败", MB_ICONERROR);
            SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
            return 0;
        }
        case ID_S_CLR:
            dc_clear();
            MessageBoxW(h, L"内存缓存已清空, 这本书的本地缓存文件也已删除(如果有)。",
                        APP_NAME, MB_ICONINFORMATION);
            return 0;
        case ID_S_CANCEL:
            DestroyWindow(h);
            return 0;
        case IDCANCEL:
            DestroyWindow(h);
            return 0;
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        s_win = NULL;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}


/* ---------------- 设置窗的图标: 跟宿主(被注入的那个阅读器)一致 ----------------
 *
 * 取的顺序:
 *   1) 宿主窗口自己的 WM_GETICON(大/小/小2)
 *   2) 宿主窗口类的 GCLP_HICON / GCLP_HICONSM
 *   3) 这本书(.chm)自己的文件图标 —— CHM 查看器的标题栏用的就是这个
 *   4) 都没有才退回系统默认
 * 拿到的图标进程活着就一直用, 不销毁(也就两个, 不值得管引用计数)。
 */
static HICON s_ibig, s_ismall;
static BOOL  s_icon_tried;

/* 宿主进程自己的 exe 图标(hh.exe 那个"帮助"图标): 页还没打开时也能拿到 */
static void exe_icon(HWND owner, HICON *big, HICON *sm)
{
    DWORD pid = 0, n = MAX_PATH;
    HANDLE hp;
    WCHAR path[MAX_PATH];
    SHFILEINFOW fi;

    *big = NULL;
    *sm = NULL;
    if (!owner || !IsWindow(owner)) return;
    GetWindowThreadProcessId(owner, &pid);
    if (!pid) return;
    hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) { logw(L"[U] 打不开宿主进程 %lu: %lu", (unsigned long)pid, (unsigned long)GetLastError()); return; }
    path[0] = 0;
    if (!QueryFullProcessImageNameW(hp, 0, path, &n)) path[0] = 0;
    CloseHandle(hp);
    if (!path[0]) return;

    ZeroMemory(&fi, sizeof(fi));
    if (SHGetFileInfoW(path, 0, &fi, sizeof(fi), SHGFI_ICON | SHGFI_LARGEICON) && fi.hIcon)
        *big = fi.hIcon;
    ZeroMemory(&fi, sizeof(fi));
    if (SHGetFileInfoW(path, 0, &fi, sizeof(fi), SHGFI_ICON | SHGFI_SMALLICON) && fi.hIcon)
        *sm = fi.hIcon;
    logw(L"[U] 宿主 exe: %ls (大图标 %p 小图标 %p)", path, (void *)*big, (void *)*sm);
}

static void host_icons(HWND owner, HICON *big, HICON *sm)
{
    HICON b = NULL, s2 = NULL;
    Attach *a;
    const WCHAR *from = L"无";

    *big = NULL;
    *sm = NULL;
    if (s_icon_tried) { *big = s_ibig; *sm = s_ismall; return; }

    if (owner && IsWindow(owner)) {
        b  = (HICON)SendMessageW(owner, WM_GETICON, ICON_BIG, 0);
        s2 = (HICON)SendMessageW(owner, WM_GETICON, ICON_SMALL, 0);
        if (!b)  b  = (HICON)SendMessageW(owner, WM_GETICON, ICON_SMALL2, 0);
        if (!b)  b  = (HICON)GetClassLongPtrW(owner, GCLP_HICON);
        if (!s2) s2 = (HICON)GetClassLongPtrW(owner, GCLP_HICONSM);
        if (b || s2) from = L"宿主窗口";
    }

    a = att_by_hh(owner);
    if ((!b || !s2) && a && a->chm[0]) {
        SHFILEINFOW fi;

        ZeroMemory(&fi, sizeof(fi));
        if (SHGetFileInfoW(a->chm, 0, &fi, sizeof(fi), SHGFI_ICON | SHGFI_LARGEICON) && fi.hIcon) {
            if (!b) b = fi.hIcon; else DestroyIcon(fi.hIcon);
        }
        ZeroMemory(&fi, sizeof(fi));
        if (SHGetFileInfoW(a->chm, 0, &fi, sizeof(fi), SHGFI_ICON | SHGFI_SMALLICON) && fi.hIcon) {
            if (!s2) s2 = fi.hIcon; else DestroyIcon(fi.hIcon);
        }
        if (b || s2) from = L"CHM 文件图标";
    } else if ((!b || !s2) && !(a && a->chm[0])) {
        logw(L"[U] 还不知道 .chm 路径(页还没取过 URL), 先试宿主 exe 的图标");
    }

    if (!b || !s2) {
        HICON eb = NULL, es = NULL;

        exe_icon(owner, &eb, &es);
        if (!b && eb) { b = eb; from = L"宿主 exe 图标"; }
        else if (eb) DestroyIcon(eb);
        if (!s2 && es) { s2 = es; from = L"宿主 exe 图标"; }
        else if (es) DestroyIcon(es);
    }

    if (!b && s2) b = s2;
    if (!s2 && b) s2 = b;

    s_ibig = b;
    s_ismall = s2;
    s_icon_tried = (b != NULL);    /* 没拿到就下次再试(那时候可能已经知道 chm 路径) */
    *big = b;
    *sm = s2;
    logw(L"[U] 设置窗图标: 大=%p 小=%p, 来源=%ls, chm=%ls",
         (void *)b, (void *)s2, from, (a && a->chm[0]) ? a->chm : L"(未知)");
}

static void cfg_set_icons(HWND w, HWND owner)
{
    HICON ib = NULL, is = NULL;

    if (!w || !IsWindow(w)) return;
    host_icons(owner, &ib, &is);
    if (ib) SendMessageW(w, WM_SETICON, ICON_BIG, (LPARAM)ib);
    if (is) SendMessageW(w, WM_SETICON, ICON_SMALL, (LPARAM)is);
}

void cfg_register(void)
{
    WNDCLASSEXW wc;

    ensure_ui_res();
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = cfg_proc;
    wc.hInstance = g_hinst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = NULL;          /* 具体窗口创建后按宿主/CHM 的图标设 */
    wc.hIconSm = NULL;
    wc.hbrBackground = g_bg;
    wc.lpszClassName = CFG_CLASS;
    RegisterClassExW(&wc);
}

void settings_show(HWND owner)
{
    int w = 578, h = 545;
    int x, y, aw, ah;
    RECT wa;
    HMONITOR mon;
    MONITORINFO mi;
    HWND refw;

    if (s_win && IsWindow(s_win)) {
        cfg_set_icons(s_win, owner && IsWindow(owner) ? owner : GetParent(s_win));
        ShowWindow(s_win, SW_SHOW);
        SetForegroundWindow(s_win);
        return;
    }

    /* 注入到别人进程里, 不做模态循环、也不禁用宿主窗口:
     * 设置窗只是 owner 的一个弹出窗口, 关掉就没了, 不会卡住阅读器。 */
    refw = (owner && IsWindow(owner)) ? owner : GetForegroundWindow();
    mon = MonitorFromWindow(refw, MONITOR_DEFAULTTONEAREST);
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;
    else SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);

    aw = wa.right - wa.left;
    ah = wa.bottom - wa.top;
    if (w > aw - 32) w = aw - 32;
    if (h > ah - 32) h = ah - 32;
    x = wa.left + (aw - w) / 2;
    y = wa.top + (ah - h) / 2;

    s_win = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOOLWINDOW,
                            CFG_CLASS, L"\u7ffb\u8bd1\u8bbe\u7f6e - ChmTrans",
                            WS_POPUP | WS_CAPTION | WS_SYSMENU,
                            x, y, w, h, refw, NULL, g_hinst, NULL);
    if (!s_win) return;
    cfg_set_icons(s_win, refw);
    ShowWindow(s_win, SW_SHOW);
    SetForegroundWindow(s_win);
}
