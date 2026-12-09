// panels/graft_lab.cpp — 跨干员技能缝合
// ============================================================================
// 设计要点：
//   1) 挂载点：Torappu.Battle.BattleDataConverter.ConvertToBattlePlayerData
//      · 执行时机在 ResourceCollector.Gather 之前，能在进关时完成替换技能及伴生召唤物预加载。
//   2) 严禁调用 CharacterUtil 静态方法（避免早期触发 .cctor 污染 StringRes）。
//      所有干员名与技能信息直接从 CharacterDB / SkillDB 实例读取。
//   3) 持久化到 arktools.ini 的 [SkillGraft] 节（局部更新）。
// ============================================================================
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <stdint.h>

#include "il2cpp/il2cpp_runtime.h"
#include "core/log.h"
#include "core/reflect.h"
#include "hook/il2cpp_hook.h"
#include "mod_config.h"
#include "panels/graft_lab.h"

/*@NSALIAS@*/namespace ir = il2cpp::runtime;

namespace
{

// ---------------------------------------------------------------- 基础辅助
static bool GPlausible(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 7) == 0);
}

static bool GObjReadable(void *obj)
{
    if (!GPlausible(obj)) return false;
    void *klass = nullptr;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), obj, &klass, sizeof(klass), &got) || got != sizeof(klass))
        return false;
    if (!GPlausible(klass)) return false;
    void *vt = nullptr;
    if (!ReadProcessMemory(GetCurrentProcess(), klass, &vt, sizeof(vt), &got) || got != sizeof(vt))
        return false;
    return vt != nullptr;
}

static uint32_t GArrayLen(void *arr)
{
    if (!GObjReadable(arr)) return 0;
    const int32_t n = *(const int32_t *)((const char *)arr + 0x18);
    return (n > 0 && n < 100000) ? (uint32_t)n : 0;
}

static void GTrim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

static bool GEqNoCase(const char *a, const char *b)
{
    if (!a || !b) return false;
    return _stricmp(a, b) == 0;
}

static int GJsonEsc(char *dst, int cap, const char *src)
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
            else if (c < 0x20) continue;
            else dst[o++] = (char)c;
        }
    }
    dst[o] = 0;
    return o;
}

static void GCsToUtf8(Il2CppString *s, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!GObjReadable(s)) return;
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

static void GStripTags(const char *src, char *dst, int cap, int maxChars)
{
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src || !src[0]) return;
    int o = 0, chars = 0;
    bool inTag = false, lastSp = false;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 5 < cap;)
    {
        unsigned char c = *p;
        if (c == '<') { inTag = true; ++p; continue; }
        if (inTag) { if (c == '>') inTag = false; ++p; continue; }
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ')
        {
            if (o > 0 && !lastSp) { dst[o++] = ' '; ++chars; lastSp = true; }
            ++p;
            if (maxChars > 0 && chars >= maxChars) break;
            continue;
        }
        lastSp = false;
        int sl = 1;
        if ((c & 0xE0) == 0xC0) sl = 2;
        else if ((c & 0xF0) == 0xE0) sl = 3;
        else if ((c & 0xF8) == 0xF0) sl = 4;
        if (o + sl >= cap) break;
        bool ok = true;
        for (int k = 1; k < sl; ++k) if ((p[k] & 0xC0) != 0x80) { ok = false; break; }
        if (!ok) { ++p; continue; }
        for (int k = 0; k < sl; ++k) dst[o++] = (char)p[k];
        p += sl;
        ++chars;
        if (maxChars > 0 && chars >= maxChars) break;
    }
    while (o > 0 && dst[o - 1] == ' ') --o;
    dst[o] = 0;
}

static Il2CppString *GNewStr(const char *utf8)
{
    if (!utf8 || !ir::Api().il2cpp_string_new) return nullptr;
    return ir::Api().il2cpp_string_new(utf8);
}

static Il2CppClass *GFindClass(const char *fullName, const char *ns, const char *name)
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

static void *GReadSingleton(Il2CppClass *klass)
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
            if (GObjReadable(inst)) return inst;
        }
    }
    return nullptr;
}

static MethodInfo *GFindMethod(Il2CppClass *k, const char *name, int argc)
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

// ---------------------------------------------------------------- 数据结构
#define GRAFT_SKILL_MAX 32
#define GRAFT_EQUIP_MAX 32

struct SkillGraftRule
{
    char targetId[48];
    char srcId[48];
    int  srcSkillIdx;
    char srcSkillId[64];
    int  lvl;
    int  infDur;
};

struct EquipGraftRule
{
    char targetId[48];
    char equipId[64];
    int  equipLv;
    char ownerId[48];
};

static CRITICAL_SECTION g_grCs;
static CRITICAL_SECTION g_qCs;
static volatile LONG    g_grCsInit = 0;
static volatile LONG    g_grIniLoaded = 0;

static volatile LONG   g_graftOn = 0;
static SkillGraftRule  g_graftRules[GRAFT_SKILL_MAX];
static int             g_graftN = 0;

static volatile LONG   g_equipOn = 0;
static EquipGraftRule  g_equipRules[GRAFT_EQUIP_MAX];
static int             g_equipN = 0;

// IL2CPP 类与方法
static Il2CppClass *g_kCharDb         = nullptr;
static Il2CppClass *g_kSkillDb        = nullptr;
static Il2CppClass *g_kUniEquipDb     = nullptr;
static Il2CppClass *g_kBattleEquipDb  = nullptr;
static Il2CppClass *g_kUniqueEquipPair = nullptr;
static Il2CppClass *g_kBcd            = nullptr;
static Il2CppClass *g_kDataConv       = nullptr;

static size_t      g_offCharSkills    = 0xE8;
static size_t      g_offUeDbData      = 0;
static size_t      g_offBeDbMap       = 0;
static MethodInfo *g_mCharTryGet      = nullptr;
static MethodInfo *g_mCharTryGetAlt   = nullptr;
static MethodInfo *g_mSkillGetOrDef   = nullptr;
static MethodInfo *g_mDcGetSkillData  = nullptr;
static MethodInfo *g_mSkillDup        = nullptr;
static MethodInfo *g_mConvertInternal = nullptr;
static MethodInfo *g_mUeDbInstData    = nullptr;

static void *g_origConvPlayerData   = nullptr;

// Web 元数据同步查询槽（在 ArkGraftTick 中安全调用 IL2CPP）
static volatile LONG g_qPending = 0;
static volatile LONG g_qKind = 0;   // 1 = char skills, 2 = char equips
static char          g_qChar[48] = { 0 };
static char         *g_qOut = nullptr;
static int           g_qCap = 0;
static HANDLE        g_qEvent = nullptr;

static void EnsureGrCs()
{
    if (InterlockedCompareExchange(&g_grCsInit, 1, 0) == 0)
    {
        InitializeCriticalSection(&g_grCs);
        InitializeCriticalSection(&g_qCs);
    }
}

static void GrLock()   { EnsureGrCs(); EnterCriticalSection(&g_grCs); }
static void GrUnlock() { LeaveCriticalSection(&g_grCs); }

// ---------------------------------------------------------------- 局部 INI 更新
static void GrIniWriteSection(const char *section, const char *body)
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

