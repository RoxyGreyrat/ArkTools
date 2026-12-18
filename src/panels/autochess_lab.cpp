// panels/autochess_lab.cpp — 卫戍协议普通关卡测试（盟约/大盟约注入 + 回合出怪数值导入）& 卫戍战中空降（特质/精锐）
// ============================================================================
// 硬约束（手动映射 DLL）：
//   · 无 STL、无异常、无 RTTI、无函数内非平凡 static、零 .tls
//   · 所有 IL2CPP 调用在游戏逻辑线程（ArkAcLabPump / Detour 钩子）执行
//   · 绝不伪造卫戍服务端叠层包（不触发 AddBondStackCount 判负）
// ============================================================================
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cmath>
#include <stdint.h>

#include "il2cpp/il2cpp_runtime.h"
#include "core/log.h"
#include "core/reflect.h"
#include "hook/il2cpp_hook.h"
#include "mod_config.h"
#include "panels/sandbox_lab.h"
#include "panels/autochess_lab.h"

namespace ir = il2cpp::runtime;

namespace
{

// ---------------------------------------------------------------- 基础安全辅助
static bool APlausible(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 7) == 0);
}

static bool AMemReadable(const void *p, void *out, size_t n)
{
    if (!p) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), p, out, n, &got) && got == n;
}

static bool AObjReadable(void *obj)
{
    if (!APlausible(obj)) return false;
    void *klass = nullptr;
    if (!AMemReadable(obj, &klass, sizeof(klass)) || !APlausible(klass)) return false;
    void *vt = nullptr;
    return AMemReadable(klass, &vt, sizeof(vt)) && vt != nullptr;
}

static bool AMonoAlive(void *obj)
{
    if (!AObjReadable(obj)) return false;
    void *nat = nullptr;
    return AMemReadable((const char *)obj + 0x10, &nat, sizeof(nat)) && APlausible(nat);
}

// 防止在截断缓冲时切碎多字节 UTF-8 字符（导致 JSON 解析失败）
static int ATrimUtf8(char *buf, int len)
{
    if (!buf || len <= 0) return 0;
    int end = len;
    // 回退末尾悬空的续字节 (10xxxxxx)
    while (end > 0 && ((unsigned char)buf[end - 1] & 0xC0) == 0x80)
        --end;
    if (end < len)
    {
        // end 之前若是一个多字节引导字节，检查其总长度是否完整
        if (end > 0)
        {
            unsigned char lead = (unsigned char)buf[end - 1];
            int need = 1;
            if ((lead & 0xE0) == 0xC0) need = 2;
            else if ((lead & 0xF0) == 0xE0) need = 3;
            else if ((lead & 0xF8) == 0xF0) need = 4;
            if (len - (end - 1) < need) --end;
            else end = len;
        }
    }
    else if (end > 0 && ((unsigned char)buf[end - 1] & 0x80) != 0)
    {
        // 末尾单独一个多字节引导字节
        --end;
    }
    buf[end] = 0;
    return end;
}

static int AJsonEsc(char *dst, int cap, const char *src)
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
            else if (c == '\r') continue;
            else if (c == '\t') { dst[o++] = '\\'; dst[o++] = 't'; }
            else if (c < 0x20) continue;
            else dst[o++] = (char)c;
        }
    }
    return ATrimUtf8(dst, o);
}

// 去除富文本标签 <@...> / </>，让描述简洁可读
static void AStripTags(const char *src, char *dst, int cap)
{
    if (!dst || cap <= 0) return;
    int o = 0;
    bool inTag = false;
    if (src)
    {
        for (const char *p = src; *p && o + 1 < cap; ++p)
        {
            if (*p == '<') { inTag = true; continue; }
            if (*p == '>') { inTag = false; continue; }
            if (!inTag)
            {
                if (*p == '\r') continue;
                if (*p == '\n') dst[o++] = ' ';
                else dst[o++] = *p;
            }
        }
    }
    ATrimUtf8(dst, o);
}

static void ACsToUtf8(Il2CppString *s, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!AObjReadable(s)) return;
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

static Il2CppString *ANewStr(const char *utf8)
{
    if (!utf8 || !ir::Api().il2cpp_string_new) return nullptr;
    return ir::Api().il2cpp_string_new(utf8);
}

static Il2CppClass *AFindClass(const char *fullName, const char *ns, const char *name)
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

static void *AReadSingleton(Il2CppClass *klass)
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
            if (AObjReadable(inst)) return inst;
        }
    }
    return nullptr;
}

static MethodInfo *AFindMethod(Il2CppClass *k, const char *name, int argc)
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

static size_t AFieldOff(Il2CppClass *k, const char *name, size_t fallback)
{
    if (!k) return fallback;
    Il2CppClass *own = nullptr;
    FieldInfo *f = ArkReflectFindField(k, name, &own);
    if (!f || !ir::Api().il2cpp_field_get_offset) return fallback;
    return ir::Api().il2cpp_field_get_offset(f);
}

static bool AUnboxBool(Il2CppObject *o)
{
    if (!o || !ir::Api().il2cpp_object_unbox) return false;
    const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(o);
    return p && *p != 0;
}

static int32_t AReadObscuredInt(const void *base, size_t off)
{
    int32_t raw[2] = { 0, 0 };
    if (!AMemReadable((const char *)base + off, raw, sizeof(raw))) return 0;
    return raw[1] ^ raw[0];
}

static float AReadObscuredFloat(const void *base, size_t off)
{
    int32_t raw[2] = { 0, 0 };
    if (!AMemReadable((const char *)base + off, raw, sizeof(raw))) return 0.0f;
    int32_t bits = raw[1] ^ raw[0];
    float f = 0.0f;
    memcpy(&f, &bits, 4);
    return f;
}

// ---------------------------------------------------------------- 数据缓存结构
#define AC_MAX_BONDS         64
#define AC_MAX_CHESS         256
#define AC_MAX_CHAR_MAP      384
#define AC_MAX_MODES         24
#define AC_MAX_ROUNDS        48
#define AC_MAX_ENEMY_TYPES   16
#define AC_MAX_ENABLED_BONDS 32
#define AC_MAX_AIRDROP_UIDS  64

struct AcBondEntry
{
    char bondId[48];
    char name[64];
    char desc[320];
    char effectId[64];
    int  activeCount;
    int  tiers[4];
    int  tierN;
    int  maxTier;
    int  noStack;
    int  chessCount;
};

struct AcChessEntry
{
    char chessId[48];
    char goldenChessId[48];
    char charId[48];
    char name[64];
    int  chessLevel;
    int  defaultSkillIdx;
    char defaultEquipId[64];
    // 普通练度
    int  nPhase, nLevel, nSkillLv, nEquipLv;
    // 精锐(金卡)练度
    int  gPhase, gLevel, gSkillLv, gEquipLv;
    char bondIds[160];      // 逗号分隔
    char nGarrison[4][64];
    int  nGarrisonN;
    char gGarrison[4][64];
    int  gGarrisonN;
    int  nHasBattleRune;
    int  gHasBattleRune;
    char traitDesc[220];
    char gTraitDesc[220];
};

struct AcCharBondMap
{
    char charId[48];
    char bonds[6][48];
    int  bondN;
};

struct AcRoundEntry
{
    int  round;
    char levelId[80];
    char bossId[48];
    char bossName[64];
    int  isSpPrepare;
};

struct AcEnemyTypeEntry
{
    char type[32];
    char name[48];
    char desc[160];
    int  sortId;
    int  involveRandom;
};

struct AcModeEntry
{
    char modeId[48];
    char name[64];
    char code[24];
    int  difficulty;
    float factor;
    AcRoundEntry rounds[AC_MAX_ROUNDS];
    int  roundN;
};

struct AcEnabledBond
{
    char bondId[48];
    int  stackCount;
    int  charCount;         // 模拟生效人数（如 3人 / 6人 大盟约，默认取最高档位）
};

struct AcAirdropRecord
{
    uint32_t uid;
    char     charId[48];
    char     chessId[48];
    int      isGolden;
    char     bonds[6][48];
    int      bondN;
};

struct AcPendingAirdrop
{
    volatile LONG active;
    unsigned long sinceMs;
    char chessId[48];
    char charId[48];
    int  isGolden;
    int  withTrait;
    int  useMaxStat;
    int  row, col, dir, team;
    int  phase, level, pot, skill, skillLv, equipLv;
    char equipId[64];
    char bonds[6][48];
    int  bondN;
    char garrisons[4][64];
    int  garrisonN;
};

// ---------------------------------------------------------------- 全局状态
static CRITICAL_SECTION g_acCs;
static volatile LONG    g_acCsInit = 0;

static void EnsureAcCs()
{
    if (InterlockedCompareExchange(&g_acCsInit, 2, 2) == 2) return;
    if (InterlockedCompareExchange(&g_acCsInit, 1, 0) == 0)
    {
        InitializeCriticalSection(&g_acCs);
        InterlockedExchange(&g_acCsInit, 2);
    }
    else
    {
        while (InterlockedCompareExchange(&g_acCsInit, 2, 2) != 2) Sleep(0);
    }
}
static void AcLock()   { EnsureAcCs(); EnterCriticalSection(&g_acCs); }
static void AcUnlock() { LeaveCriticalSection(&g_acCs); }

// 反射句柄
static Il2CppClass *g_kBc               = nullptr;
static MethodInfo  *g_mBcIsAc           = nullptr;
static MethodInfo  *g_mBcGetDeck        = nullptr; // BattleController.GetDeck(PlayerSide)
static MethodInfo  *g_mBcAddGlobalBuff  = nullptr; // BattleController.CreateAndAttachAllUnitGlobalBuff(GlobalBuffData)
static MethodInfo  *g_mBcInitGlobalBuff = nullptr; // BattleController.CreateAndInitGlobalBuff(GlobalBuffData)
static size_t       g_offBcRuneMgr      = 0x100;
static size_t       g_offBcUnitMgr      = 0x2C0;
static size_t       g_offBcPlayerSide   = 0x18;
static Il2CppClass *g_kUm               = nullptr;
static size_t       g_offUmChars        = 0x18;
static Il2CppClass *g_kChar             = nullptr;
static MethodInfo  *g_mCharHasSkill     = nullptr; // Character.get_hasSkill()
static Il2CppClass *g_kAcTrig           = nullptr; // AutoChessBattleTrigger
static MethodInfo  *g_mAcTrigGetTypes   = nullptr; // _GetOrCacheTriggerType(Character)
static MethodInfo  *g_mAcTrigTrySkill   = nullptr; // _TryTriggerSkill(Character, List<AutoChessSkillTriggerType>)
static void        *g_origAcTryTrigger  = nullptr; // AutoChessBattleTrigger._TryTriggerAvailableSkills()

// 卫戍局内控制台部署干员（含空降棋子与全图鉴干员）自动开技能追踪
#define AC_MAX_AUTO_SKILL_CHARS 64
struct AcAutoSkillEntry
{
    uint32_t uid;
    int      cd;
};
static AcAutoSkillEntry g_acAutoChars[AC_MAX_AUTO_SKILL_CHARS];
static int              g_acAutoCharN = 0;
static void            *g_lastAcAutoBc = nullptr;

static Il2CppClass *g_kActDb            = nullptr;
static Il2CppClass *g_kStageDb          = nullptr;
static Il2CppClass *g_kEnemyDb          = nullptr;
static MethodInfo  *g_mEnemyTryRef      = nullptr; // EnemyDB.TryGet(EnemyDataDbReference, out EnemyData)
static MethodInfo  *g_mEnemyTryId       = nullptr; // EnemyDB.TryGet(string, int, out EnemyData)
static MethodInfo  *g_mEnemyGetName     = nullptr; // EnemyDB.GetEnemyName(string)
static Il2CppClass *g_kCharDb           = nullptr;
static size_t       g_offCharDataMap    = 0;       // SimpleKVTable.m_dataMap
static MethodInfo  *g_mCharTryGet       = nullptr; // CharacterDB.CharUtilOnlyTryGetValue(string, out CharacterData)
static Il2CppClass *g_kAcGameMgr        = nullptr;

static Il2CppClass *g_kLevelUtils       = nullptr;
static MethodInfo  *g_mLoadLevel        = nullptr;

static Il2CppClass *g_kRuneMgr          = nullptr;
static MethodInfo  *g_mRmCreate         = nullptr;
static Il2CppClass *g_kRuneData         = nullptr;
static MethodInfo  *g_mRdCtor           = nullptr;
static MethodInfo  *g_mRdInitIfNot      = nullptr;
static Il2CppClass *g_kRuneSel          = nullptr;
static MethodInfo  *g_mSelCtor          = nullptr;
static Il2CppClass *g_kBb               = nullptr;
static MethodInfo  *g_mBbCtor1          = nullptr; // Blackboard(IList<DataPair>)
static MethodInfo  *g_mBbAssignF        = nullptr; // Blackboard.Assign(string, float)
static MethodInfo  *g_mBbAssignS        = nullptr; // Blackboard.Assign(string, string)
static MethodInfo  *g_mBbTryGetStr      = nullptr; // Blackboard.TryGetString(string, out string)
static Il2CppClass *g_kStrList          = nullptr; // List<string>
static MethodInfo  *g_mStrListCtor      = nullptr;
static MethodInfo  *g_mStrListAdd       = nullptr;

// 卫戍空降待挂载的 Rune* 临时缓存（同一帧 FinishDeployRuntimeChar 内同步使用）
static void        *g_pendAirdropRunes[8] = { nullptr };
static int          g_pendAirdropRunesN   = 0;

// 目录缓存
static AcBondEntry   g_bonds[AC_MAX_BONDS];
static int           g_bondN = 0;
static AcChessEntry  g_chess[AC_MAX_CHESS];
static int           g_chessN = 0;
static AcCharBondMap g_charBonds[AC_MAX_CHAR_MAP];
static int           g_charBondN = 0;
static AcModeEntry      g_modes[AC_MAX_MODES];
static int              g_modeN = 0;
static AcEnemyTypeEntry g_enemyTypes[AC_MAX_ENEMY_TYPES];
static int              g_enemyTypeN = 0;
static volatile LONG g_catalogLoaded = 0;
static volatile LONG g_catalogReq = 0;
static volatile LONG g_catalogSeq = 0;

// 普通关卡卫戍盟约配置
static volatile LONG g_normEnabled  = 0;
static volatile LONG g_normShareAll = 0;
static AcEnabledBond g_normBonds[AC_MAX_ENABLED_BONDS];
static int           g_normBondN = 0;
static void         *g_lastInjectedRm = nullptr;
static int           g_lastInjectedRuneCnt = 0;
static char          g_acMsg[180] = "就绪：选择需要生效的卫戍盟约与层数，进入普通关卡自动注入";

// 卫戍空降记录
static AcAirdropRecord  g_airdropRecs[AC_MAX_AIRDROP_UIDS];
static int              g_airdropRecN = 0;
static AcPendingAirdrop g_pendAirdrop;
static volatile LONG    g_reqAirdropPrep = 0;

// 卫戍回合出怪查询请求槽
static volatile LONG g_reqRoundEn = 0;
static volatile LONG g_roundEnSeq = 0;
static char          g_reqRoundModeId[64]    = { 0 };
static int           g_reqRoundNum           = 0;
static char          g_reqRoundLevelId[80]   = { 0 };
static char          g_reqRoundEnemyType[32] = { 0 };
static int           g_reqRoundPackIdx       = 0;
static int           g_reqRoundNormIdx       = 0;
static int           g_reqRoundEliteIdx      = 0;
static char          g_roundRespBuf[64 * 1024];

// Hook 原始指针
static void *g_origRmPreprocess   = nullptr;
static void *g_origAssignStackCnt = nullptr;
static void *g_origFilterBondIds  = nullptr;
static void *g_origAssignCharCnt  = nullptr;
static void *g_origAssignSameCnt  = nullptr;
static void *g_origAssignActCnt   = nullptr;
static void *g_origIsInBattle     = nullptr;
static int   g_hooksInstalled     = 0;

// ---------------------------------------------------------------- 工具：字典与列表枚举
static bool GetDictRaw(void *dict, void **outEntries, int *outCnt)
{
    *outEntries = nullptr;
    *outCnt = 0;
    if (!AObjReadable(dict)) return false;
    Il2CppApi &api = ir::Api();
    Il2CppClass *k = *(Il2CppClass **)dict;
    FieldInfo *fe = nullptr, *fc = nullptr;
    for (Il2CppClass *c = k; c && (!fe || !fc); c = api.il2cpp_class_get_parent ? api.il2cpp_class_get_parent(c) : nullptr)
    {
        if (!fe) fe = api.il2cpp_class_get_field_from_name(c, "_entries");
        if (!fc) fc = api.il2cpp_class_get_field_from_name(c, "_count");
    }
    if (!fe || !fc) return false;
    void *entries = *(void **)((const char *)dict + api.il2cpp_field_get_offset(fe));
    int cnt = *(const int *)((const char *)dict + api.il2cpp_field_get_offset(fc));
    if (!AObjReadable(entries) || cnt <= 0 || cnt > 8192) return false;
    *outEntries = entries;
    *outCnt = cnt;
    return true;
}

static bool GetListRaw(void *list, void **outItems, int *outSz)
{
    *outItems = nullptr;
    *outSz = 0;
    if (!AObjReadable(list)) return false;
    void *items = *(void **)((const char *)list + 0x10);
    int sz = *(const int *)((const char *)list + 0x18);
    if (!AObjReadable(items) || sz <= 0 || sz > 8192) return false;
    *outItems = items;
    *outSz = sz;
    return true;
}

static void *DictFindStr(void *dict, const char *targetKey)
{
    if (!targetKey || !targetKey[0]) return nullptr;
    void *entries = nullptr;
    int cnt = 0;
    if (!GetDictRaw(dict, &entries, &cnt)) return nullptr;
    for (int i = 0; i < cnt; ++i)
    {
        const char *e = (const char *)entries + 0x20 + (size_t)i * 0x18;
        if (*(const int *)e < 0) continue;
        Il2CppString *ks = *(Il2CppString **)(e + 0x08);
        if (!AObjReadable(ks)) continue;
        char kb[96] = { 0 };
        ACsToUtf8(ks, kb, sizeof(kb));
        if (strcmp(kb, targetKey) == 0)
            return *(void **)(e + 0x10);
    }
    return nullptr;
}

static void *ListDictFindStr(void *ld, const char *targetKey)
{
    if (!targetKey || !targetKey[0]) return nullptr;
    void *items = nullptr;
    int sz = 0;
    if (!GetListRaw(ld, &items, &sz)) return nullptr;
    for (int i = 0; i < sz; ++i)
    {
        const char *kv = (const char *)items + 0x20 + (size_t)i * 0x10;
        Il2CppString *ks = *(Il2CppString **)(kv + 0x00);
        if (!AObjReadable(ks)) continue;
        char kb[96] = { 0 };
        ACsToUtf8(ks, kb, sizeof(kb));
        if (strcmp(kb, targetKey) == 0)
            return *(void **)(kv + 0x08);
    }
    return nullptr;
}

static bool IsCurrentlyInAutoChess()
{
    void *bc = AReadSingleton(g_kBc);
    if (!AMonoAlive(bc)) return false;
    if (g_mBcIsAc) return AUnboxBool(ir::Invoke(g_mBcIsAc, bc, nullptr));
    return false;
}

