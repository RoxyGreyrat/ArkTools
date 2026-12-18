// panels/deploy_web.cpp —— 局域网网页控制台（手机优先）
// ============================================================================
// 说明：
//   · winsock 必须动态加载（手动映射器不跑 PE 加载器，LRT 是空的）
//   · 端口被占时自动顺延；卸载时 ArkWebStop 关 socket，避免热重载撞端口
//   · 页面只有一个：/ （手机优先，五标签：战斗 / 换肤 / 卫戍 / 卡组 / 日志）
// ============================================================================
#include <winsock2.h>
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "panels/deploy_lab.h"
#include "panels/rogue_lab.h"
#include "panels/visual_lab.h"
#include "panels/sandbox_lab.h"
#include "panels/autochess_lab.h"
#include "panels/graft_lab.h"
#include "panels/battle_tools.h"
#include "panels/deploy_web.h"

// ---------------------------------------------------------------- winsock 动态加载
typedef int (__stdcall *fnWSAStartup)(unsigned short, void *);
typedef SOCKET (__stdcall *fnSocket)(int, int, int);
typedef int (__stdcall *fnSetsockopt)(SOCKET, int, int, const char *, int);
typedef int (__stdcall *fnBind)(SOCKET, const struct sockaddr *, int);
typedef int (__stdcall *fnListen)(SOCKET, int);
typedef SOCKET (__stdcall *fnRccept)(SOCKET, struct sockaddr *, int *);
typedef int (__stdcall *fnRecv)(SOCKET, char *, int, int);
typedef int (__stdcall *fnSend)(SOCKET, const char *, int, int);
typedef int (__stdcall *fnClosesocket)(SOCKET);

static struct WsRpi
{
    fnWSAStartup  startup;
    fnSocket      sock;
    fnSetsockopt  setopt;
    fnBind        bind;
    fnListen      listen;
    fnRccept      accept;
    fnRecv        recv;
    fnSend        send;
    fnClosesocket close;
    int           ok;
} g_ws;

static bool WsLoad()
{
    if (g_ws.ok) return true;
    HMODULE h = LoadLibraryA("ws2_32.dll");
    if (!h) { Log("[web] 载入 ws2_32.dll 失败"); return false; }
    g_ws.startup = (fnWSAStartup)GetProcAddress(h, "WSAStartup");
    g_ws.sock    = (fnSocket)GetProcAddress(h, "socket");
    g_ws.setopt  = (fnSetsockopt)GetProcAddress(h, "setsockopt");
    g_ws.bind    = (fnBind)GetProcAddress(h, "bind");
    g_ws.listen  = (fnListen)GetProcAddress(h, "listen");
    g_ws.accept  = (fnRccept)GetProcAddress(h, "accept");
    g_ws.recv    = (fnRecv)GetProcAddress(h, "recv");
    g_ws.send    = (fnSend)GetProcAddress(h, "send");
    g_ws.close   = (fnClosesocket)GetProcAddress(h, "closesocket");
    g_ws.ok = g_ws.startup && g_ws.sock && g_ws.setopt && g_ws.bind && g_ws.listen &&
              g_ws.accept && g_ws.recv && g_ws.send && g_ws.close;
    Log("[web] ws2_32 %s", g_ws.ok ? "ok" : "missing exports");
    return g_ws.ok != 0;
}

static unsigned short BSwap16(unsigned short v) { return (unsigned short)((v >> 8) | (v << 8)); }

// ---------------------------------------------------------------- 端口记忆
// 把上次成功的端口写到**工作区**的 web.port，下次启动优先用它，端口就固定住了。
// 以前这里用 GetModuleFileNameW(nullptr) 取「exe 目录」= 游戏目录，
// 会在游戏安装目录里留一个 web.port，污染安装。
// 改用 ArkPathW（模块目录 -> ARKTOOLS_DIR -> 工作区兜底）。
static void PortFilePath(wchar_t *out, int cap)
{
    if (!ArkPathW(out, cap, L"web.port"))
        _snwprintf(out, cap, L"web.port");
}

static int PortReadPref(int dflt)
{
    wchar_t fp[MAX_PATH] = { 0 };
    PortFilePath(fp, MAX_PATH);
    FILE *f = _wfopen(fp, L"rt");
    if (!f) return dflt;
    int v = 0;
    if (fscanf(f, "%d", &v) != 1) v = dflt;
    fclose(f);
    if (v < 1024 || v > 65535) v = dflt;
    return v;
}

static void PortWritePref(int port)
{
    wchar_t fp[MAX_PATH] = { 0 };
    PortFilePath(fp, MAX_PATH);
    FILE *f = _wfopen(fp, L"wt");
    if (!f) return;
    fprintf(f, "%d\n", port);
    fclose(f);
}
// ---------------------------------------------------------------- 常量与状态
#define WEB_DEFAULT_PORT 8791
#define WEB_JSON_MAX     (512 * 1024)
#define WEB_REQ_MAX      8192
#define WEB_BODY_MAX     65536

static volatile LONG g_webStarted = 0;
static volatile LONG g_webPort = WEB_DEFAULT_PORT;
static volatile LONG g_webStop = 0;
static SOCKET g_webListen = INVALID_SOCKET;

// ---------------------------------------------------------------- HTTP 工具
static int HttpFindHeaderEnd(const char *buf, int len)
{
    for (int i = 0; i + 3 < len; ++i)
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n')
            return i + 4;
    return -1;
}

static int UrlDecode(const char *src, int len, char *dst, int cap)
{
    int o = 0;
    for (int i = 0; i < len && o < cap - 1; ++i)
    {
        char c = src[i];
        if (c == '+') { dst[o++] = ' '; continue; }
        if (c == '%' && i + 2 < len)
        {
            auto hex = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') return ch - '0';
                if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                return -1;
            };
            int h1 = hex(src[i + 1]), h2 = hex(src[i + 2]);
            if (h1 >= 0 && h2 >= 0) { dst[o++] = (char)((h1 << 4) | h2); i += 2; continue; }
        }
        dst[o++] = c;
    }
    dst[o] = 0;
    return o;
}

