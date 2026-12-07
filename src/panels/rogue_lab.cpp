// panels/rogue_lab.cpp — 集成战略（肉鸽）独立功能：全 6 期藏品自由注入 + 资源叠层自定义
// ============================================================================
// 原理与约束（遵循手动映射 DLL 规范：无 STL / 无异常 / 无函数内运行期 static / 零 .tls）：
//   1) 仅当进入集成战略关卡调用 RoguelikeBattleManager.Init 时注入：
//      · 常规主线 / 活动 / 保全 / 卫戍协议绝不走 RoguelikeBattleManager，天然 100% 隔离。
//      · 通过替换进战副本 RoguelikeInput.relicBuffs(List<BattleRoguelikeRelicBuff>)
//        注入用户自选的 RoguelikeGameRelicData + 自定义层数，并在 orig_Init 后立即还原。
//      · 资源滑块直接改写 RoguelikeInput.meta.gold / input.shield / meta.fragmentCount：
//        orig_Init 用它们计算“金酒之杯”等成长藏品层数后，立即把 input.shield 还原为原值，
//        确保不改变关卡真实目标点护盾与局外背包资源。
//   2) 目录加载：从 RoguelikeTopicDB -> RoguelikeTopicTable 读取全 6 期主题及每期详情里的
//      relics / items 字典，识别 RARITY、CURSE 及“随源石锭/护盾/思绪成长”标签，按需/预加载缓存。
//   3) 持久化：保存至 arktools.ini [RoguelikeRelics] 节，仅局部更新该节，不动其它节。
// ============================================================================
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>

#include "il2cpp/il2cpp_runtime.h"
#include "core/log.h"
#include "core/reflect.h"
#include "core/gcobj.h"
#include "hook/il2cpp_hook.h"
#include "mod_config.h"
#include "panels/rogue_lab.h"

/*@NSALIAS@*/namespace ir = il2cpp::runtime;

// ---------------------------------------------------------------- 基础辅助
static bool RPlausible(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 7) == 0);
}

static bool RObjReadable(void *obj)
{
    if (!RPlausible(obj)) return false;
    void *klass = nullptr;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), obj, &klass, sizeof(klass), &got) ||
        got != sizeof(klass)) return false;
    if (!RPlausible(klass)) return false;
    void *vtable = nullptr;
    if (!ReadProcessMemory(GetCurrentProcess(), klass, &vtable, sizeof(vtable), &got) ||
        got != sizeof(vtable)) return false;
    return vtable != nullptr;
}

static void RTrim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

static bool REqNoCase(const char *a, const char *b)
{
    if (!a || !b) return false;
    return _stricmp(a, b) == 0;
}

static int RJsonEsc(char *dst, int cap, const char *src)
{
    if (!dst || cap <= 0) return 0;
    int o = 0;
    if (src)
    {
        for (const unsigned char *p = (const unsigned char *)src; *p && o + 6 < cap; ++p)
        {
            unsigned char c = *p;
            if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
            else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
            else if (c == '\r') { dst[o++] = '\\'; dst[o++] = 'r'; }
            else if (c == '\t') { dst[o++] = '\\'; dst[o++] = 't'; }
            else if (c < 0x20) { continue; }
            else dst[o++] = (char)c;
        }
    }
    dst[o] = 0;
    return o;
}

static void RCsToUtf8(Il2CppString *s, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!RObjReadable(s)) return;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_string_length || !api.il2cpp_string_chars) return;
    const int32_t len = api.il2cpp_string_length(s);
    const Il2CppChar *chars = api.il2cpp_string_chars(s);
    if (len <= 0 || !chars || len > 8192) return;
    int w = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)chars, len, out, cap - 1, nullptr, nullptr);
    if (w < 0) w = 0;
    if (w >= cap) w = cap - 1;
    out[w] = 0;
}

// 清洗富文本标签（如 <@ba.vup>、</>、<$ba.stun>）并按 UTF-8 边界安全截断
static void RStripRichTags(const char *src, char *dst, int cap, int maxChars)
{
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src || !src[0]) return;
    int o = 0;
    int chars = 0;
    bool inTag = false;
    bool lastSpace = false;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 5 < cap;)
    {
        unsigned char c = *p;
        if (c == '<') { inTag = true; ++p; continue; }
        if (inTag) { if (c == '>') inTag = false; ++p; continue; }
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ')
        {
            if (o > 0 && !lastSpace)
            {
                dst[o++] = ' ';
                ++chars;
                lastSpace = true;
            }
            ++p;
            if (maxChars > 0 && chars >= maxChars) break;
            continue;
        }
        lastSpace = false;
        int seqLen = 1;
        if ((c & 0xE0) == 0xC0) seqLen = 2;
        else if ((c & 0xF0) == 0xE0) seqLen = 3;
        else if ((c & 0xF8) == 0xF0) seqLen = 4;
        if (o + seqLen >= cap) break;
        bool ok = true;
        for (int k = 1; k < seqLen; ++k)
        {
            if ((p[k] & 0xC0) != 0x80) { ok = false; break; }
        }
        if (!ok) { ++p; continue; }
        for (int k = 0; k < seqLen; ++k) dst[o++] = (char)p[k];
        p += seqLen;
        ++chars;
        if (maxChars > 0 && chars >= maxChars) break;
    }
    while (o > 0 && dst[o - 1] == ' ') --o;
    dst[o] = 0;
}

static Il2CppClass *RFindClassEx(const char *fullName, const char *ns, const char *name)
{
    if (fullName)
    {
        if (const ArkClassEntry *e = ArkReflectFindClass(fullName))
            if (e->klass) return e->klass;
    }
    if (name)
    {
        if (const ArkClassEntry *e = ArkReflectFindClass(name))
            if (e->klass && (!ns || !e->ns || strcmp(e->ns, ns) == 0)) return e->klass;
    }
    Il2CppImage *img = ir::Image(MOD_MAIN_IMAGE);
    if (img && ns && name) return ir::ClassFromNS(img, ns, name);
    return nullptr;
}

static void *RReadSingleton(Il2CppClass *klass)
{
    Il2CppApi &api = ir::Api();
    if (!klass || !api.il2cpp_class_get_parent || !api.il2cpp_class_get_field_from_name ||
        !api.il2cpp_field_static_get_value)
        return nullptr;
    for (Il2CppClass *k = api.il2cpp_class_get_parent(klass); k; k = api.il2cpp_class_get_parent(k))
    {
        FieldInfo *f = api.il2cpp_class_get_field_from_name(k, "s_instance");
        if (f)
        {
            void *inst = nullptr;
            api.il2cpp_field_static_get_value(f, &inst);
            if (RObjReadable(inst)) return inst;
        }
    }
    return nullptr;
}

static MethodInfo *RFindNonGenericMethod(Il2CppClass *k, const char *name, int argc)
{
    Il2CppApi &api = ir::Api();
    if (!k || !name) return nullptr;
    if (!api.il2cpp_class_get_methods || !api.il2cpp_method_get_name || !api.il2cpp_method_get_param_count)
        return ir::ClassMethod(k, name, argc);
    for (Il2CppClass *c = k; c; c = api.il2cpp_class_get_parent ? api.il2cpp_class_get_parent(c) : nullptr)
    {
        void *it = nullptr;
        MethodInfo *m = nullptr;
        while ((m = api.il2cpp_class_get_methods(c, &it)) != nullptr)
        {
            const char *mn = api.il2cpp_method_get_name(m);
            if (!mn || strcmp(mn, name) != 0) continue;
            if (argc >= 0 && (int)api.il2cpp_method_get_param_count(m) != argc) continue;
            if (api.il2cpp_method_is_generic && api.il2cpp_method_is_generic(m)) continue;
            if (*(void **)m == nullptr) continue;
            return m;
        }
    }
    return nullptr;
}

static size_t RFieldOff(Il2CppClass *k, const char *name, size_t fallback)
{
    if (!k) return fallback;
    Il2CppClass *own = nullptr;
    FieldInfo *f = ArkReflectFindField(k, name, &own);
    if (!f || !ir::Api().il2cpp_field_get_offset) return fallback;
    return ir::Api().il2cpp_field_get_offset(f);
}

static bool RReadStrConstField(Il2CppClass *k, const char *name, char *out, int cap)
{
    if (!out || cap <= 0) return false;
    out[0] = 0;
    if (!k) return false;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_field_static_get_value) return false;
    Il2CppClass *own = nullptr;
    FieldInfo *f = ArkReflectFindField(k, name, &own);
    if (!f) return false;
    Il2CppString *s = nullptr;
    api.il2cpp_field_static_get_value(f, &s);
    if (RObjReadable(s))
    {
        RCsToUtf8(s, out, cap);
        return out[0] != 0;
    }
    return false;
}

// ---------------------------------------------------------------- 数据结构与全局状态
#define ROGUE_TOPIC_MAX  8
#define ROGUE_RULE_MAX   256
#define ROGUE_ITEM_MAX   1024