static void GrSaveSkillIniLocked()
{
    char *body = (char *)malloc(8192);
    if (!body) return;
    size_t o = 0;
    o += (size_t)snprintf(body + o, 8192 - o, "; ArkTools 跨干员技能缝合配置\r\non=%d\r\n", g_graftOn ? 1 : 0);
    for (int i = 0; i < g_graftN && o + 240 < 8192; ++i)
    {
        const SkillGraftRule &r = g_graftRules[i];
        o += (size_t)snprintf(body + o, 8192 - o, "rule%d=%s|%s|%d|%s|%d|%d\r\n",
                              i, r.targetId, r.srcId, r.srcSkillIdx, r.srcSkillId, r.lvl, r.infDur);
    }
    GrIniWriteSection("SkillGraft", body);
    free(body);
}

static void GrSaveEquipIniLocked()
{
    char *body = (char *)malloc(8192);
    if (!body) return;
    size_t o = 0;
    o += (size_t)snprintf(body + o, 8192 - o, "; ArkTools 跨干员模组改装配置\r\non=%d\r\n", g_equipOn ? 1 : 0);
    for (int i = 0; i < g_equipN && o + 220 < 8192; ++i)
    {
        const EquipGraftRule &r = g_equipRules[i];
        o += (size_t)snprintf(body + o, 8192 - o, "rule%d=%s|%s|%d|%s\r\n",
                              i, r.targetId, r.equipId, r.equipLv, r.ownerId);
    }
    GrIniWriteSection("EquipGraft", body);
    free(body);
}

static void GrLoadIni()
{
    GrLock();
    if (InterlockedCompareExchange(&g_grIniLoaded, 1, 0) != 0) { GrUnlock(); return; }
    g_graftN = 0;
    g_equipN = 0;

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
                const bool isSkillSec = GEqNoCase(sect, "SkillGraft");
                const bool isEquipSec = GEqNoCase(sect, "EquipGraft");
                if (!isSkillSec && !isEquipSec) continue;
                char *eq = strchr(p, '=');
                if (!eq) continue;
                *eq = 0;
                char *k = p, *v = eq + 1;
                GTrim(k); GTrim(v);
                if (!k[0]) continue;

                if (isSkillSec)
                {
                    if (GEqNoCase(k, "on")) { InterlockedExchange(&g_graftOn, atoi(v) != 0 ? 1 : 0); continue; }
                    if (strncmp(k, "rule", 4) == 0 && g_graftN < GRAFT_SKILL_MAX)
                    {
                        char *flds[6] = { 0 };
                        int nf = 0;
                        char *cur = v;
                        while (cur && nf < 6)
                        {
                            flds[nf++] = cur;
                            char *bar = strchr(cur, '|');
                            if (!bar) break;
                            *bar = 0;
                            cur = bar + 1;
                        }
                        if (nf >= 4 && flds[0][0] && flds[3][0])
                        {
                            SkillGraftRule &r = g_graftRules[g_graftN++];
                            snprintf(r.targetId, sizeof(r.targetId), "%s", flds[0]);
                            snprintf(r.srcId, sizeof(r.srcId), "%s", flds[1]);
                            r.srcSkillIdx = atoi(flds[2]);
                            snprintf(r.srcSkillId, sizeof(r.srcSkillId), "%s", flds[3]);
                            r.lvl = nf >= 5 ? atoi(flds[4]) : 10;
                            if (r.lvl < 1) r.lvl = 1;
                            if (r.lvl > 10) r.lvl = 10;
                            r.infDur = (nf >= 6 && atoi(flds[5]) != 0) ? 1 : 0;
                        }
                    }
                }
                else if (isEquipSec)
                {
                    if (GEqNoCase(k, "on")) { InterlockedExchange(&g_equipOn, atoi(v) != 0 ? 1 : 0); continue; }
                    if (strncmp(k, "rule", 4) == 0 && g_equipN < GRAFT_EQUIP_MAX)
                    {
                        char *flds[4] = { 0 };
                        int nf = 0;
                        char *cur = v;
                        while (cur && nf < 4)
                        {
                            flds[nf++] = cur;
                            char *bar = strchr(cur, '|');
                            if (!bar) break;
                            *bar = 0;
                            cur = bar + 1;
                        }
                        if (nf >= 2 && flds[0][0] && flds[1][0])
                        {
                            EquipGraftRule &r = g_equipRules[g_equipN++];
                            memset(&r, 0, sizeof(r));
                            snprintf(r.targetId, sizeof(r.targetId), "%s", flds[0]);
                            snprintf(r.equipId, sizeof(r.equipId), "%s", flds[1]);
                            r.equipLv = nf >= 3 ? atoi(flds[2]) : 3;
                            if (r.equipLv < 1) r.equipLv = 1;
                            if (r.equipLv > 3) r.equipLv = 3;
                            if (nf >= 4 && flds[3][0]) snprintf(r.ownerId, sizeof(r.ownerId), "%s", flds[3]);
                        }
                    }
                }
            }
            fclose(f);
        }
    }
    GrUnlock();
    Log("[graft] INI 已加载（技能缝合 on=%ld 规则=%d | 模组改装 on=%ld 规则=%d）",
        g_graftOn, g_graftN, g_equipOn, g_equipN);
}

// ---------------------------------------------------------------- DB 读取辅助（绝不调 CharacterUtil）
static void *LookupCharData(const char *charId)
{
    if (!charId || !charId[0]) return nullptr;
    if (!g_kCharDb) g_kCharDb = GFindClass("Torappu.CharacterDB", "Torappu", "CharacterDB");
    void *db = GReadSingleton(g_kCharDb);
    if (!GObjReadable(db)) return nullptr;
    if (!g_mCharTryGet) g_mCharTryGet = GFindMethod(g_kCharDb, "CharUtilOnlyTryGetValue", 2);
    if (!g_mCharTryGetAlt) g_mCharTryGetAlt = GFindMethod(g_kCharDb, "TryGetValue", 2);
    if (!g_mCharTryGet && !g_mCharTryGetAlt) return nullptr;

    Il2CppString *ks = GNewStr(charId);
    if (!ks) return nullptr;
    auto tryWith = [&](MethodInfo *m) -> void * {
        if (!m) return nullptr;
        void *outData = nullptr;
        void *a[2] = { ks, &outData };
        Il2CppObject *r = ir::Invoke(m, db, a);
        if (r && ir::Api().il2cpp_object_unbox)
        {
            const unsigned char *ok = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
            if (ok && *ok && GObjReadable(outData)) return outData;
        }
        return nullptr;
    };
    void *res = tryWith(g_mCharTryGet);
    if (!res) res = tryWith(g_mCharTryGetAlt);
    return res;
}

static void LookupCharName(const char *charId, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    void *cd = LookupCharData(charId);
    if (GObjReadable(cd))
    {
        Il2CppString *sn = *(Il2CppString **)((const char *)cd + 0x10);
        GCsToUtf8(sn, out, cap);
    }
    if (!out[0] && charId) snprintf(out, (size_t)cap, "%s", charId);
}

