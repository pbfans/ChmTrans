/* inject.c -- 注入器 (ChmTransInject.exe / ChmTransInject32.exe)
 *
 * 做法: 找到 "HH Parent" 窗口所属进程, 对它做
 *       OpenProcess + VirtualAllocEx + WriteProcessMemory + CreateRemoteThread(LoadLibraryW)
 *
 * 位数必须一致:
 *   x64 注入器 -> ChmTransDll64.dll  (x64 宿主: hh.exe / poide.exe ...)
 *   x86 注入器 -> ChmTransDll32.dll  (32 位宿主)
 * 目标位数不同就自动拉起同目录的另一份注入器代劳。
 *
 * 用法:
 *   ChmTransInject.exe            找到就注入; 找不到就等 60 秒(这期间打开 CHM)
 *   ChmTransInject.exe -k         常驻监视, 新开的阅读器自动注入
 *   ChmTransInject.exe 1234       只处理指定 PID
 *   ChmTransInject.exe -u 1234    从该进程卸载
 */
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <wchar.h>      /* wcsrchr / swprintf / vswprintf / wcstoul: Pelles C 不随 windows.h 一起给 */

#define FRAME_CLASS L"HH Parent"
#define DLL64_NAME  L"ChmTransDll64.dll"
#define DLL32_NAME  L"ChmTransDll32.dll"
#define EXE64_NAME  L"ChmTransInject.exe"
#define EXE32_NAME  L"ChmTransInject32.exe"

#define MAXPID 64

typedef struct {
    DWORD pid[MAXPID];
    int   n;
} PidList;

static BOOL pid_has(PidList *l, DWORD pid)
{
    int i;

    for (i = 0; i < l->n; i++) if (l->pid[i] == pid) return TRUE;
    return FALSE;
}

static void pid_add(PidList *l, DWORD pid)
{
    if (pid == 0 || pid == GetCurrentProcessId()) return;
    if (pid_has(l, pid)) return;
    if (l->n >= MAXPID) return;
    l->pid[l->n++] = pid;
}

static BOOL CALLBACK enum_child(HWND w, LPARAM lp)
{
    WCHAR cls[64];
    DWORD pid = 0;

    GetClassNameW(w, cls, 64);
    if (lstrcmpiW(cls, FRAME_CLASS) == 0) {
        GetWindowThreadProcessId(w, &pid);
        pid_add((PidList *)lp, pid);
    }
    return TRUE;
}

static BOOL CALLBACK enum_top(HWND w, LPARAM lp)
{
    WCHAR cls[64];
    DWORD pid = 0;

    GetClassNameW(w, cls, 64);
    if (lstrcmpiW(cls, FRAME_CLASS) == 0) {
        GetWindowThreadProcessId(w, &pid);
        pid_add((PidList *)lp, pid);
        return TRUE;
    }
    EnumChildWindows(w, enum_child, lp);
    return TRUE;
}

static void scan(PidList *l)
{
    l->n = 0;
    EnumWindows(enum_top, (LPARAM)l);
}

static void exe_dir(WCHAR *dir, int cch)
{
    WCHAR *s;

    GetModuleFileNameW(NULL, dir, cch);
    s = wcsrchr(dir, L'\\');
    if (s) s[1] = 0;
}

static BOOL self_is32(void)
{
    BOOL wow = FALSE;

    if (IsWow64Process(GetCurrentProcess(), &wow)) return wow;
    return FALSE;
}

/* 目标进程是 32 位(跑在 WOW64 上)? *ok = 查询是否成功 */
static BOOL target_is32(DWORD pid, BOOL *ok)
{
    HANDLE hp;
    BOOL wow = FALSE;

    *ok = FALSE;
    hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) hp = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!hp) return FALSE;
    if (IsWow64Process(hp, &wow)) *ok = TRUE;
    CloseHandle(hp);
    return wow;
}

/* 目标进程里某模块的基址, 找不到返回 NULL */
static HMODULE remote_module(DWORD pid, const WCHAR *name)
{
    HANDLE snap;
    MODULEENTRY32W me;
    HMODULE r = NULL;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return NULL;
    ZeroMemory(&me, sizeof(me));
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            if (lstrcmpiW(me.szModule, name) == 0) { r = (HMODULE)me.modBaseAddr; break; }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return r;
}

static void log_msg(WCHAR *msg, int cch, const WCHAR *fmt, ...)
{
    int n = lstrlenW(msg);
    va_list ap;

    if (n >= cch - 2) return;
    va_start(ap, fmt);
    vswprintf(msg + n, cch - n, fmt, ap);
    va_end(ap);
    lstrcatW(msg, L"\r\n");
}