struct RogueTopicInfo
{
    char id[24];
    char name[64];
    int  sort;
};

struct RogueRelicMeta
{
    char relicId[64];
    char name[96];
    char desc[320];
    int  rarity;     // 0=NONE,1=BORN,2=NORMAL,3=RARE,4=SUPER_RARE
    int  isCurse;    // RoguelikeGameItemSubType.CURSE == 1
    int  resKind;    // 0=普通, 1=源石锭, 2=护盾, 3=思绪
    int  sortId;
};

struct RogueCatalog
{
    char           topicId[24];
    int            loaded;
    int            count;
    RogueRelicMeta *items;   // heap [ROGUE_ITEM_MAX]
};

struct RogueRule
{
    char topicId[24];
    char relicId[64];
    int  layer;
};

static CRITICAL_SECTION g_rogueCs;
static volatile LONG    g_csInit = 0;
static volatile LONG    g_iniLoaded = 0;

// 配置（与 UI 同步）
static volatile LONG g_rogueOn = 1;
static volatile LONG g_goldOn = 0;
static volatile LONG g_goldVal = 100;
static volatile LONG g_shieldOn = 0;
static volatile LONG g_shieldVal = 10;
static volatile LONG g_fragOn = 0;
static volatile LONG g_fragVal = 20;
static volatile LONG g_ignoreCond = 0;

static RogueRule     g_rules[ROGUE_RULE_MAX];
static volatile LONG g_ruleN = 0;

// 主题与目录缓存（仅写入时加 g_rogueCs）
static RogueTopicInfo g_topics[ROGUE_TOPIC_MAX];
static int            g_topicN = 0;
static volatile LONG  g_topicsLoaded = 0;
static RogueCatalog   g_catalogs[ROGUE_TOPIC_MAX];
static char           g_activeTopic[24] = { 0 };
static char           g_stackResKey[48] = "stack_res";
static char           g_goldKey[48]     = { 0 };
static char           g_shieldKey[48]   = { 0 };
static char           g_fragKey[48]     = { 0 };

// Web 同步加载队列（仅当某主题未缓存时通过 Worker 线程加载）
static volatile LONG  g_webJobPending = 0;
static char           g_webJobTopic[24] = { 0 };
static HANDLE         g_webJobEvent = nullptr;

// IL2CPP 句柄与偏移
static Il2CppClass *g_kTopicDb     = nullptr;
static Il2CppClass *g_kPlayerData  = nullptr;
static Il2CppClass *g_kRogueMgr    = nullptr;
static Il2CppClass *g_kRogueInput  = nullptr;
static Il2CppClass *g_kRogueMeta   = nullptr;
static Il2CppClass *g_kRelicList   = nullptr;   // List<BattleRoguelikeRelicBuff>

static size_t g_offTableTopics     = 0x10;
static size_t g_offTableDetails    = 0x20;
static size_t g_offBasicId         = 0x10;
static size_t g_offBasicName       = 0x18;
static size_t g_offBasicSort       = 0x30;
static size_t g_offDetailRelics    = 0xC0;
static size_t g_offDetailItems     = 0x158;
static size_t g_offRelicDataId     = 0x10;
static size_t g_offRelicDataBuffs  = 0x18;
static size_t g_offBuffKey         = 0x10;
static size_t g_offBuffBb          = 0x18;
static size_t g_offItemName        = 0x18;
static size_t g_offItemUsage       = 0x28;
static size_t g_offItemSubType     = 0x4C;
static size_t g_offItemRarity      = 0x50;
static size_t g_offItemSortId      = 0x54;
static size_t g_offItemShortUsage  = 0x70;

static size_t g_offInRelicBuffs    = 0x18;
static size_t g_offInShield        = 0x30;
static size_t g_offInMetaTopicId   = 0x38;
static size_t g_offInMetaGold      = 0x40;
static size_t g_offInMetaFrag      = 0x94;

static size_t g_offPdData          = 0x20;
static size_t g_offPdmRlv2         = 0x128;
static size_t g_offRlv2Current     = 0x10;
static size_t g_offCurPlayer       = 0x10;
static size_t g_offCurGame         = 0x28;
static size_t g_offCurState        = 0x10;
static size_t g_offGameTheme       = 0x18;

static void *g_origRogueInit       = nullptr;
static void *g_origRelicVerify     = nullptr;
static MethodInfo *g_mGetGoldKey   = nullptr;
static MethodInfo *g_mGetShieldKey = nullptr;

// ---------------------------------------------------------------- 锁与 INI
static void EnsureCs()
{
    if (InterlockedCompareExchange(&g_csInit, 1, 0) == 0)
        InitializeCriticalSection(&g_rogueCs);
}

static void RogueLock()   { EnsureCs(); EnterCriticalSection(&g_rogueCs); }
static void RogueUnlock() { LeaveCriticalSection(&g_rogueCs); }

static void RogueIniWriteSection(const char *section, const char *body)
{
    if (!section || !section[0]) return;
    wchar_t wp[MAX_PATH] = { 0 };
    if (!ArkSettingsPathW(wp, MAX_PATH, L"arktools.ini")) return;

    char *keep = (char *)malloc(65536);
    if (!keep) return;
    keep[0] = 0;
    size_t ko = 0;
    bool skip = false;

    FILE *in = _wfopen(wp, L"rt");
    if (in)
    {
        char line[1024];
        while (fgets(line, sizeof(line), in))
        {
            const char *p = line;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == '[')
            {
                char nm[64] = { 0 };
                const char *e = strchr(p, ']');
                size_t n = (e && e > p + 1) ? (size_t)(e - p - 1) : 0;
                if (n >= sizeof(nm)) n = sizeof(nm) - 1;
                if (n) memcpy(nm, p + 1, n);
                skip = !strcmp(nm, section);
                if (skip) continue;
            }
            if (skip) continue;
            const size_t ln = strlen(line);
            if (ko + ln + 1 < 65536) { memcpy(keep + ko, line, ln); ko += ln; keep[ko] = 0; }
        }
        fclose(in);
    }
    FILE *out = _wfopen(wp, L"wt");
    if (out)
    {
        if (ko)
        {
            fwrite(keep, 1, ko, out);
            if (keep[ko - 1] != '\n') fputc('\n', out);
        }
        fprintf(out, "[%s]\r\n", section);
        if (body && body[0]) fputs(body, out);
        fclose(out);
    }
    free(keep);
}

// 调用者须已持有 g_rogueCs
static void RogueSaveIniLocked()
{
    char *body = (char *)malloc(32768);
    if (!body) return;
    size_t o = 0;
    o += (size_t)snprintf(body + o, 32768 - o,
                          "; ArkTools 集成战略（肉鸽）藏品注入与资源叠层（仅对集成战略生效）\r\n");
    o += (size_t)snprintf(body + o, 32768 - o, "enable=%d\r\n", g_rogueOn ? 1 : 0);
    o += (size_t)snprintf(body + o, 32768 - o, "goldOn=%d\r\n", g_goldOn ? 1 : 0);
    o += (size_t)snprintf(body + o, 32768 - o, "goldVal=%d\r\n", (int)g_goldVal);
    o += (size_t)snprintf(body + o, 32768 - o, "shieldOn=%d\r\n", g_shieldOn ? 1 : 0);
    o += (size_t)snprintf(body + o, 32768 - o, "shieldVal=%d\r\n", (int)g_shieldVal);
    o += (size_t)snprintf(body + o, 32768 - o, "fragOn=%d\r\n", g_fragOn ? 1 : 0);
    o += (size_t)snprintf(body + o, 32768 - o, "fragVal=%d\r\n", (int)g_fragVal);
    o += (size_t)snprintf(body + o, 32768 - o, "ignoreCond=%d\r\n", g_ignoreCond ? 1 : 0);
    const LONG n = g_ruleN;
    for (LONG i = 0; i < n && o + 160 < 32768; ++i)
    {
        if (!g_rules[i].topicId[0] || !g_rules[i].relicId[0]) continue;
        o += (size_t)snprintf(body + o, 32768 - o, "rule%d=%s|%s|%d\r\n",
                              (int)i, g_rules[i].topicId, g_rules[i].relicId, g_rules[i].layer);
    }
    RogueIniWriteSection("RoguelikeRelics", body);
    free(body);
}

