/* common.h -- ChmTrans 注入版公共定义
 *
 * 路线 2: 把 ChmTransDll.dll 注入 hh.exe / 宿主进程(如 poide.exe),
 * 在进程内拿 IHTMLDocument2, 在阅读器窗口里贴一条子窗口工具条。
 * 编译: Pelles C, x64 + x86 各一份, 子系统 Windows DLL, Unicode。
 */
#ifndef COMMON_H
#define COMMON_H

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <wchar.h>
#include <wctype.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wininet.lib")   /* InternetOpenW/ConnectW/SetOptionW/ReadFile */
#pragma comment(lib, "advapi32.lib")  /* RegGetValueW */

#define APP_NAME   L"ChmTrans"
#define BAR_CLASS  L"ChmTransBar"
#define CFG_CLASS  L"ChmTransCfg"
#define HOST_CLASS L"ChmTransHost"

/* 老网络层(WinHTTP 三级 + WinINet 三级 + http 降级)是否保留
 *   1 = 保留(Mode=0 走系统栈, 方便对照)
 *   0 = 整段不编译, 所有通道都走 tlshttp.c 的 mbedTLS 直连(Mode 会自动改成 3)
 * 想回滚只改这一个数字, 代码一行没删。
 */
#ifndef KEEP_LEGACY_NET
#define KEEP_LEGACY_NET 0
#endif

#define MAX_ATTACH 8
#define MAX_SEG    300

/* 自定义消息: 工作线程 -> 工具条窗口 */
#define WM_TR_PROG (WM_APP + 1)   /* wParam = 已完成段数, lParam = 总段数 */
#define WM_TR_DONE (WM_APP + 2)   /* wParam = Job* */

/* 控件 ID */
#define IDC_TRANSLATE 1001
#define IDC_TOGGLE    1002
#define IDC_SETTINGS  1003

/* ---------- 配置 ---------- */
typedef struct {
    int   mode;              /* 0 = 在线接口走系统 WinHTTP/WinINet(七级降级)
                              * 1 = AI 接口(POST chat/completions, 仍走系统栈)
                              * 3 = 在线接口走 mbedTLS 直连(自带 TLS, 不依赖 Schannel) */
    WCHAR src[32];           /* 源语言, 如 en */
    WCHAR dst[32];           /* 目标语言, 如 zh-CN */
    WCHAR onlineUrl[1024];   /* 支持 {text} {from} {to} 占位符 */
    WCHAR aiUrl[1024];
    WCHAR aiKey[256];
    WCHAR aiModel[64];
    WCHAR aiPrompt[1024];    /* 支持 {from} {to} 占位符 */
    WCHAR outKey[64];        /* 在线接口返回 JSON 中译文所在字段名 */
    WCHAR headers[512];      /* 额外请求头, 多条用 | 分隔 */
    int   dockMode;          /* 0 = 与原生工具条同排(默认)  1 = 贴正文页右上 */
    int   icoTrans;          /* hhctrl.ocx 位图 #108 里的图标序号, 0 起 */
    int   icoToggle;
    int   icoSet;
    int   icoTest;           /* 测试按钮的图标序号(问号地球 = 18) */
    int   iconFromHost;      /* 1 = 优先用宿主 image list 里的现成索引 */
    int   applyMode;         /* 0 = 译文插进页面(默认)  1 = 只把译文写进日志, 不动 DOM(排错用) */
    int   logOn;             /* 1 = 写 ChmTransDll.log(默认)  0 = 完全不写 */
    WCHAR proxy[256];        /* 手填代理 host:port, 空 = 用系统/IE 的 */
} Config;

extern Config    g_cfg;
extern HINSTANCE g_hinst;
extern int g_log_on;   /* logw 的总闸, 设置里的复选框控制 */

const WCHAR *cfg_file(void);
void cfg_init(void);
void cfg_load(void);
void cfg_save(void);

/* ---------- DOM 段 ---------- */
typedef struct {
    IDispatch *el;    /* 元素对象 (AddRef 持有, 只在窗口线程里用) */
    WCHAR     *src;   /* 原文纯文本 */
    WCHAR     *out;   /* 译文 (未翻译为 NULL) */
    WCHAR      tag[16]; /* 元素标签名(收集时顺手记下, 写回时不用再问 mshtml) */
} Seg;

typedef struct {
    HWND  hh;         /* HH Parent: 阅读器框架 */
    HWND  hwndIE;     /* Internet Explorer_Server 子窗口 (正文页) */
    HWND  hwndTB;     /* ToolbarWindow32, 原生工具条, 用来对齐 */
    HWND  bar;        /* 隐藏消息窗: 只用来接工作线程的进度/完成消息 */
    HWND  hsub;       /* 被我们子类化的窗口(通常是 HH Parent) */
    WNDPROC oldproc;  /* 它原来的窗口过程 */
    int   icx, icy;   /* 当前工具条图标尺寸 */
    int   img[4];     /* 我们四个按钮在工具条 image list 里的索引 */
    WCHAR chm[MAX_PATH];   /* 当前页面所属的 .chm 文件(从文档 URL 里解析) */
    int   dcloaded;        /* 这一页的本地缓存是否已经读过盘 */
    int   imgok;      /* 上面这些索引是否有效 */
    int   state;      /* 0 未译  1 翻译中  2 已显示译文  3 已隐藏译文 */
    int   nseg;
    Seg   seg[MAX_SEG];
    int   nins;
    IDispatch *ins[MAX_SEG];
} Attach;

