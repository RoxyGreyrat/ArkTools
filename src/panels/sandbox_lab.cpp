// panels/sandbox_lab.cpp — 战术沙盒（局内实时小地图 / DPS / 打桩木桩 / 波次控制 / Buff与词条注入 / 子弹时间步进）
// ============================================================================
// 硬约束（手动映射 DLL）：
//   · 无 STL、无异常、无运行期函数内 static、零 .tls
//   · 绝不重复 Hook battle_tools / deploy_lab 已有的方法
//     （如 BattleController.set_timeScale / Entity.set_hp / Attributes.GetValue 等）
//   · 所有 IL2CPP 调用在游戏线程（Detour / ArkSandboxPump）内完成；
//     Web 仅读取由 CRITICAL_SECTION 保护的快照，平时不轮询（最近 5s 有请求才 250ms 采样）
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
#include "core/gcobj.h"
#include "hook/il2cpp_hook.h"
#include "mod_config.h"
#include "panels/battle_tools.h"
#include "panels/deploy_lab.h"
#include "panels/graft_lab.h"
#include "panels/sandbox_lab.h"

/*@NSALIAS@*/namespace ir = il2cpp::runtime;

namespace
{

// ---------------------------------------------------------------- 基础辅助
static const double SB_FP_ONE = 4294967296.0;

static bool SPlausible(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 7) == 0);
}

static bool SMemReadable(const void *p, void *out, size_t n)
{
    if (!p) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), p, out, n, &got) && got == n;
}

static bool SObjReadable(void *obj)
{
    if (!SPlausible(obj)) return false;
    void *klass = nullptr;
    if (!SMemReadable(obj, &klass, sizeof(klass)) || !SPlausible(klass)) return false;
    void *vt = nullptr;
    return SMemReadable(klass, &vt, sizeof(vt)) && vt != nullptr;
}

static bool SMonoAlive(void *obj)
{
    if (!SObjReadable(obj)) return false;
    void *nat = nullptr;
    return SMemReadable((const char *)obj + 0x10, &nat, sizeof(nat)) && SPlausible(nat);
}

static int SJsonEsc(char *dst, int cap, const char *src)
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

static void SCsToUtf8(Il2CppString *s, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!SObjReadable(s)) return;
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

static Il2CppString *SNewStr(const char *utf8)
{
    if (!utf8 || !ir::Api().il2cpp_string_new) return nullptr;
    return ir::Api().il2cpp_string_new(utf8);
}

static Il2CppClass *SFindClass(const char *fullName, const char *ns, const char *name)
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

static void *SReadSingleton(Il2CppClass *klass)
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
            if (SObjReadable(inst)) return inst;
        }
    }
    return nullptr;
}

static MethodInfo *SFindMethod(Il2CppClass *k, const char *name, int argc)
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

static size_t SFieldOff(Il2CppClass *k, const char *name, size_t fallback)
{
    if (!k) return fallback;
    Il2CppClass *own = nullptr;
    FieldInfo *f = ArkReflectFindField(k, name, &own);
    if (!f || !ir::Api().il2cpp_field_get_offset) return fallback;
    return ir::Api().il2cpp_field_get_offset(f);
}

static int SArrayLen(void *arr)
{
    if (!SObjReadable(arr)) return 0;
    return *(const int32_t *)((const char *)arr + 0x18);
}

static bool SInherits(void *obj, Il2CppClass *base)
{
    if (!SObjReadable(obj) || !base) return false;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_parent) return false;
    Il2CppClass *k = *(Il2CppClass **)obj;
    for (int d = 0; k && d < 8; ++d)
    {
        if (k == base) return true;
        k = api.il2cpp_class_get_parent(k);
    }
    return false;
}

// ---------------------------------------------------------------- 数据结构
#define SB_MAX_TILES   (24 * 24)
#define SB_MAX_UNITS   96
#define SB_MAX_DPS     64
#define SB_MAX_UIDS    128
#define SB_MAX_DUMMIES 32

struct SbTileSnap
{
    unsigned char h;      // 0=low, 1=high
    unsigned char bld;    // BuildableType: 0 none, 1 melee, 2 ranged, 3 all
    unsigned char pass;   // PassableMask: 0 none, 1 walk, 2 fly, 3 all
    unsigned char kind;   // 0 norm, 1 start(red), 2 end(blue), 3 hole
};

struct SbUnitSnap
{
    uint32_t uid;
    unsigned char isChar;
    unsigned char isEnemy;
    unsigned char isToken;
    unsigned char isDummy;
    unsigned char dir;
    unsigned char faction; // 0=普通蓝方(未参战), 1..4=斗蛐蛐红方阵营1..4
    int      row, col;
    float    x, y;
    double   hp, maxHp, es;
    float    sp, maxSp;
    int      atkVal, defVal, resVal;
    uint32_t flags;   // bit0=invis, bit1=camo, bit2=shelter, bit3=invinc, bit4=undead, bit5=trueDmg, bit6=stripDr, bit7=stun/freeze/bind
    char     key[48];
    char     name[64];
};

struct SbDpsEntry
{
    char     id[48];
    char     name[64];
    unsigned char isEnemy;
    unsigned char team;   // 0=蓝方, 1=红方
    double   totalDmg;
    double   physDmg;
    double   magDmg;
    double   trueDmg;
    double   elemDmg;
    double   healTotal;
    double   takenTotal;
    int      hits;
};

struct SbDummyInfo
{
    uint32_t uid;
    double   hp;
    int      lockHp;
    int      dir;
    int      active;
};

#define SB_STAGE_EN_MAX 48
struct SbStageEnemy
{
    char key[64];
    char name[64];
    int  motion;
};

struct SbDummyReq
{
    volatile LONG pending;
    char action[16];     // "spawn" or "clear"
    int  row, col;
    int  hp, def, res, weight, lockHp, dir;
    char enemyKey[64];
};

struct SbDuelCfgReq
{
    volatile LONG pending;
    int   on;
    int   phase;
    float hpMul;
    int   initSpPct;
    int   autoSkill;
};

struct SbDuelTeamReq
{
    volatile LONG pending;
    uint32_t uid;
    int      team;       // 0=退出(恢复蓝方), 1..4=红方阵营1..4
};

struct SbDuelStatsReq
{
    volatile LONG pending;
    uint32_t uid;
    double   hp, atk, def, res;
    int      reset;
};

struct SbDuelActReq
{
    volatile LONG pending;
    char action[24];     // "start", "prep", "heal_reset", "clear_red"
};

struct SbDeployCharReq
{
    volatile LONG pending;
    char charId[48];
    char skinId[96];
    char equipId[64];
    int  equipLv;
    int  phase;
    int  level;
    int  pot;
    int  skill;
    int  skillLvl;
    int  row, col, dir, team;
};

struct SbCastSkillReq
{
    volatile LONG pending;
    uint32_t uid;
    uint32_t uids[64];
    int      uidCount;
    char action[24];     // "cast" | "cast_all" | "auto_on" | "auto_off" | "auto_toggle" | "auto_all_on" | "auto_clear"
};

static SbCastSkillReq g_castSkillReq = { 0 };
static uint32_t       g_sbAutoSkillUids[64] = { 0 };
static int            g_sbAutoSkillN = 0;

static CRITICAL_SECTION g_sbCs;
static volatile LONG    g_sbCsInit = 0;

// 类 & 方法句柄
static Il2CppClass *g_kBc           = nullptr;
static Il2CppClass *g_kUm           = nullptr;
static Il2CppClass *g_kUnit         = nullptr;
static Il2CppClass *g_kChar         = nullptr;
static Il2CppClass *g_kEnemy        = nullptr;
static Il2CppClass *g_kEntity       = nullptr;
static Il2CppClass *g_kSched        = nullptr;
static Il2CppClass *g_kMap          = nullptr;
static Il2CppClass *g_kAttr         = nullptr;
static Il2CppClass *g_kBuffData     = nullptr;
static Il2CppClass *g_kAttrModData  = nullptr;
static Il2CppClass *g_kAttrMod      = nullptr;
static Il2CppClass *g_kListFlag     = nullptr;
static Il2CppClass *g_kListCombo    = nullptr;
static Il2CppClass *g_kEnemyDb      = nullptr;
static Il2CppClass *g_kEnemyHbDb    = nullptr;
static Il2CppClass *g_kRouteData    = nullptr;
static Il2CppClass *g_kCpData       = nullptr;
static Il2CppClass *g_kCharDb       = nullptr;
static Il2CppClass *g_kCharData     = nullptr;
static Il2CppClass *g_kAdvCharInst  = nullptr;
static Il2CppClass *g_kMasterInfo   = nullptr;
static Il2CppClass *g_kUniqueEquipPair = nullptr;
static Il2CppClass *g_kBattleDataConv = nullptr;
static Il2CppClass *g_kPoolMgr      = nullptr;
static Il2CppClass *g_kRangeSelector = nullptr;
static Il2CppClass *g_kTargetSelector = nullptr;
static Il2CppClass *g_kDeck         = nullptr;
static Il2CppClass *g_kDeckCharCard = nullptr;
static Il2CppClass *g_kDeckTokCard  = nullptr;
static size_t       g_offPoolAutoAdd = 0x1A;

// 字段偏移
static size_t g_offBcPlayerSide = 0x18;
static size_t g_offBcMap        = 0x28;
static size_t g_offBcSched      = 0x30;
static size_t g_offBcLevelData  = 0x160;
static size_t g_offBcUnitMgr    = 0x2C0;
static size_t g_offDeckCardMap  = 0x40;
static size_t g_offDeckTokMap   = 0x48;
static size_t g_offDeckModifiers = 0x68;
static size_t g_offUmChars      = 0x18;
static size_t g_offUmEnemies    = 0x20;
static size_t g_offUmTypEnemies = 0x30;
static size_t g_offUmTypChars   = 0x38;
static size_t g_offMapTiles2d   = 0x30;
static size_t g_offMapRoutes    = 0x70;
static size_t g_offSchedEnemyMap = 0xA8;

static size_t g_offEntHp        = 0x40;
static size_t g_offEntEs        = 0x48;
static size_t g_offEntAttr      = 0xB0;
static size_t g_offEntDir       = 0xEC;
static size_t g_offEntId        = 0x148;
static size_t g_offEntBuffCon   = 0x168;
static size_t g_offEntMaxSp     = 0x178;
static size_t g_offCharData          = 0x558;
static size_t g_offEnemyData         = 0x568;
static size_t g_offEnemyAlwaysHideHp = 0x321;
static size_t g_offEnemyDisableHud   = 0x558;
static size_t g_offEnemyOptions      = 0x570; // inline ValueType Enemy.Options; unharmful is at +0x0
static size_t g_offCdMaxPot          = 0xC4;
static size_t g_offCdPhases          = 0xE0;
static size_t g_offCdSkills          = 0xE8;

// 方法
static MethodInfo *g_mGetMapPos         = nullptr;
static MethodInfo *g_mMapGetTile        = nullptr;
static MethodInfo *g_mMapTryWorldPos    = nullptr;
static MethodInfo *g_mGetGridPos        = nullptr;
static MethodInfo *g_mSetGridPos        = nullptr;
static MethodInfo *g_mEnemyForcePos     = nullptr;
static MethodInfo *g_mGetMaxHp          = nullptr;
static MethodInfo *g_mGetSp             = nullptr;
static MethodInfo *g_mEntitySetSp       = nullptr;
static MethodInfo *g_mEntityEnsureMinSp = nullptr;
static MethodInfo *g_mSuicide           = nullptr;
static MethodInfo *g_mAddBuff           = nullptr;
static MethodInfo *g_mRemoveBuff        = nullptr;
static MethodInfo *g_mAttrGetVal        = nullptr;
static MethodInfo *g_mAttrOverwriteRaw  = nullptr;
static MethodInfo *g_mAttrGetFlag       = nullptr;
static MethodInfo *g_mAttrGetCombo      = nullptr;
static MethodInfo *g_mSetHpDirectly       = nullptr;
static MethodInfo *g_mIsPlayerChar        = nullptr;
static MethodInfo *g_mIsToken             = nullptr;
static MethodInfo *g_mEnemyUiHideFlag     = nullptr;
static MethodInfo *g_mEnemyDisableUnitHud = nullptr;
static MethodInfo *g_mEnemySetDir         = nullptr;
static MethodInfo *g_mEntitySetDir        = nullptr;
static MethodInfo *g_mUnitSwitchSide          = nullptr;
static MethodInfo *g_mEntitySwitchSide        = nullptr;
static MethodInfo *g_mEntityUpdateSideAndLayer = nullptr;
static MethodInfo *g_mUmReg                   = nullptr;
static MethodInfo *g_mUmUnreg                 = nullptr;
static MethodInfo *g_mCharHasSkill        = nullptr;
static MethodInfo *g_mCharIsInSkill       = nullptr;
static MethodInfo *g_mCharGetSkill        = nullptr;
static MethodInfo *g_mCharOpTrigSkill     = nullptr;
static MethodInfo *g_mCharRemoteTrig      = nullptr;
static MethodInfo *g_mCharFetchHost       = nullptr;
static MethodInfo *g_mSkillIsOpTrig       = nullptr;
static MethodInfo *g_mSkillIsAffect       = nullptr;
static MethodInfo *g_mBcCreateRuntimeInst = nullptr;
static MethodInfo *g_mBcGetDeck           = nullptr;
static MethodInfo *g_mCharDbTryGet        = nullptr;
static MethodInfo *g_mCharDbTryGetAlt     = nullptr;
static MethodInfo *g_mAdvCharInstCtor     = nullptr;
static MethodInfo *g_mMasterInfoCtor      = nullptr;
static MethodInfo *g_mConvRuntimeChar     = nullptr;
static MethodInfo *g_mConvCharData        = nullptr;
static MethodInfo *g_mConvTokenData       = nullptr;
static MethodInfo *g_mCharCardCtor        = nullptr;
static MethodInfo *g_mTokCardCtor         = nullptr;
static MethodInfo *g_mCharCardInit        = nullptr;
static MethodInfo *g_mTokCardInit         = nullptr;
static MethodInfo *g_mTokOnHostSpawned    = nullptr;
static MethodInfo *g_mDeckSpawnCard       = nullptr;
static MethodInfo *g_mDeckPostMods        = nullptr;
static MethodInfo *g_mCharResPath         = nullptr;
static MethodInfo *g_mTokResPath          = nullptr;
static MethodInfo *g_mEquipResPath        = nullptr;
static MethodInfo *g_mBdcConvInternal     = nullptr;
static MethodInfo *g_mSkillResPath        = nullptr;
static MethodInfo *g_mSkinResPath         = nullptr;
static MethodInfo *g_mPoolMgrInst         = nullptr;
static MethodInfo *g_mMapGetWidth        = nullptr;
static MethodInfo *g_mMapGetHeight       = nullptr;
static MethodInfo *g_mTileGetH           = nullptr;
static MethodInfo *g_mTileGetBld         = nullptr;
static MethodInfo *g_mTileGetPass        = nullptr;
static MethodInfo *g_mTileIsStart        = nullptr;
static MethodInfo *g_mTileIsEnd          = nullptr;
static MethodInfo *g_mTileGetKey         = nullptr;
static MethodInfo *g_mTileGetChar        = nullptr;
static MethodInfo *g_mTileIsLowland      = nullptr;
static MethodInfo *g_mTokReadyNoCost     = nullptr;
static MethodInfo *g_mTokIsMaxDeployed   = nullptr;
static MethodInfo *g_mTokNotShowInDeck   = nullptr;
static MethodInfo *g_mCardIsHidden       = nullptr;
static MethodInfo *g_mTokIsHiddenByState = nullptr;
static MethodInfo *g_mCardIsShowInList   = nullptr;
static MethodInfo *g_mCardIsShow         = nullptr;
static MethodInfo *g_mCardIsInHand       = nullptr;
static MethodInfo *g_mCardIsAvailable    = nullptr;
static MethodInfo *g_mCardCheckBuildable = nullptr;
static MethodInfo *g_mGenWaitRoute      = nullptr;
static MethodInfo *g_mGenTraceRoute     = nullptr;
static MethodInfo *g_mGenRoute          = nullptr;
static MethodInfo *g_mSpawnWithRoute    = nullptr;
static MethodInfo *g_mAddBlockGame      = nullptr;
static MethodInfo *g_mRmBlockGame       = nullptr;
static MethodInfo *g_mEnemyResPath      = nullptr;
static MethodInfo *g_mResLoadAsync      = nullptr;
static MethodInfo *g_mResLoad           = nullptr;
static MethodInfo *g_mResCheckExists    = nullptr;
static MethodInfo *g_mEnemyDbTryGet     = nullptr;

static MethodInfo *g_mBuffDataCtor      = nullptr;
static MethodInfo *g_mAttrModDataCtor   = nullptr;
static MethodInfo *g_mAttrModCtor       = nullptr;
static MethodInfo *g_mListFlagCtor      = nullptr;
static MethodInfo *g_mListFlagAdd       = nullptr;
static MethodInfo *g_mListComboCtor     = nullptr;
static MethodInfo *g_mListComboAdd      = nullptr;
static MethodInfo *g_mRouteDataCtor     = nullptr;
static MethodInfo *g_mCpDataCtor        = nullptr;

// Hooks
static void *g_origOnTick             = nullptr;
static void *g_origApplyMod           = nullptr;
static void *g_origDealWaveNext       = nullptr;
static void *g_origDoSpawnNext        = nullptr;
static void *g_origRangeFindTargets   = nullptr;
static void *g_origTsFindPos          = nullptr;
static void *g_origTsFindLoc          = nullptr;
static void *g_origTsValidate         = nullptr;
static void *g_origTsValidateStatic   = nullptr;
static void *g_origTargetOptionsInit  = nullptr;
static void *g_origTargetVerify       = nullptr;
static void *g_origTargetVerifyPs     = nullptr;
static void *g_origTargetVerifyNoSide = nullptr;
static void *g_origTargetVerifyAdv    = nullptr;
static void *g_origIfDmgTargetSide    = nullptr;
static void *g_origIfTargetExec       = nullptr;
static void *g_origIfTargetSideExec   = nullptr;
static void *g_origApplyElemPreproc   = nullptr;
static void *g_origSelTrigValidate    = nullptr;
static void *g_origRangedSelTrigVal   = nullptr;
static void *g_origSelTrigHidden      = nullptr;
static void *g_origProjValSetData     = nullptr;
static void *g_origProjValVerify      = nullptr;
static void *g_origUnitOnBorn         = nullptr;
static void *g_origMoveLikeRespawn    = nullptr;
static void *g_origUmGetById          = nullptr;
static void *g_origUmGetFirstByUid    = nullptr;
static void *g_origUmGetFirstByInst   = nullptr;
static void *g_origUmGetByCardUid     = nullptr;
static void *g_origUmTryGetById       = nullptr;
static void *g_origUmTryGetByUid      = nullptr;
static void *g_origInvDmgExec         = nullptr;
static void *g_origGbIsTargetSide     = nullptr;
static void *g_origGbOnTick           = nullptr;
static void *g_origAuraOnTick         = nullptr;
static void *g_origGlobalAuraOnTick   = nullptr;
static void *g_origCharNonPhysAura    = nullptr;
static void *g_origCertainSideFind    = nullptr;
static void *g_origCreateBuffInRange  = nullptr;
static void *g_origCreateBuffCertSide = nullptr;
static void *g_origCheckHasEnemyRng   = nullptr;
static void *g_origTileLstOnCasted    = nullptr;
static void *g_origTileLstOnRefresh   = nullptr;
static void *g_origTileLstOnEnter     = nullptr;
static void *g_origTileLstOnLeave     = nullptr;
static void *g_origAdvProjReset       = nullptr;
static void *g_origAdvProjValidate    = nullptr;
static void *g_origSpawnMultiSide     = nullptr;
static void *g_origSpawnTileSide      = nullptr;
static void *g_origWangSortCmp        = nullptr;
static void *g_origCharHpSetColor     = nullptr;
static void *g_origCharHpUpdate       = nullptr;
static void *g_fnSnapGetEntity        = nullptr;
static void *g_fnModGetSource         = nullptr;
static void *g_fnSliderSetFillColor   = nullptr;
static void *g_fnProjGetSource        = nullptr;
static void *g_fnAbilityGetOwner      = nullptr;
static void *g_fnGetLayerMask         = nullptr;
static void *g_fnBehGetEnabled        = nullptr;
static void *g_fnBehSetEnabled        = nullptr;
static void *g_fnCharGetBlockMode     = nullptr;
static void *g_fnEntGetMotionMode     = nullptr;
static void *g_fnEntContainsBuff      = nullptr;
static void *g_fnBuffGetSource        = nullptr;
static void *g_fnBuffGetAbility       = nullptr;
static void *g_fnBuffAddDerived       = nullptr;
static void *g_fnUnitGetCurMode       = nullptr;
static void *g_fnUnitGetRangeMode     = nullptr;
static void *g_fnRangeCheckIn         = nullptr;
static void *g_fnLiteCheckOverlapBox  = nullptr;
static void *g_fnBbAssignFloat        = nullptr;
static void *g_fnBbGetFpDefault       = nullptr;
static void *g_fnBbGetStrDefault      = nullptr;
static void *g_fnMathCompareFp        = nullptr;
static void *g_fnTileLstGetOwner      = nullptr;
static void *g_fnTileLstBuffOnEnter   = nullptr;
static void *g_fnTileLstBuffToEnemy   = nullptr;
static void *g_fnTileLstClearEnter    = nullptr;
static MethodInfo *g_mMoveIsAdj       = nullptr;

// 运行状态
static void          *g_lastBc = nullptr;
static volatile LONG  g_stepFreeze = 0;
static volatile LONG  g_stepBudget = 0;
static volatile LONG  g_tickCounter = 0;
static volatile LONG  g_wavePaused = 0;
static volatile LONG  g_waveBlockSyncReq = 0;

// 木桩状态
static SbDummyInfo   g_dummies[SB_MAX_DUMMIES];

// 斗蛐蛐模式状态
static volatile LONG g_duelOn = 0;
static volatile LONG g_duelPhase = 0;       // 0=备战停火, 1=战斗中
static float         g_duelHpMul = 5.0f;
static int           g_duelInitSpPct = 0;   // -1=保留, 0/50/100
static volatile LONG g_duelAutoSkill = 0x1E; // 按位掩码：bit0=蓝方, bit1..4=阵营1..4 (0x1E=1..4全开, 0=全关)
static inline bool DuelAutoSkOn(int fac)
{
    const LONG m = InterlockedCompareExchange(&g_duelAutoSkill, 0, 0);
    if (fac < 0 || fac > 4) return false;
    return (m & (1L << fac)) != 0;
}
struct SbDuelEntry
{
    uint32_t uid;
    int      faction; // 1..4 (0=未参战)
};
struct SbDuelUnitStats
{
    uint32_t uid;
    double   origHp, origAtk, origDef, origRes;
    int      hasOrig;
    int      hasHp, hasAtk, hasDef, hasRes;
    double   hp, atk, def, res;
};

static SbDuelEntry     g_duelEntries[SB_MAX_UIDS];
static int             g_duelEntryN = 0;
static SbDuelUnitStats g_duelStats[SB_MAX_UIDS];
static int             g_duelStatsN = 0;
struct SbDuelCardEntry
{
    uint32_t        cardUid;
    int             faction;
    SbDuelUnitStats stats;
};
static SbDuelCardEntry g_duelCardEntries[SB_MAX_UIDS];
static int             g_duelCardEntryN = 0;
static uint32_t        g_duelAutoCdUids[SB_MAX_UIDS];
static int             g_duelAutoCdTick[SB_MAX_UIDS];
static int             g_duelAutoCdN = 0;
static uint32_t        g_duelTokCdUids[SB_MAX_UIDS];
static int             g_duelTokCdTick[SB_MAX_UIDS];
static int             g_duelTokCdN = 0;
static int             g_duelBlueAlive = 0;
static int             g_duelRedAlive = 0;
static int             g_duelFacAlive[5] = { 0, 0, 0, 0, 0 };
static int             g_respawnInheritFac = 0;
static uint32_t        g_respawnSrcUid = 0;
static SbDuelUnitStats g_respawnInheritStats = {};
static int             g_deployInheritFac = 0;
struct SbHpBarColorSlot
{
    void *slider;
    int   lastFac;
};
static SbHpBarColorSlot g_hpBarSlots[64];
static int              g_hpBarSlotN = 0;
static volatile LONG    g_hpBarForceRefresh = 0;
struct SbAuraEpochSlot
{
    void *aura;
    LONG  lastEpoch;
};
static SbAuraEpochSlot  g_auraEpochSlots[96];
static int              g_auraEpochSlotN = 0;
static volatile LONG    g_duelAuraEpoch = 1;

// 伤害记录状态
static SbDpsEntry    g_dps[SB_MAX_DPS];
static int           g_dpsN = 0;

// 小地图快照
static void         *g_tileMapBc = nullptr;
static int           g_mapW = 0, g_mapH = 0;
static SbTileSnap    g_tiles[SB_MAX_TILES];
static SbUnitSnap    g_units[SB_MAX_UNITS];
static int           g_unitN = 0;
static SbStageEnemy  g_stageEnemies[SB_STAGE_EN_MAX];
static int           g_stageEnemyN = 0;
static volatile LONG g_inSbPump = 0;
static volatile LONG g_sbMsgSeq = 0;
static volatile LONG g_sbSafeTick = 0;
static unsigned long g_lastWebPollMs = 0;
static char          g_lastMsg[160] = "就绪（进入作战后自动采样小地图与伤害记录）";

// 待执行队列
static SbDummyReq      g_dummyReq;
static SbDuelCfgReq    g_duelCfgReq;
static SbDuelTeamReq   g_duelTeamReq;
static SbDuelStatsReq  g_duelStatsReq;
static SbDuelActReq    g_duelActReq;
static SbDeployCharReq g_deployCharReq;

// 异步敌人资源加载（用于用户指定当前关卡未预加载的木桩）
static void         *g_pendDummyRes = nullptr;
static unsigned int  g_pendDummyPin = 0;
static unsigned long g_pendDummySince = 0;
static volatile LONG g_pendDummyActive = 0;
static SbDummyReq    g_pendDummyArg;

// 异步动态干员资源加载（用于全角色任意练度部署）
static volatile LONG g_pendCharActive = 0;
static unsigned long g_pendCharSince = 0;
static SbDeployCharReq g_pendCharArg;
static void         *g_pendCharInst = nullptr;
static unsigned int  g_pendCharInstPin = 0;
static void         *g_pendCharBcd = nullptr;
static unsigned int  g_pendCharBcdPin = 0;
static void         *g_pendCharTokBcd = nullptr;
static unsigned int  g_pendCharTokBcdPin = 0;
static void         *g_pendCharExtraTokBcds[6] = { nullptr };
static unsigned int  g_pendCharExtraTokPins[6] = { 0 };
static int           g_pendCharExtraTokN = 0;
static void         *g_pendCharLoads[24] = { nullptr };
static unsigned int  g_pendCharPins[24]  = { 0 };
static int           g_pendCharLoadN = 0;
static int           g_rtCharSeq = 900000;

static void EnsureSbCs()
{
    if (InterlockedCompareExchange(&g_sbCsInit, 1, 0) == 0)
        InitializeCriticalSection(&g_sbCs);
}

static void SbLock()   { EnsureSbCs(); EnterCriticalSection(&g_sbCs); }
static void SbUnlock() { LeaveCriticalSection(&g_sbCs); }

static void SetSbMsg(const char *msg)
{
    SbLock();
    snprintf(g_lastMsg, sizeof(g_lastMsg), "%s", msg ? msg : "");
    SbUnlock();
    InterlockedIncrement(&g_sbMsgSeq);
}

static LONG SbMsgSeqNow()
{
    return InterlockedCompareExchange(&g_sbMsgSeq, 0, 0);
}

static bool SbWaitMsgSeq(LONG prevSeq, DWORD timeoutMs)
{
    const DWORD t0 = GetTickCount();
    while (InterlockedCompareExchange(&g_sbMsgSeq, 0, 0) == prevSeq)
    {
        if (GetTickCount() - t0 >= timeoutMs) return false;
        Sleep(8);
    }
    return true;
}

static bool UidListHas(const uint32_t *arr, int n, uint32_t uid)
{
    for (int i = 0; i < n; ++i) if (arr[i] == uid) return true;
    return false;
}

static void UidListAdd(uint32_t *arr, int &n, int cap, uint32_t uid)
{
    if (!uid || UidListHas(arr, n, uid)) return;
    if (n < cap) arr[n++] = uid;
}

static uint32_t EntityUid(void *ent)
{
    if (!SObjReadable(ent)) return 0;
    return *(const uint32_t *)((const char *)ent + 0x18); // BObject.instanceUid
}

static int EntitySide(void *ent)
{
    if (!SObjReadable(ent)) return 0;
    return *(const int *)((const char *)ent + 0x1C); // BObject.side: ALLY=1, ENEMY=2
}

static bool IsEntityAlive(void *ent)
{
    if (!SMonoAlive(ent)) return false;
    unsigned char dis = *(const unsigned char *)((const char *)ent + 0x26);
    if (dis) return false;
    int64_t hp = *(const int64_t *)((const char *)ent + g_offEntHp);
    return hp > 0;
}

static bool IsPlayerSideUnit(void *ent)
{
    if (!SObjReadable(ent)) return false;
    if (SInherits(ent, g_kChar))
    {
        if (g_mIsPlayerChar)
        {
            Il2CppObject *r = ir::Invoke(g_mIsPlayerChar, ent, nullptr);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
                if (p) return *p != 0;
            }
        }
        return EntitySide(ent) == 1;
    }
    return false;
}

static void ReadEntityName(void *ent, char *idOut, int idCap, char *nmOut, int nmCap, bool isEnemy)
{
    if (idCap > 0) idOut[0] = 0;
    if (nmCap > 0) nmOut[0] = 0;
    if (!SObjReadable(ent)) return;

    Il2CppString *sId = *(Il2CppString **)((const char *)ent + g_offEntId);
    if (SObjReadable(sId)) SCsToUtf8(sId, idOut, idCap);

    if (isEnemy)
    {
        void *ed = *(void **)((const char *)ent + g_offEnemyData);
        if (SObjReadable(ed))
        {
            if (!idOut[0]) SCsToUtf8(*(Il2CppString **)((const char *)ed + 0x20), idOut, idCap);
            SCsToUtf8(*(Il2CppString **)((const char *)ed + 0x10), nmOut, nmCap);
        }
    }
    else if (SInherits(ent, g_kChar))
    {
        void *cd = *(void **)((const char *)ent + g_offCharData);
        if (SObjReadable(cd))
        {
            if (!idOut[0]) SCsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), idOut, idCap);
            SCsToUtf8(*(Il2CppString **)((const char *)cd + 0x28), nmOut, nmCap);
        }
    }
    if (!nmOut[0] && idOut[0]) snprintf(nmOut, (size_t)nmCap, "%s", idOut);
}

static bool IsDummyUid(uint32_t uid)
{
    if (!uid) return false;
    for (int i = 0; i < SB_MAX_DUMMIES; ++i)
        if (g_dummies[i].active && g_dummies[i].uid == uid) return true;
    return false;
}

// ---------------------------------------------------------------- 重置每局状态
static void ClearPendingCharDeployPins()
{
    if (g_pendCharInstPin) { ArkGcUnpin(g_pendCharInstPin); g_pendCharInstPin = 0; }
    g_pendCharInst = nullptr;
    if (g_pendCharBcdPin) { ArkGcUnpin(g_pendCharBcdPin); g_pendCharBcdPin = 0; }
    g_pendCharBcd = nullptr;
    if (g_pendCharTokBcdPin) { ArkGcUnpin(g_pendCharTokBcdPin); g_pendCharTokBcdPin = 0; }
    g_pendCharTokBcd = nullptr;
    for (int i = 0; i < 6; ++i)
    {
        if (g_pendCharExtraTokPins[i]) { ArkGcUnpin(g_pendCharExtraTokPins[i]); g_pendCharExtraTokPins[i] = 0; }
        g_pendCharExtraTokBcds[i] = nullptr;
    }
    g_pendCharExtraTokN = 0;
    for (int i = 0; i < 24; ++i)
    {
        if (g_pendCharPins[i]) { ArkGcUnpin(g_pendCharPins[i]); g_pendCharPins[i] = 0; }
        g_pendCharLoads[i] = nullptr;
    }
    g_pendCharLoadN = 0;
}

static int GetDuelFactionByUid(uint32_t uid);
static int GetUnitDuelFaction(void *u);

static void OnNewBattle(void *bc)
{
    g_lastBc = bc;
    InterlockedExchange(&g_stepFreeze, 0);
    InterlockedExchange(&g_stepBudget, 0);
    InterlockedExchange(&g_tickCounter, 0);
    InterlockedExchange(&g_pendDummyActive, 0);
    if (g_pendDummyPin) { ArkGcUnpin(g_pendDummyPin); g_pendDummyPin = 0; }
    g_pendDummyRes = nullptr;
    InterlockedExchange(&g_pendCharActive, 0);
    ClearPendingCharDeployPins();

    SbLock();
    g_dpsN = 0;
    memset(g_dps, 0, sizeof(g_dps));
    memset(g_dummies, 0, sizeof(g_dummies));
    g_duelEntryN = 0;
    memset(g_duelEntries, 0, sizeof(g_duelEntries));
    g_duelStatsN = 0;
    memset(g_duelStats, 0, sizeof(g_duelStats));
    g_duelCardEntryN = 0;
    memset(g_duelCardEntries, 0, sizeof(g_duelCardEntries));
    g_duelAutoCdN = 0;
    g_duelTokCdN = 0;
    g_sbAutoSkillN = 0;
    memset(g_sbAutoSkillUids, 0, sizeof(g_sbAutoSkillUids));
    g_duelBlueAlive = 0;
    g_duelRedAlive = 0;
    memset(g_duelFacAlive, 0, sizeof(g_duelFacAlive));
    g_respawnInheritFac = 0;
    g_respawnSrcUid = 0;
    memset(&g_respawnInheritStats, 0, sizeof(g_respawnInheritStats));
    g_hpBarSlotN = 0;
    memset(g_hpBarSlots, 0, sizeof(g_hpBarSlots));
    g_auraEpochSlotN = 0;
    memset(g_auraEpochSlots, 0, sizeof(g_auraEpochSlots));
    InterlockedIncrement(&g_duelAuraEpoch);
    InterlockedExchange(&g_hpBarForceRefresh, 0);
    InterlockedExchange(&g_duelPhase, 0);
    g_tileMapBc = nullptr;
    g_mapW = 0;
    g_mapH = 0;
    g_unitN = 0;
    g_stageEnemyN = 0;
    SbUnlock();

    if (g_duelOn) InterlockedExchange(&g_wavePaused, 1);
    if (g_wavePaused) InterlockedExchange(&g_waveBlockSyncReq, 1);
    Log("[sb] 检测到新战斗 bc=%p，已复位木桩/伤害记录/斗蛐蛐/单帧状态", bc);
}

// ---------------------------------------------------------------- 伤害记录
static void RecordDpsModifier(void *target, const char *mod)
{
    if (!SObjReadable(target) || !mod) return;
    int targetType = *(const int *)(mod + 0x60);   // HP=0, EP=5
    if (targetType != 0 && targetType != 5) return;
    int cancelReason = *(const int *)(mod + 0x70);
    if (cancelReason != 0) return;

    int deltaType = *(const int *)(mod + 0x64);    // CANCELLED=0, ADD=1, MINUS=2
    int damageType = *(const int *)(mod + 0x68);   // PHYS=1, MAG=2, PURE=3, HEAL=4, ELEM=5
    if (deltaType == 0) return;

    int64_t realFp = *(const int64_t *)(mod + 0x48);
    int64_t valFp  = *(const int64_t *)(mod + 0x30);
    double amt = (double)realFp / SB_FP_ONE;
    if (amt < 0.0) amt = -amt;
    if (amt <= 0.0001)
    {
        double alt = (double)valFp / SB_FP_ONE;
        if (alt < 0.0) alt = -alt;
        amt = alt;
    }
    if (amt <= 0.0001) return;

    void *origSrc = *(void **)(mod + 0x20);
    void *directSrc = *(void **)(mod + 0x00);
    void *src = SObjReadable(origSrc) ? origSrc : (SObjReadable(directSrc) ? directSrc : nullptr);

    auto findOrAdd = [&](void *unit, unsigned char team) -> SbDpsEntry * {
        if (!SObjReadable(unit)) return nullptr;
        char id[48], nm[64];
        ReadEntityName(unit, id, sizeof(id), nm, sizeof(nm), false);
        if (!id[0]) snprintf(id, sizeof(id), "uid_%u", EntityUid(unit));
        if (!nm[0]) snprintf(nm, sizeof(nm), "%s", id);

        for (int i = 0; i < g_dpsN; ++i)
        {
            if (g_dps[i].team == team && strcmp(g_dps[i].id, id) == 0)
            {
                if (nm[0] && strcmp(g_dps[i].name, id) == 0)
                    snprintf(g_dps[i].name, sizeof(g_dps[i].name), "%s", nm);
                return &g_dps[i];
            }
        }
        if (g_dpsN >= SB_MAX_DPS) return nullptr;
        SbDpsEntry *e = &g_dps[g_dpsN++];
        memset(e, 0, sizeof(*e));
        snprintf(e->id, sizeof(e->id), "%s", id);
        snprintf(e->name, sizeof(e->name), "%s", nm);
        e->isEnemy = team;
        e->team = team;
        return e;
    };

    auto unitTeam = [&](void *unit) -> unsigned char {
        if (!SInherits(unit, g_kChar)) return 0;
        int fac = GetUnitDuelFaction(unit);
        if (fac > 0) return (unsigned char)fac;
        return (EntitySide(unit) == 2) ? 1 : 0;
    };

    SbLock();
    if (deltaType == 2 && src && src != target)
    {
        if (SInherits(src, g_kChar))
        {
            unsigned char sTeam = unitTeam(src);
            SbDpsEntry *e = findOrAdd(src, sTeam);
            if (e)
            {
                e->totalDmg += amt;
                if (damageType == 1) e->physDmg += amt;
                else if (damageType == 2) e->magDmg += amt;
                else if (damageType == 3) e->trueDmg += amt;
                else if (damageType == 5) e->elemDmg += amt;
                else e->physDmg += amt;
                e->hits++;
            }
        }
        if (SInherits(target, g_kChar))
        {
            unsigned char tTeam = unitTeam(target);
            SbDpsEntry *te = findOrAdd(target, tTeam);
            if (te) te->takenTotal += amt;
        }
    }
    else if (deltaType == 1 || damageType == 4)
    {
        void *healSrc = src ? src : target;
        if (SInherits(healSrc, g_kChar))
        {
            unsigned char hTeam = unitTeam(healSrc);
            SbDpsEntry *e = findOrAdd(healSrc, hTeam);
            if (e) e->healTotal += amt;
        }
    }
    SbUnlock();
}

// ---------------------------------------------------------------- Detours
static void DetourOnTick(void *self, void *mi)
{
    typedef void (*Fn)(void *, void *);
    Fn orig = (Fn)g_origOnTick;
    if (!orig) return;
    if (self && self != g_lastBc) OnNewBattle(self);
    InterlockedExchange(&g_sbSafeTick, 1);
    ::ArkSandboxPump();
    InterlockedExchange(&g_sbSafeTick, 0);

    if (g_stepFreeze)
    {
        LONG b = g_stepBudget;
        if (b <= 0) return;
        if (InterlockedDecrement(&g_stepBudget) < 0)
        {
            InterlockedIncrement(&g_stepBudget);
            return;
        }
    }
    InterlockedIncrement(&g_tickCounter);
    orig(self, mi);
}

static bool IsTokenUnit(void *u);
static void *FindTokenHost(void *tok);
static void *FindCharByUidFast(uint32_t uid);

static bool IsHostTokenPair(void *a, void *b)
{
    if (!SObjReadable(a) || !SObjReadable(b) || a == b) return false;
    void *ha = IsTokenUnit(a) ? FindTokenHost(a) : nullptr;
    void *hb = IsTokenUnit(b) ? FindTokenHost(b) : nullptr;
    if (ha && ha == b) return true;
    if (hb && hb == a) return true;
    if (ha && hb && ha == hb) return true;
    return false;
}

static bool DetourApplyModifier(void *self, char *modRef, bool force, void *mi)
{
    typedef bool (*Fn)(void *, char *, bool, void *);
    Fn orig = (Fn)g_origApplyMod;
    if (!orig) return false;

    if (g_duelOn && modRef && SObjReadable(self))
    {
        int tt = *(const int *)(modRef + 0x60);
        int dt = *(const int *)(modRef + 0x64);
        if (((tt == 0 || tt == 5) && dt == 2) || (tt == 0 && dt == 1))
        {
            void *origSrc      = *(void **)(modRef + 0x20);
            uint32_t origUid   = *(const uint32_t *)(modRef + 0x28);
            void *directSrc    = *(void **)(modRef + 0x00);
            uint32_t directUid = *(const uint32_t *)(modRef + 0x08);
            void *src = SObjReadable(origSrc) ? origSrc : (SObjReadable(directSrc) ? directSrc : nullptr);
            uint32_t sUid = src ? EntityUid(src) : (origUid ? origUid : directUid);
            bool selfIsChar = SInherits(self, g_kChar);
            int tFac = selfIsChar ? GetUnitDuelFaction(self) : 0;
            int sFac = sUid ? GetDuelFactionByUid(sUid) : 0;
            if (sFac == 0 && src && SInherits(src, g_kChar)) sFac = GetUnitDuelFaction(src);

            if (dt == 2)
            {
                if (g_duelPhase == 0 && (tFac > 0 || sFac > 0)) return false;
                if (sFac > 0)
                {
                    if (tFac == 0) return false;
                    if (sFac == tFac && sUid != EntityUid(self))
                    {
                        void *srcEnt = src ? src : (sUid ? FindCharByUidFast(sUid) : nullptr);
                        if (!IsHostTokenPair(self, srcEnt)) return false;
                    }
                }
                else if (tFac > 0 && (src != nullptr || sUid != 0))
                {
                    return false;
                }
            }
            else if (dt == 1 && (src != nullptr || sUid != 0))
            {
                if (sFac > 0)
                {
                    if (tFac != sFac) return false;
                }
                else if (tFac > 0)
                {
                    return false;
                }
            }
        }
    }

    bool ok = orig(self, modRef, force, mi);
    if (modRef) RecordDpsModifier(self, modRef);
    return ok;
}

static bool DetourDealWaveMoveNext(void *self, void *mi)
{
    typedef bool (*Fn)(void *, void *);
    Fn orig = (Fn)g_origDealWaveNext;
    if (g_wavePaused) return true; // 保持协程挂起不结束
    return orig ? orig(self, mi) : false;
}

static bool DetourDoSpawnMoveNext(void *self, void *mi)
{
    typedef bool (*Fn)(void *, void *);
    Fn orig = (Fn)g_origDoSpawnNext;
    if (g_wavePaused) return true;
    return orig ? orig(self, mi) : false;
}

static int GetDuelFactionByUid(uint32_t uid);
static void SetUnitDuelFaction(void *u, int faction, int depth = 0);
static void ClearUnitDuelState(uint32_t uid);
static void SyncEntityLayerToSide(void *ent, int side);
static void ApplyDuelPrepBuff(void *ent, bool enable);
static void ApplyDuelHpAndSp(void *ent, float hpMul, int initSpPct);
static SbDuelUnitStats *FindDuelStats(uint32_t uid);
static SbDuelUnitStats *EnsureUnitOrigStats(void *ent);
static void ApplyUnitStatsNow(void *ent, SbDuelUnitStats *st, float fallbackHpMul, bool forceHpFill);

static void *FindCharByUidFast(uint32_t uid)
{
    if (!uid || !g_kBc) return nullptr;
    void *bc = SReadSingleton(g_kBc);
    if (!SObjReadable(bc)) return nullptr;
    void *um = *(void **)((const char *)bc + g_offBcUnitMgr);
    if (!SObjReadable(um)) return nullptr;
    void *ua = *(void **)((const char *)um + g_offUmTypChars);
    if (!SObjReadable(ua)) ua = *(void **)((const char *)um + g_offUmChars);
    if (!SObjReadable(ua)) return nullptr;
    void *items = *(void **)((const char *)ua + 0x10);
    int   cnt   = *(const int *)((const char *)ua + 0x20);
    if (!SObjReadable(items) || cnt <= 0 || cnt > 256) return nullptr;
    void **ptrs = (void **)((const char *)items + 0x20);
    for (int i = 0; i < cnt; ++i)
    {
        void *u = ptrs[i];
        if (!SPlausible(u)) continue;
        uint32_t uUid = 0;
        if (SMemReadable((const char *)u + 0x18, &uUid, sizeof(uUid)) && uUid == uid)
            return SObjReadable(u) ? u : nullptr;
    }
    return nullptr;
}

static void SyncTargetOptionsForDuel(char *opt, int curSide, int srcFac)
{
    if (!opt || (curSide != 1 && curSide != 2)) return;
    int srcSide = *(const int *)(opt + 0x48);
    if (curSide == 1 && srcSide != 1) *(int *)(opt + 0x48) = 1;
    else if (curSide == 2 && srcSide != 2) *(int *)(opt + 0x48) = 2;

    unsigned char ignoreSide = *(const unsigned char *)(opt + 0x11);
    int targetSide        = *(const int *)(opt + 0x00);
    unsigned char hasOrig = *(const unsigned char *)(opt + 0x4C);
    int origSide          = *(const int *)(opt + 0x50);
    int curMask           = *(const int *)(opt + 0x54);
    int baseSide          = (hasOrig && origSide > 0) ? origSide : targetSide;

    if (g_duelOn && srcFac > 0)
    {
        // 所有参战干员底层均保持蓝方(ALLY=1)，索敌与友方治疗物理层均扫描 ALLY(1)
        if ((ignoreSide != 0 || (baseSide >= 1 && baseSide <= 3)) && curMask != 1)
            *(int *)(opt + 0x54) = 1;
    }
    else if (curSide == 1 && ignoreSide == 0)
    {
        if (baseSide >= 1 && baseSide <= 3 && curMask != baseSide)
            *(int *)(opt + 0x54) = baseSide;
    }
}

static void *DetourRangeFindTargets(void *self, uint64_t posVec2, void *mi)
{
    typedef void *(*Fn)(void *, uint64_t, void *);
    Fn orig = (Fn)g_origRangeFindTargets;
    if (SObjReadable(self))
    {
        void *owner = *(void **)((const char *)self + 0x30); // TargetSelector.<owner>
        if (SObjReadable(owner) && SInherits(owner, g_kChar))
            SyncTargetOptionsForDuel((char *)self + 0x48, EntitySide(owner), GetUnitDuelFaction(owner));
    }
    return orig ? orig(self, posVec2, mi) : nullptr;
}

static void *DetourTsFindPos(void *self, uint64_t posVec2, void *mi)
{
    typedef void *(*Fn)(void *, uint64_t, void *);
    Fn orig = (Fn)g_origTsFindPos;
    if (SObjReadable(self) && g_kRangeSelector && SInherits(self, g_kRangeSelector))
    {
        void *owner = *(void **)((const char *)self + 0x30);
        if (SObjReadable(owner) && SInherits(owner, g_kChar))
            SyncTargetOptionsForDuel((char *)self + 0x48, EntitySide(owner), GetUnitDuelFaction(owner));
    }
    return orig ? orig(self, posVec2, mi) : nullptr;
}

static void *DetourTsFindLoc(void *self, void *loc, void *mi)
{
    typedef void *(*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origTsFindLoc;
    if (SObjReadable(self) && g_kRangeSelector && SInherits(self, g_kRangeSelector))
    {
        void *owner = *(void **)((const char *)self + 0x30);
        if (SObjReadable(owner) && SInherits(owner, g_kChar))
            SyncTargetOptionsForDuel((char *)self + 0x48, EntitySide(owner), GetUnitDuelFaction(owner));
    }
    return orig ? orig(self, loc, mi) : nullptr;
}

static bool IsDuelUnitAirborne(void *ent)
{
    if (!SObjReadable(ent)) return false;
    typedef int (*GetModeFn)(void *, void *);
    if (g_fnEntGetMotionMode && ((GetModeFn)g_fnEntGetMotionMode)(ent, nullptr) == 1)
        return true;
    if (g_fnCharGetBlockMode && SInherits(ent, g_kChar) && ((GetModeFn)g_fnCharGetBlockMode)(ent, nullptr) == 1)
        return true;
    return false;
}

static bool VerifyDuelTargetCommon(char *selfOpt, void *target, bool *outReject, void *explicitSrc = nullptr,
                                   int *outSrcFac = nullptr, int *outTgtFac = nullptr)
{
    *outReject = false;
    void *src = (SObjReadable(explicitSrc) && SInherits(explicitSrc, g_kChar)) ? explicitSrc : nullptr;
    uint32_t srcUid = src ? EntityUid(src) : *(const uint32_t *)(selfOpt + 0x58); // m_sourceSnapshot.Key
    if (!src && srcUid) src = FindCharByUidFast(srcUid);

    if (!g_duelOn)
    {
        if (src && SInherits(src, g_kChar) && EntitySide(src) == 1)
            SyncTargetOptionsForDuel(selfOpt, 1, 0);
        if (outSrcFac) *outSrcFac = 0;
        if (outTgtFac) *outTgtFac = 0;
        return true;
    }

    int srcFac = srcUid ? GetDuelFactionByUid(srcUid) : 0;
    if (srcFac == 0 && src) srcFac = GetUnitDuelFaction(src);
    bool tgtIsChar = SInherits(target, g_kChar);
    int tgtFac = tgtIsChar ? GetUnitDuelFaction(target) : 0;
    if (outSrcFac) *outSrcFac = srcFac;
    if (outTgtFac) *outTgtFac = tgtFac;

    if (srcFac > 0)
    {
        SyncTargetOptionsForDuel(selfOpt, (src && EntitySide(src) == 2) ? 2 : 1, srcFac);
        int targetSide           = *(const int *)(selfOpt + 0x00);
        unsigned char ignoreSide = *(const unsigned char *)(selfOpt + 0x11);
        unsigned char hasOrig    = *(const unsigned char *)(selfOpt + 0x4C);
        int origSide             = *(const int *)(selfOpt + 0x50);
        int baseSide             = (hasOrig && origSide > 0) ? origSide : targetSide;

        if (g_duelPhase == 0 && baseSide != 1) { *outReject = true; return true; }
        if (!tgtIsChar || tgtFac <= 0) { *outReject = true; return true; }
        if (baseSide == 2 || (ignoreSide != 0 && baseSide != 1 && baseSide != 3))
        {
            if ((src && target == src) || (srcUid && EntityUid(target) == srcUid) || tgtFac == srcFac)
            {
                *outReject = true;
                return true;
            }
            // 对空规则与“正常干员打飞行敌人”一致：纯对地攻击(targetMotion 不含 FLY_ONLY=2)无法命中起飞/空中干员
            if (*(const unsigned char *)(selfOpt + 0x10) == 0 &&
                (*(const int *)(selfOpt + 0x04) & 2) == 0 &&
                IsDuelUnitAirborne(target))
            {
                *outReject = true;
                return true;
            }
        }
        else if (baseSide == 1)
        {
            if (tgtFac != srcFac) { *outReject = true; return true; }
        }
    }
    else
    {
        if (src && SInherits(src, g_kChar) && EntitySide(src) == 1)
            SyncTargetOptionsForDuel(selfOpt, 1, 0);

        if (src != nullptr || srcUid != 0)
        {
            if (tgtFac > 0) { *outReject = true; return true; }
        }
        else
        {
            int optSrcSide = *(const int *)(selfOpt + 0x48);
            if (optSrcSide == 2 || g_duelPhase == 0)
            {
                if (tgtFac > 0) { *outReject = true; return true; }
            }
            else if (optSrcSide == 1 && g_duelPhase == 1)
            {
                if (*(const int *)(selfOpt + 0x54) != 1) *(int *)(selfOpt + 0x54) = 1;
                if (!tgtIsChar || tgtFac <= 0) { *outReject = true; return true; }
                if (*(const unsigned char *)(selfOpt + 0x10) == 0 &&
                    (*(const int *)(selfOpt + 0x04) & 2) == 0 &&
                    IsDuelUnitAirborne(target))
                {
                    *outReject = true;
                    return true;
                }
            }
        }
    }
    return true;
}

static void DetourTargetOptionsInit(char *selfOpt, int sourceType, unsigned char sourcePlayerSideMask,
                                    void *source, int mapLayer, void *mi)
{
    typedef void (*Fn)(char *, int, unsigned char, void *, int, void *);
    Fn orig = (Fn)g_origTargetOptionsInit;
    if (orig) orig(selfOpt, sourceType, sourcePlayerSideMask, source, mapLayer, mi);
    if (!selfOpt || !g_duelOn) return;

    int srcFac = 0;
    if (SObjReadable(source) && SInherits(source, g_kChar))
    {
        srcFac = GetDuelFactionByUid(EntityUid(source));
        if (srcFac == 0) srcFac = GetUnitDuelFaction(source);
    }

    if (srcFac > 0)
    {
        SyncTargetOptionsForDuel(selfOpt, EntitySide(source) == 2 ? 2 : 1, srcFac);
    }
    else if (!SObjReadable(source) && sourceType == 1 && g_duelPhase == 1)
    {
        // 死亡召唤物/无源蓝方节点兜底（如莫菲丝 S3 亡语 AOE）：扫描 ALLY(1) 层以便命中参战单位
        unsigned char ignoreSide = *(const unsigned char *)(selfOpt + 0x11);
        int targetSide = *(const int *)(selfOpt + 0x00);
        unsigned char hasOrig = *(const unsigned char *)(selfOpt + 0x4C);
        int origSide = *(const int *)(selfOpt + 0x50);
        int baseSide = (hasOrig && origSide > 0) ? origSide : targetSide;
        if (ignoreSide != 0 || (baseSide >= 1 && baseSide <= 3))
            *(int *)(selfOpt + 0x54) = 1;
    }
}

static bool DetourTsValidate(void *self, void *target, void *mi)
{
    typedef bool (*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origTsValidate;
    void *owner = SObjReadable(self) ? *(void **)((const char *)self + 0x30) : nullptr;
    int sFac = 0, tFac = 0;
    if (SObjReadable(self) && SObjReadable(target) && SObjReadable(owner) && SInherits(owner, g_kChar))
    {
        if (g_kRangeSelector && SInherits(self, g_kRangeSelector))
        {
            bool rej = false;
            VerifyDuelTargetCommon((char *)self + 0x48, target, &rej, owner, &sFac, &tFac);
            if (rej) return false;
        }
        else if (g_duelOn)
        {
            sFac = GetDuelFactionByUid(EntityUid(owner));
            if (sFac == 0) sFac = GetUnitDuelFaction(owner);
            tFac = SInherits(target, g_kChar) ? GetUnitDuelFaction(target) : 0;
            if ((sFac > 0) != (tFac > 0)) return false;
            if (sFac > 0 && g_duelPhase == 0 && target == owner) return false;
        }
    }
    if (!orig) return false;
    if (g_duelOn && sFac > 0 && tFac > 0 && sFac != tFac && SObjReadable(owner) && SObjReadable(target))
    {
        int oSide = *(const int *)((const char *)owner + 0x1C);
        int tSide = *(const int *)((const char *)target + 0x1C);
        if (oSide == tSide && (oSide == 1 || oSide == 2))
        {
            *(int *)((char *)owner + 0x1C) = (tSide == 1) ? 2 : 1;
            bool ok = orig(self, target, mi);
            *(int *)((char *)owner + 0x1C) = oSide;
            return ok;
        }
    }
    return orig(self, target, mi);
}

static bool DetourTsValidateStatic(void *target, void *owner, bool canSelCamo, int purposeMask,
                                   bool ignoreMapLayer, bool ignoreHitRange, void *mi)
{
    typedef bool (*Fn)(void *, void *, bool, int, bool, bool, void *);
    Fn orig = (Fn)g_origTsValidateStatic;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(owner) && SObjReadable(target) && SInherits(owner, g_kChar))
    {
        int sFac = GetDuelFactionByUid(EntityUid(owner));
        if (sFac == 0) sFac = GetUnitDuelFaction(owner);
        int tFac = SInherits(target, g_kChar) ? GetUnitDuelFaction(target) : 0;
        if ((sFac > 0) != (tFac > 0)) return false;
        if (sFac > 0 && g_duelPhase == 0 && sFac != tFac) return false;
        if (sFac > 0 && tFac > 0 && sFac != tFac)
        {
            int oSide = *(const int *)((const char *)owner + 0x1C);
            int tSide = *(const int *)((const char *)target + 0x1C);
            if (oSide == tSide && (oSide == 1 || oSide == 2))
            {
                *(int *)((char *)owner + 0x1C) = (tSide == 1) ? 2 : 1;
                bool ok = orig(target, owner, canSelCamo, purposeMask, ignoreMapLayer, ignoreHitRange, mi);
                *(int *)((char *)owner + 0x1C) = oSide;
                return ok;
            }
        }
    }
    return orig(target, owner, canSelCamo, purposeMask, ignoreMapLayer, ignoreHitRange, mi);
}

static void *GetSelTrigOwner(void *selTrig)
{
    void *sel = SObjReadable(selTrig) ? *(void **)((const char *)selTrig + 0x30) : nullptr;
    return SObjReadable(sel) ? *(void **)((const char *)sel + 0x30) : nullptr;
}

static bool CallTrigWithCrossSideFlip(void *fn, void *self, void *target, void *mi)
{
    typedef bool (*Fn)(void *, void *, void *);
    Fn orig = (Fn)fn;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && SObjReadable(target))
    {
        void *owner = GetSelTrigOwner(self);
        if (SObjReadable(owner) && SInherits(owner, g_kChar))
        {
            int sFac = GetDuelFactionByUid(EntityUid(owner));
            if (sFac == 0) sFac = GetUnitDuelFaction(owner);
            int tFac = SInherits(target, g_kChar) ? GetUnitDuelFaction(target) : 0;
            if ((sFac > 0) != (tFac > 0)) return false;
            if (sFac > 0 && g_duelPhase == 0 && sFac != tFac) return false;
            if (sFac > 0 && tFac > 0 && sFac != tFac)
            {
                int oSide = *(const int *)((const char *)owner + 0x1C);
                int tSide = *(const int *)((const char *)target + 0x1C);
                if (oSide == tSide && (oSide == 1 || oSide == 2))
                {
                    *(int *)((char *)owner + 0x1C) = (tSide == 1) ? 2 : 1;
                    bool ok = orig(self, target, mi);
                    *(int *)((char *)owner + 0x1C) = oSide;
                    return ok;
                }
            }
        }
    }
    return orig(self, target, mi);
}

static bool DetourSelTrigValidate(void *self, void *target, void *mi)
{
    return CallTrigWithCrossSideFlip(g_origSelTrigValidate, self, target, mi);
}

static bool DetourRangedSelTrigVal(void *self, void *target, void *mi)
{
    return CallTrigWithCrossSideFlip(g_origRangedSelTrigVal, self, target, mi);
}

static bool DetourSelTrigHidden(void *self, void *target, void *mi)
{
    return CallTrigWithCrossSideFlip(g_origSelTrigHidden, self, target, mi);
}

// 斗蛐蛐飞行物阵营判定辅助（支持逻各斯 S3 ProjectileAuraAbility / EliminateProjectileAbility 拦截敌对阵营干员飞行物）
static void *GetProjectileSourceEnt(void *proj)
{
    if (!SObjReadable(proj)) return nullptr;
    if (g_fnProjGetSource)
    {
        typedef void *(*Fn)(void *, void *);
        void *src = ((Fn)g_fnProjGetSource)(proj, nullptr);
        if (SObjReadable(src)) return src;
    }
    return nullptr;
}

static bool UnboxBoolVal(Il2CppObject *o);

static void EnsureDuelProjAdjustable(void *proj)
{
    if (!SObjReadable(proj)) return;
    // 若干员飞行物具备支持调速的 Movement，且 _movementAdjustableStatus == AUTOMATIC(0)，
    // 但因特效挂在子节点而非 _mainEffect 字符串导致原版把 movementAdjustable 置 0，则放开调速与消除
    if (*(const unsigned char *)((const char *)proj + 0x17C) != 0) return;
    if (*(const int *)((const char *)proj + 0x88) != 0) return; // 非 AUTOMATIC（如显式 NO=2）尊重原配置
    void *mov = *(void **)((const char *)proj + 0xF8);          // Projectile.m_movement
    if (!SObjReadable(mov)) return;
    MethodInfo *mAdj = g_mMoveIsAdj ? g_mMoveIsAdj : SFindMethod(*(Il2CppClass **)mov, "get_movementAdjustable", 0);
    if (!mAdj || !UnboxBoolVal(ir::Invoke(mAdj, mov, nullptr))) return;
    *(unsigned char *)((char *)proj + 0x17C) = 1; // <movementAdjustable>
    if (*(const int *)((const char *)proj + 0x84) == 0)
        *(unsigned char *)((char *)proj + 0x17D) = 1; // <eliminatable>
}

static void DetourProjValSetData(void *self, void *owner, void *bb, void *mi)
{
    typedef void (*Fn)(void *, void *, void *, void *);
    Fn orig = (Fn)g_origProjValSetData;
    // 不再在 SetData 阶段盲写 m_targetSideMask，交由 VerifyTarget 在每帧按实时阵营精确判定
    if (orig) orig(self, owner, bb, mi);
}

static bool DetourProjValVerify(void *self, void *owner, void *target, void *mi)
{
    typedef bool (*Fn)(void *, void *, void *, void *);
    Fn orig = (Fn)g_origProjValVerify;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && SObjReadable(owner) && SObjReadable(target))
    {
        int ownerFac = SInherits(owner, g_kChar) ? GetUnitDuelFaction(owner) : 0;
        void *src = GetProjectileSourceEnt(target);
        int srcFac = (SObjReadable(src) && SInherits(src, g_kChar)) ? GetUnitDuelFaction(src) : 0;

        if (ownerFac > 0)
        {
            if (g_duelPhase == 0) return false; // 备战停火阶段不拦截
            if (srcFac == 0) return false;      // 斗蛐蛐参与者与旁观者/原生敌人隔离
            int wantSide = *(const int *)((const char *)self + 0x18); // _targetSide: 1=ALLY, 2=ENEMY, 3=ALL
            if (wantSide == 2 && srcFac == ownerFac) return false;
            if (wantSide == 1 && srcFac != ownerFac) return false;
            if (wantSide < 1 || wantSide > 3) return false;

            int oldMask = *(const int *)((const char *)self + 0x34);
            *(int *)((char *)self + 0x34) = *(const int *)((const char *)target + 0x1C);
            bool ok = orig(self, owner, target, mi);
            *(int *)((char *)self + 0x34) = oldMask;
            if (ok && wantSide == 2 && srcFac != ownerFac)
                EnsureDuelProjAdjustable(target);
            return ok;
        }
        else if (srcFac > 0)
        {
            return false; // 旁观者/原生敌人不拦截斗蛐蛐干员飞行物
        }
    }
    return orig(self, owner, target, mi);
}

static void *FindSnapshotDuelActor(void *snapshot, int tgtType, void *tgtEnt)
{
    if (!snapshot || !g_fnSnapGetEntity) return nullptr;
    typedef void *(*GetEntFn)(void *, int, void *);
    GetEntFn getEnt = (GetEntFn)g_fnSnapGetEntity;
    // ActionTargetType: 0=TARGET, 1=SOURCE, 2=BUFF_SOURCE, 3=BUFF_OWNER, 4=MOD_TARGET, 5=MOD_SOURCE, 10=ABILITY_OWNER, 11=MOD_ORIG_SRC
    static const int kOrderDefault[]  = { 10, 1, 2, 5, 11, 3, 0 };
    static const int kOrderFromSrc[]  = { 0, 3, 4, 10, 1 };
    const int *order = (tgtType == 1 || tgtType == 2 || tgtType == 5 || tgtType == 11) ? kOrderFromSrc : kOrderDefault;
    const int n      = (tgtType == 1 || tgtType == 2 || tgtType == 5 || tgtType == 11) ? 5 : 7;
    for (int i = 0; i < n; ++i)
    {
        if (order[i] == tgtType) continue;
        void *e = getEnt(snapshot, order[i], nullptr);
        if (SObjReadable(e) && e != tgtEnt && SInherits(e, g_kChar)) return e;
    }
    return nullptr;
}

static bool DetourIfTargetExec(void *self, void *bb, int sourceType, void *snapshot, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void *, void *);
    typedef void *(*GetEntFn)(void *, int, void *);
    Fn orig = (Fn)g_origIfTargetExec;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && snapshot && g_fnSnapGetEntity)
    {
        int tgtType = *(const int *)((const char *)self + 0x10);
        void *tgtEnt = ((GetEntFn)g_fnSnapGetEntity)(snapshot, tgtType, nullptr);
        if (SObjReadable(tgtEnt) && SInherits(tgtEnt, g_kChar))
        {
            int tFac = GetUnitDuelFaction(tgtEnt);
            if (tFac > 0)
            {
                void *actor = FindSnapshotDuelActor(snapshot, tgtType, tgtEnt);
                int sFac = actor ? GetUnitDuelFaction(actor) : 0;
                if (sFac == 0 || sFac != tFac)
                {
                    int motMask = *(const int *)((const char *)self + 0x14);
                    bool airborne = IsDuelUnitAirborne(tgtEnt);
                    if (airborne && (motMask & 2) == 0)
                        return false; // 纯对地节点不允许命中空中/起飞干员

                    bool flipUnit = (*(const unsigned char *)((const char *)self + 0x1A) != 0 &&
                                     *(const int *)((const char *)self + 0x1C) == 2);
                    bool flipMotFree = (airborne && (motMask & 2) != 0 &&
                                        *(const unsigned char *)((const char *)self + 0x25) != 0);
                    if (flipUnit || flipMotFree)
                    {
                        if (flipUnit) *(int *)((char *)self + 0x1C) = 1;
                        if (flipMotFree) *(unsigned char *)((char *)self + 0x25) = 0;
                        bool ok = orig(self, bb, sourceType, snapshot, mi);
                        if (flipUnit) *(int *)((char *)self + 0x1C) = 2;
                        if (flipMotFree) *(unsigned char *)((char *)self + 0x25) = 1;
                        return ok;
                    }
                }
            }
        }
    }
    return orig(self, bb, sourceType, snapshot, mi);
}

static bool DetourIfTargetSideExec(void *self, void *bb, int sourceType, void *snapshot, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void *, void *);
    typedef void *(*GetEntFn)(void *, int, void *);
    Fn orig = (Fn)g_origIfTargetSideExec;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && snapshot && g_fnSnapGetEntity)
    {
        int tgtType = *(const int *)((const char *)self + 0x14);
        void *tgtEnt = ((GetEntFn)g_fnSnapGetEntity)(snapshot, tgtType, nullptr);
        if (SObjReadable(tgtEnt) && SInherits(tgtEnt, g_kChar))
        {
            int tFac = GetUnitDuelFaction(tgtEnt);
            if (tFac > 0)
            {
                void *actor = FindSnapshotDuelActor(snapshot, tgtType, tgtEnt);
                int sFac = actor ? GetUnitDuelFaction(actor) : 0;
                if (sFac > 0)
                {
                    int mask = *(const int *)((const char *)self + 0x10); // 1=ALLY, 2=ENEMY, 3=ALL
                    if (mask == 2) return sFac != tFac;
                    if (mask == 1) return sFac == tFac;
                    if (mask == 3) return true;
                    return false;
                }
            }
        }
    }
    return orig(self, bb, sourceType, snapshot, mi);
}

static bool DetourIfDamageTargetSide(void *self, void *bb, int sourceType, void *snapshot, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void *, void *);
    typedef void *(*GetEntFn)(void *, int, void *);
    Fn orig = (Fn)g_origIfDmgTargetSide;
    if (g_duelOn && SObjReadable(self) && snapshot && g_fnSnapGetEntity)
    {
        GetEntFn getEnt = (GetEntFn)g_fnSnapGetEntity;
        int srcType = *(const int *)((const char *)self + 0x14);
        int tgtType = *(const int *)((const char *)self + 0x18);
        void *srcEnt = getEnt(snapshot, srcType, nullptr);
        void *tgtEnt = getEnt(snapshot, tgtType, nullptr);
        int sFac = (SObjReadable(srcEnt) && SInherits(srcEnt, g_kChar)) ? GetUnitDuelFaction(srcEnt) : 0;
        int tFac = (SObjReadable(tgtEnt) && SInherits(tgtEnt, g_kChar)) ? GetUnitDuelFaction(tgtEnt) : 0;
        if (sFac > 0 && tFac > 0)
        {
            int mask = *(const int *)((const char *)self + 0x10);
            if (mask == 2) return sFac != tFac;
            if (mask == 1) return sFac == tFac;
            if (mask == 3) return true;
            return false;
        }
    }
    return orig ? orig(self, bb, sourceType, snapshot, mi) : false;
}

static void DetourApplyElemPreproc(void *self, void *source, void *mi)
{
    typedef void (*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origApplyElemPreproc;
    if (orig) orig(self, source, mi);
    if (g_duelOn && SObjReadable(self) && SObjReadable(source) && SInherits(source, g_kChar))
    {
        int sFac = GetDuelFactionByUid(EntityUid(source));
        if (sFac == 0) sFac = GetUnitDuelFaction(source);
        if (sFac > 0)
        {
            int cachedSide = *(const int *)((const char *)self + 0x60);
            if (cachedSide == 1 || cachedSide == 2)
                *(int *)((char *)self + 0x60) = (cachedSide == 1) ? 2 : 1; // 防止 source 离场后 target.side == m_cacheSideType 取消元素损伤
        }
    }
}

struct SbUmCharSwap
{
    void *um;
    void *saved;
    bool  active;
    SbUmCharSwap(void *u) : um(u), saved(nullptr), active(false)
    {
        if (g_duelOn && SObjReadable(um))
        {
            void *typ = *(void **)((const char *)um + g_offUmTypChars);
            if (SObjReadable(typ))
            {
                saved = *(void **)((const char *)um + g_offUmChars);
                *(void **)((char *)um + g_offUmChars) = typ;
                active = true;
            }
        }
    }
    ~SbUmCharSwap()
    {
        if (active) *(void **)((char *)um + g_offUmChars) = saved;
    }
};

static void *DetourUmGetById(void *self, void *id, void *mi)
{
    typedef void *(*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origUmGetById;
    SbUmCharSwap sw(self);
    return orig ? orig(self, id, mi) : nullptr;
}

static void *DetourUmGetFirstByUid(void *self, uint32_t uniqueId, void *mi)
{
    typedef void *(*Fn)(void *, uint32_t, void *);
    Fn orig = (Fn)g_origUmGetFirstByUid;
    SbUmCharSwap sw(self);
    return orig ? orig(self, uniqueId, mi) : nullptr;
}

static void *DetourUmGetFirstByInst(void *self, uint32_t instUid, void *mi)
{
    typedef void *(*Fn)(void *, uint32_t, void *);
    Fn orig = (Fn)g_origUmGetFirstByInst;
    SbUmCharSwap sw(self);
    return orig ? orig(self, instUid, mi) : nullptr;
}

static void *DetourUmGetByCardUid(void *self, uint32_t cardUid, void *mi)
{
    typedef void *(*Fn)(void *, uint32_t, void *);
    Fn orig = (Fn)g_origUmGetByCardUid;
    SbUmCharSwap sw(self);
    return orig ? orig(self, cardUid, mi) : nullptr;
}

static bool DetourUmTryGetById(void *self, void *id, void **outChar, void *mi)
{
    typedef bool (*Fn)(void *, void *, void **, void *);
    Fn orig = (Fn)g_origUmTryGetById;
    SbUmCharSwap sw(self);
    return orig ? orig(self, id, outChar, mi) : false;
}

static bool DetourUmTryGetByUid(void *self, uint32_t uniqueId, void **outChar, void *mi)
{
    typedef bool (*Fn)(void *, uint32_t, void **, void *);
    Fn orig = (Fn)g_origUmTryGetByUid;
    SbUmCharSwap sw(self);
    return orig ? orig(self, uniqueId, outChar, mi) : false;
}

static bool DetourInvDmgExec(void *self, void *bb, int sourceType, void *snapshot, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void *, void *);
    typedef void *(*GetEntFn)(void *, int, void *);
    typedef void *(*GetSrcFn)(void *, void *);
    Fn orig = (Fn)g_origInvDmgExec;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && snapshot && g_fnSnapGetEntity && g_fnModGetSource)
    {
        void *tgtEnt = ((GetEntFn)g_fnSnapGetEntity)(snapshot, *(const int *)((const char *)self + 0x2C), nullptr);
        void *modSrc = ((GetSrcFn)g_fnModGetSource)((char *)snapshot + 0x20, nullptr);
        if (SObjReadable(tgtEnt) && SObjReadable(modSrc) && SInherits(tgtEnt, g_kChar) && SInherits(modSrc, g_kChar))
        {
            int tFac = GetUnitDuelFaction(tgtEnt);
            int sFac = GetUnitDuelFaction(modSrc);
            if (sFac > 0 && tFac > 0 && sFac != tFac)
            {
                int oSide = *(const int *)((const char *)modSrc + 0x1C);
                int tSide = *(const int *)((const char *)tgtEnt + 0x1C);
                if (oSide == tSide && (oSide == 1 || oSide == 2))
                {
                    *(int *)((char *)modSrc + 0x1C) = (tSide == 1) ? 2 : 1;
                    bool ok = orig(self, bb, sourceType, snapshot, mi);
                    *(int *)((char *)modSrc + 0x1C) = oSide;
                    return ok;
                }
            }
        }
    }
    return orig(self, bb, sourceType, snapshot, mi);
}

static bool DetourGbIsTargetSide(void *self, int targetSide, int runtimeTargetSide, void *mi)
{
    typedef bool (*Fn)(void *, int, int, void *);
    Fn orig = (Fn)g_origGbIsTargetSide;
    bool ok = orig ? orig(self, targetSide, runtimeTargetSide, mi) : false;
    if (!ok && g_duelOn && g_duelPhase == 1 && SObjReadable(self) && (targetSide == 1 || targetSide == 2) && runtimeTargetSide == 0)
    {
        if (*(const int *)((const char *)self + 0xDC) == 1)
        {
            int optTs = *(const int *)((const char *)self + 0xE0);
            if (optTs >= 1 && optTs <= 3) return true;
        }
    }
    return ok;
}

static void RestartAuraColliders(void *aura)
{
    if (!SObjReadable(aura) || !g_fnBehGetEnabled || !g_fnBehSetEnabled) return;
    typedef bool (*GetEnFn)(void *, void *);
    typedef void (*SetEnFn)(void *, bool, void *);
    void *cols = *(void **)((const char *)aura + 0x190); // AuraAbility.m_colliders
    if (!SObjReadable(cols)) return;
    int cnt = *(const int *)((const char *)cols + 0x18);
    if (cnt <= 0 || cnt > 64) return;
    void **arr = (void **)((const char *)cols + 0x20);
    for (int i = 0; i < cnt; ++i)
    {
        void *c = arr[i];
        if (!SObjReadable(c)) continue;
        if (((GetEnFn)g_fnBehGetEnabled)(c, nullptr))
        {
            ((SetEnFn)g_fnBehSetEnabled)(c, false, nullptr);
            ((SetEnFn)g_fnBehSetEnabled)(c, true, nullptr);
        }
    }
}

static bool ConsumeAuraEpochChanged(void *aura, LONG curEpoch)
{
    for (int i = 0; i < g_auraEpochSlotN; ++i)
    {
        if (g_auraEpochSlots[i].aura == aura)
        {
            if (g_auraEpochSlots[i].lastEpoch == curEpoch) return false;
            g_auraEpochSlots[i].lastEpoch = curEpoch;
            return true;
        }
    }
    if (g_auraEpochSlotN < 96)
    {
        g_auraEpochSlots[g_auraEpochSlotN].aura = aura;
        g_auraEpochSlots[g_auraEpochSlotN].lastEpoch = curEpoch;
        ++g_auraEpochSlotN;
        return g_duelOn != 0;
    }
    return false;
}

// 斗蛐蛐光环（AuraAbility）& 全局光环（GlobalAuraAbility）& 全局 Buff（GlobalBuff）同步：
// AuraAbility 依赖 Unity Physics2D OnTriggerEnter2D，仅改 m_layerMask 不会让已重叠的碰撞体重进触发器，
// 因此在层掩码变化或阵营/开战状态变化时同步重启已启用的 m_colliders（与原生 RestartAuraBySideType 一致）。
static void DetourAuraOnTick(void *self, int64_t deltaFp, void *mi)
{
    typedef void (*Fn)(void *, int64_t, void *);
    typedef void *(*GetOwnerFn)(void *, void *);
    typedef int (*GetMaskFn)(int, void *);
    Fn orig = (Fn)g_origAuraOnTick;
    if (SObjReadable(self) && g_fnAbilityGetOwner && g_fnGetLayerMask)
    {
        void *owner = ((GetOwnerFn)g_fnAbilityGetOwner)(self, nullptr);
        void *validator = *(void **)((const char *)self + 0x160); // AuraAbility._targetValidator
        if (SObjReadable(owner) && SInherits(owner, g_kChar) && SObjReadable(validator))
        {
            int fac = g_duelOn ? GetUnitDuelFaction(owner) : 0;
            char *opt = (char *)validator + 0x18; // TargetValidator._targetOptions
            SyncTargetOptionsForDuel(opt, EntitySide(owner) == 2 ? 2 : 1, fac);
            int sideMask = *(const int *)(opt + 0x54);
            int wantLayer = ((GetMaskFn)g_fnGetLayerMask)(sideMask, nullptr);
            bool maskChanged = false;
            if (*(const int *)((const char *)self + 0x178) != wantLayer)
            {
                *(int *)((char *)self + 0x178) = wantLayer;
                maskChanged = true;
            }
            LONG curEpoch = InterlockedCompareExchange(&g_duelAuraEpoch, 0, 0);
            bool epochChanged = ConsumeAuraEpochChanged(self, curEpoch);
            if (maskChanged || (epochChanged && g_duelOn && fac > 0))
                RestartAuraColliders(self);
        }
    }
    if (orig) orig(self, deltaFp, mi);
}

static void DetourGlobalAuraOnTick(void *self, int64_t deltaFp, void *mi)
{
    typedef void (*Fn)(void *, int64_t, void *);
    typedef void *(*GetOwnerFn)(void *, void *);
    Fn orig = (Fn)g_origGlobalAuraOnTick;
    if (SObjReadable(self) && g_fnAbilityGetOwner)
    {
        void *owner = ((GetOwnerFn)g_fnAbilityGetOwner)(self, nullptr);
        void *validator = *(void **)((const char *)self + 0x138); // GlobalAuraAbility._targetValidator
        if (SObjReadable(owner) && SInherits(owner, g_kChar) && SObjReadable(validator))
        {
            int fac = g_duelOn ? GetUnitDuelFaction(owner) : 0;
            SyncTargetOptionsForDuel((char *)validator + 0x18, EntitySide(owner) == 2 ? 2 : 1, fac);
        }
    }
    if (orig) orig(self, deltaFp, mi);
}

// 非物理范围光环（CharacterNonPhysicsAuraAbility，独立继承 AbilityStandard，持有 _targetValidator +0x138）
static void DetourCharNonPhysAuraOnTick(void *self, int64_t deltaFp, void *mi)
{
    typedef void (*Fn)(void *, int64_t, void *);
    typedef void *(*GetOwnerFn)(void *, void *);
    Fn orig = (Fn)g_origCharNonPhysAura;
    if (SObjReadable(self) && g_fnAbilityGetOwner)
    {
        void *owner = ((GetOwnerFn)g_fnAbilityGetOwner)(self, nullptr);
        void *validator = *(void **)((const char *)self + 0x138);
        if (SObjReadable(owner) && SInherits(owner, g_kChar) && SObjReadable(validator))
        {
            int fac = g_duelOn ? GetUnitDuelFaction(owner) : 0;
            SyncTargetOptionsForDuel((char *)validator + 0x18, EntitySide(owner) == 2 ? 2 : 1, fac);
        }
    }
    if (orig) orig(self, deltaFp, mi);
}

// CertainSideSelector.DoFindTargets_DISPOSE (0xA87E10)：_selectSideType(+0x140)==ENEMY(2) 原版直接遍历 unitManager.enemies(+0x20)
static void *DetourCertainSideFindTargets(void *self, uint64_t posVec2, void *mi)
{
    typedef void *(*Fn)(void *, uint64_t, void *);
    Fn orig = (Fn)g_origCertainSideFind;
    if (!orig) return nullptr;
    if (g_duelOn && SObjReadable(self))
    {
        void *owner = *(void **)((const char *)self + 0x30); // TargetSelector.<owner>
        if (SObjReadable(owner) && SInherits(owner, g_kChar))
        {
            int fac = GetUnitDuelFaction(owner);
            SyncTargetOptionsForDuel((char *)self + 0x48, EntitySide(owner) == 2 ? 2 : 1, fac);
            if (fac > 0 && *(const int *)((const char *)self + 0x140) == 2)
            {
                *(int *)((char *)self + 0x140) = 1; // 改为遍历 characters(+0x18)，再由 VerifyTargetWithoutCheckingTargetSide 按阵营精确过滤
                void *res = orig(self, posVec2, mi);
                *(int *)((char *)self + 0x140) = 2;
                return res;
            }
        }
    }
    return orig(self, posVec2, mi);
}

// CreateBuffInRange.Execute (0x10F4DF0)：攻击范围/指定阵营路径调用 GetUnitsBySingleSide(2) 漏掉斗蛐蛐敌对干员
static bool DetourCreateBuffInRangeExec(void *self, void *bb, int sourceType, void *snapshot, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void *, void *);
    typedef void *(*GetEntFn)(void *, int, void *);
    Fn orig = (Fn)g_origCreateBuffInRange;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && snapshot && g_fnSnapGetEntity)
    {
        int srcType = *(const int *)((const char *)self + 0x10);
        void *srcEnt = ((GetEntFn)g_fnSnapGetEntity)(snapshot, srcType, nullptr);
        if (SObjReadable(srcEnt) && SInherits(srcEnt, g_kChar))
        {
            int fac = GetUnitDuelFaction(srcEnt);
            if (fac > 0)
            {
                SyncTargetOptionsForDuel((char *)self + 0x18, EntitySide(srcEnt) == 2 ? 2 : 1, fac);
                int savedRangeSide = *(const int *)((const char *)self + 0x9C);
                int savedCertSide  = *(const int *)((const char *)self + 0x8C);
                bool flipRange = (savedRangeSide == 2);
                bool flipCert  = (*(const unsigned char *)((const char *)self + 0x88) != 0 && savedCertSide == 2);
                if (flipRange) *(int *)((char *)self + 0x9C) = 1;
                if (flipCert)  *(int *)((char *)self + 0x8C) = 1;
                bool ok = orig(self, bb, sourceType, snapshot, mi);
                if (flipRange) *(int *)((char *)self + 0x9C) = savedRangeSide;
                if (flipCert)  *(int *)((char *)self + 0x8C) = savedCertSide;
                return ok;
            }
        }
    }
    return orig(self, bb, sourceType, snapshot, mi);
}

static int CollectAllChars(void **out, int cap);
static bool GetEntityMapPos(void *ent, float &x, float &y)
{
    if (!SObjReadable(ent) || !g_mGetMapPos) return false;
    Il2CppObject *v = ir::Invoke(g_mGetMapPos, ent, nullptr);
    if (!v || !ir::Api().il2cpp_object_unbox) return false;
    const float *fp = (const float *)ir::Api().il2cpp_object_unbox(v);
    if (!fp) return false;
    x = fp[0];
    y = fp[1];
    return true;
}

// CreateBuffToCertainSideUnits.Execute (0x10FA0B0)：全局按阵营挂 Buff（如全场敌人失重/全场友方增益）按斗蛐蛐阵营隔离
static bool DetourCreateBuffCertainSideExec(void *self, void *bb, int sourceType, void *snapshot, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void *, void *);
    typedef void *(*GetPtrFn)(void *, void *);
    typedef void (*AddDerivedFn)(void *, void *, bool, void *);
    Fn orig = (Fn)g_origCreateBuffCertSide;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && snapshot && g_mAddBuff)
    {
        int sideMask = *(const int *)((const char *)self + 0x10); // 1=ALLY, 2=ENEMY
        if (sideMask == 1 || sideMask == 2)
        {
            void *parentBuff = *(void **)((const char *)snapshot + 0x10);
            void *actor = nullptr;
            if (SObjReadable(parentBuff) && g_fnBuffGetSource)
                actor = ((GetPtrFn)g_fnBuffGetSource)(parentBuff, nullptr);
            if (!SObjReadable(actor) || !SInherits(actor, g_kChar))
                actor = FindSnapshotDuelActor(snapshot, -1, nullptr);
            int sFac = (SObjReadable(actor) && SInherits(actor, g_kChar)) ? GetUnitDuelFaction(actor) : 0;
            if (sFac > 0)
            {
                unsigned char noSrc = *(const unsigned char *)((const char *)self + 0x21);
                if (!SObjReadable(parentBuff) && !noSrc) return false;
                void *buffData = *(void **)((const char *)self + 0x18);
                if (!SObjReadable(buffData)) return true;
                if (sideMask == 2 && g_duelPhase == 0) return true; // 备战阶段不给敌对阵营挂全图 Debuff

                void *src = (!noSrc && SObjReadable(parentBuff) && g_fnBuffGetSource)
                                ? ((GetPtrFn)g_fnBuffGetSource)(parentBuff, nullptr)
                                : nullptr;
                void *ab  = (!noSrc && SObjReadable(parentBuff) && g_fnBuffGetAbility)
                                ? ((GetPtrFn)g_fnBuffGetAbility)(parentBuff, nullptr)
                                : nullptr;
                unsigned char isDerived  = *(const unsigned char *)((const char *)self + 0x20);
                unsigned char finDerived = *(const unsigned char *)((const char *)self + 0x22);

                void *chars[96];
                int cn = CollectAllChars(chars, 96);
                for (int i = 0; i < cn; ++i)
                {
                    void *u = chars[i];
                    if (!IsEntityAlive(u) || !SInherits(u, g_kChar)) continue;
                    int tFac = GetUnitDuelFaction(u);
                    if (sideMask == 1)
                    {
                        if (tFac != sFac) continue;
                    }
                    else
                    {
                        if (tFac <= 0 || tFac == sFac) continue;
                    }
                    void *args[7] = { buffData, src, ab, bb, nullptr, nullptr, nullptr };
                    void *created = ir::Invoke(g_mAddBuff, u, args);
                    if (!noSrc && isDerived && SObjReadable(parentBuff) && SObjReadable(created) && g_fnBuffAddDerived)
                        ((AddDerivedFn)g_fnBuffAddDerived)(parentBuff, created, finDerived != 0, nullptr);
                }
                return true;
            }
        }
    }
    return orig(self, bb, sourceType, snapshot, mi);
}

// CheckHasEnemyInRange.Execute (0x1211B10)：原版仅遍历 unitManager.enemies(+0x20) 并强转 Enemy，斗蛐蛐改为检测敌对阵营干员
static bool EntityMatchesBuffLists(void *ent, void *incList, void *excList)
{
    if (!g_fnEntContainsBuff) return true;
    typedef bool (*HasBuffFn)(void *, void *, void *);
    HasBuffFn hasBuff = (HasBuffFn)g_fnEntContainsBuff;
    if (SObjReadable(incList))
    {
        int cnt = *(const int *)((const char *)incList + 0x18);
        void *arr = *(void **)((const char *)incList + 0x10);
        if (cnt > 0 && SObjReadable(arr))
        {
            bool any = false;
            void **elems = (void **)((const char *)arr + 0x20);
            for (int i = 0; i < cnt && i < 32; ++i)
                if (SObjReadable(elems[i]) && hasBuff(ent, elems[i], nullptr)) { any = true; break; }
            if (!any) return false;
        }
    }
    if (SObjReadable(excList))
    {
        int cnt = *(const int *)((const char *)excList + 0x18);
        void *arr = *(void **)((const char *)excList + 0x10);
        if (cnt > 0 && SObjReadable(arr))
        {
            void **elems = (void **)((const char *)arr + 0x20);
            for (int i = 0; i < cnt && i < 32; ++i)
                if (SObjReadable(elems[i]) && hasBuff(ent, elems[i], nullptr)) return false;
        }
    }
    return true;
}

static bool DetourCheckHasEnemyInRange(void *self, void *bb, int sourceType, void *snapshot, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void *, void *);
    typedef void *(*GetEntFn)(void *, int, void *);
    typedef int (*GetIntFn)(void *, void *);
    typedef void *(*GetRangeFn)(void *, int, void *);
    typedef bool (*CheckInFn)(void *, void *, void *);
    typedef bool (*CheckBoxFn)(void *, void *, void *, int, void *);
    typedef void (*BbAssignFn)(void *, void *, float, void *);
    typedef int64_t (*BbGetFpFn)(void *, void *, int64_t, bool, void *);
    typedef void *(*BbGetStrFn)(void *, void *, void *, bool, void *);
    typedef bool (*CmpFpFn)(int64_t, int64_t, int, void *);
    Fn orig = (Fn)g_origCheckHasEnemyRng;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && snapshot && g_fnSnapGetEntity &&
        *(const unsigned char *)((const char *)self + 0x49) == 0) // !_checkId
    {
        void *srcEnt = ((GetEntFn)g_fnSnapGetEntity)(snapshot, *(const int *)((const char *)self + 0x10), nullptr);
        if (SObjReadable(srcEnt) && SInherits(srcEnt, g_kChar))
        {
            int sFac = GetUnitDuelFaction(srcEnt);
            if (sFac > 0)
            {
                bool needCnt = *(const unsigned char *)((const char *)self + 0x21) != 0;
                bool assignBb = *(const unsigned char *)((const char *)self + 0x22) != 0;
                void *assignKey = *(void **)((const char *)self + 0x28);
                int matched = 0;

                if (g_duelPhase == 1)
                {
                    bool checkRad = *(const unsigned char *)((const char *)self + 0x40) != 0;
                    bool useAtkRng = *(const unsigned char *)((const char *)self + 0x20) != 0;
                    void *incList = *(void **)((const char *)self + 0x50);
                    void *excList = *(void **)((const char *)self + 0x58);
                    float rad = *(const float *)((const char *)self + 0x44);
                    float sx = 0.0f, sy = 0.0f;
                    if (checkRad) GetEntityMapPos(srcEnt, sx, sy);

                    void *atkRange = nullptr;
                    if (!checkRad && useAtkRng && g_fnUnitGetCurMode && g_fnUnitGetRangeMode)
                    {
                        int mode = ((GetIntFn)g_fnUnitGetCurMode)(srcEnt, nullptr);
                        atkRange = ((GetRangeFn)g_fnUnitGetRangeMode)(srcEnt, mode, nullptr);
                    }
                    void *rngId = *(void **)((const char *)self + 0x18);
                    if (!checkRad && !useAtkRng && SObjReadable(bb) && g_fnBbGetStrDefault)
                    {
                        Il2CppString *rk = SNewStr("range_id");
                        if (rk) rngId = ((BbGetStrFn)g_fnBbGetStrDefault)(bb, rk, rngId, false, nullptr);
                    }
                    int srcDir = *(const int *)((const char *)srcEnt + g_offEntDir);

                    void *chars[96];
                    int cn = CollectAllChars(chars, 96);
                    for (int i = 0; i < cn; ++i)
                    {
                        void *u = chars[i];
                        if (!IsEntityAlive(u) || !SInherits(u, g_kChar) || u == srcEnt) continue;
                        int tFac = GetUnitDuelFaction(u);
                        if (tFac <= 0 || tFac == sFac) continue;
                        if (!EntityMatchesBuffLists(u, incList, excList)) continue;

                        bool inRng = false;
                        if (checkRad)
                        {
                            float tx = 0.0f, ty = 0.0f;
                            if (GetEntityMapPos(u, tx, ty))
                            {
                                float dx = tx - sx, dy = ty - sy;
                                inRng = (dx * dx + dy * dy) <= (rad * rad + 0.0001f);
                            }
                        }
                        else if (useAtkRng)
                        {
                            if (SObjReadable(atkRange) && g_fnRangeCheckIn)
                                inRng = ((CheckInFn)g_fnRangeCheckIn)(atkRange, u, nullptr);
                        }
                        else if (SObjReadable(rngId) && g_fnLiteCheckOverlapBox)
                        {
                            inRng = ((CheckBoxFn)g_fnLiteCheckOverlapBox)(rngId, u, srcEnt, srcDir, nullptr);
                        }

                        if (inRng)
                        {
                            ++matched;
                            if (!needCnt && !assignBb) return true;
                        }
                    }
                }

                if (assignBb && SObjReadable(bb) && SObjReadable(assignKey) && g_fnBbAssignFloat)
                    ((BbAssignFn)g_fnBbAssignFloat)(bb, assignKey, (float)matched, nullptr);
                if (!needCnt) return matched > 0;
                int64_t lhsFp = (int64_t)matched << 32;
                int64_t rhsFp = 0;
                void *cntKey = *(void **)((const char *)self + 0x38);
                if (SObjReadable(bb) && SObjReadable(cntKey) && g_fnBbGetFpDefault)
                    rhsFp = ((BbGetFpFn)g_fnBbGetFpDefault)(bb, cntKey, 0, false, nullptr);
                int condType = *(const int *)((const char *)self + 0x30);
                if (g_fnMathCompareFp) return ((CmpFpFn)g_fnMathCompareFp)(lhsFp, rhsFp, condType, nullptr);
                return matched > 0;
            }
        }
    }
    return orig(self, bb, sourceType, snapshot, mi);
}

// BuffToEnemyTileListener（如塔露拉天赋2足迹灼烧等地面监听地块）：同步 _targetValidator(+0x20) 并镜像作用于地块上敌对阵营干员
static int SyncTileListenerOwnerFac(void *self)
{
    if (!SObjReadable(self) || !g_fnTileLstGetOwner) return 0;
    typedef void *(*GetOwnerFn)(void *, void *);
    void *owner = ((GetOwnerFn)g_fnTileLstGetOwner)(self, nullptr);
    if (!SObjReadable(owner) || !SInherits(owner, g_kChar)) return 0;
    int fac = g_duelOn ? GetUnitDuelFaction(owner) : 0;
    void *validator = *(void **)((const char *)self + 0x20); // _targetValidator
    if (SObjReadable(validator))
        SyncTargetOptionsForDuel((char *)validator + 0x18, EntitySide(owner) == 2 ? 2 : 1, fac);
    return fac;
}

static void DetourTileLstOnCasted(void *self, void *tile, int times, void *mi)
{
    typedef void (*Fn)(void *, void *, int, void *);
    typedef void (*BuffEnFn)(void *, void *, void *, bool, void *);
    typedef void (*EnterFn)(void *, void *, void *);
    Fn orig = (Fn)g_origTileLstOnCasted;
    int oFac = SyncTileListenerOwnerFac(self);
    if (orig) orig(self, tile, times, mi);
    if (g_duelOn && g_duelPhase == 1 && oFac > 0 && SObjReadable(tile) && g_mTileGetChar)
    {
        void *ch = ir::Invoke(g_mTileGetChar, tile, nullptr);
        if (SObjReadable(ch) && IsEntityAlive(ch) && SInherits(ch, g_kChar))
        {
            int tFac = GetUnitDuelFaction(ch);
            if (tFac > 0 && tFac != oFac)
            {
                void *castBuffs = *(void **)((const char *)self + 0x28); // _buffsWhenCasted
                if (SObjReadable(castBuffs) && g_fnTileLstBuffToEnemy)
                    ((BuffEnFn)g_fnTileLstBuffToEnemy)(self, castBuffs, ch, false, nullptr);
                if (g_fnTileLstBuffOnEnter)
                    ((EnterFn)g_fnTileLstBuffOnEnter)(self, ch, nullptr);
            }
        }
    }
}

static void DetourTileLstOnRefresh(void *self, void *tile, void *mi)
{
    typedef void (*Fn)(void *, void *, void *);
    typedef void (*EnterFn)(void *, void *, void *);
    Fn orig = (Fn)g_origTileLstOnRefresh;
    int oFac = SyncTileListenerOwnerFac(self);
    if (orig) orig(self, tile, mi);
    if (g_duelOn && g_duelPhase == 1 && oFac > 0 && SObjReadable(tile) && g_mTileGetChar && g_fnTileLstBuffOnEnter)
    {
        void *ch = ir::Invoke(g_mTileGetChar, tile, nullptr);
        if (SObjReadable(ch) && IsEntityAlive(ch) && SInherits(ch, g_kChar))
        {
            int tFac = GetUnitDuelFaction(ch);
            if (tFac > 0 && tFac != oFac)
                ((EnterFn)g_fnTileLstBuffOnEnter)(self, ch, nullptr);
        }
    }
}

static void DetourTileLstOnEnter(void *self, void *entity, void *mi)
{
    typedef void (*Fn)(void *, void *, void *);
    typedef void (*EnterFn)(void *, void *, void *);
    Fn orig = (Fn)g_origTileLstOnEnter;
    int oFac = SyncTileListenerOwnerFac(self);
    if (orig) orig(self, entity, mi);
    if (g_duelOn && g_duelPhase == 1 && oFac > 0 && SObjReadable(entity) && SInherits(entity, g_kChar) && g_fnTileLstBuffOnEnter)
    {
        int tFac = GetUnitDuelFaction(entity);
        if (tFac > 0 && tFac != oFac)
            ((EnterFn)g_fnTileLstBuffOnEnter)(self, entity, nullptr);
    }
}

static void DetourTileLstOnLeave(void *self, void *entity, void *mi)
{
    typedef void (*Fn)(void *, void *, void *);
    typedef void (*ClearFn)(void *, void *, void *);
    typedef void (*BuffEnFn)(void *, void *, void *, bool, void *);
    Fn orig = (Fn)g_origTileLstOnLeave;
    int oFac = SyncTileListenerOwnerFac(self);
    if (orig) orig(self, entity, mi);
    if (g_duelOn && oFac > 0 && SObjReadable(entity) && SInherits(entity, g_kChar))
    {
        int tFac = GetUnitDuelFaction(entity);
        if (tFac > 0 && tFac != oFac)
        {
            if (*(const unsigned char *)((const char *)self + 0x42) != 0 && g_fnTileLstClearEnter)
                ((ClearFn)g_fnTileLstClearEnter)(self, entity, nullptr);
            void *leaveBuffs = *(void **)((const char *)self + 0x38); // _buffsWhenEnemyLeave
            if (SObjReadable(leaveBuffs) && g_fnTileLstBuffToEnemy)
                ((BuffEnFn)g_fnTileLstBuffToEnemy)(self, leaveBuffs, entity, false, nullptr);
        }
    }
}

static void DetourGbOnTick(void *self, int64_t deltaFp, void *mi)
{
    typedef void (*Fn)(void *, int64_t, void *);
    typedef int (*GetMaskFn)(int, void *);
    Fn orig = (Fn)g_origGbOnTick;
    if (SObjReadable(self) && g_fnGetLayerMask)
    {
        char *opt = (char *)self + 0xE0; // GlobalBuff.m_options
        uint32_t srcUid = *(const uint32_t *)(opt + 0x58); // m_sourceSnapshot.Key
        if (srcUid)
        {
            void *src = FindCharByUidFast(srcUid);
            int fac = 0;
            if (g_duelOn)
            {
                fac = GetDuelFactionByUid(srcUid);
                if (fac == 0 && src) fac = GetUnitDuelFaction(src);
            }
            if (fac > 0 || (src && SInherits(src, g_kChar)))
            {
                SyncTargetOptionsForDuel(opt, (src && EntitySide(src) == 2) ? 2 : 1, fac);
                int sideMask = *(const int *)(opt + 0x54);
                int wantLayer = ((GetMaskFn)g_fnGetLayerMask)(sideMask, nullptr);
                if (*(const int *)((const char *)self + 0xB8) != wantLayer)
                    *(int *)((char *)self + 0xB8) = wantLayer;
            }
        }
    }
    if (orig) orig(self, deltaFp, mi);
}

static void DetourAdvProjReset(void *self, void *owner, void *ability, void *validator, void *mi)
{
    typedef void (*Fn)(void *, void *, void *, void *, void *);
    Fn orig = (Fn)g_origAdvProjReset;
    // 交由 _ValidateProjectile 按实时阵营精确判定，避免部署先后顺序导致失效或误伤同阵营
    if (orig) orig(self, owner, ability, validator, mi);
}

static bool DetourAdvProjValidate(void *self, void *projectile, void *mi)
{
    typedef bool (*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origAdvProjValidate;
    if (!orig) return false;
    if (g_duelOn && SObjReadable(self) && SObjReadable(projectile))
    {
        void *owner = *(void **)((const char *)self + 0x30); // TargetSelector.m_owner
        int ownerFac = (SObjReadable(owner) && SInherits(owner, g_kChar)) ? GetUnitDuelFaction(owner) : 0;
        void *src = GetProjectileSourceEnt(projectile);
        int srcFac = (SObjReadable(src) && SInherits(src, g_kChar)) ? GetUnitDuelFaction(src) : 0;

        if (ownerFac > 0)
        {
            if (g_duelPhase == 0) return false;
            if (srcFac == 0) return false;
            int wantSide = *(const int *)((const char *)self + 0xC0); // _targetSide: 1=ALLY, 2=ENEMY, 3=ALL
            if (wantSide == 2 && srcFac == ownerFac) return false;
            if (wantSide == 1 && srcFac != ownerFac) return false;
            if (wantSide < 1 || wantSide > 3) return false;

            int oldMask = *(const int *)((const char *)self + 0xC4);
            *(int *)((char *)self + 0xC4) = *(const int *)((const char *)projectile + 0x1C);
            bool ok = orig(self, projectile, mi);
            *(int *)((char *)self + 0xC4) = oldMask;
            if (ok && wantSide == 2 && srcFac != ownerFac)
                EnsureDuelProjAdjustable(projectile);
            return ok;
        }
        else if (srcFac > 0)
        {
            return false;
        }
    }
    return orig(self, projectile, mi);
}

static int DetourSpawnMultiSide(void *self, int sourceType, void *mi)
{
    typedef int (*Fn)(void *, int, void *);
    Fn orig = (Fn)g_origSpawnMultiSide;
    if (g_duelOn && sourceType == 2 && SObjReadable(self) && *(const unsigned char *)((const char *)self + 0x51) != 0)
    {
        int st = *(const int *)((const char *)self + 0x54);
        if (st >= 1 && st <= 3) return 2;
    }
    return orig ? orig(self, sourceType, mi) : 0;
}

static int DetourSpawnTileSide(void *self, int sourceType, void *mi)
{
    typedef int (*Fn)(void *, int, void *);
    Fn orig = (Fn)g_origSpawnTileSide;
    if (g_duelOn && sourceType == 2 && SObjReadable(self) && *(const unsigned char *)((const char *)self + 0x39) != 0)
    {
        int st = *(const int *)((const char *)self + 0x3C);
        if (st >= 1 && st <= 3) return 2;
    }
    return orig ? orig(self, sourceType, mi) : 0;
}

static SbDuelCardEntry *FindDuelCardEntry(uint32_t cardUid);
static void SetDuelCardEntry(uint32_t cardUid, int faction, const SbDuelUnitStats *st);
static void SyncDuelCardStatsForUnit(void *u);
static SbDuelUnitStats *FindDuelStats(uint32_t uid);
static SbDuelUnitStats *EnsureUnitOrigStats(void *ent);
static void ApplyUnitStatsNow(void *ent, SbDuelUnitStats *st, float fallbackHpMul, bool forceHpFill);

static bool IsTileLowlandSafe(void *t)
{
    if (g_mTileIsLowland)
    {
        Il2CppObject *r = ir::Invoke(g_mTileIsLowland, t, nullptr);
        if (r && ir::Api().il2cpp_object_unbox)
        {
            const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
            return p && *p != 0;
        }
    }
    if (g_mTileGetH)
    {
        Il2CppObject *r = ir::Invoke(g_mTileGetH, t, nullptr);
        if (r && ir::Api().il2cpp_object_unbox)
        {
            const int *p = (const int *)ir::Api().il2cpp_object_unbox(r);
            return p ? (*p == 0) : true;
        }
    }
    return true;
}

static int DetourWangSortCmp(void *self, void *tileA, void *tileB, void *mi)
{
    typedef int (*Fn)(void *, void *, void *, void *);
    Fn orig = (Fn)g_origWangSortCmp;
    if (g_duelOn && SObjReadable(self) && SObjReadable(tileA) && SObjReadable(tileB) && g_mTileGetChar)
    {
        void *owner = *(void **)((const char *)self + 0x30);
        int sFac = (SObjReadable(owner) && SInherits(owner, g_kChar)) ? GetUnitDuelFaction(owner) : 0;
        if (sFac > 0)
        {
            bool lowA = IsTileLowlandSafe(tileA);
            bool lowB = IsTileLowlandSafe(tileB);
            if (lowA == lowB)
            {
                auto hasHostileChar = [&](void *t) -> bool {
                    void *ch = ir::Invoke(g_mTileGetChar, t, nullptr);
                    if (!SObjReadable(ch) || !IsEntityAlive(ch) || !SInherits(ch, g_kChar)) return false;
                    int tFac = GetUnitDuelFaction(ch);
                    return (tFac > 0 && tFac != sFac);
                };
                bool hA = hasHostileChar(tileA);
                bool hB = hasHostileChar(tileB);
                if (hA != hB) return hA ? -1 : 1;
            }
        }
    }
    return orig ? orig(self, tileA, tileB, mi) : 0;
}

static bool DetourTargetVerify(char *selfOpt, void *target, bool checkExtraProf, void *mi)
{
    typedef bool (*Fn)(char *, void *, bool, void *);
    Fn orig = (Fn)g_origTargetVerify;
    if (selfOpt && SObjReadable(target))
    {
        bool rej = false;
        VerifyDuelTargetCommon(selfOpt, target, &rej);
        if (rej) return false;
    }
    return orig ? orig(selfOpt, target, checkExtraProf, mi) : false;
}

static bool DetourTargetVerifyPs(char *selfOpt, void *target, bool checkExtraProf, void *mi)
{
    typedef bool (*Fn)(char *, void *, bool, void *);
    Fn orig = (Fn)g_origTargetVerifyPs;
    if (selfOpt && SObjReadable(target))
    {
        bool rej = false;
        VerifyDuelTargetCommon(selfOpt, target, &rej);
        if (rej) return false;
    }
    return orig ? orig(selfOpt, target, checkExtraProf, mi) : false;
}

static bool DetourTargetVerifyNoSide(char *selfOpt, void *target, bool checkExtraProf, void *mi)
{
    typedef bool (*Fn)(char *, void *, bool, void *);
    Fn orig = (Fn)g_origTargetVerifyNoSide;
    if (selfOpt && SObjReadable(target))
    {
        bool rej = false;
        VerifyDuelTargetCommon(selfOpt, target, &rej);
        if (rej) return false;
    }
    return orig ? orig(selfOpt, target, checkExtraProf, mi) : false;
}

static bool DetourTargetVerifyAdv(char *selfOpt, void *target, bool checkExtraProf, void *mi)
{
    typedef bool (*Fn)(char *, void *, bool, void *);
    Fn orig = (Fn)g_origTargetVerifyAdv;
    int srcFac = 0, tgtFac = 0;
    if (selfOpt && SObjReadable(target))
    {
        bool rej = false;
        VerifyDuelTargetCommon(selfOpt, target, &rej, nullptr, &srcFac, &tgtFac);
        if (rej) return false;
    }
    if (!orig) return false;
    if (g_duelOn && tgtFac > 0 && SObjReadable(target) &&
        ((srcFac > 0 && srcFac != tgtFac) || (srcFac == 0 && *(const int *)(selfOpt + 0x48) == 1 && g_duelPhase == 1)))
    {
        int tSide = *(const int *)((const char *)target + 0x1C);
        int savedSrcSide = *(const int *)(selfOpt + 0x48);
        unsigned char chkUnit = *(const unsigned char *)(selfOpt + 0x30); // TargetOptions.checkUnitType
        int savedUnitMask = *(const int *)(selfOpt + 0x34);               // TargetOptions.unitTypeMask (CHARACTER=1, ENEMY=2, TOKEN=4)
        unsigned char savedIgnMot = *(const unsigned char *)(selfOpt + 0x10); // TargetOptions.ignoreMotionMode
        bool bypassMotFree = (savedIgnMot == 0 && (*(const int *)(selfOpt + 0x04) & 2) != 0 && IsDuelUnitAirborne(target));
        *(int *)(selfOpt + 0x48) = (tSide == 1) ? 2 : 1; // 让 _VerifyAdvanced 对跨阵营单位执行敌对隐匿/迷彩/不可选中判定
        if (chkUnit != 0 && (savedUnitMask & 2) != 0 && (savedUnitMask & 1) == 0)
            *(int *)(selfOpt + 0x34) = savedUnitMask | 5; // 敌方专用 UnitTypeMask.ENEMY 同步放行敌对阵营干员与召唤物
        if (bypassMotFree)
            *(unsigned char *)(selfOpt + 0x10) = 1; // 对空技能/高台干员打起飞干员时，不再因自身 motionMode=WALK 被 MOTION_TARGET_FREE 误拦
        bool ok = orig(selfOpt, target, checkExtraProf, mi);
        *(int *)(selfOpt + 0x48) = savedSrcSide;
        if (chkUnit != 0) *(int *)(selfOpt + 0x34) = savedUnitMask;
        if (bypassMotFree) *(unsigned char *)(selfOpt + 0x10) = savedIgnMot;
        return ok;
    }
    return orig(selfOpt, target, checkExtraProf, mi);
}

static bool DetourMoveLikeRespawn(void *self, void *newTile, int newDir, void **outChar,
                                  bool spawnManually, int side, bool ignoreAdvMask, bool forceSpawn, void *mi)
{
    typedef bool (*Fn)(void *, void *, int, void **, bool, int, bool, bool, void *);
    Fn orig = (Fn)g_origMoveLikeRespawn;
    int prevFac = g_respawnInheritFac;
    uint32_t prevSrc = g_respawnSrcUid;
    SbDuelUnitStats prevStats = g_respawnInheritStats;

    int fac = (SObjReadable(self) && SInherits(self, g_kChar)) ? GetUnitDuelFaction(self) : 0;
    if (fac > 0)
    {
        g_respawnInheritFac = fac;
        g_respawnSrcUid = EntityUid(self);
        SbDuelUnitStats *st = FindDuelStats(g_respawnSrcUid);
        if (st && st->hasOrig) g_respawnInheritStats = *st;
        else g_respawnInheritStats.hasOrig = 0;
    }
    else
    {
        g_respawnInheritFac = 0;
        g_respawnSrcUid = 0;
        g_respawnInheritStats.hasOrig = 0;
    }

    bool ok = orig ? orig(self, newTile, newDir, outChar, spawnManually, side, ignoreAdvMask, forceSpawn, mi) : false;

    g_respawnInheritFac = prevFac;
    g_respawnSrcUid = prevSrc;
    g_respawnInheritStats = prevStats;
    return ok;
}

static void DetourUnitOnBorn(void *self, void *mi)
{
    typedef void (*Fn)(void *, void *);
    Fn orig = (Fn)g_origUnitOnBorn;

    // 在原生 Unit.OnBorn 执行前提前注册继承阵营，确保部署即触发的技能/天赋/召唤物
    // （如焰狐龙梓兰 S2“部署后立即释放一次”、予愿安洁莉娜 S1、维什戴尔、异德、麒麟夜刀等）以正确阵营初始化与索敌
    int preFac = 0;
    int preSrcKind = 0; // 1=deploy, 2=respawn, 3=card, 4=token
    bool isChar = SObjReadable(self) && SInherits(self, g_kChar);
    bool isTok = isChar ? IsTokenUnit(self) : false;
    uint32_t preUid = isChar ? EntityUid(self) : 0;
    if (isChar && preUid != 0)
    {
        ClearUnitDuelState(preUid);
        if (!isTok)
        {
            void *cd = *(void **)((const char *)self + g_offCharData);
            uint32_t cardUid = SObjReadable(cd) ? *(const uint32_t *)((const char *)cd + 0x6C) : 0;
            if (g_deployInheritFac > 0 && g_deployInheritFac <= 4)
            {
                preFac = g_deployInheritFac;
                preSrcKind = 1;
            }
            else if (g_respawnInheritFac > 0)
            {
                preFac = g_respawnInheritFac;
                preSrcKind = 2;
            }
            else if (g_duelOn && g_duelPhase == 1 && cardUid != 0)
            {
                SbDuelCardEntry *ce = FindDuelCardEntry(cardUid);
                if (ce && ce->faction > 0)
                {
                    preFac = ce->faction;
                    preSrcKind = 3;
                }
            }
        }
        else
        {
            void *host = FindTokenHost(self);
            int hFac = SObjReadable(host) ? GetUnitDuelFaction(host) : 0;
            if (hFac > 0)
            {
                preFac = hFac;
                preSrcKind = 4;
            }
        }
        if (preFac > 0)
            SetUnitDuelFaction(self, preFac, 1);
    }

    if (orig) orig(self, mi);
    if (!isChar) return;

    uint32_t uid = EntityUid(self);
    if (preUid == 0 && uid != 0) ClearUnitDuelState(uid);

    int fac = preFac;
    bool customStatsApplied = false;
    if (!isTok)
    {
        void *cd = *(void **)((const char *)self + g_offCharData);
        uint32_t cardUid = SObjReadable(cd) ? *(const uint32_t *)((const char *)cd + 0x6C) : 0;
        if (preSrcKind == 1 || (fac == 0 && g_deployInheritFac > 0 && g_deployInheritFac <= 4))
        {
            if (fac == 0) { fac = g_deployInheritFac; SetUnitDuelFaction(self, fac, 1); }
        }
        else if (preSrcKind == 2 || (fac == 0 && g_respawnInheritFac > 0))
        {
            if (fac == 0) { fac = g_respawnInheritFac; SetUnitDuelFaction(self, fac, 1); }
            if (g_respawnInheritStats.hasOrig)
            {
                SbDuelUnitStats *ns = EnsureUnitOrigStats(self);
                if (ns)
                {
                    ns->hasHp  = g_respawnInheritStats.hasHp;  ns->hp  = g_respawnInheritStats.hp;
                    ns->hasAtk = g_respawnInheritStats.hasAtk; ns->atk = g_respawnInheritStats.atk;
                    ns->hasDef = g_respawnInheritStats.hasDef; ns->def = g_respawnInheritStats.def;
                    ns->hasRes = g_respawnInheritStats.hasRes; ns->res = g_respawnInheritStats.res;
                    ApplyUnitStatsNow(self, ns, g_duelHpMul, true);
                    SyncDuelCardStatsForUnit(self);
                    customStatsApplied = true;
                }
            }
            Log("[sb] 技能重生继承阵营%d uid=%u -> src=%u", fac, uid, g_respawnSrcUid);
        }
        else if (g_duelOn && cardUid != 0)
        {
            if (g_duelPhase == 1)
            {
                SbDuelCardEntry *ce = FindDuelCardEntry(cardUid);
                if (ce && ce->faction > 0)
                {
                    if (fac == 0) { fac = ce->faction; SetUnitDuelFaction(self, fac, 1); }
                    if (ce->stats.hasOrig)
                    {
                        SbDuelUnitStats *ns = EnsureUnitOrigStats(self);
                        if (ns)
                        {
                            ns->hasHp  = ce->stats.hasHp;  ns->hp  = ce->stats.hp;
                            ns->hasAtk = ce->stats.hasAtk; ns->atk = ce->stats.atk;
                            ns->hasDef = ce->stats.hasDef; ns->def = ce->stats.def;
                            ns->hasRes = ce->stats.hasRes; ns->res = ce->stats.res;
                            ApplyUnitStatsNow(self, ns, g_duelHpMul, true);
                            SyncDuelCardStatsForUnit(self);
                            customStatsApplied = true;
                        }
                    }
                    Log("[sb] 技能再部署继承阵营%d uid=%u cardUid=%u", fac, uid, cardUid);
                }
            }
            else if (g_duelPhase == 0)
            {
                SetDuelCardEntry(cardUid, 0, nullptr);
            }
        }
    }
    else
    {
        void *host = FindTokenHost(self);
        int hFac = SObjReadable(host) ? GetUnitDuelFaction(host) : 0;
        if (hFac > 0)
        {
            if (fac == 0) { SetUnitDuelFaction(self, hFac, 1); fac = hFac; }
            Log("[sb] 召唤物出生继承阵营%d uid=%u -> host=%u", hFac, uid, EntityUid(host));
        }
    }
    if (fac == 0 && EntitySide(self) == 1)
    {
        // 对象池复用曾切成红方的干员时，BObject.PreInit 不会重置 Unity GameObject.layer，必须同步回蓝方物理层
        SyncEntityLayerToSide(self, 1);
    }

    if (g_duelOn && fac > 0)
    {
        if (g_duelPhase == 0) ApplyDuelPrepBuff(self, true);
        else if (!customStatsApplied) ApplyDuelHpAndSp(self, g_duelHpMul, -1);
    }
    InterlockedExchange(&g_hpBarForceRefresh, 1);
}

alignas(16) static const float kDuelFacRgba[5][4] = {
    { 0.22f, 0.74f, 0.97f, 1.0f }, // 0: 未参战（由原版 SetHpSliderFillColorBySide 恢复蓝条）
    { 0.96f, 0.25f, 0.35f, 1.0f }, // 1: 阵营1 红
    { 0.98f, 0.60f, 0.05f, 1.0f }, // 2: 阵营2 橙
    { 0.13f, 0.84f, 0.48f, 1.0f }, // 3: 阵营3 绿
    { 0.73f, 0.38f, 0.98f, 1.0f }, // 4: 阵营4 紫
};

static SbHpBarColorSlot *FindOrAddHpBarSlot(void *slider)
{
    for (int i = 0; i < g_hpBarSlotN; ++i)
        if (g_hpBarSlots[i].slider == slider) return &g_hpBarSlots[i];
    if (g_hpBarSlotN < 64)
    {
        SbHpBarColorSlot *s = &g_hpBarSlots[g_hpBarSlotN++];
        s->slider = slider;
        s->lastFac = 0;
        return s;
    }
    g_hpBarSlots[0].slider = slider;
    g_hpBarSlots[0].lastFac = -1;
    return &g_hpBarSlots[0];
}

static void DetourCharHpSetColor(void *self, void *mi)
{
    typedef void (*Fn)(void *, void *);
    typedef void (*SetFillFn)(void *, const float *, void *);
    Fn orig = (Fn)g_origCharHpSetColor;
    if (orig) orig(self, mi);
    if (!SObjReadable(self) || !g_fnSliderSetFillColor) return;
    void *ch = *(void **)((const char *)self + 0x48);
    int fac = (g_duelOn && SObjReadable(ch) && SInherits(ch, g_kChar)) ? GetUnitDuelFaction(ch) : 0;
    SbHpBarColorSlot *slot = FindOrAddHpBarSlot(self);
    slot->lastFac = fac;
    if (fac >= 1 && fac <= 4)
        ((SetFillFn)g_fnSliderSetFillColor)(self, kDuelFacRgba[fac], nullptr);
}

static void DetourCharHpUpdate(void *self, void *mi)
{
    typedef void (*Fn)(void *, void *);
    typedef void (*SetFillFn)(void *, const float *, void *);
    Fn orig = (Fn)g_origCharHpUpdate;
    if (orig) orig(self, mi);
    if (!SObjReadable(self) || !g_fnSliderSetFillColor) return;
    if (InterlockedExchange(&g_hpBarForceRefresh, 0) != 0)
    {
        for (int i = 0; i < g_hpBarSlotN; ++i) g_hpBarSlots[i].lastFac = -1;
    }
    void *ch = *(void **)((const char *)self + 0x48);
    int fac = (g_duelOn && SObjReadable(ch) && SInherits(ch, g_kChar)) ? GetUnitDuelFaction(ch) : 0;
    SbHpBarColorSlot *slot = FindOrAddHpBarSlot(self);
    if (slot->lastFac != fac)
    {
        slot->lastFac = fac;
        if (fac >= 1 && fac <= 4)
            ((SetFillFn)g_fnSliderSetFillColor)(self, kDuelFacRgba[fac], nullptr);
        else if (g_origCharHpSetColor)
            ((Fn)g_origCharHpSetColor)(self, nullptr);
    }
}

// ---------------------------------------------------------------- Buff / 剥离 / 木桩 执行器
static void EnsureBuffBuilderClasses()
{
    Il2CppApi &api = ir::Api();
    if (!g_kBuffData)    g_kBuffData    = SFindClass("Torappu.BuffData", "Torappu", "BuffData");
    if (!g_kAttrModData) g_kAttrModData = SFindClass("Torappu.AttributeModifierData", "Torappu", "AttributeModifierData");
    if (!g_kAttrMod)     g_kAttrMod     = SFindClass("Torappu.AttributeModifierData.AttributeModifier", nullptr, "AttributeModifier");
    if (!g_kBuffData || !g_kAttrModData) return;

    if (!g_mBuffDataCtor)    g_mBuffDataCtor    = ir::ClassMethod(g_kBuffData, ".ctor", 0);
    if (!g_mAttrModDataCtor) g_mAttrModDataCtor = ir::ClassMethod(g_kAttrModData, ".ctor", 0);
    if (g_kAttrMod && !g_mAttrModCtor) g_mAttrModCtor = ir::ClassMethod(g_kAttrMod, ".ctor", 0);

    if (!g_kListFlag && api.il2cpp_field_get_type && api.il2cpp_class_from_type)
    {
        FieldInfo *ff = ArkReflectFindField(g_kAttrModData, "abnormalFlags", nullptr);
        if (ff)
        {
            g_kListFlag = api.il2cpp_class_from_type(api.il2cpp_field_get_type(ff));
            if (g_kListFlag)
            {
                g_mListFlagCtor = ir::ClassMethod(g_kListFlag, ".ctor", 0);
                g_mListFlagAdd  = ir::ClassMethod(g_kListFlag, "Add", 1);
            }
        }
        FieldInfo *fc = ArkReflectFindField(g_kAttrModData, "abnormalCombos", nullptr);
        if (fc)
        {
            g_kListCombo = api.il2cpp_class_from_type(api.il2cpp_field_get_type(fc));
            if (g_kListCombo)
            {
                g_mListComboCtor = ir::ClassMethod(g_kListCombo, ".ctor", 0);
                g_mListComboAdd  = ir::ClassMethod(g_kListCombo, "Add", 1);
            }
        }
    }
    if (!g_kAttrMod && api.il2cpp_field_get_type && api.il2cpp_class_from_type && api.il2cpp_class_get_element_class)
    {
        FieldInfo *fa = ArkReflectFindField(g_kAttrModData, "attributeModifiers", nullptr);
        if (fa)
        {
            Il2CppClass *ak = api.il2cpp_class_from_type(api.il2cpp_field_get_type(fa));
            if (ak)
            {
                g_kAttrMod = api.il2cpp_class_get_element_class(ak);
                if (g_kAttrMod) g_mAttrModCtor = ir::ClassMethod(g_kAttrMod, ".ctor", 0);
            }
        }
    }
}

static void *MakeFlagList(const int *vals, int count)
{
    Il2CppApi &api = ir::Api();
    if (!g_kListFlag || !g_mListFlagCtor || !g_mListFlagAdd || !api.il2cpp_object_new || count <= 0) return nullptr;
    Il2CppObject *lst = api.il2cpp_object_new(g_kListFlag);
    if (!lst) return nullptr;
    ir::Invoke(g_mListFlagCtor, lst, nullptr);
    for (int i = 0; i < count; ++i)
    {
        int v = vals[i];
        void *a[1] = { &v };
        ir::Invoke(g_mListFlagAdd, lst, a);
    }
    return lst;
}

static void *MakeComboList(const int *vals, int count)
{
    Il2CppApi &api = ir::Api();
    if (!g_kListCombo || !g_mListComboCtor || !g_mListComboAdd || !api.il2cpp_object_new || count <= 0) return nullptr;
    Il2CppObject *lst = api.il2cpp_object_new(g_kListCombo);
    if (!lst) return nullptr;
    ir::Invoke(g_mListComboCtor, lst, nullptr);
    for (int i = 0; i < count; ++i)
    {
        int v = vals[i];
        void *a[1] = { &v };
        ir::Invoke(g_mListComboAdd, lst, a);
    }
    return lst;
}

static void InjectCustomBuff(void *ent, const char *keyStr, const int *flags, int flagN,
                             const int *immunes, int immN, const int *combos, int comboN,
                             const int *comboImmunes, int cImmN,
                             int attrType, int formulaItem, float attrVal, float durSec)
{
    if (!SObjReadable(ent) || !g_mAddBuff) return;
    EnsureBuffBuilderClasses();
    Il2CppApi &api = ir::Api();
    if (!g_kBuffData || !g_kAttrModData || !api.il2cpp_object_new) return;

    Il2CppObject *bd = api.il2cpp_object_new(g_kBuffData);
    Il2CppObject *am = api.il2cpp_object_new(g_kAttrModData);
    if (!bd || !am) return;
    if (g_mBuffDataCtor)    ir::Invoke(g_mBuffDataCtor, bd, nullptr);
    if (g_mAttrModDataCtor) ir::Invoke(g_mAttrModDataCtor, am, nullptr);

    void *lf = MakeFlagList(flags, flagN);
    void *li = MakeFlagList(immunes, immN);
    void *lc = MakeComboList(combos, comboN);
    void *lci = MakeComboList(comboImmunes, cImmN);
    memcpy((char *)am + 0x10, &lf, sizeof(void *));
    memcpy((char *)am + 0x18, &li, sizeof(void *));
    memcpy((char *)am + 0x28, &lc, sizeof(void *));
    memcpy((char *)am + 0x30, &lci, sizeof(void *));

    if (attrType >= 0 && g_kAttrMod && g_mAttrModCtor && api.il2cpp_array_new)
    {
        Il2CppObject *modObj = api.il2cpp_object_new(g_kAttrMod);
        if (modObj)
        {
            ir::Invoke(g_mAttrModCtor, modObj, nullptr);
            memcpy((char *)modObj + 0x10, &attrType, 4);
            memcpy((char *)modObj + 0x14, &formulaItem, 4);
            memcpy((char *)modObj + 0x18, &attrVal, 4);
            _Il2CppArray *arr = api.il2cpp_array_new(g_kAttrMod, 1);
            if (arr)
            {
                void **slot = (void **)((const char *)arr + 0x20);
                slot[0] = modObj;
                void *ap = arr;
                memcpy((char *)am + 0x38, &ap, sizeof(void *));
            }
        }
    }

    void *amPtr = am;
    memcpy((char *)bd + 0x10, &amPtr, sizeof(void *)); // BuffData.attributes
    Il2CppString *ks = SNewStr(keyStr);
    memcpy((char *)bd + 0x18, &ks, sizeof(void *));    // BuffData.buffKey
    unsigned char fZero = 0;
    memcpy((char *)bd + 0x20, &fZero, 1);              // loadFromDB = false
    memcpy((char *)bd + 0x38, &fZero, 1);              // disableOverride = false
    memcpy((char *)bd + 0x40, &ks, sizeof(void *));    // overrideKey
    int one = 1;
    memcpy((char *)bd + 0x48, &one, 4);                // overrideType = UNIQUE/REFRESH
    unsigned char lifeType = (durSec > 0.01f) ? 1 : 2; // LIMITED=1, INFINITY=2
    memcpy((char *)bd + 0x78, &lifeType, 1);
    float lt = (durSec > 0.01f) ? durSec : 99999.0f;
    memcpy((char *)bd + 0x90, &lt, 4);                 // lifeTime

    void *args[7] = { bd, ent, nullptr, nullptr, nullptr, nullptr, nullptr };
    ir::Invoke(g_mAddBuff, ent, args);
}

static bool HasBuffKeyOn(void *ent, const char *exactKey)
{
    if (!SObjReadable(ent) || !exactKey || !exactKey[0]) return false;
    void *bc = *(void **)((const char *)ent + g_offEntBuffCon);
    if (!SObjReadable(bc)) return false;
    void *dbl = *(void **)((const char *)bc + 0x18);
    if (!SObjReadable(dbl)) return false;
    void *lst = *(void **)((const char *)dbl + 0x10);
    if (!SObjReadable(lst)) return false;
    void *arr = *(void **)((const char *)lst + 0x10);
    int sz = *(const int *)((const char *)lst + 0x18);
    if (!SObjReadable(arr) || sz <= 0) return false;
    const char *base = (const char *)arr + 0x20;
    for (int i = 0; i < sz && i < 256; ++i)
    {
        void *bObj = *(void **)(base + (size_t)i * 16);
        if (!SObjReadable(bObj)) continue;
        Il2CppString *bk = *(Il2CppString **)((const char *)bObj + 0x208);
        char key[48] = { 0 };
        SCsToUtf8(bk, key, sizeof(key));
        if (strcmp(key, exactKey) == 0) return true;
    }
    return false;
}

static void RemoveBuffByKeyOn(void *ent, const char *keyStr, bool exact)
{
    if (!SObjReadable(ent) || !g_mRemoveBuff || !keyStr || !keyStr[0]) return;
    void *bc = *(void **)((const char *)ent + g_offEntBuffCon);
    if (!SObjReadable(bc)) return;
    void *dbl = *(void **)((const char *)bc + 0x18);
    if (!SObjReadable(dbl)) return;
    void *lst = *(void **)((const char *)dbl + 0x10);
    if (!SObjReadable(lst)) return;

    void *arr = *(void **)((const char *)lst + 0x10);
    int sz = *(const int *)((const char *)lst + 0x18);
    if (!SObjReadable(arr) || sz <= 0) return;

    uint32_t rmUids[32];
    int rmN = 0;
    const size_t klen = strlen(keyStr);
    const char *base = (const char *)arr + 0x20;
    for (int i = 0; i < sz && i < 256 && rmN < 32; ++i)
    {
        void *bObj = *(void **)(base + (size_t)i * 16);
        if (!SObjReadable(bObj)) continue;
        Il2CppString *bk = *(Il2CppString **)((const char *)bObj + 0x208);
        char key[48] = { 0 };
        SCsToUtf8(bk, key, sizeof(key));
        bool hit = exact ? (strcmp(key, keyStr) == 0) : (strncmp(key, keyStr, klen) == 0);
        if (hit)
        {
            uint32_t buid = *(const uint32_t *)((const char *)bObj + 0x218);
            if (buid) rmUids[rmN++] = buid;
        }
    }
    for (int i = 0; i < rmN; ++i)
    {
        uint32_t u = rmUids[i];
        void *a[1] = { &u };
        ir::Invoke(g_mRemoveBuff, ent, a);
    }
}

// 遍历当前 BattleController 的 UnorderedArray<Unit>
static int CollectUnits(bool isEnemy, void **out, int cap)
{
    void *bc = SReadSingleton(g_kBc);
    if (!SMonoAlive(bc)) return 0;
    void *um = *(void **)((const char *)bc + g_offBcUnitMgr);
    if (!SObjReadable(um)) return 0;
    void *ua = nullptr;
    if (isEnemy)
    {
        ua = *(void **)((const char *)um + g_offUmTypEnemies);
        if (!SObjReadable(ua)) ua = *(void **)((const char *)um + g_offUmEnemies);
    }
    else
    {
        ua = *(void **)((const char *)um + g_offUmChars);
    }
    if (!SObjReadable(ua)) return 0;
    void *items = *(void **)((const char *)ua + 0x10);
    int   cnt   = *(const int *)((const char *)ua + 0x20);
    if (!SObjReadable(items) || cnt <= 0) return 0;
    void **ptrs = (void **)((const char *)items + 0x20);
    int n = 0;
    for (int i = 0; i < cnt && n < cap; ++i)
    {
        void *u = ptrs[i];
        if (!IsEntityAlive(u)) continue;
        out[n++] = u;
    }
    return n;
}

static int CollectAllChars(void **out, int cap)
{
    void *bc = SReadSingleton(g_kBc);
    if (!SMonoAlive(bc)) return 0;
    void *um = *(void **)((const char *)bc + g_offBcUnitMgr);
    if (!SObjReadable(um)) return 0;
    void *ua = *(void **)((const char *)um + g_offUmTypChars);
    if (!SObjReadable(ua)) ua = *(void **)((const char *)um + g_offUmChars);
    if (!SObjReadable(ua)) return 0;
    void *items = *(void **)((const char *)ua + 0x10);
    int   cnt   = *(const int *)((const char *)ua + 0x20);
    if (!SObjReadable(items) || cnt <= 0) return 0;
    void **ptrs = (void **)((const char *)items + 0x20);
    int n = 0;
    for (int i = 0; i < cnt && n < cap; ++i)
    {
        void *u = ptrs[i];
        if (!IsEntityAlive(u) || !SInherits(u, g_kChar)) continue;
        out[n++] = u;
    }
    return n;
}

static void *FindUnitByUid(uint32_t uid)
{
    if (!uid) return nullptr;
    void *buf[96];
    int n = CollectAllChars(buf, 96);
    for (int i = 0; i < n; ++i) if (EntityUid(buf[i]) == uid) return buf[i];
    n = CollectUnits(true, buf, 96);
    for (int i = 0; i < n; ++i) if (EntityUid(buf[i]) == uid) return buf[i];
    return nullptr;
}

// 从当前关卡已预加载敌方字典中挑一个地面目标（免加载瞬刷）
static bool PickStageEnemyKey(char *out, int cap)
{
    if (!out || cap <= 0) return false;
    out[0] = 0;
    void *bc = SReadSingleton(g_kBc);
    if (!SMonoAlive(bc)) return false;
    void *sched = *(void **)((const char *)bc + g_offBcSched);
    if (!SObjReadable(sched)) return false;
    void *dict = *(void **)((const char *)sched + g_offSchedEnemyMap);
    if (!SObjReadable(dict)) return false;

    Il2CppClass *kDict = *(Il2CppClass **)dict;
    size_t offEnt = SFieldOff(kDict, "_entries", 0x18);
    if (offEnt == 0x18) offEnt = SFieldOff(kDict, "entries", 0x18);
    size_t offCnt = SFieldOff(kDict, "_count", 0x20);
    if (offCnt == 0x20) offCnt = SFieldOff(kDict, "count", 0x20);
    void *entries = *(void **)((const char *)dict + offEnt);
    int   count   = *(const int *)((const char *)dict + offCnt);
    if (!SObjReadable(entries) || count <= 0) return false;

    Il2CppApi &api = ir::Api();
    int stride = api.il2cpp_array_element_size ? api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 40;
    if (stride < 24) stride = 40;

    char fallbackKey[64] = { 0 };
    const char *base = (const char *)entries + 0x20;
    for (int i = 0; i < count && i < 256; ++i)
    {
        const char *ent = base + (size_t)i * (size_t)stride;
        int hash = *(const int *)ent;
        if (hash < 0) continue;
        Il2CppString *ks = *(Il2CppString **)(ent + 0x08);
        if (!SObjReadable(ks)) continue;
        char kbuf[64] = { 0 };
        SCsToUtf8(ks, kbuf, sizeof(kbuf));
        if (!kbuf[0]) continue;
        if (!fallbackKey[0]) snprintf(fallbackKey, sizeof(fallbackKey), "%s", kbuf);

        // EnemyItem.data (+0x10) -> LevelData.EnemyData.motion (+0x34): WALK=0
        void *ed = *(void **)(ent + 0x10);
        if (SObjReadable(ed))
        {
            int motion = *(const int *)((const char *)ed + 0x34);
            if (motion == 0)
            {
                snprintf(out, (size_t)cap, "%s", kbuf);
                return true;
            }
        }
    }
    if (fallbackKey[0])
    {
        snprintf(out, (size_t)cap, "%s", fallbackKey);
        return true;
    }
    return false;
}

static bool StageEnemyMapHas(const char *key)
{
    if (!key || !key[0]) return false;
    void *bc = SReadSingleton(g_kBc);
    if (!SMonoAlive(bc)) return false;
    void *sched = *(void **)((const char *)bc + g_offBcSched);
    if (!SObjReadable(sched)) return false;
    void *dict = *(void **)((const char *)sched + g_offSchedEnemyMap);
    if (!SObjReadable(dict)) return false;
    MethodInfo *mHas = SFindMethod(*(Il2CppClass **)dict, "ContainsKey", 1);
    if (!mHas) return false;
    Il2CppString *ks = SNewStr(key);
    if (!ks) return false;
    void *a[1] = { ks };
    Il2CppObject *r = ir::Invoke(mHas, dict, a);
    if (r && ir::Api().il2cpp_object_unbox)
    {
        const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
        return p && *p != 0;
    }
    return false;
}

static bool EnsureEnemyInSchedulerMap(void *sched, const char *key, int *outMotion)
{
    if (outMotion) *outMotion = 0;
    if (!SObjReadable(sched) || !key || !key[0]) return false;
    void *dict = *(void **)((const char *)sched + g_offSchedEnemyMap);
    if (!SObjReadable(dict)) return false;

    Il2CppString *ks = SNewStr(key);
    if (!ks) return false;
    Il2CppClass *kDict = *(Il2CppClass **)dict;
    MethodInfo *mHas = SFindMethod(kDict, "ContainsKey", 1);
    auto containsKey = [&]() -> bool {
        if (!mHas) return false;
        void *a[1] = { ks };
        Il2CppObject *r = ir::Invoke(mHas, dict, a);
        if (r && ir::Api().il2cpp_object_unbox)
        {
            const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
            return p && *p != 0;
        }
        return false;
    };

    if (containsKey())
    {
        if (outMotion)
        {
            for (int i = 0; i < g_stageEnemyN; ++i)
            {
                if (strcmp(g_stageEnemies[i].key, key) == 0) { *outMotion = g_stageEnemies[i].motion; break; }
            }
        }
        return true;
    }

    void *db = SReadSingleton(g_kEnemyDb);
    if (!SObjReadable(db) || !g_mEnemyDbTryGet)
    {
        Log("[sb] EnemyDB 不可用 (db=%p try=%p)", db, (void *)g_mEnemyDbTryGet);
        return false;
    }

    void *ed = nullptr;
    for (int lvl = 0; lvl <= 5 && !SObjReadable(ed); ++lvl)
    {
        int L = lvl;
        void *outv = nullptr;
        void *a[3] = { ks, &L, &outv };
        Il2CppObject *r = ir::Invoke(g_mEnemyDbTryGet, db, a);
        bool ok = false;
        if (r && ir::Api().il2cpp_object_unbox)
        {
            const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
            ok = p && *p != 0;
        }
        if (ok && SObjReadable(outv)) ed = outv;
    }
    if (!SObjReadable(ed))
    {
        Log("[sb] EnemyDB 未找到 %s", key);
        return false;
    }
    if (outMotion) *outMotion = *(const int *)((const char *)ed + 0x34);

    void *hb = nullptr;
    if (g_kEnemyHbDb)
    {
        MethodInfo *mHbData = SFindMethod(g_kEnemyHbDb, "get_data", 0);
        Il2CppObject *grp = mHbData ? ir::Invoke(mHbData, nullptr, nullptr) : nullptr;
        if (!SObjReadable(grp))
        {
            void *hbInst = SReadSingleton(g_kEnemyHbDb);
            MethodInfo *mInst = SObjReadable(hbInst) ? SFindMethod(*(Il2CppClass **)hbInst, "get_instData", 0) : nullptr;
            if (mInst) grp = ir::Invoke(mInst, hbInst, nullptr);
        }
        if (SObjReadable(grp))
        {
            void *hbDict = *(void **)((const char *)grp + 0x18);
            if (SObjReadable(hbDict))
            {
                MethodInfo *mTryHb = SFindMethod(*(Il2CppClass **)hbDict, "TryGetValue", 2);
                void *hbOut = nullptr;
                void *ha[2] = { ks, &hbOut };
                Il2CppObject *hr = mTryHb ? ir::Invoke(mTryHb, hbDict, ha) : nullptr;
                if (hr && ir::Api().il2cpp_object_unbox)
                {
                    const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(hr);
                    if (p && *p != 0 && SObjReadable(hbOut)) hb = hbOut;
                }
            }
        }
    }

    struct SbEnemyItemVal { void *data; void *handbook; float delayToBorn; int pad; };
    SbEnemyItemVal val = { ed, hb, 0.0f, 0 };
    MethodInfo *mSet = SFindMethod(kDict, "set_Item", 2);
    if (!mSet) mSet = SFindMethod(kDict, "Add", 2);
    if (!mSet)
    {
        Log("[sb] m_enemyMap 无 set_Item/Add 方法");
        return false;
    }
    void *sa[2] = { ks, &val };
    ir::Invoke(mSet, dict, sa);
    const bool regOk = containsKey();
    Log("[sb] 跨关注册敌人 %s -> ed=%p hb=%p ok=%d", key, ed, hb, regOk ? 1 : 0);
    return regOk;
}

static void ApplyTilePosition(void *e, void *map, int row, int col)
{
    if (!SObjReadable(e)) return;
    struct { int row, col; } gp = { row, col };
    if (g_mSetGridPos)
    {
        void *pa[1] = { &gp };
        ir::Invoke(g_mSetGridPos, e, pa);
    }
    if (SObjReadable(map) && g_mMapTryWorldPos && ir::Api().il2cpp_object_unbox)
    {
        struct { float x, y, z; } v3 = { 0.0f, 0.0f, 0.0f };
        void *wa[2] = { &gp, &v3 };
        Il2CppObject *wr = ir::Invoke(g_mMapTryWorldPos, map, wa);
        const unsigned char *ok = wr ? (const unsigned char *)ir::Api().il2cpp_object_unbox(wr) : nullptr;
        MethodInfo *mFP = g_mEnemyForcePos ? g_mEnemyForcePos : SFindMethod(*(Il2CppClass **)e, "ForceSetPositionByWorldCoords", 1);
        if (ok && *ok && mFP)
        {
            struct { float x, y; } v2 = { v3.x, v3.y };
            void *ua[1] = { &v2 };
            ir::Invoke(mFP, e, ua);
        }
    }
    if (g_mSetGridPos)
    {
        void *pa[1] = { &gp };
        ir::Invoke(g_mSetGridPos, e, pa);
    }
}

static void ApplyEnemyDirection(void *e, int dir)
{
    if (!SObjReadable(e) || dir < 0 || dir > 3) return;
    static const float kDirVec[4][2] = {
        {  0.0f,  1.0f }, // 0: UP
        {  1.0f,  0.0f }, // 1: RIGHT
        {  0.0f, -1.0f }, // 2: DOWN
        { -1.0f,  0.0f }  // 3: LEFT
    };
    struct Vec2Val { float x, y; };
    Vec2Val v2 = { kDirVec[dir][0], kDirVec[dir][1] };
    if (g_mEnemySetDir)
    {
        bool bTrue = true;
        void *da[2] = { &v2, &bTrue };
        ir::Invoke(g_mEnemySetDir, e, da);
    }
    if (g_mEntitySetDir)
    {
        int d = dir;
        void *ea[1] = { &d };
        ir::Invoke(g_mEntitySetDir, e, ea);
    }
    else
    {
        *(int *)((char *)e + g_offEntDir) = dir;
    }
}

static void ConfigureSpawnedDummy(void *e, void *map, const SbDummyReq &req, bool usedCustomRoute)
{
    if (!SObjReadable(e)) return;
    if (usedCustomRoute)
    {
        if (g_mSetGridPos)
        {
            struct { int row, col; } gp = { req.row, req.col };
            void *pa[1] = { &gp };
            ir::Invoke(g_mSetGridPos, e, pa);
        }
    }
    else
    {
        ApplyTilePosition(e, map, req.row, req.col);
    }

    const bool origStats = (strcmp(req.action, "spawn_orig") == 0);
    double dummyHp = (double)req.hp;
    int dummyDef = req.def, dummyRes = req.res;

    void *attr = *(void **)((const char *)e + g_offEntAttr);
    if (origStats)
    {
        if (SObjReadable(attr) && g_mAttrOverwriteRaw)
        {
            auto ow = [&](int at, double val, unsigned char ref) {
                int64_t fp = (int64_t)(val * SB_FP_ONE);
                void *a[3] = { &at, &fp, &ref };
                ir::Invoke(g_mAttrOverwriteRaw, attr, a);
            };
            ow(1 /*ATK*/,        0.0, 0);
            ow(6 /*MOVE_SPEED*/, 0.0, 1);
        }
        dummyHp = (double)(*(const int64_t *)((const char *)e + g_offEntHp)) / SB_FP_ONE;
        if (g_mGetMaxHp)
        {
            Il2CppObject *r = ir::Invoke(g_mGetMaxHp, e, nullptr);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                if (vp && *vp > 0) dummyHp = (double)(*vp) / SB_FP_ONE;
            }
        }
        if (SObjReadable(attr) && g_mAttrGetVal)
        {
            auto readAttr = [&](int at) -> int {
                int a = at;
                void *pa[1] = { &a };
                Il2CppObject *r = ir::Invoke(g_mAttrGetVal, attr, pa);
                if (r && ir::Api().il2cpp_object_unbox)
                {
                    const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                    if (vp) return (int)((double)(*vp) / SB_FP_ONE);
                }
                return 0;
            };
            dummyDef = readAttr(2);
            dummyRes = readAttr(3);
        }
    }
    else
    {
        if (SObjReadable(attr) && g_mAttrOverwriteRaw)
        {
            auto ow = [&](int at, double val, unsigned char ref) {
                int64_t fp = (int64_t)(val * SB_FP_ONE);
                void *a[3] = { &at, &fp, &ref };
                ir::Invoke(g_mAttrOverwriteRaw, attr, a);
            };
            ow(0  /*MAX_HP*/,           (double)req.hp, 0);
            ow(1  /*ATK*/,              0.0, 0);
            ow(2  /*DEF*/,              (double)req.def, 0);
            ow(3  /*MAGIC_RESISTANCE*/, (double)req.res, 0);
            ow(6  /*MOVE_SPEED*/,       0.0, 0);
            ow(23 /*MASS_LEVEL*/,       (double)req.weight, 1);
        }

        if (g_mSetHpDirectly)
        {
            int64_t hpFp = (int64_t)((double)req.hp * SB_FP_ONE);
            void *ha[1] = { &hpFp };
            ir::Invoke(g_mSetHpDirectly, e, ha);
        }
    }

    // 注入固定木桩机制 Buff（不可移动 + 缴械 + 沉默 + 免推拉）
    int f[6] = { 15 /*UNMOVABLE*/, 13 /*DISARMED*/, 18 /*FORCE_DISARMED*/, 14 /*SILENCED*/, 8 /*UNBALANCE_IMMUNE*/, 6 /*UNDEADABLE*/ };
    InjectCustomBuff(e, "ark_mod_dummy_anchor", f, req.lockHp ? 6 : 5, nullptr, 0, nullptr, 0, nullptr, 0, -1, 0, 0, 0.0f);
    ApplyEnemyDirection(e, req.dir);

    uint32_t uid = EntityUid(e);
    for (int i = 0; i < SB_MAX_DUMMIES; ++i)
    {
        if (!g_dummies[i].active)
        {
            g_dummies[i].uid = uid;
            g_dummies[i].hp = dummyHp > 0.0 ? dummyHp : (double)req.hp;
            g_dummies[i].lockHp = req.lockHp;
            g_dummies[i].dir = req.dir;
            g_dummies[i].active = 1;
            break;
        }
    }
    char msg[144];
    if (origStats)
        snprintf(msg, sizeof(msg), "已在 (%d,%d) 放置原版数值木桩 · HP=%.0f 防=%d 抗=%d", req.row, req.col, dummyHp, dummyDef, dummyRes);
    else
        snprintf(msg, sizeof(msg), "已在 (%d,%d) 放置木桩 · HP=%d 防=%d 抗=%d", req.row, req.col, req.hp, req.def, req.res);
    SetSbMsg(msg);
    Log("[sb] %s uid=%u", msg, uid);
}

static Il2CppObject *BuildCustomRoute(void *sched, int startR, int startC, int motion, bool waitForever, int *outEndR, int *outEndC)
{
    Il2CppApi &api = ir::Api();
    if (!SObjReadable(sched) || !g_mGenRoute || !g_kRouteData || !g_kCpData ||
        !api.il2cpp_object_new || !api.il2cpp_array_new)
        return nullptr;

    int endR = (startR == 0) ? 1 : 0;
    int endC = (startC == 0) ? 1 : 0;
    SbLock();
    if (g_mapW > 0 && g_mapH > 0)
    {
        const unsigned char wantKind = waitForever ? 1 : 2; // 1=红门出怪口, 2=蓝门保护点
        bool foundKind = false;
        int bestDist = -1;
        for (int r = 0; r < g_mapH; ++r)
        {
            for (int c = 0; c < g_mapW; ++c)
            {
                if (r == startR && c == startC) continue;
                const SbTileSnap &t = g_tiles[r * g_mapW + c];
                if (t.kind == wantKind)
                {
                    endR = r; endC = c; foundKind = true;
                    break;
                }
                int d = (r > startR ? r - startR : startR - r) + (c > startC ? c - startC : startC - c);
                if (d > bestDist) { bestDist = d; endR = r; endC = c; }
            }
            if (foundKind) break;
        }
    }
    SbUnlock();
    if (outEndR) *outEndR = endR;
    if (outEndC) *outEndC = endC;

    Il2CppObject *rd = api.il2cpp_object_new(g_kRouteData);
    if (!rd) return nullptr;
    if (g_mRouteDataCtor) ir::Invoke(g_mRouteDataCtor, rd, nullptr);

    struct GridPosVal { int row, col; };
    struct Vec2Val { float x, y; };
    GridPosVal gpStart = { startR, startC };
    GridPosVal gpEnd   = { endR, endC };
    Vec2Val zeroV2     = { 0.0f, 0.0f };

    *(int *)((char *)rd + 0x10) = motion;
    memcpy((char *)rd + 0x14, &gpStart, sizeof(gpStart));
    memcpy((char *)rd + 0x1C, &gpEnd, sizeof(gpEnd));
    memcpy((char *)rd + 0x24, &zeroV2, sizeof(zeroV2));
    memcpy((char *)rd + 0x2C, &zeroV2, sizeof(zeroV2));
    memset((char *)rd + 0x40, 0, 4);

    void *cpArr = nullptr;
    if (waitForever)
    {
        Il2CppObject *cp = api.il2cpp_object_new(g_kCpData);
        if (!cp) return nullptr;
        if (g_mCpDataCtor) ir::Invoke(g_mCpDataCtor, cp, nullptr);
        *(int *)((char *)cp + 0x10)   = 1;          // CheckpointType.WAIT_FOR_SECONDS
        *(float *)((char *)cp + 0x14) = 999999.0f;  // 无限原地等待，禁止前往 endPosition
        memcpy((char *)cp + 0x18, &gpStart, sizeof(gpStart));
        memcpy((char *)cp + 0x20, &zeroV2, sizeof(zeroV2));
        *((unsigned char *)cp + 0x28) = 0;
        *(float *)((char *)cp + 0x2C) = 0.0f;

        _Il2CppArray *arr = api.il2cpp_array_new(g_kCpData, 1);
        if (!arr) return nullptr;
        ((void **)((char *)arr + 0x20))[0] = cp;
        cpArr = arr;
    }
    else
    {
        cpArr = api.il2cpp_array_new(g_kCpData, 0);
        if (!cpArr) return nullptr;
    }
    *(void **)((char *)rd + 0x38) = cpArr;

    void *ga[1] = { rd };
    Il2CppObject *route = ir::Invoke(g_mGenRoute, sched, ga);
    return SObjReadable(route) ? route : nullptr;
}

static void SpawnDummyDirect(void *sched, const char *key, const SbDummyReq &req)
{
    if (!SObjReadable(sched) || !g_mSpawnWithRoute) return;
    const bool isNormal = (strcmp(req.action, "spawn_normal") == 0);

    int motion = 0;
    if (!EnsureEnemyInSchedulerMap(sched, key, &motion))
    {
        SetSbMsg(isNormal ? "刷怪失败：EnemyDB 中未找到该敌人数据" : "刷木桩失败：EnemyDB 中未找到该敌人数据");
        return;
    }

    void *bc = SReadSingleton(g_kBc);
    void *map = SMonoAlive(bc) ? *(void **)((const char *)bc + g_offBcMap) : nullptr;
    if (SObjReadable(map) && g_mMapGetTile)
    {
        int r = req.row, c = req.col;
        void *ta[2] = { &r, &c };
        void *tile = ir::Invoke(g_mMapGetTile, map, ta);
        if (!SObjReadable(tile))
        {
            SetSbMsg("刷怪失败：指定坐标越界（无有效格子）");
            return;
        }
    }

    int endR = -1, endC = -1;
    bool usedCustomRoute = false;
    Il2CppObject *route = BuildCustomRoute(sched, req.row, req.col, motion, !isNormal, &endR, &endC);
    if (!route) route = BuildCustomRoute(sched, req.row, req.col, 1 /*FLY*/, !isNormal, &endR, &endC);
    if (route) usedCustomRoute = true;

    if (!route && SObjReadable(map))
    {
        void *routesArr = *(void **)((const char *)map + g_offMapRoutes);
        if (SObjReadable(routesArr) && *(const int *)((const char *)routesArr + 0x18) > 0)
        {
            void *r0 = ((void **)((const char *)routesArr + 0x20))[0];
            if (SObjReadable(r0)) route = (Il2CppObject *)r0;
        }
    }
    Log("[sb] 路线构建 custom=%d motion=%d start=(%d,%d) end=(%d,%d) route=%p",
        usedCustomRoute ? 1 : 0, motion, req.row, req.col, endR, endC, (void *)route);
    if (!route)
    {
        SetSbMsg("刷怪失败：无法为该格生成有效路径");
        return;
    }

    Il2CppString *ks = SNewStr(key);
    bool bTrue = true, bFalse = false;
    // dontBlockWave=true, unharmful=false(可被干员索敌), alwaysKilled=false, isSummon=true, managed=false, noBornTween=true
    void *sa[8] = { ks, route, &bTrue, &bFalse, &bFalse, &bTrue, &bFalse, &bTrue };
    Il2CppObject *enemy = ir::Invoke(g_mSpawnWithRoute, sched, sa);
    if (!SObjReadable(enemy))
    {
        Log("[sb] SpawnEnemyWithRoute 失败 key=%s normal=%d row=%d col=%d", key, isNormal ? 1 : 0, req.row, req.col);
        SetSbMsg("刷怪失败：当前关卡禁止生成或缺少资源");
        return;
    }

    if (isNormal)
    {
        if (usedCustomRoute)
        {
            if (g_mSetGridPos)
            {
                struct { int row, col; } gp = { req.row, req.col };
                void *pa[1] = { &gp };
                ir::Invoke(g_mSetGridPos, enemy, pa);
            }
        }
        else
        {
            ApplyTilePosition(enemy, map, req.row, req.col);
        }
        ApplyEnemyDirection(enemy, req.dir);
        char msg[128];
        snprintf(msg, sizeof(msg), "已在 (%d,%d) 刷出原版敌人：%s", req.row, req.col, key);
        SetSbMsg(msg);
        Log("[sb] %s uid=%u", msg, EntityUid(enemy));
        return;
    }
    ConfigureSpawnedDummy(enemy, map, req, usedCustomRoute);
}

static void ExecuteDummyReqOnGameThread(const SbDummyReq &req)
{
    if (!strcmp(req.action, "clear"))
    {
        int cleared = 0;
        for (int i = 0; i < SB_MAX_DUMMIES; ++i)
        {
            if (!g_dummies[i].active) continue;
            void *u = FindUnitByUid(g_dummies[i].uid);
            if (u && g_mSuicide)
            {
                bool bTrue = true;
                void *a[2] = { &bTrue, &bTrue };
                ir::Invoke(g_mSuicide, u, a);
                ++cleared;
            }
            g_dummies[i].active = 0;
        }
        char msg[96];
        snprintf(msg, sizeof(msg), "已清除 %d 个木桩", cleared);
        SetSbMsg(msg);
        return;
    }

    void *bc = SReadSingleton(g_kBc);
    if (!SMonoAlive(bc)) { SetSbMsg("尚未进入战斗"); return; }
    void *sched = *(void **)((const char *)bc + g_offBcSched);
    if (!SObjReadable(sched)) { SetSbMsg("未找到波次调度器"); return; }

    char key[64] = { 0 };
    if (req.enemyKey[0]) snprintf(key, sizeof(key), "%s", req.enemyKey);
    else if (!PickStageEnemyKey(key, sizeof(key))) snprintf(key, sizeof(key), "enemy_1007_slime");

    if (StageEnemyMapHas(key))
    {
        SpawnDummyDirect(sched, key, req);
        return;
    }
    // 当前关卡未预加载：校验资源并异步/同步预加载
    if (!g_mEnemyResPath || (!g_mResLoadAsync && !g_mResLoad)) { SetSbMsg("当前关卡缺预加载句柄"); return; }
    Il2CppString *ks = SNewStr(key);
    void *pa[1] = { ks };
    Il2CppObject *pathObj = ir::Invoke(g_mEnemyResPath, nullptr, pa);
    char path[256] = { 0 };
    SCsToUtf8((Il2CppString *)pathObj, path, sizeof(path));
    if (!path[0]) { SetSbMsg("指定的敌人无战斗模型路径"); return; }
    Il2CppString *ps = SNewStr(path);
    if (g_mResCheckExists && ps)
    {
        void *ca[1] = { ps };
        Il2CppObject *cr = ir::Invoke(g_mResCheckExists, nullptr, ca);
        const unsigned char *cp = (cr && ir::Api().il2cpp_object_unbox) ? (const unsigned char *)ir::Api().il2cpp_object_unbox(cr) : nullptr;
        if (cp && *cp == 0)
        {
            Log("[sb] CheckExists=false path=%s", path);
            SetSbMsg("该敌人无可用战斗模型资源，请换其他敌人");
            return;
        }
    }
    void *la[1] = { ps };
    Il2CppObject *res = (ps && g_mResLoadAsync) ? ir::Invoke(g_mResLoadAsync, nullptr, la) : nullptr;
    if (!SObjReadable(res))
    {
        if (ps && g_mResLoad)
        {
            Il2CppObject *syncObj = ir::Invoke(g_mResLoad, nullptr, la);
            if (SObjReadable(syncObj))
            {
                Log("[sb] LoadAsync 为空，同步 Load(%s) 成功 -> 直接生成", path);
                SpawnDummyDirect(sched, key, req);
                return;
            }
        }
        Log("[sb] 预加载返回空 path=%s async=%p load=%p", path, (void *)g_mResLoadAsync, (void *)g_mResLoad);
        SetSbMsg("敌人模型预加载失败");
        return;
    }

    if (g_pendDummyPin) { ArkGcUnpin(g_pendDummyPin); g_pendDummyPin = 0; }
    g_pendDummyRes = res;
    g_pendDummyPin = ArkGcPin((Il2CppObject *)res);
    g_pendDummyArg = req;
    snprintf(g_pendDummyArg.enemyKey, sizeof(g_pendDummyArg.enemyKey), "%s", key);
    g_pendDummySince = GetTickCount();
    InterlockedExchange(&g_pendDummyActive, 1);
    SetSbMsg("正在预加载敌人模型…");
}

static void PollPendingDummy()
{
    if (!g_pendDummyActive) return;
    if (!SObjReadable(g_pendDummyRes)) { InterlockedExchange(&g_pendDummyActive, 0); return; }
    const unsigned long now = GetTickCount();
    if (now - g_pendDummySince > 15000)
    {
        InterlockedExchange(&g_pendDummyActive, 0);
        SetSbMsg("木桩模型预加载超时");
        return;
    }
    if (now - g_pendDummySince < 120) return;
    unsigned char loaded = *(const unsigned char *)((const char *)g_pendDummyRes + 0x30);
    if (!loaded)
    {
        MethodInfo *mDone = ir::ClassMethod(*(Il2CppClass **)g_pendDummyRes, "get_isDone", 0);
        if (mDone)
        {
            Il2CppObject *r = ir::Invoke(mDone, g_pendDummyRes, nullptr);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
                loaded = (p && *p) ? 1 : 0;
            }
        }
    }
    if (!loaded) return;

    InterlockedExchange(&g_pendDummyActive, 0);
    if (g_pendDummyPin) { ArkGcUnpin(g_pendDummyPin); g_pendDummyPin = 0; }
    g_pendDummyRes = nullptr;

    void *bc = SReadSingleton(g_kBc);
    void *sched = SMonoAlive(bc) ? *(void **)((const char *)bc + g_offBcSched) : nullptr;
    if (SObjReadable(sched)) SpawnDummyDirect(sched, g_pendDummyArg.enemyKey, g_pendDummyArg);
}

static void MaintainDummiesAndPersist()
{
    static int s_lastTick = -1;
    int cur = (int)g_tickCounter;
    if (cur == s_lastTick || (cur % 12) != 0) return;
    s_lastTick = cur;

    for (int i = 0; i < SB_MAX_DUMMIES; ++i)
    {
        if (!g_dummies[i].active) continue;
        void *u = FindUnitByUid(g_dummies[i].uid);
        if (!u) { g_dummies[i].active = 0; continue; }
        if (g_dummies[i].lockHp)
        {
            double curHp = (double)(*(const int64_t *)((const char *)u + g_offEntHp)) / SB_FP_ONE;
            if (curHp < g_dummies[i].hp * 0.55 && g_mSetHpDirectly)
            {
                int64_t nfp = (int64_t)(g_dummies[i].hp * SB_FP_ONE);
                void *ha[1] = { &nfp };
                ir::Invoke(g_mSetHpDirectly, u, ha);
            }
        }
        if (g_dummies[i].dir >= 0 && g_dummies[i].dir <= 3)
            ApplyEnemyDirection(u, g_dummies[i].dir);
    }
}

// ---------------------------------------------------------------- 斗蛐蛐模式（干员 vs 干员）
static bool HasInUnorderedArray(void *ua, void *target)
{
    if (!SObjReadable(ua) || !target) return false;
    void *items = *(void **)((const char *)ua + 0x10);
    int   cnt   = *(const int *)((const char *)ua + 0x20);
    if (!SObjReadable(items) || cnt <= 0) return false;
    void **ptrs = (void **)((const char *)items + 0x20);
    for (int i = 0; i < cnt; ++i)
        if (ptrs[i] == target) return true;
    return false;
}

static bool UnboxBoolVal(Il2CppObject *r)
{
    if (!r || !ir::Api().il2cpp_object_unbox) return false;
    const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
    return p && *p != 0;
}

static bool IsTokenUnit(void *u)
{
    if (!SObjReadable(u) || !SInherits(u, g_kChar)) return false;
    if (g_mIsToken && UnboxBoolVal(ir::Invoke(g_mIsToken, u, nullptr))) return true;
    void *cd = *(void **)((const char *)u + g_offCharData);
    return SObjReadable(cd) && (*(const unsigned char *)((const char *)cd + 0x90) != 0);
}

static void *FindTokenHost(void *tok)
{
    if (!SObjReadable(tok) || !SInherits(tok, g_kChar)) return nullptr;
    if (g_mCharFetchHost)
    {
        Il2CppObject *h = ir::Invoke(g_mCharFetchHost, tok, nullptr);
        if (SObjReadable(h) && SInherits(h, g_kChar) && (void *)h != tok) return h;
    }
    void *tokCd = *(void **)((const char *)tok + g_offCharData);
    if (!SObjReadable(tokCd)) return nullptr;

    uint32_t hostUniq = *(const uint32_t *)((const char *)tokCd + 0xA0); // tokenOrHostUniqueId
    Il2CppString *hkStr = *(Il2CppString **)((const char *)tokCd + 0x98); // tokenOrHostKey
    char hkey[48] = { 0 };
    if (SObjReadable(hkStr)) SCsToUtf8(hkStr, hkey, sizeof(hkey));

    void *chars[96];
    int cn = CollectAllChars(chars, 96);
    if (hostUniq != 0)
    {
        for (int i = 0; i < cn; ++i)
        {
            void *c = chars[i];
            if (!c || c == tok) continue;
            void *cd = *(void **)((const char *)c + g_offCharData);
            if (SObjReadable(cd) && *(const uint32_t *)((const char *)cd + 0x6C) == hostUniq)
                return c;
        }
    }
    if (hkey[0])
    {
        void *fallback = nullptr;
        for (int i = 0; i < cn; ++i)
        {
            void *c = chars[i];
            if (!c || c == tok || IsTokenUnit(c)) continue;
            void *cd = *(void **)((const char *)c + g_offCharData);
            if (!SObjReadable(cd)) continue;
            char cid[48] = { 0 };
            SCsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), cid, sizeof(cid));
            if (strcmp(cid, hkey) == 0)
            {
                if (GetDuelFactionByUid(EntityUid(c)) > 0) return c;
                if (!fallback) fallback = c;
            }
        }
        return fallback;
    }
    return nullptr;
}

static void SyncEntityLayerToSide(void *ent, int side)
{
    if (!SObjReadable(ent)) return;
    if (*(const int *)((const char *)ent + 0x1C) != side)
        *(int *)((char *)ent + 0x1C) = side;
    if (g_mEntityUpdateSideAndLayer)
    {
        int s = side;
        void *a[1] = { &s };
        ir::Invoke(g_mEntityUpdateSideAndLayer, ent, a);
    }
}

static SbDuelEntry *FindDuelEntryByUid(uint32_t uid)
{
    if (!uid) return nullptr;
    for (int i = 0; i < g_duelEntryN; ++i)
        if (g_duelEntries[i].uid == uid) return &g_duelEntries[i];
    return nullptr;
}

static void SetDuelEntryUid(uint32_t uid, int faction)
{
    if (!uid) return;
    for (int i = 0; i < g_duelEntryN; ++i)
    {
        if (g_duelEntries[i].uid == uid)
        {
            if (faction <= 0) g_duelEntries[i] = g_duelEntries[--g_duelEntryN];
            else g_duelEntries[i].faction = faction;
            return;
        }
    }
    if (faction > 0 && g_duelEntryN < SB_MAX_UIDS)
    {
        g_duelEntries[g_duelEntryN].uid = uid;
        g_duelEntries[g_duelEntryN].faction = faction;
        ++g_duelEntryN;
    }
}

static int GetDuelFactionByUid(uint32_t uid)
{
    SbDuelEntry *e = FindDuelEntryByUid(uid);
    return (e && e->faction > 0) ? e->faction : 0;
}

static int GetUnitDuelFaction(void *u)
{
    if (!SObjReadable(u) || !SInherits(u, g_kChar)) return 0;
    uint32_t uid = EntityUid(u);
    SbDuelEntry *e = FindDuelEntryByUid(uid);
    if (e && e->faction > 0) return e->faction;
    if (IsTokenUnit(u))
    {
        void *host = FindTokenHost(u);
        if (SObjReadable(host))
        {
            SbDuelEntry *he = FindDuelEntryByUid(EntityUid(host));
            if (he && he->faction > 0) return he->faction;
        }
    }
    return 0;
}

static SbDuelUnitStats *FindDuelStats(uint32_t uid)
{
    if (!uid) return nullptr;
    for (int i = 0; i < g_duelStatsN; ++i)
        if (g_duelStats[i].uid == uid) return &g_duelStats[i];
    return nullptr;
}

static SbDuelUnitStats *EnsureUnitOrigStats(void *ent)
{
    if (!SObjReadable(ent)) return nullptr;
    uint32_t uid = EntityUid(ent);
    if (!uid) return nullptr;
    SbDuelUnitStats *st = FindDuelStats(uid);
    if (!st)
    {
        if (g_duelStatsN >= SB_MAX_UIDS) return nullptr;
        st = &g_duelStats[g_duelStatsN++];
        memset(st, 0, sizeof(*st));
        st->uid = uid;
    }
    if (!st->hasOrig)
    {
        double maxHp = (double)(*(const int64_t *)((const char *)ent + g_offEntHp)) / SB_FP_ONE;
        if (g_mGetMaxHp)
        {
            Il2CppObject *r = ir::Invoke(g_mGetMaxHp, ent, nullptr);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                if (vp && *vp > 0) maxHp = (double)(*vp) / SB_FP_ONE;
            }
        }
        st->origHp = maxHp;

        void *attr = *(void **)((const char *)ent + g_offEntAttr);
        auto readA = [&](int at) -> double {
            if (!SObjReadable(attr) || !g_mAttrGetVal) return 0.0;
            int a = at;
            void *pa[1] = { &a };
            Il2CppObject *r = ir::Invoke(g_mAttrGetVal, attr, pa);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                if (vp) return (double)(*vp) / SB_FP_ONE;
            }
            return 0.0;
        };
        st->origAtk = readA(1);
        st->origDef = readA(2);
        st->origRes = readA(3);
        st->hasOrig = 1;
    }
    return st;
}

static void ClearUnitDuelState(uint32_t uid)
{
    if (!uid) return;
    SetDuelEntryUid(uid, 0);
    for (int i = 0; i < g_duelStatsN; ++i)
    {
        if (g_duelStats[i].uid == uid)
        {
            g_duelStats[i] = g_duelStats[--g_duelStatsN];
            break;
        }
    }
}

static void OverwriteAttrVal(void *ent, int attrType, double val)
{
    if (!SObjReadable(ent) || !g_mAttrOverwriteRaw) return;
    void *attr = *(void **)((const char *)ent + g_offEntAttr);
    if (!SObjReadable(attr)) return;
    int at = attrType;
    int64_t fp = (int64_t)(val * SB_FP_ONE);
    unsigned char ref = 1;
    void *a[3] = { &at, &fp, &ref };
    ir::Invoke(g_mAttrOverwriteRaw, attr, a);
}

static SbDuelCardEntry *FindDuelCardEntry(uint32_t cardUid)
{
    if (!cardUid) return nullptr;
    for (int i = 0; i < g_duelCardEntryN; ++i)
        if (g_duelCardEntries[i].cardUid == cardUid) return &g_duelCardEntries[i];
    return nullptr;
}

static void SetDuelCardEntry(uint32_t cardUid, int faction, const SbDuelUnitStats *st)
{
    if (!cardUid) return;
    for (int i = 0; i < g_duelCardEntryN; ++i)
    {
        if (g_duelCardEntries[i].cardUid == cardUid)
        {
            if (faction <= 0)
            {
                g_duelCardEntries[i] = g_duelCardEntries[--g_duelCardEntryN];
            }
            else
            {
                g_duelCardEntries[i].faction = faction;
                if (st && st->hasOrig) g_duelCardEntries[i].stats = *st;
            }
            return;
        }
    }
    if (faction > 0 && g_duelCardEntryN < SB_MAX_UIDS)
    {
        SbDuelCardEntry &e = g_duelCardEntries[g_duelCardEntryN++];
        memset(&e, 0, sizeof(e));
        e.cardUid = cardUid;
        e.faction = faction;
        if (st && st->hasOrig) e.stats = *st;
    }
}

static void SyncDuelCardStatsForUnit(void *u)
{
    if (!SObjReadable(u) || !SInherits(u, g_kChar) || IsTokenUnit(u)) return;
    void *cd = *(void **)((const char *)u + g_offCharData);
    uint32_t cardUid = SObjReadable(cd) ? *(const uint32_t *)((const char *)cd + 0x6C) : 0;
    if (!cardUid) return;
    SbDuelCardEntry *ce = FindDuelCardEntry(cardUid);
    if (!ce) return;
    SbDuelUnitStats *st = FindDuelStats(EntityUid(u));
    if (st && st->hasOrig) ce->stats = *st;
}

static void SetUnitDuelFaction(void *u, int faction, int depth)
{
    if (!SObjReadable(u) || !SInherits(u, g_kChar)) return;
    if (faction < 0) faction = 0;
    if (faction > 4) faction = 4;

    if (faction > 0 && !g_duelOn)
    {
        InterlockedExchange(&g_duelOn, 1);
        InterlockedExchange(&g_duelPhase, 0);
        InterlockedExchange(&g_wavePaused, 1);
        InterlockedExchange(&g_waveBlockSyncReq, 1);
    }

    uint32_t uid = EntityUid(u);
    SetDuelEntryUid(uid, faction);
    if (!IsTokenUnit(u))
    {
        void *cd = *(void **)((const char *)u + g_offCharData);
        uint32_t cardUid = SObjReadable(cd) ? *(const uint32_t *)((const char *)cd + 0x6C) : 0;
        if (cardUid) SetDuelCardEntry(cardUid, faction, FindDuelStats(uid));
    }

    // 所有干员（含参战阵营1~4）底层始终保持原生蓝方(ALLY=1)，绝不切入 ENEMY(2)，彻底保证技能/天赋/再部署原生运行
    if (EntitySide(u) != 1)
    {
        int allySide = 1;
        MethodInfo *mSw = g_mUnitSwitchSide ? g_mUnitSwitchSide : g_mEntitySwitchSide;
        if (mSw)
        {
            void *sa[1] = { &allySide };
            ir::Invoke(mSw, u, sa);
        }
        void *bc = SReadSingleton(g_kBc);
        void *um = SMonoAlive(bc) ? *(void **)((const char *)bc + g_offBcUnitMgr) : nullptr;
        if (SObjReadable(um) && g_mUmUnreg && g_mUmReg)
        {
            void *ua = *(void **)((const char *)um + g_offUmChars);
            if (!HasInUnorderedArray(ua, u))
            {
                void *uaArgs[1] = { u };
                ir::Invoke(g_mUmUnreg, um, uaArgs);
                ir::Invoke(g_mUmReg, um, uaArgs);
            }
        }
    }
    SyncEntityLayerToSide(u, 1);
    InterlockedExchange(&g_hpBarForceRefresh, 1);
    InterlockedIncrement(&g_duelAuraEpoch);

    if (faction > 0)
    {
        if (g_duelOn && g_duelPhase == 0) ApplyDuelPrepBuff(u, true);
    }
    else
    {
        ApplyDuelPrepBuff(u, false);
    }

    if (depth == 0)
    {
        void *uCd = *(void **)((const char *)u + g_offCharData);
        uint32_t uDataUid = SObjReadable(uCd) ? *(const uint32_t *)((const char *)uCd + 0x6C) : 0;
        void *chars[96];
        int cn = CollectAllChars(chars, 96);
        for (int i = 0; i < cn; ++i)
        {
            void *tok = chars[i];
            if (!tok || tok == u || !IsTokenUnit(tok)) continue;
            bool match = false;
            void *tCd = *(void **)((const char *)tok + g_offCharData);
            if (uDataUid && SObjReadable(tCd) && *(const uint32_t *)((const char *)tCd + 0xA0) == uDataUid)
                match = true;
            if (!match && FindTokenHost(tok) == u)
                match = true;
            if (match) SetUnitDuelFaction(tok, faction, depth + 1);
        }
    }
}

static void ApplyDuelPrepBuff(void *ent, bool enable)
{
    if (!SObjReadable(ent)) return;
    if (enable)
    {
        if (!HasBuffKeyOn(ent, "ark_mod_duel_prep"))
        {
            int f[7] = {
                13 /*DISARMED*/, 18 /*FORCE_DISARMED*/, 14 /*SILENCED*/, 5 /*INVINCIBLE*/,
                20 /*DISABLE_COMBAT*/, 31 /*DISARMED_COMBAT*/, 24 /*SKILL_NOT_ACTIVATABLE*/
            };
            InjectCustomBuff(ent, "ark_mod_duel_prep", f, 7, nullptr, 0, nullptr, 0, nullptr, 0, -1, 0, 0, 0.0f);
        }
    }
    else
    {
        RemoveBuffByKeyOn(ent, "ark_mod_duel_prep", true);
    }
}

static void ApplyUnitStatsNow(void *ent, SbDuelUnitStats *st, float fallbackHpMul, bool forceHpFill)
{
    if (!SObjReadable(ent) || !st || !st->hasOrig) return;

    double targetHp = st->hasHp ? st->hp : (st->origHp * ((fallbackHpMul >= 0.1f) ? (double)fallbackHpMul : 1.0));
    if (targetHp > 0.0)
    {
        OverwriteAttrVal(ent, 0 /*MAX_HP*/, targetHp);
        double maxHp = targetHp;
        if (g_mGetMaxHp)
        {
            Il2CppObject *r = ir::Invoke(g_mGetMaxHp, ent, nullptr);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                if (vp && *vp > 0) maxHp = (double)(*vp) / SB_FP_ONE;
            }
        }
        if (forceHpFill && maxHp > 0.0 && g_mSetHpDirectly)
        {
            int64_t hpFp = (int64_t)(maxHp * SB_FP_ONE);
            void *ha[1] = { &hpFp };
            ir::Invoke(g_mSetHpDirectly, ent, ha);
        }
    }
    if (st->hasAtk) OverwriteAttrVal(ent, 1 /*ATK*/, st->atk);
    if (st->hasDef) OverwriteAttrVal(ent, 2 /*DEF*/, st->def);
    if (st->hasRes) OverwriteAttrVal(ent, 3 /*MAGIC_RESISTANCE*/, st->res);
}

static void ApplyDuelHpAndSp(void *ent, float hpMul, int initSpPct)
{
    if (!SObjReadable(ent)) return;
    RemoveBuffByKeyOn(ent, "ark_mod_duel_hp", true);

    SbDuelUnitStats *st = EnsureUnitOrigStats(ent);
    if (st) ApplyUnitStatsNow(ent, st, hpMul, true);

    if (initSpPct >= 0)
    {
        int maxSp = *(const int *)((const char *)ent + g_offEntMaxSp);
        if (maxSp > 0)
        {
            int64_t spFp = (int64_t)((double)maxSp * (double)initSpPct / 100.0 * SB_FP_ONE);
            if (g_mEntitySetSp)
            {
                void *sa[1] = { &spFp };
                ir::Invoke(g_mEntitySetSp, ent, sa);
            }
            else if (initSpPct > 0 && g_mEntityEnsureMinSp)
            {
                void *sa[1] = { &spFp };
                ir::Invoke(g_mEntityEnsureMinSp, ent, sa);
            }
        }
    }
}

static void RestoreUnitOrigStats(void *ent)
{
    if (!SObjReadable(ent)) return;
    SbDuelUnitStats *st = FindDuelStats(EntityUid(ent));
    if (!st || !st->hasOrig) return;
    st->hasHp = st->hasAtk = st->hasDef = st->hasRes = 0;
    OverwriteAttrVal(ent, 0, st->origHp);
    OverwriteAttrVal(ent, 1, st->origAtk);
    OverwriteAttrVal(ent, 2, st->origDef);
    OverwriteAttrVal(ent, 3, st->origRes);
    if (g_mSetHpDirectly && st->origHp > 0.0)
    {
        int64_t hpFp = (int64_t)(st->origHp * SB_FP_ONE);
        void *ha[1] = { &hpFp };
        ir::Invoke(g_mSetHpDirectly, ent, ha);
    }
}

static void ExecuteDuelCfgReqOnGameThread(const SbDuelCfgReq &req)
{
    bool hpMulChanged = (req.hpMul > 0.0f && req.hpMul != g_duelHpMul);
    if (req.hpMul > 0.0f) g_duelHpMul = req.hpMul;
    if (req.initSpPct >= -1) g_duelInitSpPct = req.initSpPct;
    const bool autoSkChanged = (req.autoSkill >= 0);
    if (autoSkChanged) InterlockedExchange(&g_duelAutoSkill, req.autoSkill & 0x1F);

    if (req.on >= 0)
    {
        const bool turnOn = (req.on != 0);
        InterlockedExchange(&g_duelOn, turnOn ? 1 : 0);
        InterlockedExchange(&g_hpBarForceRefresh, 1);
        if (turnOn)
        {
            InterlockedExchange(&g_wavePaused, 1);
            InterlockedExchange(&g_waveBlockSyncReq, 1);
            if (req.phase >= 0) InterlockedExchange(&g_duelPhase, req.phase ? 1 : 0);
            else InterlockedExchange(&g_duelPhase, 0);

            void *chars[96];
            int cn = CollectAllChars(chars, 96);
            if (g_duelPhase == 0)
            {
                for (int i = 0; i < cn; ++i)
                    if (GetUnitDuelFaction(chars[i]) > 0) ApplyDuelPrepBuff(chars[i], true);
            }
            SetSbMsg("斗蛐蛐模式已开启（底层保持原生蓝方 · 请为干员分配阵营1~4后点「开始对决」）");
        }
        else
        {
            InterlockedExchange(&g_duelPhase, 0);
            void *chars[96];
            int cn = CollectAllChars(chars, 96);
            for (int i = 0; i < cn; ++i)
            {
                RemoveBuffByKeyOn(chars[i], "ark_mod_duel_", false);
                RestoreUnitOrigStats(chars[i]);
                if (EntitySide(chars[i]) == 2 || GetUnitDuelFaction(chars[i]) > 0)
                    SetUnitDuelFaction(chars[i], 0, 1);
            }
            g_duelEntryN = 0;
            g_duelStatsN = 0;
            g_duelCardEntryN = 0;
            memset(g_duelCardEntries, 0, sizeof(g_duelCardEntries));
            memset(g_duelFacAlive, 0, sizeof(g_duelFacAlive));
            InterlockedExchange(&g_hpBarForceRefresh, 1);
            SetSbMsg("已退出斗蛐蛐模式，所有参战干员恢复原版蓝血条与四维");
        }
    }
    else if (req.phase >= 0)
    {
        InterlockedExchange(&g_duelPhase, req.phase ? 1 : 0);
        SetSbMsg(req.phase ? "对决阶段已设为战斗中" : "对决阶段已设为备战停火");
    }
    else if (hpMulChanged && g_duelOn)
    {
        void *chars[96];
        int cn = CollectAllChars(chars, 96);
        for (int i = 0; i < cn; ++i)
        {
            if (GetUnitDuelFaction(chars[i]) > 0)
                ApplyDuelHpAndSp(chars[i], g_duelHpMul, -1);
        }
        char msg[96];
        snprintf(msg, sizeof(msg), "已实时应用参战单位血量倍率 ×%.1f", g_duelHpMul);
        SetSbMsg(msg);
    }
    else if (hpMulChanged)
    {
        char msg[96];
        snprintf(msg, sizeof(msg), "参战血量倍率已设为 ×%.1f（开启斗蛐蛐后生效）", g_duelHpMul);
        SetSbMsg(msg);
    }
    else if (autoSkChanged)
    {
        const LONG m = InterlockedCompareExchange(&g_duelAutoSkill, 0, 0) & 0x1E;
        if (m == 0) SetSbMsg("已关闭所有阵营自动开技");
        else if (m == 0x1E) SetSbMsg("已开启全部阵营（1~4）自动开技");
        else
        {
            char msg[96] = "自动开技托管：";
            bool first = true;
            for (int f = 1; f <= 4; ++f)
            {
                if (!(m & (1L << f))) continue;
                char tmp[16];
                snprintf(tmp, sizeof(tmp), "%s阵营%d", first ? "" : "、", f);
                strncat(msg, tmp, sizeof(msg) - strlen(msg) - 1);
                first = false;
            }
            SetSbMsg(msg);
        }
    }
    else if (req.initSpPct >= -1)
    {
        if (req.initSpPct < 0) SetSbMsg("开打初始技力：保留当前");
        else
        {
            char msg[64];
            snprintf(msg, sizeof(msg), "开打初始技力已设为 %d%%", req.initSpPct);
            SetSbMsg(msg);
        }
    }
    else
    {
        SetSbMsg("斗蛐蛐配置已更新");
    }
}

static bool SbUnitAutoSkGetLocked(uint32_t uid)
{
    if (!uid) return false;
    for (int i = 0; i < g_sbAutoSkillN; ++i)
        if (g_sbAutoSkillUids[i] == uid) return true;
    return false;
}

static bool SbUnitAutoSkGet(uint32_t uid)
{
    if (!uid) return false;
    SbLock();
    bool has = SbUnitAutoSkGetLocked(uid);
    SbUnlock();
    return has;
}

static bool SbUnitAutoSkSet(uint32_t uid, int mode) // 1=on, 0=off, -1=toggle
{
    if (!uid) return false;
    SbLock();
    int idx = -1;
    for (int i = 0; i < g_sbAutoSkillN; ++i)
        if (g_sbAutoSkillUids[i] == uid) { idx = i; break; }
    bool want = (mode < 0) ? (idx < 0) : (mode != 0);
    if (want && idx < 0 && g_sbAutoSkillN < 64)
        g_sbAutoSkillUids[g_sbAutoSkillN++] = uid;
    else if (!want && idx >= 0)
    {
        for (int i = idx; i + 1 < g_sbAutoSkillN; ++i) g_sbAutoSkillUids[i] = g_sbAutoSkillUids[i + 1];
        --g_sbAutoSkillN;
    }
    SbUnlock();
    return want;
}

static bool TryTriggerUnitSkill(void *u, int pSide, char *outReason, int cap)
{
    if (outReason && cap > 0) outReason[0] = 0;
    if (!SObjReadable(u) || !SInherits(u, g_kChar))
    {
        if (outReason) snprintf(outReason, cap, "目标不是有效我方干员");
        return false;
    }
    if (!g_mCharHasSkill || !UnboxBoolVal(ir::Invoke(g_mCharHasSkill, u, nullptr)))
    {
        if (outReason) snprintf(outReason, cap, "该单位无可用主动技能");
        return false;
    }
    if (g_mCharIsInSkill && UnboxBoolVal(ir::Invoke(g_mCharIsInSkill, u, nullptr)))
    {
        if (outReason) snprintf(outReason, cap, "技能正在持续中");
        return false;
    }
    int maxSp = *(const int *)((const char *)u + g_offEntMaxSp);
    void *sk = g_mCharGetSkill ? ir::Invoke(g_mCharGetSkill, u, nullptr) : nullptr;
    if (SObjReadable(sk))
    {
        if (*(const unsigned char *)((const char *)sk + 0x98) != 0 ||
            (g_mSkillIsAffect && UnboxBoolVal(ir::Invoke(g_mSkillIsAffect, sk, nullptr))))
        {
            if (outReason) snprintf(outReason, cap, "技能正在生效中");
            return false;
        }
    }
    int costMinSp = 0;
    unsigned char castNoSp = 0;
    if (SObjReadable(sk))
    {
        costMinSp = *(const int *)((const char *)sk + 0x9C);          // BasicSkill.m_costMinSp（单层充能耗技）
        castNoSp  = *(const unsigned char *)((const char *)sk + 0xA0); // BasicSkill.m_castWithNoSp
    }
    const int needSp = (costMinSp > 0) ? costMinSp : maxSp;

    double sp = 0.0;
    if (g_mGetSp)
    {
        Il2CppObject *spr = ir::Invoke(g_mGetSp, u, nullptr);
        if (spr && ir::Api().il2cpp_object_unbox)
        {
            const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(spr);
            if (vp) sp = (double)(*vp) / SB_FP_ONE;
        }
    }
    if (!castNoSp && needSp > 0 && sp < (double)needSp - 0.05)
    {
        if (outReason) snprintf(outReason, cap, "技力未满 (%.0f/%d)", sp, needSp);
        return false;
    }
    if (SObjReadable(sk) && g_mSkillIsOpTrig)
    {
        int opSide = pSide;
        void *oa[1] = { &opSide };
        if (!UnboxBoolVal(ir::Invoke(g_mSkillIsOpTrig, sk, oa)))
        {
            if (outReason) snprintf(outReason, cap, "当前不满足开技条件（非手动技或条件未达）");
            return false;
        }
    }
    bool triggered = false;
    if (g_mCharOpTrigSkill)
    {
        int opSide = pSide;
        Il2CppString *extra = nullptr;
        void *ta[2] = { &opSide, extra };
        triggered = UnboxBoolVal(ir::Invoke(g_mCharOpTrigSkill, u, ta));
    }
    if (!triggered && g_mCharRemoteTrig)
        triggered = UnboxBoolVal(ir::Invoke(g_mCharRemoteTrig, u, nullptr));
    if (!triggered && outReason)
        snprintf(outReason, cap, "技能未能触发");
    return triggered;
}

static void ExecuteCastSkillReqOnGameThread(const SbCastSkillReq &req)
{
    if (!strcmp(req.action, "auto_clear"))
    {
        SbLock();
        g_sbAutoSkillN = 0;
        memset(g_sbAutoSkillUids, 0, sizeof(g_sbAutoSkillUids));
        SbUnlock();
        SetSbMsg("已清除沙盘全部指定自动开技单位");
        return;
    }

    void *bc = SReadSingleton(g_kBc);
    int pSide = SMonoAlive(bc) ? *(const int *)((const char *)bc + g_offBcPlayerSide) : 0;

    // 全部我方单位操作（全部立即开技 / 全部自动开技）
    if (!strcmp(req.action, "cast_all") || !strcmp(req.action, "auto_all_on"))
    {
        void *chars[96];
        int cn = CollectAllChars(chars, 96);
        int total = 0, trigN = 0;
        const bool isAutoAll = !strcmp(req.action, "auto_all_on");
        for (int i = 0; i < cn; ++i)
        {
            void *u = chars[i];
            if (!SObjReadable(u) || !SInherits(u, g_kChar)) continue;
            if (EntitySide(u) != 1) continue;
            void *cd = *(void **)((const char *)u + g_offCharData);
            if (SObjReadable(cd) && *(const unsigned char *)((const char *)cd + 0x92) != 0) continue; // isHidden
            if (IsTokenUnit(u) && (!g_mCharHasSkill || !UnboxBoolVal(ir::Invoke(g_mCharHasSkill, u, nullptr)))) continue;
            ++total;
            uint32_t uid = EntityUid(u);
            if (isAutoAll) SbUnitAutoSkSet(uid, 1);
            if (TryTriggerUnitSkill(u, pSide, nullptr, 0)) ++trigN;
        }
        char msg[160];
        if (total == 0)
            snprintf(msg, sizeof(msg), "当前场上没有可操作的我方干员");
        else if (isAutoAll)
            snprintf(msg, sizeof(msg), "已对全部 %d 名我方单位开启自动开技（立即触发 %d 名）", total, trigN);
        else
            snprintf(msg, sizeof(msg), "全部开技：已触发 %d / %d 名我方单位", trigN, total);
        SetSbMsg(msg);
        Log("[sb] %s total=%d trig=%d", req.action, total, trigN);
        return;
    }

    // 批量选中单位操作（uids 列表）
    if (req.uidCount > 0)
    {
        int found = 0, trigN = 0, onN = 0;
        const bool isAutoOn  = !strcmp(req.action, "auto_on");
        const bool isAutoOff = !strcmp(req.action, "auto_off");
        const bool isAutoTog = !strcmp(req.action, "auto_toggle");
        for (int i = 0; i < req.uidCount; ++i)
        {
            uint32_t uid = req.uids[i];
            void *u = FindUnitByUid(uid);
            if (!u || !SInherits(u, g_kChar)) continue;
            ++found;
            if (isAutoOn || isAutoOff || isAutoTog)
            {
                int mode = isAutoOn ? 1 : (isAutoOff ? 0 : -1);
                bool on = SbUnitAutoSkSet(uid, mode);
                if (on)
                {
                    ++onN;
                    if (TryTriggerUnitSkill(u, pSide, nullptr, 0)) ++trigN;
                }
            }
            else
            {
                if (TryTriggerUnitSkill(u, pSide, nullptr, 0)) ++trigN;
            }
        }
        char msg[160];
        if (found == 0)
            snprintf(msg, sizeof(msg), "所选单位已离场或无效");
        else if (isAutoOn)
            snprintf(msg, sizeof(msg), "已为选中 %d 名单位开启自动开技（立即触发 %d 名）", onN, trigN);
        else if (isAutoOff)
            snprintf(msg, sizeof(msg), "已关闭选中 %d 名单位的自动开技", found);
        else if (isAutoTog)
            snprintf(msg, sizeof(msg), "已切换选中 %d 名单位自动开技（当前开启 %d 名）", found, onN);
        else
            snprintf(msg, sizeof(msg), "选中开技：已触发 %d / %d 名单位", trigN, found);
        SetSbMsg(msg);
        Log("[sb] 批量%s found=%d trig=%d on=%d", req.action, found, trigN, onN);
        return;
    }

    // 单单位操作
    void *u = FindUnitByUid(req.uid);
    if (!u || !SInherits(u, g_kChar))
    {
        SetSbMsg("开技失败：未找到对应我方干员");
        return;
    }
    char id[48] = { 0 }, nm[64] = { 0 };
    ReadEntityName(u, id, sizeof(id), nm, sizeof(nm), false);
    const char *label = nm[0] ? nm : id;

    if (!strcmp(req.action, "auto_on") || !strcmp(req.action, "auto_off") || !strcmp(req.action, "auto_toggle"))
    {
        int mode = !strcmp(req.action, "auto_on") ? 1 : (!strcmp(req.action, "auto_off") ? 0 : -1);
        bool on = SbUnitAutoSkSet(req.uid, mode);
        if (on)
        {
            char why[64] = { 0 };
            bool nowTrig = TryTriggerUnitSkill(u, pSide, why, sizeof(why));
            char msg[128];
            snprintf(msg, sizeof(msg), "%s 已开启指定自动开技%s", label, nowTrig ? "（已立即释放）" : "");
            SetSbMsg(msg);
        }
        else
        {
            char msg[128];
            snprintf(msg, sizeof(msg), "%s 已关闭指定自动开技", label);
            SetSbMsg(msg);
        }
        Log("[sb] 指定自动开技 uid=%u (%s) -> %d", req.uid, label, on ? 1 : 0);
        return;
    }

    char why[80] = { 0 };
    bool ok = TryTriggerUnitSkill(u, pSide, why, sizeof(why));
    char msg[160];
    if (ok) snprintf(msg, sizeof(msg), "%s 已开启技能", label);
    else    snprintf(msg, sizeof(msg), "%s 无法开技：%s", label, why[0] ? why : "未就绪");
    SetSbMsg(msg);
    Log("[sb] 指定开技 uid=%u (%s) ok=%d (%s)", req.uid, label, ok ? 1 : 0, why);
}

static void ExecuteDuelTeamReqOnGameThread(const SbDuelTeamReq &req)
{
    void *u = FindUnitByUid(req.uid);
    if (!u || !SInherits(u, g_kChar))
    {
        SetSbMsg("划分阵营失败：未找到对应干员");
        return;
    }
    int fac = req.team;
    if (fac < 0) fac = (GetUnitDuelFaction(u) > 0) ? 0 : 1;
    if (fac > 4) fac = 4;

    SetUnitDuelFaction(u, fac, 0);

    static const char *const kFacColNames[5] = { "蓝", "红", "橙", "绿", "紫" };
    char id[48], nm[64];
    ReadEntityName(u, id, sizeof(id), nm, sizeof(nm), false);
    char msg[128];
    if (fac > 0) snprintf(msg, sizeof(msg), "%s 已加入阵营%d（%s血条备战）", nm[0] ? nm : id, fac, kFacColNames[fac]);
    else         snprintf(msg, sizeof(msg), "%s 已退出擂台（未参战蓝血条）", nm[0] ? nm : id);
    SetSbMsg(msg);
    Log("[sb] 阵营设定 uid=%u (%s) -> faction=%d", req.uid, nm[0] ? nm : id, fac);
}

static void ExecuteDuelStatsReqOnGameThread(const SbDuelStatsReq &req)
{
    void *u = FindUnitByUid(req.uid);
    if (!u || !SInherits(u, g_kChar))
    {
        SetSbMsg("修改属性失败：未找到对应干员");
        return;
    }
    char id[48], nm[64];
    ReadEntityName(u, id, sizeof(id), nm, sizeof(nm), false);

    if (req.reset)
    {
        RestoreUnitOrigStats(u);
        if (g_duelOn && GetUnitDuelFaction(u) > 0 && g_duelHpMul > 1.01f)
            ApplyDuelHpAndSp(u, g_duelHpMul, -1);
        SyncDuelCardStatsForUnit(u);
        char msg[128];
        snprintf(msg, sizeof(msg), "%s 已恢复原版四维属性", nm[0] ? nm : id);
        SetSbMsg(msg);
        Log("[sb] 四维重置 uid=%u (%s)", req.uid, nm[0] ? nm : id);
        return;
    }

    SbDuelUnitStats *st = EnsureUnitOrigStats(u);
    if (!st) { SetSbMsg("修改属性失败：缓存已满"); return; }
    if (req.hp  >= 1.0) { st->hasHp  = 1; st->hp  = req.hp; }
    if (req.atk >= 0.0) { st->hasAtk = 1; st->atk = req.atk; }
    if (req.def >= 0.0) { st->hasDef = 1; st->def = req.def; }
    if (req.res >= 0.0) { st->hasRes = 1; st->res = req.res; }

    ApplyUnitStatsNow(u, st, (g_duelOn && GetUnitDuelFaction(u) > 0) ? g_duelHpMul : 1.0f, req.hp >= 1.0);
    SyncDuelCardStatsForUnit(u);

    char msg[160];
    snprintf(msg, sizeof(msg), "已更新 %s 四维（HP=%.0f 攻=%.0f 防=%.0f 抗=%.0f）",
             nm[0] ? nm : id,
             st->hasHp ? st->hp : st->origHp,
             st->hasAtk ? st->atk : st->origAtk,
             st->hasDef ? st->def : st->origDef,
             st->hasRes ? st->res : st->origRes);
    SetSbMsg(msg);
    Log("[sb] %s uid=%u", msg, req.uid);
}

static void ExecuteDuelActReqOnGameThread(const SbDuelActReq &req)
{
    void *chars[96];
    int cn = CollectAllChars(chars, 96);

    if (!strcmp(req.action, "start"))
    {
        if (!g_duelOn)
        {
            InterlockedExchange(&g_duelOn, 1);
            InterlockedExchange(&g_wavePaused, 1);
            InterlockedExchange(&g_waveBlockSyncReq, 1);
        }
        int duelistN = 0;
        for (int i = 0; i < cn; ++i)
            if (GetUnitDuelFaction(chars[i]) > 0) ++duelistN;
        if (duelistN == 0)
        {
            SetSbMsg("请先在下方将至少 2 名干员分到不同参战阵营（1~4）后再点「开始对决」");
            return;
        }

        InterlockedExchange(&g_duelPhase, 1);
        InterlockedIncrement(&g_duelAuraEpoch);
        SbLock();
        g_dpsN = 0;
        memset(g_dps, 0, sizeof(g_dps));
        SbUnlock();
        g_duelAutoCdN = 0;

        for (int i = 0; i < cn; ++i)
        {
            ApplyDuelPrepBuff(chars[i], false);
            if (GetUnitDuelFaction(chars[i]) > 0)
                ApplyDuelHpAndSp(chars[i], g_duelHpMul, g_duelInitSpPct);
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "斗蛐蛐正式开打！血量倍率×%.1f · 参战 %d 单位", g_duelHpMul, duelistN);
        SetSbMsg(msg);
        Log("[sb] %s", msg);
    }
    else if (!strcmp(req.action, "prep"))
    {
        InterlockedExchange(&g_duelPhase, 0);
        InterlockedIncrement(&g_duelAuraEpoch);
        for (int i = 0; i < cn; ++i)
            if (GetUnitDuelFaction(chars[i]) > 0) ApplyDuelPrepBuff(chars[i], true);
        SetSbMsg("已切换为备战停火（可调整阵营或自定义四维）");
    }
    else if (!strcmp(req.action, "heal_reset"))
    {
        SbLock();
        g_dpsN = 0;
        memset(g_dps, 0, sizeof(g_dps));
        SbUnlock();
        g_duelAutoCdN = 0;
        for (int i = 0; i < cn; ++i)
            if (GetUnitDuelFaction(chars[i]) > 0) ApplyDuelHpAndSp(chars[i], g_duelHpMul, g_duelInitSpPct);
        SetSbMsg("已重置参战单位血量、技力与伤害记录");
    }
    else if (!strcmp(req.action, "clear_red"))
    {
        InterlockedExchange(&g_duelPhase, 0);
        int restored = 0;
        for (int i = 0; i < cn; ++i)
        {
            if (GetUnitDuelFaction(chars[i]) > 0 || EntitySide(chars[i]) == 2)
            {
                RemoveBuffByKeyOn(chars[i], "ark_mod_duel_", false);
                RestoreUnitOrigStats(chars[i]);
                SetUnitDuelFaction(chars[i], 0, 1);
                ++restored;
            }
        }
        g_duelEntryN = 0;
        g_duelStatsN = 0;
        g_duelCardEntryN = 0;
        memset(g_duelCardEntries, 0, sizeof(g_duelCardEntries));
        InterlockedExchange(&g_hpBarForceRefresh, 1);
        char msg[96];
        snprintf(msg, sizeof(msg), "已使 %d 个参战单位退赛并恢复原版状态", restored);
        SetSbMsg(msg);
    }
}

static bool DuelAutoCdReady(uint32_t uid, int curTick)
{
    for (int i = 0; i < g_duelAutoCdN; ++i)
    {
        if (g_duelAutoCdUids[i] == uid)
        {
            if (curTick - g_duelAutoCdTick[i] < 15) return false;
            g_duelAutoCdTick[i] = curTick;
            return true;
        }
    }
    if (g_duelAutoCdN < SB_MAX_UIDS)
    {
        g_duelAutoCdUids[g_duelAutoCdN] = uid;
        g_duelAutoCdTick[g_duelAutoCdN] = curTick;
        ++g_duelAutoCdN;
    }
    return true;
}

static bool CanAutoTokSpawn(uint32_t uid, int curTick)
{
    for (int i = 0; i < g_duelTokCdN; ++i)
    {
        if (g_duelTokCdUids[i] == uid)
            return (curTick - g_duelTokCdTick[i] >= 24);
    }
    return true;
}

static void StampAutoTokSpawn(uint32_t uid, int curTick)
{
    for (int i = 0; i < g_duelTokCdN; ++i)
    {
        if (g_duelTokCdUids[i] == uid) { g_duelTokCdTick[i] = curTick; return; }
    }
    if (g_duelTokCdN < SB_MAX_UIDS)
    {
        g_duelTokCdUids[g_duelTokCdN] = uid;
        g_duelTokCdTick[g_duelTokCdN] = curTick;
        ++g_duelTokCdN;
    }
}

static bool ReadGridPosSafe(void *u, int *outR, int *outC)
{
    if (!SObjReadable(u) || !g_mGetGridPos) return false;
    Il2CppObject *g = ir::Invoke(g_mGetGridPos, u, nullptr);
    if (g && ir::Api().il2cpp_object_unbox)
    {
        const int *gp = (const int *)ir::Api().il2cpp_object_unbox(g);
        if (gp) { *outR = gp[0]; *outC = gp[1]; return true; }
    }
    return false;
}

static void AutoDeployDuelTokens(void *bc, int pSide, void **chars, int cn, int curTick)
{
    if (!SMonoAlive(bc) || cn <= 0 || !g_mBcGetDeck || !g_mDeckSpawnCard || !g_mMapGetTile) return;
    void *map = *(void **)((const char *)bc + g_offBcMap);
    if (!SObjReadable(map)) return;

    int w = 0, h = 0;
    if (g_mMapGetWidth && g_mMapGetHeight)
    {
        Il2CppObject *rw = ir::Invoke(g_mMapGetWidth, map, nullptr);
        Il2CppObject *rh = ir::Invoke(g_mMapGetHeight, map, nullptr);
        if (rw && ir::Api().il2cpp_object_unbox) { const int *p = (const int *)ir::Api().il2cpp_object_unbox(rw); if (p) w = *p; }
        if (rh && ir::Api().il2cpp_object_unbox) { const int *p = (const int *)ir::Api().il2cpp_object_unbox(rh); if (p) h = *p; }
    }
    if (w <= 0 || h <= 0)
    {
        void *t2d = *(void **)((const char *)map + g_offMapTiles2d);
        if (SObjReadable(t2d))
        {
            w = *(const int *)((const char *)t2d + 0x18);
            h = *(const int *)((const char *)t2d + 0x1C);
        }
    }
    if (w <= 0 || h <= 0 || w > 32 || h > 32) return;

    void *ga[1] = { &pSide };
    void *deck = ir::Invoke(g_mBcGetDeck, bc, ga);
    if (!SObjReadable(deck)) return;
    void *tokMap = *(void **)((const char *)deck + g_offDeckTokMap);
    if (!SObjReadable(tokMap)) return;

    Il2CppClass *kDict = *(Il2CppClass **)tokMap;
    size_t offEnt = SFieldOff(kDict, "_entries", 0x18);
    if (offEnt == 0x18) offEnt = SFieldOff(kDict, "entries", 0x18);
    size_t offCnt = SFieldOff(kDict, "_count", 0x20);
    if (offCnt == 0x20) offCnt = SFieldOff(kDict, "count", 0x20);
    void *entries = *(void **)((const char *)tokMap + offEnt);
    int   count   = *(const int *)((const char *)tokMap + offCnt);
    if (!SObjReadable(entries) || count <= 0) return;

    Il2CppApi &api = ir::Api();
    int stride = api.il2cpp_array_element_size ? api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 24;
    if (stride < 24) stride = 24;

    struct UnitLoc { void *u; int r; int c; int fac; bool isTok; };
    UnitLoc locs[96];
    int locN = 0;
    for (int i = 0; i < cn && locN < 96; ++i)
    {
        void *u = chars[i];
        if (!IsEntityAlive(u)) continue;
        void *cd = *(void **)((const char *)u + g_offCharData);
        if (SObjReadable(cd) && *(const unsigned char *)((const char *)cd + 0x92) != 0) continue;
        int fac = GetUnitDuelFaction(u);
        if (fac <= 0) continue;
        int ur = 0, uc = 0;
        if (!ReadGridPosSafe(u, &ur, &uc)) continue;
        locs[locN].u = u;
        locs[locN].r = ur;
        locs[locN].c = uc;
        locs[locN].fac = fac;
        locs[locN].isTok = IsTokenUnit(u);
        ++locN;
    }
    if (locN < 2) return;

    const char *base = (const char *)entries + 0x20;
    for (int i = 0; i < count && i < 64; ++i)
    {
        const char *ent = base + (size_t)i * (size_t)stride;
        if (*(const int *)ent < 0) continue; // free entry
        void *tokCard = *(void **)(ent + 0x10);
        if (!SObjReadable(tokCard) || !g_kDeckTokCard || !SInherits(tokCard, g_kDeckTokCard)) continue;
        if (*(const unsigned char *)((const char *)tokCard + 0x131) != 0) continue; // m_isExcludedFromBattle
        if (*(const unsigned char *)((const char *)tokCard + 0x1FE) != 0) continue; // m_notShowInDeck
        if (*(const unsigned char *)((const char *)tokCard + 0x200) != 0) continue; // m_isRallyPoint
        if (*(const unsigned char *)((const char *)tokCard + 0x1EC) == 0) continue; // m_hostIsAlive
        if (*(const int *)((const char *)tokCard + 0x1C0) != 1) continue;           // 必须是 Card.State.READY(1)，排除技能专属/冷却/未就绪卡
        if (g_mTokNotShowInDeck && UnboxBoolVal(ir::Invoke(g_mTokNotShowInDeck, tokCard, nullptr))) continue;
        if (g_mCardIsHidden && UnboxBoolVal(ir::Invoke(g_mCardIsHidden, tokCard, nullptr))) continue;
        if (g_mTokIsHiddenByState && UnboxBoolVal(ir::Invoke(g_mTokIsHiddenByState, tokCard, nullptr))) continue;
        if (g_mCardIsShowInList && !UnboxBoolVal(ir::Invoke(g_mCardIsShowInList, tokCard, nullptr))) continue;
        if (g_mCardIsShow && !UnboxBoolVal(ir::Invoke(g_mCardIsShow, tokCard, nullptr))) continue;
        if (g_mCardIsInHand && !UnboxBoolVal(ir::Invoke(g_mCardIsInHand, tokCard, nullptr))) continue;
        if (g_mCardIsAvailable && !UnboxBoolVal(ir::Invoke(g_mCardIsAvailable, tokCard, nullptr))) continue;

        void *tokData = *(void **)((const char *)tokCard + 0x20); // Card.m_data
        if (!SObjReadable(tokData)) continue;
        if (*(const unsigned char *)((const char *)tokData + 0x92) != 0) continue; // isHidden

        int rem = *(const int *)((const char *)tokCard + 0x18);
        bool isInf = *(const unsigned char *)((const char *)tokCard + 0x1FC) != 0;
        if (!isInf && rem <= 0) continue;
        if (g_mTokIsMaxDeployed && UnboxBoolVal(ir::Invoke(g_mTokIsMaxDeployed, tokCard, nullptr))) continue;
        if (g_mTokReadyNoCost && !UnboxBoolVal(ir::Invoke(g_mTokReadyNoCost, tokCard, nullptr))) continue;

        uint32_t hostUniq = *(const uint32_t *)((const char *)tokData + 0xA0); // tokenOrHostUniqueId
        Il2CppString *hkStr = *(Il2CppString **)((const char *)tokData + 0x98); // tokenOrHostKey
        char hkey[48] = { 0 };
        if (SObjReadable(hkStr)) SCsToUtf8(hkStr, hkey, sizeof(hkey));

        int hostIdx = -1;
        for (int j = 0; j < locN; ++j)
        {
            if (locs[j].isTok) continue;
            void *cd = *(void **)((const char *)locs[j].u + g_offCharData);
            if (!SObjReadable(cd)) continue;
            if (hostUniq != 0 && *(const uint32_t *)((const char *)cd + 0x6C) == hostUniq) { hostIdx = j; break; }
        }
        if (hostIdx < 0 && hkey[0])
        {
            for (int j = 0; j < locN; ++j)
            {
                if (locs[j].isTok) continue;
                void *cd = *(void **)((const char *)locs[j].u + g_offCharData);
                if (!SObjReadable(cd)) continue;
                char cid[48] = { 0 };
                SCsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), cid, sizeof(cid));
                if (strcmp(cid, hkey) == 0) { hostIdx = j; break; }
            }
        }
        if (hostIdx < 0) continue;

        int hostFac = locs[hostIdx].fac;
        if (!DuelAutoSkOn(hostFac)) continue;
        int hostR   = locs[hostIdx].r;
        int hostC   = locs[hostIdx].c;
        uint32_t hostUid = EntityUid(locs[hostIdx].u);
        if (!CanAutoTokSpawn(hostUid, curTick)) continue;

        bool hasNonTokEnemy = false;
        bool hasAnyEnemy = false;
        for (int j = 0; j < locN; ++j)
        {
            if (locs[j].fac > 0 && locs[j].fac != hostFac)
            {
                hasAnyEnemy = true;
                if (!locs[j].isTok) hasNonTokEnemy = true;
            }
        }
        if (!hasAnyEnemy) continue;

        char tokId[48] = { 0 };
        SCsToUtf8(*(Il2CppString **)((const char *)tokData + 0x10), tokId, sizeof(tokId));
        bool isWangStone = (strstr(tokId, "wang") != nullptr || strstr(tokId, "stone") != nullptr);

        MethodInfo *mChk = g_mCardCheckBuildable ? g_mCardCheckBuildable : SFindMethod(*(Il2CppClass **)tokCard, "CheckBuildable", 4);
        if (!mChk) continue;

        void *bestTile = nullptr;
        double bestScore = 1e9;
        int bestR = 0, bestC = 0, bestNearR = 0, bestNearC = 0;
        unsigned char bTrue = 1, bFalse = 0;

        int tokDeployPos = *(const int *)((const char *)tokData + 0x84); // BuildableType: 1=MELEE, 2=RANGED, 3=ALL

        for (int r = 0; r < h; ++r)
        {
            for (int c = 0; c < w; ++c)
            {
                int rr = r, cc = c;
                void *ta[2] = { &rr, &cc };
                void *tile = ir::Invoke(g_mMapGetTile, map, ta);
                if (!SObjReadable(tile)) continue;
                // 防止「不限部署位置」开启时把自动召唤物叠到已占用格、坑洞或错误高低台
                if (g_mTileGetChar && SObjReadable(ir::Invoke(g_mTileGetChar, tile, nullptr))) continue;
                if (g_mTileGetBld && tokDeployPos > 0)
                {
                    Il2CppObject *rb = ir::Invoke(g_mTileGetBld, tile, nullptr);
                    int bld = (rb && api.il2cpp_object_unbox) ? *(const int *)api.il2cpp_object_unbox(rb) : 0;
                    if ((bld & tokDeployPos) == 0) continue;
                }

                void *ba[4] = { tile, &bTrue, &bTrue, &bFalse };
                if (!UnboxBoolVal(ir::Invoke(mChk, tokCard, ba))) continue;

                int minDist = 9999;
                int nearR = r, nearC = c;
                for (int j = 0; j < locN; ++j)
                {
                    if (locs[j].fac <= 0 || locs[j].fac == hostFac) continue;
                    if (hasNonTokEnemy && locs[j].isTok) continue;
                    int d = abs(r - locs[j].r) + abs(c - locs[j].c);
                    if (d < minDist) { minDist = d; nearR = locs[j].r; nearC = locs[j].c; }
                }

                double score = (double)minDist;
                if (isWangStone)
                {
                    if (r == nearR || c == nearC) score -= 0.35;
                    bool lineTok = false, lineAlly = false;
                    for (int j = 0; j < locN; ++j)
                    {
                        if (locs[j].fac != hostFac) continue;
                        if (r == locs[j].r || c == locs[j].c)
                        {
                            if (locs[j].isTok) lineTok = true;
                            else lineAlly = true;
                        }
                    }
                    if (lineTok) score -= 0.55;
                    else if (lineAlly) score -= 0.25;
                }
                score += 0.02 * (double)(abs(r - hostR) + abs(c - hostC));
                if (!bestTile || score < bestScore)
                {
                    bestScore = score;
                    bestTile = tile;
                    bestR = r; bestC = c;
                    bestNearR = nearR; bestNearC = nearC;
                }
            }
        }

        if (!bestTile) continue;

        int dir = 1; // RIGHT
        int dr = bestNearR - bestR;
        int dc = bestNearC - bestC;
        if (abs(dr) > abs(dc)) dir = (dr > 0) ? 0 /*UP*/ : 2 /*DOWN*/;
        else if (dc != 0) dir = (dc > 0) ? 1 /*RIGHT*/ : 3 /*LEFT*/;

        Il2CppObject *outCh = nullptr;
        void *sa[12] = {
            tokCard, &dir, bestTile, &bFalse, &bTrue, &bTrue, &outCh,
            &bFalse, &bFalse, &bTrue, &bTrue, &bFalse
        };
        bool spOk = UnboxBoolVal(ir::Invoke(g_mDeckSpawnCard, deck, sa));
        if (spOk && SObjReadable(outCh))
        {
            if (GetUnitDuelFaction(outCh) != hostFac)
                SetUnitDuelFaction(outCh, hostFac, 1);
            StampAutoTokSpawn(hostUid, curTick);
            Log("[sb] 自动部署召唤物 host=%s(%u) tok=%s pos=(%d,%d) dir=%d fac=%d",
                hkey[0] ? hkey : "?", hostUid, tokId, bestR, bestC, dir, hostFac);
            break;
        }
    }
}

static void MaintainDuelLoop()
{
    static int s_lastDuelTick = -1;
    int cur = (int)g_tickCounter;
    if (cur == s_lastDuelTick || (cur % 6) != 0) return;
    s_lastDuelTick = cur;

    void *chars[96];
    int cn = CollectAllChars(chars, 96);
    int bAlive = 0, rAlive = 0;
    int fAlive[5] = { 0, 0, 0, 0, 0 };

    void *bc = SReadSingleton(g_kBc);
    int pSide = SMonoAlive(bc) ? *(const int *)((const char *)bc + g_offBcPlayerSide) : 0;

    for (int i = 0; i < cn; ++i)
    {
        void *u = chars[i];
        void *cd = *(void **)((const char *)u + g_offCharData);
        if (SObjReadable(cd) && *(const unsigned char *)((const char *)cd + 0x92) != 0) continue; // isHidden

        bool isTok = IsTokenUnit(u);
        int fac = GetUnitDuelFaction(u);
        if (isTok && fac == 0 && g_duelOn)
        {
            void *host = FindTokenHost(u);
            int hFac = SObjReadable(host) ? GetUnitDuelFaction(host) : 0;
            if (hFac > 0)
            {
                SetUnitDuelFaction(u, hFac, 1);
                fac = hFac;
                Log("[sb] 召唤物同步继承阵营%d uid=%u -> host=%u", hFac, EntityUid(u), EntityUid(host));
            }
        }

        if (!isTok)
        {
            if (fac >= 1 && fac <= 4) { ++fAlive[fac]; ++rAlive; }
            else { ++fAlive[0]; ++bAlive; }
        }

        // 沙盘指定单单位自动开技（无论是否开启斗蛐蛐，均对被勾选的单位自动释放就绪技能）
        if (SbUnitAutoSkGet(EntityUid(u)))
        {
            uint32_t uid = EntityUid(u);
            if (DuelAutoCdReady(uid, cur))
                TryTriggerUnitSkill(u, pSide, nullptr, 0);
        }

        if (!g_duelOn || fac == 0) continue;

        if (g_duelPhase == 0)
        {
            ApplyDuelPrepBuff(u, true);
            continue;
        }

        if (g_duelPhase == 1 && DuelAutoSkOn(fac))
        {
            if (!g_mCharHasSkill || !UnboxBoolVal(ir::Invoke(g_mCharHasSkill, u, nullptr))) continue;
            if (g_mCharIsInSkill && UnboxBoolVal(ir::Invoke(g_mCharIsInSkill, u, nullptr))) continue;

            void *sk = g_mCharGetSkill ? ir::Invoke(g_mCharGetSkill, u, nullptr) : nullptr;
            if (SObjReadable(sk))
            {
                if (*(const unsigned char *)((const char *)sk + 0x98) != 0) continue; // BasicSkill.m_waitForSkillEnd
                if (g_mSkillIsAffect && UnboxBoolVal(ir::Invoke(g_mSkillIsAffect, sk, nullptr))) continue; // 弹药/可随时关闭技能生效中，绝不误关
            }

            int maxSp = *(const int *)((const char *)u + g_offEntMaxSp);
            int costMinSp = SObjReadable(sk) ? *(const int *)((const char *)sk + 0x9C) : 0;
            unsigned char castNoSp = SObjReadable(sk) ? *(const unsigned char *)((const char *)sk + 0xA0) : 0;
            int needSp = (costMinSp > 0) ? costMinSp : maxSp;
            if (!castNoSp && needSp > 0)
            {
                if (!g_mGetSp) continue;
                double sp = 0.0;
                Il2CppObject *spr = ir::Invoke(g_mGetSp, u, nullptr);
                if (spr && ir::Api().il2cpp_object_unbox)
                {
                    const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(spr);
                    if (vp) sp = (double)(*vp) / SB_FP_ONE;
                }
                if (sp < (double)needSp - 0.05) continue;
            }
            if (SObjReadable(sk) && g_mSkillIsOpTrig)
            {
                int opSide = pSide;
                void *oa[1] = { &opSide };
                if (!UnboxBoolVal(ir::Invoke(g_mSkillIsOpTrig, sk, oa))) continue;
            }

            uint32_t uid = EntityUid(u);
            if (!DuelAutoCdReady(uid, cur)) continue;

            bool triggered = false;
            if (g_mCharOpTrigSkill)
            {
                int opSide = pSide;
                Il2CppString *extra = nullptr;
                void *ta[2] = { &opSide, extra };
                triggered = UnboxBoolVal(ir::Invoke(g_mCharOpTrigSkill, u, ta));
            }
            if (!triggered && g_mCharRemoteTrig)
            {
                triggered = UnboxBoolVal(ir::Invoke(g_mCharRemoteTrig, u, nullptr));
            }
        }
    }

    SbLock();
    g_duelBlueAlive = bAlive;
    g_duelRedAlive = rAlive;
    for (int k = 0; k < 5; ++k) g_duelFacAlive[k] = fAlive[k];
    SbUnlock();

    if (g_duelOn && g_duelPhase == 1 && (InterlockedCompareExchange(&g_duelAutoSkill, 0, 0) & 0x1E) != 0)
        AutoDeployDuelTokens(bc, pSide, chars, cn, cur);
}

// ---------------------------------------------------------------- 全图鉴任意练度干员动态部署
static void *LookupCharDataForDeploy(const char *charId)
{
    if (!charId || !charId[0] || !g_kCharDb) return nullptr;
    void *db = SReadSingleton(g_kCharDb);
    if (!SObjReadable(db)) return nullptr;
    Il2CppString *ks = SNewStr(charId);
    if (!ks) return nullptr;
    auto tryWith = [&](MethodInfo *m) -> void * {
        if (!m) return nullptr;
        void *outData = nullptr;
        void *a[2] = { ks, &outData };
        Il2CppObject *r = ir::Invoke(m, db, a);
        return (UnboxBoolVal(r) && SObjReadable(outData)) ? outData : nullptr;
    };
    void *cd = tryWith(g_mCharDbTryGet);
    if (!cd) cd = tryWith(g_mCharDbTryGetAlt);
    return cd;
}

static void FinishDeployRuntimeChar()
{
    if (!SObjReadable(g_pendCharInst))
    {
        ClearPendingCharDeployPins();
        SetSbMsg("动态部署失败：干员实例失效");
        return;
    }

    const SbDeployCharReq req = g_pendCharArg;
    void *bc = SReadSingleton(g_kBc);
    void *map = SMonoAlive(bc) ? *(void **)((const char *)bc + g_offBcMap) : nullptr;
    void *tile = nullptr;
    if (SObjReadable(map) && g_mMapGetTile)
    {
        int r = req.row, c = req.col;
        void *ta[2] = { &r, &c };
        tile = ir::Invoke(g_mMapGetTile, map, ta);
    }
    if (!SMonoAlive(bc) || !SObjReadable(tile) || (!g_mBcCreateRuntimeInst && !g_mDeckSpawnCard))
    {
        ClearPendingCharDeployPins();
        SetSbMsg("动态部署失败：战场或目标格子不可用");
        return;
    }

    void *pm = SReadSingleton(g_kPoolMgr);
    if (!SObjReadable(pm) && g_mPoolMgrInst)
        pm = ir::Invoke(g_mPoolMgrInst, nullptr, nullptr);
    int autoAddBefore = -1;
    if (SObjReadable(pm))
    {
        autoAddBefore = *(const unsigned char *)((const char *)pm + g_offPoolAutoAdd);
        *(unsigned char *)((char *)pm + g_offPoolAutoAdd) = 1; // 允许为编队外/未持有角色自动建池
    }

    int dir = (req.dir >= 0 && req.dir <= 3) ? req.dir : 1;
    unsigned char bFalse = 0, bTrue = 1;
    int sideType = 1; // 先按正常蓝方构建占位，若指定了斗蛐蛐阵营再统一切换阵营与停火状态
    int pSide = *(const int *)((const char *)bc + g_offBcPlayerSide);
    Il2CppObject *ch = nullptr;
    bool usedDeckSpawn = false;
    uint32_t bcdUid = 0, tokUid = 0;

    // 优先通过 Deck 注册真实 CharacterCard + TokenCard 并召唤（修复贝洛内 S3 等依赖 FindCard / SpawnTokenFreely 的技能消失问题）
    Il2CppApi &api = ir::Api();
    if (SObjReadable(g_pendCharBcd) && g_mBcGetDeck && g_kDeckCharCard && g_mCharCardCtor && g_mDeckSpawnCard && api.il2cpp_object_new)
    {
        void *ga[1] = { &pSide };
        void *deck = ir::Invoke(g_mBcGetDeck, bc, ga);
        if (SObjReadable(deck))
        {
            void *cardMap  = *(void **)((const char *)deck + g_offDeckCardMap);
            void *tokMap   = *(void **)((const char *)deck + g_offDeckTokMap);
            void *deckMods = *(void **)((const char *)deck + g_offDeckModifiers);

            Il2CppObject *charCard = api.il2cpp_object_new(g_kDeckCharCard);
            if (charCard)
            {
                void *ca[2] = { g_pendCharBcd, deck };
                ir::Invoke(g_mCharCardCtor, charCard, ca);
                if (g_mCharCardInit)
                {
                    void *ia[1] = { SObjReadable(deckMods) ? deckMods : nullptr };
                    ir::Invoke(g_mCharCardInit, charCard, ia);
                }
                // 控制台部署不占用编队部署上限（避免被关卡部署位卡住或挤占正常编队名额）
                *(unsigned char *)((char *)charCard + 0xB0) = 1; // m_dontOccupyDeployCnt
                *(unsigned char *)((char *)charCard + 0xB1) = 1; // m_dontOccupyMaxDeployCnt
                bcdUid = *(const uint32_t *)((const char *)g_pendCharBcd + 0x6C);
                if (bcdUid && SObjReadable(cardMap))
                {
                    MethodInfo *mSetCard = SFindMethod(*(Il2CppClass **)cardMap, "set_Item", 2);
                    if (mSetCard)
                    {
                        void *sa[2] = { &bcdUid, charCard };
                        ir::Invoke(mSetCard, cardMap, sa);
                    }
                }

                Il2CppObject *regTokCards[8] = { nullptr };
                int regTokCardN = 0;
                auto registerTokBcdOnDeck = [&](void *tbObj) -> uint32_t {
                    if (!SObjReadable(tbObj) || !g_kDeckTokCard || !g_mTokCardCtor) return 0;
                    Il2CppObject *tokCard = api.il2cpp_object_new(g_kDeckTokCard);
                    if (!tokCard) return 0;
                    void *ta2[2] = { tbObj, deck };
                    ir::Invoke(g_mTokCardCtor, tokCard, ta2);
                    if (g_mTokCardInit)
                    {
                        void *ia[1] = { SObjReadable(deckMods) ? deckMods : nullptr };
                        ir::Invoke(g_mTokCardInit, tokCard, ia);
                    }
                    uint32_t tUid = *(const uint32_t *)((const char *)tbObj + 0x6C);
                    if (tUid && SObjReadable(cardMap))
                    {
                        MethodInfo *mSetCard = SFindMethod(*(Il2CppClass **)cardMap, "set_Item", 2);
                        if (mSetCard) { void *sa[2] = { &tUid, tokCard }; ir::Invoke(mSetCard, cardMap, sa); }
                    }
                    if (tUid && SObjReadable(tokMap))
                    {
                        MethodInfo *mSetTok = SFindMethod(*(Il2CppClass **)tokMap, "set_Item", 2);
                        if (mSetTok) { void *sa[2] = { &tUid, tokCard }; ir::Invoke(mSetTok, tokMap, sa); }
                    }
                    if (regTokCardN < 8) regTokCards[regTokCardN++] = tokCard;
                    return tUid;
                };
                if (SObjReadable(g_pendCharTokBcd))
                    tokUid = registerTokBcdOnDeck(g_pendCharTokBcd);
                for (int eti = 0; eti < g_pendCharExtraTokN && eti < 6; ++eti)
                {
                    uint32_t eu = registerTokBcdOnDeck(g_pendCharExtraTokBcds[eti]);
                    if (!tokUid && eu) tokUid = eu;
                }
                // 同步原生 Deck.PreprocessDeck：结算 charCard.Init 收集到的 DeckModifier 并清空列表
                if (SObjReadable(deckMods) && *(const int *)((const char *)deckMods + 0x18) > 0)
                {
                    if (g_mDeckPostMods)
                    {
                        void *pa[1] = { deckMods };
                        ir::Invoke(g_mDeckPostMods, deck, pa);
                    }
                    MethodInfo *mClr = SFindMethod(*(Il2CppClass **)deckMods, "Clear", 0);
                    if (mClr) ir::Invoke(mClr, deckMods, nullptr);
                }

                // spawnManually=true（触发维什戴尔/缄默德克萨斯/麒麟夜刀/焰狐龙梓兰等部署即触发天赋/技能）
                // freely=true（免扣费） + dontUpdateState=false（执行 Card.Draw 与 _TryGetToken -> TokenCard.OnHostSpawned）
                int prevDeployFac = g_deployInheritFac;
                if (req.team > 0 && req.team <= 4) g_deployInheritFac = req.team;
                void *sa[12] = {
                    charCard, &dir, tile, &bFalse, &bTrue, &bTrue, &ch,
                    &bTrue, &bTrue, &bTrue, &bFalse, &bFalse
                };
                bool spOk = UnboxBoolVal(ir::Invoke(g_mDeckSpawnCard, deck, sa));
                g_deployInheritFac = prevDeployFac;
                if (spOk && SObjReadable(ch))
                {
                    usedDeckSpawn = true;
                    // 仅在宿主实际部署成功后，对伴生/缝合额外 TokenCard 补齐 OnHostSpawned（主 TokenCard 已由原生流程触发）
                    for (int ri = 1; ri < regTokCardN; ++ri)
                    {
                        if (!SObjReadable(regTokCards[ri])) continue;
                        if (g_mTokOnHostSpawned) ir::Invoke(g_mTokOnHostSpawned, regTokCards[ri], nullptr);
                        else *(unsigned char *)((char *)regTokCards[ri] + 0x1EC) = 1;
                    }
                }
                else
                {
                    Log("[sb] Deck.SpawnCharacterOrToken 未生成 char=%s ok=%d ch=%p bcdUid=%u tokUid=%u，回退 CreateRuntimeInstance",
                        req.charId, spOk ? 1 : 0, (void *)ch, bcdUid, tokUid);
                    ch = nullptr;
                }
            }
        }
    }

    if (!SObjReadable(ch) && g_mBcCreateRuntimeInst)
    {
        int prevDeployFac = g_deployInheritFac;
        if (req.team > 0 && req.team <= 4) g_deployInheritFac = req.team;
        void *args[9] = {
            g_pendCharInst, &dir, tile, &bFalse, &sideType, &pSide, &bFalse, &bTrue, &bFalse
        };
        ch = ir::Invoke(g_mBcCreateRuntimeInst, bc, args);
        g_deployInheritFac = prevDeployFac;
    }
    ClearPendingCharDeployPins();

    if (!SObjReadable(ch))
    {
        SetSbMsg("部署失败：目标格已被占用或缺少资源（详情见日志）");
        Log("[sb] 动态部署失败 char=%s (%d,%d) tile=%p pm=%p autoAddBefore=%d",
            req.charId, req.row, req.col, tile, pm, autoAddBefore);
        return;
    }

    if (req.team > 0 && req.team <= 4)
        SetUnitDuelFaction(ch, req.team, 0);
    else if (g_duelOn && g_duelPhase == 1)
        SyncEntityLayerToSide(ch, 1);

    char id[48], nm[64];
    ReadEntityName(ch, id, sizeof(id), nm, sizeof(nm), false);
    char msg[160];
    if (req.team > 0 && req.team <= 4)
        snprintf(msg, sizeof(msg), "已在 (%d,%d) 部署[阵营%d] %s（精%d Lv%d · 技能%d Lv%d）",
                 req.row, req.col, req.team, nm[0] ? nm : req.charId, req.phase, req.level, req.skill + 1, req.skillLvl);
    else
        snprintf(msg, sizeof(msg), "已在 (%d,%d) 部署[蓝方] %s（精%d Lv%d · 技能%d Lv%d）",
                 req.row, req.col, nm[0] ? nm : req.charId, req.phase, req.level, req.skill + 1, req.skillLvl);
    SetSbMsg(msg);
    Log("[sb] %s uid=%u deck=%d cardUid=%u tokUid=%u", msg, EntityUid(ch), usedDeckSpawn ? 1 : 0, bcdUid, tokUid);
}

static void PollPendingDeployChar()
{
    if (!g_pendCharActive) return;
    const unsigned long now = GetTickCount();
    if (now - g_pendCharSince > 15000)
    {
        InterlockedExchange(&g_pendCharActive, 0);
        ClearPendingCharDeployPins();
        SetSbMsg("干员模型预加载超时");
        return;
    }
    if (now - g_pendCharSince < 80) return;

    for (int i = 0; i < g_pendCharLoadN; ++i)
    {
        void *res = g_pendCharLoads[i];
        if (!SObjReadable(res)) continue;
        unsigned char loaded = *(const unsigned char *)((const char *)res + 0x30);
        if (!loaded)
        {
            MethodInfo *mDone = ir::ClassMethod(*(Il2CppClass **)res, "get_isDone", 0);
            if (mDone) loaded = UnboxBoolVal(ir::Invoke(mDone, res, nullptr)) ? 1 : 0;
        }
        if (!loaded) return;
    }

    InterlockedExchange(&g_pendCharActive, 0);
    FinishDeployRuntimeChar();
}

static void ExecuteDeployCharReqOnGameThread(const SbDeployCharReq &req)
{
    void *bc = SReadSingleton(g_kBc);
    if (!SMonoAlive(bc)) { SetSbMsg("尚未进入战斗"); return; }
    if ((!g_mBcCreateRuntimeInst && !g_mDeckSpawnCard) || !g_kAdvCharInst || (!g_mConvRuntimeChar && !g_mConvCharData))
    {
        SetSbMsg("动态部署句柄未就绪");
        return;
    }

    void *map = *(void **)((const char *)bc + g_offBcMap);
    void *tile = nullptr;
    if (SObjReadable(map) && g_mMapGetTile)
    {
        int r = req.row, c = req.col;
        void *ta[2] = { &r, &c };
        tile = ir::Invoke(g_mMapGetTile, map, ta);
    }
    if (!SObjReadable(tile)) { SetSbMsg("部署失败：目标坐标无有效格子"); return; }

    void *cdata = LookupCharDataForDeploy(req.charId);
    if (!SObjReadable(cdata)) { SetSbMsg("部署失败：CharacterDB 中未找到该干员"); return; }

    // 校验并裁剪精英化/等级/潜能/技能等级
    void *phases = *(void **)((const char *)cdata + g_offCdPhases);
    int phaseLen = SArrayLen(phases);
    if (phaseLen <= 0) { SetSbMsg("部署失败：干员阶段数据为空"); return; }
    int phase = req.phase;
    if (phase < 0) phase = 0;
    if (phase >= phaseLen) phase = phaseLen - 1;

    int maxLevel = 90;
    void *phObj = ((void **)((const char *)phases + 0x20))[phase];
    if (SObjReadable(phObj)) maxLevel = *(const int *)((const char *)phObj + 0x20);
    if (maxLevel < 1) maxLevel = 1;
    int level = req.level;
    if (level < 1) level = 1;
    if (level > maxLevel) level = maxLevel;

    int maxPot = *(const int *)((const char *)cdata + g_offCdMaxPot);
    if (maxPot < 0 || maxPot > 10) maxPot = 5;
    int potRank = req.pot - 1;
    if (potRank < 0) potRank = 0;
    if (potRank > maxPot) potRank = maxPot;

    void *skills = *(void **)((const char *)cdata + g_offCdSkills);
    int skillLen = SArrayLen(skills);
    int skillIdx = -1;
    if (skillLen > 0)
    {
        skillIdx = req.skill;
        if (skillIdx < 0) skillIdx = 0;
        if (skillIdx >= skillLen) skillIdx = skillLen - 1;
    }

    int skillLvl = req.skillLvl;
    if (skillLvl < 1) skillLvl = 1;
    if (skillLvl > 10) skillLvl = 10;
    if (phase < 2 && skillLvl > 7) skillLvl = 7;

    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_object_new) { SetSbMsg("IL2CPP 分配器不可用"); return; }
    Il2CppObject *adv = api.il2cpp_object_new(g_kAdvCharInst);
    if (!adv) { SetSbMsg("分配干员实例失败"); return; }
    if (g_mAdvCharInstCtor) ir::Invoke(g_mAdvCharInstCtor, adv, nullptr);

    Il2CppString *cidStr = SNewStr(req.charId);
    int favor = 100;
    int instId = ++g_rtCharSeq;
    memcpy((char *)adv + 0x10, &cidStr, sizeof(void *)); // Metadata.characterKey
    memcpy((char *)adv + 0x18, &level, 4);              // Metadata.level
    memcpy((char *)adv + 0x1C, &phase, 4);              // Metadata.phase
    memcpy((char *)adv + 0x20, &favor, 4);              // Metadata.favorBattlePhase
    memcpy((char *)adv + 0x24, &potRank, 4);            // Metadata.potentialRank
    memcpy((char *)adv + 0x28, &instId, 4);             // Metadata.playerInstId
    memcpy((char *)adv + 0x30, &skillIdx, 4);           // skillIndex
    memcpy((char *)adv + 0x34, &skillLvl, 4);           // mainSkillLvl（1~10 直接传总技能等级，不能写入 CharMaster 的 masterInfos）
    void *nullPtr = nullptr;
    Il2CppString *skinStr = req.skinId[0] ? SNewStr(req.skinId) : nullptr;
    memcpy((char *)adv + 0x38, &skinStr, sizeof(void *)); // skinId
    memcpy((char *)adv + 0x68, &nullPtr, sizeof(void *)); // masterInfos (保持为空)

    // 模组选择：优先采用点格放干员指定的模组，未指定时自动沿用「干员改装」里的跨干员模组规则
    char effEquipId[64] = { 0 };
    char effEquipOwner[48] = { 0 };
    int  effEquipLv = 0;
    if (req.equipId[0] && req.equipLv >= 1)
    {
        snprintf(effEquipId, sizeof(effEquipId), "%s", req.equipId);
        effEquipLv = (req.equipLv > 3) ? 3 : req.equipLv;
        ArkGraftLookupEquipOwner(effEquipId, effEquipOwner, sizeof(effEquipOwner));
    }
    else
    {
        ArkGraftLookupEquipRule(req.charId, effEquipId, sizeof(effEquipId), &effEquipLv,
                                effEquipOwner, sizeof(effEquipOwner));
    }
    if (effEquipId[0] && effEquipLv >= 1 && api.il2cpp_array_new)
    {
        if (!g_kUniqueEquipPair)
        {
            const ArkClassEntry *ce = ArkReflectFindClass("UniqueEquipPair");
            if (ce && ce->klass) g_kUniqueEquipPair = ce->klass;
        }
        if (g_kUniqueEquipPair)
        {
            Il2CppString *eqStr = SNewStr(effEquipId);
            _Il2CppArray *eqArr = eqStr ? api.il2cpp_array_new(g_kUniqueEquipPair, 1) : nullptr;
            if (eqArr)
            {
                memcpy((char *)eqArr + 0x20, &eqStr, sizeof(void *));
                memcpy((char *)eqArr + 0x28, &effEquipLv, sizeof(int));
                void *eqPtr = eqArr;
                memcpy((char *)adv + 0x58, &eqPtr, sizeof(void *)); // AdvancedCharacterInst.uniEquipIds
            }
        }
    }

    ClearPendingCharDeployPins();
    g_pendCharInst = adv;
    g_pendCharInstPin = ArkGcPin(adv);
    g_pendCharArg = req;
    g_pendCharArg.phase = phase;
    g_pendCharArg.level = level;
    g_pendCharArg.pot = potRank + 1;
    g_pendCharArg.skill = (skillIdx >= 0 ? skillIdx : 0);
    g_pendCharArg.skillLvl = skillLvl;
    snprintf(g_pendCharArg.equipId, sizeof(g_pendCharArg.equipId), "%s", effEquipId);
    g_pendCharArg.equipLv = effEquipLv;

    // 计算 BattleCharacterData (+伴生召唤物 TokenData) 并预加载所需预制体资源
    int pSide = *(const int *)((const char *)bc + g_offBcPlayerSide);
    void *levelData = *(void **)((const char *)bc + g_offBcLevelData);
    unsigned char bFalse = 0;
    Il2CppObject *bcd = nullptr;
    if (g_mConvCharData)
    {
        void *ca5[5] = { adv, &bFalse, &bFalse, &pSide, SObjReadable(levelData) ? levelData : nullptr };
        bcd = ir::Invoke(g_mConvCharData, nullptr, ca5);
    }
    if (!SObjReadable(bcd) && g_mConvRuntimeChar)
    {
        void *ca[4] = { adv, &bFalse, &bFalse, &pSide };
        bcd = ir::Invoke(g_mConvRuntimeChar, nullptr, ca);
    }

    Il2CppObject *tokBcd = nullptr;
    if (SObjReadable(bcd) && g_mConvTokenData)
    {
        void *ta4[4] = { bcd, adv, &pSide, SObjReadable(levelData) ? levelData : nullptr };
        tokBcd = ir::Invoke(g_mConvTokenData, nullptr, ta4);
    }
    if (SObjReadable(bcd))
    {
        g_pendCharBcd = bcd;
        g_pendCharBcdPin = ArkGcPin(bcd);
    }
    if (SObjReadable(tokBcd))
    {
        // 双向宿主<->召唤物 UID 绑定：BattleDataConverter._ConvertToTokenData 只写 tokBcd->host，
        // 真正把 bcd.tokenOrHostUniqueId (+0xA0) 写成 tokUid 的是 ConvertToBattlePlayerData；
        // 漏写会导致 Deck.SpawnTokenFreely / SpawnTokenInCharacterRangeById 读到 0 直接跳过（如维什戴尔魂灵之影）！
        if (SObjReadable(bcd))
        {
            const uint32_t hostUid = *(const uint32_t *)((const char *)bcd + 0x6C);
            const uint32_t tokUidNew = *(const uint32_t *)((const char *)tokBcd + 0x6C);
            if (hostUid)
            {
                if (*(const unsigned char *)((const char *)tokBcd + 0x90) == 0)
                    *(unsigned char *)((char *)tokBcd + 0x90) = 1;             // isToken
                if (!SObjReadable(*(Il2CppString **)((const char *)tokBcd + 0x98)) && SObjReadable(cidStr))
                    *(void **)((char *)tokBcd + 0x98) = (void *)cidStr;        // tokenOrHostKey
                if (*(const uint32_t *)((const char *)tokBcd + 0xA0) == 0)
                    *(uint32_t *)((char *)tokBcd + 0xA0) = hostUid;            // tokenOrHostUniqueId
                // 保留 _ConvertToTokenData / _ConvertInternal 生成的原生 tokenInitialCnt (+0xA4)：
                // 维什戴尔魂灵之影、莫菲丝卡尔顿等技能/天赋专属召唤物原生为 0，绝不可强改 >0 伪造手牌！
                if (tokUidNew != 0)
                {
                    if (!SObjReadable(*(Il2CppString **)((const char *)bcd + 0x98)))
                    {
                        Il2CppString *tkStr = *(Il2CppString **)((const char *)tokBcd + 0x10);
                        if (SObjReadable(tkStr)) *(void **)((char *)bcd + 0x98) = (void *)tkStr;
                    }
                    *(uint32_t *)((char *)bcd + 0xA0) = tokUidNew;             // ★ 补齐宿主 -> 召唤物 UID 映射
                }
                Log("[sb] 召唤物双向绑定 char=%s hostUid=%u <-> tokUid=%u", req.charId, hostUid, tokUidNew);
            }
        }
        g_pendCharTokBcd = tokBcd;
        g_pendCharTokBcdPin = ArkGcPin(tokBcd);
    }

    // 扫描 CharacterData.displayTokenDict (+0xF0)：
    // 1) 为拥有多个/技能专属召唤物（如白铁/令/缪尔赛思等）的干员预加载全部伴生召唤物预制体
    // 2) 若主 tokBcd 为空但 displayTokenDict 非空，兜底构造并双向绑定
    char dispTokKeys[8][64];
    int dispTokN = 0;
    {
        void *dtd = *(void **)((const char *)cdata + 0xF0); // CharacterData.displayTokenDict
        if (SObjReadable(dtd))
        {
            Il2CppClass *kDict = *(Il2CppClass **)dtd;
            size_t offEnt = SFieldOff(kDict, "_entries", 0x18);
            if (offEnt == 0x18) offEnt = SFieldOff(kDict, "entries", 0x18);
            size_t offCnt = SFieldOff(kDict, "_count", 0x20);
            if (offCnt == 0x20) offCnt = SFieldOff(kDict, "count", 0x20);
            void *entries = *(void **)((const char *)dtd + offEnt);
            int   count   = *(const int *)((const char *)dtd + offCnt);
            if (SObjReadable(entries) && count > 0)
            {
                int stride = api.il2cpp_array_element_size ? api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 24;
                if (stride < 16) stride = 24;
                const char *base = (const char *)entries + 0x20;
                for (int di = 0; di < count && di < 32 && dispTokN < 8; ++di)
                {
                    const char *ent = base + (size_t)di * (size_t)stride;
                    if (*(const int *)ent < 0) continue;
                    Il2CppString *ks = *(Il2CppString **)(ent + 0x08);
                    if (!SObjReadable(ks)) continue;
                    char kb[64] = { 0 };
                    SCsToUtf8(ks, kb, sizeof(kb));
                    if (!kb[0]) continue;
                    bool dup = false;
                    for (int j = 0; j < dispTokN; ++j) if (!strcmp(dispTokKeys[j], kb)) { dup = true; break; }
                    if (!dup) snprintf(dispTokKeys[dispTokN++], 64, "%s", kb);
                }
            }
        }
        if (SObjReadable(bcd) && !SObjReadable(tokBcd) && dispTokN > 0 && g_mBdcConvInternal)
        {
            const uint32_t hostUid = *(const uint32_t *)((const char *)bcd + 0x6C);
            Il2CppString *tks = SNewStr(dispTokKeys[0]);
            if (tks && hostUid)
            {
                bool bTrue = true, bFalse2 = false;
                void *ca8[8] = { tks, adv, &bTrue, &bFalse2, nullptr, &bTrue, &pSide, SObjReadable(levelData) ? levelData : nullptr };
                Il2CppObject *tb = ir::Invoke(g_mBdcConvInternal, nullptr, ca8);
                if (SObjReadable(tb))
                {
                    *(unsigned char *)((char *)tb + 0x90) = 1;
                    Il2CppString *hk = *(Il2CppString **)((const char *)bcd + 0x10);
                    *(void **)((char *)tb + 0x98) = (void *)hk;
                    *(uint32_t *)((char *)tb + 0xA0) = hostUid;
                    const uint32_t tUid = *(const uint32_t *)((const char *)tb + 0x6C);
                    if (tUid)
                    {
                        Il2CppString *tk2 = *(Il2CppString **)((const char *)tb + 0x10);
                        *(void **)((char *)bcd + 0x98) = (void *)tk2;
                        *(uint32_t *)((char *)bcd + 0xA0) = tUid;
                    }
                    tokBcd = tb;
                    g_pendCharTokBcd = tb;
                    g_pendCharTokBcdPin = ArkGcPin(tb);
                    Log("[sb] displayTokenDict 兜底召唤物绑定 char=%s tok=%s hostUid=%u <-> tokUid=%u",
                        req.charId, dispTokKeys[0], hostUid, tUid);
                }
            }
        }
    }

    // 同步应用「干员改装」里的跨干员技能缝合（含缝合技能伴生召唤物）
    auto pushExtraTokBcd = [&](void *tbObj) {
        if (!SObjReadable(tbObj) || g_pendCharExtraTokN >= 6) return;
        g_pendCharExtraTokBcds[g_pendCharExtraTokN] = tbObj;
        g_pendCharExtraTokPins[g_pendCharExtraTokN] = ArkGcPin((Il2CppObject *)tbObj);
        ++g_pendCharExtraTokN;
    };
    if (SObjReadable(bcd))
    {
        void *graftTok = nullptr;
        if (ArkGraftApplySkillToBcd(bcd, pSide, SObjReadable(levelData) ? levelData : nullptr, &graftTok) && SObjReadable(graftTok))
            pushExtraTokBcd(graftTok);
    }

    // 收集「干员改装」里的天赋替换/复制规则所需预加载的来源干员预制体与伴生召唤物
    char talSrcChars[8][48];
    char talTokKeys[8][64];
    int talSrcN = 0, talTokN = 0;
    ArkDeployCollectTalentPreloadForChar(req.charId, talSrcChars, 8, &talSrcN, talTokKeys, 8, &talTokN);
    if (SObjReadable(bcd) && talTokN > 0 && g_mBdcConvInternal)
    {
        const uint32_t hostUid = *(const uint32_t *)((const char *)bcd + 0x6C);
        for (int ti = 0; ti < talTokN && g_pendCharExtraTokN < 6; ++ti)
        {
            if (!talTokKeys[ti][0]) continue;
            Il2CppString *tks = SNewStr(talTokKeys[ti]);
            if (!tks) continue;
            bool bTrue = true, bFalse2 = false;
            void *ca8[8] = { tks, nullptr, &bTrue, &bFalse2, nullptr, &bTrue, &pSide, SObjReadable(levelData) ? levelData : nullptr };
            Il2CppObject *tb = ir::Invoke(g_mBdcConvInternal, nullptr, ca8);
            if (SObjReadable(tb))
            {
                unsigned char one = 1;
                memcpy((char *)tb + 0x90, &one, 1);
                Il2CppString *hk = *(Il2CppString **)((const char *)bcd + 0x10);
                memcpy((char *)tb + 0x98, &hk, sizeof(void *));
                memcpy((char *)tb + 0xA0, &hostUid, 4);
                uint32_t tokUidNew = *(const uint32_t *)((const char *)tb + 0x6C);
                if (*(const uint32_t *)((const char *)bcd + 0xA0) == 0 && tokUidNew != 0)
                {
                    Il2CppString *tk2 = *(Il2CppString **)((const char *)tb + 0x10);
                    memcpy((char *)bcd + 0x98, &tk2, sizeof(void *));
                    memcpy((char *)bcd + 0xA0, &tokUidNew, 4);
                }
                pushExtraTokBcd(tb);
            }
        }
    }

    char paths[24][256];
    int pathN = 0;
    memset(paths, 0, sizeof(paths));
    auto pushPath = [&](Il2CppObject *pObj) {
        if (!SObjReadable(pObj) || pathN >= 24) return;
        char buf[256] = { 0 };
        SCsToUtf8((Il2CppString *)pObj, buf, sizeof(buf));
        if (!buf[0]) return;
        for (int i = 0; i < pathN; ++i)
            if (strcmp(paths[i], buf) == 0) return;
        snprintf(paths[pathN++], 256, "%s", buf);
    };
    auto collectBcdPaths = [&](Il2CppObject *dataObj, Il2CppString *fbId, bool isTok) {
        if (!SObjReadable(dataObj)) return;
        Il2CppString *dId = *(Il2CppString **)((const char *)dataObj + 0x10);
        Il2CppString *idForSkin = SObjReadable(dId) ? dId : fbId;
        MethodInfo *mUnitPath = (isTok && g_mTokResPath) ? g_mTokResPath : g_mCharResPath;
        if (mUnitPath)
        {
            Il2CppString *pk = *(Il2CppString **)((const char *)dataObj + 0x50); // prefabKey
            if (SObjReadable(pk) || SObjReadable(idForSkin))
            {
                void *a1[1] = { SObjReadable(pk) ? pk : idForSkin };
                pushPath(ir::Invoke(mUnitPath, nullptr, a1));
            }
        }
        if (g_mSkillResPath)
        {
            void *ms = *(void **)((const char *)dataObj + 0x110); // mainSkill
            if (SObjReadable(ms))
            {
                Il2CppString *spk = *(Il2CppString **)((const char *)ms + 0x50); // SkillData.prefabKey
                if (SObjReadable(spk))
                {
                    void *a1[1] = { spk };
                    pushPath(ir::Invoke(g_mSkillResPath, nullptr, a1));
                }
            }
        }
        void *skd = *(void **)((const char *)dataObj + 0x60); // skinData
        if (SObjReadable(skd))
        {
            const bool owPrefab = (*(const unsigned char *)((const char *)skd + 0x80) != 0); // m_battleSkin.overwritePrefab
            Il2CppString *bsk = *(Il2CppString **)((const char *)skd + 0x88); // m_battleSkin.skinOrPrefabId
            if (SObjReadable(bsk))
            {
                if (g_mSkinResPath && SObjReadable(idForSkin))
                {
                    int skType = 0; // SkinType.CHARACTER
                    void *a3[3] = { &skType, bsk, idForSkin };
                    pushPath(ir::Invoke(g_mSkinResPath, nullptr, a3));
                }
                if (owPrefab && mUnitPath)
                {
                    void *a1[1] = { bsk };
                    pushPath(ir::Invoke(mUnitPath, nullptr, a1));
                }
            }
        }
        // 预加载模组（UniEquip）的独立 resKey 预制体
        if (g_mEquipResPath)
        {
            void *ueList = *(void **)((const char *)dataObj + 0x130); // List<UniEquip>
            if (SObjReadable(ueList) && api.il2cpp_class_get_field_from_name && api.il2cpp_field_get_offset)
            {
                Il2CppClass *uc = *(Il2CppClass **)ueList;
                FieldInfo *fi = api.il2cpp_class_get_field_from_name(uc, "_items");
                FieldInfo *fs = api.il2cpp_class_get_field_from_name(uc, "_size");
                if (fi && fs)
                {
                    void *uArr = *(void **)((const char *)ueList + api.il2cpp_field_get_offset(fi));
                    const int uN = *(const int *)((const char *)ueList + api.il2cpp_field_get_offset(fs));
                    if (SObjReadable(uArr) && uN > 0 && uN <= 16)
                    {
                        void **uItems = (void **)((const char *)uArr + 0x20);
                        for (int ui = 0; ui < uN; ++ui)
                        {
                            if (!SObjReadable(uItems[ui])) continue;
                            void *ed = *(void **)((const char *)uItems[ui] + 0x10); // BattleUniEquipData
                            if (!SObjReadable(ed)) continue;
                            Il2CppString *rk = *(Il2CppString **)((const char *)ed + 0x10); // resKey
                            if (SObjReadable(rk))
                            {
                                void *a1[1] = { rk };
                                pushPath(ir::Invoke(g_mEquipResPath, nullptr, a1));
                            }
                        }
                    }
                }
            }
        }
    };

    if (SObjReadable(bcd))
    {
        collectBcdPaths(bcd, cidStr, false);
        if (SObjReadable(tokBcd)) collectBcdPaths(tokBcd, cidStr, true);
        for (int eti = 0; eti < g_pendCharExtraTokN; ++eti)
            collectBcdPaths((Il2CppObject *)g_pendCharExtraTokBcds[eti], cidStr, true);
    }
    else if (g_mCharResPath)
    {
        void *a1[1] = { cidStr };
        pushPath(ir::Invoke(g_mCharResPath, nullptr, a1));
    }
    // 预加载跨干员模组原属干员的预制体（支持 TALENT_DATA_ONLY）
    if (effEquipOwner[0] && strcmp(effEquipOwner, req.charId) != 0 && g_mCharResPath)
    {
        Il2CppString *os = SNewStr(effEquipOwner);
        if (os) { void *a1[1] = { os }; pushPath(ir::Invoke(g_mCharResPath, nullptr, a1)); }
    }
    // 预加载天赋替换/复制规则来源干员预制体 & 伴生召唤物预制体
    if (g_mCharResPath)
    {
        for (int i = 0; i < talSrcN; ++i)
        {
            Il2CppString *ss = SNewStr(talSrcChars[i]);
            if (ss) { void *a1[1] = { ss }; pushPath(ir::Invoke(g_mCharResPath, nullptr, a1)); }
        }
    }
    if (g_mTokResPath)
    {
        for (int i = 0; i < dispTokN; ++i)
        {
            Il2CppString *ts = SNewStr(dispTokKeys[i]);
            if (ts) { void *a1[1] = { ts }; pushPath(ir::Invoke(g_mTokResPath, nullptr, a1)); }
        }
        for (int i = 0; i < talTokN; ++i)
        {
            Il2CppString *ts = SNewStr(talTokKeys[i]);
            if (ts) { void *a1[1] = { ts }; pushPath(ir::Invoke(g_mTokResPath, nullptr, a1)); }
        }
    }

    uint32_t bcdUidLog = SObjReadable(bcd) ? *(const uint32_t *)((const char *)bcd + 0x6C) : 0;
    uint32_t tokUidLog = SObjReadable(tokBcd) ? *(const uint32_t *)((const char *)tokBcd + 0x6C) : 0;
    Log("[sb] 动态部署预加载 char=%s skin=%s equip=%s(Lv%d,own=%s) bcd=%p(uid=%u) tok=%p(uid=%u) extraTok=%d talSrc=%d paths=%d",
        req.charId, req.skinId[0] ? req.skinId : "(默认)",
        effEquipId[0] ? effEquipId : "(无)", effEquipLv, effEquipOwner[0] ? effEquipOwner : "-",
        (void *)bcd, bcdUidLog, (void *)tokBcd, tokUidLog, g_pendCharExtraTokN, talSrcN, pathN);
    for (int i = 0; i < pathN && g_pendCharLoadN < 24; ++i)
    {
        Log("[sb]   path[%d]=%s", i, paths[i]);
        Il2CppString *ps = SNewStr(paths[i]);
        if (!ps) continue;
        if (g_mResCheckExists)
        {
            void *ea[1] = { ps };
            if (!UnboxBoolVal(ir::Invoke(g_mResCheckExists, nullptr, ea))) continue;
        }
        void *la[1] = { ps };
        Il2CppObject *h = g_mResLoadAsync ? ir::Invoke(g_mResLoadAsync, nullptr, la) : nullptr;
        if (SObjReadable(h))
        {
            g_pendCharLoads[g_pendCharLoadN] = h;
            g_pendCharPins[g_pendCharLoadN] = ArkGcPin(h);
            ++g_pendCharLoadN;
        }
        else if (g_mResLoad)
        {
            ir::Invoke(g_mResLoad, nullptr, la);
        }
    }

    if (g_pendCharLoadN == 0)
    {
        FinishDeployRuntimeChar();
    }
    else
    {
        g_pendCharSince = GetTickCount();
        InterlockedExchange(&g_pendCharActive, 1);
        SetSbMsg("正在预加载干员模型与技能资源…");
    }
}

// ---------------------------------------------------------------- 小地图快照采样（游戏线程，按需）
static uint32_t SampleUnitFlags(void *u, bool isEnemy)
{
    uint32_t fl = 0;
    void *attr = *(void **)((const char *)u + g_offEntAttr);
    if (SObjReadable(attr) && g_mAttrGetFlag)
    {
        auto chk = [&](int af) -> bool {
            int a = af;
            void *p[1] = { &a };
            Il2CppObject *r = ir::Invoke(g_mAttrGetFlag, attr, p);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const unsigned char *v = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
                return v && *v != 0;
            }
            return false;
        };
        if (chk(9))  fl |= (1u << 0); // INVISIBLE
        if (chk(17)) fl |= (1u << 1); // CAMOUFLAGE
        if (chk(5))  fl |= (1u << 3); // INVINCIBLE
        if (chk(6))  fl |= (1u << 4); // UNDEADABLE
        if (chk(0) || chk(16) || chk(15)) fl |= (1u << 7); // STUN/FREEZE/BIND
    }
    if (SObjReadable(attr) && g_mAttrGetCombo)
    {
        int c = 1; // SHELTERING
        void *p[1] = { &c };
        Il2CppObject *r = ir::Invoke(g_mAttrGetCombo, attr, p);
        if (r && ir::Api().il2cpp_object_unbox)
        {
            const unsigned char *v = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
            if (v && *v != 0) fl |= (1u << 2);
        }
    }
    (void)isEnemy;
    return fl;
}

static void SampleBattleSnapshot()
{
    void *bc = SReadSingleton(g_kBc);
    if (!SMonoAlive(bc))
    {
        SbLock();
        g_unitN = 0;
        SbUnlock();
        return;
    }

    // 1. 若未缓存本题地图格网，读 Map.Tiles2D
    if (g_tileMapBc != bc)
    {
        void *map = *(void **)((const char *)bc + g_offBcMap);
        void *t2d = SObjReadable(map) ? *(void **)((const char *)map + g_offMapTiles2d) : nullptr;
        if (SObjReadable(t2d))
        {
            void *tArr = *(void **)((const char *)t2d + 0x10);
            int w = *(const int *)((const char *)t2d + 0x18);
            int h = *(const int *)((const char *)t2d + 0x1C);
            if (SObjReadable(tArr) && w > 0 && h > 0 && w * h <= SB_MAX_TILES)
            {
                void **tp = (void **)((const char *)tArr + 0x20);
                SbTileSnap tmp[SB_MAX_TILES];
                memset(tmp, 0, sizeof(tmp));
                auto callInt = [](MethodInfo *m, void *obj) -> int {
                    if (!m || !obj) return 0;
                    Il2CppObject *r = ir::Invoke(m, obj, nullptr);
                    if (r && ir::Api().il2cpp_object_unbox)
                    {
                        const int *p = (const int *)ir::Api().il2cpp_object_unbox(r);
                        return p ? *p : 0;
                    }
                    return 0;
                };
                auto callBool = [](MethodInfo *m, void *obj) -> bool {
                    if (!m || !obj) return false;
                    Il2CppObject *r = ir::Invoke(m, obj, nullptr);
                    if (r && ir::Api().il2cpp_object_unbox)
                    {
                        const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(r);
                        return p && *p != 0;
                    }
                    return false;
                };
                for (int r = 0; r < h; ++r)
                {
                    for (int c = 0; c < w; ++c)
                    {
                        void *tile = nullptr;
                        if (g_mMapGetTile)
                        {
                            void *ta[2] = { &r, &c };
                            tile = ir::Invoke(g_mMapGetTile, map, ta);
                        }
                        else tile = tp[r * w + c];
                        if (!SObjReadable(tile)) continue;
                        SbTileSnap &s = tmp[r * w + c];
                        s.h    = (unsigned char)callInt(g_mTileGetH, tile);
                        s.bld  = (unsigned char)callInt(g_mTileGetBld, tile);
                        s.pass = (unsigned char)callInt(g_mTileGetPass, tile);
                        if (callBool(g_mTileIsStart, tile)) s.kind = 1;
                        else if (callBool(g_mTileIsEnd, tile)) s.kind = 2;
                        else if (g_mTileGetKey)
                        {
                            Il2CppObject *ks = ir::Invoke(g_mTileGetKey, tile, nullptr);
                            char kb[32] = { 0 };
                            SCsToUtf8((Il2CppString *)ks, kb, sizeof(kb));
                            if (strstr(kb, "hole")) s.kind = 3;
                        }
                    }
                }
                SbLock();
                g_tileMapBc = bc;
                g_mapW = w;
                g_mapH = h;
                memcpy(g_tiles, tmp, (size_t)(w * h) * sizeof(SbTileSnap));
                SbUnlock();
            }
        }
    }

    if (g_stageEnemyN == 0)
    {
        void *sched = *(void **)((const char *)bc + g_offBcSched);
        void *dict  = SObjReadable(sched) ? *(void **)((const char *)sched + g_offSchedEnemyMap) : nullptr;
        void *entries = nullptr;
        int count = 0;
        if (SObjReadable(dict))
        {
            Il2CppClass *kDict = *(Il2CppClass **)dict;
            size_t offEnt = SFieldOff(kDict, "_entries", 0x18);
            if (offEnt == 0x18) offEnt = SFieldOff(kDict, "entries", 0x18);
            size_t offCnt = SFieldOff(kDict, "_count", 0x20);
            if (offCnt == 0x20) offCnt = SFieldOff(kDict, "count", 0x20);
            entries = *(void **)((const char *)dict + offEnt);
            count   = *(const int *)((const char *)dict + offCnt);
        }
        if (SObjReadable(entries) && count > 0)
        {
            Il2CppApi &api = ir::Api();
            int stride = api.il2cpp_array_element_size ? api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 40;
            if (stride < 24) stride = 40;
            SbStageEnemy tmpEn[SB_STAGE_EN_MAX];
            int enN = 0;
            const char *base = (const char *)entries + 0x20;
            for (int i = 0; i < count && i < 256 && enN < SB_STAGE_EN_MAX; ++i)
            {
                const char *ent = base + (size_t)i * (size_t)stride;
                if (*(const int *)ent < 0) continue;
                Il2CppString *ks = *(Il2CppString **)(ent + 0x08);
                if (!SObjReadable(ks)) continue;
                SbStageEnemy item;
                memset(&item, 0, sizeof(item));
                SCsToUtf8(ks, item.key, sizeof(item.key));
                if (!item.key[0]) continue;
                void *ed = *(void **)(ent + 0x10);
                if (SObjReadable(ed))
                {
                    SCsToUtf8(*(Il2CppString **)((const char *)ed + 0x10), item.name, sizeof(item.name));
                    item.motion = *(const int *)((const char *)ed + 0x34);
                }
                if (!item.name[0]) snprintf(item.name, sizeof(item.name), "%s", item.key);
                tmpEn[enN++] = item;
            }
            if (enN > 0)
            {
                SbLock();
                memcpy(g_stageEnemies, tmpEn, (size_t)enN * sizeof(SbStageEnemy));
                g_stageEnemyN = enN;
                SbUnlock();
                Log("[sb] 本关预加载敌人 %d 种", enN);
            }
        }
    }

    // 2. 采样场上存活单位（先采全阵营 Character，再采原生 Enemy）
    SbUnitSnap us[SB_MAX_UNITS];
    int un = 0;
    uint32_t seenUids[SB_MAX_UNITS];
    int seenN = 0;
    int allyCnt = 0, enemyCnt = 0;

    auto pushSnap = [&](void *u, bool isCh, bool isEn) {
        uint32_t uid = EntityUid(u);
        SbUnitSnap tmp;
        memset(&tmp, 0, sizeof(tmp));
        ReadEntityName(u, tmp.key, sizeof(tmp.key), tmp.name, sizeof(tmp.name), !isCh);
        if (strncmp(tmp.key, "trap_", 5) == 0 && (isCh || !IsDummyUid(uid))) return;

        SbUnitSnap &s = us[un];
        s = tmp;
        s.uid = uid;
        s.isChar = isCh ? 1 : 0;
        s.isEnemy = isEn ? 1 : 0;
        s.isDummy = (!isCh && isEn && IsDummyUid(s.uid)) ? 1 : 0;
        s.faction = isCh ? (unsigned char)GetUnitDuelFaction(u) : 0;
        if (isCh && g_mIsToken && UnboxBoolVal(ir::Invoke(g_mIsToken, u, nullptr)))
            s.isToken = 1;

        s.dir = (unsigned char)(*(const int *)((const char *)u + g_offEntDir));
        if (g_mGetMapPos)
        {
            Il2CppObject *v = ir::Invoke(g_mGetMapPos, u, nullptr);
            if (v && ir::Api().il2cpp_object_unbox)
            {
                const float *fp = (const float *)ir::Api().il2cpp_object_unbox(v);
                if (fp) { s.x = fp[0]; s.y = fp[1]; }
            }
        }
        if (g_mGetGridPos)
        {
            Il2CppObject *g = ir::Invoke(g_mGetGridPos, u, nullptr);
            if (g && ir::Api().il2cpp_object_unbox)
            {
                const int *gp = (const int *)ir::Api().il2cpp_object_unbox(g);
                if (gp) { s.row = gp[0]; s.col = gp[1]; }
            }
        }
        s.hp = (double)(*(const int64_t *)((const char *)u + g_offEntHp)) / SB_FP_ONE;
        s.es = (double)(*(const int64_t *)((const char *)u + g_offEntEs)) / SB_FP_ONE;
        if (g_mGetMaxHp)
        {
            Il2CppObject *r = ir::Invoke(g_mGetMaxHp, u, nullptr);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                if (vp) s.maxHp = (double)(*vp) / SB_FP_ONE;
            }
        }
        if (isCh && g_mGetSp)
        {
            Il2CppObject *r = ir::Invoke(g_mGetSp, u, nullptr);
            if (r && ir::Api().il2cpp_object_unbox)
            {
                const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                if (vp) s.sp = (float)((double)(*vp) / SB_FP_ONE);
            }
            s.maxSp = (float)(*(const int *)((const char *)u + g_offEntMaxSp));
        }
        void *attr = *(void **)((const char *)u + g_offEntAttr);
        if (SObjReadable(attr) && g_mAttrGetVal)
        {
            auto readAttr = [&](int at) -> int {
                int a = at;
                void *pa[1] = { &a };
                Il2CppObject *r = ir::Invoke(g_mAttrGetVal, attr, pa);
                if (r && ir::Api().il2cpp_object_unbox)
                {
                    const int64_t *vp = (const int64_t *)ir::Api().il2cpp_object_unbox(r);
                    if (vp) return (int)((double)(*vp) / SB_FP_ONE);
                }
                return 0;
            };
            s.atkVal = readAttr(1);
            s.defVal = readAttr(2);
            s.resVal = readAttr(3);
        }
        s.flags = SampleUnitFlags(u, isEn);
        UidListAdd(seenUids, seenN, SB_MAX_UNITS, uid);
        if (isEn) ++enemyCnt; else ++allyCnt;
        ++un;
    };

    {
        void *cbuf[96];
        int ccnt = CollectAllChars(cbuf, 96);
        for (int i = 0; i < ccnt && un < SB_MAX_UNITS; ++i)
        {
            void *u = cbuf[i];
            uint32_t uid = EntityUid(u);
            if (!uid || UidListHas(seenUids, seenN, uid)) continue;
            void *cd = *(void **)((const char *)u + g_offCharData);
            if (SObjReadable(cd) && *(const unsigned char *)((const char *)cd + 0x92) != 0) continue; // isHidden
            bool isEnSide = (EntitySide(u) == 2);
            pushSnap(u, true, isEnSide);
        }
    }
    {
        void *ebuf[96];
        int ecnt = CollectUnits(true, ebuf, 96);
        for (int i = 0; i < ecnt && un < SB_MAX_UNITS; ++i)
        {
            void *u = ebuf[i];
            uint32_t uid = EntityUid(u);
            if (!uid || UidListHas(seenUids, seenN, uid)) continue;
            if (!SInherits(u, g_kEnemy) || EntitySide(u) != 2 || IsPlayerSideUnit(u)) continue;
            if (!IsDummyUid(uid))
            {
                if (*(const unsigned char *)((const char *)u + g_offEnemyOptions) != 0) continue;      // Options.unharmful
                if (*(const unsigned char *)((const char *)u + g_offEnemyAlwaysHideHp) != 0) continue; // _alwaysHideHp
                if (*(const unsigned char *)((const char *)u + g_offEnemyDisableHud) != 0) continue;   // <disableUIHud>
                auto callBoolM = [&](MethodInfo *m) -> bool {
                    if (!m) return false;
                    return UnboxBoolVal(ir::Invoke(m, u, nullptr));
                };
                if (callBoolM(g_mEnemyUiHideFlag) || callBoolM(g_mEnemyDisableUnitHud)) continue;
                void *attr = *(void **)((const char *)u + g_offEntAttr);
                if (SObjReadable(attr) && g_mAttrGetFlag)
                {
                    auto chk = [&](int af) -> bool {
                        int a = af;
                        void *p[1] = { &a };
                        return UnboxBoolVal(ir::Invoke(g_mAttrGetFlag, attr, p));
                    };
                    if (chk(4 /*HIDDEN*/) || chk(20 /*DISABLE_COMBAT*/) ||
                        (chk(2 /*TARGET_FREE*/) && (chk(5 /*INVINCIBLE*/) || chk(3 /*BLOCK_FREE*/))))
                        continue;
                }
            }
            pushSnap(u, false, true);
        }
    }

    static int s_lastAlly = -1, s_lastEnemy = -1;
    if (allyCnt != s_lastAlly || enemyCnt != s_lastEnemy)
    {
        s_lastAlly = allyCnt; s_lastEnemy = enemyCnt;
        const char *feKey = "-", *feName = "-";
        if (enemyCnt > 0)
        {
            for (int i = 0; i < un; ++i)
            {
                if (us[i].isEnemy) { feKey = us[i].key; feName = us[i].name; break; }
            }
            Log("[sb] 小地图采样: 友=%d 敌=%d (首个敌=%s/%s)", allyCnt, enemyCnt, feKey, feName);
        }
        else
        {
            Log("[sb] 小地图采样: 友=%d 敌=%d", allyCnt, enemyCnt);
        }
    }

    SbLock();
    g_unitN = un;
    if (un > 0) memcpy(g_units, us, (size_t)un * sizeof(SbUnitSnap));
    SbUnlock();
}

} // namespace

// ---------------------------------------------------------------- 对外生命周期
void ArkSandboxReady()
{
    EnsureSbCs();
    HMODULE ga = GetModuleHandleA("GameAssembly.dll");

    g_kBc     = SFindClass("Torappu.Battle.BattleController", "Torappu.Battle", "BattleController");
    g_kUnit   = SFindClass("Torappu.Battle.Unit", "Torappu.Battle", "Unit");
    g_kChar   = SFindClass("Torappu.Battle.Character", "Torappu.Battle", "Character");
    g_kEnemy  = SFindClass("Torappu.Battle.Enemy", "Torappu.Battle", "Enemy");
    g_kEntity = SFindClass("Torappu.Battle.Entity", "Torappu.Battle", "Entity");
    g_kSched  = SFindClass("Torappu.Battle.Scheduler", "Torappu.Battle", "Scheduler");
    g_kMap    = SFindClass("Torappu.Battle.Map", "Torappu.Battle", "Map");
    g_kAttr   = SFindClass("Torappu.Battle.Attributes", "Torappu.Battle", "Attributes");

    auto findMethodWithParam0 = [&](Il2CppClass *k, const char *name, int argc, const char *p0Name) -> MethodInfo * {
        Il2CppApi &api = ir::Api();
        if (!k || !name || !api.il2cpp_class_get_methods) return nullptr;
        void *it = nullptr;
        MethodInfo *m = nullptr;
        while ((m = api.il2cpp_class_get_methods(k, &it)) != nullptr)
        {
            const char *mn = api.il2cpp_method_get_name ? api.il2cpp_method_get_name(m) : nullptr;
            if (!mn || strcmp(mn, name) != 0) continue;
            if ((int)api.il2cpp_method_get_param_count(m) != argc) continue;
            if (api.il2cpp_method_is_generic && api.il2cpp_method_is_generic(m)) continue;
            if (*(void **)m == nullptr) continue;
            Il2CppType *pt = api.il2cpp_method_get_param ? api.il2cpp_method_get_param(m, 0) : nullptr;
            Il2CppClass *pk = pt && api.il2cpp_class_from_type ? api.il2cpp_class_from_type(pt) : nullptr;
            const char *pnm = pk && api.il2cpp_class_get_name ? api.il2cpp_class_get_name(pk) : nullptr;
            if (pnm && strcmp(pnm, p0Name) == 0) return m;
        }
        return nullptr;
    };

    if (g_kBc)
    {
        g_offBcPlayerSide      = SFieldOff(g_kBc, "<playerSide>k__BackingField", 0x18);
        g_offBcMap             = SFieldOff(g_kBc, "_map", 0x28);
        g_offBcSched           = SFieldOff(g_kBc, "_scheduler", 0x30);
        g_offBcLevelData       = SFieldOff(g_kBc, "m_levelData", 0x160);
        g_offBcUnitMgr         = SFieldOff(g_kBc, "<unitManager>k__BackingField", 0x2C0);
        g_mBcCreateRuntimeInst = findMethodWithParam0(g_kBc, "CreateRuntimeInstance", 9, "AdvancedCharacterInst");
        g_mBcGetDeck           = findMethodWithParam0(g_kBc, "GetDeck", 1, "PlayerSide");
    }
    g_kUm = SFindClass("Torappu.Battle.UnitManager", "Torappu.Battle", "UnitManager");
    if (g_kUm)
    {
        g_offUmChars      = SFieldOff(g_kUm, "<characters>k__BackingField", 0x18);
        g_offUmEnemies    = SFieldOff(g_kUm, "<enemies>k__BackingField", 0x20);
        g_offUmTypEnemies = SFieldOff(g_kUm, "<typEnemies>k__BackingField", 0x30);
        g_offUmTypChars   = SFieldOff(g_kUm, "<typCharacters>k__BackingField", 0x38);
        g_mUmReg          = SFindMethod(g_kUm, "Register", 1);
        g_mUmUnreg        = SFindMethod(g_kUm, "Unregister", 1);
    }
    if (g_kMap)
    {
        g_offMapTiles2d   = SFieldOff(g_kMap, "_tiles", 0x30);
        g_offMapRoutes    = SFieldOff(g_kMap, "m_routes", 0x70);
        g_mMapGetTile     = SFindMethod(g_kMap, "GetTile", 2);
        g_mMapTryWorldPos = SFindMethod(g_kMap, "TryGetWorldPositionByGridPosition", 2);
        g_mMapGetWidth    = SFindMethod(g_kMap, "get_width", 0);
        g_mMapGetHeight   = SFindMethod(g_kMap, "get_height", 0);
    }
    if (g_kSched)
    {
        g_offSchedEnemyMap = SFieldOff(g_kSched, "m_enemyMap", 0xA8);
        g_mGenWaitRoute    = SFindMethod(g_kSched, "GenerateRuntimeTraceAndWaitRoute", 2);
        g_mGenTraceRoute   = SFindMethod(g_kSched, "GenerateRuntimeTraceRoute", 2);
        g_mGenRoute        = SFindMethod(g_kSched, "GenerateRuntimeRoute", 1);
        g_mSpawnWithRoute  = SFindMethod(g_kSched, "SpawnEnemyWithRoute", 8);
        g_mAddBlockGame    = SFindMethod(g_kSched, "AddBlockGameKey", 1);
        g_mRmBlockGame     = SFindMethod(g_kSched, "RemoveBlockGameKey", 1);
    }
    if (g_kEntity)
    {
        g_offEntHp      = SFieldOff(g_kEntity, "m_hp", 0x40);
        g_offEntEs      = SFieldOff(g_kEntity, "m_es", 0x48);
        g_offEntAttr    = SFieldOff(g_kEntity, "m_attributes", 0xB0);
        g_offEntDir     = SFieldOff(g_kEntity, "m_direction", 0xEC);
        g_offEntId      = SFieldOff(g_kEntity, "<id>k__BackingField", 0x148);
        g_offEntBuffCon = SFieldOff(g_kEntity, "<buffContainer>k__BackingField", 0x168);
        g_offEntMaxSp   = SFieldOff(g_kEntity, "<maxSp>k__BackingField", 0x178);

        g_mGetMaxHp      = SFindMethod(g_kEntity, "get_maxHp", 0);
        g_mGetSp         = SFindMethod(g_kEntity, "get_sp", 0);
        g_mSuicide       = SFindMethod(g_kEntity, "Suicide", 2);
        g_mAddBuff       = SFindMethod(g_kEntity, "AddBuff", 7);
        g_mRemoveBuff    = SFindMethod(g_kEntity, "RemoveBuff", 1);
        g_mSetHpDirectly     = SFindMethod(g_kEntity, "SetHpDirectly", 1);
        g_mEntitySetDir            = SFindMethod(g_kEntity, "set_direction", 1);
        g_mEntitySwitchSide        = SFindMethod(g_kEntity, "SwitchSide", 1);
        g_mEntityUpdateSideAndLayer = SFindMethod(g_kEntity, "UpdateSideAndLayer", 1);
        g_mEntitySetSp             = SFindMethod(g_kEntity, "set_sp", 1);
        g_mEntityEnsureMinSp = SFindMethod(g_kEntity, "EnsureMinSp", 1);

        // VisualObject methods
        Il2CppClass *kVo = SFindClass("Torappu.Battle.VisualObject", "Torappu.Battle", "VisualObject");
        if (kVo)
        {
            g_mGetMapPos  = SFindMethod(kVo, "get_mapPosition", 0);
            g_mGetGridPos = SFindMethod(kVo, "get_gridPosition", 0);
            MethodInfo *mSetP = nullptr;
            void *it = nullptr;
            Il2CppApi &api = ir::Api();
            while (api.il2cpp_class_get_methods && (mSetP = api.il2cpp_class_get_methods(kVo, &it)) != nullptr)
            {
                const char *mn = api.il2cpp_method_get_name(mSetP);
                if (!mn || strcmp(mn, "SetPosition") != 0 || api.il2cpp_method_get_param_count(mSetP) != 1) continue;
                Il2CppType *pt = api.il2cpp_method_get_param(mSetP, 0);
                Il2CppClass *pk = pt && api.il2cpp_class_from_type ? api.il2cpp_class_from_type(pt) : nullptr;
                const char *pnm = pk && api.il2cpp_class_get_name ? api.il2cpp_class_get_name(pk) : nullptr;
                if (pnm && strcmp(pnm, "GridPosition") == 0) { g_mSetGridPos = mSetP; break; }
            }
        }
    }
    if (g_kUnit)
    {
        g_mUnitSwitchSide = SFindMethod(g_kUnit, "SwitchSide", 1);
    }
    if (g_kChar)
    {
        g_offCharData      = SFieldOff(g_kChar, "<data>k__BackingField", 0x558);
        g_mIsPlayerChar    = SFindMethod(g_kChar, "get_isPlayerCharacter", 0);
        g_mIsToken         = SFindMethod(g_kChar, "get_isToken", 0);
        g_mCharHasSkill    = SFindMethod(g_kChar, "get_hasSkill", 0);
        g_mCharIsInSkill   = SFindMethod(g_kChar, "get_isInSkillState", 0);
        g_mCharGetSkill    = SFindMethod(g_kChar, "get_skill", 0);
        g_mCharOpTrigSkill = SFindMethod(g_kChar, "OpTrigSkill", 2);
        g_mCharRemoteTrig  = SFindMethod(g_kChar, "RemoteTrigSkill", 0);
        g_mCharFetchHost   = SFindMethod(g_kChar, "FetchHost", 0);
    }
    Il2CppClass *kBasicSkill = SFindClass("Torappu.Battle.BasicSkill", "Torappu.Battle", "BasicSkill");
    if (kBasicSkill)
    {
        g_mSkillIsOpTrig = SFindMethod(kBasicSkill, "IsOpTriggerable", 1);
        g_mSkillIsAffect = SFindMethod(kBasicSkill, "get_isAffecting", 0);
    }
    if (g_kEnemy)
    {
        g_offEnemyData         = SFieldOff(g_kEnemy, "<data>k__BackingField", 0x568);
        g_offEnemyAlwaysHideHp = SFieldOff(g_kEnemy, "_alwaysHideHp", 0x321);
        g_offEnemyDisableHud   = SFieldOff(g_kEnemy, "<disableUIHud>k__BackingField", 0x558);
        g_offEnemyOptions      = SFieldOff(g_kEnemy, "<options>k__BackingField", 0x570);
        g_mEnemyUiHideFlag     = SFindMethod(g_kEnemy, "get_uiHideFlag", 0);
        g_mEnemyDisableUnitHud = SFindMethod(g_kEnemy, "get_disableUIUnitHud", 0);
        g_mEnemyForcePos       = SFindMethod(g_kEnemy, "ForceSetPositionByWorldCoords", 1);
        g_mEnemySetDir         = SFindMethod(g_kEnemy, "SetBodyAndFaceDirection", 2);
        if (!g_mEnemySetDir && g_kEntity) g_mEnemySetDir = SFindMethod(g_kEntity, "SetBodyAndFaceDirection", 2);
    }
    if (g_kAttr)
    {
        g_mAttrGetVal       = SFindMethod(g_kAttr, "GetValue", 1);
        g_mAttrOverwriteRaw = SFindMethod(g_kAttr, "OverwriteRawData", 3);
        g_mAttrGetFlag      = SFindMethod(g_kAttr, "GetAbnormalFlag", 1);
        g_mAttrGetCombo     = SFindMethod(g_kAttr, "GetAbnormalCombo", 1);
    }

    Il2CppClass *kTile = SFindClass("Torappu.Battle.Tile", "Torappu.Battle", "Tile");
    if (kTile)
    {
        g_mTileGetH    = SFindMethod(kTile, "get_heightType", 0);
        g_mTileGetBld  = SFindMethod(kTile, "get_buildableType", 0);
        g_mTileGetPass = SFindMethod(kTile, "get_passableMask", 0);
        g_mTileIsStart = SFindMethod(kTile, "get_isStartPosTile", 0);
        g_mTileIsEnd   = SFindMethod(kTile, "get_isEndPosTile", 0);
        g_mTileGetKey    = SFindMethod(kTile, "get_tileKey", 0);
        g_mTileGetChar   = SFindMethod(kTile, "GetCharacter", 0);
        g_mTileIsLowland = SFindMethod(kTile, "get_isLowland", 0);
    }

    Il2CppClass *kResRouter = SFindClass("Torappu.Battle.ResourceRouter", "Torappu.Battle", "ResourceRouter");
    Il2CppClass *kResMgr    = SFindClass("Torappu.Resource.ResourceManager", "Torappu.Resource", "ResourceManager");
    if (kResRouter)
    {
        g_mEnemyResPath = SFindMethod(kResRouter, "GetEnemyPath", 1);
        g_mCharResPath  = SFindMethod(kResRouter, "GetCharacterPath", 1);
        g_mTokResPath   = SFindMethod(kResRouter, "GetTokenPath", 1);
        g_mEquipResPath = SFindMethod(kResRouter, "GetEquipPath", 1);
        g_mSkillResPath = SFindMethod(kResRouter, "GetSkillPath", 1);
        g_mSkinResPath  = SFindMethod(kResRouter, "GetSkinPath", 3);
    }
    if (kResMgr)
    {
        g_mResLoadAsync   = SFindMethod(kResMgr, "LoadAsync", 1);
        g_mResLoad        = SFindMethod(kResMgr, "Load", 1);
        g_mResCheckExists = SFindMethod(kResMgr, "CheckExists", 1);
    }
    g_kEnemyDb   = SFindClass("Torappu.EnemyDB", "Torappu", "EnemyDB");
    if (g_kEnemyDb) g_mEnemyDbTryGet = SFindMethod(g_kEnemyDb, "TryGet", 3);
    g_kEnemyHbDb = SFindClass("Torappu.EnemyHandBookDB", "Torappu", "EnemyHandBookDB");

    g_kCharDb = SFindClass("Torappu.CharacterDB", "Torappu", "CharacterDB");
    if (g_kCharDb)
    {
        g_mCharDbTryGet    = SFindMethod(g_kCharDb, "CharUtilOnlyTryGetValue", 2);
        g_mCharDbTryGetAlt = SFindMethod(g_kCharDb, "TryGetValue", 2);
    }
    g_kCharData = SFindClass("Torappu.CharacterData", "Torappu", "CharacterData");
    if (g_kCharData)
    {
        g_offCdMaxPot = SFieldOff(g_kCharData, "maxPotentialLevel", 0xC4);
        g_offCdPhases = SFieldOff(g_kCharData, "phases", 0xE0);
        g_offCdSkills = SFieldOff(g_kCharData, "skills", 0xE8);
    }
    g_kAdvCharInst = SFindClass("Torappu.AdvancedCharacterInst", "Torappu", "AdvancedCharacterInst");
    if (g_kAdvCharInst)
    {
        g_mAdvCharInstCtor = SFindMethod(g_kAdvCharInst, ".ctor", 0);
        Il2CppApi &api = ir::Api();
        FieldInfo *fm = ArkReflectFindField(g_kAdvCharInst, "masterInfos", nullptr);
        if (fm && api.il2cpp_field_get_type && api.il2cpp_class_from_type && api.il2cpp_class_get_element_class)
        {
            Il2CppClass *ak = api.il2cpp_class_from_type(api.il2cpp_field_get_type(fm));
            if (ak)
            {
                g_kMasterInfo = api.il2cpp_class_get_element_class(ak);
                if (g_kMasterInfo) g_mMasterInfoCtor = SFindMethod(g_kMasterInfo, ".ctor", 0);
            }
        }
    }
    g_kBattleDataConv = SFindClass("Torappu.Battle.BattleDataConverter", "Torappu.Battle", "BattleDataConverter");
    if (g_kBattleDataConv)
    {
        g_mConvRuntimeChar = findMethodWithParam0(g_kBattleDataConv, "ConvertToRuntimeCharacterData", 4, "AdvancedCharacterInst");
        if (!g_mConvRuntimeChar) g_mConvRuntimeChar = SFindMethod(g_kBattleDataConv, "TouchCharacterData", 4);
        g_mConvCharData    = findMethodWithParam0(g_kBattleDataConv, "ConvertToCharacterData", 5, "AdvancedCharacterInst");
        g_mConvTokenData   = findMethodWithParam0(g_kBattleDataConv, "ConvertToTokenDataOrNull", 4, "BattleCharacterData");
        g_mBdcConvInternal = SFindMethod(g_kBattleDataConv, "_ConvertInternal", 8);
    }
    if (const ArkClassEntry *ceUe = ArkReflectFindClass("UniqueEquipPair"))
        g_kUniqueEquipPair = ceUe->klass;
    g_kDeck = SFindClass("Torappu.Battle.Deck", "Torappu.Battle", "Deck");
    if (g_kDeck)
    {
        g_offDeckCardMap   = SFieldOff(g_kDeck, "m_cardMap", 0x40);
        g_offDeckTokMap    = SFieldOff(g_kDeck, "m_tokenMap", 0x48);
        g_offDeckModifiers = SFieldOff(g_kDeck, "m_deckModifiers", 0x68);
        g_mDeckSpawnCard   = SFindMethod(g_kDeck, "SpawnCharacterOrToken", 12);
        g_mDeckPostMods    = SFindMethod(g_kDeck, "_PostProcessDeckModifiers", 1);

        Il2CppApi &api = ir::Api();
        const int totalCls = ArkReflectClassCount();
        for (int i = 0; i < totalCls; ++i)
        {
            const ArkClassEntry *ce = ArkReflectClassAt(i);
            if (!ce || !ce->klass || !ce->name) continue;
            if (strcmp(ce->name, "CharacterCard") != 0 && strcmp(ce->name, "TokenCard") != 0) continue;
            if (api.il2cpp_class_get_declaring_type && api.il2cpp_class_get_declaring_type(ce->klass) != g_kDeck) continue;
            if (strcmp(ce->name, "CharacterCard") == 0) g_kDeckCharCard = ce->klass;
            else if (strcmp(ce->name, "TokenCard") == 0) g_kDeckTokCard = ce->klass;
        }
        if (!g_kDeckCharCard) g_kDeckCharCard = SFindClass("Torappu.Battle.Deck.CharacterCard", nullptr, "CharacterCard");
        if (!g_kDeckTokCard)  g_kDeckTokCard  = SFindClass("Torappu.Battle.Deck.TokenCard", nullptr, "TokenCard");
        if (g_kDeckCharCard)
        {
            g_mCharCardCtor = SFindMethod(g_kDeckCharCard, ".ctor", 2);
            g_mCharCardInit = SFindMethod(g_kDeckCharCard, "Init", 1);
        }
        if (g_kDeckTokCard)
        {
            g_mTokCardCtor        = SFindMethod(g_kDeckTokCard, ".ctor", 2);
            g_mTokCardInit        = SFindMethod(g_kDeckTokCard, "Init", 1);
            g_mTokOnHostSpawned   = SFindMethod(g_kDeckTokCard, "OnHostSpawned", 0);
            g_mTokReadyNoCost     = SFindMethod(g_kDeckTokCard, "get_readyToSpawnWithoutCheckCost", 0);
            g_mTokIsMaxDeployed   = SFindMethod(g_kDeckTokCard, "get_isMaxDeployed", 0);
            g_mTokNotShowInDeck   = SFindMethod(g_kDeckTokCard, "get_notShowInDeck", 0);
            g_mCardIsHidden       = SFindMethod(g_kDeckTokCard, "get_isHidden", 0);
            g_mTokIsHiddenByState = SFindMethod(g_kDeckTokCard, "get_isHiddenByCardState", 0);
            g_mCardIsShowInList   = SFindMethod(g_kDeckTokCard, "get_isShowInCardList", 0);
            g_mCardIsShow         = SFindMethod(g_kDeckTokCard, "get_isShow", 0);
            g_mCardIsInHand       = SFindMethod(g_kDeckTokCard, "get_isInHand", 0);
            g_mCardIsAvailable    = SFindMethod(g_kDeckTokCard, "get_isAvailable", 0);
            g_mCardCheckBuildable = SFindMethod(g_kDeckTokCard, "CheckBuildable", 4);
        }
    }
    g_kPoolMgr = SFindClass("Torappu.ObjectPool.PoolManager", "Torappu.ObjectPool", "PoolManager");
    if (g_kPoolMgr)
    {
        g_offPoolAutoAdd = SFieldOff(g_kPoolMgr, "_autoAddMissingPool", 0x1A);
        g_mPoolMgrInst   = SFindMethod(g_kPoolMgr, "get_instance", 0);
    }
    g_kRouteData = SFindClass("Torappu.RouteData", "Torappu", "RouteData");
    if (g_kRouteData)
    {
        g_mRouteDataCtor = SFindMethod(g_kRouteData, ".ctor", 0);
        Il2CppApi &api = ir::Api();
        FieldInfo *fc = ArkReflectFindField(g_kRouteData, "checkpoints", nullptr);
        if (fc && api.il2cpp_field_get_type && api.il2cpp_class_from_type && api.il2cpp_class_get_element_class)
        {
            Il2CppClass *ak = api.il2cpp_class_from_type(api.il2cpp_field_get_type(fc));
            if (ak)
            {
                g_kCpData = api.il2cpp_class_get_element_class(ak);
                if (g_kCpData) g_mCpDataCtor = SFindMethod(g_kCpData, ".ctor", 0);
            }
        }
    }

    // 装 5 个新钩子（绝不碰已有钩子）
    auto hookM = [&](MethodInfo *m, uintptr_t rvaFb, void *detour, void **origOut) {
        void *fn = (m && *(void **)m) ? *(void **)m : (ga && rvaFb ? (void *)((char *)ga + rvaFb) : nullptr);
        if (fn && !*origOut) *origOut = il2cpp::hook::Detour(fn, detour);
    };
    auto hookDirectRva = [&](MethodInfo *m, uintptr_t rva, void *detour, void **origOut) {
        void *fn = (ga && rva) ? (void *)((char *)ga + rva) : ((m && *(void **)m) ? *(void **)m : nullptr);
        if (fn && !*origOut) *origOut = il2cpp::hook::Detour(fn, detour);
    };

    if (g_kBc)     hookM(SFindMethod(g_kBc, "OnTick", 0), 0x662D60, (void *)DetourOnTick, &g_origOnTick);
    if (g_kEntity) hookM(SFindMethod(g_kEntity, "ApplyModifier", 2), 0x733590, (void *)DetourApplyModifier, &g_origApplyMod);

    g_kRangeSelector  = SFindClass("Torappu.Battle.RangeSelector", "Torappu.Battle", "RangeSelector");
    g_kTargetSelector = SFindClass("Torappu.Battle.TargetSelector", "Torappu.Battle", "TargetSelector");
    if (g_kRangeSelector)
        hookM(SFindMethod(g_kRangeSelector, "DoFindTargets_DISPOSE", 1), 0xA91090, (void *)DetourRangeFindTargets, &g_origRangeFindTargets);
    if (g_kTargetSelector)
    {
        MethodInfo *mFindPos = findMethodWithParam0(g_kTargetSelector, "FindTargets_DISPOSE", 1, "Vector2");
        MethodInfo *mFindLoc = findMethodWithParam0(g_kTargetSelector, "FindTargets_DISPOSE", 1, "ILocatable");
        hookM(mFindPos, 0xA98360, (void *)DetourTsFindPos, &g_origTsFindPos);
        hookM(mFindLoc, 0xA98400, (void *)DetourTsFindLoc, &g_origTsFindLoc);
        hookM(SFindMethod(g_kTargetSelector, "ValidateTarget", 1), 0xA98810, (void *)DetourTsValidate, &g_origTsValidate);
        hookM(SFindMethod(g_kTargetSelector, "ValidateTarget", 6), 0xA98C90, (void *)DetourTsValidateStatic, &g_origTsValidateStatic);
    }

    Il2CppClass *kTo = SFindClass("Torappu.Battle.TargetOptions", "Torappu.Battle", "TargetOptions");
    MethodInfo *mVerifyDbg = kTo ? SFindMethod(kTo, "VerifyTarget", 2) : nullptr;
    if (kTo || ga)
    {
        // TargetOptions 为 ValueType，MethodInfo->methodPointer 可能是装箱包装 thunk，直连 RVA 确保拦截到全部未装箱调用
        hookDirectRva(nullptr, 0xA978D0, (void *)DetourTargetOptionsInit, &g_origTargetOptionsInit);
        hookDirectRva(mVerifyDbg, 0xA97AF0, (void *)DetourTargetVerify, &g_origTargetVerify);
        hookDirectRva(kTo ? SFindMethod(kTo, "VerifyTargetWithPlayerSide", 2) : nullptr, 0xA979F0, (void *)DetourTargetVerifyPs, &g_origTargetVerifyPs);
        hookDirectRva(kTo ? SFindMethod(kTo, "VerifyTargetWithoutCheckingTargetSide", 2) : nullptr, 0xA97A80, (void *)DetourTargetVerifyNoSide, &g_origTargetVerifyNoSide);
        hookDirectRva(kTo ? SFindMethod(kTo, "_VerifyAdvanced", 2) : nullptr, 0xA97F70, (void *)DetourTargetVerifyAdv, &g_origTargetVerifyAdv);
    }
    if (g_kUnit)
        hookM(SFindMethod(g_kUnit, "OnBorn", 0), 0xB45620, (void *)DetourUnitOnBorn, &g_origUnitOnBorn);
    if (g_kChar)
        hookM(SFindMethod(g_kChar, "_MoveLikeRespawn", 7), 0xAC75E0, (void *)DetourMoveLikeRespawn, &g_origMoveLikeRespawn);

    Il2CppClass *kHpSlider  = SFindClass("Torappu.Battle.UI.UIHudCharHpSlider", "Torappu.Battle.UI", "UIHudCharHpSlider");
    Il2CppClass *kTxtSlider = SFindClass("Torappu.UI.UITextSlider", "Torappu.UI", "UITextSlider");
    if (kTxtSlider)
    {
        MethodInfo *mFill = SFindMethod(kTxtSlider, "SetFillAreaColor", 1);
        if (mFill && *(void **)mFill) g_fnSliderSetFillColor = *(void **)mFill;
    }
    if (!g_fnSliderSetFillColor && ga) g_fnSliderSetFillColor = (void *)((char *)ga + 0x16FAD10);
    if (kHpSlider || ga)
    {
        hookM(kHpSlider ? SFindMethod(kHpSlider, "SetHpSliderFillColorBySide", 0) : nullptr, 0x138F8E0, (void *)DetourCharHpSetColor, &g_origCharHpSetColor);
        hookM(kHpSlider ? SFindMethod(kHpSlider, "UpdatePlugin", 0) : nullptr, 0x138FA50, (void *)DetourCharHpUpdate, &g_origCharHpUpdate);
    }

    if (Il2CppClass *kMove = SFindClass("Torappu.Battle.BasicMovement", "Torappu.Battle", "BasicMovement"))
        g_mMoveIsAdj = SFindMethod(kMove, "get_movementAdjustable", 0);
    if (Il2CppClass *kProj = SFindClass("Torappu.Battle.Projectile", "Torappu.Battle", "Projectile"))
    {
        MethodInfo *mSrc = SFindMethod(kProj, "get_source", 0);
        if (mSrc && *(void **)mSrc) g_fnProjGetSource = *(void **)mSrc;
    }
    if (ga)
    {
        if (!g_fnProjGetSource)      g_fnProjGetSource      = (void *)((char *)ga + 0x972FC0);
        if (!g_fnAbilityGetOwner)    g_fnAbilityGetOwner    = (void *)((char *)ga + 0x60DFD0);
        if (!g_fnGetLayerMask)       g_fnGetLayerMask       = (void *)((char *)ga + 0xB6F760);
        if (!g_fnBehGetEnabled)      g_fnBehGetEnabled      = (void *)((char *)ga + 0x6ECCEC0);
        if (!g_fnBehSetEnabled)      g_fnBehSetEnabled      = (void *)((char *)ga + 0x6ECCF40);
        if (!g_fnCharGetBlockMode)   g_fnCharGetBlockMode   = (void *)((char *)ga + 0xACA230);
        if (!g_fnEntGetMotionMode)   g_fnEntGetMotionMode   = (void *)((char *)ga + 0x7462F0);
        if (!g_fnEntContainsBuff)    g_fnEntContainsBuff    = (void *)((char *)ga + 0x735170);
        if (!g_fnBuffGetSource)      g_fnBuffGetSource      = (void *)((char *)ga + 0x6D08C0);
        if (!g_fnBuffGetAbility)     g_fnBuffGetAbility     = (void *)((char *)ga + 0x6CF510);
        if (!g_fnBuffAddDerived)     g_fnBuffAddDerived     = (void *)((char *)ga + 0x6BFD10);
        if (!g_fnUnitGetCurMode)     g_fnUnitGetCurMode     = (void *)((char *)ga + 0xB4D040);
        if (!g_fnUnitGetRangeMode)   g_fnUnitGetRangeMode   = (void *)((char *)ga + 0xB443B0);
        if (!g_fnRangeCheckIn)       g_fnRangeCheckIn       = (void *)((char *)ga + 0x74DE70);
        if (!g_fnLiteCheckOverlapBox) g_fnLiteCheckOverlapBox = (void *)((char *)ga + 0xA22F70);
        if (!g_fnBbAssignFloat)      g_fnBbAssignFloat      = (void *)((char *)ga + 0x2379000);
        if (!g_fnBbGetFpDefault)     g_fnBbGetFpDefault     = (void *)((char *)ga + 0x2379E60);
        if (!g_fnBbGetStrDefault)    g_fnBbGetStrDefault    = (void *)((char *)ga + 0x237A130);
        if (!g_fnMathCompareFp)      g_fnMathCompareFp      = (void *)((char *)ga + 0x6A422A0);
        if (!g_fnTileLstGetOwner)    g_fnTileLstGetOwner    = (void *)((char *)ga + 0xFA0EC0);
        if (!g_fnTileLstBuffOnEnter) g_fnTileLstBuffOnEnter = (void *)((char *)ga + 0x1097DF0);
        if (!g_fnTileLstBuffToEnemy) g_fnTileLstBuffToEnemy = (void *)((char *)ga + 0x1098060);
        if (!g_fnTileLstClearEnter)  g_fnTileLstClearEnter  = (void *)((char *)ga + 0x1098B80);
        g_fnSnapGetEntity = (void *)((char *)ga + 0x109D720);
        g_fnModGetSource  = (void *)((char *)ga + 0x9559C0);
        if (!g_origDealWaveNext)     g_origDealWaveNext     = il2cpp::hook::Detour((void *)((char *)ga + 0x9BFB80),  (void *)DetourDealWaveMoveNext);
        if (!g_origDoSpawnNext)      g_origDoSpawnNext      = il2cpp::hook::Detour((void *)((char *)ga + 0x9C2340),  (void *)DetourDoSpawnMoveNext);
        if (!g_origIfDmgTargetSide)  g_origIfDmgTargetSide  = il2cpp::hook::Detour((void *)((char *)ga + 0x1219000), (void *)DetourIfDamageTargetSide);
        if (!g_origIfTargetExec)     g_origIfTargetExec     = il2cpp::hook::Detour((void *)((char *)ga + 0x121AAE0), (void *)DetourIfTargetExec);
        if (!g_origIfTargetSideExec) g_origIfTargetSideExec = il2cpp::hook::Detour((void *)((char *)ga + 0x121A920), (void *)DetourIfTargetSideExec);
        if (!g_origApplyElemPreproc) g_origApplyElemPreproc = il2cpp::hook::Detour((void *)((char *)ga + 0x116BCD0), (void *)DetourApplyElemPreproc);
        if (!g_origSelTrigValidate)  g_origSelTrigValidate  = il2cpp::hook::Detour((void *)((char *)ga + 0xADAD00),  (void *)DetourSelTrigValidate);
        if (!g_origRangedSelTrigVal) g_origRangedSelTrigVal = il2cpp::hook::Detour((void *)((char *)ga + 0xAD8380),  (void *)DetourRangedSelTrigVal);
        if (!g_origSelTrigHidden)    g_origSelTrigHidden    = il2cpp::hook::Detour((void *)((char *)ga + 0xADADE0),  (void *)DetourSelTrigHidden);
        if (!g_origProjValSetData)   g_origProjValSetData   = il2cpp::hook::Detour((void *)((char *)ga + 0xAD7F30),  (void *)DetourProjValSetData);
        if (!g_origProjValVerify)    g_origProjValVerify    = il2cpp::hook::Detour((void *)((char *)ga + 0xAD7FD0),  (void *)DetourProjValVerify);

        if (!g_origUmGetById)        g_origUmGetById        = il2cpp::hook::Detour((void *)((char *)ga + 0xB3D190),  (void *)DetourUmGetById);
        if (!g_origUmGetFirstByUid)  g_origUmGetFirstByUid  = il2cpp::hook::Detour((void *)((char *)ga + 0xB3DA40),  (void *)DetourUmGetFirstByUid);
        if (!g_origUmGetFirstByInst) g_origUmGetFirstByInst = il2cpp::hook::Detour((void *)((char *)ga + 0xB3D8E0),  (void *)DetourUmGetFirstByInst);
        if (!g_origUmGetByCardUid)   g_origUmGetByCardUid   = il2cpp::hook::Detour((void *)((char *)ga + 0xB3D310),  (void *)DetourUmGetByCardUid);
        if (!g_origUmTryGetById)     g_origUmTryGetById     = il2cpp::hook::Detour((void *)((char *)ga + 0xB3E440),  (void *)DetourUmTryGetById);
        if (!g_origUmTryGetByUid)    g_origUmTryGetByUid    = il2cpp::hook::Detour((void *)((char *)ga + 0xB3E600),  (void *)DetourUmTryGetByUid);

        if (!g_origInvDmgExec)       g_origInvDmgExec       = il2cpp::hook::Detour((void *)((char *)ga + 0x1161010), (void *)DetourInvDmgExec);
        if (!g_origGbIsTargetSide)   g_origGbIsTargetSide   = il2cpp::hook::Detour((void *)((char *)ga + 0x78B9B0),  (void *)DetourGbIsTargetSide);
        if (!g_origGbOnTick)         g_origGbOnTick         = il2cpp::hook::Detour((void *)((char *)ga + 0x78B4C0),  (void *)DetourGbOnTick);
        if (!g_origAuraOnTick)       g_origAuraOnTick       = il2cpp::hook::Detour((void *)((char *)ga + 0xFC5440),  (void *)DetourAuraOnTick);
        if (!g_origGlobalAuraOnTick) g_origGlobalAuraOnTick = il2cpp::hook::Detour((void *)((char *)ga + 0xFDB720),  (void *)DetourGlobalAuraOnTick);
        if (!g_origCharNonPhysAura)  g_origCharNonPhysAura  = il2cpp::hook::Detour((void *)((char *)ga + 0xFC8D10),  (void *)DetourCharNonPhysAuraOnTick);
        if (!g_origCertainSideFind)  g_origCertainSideFind  = il2cpp::hook::Detour((void *)((char *)ga + 0xA87E10),  (void *)DetourCertainSideFindTargets);
        if (!g_origCreateBuffInRange) g_origCreateBuffInRange = il2cpp::hook::Detour((void *)((char *)ga + 0x10F4DF0), (void *)DetourCreateBuffInRangeExec);
        if (!g_origCreateBuffCertSide) g_origCreateBuffCertSide = il2cpp::hook::Detour((void *)((char *)ga + 0x10FA0B0), (void *)DetourCreateBuffCertainSideExec);
        if (!g_origCheckHasEnemyRng) g_origCheckHasEnemyRng = il2cpp::hook::Detour((void *)((char *)ga + 0x1211B10), (void *)DetourCheckHasEnemyInRange);
        if (!g_origTileLstOnCasted)  g_origTileLstOnCasted  = il2cpp::hook::Detour((void *)((char *)ga + 0x1097590), (void *)DetourTileLstOnCasted);
        if (!g_origTileLstOnRefresh) g_origTileLstOnRefresh = il2cpp::hook::Detour((void *)((char *)ga + 0x1097B80), (void *)DetourTileLstOnRefresh);
        if (!g_origTileLstOnEnter)   g_origTileLstOnEnter   = il2cpp::hook::Detour((void *)((char *)ga + 0x1097960), (void *)DetourTileLstOnEnter);
        if (!g_origTileLstOnLeave)   g_origTileLstOnLeave   = il2cpp::hook::Detour((void *)((char *)ga + 0x1097A70), (void *)DetourTileLstOnLeave);
        if (!g_origAdvProjReset)     g_origAdvProjReset     = il2cpp::hook::Detour((void *)((char *)ga + 0xA82F70),  (void *)DetourAdvProjReset);
        if (!g_origAdvProjValidate)  g_origAdvProjValidate  = il2cpp::hook::Detour((void *)((char *)ga + 0xA830E0),  (void *)DetourAdvProjValidate);
        if (!g_origSpawnMultiSide)   g_origSpawnMultiSide   = il2cpp::hook::Detour((void *)((char *)ga + 0x11E56C0), (void *)DetourSpawnMultiSide);
        if (!g_origSpawnTileSide)    g_origSpawnTileSide    = il2cpp::hook::Detour((void *)((char *)ga + 0x1291EB0), (void *)DetourSpawnTileSide);
        if (!g_origWangSortCmp)      g_origWangSortCmp      = il2cpp::hook::Detour((void *)((char *)ga + 0xAB0910),  (void *)DetourWangSortCmp);
    }

    Log("[sb] 就绪 hooks=(onTick=%p applyMod=%p range=%p tsVal=%p tsVal6=%p toInit=%p verify=%p verifyNoSide=%p verifyAdv=%p ifSide=%p elemPre=%p selTr=%p projVal=%p born=%p respawn=%p) deck=(%p card=%p tok=%p get=%p sp=%p)",
        g_origOnTick, g_origApplyMod,
        g_origRangeFindTargets, g_origTsValidate, g_origTsValidateStatic,
        g_origTargetOptionsInit, g_origTargetVerify, g_origTargetVerifyNoSide, g_origTargetVerifyAdv,
        g_origIfDmgTargetSide, g_origApplyElemPreproc, g_origSelTrigValidate, g_origProjValSetData,
        g_origUnitOnBorn, g_origMoveLikeRespawn,
        (void *)g_kDeck, (void *)g_kDeckCharCard, (void *)g_kDeckTokCard,
        (void *)g_mBcGetDeck, (void *)g_mDeckSpawnCard);
}

void ArkSandboxTick() {}

void ArkSandboxPump()
{
    if (InterlockedCompareExchange(&g_inSbPump, 1, 0) != 0) return;
    const bool inBattle = g_kBc ? SMonoAlive(SReadSingleton(g_kBc)) : false;
    const bool safe = (InterlockedCompareExchange(&g_sbSafeTick, 0, 0) != 0) || !inBattle;

    if (safe && InterlockedExchange(&g_waveBlockSyncReq, 0))
    {
        void *bc = SReadSingleton(g_kBc);
        void *sched = SMonoAlive(bc) ? *(void **)((const char *)bc + g_offBcSched) : nullptr;
        if (SObjReadable(sched))
        {
            Il2CppString *k = SNewStr("ark_sb_wave");
            if (k)
            {
                void *a[1] = { k };
                if (g_wavePaused && g_mAddBlockGame) ir::Invoke(g_mAddBlockGame, sched, a);
                else if (!g_wavePaused && g_mRmBlockGame) ir::Invoke(g_mRmBlockGame, sched, a);
            }
        }
    }

    if (safe && InterlockedExchange(&g_dummyReq.pending, 0))
    {
        SbDummyReq req = g_dummyReq;
        ExecuteDummyReqOnGameThread(req);
    }
    if (safe) PollPendingDummy();

    if (safe && InterlockedExchange(&g_deployCharReq.pending, 0))
    {
        SbDeployCharReq req = g_deployCharReq;
        ExecuteDeployCharReqOnGameThread(req);
    }
    if (safe) PollPendingDeployChar();

    if (safe && InterlockedExchange(&g_duelCfgReq.pending, 0))
    {
        SbDuelCfgReq req = g_duelCfgReq;
        ExecuteDuelCfgReqOnGameThread(req);
    }
    if (safe && InterlockedExchange(&g_duelTeamReq.pending, 0))
    {
        SbDuelTeamReq req = g_duelTeamReq;
        ExecuteDuelTeamReqOnGameThread(req);
    }
    if (safe && InterlockedExchange(&g_duelStatsReq.pending, 0))
    {
        SbDuelStatsReq req = g_duelStatsReq;
        ExecuteDuelStatsReqOnGameThread(req);
    }
    if (safe && InterlockedExchange(&g_duelActReq.pending, 0))
    {
        SbDuelActReq req = g_duelActReq;
        ExecuteDuelActReqOnGameThread(req);
    }
    if (safe && InterlockedExchange(&g_castSkillReq.pending, 0))
    {
        SbCastSkillReq req = g_castSkillReq;
        ExecuteCastSkillReqOnGameThread(req);
    }

    if (safe)
    {
        MaintainDummiesAndPersist();
        MaintainDuelLoop();
    }

    // 仅当最近 4.5s 内有网页轮询时才每 250ms 刷新一次小地图快照
    const unsigned long now = GetTickCount();
    if (now - g_lastWebPollMs < 4500)
    {
        static unsigned long s_lastSnap = 0;
        if (now - s_lastSnap >= 250)
        {
            s_lastSnap = now;
            SampleBattleSnapshot();
        }
    }
    InterlockedExchange(&g_inSbPump, 0);
}

// ---------------------------------------------------------------- Web API
int ArkWebSbStateJson(int includeTiles, char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    g_lastWebPollMs = GetTickCount();

    void *bc = SReadSingleton(g_kBc);
    const bool live = SMonoAlive(bc);

    SbLock();
    const uint32_t curTick = (uint32_t)g_tickCounter;

    char emsg[256];
    SJsonEsc(emsg, sizeof(emsg), g_lastMsg);

    int o = 0;
    o += snprintf(out + o, (size_t)(cap - o),
        "{\"live\":%d,\"freeze\":%d,\"wavePaused\":%d,\"tick\":%u,"
        "\"msg\":\"%s\","
        "\"duel\":{\"on\":%d,\"phase\":%d,\"hpMul\":%.2f,\"initSp\":%d,\"autoSk\":%d,\"blue\":%d,\"red\":%d,\"f1\":%d,\"f2\":%d,\"f3\":%d,\"f4\":%d},"
        "\"map\":{\"w\":%d,\"h\":%d",
        live ? 1 : 0, g_stepFreeze ? 1 : 0, g_wavePaused ? 1 : 0, curTick,
        emsg,
        g_duelOn ? 1 : 0, g_duelPhase ? 1 : 0, g_duelHpMul, g_duelInitSpPct,
        (int)(InterlockedCompareExchange(&g_duelAutoSkill, 0, 0) & 0x1F),
        g_duelBlueAlive, g_duelRedAlive, g_duelFacAlive[1], g_duelFacAlive[2], g_duelFacAlive[3], g_duelFacAlive[4],
        g_mapW, g_mapH);

    if (includeTiles && g_mapW > 0 && g_mapH > 0)
    {
        o += snprintf(out + o, (size_t)(cap - o), ",\"tiles\":[");
        int tot = g_mapW * g_mapH;
        for (int i = 0; i < tot && o + 24 < cap; ++i)
        {
            const SbTileSnap &t = g_tiles[i];
            int packed = (int)t.h | ((int)t.bld << 2) | ((int)t.pass << 4) | ((int)t.kind << 6);
            o += snprintf(out + o, (size_t)(cap - o), "%s%d", i ? "," : "", packed);
        }
        o += snprintf(out + o, (size_t)(cap - o), "]");
    }
    o += snprintf(out + o, (size_t)(cap - o), "},\"units\":[");

    for (int i = 0; i < g_unitN && o + 240 < cap; ++i)
    {
        const SbUnitSnap &u = g_units[i];
        char ek[96], enm[128];
        SJsonEsc(ek, sizeof(ek), u.key);
        SJsonEsc(enm, sizeof(enm), u.name);
        int autoSk = SbUnitAutoSkGetLocked(u.uid) ? 1 : 0;
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"uid\":%u,\"ch\":%d,\"en\":%d,\"tok\":%d,\"dum\":%d,\"dir\":%d,\"fac\":%d,\"autoSk\":%d,"
            "\"r\":%d,\"c\":%d,\"x\":%.2f,\"y\":%.2f,"
            "\"hp\":%.0f,\"mhp\":%.0f,\"es\":%.0f,\"sp\":%.1f,\"msp\":%.0f,"
            "\"atk\":%d,\"def\":%d,\"res\":%d,\"fl\":%u,\"k\":\"%s\",\"n\":\"%s\"}",
            i ? "," : "", u.uid, (int)u.isChar, (int)u.isEnemy, (int)u.isToken, (int)u.isDummy, (int)u.dir, (int)u.faction, autoSk,
            u.row, u.col, u.x, u.y, u.hp, u.maxHp, u.es, u.sp, u.maxSp,
            u.atkVal, u.defVal, u.resVal, u.flags, ek, enm);
    }

    o += snprintf(out + o, (size_t)(cap - o), "],\"dps\":[");
    for (int i = 0; i < g_dpsN && o + 240 < cap; ++i)
    {
        const SbDpsEntry &d = g_dps[i];
        char eid[96], enm[128];
        SJsonEsc(eid, sizeof(eid), d.id);
        SJsonEsc(enm, sizeof(enm), d.name);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"id\":\"%s\",\"n\":\"%s\",\"team\":%d,\"tot\":%.0f,\"phys\":%.0f,\"mag\":%.0f,"
            "\"true\":%.0f,\"elem\":%.0f,\"heal\":%.0f,\"taken\":%.0f,\"hits\":%d}",
            i ? "," : "", eid, enm, (int)d.team, d.totalDmg, d.physDmg, d.magDmg, d.trueDmg, d.elemDmg,
            d.healTotal, d.takenTotal, d.hits);
    }
    o += snprintf(out + o, (size_t)(cap - o), "],\"stageEnemies\":[");
    for (int i = 0; i < g_stageEnemyN && o + 180 < cap; ++i)
    {
        char ek[96], en[96];
        SJsonEsc(ek, sizeof(ek), g_stageEnemies[i].key);
        SJsonEsc(en, sizeof(en), g_stageEnemies[i].name);
        o += snprintf(out + o, (size_t)(cap - o),
            "%s{\"k\":\"%s\",\"n\":\"%s\",\"m\":%d}",
            i ? "," : "", ek, en, g_stageEnemies[i].motion);
    }
    o += snprintf(out + o, (size_t)(cap - o), "]}");
    SbUnlock();
    return o;
}

int ArkWebSbTime(int freeze, int stepFrames, float speed, int speedOn, char *out, int cap)
{
    if (freeze >= 0)
    {
        InterlockedExchange(&g_stepFreeze, freeze ? 1 : 0);
        if (!freeze) InterlockedExchange(&g_stepBudget, 0);
    }
    if (stepFrames > 0)
    {
        InterlockedExchange(&g_stepFreeze, 1);
        if (stepFrames > 120) stepFrames = 120;
        InterlockedExchangeAdd(&g_stepBudget, stepFrames);
    }
    if (speedOn >= 0) ArkBattleSet("speedOn", speedOn ? 1.0f : 0.0f);
    if (speed > 0.0f) ArkBattleSet("speed", speed);
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbWave(int pause, char *out, int cap)
{
    if (pause >= 0)
    {
        InterlockedExchange(&g_wavePaused, pause ? 1 : 0);
        InterlockedExchange(&g_waveBlockSyncReq, 1);
        SetSbMsg(pause ? "已暂停原版波次出怪（本局可无限打桩测试）" : "已恢复原版波次出怪");
    }
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbDummy(const char *action, int row, int col, int hp, int def, int res,
                  int weight, int lockHp, int dir, const char *enemyKey, char *out, int cap)
{
    snprintf(g_dummyReq.action, sizeof(g_dummyReq.action), "%s", action && action[0] ? action : "spawn");
    g_dummyReq.row    = row;
    g_dummyReq.col    = col;
    g_dummyReq.hp     = hp > 0 ? hp : 10000000;
    g_dummyReq.def    = def >= 0 ? def : 500;
    g_dummyReq.res    = res >= 0 ? res : 30;
    g_dummyReq.weight = weight >= 0 ? weight : 5;
    g_dummyReq.lockHp = lockHp ? 1 : 0;
    g_dummyReq.dir    = (dir >= 0 && dir <= 3) ? dir : -1;
    snprintf(g_dummyReq.enemyKey, sizeof(g_dummyReq.enemyKey), "%s", enemyKey ? enemyKey : "");
    if (!strcmp(g_dummyReq.action, "clear")) SetSbMsg("已提交清桩请求…");
    else if (!strcmp(g_dummyReq.action, "spawn_normal")) SetSbMsg("正在投放原版敌人…");
    else if (!strcmp(g_dummyReq.action, "spawn_orig")) SetSbMsg("正在投放原版数值木桩…");
    else SetSbMsg("正在投放自定义木桩…");
    InterlockedExchange(&g_dummyReq.pending, 1);
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbDpsReset(char *out, int cap)
{
    SbLock();
    g_dpsN = 0;
    memset(g_dps, 0, sizeof(g_dps));
    SbUnlock();
    SetSbMsg("已清零伤害与治疗承伤记录");
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbDuelCfg(int on, int phase, float hpMul, int initSpPct, int autoSkill, char *out, int cap)
{
    const LONG seq = SbMsgSeqNow();
    g_duelCfgReq.on        = on;
    g_duelCfgReq.phase     = phase;
    g_duelCfgReq.hpMul     = (hpMul > 0.0f) ? (hpMul > 100.0f ? 100.0f : hpMul) : -1.0f;
    g_duelCfgReq.initSpPct = (initSpPct >= -1 && initSpPct <= 100) ? initSpPct : -2;
    g_duelCfgReq.autoSkill = (autoSkill >= 0 && autoSkill <= 31) ? autoSkill : -1;
    InterlockedExchange(&g_duelCfgReq.pending, 1);
    SbWaitMsgSeq(seq, 300);
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbDuelTeam(uint32_t uid, int team, char *out, int cap)
{
    if (!uid) return ArkWebSbStateJson(0, out, cap);
    const LONG seq = SbMsgSeqNow();
    g_duelTeamReq.uid  = uid;
    g_duelTeamReq.team = team;
    InterlockedExchange(&g_duelTeamReq.pending, 1);
    if (!SbWaitMsgSeq(seq, 300))
        SetSbMsg("阵营设定已排队，将在下一战斗帧生效");
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbDuelAction(const char *action, char *out, int cap)
{
    const LONG seq = SbMsgSeqNow();
    snprintf(g_duelActReq.action, sizeof(g_duelActReq.action), "%s", (action && action[0]) ? action : "start");
    InterlockedExchange(&g_duelActReq.pending, 1);
    if (!SbWaitMsgSeq(seq, 500))
        SetSbMsg("指令已排队，将在下一战斗帧生效（若已暂停请先取消暂停）");
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbDuelStats(uint32_t uid, double hp, double atk, double def, double res, int reset, char *out, int cap)
{
    if (!uid) return ArkWebSbStateJson(0, out, cap);
    const LONG seq = SbMsgSeqNow();
    g_duelStatsReq.uid   = uid;
    g_duelStatsReq.hp    = hp;
    g_duelStatsReq.atk   = atk;
    g_duelStatsReq.def   = def;
    g_duelStatsReq.res   = res;
    g_duelStatsReq.reset = reset ? 1 : 0;
    InterlockedExchange(&g_duelStatsReq.pending, 1);
    if (!SbWaitMsgSeq(seq, 300))
        SetSbMsg("属性修改已排队，将在下一战斗帧生效");
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbDeployChar(const char *charId, int phase, int level, int pot, int skill, int skillLvl,
                       int row, int col, int dir, int team, const char *skinId,
                       const char *equipId, int equipLv, char *out, int cap)
{
    if (!charId || !charId[0])
    {
        SetSbMsg("请选择要部署的干员");
        return ArkWebSbStateJson(0, out, cap);
    }
    snprintf(g_deployCharReq.charId, sizeof(g_deployCharReq.charId), "%s", charId);
    snprintf(g_deployCharReq.skinId, sizeof(g_deployCharReq.skinId), "%s", (skinId && skinId[0]) ? skinId : "");
    snprintf(g_deployCharReq.equipId, sizeof(g_deployCharReq.equipId), "%s", (equipId && equipId[0]) ? equipId : "");
    g_deployCharReq.equipLv  = (equipLv >= 0 && equipLv <= 3) ? equipLv : 0;
    g_deployCharReq.phase    = phase;
    g_deployCharReq.level    = level;
    g_deployCharReq.pot      = pot;
    g_deployCharReq.skill    = skill;
    g_deployCharReq.skillLvl = skillLvl;
    g_deployCharReq.row      = row;
    g_deployCharReq.col      = col;
    g_deployCharReq.dir      = dir;
    g_deployCharReq.team     = (team >= 0 && team <= 4) ? team : 0;
    SetSbMsg("正在按指定练度构建并部署干员…");
    InterlockedExchange(&g_deployCharReq.pending, 1);
    return ArkWebSbStateJson(0, out, cap);
}

int ArkWebSbCastSkill(uint32_t uid, const char *uidsCsv, const char *action, char *out, int cap)
{
    const char *act = (action && action[0]) ? action : "cast";
    uint32_t parsed[64];
    int pn = 0;
    if (uidsCsv && uidsCsv[0])
    {
        const char *p = uidsCsv;
        while (*p && pn < 64)
        {
            while (*p && (*p == ',' || *p == ' ' || *p == ';')) ++p;
            if (!*p) break;
            char *endp = nullptr;
            unsigned long v = strtoul(p, &endp, 10);
            if (endp == p) { ++p; continue; }
            if (v != 0) parsed[pn++] = (uint32_t)v;
            p = endp;
        }
    }
    const bool isGlobal = (!strcmp(act, "auto_clear") || !strcmp(act, "cast_all") || !strcmp(act, "auto_all_on"));
    if (!isGlobal && !uid && pn == 0)
    {
        SetSbMsg("请先勾选至少一名我方干员");
        return ArkWebSbStateJson(0, out, cap);
    }
    const LONG seq = SbMsgSeqNow();
    g_castSkillReq.uid = uid;
    g_castSkillReq.uidCount = pn;
    for (int i = 0; i < pn; ++i) g_castSkillReq.uids[i] = parsed[i];
    snprintf(g_castSkillReq.action, sizeof(g_castSkillReq.action), "%s", act);
    InterlockedExchange(&g_castSkillReq.pending, 1);
    if (!SbWaitMsgSeq(seq, 350))
        SetSbMsg("开技指令已排队，将在下一战斗帧执行（若已暂停请先取消暂停）");
    return ArkWebSbStateJson(0, out, cap);
}