static void RogueLoadIni()
{
    RogueLock();
    if (InterlockedCompareExchange(&g_iniLoaded, 1, 0) != 0)
    {
        RogueUnlock();
        return;
    }
    InterlockedExchange(&g_ruleN, 0);

    wchar_t path[MAX_PATH] = { 0 };
    if (ArkSettingsPathW(path, MAX_PATH, L"arktools.ini"))
    {
        FILE *f = _wfopen(path, L"rt");
        if (f)
        {
            char sect[64] = { 0 };
            char line[512];
            while (fgets(line, sizeof(line), f))
            {
                char *p = line;
                while (*p == ' ' || *p == '\t') ++p;
                if (*p == 0 || *p == '\r' || *p == '\n' || *p == ';' || *p == '#') continue;
                if (*p == '[')
                {
                    char *close = strchr(p, ']');
                    const size_t n = close ? (size_t)(close - p - 1) : 0;
                    if (n > 0 && n < sizeof(sect)) { memcpy(sect, p + 1, n); sect[n] = 0; }
                    else sect[0] = 0;
                    continue;
                }
                if (!REqNoCase(sect, "RoguelikeRelics")) continue;
                char *eq = strchr(p, '=');
                if (!eq) continue;
                *eq = 0;
                char *k = p, *v = eq + 1;
                RTrim(k); RTrim(v);
                if (!k[0] || !v[0]) continue;
                if (REqNoCase(k, "enable"))          { InterlockedExchange(&g_rogueOn, atoi(v) != 0 ? 1 : 0); continue; }
                if (REqNoCase(k, "goldOn"))          { InterlockedExchange(&g_goldOn, atoi(v) != 0 ? 1 : 0); continue; }
                if (REqNoCase(k, "goldVal"))         { int x = atoi(v); if (x < 0) x = 0; if (x > 99999) x = 99999; InterlockedExchange(&g_goldVal, x); continue; }
                if (REqNoCase(k, "shieldOn"))        { InterlockedExchange(&g_shieldOn, atoi(v) != 0 ? 1 : 0); continue; }
                if (REqNoCase(k, "shieldVal"))       { int x = atoi(v); if (x < 0) x = 0; if (x > 999) x = 999; InterlockedExchange(&g_shieldVal, x); continue; }
                if (REqNoCase(k, "fragOn"))          { InterlockedExchange(&g_fragOn, atoi(v) != 0 ? 1 : 0); continue; }
                if (REqNoCase(k, "fragVal"))         { int x = atoi(v); if (x < 0) x = 0; if (x > 999) x = 999; InterlockedExchange(&g_fragVal, x); continue; }
                if (REqNoCase(k, "ignoreCond"))      { InterlockedExchange(&g_ignoreCond, atoi(v) != 0 ? 1 : 0); continue; }
                if (strncmp(k, "rule", 4) == 0 && g_ruleN < ROGUE_RULE_MAX)
                {
                    char *b1 = strchr(v, '|');
                    if (!b1) continue;
                    char *b2 = strchr(b1 + 1, '|');
                    if (!b2) continue;
                    *b1 = 0; *b2 = 0;
                    RTrim(v); RTrim(b1 + 1); RTrim(b2 + 1);
                    if (!v[0] || !b1[1]) continue;
                    int lay = atoi(b2 + 1);
                    if (lay < 1) lay = 1;
                    if (lay > 99) lay = 99;
                    RogueRule &r = g_rules[g_ruleN++];
                    snprintf(r.topicId, sizeof(r.topicId), "%s", v);
                    snprintf(r.relicId, sizeof(r.relicId), "%s", b1 + 1);
                    r.layer = lay;
                }
            }
            fclose(f);
        }
    }
    RogueUnlock();
    Log("[rogue] INI 已加载（enable=%ld 规则=%ld 锭=%ld/%ld 盾=%ld/%ld 思绪=%ld/%ld 破限=%ld）",
        g_rogueOn, g_ruleN, g_goldOn, g_goldVal, g_shieldOn, g_shieldVal, g_fragOn, g_fragVal, g_ignoreCond);
}

// ---------------------------------------------------------------- Dictionary<string, T> & List<T> 遍历工具
typedef void (*RogueDictVisitor)(const char *keyUtf8, Il2CppString *keyStr, void *valObj, void *ud);

static int RogueDictIter(void *dict, int maxVisit, RogueDictVisitor cb, void *ud)
{
    if (!RObjReadable(dict) || !cb) return 0;
    Il2CppApi &api = ir::Api();
    Il2CppClass *dc = *(Il2CppClass **)dict;
    if (!RPlausible(dc)) return 0;

    Il2CppClass *own = nullptr;
    FieldInfo *fe = ArkReflectFindField(dc, "_entries", &own);
    if (!fe) fe = ArkReflectFindField(dc, "entries", &own);
    FieldInfo *fc = ArkReflectFindField(dc, "_count", &own);
    if (!fc) fc = ArkReflectFindField(dc, "count", &own);
    if (!fe || !fc || !api.il2cpp_field_get_offset) return 0;

    void *entries = nullptr;
    int32_t cnt = 0;
    memcpy(&entries, (const char *)dict + api.il2cpp_field_get_offset(fe), sizeof(entries));
    memcpy(&cnt, (const char *)dict + api.il2cpp_field_get_offset(fc), sizeof(cnt));
    if (!RObjReadable(entries) || cnt <= 0) return 0;

    const int32_t arrLen = *(const int32_t *)((const char *)entries + 0x18);
    if (arrLen <= 0 || arrLen > 16384) return 0;
    int limit = cnt;
    if (limit > arrLen) limit = arrLen;
    if (maxVisit > 0 && limit > maxVisit) limit = maxVisit;

    int stride = api.il2cpp_array_element_size ? (int)api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 24;
    if (stride < 16 || stride > 64) stride = 24;

    size_t offHash = 0x00, offKey = 0x08, offVal = 0x10;
    Il2CppClass *ek = api.il2cpp_class_get_element_class ? api.il2cpp_class_get_element_class(*(Il2CppClass **)entries) : nullptr;
    if (ek)
    {
        FieldInfo *fh = ArkReflectFindField(ek, "hashCode", &own);
        FieldInfo *fk = ArkReflectFindField(ek, "key", &own);
        FieldInfo *fv = ArkReflectFindField(ek, "value", &own);
        if (fh) { size_t o = api.il2cpp_field_get_offset(fh); offHash = (o >= 0x10) ? (o - 0x10) : o; }
        if (fk) { size_t o = api.il2cpp_field_get_offset(fk); offKey  = (o >= 0x10) ? (o - 0x10) : o; }
        if (fv) { size_t o = api.il2cpp_field_get_offset(fv); offVal  = (o >= 0x10) ? (o - 0x10) : o; }
    }

    int visited = 0;
    const char *base = (const char *)entries + 0x20;
    for (int i = 0; i < limit; ++i)
    {
        const char *ent = base + (size_t)i * (size_t)stride;
        int32_t hc = -1;
        memcpy(&hc, ent + offHash, sizeof(hc));
        if (hc < 0) continue;
        Il2CppString *ks = nullptr;
        void *val = nullptr;
        memcpy(&ks, ent + offKey, sizeof(ks));
        memcpy(&val, ent + offVal, sizeof(val));
        if (!RObjReadable(ks)) continue;
        char kbuf[96] = { 0 };
        RCsToUtf8(ks, kbuf, sizeof(kbuf));
        if (!kbuf[0]) continue;
        cb(kbuf, ks, val, ud);
        ++visited;
    }
    return visited;
}

static void *RogueDictFindByKey(void *dict, const char *targetKey)
{
    if (!RObjReadable(dict) || !targetKey || !targetKey[0]) return nullptr;
    struct FindCtx { const char *tgt; void *found; };
    FindCtx ctx = { targetKey, nullptr };
    auto vis = [](const char *k, Il2CppString *, void *v, void *ud) {
        FindCtx *c = (FindCtx *)ud;
        if (!c->found && strcmp(k, c->tgt) == 0) c->found = v;
    };
    RogueDictIter(dict, 0, vis, &ctx);
    return ctx.found;
}

// ---------------------------------------------------------------- RoguelikeTopicTable 读取与目录构建
static void *GetTopicTable()
{
    if (!g_kTopicDb)
        g_kTopicDb = RFindClassEx("Torappu.RoguelikeTopicDB", "Torappu", "RoguelikeTopicDB");
    if (!g_kTopicDb) return nullptr;
    void *db = RReadSingleton(g_kTopicDb);
    if (!RObjReadable(db)) return nullptr;

    // 检查 ConstTable.m_data（反射优先）或调用 get_instData
    Il2CppClass *own = nullptr;
    FieldInfo *fm = ArkReflectFindField(g_kTopicDb, "m_data", &own);
    if (fm && ir::Api().il2cpp_field_get_offset)
    {
        void *tbl = *(void **)((const char *)db + ir::Api().il2cpp_field_get_offset(fm));
        if (RObjReadable(tbl)) return tbl;
    }
    MethodInfo *mInst = RFindNonGenericMethod(g_kTopicDb, "get_instData", 0);
    if (mInst)
    {
        Il2CppObject *res = ir::Invoke(mInst, db, nullptr);
        if (RObjReadable(res)) return res;
    }
    return nullptr;
}