static void *FetchSkillDataCopy(const char *skillId, int lvl)
{
    if (!skillId || !skillId[0]) return nullptr;
    Il2CppString *ks = GNewStr(skillId);
    if (!ks) return nullptr;

    Il2CppObject *sd = nullptr;
    if (!g_kSkillDb) g_kSkillDb = GFindClass("Torappu.SkillDB", "Torappu", "SkillDB");
    void *sdb = GReadSingleton(g_kSkillDb);
    if (GObjReadable(sdb) && g_mSkillGetOrDef)
    {
        void *a[2] = { ks, &lvl };
        sd = ir::Invoke(g_mSkillGetOrDef, sdb, a);
    }
    if (!GObjReadable(sd) && g_mDcGetSkillData)
    {
        int mainLvl = (lvl <= 7) ? (lvl < 1 ? 1 : lvl) : 7;
        int specLvl = (lvl > 7) ? (lvl - 7) : 0;
        void *da[3] = { ks, &mainLvl, &specLvl };
        sd = ir::Invoke(g_mDcGetSkillData, nullptr, da);
    }
    if (!GObjReadable(sd)) return nullptr;
    if (g_mSkillDup)
    {
        Il2CppObject *dup = ir::Invoke(g_mSkillDup, sd, nullptr);
        if (GObjReadable(dup)) return dup;
    }
    return sd;
}

static void FindDonorMainSkillMeta(const char *srcCharId, const char *skillId,
                                   char *outPrefKey, int pCap, char *outTokKey, int tCap)
{
    if (pCap > 0) outPrefKey[0] = 0;
    if (tCap > 0) outTokKey[0] = 0;
    if (!srcCharId || !srcCharId[0] || !skillId || !skillId[0]) return;
    void *cd = LookupCharData(srcCharId);
    if (!GObjReadable(cd)) return;
    void *skArr = *(void **)((const char *)cd + g_offCharSkills);
    uint32_t len = GArrayLen(skArr);
    if (!len) return;
    void **items = (void **)((const char *)skArr + 0x20);
    for (uint32_t i = 0; i < len && i < 8; ++i)
    {
        void *ms = items[i];
        if (!GObjReadable(ms)) continue;
        char sid[64] = { 0 };
        GCsToUtf8(*(Il2CppString **)((const char *)ms + 0x10), sid, sizeof(sid));
        if (!strcmp(sid, skillId))
        {
            GCsToUtf8(*(Il2CppString **)((const char *)ms + 0x18), outPrefKey, pCap);
            GCsToUtf8(*(Il2CppString **)((const char *)ms + 0x20), outTokKey, tCap);
            return;
        }
    }
}

// ---------------------------------------------------------------- UniEquipDB / BattleUniEquipDB 辅助
static size_t GFindFieldOffWalk(Il2CppClass *klass, const char *name)
{
    Il2CppApi &api = ir::Api();
    if (!klass || !name || !api.il2cpp_class_get_field_from_name || !api.il2cpp_field_get_offset) return 0;
    for (Il2CppClass *k = klass; k; k = api.il2cpp_class_get_parent ? api.il2cpp_class_get_parent(k) : nullptr)
    {
        FieldInfo *f = api.il2cpp_class_get_field_from_name(k, name);
        if (f) return api.il2cpp_field_get_offset(f);
    }
    return 0;
}

static void *DictFindStrKey(void *dict, const char *wantKey)
{
    if (!GObjReadable(dict) || !wantKey || !wantKey[0]) return nullptr;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name || !api.il2cpp_field_get_offset) return nullptr;
    Il2CppClass *dc = *(Il2CppClass **)dict;
    FieldInfo *fe = api.il2cpp_class_get_field_from_name(dc, "_entries");
    FieldInfo *fc = api.il2cpp_class_get_field_from_name(dc, "_count");
    if (!fe || !fc) return nullptr;
    void *entries = *(void **)((const char *)dict + api.il2cpp_field_get_offset(fe));
    const int cnt = *(const int *)((const char *)dict + api.il2cpp_field_get_offset(fc));
    if (!GObjReadable(entries) || cnt <= 0 || cnt > 16384) return nullptr;
    for (int i = 0; i < cnt; ++i)
    {
        const char *e = (const char *)entries + 0x20 + (size_t)i * 0x18;
        if (*(const int *)e < 0) continue;
        Il2CppString *k = *(Il2CppString **)(e + 0x08);
        if (!GObjReadable(k)) continue;
        const int klen = *(const int *)((const char *)k + 0x10);
        if (klen <= 0 || klen > 128) continue;
        char kb[160] = { 0 };
        GCsToUtf8(k, kb, sizeof(kb));
        if (strcmp(kb, wantKey) == 0)
            return *(void **)(e + 0x10);
    }
    return nullptr;
}

static void *LookupUniEquipTable()
{
    if (!g_kUniEquipDb) g_kUniEquipDb = GFindClass("Torappu.UniEquipDB", "Torappu", "UniEquipDB");
    if (!g_kUniEquipDb) return nullptr;
    if (!g_offUeDbData) g_offUeDbData = GFindFieldOffWalk(g_kUniEquipDb, "m_data");
    void *db = GReadSingleton(g_kUniEquipDb);
    if (!GObjReadable(db)) return nullptr;
    if (g_offUeDbData)
    {
        void *tbl = *(void **)((const char *)db + g_offUeDbData);
        if (GObjReadable(tbl)) return tbl;
    }
    if (!g_mUeDbInstData) g_mUeDbInstData = GFindMethod(g_kUniEquipDb, "get_instData", 0);
    if (g_mUeDbInstData)
    {
        void *tbl = ir::Invoke(g_mUeDbInstData, db, nullptr);
        if (GObjReadable(tbl)) return tbl;
    }
    return nullptr;
}

static void *LookupEquipData(const char *equipId)
{
    if (!equipId || !equipId[0]) return nullptr;
    void *tbl = LookupUniEquipTable();
    if (!GObjReadable(tbl)) return nullptr;
    void *equipDict = *(void **)((const char *)tbl + 0x10); // UniEquipTable.equipDict
    void *ed = DictFindStrKey(equipDict, equipId);
    return GObjReadable(ed) ? ed : nullptr;
}

static int LookupEquipMaxLv(const char *equipId)
{
    if (!equipId || !equipId[0]) return 0;
    if (!g_kBattleEquipDb) g_kBattleEquipDb = GFindClass("Torappu.BattleUniEquipDB", "Torappu", "BattleUniEquipDB");
    if (!g_kBattleEquipDb) return 3;
    if (!g_offBeDbMap) g_offBeDbMap = GFindFieldOffWalk(g_kBattleEquipDb, "m_dataMap");
    void *db = GReadSingleton(g_kBattleEquipDb);
    if (!GObjReadable(db) || !g_offBeDbMap) return 3;
    void *map = *(void **)((const char *)db + g_offBeDbMap);
    void *pack = DictFindStrKey(map, equipId);
    if (!GObjReadable(pack)) return 0;
    void *phases = *(void **)((const char *)pack + 0x10); // BattleEquipPack.phases (List<BattleEquipPerLevelPack>)
    if (!GObjReadable(phases)) return 0;
    Il2CppApi &api = ir::Api();
    FieldInfo *fs = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(*(Il2CppClass **)phases, "_size") : nullptr;
    if (!fs || !api.il2cpp_field_get_offset) return 3;
    int n = *(const int *)((const char *)phases + api.il2cpp_field_get_offset(fs));
    return (n > 0 && n <= 10) ? n : 0;
}

