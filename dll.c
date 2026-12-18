/* dll.c -- 注入到阅读器进程里的主体
 *
 * 生命周期:
 *   DllMain(PROCESS_ATTACH) -> 起一条工作线程
 *   工作线程: CoInitializeEx(STA) -> 读配置 -> 注册窗口类
 *             -> SetTimer(400ms) 扫描本进程里的 "HH Parent"
 *             -> 每个框架窗口贴一条子窗口工具条, 并保持位置
 *
 * 和路线 1 比, 这里没有任何跨进程东西:
 *   - 文档对象是真对象, IHTMLDocument2 一定拿得到
 *   - 工具条是 HH Parent 的子窗口, 不用置顶/贴靠/z 序
 */
#include "common.h"

Config    g_cfg;
HINSTANCE g_hinst;
Attach   *g_att[MAX_ATTACH];
int       g_natt;

static DWORD g_tid;
static HANDLE g_thr;
static CRITICAL_SECTION g_lk;      /* 日志锁: 工作线程/界面线程都会写 */
static BOOL g_lk_ok;

/* ---------------- 日志 (DLL 同目录 ChmTransDll.log, UTF-8) ---------------- */

static void w2u(const WCHAR *s, char *out, int cch)
{
    int n;

    n = WideCharToMultiByte(CP_UTF8, 0, s, -1, out, cch - 1, NULL, NULL);
    if (n <= 0) { if (cch > 0) out[0] = 0; return; }
    out[n] = 0;
}

static void log_path(WCHAR *p, int cch)
{
    WCHAR *s;

    GetModuleFileNameW(g_hinst, p, cch);
    s = wcsrchr(p, L'\\');
    if (s) s[1] = 0;
    lstrcatW(p, L"ChmTransDll.log");
}

int g_log_on = 1;      /* 设置里的"输出日志"勾选状态; cfg_load 会按 INI 覆盖 */

/* v20.3: 日志句柄常驻。
 * 以前每写一行都是 CreateFileW + GetFileSize + SetFilePointer + WriteFile +
 * CloseHandle 五个系统调用, 而且都在锁里。翻 300 段时一行日志至少 6~8 条,
 * 也就是 2000 多次开关文件 —— 机关机器的杀毒软件对每次 CreateFile 都要插一脚,
 * 单这一项就能吃掉好几秒。现在只开一次, 之后纯 WriteFile; 文件指针天然在末尾。 */
static HANDLE g_log_f = INVALID_HANDLE_VALUE;
static DWORD  g_log_sz;

void log_close(void)
{
    if (g_log_f != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_log_f);
        CloseHandle(g_log_f);
        g_log_f = INVALID_HANDLE_VALUE;
        g_log_sz = 0;
    }
}

void logw(const WCHAR *fmt, ...)
{
    WCHAR buf[2048], path[MAX_PATH];
    char u8[4096];
    DWORD wr, n;
    va_list ap;

    if (!g_log_on) return;          /* 用户在设置里关掉了日志 */

    va_start(ap, fmt);
    vswprintf(buf, 2048, fmt, ap);
    va_end(ap);

    if (g_lk_ok) EnterCriticalSection(&g_lk);
    w2u(buf, u8, 4096);
    lstrcatA(u8, "\r\n");
    n = (DWORD)lstrlenA(u8);

    /* 超过 512KB 就重开一个(先关掉旧的, 否则共享写句柄会让 CREATE_ALWAYS 失败) */
    if (g_log_f != INVALID_HANDLE_VALUE && g_log_sz > 512 * 1024) {
        CloseHandle(g_log_f);
        g_log_f = INVALID_HANDLE_VALUE;
    }

    if (g_log_f == INVALID_HANDLE_VALUE) {
        DWORD sz;
        log_path(path, MAX_PATH);
        g_log_f = CreateFileW(path, GENERIC_WRITE | FILE_READ_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_log_f == INVALID_HANDLE_VALUE) {
            if (g_lk_ok) LeaveCriticalSection(&g_lk);
            return;
        }
        sz = GetFileSize(g_log_f, NULL);
        if (sz == INVALID_FILE_SIZE || sz > 512 * 1024) {
            CloseHandle(g_log_f);
            g_log_f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (g_log_f == INVALID_HANDLE_VALUE) {
                if (g_lk_ok) LeaveCriticalSection(&g_lk);
                return;
            }
            sz = 0;
        }
        SetFilePointer(g_log_f, 0, NULL, FILE_END);
        g_log_sz = (sz == INVALID_FILE_SIZE) ? 0 : sz;
    }

    if (WriteFile(g_log_f, u8, n, &wr, NULL))
        g_log_sz += wr;
    else {
        /* 文件被删/被占用: 关掉, 下一行重新开 */
        CloseHandle(g_log_f);
        g_log_f = INVALID_HANDLE_VALUE;
        g_log_sz = 0;
    }
    if (g_lk_ok) LeaveCriticalSection(&g_lk);
}

