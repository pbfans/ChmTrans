/* translate.c -- WinHTTP 取译文: 在线接口(GET) / AI 接口(POST chat completions)
 * 含: JSON 转义、URL 编码、UTF-8 互转、返回字段抽取、长文本切块、译文缓存。
 */
#include "common.h"
#include <winhttp.h>

#ifndef INTERNET_SCHEME_HTTPS
#define INTERNET_SCHEME_HTTPS 2
#endif

/* ---------------- 基础转换 ---------------- */

static void utf8_to_w(const char *s, WCHAR *out, int cch)
{
    if (!out || cch <= 0) return;
    out[0] = 0;
    if (!s) return;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cch);
}

static char *w_to_utf8(const WCHAR *s)
{
    int n;
    char *b;

    if (!s) return NULL;
    n = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
    if (n <= 0) n = 1;
    b = (char *)malloc(n);
    if (!b) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, s, -1, b, n, NULL, NULL);
    return b;
}

static void json_esc(const char *in, char *out, int cch)
{
    int i = 0;
    static const char *hex = "0123456789abcdef";

    for (; *in && i < cch - 8; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[i++] = '\\'; out[i++] = (char)c; }
        else if (c == '\n') { out[i++] = '\\'; out[i++] = 'n'; }
        else if (c == '\r') { out[i++] = '\\'; out[i++] = 'r'; }
        else if (c == '\t') { out[i++] = '\\'; out[i++] = 't'; }
        else if (c < 0x20) {
            out[i++] = '\\'; out[i++] = 'u'; out[i++] = '0'; out[i++] = '0';
            out[i++] = hex[(c >> 4) & 0xF]; out[i++] = hex[c & 0xF];
        } else out[i++] = (char)c;
    }
    out[i] = 0;
}

static void url_esc(const char *in, char *out, int cch)
{
    int i = 0;
    static const char *hex = "0123456789ABCDEF";

    for (; *in && i < cch - 4; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[i++] = (char)c;
        } else {
            out[i++] = '%';
            out[i++] = hex[(c >> 4) & 0xF];
            out[i++] = hex[c & 0xF];
        }
    }
    out[i] = 0;
}

static void app(WCHAR *o, int cch, const WCHAR *s)
{
    int n = lstrlenW(o);
    int k = lstrlenW(s);
    if (n + k >= cch) k = cch - n - 1;
    if (k > 0) lstrcpynW(o + n, s, k + 1);
}

/* ---------------- HTTP ----------------
 *
 * 两轮的日志把范围夹死了:
 *   v16 第1级: 设置 TLS 协议失败, 错误码 87      <- 87 = INVALID_PARAMETER
 *   v16 第1/2/3 级: 全部 12175 SECURE_FAILURE
 *   http 降级也 12175(服务器 301 跳回 https, WinHTTP 跟过去照样握手失败)
 *
 * 两件事:
 *  1) 87 是因为组合里带了 Windows 10 不认识的 TLS1.3 位(0x2000), 整条 set 被拒,
 *     于是协议位一直没生效。改成逐级降: TLS1.2+1.3 -> 仅TLS1.2 -> TLS1.0/1.1/1.2,
 *     哪个被接受用哪个, 全被拒才用系统默认。
 *     SECURITY_FLAGS 同理, 0x3300/0x3100/0x3000... 逐个试(带了未定义位也是 87)。
 *  2) WinHTTP 默认只读 HKLM 的 WinHttp 代理, **不用** IE/系统里那个代理(很多机器上
 *     是 Clash/V2Ray 之类)。于是直连被干掉就是满屏 12175。这里把 IE 代理取出来,
 *     显式用 NAMED_PROXY 再试; 再不行就换 WinINet(它读的正是 IE 那套设置 + Schannel)
 *     整个通道兜底。
 *
 * 最终尝试顺序(每一级都写日志):
 *   1 直连 + TLS梯子 + 正常校验
 *   2 直连 + TLS梯子 + 放宽校验
 *   3 IE代理 + TLS梯子 + 正常校验
 *   4 IE代理 + TLS梯子 + 放宽校验
 *   5 WinINet(PRE-CONFIG, 即 IE 设置) 正常
 *   6 WinINet 放宽证书
 *   7 http 降级(禁跟随重定向) —— 只为把状态码/Location 记下来
 */

#if KEEP_LEGACY_NET

#ifndef WINHTTP_OPTION_SECURE_PROTOCOLS
#define WINHTTP_OPTION_SECURE_PROTOCOLS 84
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 0x00000800
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3 0x00002000
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_1 0x00000200
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1 0x00000080
#endif
#ifndef SECURITY_FLAG_IGNORE_UNKNOWN_CA
#define SECURITY_FLAG_IGNORE_UNKNOWN_CA 0x00000100
#endif
#ifndef SECURITY_FLAG_IGNORE_CERT_CN_INVALID
#define SECURITY_FLAG_IGNORE_CERT_CN_INVALID 0x00001000
#endif
#ifndef SECURITY_FLAG_IGNORE_CERT_DATE_INVALID
#define SECURITY_FLAG_IGNORE_CERT_DATE_INVALID 0x00002000
#endif

/* ---- mini WinINet ----
 * mingw 的 wininet.h 和 winhttp.h 不能同时 include(INTERNET_SCHEME_* 一个宏一个枚举,
 * URL_COMPONENTS 也是两份 typedef)。这里只用 WinINet 的六个函数, 自己声明一遍就够了。
 */
typedef HANDLE HINET;

#ifndef INET_PRECONFIG
#define INET_PRECONFIG          0
#define INET_SERVICE_HTTP       3
#define INET_FLAG_RELOAD        0x08000000
#define INET_FLAG_NO_CACHE_WRITE 0x02000000
#define INET_FLAG_KEEP_CONNECTION 0x00400000
#define INET_FLAG_NO_UI         0x00000200
#define INET_FLAG_SECURE        0x00800000
#define INET_FLAG_IGNORE_CN     0x00001000
#define INET_FLAG_IGNORE_DATE   0x00002000
#define INET_HTTP_QUERY_STATUS  19
#define INET_OPT_SECURE_PROTOCOLS 84
#define INET_QUERY_FLAG_NUMBER  0x20000000