static void LookupEquipInfo(const char *equipId, char *outName, int nCap, char *outType, int tCap, char *outOwner, int oCap)
{
    if (outName && nCap > 0) outName[0] = 0;
    if (outType && tCap > 0) outType[0] = 0;
    if (outOwner && oCap > 0) outOwner[0] = 0;
    void *ed = LookupEquipData(equipId);
    if (!GObjReadable(ed)) return;
    if (outName && nCap > 0) GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x18), outName, nCap);
    if (outOwner && oCap > 0) GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x58), outOwner, oCap);
    if (outType && tCap > 0)
    {
        char t1[32] = { 0 }, t2[32] = { 0 };
        GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x38), t1, sizeof(t1));
        GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x40), t2, sizeof(t2));
        if (t1[0] && t2[0]) snprintf(outType, (size_t)tCap, "%s-%s", t1, t2);
        else if (t2[0]) snprintf(outType, (size_t)tCap, "%s", t2);
        else if (t1[0]) snprintf(outType, (size_t)tCap, "%s", t1);
    }
}

static void *MakeUniqueEquipPairArray(const char *equipId, int equipLv)
{
    Il2CppApi &api = ir::Api();
    if (!equipId || !equipId[0] || equipLv <= 0 || !api.il2cpp_array_new) return nullptr;
    if (!g_kUniqueEquipPair)
    {
        const ArkClassEntry *ce = ArkReflectFindClass("UniqueEquipPair");
        if (ce && ce->klass) g_kUniqueEquipPair = ce->klass;
    }
    if (!g_kUniqueEquipPair) return nullptr;
    Il2CppString *ks = GNewStr(equipId);
    if (!ks) return nullptr;
    _Il2CppArray *arr = api.il2cpp_array_new(g_kUniqueEquipPair, 1);
    if (!arr) return nullptr;
    int lv = equipLv < 1 ? 1 : (equipLv > 3 ? 3 : equipLv);
    // UniqueEquipPair : ValueType { string key (+0x00 inline); int level (+0x08 inline); }
    memcpy((char *)arr + 0x20, &ks, sizeof(void *));
    memcpy((char *)arr + 0x28, &lv, sizeof(int));
    return arr;
}

static void BuildCharEquipsJson(const char *charId, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    char cname[96] = { 0 };
    LookupCharName(charId, cname, sizeof(cname));
    char ecid[96], ecnm[160];
    GJsonEsc(ecid, sizeof(ecid), charId ? charId : "");
    GJsonEsc(ecnm, sizeof(ecnm), cname);

    int o = snprintf(out, (size_t)cap, "{\"ok\":1,\"char\":\"%s\",\"name\":\"%s\",\"equips\":[", ecid, ecnm);
    void *tbl = LookupUniEquipTable();
    int wrote = 0;
    if (GObjReadable(tbl) && charId && charId[0])
    {
        void *equipDict = *(void **)((const char *)tbl + 0x10);
        void *charEquip = *(void **)((const char *)tbl + 0x30); // Dictionary<string, List<string>>
        void *idList = DictFindStrKey(charEquip, charId);
        Il2CppApi &api = ir::Api();
        if (GObjReadable(idList) && api.il2cpp_class_get_field_from_name && api.il2cpp_field_get_offset)
        {
            Il2CppClass *lc = *(Il2CppClass **)idList;
            FieldInfo *fi = api.il2cpp_class_get_field_from_name(lc, "_items");
            FieldInfo *fs = api.il2cpp_class_get_field_from_name(lc, "_size");
            if (fi && fs)
            {
                void *arr = *(void **)((const char *)idList + api.il2cpp_field_get_offset(fi));
                const int n = *(const int *)((const char *)idList + api.il2cpp_field_get_offset(fs));
                if (GObjReadable(arr) && n > 0 && n <= 32)
                {
                    Il2CppString **items = (Il2CppString **)((const char *)arr + 0x20);
                    for (int i = 0; i < n && o + 360 < cap; ++i)
                    {
                        if (!GObjReadable(items[i])) continue;
                        char eid[64] = { 0 };
                        GCsToUtf8(items[i], eid, sizeof(eid));
                        if (!eid[0]) continue;
                        void *ed = DictFindStrKey(equipDict, eid);
                        if (!GObjReadable(ed)) continue;
                        const int eqType = *(const int *)((const char *)ed + 0x88); // 0=INITIAL, 1=ADVANCED
                        const int maxLv = LookupEquipMaxLv(eid);
                        if (eqType == 0 && maxLv <= 0) continue; // 跳过无战斗效果的初始证章
                        char enm[128] = { 0 }, t1[32] = { 0 }, t2[32] = { 0 }, typ[72] = { 0 }, own[48] = { 0 };
                        GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x18), enm, sizeof(enm));
                        GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x38), t1, sizeof(t1));
                        GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x40), t2, sizeof(t2));
                        GCsToUtf8(*(Il2CppString **)((const char *)ed + 0x58), own, sizeof(own));
                        if (t1[0] && t2[0]) snprintf(typ, sizeof(typ), "%s-%s", t1, t2);
                        else if (t2[0]) snprintf(typ, sizeof(typ), "%s", t2);
                        else snprintf(typ, sizeof(typ), "%s", t1);
                        char eeid[128], eenm[192], etyp[128], eown[96];
                        GJsonEsc(eeid, sizeof(eeid), eid);
                        GJsonEsc(eenm, sizeof(eenm), enm[0] ? enm : eid);
                        GJsonEsc(etyp, sizeof(etyp), typ);
                        GJsonEsc(eown, sizeof(eown), own[0] ? own : charId);
                        o += snprintf(out + o, (size_t)(cap - o),
                            "%s{\"id\":\"%s\",\"name\":\"%s\",\"type\":\"%s\",\"maxLv\":%d,\"owner\":\"%s\"}",
                            wrote++ ? "," : "", eeid, eenm, etyp, maxLv > 0 ? maxLv : 3, eown);
                    }
                }
            }
        }
    }
    snprintf(out + o, (size_t)(cap - o), "]}");
    Log("[graft] char_equips %s -> %d equips", charId ? charId : "", wrote);
}

