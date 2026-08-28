// ============================================================
//  loader.cpp — mc_esp.exe 单文件自注入加载器
//
//  mc_esp.dll 不再作为单独文件分发：构建时被转换为字节数组
//  (build_tmp/payload.h) 编译进本 EXE。运行时：
//    1. 自动查找 Minecraft (java.exe/javaw.exe) 进程；
//    2. 把内嵌 DLL 解包到 %TEMP%；
//    3. 通过命名内存映射把【数据目录】告诉 DLL（默认 %APPDATA%\mc_esp）；
//    4. 远程桩 + RtlUserThreadStart 伪装线程起点后 LoadLibraryW；
//    5. 注入完成后删除临时 DLL。
//
//  用法:
//    mc_esp.exe                自动查找 Minecraft 并注入
//    mc_esp.exe -pid <PID>     注入指定 PID
//    mc_esp.exe -find          仅查找进程，不注入
//    mc_esp.exe -dir <PATH>    自定义 esp.ini / esp_log.txt 目录
// ============================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

#include "payload.h"   // g_payloadDll / g_payloadDllSize（build.bat 生成）

static const wchar_t* kTitleSub = L"Minecraft";
static void PrintW(const wchar_t* fmt, ...);
static wchar_t g_loaderLogPath[MAX_PATH * 2] = {};
static wchar_t g_bootLogPath[MAX_PATH * 2] = {};