HINET WINAPI InternetOpenW(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
HINET WINAPI InternetConnectW(HINET, LPCWSTR, WORD, LPCWSTR, LPCWSTR, DWORD, DWORD, DWORD_PTR);
HINET WINAPI HttpOpenRequestW(HINET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD, DWORD_PTR);
BOOL  WINAPI HttpSendRequestW(HINET, LPCWSTR, DWORD, LPVOID, DWORD);
BOOL  WINAPI HttpQueryInfoW(HINET, DWORD, LPVOID, LPDWORD, LPDWORD);
BOOL  WINAPI InternetReadFile(HINET, LPVOID, DWORD, LPDWORD);
BOOL  WINAPI InternetCloseHandle(HINET);
BOOL  WINAPI InternetSetOptionW(HINET, DWORD, LPVOID, DWORD);
#endif

/* ---------------- 运行环境自述 + TLS 能力探测 ----------------
 *
 * Win7 上和 Win10 上"为什么一个通一个不通", 光看错误码看不出来,
 * 所以启动时把这些一次性打进日志: 系统版本、WinHTTP 的
 * DefaultSecureProtocols 注册表值、这台机器的 WinHTTP 到底认哪些协议位。
 */

static void init_proxy(void);

typedef struct {
    ULONG sz, maj, min, bld, plat;
    WCHAR csd[128];
} OSVW;

static void os_ver(WCHAR *buf, int cch)
{
    typedef LONG (WINAPI *RTLGETVER)(OSVW *);
    RTLGETVER p = (RTLGETVER)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVW v;

    ZeroMemory(&v, sizeof(v));
    v.sz = sizeof(v);
    if (p && p(&v) == 0) {
        swprintf(buf, cch, L"Windows %lu.%lu build %lu", (unsigned long)v.maj,
                 (unsigned long)v.min, (unsigned long)v.bld);
        return;
    }
    lstrcpynW(buf, L"Windows (版本未知)", cch);
}

/* 6.1 = Win7 / 2008R2 */
static int os_is_win7(void)
{
    typedef LONG (WINAPI *RTLGETVER)(OSVW *);
    RTLGETVER p = (RTLGETVER)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVW v;

    ZeroMemory(&v, sizeof(v));
    v.sz = sizeof(v);
    if (p && p(&v) == 0) return v.maj == 6 && v.min == 1;
    return 0;
}

static DWORD g_prot_ok;     /* 这台机器 WinHTTP 真正接受的协议位并集 */
static BOOL  g_probe_done;

static void probe_prot(void)
{
    static const struct { DWORD bit; const WCHAR *nm; } t[4] = {
        { 0x00002000, L"TLS1.3" },
        { 0x00000800, L"TLS1.2" },
        { 0x00000200, L"TLS1.1" },
        { 0x00000080, L"TLS1.0" }
    };
    HINTERNET hs;
    int i;

    if (g_probe_done) return;
    g_probe_done = TRUE;
    hs = WinHttpOpen(L"ChmTrans-probe/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) {
        logw(L"[E] 探测协议位失败: WinHttpOpen 错误码 %lu", (unsigned long)GetLastError());
        return;
    }
    for (i = 0; i < 4; i++) {
        DWORD v = t[i].bit;
        BOOL ok = WinHttpSetOption(hs, WINHTTP_OPTION_SECURE_PROTOCOLS, &v, sizeof(v));
        logw(L"[E] 协议位 %-6ls 0x%04lX: %ls", t[i].nm, (unsigned long)t[i].bit,
             ok ? L"可用" : L"不支持");
        if (ok) g_prot_ok |= t[i].bit;
    }
    WinHttpCloseHandle(hs);
    logw(L"[E] 可用协议位合计 0x%08lX%ls", (unsigned long)g_prot_ok,
         (g_prot_ok & 0x800) ? L"" : L"  ← 没有 TLS1.2! 这台机器连不上现在的 HTTPS 站点");
}

static void reg_dsp(void)
{
    DWORD v = 0, sz = sizeof(v);
    LONG r = RegGetValueW(HKEY_LOCAL_MACHINE,
                          L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Internet Settings\\WinHttp",
                          L"DefaultSecureProtocols", RRF_RT_REG_DWORD, NULL, &v, &sz);
    if (r == ERROR_SUCCESS)
        logw(L"[E] WinHttp DefaultSecureProtocols=0x%08lX (推荐 0x00000A00 或 0x00000800)",
             (unsigned long)v);
    else
        logw(L"[E] WinHttp DefaultSecureProtocols 未设置(Win7 上等于只有 TLS1.0, 必须补 0xA00)");
}

void net_env_report(void)
{
    WCHAR os[128];

    os_ver(os, 128);
    logw(L"[E] ==================== 运行环境 ====================");
    logw(L"[E] %ls, 进程 %d 位, pid=%lu tid=%lu", os, (int)(sizeof(void *) * 8),
         (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    reg_dsp();
    probe_prot();
    logw(L"[E] INI 手填代理: %ls", g_cfg.proxy[0] ? g_cfg.proxy : L"(未填, 用系统/IE 的)");
    init_proxy();
    if (os_is_win7())
        logw(L"[E] 这是 Win7/2008R2: 想连现在的 HTTPS 站点必须 KB3140245 + DefaultSecureProtocols=0xA00 + 更新根证书");
    logw(L"[E] ==================== 环境结束 ====================");
}

static const WCHAR *wh_hint(DWORD e)
{
    switch (e) {
    case 12175: return L"TLS/证书校验失败(SECURE_FAILURE) —— Win7 见日志 [E] 段: 需 KB3140245 + WinHttp\\DefaultSecureProtocols=0xA00 + 根证书";
    case 12157: return L"SSL 通道错误";
    case 12160: return L"HTTPS 与 HTTP 混用";
    case 12169: return L"证书无效";
    case 12007: return L"域名解析失败";
    case 12029: return L"连接失败(被防火墙/网络拦截)";
    case 12002: return L"请求超时";
    case 12006: return L"连接已断开";
    default: return L"";
    }
}

static void CALLBACK wh_cb(HINTERNET h, DWORD_PTR ctx, DWORD code, LPVOID info, DWORD len)
{
    (void)h; (void)ctx; (void)len;
    if (code == WINHTTP_CALLBACK_STATUS_SECURE_FAILURE && info)
        logw(L"[H] SECURE_FAILURE 标志=0x%08lX", (unsigned long)(*(const DWORD *)info));
}

/* ---- 全局只探一次: IE/系统代理 ---- */

static WCHAR g_proxy[512];      /* 形如 127.0.0.1:7890 */
static BOOL  g_proxy_ok;

static void init_proxy(void)
{
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg;

    if (g_proxy_ok) return;
    g_proxy_ok = TRUE;

    /* INI 里手填的优先, 免得去猜系统里那一坨例外列表 */
    if (g_cfg.proxy[0]) {
        lstrcpynW(g_proxy, g_cfg.proxy, 512);
        logw(L"[H] 用手填代理(ChmTrans.ini Proxy=): %ls", g_proxy);
        return;
    }
    ZeroMemory(&cfg, sizeof(cfg));
    if (!WinHttpGetIEProxyConfigForCurrentUser(&cfg)) {
        logw(L"[H] 取 IE 代理配置失败, 错误码 %lu", (unsigned long)GetLastError());
        return;
    }
    logw(L"[H] IE 代理: 自动检测=%d 地址=%ls 例外=%ls 自动配置脚本=%ls",
         (int)cfg.fAutoDetect,
         cfg.lpszProxy ? cfg.lpszProxy : L"(无)",
         cfg.lpszProxyBypass ? cfg.lpszProxyBypass : L"(无)",
         cfg.lpszAutoConfigUrl ? cfg.lpszAutoConfigUrl : L"(无)");

    if (cfg.lpszProxy && cfg.lpszProxy[0]) {
        WCHAR *p = cfg.lpszProxy, *semi;

        /* 可能是 "http=127.0.0.1:7890;https=127.0.0.1:7890" 这种, 只取一个能用的 */
        if (wcsstr(p, L"=")) {
            WCHAR *eq = wcschr(p, L'=');
            p = eq + 1;
        }
        lstrcpynW(g_proxy, p, 512);
        semi = wcschr(g_proxy, L';');
        if (semi) *semi = 0;
        while (g_proxy[0] == L' ') lstrcpyW(g_proxy, g_proxy + 1);
        logw(L"[H] 采用代理: %ls", g_proxy);
    }
    if (cfg.lpszProxy) GlobalFree(cfg.lpszProxy);
    if (cfg.lpszProxyBypass) GlobalFree(cfg.lpszProxyBypass);
    if (cfg.lpszAutoConfigUrl) GlobalFree(cfg.lpszAutoConfigUrl);
}

/* ---- 安全协议位: 逐级降, 记下被接受的那一档 ---- */

static DWORD g_prot;
static BOOL  g_prot_done;

static void set_prot(HINTERNET hs)
{
    DWORD cand[4];
    int i, n = 0;

    probe_prot();          /* 先知道这台机器认哪些位, 免得白试一轮刷 87 */

    if (g_prot_done) {
        if (g_prot) WinHttpSetOption(hs, WINHTTP_OPTION_SECURE_PROTOCOLS, &g_prot, sizeof(g_prot));
        return;
    }
    g_prot_done = TRUE;

    /* 按"能用且尽量新"排: 1.2|1.3 → 1.2 → 1.1|1.2 → 1.0|1.1|1.2 */
    if (g_prot_ok & 0x0800) {
        if (g_prot_ok & 0x2000) cand[n++] = 0x2000 | 0x0800;
        cand[n++] = 0x0800;
        cand[n++] = (g_prot_ok & 0x0200) ? (0x0200 | 0x0800) : 0x0800;
        cand[n++] = (g_prot_ok & 0x0080) ? (0x0080 | 0x0800) : 0x0800;
    } else if (g_prot_ok) {
        cand[n++] = g_prot_ok;      /* 连 TLS1.2 都没有, 有什么用什么, 大概率还是失败 */
    }

    if (!n) {
        logw(L"[H] 这台机器 WinHTTP 连一个协议位都不认, 只能用系统默认(DefaultSecureProtocols)");
        return;
    }
    for (i = 0; i < n; i++) {
        DWORD p = cand[i];

        if (WinHttpSetOption(hs, WINHTTP_OPTION_SECURE_PROTOCOLS, &p, sizeof(p))) {
            DWORD q = 0, qsz = sizeof(q);

            g_prot = p;
            if (WinHttpQueryOption(hs, WINHTTP_OPTION_SECURE_PROTOCOLS, &q, &qsz))
                logw(L"[H] 安全协议已设为 0x%08lX, 实际生效 0x%08lX (0x800=TLS1.2 0x2000=TLS1.3)",
                     (unsigned long)p, (unsigned long)q);
            else
                logw(L"[H] 安全协议已设为 0x%08lX", (unsigned long)p);
            return;
        }
        logw(L"[H] 协议位 0x%08lX 不被接受(错误码 %lu), 降一档再试",
             (unsigned long)p, (unsigned long)GetLastError());
    }
    logw(L"[H] 候选协议位全部被拒, 只好用系统默认(HKLM\\...\\WinHttp\\DefaultSecureProtocols)");
}

/* ---- 放宽证书校验: 同样逐级试 ---- */

static DWORD set_sec(HINTERNET hr)
{
    static const DWORD cand[] = {0x00003300, 0x00003100, 0x00003000, 0x00001000, 0x00000100};
    int i;

    for (i = 0; i < 5; i++) {
        DWORD f = cand[i];

        if (WinHttpSetOption(hr, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof(f))) {
            logw(L"[H] 放宽证书校验 flags=0x%08lX", (unsigned long)f);
            return f;
        }
    }
    logw(L"[H] 放宽校验的组合全部被拒, 错误码 %lu", (unsigned long)GetLastError());
    return 0;
}

/* ---- WinHTTP 一次请求 ---- */

static BOOL wh_try(const WCHAR *url, const char *post, const WCHAR *hdr,
                   DWORD access, const WCHAR *proxy, int relaxed,
                   char **respOut, WCHAR *err, int cchErr, DWORD *lastErr)
{
    URL_COMPONENTS uc;
    WCHAR host[256], path[2048];
    HINTERNET hs = NULL, hc = NULL, hr = NULL;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    DWORD status = 0, sz, postLen = 0;
    BOOL ok = FALSE;

    *respOut = NULL;
    err[0] = 0;
    if (lastErr) *lastErr = 0;
    if (!url || !url[0]) { lstrcpynW(err, L"接口地址为空", cchErr); return FALSE; }

    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = 2047;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) {
        swprintf(err, cchErr, L"URL 解析失败: %ls", url);
        return FALSE;
    }
    host[uc.dwHostNameLength] = 0;
    path[uc.dwUrlPathLength] = 0;

    hs = WinHttpOpen(L"ChmTrans/1.1", access,
                     (access == WINHTTP_ACCESS_TYPE_NAMED_PROXY) ? proxy : WINHTTP_NO_PROXY_NAME,
                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) {
        swprintf(err, cchErr, L"WinHttpOpen 失败, 错误码 %lu", (unsigned long)GetLastError());
        goto done;
    }
    WinHttpSetTimeouts(hs, 15000, 15000, 30000, 30000);
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) set_prot(hs);

    hc = WinHttpConnect(hs, host, uc.nPort, 0);
    if (!hc) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"连接 %ls:%u 失败, 错误码 %lu (%ls)",
                 host, (unsigned)uc.nPort, (unsigned long)e, wh_hint(e));
        goto done;
    }

    hr = WinHttpOpenRequest(hc, post ? L"POST" : L"GET", path, NULL,
                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                            (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0);
    if (!hr) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"WinHttpOpenRequest 失败, 错误码 %lu", (unsigned long)e);
        goto done;
    }

    WinHttpSetStatusCallback(hr, (WINHTTP_STATUS_CALLBACK)wh_cb,
                             WINHTTP_CALLBACK_FLAG_SECURE_FAILURE, 0);
    if (relaxed) set_sec(hr);

    if (post) postLen = (DWORD)strlen(post);
    if (!WinHttpSendRequest(hr,
                            (hdr && hdr[0]) ? hdr : WINHTTP_NO_ADDITIONAL_HEADERS,
                            (hdr && hdr[0]) ? (DWORD)-1L : 0,
                            post ? (LPVOID)post : NULL, postLen, postLen, 0)) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"发送请求失败, 错误码 %lu (%ls)", (unsigned long)e, wh_hint(e));
        goto done;
    }
    if (!WinHttpReceiveResponse(hr, NULL)) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"接收响应失败, 错误码 %lu (%ls)", (unsigned long)e, wh_hint(e));
        goto done;
    }

    sz = sizeof(status);
    WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);

    for (;;) {
        DWORD got = 0;
        if (cap - len < 4096) {
            size_t ncap = cap ? cap * 2 : 8192;
            char *nb = (char *)realloc(buf, ncap);
            if (!nb) break;
            buf = nb; cap = ncap;
        }
        if (!WinHttpReadData(hr, buf + len, (DWORD)(cap - len - 1), &got)) break;
        if (got == 0) break;
        len += got;
    }
    if (!buf) { buf = (char *)malloc(1); if (!buf) { lstrcpynW(err, L"内存不足。", cchErr); goto done; } cap = 1; }
    buf[len] = 0;

    if (status != 200) {
        WCHAR wtmp[300];
        if (lastErr) *lastErr = status;
        utf8_to_w(buf, wtmp, 300);
        swprintf(err, cchErr, L"HTTP %lu: %ls", (unsigned long)status, wtmp);
        goto done;
    }
    logw(L"[H] HTTP 200, %u 字节", (unsigned)len);
    *respOut = buf;
    buf = NULL;
    ok = TRUE;