/* ---------------- 附加 / 脱离 ---------------- */

static Attach *att_find(HWND hh)
{
    int i;

    for (i = 0; i < g_natt; i++) if (g_att[i]->hh == hh) return g_att[i];
    return NULL;
}

static HWND find_child_cls(HWND p, const WCHAR *cls)
{
    HWND r = NULL;

    if (!p) return NULL;
    r = FindWindowExW(p, NULL, cls, NULL);
    return r;
}

/* hh.exe 的命令行形如:  "C:\Windows\hh.exe" "D:\doc\book.chm::/page.htm"
 * 页面还没打开/还没翻译时, 这是唯一能提前知道"这本书在哪"的线索,
 * 拿到它就能提前挂上本地缓存, 设置窗也能用书的图标。
 */
void chm_from_cmdline(WCHAR *out, int cch)
{
    const WCHAR *p, *q, *end;
    WCHAR buf[1024];

    if (!out || cch <= 0) return;
    out[0] = 0;
    lstrcpynW(buf, GetCommandLineW(), 1024);
    p = buf;
    while (*p) {
        while (*p == L' ' || *p == L'\t' || *p == L'"') p++;
        if (!*p) break;
        if (*p == L'"') {
            q = p + 1;
            end = wcschr(q, L'"');
            if (!end) end = q + lstrlenW(q);
        } else {
            q = p;
            end = q;
            while (*end && *end != L' ' && *end != L'\t') end++;
        }
        if ((int)(end - q) > 4 &&
            _wcsnicmp(end - 4, L".chm", 4) == 0) {
            int n = (int)(end - q);
            if (n >= cch) n = cch - 1;
            memcpy(out, q, (size_t)n * sizeof(WCHAR));
            out[n] = 0;
            return;
        }
        /* "book.chm::/page.htm" 这种, 取到 :: 之前 */
        {
            const WCHAR *cc = q;

            while (cc < end - 4) {
                if (_wcsnicmp(cc, L".chm::", 6) == 0) {
                    int n = (int)(cc + 4 - q);
                    if (n >= cch) n = cch - 1;
                    memcpy(out, q, (size_t)n * sizeof(WCHAR));
                    out[n] = 0;
                    return;
                }
                cc++;
            }
        }
        p = end;
    }
}

static void attach_add(HWND hh)
{
    Attach *a;
    WCHAR cls[64];

    if (g_natt >= MAX_ATTACH) return;
    a = (Attach *)calloc(1, sizeof(Attach));
    if (!a) return;
    a->hh = hh;
    a->hwndIE = dom_find_ie(hh);
    a->hwndTB = find_child_cls(hh, L"ToolbarWindow32");
    a->state = 0;
    chm_from_cmdline(a->chm, MAX_PATH);
    if (a->chm[0]) logw(L"[K] 从命令行拿到 CHM: %ls", a->chm);

    g_att[g_natt++] = a;        /* 先挂上, 建窗失败的下一轮还会重试 */
    a->bar = bar_create(a);

    GetClassNameW(hh, cls, 64);
    {
        RECT r1, r2;
        GetWindowRect(hh, &r1);
        GetClientRect(hh, &r2);
        logw(L"[A] attach hh=%p class=%ls win=%d,%d,%d,%d client=%dx%d ie=%p tb=%p bar=%p",
             (void *)hh, cls, (int)r1.left, (int)r1.top, (int)r1.right, (int)r1.bottom,
             (int)r2.right, (int)r2.bottom,
             (void *)a->hwndIE, (void *)a->hwndTB, (void *)a->bar);
    }
    bar_layout(a);
}

static void attach_del(int idx)
{
    Attach *a = g_att[idx];

    if (!a) return;
    logw(L"[A] detach hh=%p", (void *)a->hh);
    bar_destroy(a);
    if (a->nseg) {
        if (IsWindow(a->hh)) {
            /* 窗口还在: 让窗口线程去删节点、放引用 */
            dom_remove(a);
            dom_reset(a);     /* 释放 seg 里的元素引用(还在窗口线程里做) */
            a->nseg = 0;
        }
        /* 窗口已经没了: 文档和元素跟着一起死了, 这时候再去 Release
         * 或碰 DOM 只会再崩一次, 直接放弃(进程也快结束了) */
    }
    free(a);
    g_att[idx] = g_att[g_natt - 1];
    g_natt--;
}

