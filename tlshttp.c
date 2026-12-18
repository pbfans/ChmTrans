/* tlshttp.c -- Mode=3: mbedTLS 直连 HTTPS, 完全不用 Windows 的 TLS/WinHTTP/WinINet
 *
 * 为什么要这条通道:
 *   WinHTTP / WinINet 的加密都落在系统 SSPI(Schannel) 上, Win7 的 Schannel
 *   没有 ECDSA 证书套件、也没有 CHACHA20, 而 api.mymemory.translated.net 只发
 *   ECDHE-RSA/ECDSA + AES-GCM 或 CHACHA20 这类组合, 系统层永远握手失败
 *   (0x90317 / 12018 / 12057 / 12175 那一串)。装 KB3140245 也只能补到
 *   "TLS1.2 可用", 补不出套件, 所以系统这条路在 Win7 上是死路。
 *
 *   这里把 TLS 整个搬进 DLL: mbedTLS 自带密码学、自带套件表, 只借系统的
 *   socket 和 CryptGenRandom。
 *
 * v20.2 的三处性能改造(协议逻辑不变, 只是不再重复干同样的活):
 *   1) 进程级共享: CA 链(113 张)只解析一次, entropy/DRBG 只播种一次,
 *      ssl_config 只建一次; conf 的 f_rng 指到 g_rng(), 里面用锁串行化,
 *      多线程并发握手也不会把 DRBG 状态搅乱。
 *   2) 连接复用: 同一 host:port 的空闲连接留在池里(默认 45 秒), 下一段翻译
 *      直接在老连接上发第二个请求, 不再 TCP + TLS 握手。为了能安全复用,
 *      收响应改成"按 Content-Length / chunked 判定收全", 不再傻等到对端关连接。
 *   3) 会话恢复: 握手成功后缓存 session(ticket), 新建连接时先试
 *      mbedtls_ssl_set_session(), 命中就省掉完整握手的证书链校验往返。
 *
 * 分工(tlshttp.c 全包):
 *   DNS/TCP   -> getaddrinfo + 非阻塞 connect + select 超时
 *   TLS       -> mbedtls_ssl_*  (bio 回调挂在自己的 socket 上)
 *   HTTP      -> 自己拼 GET/POST, 自己剥响应头, 自己解 chunked, 自己跟 301-308
 *   根证书    -> 内置在 cacert_pem.c(编译进 DLL), 也支持 <DLL目录>\cacert.pem 覆盖
 *
 * 对外接口:
 *   BOOL tls_http_get (url, hdr, &body, &blen, err, cchErr);          // GET
 *   BOOL tls_http_req (url, post, hdr, &body, &blen, err, cchErr);    // GET / POST
 *   void tls_env_report(void);
 *
 * 限制(有意为之):
 *   1) POST 用 Content-Length, 不做 chunked 上传。
 *   2) 不实现代理隧道(CONNECT)。设置了 Proxy 时本通道直连, 并在日志里说明。
 *   3) 只支持 http:// 与 https://; 跳转自己跟, 最多 3 次; 响应上限 4 MB。
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>

#include "common.h"

#include <mbedtls/ssl.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/error.h>
#include <mbedtls/version.h>

#pragma comment(lib, "ws2_32.lib")

/* net_sockets.c 没编进来, 这几个错误码照它的取值自己补 */
#ifndef MBEDTLS_ERR_NET_SEND_FAILED
#define MBEDTLS_ERR_NET_SEND_FAILED  -0x004E
#endif
#ifndef MBEDTLS_ERR_NET_RECV_FAILED
#define MBEDTLS_ERR_NET_RECV_FAILED  -0x004C
#endif

int g_http_429 = 0;              /* 最近一次响应是不是 429(限流), 供上层判断 */

#define TMO_CONN   12000                 /* 建连超时 ms */
#define TMO_IO     20000                 /* 单次收发超时 ms */
#define MAX_BODY   (4 * 1024 * 1024)
#define MAX_REDIR  3
#define KA_IDLE    45000                 /* 空闲连接保留时长 ms */
#define KA_SLOTS   3                     /* 连接池槽位: 与并行翻译的线程数对齐 */

/* 内置根证书 (cacert_pem.c 生成) */
extern const int         g_ca_chunk_n;
extern const int         g_ca_chunk_len[];
extern const char *const g_ca_chunk[];

/* ---------------------------------------------------------------- 小工具 */

static char *wc2u8(const WCHAR *w)
{
    int n;
    char *o;

    if (!w) return NULL;
    n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    o = (char *)malloc(n);
    if (!o) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, o, n, NULL, NULL);
    return o;
}

static void u82wc(const char *s, WCHAR *out, int cch)
{
    if (cch <= 0) return;
    out[0] = 0;
    if (!s) return;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cch);
    out[cch - 1] = 0;
}

/* mbedTLS 的负数返回值 -> 可读文字, 顺便保留十六进制方便查 */
static void tls_errmsg(int ret, WCHAR *out, int cch)
{
    char b[256];
    WCHAR w[400];

    b[0] = 0;
    mbedtls_strerror(ret, b, (size_t)sizeof b);
    u82wc(b, w, 400);
    swprintf(out, cch, L"err=%d(0x%04X) %ls", ret, (unsigned)(-ret), w);
}

static DWORD now_ms(void) { return GetTickCount(); }

/* ---------------------------------------------------------------- Winsock */

static BOOL g_ws;

static BOOL ws_up(void)
{
    WSADATA wd;

    if (g_ws) return TRUE;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) {
        logw(L"[M] WSAStartup 失败, 错误码 %d", WSAGetLastError());
        return FALSE;
    }
    g_ws = TRUE;
    logw(L"[M] Winsock 就绪, 版本 %d.%d", (int)LOBYTE(wd.wVersion), (int)HIBYTE(wd.wVersion));
    return TRUE;
}