static void LLogTo(const wchar_t* path, const char* utf8, int n8) {
    if (!path || !path[0] || n8 <= 0) return;
    HANDLE h = CreateFileW(path, GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFilePointer(h, 0, nullptr, FILE_END);
    DWORD wr = 0;
    WriteFile(h, utf8, (DWORD)n8, &wr, nullptr);
    CloseHandle(h);
}

static void LLog(const wchar_t* fmt, ...) {
    wchar_t wbuf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vswprintf(wbuf, 1023, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    PrintW(L"%ls", wbuf);
    char utf8[4096];
    int n8 = WideCharToMultiByte(CP_UTF8, 0, wbuf, n, utf8, sizeof(utf8) - 2, nullptr, nullptr);
    if (n8 <= 0) return;
    utf8[n8++] = '\r'; utf8[n8++] = '\n';
    LLogTo(g_bootLogPath, utf8, n8);
    if (g_loaderLogPath[0] && _wcsicmp(g_loaderLogPath, g_bootLogPath) != 0)
        LLogTo(g_loaderLogPath, utf8, n8);
}

// ------------------------------------------------------------
// 控制台输出（WriteConsoleW，保证中文/宽路径不乱码）
// ------------------------------------------------------------
static void PrintW(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vswprintf(buf, 2047, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    wcscat(buf, L"\r\n");

    const size_t len = wcslen(buf);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    if (out && out != INVALID_HANDLE_VALUE &&
        WriteConsoleW(out, buf, (DWORD)len, &written, nullptr)) {
        return;
    }
    char utf8[8192];
    int n8 = WideCharToMultiByte(CP_UTF8, 0, buf, (int)len, utf8, sizeof(utf8), nullptr, nullptr);
    if (n8 > 0) {
        DWORD w8 = 0;
        if (out && out != INVALID_HANDLE_VALUE &&
            WriteFile(out, utf8, (DWORD)n8, &w8, nullptr)) {
            return;
        }
        fwrite(utf8, 1, (size_t)n8, stdout);
        fflush(stdout);
    }
}

// ------------------------------------------------------------
// 进程判断
// ------------------------------------------------------------
static bool IsJavaProcessW(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    bool isJava = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == pid &&
                (_wcsicmp(pe.szExeFile, L"java.exe") == 0 ||
                 _wcsicmp(pe.szExeFile, L"javaw.exe") == 0)) {
                isJava = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return isJava;
}

static int ListJavaPids(DWORD* out, int max) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    int count = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"java.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"javaw.exe") == 0) {
                if (count < max) out[count++] = pe.th32ProcessID;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return count;
}

// ------------------------------------------------------------
// 自动查找 Minecraft 窗口
// ------------------------------------------------------------
struct FindCtx { const wchar_t* sub; DWORD pid; };

static BOOL CALLBACK EnumTitleProc(HWND hwnd, LPARAM lp) {
    auto* ctx = (FindCtx*)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t title[256] = {};
    if (GetWindowTextW(hwnd, title, 256) == 0) return TRUE;
    if (!wcsstr(title, ctx->sub)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid && IsJavaProcessW(pid)) { ctx->pid = pid; return FALSE; }
    return TRUE;
}

static BOOL CALLBACK EnumClassProc(HWND hwnd, LPARAM lp) {
    auto* ctx = (FindCtx*)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t cls[128] = {};
    if (GetClassNameW(hwnd, cls, 128) == 0) return TRUE;
    if (!wcsstr(cls, L"GLFW") && !wcsstr(cls, L"LWJGL")) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid && IsJavaProcessW(pid)) { ctx->pid = pid; return FALSE; }
    return TRUE;
}

static DWORD AutoFindMinecraftPid() {
    FindCtx ctx = {kTitleSub, 0};
    EnumWindows(EnumTitleProc, (LPARAM)&ctx);
    if (ctx.pid) return ctx.pid;

    PrintW(L"[*] 按窗口标题未找到，尝试按 GLFW/LWJGL 窗口类查找 ...");
    ctx = {nullptr, 0};
    EnumWindows(EnumClassProc, (LPARAM)&ctx);
    if (ctx.pid) return ctx.pid;

    DWORD pids[128];
    int n = ListJavaPids(pids, 128);
    if (n == 1) {
        PrintW(L"[*] 只发现一个 Java 进程，使用 PID=%lu", pids[0]);
        return pids[0];
    }
    if (n > 1) {
        PrintW(L"[!] 发现 %d 个 Java 进程，无法自动确定 Minecraft：", n);
        for (int i = 0; i < n; ++i) PrintW(L"    PID=%lu", pids[i]);
        PrintW(L"    请指定: mc_esp.exe -pid <PID>");
        return 0;
    }
    PrintW(L"[!] 未找到 Minecraft 进程。");
    PrintW(L"    请先启动游戏，再运行 mc_esp.exe；");
    PrintW(L"    或手动指定: mc_esp.exe -pid <PID>");
    return 0;
}

// ------------------------------------------------------------
// 路径工具
// ------------------------------------------------------------
static void AppendSep(wchar_t* p) {
    size_t n = wcslen(p);
    if (n == 0 || p[n - 1] != L'\\') wcscat(p, L"\\");
}

// 数据目录优先级与 DLL 内的 data_directory() 保持一致：
// MC_ESP_DATA_DIR > %APPDATA%\mc_esp > C:\mc_esp（异常兜底）。
static bool GetDataDirW(wchar_t* out, size_t cap) {
    wchar_t env[2048] = {0};
    DWORD n = GetEnvironmentVariableW(L"MC_ESP_DATA_DIR", env, 2048);
    if (n > 0 && n < 2048) {
        if (wcslen(env) + 1 >= cap) return false;
        wcscpy(out, env);
        AppendSep(out);
        CreateDirectoryW(out, nullptr);
        return true;
    }
    n = GetEnvironmentVariableW(L"APPDATA", env, 2048);
    if (n > 0 && n < 2048 && wcslen(env) + 8 < cap) {
        wcscpy(out, env);
        AppendSep(out);
        wcscat(out, L"mc_esp");
    } else {
        wcscpy(out, L"C:\\mc_esp");
    }
    AppendSep(out);
    CreateDirectoryW(out, nullptr);
    return wcslen(out) < cap;
}

static ULONGLONG FileSizeW(const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &data)) return 0;
    return ((ULONGLONG)data.nFileSizeHigh << 32) | (ULONGLONG)data.nFileSizeLow;
}