// ---------------------------------------------------------------- 获取 ActAutoChessData（局外/普通关/卫戍内通用，纯只读内存，零泛型静态调用）
static void *AcGetActData()
{
    // 1. 若当前已在卫戍对局中，直接从 AutoChessGameManager.s_instance 读 dataCenter(+0x40) -> actData(+0x18)
    //    绝不调用 AutoChessDataCenter.get_instanceOrNull()（局外/启动期会抛托管异常）
    if (g_kAcGameMgr && IsCurrentlyInAutoChess())
    {
        void *gm = AReadSingleton(g_kAcGameMgr);
        void *dc = nullptr, *ad = nullptr;
        if (AObjReadable(gm) && AMemReadable((const char *)gm + 0x40, &dc, sizeof(dc)) && AObjReadable(dc) &&
            AMemReadable((const char *)dc + 0x18, &ad, sizeof(ad)) && AObjReadable(ad))
            return ad;
    }

    // 2. 全局读取 ActivityDB.s_instance -> ConstTable.m_data -> activity(+0x48) -> defaultAutoChessData(+0x168)
    //    绝不调用 ConstTable<T,D>.get_data()（泛型静态方法在未就绪时会空指针解引用 +0x58 导致闪退）
    if (!g_kActDb) return nullptr;
    void *dbInst = AReadSingleton(g_kActDb);
    if (!AObjReadable(dbInst)) return nullptr;

    void *actTbl = nullptr;
    Il2CppClass *own = nullptr;
    FieldInfo *fm = ArkReflectFindField(g_kActDb, "m_data", &own);
    size_t dataOff = (fm && ir::Api().il2cpp_field_get_offset) ? ir::Api().il2cpp_field_get_offset(fm) : 0x50;
    if (!AMemReadable((const char *)dbInst + dataOff, &actTbl, sizeof(actTbl)) || !AObjReadable(actTbl))
        return nullptr;

    void *detail = nullptr;
    if (!AMemReadable((const char *)actTbl + 0x48, &detail, sizeof(detail)) || !AObjReadable(detail))
        return nullptr;

    void *acOuterDict = nullptr;
    if (!AMemReadable((const char *)detail + 0x168, &acOuterDict, sizeof(acOuterDict)) || !AObjReadable(acOuterDict))
        return nullptr;

    void *oEnt = nullptr;
    int oCnt = 0;
    if (!GetDictRaw(acOuterDict, &oEnt, &oCnt)) return nullptr;

    void *bestAct = nullptr;
    int bestScore = -1;
    for (int i = 0; i < oCnt; ++i)
    {
        const char *e = (const char *)oEnt + 0x20 + (size_t)i * 0x18;
        int hc = -1;
        void *patchDict = nullptr;
        if (!AMemReadable(e, &hc, sizeof(hc)) || hc < 0) continue;
        if (!AMemReadable(e + 0x10, &patchDict, sizeof(patchDict)) || !AObjReadable(patchDict)) continue;
        void *iEnt = nullptr;
        int iCnt = 0;
        if (!GetDictRaw(patchDict, &iEnt, &iCnt)) continue;
        for (int j = 0; j < iCnt; ++j)
        {
            const char *ie = (const char *)iEnt + 0x20 + (size_t)j * 0x18;
            int ihc = -1;
            void *ad = nullptr;
            if (!AMemReadable(ie, &ihc, sizeof(ihc)) || ihc < 0) continue;
            if (!AMemReadable(ie + 0x10, &ad, sizeof(ad)) || !AObjReadable(ad)) continue;
            void *bonds = nullptr, *shop = nullptr;
            AMemReadable((const char *)ad + 0xB0, &bonds, sizeof(bonds));
            AMemReadable((const char *)ad + 0xF0, &shop, sizeof(shop));
            int bn = 0, sn = 0;
            if (AObjReadable(bonds)) AMemReadable((const char *)bonds + 0x18, &bn, sizeof(bn));
            if (AObjReadable(shop))  AMemReadable((const char *)shop  + 0x18, &sn, sizeof(sn));
            int score = bn * 10 + sn;
            if (score > bestScore)
            {
                bestScore = score;
                bestAct = ad;
            }
        }
    }
    return bestAct;
}

// 获取全局 Torappu.AutoChessData（ActivityTable + 0xE0，含 enemyTypeDatas / randomEnemyAttributeDict / constData）
static void *AcGetGameData()
{
    if (g_kAcGameMgr && IsCurrentlyInAutoChess())
    {
        void *gm = AReadSingleton(g_kAcGameMgr);
        void *dc = nullptr, *gd = nullptr;
        if (AObjReadable(gm) && AMemReadable((const char *)gm + 0x40, &dc, sizeof(dc)) && AObjReadable(dc) &&
            AMemReadable((const char *)dc + 0x20, &gd, sizeof(gd)) && AObjReadable(gd))
            return gd;
    }
    if (!g_kActDb) return nullptr;
    void *dbInst = AReadSingleton(g_kActDb);
    if (!AObjReadable(dbInst)) return nullptr;
    void *actTbl = nullptr;
    Il2CppClass *own = nullptr;
    FieldInfo *fm = ArkReflectFindField(g_kActDb, "m_data", &own);
    size_t dataOff = (fm && ir::Api().il2cpp_field_get_offset) ? ir::Api().il2cpp_field_get_offset(fm) : 0x50;
    if (!AMemReadable((const char *)dbInst + dataOff, &actTbl, sizeof(actTbl)) || !AObjReadable(actTbl))
        return nullptr;
    void *gd = nullptr;
    if (AMemReadable((const char *)actTbl + 0xE0, &gd, sizeof(gd)) && AObjReadable(gd))
        return gd;
    return nullptr;
}

static void LookupEnemyNameFast(void *edb, const char *enemyKey, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!enemyKey || !enemyKey[0]) return;
    if (AObjReadable(edb) && g_mEnemyGetName)
    {
        Il2CppString *ks = ANewStr(enemyKey);
        if (ks)
        {
            void *a[1] = { ks };
            Il2CppObject *nm = ir::Invoke(g_mEnemyGetName, edb, a);
            if (AObjReadable(nm)) ACsToUtf8((Il2CppString *)nm, out, cap);
        }
    }
    if (!out[0] && AObjReadable(edb) && g_mEnemyTryId)
    {
        Il2CppString *ks = ANewStr(enemyKey);
        int L = 0;
        void *outEd = nullptr;
        void *ta[3] = { ks, &L, &outEd };
        if (ks && AUnboxBool(ir::Invoke(g_mEnemyTryId, edb, ta)) && AObjReadable(outEd))
            ACsToUtf8(*(Il2CppString **)((const char *)outEd + 0x10), out, cap);
    }
    if (!out[0]) snprintf(out, (size_t)cap, "%s", enemyKey);
}

// 查干员中文名：优先直读 CharacterDB.m_dataMap（纯内存零托管异常），次选 CharUtilOnlyTryGetValue
// （注意：CharacterDB.GetValueOrDefault 在本版本是空桩，必然返回 NULL）
static void LookupCharName(void *charDbInst, void *charDataMap, const char *charId, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!charId || !charId[0]) return;

    void *cd = nullptr;
    if (AObjReadable(charDataMap))
        cd = DictFindStr(charDataMap, charId);

    if (!AObjReadable(cd) && AObjReadable(charDbInst) && g_mCharTryGet)
    {
        Il2CppString *cs = ANewStr(charId);
        if (cs)
        {
            void *a[2] = { cs, &cd };
            Il2CppObject *ok = ir::Invoke(g_mCharTryGet, charDbInst, a);
            if (!AUnboxBool(ok)) cd = nullptr;
        }
    }

    if (AObjReadable(cd))
    {
        Il2CppString *nm = nullptr;
        if (AMemReadable((const char *)cd + 0x10, &nm, sizeof(nm)) && AObjReadable(nm))
            ACsToUtf8(nm, out, cap);
    }
    if (!out[0]) snprintf(out, (size_t)cap, "%s", charId);
}

static void *GetCharDbInst()
{
    if (!g_kCharDb) g_kCharDb = AFindClass("Torappu.CharacterDB", "Torappu", "CharacterDB");
    if (!g_kCharDb) return nullptr;
    if (!g_mCharTryGet) g_mCharTryGet = AFindMethod(g_kCharDb, "CharUtilOnlyTryGetValue", 2);
    if (!g_offCharDataMap) g_offCharDataMap = AFieldOff(g_kCharDb, "m_dataMap", 0x58);
    void *inst = AReadSingleton(g_kCharDb);
    return AObjReadable(inst) ? inst : nullptr;
}

static void CharBondAdd(const char *charId, const char *bondId)
{
    if (!charId || !charId[0] || !bondId || !bondId[0]) return;
    for (int i = 0; i < g_charBondN; ++i)
    {
        if (strcmp(g_charBonds[i].charId, charId) == 0)
        {
            for (int j = 0; j < g_charBonds[i].bondN; ++j)
                if (strcmp(g_charBonds[i].bonds[j], bondId) == 0) return;
            if (g_charBonds[i].bondN < 6)
                snprintf(g_charBonds[i].bonds[g_charBonds[i].bondN++], 48, "%s", bondId);
            return;
        }
    }
    if (g_charBondN < AC_MAX_CHAR_MAP)
    {
        AcCharBondMap &m = g_charBonds[g_charBondN++];
        memset(&m, 0, sizeof(m));
        snprintf(m.charId, sizeof(m.charId), "%s", charId);
        snprintf(m.bonds[0], 48, "%s", bondId);
        m.bondN = 1;
    }
}

// ---------------------------------------------------------------- 构建卫戍完整目录（游戏线程）
static void BuildCatalogOnGameThread()
{
    void *ad = AcGetActData();
    if (!AObjReadable(ad))
    {
        Log("[ac_lab] 暂未拿到 ActAutoChessData（请确认已进入主界面）");
        InterlockedIncrement(&g_catalogSeq);
        return;
    }

    void *charDbInst = GetCharDbInst();
    void *charDataMap = nullptr;
    if (AObjReadable(charDbInst) && g_offCharDataMap)
        AMemReadable((const char *)charDbInst + g_offCharDataMap, &charDataMap, sizeof(charDataMap));

    void *gd = AcGetGameData();
    void *edb = AReadSingleton(g_kEnemyDb);
    void *bossInfoDictGd = AObjReadable(gd) ? *(void **)((const char *)gd + 0x48) : nullptr; // Dictionary<bossId, AutoChessBossInfoData>

    AcLock();
    g_bondN = 0;
    g_chessN = 0;
    g_charBondN = 0;
    g_modeN = 0;
    g_enemyTypeN = 0;

    // 0. 卫戍敌方词条类型 AutoChessData.enemyTypeDatas (+0x50)
    if (AObjReadable(gd))
    {
        void *etLd = *(void **)((const char *)gd + 0x50);
        void *etItems = nullptr; int etSz = 0;
        if (GetListRaw(etLd, &etItems, &etSz))
        {
            for (int i = 0; i < etSz && g_enemyTypeN < AC_MAX_ENEMY_TYPES; ++i)
            {
                const char *kv = (const char *)etItems + 0x20 + (size_t)i * 0x10;
                void *et = *(void **)(kv + 0x08);
                if (!AObjReadable(et)) continue;
                AcEnemyTypeEntry &te = g_enemyTypes[g_enemyTypeN];
                memset(&te, 0, sizeof(te));
                ACsToUtf8(*(Il2CppString **)((const char *)et + 0x10), te.type, sizeof(te.type));
                te.sortId = *(const int *)((const char *)et + 0x18);
                ACsToUtf8(*(Il2CppString **)((const char *)et + 0x20), te.name, sizeof(te.name));
                char rawD[200] = { 0 };
                ACsToUtf8(*(Il2CppString **)((const char *)et + 0x28), rawD, sizeof(rawD));
                AStripTags(rawD, te.desc, sizeof(te.desc));
                te.involveRandom = (*(const unsigned char *)((const char *)et + 0x3C)) ? 1 : 0;
                if (te.type[0] && te.name[0]) ++g_enemyTypeN;
            }
            for (int a = 0; a < g_enemyTypeN; ++a)
                for (int b = a + 1; b < g_enemyTypeN; ++b)
                    if (g_enemyTypes[b].sortId < g_enemyTypes[a].sortId)
                    {
                        AcEnemyTypeEntry tmp = g_enemyTypes[a];
                        g_enemyTypes[a] = g_enemyTypes[b];
                        g_enemyTypes[b] = tmp;
                    }
        }
    }

    // 1. 盟约列表 bondInfoDict (+0xB0) + effectDescParamDataDict (+0xC0) + effectInfoDataDict (+0xC8)
    void *bondLd       = *(void **)((const char *)ad + 0xB0);
    void *descParamD   = *(void **)((const char *)ad + 0xC0);
    void *effectInfoD  = *(void **)((const char *)ad + 0xC8);
    void *bItems = nullptr;
    int bSz = 0;
    if (GetListRaw(bondLd, &bItems, &bSz))
    {
        for (int i = 0; i < bSz && g_bondN < AC_MAX_BONDS; ++i)
        {
            const char *kv = (const char *)bItems + 0x20 + (size_t)i * 0x10;
            void *bi = *(void **)(kv + 0x08);
            if (!AObjReadable(bi)) continue;
            AcBondEntry &e = g_bonds[g_bondN];
            memset(&e, 0, sizeof(e));
            ACsToUtf8(*(Il2CppString **)((const char *)bi + 0x10), e.bondId, sizeof(e.bondId));
            ACsToUtf8(*(Il2CppString **)((const char *)bi + 0x18), e.name, sizeof(e.name));
            e.activeCount = *(const int *)((const char *)bi + 0x30);
            ACsToUtf8(*(Il2CppString **)((const char *)bi + 0x48), e.effectId, sizeof(e.effectId));
            e.noStack = (*(const unsigned char *)((const char *)bi + 0x64)) ? 1 : 0;
            void *cl = *(void **)((const char *)bi + 0x68);
            e.chessCount = AObjReadable(cl) ? *(const int *)((const char *)cl + 0x18) : 0;

            // 描述：先读 bondInfo.desc (+0x20)，核心阵营盟约该字段为空，兜底读 effectInfoDataDict[effectId].effectDesc (+0x30)
            char rawDesc[480] = { 0 };
            ACsToUtf8(*(Il2CppString **)((const char *)bi + 0x20), rawDesc, sizeof(rawDesc));
            if (!rawDesc[0] && e.effectId[0] && AObjReadable(effectInfoD))
            {
                void *ei = DictFindStr(effectInfoD, e.effectId);
                if (AObjReadable(ei))
                    ACsToUtf8(*(Il2CppString **)((const char *)ei + 0x30), rawDesc, sizeof(rawDesc));
            }
            AStripTags(rawDesc, e.desc, sizeof(e.desc));

            // 激活档位人数（如 炎/叙拉古/维多利亚 = [3, 6]）：来自 effectDescParamDataDict[effectId].bondPhaseCountList (+0x20)
            if (e.effectId[0] && AObjReadable(descParamD))
            {
                void *dp = DictFindStr(descParamD, e.effectId);
                if (AObjReadable(dp))
                {
                    void *pl = nullptr;
                    if (AMemReadable((const char *)dp + 0x20, &pl, sizeof(pl)))
                    {
                        void *pItems = nullptr; int pSz = 0;
                        if (GetListRaw(pl, &pItems, &pSz))
                        {
                            for (int k = 0; k < pSz && e.tierN < 4; ++k)
                            {
                                int cnt = 0;
                                if (!AMemReadable((const char *)pItems + 0x20 + (size_t)k * 4, &cnt, 4)) continue;
                                if (cnt <= 0 || cnt > 30) continue;
                                bool dup = false;
                                for (int t = 0; t < e.tierN; ++t) if (e.tiers[t] == cnt) { dup = true; break; }
                                if (!dup) e.tiers[e.tierN++] = cnt;
                            }
                        }
                    }
                }
            }
            // 确保基础 activeCount 也在档位里，并按升序排列
            if (e.activeCount > 0)
            {
                bool hasBase = false;
                for (int t = 0; t < e.tierN; ++t) if (e.tiers[t] == e.activeCount) { hasBase = true; break; }
                if (!hasBase && e.tierN < 4) e.tiers[e.tierN++] = e.activeCount;
            }
            for (int a = 0; a < e.tierN; ++a)
                for (int b = a + 1; b < e.tierN; ++b)
                    if (e.tiers[b] < e.tiers[a]) { int tmp = e.tiers[a]; e.tiers[a] = e.tiers[b]; e.tiers[b] = tmp; }
            e.maxTier = (e.tierN > 0) ? e.tiers[e.tierN - 1] : (e.activeCount > 0 ? e.activeCount : 3);

            if (e.bondId[0] && e.effectId[0]) ++g_bondN;
        }
    }

    // 2. 棋子清单 charShopChessDatas (+0xF0) + charChessDataDict (+0xE8) + garrisonDataDict (+0xB8)
    void *shopLd     = *(void **)((const char *)ad + 0xF0);
    void *chessLd    = *(void **)((const char *)ad + 0xE8);
    void *garrisonD  = *(void **)((const char *)ad + 0xB8);
    void *sItems = nullptr;
    int sSz = 0;
    if (GetListRaw(shopLd, &sItems, &sSz))
    {
        for (int i = 0; i < sSz && g_chessN < AC_MAX_CHESS; ++i)
        {
            const char *kv = (const char *)sItems + 0x20 + (size_t)i * 0x10;
            void *sc = *(void **)(kv + 0x08);
            if (!AObjReadable(sc)) continue;
            AcChessEntry &ce = g_chess[g_chessN];
            memset(&ce, 0, sizeof(ce));
            ACsToUtf8(*(Il2CppString **)((const char *)sc + 0x10), ce.chessId, sizeof(ce.chessId));
            ACsToUtf8(*(Il2CppString **)((const char *)sc + 0x18), ce.goldenChessId, sizeof(ce.goldenChessId));
            ce.chessLevel      = *(const int *)((const char *)sc + 0x20);
            ACsToUtf8(*(Il2CppString **)((const char *)sc + 0x30), ce.charId, sizeof(ce.charId));
            ce.defaultSkillIdx = *(const int *)((const char *)sc + 0x40);
            ACsToUtf8(*(Il2CppString **)((const char *)sc + 0x48), ce.defaultEquipId, sizeof(ce.defaultEquipId));
            if (!ce.chessId[0] || !ce.charId[0]) continue;
            LookupCharName(charDbInst, charDataMap, ce.charId, ce.name, sizeof(ce.name));

            auto fillChessDetail = [&](const char *cid, bool isGold) {
                void *cd = ListDictFindStr(chessLd, cid);
                if (!AObjReadable(cd)) return;
                void *st = *(void **)((const char *)cd + 0x20);
                if (AObjReadable(st))
                {
                    int ph = *(const int *)((const char *)st + 0x10);
                    int lv = *(const int *)((const char *)st + 0x14);
                    int sk = *(const int *)((const char *)st + 0x18);
                    int eq = *(const int *)((const char *)st + 0x20);
                    if (isGold) { ce.gPhase = ph; ce.gLevel = lv; ce.gSkillLv = sk; ce.gEquipLv = eq; }
                    else        { ce.nPhase = ph; ce.nLevel = lv; ce.nSkillLv = sk; ce.nEquipLv = eq; }
                }
                // bondIds (+0x40)
                if (!isGold)
                {
                    void *bl = *(void **)((const char *)cd + 0x40);
                    void *bi = nullptr; int bn = 0;
                    if (GetListRaw(bl, &bi, &bn))
                    {
                        int bo = 0;
                        for (int k = 0; k < bn; ++k)
                        {
                            Il2CppString *bs = *(Il2CppString **)((const char *)bi + 0x20 + (size_t)k * 8);
                            char bid[48] = { 0 };
                            ACsToUtf8(bs, bid, sizeof(bid));
                            if (!bid[0]) continue;
                            CharBondAdd(ce.charId, bid);
                            bo += snprintf(ce.bondIds + bo, sizeof(ce.bondIds) - (size_t)bo, "%s%s", bo ? "," : "", bid);
                        }
                    }
                }
                // garrisonIds (+0x48)
                void *gl = *(void **)((const char *)cd + 0x48);
                void *gi = nullptr; int gn = 0;
                if (GetListRaw(gl, &gi, &gn))
                {
                    int doff = 0;
                    char *descDst = isGold ? ce.gTraitDesc : ce.traitDesc;
                    int descCap = (int)sizeof(ce.traitDesc);
                    for (int k = 0; k < gn; ++k)
                    {
                        Il2CppString *gs = *(Il2CppString **)((const char *)gi + 0x20 + (size_t)k * 8);
                        char gid[64] = { 0 };
                        ACsToUtf8(gs, gid, sizeof(gid));
                        if (!gid[0]) continue;
                        if (isGold)
                        {
                            if (ce.gGarrisonN < 4) snprintf(ce.gGarrison[ce.gGarrisonN++], 64, "%s", gid);
                        }
                        else
                        {
                            if (ce.nGarrisonN < 4) snprintf(ce.nGarrison[ce.nGarrisonN++], 64, "%s", gid);
                        }
                        void *gd = DictFindStr(garrisonD, gid);
                        if (AObjReadable(gd))
                        {
                            // 检测是否包含战斗符文 (battleRuneKey @ +0x50)
                            Il2CppString *rk = nullptr;
                            if (AMemReadable((const char *)gd + 0x50, &rk, sizeof(rk)) && AObjReadable(rk))
                            {
                                char rkTmp[16] = { 0 };
                                ACsToUtf8(rk, rkTmp, sizeof(rkTmp));
                                if (rkTmp[0])
                                {
                                    if (isGold) ce.gHasBattleRune = 1;
                                    else        ce.nHasBattleRune = 1;
                                }
                            }
                            if (doff + 8 < descCap)
                            {
                                char rawG[260] = { 0 }, cleanG[220] = { 0 };
                                ACsToUtf8(*(Il2CppString **)((const char *)gd + 0x10), rawG, sizeof(rawG));
                                if (!rawG[0]) ACsToUtf8(*(Il2CppString **)((const char *)gd + 0x60), rawG, sizeof(rawG));
                                AStripTags(rawG, cleanG, sizeof(cleanG));
                                if (cleanG[0])
                                {
                                    int w = snprintf(descDst + doff, (size_t)(descCap - doff), "%s%s", doff ? "；" : "", cleanG);
                                    if (w > 0)
                                    {
                                        doff += w;
                                        if (doff >= descCap) doff = descCap - 1;
                                        doff = ATrimUtf8(descDst, doff);
                                    }
                                }
                            }
                        }
                    }
                }
            };
            fillChessDetail(ce.chessId, false);
            if (ce.goldenChessId[0]) fillChessDetail(ce.goldenChessId, true);
            else
            {
                ce.gPhase = ce.nPhase; ce.gLevel = ce.nLevel; ce.gSkillLv = ce.nSkillLv; ce.gEquipLv = ce.nEquipLv;
            }
            ++g_chessN;
        }
    }

    // 3. 模式与各回合关卡清单 modeDataDict (+0x10) + battleDataDict (+0x110)
    void *modeDict   = *(void **)((const char *)ad + 0x10);
    void *battleDict = *(void **)((const char *)ad + 0x110);
    void *bEnt = nullptr; int bCnt = 0;
    if (GetDictRaw(battleDict, &bEnt, &bCnt))
    {
        for (int i = 0; i < bCnt && g_modeN < AC_MAX_MODES; ++i)
        {
            const char *e = (const char *)bEnt + 0x20 + (size_t)i * 0x18;
            if (*(const int *)e < 0) continue;
            Il2CppString *mk = *(Il2CppString **)(e + 0x08);
            void *roundDict  = *(void **)(e + 0x10); // Dictionary<int, List<ActAutoChessBattleData>>
            if (!AObjReadable(mk) || !AObjReadable(roundDict)) continue;

            AcModeEntry &me = g_modes[g_modeN];
            memset(&me, 0, sizeof(me));
            ACsToUtf8(mk, me.modeId, sizeof(me.modeId));
            me.factor = 1.0f;
            snprintf(me.name, sizeof(me.name), "%s", me.modeId);

            // 匹配 modeDataDict 拿中文名与难度系数
            void *md = DictFindStr(modeDict, me.modeId);
            if (AObjReadable(md))
            {
                char mnm[64] = { 0 };
                ACsToUtf8(*(Il2CppString **)((const char *)md + 0x18), mnm, sizeof(mnm));
                if (mnm[0]) snprintf(me.name, sizeof(me.name), "%s", mnm);
                ACsToUtf8(*(Il2CppString **)((const char *)md + 0x20), me.code, sizeof(me.code));
                me.difficulty = *(const int *)((const char *)md + 0x40);
                me.factor     = *(const float *)((const char *)md + 0x44);
                if (me.factor <= 0.01f) me.factor = 1.0f;
            }

            void *rEnt = nullptr; int rCnt = 0;
            if (GetDictRaw(roundDict, &rEnt, &rCnt))
            {
                for (int j = 0; j < rCnt && me.roundN < AC_MAX_ROUNDS; ++j)
                {
                    const char *re = (const char *)rEnt + 0x20 + (size_t)j * 0x18;
                    if (*(const int *)re < 0) continue;
                    int rNum = *(const int *)(re + 0x08);
                    void *bdList = *(void **)(re + 0x10); // List<ActAutoChessBattleData>
                    void *bdItems = nullptr; int bdSz = 0;
                    if (!GetListRaw(bdList, &bdItems, &bdSz)) continue;
                    // 收集该回合的所有有效变体（如 BOSS 回合不同首领）
                    int added = 0;
                    for (int k = 0; k < bdSz && added < 8 && me.roundN < AC_MAX_ROUNDS; ++k)
                    {
                        void *bd = *(void **)((const char *)bdItems + 0x20 + (size_t)k * 8);
                        if (!AObjReadable(bd)) continue;
                        char lid[80] = { 0 }, bid[48] = { 0 };
                        ACsToUtf8(*(Il2CppString **)((const char *)bd + 0x10), bid, sizeof(bid));
                        ACsToUtf8(*(Il2CppString **)((const char *)bd + 0x18), lid, sizeof(lid));
                        if (!lid[0]) continue;
                        AcRoundEntry &rr = me.rounds[me.roundN++];
                        memset(&rr, 0, sizeof(rr));
                        rr.round = rNum;
                        snprintf(rr.levelId, sizeof(rr.levelId), "%s", lid);
                        snprintf(rr.bossId, sizeof(rr.bossId), "%s", bid);
                        rr.isSpPrepare = (*(const unsigned char *)((const char *)bd + 0x20)) ? 1 : 0;
                        if (bid[0] && AObjReadable(bossInfoDictGd))
                        {
                            void *bInfo = DictFindStr(bossInfoDictGd, bid);
                            if (AObjReadable(bInfo))
                            {
                                char bEnId[64] = { 0 };
                                ACsToUtf8(*(Il2CppString **)((const char *)bInfo + 0x18), bEnId, sizeof(bEnId));
                                if (bEnId[0]) LookupEnemyNameFast(edb, bEnId, rr.bossName, sizeof(rr.bossName));
                            }
                        }
                        ++added;
                    }
                }
                // 按回合号升序排序
                for (int a = 0; a < me.roundN; ++a)
                    for (int b = a + 1; b < me.roundN; ++b)
                        if (me.rounds[b].round < me.rounds[a].round)
                        {
                            AcRoundEntry t = me.rounds[a];
                            me.rounds[a] = me.rounds[b];
                            me.rounds[b] = t;
                        }
            }
            if (me.roundN > 0) ++g_modeN;
        }
    }

    AcUnlock();
    InterlockedExchange(&g_catalogLoaded, 1);
    InterlockedIncrement(&g_catalogSeq);
    Log("[ac_lab] 卫戍目录加载完成：盟约=%d 棋子=%d 映射干员=%d 模式=%d 敌方词条=%d",
        g_bondN, g_chessN, g_charBondN, g_modeN, g_enemyTypeN);
}