/* ---------------------------------------------------------------- URL 解析 */

typedef struct {
    int  tls;                /* 1 = https */
    char host[256];
    char port[8];
    char path[4096];         /* 含查询串, 至少是 "/" */
} TUrl;

static BOOL url_split(const WCHAR *w, TUrl *u)
{
    char *s, *p, *q;
    BOOL ok = FALSE;

    ZeroMemory(u, sizeof *u);
    s = wc2u8(w);
    if (!s) return FALSE;

    p = s;
    if (_strnicmp(p, "https://", 8) == 0) { u->tls = 1; p += 8; lstrcpyA(u->port, "443"); }
    else if (_strnicmp(p, "http://", 7) == 0) { u->tls = 0; p += 7; lstrcpyA(u->port, "80"); }
    else {
        logw(L"[M] URL 只支持 http/https: %.200ls", w);
        free(s);
        return FALSE;
    }

    q = p;
    while (*q && *q != '/' && *q != ':' && *q != '?' && *q != '#') q++;
    if (q == p || (q - p) >= (int)sizeof u->host) goto done;
    memcpy(u->host, p, (size_t)(q - p));
    u->host[q - p] = 0;

    if (*q == ':') {
        int i = 0;
        q++;
        while (*q >= '0' && *q <= '9' && i < 7) u->port[i++] = *q++;
        u->port[i] = 0;
    }

    if (*q == 0) lstrcpyA(u->path, "/");
    else if (*q == '/') lstrcpynA(u->path, q, (int)sizeof u->path);
    else {
        u->path[0] = '/';
        lstrcpynA(u->path + 1, q, (int)sizeof u->path - 1);
    }
    ok = TRUE;

done:
    free(s);
    return ok;
}

/* ---------------------------------------------------------------- 传输层 */

typedef struct {
    SOCKET s;
} Raw;