static BOOL inject_dll(DWORD pid, const WCHAR *dll, WCHAR *err, int cchErr)
{
    HANDLE hp, th;
    void *mem;
    SIZE_T bytes;
    SIZE_T wr = 0;
    DWORD code = 0;
    HMODULE k32;
    LPTHREAD_START_ROUTINE fn;

    err[0] = 0;
    hp = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                     PROCESS_VM_OPERATION | PROCESS_VM_WRITE,
                     FALSE, pid);
    if (!hp) {
        swprintf(err, cchErr, L"OpenProcess 失败, GetLastError=%lu", (unsigned long)GetLastError());
        return FALSE;
    }

    bytes = (SIZE_T)(lstrlenW(dll) + 1) * sizeof(WCHAR);
    mem = VirtualAllocEx(hp, NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) {
        swprintf(err, cchErr, L"VirtualAllocEx 失败, GetLastError=%lu", (unsigned long)GetLastError());
        CloseHandle(hp);
        return FALSE;
    }
    if (!WriteProcessMemory(hp, mem, dll, bytes, &wr) || wr != bytes) {
        swprintf(err, cchErr, L"WriteProcessMemory 失败, GetLastError=%lu", (unsigned long)GetLastError());
        VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
        CloseHandle(hp);
        return FALSE;
    }

    k32 = GetModuleHandleW(L"kernel32.dll");
    fn = (LPTHREAD_START_ROUTINE)GetProcAddress(k32, "LoadLibraryW");
    th = CreateRemoteThread(hp, NULL, 0, fn, mem, 0, NULL);
    if (!th) {
        swprintf(err, cchErr, L"CreateRemoteThread 失败, GetLastError=%lu", (unsigned long)GetLastError());
        VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
        CloseHandle(hp);
        return FALSE;
    }
    WaitForSingleObject(th, 15000);
    GetExitCodeThread(th, &code);
    CloseHandle(th);
    VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
    CloseHandle(hp);

    if (code == 0) {
        lstrcpynW(err, L"远程 LoadLibraryW 返回 0(位数不对或 DLL 依赖缺失)", cchErr);
        return FALSE;
    }
    return TRUE;
}

static BOOL unload_dll(DWORD pid, const WCHAR *dllname, WCHAR *err, int cchErr)
{
    HANDLE hp, th;
    HMODULE k32, base;
    LPTHREAD_START_ROUTINE fn;
    DWORD code = 0;

    err[0] = 0;
    base = remote_module(pid, dllname);
    if (!base) { lstrcpynW(err, L"该进程里没有这个 DLL", cchErr); return FALSE; }

    hp = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                     PROCESS_VM_OPERATION | PROCESS_VM_WRITE, FALSE, pid);
    if (!hp) { swprintf(err, cchErr, L"OpenProcess 失败 %lu", (unsigned long)GetLastError()); return FALSE; }
    k32 = GetModuleHandleW(L"kernel32.dll");
    fn = (LPTHREAD_START_ROUTINE)GetProcAddress(k32, "FreeLibrary");
    th = CreateRemoteThread(hp, NULL, 0, fn, (LPVOID)base, 0, NULL);
    if (!th) {
        CloseHandle(hp);
        lstrcpynW(err, L"CreateRemoteThread 失败", cchErr);
        return FALSE;
    }
    WaitForSingleObject(th, 5000);
    GetExitCodeThread(th, &code);
    CloseHandle(th);
    CloseHandle(hp);
    return TRUE;
}