done:
    if (buf) free(buf);
    if (hr) WinHttpCloseHandle(hr);
    if (hc) WinHttpCloseHandle(hc);
    if (hs) WinHttpCloseHandle(hs);
    return ok;
}

/* ---- WinINet 一次请求(读的是 IE 那套代理/证书设置) ---- */

static BOOL inet_try(const WCHAR *url, const char *post, const WCHAR *hdr, int relaxed,
                     char **respOut, WCHAR *err, int cchErr, DWORD *lastErr)
{
    URL_COMPONENTS uc;
    WCHAR host[256], path[2048];
    HINET hi = NULL, hc = NULL, hr = NULL;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    DWORD status = 0, sz, flags, postLen = 0;
    BOOL ok = FALSE;

    *respOut = NULL;
    err[0] = 0;
    if (lastErr) *lastErr = 0;

    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = 2047;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) { lstrcpynW(err, L"URL 解析失败", cchErr); return FALSE; }
    host[uc.dwHostNameLength] = 0;
    path[uc.dwUrlPathLength] = 0;

    hi = InternetOpenW(L"ChmTrans/1.1", INET_PRECONFIG, NULL, NULL, 0);
    if (!hi) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"InternetOpen 失败, 错误码 %lu", (unsigned long)e);
        goto done;
    }
    /* IE 里勾了"使用 TLS 1.2"不一定自动带进进程默认, 这里显式设一遍 */
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) {
        DWORD p = g_prot_ok & 0x0B00u;        /* 老 WinINet 不认 0x2000, 只留 1.0~1.2 */

        if (!p) p = 0x0800;
        if (InternetSetOptionW(hi, INET_OPT_SECURE_PROTOCOLS, &p, sizeof(p)))
            logw(L"[H] WinINet 安全协议设为 0x%08lX", (unsigned long)p);
        else
            logw(L"[H] WinINet 设协议失败, 错误码 %lu (继续用 IE 默认)",
                 (unsigned long)GetLastError());
    }

    hc = InternetConnectW(hi, host, (WORD)uc.nPort, NULL, NULL, INET_SERVICE_HTTP, 0, 0);
    if (!hc) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"InternetConnect 失败, 错误码 %lu (%ls)",
                 (unsigned long)e, wh_hint(e));
        goto done;
    }

    flags = INET_FLAG_RELOAD | INET_FLAG_NO_CACHE_WRITE |
            INET_FLAG_KEEP_CONNECTION | INET_FLAG_NO_UI;
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) flags |= INET_FLAG_SECURE;
    if (relaxed) flags |= INET_FLAG_IGNORE_CN | INET_FLAG_IGNORE_DATE;

    hr = HttpOpenRequestW(hc, post ? L"POST" : L"GET", path, NULL, NULL, NULL, flags, 0);
    if (!hr) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"HttpOpenRequest 失败, 错误码 %lu", (unsigned long)e);
        goto done;
    }

    if (post) postLen = (DWORD)strlen(post);
    if (!HttpSendRequestW(hr, (hdr && hdr[0]) ? hdr : NULL, (hdr && hdr[0]) ? (DWORD)-1L : 0,
                          post ? (LPVOID)post : NULL, postLen)) {
        DWORD e = GetLastError();
        if (lastErr) *lastErr = e;
        swprintf(err, cchErr, L"WinINet 发送失败, 错误码 %lu (%ls)", (unsigned long)e, wh_hint(e));
        goto done;
    }

    sz = sizeof(status);
    if (!HttpQueryInfoW(hr, INET_HTTP_QUERY_STATUS | INET_QUERY_FLAG_NUMBER,
                        &status, &sz, NULL))
        status = 0;

    for (;;) {
        DWORD got = 0;
        if (cap - len < 4096) {
            size_t ncap = cap ? cap * 2 : 8192;
            char *nb = (char *)realloc(buf, ncap);
            if (!nb) break;
            buf = nb; cap = ncap;
        }
        if (!InternetReadFile(hr, buf + len, (DWORD)(cap - len - 1), &got)) break;
        if (got == 0) break;
        len += got;
    }
    if (!buf) { buf = (char *)malloc(1); if (!buf) goto done; cap = 1; }
    buf[len] = 0;

    if (status != 200) {
        WCHAR wtmp[300];
        if (lastErr) *lastErr = status;
        utf8_to_w(buf, wtmp, 300);
        swprintf(err, cchErr, L"HTTP %lu: %ls", (unsigned long)status, wtmp);
        goto done;
    }
    logw(L"[I] WinINet HTTP 200, %u 字节", (unsigned)len);
    *respOut = buf;
    buf = NULL;
    ok = TRUE;

done:
    if (buf) free(buf);
    if (hr) InternetCloseHandle(hr);
    if (hc) InternetCloseHandle(hc);
    if (hi) InternetCloseHandle(hi);
    return ok;
}

/* ---- 编排: 逐级尝试 ---- */