static int raw_send(void *ctx, const unsigned char *buf, size_t len)
{
    Raw *t = (Raw *)ctx;
    int n = send(t->s, (const char *)buf, (int)len, 0);

    if (n == SOCKET_ERROR) {
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_WRITE;
        if (e == WSAETIMEDOUT)   return MBEDTLS_ERR_SSL_TIMEOUT;
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return n;
}

static int raw_recv(void *ctx, unsigned char *buf, size_t len)
{
    Raw *t = (Raw *)ctx;
    int n = recv(t->s, (char *)buf, (int)len, 0);

    if (n == SOCKET_ERROR) {
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_READ;
        if (e == WSAETIMEDOUT)   return MBEDTLS_ERR_SSL_TIMEOUT;
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    if (n == 0) return 0;                 /* 对端关闭: mbedTLS 当 EOF */
    return n;
}

/* ---------------------------------------------------------------- 连接对象 */

typedef struct {
    SOCKET                     s;
    int                        tls;
    char                       host[256];
    char                       port[8];
    mbedtls_ssl_context        ssl;
    BOOL                       ssl_ready;   /* ssl 已初始化且握手完成 */
    BOOL                       fresh;       /* 本次是新建的(不是从池里复用的) */
    Raw                        raw;
} Conn;

/* 进程级共享状态: CA 链 / 熵源 / ssl_config / 会话缓存 / 空闲连接池 */
static struct {
    LONG                       lock_state;   /* 0=未初始化 1=初始化中 2=就绪 */
    CRITICAL_SECTION           lk;
    BOOL                       inited;
    mbedtls_entropy_context    ent;
    mbedtls_ctr_drbg_context   drbg;         /* 全进程一份, 靠 g_rng() 里的锁串行化 */
    mbedtls_ssl_config         conf;
    mbedtls_x509_crt           ca;
    mbedtls_ssl_session       *sess;         /* 上次成功握手的会话(只留一套, 够用) */
    char                       sess_host[256];
    Conn                      *ka[KA_SLOTS]; /* 空闲连接池(每个并行线程一个槽位) */
    DWORD                      ka_tick[KA_SLOTS];
    int                        n_handshake;
    int                        n_resume;
    int                        n_reuse;
} G;

/* 注意: 这把锁是懒初始化的。tls_env_report() 在注入后立刻就会被调用,
 * 那一刻还没发过任何请求, 锁还是全 0 —— 直接 EnterCriticalSection 会在
 * ntdll 里吃 0xC0000005(v20.2 第一版就崩在这)。所以锁的每一处使用都必须
 * 先过 g_lock_ready()。 */
static BOOL g_lock_ready(void)
{
    return InterlockedCompareExchange(&G.lock_state, 2, 2) == 2;
}

static void lockg(void)
{
    if (g_lock_ready()) EnterCriticalSection(&G.lk);
}

static void unlockg(void)
{
    if (g_lock_ready()) LeaveCriticalSection(&G.lk);
}

static void lock_init(void)
{
    if (InterlockedCompareExchange(&G.lock_state, 1, 0) == 0) {
        InitializeCriticalSection(&G.lk);
        InterlockedExchange(&G.lock_state, 2);
    } else {
        while (InterlockedCompareExchange(&G.lock_state, 2, 2) != 2) Sleep(0);
    }
}

/* mbedTLS 的 f_rng 签名是 (void *p_rng, ...)。conf 是进程级共享的,
 * 所以 p_rng 只能给一个全局 DRBG; 并发进来时用那把锁串行化,
 * 这样既满足"RNG 只有一份", 又不会被两个翻译线程同时搅乱内部状态。 */
static int g_rng(void *ctx, unsigned char *out, size_t len)
{
    int ret;

    (void)ctx;
    lockg();
    ret = mbedtls_ctr_drbg_random(&G.drbg, out, len);
    unlockg();
    return ret;
}

/* ---------------------------------------------------------------- 根证书 */

/* 内置证书拼成一块连续缓冲。分块是为了绕开编译器对单个字符串字面量的长度限制。 */
static char *ca_builtin(int *plen)
{
    int i, total = 0;
    char *buf, *p;

    for (i = 0; i < g_ca_chunk_n; i++) total += g_ca_chunk_len[i];
    if (total <= 0) return NULL;
    buf = (char *)malloc((size_t)total + 1);
    if (!buf) return NULL;
    for (p = buf, i = 0; i < g_ca_chunk_n; i++) {
        memcpy(p, g_ca_chunk[i], (size_t)g_ca_chunk_len[i]);
        p += g_ca_chunk_len[i];
    }
    *p = 0;
    if (plen) *plen = total + 1;      /* mbedtls_x509_crt_parse 要含结尾 0 */
    return buf;
}

/* 证书加载顺序: 内置, 再叠加 <DLL目录>\cacert.pem(存在才用)。只在进程内做一次。 */
static int ca_load_once(mbedtls_x509_crt *ca, WCHAR *err, int cchErr)
{
    char *buf;
    int len = 0, ret;

    buf = ca_builtin(&len);
    if (!buf) {
        lstrcpynW(err, L"内置根证书缓冲申请失败", cchErr);
        return -1;
    }
    {
        int cnt = 0;
        const char *q = buf;
        while ((q = strstr(q, "BEGIN CERTIFICATE")) != NULL) { cnt++; q += 16; }
        logw(L"[M] 内置根证书: %d 张, %d 字节, %d 块", cnt, len - 1, g_ca_chunk_n);
    }
    ret = mbedtls_x509_crt_parse(ca, (const unsigned char *)buf, (size_t)len);
    free(buf);

    if (ret < 0) {
        WCHAR e2[400];
        tls_errmsg(ret, e2, 400);
        logw(L"[M] 内置根证书解析失败: %ls", e2);
        lstrcpynW(err, L"内置根证书解析失败", cchErr);
        return -1;
    }

    {
        WCHAR p[MAX_PATH], *s;
        FILE *f;

        GetModuleFileNameW(g_hinst, p, MAX_PATH);
        s = wcsrchr(p, L'\\');
        if (s) *(s + 1) = 0;
        lstrcatW(p, L"cacert.pem");
        f = _wfopen(p, L"rb");
        if (f) {
            long sz;
            char *fb;

            fseek(f, 0, SEEK_END);
            sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0 && sz < 8 * 1024 * 1024) {
                fb = (char *)malloc((size_t)sz + 1);
                if (fb) {
                    size_t rd = fread(fb, 1, (size_t)sz, f);
                    int r2;
                    fb[rd] = 0;
                    r2 = mbedtls_x509_crt_parse(ca, (const unsigned char *)fb, rd + 1);
                    logw(L"[M] 追加外部证书 %ls: %ls (%ld 字节)", p,
                         r2 == 0 ? L"成功" : L"解析失败", sz);
                    free(fb);
                }
            } else {
                logw(L"[M] 外部证书文件大小异常(%ld), 跳过", sz);
            }
            fclose(f);
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- 全局初始化 */

/* 只做一次的: Winsock、熵源、ssl_config、CA 链 */
static BOOL tlsg_up(WCHAR *err, int cchErr)
{
    int ret;
    WCHAR e2[400];

    lock_init();
    lockg();
    if (G.inited) { unlockg(); return TRUE; }

    if (!ws_up()) {
        lstrcpynW(err, L"Winsock 初始化失败", cchErr);
        unlockg();
        return FALSE;
    }

    mbedtls_entropy_init(&G.ent);
    mbedtls_ctr_drbg_init(&G.drbg);
    mbedtls_x509_crt_init(&G.ca);
    mbedtls_ssl_config_init(&G.conf);

    ret = mbedtls_ctr_drbg_seed(&G.drbg, mbedtls_entropy_func, &G.ent,
                                (const unsigned char *)"ChmTrans-tls", 12);
    if (ret != 0) {
        tls_errmsg(ret, e2, 400);
        swprintf(err, cchErr, L"随机数初始化失败 %ls", e2);
        logw(L"[M] 随机数初始化失败 %ls", e2);
        unlockg();
        return FALSE;
    }

    if (ca_load_once(&G.ca, err, cchErr) != 0) {
        unlockg();
        return FALSE;
    }

    ret = mbedtls_ssl_config_defaults(&G.conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        tls_errmsg(ret, e2, 400);
        swprintf(err, cchErr, L"TLS 配置失败 %ls", e2);
        unlockg();
        return FALSE;
    }
    mbedtls_ssl_conf_rng(&G.conf, g_rng, NULL);   /* 漏了这句就是 -0x7400 NO_RNG */
    mbedtls_ssl_conf_authmode(&G.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&G.conf, &G.ca, NULL);
#if defined(MBEDTLS_SSL_SESSION_TICKETS)
    mbedtls_ssl_conf_session_tickets(&G.conf, MBEDTLS_SSL_SESSION_TICKETS_ENABLED);
#endif

    G.inited = TRUE;
    logw(L"[M] mbedTLS 全局初始化完成: CA 链/熵源/配置各一份, 之后所有连接共用");
    unlockg();
    return TRUE;
}

/* ---------------------------------------------------------------- TCP */

static SOCKET tcp_open(const TUrl *u, WCHAR *err, int cchErr)
{
    ADDRINFOA hints, *res = NULL, *ai;
    SOCKET s = INVALID_SOCKET;

    ZeroMemory(&hints, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    logw(L"[M] DNS 解析 %S:%S ...", u->host, u->port);
    if (getaddrinfo(u->host, u->port, &hints, &res) != 0) {
        int e = WSAGetLastError();
        swprintf(err, cchErr, L"DNS 解析 %S 失败 (WSA=%d)", u->host, e);
        logw(L"[M] DNS 失败 WSA=%d", e);
        return INVALID_SOCKET;
    }

    for (ai = res; ai; ai = ai->ai_next) {
        u_long nb = 1;
        int rc;
        char ip[64];

        ip[0] = 0;
        getnameinfo(ai->ai_addr, (int)ai->ai_addrlen, ip, (DWORD)sizeof ip, NULL, 0,
                    NI_NUMERICHOST);
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) continue;

        ioctlsocket(s, FIONBIO, &nb);
        rc = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
        if (rc == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) {
                fd_set wf, ef;
                struct timeval tv;
                int soerr = 0, sl = (int)sizeof soerr;

                FD_ZERO(&wf); FD_SET(s, &wf);
                FD_ZERO(&ef); FD_SET(s, &ef);
                tv.tv_sec = TMO_CONN / 1000;
                tv.tv_usec = (TMO_CONN % 1000) * 1000;
                rc = select(0, NULL, &wf, &ef, &tv);
                if (rc <= 0) {
                    logw(L"[M] 连接 %S:%S(%S) 超时/失败 rc=%d WSA=%d",
                         u->host, u->port, ip[0] ? ip : "?", rc, WSAGetLastError());
                    closesocket(s); s = INVALID_SOCKET; continue;
                }
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soerr, &sl);
                if (soerr) {
                    logw(L"[M] 连接 %S(%S) 出错 SO_ERROR=%d", u->host,
                         ip[0] ? ip : "?", soerr);
                    closesocket(s); s = INVALID_SOCKET; continue;
                }
            } else {
                logw(L"[M] 连接 %S(%S) 失败 WSA=%d", u->host, ip[0] ? ip : "?", e);
                closesocket(s); s = INVALID_SOCKET; continue;
            }
        }

        nb = 0;
        ioctlsocket(s, FIONBIO, &nb);
        {
            DWORD t = TMO_IO;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, (int)sizeof t);
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, (int)sizeof t);
        }
        {
            BOOL on = TRUE;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, (int)sizeof on);
        }
        logw(L"[M] TCP 已连接 %S:%S (%S)", u->host, u->port, ip[0] ? ip : "?");
        break;
    }

    freeaddrinfo(res);
    if (s == INVALID_SOCKET) {
        swprintf(err, cchErr, L"连不上 %S:%S", u->host, u->port);
        return INVALID_SOCKET;
    }
    return s;
}

