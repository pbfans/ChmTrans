/* config.c -- INI 读写 (与 DLL 同目录的 ChmTrans.ini) */
#include "common.h"

static WCHAR g_ini[MAX_PATH];

const WCHAR *cfg_file(void) { return g_ini; }

void cfg_init(void)
{
    WCHAR p[MAX_PATH];
    WCHAR *s;

    GetModuleFileNameW(g_hinst, p, MAX_PATH);   /* 注入后用 DLL 自己的路径 */
    s = wcsrchr(p, L'\\');
    if (s) *(s + 1) = 0;
    lstrcpynW(g_ini, p, MAX_PATH);
    lstrcatW(g_ini, L"ChmTrans.ini");
}

static void rd(const WCHAR *key, WCHAR *buf, int cch, const WCHAR *def)
{
    GetPrivateProfileStringW(L"ChmTrans", key, def, buf, cch, g_ini);
}

static void rdint(const WCHAR *key, int *v, int def)
{
    WCHAR b[32], d[32];
    swprintf(d, 32, L"%d", def);
    GetPrivateProfileStringW(L"ChmTrans", key, d, b, 32, g_ini);
    *v = (int)wcstol(b, NULL, 10);
}

void cfg_load(void)
{
    WCHAR b[32];

    /* 先读日志开关, 免得关了日志还先写一行进去 */
    rdint(L"LogOn", &g_cfg.logOn, 1);
    if (g_cfg.logOn != 1) g_cfg.logOn = 0;
    g_log_on = g_cfg.logOn;

    logw(L"[C] INI=%ls", g_ini);
    logw(L"[C] 日志输出=%ls (LogOn=%d)", g_log_on ? L"开" : L"关(本次不写日志)", g_cfg.logOn);

    rdint(L"Mode", &g_cfg.mode, 0);
    rd(L"SrcLang", g_cfg.src, 32, L"en");
    rd(L"DstLang", g_cfg.dst, 32, L"zh-CN");
    rd(L"OnlineUrl", g_cfg.onlineUrl, 1024,
       L"https://api.mymemory.translated.net/get?q={text}&langpair={from}|{to}");
    rd(L"AiUrl", g_cfg.aiUrl, 1024, L"https://api.openai.com/v1/chat/completions");
    rd(L"AiKey", g_cfg.aiKey, 256, L"");
    rd(L"AiModel", g_cfg.aiModel, 64, L"gpt-4o-mini");
    rd(L"AiPrompt", g_cfg.aiPrompt, 1024,
       L"把下面的技术文档片段翻译成{to}。只输出译文, 不要解释, 不要加引号; 变量名、命令、代码、URL 原样保留。原文语言: {from}。");
    rd(L"OutKey", g_cfg.outKey, 64, L"translatedText");
    rd(L"Headers", g_cfg.headers, 512, L"");
    rdint(L"DockMode", &g_cfg.dockMode, 0);
    rdint(L"IconTrans",  &g_cfg.icoTrans,  5);    /* #512/#513 第6个 */
    rdint(L"IconToggle", &g_cfg.icoToggle, 3);    /* #512/#513 第4个 */
    rdint(L"IconSet",    &g_cfg.icoSet,    6);    /* #512/#513 第7个 */
    rdint(L"IconTest",   &g_cfg.icoTest,  18);   /* #512/#513 第19个: 问号地球 */
    rdint(L"IconFromHost", &g_cfg.iconFromHost, 0);
    rdint(L"ApplyMode", &g_cfg.applyMode, 0);
    rd(L"Proxy", g_cfg.proxy, 256, L"");

    if (g_cfg.mode != 1 && g_cfg.mode != 3) g_cfg.mode = 0;
#if !KEEP_LEGACY_NET
    if (g_cfg.mode == 0) {
        g_cfg.mode = 3;          /* 老网络层没编进来, 统一走 mbedTLS */
        logw(L"[C] 老网络层已裁掉(KEEP_LEGACY_NET=0), Mode=0 自动升为 3");
    }
#endif
    if (g_cfg.dockMode != 1) g_cfg.dockMode = 0;
    if (g_cfg.applyMode != 1) g_cfg.applyMode = 0;
    if (!g_cfg.dst[0]) lstrcpynW(g_cfg.dst, L"zh-CN", 32);
    if (g_cfg.proxy[0]) logw(L"[C] 手填代理: %ls", g_cfg.proxy);
    (void)b;
}

static void wr(const WCHAR *key, const WCHAR *val)
{
    WritePrivateProfileStringW(L"ChmTrans", key, val, g_ini);
}

static void wrint(const WCHAR *key, int v)
{
    WCHAR b[32];
    swprintf(b, 32, L"%d", v);
    WritePrivateProfileStringW(L"ChmTrans", key, b, g_ini);
}

void cfg_save(void)
{
    wrint(L"Mode", g_cfg.mode);
    wrint(L"IconTrans",  g_cfg.icoTrans);
    wrint(L"IconToggle", g_cfg.icoToggle);
    wrint(L"IconSet",    g_cfg.icoSet);
    wrint(L"IconTest", g_cfg.icoTest);
    wrint(L"IconFromHost", g_cfg.iconFromHost);
    wrint(L"ApplyMode", g_cfg.applyMode);
    wrint(L"LogOn", g_cfg.logOn);
    wr(L"Proxy", g_cfg.proxy);
    wr(L"SrcLang", g_cfg.src);
    wr(L"DstLang", g_cfg.dst);
    wr(L"OnlineUrl", g_cfg.onlineUrl);
    wr(L"AiUrl", g_cfg.aiUrl);
    wr(L"AiKey", g_cfg.aiKey);
    wr(L"AiModel", g_cfg.aiModel);
    wr(L"AiPrompt", g_cfg.aiPrompt);
    wr(L"OutKey", g_cfg.outKey);
    wr(L"Headers", g_cfg.headers);
    wrint(L"DockMode", g_cfg.dockMode);
}
