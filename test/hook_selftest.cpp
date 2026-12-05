// hook_selftest.cpp —— 验证 detour 框架新增的 rel8/jcc 重定位是否正确
//
// 构造一段与真实 il2cpp 函数完全同形的机器码：
//   48 83 EC 28                    sub  rsp,0x28
//   80 3D <disp32> 00              cmp  byte [rip+X],0
//   75 13                          jne  short +0x13      ← 关键：rel8 条件跳转
//   B8 01 00 00 00                 mov  eax,1
//   48 83 C4 28                    add  rsp,0x28
//   C3                             ret
//   90 ...                         （到 +0x20）
//   B8 02 00 00 00                 mov  eax,2
//   48 83 C4 28 / C3                add rsp,0x28 / ret
//
// 期望：原函数返回 1；挂 detour 后返回 1+10；把标志字节改成 1 走 jne 分支后返回 2+10。
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include "hook/il2cpp_hook.h"
#include "il2cpp/il2cpp_runtime.h"

typedef int (*Fn)();

static Fn   g_orig = nullptr;
static int  DetourFn()
{
    Fn o = (Fn)g_orig;
    return (o ? o() : -100) + 10;
}

static void TLog(const char *s){ printf("[hook] %s\n", s); }

int main()
{
    il2cpp::hook::SetLogger(TLog);
    BYTE *mem = (BYTE *)VirtualAlloc(NULL, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!mem) { printf("VirtualAlloc failed\n"); return 2; }

    BYTE *code = mem + 0x100;
    BYTE *flag = mem + 0x800;

    int p = 0;
    code[p++] = 0x48; code[p++] = 0x83; code[p++] = 0xEC; code[p++] = 0x28;      // sub rsp,0x28
    code[p++] = 0x80; code[p++] = 0x3D;                                          // cmp byte [rip+d],0
    int32_t d = (int32_t)(flag - (code + 4 + 7));   // RIP 相对：目标 = 指令末尾 + disp
    *(int32_t *)(code + p) = d; p += 4;
    code[p++] = 0x00;
    code[p++] = 0x75; code[p++] = 0x13;                                          // jne +0x13 (rel8)
    code[p++] = 0xB8; *(int32_t *)(code + p) = 1; p += 4;                        // mov eax,1
    code[p++] = 0x48; code[p++] = 0x83; code[p++] = 0xC4; code[p++] = 0x28;      // add rsp,0x28
    code[p++] = 0xC3;                                                            // ret
    memset(code + p, 0x90, 0x20 - p);                                           // pad 到 +0x20
    p = 0x20;
    code[p++] = 0xB8; *(int32_t *)(code + p) = 2; p += 4;                        // mov eax,2
    code[p++] = 0x48; code[p++] = 0x83; code[p++] = 0xC4; code[p++] = 0x28;
    code[p++] = 0xC3;

    printf("SRC BYTES:"); for(int k=0;k<24;k++) printf(" %02X", code[k]); printf("\n");
    Fn fn = (Fn)code;
    *flag = 0;
    int before = fn();
    printf("原函数(标志=0) -> %d (期望 1)\n", before);

    void *tramp = il2cpp::hook::Detour((void *)code, (void *)DetourFn);
    printf("Detour 安装: %s\n", tramp ? "成功" : "失败");
    if (!tramp) return 3;
    g_orig = (Fn)tramp;
    { BYTE *tb=(BYTE*)tramp; for(int k=0;k<40;k++) printf("  [%02d] %02X\n", k, tb[k]); }

    *flag = 0;
    int after0 = fn();
    printf("挂钩后(标志=0) -> %d (期望 11)\n", after0);

    *flag = 1;
    int after1 = fn();
    printf("挂钩后(标志=1) -> %d (期望 12，走 jne 分支)\n", after1);

    int ok = (before == 1 && after0 == 11 && after1 == 12);
    printf("结果: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

// ---- 测试用桩：只为满足链接，detour 安装流程本身不依赖它们 ----
namespace il2cpp { namespace runtime {
bool Ready() { return false; }
Il2CppApi &Api() { static Il2CppApi a; return a; }
Il2CppDomain *Domain() { return nullptr; }
MethodInfo *ClassMethod(Il2CppClass *, const char *, int) { return nullptr; }
}}
