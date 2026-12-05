// guard.cpp — 崩溃取证（VEH + 未处理异常过滤器）与模块熔断
#include "core/guard.h"
#include "core/log.h"
#include "mod_config.h"

#include <windows.h>
#include <cstdio>
#include <cstring>

static volatile PVOID g_action;          // 指向 g_actionBuf 或某个静态字符串
static char           g_actionBuf[128];
static char           g_actionRing[4][48];   // 崩溃前最后 4 次动作（环形）
static volatile LONG  g_actionRingN = 0;
static volatile LONG  g_crashLogged;

// 熔断计数：按模块 id 指针地址落桶（模块表是静态的，地址稳定）
struct TripBucket { volatile PVOID id; volatile LONG count; };
static TripBucket g_trip[32];

void ArkGuardSetAction(const char *what)
{
    if (!what) return;
    {
        const LONG k = InterlockedIncrement(&g_actionRingN) - 1;
        snprintf(g_actionRing[k & 3], sizeof(g_actionRing[0]), "%s", what);
    }
    // 短字符串直接拷进缓冲，长字符串就当它本身是稳定的静态字面量。
    size_t n = strlen(what);
    if (n < sizeof(g_actionBuf))
    {
        memcpy(g_actionBuf, what, n + 1);
        g_action = (PVOID)g_actionBuf;
    }
    else
    {
        g_action = (PVOID)what;
    }
}

const char *ArkGuardLastAction()
{
    PVOID a = (PVOID)InterlockedCompareExchangePointer(&g_action, nullptr, nullptr);
    return a ? (const char *)a : "(未标记)";
}

int ArkGuardNoteFailure(const char *moduleId, const char *why)
{
    if (!moduleId) return 0;
    TripBucket *slot = nullptr;
    for (int i = 0; i < 32; ++i)
    {
        PVOID cur = (PVOID)InterlockedCompareExchangePointer(&g_trip[i].id, nullptr, nullptr);
        if (cur == (PVOID)moduleId) { slot = &g_trip[i]; break; }
        if (!cur)
        {
            if (InterlockedCompareExchangePointer(&g_trip[i].id, (PVOID)moduleId, nullptr) == nullptr)
            {
                InterlockedExchange(&g_trip[i].count, 0);
                slot = &g_trip[i];
            }
            else if ((PVOID)InterlockedCompareExchangePointer(&g_trip[i].id, nullptr, nullptr) == (PVOID)moduleId)
            {
                slot = &g_trip[i];
            }
            if (slot) break;
        }
    }
    if (!slot) return 0;

    LONG n = InterlockedIncrement(&slot->count);
    if (n >= 5)
    {
        Log("[guard] 模块 %s 连续失败 %ld 次（%s），已熔断", moduleId, (long)n, why ? why : "?");
        return 1;
    }
    Log("[guard] 模块 %s 失败 %ld/5：%s", moduleId, (long)n, why ? why : "?");
    return 0;
}

void ArkGuardResetFailure(const char *moduleId)
{
    if (!moduleId) return;
    for (int i = 0; i < 32; ++i)
    {
        if ((PVOID)InterlockedCompareExchangePointer(&g_trip[i].id, nullptr, nullptr) == (PVOID)moduleId)
        {
            InterlockedExchange(&g_trip[i].count, 0);
            return;
        }
    }
}

// ================================================================ 崩溃现场写盘

// 把地址换算成「模块名+模块内 RVA」。返回 false 表示不在任何已知模块里。
static bool ModuleRvaOf(uintptr_t v, const char **mod, unsigned long long *rva)
{
    struct { const wchar_t *name; unsigned long long span; } kMods[] = {
        { L"GameAssembly.dll",  0x10000000ULL },
        { L"ArknightsBase.dll", 0x4000000ULL },
        { L"UnityPlayer.dll",   0x6000000ULL },
    };
    for (size_t i = 0; i < sizeof(kMods) / sizeof(kMods[0]); ++i)
    {
        HMODULE h = GetModuleHandleW(kMods[i].name);
        if (!h) continue;
        const uintptr_t b = (uintptr_t)h;
        if (v > b && v - b < kMods[i].span)
        {
            static char leaf[3][32];
            WideCharToMultiByte(CP_UTF8, 0, kMods[i].name, -1, leaf[i], sizeof(leaf[i]), nullptr, nullptr);
            *mod = leaf[i];
            *rva = (unsigned long long)(v - b);
            return true;
        }
        }
    return false;
}

