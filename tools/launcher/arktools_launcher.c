// ArkTools 启动器：单文件 exe，内置手动映射器
// 用法：
//   ArkTools.exe                 -> 自动找游戏（运行中的 / 常见路径）
//   ArkTools.exe "D:\...\Arknights.exe"   或把 exe 拖到本程序上
// 做的事：启动游戏 -> 注入同目录下的 il2cpp_mod.dll -> 输出手机访问地址
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>

#pragma comment(lib, "iphlpapi.lib")

#define FOOT_MAGIC "ARKMAP01"
#define FOOT_SIZE  24

static void Pause(void)
{
    printf("\n按回车键退出...");
    fflush(stdout);
    getchar();
}

// 从自身文件尾部取出内置映射器
static BOOL ExtractMapper(const char *outPath)
{
    char self[MAX_PATH] = { 0 };
    GetModuleFileNameA(NULL, self, MAX_PATH);
    FILE *f = fopen(self, "rb");
    if (!f) { printf("[x] 无法读取自身\n"); return FALSE; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return FALSE; }
    long total = ftell(f);
    if (total < FOOT_SIZE) { fclose(f); printf("[x] 文件损坏\n"); return FALSE; }
    fseek(f, total - FOOT_SIZE, SEEK_SET);
    char magic[9] = { 0 };
    unsigned long long off = 0, size = 0;
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, FOOT_MAGIC, 8) != 0 ||
        fread(&off, 8, 1, f) != 1 || fread(&size, 8, 1, f) != 1)
    {
        fclose(f);
        printf("[x] 未找到内置映射器\n");
        return FALSE;
    }
    if (off + size > (unsigned long long)total) { fclose(f); return FALSE; }
    fseek(f, (long)off, SEEK_SET);
    FILE *o = fopen(outPath, "wb");
    if (!o) { fclose(f); printf("[x] 无法写出映射器\n"); return FALSE; }
    char buf[65536];
    unsigned long long left = size;
    while (left > 0)
    {
        size_t want = left > sizeof(buf) ? sizeof(buf) : (size_t)left;
        size_t got = fread(buf, 1, want, f);
        if (got == 0) break;
        fwrite(buf, 1, got, o);
        left -= got;
    }
    fclose(o);
    fclose(f);
    return left == 0;
}

// 运行映射器（把游戏拉起来并注入）
static BOOL RunMapper(const char *mapper, const char *dll, const char *game, DWORD pid, int channel)
{
    const char *chFlag = (channel == 0) ? "" : (channel == 2 ? " --hijack" : " --apc");
    char cmd[2048];
    if (pid)
        snprintf(cmd, sizeof(cmd),
            "\"%s\" --dll \"%s\" --pid %lu --exec dllmain --apc --replace", mapper, dll, (unsigned long)pid);
    else
        snprintf(cmd, sizeof(cmd),
            "\"%s\" --dll \"%s\" --launch \"%s\" --timeout 240 --delay 900 --exec dllmain --apc --replace",
            mapper, dll, game, chFlag);
    printf("[*] 注入中：%s\n", cmd);
    STARTUPINFOA si = { 0 };
    PROCESS_INFORMATION pi = { 0 };
    si.cb = sizeof(si);
    char *mutable = _strdup(cmd);
    BOOL ok = CreateProcessA(NULL, mutable, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    free(mutable);
    if (!ok) { printf("[x] 启动映射器失败 (%lu)\n", GetLastError()); return FALSE; }
    WaitForSingleObject(pi.hProcess, 300000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    printf("[%c] 映射器退出码 %lu\n", code == 0 ? '+' : 'x', code);
    return code == 0;
}

// 读游戏目录下 web.port
static int ReadPort(const char *gameDir)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%sweb.port", gameDir);
    FILE *f = fopen(path, "rt");
    if (!f) return 8791;
    int p = 0;
    if (fscanf(f, "%d", &p) != 1 || p < 1024 || p > 65535) p = 8791;
    fclose(f);
    return p;
}

// 取局域网 IPv4
static BOOL GetLanIp(char *out, int cap)
{
    ULONG size = 16 * 1024;
    IP_ADAPTER_ADDRESSES *addrs = NULL;
    BOOL found = FALSE;
    for (int tries = 0; tries < 3 && !found; ++tries)
    {
        addrs = (IP_ADAPTER_ADDRESSES *)malloc(size);
        if (!addrs) return FALSE;
        ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                         NULL, addrs, &size);
        if (ret == ERROR_BUFFER_OVERFLOW) { free(addrs); addrs = NULL; continue; }
        if (ret != NO_ERROR) { free(addrs); return FALSE; }
        for (IP_ADAPTER_ADDRESSES *a = addrs; a && !found; a = a->Next)
        {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next)
            {
                if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
                struct sockaddr_in *sin = (struct sockaddr_in *)u->Address.lpSockaddr;
                unsigned char *b = (unsigned char *)&sin->sin_addr.S_un.S_addr;
                if (b[0] == 127 || (b[0] == 169 && b[1] == 254)) continue;
                snprintf(out, cap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
                found = TRUE;
                break;
            }
        }
        free(addrs);
        addrs = NULL;
    }
    return found;
}