static BOOL http_do(const WCHAR *url, const char *post, const WCHAR *hdr,
                    char **respOut, WCHAR *err, int cchErr)
{
    WCHAR e[512];
    DWORD pe = 0;
    BOOL ok;

    *respOut = NULL;
    err[0] = 0;
    e[0] = 0;

    init_proxy();
    logw(L"[H] 目标: %.500ls", url);

    ok = wh_try(url, post, hdr, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, NULL, 0, respOut, e, 512, &pe);
    logw(L"[H] 1.直连+正常校验: %ls (err=%lu)", ok ? L"成功" : e, (unsigned long)pe);
    if (ok) return TRUE;

    ok = wh_try(url, post, hdr, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, NULL, 1, respOut, e, 512, &pe);
    logw(L"[H] 2.直连+放宽校验: %ls (err=%lu)", ok ? L"成功" : e, (unsigned long)pe);
    if (ok) return TRUE;

    if (g_proxy[0]) {
        ok = wh_try(url, post, hdr, WINHTTP_ACCESS_TYPE_NAMED_PROXY, g_proxy, 0,
                    respOut, e, 512, &pe);
        logw(L"[H] 3.走代理 %ls + 正常校验: %ls (err=%lu)", g_proxy,
             ok ? L"成功" : e, (unsigned long)pe);
        if (ok) return TRUE;

        ok = wh_try(url, post, hdr, WINHTTP_ACCESS_TYPE_NAMED_PROXY, g_proxy, 1,
                    respOut, e, 512, &pe);
        logw(L"[H] 4.走代理 %ls + 放宽校验: %ls (err=%lu)", g_proxy,
             ok ? L"成功" : e, (unsigned long)pe);
        if (ok) return TRUE;
    }

    ok = inet_try(url, post, hdr, 0, respOut, e, 512, &pe);
    logw(L"[H] 5.WinINet(IE设置): %ls (err=%lu)", ok ? L"成功" : e, (unsigned long)pe);
    if (ok) return TRUE;

    ok = inet_try(url, post, hdr, 1, respOut, e, 512, &pe);
    logw(L"[H] 6.WinINet+放宽证书: %ls (err=%lu)", ok ? L"成功" : e, (unsigned long)pe);
    if (ok) return TRUE;

    if (url && wcsncmp(url, L"https:", 6) == 0) {
        WCHAR alt[2048];

        alt[0] = 0;
        lstrcpynW(alt, L"http:", 2048);
        lstrcpynW(alt + 5, url + 6, 2042);
        ok = wh_try(alt, post, hdr, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, NULL, 1,
                    respOut, e, 512, &pe);
        logw(L"[H] 7.降级 http: %ls (err=%lu) —— 若返回 301/302 说明服务器强制 https",
             ok ? L"成功" : e, (unsigned long)pe);
        if (ok) return TRUE;
    }

    lstrcpynW(err, e, cchErr);
    if (pe == 12175) {
        /* 把"该怎么办"直接写进错误里, 省得再去翻文档 */
        WCHAR tip[512];

        if (os_is_win7())
            swprintf(tip, 512,
                     L"\n\n这台是 Win7/2008R2, 按这个顺序补:\n"
                     L"1) 装 KB3140245(让 WinHTTP 支持 TLS1.2), 建议加 KB4474419/KB4490628\n"
                     L"2) 注册表 HKLM\\SOFTWARE[\\Wow6432Node]\\Microsoft\\Windows\\"
                     L"CurrentVersion\\Internet Settings\\WinHttp 的 DefaultSecureProtocols = 0xA00\n"
                     L"3) 装根证书(rootsupd 或手动导入 ISRG Root X1)\n"
                     L"4) 重启后用 IE 打开同一接口地址, 能出 JSON 就说明系统这层通了");
        else
            swprintf(tip, 512,
                     L"\n\nTLS 握手被拒: 检查系统代理/杀软 HTTPS 扫描/证书链, 详见日志 [E] 段");
        lstrcatW(err, tip);
    }
    return FALSE;
}

#else   /* !KEEP_LEGACY_NET: 只留 mbedTLS 一条路 */

/* 这几行只为保留和 dll.c 的接口形状, 内容换成"网络层自述" */
void net_env_report(void)
{
    OSVERSIONINFOW v;

    ZeroMemory(&v, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    logw(L"[E] ==================== 运行环境 ====================");
    if (GetVersionExW(&v))
        logw(L"[E] Windows %lu.%lu build %lu",
             (unsigned long)v.dwMajorVersion, (unsigned long)v.dwMinorVersion,
             (unsigned long)v.dwBuildNumber);
    logw(L"[E] 网络层: mbedTLS 直连(自带 TLS 栈), 与系统 Schannel/WinHTTP 无关");
    logw(L"[E] 因此 Win7 不需要 KB3140245, 也不需要 WinHttp\\DefaultSecureProtocols");
    logw(L"[E] ==================== 环境结束 ====================");
    tls_env_report();
}

/* 老七级降级整体不编了; 保留同名函数, 调用点一行不用改 */
static BOOL http_do(const WCHAR *url, const char *post, const WCHAR *hdr,
                    char **respOut, WCHAR *err, int cchErr)
{
    return tls_http_req(url, post, hdr, respOut, NULL, err, cchErr);
}

#endif  /* KEEP_LEGACY_NET */

/* ---------------- JSON 字符串取值 ---------------- */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 把 \uXXXX 写入 UTF-8, 返回写入字节数 */
static int put_utf8(unsigned cp, char *o)
{
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* 从 key 之后解析一个 JSON 字符串值; 支持多处出现, 取第一个解析成功的 */
static BOOL json_str_any(const char *j, const char *key, WCHAR *out, int cch)
{
    char pat[128];
    const char *p = j;
    char buf[16384];
    int n = 0;

    if (!j || !key || !key[0]) return FALSE;
    snprintf(pat, sizeof(pat), "\"%s\"", key);

    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') continue;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '"') continue;
        p++;
        n = 0;
        while (*p && *p != '"' && n < (int)sizeof(buf) - 8) {
            if (*p == '\\' && p[1]) {
                p++;
                switch (*p) {
                case 'n': buf[n++] = '\n'; p++; break;
                case 'r': buf[n++] = '\r'; p++; break;
                case 't': buf[n++] = '\t'; p++; break;
                case 'b': buf[n++] = '\b'; p++; break;
                case 'f': buf[n++] = '\f'; p++; break;
                case '"': buf[n++] = '"'; p++; break;
                case '\\': buf[n++] = '\\'; p++; break;
                case '/': buf[n++] = '/'; p++; break;
                case 'u': {
                    unsigned cp = 0;
                    int k;
                    p++;
                    for (k = 0; k < 4 && p[k]; k++) {
                        int h = hexval(p[k]);
                        if (h < 0) break;
                        cp = (cp << 4) | (unsigned)h;
                    }
                    p += k;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                        unsigned lo = 0;
                        const char *q = p + 2;
                        int k2;
                        for (k2 = 0; k2 < 4 && q[k2]; k2++) {
                            int h = hexval(q[k2]);
                            if (h < 0) break;
                            lo = (lo << 4) | (unsigned)h;
                        }
                        if (k2 == 4 && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            p = q + 4;
                        }
                    }
                    n += put_utf8(cp, buf + n);
                    break;
                }
                default: buf[n++] = *p++; break;
                }
            } else {
                buf[n++] = *p++;
            }
        }
        buf[n] = 0;
        if (n > 0) { utf8_to_w(buf, out, cch); return out[0] ? TRUE : FALSE; }
        /* 值是空串, 继续找下一个同名 key */
    }
    return FALSE;
}


/* ---------------- 排查用的原文/请求/响应日志 ---------------- */

static void log_snip(const WCHAR *tag, const char *u8, int maxBytes)
{
    char tmp[1500];
    WCHAR w[1500];

    if (!u8) { logw(L"%ls (空)", tag); return; }
    if (maxBytes > (int)sizeof(tmp) - 1) maxBytes = (int)sizeof(tmp) - 1;
    memcpy(tmp, u8, (size_t)maxBytes);
    tmp[maxBytes] = 0;
    w[0] = 0;
    MultiByteToWideChar(CP_UTF8, 0, tmp, -1, w, 1500);
    logw(L"%ls %ls", tag, w);
}

/* ---------------- 两种通道 ---------------- */

static void subst_lang(const WCHAR *tmpl, const WCHAR *src, const WCHAR *dst, WCHAR *out, int cch)
{
    const WCHAR *t = tmpl;
    out[0] = 0;
    while (*t) {
        if (!wcsncmp(t, L"{from}", 6)) { app(out, cch, src); t += 6; }
        else if (!wcsncmp(t, L"{to}", 4)) { app(out, cch, dst); t += 4; }
        else {
            WCHAR one[2];
            one[0] = *t; one[1] = 0;
            app(out, cch, one);
            t++;
        }
    }
}

/* ---- 通道分发 ----
 * Mode=0: 原七级降级(WinHTTP x2 / 代理 x2 / WinINet x2 / http 降级)
 * Mode=3: tlshttp.c 的 mbedTLS 直连, 只一条路, 但要能回答问题"到底通不通"
 */