// ------------------------------------------------------------
// 清理之前运行遗留的临时 payload（游戏已退出时通常都能删除成功）
// ------------------------------------------------------------
static void CleanupStalePayloads() {
    wchar_t pattern[MAX_PATH] = {};
    DWORD tn = GetTempPathW(MAX_PATH, pattern);
    if (tn == 0 || tn >= MAX_PATH - 16) return;
    wcscat(pattern, L"~DF????????.dll");

    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            wchar_t full[MAX_PATH] = {};
            DWORD tn2 = GetTempPathW(MAX_PATH, full);
            if (tn2 && tn2 < MAX_PATH - 32) {
                wcscat(full, fd.cFileName);
                DeleteFileW(full);
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// ------------------------------------------------------------
// 内嵌 DLL 解包到 %TEMP%
// ------------------------------------------------------------
static bool ExtractPayload(wchar_t* out, size_t cap) {
    wchar_t temp[MAX_PATH] = {};
    DWORD tn = GetTempPathW(MAX_PATH, temp);
    if (tn == 0 || tn >= MAX_PATH) {
        PrintW(L"[!] 无法获取临时目录");
        return false;
    }
    wchar_t name[64];
    swprintf(name, 64, L"~DF%08lX.dll",
             (unsigned long)(GetTickCount() ^ GetCurrentProcessId() ^ 0xA5A5A5A5u));
    wcscpy(out, temp);
    wcscat(out, name);
    if (wcslen(out) >= cap) { PrintW(L"[!] 临时路径过长"); return false; }

    HANDLE h = CreateFileW(out, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_HIDDEN |
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        PrintW(L"[!] 创建临时 DLL 失败，错误码 %lu", GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(h, g_payloadDll, g_payloadDllSize, &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || written != g_payloadDllSize) {
        PrintW(L"[!] 写入临时 DLL 失败（%lu / %u）", written, g_payloadDllSize);
        DeleteFileW(out);
        return false;
    }
    return true;
}

// ------------------------------------------------------------
// 把数据目录通过命名内存映射告诉目标进程内的 DLL。
// 名称固定为 Local\mc_esp_dir_<pid>，DLL 的 DllMain 会优先读取。
// ------------------------------------------------------------
static bool PublishDataDir(DWORD pid, const wchar_t* dir,
                             HANDLE& map, void*& view) {
    map = nullptr; view = nullptr;
    wchar_t name[96];
    swprintf(name, 96, L"Local\\SessionMeta_%lu", pid);

    const DWORD size = 4096;
    map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                             0, size, name);
    if (!map) {
        PrintW(L"[!] 创建目录映射失败，错误码 %lu", GetLastError());
        return false;
    }
    view = MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, size);
    if (!view) {
        PrintW(L"[!] 映射目录视图失败，错误码 %lu", GetLastError());
        CloseHandle(map);
        map = nullptr;
        return false;
    }
    memset(view, 0, size);
    memcpy(view, dir, (wcslen(dir) + 1) * sizeof(wchar_t));
    return true;
}

static void CloseDataDir(HANDLE& map, void*& view) {
    if (view) { UnmapViewOfFile(view); view = nullptr; }
    if (map) { CloseHandle(map); map = nullptr; }
}

static void HideThreadFromDebugger(HANDLE h) {
    using Fn = LONG (WINAPI*)(HANDLE, ULONG, PVOID, ULONG);
    static Fn NtSet = nullptr;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        NtSet = (Fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationThread");
    }
    if (h && NtSet) NtSet(h, 0x11, nullptr, 0);
}

static LPTHREAD_START_ROUTINE RtlUserThreadStartAddr() {
    return (LPTHREAD_START_ROUTINE)GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "RtlUserThreadStart");
}

static DWORD IntegrityRidOf(HANDLE proc) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &tok)) return 0;
    BYTE buf[256];
    DWORD n = 0, rid = 0;
    if (GetTokenInformation(tok, TokenIntegrityLevel, buf, sizeof(buf), &n)) {
        auto* til = (TOKEN_MANDATORY_LABEL*)buf;
        rid = *GetSidSubAuthority(til->Label.Sid,
            (DWORD)(*GetSidSubAuthorityCount(til->Label.Sid) - 1));
    }
    CloseHandle(tok);
    return rid;
}

static DWORD IntegrityRidOfPid(DWORD pid) {
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return 0;
    DWORD rid = IntegrityRidOf(proc);
    CloseHandle(proc);
    return rid;
}

static DWORD SelfIntegrityRid() {
    return IntegrityRidOf(GetCurrentProcess());
}

static bool SelfDir(wchar_t* out, size_t cap) {
    if (!GetModuleFileNameW(nullptr, out, (DWORD)cap)) return false;
    wchar_t* slash = wcsrchr(out, L'\\');
    if (slash) *(slash + 1) = L'\0';
    return true;
}

static bool ElevateJobPath(wchar_t* out, size_t cap) {
    if (!SelfDir(out, cap)) return false;
    if (wcslen(out) + 12 >= cap) return false;
    wcscat(out, L"elevate.job");
    return true;
}