// 崩溃现场寄存器 + 栈回溯。
// ★ 2026-12-02：只有「异常地址」根本没法定位 —— 崩在 GameAssembly 的一个 native 小桩上，
//   真正的问题是**谁把垃圾指针当 this 传进来了**。所以把逃逸在栈上的返回地址全捞出来，
//   再换算成模块内 RVA，就能顺着 dump.cs 反查调用链。
static void DumpContext(FILE *f, CONTEXT *ctx)
{
    if (!f || !ctx) return;

    fprintf(f, "  Rip=%p  Rsp=%p  Rbp=%p\n", (void *)ctx->Rip, (void *)ctx->Rsp, (void *)ctx->Rbp);
    fprintf(f, "  Rax=%p  Rbx=%p  Rcx=%p  Rdx=%p\n",
            (void *)ctx->Rax, (void *)ctx->Rbx, (void *)ctx->Rcx, (void *)ctx->Rdx);
    fprintf(f, "  Rsi=%p  Rdi=%p  R8=%p  R9=%p  R10=%p  R11=%p\n",
            (void *)ctx->Rsi, (void *)ctx->Rdi, (void *)ctx->R8, (void *)ctx->R9,
            (void *)ctx->R10, (void *)ctx->R11);
    fprintf(f, "  线程栈基 : %p\n", (void *)ctx->Rsp);

    // 栈回溯：只保留"落在已知模块代码段里的 qword"，其余（数据、cookie、局部变量）丢掉。
    // 不能盲目按 8 字节扫一整页就走：必须先 VirtualQuery 确认这段内存是可读的已提交页。
    const uintptr_t sp = (uintptr_t)ctx->Rsp;
    if (!sp) return;

    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((LPCVOID)sp, &mbi, sizeof(mbi))) return;
    uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    if (mbi.Protect & PAGE_GUARD) end = ((uintptr_t)mbi.BaseAddress);
    if (mbi.State != MEM_COMMIT) return;

    uintptr_t lim = sp + 0x4000;
    if (lim > end) lim = end;
    if (lim <= sp) { fprintf(f, "  （栈不可读，跳过回溯）\n"); return; }

    fprintf(f, "  栈回溯（模块内 RVA，越靠前越接近崩点）:\n");
    int shown = 0;
    for (uintptr_t a = sp; a + sizeof(uintptr_t) <= lim && shown < 32; a += sizeof(uintptr_t))
    {
        const uintptr_t v = *(const uintptr_t *)a;
        if (v < 0x10000) continue;
        const char *mod = nullptr;
        unsigned long long rva = 0;
        if (ModuleRvaOf(v, &mod, &rva))
        {
            fprintf(f, "    [%02d] rsp+0x%04llX  %s+0x%llX\n", shown,
                    (unsigned long long)(a - sp), mod, rva);
            ++shown;
        }
    }
    if (!shown) fprintf(f, "    （栈上没找到模块返回地址）\n");
}