static BOOL net_get(const WCHAR *url, const WCHAR *hdr, char **resp,
                    WCHAR *err, int cchErr)
{
    if (g_cfg.mode == 3) {
        int blen = 0;
        DWORD t0 = GetTickCount();
        BOOL ok;

        logw(L"[M] ---- Mode=3 mbedTLS 直连 ----");
        ok = tls_http_get(url, hdr, resp, &blen, err, cchErr);
        logw(L"[M] 结果: %ls, 正文 %d 字节, 耗时 %lu ms",
             ok ? L"成功" : L"失败", ok ? blen : 0,
             (unsigned long)(GetTickCount() - t0));
        if (!ok && err[0] == 0) lstrcpynW(err, L"mbedTLS 通道失败(无错误文字)", cchErr);
        return ok;
    }
    return http_do(url, NULL, hdr, resp, err, cchErr);
}

static BOOL req_online(const WCHAR *src, const WCHAR *dst, const WCHAR *text,
                       WCHAR *out, int cch, WCHAR *err, int cchErr)
{
    char *u8, *enc;
    WCHAR encW[8192], url[8192];
    const WCHAR *t;
    char *resp = NULL;
    BOOL ok = FALSE;

    u8 = w_to_utf8(text);
    if (!u8) return FALSE;
    enc = (char *)malloc(strlen(u8) * 3 + 16);
    if (!enc) { free(u8); return FALSE; }
    url_esc(u8, enc, (int)(strlen(u8) * 3 + 16));
    free(u8);
    utf8_to_w(enc, encW, 8192);
    free(enc);

    url[0] = 0;
    t = g_cfg.onlineUrl;
    while (*t) {
        if (!wcsncmp(t, L"{text}", 6)) { app(url, 8192, encW); t += 6; }
        else if (!wcsncmp(t, L"{from}", 6)) { app(url, 8192, src); t += 6; }
        else if (!wcsncmp(t, L"{to}", 4)) { app(url, 8192, dst); t += 4; }
        else {
            WCHAR one[2];
            one[0] = *t; one[1] = 0;
            app(url, 8192, one);
            t++;
        }
    }
    if (!wcsstr(url, L"?")) { /* 模板里没占位符时兜底追加 */
        app(url, 8192, L"?q=");
        app(url, 8192, encW);
    }

    logw(L"[Q] 待译(%d字): %.300ls", (int)lstrlenW(text), text);
    logw(L"[Q] GET %.900ls", url);
    if (!net_get(url, g_cfg.headers[0] ? g_cfg.headers : NULL,
                &resp, err, cchErr)) {
        if (g_http_429) {           /* tlshttp 在 HTTP 429 时置位 */
            g_net_throttled = 1;
            logw(L"[S] 传输层拿到 HTTP 429, 按限流处理");
        }
        return FALSE;
    }
    log_snip(L"[R]", resp, 1200);

    /* MyMemory 的限流/额度提示不是 HTTP 错误码, 而是塞在 translatedText 里的
     * 一句话("MYMEMORY WARNING: ...")。不认出来的话, 它会当成译文写进页面,
     * 白页面上就会出现一整段英文警告。这里先拦住。 */
    {
        static const char *warn[] = {
            "MYMEMORY WARNING",
            "ALL AVAILABLE FREE TRANSLATIONS",
            "QUERY LENGTH LIMIT",
            "INVALID EMAIL PROVIDED",
            "PLEASE ADD A VALID EMAIL",
            NULL
        };
        int i;

        for (i = 0; warn[i]; i++) {
            if (strstr(resp, warn[i])) {
                WCHAR wtmp[400];
                utf8_to_w(resp, wtmp, 400);
                g_net_throttled = 1;
                logw(L"[S] 接口返回限流/额度提示: %.300ls", wtmp);
                swprintf(err, cchErr,
                         L"接口限流或额度用尽(不是代码问题): %.200ls", wtmp);
                free(resp);
                return FALSE;
            }
        }
        if (strstr(resp, "\"responseStatus\":429") ||
            strstr(resp, "\"responseStatus\": 429")) {
            g_net_throttled = 1;
            logw(L"[S] 接口返回 429(请求太快或额度)");
            swprintf(err, cchErr, L"接口返回 429: 请求太快或当日额度用尽");
            free(resp);
            return FALSE;
        }
    }

    {
        char key[128];
        WCHAR keyW[64];
        lstrcpynW(keyW, g_cfg.outKey[0] ? g_cfg.outKey : L"translatedText", 64);
        WideCharToMultiByte(CP_UTF8, 0, keyW, -1, key, 128, NULL, NULL);
        ok = json_str_any(resp, key, out, cch);
        if (ok) logw(L"[S] 命中字段 \"%ls\": %.200ls", keyW, out);
    }
    if (!ok) {
        WCHAR wtmp[300];
        utf8_to_w(resp, wtmp, 300);
        swprintf(err, cchErr, L"返回里没有字段 \"%ls\"。原始响应: %.200ls",
                 g_cfg.outKey[0] ? g_cfg.outKey : L"translatedText", wtmp);
    }
    free(resp);
    return ok;
}

static BOOL req_ai(const WCHAR *src, const WCHAR *dst, const WCHAR *text,
                   WCHAR *out, int cch, WCHAR *err, int cchErr)
{
    WCHAR sysW[1200], hdr[1400];
    char *u8t = NULL, *u8s = NULL, *u8m = NULL;
    char *et = NULL, *es = NULL, *em = NULL;
    char *body = NULL, *resp = NULL;
    size_t need;
    BOOL ok = FALSE;

    subst_lang(g_cfg.aiPrompt, src, dst, sysW, 1200);
    u8t = w_to_utf8(text);
    u8s = w_to_utf8(sysW);
    u8m = w_to_utf8(g_cfg.aiModel[0] ? g_cfg.aiModel : L"gpt-4o-mini");
    if (!u8t || !u8s || !u8m) goto clean;

    need = strlen(u8t) * 6 + strlen(u8s) * 6 + strlen(u8m) * 6 + 512;
    et = (char *)malloc(strlen(u8t) * 6 + 16);
    es = (char *)malloc(strlen(u8s) * 6 + 16);
    em = (char *)malloc(strlen(u8m) * 6 + 16);
    body = (char *)malloc(need);
    if (!et || !es || !em || !body) goto clean;
    json_esc(u8t, et, (int)(strlen(u8t) * 6 + 16));
    json_esc(u8s, es, (int)(strlen(u8s) * 6 + 16));
    json_esc(u8m, em, (int)(strlen(u8m) * 6 + 16));

    snprintf(body, need,
        "{\"model\":\"%s\",\"temperature\":0,"
        "\"messages\":[{\"role\":\"system\",\"content\":\"%s\"},"
        "{\"role\":\"user\",\"content\":\"%s\"}]}",
        em, es, et);

    lstrcpyW(hdr, L"Content-Type: application/json; charset=utf-8\r\n");
    if (g_cfg.aiKey[0]) {
        lstrcatW(hdr, L"Authorization: Bearer ");
        lstrcatW(hdr, g_cfg.aiKey);
        lstrcatW(hdr, L"\r\n");
    }
    if (g_cfg.headers[0]) { /* 额外请求头: 多条用 | 分隔 */
        WCHAR tmp[512], *p, *q;
        lstrcpynW(tmp, g_cfg.headers, 512);
        p = tmp;
        while (*p) {
            q = wcschr(p, L'|');
            if (q) *q = 0;
            lstrcatW(hdr, p);
            lstrcatW(hdr, L"\r\n");
            if (!q) break;
            p = q + 1;
            while (*p == L' ') p++;
        }
    }

    logw(L"[Q] 待译(%d字): %.300ls", (int)lstrlenW(text), text);
    logw(L"[Q] POST %.400ls", g_cfg.aiUrl);
    log_snip(L"[Q] body:", body, 1000);
    if (!http_do(g_cfg.aiUrl, body, hdr, &resp, err, cchErr)) goto clean;
    log_snip(L"[R]", resp, 1200);

    ok = json_str_any(resp, "content", out, cch);
    if (ok) logw(L"[S] 命中字段 \"content\": %.200ls", out);
    if (!ok) {
        WCHAR wtmp[300];
        utf8_to_w(resp, wtmp, 300);
        swprintf(err, cchErr, L"返回里没有 content 字段。原始响应: %.200ls", wtmp);
    }

clean:
    if (u8t) free(u8t);
    if (u8s) free(u8s);
    if (u8m) free(u8m);
    if (et) free(et);
    if (es) free(es);
    if (em) free(em);
    if (body) free(body);
    if (resp) free(resp);
    return ok;
}

/* ---------------- 切块 + 缓存 ---------------- */

static int chunk_len(const WCHAR *p, int limit)
{
    int n = lstrlenW(p);
    int i, cut = 0;

    if (n <= limit) return n;
    for (i = 0; i < limit; i++) {
        WCHAR c = p[i];
        if (c == L'.' || c == L'!' || c == L'?' || c == L'；' || c == L'。' ||
            c == L'！' || c == L'？' || c == L';' || c == L'\n')
            cut = i + 1;
    }
    if (cut > limit / 3) return cut;
    for (i = limit; i > 0; i--)
        if (p[i] == L' ') return i;
    return limit;
}

#define CACHE_N 1024
static struct { DWORD h; WCHAR *v; } g_cache[CACHE_N];

/* 自检线程和翻译线程会同时摸缓存, 这里加一把锁, 免得 free 到别人正在读的串 */
static CRITICAL_SECTION g_clk;
static LONG g_clk_on;