// ---------------------------------------------------------------- 元数据 JSON 构造（Worker 线程安全调 IL2CPP）
static void BuildCharMetaJson(const char *charId, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    void *cd = LookupCharData(charId);
    if (!GObjReadable(cd))
    {
        Log("[graft] char_meta 失败: %s (LookupCharData=%p try=%p alt=%p)",
            charId ? charId : "", cd, (void *)g_mCharTryGet, (void *)g_mCharTryGetAlt);
        snprintf(out, (size_t)cap, "{\"ok\":0,\"msg\":\"未找到干员 %s\",\"skills\":[]}", charId ? charId : "");
        return;
    }

    char cname[96] = { 0 };
    GCsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), cname, sizeof(cname));

    char ecid[96], ecnm[160];
    GJsonEsc(ecid, sizeof(ecid), charId);
    GJsonEsc(ecnm, sizeof(ecnm), cname);

    int o = 0;
    o += snprintf(out + o, (size_t)(cap - o),
                  "{\"ok\":1,\"id\":\"%s\",\"name\":\"%s\",\"skills\":[", ecid, ecnm);

    void *skArr = *(void **)((const char *)cd + g_offCharSkills);
    int sn = (int)GArrayLen(skArr);
    int wrote = 0;
    if (sn > 0)
    {
        void **sks = (void **)((const char *)skArr + 0x20);
        for (int i = 0; i < sn && i < 6; ++i)
        {
            void *ms = sks[i];
            if (!GObjReadable(ms)) continue;
            char sid[64] = { 0 }, tok[64] = { 0 };
            GCsToUtf8(*(Il2CppString **)((const char *)ms + 0x10), sid, sizeof(sid));
            GCsToUtf8(*(Il2CppString **)((const char *)ms + 0x20), tok, sizeof(tok));
            if (!sid[0]) continue;
            char snm[96] = { 0 }, sds[256] = { 0 };
            void *sd = FetchSkillDataCopy(sid, 10);
            if (GObjReadable(sd))
            {
                char rawN[128] = { 0 }, rawD[512] = { 0 };
                GCsToUtf8(*(Il2CppString **)((const char *)sd + 0x10), rawN, sizeof(rawN));
                GCsToUtf8(*(Il2CppString **)((const char *)sd + 0x38), rawD, sizeof(rawD));
                GStripTags(rawN, snm, sizeof(snm), 32);
                GStripTags(rawD, sds, sizeof(sds), 110);
            }
            if (!snm[0]) snprintf(snm, sizeof(snm), "%s", sid);
            char esid[128], esnm[192], esds[320], etok[96];
            GJsonEsc(esid, sizeof(esid), sid);
            GJsonEsc(esnm, sizeof(esnm), snm);
            GJsonEsc(esds, sizeof(esds), sds);
            GJsonEsc(etok, sizeof(etok), tok);
            o += snprintf(out + o, (size_t)(cap - o),
                "%s{\"idx\":%d,\"id\":\"%s\",\"name\":\"%s\",\"desc\":\"%s\",\"tok\":\"%s\"}",
                wrote++ ? "," : "", i, esid, esnm, esds, etok);
        }
    }
    snprintf(out + o, (size_t)(cap - o), "]}");
    Log("[graft] char_meta %s -> %d skills (skArr=%p len=%d)", charId, wrote, skArr, sn);
}

// ---------------------------------------------------------------- BattleDataConverter Hook（跨干员技能缝合 + 模组改装）
static bool BcdTokenArrContains(void *tokArr, const char *tokKey, uint32_t hostUid)
{
    uint32_t n = GArrayLen(tokArr);
    if (!n) return false;
    void **items = (void **)((const char *)tokArr + 0x20);
    for (uint32_t i = 0; i < n && i < 64; ++i)
    {
        void *tb = items[i];
        if (!GObjReadable(tb)) continue;
        uint32_t huid = *(const uint32_t *)((const char *)tb + 0xA0);
        if (huid != hostUid) continue;
        char tk[64] = { 0 };
        GCsToUtf8(*(Il2CppString **)((const char *)tb + 0x10), tk, sizeof(tk));
        if (strcmp(tk, tokKey) == 0) return true;
    }
    return false;
}

static bool ApplySkillGraftToSingleBcd(void *bcd, const SkillGraftRule *rules, int rn,
                                       void *existingTokArr, int playerSide, void *levelData,
                                       void **outTokBcd)
{
    if (outTokBcd) *outTokBcd = nullptr;
    if (!GObjReadable(bcd) || !rules || rn <= 0) return false;
    char tid[48] = { 0 };
    GCsToUtf8(*(Il2CppString **)((const char *)bcd + 0x10), tid, sizeof(tid));
    if (!tid[0]) return false;

    for (int ri = 0; ri < rn; ++ri)
    {
        if (strcmp(rules[ri].targetId, tid) != 0) continue;
        void *sd = FetchSkillDataCopy(rules[ri].srcSkillId, rules[ri].lvl);
        if (!GObjReadable(sd)) continue;

        char prefKey[64] = { 0 }, tokKey[64] = { 0 };
        FindDonorMainSkillMeta(rules[ri].srcId, rules[ri].srcSkillId,
                               prefKey, sizeof(prefKey), tokKey, sizeof(tokKey));
        if (prefKey[0])
        {
            Il2CppString *ps = GNewStr(prefKey);
            if (ps) memcpy((char *)sd + 0x50, &ps, sizeof(void *));
        }
        if (rules[ri].infDur)
        {
            float dur = *(const float *)((const char *)sd + 0x58);
            if (dur > 0.0f)
            {
                float inf = 99999.0f;
                memcpy((char *)sd + 0x58, &inf, sizeof(float));
            }
        }

        memcpy((char *)bcd + 0x110, &sd, sizeof(void *));
        Log("[graft] 技能缝合：%s <- %s(%s Lv%d%s)",
            tid, rules[ri].srcId, rules[ri].srcSkillId, rules[ri].lvl,
            rules[ri].infDur ? " 永续" : "");

        if (tokKey[0] && g_mConvertInternal)
        {
            uint32_t huid = *(const uint32_t *)((const char *)bcd + 0x6C);
            if (!existingTokArr || !BcdTokenArrContains(existingTokArr, tokKey, huid))
            {
                Il2CppString *tks = GNewStr(tokKey);
                Il2CppString *tskin = nullptr;
                void *hostSkinData = *(void **)((const char *)bcd + 0x60);
                if (GObjReadable(hostSkinData))
                    tskin = *(Il2CppString **)((const char *)hostSkinData + 0x10);
                bool bTrue = true, bFalse = false;
                void *ca[8] = { tks, nullptr, &bTrue, &bFalse, tskin, &bTrue, &playerSide, levelData };
                Il2CppObject *tb = ir::Invoke(g_mConvertInternal, nullptr, ca);
                if (GObjReadable(tb))
                {
                    unsigned char one = 1;
                    memcpy((char *)tb + 0x90, &one, 1);
                    Il2CppString *hk = *(Il2CppString **)((const char *)bcd + 0x10);
                    memcpy((char *)tb + 0x98, &hk, sizeof(void *));
                    memcpy((char *)tb + 0xA0, &huid, 4);
                    int initCnt = 5;
                    memcpy((char *)tb + 0xA4, &initCnt, 4);
                    if (outTokBcd) *outTokBcd = tb;

                    uint32_t tokUid = *(const uint32_t *)((const char *)tb + 0x6C);
                    uint32_t curHostTok = *(const uint32_t *)((const char *)bcd + 0xA0);
                    if (curHostTok == 0 && tokUid != 0)
                    {
                        Il2CppString *tk2 = *(Il2CppString **)((const char *)tb + 0x10);
                        memcpy((char *)bcd + 0x98, &tk2, sizeof(void *));
                        memcpy((char *)bcd + 0xA0, &tokUid, 4);
                    }
                    Log("[graft] 自动补充召唤物预加载：%s -> 宿主 %s", tokKey, tid);
                }
            }
        }
        return true;
    }
    return false;
}