static int DetectBuffResKind(void *relicData, const char *usageUtf8)
{
    // 1) 从 relicData.buffs -> Blackboard DataPair 中查 RELIC_BUFF_STACK_RES_KEY
    if (RObjReadable(relicData))
    {
        void *buffs = *(void **)((const char *)relicData + g_offRelicDataBuffs);
        if (RObjReadable(buffs))
        {
            Il2CppApi &api = ir::Api();
            Il2CppClass *kl = *(Il2CppClass **)buffs;
            Il2CppClass *own = nullptr;
            FieldInfo *fi = ArkReflectFindField(kl, "_items", &own);
            FieldInfo *fs = ArkReflectFindField(kl, "_size", &own);
            if (fi && fs && api.il2cpp_field_get_offset)
            {
                void *arr = *(void **)((const char *)buffs + api.il2cpp_field_get_offset(fi));
                int32_t sz = *(const int32_t *)((const char *)buffs + api.il2cpp_field_get_offset(fs));
                if (RObjReadable(arr) && sz > 0 && sz <= 32)
                {
                    int32_t arrLen = *(const int32_t *)((const char *)arr + 0x18);
                    if (sz > arrLen) sz = arrLen;
                    for (int bi = 0; bi < sz; ++bi)
                    {
                        void *buff = *(void **)((const char *)arr + 0x20 + (size_t)bi * 8);
                        if (!RObjReadable(buff)) continue;
                        void *bb = *(void **)((const char *)buff + g_offBuffBb);
                        if (!RObjReadable(bb)) continue;

                        Il2CppClass *kbb = *(Il2CppClass **)bb;
                        FieldInfo *bfi = ArkReflectFindField(kbb, "_items", &own);
                        FieldInfo *bfs = ArkReflectFindField(kbb, "_size", &own);
                        if (!bfi || !bfs) continue;
                        void *barr = *(void **)((const char *)bb + api.il2cpp_field_get_offset(bfi));
                        int32_t bsz = *(const int32_t *)((const char *)bb + api.il2cpp_field_get_offset(bfs));
                        if (!RObjReadable(barr) || bsz <= 0 || bsz > 64) continue;
                        int32_t bLen = *(const int32_t *)((const char *)barr + 0x18);
                        if (bsz > bLen) bsz = bLen;

                        int bStride = api.il2cpp_array_element_size ? (int)api.il2cpp_array_element_size(*(Il2CppClass **)barr) : 24;
                        if (bStride < 16 || bStride > 64) bStride = 24;
                        size_t oKey = 0x00, oValStr = 0x10;
                        Il2CppClass *pek = api.il2cpp_class_get_element_class ? api.il2cpp_class_get_element_class(*(Il2CppClass **)barr) : nullptr;
                        if (pek)
                        {
                            FieldInfo *pfk = ArkReflectFindField(pek, "key", &own);
                            FieldInfo *pfv = ArkReflectFindField(pek, "valueStr", &own);
                            if (pfk) { size_t o = api.il2cpp_field_get_offset(pfk); oKey = (o >= 0x10) ? (o - 0x10) : o; }
                            if (pfv) { size_t o = api.il2cpp_field_get_offset(pfv); oValStr = (o >= 0x10) ? (o - 0x10) : o; }
                        }

                        for (int pi = 0; pi < bsz; ++pi)
                        {
                            const char *slot = (const char *)barr + 0x20 + (size_t)pi * (size_t)bStride;
                            Il2CppString *pk = nullptr;
                            Il2CppString *pv = nullptr;
                            memcpy(&pk, slot + oKey, sizeof(pk));
                            memcpy(&pv, slot + oValStr, sizeof(pv));
                            if (!RObjReadable(pk) || !RObjReadable(pv)) continue;
                            char pkBuf[48] = { 0 }, pvBuf[64] = { 0 };
                            RCsToUtf8(pk, pkBuf, sizeof(pkBuf));
                            if (!pkBuf[0]) continue;
                            if ((g_stackResKey[0] && strcmp(pkBuf, g_stackResKey) == 0) ||
                                strstr(pkBuf, "stack_res") ||
                                strcmp(pkBuf, "res_type") == 0 ||
                                strcmp(pkBuf, "res") == 0)
                            {
                                RCsToUtf8(pv, pvBuf, sizeof(pvBuf));
                                if (!pvBuf[0]) continue;
                                if ((g_goldKey[0] && strcmp(pvBuf, g_goldKey) == 0) || strstr(pvBuf, "GOLD") || strstr(pvBuf, "gold"))
                                    return 1;
                                if ((g_shieldKey[0] && strcmp(pvBuf, g_shieldKey) == 0) || strstr(pvBuf, "SHIELD") || strstr(pvBuf, "shield"))
                                    return 2;
                                if ((g_fragKey[0] && strcmp(pvBuf, g_fragKey) == 0) || strstr(pvBuf, "FRAGMENT") || strstr(pvBuf, "fragment"))
                                    return 3;
                            }
                        }
                    }
                }
            }
        }
    }
    // 2) 中文描述兜底匹配（如“每拥有5源石锭”、“每有1护盾”、“每拥有1思绪”）
    if (usageUtf8 && usageUtf8[0])
    {
        bool hasScale = strstr(usageUtf8, "\xE6\xAF\x8F\xE6\x8B\xA5\xE6\x9C\x89") != nullptr /* 每拥有 */ ||
                        strstr(usageUtf8, "\xE6\xAF\x8F\xE6\x8C\x81\xE6\x9C\x89") != nullptr /* 每持有 */ ||
                        strstr(usageUtf8, "\xE6\xAF\x8F\xE6\x9C\x89") != nullptr /* 每有 */ ||
                        strstr(usageUtf8, "\xE6\xA0\xB9\xE6\x8D\xAE") != nullptr /* 根据 */;
        if (hasScale)
        {
            if (strstr(usageUtf8, "\xE6\xBA\x90\xE7\x9F\xB3\xE9\x94\xAD")) return 1; /* 源石锭 */
            if (strstr(usageUtf8, "\xE6\x8A\xA4\xE7\x9B\xBE")) return 2;             /* 护盾 */
            if (strstr(usageUtf8, "\xE6\x80\x9D\xE7\xBB\xAA")) return 3;             /* 思绪 */
        }
    }
    return 0;
}

static int CmpTopicSort(const void *a, const void *b)
{
    const RogueTopicInfo *ta = (const RogueTopicInfo *)a;
    const RogueTopicInfo *tb = (const RogueTopicInfo *)b;
    if (ta->sort != tb->sort) return (ta->sort < tb->sort) ? -1 : 1;
    return strcmp(ta->id, tb->id);
}

static int CmpRelicSort(const void *a, const void *b)
{
    const RogueRelicMeta *ra = (const RogueRelicMeta *)a;
    const RogueRelicMeta *rb = (const RogueRelicMeta *)b;
    if (ra->sortId != rb->sortId) return (ra->sortId < rb->sortId) ? -1 : 1;
    return strcmp(ra->relicId, rb->relicId);
}

static int FindCatalogSlotLocked(const char *topicId)
{
    for (int i = 0; i < ROGUE_TOPIC_MAX; ++i)
    {
        if (g_catalogs[i].topicId[0] && strcmp(g_catalogs[i].topicId, topicId) == 0)
            return i;
    }
    for (int i = 0; i < ROGUE_TOPIC_MAX; ++i)
    {
        if (!g_catalogs[i].topicId[0])
            return i;
    }
    return -1;
}