static unsigned char PlayerSideToMask(int pSide)
{
    if (pSide == 0) return 0;
    if (pSide == 5) return 0xFF;
    return (unsigned char)(1u << (pSide & 31));
}

static void BbAssignFloatCStr(void *bb, const char *key, float val)
{
    if (!AObjReadable(bb) || !key || !key[0] || !g_mBbAssignF) return;
    Il2CppString *ks = ANewStr(key);
    if (!ks) return;
    void *a[2] = { ks, &val };
    ir::Invoke(g_mBbAssignF, bb, a);
}

static void BbAssignStrCStr(void *bb, const char *key, const char *val)
{
    if (!AObjReadable(bb) || !key || !key[0] || !val || !g_mBbAssignS) return;
    Il2CppString *ks = ANewStr(key);
    Il2CppString *vs = ANewStr(val);
    if (!ks || !vs) return;
    void *a[2] = { ks, vs };
    ir::Invoke(g_mBbAssignS, bb, a);
}

// ---------------------------------------------------------------- 构建 Torappu.RuneData
// 严格对齐原生 AutoChessBattleRuneManager._AppendPackedGarrisonRuneData + _AddPackedRuneData：
// - selector.playerSideMask (+0x18) 必须写入真实掩码（Selector..ctor 默认为 0！）
// - blackboard 克隆后补充 set_owner_as_source / autochess_player_index / 可选 card_uid / enemy=enemy_none
static void *ACreateRuneData(Il2CppString *keyStr, void *srcBb, const char *charIdFilter,
                             unsigned char playerSideMask, uint32_t cardUid, int playerIndex, bool isGarrison)
{
    Il2CppApi &api = ir::Api();
    if (!g_kRuneData || !g_kRuneSel || !api.il2cpp_object_new || !AObjReadable(keyStr)) return nullptr;
    Il2CppObject *rd = api.il2cpp_object_new(g_kRuneData);
    if (!rd) return nullptr;
    if (g_mRdCtor) ir::Invoke(g_mRdCtor, rd, nullptr);
    *(Il2CppString **)((char *)rd + 0x10) = keyStr;

    Il2CppObject *sel = *(Il2CppObject **)((char *)rd + 0x18);
    if (!AObjReadable(sel))
    {
        sel = api.il2cpp_object_new(g_kRuneSel);
        if (sel && g_mSelCtor) ir::Invoke(g_mSelCtor, sel, nullptr);
        *(void **)((char *)rd + 0x18) = sel;
    }
    if (AObjReadable(sel))
    {
        *(unsigned char *)((char *)sel + 0x18) = playerSideMask; // Selector.playerSideMask
        if (charIdFilter && charIdFilter[0])
        {
            void *lst = *(void **)((const char *)sel + 0x20); // charIdFilter
            if (!AObjReadable(lst) && g_kStrList)
            {
                lst = api.il2cpp_object_new(g_kStrList);
                if (lst && g_mStrListCtor) ir::Invoke(g_mStrListCtor, lst, nullptr);
                *(void **)((char *)sel + 0x20) = lst;
            }
            if (AObjReadable(lst) && g_mStrListAdd)
            {
                Il2CppString *cs = ANewStr(charIdFilter);
                void *aa[1] = { cs };
                ir::Invoke(g_mStrListAdd, lst, aa);
            }
        }
    }

    void *bbUse = nullptr;
    if (AObjReadable(srcBb))
    {
        if (g_kBb && g_mBbCtor1)
        {
            Il2CppObject *nb = api.il2cpp_object_new(g_kBb);
            if (nb)
            {
                void *ba[1] = { srcBb };
                ir::Invoke(g_mBbCtor1, nb, ba);
                bbUse = nb;
            }
        }
        if (!bbUse) bbUse = srcBb;
    }
    else
    {
        bbUse = *(void **)((char *)rd + 0x20);
    }
    if (AObjReadable(bbUse))
    {
        if (isGarrison)
        {
            if (cardUid > 0) BbAssignFloatCStr(bbUse, "card_uid", (float)cardUid);
            BbAssignStrCStr(bbUse, "enemy", "enemy_none");
        }
        BbAssignFloatCStr(bbUse, "set_owner_as_source", 1.0f);
        BbAssignFloatCStr(bbUse, "autochess_player_index", (float)playerIndex);
        *(void **)((char *)rd + 0x20) = bbUse;
    }
    if (g_mRdInitIfNot) ir::Invoke(g_mRdInitIfNot, rd, nullptr);
    return rd;
}

// ---------------------------------------------------------------- 普通关卡盟约查询辅助
static int FindBondDefaultMaxTierLocked(const char *bondId)
{
    if (!bondId || !bondId[0]) return 6;
    for (int i = 0; i < g_bondN; ++i)
    {
        if (strcmp(g_bonds[i].bondId, bondId) == 0)
            return (g_bonds[i].maxTier > 0) ? g_bonds[i].maxTier
                 : (g_bonds[i].activeCount > 0 ? g_bonds[i].activeCount : 3);
    }
    return 6;
}

static int FindEnabledBondStack(const char *bondId, int *outActiveCnt)
{
    int best = -1;
    int actC = 6;
    AcLock();
    if (!bondId || !bondId[0] || strcmp(bondId, "all") == 0)
    {
        int bestCc = 0;
        for (int i = 0; i < g_normBondN; ++i)
        {
            if (g_normBonds[i].stackCount > best) best = g_normBonds[i].stackCount;
            if (g_normBonds[i].charCount > bestCc) bestCc = g_normBonds[i].charCount;
        }
        if (bestCc > 0) actC = bestCc;
    }
    else
    {
        for (int i = 0; i < g_normBondN; ++i)
        {
            if (strcmp(g_normBonds[i].bondId, bondId) == 0)
            {
                best = g_normBonds[i].stackCount;
                actC = (g_normBonds[i].charCount > 0)
                     ? g_normBonds[i].charCount
                     : FindBondDefaultMaxTierLocked(bondId);
                break;
            }
        }
        if (best < 0)
            actC = FindBondDefaultMaxTierLocked(bondId);
    }
    AcUnlock();
    if (outActiveCnt) *outActiveCnt = actC;
    return best;
}

static bool CharMatchesBondList(const char *charId, char reqBonds[][48], int reqN, bool requireEnabled)
{
    if (!charId || !charId[0] || reqN <= 0) return false;
    bool hit = false;
    AcLock();
    for (int i = 0; i < g_charBondN; ++i)
    {
        if (strcmp(g_charBonds[i].charId, charId) != 0) continue;
        for (int b = 0; b < g_charBonds[i].bondN; ++b)
        {
            const char *cb = g_charBonds[i].bonds[b];
            for (int r = 0; r < reqN; ++r)
            {
                if (strcmp(cb, reqBonds[r]) != 0) continue;
                if (!requireEnabled) { hit = true; break; }
                for (int e = 0; e < g_normBondN; ++e)
                {
                    if (strcmp(g_normBonds[e].bondId, cb) == 0) { hit = true; break; }
                }
                if (hit) break;
            }
            if (hit) break;
        }
        break;
    }
    AcUnlock();
    return hit;
}

static bool AirdropUidMatchesBonds(uint32_t uid, char reqBonds[][48], int reqN, bool *outIsAirdrop)
{
    if (outIsAirdrop) *outIsAirdrop = false;
    if (!uid) return false;
    bool hit = false;
    AcLock();
    for (int i = 0; i < g_airdropRecN; ++i)
    {
        if (g_airdropRecs[i].uid != uid) continue;
        if (outIsAirdrop) *outIsAirdrop = true;
        for (int b = 0; b < g_airdropRecs[i].bondN; ++b)
        {
            for (int r = 0; r < reqN; ++r)
            {
                if (strcmp(g_airdropRecs[i].bonds[b], reqBonds[r]) == 0) { hit = true; break; }
            }
            if (hit) break;
        }
        break;
    }
    AcUnlock();
    return hit;
}

// ---------------------------------------------------------------- Hook 1: RuneManager.PreprocessRuneData
typedef void (*FnRmPreprocess)(void *self);
static void DetourRmPreprocessRuneData(void *self)
{
    if (AObjReadable(self) && InterlockedCompareExchange(&g_normEnabled, 0, 0) != 0 && !IsCurrentlyInAutoChess())
    {
        if (g_lastInjectedRm != self)
        {
            g_lastInjectedRm = self;
            if (!InterlockedCompareExchange(&g_catalogLoaded, 0, 0))
                BuildCatalogOnGameThread();

            void *ad = AcGetActData();
            void *bondLd = AObjReadable(ad) ? *(void **)((const char *)ad + 0xB0) : nullptr;
            void *effDict = AObjReadable(ad) ? *(void **)((const char *)ad + 0xD8) : nullptr;

            AcEnabledBond localBonds[AC_MAX_ENABLED_BONDS];
            int localN = 0;
            AcLock();
            localN = g_normBondN;
            if (localN > AC_MAX_ENABLED_BONDS) localN = AC_MAX_ENABLED_BONDS;
            memcpy(localBonds, g_normBonds, (size_t)localN * sizeof(AcEnabledBond));
            AcUnlock();

            int injectedBonds = 0, injectedRunes = 0;
            if (AObjReadable(bondLd) && AObjReadable(effDict) && g_mRmCreate && localN > 0)
            {
                for (int i = 0; i < localN; ++i)
                {
                    void *bi = ListDictFindStr(bondLd, localBonds[i].bondId);
                    if (!AObjReadable(bi)) continue;
                    char effId[64] = { 0 };
                    ACsToUtf8(*(Il2CppString **)((const char *)bi + 0x48), effId, sizeof(effId));
                    if (!effId[0]) continue;
                    void *buffList = DictFindStr(effDict, effId);
                    void *bItems = nullptr; int bSz = 0;
                    if (!GetListRaw(buffList, &bItems, &bSz)) continue;
                    ++injectedBonds;
                    for (int k = 0; k < bSz; ++k)
                    {
                        void *bf = *(void **)((const char *)bItems + 0x20 + (size_t)k * 8);
                        if (!AObjReadable(bf)) continue;
                        Il2CppString *rk = *(Il2CppString **)((const char *)bf + 0x10);
                        void *rbb = *(void **)((const char *)bf + 0x18);
                        void *rd = ACreateRuneData(rk, rbb, nullptr, 0xFF, 0, 0, false);
                        if (rd)
                        {
                            void *ca[1] = { rd };
                            ir::Invoke(g_mRmCreate, self, ca);
                            ++injectedRunes;
                        }
                    }
                }
            }
            g_lastInjectedRuneCnt = injectedRunes;
            if (injectedRunes > 0)
            {
                Log("[ac_lab] 普通关卡已注入 %d 个卫戍盟约 (%d 条符文, shareAll=%d)",
                    injectedBonds, injectedRunes, (int)g_normShareAll);
            }
        }
    }
    if (g_origRmPreprocess) ((FnRmPreprocess)g_origRmPreprocess)(self);
}

// ---------------------------------------------------------------- Hook 2..6: ActionNode Shims
typedef unsigned char (*FnActionExec)(void *self, void *bb, int srcType, void *snap);

static void BbAssignFloat(void *bb, Il2CppString *keyStr, float val)
{
    if (!AObjReadable(bb) || !AObjReadable(keyStr) || !g_mBbAssignF) return;
    void *a[2] = { keyStr, &val };
    ir::Invoke(g_mBbAssignF, bb, a);
}

static void BbReadStr(void *bb, Il2CppString *keyStr, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!AObjReadable(bb) || !AObjReadable(keyStr)) return;
    if (g_mBbTryGetStr)
    {
        Il2CppString *val = nullptr;
        void *a[2] = { keyStr, &val };
        Il2CppObject *ok = ir::Invoke(g_mBbTryGetStr, bb, a);
        if (AUnboxBool(ok) && AObjReadable(val))
        {
            ACsToUtf8(val, out, cap);
            if (out[0]) return;
        }
    }
    // 纯内存兜底：Blackboard : List<DataPair>，DataPair(ValueType) 在数组内步长 = 0x18 (key +0x00, value +0x08, valueStr +0x10)
    char wantKey[64] = { 0 };
    ACsToUtf8(keyStr, wantKey, sizeof(wantKey));
    if (!wantKey[0]) return;
    void *items = nullptr; int sz = 0;
    if (GetListRaw(bb, &items, &sz))
    {
        int stride = ir::Api().il2cpp_array_element_size ? ir::Api().il2cpp_array_element_size(*(Il2CppClass **)items) : 0x18;
        if (stride < 0x18 || stride > 0x40) stride = 0x18;
        for (int i = 0; i < sz; ++i)
        {
            const char *elem = (const char *)items + 0x20 + (size_t)i * (size_t)stride;
            Il2CppString *ek = nullptr;
            if (!AMemReadable(elem, &ek, sizeof(ek)) || !AObjReadable(ek)) continue;
            char ekBuf[64] = { 0 };
            ACsToUtf8(ek, ekBuf, sizeof(ekBuf));
            if (strcmp(ekBuf, wantKey) != 0) continue;
            Il2CppString *vs = nullptr;
            if (AMemReadable(elem + 0x10, &vs, sizeof(vs)) && AObjReadable(vs))
                ACsToUtf8(vs, out, cap);
            return;
        }
    }
}