static bool WriteUtf8File(const wchar_t* path, const char* utf8) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, utf8, (DWORD)strlen(utf8), &wr, nullptr);
    CloseHandle(h);
    return ok != 0;
}

static bool WideToUtf8Buf(const wchar_t* w, char* out, size_t cap) {
    if (!w || !w[0]) { if (cap) out[0] = 0; return true; }
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, nullptr, nullptr);
    return n > 0;
}

// ShellExecute runas 会拆掉路径（\ 被吃、/ 当开关、| 当管道）。
// 路径改写到注入器同目录 elevate.job，命令行只保留 -pid / -job。
static bool WriteElevateJob(DWORD pid, const wchar_t* dataDir, const wchar_t* dllPath) {
    wchar_t path[MAX_PATH * 2] = {};
    if (!ElevateJobPath(path, MAX_PATH * 2)) return false;
    char dllU8[MAX_PATH * 4] = {};
    char dirU8[MAX_PATH * 4] = {};
    WideToUtf8Buf(dllPath, dllU8, sizeof(dllU8));
    wchar_t dirTrim[MAX_PATH * 2] = {};
    if (dataDir && dataDir[0]) {
        wcscpy(dirTrim, dataDir);
        size_t n = wcslen(dirTrim);
        if (n && (dirTrim[n - 1] == L'\\' || dirTrim[n - 1] == L'/'))
            dirTrim[n - 1] = 0;
        WideToUtf8Buf(dirTrim, dirU8, sizeof(dirU8));
    }
    char body[MAX_PATH * 8] = {};
    snprintf(body, sizeof(body), "pid=%lu\ndll=%s\ndir=%s\n", pid, dllU8, dirU8);
    return WriteUtf8File(path, body);
}

static bool ReadElevateJob(DWORD expectPid, wchar_t* dataDir, size_t dataCap,
                           wchar_t* dllPath, size_t dllCap) {
    wchar_t path[MAX_PATH * 2] = {};
    if (!ElevateJobPath(path, MAX_PATH * 2)) return false;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char body[MAX_PATH * 8] = {};
    DWORD rd = 0;
    ReadFile(h, body, sizeof(body) - 1, &rd, nullptr);
    CloseHandle(h);
    DWORD filePid = 0;
    char dllU8[MAX_PATH * 4] = {};
    char dirU8[MAX_PATH * 4] = {};
    for (char* line = body; line && *line; ) {
        char* nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (line[0] && line[strlen(line) - 1] == '\r') line[strlen(line) - 1] = 0;
        if (strncmp(line, "pid=", 4) == 0) filePid = strtoul(line + 4, nullptr, 10);
        else if (strncmp(line, "dll=", 4) == 0) strncpy(dllU8, line + 4, sizeof(dllU8) - 1);
        else if (strncmp(line, "dir=", 4) == 0) strncpy(dirU8, line + 4, sizeof(dirU8) - 1);
        line = nl ? nl + 1 : nullptr;
    }
    if (expectPid && filePid && expectPid != filePid) return false;
    if (dllU8[0])
        MultiByteToWideChar(CP_UTF8, 0, dllU8, -1, dllPath, (int)dllCap);
    if (dirU8[0]) {
        MultiByteToWideChar(CP_UTF8, 0, dirU8, -1, dataDir, (int)dataCap);
        AppendSep(dataDir);
    }
    return dllPath[0] || dataDir[0];
}