// 独立文件：主日志可能因为路径/锁/被别的线程占着而写不进去，崩溃时不能赌。
static void WriteCrashDump(const char *kind, DWORD code, void *addr, void *info0, void *info1,
                           CONTEXT *ctx /* 可为空 */)
{
    // ★ 启动噪声（0xE06D7363 + boot）不能占名额：以前它把唯一的一次记录吃掉了，
    //   真正的崩溃反而写不进来。
    const char *act = ArkGuardLastAction();
    if (code == 0xE06D7363 && act && strcmp(act, "boot") == 0)
        return;
    // ★ 2026-12-03：0xE06D7363（托管异常抛到 native 边界）在我们的 Invoke 任务里
    //   每次都出现，属于正常业务噪声。以前它和真崩溃共用 4 个名额，
    //   结果真崩溃（BEX64/AV）根本写不进来 —— 这次连崩两次都没留下现场。
    //   现在两类各算各的：真崩溃给 8 条，托管异常只留 2 条。
    static volatile LONG s_managedLogged = 0;
    const bool managed = (code == 0xE06D7363);
    const bool isUef = (kind && strcmp(kind, "UEF") == 0);
    if (managed && !isUef)
    {
        if (InterlockedIncrement(&s_managedLogged) > 2) return;
    }
    else
    {
        if (InterlockedIncrement(&g_crashLogged) > 8) return;   // 真崩溃（含 UEF 未处理托管异常）：留 8 条
    }

    wchar_t path[MAX_PATH];
    if (!ArkPathW(path, MAX_PATH, MOD_CRASH_LOG))
        return;

    FILE *f = _wfopen(path, L"a");
    if (!f) return;

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "\n===== %s %04u-%02u-%02u %02u:%02u:%02u.%03u =====\n", kind,
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    fprintf(f, "  异常码    : 0x%08lX\n", (unsigned long)code);
    fprintf(f, "  异常地址  : %p\n", addr);
    fprintf(f, "  info0     : %p   info1: %p\n", info0, info1);
    fprintf(f, "  最近动作  : %s\n", ArkGuardLastAction());

    // ★ 把异常地址换算成"我们自己模块内的 RVA"：
    //   手动映射的镜像不在模块表里，光看 0x7ff8... 无法判断是不是我们的代码。
    {
        extern char __ImageBase;
        const unsigned long long base = (unsigned long long)(uintptr_t)&__ImageBase;
        const unsigned long long a = (unsigned long long)(uintptr_t)addr;
        if (a >= base && a - base < 0x2000000ULL)
            fprintf(f, "  本模块    : base=%p  RVA=0x%llX  （就是我们自己的代码）\n",
                    (void *)(uintptr_t)base, a - base);
        else
            fprintf(f, "  本模块    : base=%p  （异常不在本模块内）\n", (void *)(uintptr_t)base);
        const LONG rn = g_actionRingN;
        // 用 VirtualQuery 拿到这块内存的归属，再反查模块名：比人肉比对地址靠谱
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(addr, &mbi, sizeof(mbi)))
        {
            wchar_t modName[MAX_PATH] = L"?";
            if (mbi.Type == MEM_IMAGE && mbi.AllocationBase)
                GetModuleFileNameW((HMODULE)mbi.AllocationBase, modName, MAX_PATH);
            const wchar_t *leaf = wcsrchr(modName, L'\\');
            fprintf(f, "  所属模块  : %ls  base=%p  RVA=0x%llX  (type=%lu)\n",
                    leaf ? leaf + 1 : modName, mbi.AllocationBase,
                    (unsigned long long)((uintptr_t)addr - (uintptr_t)mbi.AllocationBase),
                    (unsigned long)mbi.Type);
        }
        fprintf(f, "  动作历史  : %s <- %s <- %s <- %s\n",
                g_actionRing[(rn - 1) & 3], g_actionRing[(rn - 2) & 3],
                g_actionRing[(rn - 3) & 3], g_actionRing[(rn - 4) & 3]);
    }
    fprintf(f, "  线程      : tid=%lu  pid=%lu\n", (unsigned long)GetCurrentThreadId(),
            (unsigned long)GetCurrentProcessId());

    DumpContext(f, ctx);

    // ★ 把异常码翻译成人话，省掉每次翻 MSDN
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION:
        fprintf(f, "  含义      : 访问违例（%s 地址 %p）\n",
                (info0 == (void *)0) ? "读取" : (info0 == (void *)1) ? "写入" : "执行",
                info1);
        break;
    case 0xE06D7363:
        fprintf(f, "  含义      : C++/托管异常抛到 native 边界（info1 首 qword = Il2CppException*）\n");
        break;
    case EXCEPTION_STACK_OVERFLOW:
        fprintf(f, "  含义      : 栈溢出（无限递归？）\n");
        break;
    case 0xC0000409 /* EXCEPTION_STACK_BUFFER_OVERRUN */:
        fprintf(f, "  含义      : __fastfail / CRT 检测到栈或堆被写坏（多半是越界写）\n");
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        fprintf(f, "  含义      : 整数除零\n");
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        fprintf(f, "  含义      : 非法指令（多半是跳到垃圾地址）\n");
        break;
    default:
        break;
    }
    fputc('\n', f);
    fflush(f);
    fclose(f);
}

// ================================================================ 已知噪声
// ★ 游戏自己在 ArknightsBase.dll 某处每帧触发一次"写 NULL"的访问违例，它自己的 VEH 会接住
//   （游戏从没因此崩过）。我们的 VEH 装得比它早 ⇒ 每次都抢先写一份**假的** crash log，
//   还会把 g_crashLogged 那唯一的"只记第一次"名额占掉 —— 真崩溃反而写不进去。
//   白名单在这里挡掉：只认「写 NULL」这一个组合，同地址的其它类型故障照常记录。
static const unsigned long long kNoiseRva[] = {
    0x1D6512EULL,   // ArknightsBase.dll 每帧噪声（2026-10-25 定案）
};