// 2. AutoChessAssignBondStackCntToBB.Execute
static unsigned char DetourAssignBondStackCnt(void *self, void *bb, int srcType, void *snap)
{
    if (AObjReadable(self) && InterlockedCompareExchange(&g_normEnabled, 0, 0) != 0 &&
        g_normBondN > 0 && !IsCurrentlyInAutoChess())
    {
        Il2CppString *bbKey  = *(Il2CppString **)((const char *)self + 0x20);
        Il2CppString *bidStr = *(Il2CppString **)((const char *)self + 0x28);
        Il2CppString *outKey = *(Il2CppString **)((const char *)self + 0x30);
        unsigned char assignMax = *(const unsigned char *)((const char *)self + 0x3A);

        char bid[48] = { 0 };
        if (AObjReadable(bbKey)) BbReadStr(bb, bbKey, bid, sizeof(bid));
        if (!bid[0] && AObjReadable(bidStr)) ACsToUtf8(bidStr, bid, sizeof(bid));

        int stack = FindEnabledBondStack(assignMax ? "" : bid, nullptr);
        if (stack < 0) stack = 0;
        BbAssignFloat(bb, outKey, (float)stack);
        return 1;
    }
    return g_origAssignStackCnt ? ((FnActionExec)g_origAssignStackCnt)(self, bb, srcType, snap) : 0;
}

// 3. AutoChessFilterCharacterBondIds.Execute
static unsigned char DetourFilterCharBondIds(void *self, void *bb, int srcType, void *snap)
{
    const bool inAc = IsCurrentlyInAutoChess();
    const bool normActive = (!inAc && InterlockedCompareExchange(&g_normEnabled, 0, 0) != 0 && g_normBondN > 0);
    const bool acAirdropCheck = (inAc && g_airdropRecN > 0);

    if (AObjReadable(self) && (normActive || acAirdropCheck))
    {
        if (normActive && InterlockedCompareExchange(&g_normShareAll, 0, 0) != 0)
            return 1;

        // 提取 Snapshot 中的目标实体（unboxed struct: source +0x00, target +0x08）
        void *ent = nullptr;
        if (APlausible(snap))
        {
            int tgtType = *(const int *)((const char *)self + 0x10); // 0=TARGET, 1=SOURCE
            void *s0 = nullptr, *s1 = nullptr;
            AMemReadable((const char *)snap + 0x00, &s0, sizeof(s0));
            AMemReadable((const char *)snap + 0x08, &s1, sizeof(s1));
            if (tgtType == 1) ent = AObjReadable(s0) ? s0 : s1;
            else              ent = AObjReadable(s1) ? s1 : s0;
        }

        // 收集该节点要求的 bondIds
        char reqBonds[12][48];
        int reqN = 0;
        void *arr = *(void **)((const char *)self + 0x18); // string[] _bondIds
        if (AObjReadable(arr))
        {
            int len = *(const int *)((const char *)arr + 0x18);
            for (int i = 0; i < len && reqN < 12; ++i)
            {
                Il2CppString *s = *(Il2CppString **)((const char *)arr + 0x20 + (size_t)i * 8);
                char b[48] = { 0 };
                ACsToUtf8(s, b, sizeof(b));
                if (b[0]) snprintf(reqBonds[reqN++], 48, "%s", b);
            }
        }
        Il2CppString *bKey = *(Il2CppString **)((const char *)self + 0x20);
        if (AObjReadable(bKey) && reqN < 12)
        {
            char bv[128] = { 0 };
            BbReadStr(bb, bKey, bv, sizeof(bv));
            const char *p = bv;
            while (*p && reqN < 12)
            {
                const char *cm = strchr(p, ',');
                size_t l = cm ? (size_t)(cm - p) : strlen(p);
                if (l > 0 && l < 48)
                {
                    memcpy(reqBonds[reqN], p, l);
                    reqBonds[reqN][l] = 0;
                    ++reqN;
                }
                if (!cm) break;
                p = cm + 1;
            }
        }

        if (acAirdropCheck && AObjReadable(ent))
        {
            uint32_t uid = *(const uint32_t *)((const char *)ent + 0x18);
            bool isAirdrop = false;
            bool match = AirdropUidMatchesBonds(uid, reqBonds, reqN, &isAirdrop);
            if (isAirdrop) return (reqN == 0 || match) ? 1 : 0;
        }

        if (normActive)
        {
            if (reqN == 0) return 1;
            if (!AObjReadable(ent)) return 0;
            Il2CppString *idStr = *(Il2CppString **)((const char *)ent + 0x148); // Entity.<id>k__BackingField
            char cid[48] = { 0 };
            ACsToUtf8(idStr, cid, sizeof(cid));
            return CharMatchesBondList(cid, reqBonds, reqN, true) ? 1 : 0;
        }
    }
    return g_origFilterBondIds ? ((FnActionExec)g_origFilterBondIds)(self, bb, srcType, snap) : 0;
}

// 4. AutoChessAssignBondCharCntToBB.Execute
static unsigned char DetourAssignBondCharCnt(void *self, void *bb, int srcType, void *snap)
{
    if (AObjReadable(self) && InterlockedCompareExchange(&g_normEnabled, 0, 0) != 0 &&
        g_normBondN > 0 && !IsCurrentlyInAutoChess())
    {
        Il2CppString *bidStr = *(Il2CppString **)((const char *)self + 0x20);
        Il2CppString *outKey = *(Il2CppString **)((const char *)self + 0x28);
        char bid[48] = { 0 };
        ACsToUtf8(bidStr, bid, sizeof(bid));
        int actC = 6;
        int stack = FindEnabledBondStack(bid, &actC);
        float cnt = (stack >= 0) ? (float)actC : 0.0f;
        BbAssignFloat(bb, outKey, cnt);
        return 1;
    }
    return g_origAssignCharCnt ? ((FnActionExec)g_origAssignCharCnt)(self, bb, srcType, snap) : 0;
}

// 5. AutoChessAssignSameBondCharacterCntToBB.Execute
static unsigned char DetourAssignSameBondCnt(void *self, void *bb, int srcType, void *snap)
{
    if (AObjReadable(self) && InterlockedCompareExchange(&g_normEnabled, 0, 0) != 0 &&
        g_normBondN > 0 && !IsCurrentlyInAutoChess())
    {
        Il2CppString *outKey = *(Il2CppString **)((const char *)self + 0x10);
        int maxCc = 6;
        FindEnabledBondStack("all", &maxCc);
        BbAssignFloat(bb, outKey, (float)(maxCc > 0 ? maxCc : 6));
        return 1;
    }
    return g_origAssignSameCnt ? ((FnActionExec)g_origAssignSameCnt)(self, bb, srcType, snap) : 0;
}

// 6. AutoChessAssignActiveGarrisonBondCntToBlackboard.Execute
static unsigned char DetourAssignActGarrisonCnt(void *self, void *bb, int srcType, void *snap)
{
    if (AObjReadable(self) && InterlockedCompareExchange(&g_normEnabled, 0, 0) != 0 &&
        g_normBondN > 0 && !IsCurrentlyInAutoChess())
    {
        Il2CppString *outKey = *(Il2CppString **)((const char *)self + 0x18);
        BbAssignFloat(bb, outKey, (float)g_normBondN);
        return 1;
    }
    return g_origAssignActCnt ? ((FnActionExec)g_origAssignActCnt)(self, bb, srcType, snap) : 0;
}

// 7. AutoChessIsInBattle.Execute
static unsigned char DetourAcIsInBattle(void *self, void *bb, int srcType, void *snap)
{
    if (InterlockedCompareExchange(&g_normEnabled, 0, 0) != 0 && g_normBondN > 0 && !IsCurrentlyInAutoChess())
        return 1;
    return g_origIsInBattle ? ((FnActionExec)g_origIsInBattle)(self, bb, srcType, snap) : 0;
}

// 8. AutoChessBattleTrigger._TryTriggerAvailableSkills
// 卫戍原生自动开技能只遍历 m_chessInsts，控制台空降/部署的干员不在其中；
// 这里在原生开技循环之后复用游戏自带的 _GetOrCacheTriggerType + _TryTriggerSkill，
// 让所有控制台部署到卫戍战场的友方干员按与原生棋子完全一致的 AI 规则自动释放技能。
typedef void (*FnAcTryTrigger)(void *self);
static void DetourAcTryTriggerSkills(void *self)
{
    if (g_origAcTryTrigger) ((FnAcTryTrigger)g_origAcTryTrigger)(self);
    if (!AObjReadable(self) || !g_mAcTrigGetTypes || !g_mAcTrigTrySkill || !g_mCharHasSkill) return;
    if (!IsCurrentlyInAutoChess()) return;

    void *bc = AReadSingleton(g_kBc);
    if (!AMonoAlive(bc)) return;

    // 只在属于本玩家的 AutoChessBattleTrigger 实例上触发（联机时避免替队友触发或触发两次）
    int pSide = 0;
    AMemReadable((const char *)bc + g_offBcPlayerSide, &pSide, 4);
    if (g_mBcGetDeck)
    {
        void *ga[1] = { &pSide };
        void *myDeck = ir::Invoke(g_mBcGetDeck, bc, ga);
        void *trigDeck = nullptr;
        AMemReadable((const char *)self + 0x28, &trigDeck, sizeof(trigDeck)); // m_deck
        if (AObjReadable(myDeck) && AObjReadable(trigDeck) && myDeck != trigDeck) return;
    }

    AcLock();
    if (g_lastAcAutoBc != bc)
    {
        g_acAutoCharN = 0;
        g_lastAcAutoBc = bc;
    }
    int n = g_acAutoCharN;
    AcUnlock();
    if (n <= 0) return;

    void *um = nullptr;
    if (!AMemReadable((const char *)bc + g_offBcUnitMgr, &um, sizeof(um)) || !AObjReadable(um)) return;
    void *ua = nullptr;
    if (!AMemReadable((const char *)um + g_offUmChars, &ua, sizeof(ua)) || !AObjReadable(ua)) return;
    // UnitManager.<characters>k__BackingField 是 Torappu.UnorderedArray<Unit>（items @ +0x10，count @ +0x20），不是 List<T>！
    void *cItems = nullptr;
    int cSz = 0;
    if (!AMemReadable((const char *)ua + 0x10, &cItems, sizeof(cItems)) || !AObjReadable(cItems)) return;
    if (!AMemReadable((const char *)ua + 0x20, &cSz, 4) || cSz <= 0 || cSz > 256) return;

    // 逐个检查存活的控制台部署干员（按原生每次最多释放 1 个、释后 10 tick 冷却的节流规则）
    for (int i = 0; i < cSz; ++i)
    {
        void *ch = nullptr;
        if (!AMemReadable((const char *)cItems + 0x20 + (size_t)i * 8, &ch, sizeof(ch)) || !AMonoAlive(ch)) continue;
        uint32_t uid = 0;
        if (!AMemReadable((const char *)ch + 0x18, &uid, 4) || !uid) continue;

        int slot = -1;
        bool ready = false;
        AcLock();
        for (int k = 0; k < g_acAutoCharN; ++k)
        {
            if (g_acAutoChars[k].uid == uid)
            {
                slot = k;
                if (g_acAutoChars[k].cd > 0) --g_acAutoChars[k].cd;
                else ready = true;
                break;
            }
        }
        AcUnlock();
        if (slot < 0 || !ready) continue;

        if (!AUnboxBool(ir::Invoke(g_mCharHasSkill, ch, nullptr))) continue;
        void *a1[1] = { ch };
        Il2CppObject *types = ir::Invoke(g_mAcTrigGetTypes, self, a1);
        if (!AObjReadable(types)) continue;
        void *a2[2] = { ch, types };
        if (AUnboxBool(ir::Invoke(g_mAcTrigTrySkill, self, a2)))
        {
            AcLock();
            if (slot < g_acAutoCharN && g_acAutoChars[slot].uid == uid)
                g_acAutoChars[slot].cd = 10; // 与原生 BLOCK_SKILL_TICK = 10 一致
            AcUnlock();
            static uint32_t s_lastAutoLogUid = 0;
            if (s_lastAutoLogUid != uid)
            {
                s_lastAutoLogUid = uid;
                Log("[ac_lab] 卫戍自动开技能已触发: uid=%u", uid);
            }
            break;
        }
    }
}

// ---------------------------------------------------------------- 提取卫戍回合出怪与精确数值（严格对齐 RandomEnemyGenerater + AutoChessLevelEnemyManager）
struct RoundEnemyAgg
{
    char  key[64];
    char  name[64];
    int   level;
    int   count;
    float interval;
    float delay;
    int   waveIdx;
    int   role;   // 0=普通, 1=精英, 2=核心/词条, 3=固定/BOSS
    int   hp;
    int   atk;
    int   def;
    int   res;
    float spd;
    int   motion;
    int   isBoss;
};

struct AcPerEnemyMod
{
    char  key[64];
    float hpM, atkM, defM, spdM, resM;
    float hpA, atkA, defA, spdA, resA;
};

static void AcParseLevelEnemyRunes(void *runesArr,
                                   float &gHpM, float &gAtkM, float &gDefM, float &gSpdM, float &gResM,
                                   float &gHpA, float &gAtkA, float &gDefA, float &gSpdA, float &gResA,
                                   AcPerEnemyMod *perMod, int &perModN, int perModCap)
{
    if (!AObjReadable(runesArr)) return;
    int rLen = *(const int *)((const char *)runesArr + 0x18);
    for (int i = 0; i < rLen && i < 256; ++i)
    {
        void *rn = *(void **)((const char *)runesArr + 0x20 + (size_t)i * 8);
        if (!AObjReadable(rn)) continue;
        char rk[64] = { 0 };
        ACsToUtf8(*(Il2CppString **)((const char *)rn + 0x18), rk, sizeof(rk));
        bool isMul = (strcmp(rk, "enemy_attribute_mul") == 0 || strcmp(rk, "enemy_attribute_mul_v2") == 0);
        bool isAdd = (strcmp(rk, "enemy_attribute_add") == 0);
        if (!isMul && !isAdd) continue;

        void *bb = *(void **)((const char *)rn + 0x28);
        void *bItems = nullptr; int bSz = 0;
        if (!GetListRaw(bb, &bItems, &bSz)) continue;

        char enemyFilt[160] = { 0 };
        float fHp  = isMul ? 1.0f : 0.0f;
        float fAtk = isMul ? 1.0f : 0.0f;
        float fDef = isMul ? 1.0f : 0.0f;
        float fSpd = isMul ? 1.0f : 0.0f;
        float fRes = isMul ? 1.0f : 0.0f;
        for (int j = 0; j < bSz; ++j)
        {
            const char *dp = (const char *)bItems + 0x20 + (size_t)j * 0x18;
            char dk[48] = { 0 };
            ACsToUtf8(*(Il2CppString **)(dp + 0x00), dk, sizeof(dk));
            float dv = *(const float *)(dp + 0x08);
            if (strcmp(dk, "enemy") == 0)
                ACsToUtf8(*(Il2CppString **)(dp + 0x10), enemyFilt, sizeof(enemyFilt));
            else if (strcmp(dk, "max_hp") == 0)           fHp  = dv;
            else if (strcmp(dk, "atk") == 0)              fAtk = dv;
            else if (strcmp(dk, "def") == 0)              fDef = dv;
            else if (strcmp(dk, "move_speed") == 0)       fSpd = dv;
            else if (strcmp(dk, "magic_resistance") == 0) fRes = dv;
        }

        if (!enemyFilt[0])
        {
            if (isMul)
            {
                if (fHp  > 0.001f) gHpM  *= fHp;
                if (fAtk > 0.001f) gAtkM *= fAtk;
                if (fDef > 0.001f) gDefM *= fDef;
                if (fSpd > 0.001f) gSpdM *= fSpd;
                if (fRes > 0.001f) gResM *= fRes;
            }
            else
            {
                gHpA  += fHp;
                gAtkA += fAtk;
                gDefA += fDef;
                gSpdA += fSpd;
                gResA += fRes;
            }
        }
        else if (perModN < perModCap)
        {
            const char *p = enemyFilt;
            while (*p && perModN < perModCap)
            {
                const char *bar = strchr(p, '|');
                char ek[64] = { 0 };
                size_t l = bar ? (size_t)(bar - p) : strlen(p);
                if (l >= sizeof(ek)) l = sizeof(ek) - 1;
                memcpy(ek, p, l); ek[l] = 0;
                if (ek[0])
                {
                    AcPerEnemyMod &pm = perMod[perModN++];
                    memset(&pm, 0, sizeof(pm));
                    snprintf(pm.key, sizeof(pm.key), "%s", ek);
                    pm.hpM  = (isMul && fHp  > 0.001f) ? fHp  : 1.0f;
                    pm.atkM = (isMul && fAtk > 0.001f) ? fAtk : 1.0f;
                    pm.defM = (isMul && fDef > 0.001f) ? fDef : 1.0f;
                    pm.spdM = (isMul && fSpd > 0.001f) ? fSpd : 1.0f;
                    pm.resM = (isMul && fRes > 0.001f) ? fRes : 1.0f;
                    if (isAdd) { pm.hpA = fHp; pm.atkA = fAtk; pm.defA = fDef; pm.spdA = fSpd; pm.resA = fRes; }
                }
                if (!bar) break;
                p = bar + 1;
            }
        }
    }
}

static void *AcResolveEnemyData(const char *enemyKey, int preferLvl, void *ld, void *enemyDataLd,
                                void *attrDict, void *edb, int *outLvl)
{
    if (outLvl) *outLvl = (preferLvl >= 0) ? preferLvl : 0;
    if (!enemyKey || !enemyKey[0]) return nullptr;

    // 1. 本回合 levelData.enemyDbRefs (+0x78) -> EnemyDB.TryGet(dbRef, out)（保留 overwrittenData）
    auto tryRefs = [&](void *targetLd) -> void * {
        if (!AObjReadable(targetLd) || !AObjReadable(edb) || !g_mEnemyTryRef) return nullptr;
        void *refsArr = *(void **)((const char *)targetLd + 0x78);
        if (!AObjReadable(refsArr)) return nullptr;
        int rLen = *(const int *)((const char *)refsArr + 0x18);
        for (int r = 0; r < rLen && r < 512; ++r)
        {
            void *ref = *(void **)((const char *)refsArr + 0x20 + (size_t)r * 8);
            if (!AObjReadable(ref)) continue;
            char rid[64] = { 0 };
            ACsToUtf8(*(Il2CppString **)((const char *)ref + 0x18), rid, sizeof(rid));
            if (strcmp(rid, enemyKey) == 0)
            {
                int rl = *(const int *)((const char *)ref + 0x20);
                void *outEd = nullptr;
                void *ta[2] = { ref, &outEd };
                if (AUnboxBool(ir::Invoke(g_mEnemyTryRef, edb, ta)) && AObjReadable(outEd))
                {
                    if (outLvl) *outLvl = rl;
                    return outEd;
                }
                break;
            }
        }
        return nullptr;
    };

    if (void *ed = tryRefs(ld)) return ed;
    // 2. AutoChessData.constData.enemyDataLevelId 的 enemyDbRefs（卫戍随机敌人的覆写数值所在！）
    if (void *ed = tryRefs(enemyDataLd)) return ed;

    // 3. levelData.enemies (+0x70) 按 key / alias 匹配
    auto tryInline = [&](void *targetLd) -> void * {
        if (!AObjReadable(targetLd)) return nullptr;
        void *enArr = *(void **)((const char *)targetLd + 0x70);
        if (!AObjReadable(enArr)) return nullptr;
        int eLen = *(const int *)((const char *)enArr + 0x18);
        for (int r = 0; r < eLen && r < 512; ++r)
        {
            void *eObj = *(void **)((const char *)enArr + 0x20 + (size_t)r * 8);
            if (!AObjReadable(eObj)) continue;
            char eid[64] = { 0 }, eal[64] = { 0 };
            ACsToUtf8(*(Il2CppString **)((const char *)eObj + 0x20), eid, sizeof(eid));
            ACsToUtf8(*(Il2CppString **)((const char *)eObj + 0x48), eal, sizeof(eal));
            if (strcmp(eid, enemyKey) == 0 || (eal[0] && strcmp(eal, enemyKey) == 0))
                return eObj;
        }
        return nullptr;
    };
    if (void *ed = tryInline(ld)) return ed;
    if (void *ed = tryInline(enemyDataLd)) return ed;

    // 4. 按 randomEnemyAttributeDict[enemyKey].level（或 preferLvl）查 EnemyDB.TryGet(id, level, out)
    int lvl = preferLvl;
    if (lvl < 0 && AObjReadable(attrDict))
    {
        void *attrEntry = ListDictFindStr(attrDict, enemyKey);
        if (AObjReadable(attrEntry)) lvl = *(const int *)((const char *)attrEntry + 0x18);
    }
    if (lvl < 0) lvl = 0;
    if (outLvl) *outLvl = lvl;

    if (AObjReadable(edb) && g_mEnemyTryId)
    {
        Il2CppString *ks = ANewStr(enemyKey);
        if (ks)
        {
            int L = lvl;
            void *outEd = nullptr;
            void *ta[3] = { ks, &L, &outEd };
            if (AUnboxBool(ir::Invoke(g_mEnemyTryId, edb, ta)) && AObjReadable(outEd))
                return outEd;
            if (L != 0)
            {
                L = 0; outEd = nullptr;
                if (AUnboxBool(ir::Invoke(g_mEnemyTryId, edb, ta)) && AObjReadable(outEd))
                {
                    if (outLvl) *outLvl = 0;
                    return outEd;
                }
            }
        }
    }
    return nullptr;
}