extern Attach *g_att[MAX_ATTACH];
extern int     g_natt;

/* ---------- 窗口线程回调 ---------- */
/* mshtml 的 DOM 对象只能在"创建文档的那个线程"(hh 的界面线程)上碰。
 * 工作线程/注入线程直接 Invoke 会在 mshtml 里 0xC0000005 —— 所以 DOM 操作
 * 一律打包成 WM_TR_DOM 消息 SendMessage 给 HH Parent, 由它自己的窗口过程执行。 */
#define WM_TR_DOM   (WM_APP + 0x30)
#define WM_TR_TESTMSG (WM_APP + 0x32)   /* 自检结果: lParam = malloc 出来的文字 */

enum {
    DOM_OP_COLLECT = 1,
    DOM_OP_APPLY,
    DOM_OP_REMOVE,
    DOM_OP_ALIVE,
    DOM_OP_RESET
};

typedef struct {
    Attach *a;
    WCHAR **out;
    int     n;
    int     hr;
} DomReq;

LRESULT dom_ui_dispatch(WPARAM w, LPARAM l);

/* ---------- dom.c ---------- */
void  ensure_oleacc(void);
WCHAR *dom_diag(void);
void   dom_dump_tree(HWND hh);
HWND dom_find_ie(HWND hh);                 /* 找正文页 Internet Explorer_Server */
IDispatch *dom_doc(HWND hh, HWND *outIE);   /* 进程内取 IHTMLDocument2 */
IDispatch *dom_body(IDispatch *doc);
int  dom_collect(IDispatch *body, Seg *segs, int max);
int  dom_apply(Attach *a, WCHAR **out, int n);   /* 可在任意线程调用 */
void dom_remove(Attach *a);
void dom_release_segs(Seg *segs, int n);
BOOL dom_url(IDispatch *doc, WCHAR *buf, int cch);   /* 取页面 URL(定位 .chm 用) */
void chm_from_cmdline(WCHAR *out, int cch);          /* 从 hh.exe 命令行里捞 .chm 路径 */
int  dom_still_alive(Attach *a);
void dom_reset(Attach *a);

/* ---------- translate.c ---------- */
BOOL tr_text(const WCHAR *src, const WCHAR *dst, const WCHAR *in,
             WCHAR *out, int cch, WCHAR *err, int cchErr);
void cache_clear(void);
BOOL cache_has(const WCHAR *src, const WCHAR *dst, const WCHAR *in);  /* 只查在不在 */
BOOL tr_selftest(WCHAR *msg, int cch);  /* 自检: 译一句固定文本, 结果放 msg */
void net_env_report(void);              /* 把系统/TLS/代理环境打进日志 */
extern int g_cache_hits;                /* 本轮有几段是从缓存里拿的 */
extern int g_net_throttled;             /* 1 = 本 job 已撞上限流/额度, 并行线程就此止损 */
extern int g_http_429;                  /* tlshttp: 最近一次响应是 429 */

/* ---------- tlshttp.c (Mode=3: mbedTLS 直连) ---------- */
BOOL tls_http_get(const WCHAR *url, const WCHAR *hdr,
                  char **body, int *blen, WCHAR *err, int cchErr);
BOOL tls_http_req(const WCHAR *url, const char *post, const WCHAR *hdr,
                  char **body, int *blen, WCHAR *err, int cchErr);
void tls_env_report(void);   /* 把 mbedTLS 版本/根证书条数打进日志 */

/* ---- 段落缓存落盘(与 .chm 同目录) ---- */
int  dc_load(const WCHAR *chm, const WCHAR *src, const WCHAR *dst);
void dc_append(const WCHAR *chm, const WCHAR *src, const WCHAR *dst,
               const WCHAR *in, const WCHAR *out);
const WCHAR *dc_path(void);
void dc_clear(void);

/* ---------- ui.c ---------- */
void bar_register(void);
void cfg_register(void);
HWND bar_create(Attach *a);
void bar_layout(Attach *a);
void bar_destroy(Attach *a);
void bar_setstate(Attach *a, const WCHAR *txt);
void settings_show(HWND owner);

/* ---------- dll.c ---------- */
void act_translate(Attach *a);
void act_toggle(Attach *a);
void act_finish(Attach *a, void *job);
void act_net_test(Attach *a);          /* 测试按钮: 连通性 + 试译一句 */
void logw(const WCHAR *fmt, ...);
void log_close(void);   /* 关常驻日志句柄(DLL 脱离时调) */
void detach_all(void);

#endif /* COMMON_H */
