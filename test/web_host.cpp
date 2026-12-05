// web_host.cpp — 把 deploy_web.cpp 单独拉出来跑，脱离游戏进程复现 HTTP 层问题
// 只提供 ArkWeb* / Log / ArkPathW 的桩，其余逻辑与 DLL 里完全一致。
#include <winsock2.h>
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>

#include "panels/deploy_lab.h"
#include "panels/deploy_web.h"

void ArkGuardSetAction(const char *) {}
const char *ArkGuardLastAction() { return "host"; }

void Log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

bool ArkPathW(wchar_t *out, int cap, const wchar_t *rel)
{
    if (!out || cap <= 0) return false;
    _snwprintf_s(out, cap, _TRUNCATE, L"E:\\ark-test\\webhost\\%s", rel ? rel : L"");
    return true;
}

#include "status_impl.inc"

int ArkWebEnemiesJson(char *out, int cap, const char *q)
{
    return snprintf(out, cap, "{\"total\":1,\"list\":[{\"name\":\"源石虫\",\"key\":\"enemy_1007_slime\",\"in\":1}]}");
}

int ArkWebTailLog(char *out, int cap, int lines)
{
    return snprintf(out, cap, "{\"log\":\"stub log\"}");
}

void ArkWebCmdScan() { Log("[stub] scan"); }
void ArkWebCmdLoadEnemies() { Log("[stub] load enemies"); }
void ArkWebCmdDeploy(const char *, int, int, int, int) { Log("[stub] deploy"); }
void ArkWebCmdSpawn(const char *, int, int) { Log("[stub] spawn"); }
void ArkWebCmdSetSkin(const char *, const char *) { Log("[stub] set skin"); }
void ArkWebCmdSkinLatestAll() { Log("[stub] latest"); }
void ArkWebCmdSkinOn(int) { Log("[stub] skin on"); }

int ArkWebQuery(int kind, const char *arg, char *out, int cap, int timeoutMs)
{
    if (kind == 3)
        return snprintf(out, cap, "{\"list\":[{\"id\":\"char_103_angel\",\"name\":\"能天使\"}]}");
    return snprintf(out, cap, "{\"char\":\"%s\",\"list\":[{\"id\":\"a\",\"name\":\"b\"}]}", arg ? arg : "");
}

int main()
{
    printf("webhost start\n");
    ArkWebStart(8901);
    for (;;) Sleep(1000);
    return 0;
}
