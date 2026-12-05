// 只跑一次真实的 ArkWebStatusJson，不碰网络，用来隔离崩溃点
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <cstdlib>

void ArkGuardSetAction(const char *) {}
const char *ArkGuardLastAction() { return "probe"; }
bool ArkPathW(wchar_t *out, int cap, const wchar_t *rel) { return false; }
int ArkWebEnemiesJson(char *, int, const char *) { return 0; }
int ArkWebTailLog(char *, int, int) { return 0; }
void ArkWebCmdScan() {}
void ArkWebCmdLoadEnemies() {}
void ArkWebCmdDeploy(const char *, int, int, int, int) {}
void ArkWebCmdSpawn(const char *, int, int) {}
void ArkWebCmdSetSkin(const char *, const char *) {}
void ArkWebCmdSkinLatestAll() {}
void ArkWebCmdSkinOn(int) {}
int ArkWebQuery(int, const char *, char *, int, int) { return 0; }

#include "status_impl.inc"

int main()
{
    char *buf = (char *)malloc(262144);
    printf("buf=%p\n", (void *)buf);
    fflush(stdout);
    int n = ArkWebStatusJson(buf, 262144);
    printf("n=%d\n", n);
    fflush(stdout);
    printf("head=%.200s\n", buf);
    free(buf);
    return 0;
}