static bool RelaunchElevated(DWORD pid, const wchar_t* dataDir, const wchar_t* dllPath) {
    wchar_t exe[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;

    wchar_t params[64] = {};
    if (dllPath && dllPath[0]) {
        if (!WriteElevateJob(pid, dataDir, dllPath)) {
            PrintW(L"[!] 写提升作业文件失败");
            return false;
        }
        swprintf(params, 64, L"-pid %lu -job", pid);
    } else {
        swprintf(params, 64, L"-pid %lu", pid);
    }

    PrintW(L"[*] 游戏进程完整性高于本进程（通常是网易启动器被提权启动）。");
    PrintW(L"[*] 普通进程无法写入管理员进程；正在请求一次同等权限（系统确认框）。");
    PrintW(L"[*] 平时游戏不是管理员时不会弹这个框。");

    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.hwnd = GetConsoleWindow();
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = params;
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) {
        DWORD err = GetLastError();
        if (err == ERROR_CANCELLED)
            PrintW(L"[!] 已取消权限确认，无法注入当前这个已提权的游戏进程。");
        else
            PrintW(L"[!] 请求同等权限失败，错误码 %lu", err);
        return false;
    }
    if (!sei.hProcess) {
        PrintW(L"[!] 未拿到提升后的进程句柄。请看屏幕上的系统确认框，选择“是”。");
        return false;
    }
    PrintW(L"[*] 已弹出系统确认框，请选择“是” ...");
    WaitForSingleObject(sei.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    ExitProcess(code);
    return true;
}

struct TidCtx { DWORD pid; DWORD tid; HWND hwnd; };

static BOOL CALLBACK FindTidProc(HWND hwnd, LPARAM lp) {
    auto* ctx = (TidCtx*)lp;
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid || !IsWindowVisible(hwnd)) return TRUE;
    wchar_t cls[128] = {};
    GetClassNameW(hwnd, cls, 128);
    const bool prefer = wcsstr(cls, L"GLFW") || wcsstr(cls, L"LWJGL") ||
                        wcsstr(cls, L"SunAwt");
    if (prefer) {
        ctx->tid = tid;
        ctx->hwnd = hwnd;
        return FALSE;
    }
    if (!ctx->tid) {
        ctx->tid = tid;
        ctx->hwnd = hwnd;
    }
    return TRUE;
}

// 不需要 OpenProcess：让系统把 DLL 映射进目标 GUI 线程（同完整性时可用）。
static bool InjectViaWindowHook(DWORD pid, const wchar_t* dllPath) {
    TidCtx ctx = {pid, 0, nullptr};
    EnumWindows(FindTidProc, (LPARAM)&ctx);
    if (!ctx.tid) {
        PrintW(L"[!] 找不到游戏窗口线程，无法使用消息钩子注入");
        return false;
    }
    HMODULE local = LoadLibraryW(dllPath);
    if (!local) {
        PrintW(L"[!] 本地加载模块失败，错误码 %lu", GetLastError());
        return false;
    }
    auto hookProc = (HOOKPROC)GetProcAddress(local, "EspMsgHook");
    if (!hookProc) {
        PrintW(L"[!] 模块没有 EspMsgHook 导出");
        FreeLibrary(local);
        return false;
    }
    HHOOK hook = SetWindowsHookExW(WH_GETMESSAGE, hookProc, local, ctx.tid);
    if (!hook) {
        PrintW(L"[!] SetWindowsHookEx 失败，错误码 %lu", GetLastError());
        FreeLibrary(local);
        return false;
    }
    PrintW(L"[*] 已安装消息钩子（tid=%lu），等待游戏线程加载模块 ...", ctx.tid);
    if (ctx.hwnd) PostMessageW(ctx.hwnd, WM_NULL, 0, 0);
    PostThreadMessageW(ctx.tid, WM_NULL, 0, 0);
    Sleep(1000);
    UnhookWindowsHookEx(hook);
    FreeLibrary(local);
    return true;
}