void detach_all(void)
{
    while (g_natt > 0) attach_del(g_natt - 1);
}

static BOOL CALLBACK enum_child_hh(HWND w, LPARAM lp)
{
    WCHAR cls[64];

    (void)lp;
    GetClassNameW(w, cls, 64);
    if (lstrcmpiW(cls, L"HH Parent") == 0) {
        if (!att_find(w) && IsWindowVisible(w) && dom_find_ie(w)) attach_add(w);
    }
    return TRUE;
}

static BOOL CALLBACK enum_top_hh(HWND w, LPARAM lp)
{
    WCHAR cls[64];

    (void)lp;
    GetClassNameW(w, cls, 64);
    if (lstrcmpiW(cls, L"HH Parent") == 0) {
        if (!att_find(w) && IsWindowVisible(w) && dom_find_ie(w)) attach_add(w);
        return TRUE;
    }
    /* 有的宿主把阅读器塞在别的容器里, 再看一层子窗口 */
    EnumChildWindows(w, enum_child_hh, 0);
    return TRUE;
}

/* ---------------- 每 400ms 一次 ---------------- */

/* 轻扫: 直接按类名找顶层 HH Parent;
 * 深扫(每 5 次一拍, 约 2 秒一次): 再枚举子窗口, 照顾把阅读器嵌在容器里的宿主。
 * 宿主 IDE 的窗口很多, 每 400ms 深扫一次太浪费。 */
static int g_scan_phase = 0;

static void scan_frames(BOOL deep)
{
    HWND w = NULL;

    while ((w = FindWindowExW(NULL, w, L"HH Parent", NULL)) != NULL) {
        if (!att_find(w) && IsWindowVisible(w) && dom_find_ie(w)) attach_add(w);
    }
    if (deep) EnumWindows(enum_top_hh, 0);
}

static void tick(void)
{
    int i;

    for (i = g_natt - 1; i >= 0; i--) {
        Attach *a = g_att[i];
        if (!a->hh || !IsWindow(a->hh)) { attach_del(i); continue; }
        if (!a->bar || !IsWindow(a->bar)) {
            a->bar = bar_create(a);
            if (!a->bar) continue;
        }
        if (!a->hwndIE || !IsWindow(a->hwndIE)) a->hwndIE = dom_find_ie(a->hh);
        if (!a->hwndTB || !IsWindow(a->hwndTB))
            a->hwndTB = find_child_cls(a->hh, L"ToolbarWindow32");
        if (a->state >= 2 && !dom_still_alive(a)) {
            /* 点了别的目录项: 旧译文节点已经不在文档里, 复位状态 */
            logw(L"[T] 页面已切换, 复位状态");
            dom_reset(a);
            a->state = 0;
            bar_setstate(a, L"\u539f/\u8bd1(&R)");
        }
        bar_layout(a);   /* 翻译中也照样校位, 别让它因为一次重排就失踪 */
    }
    scan_frames(((g_scan_phase++) % 5) == 0);
}

/* ---------------- 崩溃/退出取证 ---------------- */

/* 上一版"点了翻译, 进度跑到 10/10, 然后进程一声不响没了":
 * 到底是崩了还是被正常关掉, 得先分清。这里做两件事:
 *   1) 挂一个最外层异常过滤器, 崩之前把 异常码/地址/所属模块 写进日志
 *   2) DllMain 的 DLL_PROCESS_DETACH 也记一笔 (正常退出才走得到, 崩溃走不到)
 */

static LPTOP_LEVEL_EXCEPTION_FILTER g_old_seh;
static LONG g_in_seh;

static void mod_of(const void *addr, WCHAR *buf, int cch)
{
    HMODULE m = NULL;
    WCHAR path[MAX_PATH];
    const WCHAR *base, *p;

    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)addr, &m) && m) {
        GetModuleFileNameW(m, path, MAX_PATH);
        base = path;
        for (p = path; *p; p++) if (*p == L'\\') base = p + 1;
        swprintf(buf, cch, L"%ls+0x%llx", base,
                 (unsigned long long)((const BYTE *)addr - (const BYTE *)m));
        return;
    }
    lstrcpynW(buf, L"?", cch);
}