/* ---------------------------------------------------------------- 会话缓存 */

static void sess_store(const char *host, mbedtls_ssl_context *ssl)
{
    mbedtls_ssl_session *ns = (mbedtls_ssl_session *)calloc(1, sizeof(mbedtls_ssl_session));

    if (!ns) return;
    mbedtls_ssl_session_init(ns);
    if (mbedtls_ssl_get_session(ssl, ns) != 0) {
        mbedtls_ssl_session_free(ns);
        free(ns);
        return;
    }
    lockg();
    if (G.sess) {
        mbedtls_ssl_session_free(G.sess);
        free(G.sess);
    }
    G.sess = ns;
    lstrcpynA(G.sess_host, host, (int)sizeof G.sess_host);
    unlockg();
    logw(L"[M] 已缓存会话(ticket), 下次新建连接可省一个往返");
}

/* ---------------------------------------------------------------- 连接生命周期 */

static void conn_free(Conn *c)
{
    if (!c) return;
    if (c->ssl_ready) {
        mbedtls_ssl_close_notify(&c->ssl);     /* 尽量礼貌地关, 失败不管 */
        mbedtls_ssl_free(&c->ssl);
        c->ssl_ready = FALSE;
    }
    if (c->s != INVALID_SOCKET) closesocket(c->s);
    c->s = INVALID_SOCKET;
    free(c);
}