static void *DetourConvertToBattlePlayerData(void *slots, void *levelData, int difficulty,
                                            void *assistChar, bool isMemory, int playerSide,
                                            bool resetIdFlag, bool skillSelPredef, void *mi)
{
    typedef void *(*Fn)(void *, void *, int, void *, bool, int, bool, bool, void *);
    Fn orig = (Fn)g_origConvPlayerData;
    if (!orig) return nullptr;

    // 进战转换前：按跨干员模组改装规则临时改写 AdvancedCharacterInst.uniEquipIds (+0x58)，转换后立即还原
    struct SlotEquipRestore { void *slot; void *oldArr; };
    SlotEquipRestore restores[32];
    int restoreN = 0;

    if (g_equipOn && g_equipN > 0)
    {
        GrLock();
        EquipGraftRule eqRules[GRAFT_EQUIP_MAX];
        int en = g_equipN;
        if (en > 0) memcpy(eqRules, g_equipRules, (size_t)en * sizeof(EquipGraftRule));
        GrUnlock();

        auto patchOneSlot = [&](void *slot) {
            if (!GObjReadable(slot) || restoreN >= 32) return;
            char cid[48] = { 0 };
            GCsToUtf8(*(Il2CppString **)((const char *)slot + 0x10), cid, sizeof(cid));
            if (!cid[0]) return;
            for (int ri = 0; ri < en; ++ri)
            {
                if (strcmp(eqRules[ri].targetId, cid) != 0) continue;
                void *newArr = MakeUniqueEquipPairArray(eqRules[ri].equipId, eqRules[ri].equipLv);
                if (!newArr) break;
                void *oldArr = *(void **)((const char *)slot + 0x58);
                restores[restoreN].slot = slot;
                restores[restoreN].oldArr = oldArr;
                ++restoreN;
                memcpy((char *)slot + 0x58, &newArr, sizeof(void *));
                Log("[graft] 进战模组改装：%s <- %s Lv%d (owner=%s)",
                    cid, eqRules[ri].equipId, eqRules[ri].equipLv,
                    eqRules[ri].ownerId[0] ? eqRules[ri].ownerId : "?");
                break;
            }
        };

        if (GObjReadable(slots))
        {
            Il2CppApi &api = ir::Api();
            Il2CppClass *sc = *(Il2CppClass **)slots;
            FieldInfo *fi = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(sc, "_items") : nullptr;
            FieldInfo *fs = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(sc, "_size") : nullptr;
            if (fi && fs && api.il2cpp_field_get_offset)
            {
                void *arr = *(void **)((const char *)slots + api.il2cpp_field_get_offset(fi));
                const int n = *(const int *)((const char *)slots + api.il2cpp_field_get_offset(fs));
                if (GObjReadable(arr) && n > 0 && n <= 32)
                {
                    void **items = (void **)((const char *)arr + 0x20);
                    for (int i = 0; i < n; ++i) patchOneSlot(items[i]);
                }
            }
            else
            {
                uint32_t an = GArrayLen(slots);
                if (an > 0 && an <= 32)
                {
                    void **items = (void **)((const char *)slots + 0x20);
                    for (uint32_t i = 0; i < an; ++i) patchOneSlot(items[i]);
                }
            }
        }
        if (GObjReadable(assistChar)) patchOneSlot(assistChar);
    }

    void *bpd = orig(slots, levelData, difficulty, assistChar, isMemory, playerSide, resetIdFlag, skillSelPredef, mi);

    for (int i = 0; i < restoreN; ++i)
    {
        if (GObjReadable(restores[i].slot))
            memcpy((char *)restores[i].slot + 0x58, &restores[i].oldArr, sizeof(void *));
    }

    Il2CppApi &api = ir::Api();
    if (g_graftOn && g_graftN > 0 && GObjReadable(bpd))
    {
        GrLock();
        SkillGraftRule rules[GRAFT_SKILL_MAX];
        int rn = g_graftN;
        if (rn > 0) memcpy(rules, g_graftRules, (size_t)rn * sizeof(SkillGraftRule));
        GrUnlock();

        void *charArr = *(void **)((const char *)bpd + 0x18);
        uint32_t cn = GArrayLen(charArr);
        if (cn > 0)
        {
            void **cds = (void **)((const char *)charArr + 0x20);
            void *oldTokArr = *(void **)((const char *)bpd + 0x20);
            void *newToks[16];
            int ntN = 0;

            for (uint32_t ci = 0; ci < cn && ci < 32; ++ci)
            {
                void *tb = nullptr;
                ApplySkillGraftToSingleBcd(cds[ci], rules, rn, oldTokArr, playerSide, levelData, &tb);
                if (tb && ntN < 16) newToks[ntN++] = tb;
            }

            if (ntN > 0 && g_kBcd && api.il2cpp_array_new)
            {
                void *oldArr = *(void **)((const char *)bpd + 0x20);
                uint32_t oldN = GArrayLen(oldArr);
                _Il2CppArray *na = api.il2cpp_array_new(g_kBcd, (il2cpp_array_size_t)(oldN + (uint32_t)ntN));
                if (na)
                {
                    void **dst = (void **)((const char *)na + 0x20);
                    if (oldN > 0 && GObjReadable(oldArr))
                    {
                        void **src = (void **)((const char *)oldArr + 0x20);
                        for (uint32_t i = 0; i < oldN; ++i) dst[i] = src[i];
                    }
                    for (int i = 0; i < ntN; ++i) dst[oldN + (uint32_t)i] = newToks[i];
                    void *np = na;
                    memcpy((char *)bpd + 0x20, &np, sizeof(void *));
                }
            }
        }
    }

    return bpd;
}

} // namespace

// ---------------------------------------------------------------- 对外生命周期
void ArkGraftReady()
{
    EnsureGrCs();
    GrLoadIni();
    if (!g_qEvent) g_qEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);

    HMODULE ga = GetModuleHandleA("GameAssembly.dll");

    g_kCharDb        = GFindClass("Torappu.CharacterDB", "Torappu", "CharacterDB");
    g_kSkillDb       = GFindClass("Torappu.SkillDB", "Torappu", "SkillDB");
    g_kUniEquipDb    = GFindClass("Torappu.UniEquipDB", "Torappu", "UniEquipDB");
    g_kBattleEquipDb = GFindClass("Torappu.BattleUniEquipDB", "Torappu", "BattleUniEquipDB");
    if (const ArkClassEntry *ce = ArkReflectFindClass("UniqueEquipPair"))
        g_kUniqueEquipPair = ce->klass;
    g_kBcd           = GFindClass("Torappu.Battle.BattleCharacterData", "Torappu.Battle", "BattleCharacterData");
    g_kDataConv      = GFindClass("Torappu.Battle.BattleDataConverter", "Torappu.Battle", "BattleDataConverter");

    if (g_kUniEquipDb)
    {
        g_offUeDbData = GFindFieldOffWalk(g_kUniEquipDb, "m_data");
        g_mUeDbInstData = GFindMethod(g_kUniEquipDb, "get_instData", 0);
    }
    if (g_kBattleEquipDb)
        g_offBeDbMap = GFindFieldOffWalk(g_kBattleEquipDb, "m_dataMap");

    if (g_kCharDb)
    {
        g_mCharTryGet    = GFindMethod(g_kCharDb, "CharUtilOnlyTryGetValue", 2);
        g_mCharTryGetAlt = GFindMethod(g_kCharDb, "TryGetValue", 2);
        if (!g_mCharTryGet && g_mCharTryGetAlt) { g_mCharTryGet = g_mCharTryGetAlt; g_mCharTryGetAlt = nullptr; }
    }
    Il2CppClass *kCd = GFindClass("Torappu.CharacterData", "Torappu", "CharacterData");
    if (kCd)
    {
        FieldInfo *fs = ArkReflectFindField(kCd, "skills", nullptr);
        if (fs && ir::Api().il2cpp_field_get_offset) g_offCharSkills = ir::Api().il2cpp_field_get_offset(fs);
    }
    if (g_kSkillDb) g_mSkillGetOrDef = GFindMethod(g_kSkillDb, "GetSkillOrDefault", 2);
    Il2CppClass *kDcu = GFindClass("Torappu.DataConvertUtil", "Torappu", "DataConvertUtil");
    if (kDcu) g_mDcGetSkillData = GFindMethod(kDcu, "GetSkillData", 3);
    Il2CppClass *kSd = GFindClass("Torappu.SkillData", "Torappu", "SkillData");
    if (kSd) g_mSkillDup = GFindMethod(kSd, "Duplicate", 0);

    if (g_kDataConv)
    {
        g_mConvertInternal = GFindMethod(g_kDataConv, "_ConvertInternal", 8);
        MethodInfo *mConv  = GFindMethod(g_kDataConv, "ConvertToBattlePlayerData", 8);
        void *fn = (mConv && *(void **)mConv) ? *(void **)mConv : (ga ? (void *)((char *)ga + 0xB36310) : nullptr);
        if (fn && !g_origConvPlayerData)
            g_origConvPlayerData = il2cpp::hook::Detour(fn, (void *)DetourConvertToBattlePlayerData);
    }
    else if (ga && !g_origConvPlayerData)
    {
        g_origConvPlayerData = il2cpp::hook::Detour((void *)((char *)ga + 0xB36310), (void *)DetourConvertToBattlePlayerData);
    }

    Log("[graft] 就绪 convHook=%p charDb=%p skOff=0x%zx skillDb=%p ueDb=%p(off=0x%zx) beDb=%p(off=0x%zx) uePair=%p",
        g_origConvPlayerData, (void *)g_kCharDb, g_offCharSkills, (void *)g_kSkillDb,
        (void *)g_kUniEquipDb, g_offUeDbData, (void *)g_kBattleEquipDb, g_offBeDbMap, (void *)g_kUniqueEquipPair);
}