static void cache_lock(void)
{
    if (InterlockedCompareExchange(&g_clk_on, 1, 0) == 0)
        InitializeCriticalSection(&g_clk);
    else
        while (g_clk_on != 2) Sleep(0);
    if (g_clk_on == 1) g_clk_on = 2;
    EnterCriticalSection(&g_clk);
}

static void cache_unlock(void)
{
    LeaveCriticalSection(&g_clk);
}

static DWORD fnv1a(const WCHAR *s)
{
    DWORD h = 2166136261u;
    while (*s) { h ^= (DWORD)(*s++); h *= 16777619u; }
    return h;
}

static DWORD cache_key(const WCHAR *src, const WCHAR *dst, const WCHAR *text)
{
    DWORD h = fnv1a(text);
    h ^= fnv1a(src) * 31u;
    h ^= fnv1a(dst) * 17u;
    return h;
}

/* 并行版: 拷进调用者的缓冲再返回, 不留悬空指针(3 个线程同时翻时必需) */
static BOOL cache_get_copy(DWORD k, WCHAR *out, int cch)
{
    int i;
    BOOL hit = FALSE;

    if (cch <= 0) return FALSE;
    out[0] = 0;
    cache_lock();
    for (i = 0; i < CACHE_N; i++)
        if (g_cache[i].v && g_cache[i].h == k) {
            lstrcpynW(out, g_cache[i].v, cch);
            hit = TRUE;
            break;
        }
    cache_unlock();
    return hit;
}

static void cache_put(DWORD k, const WCHAR *v)
{
    int i, slot = -1;

    cache_lock();
    for (i = 0; i < CACHE_N; i++) {
        if (g_cache[i].v && g_cache[i].h == k) { free(g_cache[i].v); g_cache[i].v = NULL; slot = i; break; }
        if (!g_cache[i].v && slot < 0) slot = i;
    }
    if (slot < 0) slot = (int)(k % CACHE_N);
    if (g_cache[slot].v) free(g_cache[slot].v);
    g_cache[slot].h = k;
    g_cache[slot].v = (WCHAR *)malloc(sizeof(WCHAR) * (lstrlenW(v) + 1));
    if (g_cache[slot].v) lstrcpyW(g_cache[slot].v, v);
    cache_unlock();
}

/* 只问"这条在不在缓存里", 不拿内容。
 * 用途: 命中缓存时别再往磁盘缓存追加一条同样的记录 —— 否则每翻一次同一页,
 * 文件里就多一份重复条目, 越用越胖(每条 100 字左右, 一本书几万条也顶得住,
 * 但毫无意义, 还会让下次 dc_load 多解析一堆废行)。 */
BOOL cache_has(const WCHAR *src, const WCHAR *dst, const WCHAR *in)
{
    WCHAR tmp[4];

    if (!in || !in[0]) return FALSE;
    return cache_get_copy(cache_key(src, dst, in), tmp, 4);
}

void cache_clear(void)
{
    int i;
    cache_lock();
    for (i = 0; i < CACHE_N; i++) {
        if (g_cache[i].v) free(g_cache[i].v);
        g_cache[i].v = NULL;
    }
    cache_unlock();
}

int g_cache_hits;
int g_net_throttled = 0;

/* 占位符保护的成活率。有的引擎会把 [[1]] 拆开或吃掉, 那就得重翻一遍(多花一次额度)。
 * 连续失败到 3 次就整体关掉: 与其每条都白烧两次请求, 不如老老实实按原文翻。 */
static LONG g_ph_ok, g_ph_bad;
static int  g_ph_off;   /* 本 job 内是否已撞上限流/额度, 让并行线程止损 */

/* ---------------- 代码标识符占位符保护 ----------------
 *
 * 问题(MyMemory 是段级机翻, 它不懂哪一段是"代码"):
 *   To activate the API, define UNICODE and/or _UNICODE before including <addin.h>.
 *   -> 要激活 API，请在包含  之前定义 UNICODE 和/或 _UNICODE<addin.h>。
 * "<addin.h>" 被整块挪到句尾, 原位留了两个空格, 句子读不通。
 *
 * 做法: 送翻之前把这类标识符换成一个纯 ASCII 的占位符 [[1]] [[2]] ...,
 * 让引擎只当它是编号, 回来再换回去。选 ASCII 方括号而不是 ⟦⟧ 这类花符号:
 * 后者在 UTF-8 下是三个字节, 经 %XX 编码后是九个字符, 引擎很容易把它拆开或吃掉;
 * [[1]] 编码后只有 %5B%5B1%5D%5D, 实测能原样穿过。
 *
 * 还原时容忍空格("[[ 1 ]]" 这种), 但只要有一个占位符没回来, 就判定这次不可信,
 * 由调用者丢掉保护重翻一遍 —— 宁可让标识符位置丑一点, 也不能把"[[2]]"写进页面。
 */
#define PH_MAX   32
#define PH_CCH   96

static BOOL is_word_ch(WCHAR c)
{
    return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') ||
           (c >= L'a' && c <= L'z') || c == L'_' || c == L'.' ||
           c == L'/' || c == L'\\' || c == L':' || c == L'-' || c == L'#';
}

/* 判断一段连着的词字符像不像"代码里的名字"。
 * 刻意保守: 正常英文单词(Pelles / add-in / end)一律不保护, 否则译文会被切得很碎。 */
static BOOL code_like(const WCHAR *t, int n)
{
    int i, upper = 0, lower = 0, digit = 0, us = 0, dot = -1;

    if (n < 2 || n > 64) return FALSE;
    for (i = 0; i < n; i++) {
        WCHAR c = t[i];
        if (c >= L'A' && c <= L'Z') upper++;
        else if (c >= L'a' && c <= L'z') lower++;
        else if (c >= L'0' && c <= L'9') digit++;
        else if (c == L'_') us++;
        else if (c == L'.') dot = i;
    }
    if (us) return TRUE;                       /* _UNICODE / AddIn_GetProjectType */
    if (dot > 0 && dot < n - 1) {              /* addin.h / hhctrl.ocx */
        int e = n - 1 - dot, ok = (e >= 1 && e <= 5);

        for (i = dot + 1; i < n && ok; i++)
            if (!((t[i] >= L'a' && t[i] <= L'z') || (t[i] >= L'A' && t[i] <= L'Z')))
                ok = 0;
        if (ok) return TRUE;
    }
    if (upper && !lower && !digit) return TRUE;   /* API / DLL / IDE / UNICODE */
    if (upper && digit && !lower) return TRUE;    /* PE64 / TLS13 */
    if (upper && lower && digit) return TRUE;     /* TLSv1.2 / Win10 / 0x7E04 */
    return FALSE;
}

/* 把 in 里的标识符换成 [[n]], 原文存进 ph[][], 返回替换处数 */
static int protect_code(const WCHAR *in, WCHAR *out, int cch,
                        WCHAR ph[][PH_CCH], int maxph)
{
    int i = 0, o = 0, n = 0;

    if (!out || cch <= 32) return 0;
    out[0] = 0;
    while (in[i] && o < cch - 24) {
        int len = 0, k;

        if (in[i] == L'<') {                   /* <addin.h> 整块带尖括号 */
            int j = i + 1;

            while (in[j] && in[j] != L'>' && in[j] != L' ' && in[j] != L'\t' && j - i <= 48)
                j++;
            if (in[j] == L'>' && j > i + 1) len = j - i + 1;
        }
        if (!len && is_word_ch(in[i])) {
            int j = i;

            while (in[j] && is_word_ch(in[j]) && j - i < 64) j++;
            while (j > i && (in[j - 1] == L'.' || in[j - 1] == L'-' || in[j - 1] == L'/' ||
                             in[j - 1] == L':' || in[j - 1] == L'#'))
                j--;                           /* 句末的句点不算名字的一部分 */
            if (code_like(in + i, j - i)) len = j - i;
        }
        if (len && n < maxph) {
            for (k = 0; k < len && k < PH_CCH - 1; k++) ph[n][k] = in[i + k];
            ph[n][k] = 0;
            n++;
            /* 带个 P: 纯数字的 [[1]] 出现在句首时, 引擎会当成列表编号输出 "1.",
             * 方括号就被它吃掉了(实测: "[[1]] message macros" -> "1. 职能")。
             * 加个字母之后不再像编号, 实测同句能原样返回。 */
            swprintf(out + o, cch - o, L"[[P%d]]", n);
            o += lstrlenW(out + o);
            i += len;
            continue;
        }
        out[o++] = in[i++];
        out[o] = 0;
    }
    return n;
}

/* 把 [[n]] 换回原文。全部还原返回处数; 有一个没回来返回 -1(调用者据此重翻) */
static BOOL is_cjk(WCHAR c)
{
    return (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF);
}

/* 可见 ASCII。补空格时用它而不是"字母数字", 因为标识符可能是 <addin.h> 这种
 * 以尖括号开头的, 只认字母数字会漏掉它两侧的空格。 */
static BOOL is_alnum(WCHAR c)
{
    return c >= 0x21 && c <= 0x7E;
}

