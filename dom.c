/* dom.c -- 进程内访问 hh.exe / 宿主进程里的 HTML 文档
 *
 * 注入后对象就在本进程, 没有跨进程代理, IHTMLDocument2 应该直接拿得到。
 * 但 CHM 里往往不止一个浏览器窗口(导航树也可能是 HTML), 而且窗口可能还没导航完,
 * 所以这里不再"取第一个 Internet Explorer_Server", 而是:
 *   1) 把 HH Parent 下面所有可能的宿主窗口按"像正文页的程度"排队
 *   2) 逐个尝试四条取文档的路, 谁先成功用谁, 每一条都记 hr 便于排错
 */
#include "common.h"

/* {332C4425-26CB-11D0-B483-00C04FD90119} IHTMLDocument2 */
static const GUID IID_IHTMLDoc2 = {0x332C4425, 0x26CB, 0x11D0,
                                   {0xB4, 0x83, 0x00, 0xC0, 0x4F, 0xD9, 0x01, 0x19}};
/* {00020400-0000-0000-C000-000000000046} IDispatch */
static const GUID IID_DispX = {0x00020400, 0x0000, 0x0000,
                               {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
/* {D30C1661-CDAF-11D0-8A3E-00C04FC9E26E} IWebBrowser2 */
static const GUID IID_WebBrowser2 = {0xD30C1661, 0xCDAF, 0x11D0,
                                     {0x8A, 0x3E, 0x00, 0xC0, 0x4F, 0xC9, 0xE2, 0x6E}};
/* {618736E0-3C3D-11CF-810C-00AA00389B71} IAccessible */
static const GUID IID_Acc = {0x618736E0, 0x3C3D, 0x11CF,
                             {0x81, 0x0C, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID GUID_Nul = {0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};

/* OBJID_CLIENT = -4。必须用 LONG 转一次, 否则 0xFFFFFFFC 在 x64 上会被当成
 * 正的 4294967292 传进 WM_GETOBJECT, mshtml 不认这个 id, 直接返回 0。
 * 这是上一版"WM_GETOBJECT 永远拿不到 lresult"的真正原因。 */
#define OBJID_C   ((LPARAM)(LONG_PTR)(LONG)(-4))
#define OBJID_DW  ((DWORD)(-4))

typedef HRESULT (WINAPI *PFN_AOFW)(HWND, DWORD, REFIID, void **);
typedef HRESULT (WINAPI *PFN_OFL)(LRESULT, REFIID, WPARAM, void **);

static PFN_AOFW g_aofw;
static PFN_OFL  g_ofl;
static UINT     g_wm_html;      /* RegisterWindowMessageW(L"WM_HTML_GETOBJECT") */

void ensure_oleacc(void)
{
    static BOOL tried;
    HMODULE h;

    if (tried) return;
    tried = TRUE;
    h = LoadLibraryW(L"oleacc.dll");
    if (h) {
        g_aofw = (PFN_AOFW)GetProcAddress(h, "AccessibleObjectFromWindow");
        g_ofl  = (PFN_OFL)GetProcAddress(h, "ObjectFromLresult");
    }
}

/* ---------- 诊断串: 失败时直接弹给用户看 ---------- */

static WCHAR g_diag[2048];

WCHAR *dom_diag(void) { return g_diag; }

static void dgr(void) { g_diag[0] = 0; }

static void dg(const WCHAR *fmt, ...)
{
    WCHAR b[512];
    va_list ap;
    int n;

    va_start(ap, fmt);
    vswprintf(b, 512, fmt, ap);
    va_end(ap);
    n = lstrlenW(g_diag);
    if (n + lstrlenW(b) >= 2040) return;
    lstrcpynW(g_diag + n, b, 2048 - n);
}

/* ---------------- IDispatch 晚绑定 ---------------- */

static HRESULT dgid(IDispatch *p, const WCHAR *name, DISPID *pid)
{
    LPOLESTR n = (LPOLESTR)name;

    return p->lpVtbl->GetIDsOfNames(p, (REFIID)&GUID_Nul, &n, 1,
                                    MAKELCID(MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL), SORT_DEFAULT), pid);
}

static HRESULT dget(IDispatch *p, const WCHAR *name, VARIANT *out)
{
    DISPID id;
    DISPPARAMS dp = {NULL, NULL, 0, 0};

    VariantInit(out);
    if (!p) return E_POINTER;
    if (FAILED(dgid(p, name, &id))) return E_FAIL;
    return p->lpVtbl->Invoke(p, id, (REFIID)&GUID_Nul, LOCALE_USER_DEFAULT,
                             DISPATCH_PROPERTYGET, &dp, out, NULL, NULL);
}

static HRESULT dcall(IDispatch *p, const WCHAR *name, VARIANT *args, int nargs, VARIANT *out)
{
    DISPID id;
    DISPPARAMS dp;
    VARIANT rev[4];
    int i;

    if (out) VariantInit(out);
    if (!p) return E_POINTER;
    if (FAILED(dgid(p, name, &id))) return E_FAIL;
    if (nargs > 4) nargs = 4;
    for (i = 0; i < nargs; i++) rev[i] = args[nargs - 1 - i];
    dp.rgvarg = rev;
    dp.cArgs = (UINT)nargs;
    dp.rgdispidNamedArgs = NULL;
    dp.cNamedArgs = 0;
    return p->lpVtbl->Invoke(p, id, (REFIID)&GUID_Nul, LOCALE_USER_DEFAULT,
                             DISPATCH_METHOD | DISPATCH_PROPERTYGET, &dp, out, NULL, NULL);
}


/* ---------------- 失败时把窗口树打进日志 ---------------- */

typedef struct { HWND hh; int n; } DumpCtx;

static BOOL CALLBACK enum_dump(HWND w, LPARAM lp)
{
    DumpCtx *c = (DumpCtx *)lp;
    WCHAR cls[80];
    RECT rc;
    DWORD pid = 0;

    if (c->n >= 40) return FALSE;
    GetClassNameW(w, cls, 80);
    GetWindowRect(w, &rc);
    GetWindowThreadProcessId(w, &pid);
    logw(L"[W] %p p=%-8s vis=%d pid=%lu rect=%d,%d,%d,%d pnt=%p",
         (void *)w, cls, IsWindowVisible(w), (unsigned long)pid,
         (int)rc.left, (int)rc.top, (int)rc.right, (int)rc.bottom,
         (void *)GetParent(w));
    c->n++;
    return TRUE;
}

void dom_dump_tree(HWND hh)
{
    DumpCtx c;

    if (!hh || !IsWindow(hh)) return;
    c.hh = hh;
    c.n = 0;
    logw(L"[W] ---- 窗口树 hh=%p ----", (void *)hh);
    EnumChildWindows(hh, enum_dump, (LPARAM)&c);
    logw(L"[W] ---- 共 %d 个 ----", c.n);
}

/* ---------------- 候选窗口排队 ---------------- */

#define CAND_MAX 16

typedef struct {
    HWND w;
    int  rank;     /* 0 最像正文页 */
    long area;
} Cand;

static int cls_rank(const WCHAR *cls)
{
    if (lstrcmpiW(cls, L"Internet Explorer_Server") == 0) return 0;
    if (lstrcmpiW(cls, L"Shell DocObject View") == 0)     return 1;
    if (lstrcmpiW(cls, L"Shell Embedding") == 0)          return 2;
    if (lstrcmpiW(cls, L"HH Child") == 0)                 return 3;
    return -1;
}

static BOOL CALLBACK enum_cand(HWND w, LPARAM lp)
{
    WCHAR cls[64];
    RECT rc;
    int rank, i, worst;
    long area;
    Cand *arr = (Cand *)((void **)lp)[0];
    int  *n    = (int *)((void **)lp)[1];

    GetClassNameW(w, cls, 64);
    rank = cls_rank(cls);
    if (rank < 0) return TRUE;
    GetWindowRect(w, &rc);
    area = (long)(rc.right - rc.left) * (long)(rc.bottom - rc.top);
    if (!IsWindowVisible(w)) area = -1;          /* 不可见的排后面 */

    if (*n < CAND_MAX) {
        arr[*n].w = w; arr[*n].rank = rank; arr[*n].area = area;
        (*n)++;
        return TRUE;
    }
    /* 满了: 顶掉最差的那个 */
    worst = 0;
    for (i = 1; i < *n; i++)
        if (arr[i].rank > arr[worst].rank ||
            (arr[i].rank == arr[worst].rank && arr[i].area < arr[worst].area)) worst = i;
    if (rank < arr[worst].rank || (rank == arr[worst].rank && area > arr[worst].area)) {
        arr[worst].w = w; arr[worst].rank = rank; arr[worst].area = area;
    }
    return TRUE;
}

static int cand_collect(HWND hh, Cand *out, int max)
{
    void *ctx[2];
    int n = 0, i, j;
    Cand t;

    if (max > CAND_MAX) max = CAND_MAX;
    ctx[0] = out;
    ctx[1] = &n;
    EnumChildWindows(hh, enum_cand, (LPARAM)ctx);
    if (n > max) n = max;
    /* rank 升序, area 降序 */
    for (i = 1; i < n; i++) {
        t = out[i];
        for (j = i - 1; j >= 0; j--) {
            if (out[j].rank < t.rank) break;
            if (out[j].rank == t.rank && out[j].area >= t.area) break;
            out[j + 1] = out[j];
        }
        out[j + 1] = t;
    }
    return n;
}

/* ---------------- 在一个窗口上试行取文档 ---------------- */

static IDispatch *qi_doc(IDispatch *p, const WCHAR *tag)
{
    IDispatch *d = NULL;

    if (!p) return NULL;
    if (SUCCEEDED(p->lpVtbl->QueryInterface(p, (REFIID)&IID_IHTMLDoc2, (void **)&d)) && d) {
        p->lpVtbl->Release(p);
        dg(L"%ls+QI ok ", tag);
        return d;
    }
    p->lpVtbl->Release(p);
    dg(L"%ls+QI no ", tag);
    return NULL;
}

static IDispatch *doc_from_win(HWND w)
{
    WCHAR cls[64];
    IDispatch *d = NULL, *b = NULL;
    DWORD_PTR lr = 0;
    DWORD pid = 0, me = GetCurrentProcessId();
    HRESULT hr;

    GetClassNameW(w, cls, 64);
    GetWindowThreadProcessId(w, &pid);
    dg(L"[%ls %p pid=%lu", cls, (void *)w, (unsigned long)pid);
    if (pid != me) dg(L" 跨进程!");
    dg(L"] ");

    /* 0) 关键: mshtml 不认通用 WM_GETOBJECT, 它只认自己注册的
     *    RegisterWindowMessage("WM_HTML_GETOBJECT")。收到这个它才调
     *    LresultFromObject(IID_IHTMLDocument2) 把文档对象 marshal 出来,
     *    然后再 ObjectFromLresult 取。这条路是进程内取 CHM 正文的正解。 */
    if (!g_wm_html) g_wm_html = RegisterWindowMessageW(L"WM_HTML_GETOBJECT");
    if (g_wm_html && g_ofl) {
        lr = 0;
        if (SendMessageTimeoutW(w, g_wm_html, 0, 0,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &lr) && lr) {
            hr = g_ofl((LRESULT)lr, (REFIID)&IID_IHTMLDoc2, 0, (void **)&d);
            if (SUCCEEDED(hr) && d) { dg(L"HTMLOBJ ok "); return d; }
            d = NULL;
            dg(L"HTMLOBJ=0x%08lX ", (unsigned long)hr);
            hr = g_ofl((LRESULT)lr, (REFIID)&IID_DispX, 0, (void **)&d);
            if (SUCCEEDED(hr) && d) {
                d = qi_doc(d, L"HTMLOBJdisp");
                if (d) return d;
            } else {
                d = NULL;
            }
        } else {
            dg(L"WM_HTML lr=0 ");
        }
    } else if (!g_wm_html) {
        dg(L"注册 WM_HTML_GETOBJECT 失败 ");
    }

    /* 1) 再试通用 WM_GETOBJECT (对 MSAA 有用, 对文档通常没用) */
    if (g_ofl) {
        lr = 0;
        if (SendMessageTimeoutW(w, WM_GETOBJECT, 0, OBJID_C,
                                SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &lr) && lr) {
            hr = g_ofl((LRESULT)lr, (REFIID)&IID_IHTMLDoc2, 0, (void **)&d);
            if (SUCCEEDED(hr) && d) { dg(L"OFL ok "); return d; }
            d = NULL;
            dg(L"OFL=0x%08lX ", (unsigned long)hr);
            hr = g_ofl((LRESULT)lr, (REFIID)&IID_DispX, 0, (void **)&d);
            if (SUCCEEDED(hr) && d) {
                d = qi_doc(d, L"OFLdisp");
                if (d) return d;
            } else {
                d = NULL;
            }
            hr = g_ofl((LRESULT)lr, (REFIID)&IID_Acc, 0, (void **)&d);
            if (SUCCEEDED(hr) && d) { d = qi_doc(d, L"OFLacc"); if (d) return d; }
        } else {
            dg(L"WM_GETOBJECT lr=0 ");
        }
    } else {
        dg(L"no oleacc ");
    }

    /* 2) AccessibleObjectFromWindow 直接要 IHTMLDocument2 */
    if (g_aofw) {
        hr = g_aofw(w, OBJID_DW, (REFIID)&IID_IHTMLDoc2, (void **)&d);
        if (SUCCEEDED(hr) && d) { dg(L"AOFWdoc ok "); return d; }
        d = NULL;
        dg(L"AOFWdoc=0x%08lX ", (unsigned long)hr);

        /* 3) 先要 IDispatch, 再 QI */
        hr = g_aofw(w, OBJID_DW, (REFIID)&IID_DispX, (void **)&d);
        if (SUCCEEDED(hr) && d) { d = qi_doc(d, L"AOFWdisp"); if (d) return d; }
        else d = NULL;

        /* 4) 要 IWebBrowser2, 再 get_Document */
        hr = g_aofw(w, OBJID_DW, (REFIID)&IID_WebBrowser2, (void **)&b);
        if (SUCCEEDED(hr) && b) {
            VARIANT v;
            VariantInit(&v);
            if (SUCCEEDED(dget(b, L"Document", &v)) &&
                V_VT(&v) == VT_DISPATCH && V_DISPATCH(&v)) {
                IDispatch *doc = V_DISPATCH(&v);
                doc->lpVtbl->AddRef(doc);
                VariantClear(&v);
                b->lpVtbl->Release(b);
                d = qi_doc(doc, L"WB2doc");
                if (d) return d;
                /* 有的文档本身就是 IHTMLDocument2 之外的包装, 退一步仍可用 IDispatch */
                return NULL;
            }
            VariantClear(&v);
            b->lpVtbl->Release(b);
            dg(L"WB2 nodoc ");
        } else {
            dg(L"WB2=0x%08lX ", (unsigned long)hr);
        }
    }
    return NULL;
}

/* ---------------- 对外: 找正文页窗口 / 取文档 ---------------- */

HWND dom_find_ie(HWND hh)
{
    Cand c[CAND_MAX];
    int n, i;

    if (!hh || !IsWindow(hh)) return NULL;
    n = cand_collect(hh, c, CAND_MAX);
    for (i = 0; i < n; i++) {
        WCHAR cls[64];
        GetClassNameW(c[i].w, cls, 64);
        if (lstrcmpiW(cls, L"Internet Explorer_Server") == 0) return c[i].w;
    }
    return NULL;
}

IDispatch *dom_doc(HWND hh, HWND *outIE)
{
    Cand c[CAND_MAX];
    int n, i;
    IDispatch *d;

    if (outIE) *outIE = NULL;
    if (!hh || !IsWindow(hh)) return NULL;
    ensure_oleacc();
    dgr();

    n = cand_collect(hh, c, CAND_MAX);
    dg(L"hh=%p pid=%lu 候选=%d | ", (void *)hh,
       (unsigned long)GetCurrentProcessId(), n);
    for (i = 0; i < n; i++) {
        d = doc_from_win(c[i].w);
        if (d) {
            if (outIE) *outIE = c[i].w;
            dg(L"== 成功");
            logw(L"[D] %ls", g_diag);
            return d;
        }
    }
    dg(L"== 全部失败");
    {   /* 每拍都试一次会刷屏, 失败信息 10 秒最多打一条 */
        static DWORD last;
        DWORD now = GetTickCount();

        if (now - last > 10000) {
            last = now;
            logw(L"[D] %ls", g_diag);
            dom_dump_tree(hh);
        }
    }
    return NULL;
}

/* 取一个属性, 返回其中的 IDispatch(调用方持有引用) */
static IDispatch *prop_disp(IDispatch *o, const WCHAR *name)
{
    VARIANT v;
    IDispatch *r = NULL;

    if (!o) return NULL;
    if (SUCCEEDED(dget(o, name, &v))) {
        if (V_VT(&v) == VT_DISPATCH && V_DISPATCH(&v)) r = V_DISPATCH(&v);
        else VariantClear(&v);
    }
    return r;
}

IDispatch *dom_body(IDispatch *doc)
{
    IDispatch *p;

    if (!doc) return NULL;
    p = prop_disp(doc, L"body");
    if (p) return p;
    /* frameset 文档没有 body, 退到 documentElement */
    return prop_disp(doc, L"documentElement");
}

/* ---------------- 文本工具 ---------------- */

static WCHAR *trimdup(const WCHAR *s)
{
    int n, i = 0, j = 0, sp = 0;
    WCHAR *o;

    if (!s) return NULL;
    n = lstrlenW(s);
    o = (WCHAR *)malloc(sizeof(WCHAR) * (n + 1));
    if (!o) return NULL;
    while (i < n && (s[i] == L' ' || s[i] == L'\t' || s[i] == L'\r' || s[i] == L'\n')) i++;
    for (; i < n; i++) {
        WCHAR c = s[i];
        if (c == L'\r') continue;
        if (c == L'\n' || c == L'\t') c = L' ';
        if (c == L' ') {
            if (sp) continue;
            sp = 1;
        } else sp = 0;
        o[j++] = c;
    }
    while (j > 0 && o[j - 1] == L' ') j--;
    o[j] = 0;
    return o;
}

static BOOL useful(const WCHAR *s)
{
    int n = 0, alpha = 0;
    const WCHAR *p;

    for (p = s; *p; p++) {
        n++;
        if (iswalpha((wint_t)*p)) alpha++;
    }
    return (n >= 2 && alpha > 0) ? TRUE : FALSE;
}

/* 目标语言是中文且原文本来就是中文 -> 不翻 */
static BOOL already_target(const WCHAR *s)
{
    int cjk = 0, tot = 0;
    const WCHAR *p;

    if (g_cfg.dst[0] != L'z' && g_cfg.dst[0] != L'Z') return FALSE;
    for (p = s; *p; p++) {
        if ((unsigned)*p >= 0x2E80) cjk++;
        if (!iswspace((wint_t)*p)) tot++;
    }
    return (tot > 8 && cjk * 2 > tot) ? TRUE : FALSE;
}

/* ---------------- 收集段落 ---------------- */

static int tag_count(IDispatch *el, const WCHAR *tag)
{
    VARIANT a, r, l;
    int n = 0;

    VariantInit(&r);
    V_VT(&a) = VT_BSTR; V_BSTR(&a) = SysAllocString(tag);
    if (V_BSTR(&a) && SUCCEEDED(dcall(el, L"getElementsByTagName", &a, 1, &r))) {
        if (V_VT(&r) == VT_DISPATCH && V_DISPATCH(&r)) {
            if (SUCCEEDED(dget(V_DISPATCH(&r), L"length", &l))) {
                if (V_VT(&l) == VT_I4) n = V_I4(&l);
                VariantClear(&l);
            }
        }
    }
    VariantClear(&r);
    VariantClear(&a);
    return n;
}

static int block_descendants(IDispatch *el)
{
    static const WCHAR *tags[] = {L"p", L"div", L"li", L"table", L"ul", L"ol",
                                  L"dl", L"blockquote", L"pre"};
    int i, n = 0;

    for (i = 0; i < (int)(sizeof(tags) / sizeof(tags[0])); i++)
        n += tag_count(el, tags[i]);
    return n;
}

static int collect_tag(IDispatch *body, const WCHAR *tag, Seg *segs, int max, BOOL leafOnly)
{
    VARIANT a, r;
    IDispatch *coll;
    int i, cnt = 0, got = 0;

    if (max <= 0) return 0;
    VariantInit(&r);
    V_VT(&a) = VT_BSTR; V_BSTR(&a) = SysAllocString(tag);
    if (!V_BSTR(&a)) return 0;
    if (FAILED(dcall(body, L"getElementsByTagName", &a, 1, &r))) {
        VariantClear(&a);
        return 0;
    }
    VariantClear(&a);
    if (V_VT(&r) != VT_DISPATCH || !V_DISPATCH(&r)) { VariantClear(&r); return 0; }
    coll = V_DISPATCH(&r);

    {
        VARIANT l;
        if (SUCCEEDED(dget(coll, L"length", &l))) {
            if (V_VT(&l) == VT_I4) cnt = V_I4(&l);
            VariantClear(&l);
        }
    }

    for (i = 0; i < cnt && got < max; i++) {
        VARIANT vi, el, txt, l2;
        IDispatch *pe;
        WCHAR *s;

        VariantInit(&el);
        VariantInit(&txt);
        V_VT(&vi) = VT_I4; V_I4(&vi) = i;
        if (FAILED(dcall(coll, L"item", &vi, 1, &el))) continue;
        if (V_VT(&el) != VT_DISPATCH || !V_DISPATCH(&el)) { VariantClear(&el); continue; }
        pe = V_DISPATCH(&el);

        if (leafOnly && block_descendants(pe) > 0) { VariantClear(&el); continue; }

        /* 社区里常见: 段落里只有图片, innerText 为空 -> 跳过 */
        if (SUCCEEDED(dget(pe, L"innerText", &txt)) && V_VT(&txt) == VT_BSTR && V_BSTR(&txt)) {
            s = trimdup(V_BSTR(&txt));
            if (s && lstrlenW(s) < 6000 && useful(s) && !already_target(s)) {
                pe->lpVtbl->AddRef(pe);
                segs[got].el = pe;
                segs[got].src = s;
                segs[got].out = NULL;
                lstrcpynW(segs[got].tag, tag, 16);   /* 写回时按标签选插入位置 */
                got++;
                s = NULL;
            }
            if (s) free(s);
        }
        VariantClear(&txt);
        VariantClear(&el);
        (void)l2;
    }
    VariantClear(&r);
    return got;
}

int dom_collect(IDispatch *body, Seg *segs, int max)
{
    static const WCHAR *tags[] = {L"p", L"li", L"h1", L"h2", L"h3", L"h4",
                                  L"h5", L"h6", L"dt", L"dd"};
    int i, n = 0;

    if (!body || max <= 0) return 0;
    for (i = 0; i < (int)(sizeof(tags) / sizeof(tags[0])) && n < max; i++) {
        int got = collect_tag(body, tags[i], segs + n, max - n, FALSE);
        if (got) logw(L"[D] <%ls> %d 段 (累计 %d)", tags[i], got, n + got);
        n += got;
    }
    /* 单元格 / div: 只有不含块级子元素时才当作一段, 避免重复翻译 */
    for (i = 0; i < 3 && n < max; i++) {
        static const WCHAR *leaf[] = {L"td", L"th", L"div"};
        int got = collect_tag(body, leaf[i], segs + n, max - n, TRUE);
        if (got) logw(L"[D] <%ls> %d 段 (累计 %d)", leaf[i], got, n + got);
        n += got;
    }
    return n;
}

/* ---------------- 写回译文 ---------------- */

static void esc_html(const WCHAR *s, WCHAR *o, int cch)
{
    int i = 0;

    for (; *s && i < cch - 8; s++) {
        switch (*s) {
        case L'&': o[i++] = L'&'; o[i++] = L'a'; o[i++] = L'm'; o[i++] = L'p'; o[i++] = L';'; break;
        case L'<': o[i++] = L'&'; o[i++] = L'l'; o[i++] = L't'; o[i++] = L';'; break;
        case L'>': o[i++] = L'&'; o[i++] = L'g'; o[i++] = L't'; o[i++] = L';'; break;
        case L'\r': break;
        case L'\n': o[i++] = L'<'; o[i++] = L'b'; o[i++] = L'r'; o[i++] = L'>'; break;
        default: o[i++] = *s; break;
        }
    }
    o[i] = 0;
}

/* ================= DOM 写回：只在窗口线程执行 =================
 *
 * v13/v14 的教训：dom_apply 是在注入线程(g_tid)上跑的，而 IHTMLDocument2 的元素
 * 是 jscript/mshtml 的"套间内活对象"——mshtml 会用自由线程(marshal 后直接在执行
 * 线程上跑代码)把调用接下来，于是 mshtml 的内部状态根本不在这个线程上，一条
 * get_tagName 就 0xC0000005(日志: mshtml.dll+0x362615, tid = 注入线程)。
 *
 * 结论：DOM 一次都不能从注入线程碰。所有 DOM 动作打包成 WM_TR_DOM 发给
 * HH Parent，让 hh 的界面线程(也就是创建文档的那个线程)自己执行。
 */

/* 往表格行/单元格里 afterEnd 插块级元素是非法的, mshtml 会走解析器修正,
 * 轻则打乱表格, 重则把进程带走。这类容器改成插到元素内部。 */
static BOOL tag_is_cell(const WCHAR *t)
{
    static const WCHAR *bad[] = {L"TD", L"TH", L"TR", L"TBODY", L"THEAD",
                                 L"TFOOT", L"TABLE", L"COLGROUP"};
    int i;

    if (!t) return FALSE;
    for (i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++)
        if (!lstrcmpiW(t, bad[i])) return TRUE;
    return FALSE;
}

static int dom_apply_ui(Attach *a, WCHAR **out, int n)
{
    int i, done = 0;

    if (!a || n <= 0) return 0;
    logw(L"[A] apply 开始 tid=%lu nseg=%d (窗口线程)",
         (unsigned long)GetCurrentThreadId(), n);

    for (i = 0; i < n; i++) {
        Seg *s = &a->seg[i];
        WCHAR esc[12000];
        WCHAR *html;
        VARIANT av[2], r, pn;
        const WCHAR *pos;
        const WCHAR *txt;
        HRESULT hr;
        int alive = 0;

        txt = (out && out[i] && out[i][0]) ? out[i] : NULL;
        if (!txt) txt = s->out;
        if (!s->el || !txt) continue;

        /* 页面切换过的话旧节点已经脱离文档树, 别去碰它 */
        VariantInit(&pn);
        if (SUCCEEDED(dget(s->el, L"parentNode", &pn)) &&
            V_VT(&pn) == VT_DISPATCH && V_DISPATCH(&pn)) alive = 1;
        VariantClear(&pn);
        if (!alive) { logw(L"[A] seg %d 元素已脱离文档, 跳过", i + 1); continue; }

        esc_html(txt, esc, 12000);
        html = (WCHAR *)malloc(sizeof(WCHAR) * (lstrlenW(esc) + 400));
        if (!html) continue;
        lstrcpyW(html,
            L"<div style=\"margin:2px 0 10px 0;padding:4px 10px;border-left:3px solid #2f7ad6;"
            L"background:#eef5ff;color:#123a63;font-family:inherit;font-size:inherit;line-height:1.6;\">");
        lstrcatW(html, esc);
        lstrcatW(html, L"</div>");

        pos = tag_is_cell(s->tag) ? L"beforeEnd" : L"afterEnd";

        /* 写前日志: 万一还是崩, 最后一行就是死在哪一段 */
        logw(L"[A] seg %d/%d tag=%ls pos=%ls 文本=%d字", i + 1, n,
             s->tag[0] ? s->tag : L"?", pos, (int)lstrlenW(esc));

        VariantInit(&r);
        V_VT(&av[0]) = VT_BSTR; V_BSTR(&av[0]) = SysAllocString(pos);
        V_VT(&av[1]) = VT_BSTR; V_BSTR(&av[1]) = SysAllocString(html);
        hr = dcall(s->el, L"insertAdjacentHTML", av, 2, &r);
        logw(L"[A] seg %d hr=0x%08lX", i + 1, (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            VARIANT nx;
            VARIANT lc;

            done++;
            /* afterEnd: 下一个兄弟节点; beforeEnd: 最后一个子节点 */
            if (tag_is_cell(s->tag)) {
                VariantInit(&lc);
                if (SUCCEEDED(dget(s->el, L"lastChild", &lc)) &&
                    V_VT(&lc) == VT_DISPATCH && V_DISPATCH(&lc) && a->nins < MAX_SEG) {
                    V_DISPATCH(&lc)->lpVtbl->AddRef(V_DISPATCH(&lc));
                    a->ins[a->nins++] = V_DISPATCH(&lc);
                } else if (V_VT(&lc) == VT_DISPATCH && V_DISPATCH(&lc)) {
                    V_DISPATCH(&lc)->lpVtbl->Release(V_DISPATCH(&lc));
                }
            } else {
                VariantInit(&nx);
                if (SUCCEEDED(dget(s->el, L"nextSibling", &nx)) &&
                    V_VT(&nx) == VT_DISPATCH && V_DISPATCH(&nx) && a->nins < MAX_SEG) {
                    V_DISPATCH(&nx)->lpVtbl->AddRef(V_DISPATCH(&nx));
                    a->ins[a->nins++] = V_DISPATCH(&nx);
                } else if (V_VT(&nx) == VT_DISPATCH && V_DISPATCH(&nx)) {
                    V_DISPATCH(&nx)->lpVtbl->Release(V_DISPATCH(&nx));
                }
            }
        }
        VariantClear(&r);
        VariantClear(&av[0]);
        VariantClear(&av[1]);
        free(html);
    }
    logw(L"[A] apply 完成 插入=%d/%d 节点表=%d", done, n, a->nins);
    return done ? 1 : 0;
}

static int dom_remove_ui(Attach *a)
{
    int i, n = 0;

    if (!a) return 0;
    for (i = 0; i < a->nins; i++) {
        VARIANT pn, r;
        VariantInit(&pn);
        if (a->ins[i]) {
            if (SUCCEEDED(dget(a->ins[i], L"parentNode", &pn)) &&
                V_VT(&pn) == VT_DISPATCH && V_DISPATCH(&pn)) {
                VARIANT arg;
                VariantInit(&r);
                V_VT(&arg) = VT_DISPATCH; V_DISPATCH(&arg) = a->ins[i];
                if (SUCCEEDED(dcall(V_DISPATCH(&pn), L"removeChild", &arg, 1, &r))) n++;
                VariantClear(&r);
            }
            VariantClear(&pn);
            a->ins[i]->lpVtbl->Release(a->ins[i]);
            a->ins[i] = NULL;
        }
    }
    a->nins = 0;
    if (a->nseg > 0) logw(L"[A] 移除译文节点 %d 个", n);
    return n;
}

static int dom_alive_ui(Attach *a)
{
    VARIANT pn;
    int ok = 0;

    if (!a || a->nins <= 0) return 1;
    VariantInit(&pn);
    if (SUCCEEDED(dget(a->ins[0], L"parentNode", &pn)) &&
        V_VT(&pn) == VT_DISPATCH && V_DISPATCH(&pn))
        ok = 1;
    VariantClear(&pn);
    return ok;
}

void dom_release_segs(Seg *segs, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        if (segs[i].el) segs[i].el->lpVtbl->Release(segs[i].el);
        if (segs[i].src) free(segs[i].src);
        if (segs[i].out) free(segs[i].out);
        segs[i].el = NULL;
        segs[i].src = NULL;
        segs[i].out = NULL;
        segs[i].tag[0] = 0;
    }
}

/* 只释放引用, 不去动 DOM(页面已经换了, 旧节点无从删除) */
static void dom_reset_ui(Attach *a)
{
    int i;

    if (!a) return;
    for (i = 0; i < a->nins; i++) {
        if (a->ins[i]) { a->ins[i]->lpVtbl->Release(a->ins[i]); a->ins[i] = NULL; }
    }
    a->nins = 0;
    if (a->nseg) {
        dom_release_segs(a->seg, a->nseg);
        a->nseg = 0;
    }
}

/* ---------------- 任意线程可调用的入口 ---------------- */

static int on_ui_thread(Attach *a)
{
    if (!a || !a->hh || !IsWindow(a->hh)) return -1;
    return (GetCurrentThreadId() == GetWindowThreadProcessId(a->hh, NULL)) ? 1 : 0;
}

static int ui_op(Attach *a, int op, WCHAR **out, int n)
{
    DomReq r;

    if (!a || !a->hh || !IsWindow(a->hh)) return -1;
    r.a = a; r.out = out; r.n = n; r.hr = -1;
    SendMessageW(a->hh, WM_TR_DOM, (WPARAM)op, (LPARAM)&r);
    if (r.hr < 0 && op != DOM_OP_ALIVE)
        logw(L"[A] WM_TR_DOM 没人接 op=%d hh=%p (子类化不在 HH Parent 上?)",
             op, (void *)a->hh);
    return r.hr;
}

int dom_apply(Attach *a, WCHAR **out, int n)
{
    int t = on_ui_thread(a);

    if (t < 0) return -1;
    if (t) return dom_apply_ui(a, out, n);
    return ui_op(a, DOM_OP_APPLY, out, n);
}

void dom_remove(Attach *a)
{
    int t = on_ui_thread(a);

    if (t <= 0) { if (t < 0) return; ui_op(a, DOM_OP_REMOVE, NULL, 0); return; }
    dom_remove_ui(a);
}

int dom_still_alive(Attach *a)
{
    int t = on_ui_thread(a);

    if (t < 0) return 1;
    if (t) return dom_alive_ui(a);
    return ui_op(a, DOM_OP_ALIVE, NULL, 0);
}

void dom_reset(Attach *a)
{
    int t = on_ui_thread(a);

    if (t < 0) return;
    if (t) { dom_reset_ui(a); return; }
    ui_op(a, DOM_OP_RESET, NULL, 0);
}

/* 在 HH Parent 的窗口过程里被调用(也就是 hh 的界面线程) */
LRESULT dom_ui_dispatch(WPARAM w, LPARAM l)
{
    DomReq *r = (DomReq *)l;

    if (!r || !r->a) return 0;
    switch ((int)w) {
    case DOM_OP_APPLY:  r->hr = dom_apply_ui(r->a, r->out, r->n); break;
    case DOM_OP_REMOVE: r->hr = dom_remove_ui(r->a); break;
    case DOM_OP_ALIVE:  r->hr = dom_alive_ui(r->a); break;
    case DOM_OP_RESET:  dom_reset_ui(r->a); r->hr = 1; break;
    default: break;
    }
    return r->hr;
}

/* 取当前页面的 URL。CHM 里的页面形如
 *   mk:@MSITStore:C:\dir\book.chm::/page.htm
 * 有了它就能定位到 .chm 本体, 把译文缓存写在书的旁边。
 */
BOOL dom_url(IDispatch *doc, WCHAR *buf, int cch)
{
    VARIANT v;
    BOOL ok = FALSE;

    if (!doc || !buf || cch <= 0) return FALSE;
    buf[0] = 0;
    if (SUCCEEDED(dget(doc, L"url", &v))) {
        if (v.vt == VT_BSTR && v.bstrVal) {
            lstrcpynW(buf, v.bstrVal, cch);
            ok = buf[0] != 0;
        } else if (v.vt != VT_EMPTY && v.vt != VT_NULL) {
            VARIANT s2;

            VariantInit(&s2);
            if (SUCCEEDED(VariantChangeType(&s2, &v, 0, VT_BSTR)) && s2.vt == VT_BSTR) {
                lstrcpynW(buf, s2.bstrVal, cch);
                ok = buf[0] != 0;
                VariantClear(&s2);
            }
        }
        VariantClear(&v);
    }
    logw(L"[K] 页面 URL: %ls", ok ? buf : L"(取不到)");
    return ok;
}