/* 新建连接(必要时握手) */
static Conn *conn_new(const TUrl *u, WCHAR *err, int cchErr)
{
    Conn *c;
    int ret;
    WCHAR e2[400];
    DWORD t0;
    BOOL  tried_resume = FALSE;

    c = (Conn *)calloc(1, sizeof(Conn));
    if (!c) { lstrcpynW(err, L"内存不足", cchErr); return NULL; }
    c->s = INVALID_SOCKET;
    c->tls = u->tls;
    lstrcpynA(c->host, u->host, (int)sizeof c->host);
    lstrcpynA(c->port, u->port, (int)sizeof c->port);
    c->fresh = TRUE;

    c->s = tcp_open(u, err, cchErr);
    if (c->s == INVALID_SOCKET) { free(c); return NULL; }
    c->raw.s = c->s;

    if (!u->tls) return c;                     /* 明文 http, 到此为止 */

    mbedtls_ssl_init(&c->ssl);

    ret = mbedtls_ssl_setup(&c->ssl, &G.conf);
    if (ret != 0) {
        tls_errmsg(ret, e2, 400);
        swprintf(err, cchErr, L"TLS 上下文初始化失败 %ls", e2);
        conn_free(c);
        return NULL;
    }
    mbedtls_ssl_set_bio(&c->ssl, &c->raw, raw_send, raw_recv, NULL);
    mbedtls_ssl_set_hostname(&c->ssl, u->host);

    /* 会话恢复: 命中就少一次证书链校验的往返 */
    tried_resume = FALSE;
    {
        BOOL got = FALSE;

        lockg();
        if (G.sess && lstrcmpA(G.sess_host, u->host) == 0) {
            if (mbedtls_ssl_set_session(&c->ssl, G.sess) == 0) got = TRUE;
        }
        unlockg();
        if (got) {
            tried_resume = TRUE;
            G.n_resume++;
            logw(L"[M] 带了上次的会话票据, 尝试恢复会话");
        }
    }

    logw(L"[M] TLS 握手开始, 目标主机 %S", u->host);
    G.n_handshake++;
    t0 = now_ms();
    for (;;) {
        ret = mbedtls_ssl_handshake(&c->ssl);
        if (ret == 0) break;
        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        tls_errmsg(ret, e2, 400);
        swprintf(err, cchErr, L"TLS 握手失败 %ls", e2);
        {
            uint32_t vr = mbedtls_ssl_get_verify_result(&c->ssl);
            if (vr != 0) {
                char vb[512];
                WCHAR vw[600];
                vb[0] = 0;
                mbedtls_x509_crt_verify_info(vb, (size_t)sizeof vb, "  ! ", vr);
                u82wc(vb, vw, 600);
                logw(L"[M] 证书校验结果: 0x%08lX%ls", (unsigned long)vr, vw);
            }
        }
        conn_free(c);
        return NULL;
    }

    {
        uint32_t vr = mbedtls_ssl_get_verify_result(&c->ssl);
        const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&c->ssl);
        char dn[512];

        dn[0] = 0;
        if (peer) mbedtls_x509_dn_gets(dn, sizeof dn, &peer->subject);
        logw(L"[M] TLS 已建立: %S / %S", mbedtls_ssl_get_version(&c->ssl),
             mbedtls_ssl_get_ciphersuite(&c->ssl));
        logw(L"[M] 服务器证书主体: %S", dn[0] ? dn : "?");
        if (vr != 0) {
            char vb[512];
            WCHAR vw[600];
            vb[0] = 0;
            mbedtls_x509_crt_verify_info(vb, (size_t)sizeof vb, "  ! ", vr);
            u82wc(vb, vw, 600);
            logw(L"[M] 警告: 校验位非 0 0x%08lX%ls", (unsigned long)vr, vw);
        }
        /* 2.28 的公开头里没有 session_reused(), 这里不去猜"恢复成功没成功":
         * 直接刷新缓存 —— 服务端常在恢复时发新票据, 覆盖旧的正好续期。
         * 想判断恢复有没有生效, 看这一行的握手耗时: 恢复了通常是几十毫秒。 */
        logw(L"[M] 握手耗时 %lu ms%ls", (unsigned long)(now_ms() - t0),
             tried_resume ? L" (带票据)" : L"");
        sess_store(u->host, &c->ssl);
    }

    c->ssl_ready = TRUE;
    return c;
}

/* 从池里取一个可复用连接; 没有就返回 NULL */
static Conn *conn_take(const TUrl *u)
{
    Conn *c = NULL;

    {
        Conn *dead[KA_SLOTS];
        int nd = 0, i;

        lockg();
        for (i = 0; i < KA_SLOTS; i++) {
            Conn *s = G.ka[i];

            if (!s) continue;
            if (now_ms() - G.ka_tick[i] >= KA_IDLE) {         /* 过期: 先摘下来, 出锁再关 */
                G.ka[i] = NULL;
                dead[nd++] = s;
                continue;
            }
            if (s->tls == u->tls &&
                lstrcmpA(s->host, u->host) == 0 &&
                lstrcmpA(s->port, u->port) == 0) {
                G.ka[i] = NULL;
                s->fresh = FALSE;
                c = s;
                G.n_reuse++;
                break;
            }
        }
        unlockg();
        for (i = 0; i < nd; i++) conn_free(dead[i]);   /* close_notify 可能要等, 别在锁里做 */
    }
    if (c) logw(L"[M] 复用空闲连接 %S:%S (省掉一次 TCP+TLS 握手)", u->host, u->port);
    return c;
}

/* 放回池里(或关掉) */
static void conn_put(Conn *c, BOOL reusable)
{
    if (!c) return;
    if (reusable) {
        Conn *dead = NULL;
        int i, slot = -1;

        lockg();
        for (i = 0; i < KA_SLOTS; i++) {
            if (!G.ka[i]) { slot = i; break; }
            if (now_ms() - G.ka_tick[i] >= KA_IDLE) {          /* 腾过期槽 */
                dead = G.ka[i];
                G.ka[i] = NULL;
                slot = i;
                break;
            }
        }
        if (slot >= 0) {
            G.ka[slot] = c;
            G.ka_tick[slot] = now_ms();
        }
        unlockg();
        if (dead) conn_free(dead);
        if (slot >= 0) {
            logw(L"[M] 连接已放回池(槽 %d, 空闲 %d 秒后丢弃)", slot, KA_IDLE / 1000);
            return;
        }
    }
    conn_free(c);
}

/* ---------------------------------------------------------------- HTTP */

static int hdr_get(const char *hdrs, int n, const char *name, char *val, int cch)
{
    int i = 0, nl = (int)strlen(name);

    if (cch > 0) val[0] = 0;
    while (i < n) {
        int j = i;
        while (j < n && hdrs[j] != '\n') j++;
        if (j - i > nl && _strnicmp(hdrs + i, name, (size_t)nl) == 0 &&
            hdrs[i + nl] == ':') {
            int k = i + nl + 1, o = 0;
            while (k < j && (hdrs[k] == ' ' || hdrs[k] == '\t')) k++;
            while (k < j && hdrs[k] != '\r' && o < cch - 1) val[o++] = hdrs[k++];
            val[o] = 0;
            return 1;
        }
        i = j + 1;
    }
    return 0;
}

static int find_hdr_end(const char *b, int len)
{
    int i;

    for (i = len - 4; i >= 0; i--) {
        if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n')
            return i;
    }
    return -1;
}