// 运行中的游戏进程路径
static BOOL FindRunningGame(char *out, int cap, DWORD *pidOut)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return FALSE;
    PROCESSENTRY32 pe = { 0 };
    pe.dwSize = sizeof(pe);
    BOOL ok = FALSE;
    if (Process32First(snap, &pe))
    {
        do
        {
            if (_stricmp(pe.szExeFile, "Arknights.exe") != 0) continue;
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!h) continue;
            DWORD n = cap;
            if (QueryFullProcessImageNameA(h, 0, out, &n)) { ok = TRUE; if (pidOut) *pidOut = pe.th32ProcessID; }
            CloseHandle(h);
            if (ok) break;
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return ok;
}

static void DirOf(const char *path, char *out, int cap)
{
    snprintf(out, cap, "%s", path);
    for (int i = (int)strlen(out) - 1; i >= 0; --i)
    {
        if (out[i] == '\\' || out[i] == '/') { out[i + 1] = 0; return; }
    }
    out[0] = 0;
}

// ---------------------------------------------------------------- 配置文件
// 配置放在 DLL 同目录：arktools.ini（game= 游戏路径，其余为功能设置）
static char g_cfg[MAX_PATH] = { 0 };
static char g_gameDir[MAX_PATH] = { 0 };

static void CfgFiles(const char *dllDir, const char *game)
{
    snprintf(g_cfg, sizeof(g_cfg), "%sarktools.ini", dllDir);
    DirOf(game, g_gameDir, MAX_PATH);
}

// 把 ini 里的设置同步到游戏目录（模组读这个）
static void PushSettings(void)
{
    FILE *in = fopen(g_cfg, "rt");
    char outPath[MAX_PATH];
    snprintf(outPath, sizeof(outPath), "%sarktools_settings.ini", g_gameDir);
    FILE *out = fopen(outPath, "wt");
    if (!out) { if (in) fclose(in); return; }
    if (in)
    {
        char line[256];
        while (fgets(line, sizeof(line), in))
        {
            if (!strncmp(line, "game=", 5)) continue;
            if (!strncmp(line, "port=", 5)) continue;
            fputs(line, out);
        }
        fclose(in);
    }
    fclose(out);
}

// 把游戏目录里的设置（运行中被改过的）收回到 DLL 同目录
static void PullSettings(const char *game)
{
    char src[MAX_PATH];
    snprintf(src, sizeof(src), "%sarktools_settings.ini", g_gameDir);
    FILE *in = fopen(src, "rt");
    if (!in) return;
    FILE *out = fopen(g_cfg, "wt");
    if (!out) { fclose(in); return; }
    fprintf(out, "game=%s\n", game);
    char line[256];
    while (fgets(line, sizeof(line), in)) fputs(line, out);
    fclose(in);
    fclose(out);
}

// 读取 ini 里的 channel=（default / apc / hijack）
static int ReadChannel(void)
{
    FILE *f = fopen(g_cfg, "rt");
    if (!f) return 1;
    char line[128];
    int ch = 1;
    while (fgets(line, sizeof(line), f))
    {
        if (strncmp(line, "channel=", 8) != 0) continue;
        char *v = line + 8;
        if (!strncmp(v, "default", 7)) ch = 0;
        else if (!strncmp(v, "hijack", 6)) ch = 2;
        else ch = 1;
        break;
    }
    fclose(f);
    return ch;
}