void ArkGraftTick()
{
    if (InterlockedExchange(&g_qPending, 0))
    {
        const LONG kind = InterlockedCompareExchange(&g_qKind, 0, 0);
        if (g_qOut && g_qCap > 0)
        {
            if (kind == 2) BuildCharEquipsJson(g_qChar, g_qOut, g_qCap);
            else BuildCharMetaJson(g_qChar, g_qOut, g_qCap);
        }
        if (g_qEvent) SetEvent(g_qEvent);
    }
}

// ---------------------------------------------------------------- 跨模块桥接接口
bool ArkGraftApplySkillToBcd(void *bcd, int playerSide, void *levelData, void **outTokBcd)
{
    if (outTokBcd) *outTokBcd = nullptr;
    if (!g_graftOn || g_graftN <= 0 || !GObjReadable(bcd)) return false;
    GrLock();
    SkillGraftRule rules[GRAFT_SKILL_MAX];
    int rn = g_graftN;
    if (rn > 0) memcpy(rules, g_graftRules, (size_t)rn * sizeof(SkillGraftRule));
    GrUnlock();
    return ApplySkillGraftToSingleBcd(bcd, rules, rn, nullptr, playerSide, levelData, outTokBcd);
}

bool ArkGraftLookupEquipRule(const char *charId, char *outEquipId, int idCap, int *outLv,
                             char *outOwnerId, int ownCap)
{
    if (outEquipId && idCap > 0) outEquipId[0] = 0;
    if (outLv) *outLv = 0;
    if (outOwnerId && ownCap > 0) outOwnerId[0] = 0;
    if (!g_equipOn || g_equipN <= 0 || !charId || !charId[0]) return false;
    GrLock();
    bool hit = false;
    for (int i = 0; i < g_equipN; ++i)
    {
        if (strcmp(g_equipRules[i].targetId, charId) == 0 && g_equipRules[i].equipId[0])
        {
            if (outEquipId && idCap > 0) snprintf(outEquipId, (size_t)idCap, "%s", g_equipRules[i].equipId);
            if (outLv) *outLv = g_equipRules[i].equipLv;
            if (outOwnerId && ownCap > 0) snprintf(outOwnerId, (size_t)ownCap, "%s", g_equipRules[i].ownerId);
            hit = true;
            break;
        }
    }
    GrUnlock();
    if (hit && outOwnerId && ownCap > 0 && !outOwnerId[0] && outEquipId && outEquipId[0])
        ArkGraftLookupEquipOwner(outEquipId, outOwnerId, ownCap);
    return hit;
}

bool ArkGraftLookupEquipOwner(const char *equipId, char *outOwnerId, int ownCap)
{
    if (outOwnerId && ownCap > 0) outOwnerId[0] = 0;
    if (!equipId || !equipId[0] || !outOwnerId || ownCap <= 0) return false;
    LookupEquipInfo(equipId, nullptr, 0, nullptr, 0, outOwnerId, ownCap);
    return outOwnerId[0] != 0;
}

void *ArkGraftLookupEquipPack(const char *equipId)
{
    if (!equipId || !equipId[0]) return nullptr;
    if (!g_kBattleEquipDb) g_kBattleEquipDb = GFindClass("Torappu.BattleUniEquipDB", "Torappu", "BattleUniEquipDB");
    if (!g_kBattleEquipDb) return nullptr;
    if (!g_offBeDbMap) g_offBeDbMap = GFindFieldOffWalk(g_kBattleEquipDb, "m_dataMap");
    void *db = GReadSingleton(g_kBattleEquipDb);
    if (!GObjReadable(db) || !g_offBeDbMap) return nullptr;
    void *map = *(void **)((const char *)db + g_offBeDbMap);
    void *pack = DictFindStrKey(map, equipId);
    return GObjReadable(pack) ? pack : nullptr;
}

int ArkGraftCollectEquipOwnersForChar(const char *charId, char outOwners[][48], int maxN)
{
    if (!g_equipOn || g_equipN <= 0 || !charId || !charId[0] || !outOwners || maxN <= 0) return 0;
    char eqId[64] = { 0 }, own[48] = { 0 };
    int lv = 0;
    if (!ArkGraftLookupEquipRule(charId, eqId, sizeof(eqId), &lv, own, sizeof(own))) return 0;
    if (!own[0] || strcmp(own, charId) == 0) return 0;
    snprintf(outOwners[0], 48, "%s", own);
    return 1;
}