static bool LoadTopicCatalogOnWorker(const char *topicId, void *tbl)
{
    if (!topicId || !topicId[0] || !RObjReadable(tbl)) return false;
    void *detailsDict = *(void **)((const char *)tbl + g_offTableDetails);
    void *detail = RogueDictFindByKey(detailsDict, topicId);
    if (!RObjReadable(detail)) return false;

    void *relicsDict = *(void **)((const char *)detail + g_offDetailRelics);
    void *itemsDict  = *(void **)((const char *)detail + g_offDetailItems);
    if (!RObjReadable(relicsDict)) return false;

    RogueRelicMeta *tmp = (RogueRelicMeta *)malloc(sizeof(RogueRelicMeta) * ROGUE_ITEM_MAX);
    if (!tmp) return false;
    int tmpN = 0;

    struct BuildCtx
    {
        void *itemsDict;
        RogueRelicMeta *arr;
        int *cnt;
    };
    BuildCtx ctx = { itemsDict, tmp, &tmpN };

    auto vis = [](const char *k, Il2CppString *, void *relicData, void *ud) {
        BuildCtx *c = (BuildCtx *)ud;
        if (*c->cnt >= ROGUE_ITEM_MAX || !RObjReadable(relicData)) return;
        // 仅收录包含至少一条有效 Buff 的战斗藏品
        void *buffs = *(void **)((const char *)relicData + g_offRelicDataBuffs);
        if (!RObjReadable(buffs)) return;
        Il2CppClass *kl = *(Il2CppClass **)buffs;
        Il2CppClass *own = nullptr;
        FieldInfo *fs = ArkReflectFindField(kl, "_size", &own);
        int32_t bCnt = fs ? *(const int32_t *)((const char *)buffs + ir::Api().il2cpp_field_get_offset(fs)) : 1;
        if (bCnt <= 0) return;

        RogueRelicMeta &m = c->arr[*c->cnt];
        memset(&m, 0, sizeof(m));
        snprintf(m.relicId, sizeof(m.relicId), "%s", k);
        snprintf(m.name, sizeof(m.name), "%s", k);

        char rawUsage[512] = { 0 };
        void *itemData = RObjReadable(c->itemsDict) ? RogueDictFindByKey(c->itemsDict, k) : nullptr;
        if (RObjReadable(itemData))
        {
            Il2CppString *sName  = *(Il2CppString **)((const char *)itemData + g_offItemName);
            Il2CppString *sShort = *(Il2CppString **)((const char *)itemData + g_offItemShortUsage);
            Il2CppString *sUse   = *(Il2CppString **)((const char *)itemData + g_offItemUsage);
            if (RObjReadable(sName))  RCsToUtf8(sName, m.name, sizeof(m.name));
            if (RObjReadable(sShort)) RCsToUtf8(sShort, rawUsage, sizeof(rawUsage));
            if (!rawUsage[0] && RObjReadable(sUse)) RCsToUtf8(sUse, rawUsage, sizeof(rawUsage));
            if (rawUsage[0]) RStripRichTags(rawUsage, m.desc, sizeof(m.desc), 110);

            int32_t sub = 0, rar = 0, sid = 0;
            memcpy(&sub, (const char *)itemData + g_offItemSubType, 4);
            memcpy(&rar, (const char *)itemData + g_offItemRarity, 4);
            memcpy(&sid, (const char *)itemData + g_offItemSortId, 4);
            m.isCurse = (sub == 1) ? 1 : 0;   // RoguelikeGameItemSubType.CURSE == 1
            m.rarity  = rar;
            m.sortId  = sid;
        }
        if (!m.name[0]) snprintf(m.name, sizeof(m.name), "%s", k);
        m.resKind = DetectBuffResKind(relicData, rawUsage);
        (*c->cnt)++;
    };

    RogueDictIter(relicsDict, 0, vis, &ctx);
    if (tmpN > 1) qsort(tmp, (size_t)tmpN, sizeof(RogueRelicMeta), CmpRelicSort);

    RogueLock();
    int slot = FindCatalogSlotLocked(topicId);
    if (slot >= 0)
    {
        snprintf(g_catalogs[slot].topicId, sizeof(g_catalogs[slot].topicId), "%s", topicId);
        if (g_catalogs[slot].items) free(g_catalogs[slot].items);
        g_catalogs[slot].items = tmp;
        g_catalogs[slot].count = tmpN;
        g_catalogs[slot].loaded = 1;
        tmp = nullptr;
    }
    RogueUnlock();
    if (tmp) free(tmp);

    Log("[rogue] 主题 %s 藏品目录已加载：%d 条", topicId, tmpN);
    return tmpN > 0;
}

static bool EnsureAllTopicsAndCatalogs()
{
    void *tbl = GetTopicTable();
    if (!RObjReadable(tbl)) return false;

    void *topicsDict = *(void **)((const char *)tbl + g_offTableTopics);
    if (!RObjReadable(topicsDict)) return false;

    RogueTopicInfo tmpT[ROGUE_TOPIC_MAX];
    int tmpN = 0;
    struct TopicCtx { RogueTopicInfo *arr; int *cnt; };
    TopicCtx ctx = { tmpT, &tmpN };
    auto visT = [](const char *k, Il2CppString *, void *basic, void *ud) {
        TopicCtx *c = (TopicCtx *)ud;
        if (*c->cnt >= ROGUE_TOPIC_MAX || !RObjReadable(basic)) return;
        RogueTopicInfo &t = c->arr[*c->cnt];
        memset(&t, 0, sizeof(t));
        snprintf(t.id, sizeof(t.id), "%s", k);
        Il2CppString *sName = *(Il2CppString **)((const char *)basic + g_offBasicName);
        if (RObjReadable(sName)) RCsToUtf8(sName, t.name, sizeof(t.name));
        if (!t.name[0]) snprintf(t.name, sizeof(t.name), "%s", k);
        memcpy(&t.sort, (const char *)basic + g_offBasicSort, 4);
        (*c->cnt)++;
    };
    RogueDictIter(topicsDict, ROGUE_TOPIC_MAX, visT, &ctx);
    if (tmpN <= 0) return false;

    qsort(tmpT, (size_t)tmpN, sizeof(RogueTopicInfo), CmpTopicSort);

    RogueLock();
    g_topicN = tmpN;
    for (int i = 0; i < tmpN; ++i) g_topics[i] = tmpT[i];
    RogueUnlock();

    for (int i = 0; i < tmpN; ++i)
    {
        bool already = false;
        RogueLock();
        for (int j = 0; j < ROGUE_TOPIC_MAX; ++j)
        {
            if (g_catalogs[j].loaded && strcmp(g_catalogs[j].topicId, tmpT[i].id) == 0)
            {
                already = true;
                break;
            }
        }
        RogueUnlock();
        if (!already) LoadTopicCatalogOnWorker(tmpT[i].id, tbl);
    }

    InterlockedExchange(&g_topicsLoaded, 1);
    return true;
}

static void RefreshActiveTopicOnWorker()
{
    char cur[24] = { 0 };
    if (!g_kPlayerData)
        g_kPlayerData = RFindClassEx("Torappu.PlayerData", "Torappu", "PlayerData");
    void *pd = g_kPlayerData ? RReadSingleton(g_kPlayerData) : nullptr;
    if (RObjReadable(pd))
    {
        void *pdata = *(void **)((const char *)pd + g_offPdData);
        if (RObjReadable(pdata))
        {
            void *rlv2 = *(void **)((const char *)pdata + g_offPdmRlv2);
            if (RObjReadable(rlv2))
            {
                void *current = *(void **)((const char *)rlv2 + g_offRlv2Current);
                if (RObjReadable(current))
                {
                    void *player = *(void **)((const char *)current + g_offCurPlayer);
                    void *game   = *(void **)((const char *)current + g_offCurGame);
                    if (RObjReadable(player) && RObjReadable(game))
                    {
                        int32_t state = 0;
                        memcpy(&state, (const char *)player + g_offCurState, 4);
                        if (state != 0)
                        {
                            Il2CppString *sTheme = *(Il2CppString **)((const char *)game + g_offGameTheme);
                            if (RObjReadable(sTheme)) RCsToUtf8(sTheme, cur, sizeof(cur));
                        }
                    }
                }
            }
        }
    }
    RogueLock();
    snprintf(g_activeTopic, sizeof(g_activeTopic), "%s", cur);
    RogueUnlock();
}

// ---------------------------------------------------------------- 集成战略战斗 Hook
static void *GetRelicListClass(void *origList)
{
    if (RObjReadable(origList)) return *(Il2CppClass **)origList;
    if (g_kRelicList) return g_kRelicList;
    if (!g_kRogueInput) return nullptr;
    Il2CppClass *own = nullptr;
    FieldInfo *fr = ArkReflectFindField(g_kRogueInput, "relicBuffs", &own);
    if (fr && ir::Api().il2cpp_field_get_type && ir::Api().il2cpp_class_from_type)
    {
        Il2CppType *ft = ir::Api().il2cpp_field_get_type(fr);
        if (ft) g_kRelicList = ir::Api().il2cpp_class_from_type(ft);
    }
    return g_kRelicList;
}