static float AcCalcEnemyPower(const char *enemyKey, void *ld, void *enemyDataLd, void *attrDict, void *edb,
                              float fHp, float fAtk, float fDef, float fRes)
{
    int lvl = -1;
    void *ed = AcResolveEnemyData(enemyKey, -1, ld, enemyDataLd, attrDict, edb, &lvl);
    if (!AObjReadable(ed)) return 0.0f;
    void *attr = *(void **)((const char *)ed + 0x28);
    if (!AObjReadable(attr)) return 0.0f;
    float hp  = (float)AReadObscuredInt(attr, 0x10);
    float atk = (float)AReadObscuredInt(attr, 0x24);
    float def = (float)AReadObscuredInt(attr, 0x38);
    float res = AReadObscuredFloat(attr, 0x4C);
    return hp * fHp + atk * fAtk + def * fDef + res * fRes;
}

static void *AcLoadModeStageLevel(void *ad, const char *modeId)
{
    if (!AObjReadable(ad) || !modeId || !modeId[0] || !g_mLoadLevel) return nullptr;
    void *stageDict = *(void **)((const char *)ad + 0x40); // Dictionary<string, ActAutoChessStageData>
    void *sEnt = nullptr; int sCnt = 0;
    if (!GetDictRaw(stageDict, &sEnt, &sCnt)) return nullptr;

    char matchedStageId[64] = { 0 };
    for (int i = 0; i < sCnt && !matchedStageId[0]; ++i)
    {
        const char *e = (const char *)sEnt + 0x20 + (size_t)i * 0x18;
        if (*(const int *)e < 0) continue;
        void *sd = *(void **)(e + 0x10);
        if (!AObjReadable(sd)) continue;
        void *modesArr = *(void **)((const char *)sd + 0x18); // string[] mode
        if (!AObjReadable(modesArr)) continue;
        int mLen = *(const int *)((const char *)modesArr + 0x18);
        for (int k = 0; k < mLen && k < 64; ++k)
        {
            Il2CppString *ms = *(Il2CppString **)((const char *)modesArr + 0x20 + (size_t)k * 8);
            char mTmp[64] = { 0 };
            ACsToUtf8(ms, mTmp, sizeof(mTmp));
            if (strcmp(mTmp, modeId) == 0)
            {
                ACsToUtf8(*(Il2CppString **)((const char *)sd + 0x10), matchedStageId, sizeof(matchedStageId));
                break;
            }
        }
    }
    if (!matchedStageId[0]) return nullptr;

    if (!g_kStageDb) g_kStageDb = AFindClass("Torappu.StageDB", "Torappu", "StageDB");
    void *stInst = AReadSingleton(g_kStageDb);
    if (!AObjReadable(stInst)) return nullptr;
    Il2CppClass *own = nullptr;
    FieldInfo *fm = ArkReflectFindField(g_kStageDb, "m_data", &own);
    size_t dataOff = (fm && ir::Api().il2cpp_field_get_offset) ? ir::Api().il2cpp_field_get_offset(fm) : 0x50;
    void *stTbl = nullptr;
    if (!AMemReadable((const char *)stInst + dataOff, &stTbl, sizeof(stTbl)) || !AObjReadable(stTbl)) return nullptr;
    void *stagesDict = *(void **)((const char *)stTbl + 0x10); // Dictionary<string, StageData>
    void *stageData = DictFindStr(stagesDict, matchedStageId);
    if (!AObjReadable(stageData)) return nullptr;
    Il2CppString *slid = *(Il2CppString **)((const char *)stageData + 0x30); // StageData.levelId
    if (!AObjReadable(slid)) return nullptr;
    void *la[1] = { slid };
    void *sld = ir::Invoke(g_mLoadLevel, nullptr, la);
    return AObjReadable(sld) ? sld : nullptr;
}

