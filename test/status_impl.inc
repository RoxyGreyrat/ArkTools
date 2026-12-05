// 从 deploy_lab.cpp 原样抠出来的实现（宿主测试用）
#include <cstdio>
#include <cstring>
static int   g_state = 2;
static char  g_msg[256] = "卡组 8 张";
static char  g_skinStatus[160] = "一键完成：438 个角色 → 最新皮肤（0 个无皮肤）";
static volatile long g_skinRuleN = 149;
static volatile long g_skinOn = 1;
struct LastCard2 { char id[48]; int skill; char name[64]; unsigned int uid; int talents; };
static LastCard2 g_last[32];
static volatile long g_lastN = 8;
static int g_enemyCount = 2234;

static int JsonEsc(char *dst, int cap, const char *src)
{
    if (cap <= 0) return 0;
    int o = 0;
    for (const char *p = src ? src : ""; *p && o < cap - 2; ++p)
    {
        const unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
        else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
        else if (c == '\r') { dst[o++] = '\\'; dst[o++] = 'r'; }
        else if (c == '\t') { dst[o++] = '\\'; dst[o++] = 't'; }
        else if (c < 0x20) { continue; }
        else dst[o++] = (char)c;
    }
    dst[o] = 0;
    return o;
}

int ArkWebStatusJson(char *out, int cap)
{
    if (!out || cap < 256) return 0;
    // ★ JsonEsc 返回的是"写入了多少字节"，不是字符串指针。
    //   直接把它塞进 %s 会让 msvcrt 拿 12 这种长度当指针去读（崩在 [len+0x10]）。
    char escMsg[512], escSt[512];
    JsonEsc(escMsg, sizeof(escMsg), g_msg);
    JsonEsc(escSt, sizeof(escSt), g_skinStatus);
    int n = snprintf(out, cap, "{\"state\":%d,\"msg\":\"%s\",\"rules\":%d,\"skinOn\":%d,\"skinMsg\":\"%s\",\"cards\":[",
                     (int)g_state, escMsg, (int)g_skinRuleN,
                     g_skinOn ? 1 : 0, escSt);
    for (LONG i = 0; i < g_lastN && n < cap - 400; ++i)
    {
        char nm[96], id[96];
        JsonEsc(nm, sizeof(nm), g_last[i].name[0] ? g_last[i].name : g_last[i].id);
        JsonEsc(id, sizeof(id), g_last[i].id);
        n += snprintf(out + n, cap - n,
                      "%s{\"id\":\"%s\",\"name\":\"%s\",\"skill\":%d,\"uid\":%u,\"talents\":%d}",
                      i ? "," : "", id, nm, g_last[i].skill, g_last[i].uid, g_last[i].talents);
    }
    n += snprintf(out + n, cap - n, "],\"enemies\":%d}", (int)g_enemyCount);
    return n;
}