static void DetourRogueInit(void *self, void *input, void *playerData, void *levelData, void *output)
{
    using Fn = void (*)(void *, void *, void *, void *, void *);
    Fn orig = (Fn)g_origRogueInit;
    if (!orig) return;

    if (!g_rogueOn || !RObjReadable(input))
    {
        orig(self, input, playerData, levelData, output);
        return;
    }

    Il2CppString *topicStr = *(Il2CppString **)((const char *)input + g_offInMetaTopicId);
    char topicId[24] = { 0 };
    if (RObjReadable(topicStr)) RCsToUtf8(topicStr, topicId, sizeof(topicId));
    if (!topicId[0])
    {
        orig(self, input, playerData, levelData, output);
        return;
    }

    // 备份原状态
    void *origList = *(void **)((const char *)input + g_offInRelicBuffs);
    int32_t origGold = 0, origShield = 0, origFrag = 0;
    memcpy(&origGold,   (const char *)input + g_offInMetaGold, 4);
    memcpy(&origShield, (const char *)input + g_offInShield, 4);
    memcpy(&origFrag,   (const char *)input + g_offInMetaFrag, 4);

    // 应用资源伪造（goldVal/fragVal 在进战输入副本里，shieldVal 会在 orig 后立刻还原）
    int32_t simGold = origGold, simShield = origShield, simFrag = origFrag;
    if (g_goldOn)   { simGold   = (int32_t)g_goldVal;   memcpy((char *)input + g_offInMetaGold, &simGold, 4); }
    if (g_shieldOn) { simShield = (int32_t)g_shieldVal; memcpy((char *)input + g_offInShield,   &simShield, 4); }
    if (g_fragOn)   { simFrag   = (int32_t)g_fragVal;   memcpy((char *)input + g_offInMetaFrag, &simFrag, 4); }

    // 快照当前主题规则
    RogueRule localRules[ROGUE_RULE_MAX];
    int localN = 0;
    RogueLock();
    const LONG rn = g_ruleN;
    for (LONG i = 0; i < rn && localN < ROGUE_RULE_MAX; ++i)
    {
        if (strcmp(g_rules[i].topicId, topicId) == 0 && g_rules[i].relicId[0])
            localRules[localN++] = g_rules[i];
    }
    RogueUnlock();

    int injected = 0, skipped = 0;
    if (localN > 0)
    {
        void *tbl = GetTopicTable();
        void *detailsDict = RObjReadable(tbl) ? *(void **)((const char *)tbl + g_offTableDetails) : nullptr;
        void *detail = RObjReadable(detailsDict) ? RogueDictFindByKey(detailsDict, topicId) : nullptr;
        void *relicsDict = RObjReadable(detail) ? *(void **)((const char *)detail + g_offDetailRelics) : nullptr;
        Il2CppClass *kList = (Il2CppClass *)GetRelicListClass(origList);
        Il2CppApi &api = ir::Api();

        if (RObjReadable(relicsDict) && kList && api.il2cpp_object_new)
        {
            MethodInfo *mCtor = ir::ClassMethod(kList, ".ctor", 0);
            MethodInfo *mAdd  = ir::ClassMethod(kList, "Add", 1);
            Il2CppObject *newList = (mCtor && mAdd) ? api.il2cpp_object_new(kList) : nullptr;
            if (newList)
            {
                ir::Invoke(mCtor, newList, nullptr);

                struct BattleRelicPod { void *relicData; int32_t layer; int32_t pad; };
                static char existIds[256][64];
                int existN = 0;

                if (RObjReadable(origList))
                {
                    MethodInfo *mCnt  = ir::ClassMethod(kList, "get_Count", 0);
                    MethodInfo *mItem = ir::ClassMethod(kList, "get_Item", 1);
                    if (mCnt && mItem && api.il2cpp_object_unbox)
                    {
                        Il2CppObject *cntObj = ir::Invoke(mCnt, origList, nullptr);
                        int32_t cnt = cntObj ? ir::UnboxInt(cntObj) : 0;
                        for (int32_t i = 0; i < cnt; ++i)
                        {
                            int32_t idx = i;
                            void *ia[1] = { &idx };
                            Il2CppObject *boxed = ir::Invoke(mItem, origList, ia);
                            if (!boxed) continue;
                            void *raw = api.il2cpp_object_unbox(boxed);
                            if (!raw) continue;
                            BattleRelicPod pod;
                            memcpy(&pod, raw, sizeof(pod));
                            void *aa[1] = { &pod };
                            ir::Invoke(mAdd, newList, aa);
                            if (RObjReadable(pod.relicData) && existN < 256)
                            {
                                Il2CppString *sId = *(Il2CppString **)((const char *)pod.relicData + g_offRelicDataId);
                                if (RObjReadable(sId))
                                {
                                    RCsToUtf8(sId, existIds[existN], 64);
                                    if (existIds[existN][0]) ++existN;
                                }
                            }
                        }
                    }
                }

                for (int i = 0; i < localN; ++i)
                {
                    bool dup = false;
                    for (int e = 0; e < existN; ++e)
                    {
                        if (strcmp(existIds[e], localRules[i].relicId) == 0) { dup = true; break; }
                    }
                    if (dup) { ++skipped; continue; }
                    void *rd = RogueDictFindByKey(relicsDict, localRules[i].relicId);
                    if (!RObjReadable(rd)) continue;
                    BattleRelicPod pod;
                    pod.relicData = rd;
                    pod.layer = (localRules[i].layer > 0) ? localRules[i].layer : 1;
                    pod.pad = 0;
                    void *aa[1] = { &pod };
                    ir::Invoke(mAdd, newList, aa);
                    ++injected;
                }

                *(void **)((const char *)input + g_offInRelicBuffs) = newList;
            }
        }
    }

    orig(self, input, playerData, levelData, output);

    // 还原 relicBuffs 指针与真实护盾（确保仅护盾叠层藏品生效，不篡改目标点护盾条）
    *(void **)((const char *)input + g_offInRelicBuffs) = origList;
    memcpy((char *)input + g_offInShield, &origShield, 4);

    Log("[rogue] 进战注入 topic=%s 注入=%d(跳过已有=%d) 锭=%d->%d 盾=%d(模拟=%d) 思绪=%d->%d 破限=%ld",
        topicId, injected, skipped, (int)origGold, (int)simGold, (int)origShield, (int)simShield,
        (int)origFrag, (int)simFrag, g_ignoreCond);
}

static unsigned char DetourRelicVerify(void *self, void *buffData, void *input)
{
    using Fn = unsigned char (*)(void *, void *, void *);
    Fn orig = (Fn)g_origRelicVerify;
    if (g_rogueOn && g_ignoreCond) return 1;
    return orig ? orig(self, buffData, input) : 1;
}