static bool InjectRemoteStub(HANDLE proc, const wchar_t* dllPath) {
#ifdef _WIN64
    BOOL targetWow64 = FALSE;
    if (IsWow64Process(proc, &targetWow64) && targetWow64) {
        PrintW(L"[!] 目标 Minecraft 是 32 位进程，而 mc_esp.exe 是 64 位。");
        PrintW(L"    请使用 64 位 Java 启动 Minecraft。");
        return false;
    }
#else
    PrintW(L"[!] 当前 mc_esp.exe 是 32 位版本，无法注入 64 位游戏。");
    PrintW(L"    请用 64 位 g++ 重新编译（不要加 -m32）。");
    return false;
#endif

    const SIZE_T bytes = (wcslen(dllPath) + 1) * sizeof(wchar_t);
    void* remotePath = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remotePath) {
        PrintW(L"[!] VirtualAllocEx 失败，错误码 %lu", GetLastError());
        return false;
    }
    if (!WriteProcessMemory(proc, remotePath, dllPath, bytes, nullptr)) {
        PrintW(L"[!] WriteProcessMemory 失败，错误码 %lu", GetLastError());
        VirtualFreeEx(proc, remotePath, 0, MEM_RELEASE);
        return false;
    }

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC loadLibraryW = GetProcAddress(k32, "LoadLibraryW");
    if (!loadLibraryW) {
        PrintW(L"[!] 找不到 kernel32!LoadLibraryW");
        VirtualFreeEx(proc, remotePath, 0, MEM_RELEASE);
        return false;
    }

    unsigned char stub[32] = {
        0x48, 0x83, 0xEC, 0x28,
        0x48, 0xB9, 0,0,0,0,0,0,0,0,
        0x48, 0xB8, 0,0,0,0,0,0,0,0,
        0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x28,
        0xC3
    };
    const uint64_t pathImm = (uint64_t)remotePath;
    const uint64_t loadImm = (uint64_t)(uintptr_t)loadLibraryW;
    memcpy(stub + 6, &pathImm, 8);
    memcpy(stub + 16, &loadImm, 8);

    void* remoteStub = VirtualAllocEx(proc, nullptr, sizeof(stub),
                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteStub) {
        PrintW(L"[!] 分配远程桩失败，错误码 %lu", GetLastError());
        VirtualFreeEx(proc, remotePath, 0, MEM_RELEASE);
        return false;
    }
    if (!WriteProcessMemory(proc, remoteStub, stub, sizeof(stub), nullptr)) {
        PrintW(L"[!] 写入远程桩失败，错误码 %lu", GetLastError());
        VirtualFreeEx(proc, remoteStub, 0, MEM_RELEASE);
        VirtualFreeEx(proc, remotePath, 0, MEM_RELEASE);
        return false;
    }
    DWORD stubProt = 0;
    if (!VirtualProtectEx(proc, remoteStub, sizeof(stub), PAGE_EXECUTE_READ, &stubProt))
        VirtualProtectEx(proc, remoteStub, sizeof(stub), PAGE_EXECUTE_READWRITE, &stubProt);

    LPTHREAD_START_ROUTINE rtlStart = RtlUserThreadStartAddr();
    LPTHREAD_START_ROUTINE start = rtlStart ? rtlStart
                                            : (LPTHREAD_START_ROUTINE)remoteStub;
    LPVOID param = rtlStart ? remoteStub : nullptr;

    HANDLE thread = CreateRemoteThread(proc, nullptr, 0, start, param,
                                       CREATE_SUSPENDED, nullptr);
    if (!thread) {
        thread = CreateRemoteThread(proc, nullptr, 0, start, param, 0, nullptr);
        if (!thread) {
            PrintW(L"[!] CreateRemoteThread 失败，错误码 %lu", GetLastError());
            VirtualFreeEx(proc, remoteStub, 0, MEM_RELEASE);
            VirtualFreeEx(proc, remotePath, 0, MEM_RELEASE);
            return false;
        }
    } else {
        HideThreadFromDebugger(thread);
        ResumeThread(thread);
    }

    PrintW(L"[*] 远程线程已创建，等待模块加载 ...");
    DWORD wait = WaitForSingleObject(thread, 15000);
    DWORD exitCode = 0;
    if (wait == WAIT_OBJECT_0) GetExitCodeThread(thread, &exitCode);
    CloseHandle(thread);

    VirtualFreeEx(proc, remoteStub, 0, MEM_RELEASE);
    VirtualFreeEx(proc, remotePath, 0, MEM_RELEASE);

    if (wait != WAIT_OBJECT_0) {
        PrintW(L"[!] 等待远程线程超时，注入可能未完成。");
        return false;
    }
    if (exitCode == 0)
        PrintW(L"[!] 远程线程返回 0（64 位返回值截断或加载失败），继续检查日志确认 ...");
    return true;
}

static bool InjectDllW(DWORD pid, const wchar_t* dllPath, const wchar_t* dataDir) {
    HANDLE cfgMap = nullptr;
    void* cfgView = nullptr;
    if (!PublishDataDir(pid, dataDir, cfgMap, cfgView))
        return false;

    HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                  PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                              FALSE, pid);
    bool ok = false;
    if (proc) {
        LLog(L"[*] OpenProcess 成功，尝试远程加载 ...");
        ok = InjectRemoteStub(proc, dllPath);
        CloseHandle(proc);
    } else {
        LLog(L"[!] OpenProcess(%lu) 失败，错误码 %lu", pid, GetLastError());
    }

    if (!ok) {
        LLog(L"[*] 改用窗口消息钩子注入 ...");
        ok = InjectViaWindowHook(pid, dllPath);
    }

    CloseDataDir(cfgMap, cfgView);
    return ok;
}