/* 判断 chunked 正文是否已经收全(走到 0 长度块为止) */
static BOOL chunk_done(const char *p, int n)
{
    int i = 0;

    if (n < 0) return FALSE;
    for (;;) {
        int j = i, sz = 0;
        while (j < n && p[j] != '\r' && p[j] != '\n') {
            char c = p[j];
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;
            sz = sz * 16 + v;
            j++;
        }
        while (j < n && p[j] != '\n') j++;      /* 跳到行尾 */
        j++;
        if (j > n) return FALSE;
        if (sz == 0) return TRUE;               /* 结束块 */
        j += sz + 2;                            /* 数据 + CRLF */
        if (j > n) return FALSE;
        i = j;
    }
}

static char *dechunk(const char *p, int n, int *outLen)
{
    char *o = (char *)malloc((size_t)n + 1);
    int i = 0, w = 0;

    if (!o) { *outLen = 0; return NULL; }
    while (i < n) {
        int j = i, sz = 0, got = 0;
        while (j < n && p[j] != '\r' && p[j] != '\n') {
            char c = p[j];
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;
            sz = sz * 16 + v;
            j++;
        }
        while (j < n && p[j] != '\n') j++;
        j++;
        if (sz == 0) break;
        if (sz > n - j) sz = n - j;
        while (got < sz) { o[w++] = p[j++]; got++; }
        i = j;
        while (i < n && p[i] != '\n') i++;
        i++;
    }
    o[w] = 0;
    *outLen = w;
    return o;
}

static int io_write(Conn *c, const void *buf, int len)
{
    if (c->ssl_ready)
        return mbedtls_ssl_write(&c->ssl, (const unsigned char *)buf, (size_t)len);
    return raw_send(&c->raw, (const unsigned char *)buf, (size_t)len);
}

static int io_read(Conn *c, void *buf, int len)
{
    if (c->ssl_ready)
        return mbedtls_ssl_read(&c->ssl, (unsigned char *)buf, (size_t)len);
    return raw_recv(&c->raw, (unsigned char *)buf, (size_t)len);
}