// ---------------------------------------------------------------- 初始化 & Tick
static void ResolveOffsetsAndKeys()
{
    Il2CppApi &api = ir::Api();

    g_kTopicDb    = RFindClassEx("Torappu.RoguelikeTopicDB", "Torappu", "RoguelikeTopicDB");
    g_kPlayerData = RFindClassEx("Torappu.PlayerData", "Torappu", "PlayerData");
    g_kRogueMgr   = RFindClassEx("Torappu.Battle.Roguelike.RoguelikeBattleManager", "Torappu.Battle.Roguelike", "RoguelikeBattleManager");
    g_kRogueInput = RFindClassEx("Torappu.Battle.Roguelike.RoguelikeInput", "Torappu.Battle.Roguelike", "RoguelikeInput");
    g_kRogueMeta  = RFindClassEx("Torappu.Battle.BattleRoguelikeMeta", "Torappu.Battle", "BattleRoguelikeMeta");

    if (Il2CppClass *kTbl = RFindClassEx("Torappu.RoguelikeTopicTable", "Torappu", "RoguelikeTopicTable"))
    {
        g_offTableTopics  = RFieldOff(kTbl, "topics",  0x10);
        g_offTableDetails = RFieldOff(kTbl, "details", 0x20);
    }
    if (Il2CppClass *kBasic = RFindClassEx("Torappu.RoguelikeTopicBasicData", "Torappu", "RoguelikeTopicBasicData"))
    {
        g_offBasicId   = RFieldOff(kBasic, "id",   0x10);
        g_offBasicName = RFieldOff(kBasic, "name", 0x18);
        g_offBasicSort = RFieldOff(kBasic, "sort", 0x30);
    }
    if (Il2CppClass *kDet = RFindClassEx("Torappu.RoguelikeTopicDetail", "Torappu", "RoguelikeTopicDetail"))
    {
        g_offDetailRelics = RFieldOff(kDet, "relics", 0xC0);
        g_offDetailItems  = RFieldOff(kDet, "items",  0x158);
    }
    if (Il2CppClass *kRd = RFindClassEx("Torappu.RoguelikeGameRelicData", "Torappu", "RoguelikeGameRelicData"))
    {
        g_offRelicDataId    = RFieldOff(kRd, "id",    0x10);
        g_offRelicDataBuffs = RFieldOff(kRd, "buffs", 0x18);
    }
    if (Il2CppClass *kRb = RFindClassEx("Torappu.RoguelikeBuff", "Torappu", "RoguelikeBuff"))
    {
        g_offBuffKey = RFieldOff(kRb, "key",        0x10);
        g_offBuffBb  = RFieldOff(kRb, "blackboard", 0x18);
    }
    if (Il2CppClass *kItem = RFindClassEx("Torappu.RoguelikeGameItemData", "Torappu", "RoguelikeGameItemData"))
    {
        g_offItemName       = RFieldOff(kItem, "name",       0x18);
        g_offItemUsage      = RFieldOff(kItem, "usage",      0x28);
        g_offItemSubType    = RFieldOff(kItem, "subType",    0x4C);
        g_offItemRarity     = RFieldOff(kItem, "rarity",     0x50);
        g_offItemSortId     = RFieldOff(kItem, "sortId",     0x54);
        g_offItemShortUsage = RFieldOff(kItem, "shortUsage", 0x70);
    }
    if (g_kRogueInput)
    {
        g_offInRelicBuffs = RFieldOff(g_kRogueInput, "relicBuffs", 0x18);
        g_offInShield     = RFieldOff(g_kRogueInput, "shield",     0x30);
        size_t offMeta = RFieldOff(g_kRogueInput, "meta", 0x38);
        if (g_kRogueMeta)
        {
            size_t mt = RFieldOff(g_kRogueMeta, "topicId",       0x10);
            size_t mg = RFieldOff(g_kRogueMeta, "gold",          0x18);
            size_t mf = RFieldOff(g_kRogueMeta, "fragmentCount", 0x6C);
            g_offInMetaTopicId = offMeta + ((mt >= 0x10) ? (mt - 0x10) : mt);
            g_offInMetaGold    = offMeta + ((mg >= 0x10) ? (mg - 0x10) : mg);
            g_offInMetaFrag    = offMeta + ((mf >= 0x10) ? (mf - 0x10) : mf);
        }
    }
    if (g_kPlayerData)
    {
        g_offPdData = RFieldOff(g_kPlayerData, "m_data", 0x20);
        Il2CppClass *own = nullptr;
        FieldInfo *fd = ArkReflectFindField(g_kPlayerData, "m_data", &own);
        Il2CppClass *kPdm = (fd && api.il2cpp_field_get_type && api.il2cpp_class_from_type)
            ? api.il2cpp_class_from_type(api.il2cpp_field_get_type(fd))
            : RFindClassEx("Torappu.PlayerDataModel", "Torappu", "PlayerDataModel");
        if (kPdm) g_offPdmRlv2 = RFieldOff(kPdm, "rlv2", 0x128);
    }
    if (Il2CppClass *kRlv2 = RFindClassEx("Torappu.PlayerRoguelikeV2", "Torappu", "PlayerRoguelikeV2"))
        g_offRlv2Current = RFieldOff(kRlv2, "current", 0x10);

    // 静态字符串键（从 RoguelikeBattleManager / RoguelikeBattleUtil 读取）
    if (g_kRogueMgr)
    {
        char tmp[48] = { 0 };
        if (RReadStrConstField(g_kRogueMgr, "RELIC_BUFF_STACK_RES_KEY", tmp, sizeof(tmp)))
            snprintf(g_stackResKey, sizeof(g_stackResKey), "%s", tmp);
    }
    if (Il2CppClass *kUtil = RFindClassEx("Torappu.Battle.Roguelike.RoguelikeBattleUtil", "Torappu.Battle.Roguelike", "RoguelikeBattleUtil"))
    {
        g_mGetGoldKey   = RFindNonGenericMethod(kUtil, "GetRoguelikeGoldKey",   0);
        g_mGetShieldKey = RFindNonGenericMethod(kUtil, "GetRoguelikeShieldKey", 0);
        if (g_mGetGoldKey)
        {
            Il2CppObject *s = ir::Invoke(g_mGetGoldKey, nullptr, nullptr);
            if (RObjReadable(s)) RCsToUtf8((Il2CppString *)s, g_goldKey, sizeof(g_goldKey));
        }
        if (g_mGetShieldKey)
        {
            Il2CppObject *s = ir::Invoke(g_mGetShieldKey, nullptr, nullptr);
            if (RObjReadable(s)) RCsToUtf8((Il2CppString *)s, g_shieldKey, sizeof(g_shieldKey));
        }
    }
}

static void InstallRogueHooks()
{
    Il2CppApi &api = ir::Api();
    if (!g_kRogueMgr)
        g_kRogueMgr = RFindClassEx("Torappu.Battle.Roguelike.RoguelikeBattleManager", "Torappu.Battle.Roguelike", "RoguelikeBattleManager");
    if (!g_kRogueMgr)
    {
        Log("[rogue] 未找到 RoguelikeBattleManager，跳过装钩");
        return;
    }

    if (!g_origRogueInit)
    {
        MethodInfo *mInit = RFindNonGenericMethod(g_kRogueMgr, "Init", 4);
        void *fn = mInit ? *(void **)mInit : nullptr;
        if (fn) g_origRogueInit = il2cpp::hook::Detour(fn, (void *)DetourRogueInit);
        Log("[rogue] RoguelikeBattleManager.Init 钩子 = %p (fn=%p)", g_origRogueInit, fn);
    }

    if (!g_origRelicVerify)
    {
        Il2CppClass *kVal = nullptr;
        Il2CppClass *own = nullptr;
        FieldInfo *fv = ArkReflectFindField(g_kRogueMgr, "m_validator", &own);
        if (fv && api.il2cpp_field_get_type && api.il2cpp_class_from_type)
        {
            Il2CppType *ft = api.il2cpp_field_get_type(fv);
            if (ft) kVal = api.il2cpp_class_from_type(ft);
        }
        if (!kVal)
        {
            if (const ArkClassEntry *ce = ArkReflectFindClass("RoguelikeRelicValidator"))
                kVal = ce->klass;
        }
        if (kVal)
        {
            MethodInfo *mv = RFindNonGenericMethod(kVal, "Verify", 2);
            void *fn = mv ? *(void **)mv : nullptr;
            if (fn) g_origRelicVerify = il2cpp::hook::Detour(fn, (void *)DetourRelicVerify);
            Log("[rogue] RoguelikeRelicValidator.Verify 钩子 = %p (class=%p fn=%p)", g_origRelicVerify, (void *)kVal, fn);
        }
    }
}

void ArkRogueReady()
{
    EnsureCs();
    if (!g_webJobEvent) g_webJobEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    RogueLoadIni();
    ResolveOffsetsAndKeys();
    InstallRogueHooks();
    EnsureAllTopicsAndCatalogs();
    RefreshActiveTopicOnWorker();
}

void ArkRogueTick()
{
    EnsureCs();
    if (!g_topicsLoaded) EnsureAllTopicsAndCatalogs();

    if (InterlockedExchange(&g_webJobPending, 0) != 0)
    {
        char tid[24] = { 0 };
        RogueLock();
        snprintf(tid, sizeof(tid), "%s", g_webJobTopic);
        RogueUnlock();
        void *tbl = GetTopicTable();
        if (tid[0] && RObjReadable(tbl)) LoadTopicCatalogOnWorker(tid, tbl);
        if (g_webJobEvent) SetEvent(g_webJobEvent);
    }

    RefreshActiveTopicOnWorker();
}

// ---------------------------------------------------------------- Web 接口实现
static int BuildStateJsonLocked(char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    int o = 0;

    char actEsc[48] = { 0 };
    RJsonEsc(actEsc, sizeof(actEsc), g_activeTopic);

    o += snprintf(out + o, (size_t)(cap - o),
                  "{\"enable\":%d,\"goldOn\":%d,\"goldVal\":%d,"
                  "\"shieldOn\":%d,\"shieldVal\":%d,"
                  "\"fragOn\":%d,\"fragVal\":%d,"
                  "\"ignoreCond\":%d,\"topicsLoaded\":%d,\"activeTopic\":\"%s\",\"topics\":[",
                  g_rogueOn ? 1 : 0, g_goldOn ? 1 : 0, (int)g_goldVal,
                  g_shieldOn ? 1 : 0, (int)g_shieldVal,
                  g_fragOn ? 1 : 0, (int)g_fragVal,
                  g_ignoreCond ? 1 : 0, g_topicsLoaded ? 1 : 0, actEsc);

    for (int i = 0; i < g_topicN && o + 256 < cap; ++i)
    {
        int cnt = 0;
        const LONG rn = g_ruleN;
        for (LONG r = 0; r < rn; ++r)
        {
            if (strcmp(g_rules[r].topicId, g_topics[i].id) == 0) ++cnt;
        }
        int catCnt = 0;
        for (int c = 0; c < ROGUE_TOPIC_MAX; ++c)
        {
            if (g_catalogs[c].loaded && strcmp(g_catalogs[c].topicId, g_topics[i].id) == 0)
            {
                catCnt = g_catalogs[c].count;
                break;
            }
        }
        char idEsc[48], nmEsc[128];
        RJsonEsc(idEsc, sizeof(idEsc), g_topics[i].id);
        RJsonEsc(nmEsc, sizeof(nmEsc), g_topics[i].name);
        o += snprintf(out + o, (size_t)(cap - o),
                      "%s{\"id\":\"%s\",\"name\":\"%s\",\"cnt\":%d,\"catCnt\":%d}",
                      i ? "," : "", idEsc, nmEsc, cnt, catCnt);
    }

    o += snprintf(out + o, (size_t)(cap - o), "],\"rules\":[");

    const LONG rn = g_ruleN;
    bool first = true;
    for (LONG i = 0; i < rn && o + 512 < cap; ++i)
    {
        const RogueRule &r = g_rules[i];
        if (!r.topicId[0] || !r.relicId[0]) continue;

        const char *rName = r.relicId;
        const char *rDesc = "";
        int resKind = 0, isCurse = 0, rarity = 0;
        for (int c = 0; c < ROGUE_TOPIC_MAX; ++c)
        {
            if (!g_catalogs[c].loaded || strcmp(g_catalogs[c].topicId, r.topicId) != 0) continue;
            for (int k = 0; k < g_catalogs[c].count; ++k)
            {
                if (strcmp(g_catalogs[c].items[k].relicId, r.relicId) == 0)
                {
                    rName   = g_catalogs[c].items[k].name;
                    rDesc   = g_catalogs[c].items[k].desc;
                    resKind = g_catalogs[c].items[k].resKind;
                    isCurse = g_catalogs[c].items[k].isCurse;
                    rarity  = g_catalogs[c].items[k].rarity;
                    break;
                }
            }
            break;
        }

        char tEsc[48], iEsc[128], nEsc[192], dEsc[512];
        RJsonEsc(tEsc, sizeof(tEsc), r.topicId);
        RJsonEsc(iEsc, sizeof(iEsc), r.relicId);
        RJsonEsc(nEsc, sizeof(nEsc), rName);
        RJsonEsc(dEsc, sizeof(dEsc), rDesc);
        o += snprintf(out + o, (size_t)(cap - o),
                      "%s{\"topic\":\"%s\",\"id\":\"%s\",\"name\":\"%s\",\"desc\":\"%s\","
                      "\"layer\":%d,\"res\":%d,\"curse\":%d,\"rar\":%d}",
                      first ? "" : ",", tEsc, iEsc, nEsc, dEsc, r.layer, resKind, isCurse, rarity);
        first = false;
    }

    o += snprintf(out + o, (size_t)(cap - o), "]}");
    return o;
}