static void ExtractRoundEnemiesOnGameThread()
{
    char modeId[64] = { 0 }, levelId[80] = { 0 }, reqType[32] = { 0 };
    int roundNum = 0, reqPackIdx = 0, reqNormIdx = 0, reqEliteIdx = 0;
    AcLock();
    snprintf(modeId, sizeof(modeId), "%s", g_reqRoundModeId);
    roundNum = g_reqRoundNum;
    snprintf(levelId, sizeof(levelId), "%s", g_reqRoundLevelId);
    snprintf(reqType, sizeof(reqType), "%s", g_reqRoundEnemyType);
    reqPackIdx  = g_reqRoundPackIdx;
    reqNormIdx  = g_reqRoundNormIdx;
    reqEliteIdx = g_reqRoundEliteIdx;
    AcUnlock();

    if (!levelId[0] || !g_mLoadLevel)
    {
        AcLock();
        snprintf(g_roundRespBuf, sizeof(g_roundRespBuf), "{\"ok\":0,\"msg\":\"LevelUtils.LoadLevel 未就绪\"}");
        AcUnlock();
        InterlockedIncrement(&g_roundEnSeq);
        return;
    }

    Il2CppString *ls = ANewStr(levelId);
    void *la[1] = { ls };
    void *ld = ir::Invoke(g_mLoadLevel, nullptr, la);
    if (!AObjReadable(ld))
    {
        AcLock();
        snprintf(g_roundRespBuf, sizeof(g_roundRespBuf), "{\"ok\":0,\"msg\":\"加载回合关卡失败：%s\"}", levelId);
        AcUnlock();
        InterlockedIncrement(&g_roundEnSeq);
        return;
    }

    void *ad  = AcGetActData();
    void *gd  = AcGetGameData();
    void *edb = AReadSingleton(g_kEnemyDb);
    void *constData = AObjReadable(gd) ? *(void **)((const char *)gd + 0xD0) : nullptr;
    void *attrDict  = AObjReadable(gd) ? *(void **)((const char *)gd + 0x80) : nullptr;

    // 加载卫戍随机敌人的数值定义母关 enemyDataLevelId（constData + 0xE8）
    void *enemyDataLd = nullptr;
    if (AObjReadable(constData))
    {
        Il2CppString *edLid = *(Il2CppString **)((const char *)constData + 0xE8);
        if (AObjReadable(edLid))
        {
            void *ela[1] = { edLid };
            void *tmp = ir::Invoke(g_mLoadLevel, nullptr, ela);
            if (AObjReadable(tmp)) enemyDataLd = tmp;
        }
    }

    // 读取 6 个模板敌人 key + 战力换算参数（对齐 RandomEnemyGenerater._InitData）
    char tmplKeys[6][64];
    memset(tmplKeys, 0, sizeof(tmplKeys));
    int minReplCnt = 1, maxReplCnt = 99, maxLevelCnt = 10;
    float fHp = 1.0f, fAtk = 1.0f, fDef = 1.0f, fRes = 1.0f;
    if (AObjReadable(constData))
    {
        minReplCnt  = *(const int *)((const char *)constData + 0x1C);
        maxReplCnt  = *(const int *)((const char *)constData + 0x20);
        maxLevelCnt = *(const int *)((const char *)constData + 0x68);
        fHp  = *(const float *)((const char *)constData + 0x78);
        fAtk = *(const float *)((const char *)constData + 0x7C);
        fDef = *(const float *)((const char *)constData + 0x80);
        fRes = *(const float *)((const char *)constData + 0x84);
        if (minReplCnt < 1) minReplCnt = 1;
        if (maxReplCnt < minReplCnt) maxReplCnt = 99;
        if (maxLevelCnt < 2) maxLevelCnt = 10;
        ACsToUtf8(*(Il2CppString **)((const char *)constData + 0x28), tmplKeys[0], 64); // NormalWalk
        ACsToUtf8(*(Il2CppString **)((const char *)constData + 0x40), tmplKeys[1], 64); // NormalFly
        ACsToUtf8(*(Il2CppString **)((const char *)constData + 0x30), tmplKeys[2], 64); // EliteWalk
        ACsToUtf8(*(Il2CppString **)((const char *)constData + 0x48), tmplKeys[3], 64); // EliteFly
        ACsToUtf8(*(Il2CppString **)((const char *)constData + 0x38), tmplKeys[4], 64); // SpecialWalk
        ACsToUtf8(*(Il2CppString **)((const char *)constData + 0x50), tmplKeys[5], 64); // SpecialFly
    }
    auto findTmplIdx = [&](const char *ek) -> int {
        if (!ek || !ek[0]) return -1;
        for (int t = 0; t < 6; ++t)
            if (tmplKeys[t][0] && strcmp(ek, tmplKeys[t]) == 0) return t;
        return -1;
    };

    // 检查本回合是否包含模板敌人（非 BOSS 随机回合均使用模板敌人）
    bool hasTemplates = false;
    void *wavesArr = *(void **)((const char *)ld + 0x80);
    if (AObjReadable(wavesArr))
    {
        int wLen = *(const int *)((const char *)wavesArr + 0x18);
        for (int wi = 0; wi < wLen && !hasTemplates; ++wi)
        {
            void *wv = *(void **)((const char *)wavesArr + 0x20 + (size_t)wi * 8);
            if (!AObjReadable(wv)) continue;
            void *frags = *(void **)((const char *)wv + 0x20);
            if (!AObjReadable(frags)) continue;
            int fLen = *(const int *)((const char *)frags + 0x18);
            for (int fi = 0; fi < fLen && !hasTemplates; ++fi)
            {
                void *fr = *(void **)((const char *)frags + 0x20 + (size_t)fi * 8);
                if (!AObjReadable(fr)) continue;
                void *acts = *(void **)((const char *)fr + 0x18);
                if (!AObjReadable(acts)) continue;
                int aLen = *(const int *)((const char *)acts + 0x18);
                for (int ai = 0; ai < aLen; ++ai)
                {
                    void *ac = *(void **)((const char *)acts + 0x20 + (size_t)ai * 8);
                    if (!AObjReadable(ac) || *(const int *)((const char *)ac + 0x10) != 0) continue;
                    char ek[64] = { 0 };
                    ACsToUtf8(*(Il2CppString **)((const char *)ac + 0x18), ek, sizeof(ek));
                    if (findTmplIdx(ek) >= 0) { hasTemplates = true; break; }
                }
            }
        }
    }

    // 读取本模式禁用敌人列表 modeDataDict[modeId].inactiveEnemyKey (+0xA0)
    void *inactiveList = nullptr;
    if (AObjReadable(ad) && modeId[0])
    {
        void *modeDict = *(void **)((const char *)ad + 0x10);
        void *md = DictFindStr(modeDict, modeId);
        if (AObjReadable(md))
            inactiveList = *(void **)((const char *)md + 0xA0);
    }
    auto isEnemyBanned = [&](const char *ek) -> bool {
        if (!ek || !ek[0] || !AObjReadable(inactiveList)) return false;
        void *it = nullptr; int sz = 0;
        if (!GetListRaw(inactiveList, &it, &sz)) return false;
        for (int i = 0; i < sz; ++i)
        {
            Il2CppString *s = *(Il2CppString **)((const char *)it + 0x20 + (size_t)i * 8);
            char tmp[64] = { 0 };
            ACsToUtf8(s, tmp, sizeof(tmp));
            if (strcmp(tmp, ek) == 0) return true;
        }
        return false;
    };

    // 若本回合使用模板敌人：按选中的词条（如 TIMES=频次）+ 前/后半程，精确选取 (specialKey, eliteKey, normalKey)
    const bool isFirstHalf = (roundNum > 0) ? (roundNum <= maxLevelCnt / 2) : false;
    char chosenType[32] = { 0 };
    char chosenTypeName[48] = { 0 };
    char specialKey[64] = { 0 }, eliteKey[64] = { 0 }, normalKey[64] = { 0 };

    struct TypeOpt { char type[32]; char name[48]; int sortId; int rnd; };
    TypeOpt availTypes[AC_MAX_ENEMY_TYPES];
    int availTypeN = 0;

    struct PackOpt { void *entry; char spKey[64]; char spName[64]; int normCnt; int eliteCnt; };
    PackOpt packs[48];
    int packN = 0;
    int selPackIdx = 0;

    struct SubOpt { char key[64]; char name[64]; };
    SubOpt normOpts[24], eliteOpts[24];
    int normOptN = 0, eliteOptN = 0;
    int selNormIdx = 0, selEliteIdx = 0;

    auto findTypeMeta = [&](const char *t, char *outName, int nameCap, int *outSort, int *outRnd) {
        if (outSort) *outSort = 999;
        if (outRnd) *outRnd = 0;
        if (outName && nameCap > 0) snprintf(outName, (size_t)nameCap, "%s", t);
        for (int i = 0; i < g_enemyTypeN; ++i)
        {
            if (strcmp(g_enemyTypes[i].type, t) == 0)
            {
                if (outName && nameCap > 0) snprintf(outName, (size_t)nameCap, "%s", g_enemyTypes[i].name);
                if (outSort) *outSort = g_enemyTypes[i].sortId;
                if (outRnd) *outRnd = g_enemyTypes[i].involveRandom;
                return;
            }
        }
    };

    if (hasTemplates && AObjReadable(ad))
    {
        void *spLd = *(void **)((const char *)ad + 0x120); // ListDict<string, ActAutochessSpecialEnemyEntry>
        void *spItems = nullptr; int spSz = 0;
        if (GetListRaw(spLd, &spItems, &spSz))
        {
            // 先收集本半程可用词条（若为空则放宽到全半程）
            for (int pass = 0; pass < 2 && availTypeN == 0; ++pass)
            {
                for (int i = 0; i < spSz; ++i)
                {
                    const char *kv = (const char *)spItems + 0x20 + (size_t)i * 0x10;
                    void *ent = *(void **)(kv + 0x08);
                    if (!AObjReadable(ent)) continue;
                    bool fh = (*(const unsigned char *)((const char *)ent + 0x24)) != 0;
                    if (pass == 0 && fh != isFirstHalf) continue;
                    char spk[64] = { 0 }, tp[32] = { 0 };
                    ACsToUtf8(*(Il2CppString **)((const char *)ent + 0x10), tp, sizeof(tp));
                    ACsToUtf8(*(Il2CppString **)((const char *)ent + 0x18), spk, sizeof(spk));
                    if (!tp[0] || !spk[0] || isEnemyBanned(spk)) continue;
                    bool dup = false;
                    for (int a = 0; a < availTypeN; ++a)
                        if (strcmp(availTypes[a].type, tp) == 0) { dup = true; break; }
                    if (!dup && availTypeN < AC_MAX_ENEMY_TYPES)
                    {
                        TypeOpt &o = availTypes[availTypeN++];
                        snprintf(o.type, sizeof(o.type), "%s", tp);
                        findTypeMeta(tp, o.name, sizeof(o.name), &o.sortId, &o.rnd);
                    }
                }
            }
            // 按 sortId 排序
            for (int a = 0; a < availTypeN; ++a)
                for (int b = a + 1; b < availTypeN; ++b)
                    if (availTypes[b].sortId < availTypes[a].sortId)
                    {
                        TypeOpt t = availTypes[a]; availTypes[a] = availTypes[b]; availTypes[b] = t;
                    }

            // 确定本次选用的词条
            if (reqType[0])
            {
                for (int a = 0; a < availTypeN; ++a)
                    if (strcmp(availTypes[a].type, reqType) == 0)
                    {
                        snprintf(chosenType, sizeof(chosenType), "%s", availTypes[a].type);
                        snprintf(chosenTypeName, sizeof(chosenTypeName), "%s", availTypes[a].name);
                        break;
                    }
            }
            if (!chosenType[0] && availTypeN > 0)
            {
                int pick = 0;
                for (int a = 0; a < availTypeN; ++a)
                    if (availTypes[a].rnd) { pick = a; break; }
                snprintf(chosenType, sizeof(chosenType), "%s", availTypes[pick].type);
                snprintf(chosenTypeName, sizeof(chosenTypeName), "%s", availTypes[pick].name);
            }

            // 收集 chosenType 下的所有合法出怪组合包
            if (chosenType[0])
            {
                for (int pass = 0; pass < 2 && packN == 0; ++pass)
                {
                    for (int i = 0; i < spSz && packN < 48; ++i)
                    {
                        const char *kv = (const char *)spItems + 0x20 + (size_t)i * 0x10;
                        void *ent = *(void **)(kv + 0x08);
                        if (!AObjReadable(ent)) continue;
                        bool fh = (*(const unsigned char *)((const char *)ent + 0x24)) != 0;
                        if (pass == 0 && fh != isFirstHalf) continue;
                        char tp[32] = { 0 }, spk[64] = { 0 };
                        ACsToUtf8(*(Il2CppString **)((const char *)ent + 0x10), tp, sizeof(tp));
                        ACsToUtf8(*(Il2CppString **)((const char *)ent + 0x18), spk, sizeof(spk));
                        if (strcmp(tp, chosenType) != 0 || !spk[0] || isEnemyBanned(spk)) continue;
                        PackOpt &po = packs[packN++];
                        memset(&po, 0, sizeof(po));
                        po.entry = ent;
                        snprintf(po.spKey, sizeof(po.spKey), "%s", spk);
                        LookupEnemyNameFast(edb, spk, po.spName, sizeof(po.spName));
                        void *nl = *(void **)((const char *)ent + 0x28);
                        void *el = *(void **)((const char *)ent + 0x30);
                        po.normCnt  = AObjReadable(nl) ? *(const int *)((const char *)nl + 0x18) : 0;
                        po.eliteCnt = AObjReadable(el) ? *(const int *)((const char *)el + 0x18) : 0;
                    }
                }
            }

            if (packN > 0)
            {
                selPackIdx = (reqPackIdx >= 0 && reqPackIdx < packN) ? reqPackIdx : 0;
                void *selEnt = packs[selPackIdx].entry;
                snprintf(specialKey, sizeof(specialKey), "%s", packs[selPackIdx].spKey);

                auto collectSub = [&](void *lst, SubOpt *dst, int &dstN, int capN) {
                    void *it = nullptr; int sz = 0;
                    if (!GetListRaw(lst, &it, &sz)) return;
                    for (int k = 0; k < sz && dstN < capN; ++k)
                    {
                        Il2CppString *ks = *(Il2CppString **)((const char *)it + 0x20 + (size_t)k * 8);
                        char ek[64] = { 0 };
                        ACsToUtf8(ks, ek, sizeof(ek));
                        if (!ek[0] || isEnemyBanned(ek)) continue;
                        snprintf(dst[dstN].key, sizeof(dst[dstN].key), "%s", ek);
                        LookupEnemyNameFast(edb, ek, dst[dstN].name, sizeof(dst[dstN].name));
                        ++dstN;
                    }
                };
                collectSub(*(void **)((const char *)selEnt + 0x28), normOpts, normOptN, 24);
                collectSub(*(void **)((const char *)selEnt + 0x30), eliteOpts, eliteOptN, 24);

                if (normOptN > 0)
                {
                    selNormIdx = (reqNormIdx >= 0 && reqNormIdx < normOptN) ? reqNormIdx : 0;
                    snprintf(normalKey, sizeof(normalKey), "%s", normOpts[selNormIdx].key);
                }
                if (eliteOptN > 0)
                {
                    selEliteIdx = (reqEliteIdx >= 0 && reqEliteIdx < eliteOptN) ? reqEliteIdx : 0;
                    snprintf(eliteKey, sizeof(eliteKey), "%s", eliteOpts[selEliteIdx].key);
                }
            }
        }
    }

    // 1. 解析本回合关卡 + 所属棋盘模式主关的真实符文倍率（绝不错误乘以奖励系数 mode.factor！）
    float gHpM = 1.0f, gAtkM = 1.0f, gDefM = 1.0f, gSpdM = 1.0f, gResM = 1.0f;
    float gHpA = 0.0f, gAtkA = 0.0f, gDefA = 0.0f, gSpdA = 0.0f, gResA = 0.0f;
    AcPerEnemyMod perMod[32];
    int perModN = 0;

    void *stageLd = AcLoadModeStageLevel(ad, modeId);
    if (AObjReadable(stageLd))
        AcParseLevelEnemyRunes(*(void **)((const char *)stageLd + 0x48),
                               gHpM, gAtkM, gDefM, gSpdM, gResM, gHpA, gAtkA, gDefA, gSpdA, gResA,
                               perMod, perModN, 32);
    AcParseLevelEnemyRunes(*(void **)((const char *)ld + 0x48),
                           gHpM, gAtkM, gDefM, gSpdM, gResM, gHpA, gAtkA, gDefA, gSpdA, gResA,
                           perMod, perModN, 32);

    // 若为 BOSS 回合，检查 bossInfoDict[bossId].bloodDataDict[modeId] 拿真实 BOSS 血量
    char bossEnemyKey[64] = { 0 };
    int  bossBloodOvr = 0;
    if (AObjReadable(ad) && AObjReadable(gd) && modeId[0])
    {
        // 从目录反查该 levelId 对应的 bossId
        char matchedBossId[48] = { 0 };
        AcLock();
        for (int mi = 0; mi < g_modeN && !matchedBossId[0]; ++mi)
        {
            if (strcmp(g_modes[mi].modeId, modeId) != 0) continue;
            for (int ri = 0; ri < g_modes[mi].roundN; ++ri)
            {
                if (strcmp(g_modes[mi].rounds[ri].levelId, levelId) == 0 && g_modes[mi].rounds[ri].bossId[0])
                {
                    snprintf(matchedBossId, sizeof(matchedBossId), "%s", g_modes[mi].rounds[ri].bossId);
                    break;
                }
            }
        }
        AcUnlock();

        if (matchedBossId[0])
        {
            void *gdBossDict = *(void **)((const char *)gd + 0x48);
            void *bi = DictFindStr(gdBossDict, matchedBossId);
            if (AObjReadable(bi))
                ACsToUtf8(*(Il2CppString **)((const char *)bi + 0x18), bossEnemyKey, sizeof(bossEnemyKey));
            void *adBossDict = *(void **)((const char *)ad + 0x118);
            void *be = DictFindStr(adBossDict, matchedBossId);
            if (AObjReadable(be))
            {
                void *bloodDict = *(void **)((const char *)be + 0x20); // Dictionary<string, int>
                void *blEnt = nullptr; int blCnt = 0;
                if (GetDictRaw(bloodDict, &blEnt, &blCnt))
                {
                    for (int bii = 0; bii < blCnt; ++bii)
                    {
                        const char *e = (const char *)blEnt + 0x20 + (size_t)bii * 0x18;
                        if (*(const int *)e < 0) continue;
                        char bk[64] = { 0 };
                        ACsToUtf8(*(Il2CppString **)(e + 0x08), bk, sizeof(bk));
                        if (strcmp(bk, modeId) == 0)
                        {
                            int bv = *(const int *)(e + 0x10);
                            if (bv > 0) bossBloodOvr = bv;
                            break;
                        }
                    }
                }
            }
        }
    }

    // 2. 扫描 waves -> fragments -> actions，对模板敌人执行与原生完全一致的替换 + 空地过滤 + 战力换算数量/间隔
    const int MAX_ROUND_ITEMS = 96;
    RoundEnemyAgg *items = (RoundEnemyAgg *)calloc(MAX_ROUND_ITEMS, sizeof(RoundEnemyAgg));
    int itemN = 0;
    if (items && AObjReadable(wavesArr))
    {
        int wLen = *(const int *)((const char *)wavesArr + 0x18);
        for (int wi = 0; wi < wLen && itemN < MAX_ROUND_ITEMS; ++wi)
        {
            void *wv = *(void **)((const char *)wavesArr + 0x20 + (size_t)wi * 8);
            if (!AObjReadable(wv)) continue;
            float wDelay = *(const float *)((const char *)wv + 0x10);
            void *frags = *(void **)((const char *)wv + 0x20);
            if (!AObjReadable(frags)) continue;
            int fLen = *(const int *)((const char *)frags + 0x18);
            float fragAcc = wDelay;
            for (int fi = 0; fi < fLen && itemN < MAX_ROUND_ITEMS; ++fi)
            {
                void *fr = *(void **)((const char *)frags + 0x20 + (size_t)fi * 8);
                if (!AObjReadable(fr)) continue;
                float fDelay = *(const float *)((const char *)fr + 0x10);
                void *acts = *(void **)((const char *)fr + 0x18);
                if (!AObjReadable(acts)) continue;
                int aLen = *(const int *)((const char *)acts + 0x18);
                float fragMaxEnd = 0.0f;
                for (int ai = 0; ai < aLen && itemN < MAX_ROUND_ITEMS; ++ai)
                {
                    void *ac = *(void **)((const char *)acts + 0x20 + (size_t)ai * 8);
                    if (!AObjReadable(ac)) continue;
                    int actType = *(const int *)((const char *)ac + 0x10); // 0=SPAWN
                    if (actType != 0) continue;
                    unsigned char isValid = *(const unsigned char *)((const char *)ac + 0x5E);
                    if (!isValid) continue;

                    char ek[64] = { 0 };
                    ACsToUtf8(*(Il2CppString **)((const char *)ac + 0x18), ek, sizeof(ek));
                    int cnt = *(const int *)((const char *)ac + 0x20);
                    float pd = *(const float *)((const char *)ac + 0x24);
                    float intv = *(const float *)((const char *)ac + 0x28);
                    if (!ek[0] || cnt <= 0) continue;

                    float actEnd = pd + (float)(cnt > 1 ? cnt - 1 : 0) * (intv > 0.0f ? intv : 0.0f);
                    if (actEnd > fragMaxEnd) fragMaxEnd = actEnd;

                    int tmplIdx = hasTemplates ? findTmplIdx(ek) : -1;
                    if (tmplIdx >= 0)
                    {
                        const char *replKey = (tmplIdx < 2) ? normalKey : ((tmplIdx < 4) ? eliteKey : specialKey);
                        if (!replKey || !replKey[0]) continue;
                        void *replAttr = AObjReadable(attrDict) ? ListDictFindStr(attrDict, replKey) : nullptr;
                        if (!AObjReadable(replAttr)) continue;

                        const bool isFlyTmpl  = (tmplIdx == 1 || tmplIdx == 3 || tmplIdx == 5);
                        const bool replIsFly  = (*(const unsigned char *)((const char *)replAttr + 0x28)) != 0;
                        // 严格对齐 _DoReplaceActionDataClient (0xC2A56B..0xC2A582)：地面模板不放空怪，空中模板不放地怪，不匹配直接丢弃！
                        if (replIsFly != isFlyTmpl) continue;

                        int replLvl = *(const int *)((const char *)replAttr + 0x18);
                        float replEffFac = *(const float *)((const char *)replAttr + 0x2C);
                        if (replEffFac <= 0.0001f) replEffFac = 1.0f;

                        void *origAttr = AObjReadable(attrDict) ? ListDictFindStr(attrDict, ek) : nullptr;
                        float origEffFac = (AObjReadable(origAttr) && *(const float *)((const char *)origAttr + 0x2C) > 0.0001f)
                                           ? *(const float *)((const char *)origAttr + 0x2C) : 1.0f;

                        int newCnt = cnt;
                        float newIntv = intv;
                        float origPwr = AcCalcEnemyPower(ek, ld, enemyDataLd, attrDict, edb, fHp, fAtk, fDef, fRes);
                        float newPwr  = AcCalcEnemyPower(replKey, ld, enemyDataLd, attrDict, edb, fHp, fAtk, fDef, fRes);
                        if (origPwr > 0.001f && newPwr > 0.001f)
                        {
                            float origEff    = (float)cnt * origPwr / origEffFac;
                            float newUnitEff = newPwr / replEffFac;
                            float rawCnt     = origEff / newUnitEff;
                            float fl = floorf(rawCnt);
                            float df = rawCnt - fl;
                            int rc = (int)fl;
                            if (df > 0.5f || (df == 0.5f && (rc & 1))) ++rc;
                            if (rc < minReplCnt) rc = minReplCnt;
                            if (rc > maxReplCnt) rc = maxReplCnt;
                            if (rc < 1) rc = 1;
                            newCnt = rc;
                            newIntv = ((float)cnt * intv) / (float)newCnt;
                        }

                        RoundEnemyAgg &ag = items[itemN++];
                        memset(&ag, 0, sizeof(ag));
                        snprintf(ag.key, sizeof(ag.key), "%s", replKey);
                        ag.level    = replLvl;
                        ag.count    = newCnt;
                        ag.interval = (newIntv >= 0.05f) ? newIntv : 0.1f;
                        ag.delay    = fragAcc + fDelay + pd;
                        if (ag.delay < 0.0f) ag.delay = 0.0f;
                        ag.waveIdx  = wi;
                        ag.role     = tmplIdx / 2; // 0=普通, 1=精英, 2=词条核心
                    }
                    else
                    {
                        RoundEnemyAgg &ag = items[itemN++];
                        memset(&ag, 0, sizeof(ag));
                        snprintf(ag.key, sizeof(ag.key), "%s", ek);
                        ag.level    = -1;
                        ag.count    = cnt;
                        ag.interval = (intv >= 0.05f) ? intv : 1.0f;
                        ag.delay    = fragAcc + fDelay + pd;
                        if (ag.delay < 0.0f) ag.delay = 0.0f;
                        ag.waveIdx  = wi;
                        ag.role     = 3; // 固定/BOSS
                    }
                }
                fragAcc += fDelay + fragMaxEnd;
            }
        }
    }

    // 3. 若 waves 为空，回退列举 enemyDbRefs 里的非模板敌人
    void *refsArr = *(void **)((const char *)ld + 0x78);
    if (items && itemN == 0 && AObjReadable(refsArr))
    {
        int rLen = *(const int *)((const char *)refsArr + 0x18);
        for (int i = 0; i < rLen && itemN < MAX_ROUND_ITEMS; ++i)
        {
            void *ref = *(void **)((const char *)refsArr + 0x20 + (size_t)i * 8);
            if (!AObjReadable(ref)) continue;
            char ek[64] = { 0 };
            ACsToUtf8(*(Il2CppString **)((const char *)ref + 0x18), ek, sizeof(ek));
            if (!ek[0] || findTmplIdx(ek) >= 0) continue;
            RoundEnemyAgg &ag = items[itemN++];
            memset(&ag, 0, sizeof(ag));
            snprintf(ag.key, sizeof(ag.key), "%s", ek);
            ag.level = *(const int *)((const char *)ref + 0x20);
            ag.count = 1;
            ag.interval = 2.0f;
            ag.delay = (float)i * 1.5f;
            ag.role = 3;
        }
    }

    // 4. 为每条出怪解析真实属性（levelData.enemyDbRefs -> enemyDataLevel.enemyDbRefs -> levelData.enemies -> EnemyDB(key, level)）并应用真实关卡符文
    int totalUnits = 0;
    for (int i = 0; items && i < itemN; ++i)
    {
        RoundEnemyAgg &ag = items[i];
        totalUnits += ag.count;
        int resolvedLvl = ag.level;
        void *ed = AcResolveEnemyData(ag.key, ag.level, ld, enemyDataLd, attrDict, edb, &resolvedLvl);
        ag.level = resolvedLvl;
        snprintf(ag.name, sizeof(ag.name), "%s", ag.key);
        if (AObjReadable(ed))
        {
            char nm[64] = { 0 };
            ACsToUtf8(*(Il2CppString **)((const char *)ed + 0x10), nm, sizeof(nm));
            if (nm[0]) snprintf(ag.name, sizeof(ag.name), "%s", nm);
            ag.motion = *(const int *)((const char *)ed + 0x34);
            int lvType = *(const int *)((const char *)ed + 0x60);
            ag.isBoss = (lvType >= 2) ? 1 : 0;

            void *attr = *(void **)((const char *)ed + 0x28);
            if (AObjReadable(attr))
            {
                float hp  = (float)AReadObscuredInt(attr, 0x10);
                float atk = (float)AReadObscuredInt(attr, 0x24);
                float def = (float)AReadObscuredInt(attr, 0x38);
                float res = AReadObscuredFloat(attr, 0x4C);
                float spd = AReadObscuredFloat(attr, 0x8C);

                float hm = gHpM, am = gAtkM, dm = gDefM, sm = gSpdM, rm = gResM;
                float ha = gHpA, aa = gAtkA, da = gDefA, sa = gSpdA, ra = gResA;
                for (int p = 0; p < perModN; ++p)
                {
                    if (strcmp(perMod[p].key, ag.key) == 0)
                    {
                        hm *= perMod[p].hpM;  am *= perMod[p].atkM;
                        dm *= perMod[p].defM; sm *= perMod[p].spdM;
                        rm *= perMod[p].resM;
                        ha += perMod[p].hpA;  aa += perMod[p].atkA;
                        da += perMod[p].defA; sa += perMod[p].spdA;
                        ra += perMod[p].resA;
                    }
                }
                ag.hp  = (int)((hp  + ha) * hm + 0.5f);
                ag.atk = (int)((atk + aa) * am + 0.5f);
                ag.def = (int)((def + da) * dm + 0.5f);
                ag.res = (int)((res + ra) * rm + 0.5f);
                ag.spd = (spd + sa) * sm;

                if (bossBloodOvr > 0 && bossEnemyKey[0] && strcmp(ag.key, bossEnemyKey) == 0)
                    ag.hp = bossBloodOvr;

                if (ag.hp < 1) ag.hp = 1;
                if (ag.atk < 0) ag.atk = 0;
                if (ag.def < 0) ag.def = 0;
                if (ag.res < 0) ag.res = 0;
                if (ag.res > 100) ag.res = 100;
                if (ag.spd < 0.05f) ag.spd = 0.5f;
            }
        }
    }

    // 5. 序列化 JSON
    AcLock();
    int cap = (int)sizeof(g_roundRespBuf);
    int o = 0;
    char emid[96], elid[128], eet[64], eetn[96];
    AJsonEsc(emid, sizeof(emid), modeId);
    AJsonEsc(elid, sizeof(elid), levelId);
    AJsonEsc(eet,  sizeof(eet),  chosenType);
    AJsonEsc(eetn, sizeof(eetn), chosenTypeName);
    o += snprintf(g_roundRespBuf + o, (size_t)(cap - o),
        "{\"ok\":1,\"modeId\":\"%s\",\"round\":%d,\"levelId\":\"%s\","
        "\"hasTemplates\":%d,\"isFirstHalf\":%d,\"enemyType\":\"%s\",\"enemyTypeName\":\"%s\","
        "\"hpMul\":%.2f,\"atkMul\":%.2f,\"defMul\":%.2f,\"totalUnits\":%d,\"availTypes\":[",
        emid, roundNum, elid, hasTemplates ? 1 : 0, isFirstHalf ? 1 : 0, eet, eetn,
        gHpM, gAtkM, gDefM, totalUnits);
    for (int i = 0; i < availTypeN && o + 128 < cap; ++i)
    {
        char t1[64], n1[96];
        AJsonEsc(t1, sizeof(t1), availTypes[i].type);
        AJsonEsc(n1, sizeof(n1), availTypes[i].name);
        o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "%s{\"t\":\"%s\",\"n\":\"%s\"}", i ? "," : "", t1, n1);
    }
    o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "],\"packIdx\":%d,\"packs\":[", selPackIdx);
    for (int i = 0; i < packN && o + 180 < cap; ++i)
    {
        char pk[96], pn[96];
        AJsonEsc(pk, sizeof(pk), packs[i].spKey);
        AJsonEsc(pn, sizeof(pn), packs[i].spName);
        o += snprintf(g_roundRespBuf + o, (size_t)(cap - o),
            "%s{\"idx\":%d,\"k\":\"%s\",\"n\":\"%s\",\"nc\":%d,\"ec\":%d}",
            i ? "," : "", i, pk, pn, packs[i].normCnt, packs[i].eliteCnt);
    }
    o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "],\"normIdx\":%d,\"norms\":[", selNormIdx);
    for (int i = 0; i < normOptN && o + 160 < cap; ++i)
    {
        char nk[96], nn[96];
        AJsonEsc(nk, sizeof(nk), normOpts[i].key);
        AJsonEsc(nn, sizeof(nn), normOpts[i].name);
        o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "%s{\"idx\":%d,\"k\":\"%s\",\"n\":\"%s\"}", i ? "," : "", i, nk, nn);
    }
    o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "],\"eliteIdx\":%d,\"elites\":[", selEliteIdx);
    for (int i = 0; i < eliteOptN && o + 160 < cap; ++i)
    {
        char ek[96], en[96];
        AJsonEsc(ek, sizeof(ek), eliteOpts[i].key);
        AJsonEsc(en, sizeof(en), eliteOpts[i].name);
        o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "%s{\"idx\":%d,\"k\":\"%s\",\"n\":\"%s\"}", i ? "," : "", i, ek, en);
    }
    o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "],\"enemies\":[");
    for (int i = 0; items && i < itemN && o + 260 < cap; ++i)
    {
        char ek[96], enm[96];
        AJsonEsc(ek, sizeof(ek), items[i].key);
        AJsonEsc(enm, sizeof(enm), items[i].name);
        o += snprintf(g_roundRespBuf + o, (size_t)(cap - o),
            "%s{\"k\":\"%s\",\"n\":\"%s\",\"lvl\":%d,\"cnt\":%d,\"intv\":%.2f,\"delay\":%.1f,\"w\":%d,\"role\":%d,"
            "\"hp\":%d,\"atk\":%d,\"def\":%d,\"res\":%d,\"spd\":%.2f,\"m\":%d,\"boss\":%d}",
            i ? "," : "", ek, enm, items[i].level, items[i].count, items[i].interval, items[i].delay,
            items[i].waveIdx, items[i].role,
            items[i].hp, items[i].atk, items[i].def, items[i].res, items[i].spd, items[i].motion, items[i].isBoss);
    }
    o += snprintf(g_roundRespBuf + o, (size_t)(cap - o), "]}");
    AcUnlock();
    free(items);
    InterlockedIncrement(&g_roundEnSeq);
}

// ---------------------------------------------------------------- 卫戍空降：发起动态加载，实际特质符文在 FinishDeployRuntimeChar 中带精确 cardUid 注入
static void PrepareAirdropOnGameThread()
{
    AcPendingAirdrop req;
    AcLock();
    req = g_pendAirdrop;
    AcUnlock();
    if (!req.active || !req.charId[0]) return;

    Log("[ac_lab] 卫戍空降开始预加载 chess=%s char=%s golden=%d withTrait=%d garrisons=%d -> (%d,%d)",
        req.chessId, req.charId, req.isGolden, req.withTrait, req.garrisonN, req.row, req.col);

    // 复用 sandbox_lab 的全干员动态加载与部署引擎（自动预加载模型/技能/模组/伴生召唤物）
    char dummyOut[512];
    ArkWebSbDeployChar(req.charId, req.phase, req.level, req.pot,
                       req.skill, req.skillLv, req.row, req.col, req.dir, req.team,
                       "", req.equipId, req.equipLv, dummyOut, sizeof(dummyOut));
}

} // namespace