static int restore_code(WCHAR *s, int cch, WCHAR ph[][PH_CCH], int nph)
{
    WCHAR tmp[9000];       /* 放栈上: 三个线程会同时进来, 不能是 static */
    int used[PH_MAX];
    int i = 0, o = 0, got = 0;

    if (nph <= 0) return 0;
    if (nph > PH_MAX) nph = PH_MAX;
    for (i = 0; i < PH_MAX; i++) used[i] = 0;
    i = 0;
    while (s[i] && o < 8800) {
        if (s[i] == L'[') {
            int j = i + 1, v = 0, nd = 0;

            while (s[j] == L' ') j++;
            if (s[j] == L'[') {
                j++;
                while (s[j] == L' ') j++;
                if (s[j] == L'P' || s[j] == L'p') {       /* [[P1]] 里的 P 可有可无 */
                    j++;
                    while (s[j] == L' ') j++;
                }
                while (s[j] >= L'0' && s[j] <= L'9' && nd < 3) {
                    v = v * 10 + (int)(s[j] - L'0'); j++; nd++;
                }
                while (s[j] == L' ') j++;
                if (nd && s[j] == L']') {
                    j++;
                    while (s[j] == L' ') j++;
                    if (s[j] == L']' && v >= 1 && v <= nph) {
                        const WCHAR *r = ph[v - 1];
                        int k = lstrlenW(r);
                        /* 汉字与 ASCII 之间补一个空格: 保护前原文本来就有空格,
                         * 但引擎在令牌两侧把空格吃了, 还原后就成了"要激活API" */
                        if (o > 0 && is_cjk(tmp[o - 1]) && k > 0 && is_alnum(r[0]) &&
                            o + k + 1 < 8800)
                            tmp[o++] = L' ';
                        if (o + k < 8800) { lstrcpyW(tmp + o, r); o += k; }
                        if (is_cjk(s[j + 1]) && k > 0 && is_alnum(r[k - 1]) && o + 1 < 8800)
                            tmp[o++] = L' ';
                        used[v - 1] = 1;
                        got++;
                        i = j + 1;
                        continue;
                    }
                }
            }
        }
        tmp[o++] = s[i++];
    }
    tmp[o] = 0;
    for (i = 0; i < nph; i++)
        if (!used[i]) return -1;
    lstrcpynW(s, tmp, cch);
    return got;
}

BOOL tr_text(const WCHAR *src, const WCHAR *dst, const WCHAR *in,
             WCHAR *out, int cch, WCHAR *err, int cchErr)
{
    const WCHAR *p;
    int limit = (g_cfg.mode == 1) ? 2500 : 400;
    DWORD ck;

    if (!in || !in[0]) { if (cch > 0) out[0] = 0; return TRUE; }
    if (cch <= 0) return FALSE;
    out[0] = 0;
    err[0] = 0;

    ck = cache_key(src, dst, in);
    if (cache_get_copy(ck, out, cch)) {
        InterlockedIncrement((LONG *)&g_cache_hits);
        logw(L"[S] 命中缓存(%d字): %.60ls", (int)lstrlenW(in), in);
        return TRUE;
    }

    logw(L"[T] 切块: 总长 %d 字, 单块上限 %d", (int)lstrlenW(in), limit);
    p = in;
    while (*p) {
        int take = chunk_len(p, limit);
        WCHAR piece[4096];
        WCHAR ppiece[9000];
        WCHAR one[8192];
        WCHAR ph[PH_MAX][PH_CCH];
        int nph, i;

        if (take >= 4096) take = 4095;
        for (i = 0; i < take && p[i]; i++) piece[i] = p[i];
        piece[i] = 0;

        one[0] = 0;
        if (!g_ph_off && g_ph_bad >= 3) {
            g_ph_off = 1;
            logw(L"[P] 占位符连续失败 %d 次, 本进程不再保护代码标识符", (int)g_ph_bad);
        }
        nph = g_ph_off ? 0 : protect_code(piece, ppiece, 9000, ph, PH_MAX);
        if (nph) logw(L"[P] 保护 %d 处代码, 第 1 处: %.48ls", nph, ph[0]);
        if (g_cfg.mode == 1) {
            if (!req_ai(src, dst, nph ? ppiece : piece, one, 8192, err, cchErr)) return FALSE;
        } else {
            if (!req_online(src, dst, nph ? ppiece : piece, one, 8192, err, cchErr)) return FALSE;
        }
        if (nph) {
            int back = restore_code(one, 8192, ph, nph);

            if (back < 0) {
                /* 引擎把某个占位符吃掉了/改写了。这一段不保护重翻一次:
                 * 宁可标识符位置丑, 也不能把 "[[2]]" 原样写进页面。 */
                InterlockedIncrement(&g_ph_bad);
                logw(L"[P] 占位符没全回来, 这一段丢掉保护重翻");
                one[0] = 0;
                if (g_cfg.mode == 1) {
                    if (!req_ai(src, dst, piece, one, 8192, err, cchErr)) return FALSE;
                } else {
                    if (!req_online(src, dst, piece, one, 8192, err, cchErr)) return FALSE;
                }
            } else {
                InterlockedIncrement(&g_ph_ok);
                logw(L"[P] 占位符全部还原 %d/%d", back, nph);
            }
        }
        logw(L"[S] 本块译文(%d字): %.300ls", (int)lstrlenW(one), one);
        if (out[0]) app(out, cch, L" ");
        app(out, cch, one);

        p += take;
        while (*p == L' ' || *p == L'\n' || *p == L'\r' || *p == L'\t') p++;
    }

    logw(L"[T] 汇总完成 %d 字, 写缓存%ls", (int)lstrlenW(out), out[0] ? L"" : L"(空译文, 不缓存)");
    if (out[0]) cache_put(ck, out);
    return out[0] ? TRUE : FALSE;
}

/* ---------------------------------------------------------------- 自检
 *
 * 工具栏"测试(&Z)"按钮用: 拿一句固定文本走一遍和正式翻译完全相同的通道,
 * 目的是把"网络到底通不通 / 接口到底认不认"这两件事分开看清楚。
 * 结果文字由调用者(界面线程)弹窗显示, 全部细节写日志, 便于事后排查。
 */
BOOL tr_selftest(WCHAR *msg, int cch)
{
    WCHAR out[4096], err[512], text[128];
    const WCHAR *url, *kind;
    DWORD t0, dt;
    BOOL ok;

    if (!msg || cch < 64) return FALSE;
    msg[0] = 0;
    out[0] = 0;
    err[0] = 0;

    kind = (g_cfg.mode == 1) ? L"AI 接口" :
           (g_cfg.mode == 3) ? L"在线接口 + mbedTLS 直连" : L"在线接口(系统栈)";
    url = (g_cfg.mode == 1) ? g_cfg.aiUrl : g_cfg.onlineUrl;

    logw(L"[TEST] ==================== 自检开始 ====================");
    logw(L"[TEST] 通道=%ls  地址=%ls", kind, url ? url : L"(空)");
    logw(L"[TEST] 语言 %ls -> %ls  ApplyMode=%d", g_cfg.src, g_cfg.dst, g_cfg.applyMode);
    if (g_cfg.mode == 3) tls_env_report();

    if (!url || !url[0]) {
        logw(L"[TEST] 地址为空, 直接返回");
        swprintf(msg, cch, L"接口地址是空的。\n\n请点“设置(&S)”填好 %ls 地址后再测。", kind);
        logw(L"[TEST] ==================== 自检结束 (配置缺失) ====================");
        return FALSE;
    }
    if (g_cfg.mode == 1 && !g_cfg.aiKey[0]) {
        logw(L"[TEST] AI 通道但 AiKey 为空, 仍然试一下");
    }

    /* 加时间戳, 保证不会命中缓存, 测的确实是网络 */
    swprintf(text, 128, L"Hello world %lu", (unsigned long)GetTickCount());
    logw(L"[TEST] 试译文本: %ls", text);

    t0 = GetTickCount();
    ok = tr_text(g_cfg.src, g_cfg.dst, text, out, 4096, err, 512);
    dt = GetTickCount() - t0;
    logw(L"[TEST] tr_text 返回 ok=%d 耗时 %lu ms", ok, (unsigned long)dt);
    logw(L"[TEST] 译文: %.500ls", out);
    logw(L"[TEST] 错误: %.500ls", err);

    if (ok && out[0]) {
        swprintf(msg, cch,
                 L"网络通, 翻译成功。用时 %lu ms\n\n"
                 L"通道: %ls\n原文: %ls\n译文: %ls",
                 (unsigned long)dt, kind, text, out);
    } else if (ok) {
        swprintf(msg, cch,
                 L"请求发出去了, 但拿回来的译文是空的。\n\n"
                 L"说明接口返回的 JSON 里没有找到“%ls”字段,\n"
                 L"检查设置里的“返回字段”或换个接口。",
                 g_cfg.outKey);
    } else {
        swprintf(msg, cch,
                 L"翻译失败。用时 %lu ms\n\n%ls\n\n"
                 L"详细过程看 DLL 同目录 ChmTransDll.log 里 [TEST] 开头那几行。",
                 (unsigned long)dt, err[0] ? err : L"(没有错误文字)");
    }
    logw(L"[TEST] ==================== 自检结束 ok=%d ====================", ok);
    return ok;
}