/* 一条请求 + 一条响应; 成功返回 TRUE, reusable 告诉上层这条连接还能不能用 */
static BOOL http_exchange(Conn *c, const TUrl *u, const char *post, const char *extra,
                          char **body, int *blen, int *status,
                          char *loc, int cchLoc, BOOL *reusable,
                          WCHAR *err, int cchErr)
{
    char  hosthdr[300];
    char *hd = NULL;
    char *buf = NULL;
    int   hcap, plen = post ? (int)strlen(post) : 0, n = 0;
    int   cap = 0, len = 0, hdrEnd = -1;
    long  cl = -1;
    BOOL  chunked = FALSE, connclose = FALSE, closed = FALSE;
    BOOL  ok = FALSE;
    BOOL  has_ct = (extra && strstr(extra, "Content-Type") != NULL);

    *body = NULL;
    *blen = 0;
    *status = 0;
    *reusable = FALSE;
    if (loc && cchLoc > 0) loc[0] = 0;

    lstrcpyA(hosthdr, u->host);
    if (!((u->tls && strcmp(u->port, "443") == 0) ||
          (!u->tls && strcmp(u->port, "80") == 0))) {
        lstrcatA(hosthdr, ":");
        lstrcatA(hosthdr, u->port);
    }

    hcap = 2048 + (extra ? (int)strlen(extra) : 0) + 128;
    hd = (char *)malloc((size_t)hcap);
    if (!hd) { lstrcpynW(err, L"内存不足", cchErr); return FALSE; }

    n = snprintf(hd, (size_t)hcap,
                 "%s %s HTTP/1.1\r\n"
                 "Host: %s\r\n"
                 "User-Agent: ChmTrans/1.0 (mbedTLS %s)\r\n"
                 "Accept: */*\r\n"
                 "Accept-Encoding: identity\r\n"
                 "Connection: keep-alive\r\n",
                 post ? "POST" : "GET", u->path, hosthdr, MBEDTLS_VERSION_STRING);
    if (post && !has_ct && n > 0 && n < hcap)
        n += snprintf(hd + n, (size_t)(hcap - n),
                      "Content-Type: application/json; charset=utf-8\r\n");
    if (post && n > 0 && n < hcap)
        n += snprintf(hd + n, (size_t)(hcap - n), "Content-Length: %d\r\n", plen);
    if (extra && n > 0 && n < hcap)
        n += snprintf(hd + n, (size_t)(hcap - n), "%s", extra);
    if (n > 0 && n < hcap) n += snprintf(hd + n, (size_t)(hcap - n), "\r\n");

    {
        /* 这一行原来混用 %s(宽) 和 %S(窄), Pelles C 的 vswprintf 把 char* 当成
         * 宽串去读, 日志就出现 "䕇T潃瑮..." 那种乱码; 统一转成宽串再打。 */
        WCHAR wp[4200], wh[320];

        u82wc(u->path, wp, 4200);
        u82wc(hosthdr, wh, 320);
        logw(L"[M] 请求: %ls %ls (Host=%ls)%ls",
             post ? L"POST" : L"GET", wp, wh, post ? L" + 正文" : L"");
    }

    {
        int sent = 0;
        while (sent < n) {
            int r = io_write(c, hd + sent, n - sent);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (r <= 0) {
                WCHAR e2[400];
                tls_errmsg(r, e2, 400);
                swprintf(err, cchErr, L"发送请求头失败 %ls", e2);
                free(hd);
                return FALSE;
            }
            sent += r;
        }
    }
    free(hd);

    if (post && plen > 0) {
        int sent = 0;
        while (sent < plen) {
            int r = io_write(c, post + sent, plen - sent);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (r <= 0) {
                WCHAR e2[400];
                tls_errmsg(r, e2, 400);
                swprintf(err, cchErr, L"发送请求正文失败 %ls", e2);
                return FALSE;
            }
            sent += r;
        }
        logw(L"[M] 正文已发 %d 字节", plen);
    }

    /* ---- 收响应: 按 Content-Length / chunked 判定收全, 不再傻等到对端关连接 ---- */
    cap = 16384;
    buf = (char *)malloc((size_t)cap);
    if (!buf) { lstrcpynW(err, L"内存不足", cchErr); return FALSE; }
    buf[0] = 0;

    for (;;) {
        int r;

        if (len + 4096 + 1 > cap) {
            char *nb;
            if (cap >= MAX_BODY) { logw(L"[M] 响应超过 %d 字节上限, 截断", MAX_BODY); break; }
            cap *= 2;
            nb = (char *)realloc(buf, (size_t)cap);
            if (!nb) { lstrcpynW(err, L"内存不足", cchErr); goto done; }
            buf = nb;
        }
        r = io_read(c, buf + len, 4096);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { closed = TRUE; break; }
        if (r < 0) {
            if (len > 0) break;                /* 已经收到东西, 当结束 */
            {
                WCHAR e2[400];
                tls_errmsg(r, e2, 400);
                swprintf(err, cchErr, L"接收响应失败 %ls", e2);
                logw(L"[M] 接收失败 %ls", e2);
            }
            goto done;
        }
        len += r;
        buf[len] = 0;

        if (hdrEnd < 0) {
            hdrEnd = find_hdr_end(buf, len);
            if (hdrEnd >= 0) {
                char v[128];
                if (hdr_get(buf, hdrEnd, "Content-Length", v, 128) && v[0])
                    cl = atol(v);
                if (hdr_get(buf, hdrEnd, "Transfer-Encoding", v, 128) &&
                    _stricmp(v, "chunked") == 0)
                    chunked = TRUE;
                if (hdr_get(buf, hdrEnd, "Connection", v, 128) &&
                    _stricmp(v, "close") == 0)
                    connclose = TRUE;
            }
        }
        if (hdrEnd >= 0) {
            if (chunked) {
                if (chunk_done(buf + hdrEnd + 4, len - hdrEnd - 4)) break;
            } else if (cl >= 0) {
                if (len - hdrEnd - 4 >= cl) break;
            }
            /* 既没有 CL 也不是 chunked: 只能等对端关 */
        }
    }

    if (hdrEnd < 0) hdrEnd = find_hdr_end(buf, len);
    if (hdrEnd < 0) {
        swprintf(err, cchErr, L"响应头不完整(%d 字节)", len);
        goto done;
    }
    /* 按 Content-Length 判定"收全"之后, 就要较真: 少了就是断了, 别把半截正文当成功 */
    if (cl >= 0 && !chunked && len - hdrEnd - 4 < cl) {
        logw(L"[M] 正文不完整: 要 %ld 字节, 只收到 %d 字节", cl, len - hdrEnd - 4);
        swprintf(err, cchErr, L"正文不完整(%d/%ld 字节)", len - hdrEnd - 4, cl);
        goto done;
    }

    if (buf[0] == 'H') {
        char *sp = (char *)strchr(buf, ' ');
        if (sp) *status = atoi(sp + 1);
    }
    logw(L"[M] HTTP 状态 %d (收到 %d 字节%ls)", *status, len,
         closed ? L", 对端已关闭" : L"");

    if (*status == 301 || *status == 302 || *status == 303 ||
        *status == 307 || *status == 308) {
        if (hdr_get(buf, hdrEnd, "Location", loc, cchLoc) && loc[0]) {
            WCHAR lw[600];
            u82wc(loc, lw, 600);
            logw(L"[M] 服务器要求跳转 -> %ls", lw);
            *reusable = !closed && !connclose;
            lstrcpynW(err, L"跳转", cchErr);
            goto done;
        }
        logw(L"[M] 跳转状态但没有 Location, 当作失败");
        lstrcpynW(err, L"服务器返回跳转但没有 Location", cchErr);
        goto done;
    }

    if (*status == 429) {
        g_http_429 = 1;
        logw(L"[M] 服务器回 429(请求太快), 上层应退避");
    }
    if (*status != 200) {
        WCHAR snippet[300];
        int bl = len - hdrEnd - 4;
        if (bl > 200) bl = 200;
        if (bl < 0) bl = 0;
        buf[hdrEnd + 4 + bl] = 0;
        u82wc(buf + hdrEnd + 4, snippet, 300);
        swprintf(err, cchErr, L"HTTP %d: %.200ls", *status, snippet);
        goto done;
    }

    /* ---- 正文 ---- */
    {
        char *bp = buf + hdrEnd + 4;
        int   bl = len - hdrEnd - 4;

        if (bl < 0) bl = 0;
        if (chunked) {
            int outLen = 0;
            char *d = dechunk(bp, bl, &outLen);
            logw(L"[M] chunked 解码: %d -> %d 字节", bl, outLen);
            if (d) { *body = d; *blen = outLen; }
            else {
                *body = (char *)malloc((size_t)bl + 1);
                if (!*body) { lstrcpynW(err, L"内存不足", cchErr); goto done; }
                memcpy(*body, bp, (size_t)bl);
                (*body)[bl] = 0;
                *blen = bl;
            }
        } else {
            int use = (cl >= 0 && cl < bl) ? (int)cl : bl;
            *body = (char *)malloc((size_t)use + 1);
            if (!*body) { lstrcpynW(err, L"内存不足", cchErr); goto done; }
            memcpy(*body, bp, (size_t)use);
            (*body)[use] = 0;
            *blen = use;
            logw(L"[M] 正文 %d 字节 (按 Content-Length 切, 连接可复用)", use);
        }
        *reusable = !closed && !connclose && (chunked || cl >= 0);
        ok = TRUE;
    }

done:
    free(buf);
    return ok;
}

/* ---------------------------------------------------------------- 对外接口 */