// ================================================================ 生命周期与回调
void ArkAcLabReady()
{
    EnsureAcCs();
    g_kBc          = AFindClass("Torappu.Battle.BattleController", "Torappu.Battle", "BattleController");
    if (g_kBc)
    {
        g_mBcIsAc           = AFindMethod(g_kBc, "get_isAutoChessMode", 0);
        // 精确取 GetDeck(PlayerSide) 重载（避免拿到 GetDeck(Entity)！）
        Il2CppApi &api = ir::Api();
        void *it = nullptr; MethodInfo *m = nullptr;
        while (api.il2cpp_class_get_methods && (m = api.il2cpp_class_get_methods(g_kBc, &it)) != nullptr)
        {
            const char *mn = api.il2cpp_method_get_name(m);
            if (!mn || strcmp(mn, "GetDeck") != 0 || api.il2cpp_method_get_param_count(m) != 1) continue;
            Il2CppType *t0 = api.il2cpp_method_get_param(m, 0);
            Il2CppClass *k0 = t0 && api.il2cpp_class_from_type ? api.il2cpp_class_from_type(t0) : nullptr;
            const char *kn = k0 && api.il2cpp_class_get_name ? api.il2cpp_class_get_name(k0) : nullptr;
            if (kn && strcmp(kn, "PlayerSide") == 0) { g_mBcGetDeck = m; break; }
        }
        g_mBcAddGlobalBuff  = AFindMethod(g_kBc, "CreateAndAttachAllUnitGlobalBuff", 1);
        g_mBcInitGlobalBuff = AFindMethod(g_kBc, "CreateAndInitGlobalBuff", 1);
        g_offBcRuneMgr      = AFieldOff(g_kBc, "m_runeManager", 0x100);
        g_offBcUnitMgr      = AFieldOff(g_kBc, "<unitManager>k__BackingField", 0x2C0);
        g_offBcPlayerSide   = AFieldOff(g_kBc, "<playerSide>k__BackingField", 0x18);
    }
    g_kUm = AFindClass("Torappu.Battle.UnitManager", "Torappu.Battle", "UnitManager");
    if (g_kUm) g_offUmChars = AFieldOff(g_kUm, "<characters>k__BackingField", 0x18);
    g_kChar = AFindClass("Torappu.Battle.Character", "Torappu.Battle", "Character");
    if (g_kChar) g_mCharHasSkill = AFindMethod(g_kChar, "get_hasSkill", 0);
    g_kAcTrig = AFindClass("Torappu.Battle.AutoChess.AutoChessBattleTrigger", "Torappu.Battle.AutoChess", "AutoChessBattleTrigger");
    if (g_kAcTrig)
    {
        g_mAcTrigGetTypes = AFindMethod(g_kAcTrig, "_GetOrCacheTriggerType", 1);
        g_mAcTrigTrySkill = AFindMethod(g_kAcTrig, "_TryTriggerSkill", 2);
    }
    g_kActDb        = AFindClass("Torappu.ActivityDB", "Torappu", "ActivityDB");
    g_kStageDb      = AFindClass("Torappu.StageDB", "Torappu", "StageDB");
    g_kEnemyDb      = AFindClass("Torappu.EnemyDB", "Torappu", "EnemyDB");
    if (g_kEnemyDb)
    {
        g_mEnemyTryRef  = AFindMethod(g_kEnemyDb, "TryGet", 2);
        g_mEnemyTryId   = AFindMethod(g_kEnemyDb, "TryGet", 3);
        g_mEnemyGetName = AFindMethod(g_kEnemyDb, "GetEnemyName", 1);
    }
    g_kCharDb       = AFindClass("Torappu.CharacterDB", "Torappu", "CharacterDB");
    if (g_kCharDb)
    {
        g_mCharTryGet    = AFindMethod(g_kCharDb, "CharUtilOnlyTryGetValue", 2);
        g_offCharDataMap = AFieldOff(g_kCharDb, "m_dataMap", 0x58);
    }
    g_kAcGameMgr    = AFindClass("Torappu.Battle.AutoChess.AutoChessGameManager", "Torappu.Battle.AutoChess", "AutoChessGameManager");

    g_kLevelUtils   = AFindClass("Torappu.Battle.LevelUtils", "Torappu.Battle", "LevelUtils");
    if (g_kLevelUtils)
        g_mLoadLevel = AFindMethod(g_kLevelUtils, "LoadLevel", 1);

    g_kRuneMgr = AFindClass("Torappu.Battle.Runes.RuneManager", "Torappu.Battle.Runes", "RuneManager");
    if (g_kRuneMgr)
        g_mRmCreate = AFindMethod(g_kRuneMgr, "CreateRune", 1);

    g_kRuneData = AFindClass("Torappu.RuneData", "Torappu", "RuneData");
    if (g_kRuneData)
    {
        g_mRdCtor      = AFindMethod(g_kRuneData, ".ctor", 0);
        g_mRdInitIfNot = AFindMethod(g_kRuneData, "InitIfNot", 0);
    }
    g_kRuneSel  = AFindClass("Torappu.RuneData.Selector", "Torappu", "Selector");
    if (!g_kRuneSel && g_kRuneData)
    {
        // 通过字段类型直接取嵌套类 Selector
        FieldInfo *fs = ir::Api().il2cpp_class_get_field_from_name ? ir::Api().il2cpp_class_get_field_from_name(g_kRuneData, "selector") : nullptr;
        if (fs && ir::Api().il2cpp_field_get_type && ir::Api().il2cpp_class_from_type)
            g_kRuneSel = ir::Api().il2cpp_class_from_type(ir::Api().il2cpp_field_get_type(fs));
    }
    if (g_kRuneSel)
    {
        g_mSelCtor = AFindMethod(g_kRuneSel, ".ctor", 0);
        // 顺手拿到 List<string> 具体泛型类
        FieldInfo *ff = ir::Api().il2cpp_class_get_field_from_name ? ir::Api().il2cpp_class_get_field_from_name(g_kRuneSel, "charIdFilter") : nullptr;
        if (ff && ir::Api().il2cpp_field_get_type && ir::Api().il2cpp_class_from_type)
        {
            g_kStrList = ir::Api().il2cpp_class_from_type(ir::Api().il2cpp_field_get_type(ff));
            if (g_kStrList)
            {
                g_mStrListCtor = AFindMethod(g_kStrList, ".ctor", 0);
                g_mStrListAdd  = AFindMethod(g_kStrList, "Add", 1);
            }
        }
    }

    g_kBb = AFindClass("Torappu.Blackboard", "Torappu", "Blackboard");
    if (g_kBb)
    {
        g_mBbCtor1     = AFindMethod(g_kBb, ".ctor", 1);
        g_mBbTryGetStr = AFindMethod(g_kBb, "TryGetString", 2);
        // 找 Assign(string, float) 与 Assign(string, string) 两个重载
        Il2CppApi &api = ir::Api();
        void *it = nullptr; MethodInfo *m = nullptr;
        while (api.il2cpp_class_get_methods && (m = api.il2cpp_class_get_methods(g_kBb, &it)) != nullptr)
        {
            const char *mn = api.il2cpp_method_get_name(m);
            if (!mn || strcmp(mn, "Assign") != 0 || api.il2cpp_method_get_param_count(m) != 2) continue;
            Il2CppType *t1 = api.il2cpp_method_get_param(m, 1);
            Il2CppClass *k1 = t1 && api.il2cpp_class_from_type ? api.il2cpp_class_from_type(t1) : nullptr;
            const char *kn = k1 && api.il2cpp_class_get_name ? api.il2cpp_class_get_name(k1) : nullptr;
            if (!kn) continue;
            if (!g_mBbAssignF && strcmp(kn, "Single") == 0) g_mBbAssignF = m;
            if (!g_mBbAssignS && strcmp(kn, "String") == 0) g_mBbAssignS = m;
        }
    }

    // 安装 7 个轻量 Detour（仅在对应开关打开或有空降记录时接管，其余直接透传 orig）
    if (!g_hooksInstalled)
    {
        int okCnt = 0;
        auto hookMethod = [&](Il2CppClass *k, const char *mName, int argc, void *detour, void **origOut) {
            if (!k) return;
            MethodInfo *m = AFindMethod(k, mName, argc);
            if (!m || !*(void **)m) return;
            void *tr = il2cpp::hook::Detour(*(void **)m, detour);
            if (tr) { *origOut = tr; ++okCnt; }
        };

        hookMethod(g_kRuneMgr, "PreprocessRuneData", 0, (void *)DetourRmPreprocessRuneData, &g_origRmPreprocess);

        Il2CppClass *kStack  = AFindClass("AutoChessAssignBondStackCntToBB", nullptr, "AutoChessAssignBondStackCntToBB");
        Il2CppClass *kFilter = AFindClass("AutoChessFilterCharacterBondIds", nullptr, "AutoChessFilterCharacterBondIds");
        Il2CppClass *kCharC  = AFindClass("AutoChessAssignBondCharCntToBB", nullptr, "AutoChessAssignBondCharCntToBB");
        Il2CppClass *kSameC  = AFindClass("AutoChessAssignSameBondCharacterCntToBB", nullptr, "AutoChessAssignSameBondCharacterCntToBB");
        Il2CppClass *kActC   = AFindClass("AutoChessAssignActiveGarrisonBondCntToBlackboard", nullptr, "AutoChessAssignActiveGarrisonBondCntToBlackboard");
        Il2CppClass *kInBat  = AFindClass("AutoChessIsInBattle", nullptr, "AutoChessIsInBattle");

        hookMethod(kStack,  "Execute", 3, (void *)DetourAssignBondStackCnt,  &g_origAssignStackCnt);
        hookMethod(kFilter, "Execute", 3, (void *)DetourFilterCharBondIds,   &g_origFilterBondIds);
        hookMethod(kCharC,  "Execute", 3, (void *)DetourAssignBondCharCnt,   &g_origAssignCharCnt);
        hookMethod(kSameC,  "Execute", 3, (void *)DetourAssignSameBondCnt,   &g_origAssignSameCnt);
        hookMethod(kActC,   "Execute", 3, (void *)DetourAssignActGarrisonCnt,&g_origAssignActCnt);
        hookMethod(kInBat,  "Execute", 3, (void *)DetourAcIsInBattle,        &g_origIsInBattle);
        hookMethod(g_kAcTrig, "_TryTriggerAvailableSkills", 0, (void *)DetourAcTryTriggerSkills, &g_origAcTryTrigger);

        g_hooksInstalled = 1;
        Log("[ac_lab] 卫戍实验室就绪：已安装 %d/8 钩子 (RuneSel=%p StrList=%p LoadLevel=%p AcTrig=%p/%p)",
            okCnt, (void *)g_kRuneSel, (void *)g_kStrList, (void *)g_mLoadLevel,
            (void *)g_mAcTrigGetTypes, (void *)g_mAcTrigTrySkill);
    }
}

void ArkAcLabPump()
{
    // 清理过期的空降挂起标记
    if (InterlockedCompareExchange(&g_pendAirdrop.active, 0, 0) != 0)
    {
        if (GetTickCount() - g_pendAirdrop.sinceMs > 18000)
            InterlockedExchange(&g_pendAirdrop.active, 0);
    }

    if (InterlockedExchange(&g_catalogReq, 0) != 0)
        BuildCatalogOnGameThread();

    if (InterlockedExchange(&g_reqRoundEn, 0) != 0)
        ExtractRoundEnemiesOnGameThread();

    if (InterlockedExchange(&g_reqAirdropPrep, 0) != 0)
        PrepareAirdropOnGameThread();
}

void ArkAcLabTick()
{
    // 仅在 ActivityDB.m_data 与 CharacterDB 已真正加载完成时才触发一次目录建表（避免启动期反复打扰游戏线程）
    if (!InterlockedCompareExchange(&g_catalogLoaded, 0, 0) && g_kActDb)
    {
        static unsigned long s_lastTry = 0;
        const unsigned long now = GetTickCount();
        if (now - s_lastTry >= 3000)
        {
            s_lastTry = now;
            if (AObjReadable(AcGetActData()) && AObjReadable(GetCharDbInst()))
                InterlockedExchange(&g_catalogReq, 1);
        }
    }
}

void ArkAcLabRevokeAll()
{
    InterlockedExchange(&g_normEnabled, 0);
    AcLock();
    g_airdropRecN = 0;
    g_acAutoCharN = 0;
    g_lastAcAutoBc = nullptr;
    g_lastInjectedRm = nullptr;
    AcUnlock();
}

int ArkAcLabCollectExtraPreloadPaths(const char *charId, char outPaths[][160], int maxN)
{
    if (!charId || !charId[0] || !outPaths || maxN <= 0) return 0;
    if (!InterlockedCompareExchange(&g_pendAirdrop.active, 0, 0)) return 0;

    AcPendingAirdrop req;
    AcLock();
    req = g_pendAirdrop;
    AcUnlock();
    if (!req.active || strcmp(req.charId, charId) != 0 || !req.withTrait || req.garrisonN <= 0) return 0;

    void *ad = AcGetActData();
    void *gdDict = AObjReadable(ad) ? *(void **)((const char *)ad + 0xB8) : nullptr;
    if (!AObjReadable(gdDict)) return 0;

    Il2CppString *kKey = ANewStr("key");
    if (!kKey) return 0;

    int cnt = 0;
    for (int i = 0; i < req.garrisonN && cnt < maxN; ++i)
    {
        void *gd = DictFindStr(gdDict, req.garrisons[i]);
        if (!AObjReadable(gd)) continue;
        Il2CppString *rk = *(Il2CppString **)((const char *)gd + 0x50); // battleRuneKey
        void *rbb = *(void **)((const char *)gd + 0x58);                // blackboard
        if (!AObjReadable(rk) || !AObjReadable(rbb)) continue;
        char rkBuf[64] = { 0 };
        ACsToUtf8(rk, rkBuf, sizeof(rkBuf));
        if (!rkBuf[0]) continue;
        // env_gbuff_new / env_gbuff_new_with_verify 等全局 Buff 符文需要预加载 battle/prefabs/[uc]globalbuffs/<key>
        if (strstr(rkBuf, "gbuff") != nullptr || strstr(rkBuf, "global_buff") != nullptr)
        {
            char gbKey[96] = { 0 };
            BbReadStr(rbb, kKey, gbKey, sizeof(gbKey));
            if (gbKey[0])
            {
                char fullPath[160];
                snprintf(fullPath, sizeof(fullPath), "battle/prefabs/[uc]globalbuffs/%s", gbKey);
                bool dup = false;
                for (int j = 0; j < cnt; ++j) if (strcmp(outPaths[j], fullPath) == 0) { dup = true; break; }
                if (!dup) snprintf(outPaths[cnt++], 160, "%s", fullPath);
            }
        }
    }
    return cnt;
}

bool ArkAcLabHasPendingAirdropFor(const char *charId)
{
    if (!charId || !charId[0]) return false;
    if (!InterlockedCompareExchange(&g_pendAirdrop.active, 0, 0)) return false;
    AcLock();
    bool hit = (g_pendAirdrop.active && strcmp(g_pendAirdrop.charId, charId) == 0);
    AcUnlock();
    return hit;
}

void ArkAcLabBeforeCharSpawn(uint32_t cardUid, int playerSide, const char *charId)
{
    g_pendAirdropRunesN = 0;
    if (!charId || !charId[0]) return;
    if (!InterlockedCompareExchange(&g_pendAirdrop.active, 0, 0)) return;

    AcPendingAirdrop req;
    AcLock();
    req = g_pendAirdrop;
    AcUnlock();
    if (!req.active || strcmp(req.charId, charId) != 0 || !req.withTrait || req.garrisonN <= 0) return;

    void *bc = AReadSingleton(g_kBc);
    void *rm = AMonoAlive(bc) ? *(void **)((const char *)bc + g_offBcRuneMgr) : nullptr;
    void *ad = AcGetActData();
    void *gdDict = AObjReadable(ad) ? *(void **)((const char *)ad + 0xB8) : nullptr;
    if (!AObjReadable(rm) || !AObjReadable(gdDict) || !g_mRmCreate) return;

    const unsigned char pMask = (playerSide > 0) ? PlayerSideToMask(playerSide) : 0xFF;
    const int pIdx = (playerSide > 0) ? (playerSide - 1) : 0;

    int created = 0;
    for (int i = 0; i < req.garrisonN; ++i)
    {
        void *gd = DictFindStr(gdDict, req.garrisons[i]);
        if (!AObjReadable(gd)) continue;
        Il2CppString *rk = *(Il2CppString **)((const char *)gd + 0x50); // battleRuneKey
        void *rbb = *(void **)((const char *)gd + 0x58);                // blackboard
        if (!AObjReadable(rk)) continue;
        char rkBuf[64] = { 0 };
        ACsToUtf8(rk, rkBuf, sizeof(rkBuf));
        if (!rkBuf[0]) continue;

        // 严格对齐原生 _AppendPackedGarrisonRuneData + _AddPackedRuneData：
        // 不强加 charIdFilter（避免误伤指向友方/召唤物/全局的特质），用 card_uid + playerSideMask 精确绑定本棋子！
        void *rd = ACreateRuneData(rk, rbb, nullptr, pMask, cardUid, pIdx, true);
        if (!rd) continue;
        void *ca[1] = { rd };
        Il2CppObject *rune = ir::Invoke(g_mRmCreate, rm, ca);
        if (AObjReadable(rune))
        {
            ++created;
            // 关键：调用 OnPreprocessFinished()，让 LGlobalBuffNewWithUnitVerify / LGlobalBuffNew
            // 立即从 blackboard["key"] 构建带 UnitVerify 委托的 m_globalBuffData！
            MethodInfo *mFin = AFindMethod(*(Il2CppClass **)rune, "OnPreprocessFinished", 0);
            if (mFin) ir::Invoke(mFin, rune, nullptr);
            if (g_pendAirdropRunesN < 8)
                g_pendAirdropRunes[g_pendAirdropRunesN++] = rune;
        }
        Log("[ac_lab] 卫戍空降特质符文: chess=%s gid=%s key=%s cardUid=%u pSide=%d mask=0x%02X rune=%p",
            req.chessId, req.garrisons[i], rkBuf, cardUid, playerSide, (unsigned)pMask, (void *)rune);
    }
    if (created == 0)
    {
        Log("[ac_lab] 卫戍空降棋子 chess=%s 的特质不含战斗符文（属整备期/叠层类特质）", req.chessId);
    }
}