static bool IsKnownNoise(EXCEPTION_RECORD *r)
{
    if (!r || r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return false;
    if (r->NumberParameters < 2) return false;
    // ★ Windows 的 ExceptionInformation[0] 是**访问类型**：0=读, 1=写, 8=执行。
    //   这里必须写 1。上一版误以为 0=写，条件永远不成立 ⇒ 白名单等于没装，
    //   噪声照样写进 crash log 并吃掉那唯一的名额（2026-11-01 实测踩中）。
    if (r->ExceptionInformation[0] != 1) return false;   // 只认"写"
    if (r->ExceptionInformation[1] != 0) return false;   // 写地址必须正好是 NULL

    HMODULE base = GetModuleHandleW(L"ArknightsBase.dll");
    if (!base) return false;

    const unsigned long long b = (unsigned long long)(uintptr_t)base;
    const unsigned long long a = (unsigned long long)(uintptr_t)r->ExceptionAddress;
    if (a < b || a - b > 0x4000000ULL) return false;      // 不在这个模块的合理体积内

    const unsigned long long rva = a - b;
    for (size_t i = 0; i < sizeof(kNoiseRva) / sizeof(kNoiseRva[0]); ++i)
        if (rva == kNoiseRva[i]) return true;
    return false;
}

static LONG CALLBACK VectoredHandler(EXCEPTION_POINTERS *ep)
{
    if (!ep || !ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    EXCEPTION_RECORD *r = ep->ExceptionRecord;

    if (IsKnownNoise(r))
    {
        static volatile LONG noted = 0;
        if (InterlockedCompareExchange(&noted, 1, 0) == 0)
            Log("[guard] 已忽略已知噪声：ArknightsBase+0x1D6512E 写 NULL（游戏自处理的每帧异常）");
        return EXCEPTION_CONTINUE_SEARCH;   // 直接放行，不写 crash log、不占名额
    }
    // 只关心"致命"的那几类。C++ 异常（0xE06D7363）托管侧会自己处理，
    // 但落到这里说明已经在 native 边界上炸了 —— 值得记一笔。
    switch (r->ExceptionCode)
    {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_PRIV_INSTRUCTION:
    case 0xC0000409 /* EXCEPTION_STACK_BUFFER_OVERRUN */:   // 0xC0000409：CRT 的 __fastfail（堆/栈被写坏）
    case 0xE06D7363:
        WriteCrashDump("VEH",
                       r->ExceptionCode,
                       r->ExceptionAddress,
                       r->NumberParameters > 0 ? (void *)r->ExceptionInformation[0] : nullptr,
                       r->NumberParameters > 1 ? (void *)r->ExceptionInformation[1] : nullptr,
                       ep->ContextRecord);
        break;
    default:
        break;
    }
    return EXCEPTION_CONTINUE_SEARCH;   // 绝不吞：让游戏/系统按原样处理
}

static LONG WINAPI UnhandledFilter(EXCEPTION_POINTERS *ep)
{
    if (ep && ep->ExceptionRecord)
        WriteCrashDump("UEF", ep->ExceptionRecord->ExceptionCode,
                       ep->ExceptionRecord->ExceptionAddress, nullptr, nullptr,
                       ep->ContextRecord);
    return EXCEPTION_CONTINUE_SEARCH;
}

void ArkGuardInstall()
{
    static volatile LONG installed = 0;
    if (InterlockedCompareExchange(&installed, 1, 0) != 0)
        return;

    // ★ 顺序讲究：VEH 先装（系统会最先调它），UEF 后装。
    //   注意游戏自己（CrashSight 之类）会在启动后**重新顶掉** UEF，
    //   所以 UEF 那一路随时可能失效；VEH 是主路径。
    AddVectoredExceptionHandler(1, VectoredHandler);
    SetUnhandledExceptionFilter(UnhandledFilter);

    ArkGuardSetAction("boot");
    Log("[guard] 崩溃取证已安装（VEH + UEF），现场写 %ls", MOD_CRASH_LOG);
}