BOOL tls_http_req(const WCHAR *url, const char *post, const WCHAR *hdr,
                  char **body, int *blen, WCHAR *err, int cchErr)
{
    WCHAR cur[2048], eh[1600];
    char  eloc[1600];
    int   round;

    if (body) *body = NULL;
    if (blen) *blen = 0;
    if (err && cchErr > 0) err[0] = 0;
    if (!url || !url[0]) {
        if (err) lstrcpynW(err, L"URL 为空", cchErr);
        return FALSE;
    }

    /* 额外请求头: 沿用 INI 里"每行一条"的约定, 内部用 | 分隔 */
    eh[0] = 0;
    if (hdr && hdr[0]) {
        const WCHAR *p = hdr;
        int o = 0;
        while (*p && o < 1500) {
            if (*p == L'|' || *p == L'\r' || *p == L'\n') {
                if (o > 0 && eh[o - 1] != L'\n') { eh[o++] = L'\r'; eh[o++] = L'\n'; }
                while (*p == L'|' || *p == L'\r' || *p == L'\n') p++;
                continue;
            }
            eh[o++] = *p++;
        }
        eh[o] = 0;
        while (o > 0 && (eh[o - 1] == L'\r' || eh[o - 1] == L'\n')) o--;
        eh[o] = 0;
        if (o > 0 && o + 2 < 1600) {
            eh[o] = L'\r'; eh[o + 1] = L'\n'; eh[o + 2] = 0;
        }
    }

    if (g_cfg.proxy[0]) {
        logw(L"[M] 注意: Mode=3(mbedTLS) 走直连, 不使用代理 %ls", g_cfg.proxy);
    }

    g_http_429 = 0;
    lstrcpynW(cur, url, 2048);
    for (round = 0; round <= MAX_REDIR; round++) {
        TUrl u;
        char *eh8 = NULL;
        int   st = 0, attempt;

        if (!url_split(cur, &u)) {
            if (err) lstrcpynW(err, L"URL 解析失败(只认 http/https)", cchErr);
            return FALSE;
        }
        if (!tlsg_up(err, cchErr)) return FALSE;

        if (eh[0]) eh8 = wc2u8(eh);

        /* 复用的老连接可能已被服务端悄悄关掉: 这种情况换新连接重试一次 */
        for (attempt = 0; attempt < 2; attempt++) {
            Conn *c = NULL;
            BOOL reusable = FALSE, was_fresh;

            if (attempt == 0) c = conn_take(&u);
            if (!c) {
                c = conn_new(&u, err, cchErr);
                if (!c) break;
            }

            was_fresh = c->fresh;
            eloc[0] = 0;
            {
                BOOL ok = http_exchange(c, &u, post, eh8, body, blen, &st, eloc,
                                        (int)sizeof eloc, &reusable, err, cchErr);
                conn_put(c, reusable);

                if (ok) {
                    if (eh8) free(eh8);
                    logw(L"[M] 拿到正文 %d 字节 (请求序号 %d)", blen ? *blen : 0, round + 1);
                    return TRUE;
                }
            }
            if (!was_fresh && attempt == 0) {
                logw(L"[M] 老连接已失效(%ls), 换新连接重试", err);
                if (err) err[0] = 0;
                continue;
            }
            break;
        }
        if (eh8) free(eh8);

        /* 只有"带 Location 的跳转"才继续, 其它失败直接返回 */
        if (eloc[0] && (st == 301 || st == 302 || st == 303 || st == 307 || st == 308)) {
            if (_strnicmp(eloc, "http://", 7) == 0 || _strnicmp(eloc, "https://", 8) == 0) {
                WCHAR nw[2048];
                u82wc(eloc, nw, 2048);
                lstrcpynW(cur, nw, 2048);
            } else if (eloc[0] == '/') {
                WCHAR nw[2048];
                swprintf(nw, 2048, L"%ls://%S%S",
                         u.tls ? L"https" : L"http", u.host, eloc);
                lstrcpynW(cur, nw, 2048);
            } else {
                if (err) lstrcpynW(err, L"跳转地址格式不支持", cchErr);
                return FALSE;
            }
            if (st == 301 || st == 302 || st == 303) post = NULL;   /* 按 RFC 改成 GET */
            logw(L"[M] 跟随跳转(%d/%d): %.300ls", round + 1, MAX_REDIR, cur);
            continue;
        }
        return FALSE;
    }

    if (err) lstrcpynW(err, L"跳转次数过多", cchErr);
    return FALSE;
}

/* 只做 GET 的老接口, 保持既有调用点不变 */
BOOL tls_http_get(const WCHAR *url, const WCHAR *hdr,
                  char **body, int *blen, WCHAR *err, int cchErr)
{
    return tls_http_req(url, NULL, hdr, body, blen, err, cchErr);
}

/* 环境自述: 自检/首译时打一段, 便于确认"这次到底走的是哪条通道" */
void tls_env_report(void)
{
    logw(L"[M] mbedTLS 版本: %S", MBEDTLS_VERSION_STRING);
    logw(L"[M] 内置根证书块数: %d", g_ca_chunk_n);
    logw(L"[M] 通道: 直连(自带 TLS 栈), 不经过 Schannel, 不受 DefaultSecureProtocols 影响");
    logw(L"[M] 连接复用: 空闲 %d 秒内复用同一 host 的连接; 会话恢复: 已开启", KA_IDLE / 1000);
    if (G.inited) {
        lockg();
        logw(L"[M] 累计: 握手 %d 次, 会话恢复尝试 %d 次, 连接复用 %d 次",
             G.n_handshake, G.n_resume, G.n_reuse);
        unlockg();
    } else {
        logw(L"[M] 累计: 还没发过请求(0 次), 首次请求时才会初始化 TLS 上下文");
    }
    if (g_cfg.proxy[0]) logw(L"[M] 手填代理已忽略(Mode=3 不做 CONNECT)");
}