int ArkWebRogueStateJson(char *out, int cap)
{
    RogueLoadIni();
    RogueLock();
    int n = BuildStateJsonLocked(out, cap);
    RogueUnlock();
    return n;
}

int ArkWebRogueRelicsJson(const char *topicId, char *out, int cap, int timeoutMs)
{
    if (!out || cap <= 0) return 0;
    RogueLoadIni();

    char tid[24] = { 0 };
    if (topicId && topicId[0])
    {
        snprintf(tid, sizeof(tid), "%s", topicId);
    }
    else
    {
        RogueLock();
        if (g_activeTopic[0]) snprintf(tid, sizeof(tid), "%s", g_activeTopic);
        else if (g_topicN > 0) snprintf(tid, sizeof(tid), "%s", g_topics[0].id);
        else snprintf(tid, sizeof(tid), "rogue_1");
        RogueUnlock();
    }

    bool cached = false;
    RogueLock();
    for (int i = 0; i < ROGUE_TOPIC_MAX; ++i)
    {
        if (g_catalogs[i].loaded && strcmp(g_catalogs[i].topicId, tid) == 0) { cached = true; break; }
    }
    RogueUnlock();

    if (!cached)
    {
        EnsureCs();
        if (g_webJobEvent)
        {
            RogueLock();
            snprintf(g_webJobTopic, sizeof(g_webJobTopic), "%s", tid);
            ResetEvent(g_webJobEvent);
            RogueUnlock();
            InterlockedExchange(&g_webJobPending, 1);
            WaitForSingleObject(g_webJobEvent, (DWORD)(timeoutMs > 0 ? timeoutMs : 2500));
        }
    }

    RogueLock();
    int slot = -1;
    for (int i = 0; i < ROGUE_TOPIC_MAX; ++i)
    {
        if (g_catalogs[i].loaded && strcmp(g_catalogs[i].topicId, tid) == 0) { slot = i; break; }
    }

    char tEsc[48];
    RJsonEsc(tEsc, sizeof(tEsc), tid);
    int o = snprintf(out, (size_t)cap, "{\"topic\":\"%s\",\"loaded\":%d,\"items\":[", tEsc, (slot >= 0) ? 1 : 0);

    if (slot >= 0 && g_catalogs[slot].items)
    {
        const int cnt = g_catalogs[slot].count;
        const LONG rn = g_ruleN;
        for (int i = 0; i < cnt && o + 640 < cap; ++i)
        {
            const RogueRelicMeta &m = g_catalogs[slot].items[i];
            int on = 0, layer = 1;
            for (LONG r = 0; r < rn; ++r)
            {
                if (strcmp(g_rules[r].topicId, tid) == 0 && strcmp(g_rules[r].relicId, m.relicId) == 0)
                {
                    on = 1;
                    layer = g_rules[r].layer;
                    break;
                }
            }
            char iEsc[128], nEsc[192], dEsc[512];
            RJsonEsc(iEsc, sizeof(iEsc), m.relicId);
            RJsonEsc(nEsc, sizeof(nEsc), m.name);
            RJsonEsc(dEsc, sizeof(dEsc), m.desc);
            o += snprintf(out + o, (size_t)(cap - o),
                          "%s{\"id\":\"%s\",\"name\":\"%s\",\"desc\":\"%s\","
                          "\"rar\":%d,\"curse\":%d,\"res\":%d,\"on\":%d,\"layer\":%d}",
                          i ? "," : "", iEsc, nEsc, dEsc, m.rarity, m.isCurse, m.resKind, on, layer);
        }
    }
    o += snprintf(out + o, (size_t)(cap - o), "]}");
    RogueUnlock();
    return o;
}

int ArkWebRogueSetCfg(int enable, int goldOn, int goldVal, int shieldOn, int shieldVal,
                      int fragOn, int fragVal, int ignoreCond, char *out, int cap)
{
    RogueLoadIni();
    RogueLock();
    if (enable >= 0)     InterlockedExchange(&g_rogueOn, enable ? 1 : 0);
    if (goldOn >= 0)     InterlockedExchange(&g_goldOn, goldOn ? 1 : 0);
    if (goldVal >= 0)    { if (goldVal > 99999) goldVal = 99999; InterlockedExchange(&g_goldVal, goldVal); }
    if (shieldOn >= 0)   InterlockedExchange(&g_shieldOn, shieldOn ? 1 : 0);
    if (shieldVal >= 0)  { if (shieldVal > 999) shieldVal = 999; InterlockedExchange(&g_shieldVal, shieldVal); }
    if (fragOn >= 0)     InterlockedExchange(&g_fragOn, fragOn ? 1 : 0);
    if (fragVal >= 0)    { if (fragVal > 999) fragVal = 999; InterlockedExchange(&g_fragVal, fragVal); }
    if (ignoreCond >= 0) InterlockedExchange(&g_ignoreCond, ignoreCond ? 1 : 0);
    RogueSaveIniLocked();
    int n = BuildStateJsonLocked(out, cap);
    RogueUnlock();
    return n;
}

int ArkWebRogueToggleRelic(const char *topicId, const char *relicId, int on, int layer, char *out, int cap)
{
    RogueLoadIni();
    if (!topicId || !topicId[0] || !relicId || !relicId[0])
        return ArkWebRogueStateJson(out, cap);

    if (layer < 1) layer = 1;
    if (layer > 99) layer = 99;

    RogueLock();
    LONG found = -1;
    const LONG rn = g_ruleN;
    for (LONG i = 0; i < rn; ++i)
    {
        if (strcmp(g_rules[i].topicId, topicId) == 0 && strcmp(g_rules[i].relicId, relicId) == 0)
        {
            found = i;
            break;
        }
    }

    const bool wantOn = (on < 0) ? (found < 0) : (on != 0);
    if (wantOn)
    {
        if (found >= 0)
        {
            g_rules[found].layer = layer;
        }
        else if (g_ruleN < ROGUE_RULE_MAX)
        {
            RogueRule &nr = g_rules[g_ruleN++];
            snprintf(nr.topicId, sizeof(nr.topicId), "%s", topicId);
            snprintf(nr.relicId, sizeof(nr.relicId), "%s", relicId);
            nr.layer = layer;
        }
    }
    else if (found >= 0)
    {
        for (LONG j = found; j + 1 < g_ruleN; ++j) g_rules[j] = g_rules[j + 1];
        --g_ruleN;
    }

    RogueSaveIniLocked();
    int n = BuildStateJsonLocked(out, cap);
    RogueUnlock();
    return n;
}

int ArkWebRogueClear(const char *topicId, char *out, int cap)
{
    RogueLoadIni();
    RogueLock();
    if (!topicId || !topicId[0] || strcmp(topicId, "all") == 0)
    {
        g_ruleN = 0;
    }
    else
    {
        LONG w = 0;
        const LONG rn = g_ruleN;
        for (LONG i = 0; i < rn; ++i)
        {
            if (strcmp(g_rules[i].topicId, topicId) != 0)
                g_rules[w++] = g_rules[i];
        }
        g_ruleN = w;
    }
    RogueSaveIniLocked();
    int n = BuildStateJsonLocked(out, cap);
    RogueUnlock();
    return n;
}