/* ---------------- 段落缓存落盘(与 .chm 同目录) ----------------
 *
 * 目标: 同一本 CHM 译过一次之后, 下次(甚至下次开机)点翻译/原译,
 * 优先从本地拿, 网络只补缺的那些段落。
 *
 * 文件: <chm目录>\<chm名>.<目标语言>.chmtrans.txt
 * 格式(纯文本, 但字段带字节长度, 正文里有换行/引号也不会坏):
 *
 *   #ChmTrans-Cache v1
 *   #src=en dst=zh-CN
 *   <原文字节数>|<译文字节数>\n
 *   <原文 utf-8 bytes>\n
 *   <译文 utf-8 bytes>\n
 *
 * 追加写, 不改旧记录; 读的时候后写覆盖先写(靠内存缓存 put 覆盖)。
 */

static WCHAR g_dcpath[MAX_PATH];

static void dc_make_path(const WCHAR *chm, const WCHAR *dst, WCHAR *out, int cch)
{
    WCHAR dir[MAX_PATH], base[MAX_PATH];
    WCHAR *s;
    const WCHAR *name;
    int i;

    out[0] = 0;
    if (!chm || !chm[0]) return;
    lstrcpynW(dir, chm, MAX_PATH);
    s = wcsrchr(dir, L'\\');
    if (s) {
        *(s + 1) = 0;
        name = chm + (s - dir) + 1;
    } else {
        dir[0] = 0;
        name = chm;
    }
    lstrcpynW(base, name, MAX_PATH);
    s = wcsrchr(base, L'.');
    if (s) *s = 0;                       /* 去掉 .chm */

    /* 目标语言里的怪字符清掉, 免得文件名非法 */
    for (i = 0; dst[i] && i < 32; i++) {
        WCHAR c = dst[i];
        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
            c == L'"' || c == L'<' || c == L'>' || c == L'|') continue;
        {
            int n = lstrlenW(out);
            if (n < cch - 1) out[n] = c, out[n + 1] = 0;
        }
    }
    /* 拼: dir + base + "." + dst + ".chmtrans.txt" */
    {
        WCHAR tail[MAX_PATH];

        swprintf(tail, MAX_PATH, L"%ls.%ls.chmtrans.txt", base, out);
        lstrcpynW(out, dir, cch);
        lstrcatW(out, tail);
    }
}

const WCHAR *dc_path(void) { return g_dcpath; }

/* 跳过一条记录的 CRLF 收尾。
 * 这里曾经是 fgetc(f) 跳一个字节, 而 dc_append() 写的是 "\r\n" 两个字节 ——
 * 只吃掉 '\r' 的话, 接下来 fread(nt) 会把 '\n' 当译文第一个字节读进来, 于是
 * 每条缓存译文都变成 "\n + 原文少最后一个字节"(最后一个字节被 UTF-8 解码器补成替换符),
 * esc_html() 再把 '\n' 换成 4 个字符的 <br>, 表现为日志里 "缓存命中后每段多 4 字",
 * 页面上则是译文开头多一行、末尾掉一个字。
 * 别管写的时候是 \r\n 还是 \n, 一律读到 '\n' 为止。 */
static void skip_eol(FILE *f)
{
    int c;

    while ((c = fgetc(f)) != EOF && c != '\n')
        ;
}

int dc_load(const WCHAR *chm, const WCHAR *src, const WCHAR *dst)
{
    WCHAR p[MAX_PATH];
    FILE *f;
    char line[512];
    int n = 0, bad = 0;

    dc_make_path(chm, dst, p, MAX_PATH);
    lstrcpynW(g_dcpath, p, MAX_PATH);
    if (!p[0]) return 0;

    f = _wfopen(p, L"rb");
    if (!f) {
        logw(L"[K] 还没有本地缓存文件(第一次翻这本书): %ls", p);
        return 0;
    }
    if (!fgets(line, sizeof(line), f) || strncmp(line, "#ChmTrans-Cache", 15) != 0) {
        logw(L"[K] 缓存文件格式不对, 忽略: %ls", p);
        fclose(f);
        return 0;
    }
    /* v20.9 起译文多了"代码标识符占位符保护", 旧文件里存的可能是标识符被挪位的译文,
     * 这类记录 key 是按原文算的, 照样会命中, 用户会以为没修好。所以只认 v2:
     * 见到 v1 直接删文件, 下一轮翻译会重建(dc_append 会补表头)。 */
    if (strstr(line, " v2") == NULL) {
        logw(L"[K] 旧版缓存(v1)不兼容, 已删除, 下次翻译重建: %ls", p);
        fclose(f);
        DeleteFileW(p);
        return 0;
    }
    while (fgets(line, sizeof(line), f)) {
        int nb = 0, nt = 0;
        char *sb, *tb;
        WCHAR *ws, *wt;

        if (line[0] == '#') continue;
        if (sscanf(line, "%d|%d", &nb, &nt) != 2) continue;
        if (nb <= 0 || nb > 200000 || nt < 0 || nt > 200000) { bad++; continue; }
        sb = (char *)malloc((size_t)nb + 1);
        tb = (char *)malloc((size_t)nt + 1);
        if (!sb || !tb) { if (sb) free(sb); if (tb) free(tb); break; }
        if ((int)fread(sb, 1, (size_t)nb, f) != nb) { free(sb); free(tb); break; }
        sb[nb] = 0;
        skip_eol(f);                               /* 跳过 \r\n */
        if (nt && (int)fread(tb, 1, (size_t)nt, f) != nt) { free(sb); free(tb); break; }
        tb[nt] = 0;
        skip_eol(f);

        ws = (WCHAR *)calloc((size_t)nb * 2 + 2, sizeof(WCHAR));
        wt = (WCHAR *)calloc((size_t)nt * 2 + 2, sizeof(WCHAR));
        if (ws && wt) {
            utf8_to_w(sb, ws, nb * 2 + 2);
            utf8_to_w(tb, wt, nt * 2 + 2);
            if (ws[0] && wt[0]) {
                cache_put(cache_key(src, dst, ws), wt);
                n++;
            }
        }
        if (ws) free(ws);
        if (wt) free(wt);
        free(sb);
        free(tb);
    }
    fclose(f);
    logw(L"[K] 读本地缓存 %ls: %d 条可用%ls", p, n, bad ? L" (有坏记录已跳过)" : L"");
    return n;
}

void dc_append(const WCHAR *chm, const WCHAR *src, const WCHAR *dst,
               const WCHAR *in, const WCHAR *out)
{
    WCHAR p[MAX_PATH];
    FILE *f;
    char *sb, *tb;
    int nb, nt;
    int isNew = 0;

    if (!chm || !chm[0] || !in || !in[0] || !out || !out[0]) return;
    dc_make_path(chm, dst, p, MAX_PATH);
    if (!p[0]) return;

    f = _wfopen(p, L"ab");
    if (!f) {
        logw(L"[K] 缓存文件写不开(目录只读?): %ls", p);
        return;
    }
    {
        /* 别用 ftell 判断空文件: 以 "ab" 打开时文件指针还没定位到末尾,
         * Pelles C 这时候 ftell 给的是 0, 于是每追加一条都当成"新文件",
         * 表头被重复写了 10 遍(日志里 10 个"新建缓存文件"就是这么来的)。
         * 想要真实长度, 先 fseek 到末尾再 tell。 */
        long sz = -1;

        if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
        if (sz == 0) isNew = 1;
    }
    if (isNew) {
        char *s8 = w_to_utf8(src), *d8 = w_to_utf8(dst);

        fprintf(f, "#ChmTrans-Cache v2\r\n#src=%s dst=%s\r\n",
                s8 ? s8 : "?", d8 ? d8 : "?");
        if (s8) free(s8);
        if (d8) free(d8);
        /* 上面那行 src 只是个说明, 读取时按配置来, 不依赖它 */
        logw(L"[K] 新建缓存文件: %ls", p);
    }
    sb = w_to_utf8(in);
    tb = w_to_utf8(out);
    if (!sb || !tb) { if (sb) free(sb); if (tb) free(tb); fclose(f); return; }
    nb = (int)strlen(sb);
    nt = (int)strlen(tb);
    fprintf(f, "%d|%d\r\n", nb, nt);
    fwrite(sb, 1, (size_t)nb, f);
    fputc('\r', f); fputc('\n', f);
    fwrite(tb, 1, (size_t)nt, f);
    fputc('\r', f); fputc('\n', f);
    fclose(f);
    free(sb);
    free(tb);
}

void dc_clear(void)
{
    cache_clear();
    if (g_dcpath[0] && DeleteFileW(g_dcpath))
        logw(L"[K] 已删除本地缓存文件: %ls", g_dcpath);
    else if (g_dcpath[0])
        logw(L"[K] 删除缓存文件失败(或不存在): %ls (%lu)", g_dcpath,
             (unsigned long)GetLastError());
}