/* 位数不同 -> 拉起另一份注入器代劳 */
static BOOL relaunch_other(DWORD pid, BOOL need32, WCHAR *err, int cchErr)
{
    WCHAR dir[MAX_PATH], exe[MAX_PATH], cmd[MAX_PATH + 32];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    exe_dir(dir, MAX_PATH);
    lstrcpynW(exe, dir, MAX_PATH);
    lstrcatW(exe, need32 ? EXE32_NAME : EXE64_NAME);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        swprintf(err, cchErr, L"缺少 %ls, 无法处理该进程", need32 ? EXE32_NAME : EXE64_NAME);
        return FALSE;
    }
    swprintf(cmd, MAX_PATH + 32, L"\"%ls\" %lu", exe, (unsigned long)pid);
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        swprintf(err, cchErr, L"启动 %ls 失败 %lu", need32 ? EXE32_NAME : EXE64_NAME,
                 (unsigned long)GetLastError());
        return FALSE;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    lstrcpynW(err, L"已转交对应位数的注入器", cchErr);
    return TRUE;
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    int argc = 0, i;
    LPWSTR *argv;
    BOOL watch = FALSE, unload = FALSE, self32;
    DWORD only = 0;
    WCHAR msg[4096], err[512], dll[MAX_PATH];
    int okn = 0, badn = 0;
    PidList todo, done;
    int waited;

    (void)hi; (void)hp; (void)cmd; (void)show;

    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (i = 1; i < argc; i++) {
        if (lstrcmpiW(argv[i], L"-k") == 0) watch = TRUE;
        else if (lstrcmpiW(argv[i], L"-u") == 0) unload = TRUE;
        else {
            DWORD v = (DWORD)wcstoul(argv[i], NULL, 10);
            if (v) only = v;
        }
    }
    if (argv) LocalFree(argv);

    self32 = self_is32();
    msg[0] = 0;
    done.n = 0;
    waited = 0;

    for (;;) {
        if (only) {
            todo.n = 0;
            pid_add(&todo, only);
        } else {
            scan(&todo);
        }

        for (i = 0; i < todo.n; i++) {
            DWORD pid = todo.pid[i];
            BOOL okq = FALSE, host32;

            if (pid_has(&done, pid)) continue;
            host32 = target_is32(pid, &okq);
            if (!okq) { log_msg(msg, 4096, L"PID %lu  打不开进程", (unsigned long)pid); badn++; continue; }
            pid_add(&done, pid);

            if (host32 != self32) {
                if (relaunch_other(pid, host32, err, 512)) {
                    log_msg(msg, 4096, L"PID %lu  %ls", (unsigned long)pid, err);
                    okn++;
                } else {
                    log_msg(msg, 4096, L"PID %lu  失败: %ls", (unsigned long)pid, err);
                    badn++;
                }
                continue;
            }

            exe_dir(dll, MAX_PATH);
            lstrcatW(dll, host32 ? DLL32_NAME : DLL64_NAME);

            if (unload) {
                if (unload_dll(pid, host32 ? DLL32_NAME : DLL64_NAME, err, 512))
                    log_msg(msg, 4096, L"PID %lu  已请求卸载", (unsigned long)pid);
                else
                    log_msg(msg, 4096, L"PID %lu  卸载失败: %ls", (unsigned long)pid, err);
                continue;
            }

            if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
                log_msg(msg, 4096, L"PID %lu  失败: 找不到 %ls", (unsigned long)pid, dll);
                badn++;
                continue;
            }
            if (inject_dll(pid, dll, err, 512)) {
                log_msg(msg, 4096, L"PID %lu  \u5df2\u6ce8\u5165 %ls",
                        (unsigned long)pid, host32 ? DLL32_NAME : DLL64_NAME);
                okn++;
            } else {
                log_msg(msg, 4096, L"PID %lu  \u5931\u8d25: %ls", (unsigned long)pid, err);
                badn++;
            }
        }

        if (only) break;
        if (okn > 0 && !watch) break;
        if (badn > 0 && !watch) break;
        if (waited == 0) {
            MessageBoxW(NULL,
                        L"\u6ca1\u627e\u5230 \u201cHH Parent\u201d \u7a97\u53e3\u3002\r\n\r\n"
                        L"\u70b9\u786e\u5b9a\u540e\u7ee7\u7eed\u7b49 60 \u79d2 \u2014\u2014 "
                        L"\u8bf7\u5728\u8fd9\u671f\u95f4\u6253\u5f00 CHM \u5e2e\u52a9\u7a97\u53e3\u3002\r\n"
                        L"(\u4e00\u76f4\u76d1\u89c6: \u547d\u4ee4\u884c\u52a0 -k)",
                        L"ChmTrans \u6ce8\u5165\u5668", MB_ICONINFORMATION);
        }
        if (waited >= 120) break;
        Sleep(500);
        waited++;
    }

    if (msg[0])
        MessageBoxW(NULL, msg, L"ChmTrans \u6ce8\u5165\u5668", MB_ICONINFORMATION);
    else
        MessageBoxW(NULL,
                    L"\u6ca1\u6709\u53ef\u6ce8\u5165\u7684\u9605\u8bfb\u5668\u8fdb\u7a0b\u3002\r\n"
                    L"\u8bf7\u5148\u6253\u5f00 CHM \u5e2e\u52a9\u7a97\u53e3, \u518d\u8fd0\u884c\u672c\u7a0b\u5e8f\u3002",
                    L"ChmTrans \u6ce8\u5165\u5668", MB_ICONWARNING);

    return okn > 0 ? 0 : 1;
}