// 从 "a=1&b=2" 里取 key 的值（也支持 query 与 body）
static int GetParam(const char *src, const char *key, char *out, int cap)
{
    if (!src || !key || !out || cap <= 0) return 0;
    out[0] = 0;
    const int kl = (int)strlen(key);
    const char *p = src;
    while (p && *p)
    {
        while (*p == '&' || *p == '?') ++p;
        if (!strncmp(p, key, (size_t)kl) && p[kl] == '=')
        {
            const char *v = p + kl + 1;
            const char *end = v;
            while (*end && *end != '&') ++end;
            UrlDecode(v, (int)(end - v), out, cap);
            return 1;
        }
        const char *amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

static void SendRll(SOCKET s, const char *buf, int len)
{
    int sent = 0;
    while (sent < len)
    {
        int n = g_ws.send(s, buf + sent, len - sent, 0);
        if (n <= 0) break;
        sent += n;
    }
}

static void Respond(SOCKET s, const char *code, const char *ctype, const char *body, int len)
{
    char head[256];
    int hn = snprintf(head, sizeof(head),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, ctype, len);
    SendRll(s, head, hn);
    if (body && len > 0) SendRll(s, body, len);
}

static void RespondJson(SOCKET s, const char *json) { Respond(s, "200 OK", "application/json; charset=utf-8", json, (int)strlen(json)); }
static void RespondText(SOCKET s, const char *code, const char *text) { Respond(s, code, "text/plain; charset=utf-8", text, (int)strlen(text)); }

// ---------------------------------------------------------------- 页面
#include "panels/page_blob.h"

// 页面正文放在 src/panels/page.html，构建前由 tools/pack_page.py 打包成
// page_blob.h（XOR 混淆的字节数组）。成品 DLL 里不再有可直接阅读的 HTML/JS，
// 运行时解码一次并缓存，行为与直接内嵌字符串完全一致。
static const char *MobileHtml()
{
    static char *s_page = nullptr;
    if (!s_page)
    {
        const unsigned int n = kPageBlobLen;
        s_page = (char *)malloc((size_t)n + 1);
        if (!s_page) return "";
        for (unsigned int k = 0; k < n; ++k)
            s_page[k] = (char)(kPageBlob[k] ^ kPageKey[k % kPageKeyLen]);
        s_page[n] = 0;
    }
    return s_page;
}

static const char *MobileHtml();

// ---------------------------------------------------------------- 路由
static void HandleRequest(SOCKET s, const char *method, const char *path, const char *query, const char *body, char *big)
{
    (void)method;

    if (!strcmp(path, "/") || !strcmp(path, "/index.html") || !strcmp(path, "/m") || !strcmp(path, "/m/"))
    {
        const char *h = MobileHtml();
        Respond(s, "200 OK", "text/html; charset=utf-8", h, (int)strlen(h));
        return;
    }

    // 战斗增强
    if (!strcmp(path, "/api/b/state"))
    {
        const int n = ArkBattleStateJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/b/set"))
    {
        char k[24] = { 0 }, v[24] = { 0 };
        if (!GetParam(query, "k", k, sizeof(k))) GetParam(body, "k", k, sizeof(k));
        if (!GetParam(query, "v", v, sizeof(v))) GetParam(body, "v", v, sizeof(v));
        ArkBattleSet(k, (float)atof(v));
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/b/kill")) { ArkBattleKillAura();   RespondText(s, "200 OK", "ok"); return; }
    if (!strcmp(path, "/api/b/win"))
    {
        if (ArkBattleInAutoChess())
        {
            RespondJson(s, "{\"ok\":false,\"msg\":\"卫戍协议禁止使用「立即胜利」（防卡死），清怪请改用「杀戮光环」\"}");
            return;
        }
        ArkBattleInstantWin();
        RespondJson(s, "{\"ok\":true,\"msg\":\"已下发：立即胜利\"}");
        return;
    }

    // 卡组 / 状态
    if (!strcmp(path, "/api/status"))
    {
        const int n = ArkWebStatusJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/scan")) { ArkWebCmdScan(); RespondText(s, "200 OK", "ok"); return; }
    if (!strcmp(path, "/api/chars"))
    {
        if (!ArkWebQuery(3, "", big, WEB_JSON_MAX, 8000)) { RespondText(s, "504 Gateway Timeout", "timeout"); return; }
        RespondJson(s, big);
        return;
    }
    if (!strcmp(path, "/api/skills"))
    {
        char ch[48] = { 0 };
        GetParam(query, "char", ch, sizeof(ch));
        if (!ch[0]) { RespondText(s, "400 Bad Request", "missing char"); return; }
        if (!ArkWebQuery(2, ch, big, WEB_JSON_MAX, 6000)) { RespondText(s, "504 Gateway Timeout", "timeout"); return; }
        RespondJson(s, big);
        return;
    }
    if (!strcmp(path, "/api/skins"))
    {
        char ch[48] = { 0 };
        GetParam(query, "char", ch, sizeof(ch));
        if (!ch[0]) { RespondText(s, "400 Bad Request", "missing char"); return; }
        if (!ArkWebQuery(1, ch, big, WEB_JSON_MAX, 6000)) { RespondText(s, "504 Gateway Timeout", "timeout"); return; }
        RespondJson(s, big);
        return;
    }
    if (!strcmp(path, "/api/skin"))
    {
        char ch[48] = { 0 }, sk[96] = { 0 };
        GetParam(body, "char", ch, sizeof(ch));
        GetParam(body, "skin", sk, sizeof(sk));
        if (!ch[0] || !sk[0]) { RespondText(s, "400 Bad Request", "missing char/skin"); return; }
        ArkWebCmdSetSkin(ch, sk);
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/skin_on"))
    {
        char v[8] = { 0 };
        if (!GetParam(body, "on", v, sizeof(v))) GetParam(query, "on", v, sizeof(v));
        ArkWebCmdSkinOn(atoi(v));
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/skin_latest")) { ArkWebCmdSkinLatestAll(); RespondText(s, "200 OK", "ok"); return; }
    if (!strcmp(path, "/api/skin_clear"))  { ArkWebCmdSkinClear();     RespondText(s, "200 OK", "ok"); return; }
    if (!strcmp(path, "/api/skin_clear_one"))
    {
        char ch[48] = { 0 };
        if (!GetParam(body, "char", ch, sizeof(ch))) GetParam(query, "char", ch, sizeof(ch));
        if (!ch[0]) { RespondText(s, "400 Bad Request", "missing char"); return; }
        ArkWebCmdSkinClearOne(ch);
        RespondText(s, "200 OK", "ok");
        return;
    }

    // 卫戍协议 · 主题
    if (!strcmp(path, "/api/ac_themes"))
    {
        const int n = ArkWebThemesJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/ac_select"))
    {
        char id[64] = { 0 };
        if (!GetParam(body, "id", id, sizeof(id))) GetParam(query, "id", id, sizeof(id));
        ArkWebCmdAcSelect(id);
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/ac_unlock")) { ArkWebCmdAcUnlock(); RespondText(s, "200 OK", "ok"); return; }
    if (!strcmp(path, "/api/ac_theme_on"))
    {
        char v[8] = { 0 };
        if (!GetParam(body, "on", v, sizeof(v))) GetParam(query, "on", v, sizeof(v));
        ArkThemeOnSet(atoi(v));
        RespondText(s, "200 OK", "ok");
        return;
    }

    if (!strcmp(path, "/api/ac_bond"))
    {
        // 异步：这里只是请求刷新，返回上一次的缓存。页面刷新第二次就有数据。
        ArkWebCmdAcBondList();
        const int n = ArkWebAcBondJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/ac_bond_set"))
    {
        char bid[40] = { 0 }, ps[16] = { 0 }, ts[16] = { 0 }, nn[16] = { 0 }, cl[8] = { 0 };
        if (!GetParam(body, "bond", bid, sizeof(bid)))     GetParam(query, "bond", bid, sizeof(bid));
        if (!GetParam(body, "persist", ps, sizeof(ps)))    GetParam(query, "persist", ps, sizeof(ps));
        if (!GetParam(body, "tmp", ts, sizeof(ts)))        GetParam(query, "tmp", ts, sizeof(ts));
        if (!GetParam(body, "n", nn, sizeof(nn)))          GetParam(query, "n", nn, sizeof(nn));
        if (!GetParam(body, "clear", cl, sizeof(cl)))      GetParam(query, "clear", cl, sizeof(cl));
        int clearMode = cl[0] ? atoi(cl) : 0;
        int persistVal = -1, tmpVal = -1;
        if (ps[0] || (!nn[0] && ts[0]))
        {
            if (ps[0]) persistVal = atoi(ps);
            if (ts[0]) tmpVal = atoi(ts);
        }
        else if (nn[0])
        {
            // 兼容旧参数 n + tmp(0/1)
            if (ts[0] && atoi(ts) != 0) tmpVal = atoi(nn);
            else persistVal = atoi(nn);
        }
        ArkWebCmdAcBondSet(bid, persistVal, tmpVal, clearMode);
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/ac_bond_boost"))
    {
        char nn[16] = { 0 };
        if (!GetParam(body, "n", nn, sizeof(nn))) GetParam(query, "n", nn, sizeof(nn));
        ArkWebCmdAcBondBoost(nn[0] ? atoi(nn) : 1);
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/ac_trait_bond"))
    {
        char nn[16] = { 0 };
        if (!GetParam(body, "n", nn, sizeof(nn))) GetParam(query, "n", nn, sizeof(nn));
        ArkWebCmdAcTraitBondAdd(nn[0] ? atoi(nn) : 0);
        RespondText(s, "200 OK", "ok");
        return;
    }

    // 敌人 / 部署
    if (!strcmp(path, "/api/enemies"))
    {
        char qq[64] = { 0 };
        GetParam(query, "q", qq, sizeof(qq));
        const int n = ArkWebEnemiesJson(big, WEB_JSON_MAX, qq);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/enemies_load")) { ArkWebCmdLoadEnemies(); RespondText(s, "200 OK", "ok"); return; }
    if (!strcmp(path, "/api/spawn"))
    {
        char ek[64] = { 0 }, tmp[24] = { 0 };
        if (!GetParam(body, "enemyKey", ek, sizeof(ek))) GetParam(query, "enemyKey", ek, sizeof(ek));
        int row = 0, col = 0;
        if (GetParam(body, "row", tmp, sizeof(tmp))) row = atoi(tmp);
        if (GetParam(body, "col", tmp, sizeof(tmp))) col = atoi(tmp);
        if (!ek[0]) { RespondText(s, "400 Bad Request", "missing enemyKey"); return; }
        ArkWebCmdSpawn(ek, row, col);
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/deploy"))
    {
        char ch[48] = { 0 }, tmp[24] = { 0 };
        GetParam(body, "char", ch, sizeof(ch));
        int skill = 0, row = 0, col = 0, dir = 1;
        if (GetParam(body, "skill", tmp, sizeof(tmp))) skill = atoi(tmp);
        if (GetParam(body, "row", tmp, sizeof(tmp))) row = atoi(tmp);
        if (GetParam(body, "col", tmp, sizeof(tmp))) col = atoi(tmp);
        if (GetParam(body, "dir", tmp, sizeof(tmp))) dir = atoi(tmp);
        if (!ch[0]) { RespondText(s, "400 Bad Request", "missing char"); return; }
        ArkWebCmdDeploy(ch, skill, row, col, dir);
        RespondText(s, "200 OK", "ok");
        return;
    }
    if (!strcmp(path, "/api/log"))
    {
        int n = 200;
        char tmp[16] = { 0 };
        if (GetParam(query, "n", tmp, sizeof(tmp))) n = atoi(tmp);
        const int sn = ArkWebTailLog(big, WEB_JSON_MAX, n);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, sn > 0 ? sn : 0);
        return;
    }

    // 高级功能二级菜单
    if (!strcmp(path, "/api/adv/state"))
    {
        const int n = ArkWebAdvStateJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/scan"))
    {
        const int n = ArkWebAdvScan(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/select"))
    {
        char uids[24] = { 0 }, ch[48] = { 0 }, sks[16] = { 0 };
        if (!GetParam(body, "uid", uids, sizeof(uids)))   GetParam(query, "uid", uids, sizeof(uids));
        if (!GetParam(body, "char", ch, sizeof(ch)))      GetParam(query, "char", ch, sizeof(ch));
        if (!GetParam(body, "skill", sks, sizeof(sks)))   GetParam(query, "skill", sks, sizeof(sks));
        unsigned int uid = uids[0] ? (unsigned int)strtoul(uids, nullptr, 10) : 0;
        int skill = sks[0] ? atoi(sks) : -1;
        const int n = ArkWebAdvSelect(uid, ch, skill, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/drag"))
    {
        char ons[8] = { 0 }, sks[16] = { 0 };
        if (!GetParam(body, "on", ons, sizeof(ons)))      GetParam(query, "on", ons, sizeof(ons));
        if (!GetParam(body, "skill", sks, sizeof(sks)))   GetParam(query, "skill", sks, sizeof(sks));
        const int n = ArkWebAdvSetDrag(ons[0] ? atoi(ons) : -1, sks[0] ? atoi(sks) : -1, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/bb_load"))
    {
        char sels[16] = { 0 };
        if (!GetParam(body, "sel", sels, sizeof(sels))) GetParam(query, "sel", sels, sizeof(sels));
        const int n = ArkWebAdvLoadBb(sels[0] ? atoi(sels) : -1, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/bb_add"))
    {
        char key[48] = { 0 };
        if (!GetParam(body, "key", key, sizeof(key))) GetParam(query, "key", key, sizeof(key));
        const int n = ArkWebAdvAddKey(key, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/bb_write"))
    {
        char sels[16] = { 0 }, spts[16] = { 0 }, skts[16] = { 0 };
        char inis[24] = { 0 }, csts[24] = { 0 }, regs[24] = { 0 };
        char pairs[2048] = { 0 };
        if (!GetParam(body, "sel", sels, sizeof(sels)))             GetParam(query, "sel", sels, sizeof(sels));
        if (!GetParam(body, "spType", spts, sizeof(spts)))          GetParam(query, "spType", spts, sizeof(spts));
        if (!GetParam(body, "skillType", skts, sizeof(skts)))       GetParam(query, "skillType", skts, sizeof(skts));
        if (!GetParam(body, "initSp", inis, sizeof(inis)))          GetParam(query, "initSp", inis, sizeof(inis));
        if (!GetParam(body, "spCost", csts, sizeof(csts)))          GetParam(query, "spCost", csts, sizeof(csts));
        if (!GetParam(body, "spRegen", regs, sizeof(regs)))         GetParam(query, "spRegen", regs, sizeof(regs));
        if (!GetParam(body, "pairs", pairs, sizeof(pairs)))         GetParam(query, "pairs", pairs, sizeof(pairs));
        const int sel = sels[0] ? atoi(sels) : -1;
        const int spType = spts[0] ? atoi(spts) : -1;
        const int skillType = skts[0] ? atoi(skts) : -1;
        const int initSp = inis[0] ? atoi(inis) : -1;
        const int spCost = csts[0] ? atoi(csts) : -1;
        const float spRegen = regs[0] ? (float)atof(regs) : -1.0f;
        const int n = ArkWebAdvWriteBb(sel, spType, skillType, initSp, spCost, spRegen, pairs, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/talent"))
    {
        char ons[8] = { 0 }, src[48] = { 0 };
        if (!GetParam(body, "on", ons, sizeof(ons)))   GetParam(query, "on", ons, sizeof(ons));
        if (!GetParam(body, "src", src, sizeof(src)))  GetParam(query, "src", src, sizeof(src));
        const int n = ArkWebAdvSetTalent(ons[0] ? atoi(ons) : -1, src, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/char_talents"))
    {
        char ch[48] = { 0 };
        if (!GetParam(query, "char", ch, sizeof(ch))) GetParam(body, "char", ch, sizeof(ch));
        if (!ch[0]) { RespondText(s, "400 Bad Request", "missing char"); return; }
        if (!ArkWebQuery(4, ch, big, WEB_JSON_MAX, 6000)) { RespondText(s, "504 Gateway Timeout", "timeout"); return; }
        RespondJson(s, big);
        return;
    }
    if (!strcmp(path, "/api/adv/talent_rule_add"))
    {
        char tgt[48] = { 0 }, src[48] = { 0 }, idxs[16] = { 0 }, reps[16] = { 0 };
        if (!GetParam(body, "target", tgt, sizeof(tgt))) GetParam(query, "target", tgt, sizeof(tgt));
        if (!GetParam(body, "src", src, sizeof(src)))       GetParam(query, "src", src, sizeof(src));
        if (!GetParam(body, "idx", idxs, sizeof(idxs)))     GetParam(query, "idx", idxs, sizeof(idxs));
        if (!GetParam(body, "rep", reps, sizeof(reps)))     GetParam(query, "rep", reps, sizeof(reps));
        const int idx = idxs[0] ? atoi(idxs) : -1;
        const int rep = reps[0] ? atoi(reps) : -1;
        const int n = ArkWebAdvTalentRuleAdd(tgt, src, idx, rep, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/talent_rule_del"))
    {
        char idxs[16] = { 0 }, clrs[8] = { 0 };
        if (!GetParam(body, "idx", idxs, sizeof(idxs)))     GetParam(query, "idx", idxs, sizeof(idxs));
        if (!GetParam(body, "clear", clrs, sizeof(clrs)))   GetParam(query, "clear", clrs, sizeof(clrs));
        const int idx = idxs[0] ? atoi(idxs) : -1;
        const int clr = clrs[0] ? atoi(clrs) : 0;
        const int n = ArkWebAdvTalentRuleDel(idx, clr, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/reset"))
    {
        const int n = ArkWebAdvReset(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/range_on"))
    {
        char ons[8] = { 0 };
        if (!GetParam(body, "on", ons, sizeof(ons))) GetParam(query, "on", ons, sizeof(ons));
        const int n = ArkWebAdvRangeOn(ons[0] ? atoi(ons) : -1, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/range_get"))
    {
        char ch[48] = { 0 };
        if (!GetParam(query, "char", ch, sizeof(ch))) GetParam(body, "char", ch, sizeof(ch));
        const int n = ArkWebAdvRangeGet(ch, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/range_set"))
    {
        char ch[48] = { 0 }, sk[8] = { 0 }, mask[96] = { 0 };
        if (!GetParam(body, "char", ch, sizeof(ch)))    GetParam(query, "char", ch, sizeof(ch));
        if (!GetParam(body, "skill", sk, sizeof(sk)))   GetParam(query, "skill", sk, sizeof(sk));
        if (!GetParam(body, "mask", mask, sizeof(mask))) GetParam(query, "mask", mask, sizeof(mask));
        const int n = ArkWebAdvRangeSet(ch, sk[0] ? atoi(sk) : 0, mask, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/adv/range_del"))
    {
        char ch[48] = { 0 }, clrs[8] = { 0 };
        if (!GetParam(body, "char", ch, sizeof(ch)))     GetParam(query, "char", ch, sizeof(ch));
        if (!GetParam(body, "clear", clrs, sizeof(clrs))) GetParam(query, "clear", clrs, sizeof(clrs));
        const int n = ArkWebAdvRangeDel(ch, clrs[0] ? atoi(clrs) : 0, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }

    // 集成战略（肉鸽）
    if (!strcmp(path, "/api/rogue/state"))
    {
        const int n = ArkWebRogueStateJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/rogue/relics"))
    {
        char topic[32] = { 0 };
        if (!GetParam(query, "topic", topic, sizeof(topic))) GetParam(body, "topic", topic, sizeof(topic));
        const int n = ArkWebRogueRelicsJson(topic, big, WEB_JSON_MAX, 5000);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/rogue/cfg"))
    {
        auto optInt = [&](const char *k) -> int {
            char v[24] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : -1;
        };
        const int n = ArkWebRogueSetCfg(
            optInt("enable"),
            optInt("goldOn"),   optInt("goldVal"),
            optInt("shieldOn"), optInt("shieldVal"),
            optInt("fragOn"),   optInt("fragVal"),
            optInt("ignoreCond"),
            big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/rogue/toggle"))
    {
        char topic[32] = { 0 }, id[64] = { 0 }, ons[16] = { 0 }, lays[16] = { 0 };
        if (!GetParam(body, "topic", topic, sizeof(topic))) GetParam(query, "topic", topic, sizeof(topic));
        if (!GetParam(body, "id", id, sizeof(id)))          GetParam(query, "id", id, sizeof(id));
        if (!GetParam(body, "on", ons, sizeof(ons)))        GetParam(query, "on", ons, sizeof(ons));
        if (!GetParam(body, "layer", lays, sizeof(lays)))   GetParam(query, "layer", lays, sizeof(lays));
        const int n = ArkWebRogueToggleRelic(topic, id, ons[0] ? atoi(ons) : -1, lays[0] ? atoi(lays) : 1, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/rogue/clear"))
    {
        char topic[32] = { 0 };
        if (!GetParam(body, "topic", topic, sizeof(topic))) GetParam(query, "topic", topic, sizeof(topic));
        const int n = ArkWebRogueClear(topic, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }

    // 外观与帧率（visual_lab）
    if (!strcmp(path, "/api/vis/state"))
    {
        const int n = ArkWebVisStateJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/vis/catalog"))
    {
        const int n = ArkWebVisCatalogJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/vis/home"))
    {
        auto optInt = [&](const char *k) -> int {
            char v[16] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : -1;
        };
        char bg[64] = { 0 }, tm[64] = { 0 };
        bg[0] = (char)0x7F;
        tm[0] = (char)0x7F;
        if (!GetParam(body, "bgId", bg, sizeof(bg)))    GetParam(query, "bgId", bg, sizeof(bg));
        if (!GetParam(body, "themeId", tm, sizeof(tm))) GetParam(query, "themeId", tm, sizeof(tm));
        const int n = ArkWebVisSetHome(optInt("bgOn"), bg, optInt("themeOn"), tm,
                                       optInt("unlockPreview"), optInt("applyNow"), big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }

    // 战术沙盒（sandbox_lab）
    if (!strcmp(path, "/api/sb/state"))
    {
        char ts[8] = { 0 };
        if (!GetParam(query, "tiles", ts, sizeof(ts))) GetParam(body, "tiles", ts, sizeof(ts));
        const int n = ArkWebSbStateJson(atoi(ts), big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/time"))
    {
        char fz[8] = { 0 }, st[16] = { 0 }, sp[16] = { 0 }, spo[8] = { 0 };
        if (!GetParam(body, "freeze", fz, sizeof(fz)))   GetParam(query, "freeze", fz, sizeof(fz));
        if (!GetParam(body, "step", st, sizeof(st)))     GetParam(query, "step", st, sizeof(st));
        if (!GetParam(body, "speed", sp, sizeof(sp)))    GetParam(query, "speed", sp, sizeof(sp));
        if (!GetParam(body, "speedOn", spo, sizeof(spo))) GetParam(query, "speedOn", spo, sizeof(spo));
        const int n = ArkWebSbTime(fz[0] ? atoi(fz) : -1, st[0] ? atoi(st) : 0,
                                   sp[0] ? (float)atof(sp) : -1.0f, spo[0] ? atoi(spo) : -1,
                                   big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/wave"))
    {
        char ps[8] = { 0 };
        if (!GetParam(body, "pause", ps, sizeof(ps))) GetParam(query, "pause", ps, sizeof(ps));
        const int n = ArkWebSbWave(ps[0] ? atoi(ps) : -1, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/dummy"))
    {
        auto optInt = [&](const char *k, int def) -> int {
            char v[24] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : def;
        };
        char act[16] = { 0 }, ek[64] = { 0 };
        if (!GetParam(body, "action", act, sizeof(act))) GetParam(query, "action", act, sizeof(act));
        if (!GetParam(body, "enemyKey", ek, sizeof(ek))) GetParam(query, "enemyKey", ek, sizeof(ek));
        const int n = ArkWebSbDummy(act, optInt("row", 2), optInt("col", 4),
                                    optInt("hp", 10000000), optInt("def", 500), optInt("res", 30),
                                    optInt("weight", 5), optInt("lockHp", 1), optInt("dir", -1), ek, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/dps_reset"))
    {
        const int n = ArkWebSbDpsReset(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/duel_cfg"))
    {
        auto optInt = [&](const char *k, int def) -> int {
            char v[24] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : def;
        };
        char hm[24] = { 0 };
        if (!GetParam(body, "hpMul", hm, sizeof(hm))) GetParam(query, "hpMul", hm, sizeof(hm));
        const int n = ArkWebSbDuelCfg(optInt("on", -1), optInt("phase", -1),
                                      hm[0] ? (float)atof(hm) : -1.0f,
                                      optInt("initSp", -2), optInt("autoSk", -1), big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/duel_team"))
    {
        char us[24] = { 0 }, ts[16] = { 0 };
        if (!GetParam(body, "uid", us, sizeof(us)))   GetParam(query, "uid", us, sizeof(us));
        if (!GetParam(body, "team", ts, sizeof(ts))) GetParam(query, "team", ts, sizeof(ts));
        uint32_t uid = us[0] ? (uint32_t)strtoul(us, nullptr, 10) : 0u;
        int team = ts[0] ? atoi(ts) : -1;
        const int n = ArkWebSbDuelTeam(uid, team, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/duel_act"))
    {
        char act[24] = { 0 };
        if (!GetParam(body, "action", act, sizeof(act))) GetParam(query, "action", act, sizeof(act));
        const int n = ArkWebSbDuelAction(act, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/duel_stats"))
    {
        auto optDbl = [&](const char *k) -> double {
            char v[24] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atof(v) : -1.0;
        };
        char us[24] = { 0 }, rs[8] = { 0 };
        if (!GetParam(body, "uid", us, sizeof(us)))     GetParam(query, "uid", us, sizeof(us));
        if (!GetParam(body, "reset", rs, sizeof(rs))) GetParam(query, "reset", rs, sizeof(rs));
        uint32_t uid = us[0] ? (uint32_t)strtoul(us, nullptr, 10) : 0u;
        const int n = ArkWebSbDuelStats(uid, optDbl("hp"), optDbl("atk"), optDbl("def"), optDbl("res"),
                                        rs[0] ? atoi(rs) : 0, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/deploy_char"))
    {
        auto optInt = [&](const char *k, int def) -> int {
            char v[24] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : def;
        };
        char ch[48] = { 0 }, sk[96] = { 0 }, eq[64] = { 0 };
        if (!GetParam(body, "char", ch, sizeof(ch)))   GetParam(query, "char", ch, sizeof(ch));
        if (!GetParam(body, "skin", sk, sizeof(sk)))   GetParam(query, "skin", sk, sizeof(sk));
        if (!GetParam(body, "equip", eq, sizeof(eq)))  GetParam(query, "equip", eq, sizeof(eq));
        const int n = ArkWebSbDeployChar(ch, optInt("phase", 2), optInt("level", 90), optInt("pot", 6),
                                         optInt("skill", 2), optInt("skillLvl", 10),
                                         optInt("row", 2), optInt("col", 4), optInt("dir", 1),
                                         optInt("team", 0), sk, eq, optInt("equipLv", 0), big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/cast_skill"))
    {
        char us[24] = { 0 }, uids[512] = { 0 }, act[24] = { 0 };
        if (!GetParam(body, "uid", us, sizeof(us)))       GetParam(query, "uid", us, sizeof(us));
        if (!GetParam(body, "uids", uids, sizeof(uids)))  GetParam(query, "uids", uids, sizeof(uids));
        if (!GetParam(body, "action", act, sizeof(act)))  GetParam(query, "action", act, sizeof(act));
        uint32_t uid = us[0] ? (uint32_t)strtoul(us, nullptr, 10) : 0u;
        const int n = ArkWebSbCastSkill(uid, uids, act, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/unit_act"))
    {
        char us[24] = { 0 }, act[24] = { 0 };
        if (!GetParam(body, "uid", us, sizeof(us)))       GetParam(query, "uid", us, sizeof(us));
        if (!GetParam(body, "action", act, sizeof(act)))  GetParam(query, "action", act, sizeof(act));
        uint32_t uid = us[0] ? (uint32_t)strtoul(us, nullptr, 10) : 0u;
        const int n = ArkWebSbUnitAction(uid, act, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/cw_state"))
    {
        const int n = ArkWebSbCwStateJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/cw_plan"))
    {
        char *routesBuf = (char *)malloc(16384);
        char *wavesBuf  = (char *)malloc(98304);
        if (!routesBuf || !wavesBuf)
        {
            free(routesBuf); free(wavesBuf);
            Respond(s, "500 Internal Server Error", "application/json; charset=utf-8", "{\"ok\":0}", 8);
            return;
        }
        routesBuf[0] = 0; wavesBuf[0] = 0;
        GetParam(body, "routes", routesBuf, 16384);
        GetParam(body, "waves",  wavesBuf,  98304);
        char bo[8] = { 0 }, lp[8] = { 0 }, st[8] = { 0 };
        if (!GetParam(body, "blockOrig", bo, sizeof(bo))) GetParam(query, "blockOrig", bo, sizeof(bo));
        if (!GetParam(body, "loop", lp, sizeof(lp)))      GetParam(query, "loop", lp, sizeof(lp));
        if (!GetParam(body, "start", st, sizeof(st)))     GetParam(query, "start", st, sizeof(st));
        const int n = ArkWebSbCwPlan(routesBuf, wavesBuf,
                                     bo[0] ? atoi(bo) : -1,
                                     lp[0] ? atoi(lp) : -1,
                                     st[0] ? atoi(st) : 0,
                                     big, WEB_JSON_MAX);
        free(routesBuf);
        free(wavesBuf);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/cw_ctrl"))
    {
        char act[24] = { 0 }, ent[256] = { 0 }, rt[512] = { 0 };
        if (!GetParam(body, "action", act, sizeof(act))) GetParam(query, "action", act, sizeof(act));
        if (!GetParam(body, "entry", ent, sizeof(ent)))  GetParam(query, "entry", ent, sizeof(ent));
        if (!GetParam(body, "route", rt, sizeof(rt)))    GetParam(query, "route", rt, sizeof(rt));
        const int n = ArkWebSbCwCtrl(act, ent, rt, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }

    // 卫戍协议普通关测试（盟约/回合出怪数值）& 卫戍空降带特质/精锐
    if (!strcmp(path, "/api/sb/ac_catalog"))
    {
        const int n = ArkWebAcCatalogJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/ac_norm_state"))
    {
        const int n = ArkWebAcNormalStateJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/ac_norm_cfg"))
    {
        char ons[12] = { 0 }, shs[12] = { 0 };
        char *bBuf = (char *)malloc(8192);
        if (!bBuf) { RespondText(s, "500 Internal Server Error", "oom"); return; }
        bBuf[0] = 0;
        if (!GetParam(body, "on", ons, sizeof(ons)))           GetParam(query, "on", ons, sizeof(ons));
        if (!GetParam(body, "shareAll", shs, sizeof(shs)))     GetParam(query, "shareAll", shs, sizeof(shs));
        bool hasBonds = GetParam(body, "bonds", bBuf, 8192) || GetParam(query, "bonds", bBuf, 8192);
        const int n = ArkWebAcNormalCfg(ons[0] ? atoi(ons) : -1,
                                        shs[0] ? atoi(shs) : -1,
                                        hasBonds ? bBuf : nullptr,
                                        big, WEB_JSON_MAX);
        free(bBuf);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/ac_round_enemies"))
    {
        char mid[64] = { 0 }, lid[96] = { 0 }, et[32] = { 0 };
        char rs[16] = { 0 }, ps[16] = { 0 }, ns[16] = { 0 }, es[16] = { 0 };
        if (!GetParam(query, "modeId", mid, sizeof(mid)))       GetParam(body, "modeId", mid, sizeof(mid));
        if (!GetParam(query, "round", rs, sizeof(rs)))          GetParam(body, "round", rs, sizeof(rs));
        if (!GetParam(query, "levelId", lid, sizeof(lid)))      GetParam(body, "levelId", lid, sizeof(lid));
        if (!GetParam(query, "enemyType", et, sizeof(et)))      GetParam(body, "enemyType", et, sizeof(et));
        if (!GetParam(query, "packIdx", ps, sizeof(ps)))        GetParam(body, "packIdx", ps, sizeof(ps));
        if (!GetParam(query, "normIdx", ns, sizeof(ns)))        GetParam(body, "normIdx", ns, sizeof(ns));
        if (!GetParam(query, "eliteIdx", es, sizeof(es)))       GetParam(body, "eliteIdx", es, sizeof(es));
        const int rNum = rs[0] ? atoi(rs) : 0;
        const int pIdx = ps[0] ? atoi(ps) : 0;
        const int nIdx = ns[0] ? atoi(ns) : 0;
        const int eIdx = es[0] ? atoi(es) : 0;
        const int n = ArkWebAcRoundEnemiesJson(mid, rNum, lid, et, pIdx, nIdx, eIdx, big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/sb/ac_airdrop"))
    {
        char cid[64] = { 0 };
        if (!GetParam(body, "chessId", cid, sizeof(cid))) GetParam(query, "chessId", cid, sizeof(cid));
        auto optInt = [&](const char *k, int def) {
            char v[24] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : def;
        };
        const int n = ArkWebAcAirdrop(cid,
                                      optInt("golden", 0),
                                      optInt("trait", 1),
                                      optInt("maxStat", 0),
                                      optInt("row", 0),
                                      optInt("col", 0),
                                      optInt("dir", 1),
                                      optInt("team", 0),
                                      big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }

    // 干员模组查询（UniEquipDB）
    if (!strcmp(path, "/api/equips"))
    {
        char ch[48] = { 0 };
        if (!GetParam(query, "char", ch, sizeof(ch))) GetParam(body, "char", ch, sizeof(ch));
        if (!ch[0]) { RespondText(s, "400 Bad Request", "missing char"); return; }
        const int n = ArkWebGraftCharEquipsJson(ch, big, WEB_JSON_MAX, 5000);
        if (n <= 0) { RespondText(s, "504 Gateway Timeout", "timeout"); return; }
        RespondJson(s, big);
        return;
    }

    // 技能缝合（graft_lab）
    if (!strcmp(path, "/api/graft/state"))
    {
        const int n = ArkWebGraftStateJson(big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }
    if (!strcmp(path, "/api/graft/char_meta"))
    {
        char ch[48] = { 0 };
        if (!GetParam(query, "char", ch, sizeof(ch))) GetParam(body, "char", ch, sizeof(ch));
        if (!ch[0]) { RespondText(s, "400 Bad Request", "missing char"); return; }
        const int n = ArkWebGraftCharMetaJson(ch, big, WEB_JSON_MAX, 5000);
        if (n <= 0) { RespondText(s, "504 Gateway Timeout", "timeout"); return; }
        RespondJson(s, big);
        return;
    }
    if (!strcmp(path, "/api/graft/skill_cfg"))
    {
        auto optInt = [&](const char *k, int def) -> int {
            char v[16] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : def;
        };
        char act[16] = { 0 }, tgt[48] = { 0 }, src[48] = { 0 }, sid[64] = { 0 };
        if (!GetParam(body, "action", act, sizeof(act)))   GetParam(query, "action", act, sizeof(act));
        if (!GetParam(body, "target", tgt, sizeof(tgt)))   GetParam(query, "target", tgt, sizeof(tgt));
        if (!GetParam(body, "src", src, sizeof(src)))      GetParam(query, "src", src, sizeof(src));
        if (!GetParam(body, "skillId", sid, sizeof(sid)))  GetParam(query, "skillId", sid, sizeof(sid));
        const int n = ArkWebGraftSkillCfg(optInt("on", -1), act, tgt, src, optInt("skillIdx", 0), sid,
                                          optInt("lvl", 10), optInt("infDur", 0), optInt("idx", -1),
                                          big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }

    if (!strcmp(path, "/api/graft/equip_cfg"))
    {
        auto optInt = [&](const char *k, int def) -> int {
            char v[16] = { 0 };
            if (!GetParam(body, k, v, sizeof(v))) GetParam(query, k, v, sizeof(v));
            return v[0] ? atoi(v) : def;
        };
        char act[16] = { 0 }, tgt[48] = { 0 }, eq[64] = { 0 }, own[48] = { 0 };
        if (!GetParam(body, "action", act, sizeof(act)))   GetParam(query, "action", act, sizeof(act));
        if (!GetParam(body, "target", tgt, sizeof(tgt)))   GetParam(query, "target", tgt, sizeof(tgt));
        if (!GetParam(body, "equipId", eq, sizeof(eq)))    GetParam(query, "equipId", eq, sizeof(eq));
        if (!GetParam(body, "owner", own, sizeof(own)))    GetParam(query, "owner", own, sizeof(own));
        const int n = ArkWebGraftEquipCfg(optInt("on", -1), act, tgt, eq,
                                          optInt("lv", 3), own, optInt("idx", -1),
                                          big, WEB_JSON_MAX);
        Respond(s, "200 OK", "application/json; charset=utf-8", big, n > 0 ? n : 0);
        return;
    }

    RespondText(s, "404 Not Found", "no such route");
}

// ---------------------------------------------------------------- 连接线程
static DWORD WINAPI WebConnThread(LPVOID param)
{
    SOCKET c = (SOCKET)(ULONG_PTR)param;
    DWORD tv = 4000;
    g_ws.setopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    g_ws.setopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));

    const int cap = WEB_REQ_MAX + WEB_BODY_MAX;
    char *buf = (char *)malloc(cap);
    char *big = (char *)malloc(WEB_JSON_MAX);
    if (!buf || !big) { free(buf); free(big); g_ws.close(c); return 0; }

    int len = 0, hdrEnd = -1;
    while (len < cap - 1)
    {
        int r = g_ws.recv(c, buf + len, cap - 1 - len, 0);
        if (r <= 0) break;
        len += r;
        buf[len] = 0;
        hdrEnd = HttpFindHeaderEnd(buf, len);
        if (hdrEnd >= 0) break;
    }
    if (hdrEnd > 0)
    {
        int contentLen = 0;
        for (int i = 0; i + 15 < hdrEnd; ++i)
        {
            if (i == 0 || buf[i - 1] == '\n')
            {
                if (_strnicmp(buf + i, "Content-Length:", 15) == 0)
                {
                    contentLen = atoi(buf + i + 15);
                    break;
                }
            }
        }
        if (contentLen > 0)
        {
            int want = hdrEnd + contentLen;
            if (want > cap - 1) want = cap - 1;
            while (len < want)
            {
                int r = g_ws.recv(c, buf + len, want - len, 0);
                if (r <= 0) break;
                len += r;
            }
        }
    }
    buf[len] = 0;

    char method[8] = { 0 }, path[256] = { 0 }, query[512] = { 0 };
    sscanf(buf, "%7s %255s", method, path);
    char *qm = strchr(path, '?');
    if (qm) { snprintf(query, sizeof(query), "%s", qm + 1); *qm = 0; }
    const char *hp = strstr(buf, "\r\n\r\n");
    const char *body = hp ? (hp + 4) : "";

    HandleRequest(c, method, path, query, body, big);

    free(buf);
    free(big);
    g_ws.close(c);
    return 0;
}

// ---------------------------------------------------------------- 服务线程
static DWORD WINAPI WebServerThread(LPVOID)
{
    if (!WsLoad()) return 0;
    WSADATA wsa;
    if (g_ws.startup(MAKEWORD(2, 2), &wsa) != 0) { Log("[web] WSAStartup failed"); return 0; }

    g_webListen = g_ws.sock(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_webListen == INVALID_SOCKET) { Log("[web] socket failed"); return 0; }

    BOOL excl = TRUE;
    g_ws.setopt(g_webListen, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof(excl));

    sockaddr_in addr = { 0 };
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = 0;
    BOOL bound = FALSE;
    const int pref = PortReadPref((int)g_webPort);
    InterlockedExchange(&g_webPort, pref);

    // 先死守同一个端口：旧实例的 socket 关闭有延迟，重试几次就能拿回来
    for (int r = 0; r < 15 && !bound; ++r)
    {
        addr.sin_port = BSwap16((unsigned short)pref);
        if (g_ws.bind(g_webListen, (sockaddr *)&addr, sizeof(addr)) != SOCKET_ERROR) { bound = TRUE; break; }
        Sleep(200);
    }
    if (!bound) Log("[web] 首选端口 %d 一直占用，开始顺延", pref);

    for (int i = 1; i < 100 && !bound; ++i)
    {
        addr.sin_port = BSwap16((unsigned short)(pref + i));
        if (g_ws.bind(g_webListen, (sockaddr *)&addr, sizeof(addr)) != SOCKET_ERROR) { bound = TRUE; InterlockedExchange(&g_webPort, pref + i); }
    }
    if (!bound)
    {
        Log("[web] %d~%d 全被占用，控制台未启动", pref, pref + 99);
        g_ws.close(g_webListen);
        g_webListen = INVALID_SOCKET;
        return 0;
    }
    g_ws.listen(g_webListen, 16);
    PortWritePref((int)g_webPort);
    Log("[web] 控制台已启动：http://127.0.0.1:%d（已固定，下次仍用这个）", (int)g_webPort);

    for (;;)
    {
        if (InterlockedCompareExchange(&g_webStop, 1, 1) == 1) break;
        SOCKET c = g_ws.accept(g_webListen, nullptr, nullptr);
        if (c == INVALID_SOCKET) { Sleep(50); continue; }
        DWORD tid = 0;
        HANDLE h = CreateThread(nullptr, 0, WebConnThread, (LPVOID)(ULONG_PTR)c, 0, &tid);
        if (h) CloseHandle(h);
        else g_ws.close(c);
    }
    return 0;
}

void ArkWebStop()
{
    InterlockedExchange(&g_webStop, 1);
    if (g_webListen != INVALID_SOCKET && g_ws.close)
    {
        g_ws.close(g_webListen);
        g_webListen = INVALID_SOCKET;
    }
    InterlockedExchange(&g_webStarted, 0);
    InterlockedExchange(&g_webPort, WEB_DEFAULT_PORT);
    Log("[web] 已停止，端口释放");
}

void ArkWebStart(int port)
{
    if (InterlockedCompareExchange(&g_webStarted, 1, 0) != 0) return;
    if (port > 0) InterlockedExchange(&g_webPort, port);
    InterlockedExchange(&g_webStop, 0);
    DWORD tid = 0;
    HANDLE h = CreateThread(nullptr, 0, WebServerThread, nullptr, 0, &tid);
    if (h) CloseHandle(h);
    Log("[web] 线程已拉起，端口 %d", (int)g_webPort);
}