// ---------------------------------------------------------------- Web API
int ArkWebGraftStateJson(char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    GrLock();
    int o = 0;
    o += snprintf(out + o, (size_t)(cap - o), "{\"graftOn\":%d,\"graftRules\":[", g_graftOn ? 1 : 0);

    for (int i = 0; i < g_graftN && o + 260 < cap; ++i)
    {
        const SkillGraftRule &r = g_graftRules[i];
        char tn[96], sn[96];
        LookupCharName(r.targetId, tn, sizeof(tn));
        LookupCharName(r.srcId, sn, sizeof(sn));
        char et[96], etn[160], es[96], esn[160], esk[128];
        GJsonEsc(et, sizeof(et), r.targetId);
        GJsonEsc(etn, sizeof(etn), tn);
        GJsonEsc(es, sizeof(es), r.srcId);
        GJsonEsc(esn, sizeof(esn), sn);
        GJsonEsc(esk, sizeof(esk), r.srcSkillId);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"idx\":%d,\"tgt\":\"%s\",\"tgtNm\":\"%s\",\"src\":\"%s\",\"srcNm\":\"%s\","
            "\"sIdx\":%d,\"sId\":\"%s\",\"lvl\":%d,\"inf\":%d}",
            i ? "," : "", i, et, etn, es, esn, r.srcSkillIdx, esk, r.lvl, r.infDur);
    }
    o += snprintf(out + o, (size_t)(cap - o), "],\"equipOn\":%d,\"equipRules\":[", g_equipOn ? 1 : 0);
    for (int i = 0; i < g_equipN && o + 340 < cap; ++i)
    {
        const EquipGraftRule &r = g_equipRules[i];
        char tn[96] = { 0 }, on[96] = { 0 }, enm[128] = { 0 }, etyp[64] = { 0 }, ownId[48] = { 0 };
        LookupCharName(r.targetId, tn, sizeof(tn));
        LookupEquipInfo(r.equipId, enm, sizeof(enm), etyp, sizeof(etyp), ownId, sizeof(ownId));
        const char *effOwn = r.ownerId[0] ? r.ownerId : ownId;
        if (effOwn[0]) LookupCharName(effOwn, on, sizeof(on));
        char et[96], etn[160], eeid[128], eenm[192], eetyp[96], eo[96], eon[160];
        GJsonEsc(et, sizeof(et), r.targetId);
        GJsonEsc(etn, sizeof(etn), tn);
        GJsonEsc(eeid, sizeof(eeid), r.equipId);
        GJsonEsc(eenm, sizeof(eenm), enm[0] ? enm : r.equipId);
        GJsonEsc(eetyp, sizeof(eetyp), etyp);
        GJsonEsc(eo, sizeof(eo), effOwn);
        GJsonEsc(eon, sizeof(eon), on);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"idx\":%d,\"tgt\":\"%s\",\"tgtNm\":\"%s\",\"eqId\":\"%s\",\"eqNm\":\"%s\","
            "\"eqType\":\"%s\",\"lv\":%d,\"own\":\"%s\",\"ownNm\":\"%s\"}",
            i ? "," : "", i, et, etn, eeid, eenm, eetyp, r.equipLv, eo, eon);
    }
    snprintf(out + o, (size_t)(cap - o), "]}");
    GrUnlock();
    return (int)strlen(out);
}

static int GraftRunSyncQuery(int kind, const char *charId, char *out, int cap, int timeoutMs)
{
    if (!charId || !charId[0] || !out || cap <= 0) return 0;
    EnsureGrCs();
    EnterCriticalSection(&g_qCs);
    if (!g_qEvent) g_qEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    ResetEvent(g_qEvent);
    snprintf(g_qChar, sizeof(g_qChar), "%s", charId);
    g_qOut = out;
    g_qCap = cap;
    InterlockedExchange(&g_qKind, kind);
    InterlockedExchange(&g_qPending, 1);

    DWORD wait = WaitForSingleObject(g_qEvent, (DWORD)(timeoutMs > 0 ? timeoutMs : 5000));
    g_qOut = nullptr;
    int len = (wait == WAIT_OBJECT_0) ? (int)strlen(out) : 0;
    LeaveCriticalSection(&g_qCs);
    return len;
}

int ArkWebGraftCharMetaJson(const char *charId, char *out, int cap, int timeoutMs)
{
    return GraftRunSyncQuery(1, charId, out, cap, timeoutMs);
}

int ArkWebGraftCharEquipsJson(const char *charId, char *out, int cap, int timeoutMs)
{
    return GraftRunSyncQuery(2, charId, out, cap, timeoutMs);
}

int ArkWebGraftSkillCfg(int on, const char *action, const char *targetId, const char *srcId,
                        int srcSkillIdx, const char *srcSkillId, int lvl, int infDur, int delIdx,
                        char *out, int cap)
{
    GrLock();
    if (on >= 0) InterlockedExchange(&g_graftOn, on ? 1 : 0);
    if (action && !strcmp(action, "clear"))
    {
        g_graftN = 0;
    }
    else if (action && !strcmp(action, "del") && delIdx >= 0 && delIdx < g_graftN)
    {
        for (int i = delIdx; i + 1 < g_graftN; ++i) g_graftRules[i] = g_graftRules[i + 1];
        --g_graftN;
    }
    else if (action && !strcmp(action, "add") && targetId && targetId[0] && srcSkillId && srcSkillId[0])
    {
        int found = -1;
        for (int i = 0; i < g_graftN; ++i)
            if (strcmp(g_graftRules[i].targetId, targetId) == 0) { found = i; break; }
        if (found < 0 && g_graftN < GRAFT_SKILL_MAX) found = g_graftN++;
        if (found >= 0)
        {
            SkillGraftRule &r = g_graftRules[found];
            snprintf(r.targetId, sizeof(r.targetId), "%s", targetId);
            snprintf(r.srcId, sizeof(r.srcId), "%s", srcId ? srcId : "");
            r.srcSkillIdx = srcSkillIdx >= 0 ? srcSkillIdx : 0;
            snprintf(r.srcSkillId, sizeof(r.srcSkillId), "%s", srcSkillId);
            r.lvl = (lvl >= 1 && lvl <= 10) ? lvl : 10;
            r.infDur = infDur ? 1 : 0;
            InterlockedExchange(&g_graftOn, 1);
        }
    }
    GrSaveSkillIniLocked();
    GrUnlock();
    return ArkWebGraftStateJson(out, cap);
}

int ArkWebGraftEquipCfg(int on, const char *action, const char *targetId, const char *equipId,
                        int equipLv, const char *ownerId, int delIdx, char *out, int cap)
{
    GrLock();
    if (on >= 0) InterlockedExchange(&g_equipOn, on ? 1 : 0);
    if (action && !strcmp(action, "clear"))
    {
        g_equipN = 0;
    }
    else if (action && !strcmp(action, "del") && delIdx >= 0 && delIdx < g_equipN)
    {
        for (int i = delIdx; i + 1 < g_equipN; ++i) g_equipRules[i] = g_equipRules[i + 1];
        --g_equipN;
    }
    else if (action && !strcmp(action, "add") && targetId && targetId[0] && equipId && equipId[0])
    {
        int found = -1;
        for (int i = 0; i < g_equipN; ++i)
            if (strcmp(g_equipRules[i].targetId, targetId) == 0) { found = i; break; }
        if (found < 0 && g_equipN < GRAFT_EQUIP_MAX) found = g_equipN++;
        if (found >= 0)
        {
            EquipGraftRule &r = g_equipRules[found];
            memset(&r, 0, sizeof(r));
            snprintf(r.targetId, sizeof(r.targetId), "%s", targetId);
            snprintf(r.equipId, sizeof(r.equipId), "%s", equipId);
            r.equipLv = (equipLv >= 1 && equipLv <= 3) ? equipLv : 3;
            if (ownerId && ownerId[0]) snprintf(r.ownerId, sizeof(r.ownerId), "%s", ownerId);
            else LookupEquipInfo(equipId, nullptr, 0, nullptr, 0, r.ownerId, sizeof(r.ownerId));
            InterlockedExchange(&g_equipOn, 1);
        }
    }
    GrSaveEquipIniLocked();
    GrUnlock();
    return ArkWebGraftStateJson(out, cap);
}