// ------------------------------------------------------------
// 注入结果验证：DLL 会写数据目录下的 esp_log.txt / esp_log_new.txt
// ------------------------------------------------------------
static bool VerifyByLog(const wchar_t* dir, ULONGLONG old1, ULONGLONG old2) {
    wchar_t log1[MAX_PATH * 2], log2[MAX_PATH * 2];
    wcscpy(log1, dir); wcscat(log1, L"esp_log.txt");
    wcscpy(log2, dir); wcscat(log2, L"esp_log_new.txt");
    Sleep(1500);
    const ULONGLONG new1 = FileSizeW(log1);
    const ULONGLONG new2 = FileSizeW(log2);
    if (new1 > old1 || new2 > old2) {
        LLog(L"[+] 日志已更新，注入成功。游戏内按 INSERT 呼出菜单。");
        return true;
    }
    LLog(L"[!] 未观察到游戏进程日志增长（模块可能被安全软件拦截）。");
    LLog(L"[!] 若安装了火绒：防护中心 → 信任区，把 mc_esp.exe 加进去后再注入。");
    return false;
}

// ------------------------------------------------------------
// 主流程
// ------------------------------------------------------------
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleTitleW(L"");   // 空标题，避免窗口名扫描命中进程名

    {
        wchar_t tmp[MAX_PATH] = {};
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        if (n && n < MAX_PATH - 32) {
            wcscat(tmp, L"mc_esp_loader_log.txt");
            wcscpy(g_bootLogPath, tmp);
            wcscpy(g_loaderLogPath, tmp);
        }
        LLog(L"[*] 启动 argc=%d  elevated_il=0x%lx", argc, SelfIntegrityRid());
        for (int i = 0; i < argc && i < 16; ++i)
            LLog(L"    argv[%d]=%ls", i, argv[i]);
    }

    DWORD pid = 0;
    bool findOnly = false;
    bool customDir = false;
    bool useJob = false;
    wchar_t dataDir[MAX_PATH * 2] = {0};
    wchar_t extDll[MAX_PATH * 2] = {0};

    auto copyArgPath = [](const wchar_t* raw, wchar_t* out, size_t cap) -> bool {
        wchar_t cleaned[MAX_PATH * 2] = {};
        if (raw[0] == L'"') ++raw;
        wcsncpy(cleaned, raw, MAX_PATH * 2 - 2);
        size_t cn = wcslen(cleaned);
        if (cn && cleaned[cn - 1] == L'"') cleaned[cn - 1] = 0;
        for (wchar_t* p = cleaned; *p; ++p) {
            if (*p == L'/' || *p == L'|') *p = L'\\';
        }
        if (wcslen(cleaned) >= cap) return false;
        wcscpy(out, cleaned);
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"-find") == 0) {
            findOnly = true;
        } else if (_wcsicmp(argv[i], L"-pid") == 0 && i + 1 < argc) {
            pid = (DWORD)wcstoul(argv[++i], nullptr, 10);
        } else if (_wcsicmp(argv[i], L"-dir") == 0 && i + 1 < argc) {
            if (!copyArgPath(argv[++i], dataDir, MAX_PATH * 2)) {
                PrintW(L"[!] 数据目录路径过长");
                return 1;
            }
            AppendSep(dataDir);
            CreateDirectoryW(dataDir, nullptr);
            customDir = true;
        } else if (_wcsicmp(argv[i], L"-dll") == 0 && i + 1 < argc) {
            if (!copyArgPath(argv[++i], extDll, MAX_PATH * 2)) {
                PrintW(L"[!] 模块路径过长");
                return 1;
            }
            wchar_t full[MAX_PATH * 2] = {};
            DWORD n = GetFullPathNameW(extDll, MAX_PATH * 2, full, nullptr);
            if (n && n < MAX_PATH * 2) wcscpy(extDll, full);
        } else if (_wcsicmp(argv[i], L"-job") == 0) {
            useJob = true;
        } else {
            PrintW(L"用法:");
            PrintW(L"  mc_esp.exe                      自动查找 Minecraft 并注入内嵌模块");
            PrintW(L"  mc_esp.exe -find                仅查找 Minecraft 进程，不注入");
            PrintW(L"  mc_esp.exe -pid <PID>           注入指定 PID");
            PrintW(L"  mc_esp.exe -dir <数据目录>      自定义数据目录");
            PrintW(L"  mc_esp.exe -dll <模块路径>      注入指定 DLL（同一套注入）");
            return 1;
        }
    }

    if (useJob) {
        if (!ReadElevateJob(pid, dataDir, MAX_PATH * 2, extDll, MAX_PATH * 2)) {
            PrintW(L"[!] 读提升作业文件失败");
            return 1;
        }
        if (dataDir[0]) customDir = true;
        LLog(L"[*] 作业 dll=%ls", extDll);
        LLog(L"[*] 作业 dir=%ls", dataDir);
    }

    if (extDll[0] && GetFileAttributesW(extDll) == INVALID_FILE_ATTRIBUTES) {
        PrintW(L"[!] 找不到模块: %ls", extDll);
        return 1;
    }

    if (dataDir[0] == L'\0') {
        if (extDll[0]) {
            wcscpy(dataDir, extDll);
            wchar_t* slash = wcsrchr(dataDir, L'\\');
            if (slash) *(slash + 1) = L'\0';
            else wcscpy(dataDir, L".\\");
            CreateDirectoryW(dataDir, nullptr);
        } else if (!GetDataDirW(dataDir, MAX_PATH * 2)) {
            PrintW(L"[!] 获取默认数据目录失败");
            return 1;
        }
    }

    if (pid == 0) {
        PrintW(L"[*] 正在自动查找 Minecraft 进程 ...");
        pid = AutoFindMinecraftPid();
        if (pid == 0) return 1;
        PrintW(L"[*] 找到 Minecraft 进程，PID=%lu", pid);
    } else if (!IsJavaProcessW(pid)) {
        PrintW(L"[!] 警告：PID %lu 不是 java/javaw 进程，仍将尝试注入。", pid);
    }

    if (findOnly) {
        PrintW(L"[+] 查找完成，未执行注入。");
        return 0;
    }

    {
        const DWORD selfRid = SelfIntegrityRid();
        const DWORD tgtRid = IntegrityRidOfPid(pid);
        if (tgtRid && selfRid && tgtRid > selfRid) {
            if (!RelaunchElevated(pid,
                                 (customDir || extDll[0]) ? dataDir : nullptr,
                                 extDll[0] ? extDll : nullptr))
                return 1;
            return 0;
        }
    }

    CleanupStalePayloads();

    wcscpy(g_loaderLogPath, dataDir);
    wcscat(g_loaderLogPath, L"loader_log.txt");

    wchar_t log1[MAX_PATH * 2], log2[MAX_PATH * 2];
    wcscpy(log1, dataDir); wcscat(log1, L"esp_log.txt");
    wcscpy(log2, dataDir); wcscat(log2, L"esp_log_new.txt");
    const ULONGLONG old1 = FileSizeW(log1);
    const ULONGLONG old2 = FileSizeW(log2);

    wchar_t injectDll[MAX_PATH * 2] = {};
    bool packedPayload = false;
    if (extDll[0]) {
        wcscpy(injectDll, extDll);
        LLog(L"[*] 使用外部模块: %ls", injectDll);
    } else {
        if (!ExtractPayload(injectDll, MAX_PATH * 2)) {
            LLog(L"[!] 解包内嵌模块失败");
            return 1;
        }
        packedPayload = true;
        LLog(L"[*] 已解包内嵌模块");
    }

    LLog(L"[*] 数据目录: %ls", dataDir);
    LLog(L"[*] 目标 PID=%lu  本进程完整性=0x%lx  目标完整性=0x%lx",
         pid, SelfIntegrityRid(), IntegrityRidOfPid(pid));

    bool ok = InjectDllW(pid, injectDll, dataDir);

    if (packedPayload) {
        if (DeleteFileW(injectDll)) {
            LLog(L"[*] 临时 DLL 已清理");
        } else {
            MoveFileExW(injectDll, nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            LLog(L"[!] 临时 DLL 暂被占用，已安排稍后清理");
        }
    }

    if (!ok) {
        LLog(L"[!] 注入调用失败");
        return 1;
    }
    LLog(L"[+] 注入调用完成，正在验证游戏内日志 ...");
    return VerifyByLog(dataDir, old1, old2) ? 0 : 1;
}