// 读取 ini 里的 game=
static BOOL ReadGameFromCfg(char *out, int cap)
{
    FILE *f = fopen(g_cfg, "rt");
    if (!f) return FALSE;
    char line[1024];
    BOOL ok = FALSE;
    while (fgets(line, sizeof(line), f))
    {
        if (strncmp(line, "game=", 5) != 0) continue;
        char *v = line + 5;
        size_t n = strlen(v);
        while (n && (v[n - 1] == '\n' || v[n - 1] == '\r')) v[--n] = 0;
        if (n) { snprintf(out, cap, "%s", v); ok = TRUE; }
        break;
    }
    fclose(f);
    return ok;
}
// 选择游戏 exe（首次运行 / 路径失效时）
static BOOL PickGame(char *out, int cap)
{
    wchar_t file[MAX_PATH] = { 0 };
    OPENFILENAMEW ofn = { 0 };
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = L"游戏程序 (Arknights.exe)\0Arknights.exe\0可执行文件 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"选择 Arknights.exe";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return FALSE;
    WideCharToMultiByte(CP_ACP, 0, file, -1, out, cap, NULL, NULL);
    return out[0] != 0;
}

// 把游戏路径写进 ini（保留其余设置）
static void WriteGameToCfg(const char *game)
{
    char old[4096] = { 0 };
    FILE *in = fopen(g_cfg, "rt");
    if (in) { size_t n = fread(old, 1, sizeof(old) - 1, in); old[n] = 0; fclose(in); }
    FILE *out = fopen(g_cfg, "wt");
    if (!out) return;
    fprintf(out, "game=%s\n", game);
    char *p = old;
    while (p && *p)
    {
        char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len && strncmp(p, "game=", 5) != 0)
        {
            fwrite(p, 1, len, out);
            fputc('\n', out);
        }
        p = nl ? nl + 1 : NULL;
    }
    fclose(out);
}
// 自己启动游戏，并等 GameAssembly.dll 加载完（此时注入最稳）
static DWORD StartGame(const char *game)
{
    char dir[MAX_PATH];
    DirOf(game, dir, MAX_PATH);
    STARTUPINFOA si = { 0 };
    PROCESS_INFORMATION pi = { 0 };
    si.cb = sizeof(si);
    char cmd[MAX_PATH + 8];
    snprintf(cmd, sizeof(cmd), "\"%s\"", game);
    if (!CreateProcessA(game, cmd, NULL, NULL, FALSE, 0, NULL, dir[0] ? dir : NULL, &si, &pi))
    {
        printf("[x] 启动游戏失败 (%lu)\n", GetLastError());
        return 0;
    }
    printf("[+] 已启动游戏 pid %lu，等待初始化", (unsigned long)pi.dwProcessId);
    CloseHandle(pi.hThread);

    BOOL ok = FALSE;
    for (int i = 0; i < 240; ++i)      // 最多等 120 秒
    {
        DWORD code = 0;
        if (!GetExitCodeProcess(pi.hProcess, &code) || code != STILL_ACTIVE)
        {
            printf("\n[x] 游戏进程提前退出（code=%lu）\n", code);
            CloseHandle(pi.hProcess);
            return 0;
        }
        if (i % 4 == 0) { printf("."); fflush(stdout); }
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pi.dwProcessId);
        if (snap != INVALID_HANDLE_VALUE)
        {
            MODULEENTRY32 me = { 0 };
            me.dwSize = sizeof(me);
            if (Module32First(snap, &me))
            {
                do
                {
                    if (_stricmp(me.szModule, "GameAssembly.dll") == 0) { ok = TRUE; break; }
                } while (Module32Next(snap, &me));
            }
            CloseHandle(snap);
        }
        if (ok) break;
        Sleep(500);
    }
    printf("\n");
    CloseHandle(pi.hProcess);
    if (!ok) { printf("[x] 等不到 GameAssembly.dll，注入中止\n"); return 0; }
    printf("[+] 游戏已就绪，开始注入\n");
    return pi.dwProcessId;
}
// 启动器行为：已有实例先关掉，保证这次注入的是新进程
static void CloseExistingGame(void)
{
    for (;;)
    {
        char path[MAX_PATH] = { 0 };
        DWORD pid = 0;
        if (!FindRunningGame(path, MAX_PATH, &pid)) return;
        printf("[*] 关闭已在运行的游戏 pid %lu\n", (unsigned long)pid);
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!h) { printf("[!] 无权关闭，请手动退出游戏\n"); return; }
        TerminateProcess(h, 0);
        WaitForSingleObject(h, 8000);
        CloseHandle(h);
        Sleep(600);
    }
}
int main(int argc, char **argv)
{
    // 控制台切到 UTF-8，否则中文全是乱码
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
    {
        wchar_t title[64] = { 0 };
        MultiByteToWideChar(CP_UTF8, 0, "ArkTools 启动器", -1, title, 64);
        SetConsoleTitleW(title);
    }
    printf("==============================================\n");
    printf("  ArkTools  明日方舟 战斗增强\n");
    printf("==============================================\n\n");

    // 1) 自身目录 / DLL
    char self[MAX_PATH] = { 0 };
    GetModuleFileNameA(NULL, self, MAX_PATH);
    char dir[MAX_PATH] = { 0 };
    DirOf(self, dir, MAX_PATH);
    // 告诉 DLL「启动器在哪」：DLL 是手动映射的，取不到自己的路径，
    // 而所有设置要落在与 DLL 同目录的 arktools.ini 里 —— 靠这个提示文件中转。
    {
        char tmp[MAX_PATH] = { 0 };
        DWORD tn = GetTempPathA(MAX_PATH, tmp);
        if (tn > 0 && tn < MAX_PATH)
        {
            char hint[MAX_PATH] = { 0 };
            snprintf(hint, sizeof(hint), "%sarktools_dir.txt", tmp);
            char clean[MAX_PATH] = { 0 };
            snprintf(clean, sizeof(clean), "%s", dir);
            size_t L = strlen(clean);
            while (L > 0 && (clean[L-1] == '\\' || clean[L-1] == '/')) clean[--L] = 0;
            FILE *hf = fopen(hint, "wb");
            if (hf) { fputs(clean, hf); fclose(hf); }
        }
    }
    char dll[MAX_PATH] = { 0 };
    // 两个名字都认：arktools.dll（现在发布用）/ il2cpp_mod.dll（早期名字）
    snprintf(dll, sizeof(dll), "%sarktools.dll", dir);
    if (GetFileAttributesA(dll) == INVALID_FILE_ATTRIBUTES)
    {
        snprintf(dll, sizeof(dll), "%sil2cpp_mod.dll", dir);
        if (GetFileAttributesA(dll) == INVALID_FILE_ATTRIBUTES)
        {
            printf("[x] 同目录下找不到 arktools.dll（或旧名 il2cpp_mod.dll）\n    期望位置：%s\n", dir);
            Sleep(2500);
            return 1;
        }
    }
    printf("[+] DLL: %s\n", dll);
    // 配置文件先就位（DLL 同目录）
    { char d0[MAX_PATH]; DirOf(dll, d0, MAX_PATH); snprintf(g_cfg, sizeof(g_cfg), "%sarktools.ini", d0); }

    // 2) 游戏路径
    char game[MAX_PATH] = { 0 };
    if (argc > 1 && GetFileAttributesA(argv[1]) != INVALID_FILE_ATTRIBUTES)
        snprintf(game, sizeof(game), "%s", argv[1]);
    DWORD gamePid = 0;
    // 优先级：命令行参数 > ini 里保存的路径 > 文件选择对话框
    if (!game[0] && ReadGameFromCfg(game, MAX_PATH) && GetFileAttributesA(game) != INVALID_FILE_ATTRIBUTES)
        printf("[+] 记住的游戏路径：%s\n", game);
    if (!game[0] || GetFileAttributesA(game) == INVALID_FILE_ATTRIBUTES)
    {
        game[0] = 0;
        printf("[?] 请选择游戏程序（Arknights.exe）\n");
        if (!PickGame(game, MAX_PATH))
        {
            printf("[x] 未选择游戏程序\n");
            Pause();
            return 1;
        }
        WriteGameToCfg(game);
        printf("[+] 已记住路径：%s\n", game);
    }
    if (!game[0])
    {
        const char *guess[] = {
            "E:\\ark-test\\Arknights\\Arknights.exe",
            "D:\\Arknights\\Arknights.exe",
            "C:\\Program Files\\Arknights\\Arknights.exe",
        };
        for (int i = 0; i < 3; ++i)
            if (GetFileAttributesA(guess[i]) != INVALID_FILE_ATTRIBUTES) { snprintf(game, sizeof(game), "%s", guess[i]); break; }
    }
    if (!game[0])
    {
        printf("[?] 请输入游戏路径（可把 Arknights.exe 拖进来）：\n> ");
        char line[1024] = { 0 };
        if (!fgets(line, sizeof(line), stdin)) return 1;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (line[0] == '"' && n > 1) { line[n - 1] = 0; memmove(line, line + 1, n); }
        snprintf(game, sizeof(game), "%s", line);
    }
    if (GetFileAttributesA(game) == INVALID_FILE_ATTRIBUTES)
    {
        printf("[x] 游戏路径无效：%s\n", game);
        Sleep(2500);
        return 1;
    }
    printf("[+] 游戏: %s\n", game);

    // 3) 释放内置映射器
    char tmp[MAX_PATH] = { 0 };
    GetTempPathA(MAX_PATH, tmp);
    char mapper[MAX_PATH] = { 0 };
    snprintf(mapper, sizeof(mapper), "%sarktools_map64.exe", tmp);
    if (!ExtractMapper(mapper))
    {
        Sleep(2500);
        return 1;
    }
    printf("[+] 映射器已就绪\n");

    // 4) 注入前：把 ini 的设置推进游戏目录
    CfgFiles(dir, game);
    PushSettings();

    // 5) 注入
    // 启动器行为：先关掉已有实例，再启动一个全新的游戏进程
    CloseExistingGame();
    gamePid = StartGame(game);
    if (!gamePid) { Pause(); return 1; }

    int channel = ReadChannel();
    printf("[+] 注入通道: %s", channel == 0 ? "默认" : (channel == 2 ? "劫持" : "APC"));
    printf("\n");
    if (!RunMapper(mapper, dll, game, gamePid, channel))
    {
        printf("\n[!] 注入失败。常见原因：\n");
        printf("    - 游戏还没到主界面（登录/更新阶段会拦注入）\n");
        printf("    - 杀软拦截了映射器\n");
        printf("    - 用管理员权限重新运行本程序\n");
        Sleep(2500);
        return 1;
    }

    // 6) 等网页控制台起来，出链接
    char gdir[MAX_PATH] = { 0 };
    DirOf(game, gdir, MAX_PATH);
    int port = 8791;
    for (int i = 0; i < 30; ++i)
    {
        Sleep(500);
        port = ReadPort(gdir);
        char probe[64];
        snprintf(probe, sizeof(probe), "http://127.0.0.1:%d/", port);
        // 简单探测端口是否已监听
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "cmd /c \"curl -s -m 1 -o NUL %s\"", probe);
        if (system(cmd) == 0) break;
    }

    char lan[64] = { 0 };
    BOOL hasLan = GetLanIp(lan, sizeof(lan));

    printf("\n==============================================\n");
    printf("  注入完成，网页面板已启动\n");
    printf("==============================================\n");
    if (hasLan)
        printf("  手机访问（同一 WiFi）：http://%s:%d/\n", lan, port);
    printf("\n  提示：Windows 防火墙第一次会弹窗，选「允许」\n");
    printf("        端口写死在游戏目录的 web.port 里，下次不变\n\n");

    // 不弹浏览器：只把手机链接留在控制台

    // 链接写进 DLL 同目录的 url.txt（ASCII 名，避免乱码），窗口随后自动关闭
    {
        char urlFile[MAX_PATH], d0[MAX_PATH];
        DirOf(dll, d0, MAX_PATH);
        snprintf(urlFile, sizeof(urlFile), "%surl.txt", d0);
        FILE *u = fopen(urlFile, "wt");
        if (u)
        {
            if (hasLan) fprintf(u, "http://%s:%d/\n", lan, port);
            fprintf(u, "本机: http://127.0.0.1:%d/\n", port);
            fprintf(u, "（手机与电脑需在同一 WiFi）\n");
            fclose(u);
            printf("\n[+] 链接已保存：%s\n", urlFile);
        }
    }

    PullSettings(game);
    printf("[+] 配置已保存，窗口 3 秒后自动关闭\n");
    Sleep(3000);
    return 0;
}