void ArkAcLabOnCharDeployed(void *ch, const char *charId)
{
    if (!AObjReadable(ch) || !charId || !charId[0]) return;

    uint32_t uid = 0;
    AMemReadable((const char *)ch + 0x18, &uid, 4);

    // 卫戍协议内：无论是「卫戍棋子空降」还是「全图鉴干员」部署的友方单位，都登记到自动开技能清单，
    // 由 AutoChessBattleTrigger._TryTriggerAvailableSkills 钩子按原生卫戍 AI 自动开技！
    if (uid && IsCurrentlyInAutoChess())
    {
        void *bc = AReadSingleton(g_kBc);
        AcLock();
        if (g_lastAcAutoBc != bc)
        {
            g_acAutoCharN = 0;
            g_lastAcAutoBc = bc;
        }
        bool exists = false;
        for (int i = 0; i < g_acAutoCharN; ++i)
            if (g_acAutoChars[i].uid == uid) { exists = true; break; }
        if (!exists && g_acAutoCharN < AC_MAX_AUTO_SKILL_CHARS)
        {
            g_acAutoChars[g_acAutoCharN].uid = uid;
            g_acAutoChars[g_acAutoCharN].cd  = 0;
            ++g_acAutoCharN;
        }
        AcUnlock();
    }

    if (!InterlockedCompareExchange(&g_pendAirdrop.active, 0, 0)) return;

    int attachedGb = 0;
    void *lastGbObj = nullptr;
    // 角色已落地：激活 LGlobalBuffNewWithUnitVerify / LGlobalBuffNew 的运行时 GlobalBuff！
    // 原生 OnRuntimeEnabledChanged() 在 valid==true 且 m_globalBuffData!=null 时
    // 直接调用 BattleController.CreateAndAttachAllUnitGlobalBuff(m_globalBuffData)，
    // 从而把特质（如 逻各斯 / 蕾缪安 等 env_gbuff_new_with_verify）完整挂到刚落地的棋子身上！
    if (g_pendAirdropRunesN > 0)
    {
        void *bc = AReadSingleton(g_kBc);
        MethodInfo *mAttachGb = g_mBcAddGlobalBuff ? g_mBcAddGlobalBuff : g_mBcInitGlobalBuff;
        for (int i = 0; i < g_pendAirdropRunesN; ++i)
        {
            void *rune = g_pendAirdropRunes[i];
            if (!AObjReadable(rune)) continue;
            Il2CppClass *kr = *(Il2CppClass **)rune;
            // 1) LGlobalBuffNewWithUnitVerify / LGlobalBuffNew: m_globalBuffData (+0x20) + OnRuntimeEnabledChanged()
            FieldInfo *fgd = ArkReflectFindField(kr, "m_globalBuffData", nullptr);
            if (fgd && ir::Api().il2cpp_field_get_offset)
            {
                size_t offGbd = ir::Api().il2cpp_field_get_offset(fgd);
                void *gbd = nullptr;
                if (AMemReadable((const char *)rune + offGbd, &gbd, sizeof(gbd)) && AObjReadable(gbd))
                {
                    char gbKeyLog[96] = { 0 };
                    Il2CppString *pkStr = nullptr;
                    if (AMemReadable((const char *)gbd + 0x10, &pkStr, sizeof(pkStr)) && AObjReadable(pkStr))
                        ACsToUtf8(pkStr, gbKeyLog, sizeof(gbKeyLog));
                    // 直接调用 BattleController.CreateAndAttachAllUnitGlobalBuff(gbd) 拿真实返回值，
                    // 并写入 rune.m_globalBuff（与 LGlobalBuffNewWithUnitVerify.OnRuntimeEnabledChanged 行为一致）
                    if (AMonoAlive(bc) && mAttachGb)
                    {
                        void *ga[1] = { gbd };
                        Il2CppObject *gbObj = ir::Invoke(mAttachGb, bc, ga);
                        if (AObjReadable(gbObj)) lastGbObj = gbObj;
                        Log("[ac_lab] 卫戍特质 GlobalBuff 挂载: prefab=%s gbd=%p gbObj=%p", gbKeyLog, gbd, (void *)gbObj);
                        ++attachedGb;
                        continue;
                    }
                    else
                    {
                        MethodInfo *mEnChg = AFindMethod(kr, "OnRuntimeEnabledChanged", 0);
                        if (mEnChg)
                        {
                            ir::Invoke(mEnChg, rune, nullptr);
                            ++attachedGb;
                            continue;
                        }
                    }
                }
            }
            // 2) 兜底：支持带 PreprocessGlobalBuff() 的自定义符文
            MethodInfo *mPrepGb = AFindMethod(kr, "PreprocessGlobalBuff", 0);
            if (mPrepGb && AMonoAlive(bc) && mAttachGb)
            {
                Il2CppObject *gbList = ir::Invoke(mPrepGb, rune, nullptr);
                void *gbItems = nullptr; int gbSz = 0;
                if (GetListRaw(gbList, &gbItems, &gbSz))
                {
                    for (int k = 0; k < gbSz; ++k)
                    {
                        void *gbd = *(void **)((const char *)gbItems + 0x20 + (size_t)k * 8);
                        if (!AObjReadable(gbd)) continue;
                        void *ga[1] = { gbd };
                        Il2CppObject *gbObj = ir::Invoke(mAttachGb, bc, ga);
                        if (AObjReadable(gbObj)) lastGbObj = gbObj;
                        ++attachedGb;
                    }
                }
            }
        }
        g_pendAirdropRunesN = 0;
    }

    AcLock();
    if (g_pendAirdrop.active && strcmp(g_pendAirdrop.charId, charId) == 0)
    {
        if (uid)
        {
            int idx = (g_airdropRecN < AC_MAX_AIRDROP_UIDS) ? g_airdropRecN++ : (AC_MAX_AIRDROP_UIDS - 1);
            AcAirdropRecord &rec = g_airdropRecs[idx];
            memset(&rec, 0, sizeof(rec));
            rec.uid = uid;
            snprintf(rec.charId, sizeof(rec.charId), "%s", charId);
            snprintf(rec.chessId, sizeof(rec.chessId), "%s", g_pendAirdrop.chessId);
            rec.isGolden = g_pendAirdrop.isGolden;
            rec.bondN = g_pendAirdrop.bondN;
            for (int i = 0; i < rec.bondN && i < 6; ++i)
                snprintf(rec.bonds[i], 48, "%s", g_pendAirdrop.bonds[i]);
            Log("[ac_lab] 卫戍空降单位已落地并绑定盟约：uid=%u chess=%s(%s) bonds=%d globalBuffs=%d gbObj=%p autoSkill=1",
                uid, rec.chessId, rec.isGolden ? "精锐" : "普通", rec.bondN, attachedGb, lastGbObj);
        }
        g_pendAirdrop.active = 0;
    }
    AcUnlock();
}

// ================================================================ Web API 实现
int ArkWebAcCatalogJson(char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    if (!InterlockedCompareExchange(&g_catalogLoaded, 0, 0))
    {
        LONG prev = InterlockedCompareExchange(&g_catalogSeq, 0, 0);
        InterlockedExchange(&g_catalogReq, 1);
        DWORD t0 = GetTickCount();
        while (InterlockedCompareExchange(&g_catalogSeq, 0, 0) == prev && GetTickCount() - t0 < 4000)
            Sleep(12);
    }

    AcLock();
    int o = 0;
    o += snprintf(out + o, (size_t)(cap - o), "{\"ok\":%d,\"bonds\":[", g_bondN > 0 ? 1 : 0);
    for (int i = 0; i < g_bondN && o + 640 < cap; ++i)
    {
        char id[96], nm[128], ds[520];
        AJsonEsc(id, sizeof(id), g_bonds[i].bondId);
        AJsonEsc(nm, sizeof(nm), g_bonds[i].name);
        AJsonEsc(ds, sizeof(ds), g_bonds[i].desc);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"id\":\"%s\",\"n\":\"%s\",\"d\":\"%s\",\"ac\":%d,\"mt\":%d,\"tiers\":[",
            i ? "," : "", id, nm, ds, g_bonds[i].activeCount, g_bonds[i].maxTier);
        for (int t = 0; t < g_bonds[i].tierN; ++t)
            o += snprintf(out + o, (size_t)(cap - o), "%s%d", t ? "," : "", g_bonds[i].tiers[t]);
        o += snprintf(out + o, (size_t)(cap - o), "],\"ns\":%d,\"cc\":%d}",
            g_bonds[i].noStack, g_bonds[i].chessCount);
    }
    o += snprintf(out + o, (size_t)(cap - o), "],\"chess\":[");
    for (int i = 0; i < g_chessN && o + 640 < cap; ++i)
    {
        const AcChessEntry &c = g_chess[i];
        char id[96], gid[96], cid[96], nm[128], bd[200], td[380], gtd[380];
        AJsonEsc(id, sizeof(id), c.chessId);
        AJsonEsc(gid, sizeof(gid), c.goldenChessId);
        AJsonEsc(cid, sizeof(cid), c.charId);
        AJsonEsc(nm, sizeof(nm), c.name);
        AJsonEsc(bd, sizeof(bd), c.bondIds);
        AJsonEsc(td, sizeof(td), c.traitDesc);
        AJsonEsc(gtd, sizeof(gtd), c.gTraitDesc);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"id\":\"%s\",\"gid\":\"%s\",\"cid\":\"%s\",\"n\":\"%s\",\"lv\":%d,\"sk\":%d,"
            "\"np\":%d,\"nl\":%d,\"gp\":%d,\"gl\":%d,\"br\":%d,\"gbr\":%d,\"b\":\"%s\",\"td\":\"%s\",\"gtd\":\"%s\"}",
            i ? "," : "", id, gid, cid, nm, c.chessLevel, c.defaultSkillIdx,
            c.nPhase, c.nLevel, c.gPhase, c.gLevel, c.nHasBattleRune, c.gHasBattleRune, bd, td, gtd);
    }
    o += snprintf(out + o, (size_t)(cap - o), "],\"modes\":[");
    for (int i = 0; i < g_modeN && o + 512 < cap; ++i)
    {
        const AcModeEntry &m = g_modes[i];
        char mid[96], mnm[128], cd[48];
        AJsonEsc(mid, sizeof(mid), m.modeId);
        AJsonEsc(mnm, sizeof(mnm), m.name);
        AJsonEsc(cd, sizeof(cd), m.code);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"id\":\"%s\",\"n\":\"%s\",\"code\":\"%s\",\"diff\":%d,\"fac\":%.2f,\"rounds\":[",
            i ? "," : "", mid, mnm, cd, m.difficulty, m.factor);
        for (int r = 0; r < m.roundN && o + 240 < cap; ++r)
        {
            char lid[128], bid[96], bnm[96];
            AJsonEsc(lid, sizeof(lid), m.rounds[r].levelId);
            AJsonEsc(bid, sizeof(bid), m.rounds[r].bossId);
            AJsonEsc(bnm, sizeof(bnm), m.rounds[r].bossName);
            o += snprintf(out + o, (size_t)(cap - o),
                "%s{\"r\":%d,\"lid\":\"%s\",\"boss\":\"%s\",\"bn\":\"%s\",\"sp\":%d}",
                r ? "," : "", m.rounds[r].round, lid, bid, bnm, m.rounds[r].isSpPrepare);
        }
        o += snprintf(out + o, (size_t)(cap - o), "]}");
    }
    o += snprintf(out + o, (size_t)(cap - o), "],\"enemyTypes\":[");
    for (int i = 0; i < g_enemyTypeN && o + 260 < cap; ++i)
    {
        char et[64], en[96], ed[220];
        AJsonEsc(et, sizeof(et), g_enemyTypes[i].type);
        AJsonEsc(en, sizeof(en), g_enemyTypes[i].name);
        AJsonEsc(ed, sizeof(ed), g_enemyTypes[i].desc);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"t\":\"%s\",\"n\":\"%s\",\"d\":\"%s\",\"rnd\":%d}",
            i ? "," : "", et, en, ed, g_enemyTypes[i].involveRandom);
    }
    o += snprintf(out + o, (size_t)(cap - o), "]}");
    AcUnlock();
    return o;
}

int ArkWebAcNormalStateJson(char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    AcLock();
    char em[256];
    AJsonEsc(em, sizeof(em), g_acMsg);
    int o = 0;
    o += snprintf(out + o, (size_t)(cap - o),
        "{\"on\":%d,\"shareAll\":%d,\"injected\":%d,\"msg\":\"%s\",\"bonds\":[",
        (int)InterlockedCompareExchange(&g_normEnabled, 0, 0),
        (int)InterlockedCompareExchange(&g_normShareAll, 0, 0),
        g_lastInjectedRuneCnt, em);
    for (int i = 0; i < g_normBondN && o + 96 < cap; ++i)
    {
        char bid[96];
        AJsonEsc(bid, sizeof(bid), g_normBonds[i].bondId);
        o += snprintf(out + o, (size_t)(cap - o), "%s{\"id\":\"%s\",\"s\":%d,\"cc\":%d}",
            i ? "," : "", bid, g_normBonds[i].stackCount, g_normBonds[i].charCount);
    }
    o += snprintf(out + o, (size_t)(cap - o), "]}");
    AcUnlock();
    return o;
}

int ArkWebAcNormalCfg(int enabled, int shareAll, const char *bondsStr, char *out, int cap)
{
    if (enabled >= 0)  InterlockedExchange(&g_normEnabled, enabled ? 1 : 0);
    if (shareAll >= 0) InterlockedExchange(&g_normShareAll, shareAll ? 1 : 0);

    AcLock();
    if (bondsStr != nullptr)
    {
        g_normBondN = 0;
        const char *p = bondsStr;
        while (*p && g_normBondN < AC_MAX_ENABLED_BONDS)
        {
            const char *semi = strchr(p, ';');
            if (!semi) semi = strchr(p, ',');
            char tok[80] = { 0 };
            size_t tl = semi ? (size_t)(semi - p) : strlen(p);
            if (tl >= sizeof(tok)) tl = sizeof(tok) - 1;
            memcpy(tok, p, tl); tok[tl] = 0;
            char *col = strchr(tok, ':');
            if (col && col != tok)
            {
                *col = 0;
                char *col2 = strchr(col + 1, ':');
                int cc = 0;
                if (col2)
                {
                    *col2 = 0;
                    cc = atoi(col2 + 1);
                }
                int st = atoi(col + 1);
                if (st < 0) st = 0;
                if (st > 9999) st = 9999;
                if (cc <= 0) cc = FindBondDefaultMaxTierLocked(tok);
                if (cc > 30) cc = 30;
                snprintf(g_normBonds[g_normBondN].bondId, sizeof(g_normBonds[g_normBondN].bondId), "%s", tok);
                g_normBonds[g_normBondN].stackCount = st;
                g_normBonds[g_normBondN].charCount = cc;
                ++g_normBondN;
            }
            if (!semi) break;
            p = semi + 1;
        }
    }
    snprintf(g_acMsg, sizeof(g_acMsg),
        g_normEnabled
            ? "已启用普通关卡卫戍盟约（%d 项，%s）· 进本自动生效，层数可战中实时改"
            : "已关闭普通关卡卫戍盟约（已选 %d 项）",
        g_normBondN, g_normShareAll ? "全队共享" : "按干员所属盟约匹配");
    AcUnlock();
    return ArkWebAcNormalStateJson(out, cap);
}

int ArkWebAcRoundEnemiesJson(const char *modeId, int roundNum, const char *levelId,
                             const char *enemyType, int packIdx, int normIdx, int eliteIdx,
                             char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    if (!levelId || !levelId[0])
        return snprintf(out, (size_t)cap, "{\"ok\":0,\"msg\":\"缺少 levelId\"}");

    AcLock();
    snprintf(g_reqRoundModeId,    sizeof(g_reqRoundModeId),    "%s", modeId ? modeId : "");
    g_reqRoundNum = roundNum;
    snprintf(g_reqRoundLevelId,   sizeof(g_reqRoundLevelId),   "%s", levelId);
    snprintf(g_reqRoundEnemyType, sizeof(g_reqRoundEnemyType), "%s", enemyType ? enemyType : "");
    g_reqRoundPackIdx  = packIdx;
    g_reqRoundNormIdx  = normIdx;
    g_reqRoundEliteIdx = eliteIdx;
    AcUnlock();

    LONG prev = InterlockedCompareExchange(&g_roundEnSeq, 0, 0);
    InterlockedExchange(&g_reqRoundEn, 1);
    DWORD t0 = GetTickCount();
    while (InterlockedCompareExchange(&g_roundEnSeq, 0, 0) == prev && GetTickCount() - t0 < 6000)
        Sleep(12);

    if (InterlockedCompareExchange(&g_roundEnSeq, 0, 0) == prev)
        return snprintf(out, (size_t)cap, "{\"ok\":0,\"msg\":\"读取卫戍回合关卡超时，请稍后重试\"}");

    AcLock();
    int n = snprintf(out, (size_t)cap, "%s", g_roundRespBuf);
    AcUnlock();
    return n;
}

int ArkWebAcAirdrop(const char *chessId, int isGolden, int withTrait, int useMaxStat,
                    int row, int col, int dir, int team, char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    if (!chessId || !chessId[0])
        return snprintf(out, (size_t)cap, "{\"ok\":0,\"msg\":\"请选择要空降的卫戍棋子\"}");

    if (!InterlockedCompareExchange(&g_catalogLoaded, 0, 0))
    {
        LONG prev = InterlockedCompareExchange(&g_catalogSeq, 0, 0);
        InterlockedExchange(&g_catalogReq, 1);
        DWORD t0 = GetTickCount();
        while (InterlockedCompareExchange(&g_catalogSeq, 0, 0) == prev && GetTickCount() - t0 < 4000)
            Sleep(12);
    }

    AcChessEntry found;
    bool ok = false;
    AcLock();
    for (int i = 0; i < g_chessN; ++i)
    {
        if (strcmp(g_chess[i].chessId, chessId) == 0 ||
            (g_chess[i].goldenChessId[0] && strcmp(g_chess[i].goldenChessId, chessId) == 0))
        {
            found = g_chess[i];
            ok = true;
            break;
        }
    }
    if (ok)
    {
        memset(&g_pendAirdrop, 0, sizeof(g_pendAirdrop));
        snprintf(g_pendAirdrop.chessId, sizeof(g_pendAirdrop.chessId), "%s",
                 (isGolden && found.goldenChessId[0]) ? found.goldenChessId : found.chessId);
        snprintf(g_pendAirdrop.charId, sizeof(g_pendAirdrop.charId), "%s", found.charId);
        g_pendAirdrop.isGolden   = isGolden ? 1 : 0;
        g_pendAirdrop.withTrait  = withTrait ? 1 : 0;
        g_pendAirdrop.useMaxStat = useMaxStat ? 1 : 0;
        g_pendAirdrop.row = row;
        g_pendAirdrop.col = col;
        g_pendAirdrop.dir = (dir >= 0 && dir <= 3) ? dir : 1;
        g_pendAirdrop.team = team;
        g_pendAirdrop.skill = found.defaultSkillIdx;
        snprintf(g_pendAirdrop.equipId, sizeof(g_pendAirdrop.equipId), "%s", found.defaultEquipId);
        if (useMaxStat)
        {
            g_pendAirdrop.phase   = 2;
            g_pendAirdrop.level   = 90;
            g_pendAirdrop.pot     = 5;
            g_pendAirdrop.skillLv = 10;
            g_pendAirdrop.equipLv = found.defaultEquipId[0] ? 3 : 0;
        }
        else if (isGolden)
        {
            g_pendAirdrop.phase   = found.gPhase > 0 ? found.gPhase : 2;
            g_pendAirdrop.level   = found.gLevel > 0 ? found.gLevel : 90;
            g_pendAirdrop.pot     = 5;
            g_pendAirdrop.skillLv = found.gSkillLv > 0 ? found.gSkillLv : 10;
            g_pendAirdrop.equipLv = found.gEquipLv;
        }
        else
        {
            g_pendAirdrop.phase   = found.nPhase >= 0 ? found.nPhase : 2;
            g_pendAirdrop.level   = found.nLevel > 0 ? found.nLevel : 60;
            g_pendAirdrop.pot     = 0;
            g_pendAirdrop.skillLv = found.nSkillLv > 0 ? found.nSkillLv : 7;
            g_pendAirdrop.equipLv = found.nEquipLv;
        }

        // 解析 bondIds
        const char *p = found.bondIds;
        while (*p && g_pendAirdrop.bondN < 6)
        {
            const char *cm = strchr(p, ',');
            size_t l = cm ? (size_t)(cm - p) : strlen(p);
            if (l > 0 && l < 48)
            {
                memcpy(g_pendAirdrop.bonds[g_pendAirdrop.bondN], p, l);
                g_pendAirdrop.bonds[g_pendAirdrop.bondN][l] = 0;
                g_pendAirdrop.bondN++;
            }
            if (!cm) break;
            p = cm + 1;
        }
        // 选择普通/精锐 garrisonIds
        int gn = isGolden && found.gGarrisonN > 0 ? found.gGarrisonN : found.nGarrisonN;
        for (int k = 0; k < gn && k < 4; ++k)
            snprintf(g_pendAirdrop.garrisons[g_pendAirdrop.garrisonN++], 64, "%s",
                     (isGolden && found.gGarrisonN > 0) ? found.gGarrison[k] : found.nGarrison[k]);
        g_pendAirdrop.sinceMs = GetTickCount();
        InterlockedExchange(&g_pendAirdrop.active, 1);
    }
    AcUnlock();

    if (!ok)
        return snprintf(out, (size_t)cap, "{\"ok\":0,\"msg\":\"未在卫戍棋子表中找到：%s\"}", chessId);

    InterlockedExchange(&g_reqAirdropPrep, 1);
    char enm[128];
    AJsonEsc(enm, sizeof(enm), found.name);
    return snprintf(out, (size_t)cap,
        "{\"ok\":1,\"msg\":\"正在 (%d,%d) 空降%s棋子「%s」%s…\"}",
        row, col, isGolden ? "精锐" : "普通", enm, withTrait ? "（附带卫戍特质）" : "");
}