static LONG WINAPI seh_filter(EXCEPTION_POINTERS *ep)
{
    WCHAR mb[160];

    if (!InterlockedExchange(&g_in_seh, 1)) {
        mod_of(ep->ExceptionRecord->ExceptionAddress, mb, 160);
        logw(L"[X] 未处理异常 code=0x%08lX addr=%p (%ls) tid=%lu",
             (unsigned long)ep->ExceptionRecord->ExceptionCode,
             ep->ExceptionRecord->ExceptionAddress, mb,
             (unsigned long)GetCurrentThreadId());
        InterlockedExchange(&g_in_seh, 0);
    }
    if (g_old_seh) return g_old_seh(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---------------- 翻译任务 ---------------- */

typedef struct {
    Attach *a;
    HWND    bar;
    int     n;
    WCHAR **src;
    WCHAR **out;
    WCHAR   chm[MAX_PATH];      /* 这本书的 .chm, 用来把译文写进同目录缓存 */
    DWORD   t0;                 /* 起跑时刻, 只用来在 done 里报总耗时 */
} Job;

/* URL 里的 %XX 要还原。
 * IHTMLDocument2 给的 URL 是转义过的: 目录名带空格/括号时就成了
 * "...\bh-ChmTrans-注入版%20(1)\prebuilt\eng-addin.chm", 直接当文件路径用会
 * 找不到文件 —— 磁盘缓存因此一直写不开(日志里 "缓存文件写不开(目录只读?)"),
 * 罪魁祸首不是只读, 是那个字面量 %20。中文名还会是 %E4%B8%AD 这种 UTF-8 转义,
 * 所以按字节解开后再按 UTF-8 转回宽串。 */
static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void pct_decode_w(const WCHAR *in, WCHAR *out, int cch)
{
    char u8[4096], dec[4096];
    int i, n, w = 0;

    if (cch <= 0) return;
    out[0] = 0;
    if (!in) return;
    w2u(in, u8, 4096);
    n = (int)strlen(u8);
    for (i = 0; i < n && w < 4000; i++) {
        if (u8[i] == '%' && i + 2 < n) {
            int h1 = hexv(u8[i + 1]), h2 = hexv(u8[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                dec[w++] = (char)((h1 << 4) | h2);
                i += 2;
                continue;
            }
        }
        dec[w++] = u8[i];
    }
    dec[w] = 0;
    MultiByteToWideChar(CP_UTF8, 0, dec, -1, out, cch);
    out[cch - 1] = 0;
}

/* mk:@MSITStore:C:\dir\book.chm::/page.htm → C:\dir\book.chm */
static BOOL chm_from_url(const WCHAR *url, WCHAR *chm, int cch)
{
    const WCHAR *p, *end;
    int n;

    if (!chm || cch <= 0) return FALSE;
    chm[0] = 0;
    if (!url || !url[0]) return FALSE;
    p = url;
    if (_wcsnicmp(p, L"mk:@MSITStore:", 14) == 0) p += 14;
    else if (_wcsnicmp(p, L"ms-its:", 7) == 0) p += 7;
    else return FALSE;
    end = wcsstr(p, L"::");
    if (!end) end = p + lstrlenW(p);
    n = (int)(end - p);
    if (n <= 0 || n >= cch) return FALSE;
    {
        WCHAR raw[MAX_PATH];
        int i;

        if (n >= MAX_PATH) return FALSE;
        memcpy(raw, p, (size_t)n * sizeof(WCHAR));
        raw[n] = 0;
        pct_decode_w(raw, chm, cch);
        for (i = 0; chm[i]; i++) if (chm[i] == L'/') chm[i] = L'\\';  /* URL 用 /, 文件系统用 \ */
    }
    return chm[0] ? TRUE : FALSE;
}

static void act_apply(Attach *a)
{
    int rc;

    if (!a) return;
    if (!a->nseg) return;
    if (g_cfg.applyMode == 1) {
        /* 排错用: 不动 DOM, 只把译文写日志, 用来区分"翻译链路"和"写回 DOM" */
        int k;

        for (k = 0; k < a->nseg; k++)
            logw(L"[P] seg %d 原文: %.120ls || 译文: %.200ls", k + 1,
                 a->seg[k].src ? a->seg[k].src : L"",
                 a->seg[k].out ? a->seg[k].out : L"");
        logw(L"[P] ApplyMode=1, 未写入页面");
        a->state = 0;
        bar_setstate(a, L"\u539f/\u8bd1(&R)");
        return;
    }
    logw(L"[A] act_apply nseg=%d", a->nseg);
    rc = dom_apply(a, NULL, a->nseg);
    logw(L"[A] act_apply 返回 rc=%d", rc);
    if (rc == 1) {
        a->state = 2;
        bar_setstate(a, L"原/译(&R)");
    } else {
        a->state = 0;
        bar_setstate(a, L"原/译(&R)");
    }
}

/* ---------------- 测试按钮: 连通性 + 试译一句 ----------------
 *
 * 网络调用绝不能占界面线程(一卡就是几十秒, 宿主还以为自己死了),
 * 所以这里起一个临时线程跑 tr_selftest, 结果文字 malloc 出来,
 * PostMessage(WM_TR_TESTMSG) 丢回 hh 的界面线程弹窗 + 释放。
 */
typedef struct { HWND hh; } TestJob;

static DWORD WINAPI test_thread(LPVOID param)
{
    TestJob *t = (TestJob *)param;
    HWND hh = t ? t->hh : NULL;
    WCHAR *msg;

    free(t);
    msg = (WCHAR *)calloc(1, sizeof(WCHAR) * 4096);
    logw(L"[TEST] 自检线程启动 tid=%lu", (unsigned long)GetCurrentThreadId());
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    if (!msg) {
        logw(L"[TEST] 申请结果缓冲失败");
    } else {
        tr_selftest(msg, 4096);
        if (!(hh && IsWindow(hh) && PostMessageW(hh, WM_TR_TESTMSG, 0, (LPARAM)msg))) {
            logw(L"[TEST] 结果发不回界面线程(hh=%p), 就地弹窗", (void *)hh);
            MessageBoxW(NULL, msg, APP_NAME L" - 自检", MB_ICONINFORMATION | MB_OK);
            free(msg);
        }
    }
    CoUninitialize();
    logw(L"[TEST] 自检线程退出");
    return 0;
}

void act_net_test(Attach *a)
{
    TestJob *t;
    HANDLE th;

    logw(L"[TEST] 测试按钮被点击 hh=%p", a ? (void *)a->hh : NULL);
    t = (TestJob *)calloc(1, sizeof(TestJob));
    if (!t) return;
    t->hh = a ? a->hh : NULL;

    th = CreateThread(NULL, 0, test_thread, t, 0, NULL);
    if (!th) {
        logw(L"[TEST] 起线程失败 %lu", (unsigned long)GetLastError());
        free(t);
        MessageBoxW(a ? a->hh : NULL,
                    L"起测试线程失败, 详见日志。", APP_NAME, MB_ICONWARNING | MB_OK);
        return;
    }
    CloseHandle(th);
}

/* ---------------- v20.4: 3 条连接并行翻译 ----------------
 *
 * 时间是这么花的: 握手已经靠连接复用省掉了, 剩下的每段 0.7~2 秒全是"发出去—等回来"，
 * 一条连接只能干等。所以开 3 个线程各拉各的段号(共享游标, 谁空谁取), 墙钟时间大致
 * 除以 3; TLS 连接池也有 3 个槽位与之对应, 每个线程握一次手就能一直用。
 *
 * 限流怎么办: MyMemory 免费接口按 IP 算额度, 并发更容易撞。任一线程拿到
 * 429 / "MYMEMORY WARNING" 就置 g_net_throttled, 其余线程把手头这一段干完就不再
 * 取新活; 主线程接手剩下的, 改成串行、每段间隔 400 ms, 并在日志写明降级原因。
 * 这样最坏情况只退化回串行, 不会把整本书翻成一片 "TOO MANY REQUESTS"。
 */
#define PAR_N 3

typedef struct {
    Job             *j;
    int              cursor;      /* 下一个待取段号 */
    int              progress;    /* 已完成段数(原子) */
    int              ok;          /* 成功段数(原子) */
    int              serial;      /* 1 = 已限流, 不再取新活 */
    CRITICAL_SECTION lk;          /* 保护 cursor/serial */
    CRITICAL_SECTION flk;         /* 保护磁盘缓存追加 */
} Par;

static void par_seg(Par *p, int i)
{
    Job *j = p->j;
    WCHAR err[512];
    int n;

    err[0] = 0;
    {
        /* 先问一句: 这次是网络翻的还是本来就在缓存里。命中就没必要再追加一遍 */
        BOOL was = cache_has(g_cfg.src, g_cfg.dst, j->src[i]);

        if (tr_text(g_cfg.src, g_cfg.dst, j->src[i], j->out[i], 4096, err, 512)) {
            InterlockedIncrement((LONG *)&p->ok);
            if (!was) {
                /* 磁盘缓存是一行一条追加, 多线程同时写会串行错行, 这里自己排一下 */
                EnterCriticalSection(&p->flk);
                dc_append(j->chm, g_cfg.src, g_cfg.dst, j->src[i], j->out[i]);
                LeaveCriticalSection(&p->flk);
            }
        } else {
            logw(L"[T] seg %d failed: %ls", i, err);
            if (g_net_throttled) {
                EnterCriticalSection(&p->lk);
                if (!p->serial) {
                    p->serial = 1;
                    logw(L"[T] 撞上限流/额度, 停止并发: 手头这段干完后, 余下改串行(间隔 400ms)");
                }
                LeaveCriticalSection(&p->lk);
            }
        }
    }
    n = InterlockedIncrement((LONG *)&p->progress);
    if (j->bar && IsWindow(j->bar))
        PostMessageW(j->bar, WM_TR_PROG, (WPARAM)n, (LPARAM)j->n);
}

static DWORD WINAPI par_thread(LPVOID pv)
{
    Par *p = (Par *)pv;

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    for (;;) {
        int i;

        EnterCriticalSection(&p->lk);
        if (p->serial || p->cursor >= p->j->n) {
            LeaveCriticalSection(&p->lk);
            break;
        }
        i = p->cursor++;
        LeaveCriticalSection(&p->lk);

        par_seg(p, i);
        if (g_net_throttled) {       /* 别再多拉一段 */
            EnterCriticalSection(&p->lk);
            p->serial = 1;
            LeaveCriticalSection(&p->lk);
            break;
        }
    }
    CoUninitialize();
    return 0;
}

static DWORD WINAPI worker(LPVOID param)
{
    Job *j = (Job *)param;
    Par *p;
    HANDLE th[PAR_N];
    int started = 0, k, i, ok;

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    g_net_throttled = 0;
    j->t0 = GetTickCount();          /* 只用来在 job done 里报总耗时 */

    p = (Par *)calloc(1, sizeof(Par));
    if (!p) {                       /* 内存都没了就老实串行, 别硬撑 */
        WCHAR err[512];

        for (i = 0; i < j->n; i++) {
            err[0] = 0;
            if (tr_text(g_cfg.src, g_cfg.dst, j->src[i], j->out[i], 4096, err, 512)) {
                if (!cache_has(g_cfg.src, g_cfg.dst, j->src[i]))
                    dc_append(j->chm, g_cfg.src, g_cfg.dst, j->src[i], j->out[i]);
            } else
                logw(L"[T] seg %d failed: %ls", i, err);
            if (j->bar && IsWindow(j->bar))
                PostMessageW(j->bar, WM_TR_PROG, (WPARAM)(i + 1), (LPARAM)j->n);
        }
        CoUninitialize();
        logw(L"[T] job done(串行兜底) ok=?/%d 用时 %lu ms, 其中 %d 段直接用本地缓存(没走网络)",
             j->n, (unsigned long)(GetTickCount() - j->t0), g_cache_hits);
        if (j->bar && IsWindow(j->bar)) PostMessageW(j->bar, WM_TR_DONE, (WPARAM)j, 0);
        return 0;
    }

    p->j = j;
    InitializeCriticalSection(&p->lk);
    InitializeCriticalSection(&p->flk);
    logw(L"[T] 并行翻译: 最多 %d 条连接, 共 %d 段(命中缓存的段不会建连接)", PAR_N, j->n);

    for (k = 0; k < PAR_N; k++) {
        th[k] = CreateThread(NULL, 0, par_thread, p, 0, NULL);
        if (!th[k]) { logw(L"[T] 起第 %d 个线程失败, 只用已起的 %d 个", k + 1, started); break; }
        started++;
    }
    if (!started) {
        logw(L"[T] 一个线程都没起来, 退回串行");
        par_thread(p);              /* 当前线程自己干 */
    } else {
        WaitForMultipleObjects((DWORD)started, th, TRUE, INFINITE);
        for (k = 0; k < started; k++) CloseHandle(th[k]);
    }

    /* 限流后退回串行: 剩下的段一段一段发, 每段之间歇 400ms */
    if (p->cursor < j->n) {
        int left = j->n - p->cursor;

        logw(L"[T] 剩余 %d 段改串行发送(每段间隔 400ms)", left);
        for (;;) {
            EnterCriticalSection(&p->lk);
            i = p->cursor++;
            LeaveCriticalSection(&p->lk);
            if (i >= j->n) break;
            if (p->serial) Sleep(400);
            par_seg(p, i);
        }
    }

    ok = p->ok;
    DeleteCriticalSection(&p->lk);
    DeleteCriticalSection(&p->flk);
    free(p);
    CoUninitialize();
    logw(L"[T] job done ok=%d/%d 用时 %lu ms, 其中 %d 段直接用本地缓存(没走网络)",
         ok, j->n, (unsigned long)(GetTickCount() - j->t0), g_cache_hits);
    if (j->bar && IsWindow(j->bar)) PostMessageW(j->bar, WM_TR_DONE, (WPARAM)j, 0);
    return 0;
}

void act_finish(Attach *a, void *jobp)
{
    Job *j = (Job *)jobp;
    int i;

    if (!j) return;
    if (a && a->bar && IsWindow(a->bar)) bar_setstate(a, L"原/译(&R)");
    if (j->a == a && a) {
        if (a->nseg == j->n) {
            for (i = 0; i < j->n; i++) {
                if (a->seg[i].out) { free(a->seg[i].out); a->seg[i].out = NULL; }
                if (j->out[i] && j->out[i][0])
                    a->seg[i].out = j->out[i], j->out[i] = NULL;
            }
            act_apply(a);
        } else {
            logw(L"[T] 段落数变了(%d vs %d), 丢弃本次结果", a->nseg, j->n);
            if (a) a->state = 0;
        }
    }
    for (i = 0; i < j->n; i++) {
        if (j->src[i]) free(j->src[i]);
        if (j->out[i]) free(j->out[i]);
    }
    free(j->src);
    free(j->out);
    free(j);
}

void act_translate(Attach *a)
{
    IDispatch *doc, *body;
    HWND ie = NULL;
    Job *j;
    int i, tries;

    if (!a) return;
    if (a->state == 1) return;

    /* 文档可能还没导航完(刚打开页面就点翻译), 给 5 次机会 */
    for (tries = 0; tries < 5; tries++) {
        doc = dom_doc(a->hh, &ie);
        if (doc) break;
        Sleep(200);
    }
    if (!doc) {
        /* 失败时把每条路的 HRESULT 直接摆出来, 不用去翻日志 */
        WCHAR m[2600];

        lstrcpynW(m, L"取不到页面文档对象。\n\n", 2600);
        lstrcatW(m, dom_diag());
        lstrcatW(m, L"\n\n详细记录: DLL 同目录 ChmTransDll.log");
        MessageBoxW(a->hh, m, APP_NAME, MB_ICONWARNING);
        return;
    }
    a->hwndIE = ie;
    /* 先摸清这本书在哪, 再把本地缓存灌进内存缓存:
     * 之后每段 tr_text 都会先命中缓存, 只把没译过的段落发到网上 */
    {
        WCHAR url[1024], chm[MAX_PATH];

        url[0] = 0;
        chm[0] = 0;
        if (dom_url(doc, url, 1024) && chm_from_url(url, chm, MAX_PATH)) {
            lstrcpynW(a->chm, chm, MAX_PATH);
            logw(L"[K] CHM 文件: %ls", a->chm);
            if (!a->dcloaded) {
                int hit = dc_load(a->chm, g_cfg.src, g_cfg.dst);

                a->dcloaded = 1;
                logw(L"[K] 本地缓存命中 %d 条, 文件: %ls", hit, dc_path());
            }
        } else {
            logw(L"[K] 页面不在 CHM 里(或取不到 URL), 本次只用内存缓存");
        }
    }
    body = dom_body(doc);
    doc->lpVtbl->Release(doc);
    if (!body) {
        logw(L"[D] body is NULL");
        MessageBoxW(a->hh, L"页面里没有 body。", APP_NAME, MB_ICONWARNING);
        return;
    }

    if (a->nseg) {
        dom_remove(a);
        dom_release_segs(a->seg, a->nseg);
        a->nseg = 0;
    }
    a->nseg = dom_collect(body, a->seg, MAX_SEG);
    body->lpVtbl->Release(body);
    logw(L"[D] collect nseg=%d", a->nseg);
    if (!a->nseg) {
        MessageBoxW(a->hh, L"这一页没有可翻译的段落。", APP_NAME, MB_ICONINFORMATION);
        return;
    }

    j = (Job *)calloc(1, sizeof(Job));
    if (!j) return;
    j->a = a;
    j->bar = a->bar;
    j->n = a->nseg;
    lstrcpynW(j->chm, a->chm, MAX_PATH);
    j->t0 = GetTickCount();
    j->src = (WCHAR **)calloc((size_t)j->n, sizeof(WCHAR *));
    j->out = (WCHAR **)calloc((size_t)j->n, sizeof(WCHAR *));
    if (!j->src || !j->out) { act_finish(a, j); return; }
    for (i = 0; i < j->n; i++) {
        int cch = lstrlenW(a->seg[i].src) + 1;
        j->src[i] = (WCHAR *)malloc((size_t)cch * sizeof(WCHAR));
        j->out[i] = (WCHAR *)calloc(4096, sizeof(WCHAR));
        if (j->src[i]) lstrcpynW(j->src[i], a->seg[i].src, cch);
        if (j->out[i]) j->out[i][0] = 0;
    }

    g_cache_hits = 0;
    a->state = 1;
    {
        WCHAR t[32];
        swprintf(t, 32, L"0/%d", j->n);
        bar_setstate(a, t);
    }
    {
        HANDLE th = CreateThread(NULL, 0, worker, j, 0, NULL);
        if (th) CloseHandle(th);
        else { a->state = 0; act_finish(a, j); }
    }
}

void act_toggle(Attach *a)
{
    if (!a) return;
    if (a->state == 1) return;
    if (!a->nseg) { act_translate(a); return; }

    if (a->state == 2) {
        dom_remove(a);
        a->state = 3;
        bar_setstate(a, L"原/译(&R)");
    } else if (a->state == 3) {
        act_apply(a);
    } else {
        act_translate(a);
    }
}

/* ---------------- 线程主体 ---------------- */

static VOID CALLBACK timer_proc(HWND h, UINT m, UINT_PTR id, DWORD t)
{
    (void)h; (void)m; (void)id; (void)t;
    tick();
}

static DWORD WINAPI main_thread(LPVOID param)
{
    MSG msg;
    HRESULT hr;
    INITCOMMONCONTROLSEX icc;

    (void)param;
    hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    g_tid = GetCurrentThreadId();
    logw(L"[I] ChmTransDll 注入成功 pid=%lu tid=%lu hr=0x%08lX",
         (unsigned long)GetCurrentProcessId(), (unsigned long)g_tid, (unsigned long)hr);

    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    cfg_init();
    cfg_load();
    logw(L"[C] 配置: Mode=%d Src=%ls Dst=%ls ApplyMode=%d OutKey=%ls",
         g_cfg.mode, g_cfg.src, g_cfg.dst, g_cfg.applyMode,
         g_cfg.outKey[0] ? g_cfg.outKey : L"(空)");
    logw(L"[C] 通道: %ls",
         g_cfg.mode == 1 ? L"AI 接口(POST, 系统栈)" :
         (g_cfg.mode == 3 ? L"在线接口 + mbedTLS 直连(自带 TLS)" :
                            L"在线接口(GET, 系统栈, 七级降级)"));
    logw(L"[C] 接口: %ls",
         g_cfg.mode == 1 ? g_cfg.aiUrl : g_cfg.onlineUrl);
    net_env_report();          /* 系统版本 / TLS 能力 / 代理, 一次性交代清楚 */
    bar_register();
    cfg_register();

    g_old_seh = SetUnhandledExceptionFilter(seh_filter);

    tick();
    SetTimer(NULL, 1, 400, timer_proc);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_TIMER && msg.hwnd == NULL) { tick(); continue; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(NULL, 1);
    detach_all();
    logw(L"[I] 退出消息循环");
    CoUninitialize();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hi, DWORD reason, LPVOID reserved)
{
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hi;
        DisableThreadLibraryCalls(hi);
        g_thr = CreateThread(NULL, 0, main_thread, NULL, 0, NULL);
        if (g_thr) CloseHandle(g_thr);
        return TRUE;
    }
    if (reason == DLL_PROCESS_DETACH) {
        /* 宿主退出/卸载: 这里只置标志, 不碰窗口(此时线程已结束, 窗口也没了)
         * 这一行能写出来 = 进程是"正常退出"的(卸载/关闭), 不是崩的 */
        logw(L"[X] DLL_PROCESS_DETACH natt=%d", g_natt);
        log_close();          /* 常驻句柄在这里收掉, 否则宿主退出时文件还开着 */
        g_natt = 0;
        return TRUE;
    }
    return TRUE;
}
