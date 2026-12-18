// panels/battle_tools.cpp —— 战斗增强（全局生效，含卫戍协议）
// ============================================================================
// 设计要点：
//   · 所有效果都是「钩子拦截」或「一次性动作」，不做轮询、不枚举 GC
//     （在非注册线程上调 ArkGcEnumObjects 会触发 Fatal error in GC）
//   · 玩家 / 敌人 / 战斗控制器全部由钩子被动记录，零额外开销
//   · 设置写在游戏目录 arktools_settings.ini，启动器负责与 DLL 同目录同步
// ============================================================================
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>

#include "il2cpp/il2cpp_runtime.h"
#include "hook/il2cpp_hook.h"
#include "core/log.h"
#include "core/reflect.h"
#include "core/gcobj.h"
#include "mod_config.h"
#include "panels/battle_tools.h"
#include "panels/sandbox_lab.h"

/*@NSALIAS@*/namespace ir = il2cpp::runtime;

namespace
{
// ---------------------------------------------------------------- 设置
volatile LONG g_inv = 0;          // 干员无敌
volatile LONG g_infSp = 0;        // 无限技力
volatile LONG g_infCard = 0;      // 无限卡牌
volatile LONG g_zeroCost = 0;     // 无限费用
volatile LONG g_noRedeploy = 0;   // 无再部署时间
volatile LONG g_anyDeploy = 0;    // 不限部署位置（地图任意地块可部署）
volatile LONG g_autoSkill = 0;    // 自动开技能（我方干员满技力自动释放手动技能）
volatile LONG g_enemyHpNum = 0;   // 怪物血条显示具体数值（123/123）
volatile LONG g_infLimit = 0;     // 无限部署位（可部署人数恒为 99，不扣减）
volatile LONG g_noLeak = 0;       // 蓝门漏怪不掉血（拦截负向生命值扣减）
volatile LONG g_redeployFlushReq = 0; // 开启无再部署时立刻结束正在冷却的卡牌
volatile LONG g_atkOn = 0, g_defOn = 0, g_resOn = 0, g_speedOn = 0;
volatile LONG g_aspdOn = 0;                                   // 攻速倍率
float g_atkMul = 1.0f, g_defMul = 1.0f, g_resVal = -1.0f, g_speed = 1.0f;
float g_aspdMul = 1.0f;

// 「精确值」通道：手动填的**绝对数值**（-1 = 未设置，退回用滑块倍率）。
// 滑块永远是倍率，数字框永远是绝对值 —— 两条通道互不干扰，绝对值优先。
float g_atkAbs = -1.0f, g_defAbs = -1.0f, g_aspdAbs = -1.0f;

// Torappu.AttributeType 的数值。
// dump.cs 里枚举只列了名字（`abstract class AttributeType : Enum` + `const`），没有值，
// 所以启动时用反射读枚举静态字面量，读不到才退回声明顺序（ATK=1/DEF=2/RES=3/ASPD=7）。
static int g_typeRtk = 1, g_typeDef = 2, g_typeRes = 3, g_typeRspd = 7;

// 无限费用：接管底层 BattleCostManager（真值 + 判定）与外层 BattleController
static Il2CppClass *g_costMgrCls = nullptr;
static MethodInfo *g_mGetCost = nullptr, *g_mSetCost = nullptr;
static MethodInfo *g_mGetMaxCost = nullptr, *g_mBcIsCostEnough = nullptr;
static MethodInfo *g_mMgrGetCost = nullptr, *g_mMgrSetCost = nullptr;
static MethodInfo *g_mMgrGetMaxCost = nullptr, *g_mMgrIsCostEnough = nullptr;
void *g_origGetCost = nullptr, *g_origSetCost = nullptr;
static void *g_origBcIsCostEnough = nullptr;
static void *g_origMgrSetCost = nullptr, *g_origMgrIsCostEnough = nullptr;
static volatile LONG g_costSideHint = -1;        // GetCost 实际收到的 side（自校准，默认回退 0）
static volatile LONG g_costFillReq = 0;          // 刚打开开关时立即在游戏线程补满一次

volatile LONG g_killReq = 0, g_winReq = 0;
volatile LONG g_killLeft = 0;       // 杀戮光环剩余批次数（每 tick 只杀几个，避免重入）
volatile LONG g_tsReq = 0;          // 需要立刻应用倍速
volatile LONG g_cfgDirty = 0;       // 设置改过，待落盘
float g_gameTs = 1.0f;              // 游戏自己想要的 timeScale（detour 里记录）
volatile LONG g_tsRestoreReq = 0;   // 需要把 timeScale 恢复成游戏自己的值
volatile LONG g_selfTsWrite = 0;    // 正在由我们自己写 timeScale（避免污染 g_gameTs）
volatile LONG g_spFreezeReq = 0;    // 需要在游戏线程固化技力
volatile LONG g_cardNotify = 0;     // 需要通知牌堆 UL 刷新（次数）
volatile LONG g_undCall = 0, g_undHit = 0, g_hpCall = 0, g_hpBlock = 0;
volatile LONG g_spWrite = 0, g_spEnoughHit = 0, g_cardReset = 0, g_cardHold = 0;
// 属性倍率诊断：GetValue 被调次数 / 通过玩家属性过滤的次数 / 见过的不重复属性对象数
volatile LONG g_attrCall = 0, g_attrPass = 0, g_attrSeen = 0;

const double FP_ONE = 4294967296.0;

// ---------------------------------------------------------------- 句柄
Il2CppClass *g_chCls = nullptr;
Il2CppClass *g_enCls = nullptr;
Il2CppClass *g_bcCls = nullptr;
Il2CppClass *g_attrCls = nullptr;
Il2CppClass *g_skillCls = nullptr;
Il2CppClass *g_deckCls = nullptr;
Il2CppClass *g_cardCls = nullptr;
Il2CppClass *g_tileCls = nullptr;
Il2CppClass *g_buildCondCls = nullptr;
MethodInfo *g_mTileIsHidden = nullptr;
MethodInfo *g_mTileGetChar = nullptr;
static void *g_origCardCheckBuildable = nullptr;
static void *g_origBuildCondCheck7 = nullptr;
static void *g_origBuildCondCheck8 = nullptr;
static void *g_origGetCharLimit = nullptr;
static void *g_origGetRemCharCnt = nullptr;
static void *g_origModifyCharLimit = nullptr;
static void *g_origModifyLifePoint = nullptr;

MethodInfo *g_mGetValue = nullptr, *g_mSetHp = nullptr, *g_mGetHp = nullptr;
MethodInfo *g_mGetSp = nullptr, *g_mSetSp = nullptr, *g_mGetMaxSp = nullptr;
MethodInfo *g_mSwitchDead = nullptr;       // Enemy.SwitchToDeadState() RVA 0xRC3D10（SDK 确认）
MethodInfo *g_mSuicide = nullptr;          // Entity.Suicide(bool noSource, bool skipReborn) —— 真正的死亡入口
MethodInfo *g_mBcSetTs = nullptr, *g_mFinish = nullptr, *g_mMarkWin = nullptr;
// UnityEngine.Time.set_timeScale —— 只在我们**退出倍速**时用来把全局时间缩放压回 1.0。
// 战斗内的倍速不走这一层（那会让整个游戏一起加速），走 BattleController.set_timeScale。
MethodInfo *g_mUnityTs = nullptr;
static void (*g_fnUnitySetTs)(float) = nullptr;
MethodInfo *g_mLsPlayerChar = nullptr;      // Character.get_isPlayerCharacter —— 真正区分敌我
MethodInfo *g_mLsToken = nullptr;           // Character.get_isToken —— 装置/召唤物

// 自动开技能句柄（与 sandbox_lab 同源接口）
static MethodInfo *g_mBcGetUnitMgr = nullptr;
static size_t      g_offBcPlayerSide = 0x18;
static size_t      g_offUmChars = 0x18;
static size_t      g_offUmTypChars = 0x38;
static size_t      g_offEntMaxSp = 0x178;
static MethodInfo *g_mCharHasSkill = nullptr;
static MethodInfo *g_mCharIsInSkill = nullptr;
static MethodInfo *g_mCharGetSkill = nullptr;
static MethodInfo *g_mCharOpTrigSkill = nullptr;
static MethodInfo *g_mCharRemoteTrig = nullptr;
static MethodInfo *g_mSkillIsOpTrig = nullptr;
static MethodInfo *g_mSkillIsAffect = nullptr;
static MethodInfo *g_mSkillDataSpCost = nullptr;
static uint32_t    g_autoSkCdUid[64] = { 0 };
static DWORD       g_autoSkCdTick[64] = { 0 };
static int         g_autoSkCdCur = 0;

// 怪物血条显数字句柄（利用原版 UITextSlider 内置 A_SLASH_B 模式）
static Il2CppClass *g_kEnemyHpSlider = nullptr;
static void        *g_origEnemyHpUpdate = nullptr;
static Il2CppClass *g_kUnityObj = nullptr;
static Il2CppClass *g_kUnityGo = nullptr;
static Il2CppClass *g_kUnityComp = nullptr;
static Il2CppClass *g_kUnityTf = nullptr;
static Il2CppClass *g_kUnityRectTf = nullptr;
static Il2CppClass *g_kUnityFont = nullptr;
static Il2CppClass *g_kUnityRes = nullptr;
static Il2CppClass *g_kUiText = nullptr;
static Il2CppClass *g_kUiShadow = nullptr;
static MethodInfo  *g_mGoCtorStr = nullptr;
static MethodInfo  *g_mGoAddComp = nullptr;
static MethodInfo  *g_mGoSetActive = nullptr;
static MethodInfo  *g_mGoGetActiveSelf = nullptr;
static MethodInfo  *g_mGoGetTf = nullptr;
static MethodInfo  *g_mCompGetTf = nullptr;
static MethodInfo  *g_mCompGetGo = nullptr;
static MethodInfo  *g_mTfSetParent = nullptr;
static MethodInfo  *g_mTfSetLocalScale = nullptr;
static MethodInfo  *g_mRtSetAnchorMin = nullptr;
static MethodInfo  *g_mRtSetAnchorMax = nullptr;
static MethodInfo  *g_mRtSetPivot = nullptr;
static MethodInfo  *g_mRtSetAnchoredPos = nullptr;
static MethodInfo  *g_mRtSetSizeDelta = nullptr;
static MethodInfo  *g_mObjFindOfType = nullptr;
static MethodInfo  *g_mObjGetName = nullptr;
static MethodInfo  *g_mResGetBuiltin = nullptr;
static MethodInfo  *g_mResFindAll = nullptr;
static MethodInfo  *g_mFontGetDynamic = nullptr;
static MethodInfo  *g_mFontHasChar = nullptr;
static MethodInfo  *g_mTextGetFont = nullptr;
static MethodInfo  *g_mTextSetFont = nullptr;
static MethodInfo  *g_mTextSetFontSize = nullptr;
static MethodInfo  *g_mTextSetAlign = nullptr;
static MethodInfo  *g_mTextSetHOver = nullptr;
static MethodInfo  *g_mTextSetVOver = nullptr;
static MethodInfo  *g_mGraphicSetRay = nullptr;
static MethodInfo  *g_mGraphicSetColor = nullptr;
static MethodInfo  *g_mGraphicGetRt = nullptr;
static MethodInfo  *g_mShadowSetColor = nullptr;
static MethodInfo  *g_mShadowSetDist = nullptr;
static void        *g_cachedUiFont = nullptr;
static char         g_cachedUiFontName[96] = { 0 };
static bool         g_cachedUiFontExact = false; // 是否已命中费用/等级专用数字字体

static Il2CppClass *g_kUiCostPanel = nullptr;
static Il2CppClass *g_kUiCard = nullptr;
static Il2CppClass *g_kUiCharCardPanel = nullptr;

// 卫戍协议状态检测（基于 BattleController.get_isAutoChessMode()，普通关绝不误判）
static MethodInfo  *g_mBcIsAutoChess = nullptr;
static volatile LONG g_inAutoChess = 0;

void *g_origGetValue = nullptr, *g_origUndeadable = nullptr;
void *g_origGetSp = nullptr, *g_origSetHp = nullptr, *g_origSetSp = nullptr;
void *g_origGetHp = nullptr;
static void *g_origBcOnDestroy = nullptr;
void *g_origSpEnough = nullptr, *g_origSpCostZero = nullptr, *g_origBcSetTs = nullptr;
void *g_origCardSetState = nullptr, *g_origCardCost = nullptr, *g_origCardReady = nullptr;
void *g_origDeployCost = nullptr;      // Deck.ApplyDeployCostPostDelta（static，部署时真正扣费）
void *g_origRemainCnt = nullptr;       // Deck_Card.get_remainingCnt
void *g_origRespawnTime = nullptr;     // Deck_Card.get_respawnRemainingTime
void *g_origReadyNoCost = nullptr;     // Deck_Card.get_readyToSpawnWithoutCheckCost
void *g_origRespawnValid = nullptr;    // Deck_Card.get_respawnValid
void *g_origRespawnProgress = nullptr; // Deck_Card.get_respawnProgress

void *g_bcCached = nullptr;

// 被动记录
#define BT_PLAYER_MAX 256
#define BT_ENEMY_MAX  64
#define BT_ATTR_MAX   512
void *g_playerChars[BT_PLAYER_MAX] = { 0 };
static unsigned int g_playerPin[BT_PLAYER_MAX] = { 0 };
static void *g_playerKlass[BT_PLAYER_MAX] = { 0 };
volatile LONG g_playerCharN = 0;
void *g_enemies[BT_ENEMY_MAX] = { 0 };
volatile LONG g_enemyN = 0;
void *g_attrs[BT_ATTR_MAX] = { 0 };
volatile LONG g_attrN = 0;
static LONG g_attrEvict = 0;

// 指针缓存（战斗/回合切换时统一清空）
static void *g_charCacheK[128] = { 0 };
static unsigned char g_charCacheV[128] = { 0 };
static void *g_playerCacheK[128] = { 0 };
static unsigned char g_playerCacheV[128] = { 0 };
static void *g_friendlyCacheK[256] = { 0 };
static unsigned char g_friendlyCacheV[256] = { 0 };
static void *g_spMaxKey[256] = { 0 };
static int   g_spMaxVal[256] = { 0 };

// ---------------------------------------------------------------- 基础工具
bool Plausible(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 7) == 0);
}

static bool BtMemReadable(const void *p, void *out, size_t n)
{
    if (!p) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), p, out, n, &got) && got == n;
}

static bool BcReadable(void *bc)
{
    if (!Plausible(bc) || !g_bcCls) return false;
    void *k = nullptr;
    if (!BtMemReadable(bc, &k, sizeof(k)) || k != (void *)g_bcCls) return false;
    void *nativePtr = nullptr;
    if (!BtMemReadable((const char *)bc + 0x10, &nativePtr, sizeof(nativePtr))) return false;
    return nativePtr != nullptr && (uintptr_t)nativePtr >= 0x10000;
}

static bool IsUnitDeadOrGone(void *ch)
{
    if (!Plausible(ch)) return true;
    void *k = nullptr;
    if (!BtMemReadable(ch, &k, sizeof(k)) || !k) return true;
    unsigned char dis = 0;
    if (!BtMemReadable((const char *)ch + 0x26, &dis, sizeof(dis)) || dis != 0) return true;
    long long hp = 0;
    if (!BtMemReadable((const char *)ch + 0x40, &hp, sizeof(hp)) || hp <= 0) return true;
    return false;
}

void LogOnce(const char *fmt, ...)
{
    static char seen[8][96] = { 0 };
    static int n = 0;
    char buf[192] = { 0 };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    for (int i = 0; i < n; ++i) if (!strcmp(seen[i], buf)) return;
    if (n < 8) snprintf(seen[n++], 96, "%s", buf);
    Log("%s", buf);
}

Il2CppClass *FindClassEx(const char *fullName, const char *ns, const char *name)
{
    Il2CppImage *img = ir::Image(MOD_MAIN_IMAGE);
    if (img) return ir::ClassFromNS(img, ns, name);
    (void)fullName;
    return nullptr;
}

bool UnboxBool(Il2CppObject *boxed)
{
    if (!boxed || !ir::Api().il2cpp_object_unbox) return false;
    const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(boxed);
    return p && *p != 0;
}

static bool IsCharacterSlow(void *obj)
{
    if (!Plausible(obj) || !g_chCls) return false;
    Il2CppClass *k = *(Il2CppClass **)obj;
    Il2CppApi &api = ir::Api();
    for (int depth = 0; k && depth < 8; ++depth)
    {
        if (k == g_chCls) return true;
        if (!api.il2cpp_class_get_parent) break;
        k = api.il2cpp_class_get_parent(k);
    }
    return false;
}

// 热路径缓存：每帧上千次调用，不能每次都走父类链
bool IsCharacter(void *obj)
{
    const uintptr_t h = ((uintptr_t)obj >> 4) & 127;
    if (g_charCacheK[h] == obj) return g_charCacheV[h] != 0;
    const bool r = IsCharacterSlow(obj);
    g_charCacheK[h] = obj;
    g_charCacheV[h] = r ? 1 : 0;
    return r;
}

// 只有"玩家干员"才吃增益：Character 里有敌方单位是用 Character 实现的，
// 光看类名会把敌人也算进来（这就是敌方也无限技力的原因）。
bool IsPlayerUnit(void *e);    // 前向声明（供 IsEnemyUnit 使用）

static bool IsPlayerUnitSlow(void *e)
{
    if (!IsCharacter(e)) return false;
    if (g_mLsPlayerChar)
    {
        Il2CppObject *r = ir::Invoke(g_mLsPlayerChar, e, nullptr);
        if (r && !UnboxBool(r)) return false;
    }
    // 装置 / 召唤物（盐坨子炮这类）不算干员，不吃无限技力
    if (g_mLsToken)
    {
        Il2CppObject *t = ir::Invoke(g_mLsToken, e, nullptr);
        if (t && UnboxBool(t)) return false;
    }
    return true;
}

// 只读类指针做继承判定，绝不调用对象上的方法（对象可能已销毁）
static bool InheritsFrom(void *obj, Il2CppClass *base)
{
    if (!Plausible(obj) || !base) return false;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_parent) return false;
    Il2CppClass *k = *(Il2CppClass **)obj;
    for (int depth = 0; k && depth < 8; ++depth)
    {
        if (k == base) return true;
        k = api.il2cpp_class_get_parent(k);
    }
    return false;
}
// 敌人判定：非玩家干员、也不是任何一方的 token（避免把友方装置算进敌人表）
static bool IsTokenUnit(void *e)
{
    if (!g_mLsToken || !IsCharacter(e)) return false;
    Il2CppObject *t = ir::Invoke(g_mLsToken, e, nullptr);
    return t ? UnboxBool(t) : false;
}

static bool IsEnemyUnit(void *e)
{
    if (!Plausible(e)) return false;
    if (IsPlayerUnit(e)) return false;
    if (IsTokenUnit(e)) return false;
    return true;
}
bool IsPlayerUnit(void *e)
{
    const uintptr_t h = ((uintptr_t)e >> 4) & 127;
    if (g_playerCacheK[h] == e) return g_playerCacheV[h] != 0;
    const bool r = IsPlayerUnitSlow(e);
    g_playerCacheK[h] = e;
    g_playerCacheV[h] = r ? 1 : 0;
    return r;
}

// ---------------------------------------------------------------
// ★ 属性倍率（倍攻/倍防/法抗）的归属判定 —— 和「无限技力」不是一回事。
//
// 2026-12-02 修：以前倍率复用 IsPlayerUnit，而 IsPlayerUnit 为了不让装置吃
// 无限技力，**显式排除了 isToken**。结果装置/召唤物/陷阱的属性对象从来没被
// 登记进 g_attrs，倍率对它们永久失效 —— 表现就是「场上只有一部分我方能吃倍攻」。
//
// 这里只排除真正的敌人（get_isPlayerCharacter 返回 false），token 照样算我方：
//   Character  : Unit          ← 干员
//   Token      : Character     ← 召唤物
//   Trap       : Token         ← 装置/陷阱
// 敌方是 Enemy : Unit 的实例（dump 里与 Character 是兄弟类）。
// ---------------------------------------------------------------
void RememberChar(void *ch);     // 定义在下面
void RememberEnemy(void *e);

static bool IsFriendlySlow(void *e)
{
    if (!IsCharacter(e)) return false;
    if (g_mLsPlayerChar)
    {
        Il2CppObject *r = ir::Invoke(g_mLsPlayerChar, e, nullptr);
        if (r && !UnboxBool(r)) return false;   // 明确是敌方单位
    }
    return true;
}

bool IsFriendlyUnit(void *e)
{
    const uintptr_t h = ((uintptr_t)e >> 4) & 255;
    if (g_friendlyCacheK[h] == e) return g_friendlyCacheV[h] != 0;
    const bool r = IsFriendlySlow(e);
    g_friendlyCacheK[h] = e;
    g_friendlyCacheV[h] = r ? 1 : 0;
    return r;
}

// 统一的敌我登记：倍率/无敌/技力都从这里拿表。
// ★ 顺手修掉一个老 bug：原来 DetourUndeadable 里 `if (IsPlayerUnit) RememberChar
//   else RememberEnemy`，我方装置因为 IsPlayerUnit=false 被塞进了**敌人表**，
//   杀戮光环会把自己人的装置一起清掉。现在只把真正的敌人放进敌人表。
void RememberUnit(void *e)
{
    if (!Plausible(e)) return;
    if (IsFriendlyUnit(e)) { RememberChar(e); return; }
    if (IsEnemyUnit(e)) RememberEnemy(e);
}
void RememberPlayer(void *ch)
{
    if (!Plausible(ch)) return;
    void *k = nullptr;
    if (!BtMemReadable(ch, &k, sizeof(k)) || !k) return;
    const LONG n = g_playerCharN;
    for (LONG i = 0; i < n; ++i)
    {
        if (g_playerChars[i] == ch)
        {
            if (g_playerKlass[i] != k) g_playerKlass[i] = k;
            return;
        }
    }
    if (n < BT_PLAYER_MAX)
    {
        g_playerPin[n] = ArkGcPin((Il2CppObject *)ch);
        g_playerKlass[n] = k;
        g_playerChars[n] = ch;
        g_playerCharN = n + 1;
        return;
    }
    for (LONG i = 0; i < BT_PLAYER_MAX; ++i)
    {
        if (!g_playerChars[i] || g_playerKlass[i] != k || IsUnitDeadOrGone(g_playerChars[i]))
        {
            if (g_playerPin[i]) { ArkGcUnpin(g_playerPin[i]); g_playerPin[i] = 0; }
            g_playerPin[i] = ArkGcPin((Il2CppObject *)ch);
            g_playerKlass[i] = k;
            g_playerChars[i] = ch;
            return;
        }
    }
}

static void *g_attrHashTab[128] = { 0 };

void RememberAttr(void *a)
{
    if (!Plausible(a)) return;
    const LONG n = g_attrN;
    for (LONG i = 0; i < n; ++i) if (g_attrs[i] == a) return;
    if (n < BT_ATTR_MAX)
    {
        g_attrs[n] = a;
        g_attrN = n + 1;
        g_attrHashTab[((uintptr_t)a >> 4) & 127] = a;
        InterlockedIncrement(&g_attrSeen);
    }
    else
    {
        g_attrs[(g_attrEvict++) & (BT_ATTR_MAX - 1)] = a;
        InterlockedIncrement(&g_attrSeen);
    }
}

// ★ 2026-12-02 修：原来用 g_attrHashTab[128] 单槽哈希判定成员，
//   两个属性对象撞到同一个槽就让先登记那个永久失去倍率（实测场上 2 个干员只 1 个生效）。
//   改成直接线性扫 g_attrs（每帧几千次调用也够快）。
bool InPlayerAttrs(void *a)
{
    if (!Plausible(a)) return false;
    const LONG n = g_attrN;
    for (LONG i = 0; i < n; ++i)
        if (g_attrs[i] == a) return true;
    return false;
}

static void ClearPlayerAndCacheTables()
{
    for (int i = 0; i < BT_PLAYER_MAX; ++i)
    {
        if (g_playerPin[i]) { ArkGcUnpin(g_playerPin[i]); g_playerPin[i] = 0; }
        g_playerChars[i] = nullptr;
        g_playerKlass[i] = nullptr;
    }
    g_playerCharN = 0;
    g_attrN = 0;
    g_attrEvict = 0;
    memset(g_attrs, 0, sizeof(g_attrs));
    memset(g_attrHashTab, 0, sizeof(g_attrHashTab));
    memset(g_charCacheK, 0, sizeof(g_charCacheK));
    memset(g_charCacheV, 0, sizeof(g_charCacheV));
    memset(g_playerCacheK, 0, sizeof(g_playerCacheK));
    memset(g_playerCacheV, 0, sizeof(g_playerCacheV));
    memset(g_friendlyCacheK, 0, sizeof(g_friendlyCacheK));
    memset(g_friendlyCacheV, 0, sizeof(g_friendlyCacheV));
    memset(g_spMaxKey, 0, sizeof(g_spMaxKey));
    memset(g_spMaxVal, 0, sizeof(g_spMaxVal));
}

void RememberChar(void *ch)
{
    if (!Plausible(ch)) return;
    {
        static int s_n = 0;
        if (s_n < 12)
        {
            ++s_n;
            Il2CppClass *k = nullptr;
            void *attrDbg = nullptr;
            BtMemReadable(ch, &k, sizeof(k));
            BtMemReadable((const char *)ch + 0xB0, &attrDbg, sizeof(attrDbg));
            Il2CppApi &api = ir::Api();
            const char *nm = (k && api.il2cpp_class_get_name) ? api.il2cpp_class_get_name(k) : "?";
            Log("[bt] 登记玩家单位 %p class=%s attr=%p", ch, nm, attrDbg);
        }
    }
    RememberPlayer(ch);
    void *attr = nullptr;
    if (BtMemReadable((const char *)ch + 0xB0, &attr, sizeof(attr)) && Plausible(attr))
        RememberAttr(attr);
}

// ---------------------------------------------------------------
// 敌人表 + GC 句柄
//
// ★ 2026-12-03 修「杀戮光环点了就闪退」：
//   g_enemies[] 里的裸指针是**历史累积**的 —— 敌人自然死亡、被对象池回收之后，
//   这些指针还留在表里。点杀戮时第一件事是 `*(Il2CppClass**)e`（InheritsFrom），
//   读的就是已回收/已复用的内存 → RV。这就是「第一次点就崩」。
//   单靠「杀完清表」只能防住第二次，防不住自然死亡留下的野指针。
//
//   现在每个登记进来的敌人立刻 ArkGcPin 钉住：
//     · 钉住的对象不会被 GC 回收，指针一直有效，读 klass 安全；
//     · 逻辑上已死/已回收的对象，靠 hp<=0 和 klass 变化判掉，不再调用任何方法。
//   表按 64 上限，一场战斗最多钉 64 个，进入下一场战斗时统一解钉。
// ---------------------------------------------------------------
static unsigned int g_enemyPin[64] = { 0 };
// 登记时记下 klass 指针：杀戮时用它判断「这一格还是原来那个单位吗」。
// ★ 不能用 `InheritsFrom(e, Enemy)` 判——卫戍协议的敌方棋子是
//   AutoChessDummyManager 现造的 Character（不是 Enemy 子类），
//   老写法会把这些单位全部当「已失效」跳过，于是卫戍里点杀戮光环没反应。
static void *g_enemyKlass[64] = { 0 };

void ClearEnemyTable()
{
    for (int i = 0; i < 64; ++i)
    {
        if (g_enemyPin[i]) { ArkGcUnpin(g_enemyPin[i]); g_enemyPin[i] = 0; }
        g_enemies[i] = nullptr;
        g_enemyKlass[i] = nullptr;
    }
    g_enemyN = 0;
}

void RememberEnemy(void *e)
{
    if (!Plausible(e)) return;
    const LONG n = g_enemyN;
    for (LONG i = 0; i < n; ++i) if (g_enemies[i] == e) return;
    if (n < 64)
    {
        g_enemies[n] = e;
        g_enemyKlass[n] = *(void **)e;                 // 登记时的类型
        g_enemyPin[n] = ArkGcPin((Il2CppObject *)e);   // 失败=0 也不影响，只是没有保护
        g_enemyN = n + 1;
    }
}

// ---------------------------------------------------------------- 配置持久化
wchar_t g_cfgPathW[MAX_PATH] = { 0 };

// 读枚举静态字面量的值（枚举在 dump 里只有名字没有值）。
static int EnumLntOf(Il2CppClass *k, const char *name, int fallback)
{
    Il2CppApi &api = ir::Api();
    if (!k || !name || !api.il2cpp_class_get_field_from_name || !api.il2cpp_field_static_get_value)
        return fallback;
    FieldInfo *f = api.il2cpp_class_get_field_from_name(k, name);
    if (!f) return fallback;
    int32_t v = fallback;
    api.il2cpp_field_static_get_value(f, &v);
    return (int)v;
}

// 配置落在**模块目录**（工作区），不再写游戏目录。
// 以前这里是 GetModuleFileNameA(nullptr) 取 exe 目录 —— 那就是游戏目录，
// 会往游戏根目录里丢 arktools_settings.ini，污染安装。
// 改用 ArkPathA（core/paths.cpp）：模块目录 -> ARKTOOLS_DIR -> 工作区兜底。
// 卫戍主题覆写开关（0=关闭，默认）。放在这里是为了跟其它开关一起落盘。
// ★ 真正的对外函数放在文件末尾（匿名 namespace 内的符号是内部链接，
//   别的编译单元看不到 → 链接期 undefined reference）。
static int g_themeOn = 0;

// 所有设置统一写在**和 DLL 一起的 arktools.ini**（= 启动器目录）。
// ArkSettingsPathA 会先读 %TEMP%\arktools_dir.txt（启动器写的提示），
// 拿不到才退回模块目录 —— 手动映射的 DLL 自己取不到路径。
void CfgPath()
{
    wchar_t p[MAX_PATH] = { 0 };
    if (ArkSettingsPathW(p, MAX_PATH, L"arktools.ini") && p[0])
        wcsncpy_s(g_cfgPathW, MAX_PATH, p, _TRUNCATE);
    else
        wcsncpy_s(g_cfgPathW, MAX_PATH, L"arktools.ini", _TRUNCATE);
}

// 我们拥有的根级键（只替换这些，其它行原样保留 —— arktools.ini 里还有启动器的键
// 以及 [Skins] / [Theme] 两个段，绝不能整文件重写把它们冲掉）
static bool IsOurRootKey(const char *k)
{
    static const char *keys[] = {
        "inv", "sp", "cards", "cost", "redeploy", "anyDeploy", "autoSkill", "enemyHpNum", "infLimit", "noLeak",
        "atkOn", "atk", "defOn", "def", "resOn", "res",
        "speedOn", "speed", "aspdOn", "aspd", "atkAbs", "defAbs", "aspdAbs", "themeOn"
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        if (!strcmp(k, keys[i])) return true;
    return false;
}

void SaveSettings()
{
    if (!g_cfgPathW[0]) CfgPath();

    // arktools.ini 里除了我们的键，还有启动器的键和 [Skins] / [Theme] 两个段。
    // 规则：
    //   · 我们的键一律**只放在根级**（第一个 [ 之前），重复的、掉进段里的都清掉
    //   · 其它根级键原样保留
    //   · 所有 [段] 原样保留（[Skins]/[Theme] 由各自的写入器维护）
    static char rootKeep[8192];
    static char sectKeep[65536];
    size_t ro = 0, so = 0;
    FILE *in = _wfopen(g_cfgPathW, L"rt");
    if (in)
    {
        char line[1024];
        bool inSection = false;
        while (fgets(line, sizeof(line), in))
        {
            const char *q = line;
            if ((unsigned char)q[0] == 0xEF && (unsigned char)q[1] == 0xBB && (unsigned char)q[2] == 0xBF) q += 3;
            while (*q == ' ' || *q == '\t') ++q;
            if (*q == '[') inSection = true;

            char *dst = inSection ? sectKeep : rootKeep;
            size_t *o = inSection ? &so : &ro;
            const size_t cap = inSection ? sizeof(sectKeep) : sizeof(rootKeep);

            if (!inSection)
            {
                const char *eq = strchr(q, '=');
                if (eq)
                {
                    char k[64] = { 0 };
                    size_t n = 0;
                    for (const char *c = q; c < eq && n < sizeof(k) - 1; ++c) k[n++] = *c;
                    if (IsOurRootKey(k)) continue;          // 根级里我们自己的键丢掉重写
                }
            }
            else
            {
                // 段里不该出现我们的根级键（历史上写出过重复的 themeOn=），一并清掉
                const char *eq = strchr(q, '=');
                if (eq)
                {
                    char k[64] = { 0 };
                    size_t n = 0;
                    for (const char *c = q; c < eq && n < sizeof(k) - 1; ++c) k[n++] = *c;
                    if (IsOurRootKey(k)) continue;
                }
            }
            const size_t ln = strlen(line);
            if (*o + ln + 1 < cap) { memcpy(dst + *o, line, ln); *o += ln; dst[*o] = 0; }
        }
        fclose(in);
    }

    FILE *f = _wfopen(g_cfgPathW, L"wt");
    if (!f) return;
    if (ro)
    {
        fwrite(rootKeep, 1, ro, f);
        if (rootKeep[ro - 1] != '\n') fputc('\n', f);
    }
    fprintf(f, "inv=%d\nsp=%d\ncards=%d\ncost=%d\nredeploy=%d\nanyDeploy=%d\nautoSkill=%d\nenemyHpNum=%d\ninfLimit=%d\nnoLeak=%d\n",
            (int)g_inv, (int)g_infSp, (int)g_infCard, (int)g_zeroCost, (int)g_noRedeploy, (int)g_anyDeploy,
            (int)g_autoSkill, (int)g_enemyHpNum, (int)g_infLimit, (int)g_noLeak);
    fprintf(f, "atkOn=%d\natk=%.2f\ndefOn=%d\ndef=%.2f\nresOn=%d\nres=%.1f\nspeedOn=%d\nspeed=%.2f\n",
            (int)g_atkOn, g_atkMul, (int)g_defOn, g_defMul, (int)g_resOn, g_resVal, (int)g_speedOn, g_speed);
    fprintf(f, "aspdOn=%d\naspd=%.2f\n", (int)g_aspdOn, g_aspdMul);
    fprintf(f, "themeOn=%d\n", g_themeOn);
    fprintf(f, "atkAbs=%.0f\ndefAbs=%.0f\naspdAbs=%.0f\n", g_atkAbs, g_defAbs, g_aspdAbs);
    if (so) fwrite(sectKeep, 1, so, f);
    fclose(f);
}

// 解析一个 ini 的「根级键」。返回识别到的键数（用于判断要不要做旧文件迁移）。
static int ParseSettingsFromW(const wchar_t *path)
{
    if (!path || !path[0]) return 0;
    FILE *f = _wfopen(path, L"rt");
    if (!f) return 0;
    int got = 0;
    char line[256];
    bool inSection = false;
    while (fgets(line, sizeof(line), f))
    {
        char *p = line;
        if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '[') { inSection = true; continue; }   // [Skins] / [Theme] 由各自的解析器处理
        if (inSection) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        float v = (float)atof(eq + 1);
        const char *k = p;
        if (!strcmp(k, "inv")) { g_inv = v > 0.5f; ++got; }
        else if (!strcmp(k, "sp")) { g_infSp = v > 0.5f; ++got; }
        else if (!strcmp(k, "cards")) { g_infCard = v > 0.5f; ++got; }
        else if (!strcmp(k, "cost")) { g_zeroCost = v > 0.5f; ++got; }
        else if (!strcmp(k, "redeploy")) { g_noRedeploy = v > 0.5f; ++got; }
        else if (!strcmp(k, "anyDeploy")) { g_anyDeploy = v > 0.5f; ++got; }
        else if (!strcmp(k, "autoSkill")) { g_autoSkill = v > 0.5f; ++got; }
        else if (!strcmp(k, "enemyHpNum")) { g_enemyHpNum = v > 0.5f; ++got; }
        else if (!strcmp(k, "infLimit"))   { g_infLimit   = v > 0.5f; ++got; }
        else if (!strcmp(k, "noLeak"))     { g_noLeak     = v > 0.5f; ++got; }
        else if (!strcmp(k, "atkOn")) { g_atkOn = v > 0.5f; ++got; }
        else if (!strcmp(k, "atk")) { g_atkMul = v; ++got; }
        else if (!strcmp(k, "defOn")) { g_defOn = v > 0.5f; ++got; }
        else if (!strcmp(k, "def")) { g_defMul = v; ++got; }
        else if (!strcmp(k, "aspdOn")) { g_aspdOn = v > 0.5f; ++got; }
        else if (!strcmp(k, "aspd")) { g_aspdMul = v; ++got; }
        else if (!strcmp(k, "atkAbs")) { g_atkAbs = v; ++got; }
        else if (!strcmp(k, "defAbs")) { g_defAbs = v; ++got; }
        else if (!strcmp(k, "aspdAbs")) { g_aspdAbs = v; ++got; }
        else if (!strcmp(k, "resOn")) { g_resOn = v > 0.5f; ++got; }
        else if (!strcmp(k, "res")) { g_resVal = v; ++got; }
        else if (!strcmp(k, "speedOn")) { g_speedOn = v > 0.5f; ++got; }
        else if (!strcmp(k, "speed")) { g_speed = v; ++got; }
        else if (!strcmp(k, "themeOn")) { g_themeOn = (v > 0.5f) ? 1 : 0; ++got; }
    }
    fclose(f);
    return got;
}

void LoadSettings()
{
    if (!g_cfgPathW[0]) CfgPath();
    int got = ParseSettingsFromW(g_cfgPathW);

    // 旧版把设置写在 arktools_settings.ini（还有更早的 arktools.ini 在工作区）。
    // 新位置是**和 DLL 一起的 arktools.ini**；如果那里一条都没有，就把旧的迁过来。
    if (got == 0)
    {
        wchar_t legacy[MAX_PATH] = { 0 };
        if (ArkPathW(legacy, MAX_PATH, L"arktools_settings.ini") && legacy[0])
            got = ParseSettingsFromW(legacy);
        if (got > 0)
        {
            SaveSettings();     // 立刻按新位置写一份
            Log("[bt] 旧设置已迁移到 %ls（%d 项）", g_cfgPathW, got);
        }
    }

    Log("[bt] 配置载入：inv=%d sp=%d cards=%d cost=%d redeploy=%d anyDeploy=%d autoSkill=%d enemyHpNum=%d spd=%.2f theme=%d",
        (int)g_inv, (int)g_infSp, (int)g_infCard, (int)g_zeroCost, (int)g_noRedeploy, (int)g_anyDeploy,
        (int)g_autoSkill, (int)g_enemyHpNum, g_speed, g_themeOn);
}

// ---------------------------------------------------------------- 钩子实现
// 属性倍率 / 法抗：只改玩家
static MethodInfo *g_mEntAtkTime = nullptr;
static void *g_origEntAtkTime = nullptr;

static long long DetourGetValue(void *self, int type)
{
    typedef long long (*Fn)(void *, int);
    Fn orig = (Fn)g_origGetValue;
    long long v = orig ? orig(self, type) : 0;
    const bool anyOn = (g_atkOn && g_atkMul != 1.0f) || (g_defOn && g_defMul != 1.0f) ||
                       (g_resOn && g_resVal >= 0.0f) || (g_aspdOn && g_aspdMul != 1.0f) ||
                       (g_atkOn && g_atkAbs >= 0.0f) || (g_defOn && g_defAbs >= 0.0f) ||
                       (g_aspdOn && g_aspdAbs >= 0.0f);
    if (!anyOn) return v;                    // 全关：直接透传（最省）
    InterlockedIncrement(&g_attrCall);
    if (!InPlayerAttrs(self))
    {
        // 诊断：没被登记的属性对象（高台干员加攻不生效就靠这条查）
        if (type == g_typeRtk && g_atkOn)
        {
            static int s_n = 0;
            if (s_n < 12)
            {
                ++s_n;
                Il2CppClass *k = Plausible(self) ? *(Il2CppClass **)self : nullptr;
                Il2CppApi &api = ir::Api();
                const char *nm = (k && api.il2cpp_class_get_name) ? api.il2cpp_class_get_name(k) : "?";
                Log("[bt] ATK 未登记属性对象 %p class=%s（已登记 %d 个）", self, nm, (int)g_attrN);
            }
        }
        return v;                            // 只改已知的玩家属性对象
    }
    InterlockedIncrement(&g_attrPass);
    // ★ 精确值（绝对值）优先于倍率：开关打开且填了数，就直接返回这个数值。
    if (type == g_typeRtk && g_atkOn && g_atkAbs >= 0.0f) return (long long)((double)g_atkAbs * FP_ONE);
    if (type == g_typeDef && g_defOn && g_defAbs >= 0.0f) return (long long)((double)g_defAbs * FP_ONE);
    if (type == g_typeRspd && g_aspdOn && g_aspdAbs >= 0.0f) return (long long)((double)g_aspdAbs * FP_ONE);
    // 以下是倍率通道（滑块）
    if (type == g_typeRtk && g_atkOn && g_atkMul != 1.0f) return (long long)((double)v * (double)g_atkMul);
    if (type == g_typeDef && g_defOn && g_defMul != 1.0f) return (long long)((double)v * (double)g_defMul);
    if (type == g_typeRes && g_resOn && g_resVal >= 0.0f) return (long long)((double)g_resVal * FP_ONE);
    // 攻速倍率：优先由「Entity.get_attackTime」钩子按 IsFriendlyUnit(self) 处理；只有它没装上时才改属性值，
    //       否则会把同一个倍率叠两次（属性一次、间隔一次）。绝对攻速在上面已返回。
    if (type == g_typeRspd && g_aspdOn && g_aspdMul != 1.0f && !g_origEntAtkTime)
        return (long long)((double)v * (double)g_aspdMul);
    return v;
}

// ---------------------------------------------------------------
// 无限费用
//
// 老做法只钩了 Deck.ApplyDeployCostPostDelta（返回 0）和卡牌 get_cost，实测不生效：
// 部署判定读的是 BattleController.GetCost(side)，而扣费写的是 SetCost(value, side)。
// 所以这里直接在「读」和「写」两端把费用钉住：
//   GetCost → 永远至少 999（UL 与判定同时看到 999）
//   SetCost → 传进去的值强制成 999（真实池子不会被打空）
// 依据（dump.cs，class BattleController）：
//   public System.Int32 GetCost(Torappu.PlayerSide side)
//   public System.Int32 SetCost(System.Int32 value, Torappu.PlayerSide side)
static int DetourGetCost(void *self, int side)
{
    typedef int (*Fn)(void *, int);
    Fn orig = (Fn)g_origGetCost;
    if (BcReadable(self)) g_bcCached = self;
    if (side >= 0 && side <= 5) InterlockedExchange(&g_costSideHint, side);   // 记下游戏实际用的 side，供真值通道用
    return orig ? orig(self, side) : 0;
}

static int MgrMaxCostOf(void *mgr, int side)
{
    if (Plausible(mgr) && g_mMgrGetMaxCost)
    {
        int s = side;
        void *a[1] = { &s };
        Il2CppObject *r = ir::Invoke(g_mMgrGetMaxCost, mgr, a);
        if (r)
        {
            const int mx = ir::UnboxInt(r);
            if (mx > 0) return mx;
        }
    }
    return 99;
}

static int DetourSetCost(void *self, int value, int side)
{
    typedef int (*Fn)(void *, int, int);
    Fn orig = (Fn)g_origSetCost;
    if (!orig) return 0;
    if (g_zeroCost)
    {
        int mx = 99;
        if (BcReadable(self) && g_mGetMaxCost)
        {
            int s = side;
            void *a[1] = { &s };
            Il2CppObject *r = ir::Invoke(g_mGetMaxCost, self, a);
            if (r)
            {
                const int m = ir::UnboxInt(r);
                if (m > 0) mx = m;
            }
        }
        if (value < mx) value = mx;
    }
    return orig(self, value, side);
}

static int DetourMgrSetCost(void *self, int value, int side)
{
    typedef int (*Fn)(void *, int, int);
    Fn orig = (Fn)g_origMgrSetCost;
    if (!orig) return 0;
    if (!g_zeroCost || !Plausible(self)) return orig(self, value, side);
    const int mx = MgrMaxCostOf(self, side);
    if (value < mx) value = mx;
    // 若关卡锁死自然回费（m_costAddLocked +0x38），临时放行以写入满费
    unsigned char oldLock = 0;
    const bool hasLock = BtMemReadable((const char *)self + 0x38, &oldLock, sizeof(oldLock)) && oldLock != 0;
    if (hasLock) *((unsigned char *)self + 0x38) = 0;
    const int r = orig(self, value, side);
    if (hasLock) *((unsigned char *)self + 0x38) = oldLock;
    return r;
}

static bool DetourBcIsCostEnough(void *self, int costToConsume, int side)
{
    typedef bool (*Fn)(void *, int, int);
    Fn orig = (Fn)g_origBcIsCostEnough;
    if (g_zeroCost) return true;
    return orig ? orig(self, costToConsume, side) : false;
}

static bool DetourMgrIsCostEnough(void *self, int costToConsume, int side)
{
    typedef bool (*Fn)(void *, int, int);
    Fn orig = (Fn)g_origMgrIsCostEnough;
    if (g_zeroCost) return true;
    return orig ? orig(self, costToConsume, side) : false;
}

static int DetourGetCharLimit(void *self, int side)
{
    typedef int (*Fn)(void *, int);
    Fn orig = (Fn)g_origGetCharLimit;
    int r = orig ? orig(self, side) : 0;
    if (g_infLimit) return (r < 99) ? 99 : r;
    return r;
}

static int DetourGetRemCharCnt(void *self, int side)
{
    typedef int (*Fn)(void *, int);
    Fn orig = (Fn)g_origGetRemCharCnt;
    int r = orig ? orig(self, side) : 0;
    if (g_infLimit) return (r < 99) ? 99 : r;
    return r;
}

static bool DetourModifyCharLimit(void *self, int value, void *source, int side)
{
    typedef bool (*Fn)(void *, int, void *, int);
    Fn orig = (Fn)g_origModifyCharLimit;
    if (g_infLimit && value < 0) return true;
    return orig ? orig(self, value, source, side) : false;
}

static bool DetourModifyLifePoint(void *self, int value, void *source, int side, bool isReachExit)
{
    typedef bool (*Fn)(void *, int, void *, int, bool);
    Fn orig = (Fn)g_origModifyLifePoint;
    if (g_noLeak && value < 0) return false;
    return orig ? orig(self, value, source, side, isReachExit) : false;
}

static bool DetourUndeadable(void *self)
{
    typedef bool (*Fn)(void *);
    Fn orig = (Fn)g_origUndeadable;
    InterlockedIncrement(&g_undCall);
    RememberUnit(self);
    if (g_inv && IsFriendlyUnit(self)) { InterlockedIncrement(&g_undHit); return true; }
    return orig ? orig(self) : false;
}

// 敌人没有稳定入口，靠 get_hp（血条每帧读）被动收集
static long long DetourGetHp(void *self)
{
    typedef long long (*Fn)(void *);
    Fn orig = (Fn)g_origGetHp;
    long long v = orig ? orig(self) : 0;
    RememberUnit(self);                     // 血条每帧读 → 敌我都覆盖，属性表最全
    return v;
}
// 无敌：拒绝让干员掉血（事件驱动，不轮询）
static void DetourSetHp(void *self, long long v)
{
    typedef void (*Fn)(void *, long long);
    Fn orig = (Fn)g_origSetHp;
    if (!orig) return;
    // 先记录，再判开关
    RememberUnit(self);
    if (!g_inv) { orig(self, v); return; }    // 无敌关：直接透传
    InterlockedIncrement(&g_hpCall);
    if (IsPlayerUnit(self))
    {
        const long long cur = *(const long long *)((const char *)self + 0x40);
        if (v < cur) { InterlockedIncrement(&g_hpBlock); return; }
    }
    orig(self, v);
}

// 无限技力（数值层）：读数恒满
static long long DetourGetSp(void *self)
{
    typedef long long (*Fn)(void *);
    Fn orig = (Fn)g_origGetSp;
    long long v = orig ? orig(self) : 0;
    // 先记录（属性表/敌人表靠这里填充，不能因为功能关闭就断掉）
    RememberUnit(self);
    if (!g_infSp) return v;                  // 无限技力关：直接透传
    if (!IsPlayerUnit(self) || !g_mGetMaxSp) return v;

    const uintptr_t sh = ((uintptr_t)self >> 4) & 255;
    int maxSp = (g_spMaxKey[sh] == self) ? g_spMaxVal[sh] : 0;
    if (maxSp <= 0)
    {
        Il2CppObject *mx = ir::Invoke(g_mGetMaxSp, self, nullptr);
        maxSp = mx ? ir::UnboxInt(mx) : 0;
        if (maxSp > 0) { g_spMaxKey[sh] = self; g_spMaxVal[sh] = maxSp; }
    }
    if (maxSp <= 0) return v;
    const long long full = (long long)((double)maxSp * FP_ONE);
    return full > v ? full : v;
}

static void DetourSetSp(void *self, long long v)
{
    typedef void (*Fn)(void *, long long);
    Fn orig = (Fn)g_origSetSp;
    if (!orig) return;
    if (IsPlayerUnit(self)) RememberPlayer(self);
    if (g_infSp && IsPlayerUnit(self)) { InterlockedIncrement(&g_spWrite); return; }
    orig(self, v);
}

// 无限技力（判定层）：手动/自动两条路都能放
static bool DetourSpEnough(void *self)
{
    typedef bool (*Fn)(void *);
    Fn orig = (Fn)g_origSpEnough;
    if (g_infSp && Plausible(self))
    {
        void *owner = *(void **)((const char *)self + 0x50);   // Ability.m_owner
        if (IsPlayerUnit(owner)) { InterlockedIncrement(&g_spEnoughHit); return true; }
    }
    return orig ? orig(self) : false;
}

static bool DetourSpCostZero(void *self)
{
    typedef bool (*Fn)(void *);
    Fn orig = (Fn)g_origSpCostZero;
    if (g_infSp && Plausible(self))
    {
        void *owner = *(void **)((const char *)self + 0x50);
        if (IsPlayerUnit(owner)) return true;
    }
    return orig ? orig(self) : false;
}

// 倍速：拦 setter（卫戍协议会自己覆盖，必须在 setter 里改）
static void DetourBcSetTs(void *self, float v)
{
    typedef void (*Fn)(void *, float);
    Fn orig = (Fn)g_origBcSetTs;
    if (!orig) return;
    if (BcReadable(self)) g_bcCached = self;   // 只记真控制器
    // 只记录“游戏自己的”调用。我们自己写回时也会穿过这个 detour，
    // 若一并记录，g_gameTs 就会被我们自己的值污染 → 关倍速时恢复无效。
    if (InterlockedCompareExchange(&g_selfTsWrite, 0, 0) == 0) g_gameTs = v;
    // ★ 门禁：只有 PLAYING 状态才替换。准备界面 / 局内商店 / 活动界面也会走这个 setter，
    //   在那里把值换成倍率，UI 与后续场景会一起被带快（这就是「点商店后全局加速」）。
    if (g_speedOn && g_speed > 0.0f && ArkBattleLive()) { orig(self, g_speed); return; }
    orig(self, v);
}

// 斗蛐蛐模式下对召唤物卡（Deck.TokenCard / BattleCharacterData.isToken != 0）屏蔽「无再部署时间」与「无限卡牌」，
// 保持召唤物原版冷却与次数（如新约能天使 S3 投递坐标 70s、凯尔希 Mon3tr 25s 等），
// 防止开着无再部署方便撤退重摆干员时，把自动召唤物变成 0s CD 无限刷！
static bool IsDuelTokenCard(void *card)
{
    if (!ArkSandboxIsDuelActive() || !Plausible(card)) return false;
    void *data = nullptr;
    if (!BtMemReadable((const char *)card + 0x20, &data, sizeof(data)) || !Plausible(data))
        return false;
    unsigned char isTok = 0;
    if (!BtMemReadable((const char *)data + 0x90, &isTok, sizeof(isTok)))
        return false;
    return isTok != 0;
}

// 无限卡牌（真·不删除） & 无再部署时间（拦截 RESPAWNING=3 -> READY=1）
static void DetourCardSetState(void *self, int v)
{
    typedef void (*Fn)(void *, int);
    Fn orig = (Fn)g_origCardSetState;
    if (!orig) return;
    if (!IsDuelTokenCard(self))
    {
        if (g_infCard && Plausible(self) && (v == 2 || v == 3))
        {
            int curSt = 0;
            if (BtMemReadable((const char *)self + 0x1C0, &curSt, sizeof(curSt)) && curSt == 1)
            {
                InterlockedIncrement(&g_cardHold);
                return;
            }
        }
        if (g_noRedeploy && v == 3) v = 1;
    }
    orig(self, v);
}

// ---------------------------------------------------------------
// 攻速倍率（仅作用于我方干员与我方召唤物：Entity.get_attackTime）
//
// ★ 修复：旧版钩的是静态函数 BattleFormula.CalculateAttackInterval(baseAttackTime, attackSpeed)，
//   没有单位 self 参数，会导致敌方单位与 BOSS 的攻击间隔也一并被缩短！
//   现改为直接钩实例方法 Entity.get_attackTime()（RVA 0x745620），通过 IsFriendlyUnit(self)
//   严格区分敌我，仅对我方干员与召唤物缩短攻击间隔，敌方单位 100% 透传原值。
// ---------------------------------------------------------------
static long long DetourEntityAtkTime(void *self)
{
    typedef long long (*Fn)(void *);
    Fn orig = (Fn)g_origEntAtkTime;
    const long long r = orig ? orig(self) : 0;
    // 填了绝对攻速时由属性通道接管，这里不要再除一次
    if (g_aspdAbs >= 0.0f) return r;
    const float mul = g_aspdMul;
    if (!g_aspdOn || mul < 0.05f || mul > 20.0f || (mul > 0.999f && mul < 1.001f)) return r;
    if (!IsFriendlyUnit(self)) return r;
    long long out = (long long)((double)r / (double)mul);
    const long long minIntv = (long long)(0.033 * FP_ONE);
    if (r >= minIntv && out < minIntv) out = minIntv;
    static int s_n = 0;
    if (s_n < 6) { ++s_n; Log("[bt] 攻速(仅我方): ent=%p 间隔 %lld -> %lld (x%.2f)", self, r, out, mul); }
    return out;
}

// 无限费用
static int DetourCardCost(void *self)
{
    typedef int (*Fn)(void *);
    Fn orig = (Fn)g_origCardCost;
    if (g_zeroCost) return 0;
    return orig ? orig(self) : 0;
}

// 无再部署时间（仅对冷却中 state==3 的卡牌放行，避免误判已在场 state==2 的卡牌）
static bool DetourCardReady(void *self)
{
    typedef bool (*Fn)(void *);
    Fn orig = (Fn)g_origCardReady;
    if (g_noRedeploy && Plausible(self) && !IsDuelTokenCard(self))
    {
        int st = 0;
        if (BtMemReadable((const char *)self + 0x1C0, &st, sizeof(st)) && st == 3)
            return true;
    }
    return orig ? orig(self) : false;
}

// 部署时真正扣费的入口（SDK: static int Deck.ApplyDeployCostPostDelta(
//   Character* costSource, PlayerSide side, int pendingCardCost, bool willNotDecreaseLfCurrentLe0)）
static int DetourDeployCost(void *costSource, int side, int pendingCost, bool willNot)
{
    typedef int (*Fn)(void *, int, int, bool);
    Fn orig = (Fn)g_origDeployCost;
    const int r = orig ? orig(costSource, side, pendingCost, willNot) : 0;
    // 先让原函数照常跑（里面还有别的账要算），只把返回值吞成 0。
    // 老版本直接 return 0 跳过原函数，副作用被一起跳掉了。
    if (g_zeroCost) return 0;
    return r;
}

// 手牌剩余数：读时直接给 1，卡不会因为“剩余 0”而变灰（跳过 NONE=0 的技能专属隐藏召唤物卡，斗蛐蛐下跳过召唤物）
static int DetourRemainCnt(void *self)
{
    typedef int (*Fn)(void *);
    Fn orig = (Fn)g_origRemainCnt;
    int v = orig ? orig(self) : 0;
    if (g_infCard && v < 1 && Plausible(self) && !IsDuelTokenCard(self))
    {
        int st = 0;
        if (BtMemReadable((const char *)self + 0x1C0, &st, sizeof(st)) && st != 0)
            v = 1;
    }
    return v;
}

// 再部署剩余时间：读时返回 0（FP 是 Q32.32）
static long long DetourRespawnTime(void *self)
{
    typedef long long (*Fn)(void *);
    Fn orig = (Fn)g_origRespawnTime;
    long long v = orig ? orig(self) : 0;
    if (g_noRedeploy && !IsDuelTokenCard(self)) return 0;
    return v;
}

// 不考虑费用的可用性判定（部署按钮走这条）
static bool DetourReadyNoCost(void *self)
{
    typedef bool (*Fn)(void *);
    Fn orig = (Fn)g_origReadyNoCost;
    if (g_noRedeploy && Plausible(self) && !IsDuelTokenCard(self))
    {
        int st = 0;
        if (BtMemReadable((const char *)self + 0x1C0, &st, sizeof(st)) && st == 3)
            return true;
    }
    return orig ? orig(self) : false;
}

// Deck.Card.get_respawnValid()：反汇编确认(0x705AB0) state != 3 时返回 true（可再部署），
// state == 3 时查计时器。旧版写反成了 return false，导致开启开关后反而永远无法再部署！
static bool DetourRespawnValid(void *self)
{
    typedef bool (*Fn)(void *);
    Fn orig = (Fn)g_origRespawnValid;
    if (g_noRedeploy && !IsDuelTokenCard(self)) return true;
    return orig ? orig(self) : false;
}

// Deck.Card.get_respawnProgress() -> FP（Q32.32，1.0 = 冷却结束）
static long long DetourRespawnProgress(void *self)
{
    typedef long long (*Fn)(void *);
    Fn orig = (Fn)g_origRespawnProgress;
    const long long v = orig ? orig(self) : 0;
    if (g_noRedeploy && !IsDuelTokenCard(self)) return (long long)FP_ONE;
    return v;
}

// 不限部署位置：统一裁决一个地块是否放行
// 返回: 1 = 可见空地块直接放行, 0 = 不可用(空指针/隐藏格), -1 = 已有单位占用(退回原逻辑处理叠放/装置)
static int AnyDeployDecision(void *tile)
{
    if (!Plausible(tile)) return 0;
    if (g_mTileIsHidden)
    {
        Il2CppObject *hd = ir::Invoke(g_mTileIsHidden, tile, nullptr);
        if (hd && UnboxBool(hd)) return 0;
    }
    if (g_mTileGetChar)
    {
        Il2CppObject *occ = ir::Invoke(g_mTileGetChar, tile, nullptr);
        if (Plausible(occ)) return -1;
    }
    return 1;
}

// 不限部署位置：接管 Deck.Card.CheckBuildable(Tile, checkHost, spawnManually, ignoreAdvancedBuildableMask)
static bool DetourCardCheckBuildable(void *self, void *tile, bool checkHost, bool spawnManually, bool ignoreAdvancedBuildableMask, void *methodInfo)
{
    typedef bool (*Fn)(void *, void *, bool, bool, bool, void *);
    Fn orig = (Fn)g_origCardCheckBuildable;
    if (g_anyDeploy && spawnManually)
    {
        const int dec = AnyDeployDecision(tile);
        if (dec >= 0) return dec != 0;
    }
    return orig ? orig(self, tile, checkHost, spawnManually, ignoreAdvancedBuildableMask, methodInfo) : false;
}

// 真正的统一入口（1）：BuildCondition.CheckBuildable(tile, sourceData, checkHost, spawnManually, overflowOccupiedCnt, operationSide, ignoreAdvancedBuildableMask)
// BattleController.EnableBuildableHighlight（拖拽绿格高亮）、UIDragAndPutDownState._CheckBuildable（普通关部署）、
// AutoChessDragState._CheckCharOrTokenBuildable（卫戍部署）全部直调此函数。
static bool DetourBuildCondCheck7(void *self, void *tile, void *sourceData, bool checkHost,
                                  bool spawnManually, bool overflowOccupiedCnt, int operationSide,
                                  bool ignoreAdvancedBuildableMask, void *methodInfo)
{
    typedef bool (*Fn)(void *, void *, void *, bool, bool, bool, int, bool, void *);
    Fn orig = (Fn)g_origBuildCondCheck7;
    if (g_anyDeploy && spawnManually)
    {
        const int dec = AnyDeployDecision(tile);
        if (dec >= 0)
        {
            static int s_log = 0;
            if (dec == 1 && s_log < 6) { ++s_log; Log("[bt] 任意部署(chk7): tile=%p 放行", tile); }
            return dec != 0;
        }
    }
    return orig ? orig(self, tile, sourceData, checkHost, spawnManually, overflowOccupiedCnt, operationSide, ignoreAdvancedBuildableMask, methodInfo) : false;
}

// 真正的统一入口（2）：BuildCondition.CheckBuildable(tile, direction, spawnManually, overflowOccupiedCnt, sourceData, checkParams, operationSide, ignoreAdvancedBuildableMask)
static bool DetourBuildCondCheck8(void *self, void *tile, int direction, bool spawnManually,
                                  bool overflowOccupiedCnt, void *sourceData, unsigned char checkParams,
                                  int operationSide, bool ignoreAdvancedBuildableMask, void *methodInfo)
{
    typedef bool (*Fn)(void *, void *, int, bool, bool, void *, unsigned char, int, bool, void *);
    Fn orig = (Fn)g_origBuildCondCheck8;
    if (g_anyDeploy && spawnManually)
    {
        const int dec = AnyDeployDecision(tile);
        if (dec >= 0)
        {
            static int s_log = 0;
            if (dec == 1 && s_log < 6) { ++s_log; Log("[bt] 任意部署(chk8): tile=%p 放行", tile); }
            return dec != 0;
        }
    }
    return orig ? orig(self, tile, direction, spawnManually, overflowOccupiedCnt, sourceData, checkParams, operationSide, ignoreAdvancedBuildableMask, methodInfo) : false;
}
// ---------------------------------------------------------------- 一次性动作
// 无限费用：游戏线程通过原生 BattleController.SetCost 把真实费用写入上限（走游戏自身的 ObscuredInt 加密与 UI 事件）。
static void ForceCostMax()
{
    void *bc = g_bcCached;
    if (!ArkBattleLive() || !BcReadable(bc) || !g_mSetCost || !g_mMgrGetCost || !g_mMgrGetMaxCost) return;
    void *mgr = nullptr;
    if (!BtMemReadable((const char *)bc + 0x110, &mgr, sizeof(mgr)) || !Plausible(mgr)) return;
    void *mk = nullptr;
    if (!BtMemReadable(mgr, &mk, sizeof(mk)) || (g_costMgrCls && mk != (void *)g_costMgrCls)) return;
    void *dict = nullptr;
    if (!BtMemReadable((const char *)mgr + 0x20, &dict, sizeof(dict)) || !Plausible(dict)) return;

    int side = (int)InterlockedCompareExchange(&g_costSideHint, 0, 0);
    if (side < 0 || side > 5) side = 0;

    int s = side;
    void *aMax[1] = { &s };
    Il2CppObject *rMax = ir::Invoke(g_mMgrGetMaxCost, mgr, aMax);
    if (!rMax) return;
    const int mx = ir::UnboxInt(rMax);
    if (mx <= 0) return;

    void *aCur[1] = { &s };
    Il2CppObject *rCur = ir::Invoke(g_mMgrGetCost, mgr, aCur);
    if (!rCur) return;
    const int cur = ir::UnboxInt(rCur);
    if (cur >= mx) return;

    unsigned char oldLock = 0;
    const bool hasLock = BtMemReadable((const char *)mgr + 0x38, &oldLock, sizeof(oldLock)) && oldLock != 0;
    if (hasLock) *((unsigned char *)mgr + 0x38) = 0;

    int want = mx;
    void *args[2] = { &want, &side };
    ir::Invoke(g_mSetCost, bc, args);

    if (hasLock) *((unsigned char *)mgr + 0x38) = oldLock;
    InterlockedExchange(&g_cardNotify, 2);

    static int s_log = 0;
    if (s_log < 6) { ++s_log; Log("[bt] 真实费用已补满：%d -> %d (side=%d)", cur, mx, side); }
}

static void DetourBcOnDestroy(void *self)
{
    typedef void (*Fn)(void *);
    Fn orig = (Fn)g_origBcOnDestroy;
    if (self && self == g_bcCached)
    {
        g_bcCached = nullptr;
        g_killLeft = 0;
        g_cardNotify = 0;
        ClearPlayerAndCacheTables();
        ClearEnemyTable();
    }
    if (orig) orig(self);
}

void ApplyTimeScale(float v)
{
    void *bc = g_bcCached;
    if (!bc || !g_mBcSetTs) return;
    // ★ 校验：缓存的控制器可能已随战斗结束销毁，直接 invoke 会崩
    if (!BcReadable(bc)) { g_bcCached = nullptr; return; }
    // ★ 只有状态是 PLAYING 才允许写：准备界面 / 局内商店 / 活动界面同样有这个实例，
    //   在那里改时间缩放会把整个游戏（含 UI）带快，而且离开战斗后没人压回去。
    if (!ArkBattleLive()) return;
    float t = v;
    void *a[1] = { &t };
    // 标记：本次写入来自我们，detour 里不要把它记成“游戏想要的值”
    InterlockedExchange(&g_selfTsWrite, 1);
    ir::Invoke(g_mBcSetTs, bc, a);
    InterlockedExchange(&g_selfTsWrite, 0);
}

void FreezeSpNow()
{
    if (!ArkBattleLive() || !g_mGetMaxSp) return;
    int okCnt = 0;
    const LONG n = g_playerCharN;
    for (LONG i = 0; i < n && i < BT_PLAYER_MAX; ++i)
    {
        void *ch = g_playerChars[i];
        if (!Plausible(ch)) continue;
        void *k = nullptr;
        if (!BtMemReadable(ch, &k, sizeof(k)) || !k) continue;
        if (g_playerKlass[i] && k != g_playerKlass[i]) continue;
        if (IsUnitDeadOrGone(ch)) continue;
        Il2CppObject *mx = ir::Invoke(g_mGetMaxSp, ch, nullptr);
        int maxSp = mx ? ir::UnboxInt(mx) : 0;
        if (maxSp <= 0) continue;
        long long fp = (long long)((double)maxSp * FP_ONE);
        if (g_origSetSp) ((void (*)(void *, long long))g_origSetSp)(ch, fp);
        ++okCnt;
    }
    Log("[bt] 技力已固化到当前值（有效 %d / 记录 %d 个干员）", okCnt, (int)n);
}

// 通知牌堆刷新：费用/可用状态改了之后，UL 不会自己重算，
// 必须调 Deck.OnCardCostChanged / OnCardListChanged。
// ★ 只能在游戏线程调（网页线程调托管方法会崩）。
// 取「对象自己类」上的方法：基类实现可能是空壳，真正干活的是子类 override
static MethodInfo *InstanceMethod(void *obj, const char *name, int argc)
{
    if (!Plausible(obj)) return nullptr;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_method_from_name) return nullptr;
    Il2CppClass *k = *(Il2CppClass **)obj;
    return api.il2cpp_class_get_method_from_name(k, name, argc);
}
// 无限技力的判定层必须覆盖「所有 BasicSkill 子类」：
// 只挂基类的话，重写过 get_spEnough / get_spCostZero 的技能类不生效。
// 依据：SDK 里 BasicSkill 有这两个虚方法，实际技能类是它的子类。
static int HookRllSkillSpChecks()
{
    Il2CppApi &api = ir::Api();
    if (!g_skillCls || !api.il2cpp_image_get_class_count || !api.il2cpp_image_get_class ||
        !api.il2cpp_class_is_assignable_from || !api.il2cpp_class_get_method_from_name)
        return 0;
    Il2CppImage *img = ir::Image(MOD_MAIN_IMAGE);
    if (!img) return 0;
    void *done[96] = { 0 };
    int doneN = 0, hooked = 0;
    const size_t total = api.il2cpp_image_get_class_count(img);
    for (size_t i = 0; i < total; ++i)
    {
        Il2CppClass *k = api.il2cpp_image_get_class(img, i);
        if (!k) continue;
        if (!api.il2cpp_class_is_assignable_from(g_skillCls, k)) continue;
        const char *names[2] = { "get_spEnough", "get_spCostZero" };
        for (int m = 0; m < 2; ++m)
        {
            MethodInfo *mi = api.il2cpp_class_get_method_from_name(k, names[m], 0);
            if (!mi) continue;
            void *fn = *(void **)mi;
            if (!Plausible(fn)) continue;
            bool dup = false;
            for (int d = 0; d < doneN; ++d) if (done[d] == fn) { dup = true; break; }
            if (dup) continue;
            void *tramp = il2cpp::hook::Detour(fn, (m == 0) ? (void *)DetourSpEnough : (void *)DetourSpCostZero);
            if (!tramp) continue;
            if (m == 0 && !g_origSpEnough) g_origSpEnough = tramp;
            if (m == 1 && !g_origSpCostZero) g_origSpCostZero = tramp;
            if (doneN < 96) done[doneN++] = fn;
            ++hooked;
        }
        if (hooked >= 60) break;
    }
    Log("[bt] 技能技力钩子：扫描 %d 个类，挂上 %d 个方法", (int)total, hooked);
    return hooked;
}
void NotifyCardChanged()
{
    if (!ArkBattleLive() || !BcReadable(g_bcCached)) return;
    MethodInfo *mGetDeck = ir::ClassMethod(g_bcCls, "GetDeck", 1);
    if (!mGetDeck) return;
    int side = 0;
    void *a[1] = { &side };
    Il2CppObject *deck = ir::Invoke(mGetDeck, g_bcCached, a);
    if (!Plausible(deck)) return;
    Il2CppClass *kd = *(Il2CppClass **)deck;
    MethodInfo *mCost = ir::ClassMethod(kd, "OnCardCostChanged", 1);
    MethodInfo *mList = ir::ClassMethod(kd, "OnCardListChanged", 1);
    void *arr = *(void **)((const char *)deck + 0x50);
    if (!Plausible(arr)) return;
    const int cnt = *(const int *)((const char *)arr + 0x18);
    void **items = (void **)((const char *)arr + 0x20);
    if (cnt <= 0 || cnt > 64) return;
    int n = 0;
    for (int i = 0; i < cnt; ++i)
    {
        void *card = items[i];
        if (!Plausible(card)) continue;
        if (mCost) { void *ca[1] = { &card }; ir::Invoke(mCost, deck, ca); }
        if (mList) { void *ca[1] = { &card }; ir::Invoke(mList, deck, ca); }
        ++n;
    }
    Log("[bt] 牌堆已通知刷新 %d 张", n);
}
// 无限卡牌兜底：把剩余次数和状态写回可用
void RefillCards()
{
    if (!ArkBattleLive() || !BcReadable(g_bcCached)) return;
    MethodInfo *mGetDeck = ir::ClassMethod(g_bcCls, "GetDeck", 1);
    if (!mGetDeck) mGetDeck = ir::ClassMethod(g_bcCls, "GetDeck_1", 1);
    if (!mGetDeck) { LogOnce("[bt] 卡：GetDeck 未解析"); return; }
    int side = 0;
    void *dargs[1] = { &side };
    Il2CppObject *deck = ir::Invoke(mGetDeck, g_bcCached, dargs);
    if (!Plausible(deck)) return;
    void *arr = *(void **)((const char *)deck + 0x50);      // Il2CppArray<Deck_Card*>
    if (!Plausible(arr)) return;
    const int cnt = *(const int *)((const char *)arr + 0x18);
    void **items = (void **)((const char *)arr + 0x20);
    if (cnt <= 0 || cnt > 64) return;
    int n = 0;
    for (int i = 0; i < cnt; ++i)
    {
        void *card = items[i];
        if (!Plausible(card) || IsDuelTokenCard(card)) continue;
        const int remain = *(int *)((const char *)card + 0x18);
        const int state = *(int *)((const char *)card + 0x1C0);
        if (state == 0) continue; // 跳过 NONE=0 的技能专属隐藏召唤物卡
        if (remain < 99) { const int r = 99; memcpy((char *)card + 0x18, &r, 4); ++n; }
        if (state != 1) { const int s = 1; memcpy((char *)card + 0x1C0, &s, 4); ++n; }
    }
    if (n) InterlockedAdd(&g_cardReset, n);
}

// ---------------------------------------------------------------- 无再部署时间：立刻结束已在冷却中的卡牌
static void FlushRespawningCards()
{
    if (!g_noRedeploy || !ArkBattleLive() || !BcReadable(g_bcCached) || !g_origCardSetState) return;
    MethodInfo *mGetDeck = ir::ClassMethod(g_bcCls, "GetDeck", 1);
    if (!mGetDeck) return;
    int side = 0;
    void *dargs[1] = { &side };
    Il2CppObject *deck = ir::Invoke(mGetDeck, g_bcCached, dargs);
    if (!Plausible(deck)) return;
    void *arr = *(void **)((const char *)deck + 0x50);
    if (!Plausible(arr)) return;
    const int cnt = *(const int *)((const char *)arr + 0x18);
    void **items = (void **)((const char *)arr + 0x20);
    if (cnt <= 0 || cnt > 64) return;
    typedef void (*SetStateFn)(void *, int);
    SetStateFn setState = (SetStateFn)g_origCardSetState;
    int fixed = 0;
    for (int i = 0; i < cnt; ++i)
    {
        void *card = items[i];
        if (!Plausible(card) || IsDuelTokenCard(card)) continue;
        int st = 0;
        if (BtMemReadable((const char *)card + 0x1C0, &st, sizeof(st)) && st == 3)
        {
            setState(card, 1);
            ++fixed;
        }
    }
    if (fixed > 0) InterlockedExchange(&g_cardNotify, 3);
}

// ---------------------------------------------------------------- 自动开技能（我方蓝方存活干员）
static bool AutoSkCdReady(uint32_t uid, DWORD now)
{
    if (!uid) return false;
    for (int i = 0; i < 64; ++i)
    {
        if (g_autoSkCdUid[i] == uid)
        {
            if (now - g_autoSkCdTick[i] < 350) return false;
            g_autoSkCdTick[i] = now;
            return true;
        }
    }
    const int slot = g_autoSkCdCur & 63;
    g_autoSkCdCur = (g_autoSkCdCur + 1) & 63;
    g_autoSkCdUid[slot] = uid;
    g_autoSkCdTick[slot] = now;
    return true;
}

static void AutoCastSkillsTick()
{
    if (!g_autoSkill || !ArkBattleLive() || !BcReadable(g_bcCached)) return;
    if (!g_mBcGetUnitMgr || !g_mCharHasSkill || !g_mGetSp || (!g_mCharOpTrigSkill && !g_mCharRemoteTrig)) return;
    void *um = ir::Invoke(g_mBcGetUnitMgr, g_bcCached, nullptr);
    if (!Plausible(um)) return;
    void *ua = nullptr;
    if (!BtMemReadable((const char *)um + g_offUmTypChars, &ua, sizeof(ua)) || !Plausible(ua))
        BtMemReadable((const char *)um + g_offUmChars, &ua, sizeof(ua));
    if (!Plausible(ua)) return;
    void *items = nullptr;
    int cnt = 0;
    if (!BtMemReadable((const char *)ua + 0x10, &items, sizeof(items)) || !Plausible(items)) return;
    if (!BtMemReadable((const char *)ua + 0x20, &cnt, sizeof(cnt)) || cnt <= 0 || cnt > 256) return;

    int pSide = 0;
    BtMemReadable((const char *)g_bcCached + g_offBcPlayerSide, &pSide, sizeof(pSide));
    const DWORD now = GetTickCount();
    void **ptrs = (void **)((char *)items + 0x20);
    for (int i = 0; i < cnt; ++i)
    {
        void *u = nullptr;
        if (!BtMemReadable(&ptrs[i], &u, sizeof(u)) || !Plausible(u)) continue;
        if (IsUnitDeadOrGone(u) || !IsCharacter(u)) continue;

        // 仅对我方蓝方单位自动开技（side==1），不干扰红方敌对/斗蛐蛐红队
        int side = 0;
        if (!BtMemReadable((const char *)u + 0x1C, &side, sizeof(side)) || side != 1) continue;

        Il2CppObject *hasSk = ir::Invoke(g_mCharHasSkill, u, nullptr);
        if (!hasSk || !UnboxBool(hasSk)) continue;
        if (g_mCharIsInSkill)
        {
            Il2CppObject *inSk = ir::Invoke(g_mCharIsInSkill, u, nullptr);
            if (inSk && UnboxBool(inSk)) continue; // 技能持续/开关已开启中，绝不误关
        }

        int maxSp = 0;
        if (g_mGetMaxSp)
        {
            if (Il2CppObject *mx = ir::Invoke(g_mGetMaxSp, u, nullptr))
                maxSp = ir::UnboxInt(mx);
        }
        if (maxSp <= 0)
            BtMemReadable((const char *)u + g_offEntMaxSp, &maxSp, sizeof(maxSp));

        void *sk = g_mCharGetSkill ? ir::Invoke(g_mCharGetSkill, u, nullptr) : nullptr;
        if (Plausible(sk))
        {
            unsigned char waitEnd = 0;
            BtMemReadable((const char *)sk + 0x98, &waitEnd, sizeof(waitEnd)); // BasicSkill.m_waitForSkillEnd
            if (waitEnd != 0) continue;
            if (g_mSkillIsAffect)
            {
                Il2CppObject *aff = ir::Invoke(g_mSkillIsAffect, sk, nullptr);
                if (aff && UnboxBool(aff)) continue; // 弹药/状态/可随时关闭类技能正在生效，绝不误关
            }
        }
        int costMinSp = 0;
        int skillSpCost = 0;
        unsigned char castNoSp = 0;
        if (Plausible(sk))
        {
            BtMemReadable((const char *)sk + 0x9C, &costMinSp, sizeof(costMinSp)); // BasicSkill.m_costMinSp
            BtMemReadable((const char *)sk + 0xA0, &castNoSp, sizeof(castNoSp));   // BasicSkill.m_castWithNoSp
            void *skData = nullptr;
            if (g_mSkillDataSpCost && BtMemReadable((const char *)sk + 0xB0, &skData, sizeof(skData)) && Plausible(skData))
            {
                if (Il2CppObject *cr = ir::Invoke(g_mSkillDataSpCost, skData, nullptr))
                    skillSpCost = ir::UnboxInt(cr);
            }
        }
        const int needSp = (costMinSp > 0) ? costMinSp : ((skillSpCost > 0) ? skillSpCost : maxSp);

        double sp = 0.0;
        Il2CppObject *spr = ir::Invoke(g_mGetSp, u, nullptr);
        if (spr && ir::Api().il2cpp_object_unbox)
        {
            const long long *vp = (const long long *)ir::Api().il2cpp_object_unbox(spr);
            if (vp) sp = (double)(*vp) / FP_ONE;
        }
        // 按单次释放耗技 m_costMinSp 校验（充能技能存满1层即可放，同时防止可随时停止技能在技力归零后被 IsSuspendable 误关）
        if (!castNoSp && needSp > 0 && sp < (double)needSp - 0.05) continue;

        if (Plausible(sk) && g_mSkillIsOpTrig)
        {
            int opSide = pSide;
            void *oa[1] = { &opSide };
            Il2CppObject *ok = ir::Invoke(g_mSkillIsOpTrig, sk, oa);
            if (!ok || !UnboxBool(ok)) continue;
        }

        uint32_t uid = 0;
        BtMemReadable((const char *)u + 0x18, &uid, sizeof(uid)); // BObject.instanceUid (+0x18)
        if (!AutoSkCdReady(uid, now)) continue;

        bool trig = false;
        if (g_mCharOpTrigSkill)
        {
            int opSide = pSide;
            Il2CppString *extra = nullptr;
            void *ta[2] = { &opSide, extra };
            Il2CppObject *r = ir::Invoke(g_mCharOpTrigSkill, u, ta);
            trig = (r && UnboxBool(r));
        }
        if (!trig && g_mCharRemoteTrig)
        {
            Il2CppObject *r = ir::Invoke(g_mCharRemoteTrig, u, nullptr);
            trig = (r && UnboxBool(r));
        }
        static int s_trigLog = 0;
        if (s_trigLog < 8)
        {
            ++s_trigLog;
            Log("[bt] 自动开技能 uid=%u sp=%.1f/%d trig=%d", uid, sp, needSp, trig ? 1 : 0);
        }
    }
}

// ---------------------------------------------------------------- 怪物血条显示具体数值（123/123）
// 依据 dump.cs + 反汇编 0x16FAE90：UIHudEnemyHpSlider 继承 UITextSlider，
// 原生内置 TextMode.A_SLASH_B (0) = "{0}/{1}"，但正式服怪物血条预制体把 _text(+0x28) 留空了。
// 这里在首次 UpdatePlugin 时动态挂一个原生 UnityEngine.UI.Text（配黑色 Outline 描边）到 _text(+0x28)，
// 之后原版 UITextSlider.SetValue(hp, maxHp) 自动实时渲染 123/123，随对象池回收复用零泄漏。
static bool BtMonoAlive(void *obj)
{
    if (!Plausible(obj)) return false;
    void *nativePtr = nullptr;
    if (!BtMemReadable((const char *)obj + 0x10, &nativePtr, sizeof(nativePtr))) return false;
    return nativePtr != nullptr && (uintptr_t)nativePtr >= 0x10000;
}

static MethodInfo *BtFindNonGenMethod(Il2CppClass *k, const char *name, int argc)
{
    Il2CppApi &api = ir::Api();
    if (!k || !name || !api.il2cpp_class_get_methods || !api.il2cpp_method_get_name || !api.il2cpp_method_get_param_count)
        return ir::ClassMethod(k, name, argc);
    for (Il2CppClass *c = k; c; c = api.il2cpp_class_get_parent ? api.il2cpp_class_get_parent(c) : nullptr)
    {
        void *it = nullptr;
        MethodInfo *m = nullptr;
        while ((m = api.il2cpp_class_get_methods(c, &it)) != nullptr)
        {
            const char *mn = api.il2cpp_method_get_name(m);
            if (!mn || strcmp(mn, name) != 0) continue;
            if ((int)api.il2cpp_method_get_param_count(m) != argc) continue;
            if (api.il2cpp_method_is_generic && api.il2cpp_method_is_generic(m)) continue;
            return m;
        }
    }
    return nullptr;
}

static Il2CppClass *BtFindUnityClass(const char *imgName, const char *ns, const char *name)
{
    if (Il2CppImage *img = ir::Image(imgName))
        if (Il2CppClass *k = ir::ClassFromNS(img, ns, name)) return k;
    return FindClassEx(nullptr, ns, name);
}

static Il2CppObject *BtTypeOf(Il2CppClass *k)
{
    Il2CppApi &api = ir::Api();
    if (!k || !api.il2cpp_class_get_type || !api.il2cpp_type_get_object) return nullptr;
    Il2CppType *t = api.il2cpp_class_get_type(k);
    return t ? api.il2cpp_type_get_object(t) : nullptr;
}

static void BtReadManagedStrAscii(void *s, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!Plausible(s)) return;
    int len = 0;
    if (!BtMemReadable((const char *)s + 0x10, &len, sizeof(len))) return;
    if (len <= 0 || len > 512) return;
    int n = (len < cap - 1) ? len : (cap - 1);
    unsigned short wbuf[128];
    if (n > 127) n = 127;
    if (!BtMemReadable((const char *)s + 0x14, wbuf, (size_t)n * sizeof(unsigned short))) return;
    int o = 0;
    for (int i = 0; i < n && o < cap - 1; ++i)
        out[o++] = (wbuf[i] >= 32 && wbuf[i] < 127) ? (char)wbuf[i] : '_';
    out[o] = 0;
}

static bool BtStrContainsI(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    const size_t nl = strlen(needle);
    for (const char *p = hay; *p; ++p)
    {
        size_t i = 0;
        while (i < nl && p[i])
        {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            ++i;
        }
        if (i == nl) return true;
    }
    return false;
}

static bool BtFontHasBasicHpChars(void *font)
{
    if (!BtMonoAlive(font)) return false;
    if (!g_mFontHasChar) return true;
    static const unsigned int kNeed[4] = { '0', '5', '9', '/' };
    for (int i = 0; i < 4; ++i)
    {
        unsigned int ch = kNeed[i];
        void *a[1] = { &ch };
        Il2CppObject *r = ir::Invoke(g_mFontHasChar, font, a);
        if (r && !UnboxBool(r)) return false;
    }
    return true;
}

static bool BtFontIsDynamic(void *font)
{
    if (!BtMonoAlive(font) || !g_mFontGetDynamic) return true;
    Il2CppObject *r = ir::Invoke(g_mFontGetDynamic, font, nullptr);
    return r ? UnboxBool(r) : false;
}

static int BtScoreFont(void *font, char *nameOut, int nameCap, bool *dynOut)
{
    if (nameOut && nameCap > 0) nameOut[0] = 0;
    if (dynOut) *dynOut = false;
    if (!BtMonoAlive(font)) return -9999;

    const bool dyn = BtFontIsDynamic(font);
    if (dynOut) *dynOut = dyn;

    char nm[96] = { 0 };
    if (g_mObjGetName)
    {
        Il2CppObject *ns = ir::Invoke(g_mObjGetName, font, nullptr);
        BtReadManagedStrAscii(ns, nm, sizeof(nm));
    }
    if (nameOut && nameCap > 0) snprintf(nameOut, (size_t)nameCap, "%s", nm);

    if (!BtFontHasBasicHpChars(font)) return -5000;

    int score = dyn ? 100 : -20;
    // 最高优先：明日方舟费用/干员等级同款硬朗几何数字字体（Bender / Novecento / Oswald / DIN / Geometos 等）
    if (BtStrContainsI(nm, "bender")   || BtStrContainsI(nm, "novecento") ||
        BtStrContainsI(nm, "geometos") || BtStrContainsI(nm, "oswald") ||
        BtStrContainsI(nm, "din")      || BtStrContainsI(nm, "bebas") ||
        BtStrContainsI(nm, "eurostile")|| BtStrContainsI(nm, "agency"))
        score += 220;
    else if (BtStrContainsI(nm, "notosans") || BtStrContainsI(nm, "sourcehan") ||
             BtStrContainsI(nm, "harmony")  || BtStrContainsI(nm, "arial") ||
             BtStrContainsI(nm, "pingfang") || BtStrContainsI(nm, "helvetica") ||
             BtStrContainsI(nm, "droid")    || BtStrContainsI(nm, "fz"))
        score += 50;
    if (BtStrContainsI(nm, "bold") || BtStrContainsI(nm, "medium") || BtStrContainsI(nm, "regular"))
        score += 12;
    if (BtStrContainsI(nm, "icon")   || BtStrContainsI(nm, "symbol") ||
        BtStrContainsI(nm, "roman")  || BtStrContainsI(nm, "banner") ||
        BtStrContainsI(nm, "chess")  || BtStrContainsI(nm, "deco") ||
        BtStrContainsI(nm, "emoji"))
        score -= 120;
    if ((uintptr_t)font < 0x200000000ULL) score += 15;
    return score;
}

static void *BtTryFontFromUiComp(Il2CppClass *cls, size_t textOff, char *nameOut, int nameCap)
{
    if (!cls || !g_mObjFindOfType || !g_mTextGetFont) return nullptr;
    Il2CppObject *tObj = BtTypeOf(cls);
    if (!tObj) return nullptr;
    void *a[1] = { tObj };
    Il2CppObject *comp = ir::Invoke(g_mObjFindOfType, nullptr, a);
    if (!BtMonoAlive(comp)) return nullptr;
    void *txtObj = nullptr;
    if (!BtMemReadable((const char *)comp + textOff, &txtObj, sizeof(txtObj)) || !BtMonoAlive(txtObj))
        return nullptr;
    Il2CppObject *f = ir::Invoke(g_mTextGetFont, txtObj, nullptr);
    if (!BtMonoAlive(f) || !BtFontHasBasicHpChars(f)) return nullptr;
    if (nameOut && nameCap > 0)
    {
        nameOut[0] = 0;
        if (g_mObjGetName)
        {
            Il2CppObject *ns = ir::Invoke(g_mObjGetName, f, nullptr);
            BtReadManagedStrAscii(ns, nameOut, nameCap);
        }
    }
    return f;
}

static void *BtGetUiFont()
{
    if (BtMonoAlive(g_cachedUiFont) && g_cachedUiFontExact) return g_cachedUiFont;

    // 1) 首选直接从战斗费用面板(UICostPanel._costLabel +0x18) / 部署卡牌(UICard._costLabel +0x48)
    //    / 干员卡等级(UICharacterCardPanel._textLevel +0x68) 抓取原生完全同款字体
    if (!g_kUiCostPanel)    g_kUiCostPanel    = FindClassEx("Torappu.Battle.UI.UICostPanel", "Torappu.Battle.UI", "UICostPanel");
    if (!g_kUiCard)         g_kUiCard         = FindClassEx("Torappu.Battle.UI.UICard", "Torappu.Battle.UI", "UICard");
    if (!g_kUiCharCardPanel)g_kUiCharCardPanel= FindClassEx("Torappu.UI.CharacterCard.UICharacterCardPanel", "Torappu.UI.CharacterCard", "UICharacterCardPanel");

    char nm[96] = { 0 };
    void *exact = BtTryFontFromUiComp(g_kUiCostPanel, 0x18, nm, sizeof(nm));
    const char *srcTag = "UICostPanel._costLabel";
    if (!exact) { exact = BtTryFontFromUiComp(g_kUiCard, 0x48, nm, sizeof(nm)); srcTag = "UICard._costLabel"; }
    if (!exact) { exact = BtTryFontFromUiComp(g_kUiCharCardPanel, 0x68, nm, sizeof(nm)); srcTag = "UICharCard._textLevel"; }
    if (BtMonoAlive(exact))
    {
        g_cachedUiFont = exact;
        g_cachedUiFontExact = true;
        snprintf(g_cachedUiFontName, sizeof(g_cachedUiFontName), "%s", nm[0] ? nm : "(unnamed)");
        Log("[bt] 怪物血条选定字体(%s): %s (ptr=%p dyn=%d)", srcTag, g_cachedUiFontName, exact, BtFontIsDynamic(exact) ? 1 : 0);
        return exact;
    }

    if (BtMonoAlive(g_cachedUiFont)) return g_cachedUiFont;
    g_cachedUiFont = nullptr;
    g_cachedUiFontName[0] = 0;
    g_cachedUiFontExact = false;

    void *best = nullptr;
    int   bestScore = -9999;
    bool  bestDyn = false;
    char  bestNm[96] = { 0 };

    if (g_mResFindAll && g_kUnityFont)
    {
        if (Il2CppObject *fType = BtTypeOf(g_kUnityFont))
        {
            void *a[1] = { fType };
            Il2CppObject *arr = ir::Invoke(g_mResFindAll, nullptr, a);
            if (Plausible(arr))
            {
                uintptr_t len = 0;
                if (BtMemReadable((const char *)arr + 0x18, &len, sizeof(len)) && len > 0 && len <= 256)
                {
                    for (uintptr_t i = 0; i < len; ++i)
                    {
                        void *f = nullptr;
                        if (!BtMemReadable((const char *)arr + 0x20 + i * sizeof(void *), &f, sizeof(f))) break;
                        char fnm[96] = { 0 };
                        bool dyn = false;
                        const int sc = BtScoreFont(f, fnm, sizeof(fnm), &dyn);
                        if (sc > bestScore)
                        {
                            bestScore = sc;
                            best = f;
                            bestDyn = dyn;
                            snprintf(bestNm, sizeof(bestNm), "%s", fnm);
                        }
                    }
                }
            }
        }
    }

    if ((!best || bestScore < 0) && g_mResGetBuiltin && g_kUnityFont && ir::Api().il2cpp_string_new)
    {
        static const char *const kBuiltins[2] = { "Arial.ttf", "LegacyRuntime.ttf" };
        if (Il2CppObject *fType = BtTypeOf(g_kUnityFont))
        {
            for (int i = 0; i < 2; ++i)
            {
                Il2CppString *s = ir::Api().il2cpp_string_new(kBuiltins[i]);
                if (!s) continue;
                void *a[2] = { fType, s };
                Il2CppObject *f = ir::Invoke(g_mResGetBuiltin, nullptr, a);
                if (BtMonoAlive(f))
                {
                    char fnm[96] = { 0 };
                    bool dyn = false;
                    const int sc = BtScoreFont(f, fnm, sizeof(fnm), &dyn);
                    if (sc > bestScore)
                    {
                        bestScore = sc;
                        best = f;
                        bestDyn = dyn;
                        snprintf(bestNm, sizeof(bestNm), "%s", fnm[0] ? fnm : kBuiltins[i]);
                    }
                }
            }
        }
    }

    if (BtMonoAlive(best))
    {
        g_cachedUiFont = best;
        g_cachedUiFontExact = (bestScore >= 300); // 命中 Bender/Novecento/DIN 等数字字体即视为精确
        snprintf(g_cachedUiFontName, sizeof(g_cachedUiFontName), "%s", bestNm[0] ? bestNm : "(unnamed)");
        Log("[bt] 怪物血条选定字体(扫描): %s (ptr=%p dyn=%d score=%d)", g_cachedUiFontName, best, bestDyn ? 1 : 0, bestScore);
        return best;
    }
    return nullptr;
}

static bool BtCheckAutoChess()
{
    void *bc = g_bcCached;
    if (!BcReadable(bc) || !g_bcCls)
    {
        InterlockedExchange(&g_inAutoChess, 0);
        return false;
    }
    if (!g_mBcIsAutoChess)
        g_mBcIsAutoChess = BtFindNonGenMethod(g_bcCls, "get_isAutoChessMode", 0);
    bool inAc = false;
    if (g_mBcIsAutoChess)
    {
        Il2CppObject *r = ir::Invoke(g_mBcIsAutoChess, bc, nullptr);
        if (r) inAc = UnboxBool(r);
    }
    InterlockedExchange(&g_inAutoChess, inAc ? 1 : 0);
    return inAc;
}

static void BtSetCompGoActive(void *comp, bool active)
{
    if (!BtMonoAlive(comp) || !g_mCompGetGo || !g_mGoSetActive) return;
    Il2CppObject *go = ir::Invoke(g_mCompGetGo, comp, nullptr);
    if (!BtMonoAlive(go)) return;
    if (g_mGoGetActiveSelf)
    {
        Il2CppObject *cur = ir::Invoke(g_mGoGetActiveSelf, go, nullptr);
        if (cur && (UnboxBool(cur) == active)) return;
    }
    unsigned char b = active ? 1 : 0;
    void *a[1] = { &b };
    ir::Invoke(g_mGoSetActive, go, a);
}

static void EnsureEnemyHpText(void *slider)
{
    if (!BtMonoAlive(slider) || !g_kUnityGo || !g_mGoCtorStr || !g_mGoAddComp || !g_kUiText) return;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_object_new || !api.il2cpp_string_new) return;
    void *font = BtGetUiFont();
    if (!BtMonoAlive(font)) return;
    // 优先挂在底层 UnityEngine.UI.Slider(_slider +0x18) 节点上，确保无论普通怪/精英/Boss 都与血条绝对居中对齐
    void *innerSlider = nullptr;
    BtMemReadable((const char *)slider + 0x18, &innerSlider, sizeof(innerSlider));
    void *parentTf = nullptr;
    if (BtMonoAlive(innerSlider) && g_mCompGetTf)
        parentTf = ir::Invoke(g_mCompGetTf, innerSlider, nullptr);
    if (!BtMonoAlive(parentTf) && g_mCompGetTf)
        parentTf = ir::Invoke(g_mCompGetTf, slider, nullptr);
    if (!BtMonoAlive(parentTf)) return;

    Il2CppObject *go = api.il2cpp_object_new(g_kUnityGo);
    if (!Plausible(go)) return;
    Il2CppString *goName = api.il2cpp_string_new("ArkHpNum");
    void *ca[1] = { goName };
    ir::Invoke(g_mGoCtorStr, go, ca);
    if (!BtMonoAlive(go)) return;

    void *childTf = g_mGoGetTf ? ir::Invoke(g_mGoGetTf, go, nullptr) : nullptr;
    if (BtMonoAlive(childTf) && g_mTfSetParent)
    {
        unsigned char keepWorld = 0;
        void *pa[2] = { parentTf, &keepWorld };
        ir::Invoke(g_mTfSetParent, childTf, pa);
    }

    Il2CppObject *txtType = BtTypeOf(g_kUiText);
    if (!txtType) return;
    void *aa[1] = { txtType };
    Il2CppObject *txt = ir::Invoke(g_mGoAddComp, go, aa);
    if (!BtMonoAlive(txt)) return;

    if (g_mTextSetFont)     { void *a[1] = { font }; ir::Invoke(g_mTextSetFont, txt, a); }
    if (g_mTextSetFontSize) { int sz = 30; void *a[1] = { &sz }; ir::Invoke(g_mTextSetFontSize, txt, a); }
    if (g_mTextSetAlign)    { int al = 4;  void *a[1] = { &al }; ir::Invoke(g_mTextSetAlign, txt, a); } // MiddleCenter
    if (g_mTextSetHOver)    { int ov = 1;  void *a[1] = { &ov }; ir::Invoke(g_mTextSetHOver, txt, a); } // Overflow
    if (g_mTextSetVOver)    { int ov = 1;  void *a[1] = { &ov }; ir::Invoke(g_mTextSetVOver, txt, a); } // Overflow
    if (g_mGraphicSetRay)   { unsigned char f = 0; void *a[1] = { &f }; ir::Invoke(g_mGraphicSetRay, txt, a); }
    if (g_mGraphicSetColor)
    {
        struct BtColor { float r, g, b, a; } col = { 1.0f, 1.0f, 1.0f, 1.0f };
        void *a[1] = { &col };
        ir::Invoke(g_mGraphicSetColor, txt, a);
    }

    // 轻度柔和投影替代粗黑 Outline，保持干净利落的纯白原生观感同时在浅色地面可读
    if (g_kUiShadow)
    {
        if (Il2CppObject *shType = BtTypeOf(g_kUiShadow))
        {
            void *oa[1] = { shType };
            Il2CppObject *shComp = ir::Invoke(g_mGoAddComp, go, oa);
            if (BtMonoAlive(shComp))
            {
                if (g_mShadowSetColor)
                {
                    struct BtColor { float r, g, b, a; } sc = { 0.0f, 0.0f, 0.0f, 0.48f };
                    void *a[1] = { &sc };
                    ir::Invoke(g_mShadowSetColor, shComp, a);
                }
                if (g_mShadowSetDist)
                {
                    struct BtVec2 { float x, y; } sd = { 0.8f, -0.8f };
                    void *a[1] = { &sd };
                    ir::Invoke(g_mShadowSetDist, shComp, a);
                }
            }
        }
    }

    // 直接居中叠在血条正中央（与原版 UITextSlider / 私服 HUD 样式一致）
    void *rt = g_mGraphicGetRt ? ir::Invoke(g_mGraphicGetRt, txt, nullptr) : childTf;
    if (BtMonoAlive(rt))
    {
        struct BtVec2 { float x, y; };
        struct BtVec3 { float x, y, z; };
        if (g_mRtSetAnchorMin)   { BtVec2 v = { 0.0f, 0.0f }; void *a[1] = { &v }; ir::Invoke(g_mRtSetAnchorMin, rt, a); }
        if (g_mRtSetAnchorMax)   { BtVec2 v = { 1.0f, 1.0f }; void *a[1] = { &v }; ir::Invoke(g_mRtSetAnchorMax, rt, a); }
        if (g_mRtSetPivot)       { BtVec2 v = { 0.5f, 0.5f }; void *a[1] = { &v }; ir::Invoke(g_mRtSetPivot, rt, a); }
        if (g_mRtSetAnchoredPos) { BtVec2 v = { 0.0f, 0.0f }; void *a[1] = { &v }; ir::Invoke(g_mRtSetAnchoredPos, rt, a); }
        if (g_mRtSetSizeDelta)   { BtVec2 v = { 0.0f, 0.0f }; void *a[1] = { &v }; ir::Invoke(g_mRtSetSizeDelta, rt, a); }
        if (g_mTfSetLocalScale)  { BtVec3 v = { 0.55f, 0.55f, 1.0f }; void *a[1] = { &v }; ir::Invoke(g_mTfSetLocalScale, rt, a); }
    }

    *(void **)((char *)slider + 0x28) = txt; // UITextSlider._text
    *(int *)((char *)slider + 0x30) = 0;     // TextMode.A_SLASH_B (123/123)
    static int s_logN = 0;
    if (s_logN < 5)
    {
        ++s_logN;
        Log("[bt] 怪物血条显数字已挂载 slider=%p text=%p font=%p", slider, (void *)txt, font);
    }
}

static void DetourEnemyHpUpdate(void *self, void *mi)
{
    typedef void (*Fn)(void *, void *);
    Fn orig = (Fn)g_origEnemyHpUpdate;
    if (Plausible(self))
    {
        void *txt = nullptr;
        BtMemReadable((const char *)self + 0x28, &txt, sizeof(txt));
        if (g_enemyHpNum)
        {
            if (!BtMonoAlive(txt))
                EnsureEnemyHpText(self);
            else
            {
                if (g_mTextGetFont && g_mTextSetFont)
                {
                    Il2CppObject *curFont = ir::Invoke(g_mTextGetFont, txt, nullptr);
                    void *wantFont = BtGetUiFont();
                    if (BtMonoAlive(wantFont) && (!BtMonoAlive(curFont) || curFont != wantFont))
                    {
                        void *fa[1] = { wantFont };
                        ir::Invoke(g_mTextSetFont, txt, fa);
                    }
                }
                *(int *)((char *)self + 0x30) = 0; // TextMode.A_SLASH_B
                BtSetCompGoActive(txt, true);
            }
        }
        else if (BtMonoAlive(txt))
        {
            BtSetCompGoActive(txt, false);
        }
    }
    if (orig) orig(self, mi);
}

} // namespace

// 准备期是否改写棋子皮肤数据：
//   0 = 不动
//   1 = 只改 CharacterLnst.skinLd(+0x38)
//   2 = 同时改 ChessSquad.skinData(+0x48)（卫戍局内单位真正读的是这个）
// ★ 2026-12-02：局内造单位的路径不会调 Character._PreprocessSkin，
//   只能靠 ChessSquad 这两个字段，所以默认开到 2。
volatile LONG g_prepSkin = 2;

// ================================================================ 对外

// 当前是否真的有一场战斗在跑（BattleController 实例存在、类型正确、状态是 PLAYING）。
// ★ 只读类指针和状态字段，不调任何托管方法 —— 对象可能已销毁。
// ★ 倍速门禁用它。只判「控制器存在」不够：卫戍的准备界面、局内商店、活动界面
//   都会有 BattleController 实例，但状态是 INITED_BUT_NOT_START，此时改时间缩放
//   就等于把整个游戏（含 UI）带着加速。
//   dump 核实：private State m_state; // 0x228
//              State = { NONE, INITED_BUT_NOT_START, PLAYING, FINISHED } → PLAYING = 2
bool ArkBattleLive()
{
    void *bc = g_bcCached;
    if (!BcReadable(bc))
    {
        if (bc) g_bcCached = nullptr;
        return false;
    }
    unsigned char loaded = 0;
    if (!BtMemReadable((const char *)bc + 0x208, &loaded, sizeof(loaded)) || !loaded) return false;
    int st = 0;
    if (!BtMemReadable((const char *)bc + 0x228, &st, sizeof(st))) return false;
    if (st != 2)
    {
        static int s_logged = 0;
        static int s_lastState = -1;
        if (st != s_lastState)
        {
            s_lastState = st;
            if (s_logged < 8)
            {
                ++s_logged;
                Log("[bt] 倍速门禁：控制器状态=%d（非 PLAYING，跳过倍速）", st);
            }
        }
        return false;
    }
    return true;
}

void ArkBattleReady()
{
    if (!ir::Ready()) return;
    CfgPath();
    LoadSettings();

    g_chCls    = FindClassEx("Torappu.Battle.Character", "Torappu.Battle", "Character");
    g_enCls    = FindClassEx("Torappu.Battle.Enemy", "Torappu.Battle", "Enemy");
    g_bcCls    = FindClassEx("Torappu.Battle.BattleController", "Torappu.Battle", "BattleController");
    g_attrCls  = FindClassEx("Torappu.Battle.Attributes", "Torappu.Battle", "Attributes");
    g_skillCls = FindClassEx("Torappu.Battle.BasicSkill", "Torappu.Battle", "BasicSkill");
    g_deckCls  = FindClassEx("Torappu.Battle.Deck", "Torappu.Battle", "Deck");
    g_cardCls  = FindClassEx("Torappu.Battle.Deck_Card", "Torappu.Battle", "Deck_Card");
    g_tileCls      = FindClassEx("Torappu.Battle.Tile", "Torappu.Battle", "Tile");
    g_buildCondCls = FindClassEx("Torappu.Battle.BuildCondition", "Torappu.Battle", "BuildCondition");
    if (g_tileCls)
    {
        g_mTileIsHidden = ir::ClassMethod(g_tileCls, "get_isHidden", 0);
        g_mTileGetChar  = ir::ClassMethod(g_tileCls, "GetCharacter", 0);
    }

    // AttributeType 的枚举值：ATK / DEF / MAGIC_RESISTANCE / ATTACK_SPEED
    // dump 里枚举只有名字，值靠反射读静态字面量；读不到才退回声明顺序。
    {
        Il2CppClass *kType = FindClassEx("Torappu.AttributeType", "Torappu", "AttributeType");
        g_typeRtk  = EnumLntOf(kType, "ATK", 1);
        g_typeDef  = EnumLntOf(kType, "DEF", 2);
        g_typeRes  = EnumLntOf(kType, "MAGIC_RESISTANCE", 3);
        g_typeRspd = EnumLntOf(kType, "ATTACK_SPEED", 7);
        Log("[bt] AttributeType 值：ATK=%d DEF=%d RES=%d ASPD=%d (class=%p)",
            g_typeRtk, g_typeDef, g_typeRes, g_typeRspd, (void *)kType);
    }
    if (!g_cardCls)
    {
        // Deck.Card 是 Deck 的嵌套类（dump: `// 嵌套于 Deck` / `class Card`），
        // il2cpp 里名字是 Deck_Card，但 il2cpp_class_from_name 按 NS+名 查不到。
        // ★ 2026-12-03 修：老的扫描兜底只比类名就收，镜像里叫 Card 的类有一堆
        //   （牌堆卡、UL 卡、活动卡…），收到了错的那个 → get_cost/get_readyToSpawn
        //   全部解析失败 → 卡牌那几个钩子一个都没装上，表现就是「无再部署时间不生效」。
        //   现在必须**方法特征**匹配：同时有 get_remainingCnt / get_respawnRemainingTime /
        //   get_readyToSpawn 三个方法才算 Deck.Card。
        Il2CppApi &ac = ir::Api();
        Il2CppImage *imgc = ir::Image(MOD_MAIN_IMAGE);
        if (imgc && ac.il2cpp_image_get_class_count && ac.il2cpp_image_get_class &&
            ac.il2cpp_class_get_name && ac.il2cpp_class_get_method_from_name)
        {
            const size_t tot = ac.il2cpp_image_get_class_count(imgc);
            int shown = 0;
            for (size_t ci = 0; ci < tot; ++ci)
            {
                Il2CppClass *k = ac.il2cpp_image_get_class(imgc, ci);
                if (!k) continue;
                const char *nm = ac.il2cpp_class_get_name(k);
                if (!nm) continue;
                if (strcmp(nm, "Deck_Card") && strcmp(nm, "Card")) continue;
                const bool ok = ac.il2cpp_class_get_method_from_name(k, "get_remainingCnt", 0) &&
                                ac.il2cpp_class_get_method_from_name(k, "get_respawnRemainingTime", 0) &&
                                ac.il2cpp_class_get_method_from_name(k, "get_readyToSpawn", 0);
                if (!ok)
                {
                    if (shown < 6) { ++shown; Log("[bt] 跳过同名 Card 类 %p（缺卡牌方法）", (void *)k); }
                    continue;
                }
                g_cardCls = k;
                const char *nsn = ac.il2cpp_class_get_namespace ? ac.il2cpp_class_get_namespace(k) : "";
                Log("[bt] Deck.Card 类 = %p  name=%s ns=%s（按方法特征选中）",
                    (void *)k, nm, nsn ? nsn : "");
                break;
            }
        }
        if (!g_cardCls) Log("[bt] ★ 没找到 Deck.Card，卡牌相关功能（无限卡牌/无再部署）会全部失效");
    }
    Il2CppClass *entCls = FindClassEx("Torappu.Battle.Entity", "Torappu.Battle", "Entity");

    // 只用于「退出倍速时把全局时间缩放压回 1.0」
    {
        Il2CppImage *uimg = ir::Image("UnityEngine.CoreModule.dll");
        Il2CppClass *kTime = uimg ? ir::ClassFromNS(uimg, "UnityEngine", "Time") : nullptr;
        if (!kTime) kTime = FindClassEx("UnityEngine.Time", "UnityEngine", "Time");
        g_mUnityTs = kTime ? ir::ClassMethod(kTime, "set_timeScale", 1) : nullptr;
        if (g_mUnityTs && *(void **)g_mUnityTs)
            g_fnUnitySetTs = (void (*)(float))(*(void **)g_mUnityTs);
        else
        {
            HMODULE ga = GetModuleHandleA("GameAssembly.dll");
            if (ga) g_fnUnitySetTs = (void (*)(float))((char *)ga + 0x6EE5250);
        }
        Log("[bt] Time.set_timeScale 句柄 = %p (class=%p fn=%p)", (void *)g_mUnityTs, (void *)kTime, (void *)g_fnUnitySetTs);
    }

    if (g_bcCls)
    {
        g_mBcSetTs = ir::ClassMethod(g_bcCls, "set_timeScale", 1);
        g_mFinish  = ir::ClassMethod(g_bcCls, "FinishGame", 3);
        g_mMarkWin = ir::ClassMethod(g_bcCls, "MarkAlwaysWinWhenFinish", 1);
        // 无限费用：读/写/上限/判定全接管
        g_mGetCost        = ir::ClassMethod(g_bcCls, "GetCost", 1);
        g_mSetCost        = ir::ClassMethod(g_bcCls, "SetCost", 2);
        g_mGetMaxCost     = ir::ClassMethod(g_bcCls, "GetMaxCost", 1);
        g_mBcIsCostEnough = ir::ClassMethod(g_bcCls, "IsCostEnough", 2);
    }
    // 底层 BattleCostManager（真正存 ObscuredInt 并执行部署/装置耗费判定）
    g_costMgrCls = FindClassEx("Torappu.Battle.BattleCostManager", "Torappu.Battle", "BattleCostManager");
    if (g_costMgrCls)
    {
        g_mMgrGetCost      = ir::ClassMethod(g_costMgrCls, "GetCost", 1);
        g_mMgrSetCost      = ir::ClassMethod(g_costMgrCls, "SetCost", 2);
        g_mMgrGetMaxCost   = ir::ClassMethod(g_costMgrCls, "GetMaxCost", 1);
        g_mMgrIsCostEnough = ir::ClassMethod(g_costMgrCls, "IsCostEnough", 2);
    }
    Log("[bt] 费用管理器通道: CostMgr=%p get=%p set=%p max=%p enough=%p",
        (void *)g_costMgrCls, (void *)g_mMgrGetCost, (void *)g_mMgrSetCost,
        (void *)g_mMgrGetMaxCost, (void *)g_mMgrIsCostEnough);
    if (entCls)
    {
        g_mSetHp    = ir::ClassMethod(entCls, "set_hp", 1);
        g_mGetHp    = ir::ClassMethod(entCls, "get_hp", 0);
        g_mGetSp    = ir::ClassMethod(entCls, "get_sp", 0);
        g_mSetSp    = ir::ClassMethod(entCls, "set_sp", 1);
        g_mGetMaxSp = ir::ClassMethod(entCls, "get_maxSp", 0);
        g_mSuicide  = ir::ClassMethod(entCls, "Suicide", 2);
        if (g_enCls) g_mSwitchDead = ir::ClassMethod(g_enCls, "SwitchToDeadState", 0);
    }
    if (g_attrCls) g_mGetValue = ir::ClassMethod(g_attrCls, "GetValue", 1);

    // 攻速：挂在实例方法 Entity.get_attackTime() 上，确保只对我方生效、不影响敌方
    {
        g_mEntAtkTime = entCls ? ir::ClassMethod(entCls, "get_attackTime", 0) : nullptr;
        void *fn = g_mEntAtkTime ? *(void **)g_mEntAtkTime : nullptr;
        if (fn) g_origEntAtkTime = il2cpp::hook::Detour(fn, (void *)DetourEntityAtkTime);
        Log("[bt] 攻速间隔钩子(仅我方) = %p (Entity=%p fn=%p)", g_origEntAtkTime, (void *)entCls, fn);
    }
    if (g_chCls)
    {
        g_mLsPlayerChar = ir::ClassMethod(g_chCls, "get_isPlayerCharacter", 0);
        g_mLsToken      = ir::ClassMethod(g_chCls, "get_isToken", 0);
    }

    // 装钩子
    if (g_mBcSetTs && !g_origBcSetTs)
    {
        void *fn = *(void **)g_mBcSetTs;
        if (fn) g_origBcSetTs = il2cpp::hook::Detour(fn, (void *)DetourBcSetTs);
    }
    if (g_bcCls && !g_origBcOnDestroy)
    {
        MethodInfo *mOd = ir::ClassMethod(g_bcCls, "OnDestroy", 0);
        void *fn = mOd ? *(void **)mOd : nullptr;
        if (fn) g_origBcOnDestroy = il2cpp::hook::Detour(fn, (void *)DetourBcOnDestroy);
        Log("[bt] OnDestroy 钩子 = %p (fn=%p)", g_origBcOnDestroy, fn);
    }
    if (g_mGetValue && !g_origGetValue)
    {
        void *fn = *(void **)g_mGetValue;
        if (fn) g_origGetValue = il2cpp::hook::Detour(fn, (void *)DetourGetValue);
    }
    if (g_mSetHp && !g_origSetHp)
    {
        void *fn = *(void **)g_mSetHp;
        if (fn) g_origSetHp = il2cpp::hook::Detour(fn, (void *)DetourSetHp);
    }
    if (g_mGetHp && !g_origGetHp)
    {
        void *fn = *(void **)g_mGetHp;
        if (fn) g_origGetHp = il2cpp::hook::Detour(fn, (void *)DetourGetHp);
        Log("[bt] get_hp 钩子 = %p", g_origGetHp);
    }
    // 无限费用：外层 GetCost/SetCost + 底层 BattleCostManager + IsCostEnough
    if (g_mGetCost && !g_origGetCost)
    {
        void *fn = *(void **)g_mGetCost;
        if (fn) g_origGetCost = il2cpp::hook::Detour(fn, (void *)DetourGetCost);
    }
    if (g_mSetCost && !g_origSetCost)
    {
        void *fn = *(void **)g_mSetCost;
        if (fn) g_origSetCost = il2cpp::hook::Detour(fn, (void *)DetourSetCost);
    }
    if (g_mBcIsCostEnough && !g_origBcIsCostEnough)
    {
        void *fn = *(void **)g_mBcIsCostEnough;
        if (fn) g_origBcIsCostEnough = il2cpp::hook::Detour(fn, (void *)DetourBcIsCostEnough);
    }
    if (g_mMgrSetCost && !g_origMgrSetCost)
    {
        void *fn = *(void **)g_mMgrSetCost;
        if (fn) g_origMgrSetCost = il2cpp::hook::Detour(fn, (void *)DetourMgrSetCost);
    }
    if (g_mMgrIsCostEnough && !g_origMgrIsCostEnough)
    {
        void *fn = *(void **)g_mMgrIsCostEnough;
        if (fn) g_origMgrIsCostEnough = il2cpp::hook::Detour(fn, (void *)DetourMgrIsCostEnough);
    }
    Log("[bt] 费用钩子: bcGet=%p bcSet=%p bcEnough=%p mgrSet=%p mgrEnough=%p",
        g_origGetCost, g_origSetCost, g_origBcIsCostEnough, g_origMgrSetCost, g_origMgrIsCostEnough);

    // 无限部署位 + 蓝门漏怪不掉血
    if (g_bcCls)
    {
        MethodInfo *mGetLim = ir::ClassMethod(g_bcCls, "GetNumCharacterLimit", 1);
        MethodInfo *mGetRem = ir::ClassMethod(g_bcCls, "GetRemainingAvailableCharacterCnt", 1);
        MethodInfo *mModLim = ir::ClassMethod(g_bcCls, "ModifyCharacterLimit", 3);
        MethodInfo *mModLp  = ir::ClassMethod(g_bcCls, "ModifyLifePoint", 4);
        if (mGetLim && *(void **)mGetLim && !g_origGetCharLimit)
            g_origGetCharLimit = il2cpp::hook::Detour(*(void **)mGetLim, (void *)DetourGetCharLimit);
        if (mGetRem && *(void **)mGetRem && !g_origGetRemCharCnt)
            g_origGetRemCharCnt = il2cpp::hook::Detour(*(void **)mGetRem, (void *)DetourGetRemCharCnt);
        if (mModLim && *(void **)mModLim && !g_origModifyCharLimit)
            g_origModifyCharLimit = il2cpp::hook::Detour(*(void **)mModLim, (void *)DetourModifyCharLimit);
        if (mModLp && *(void **)mModLp && !g_origModifyLifePoint)
            g_origModifyLifePoint = il2cpp::hook::Detour(*(void **)mModLp, (void *)DetourModifyLifePoint);
        Log("[bt] 部署位/蓝门钩子: getLim=%p getRem=%p modLim=%p modLp=%p",
            g_origGetCharLimit, g_origGetRemCharCnt, g_origModifyCharLimit, g_origModifyLifePoint);
    }
    if (g_mGetSp && !g_origGetSp)
    {
        void *fn = *(void **)g_mGetSp;
        if (fn) g_origGetSp = il2cpp::hook::Detour(fn, (void *)DetourGetSp);
    }
    if (g_mSetSp && !g_origSetSp)
    {
        void *fn = *(void **)g_mSetSp;
        if (fn) g_origSetSp = il2cpp::hook::Detour(fn, (void *)DetourSetSp);
    }
    if (entCls && !g_origUndeadable)
    {
        MethodInfo *mu = ir::ClassMethod(entCls, "get_isUndeadable", 0);
        void *fn = mu ? *(void **)mu : nullptr;
        if (fn) g_origUndeadable = il2cpp::hook::Detour(fn, (void *)DetourUndeadable);
    }
    if (g_skillCls && !g_origSpEnough) HookRllSkillSpChecks();
    if (g_cardCls)
    {
        if (!g_origCardSetState)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "set_state", 1);
            if (m) g_origCardSetState = il2cpp::hook::Detour(*(void **)m, (void *)DetourCardSetState);
        }
        if (!g_origCardCost)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "get_cost", 0);
            if (m) g_origCardCost = il2cpp::hook::Detour(*(void **)m, (void *)DetourCardCost);
        }
        if (!g_origCardReady)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "get_readyToSpawn", 0);
            if (m) g_origCardReady = il2cpp::hook::Detour(*(void **)m, (void *)DetourCardReady);
        }
        if (!g_origRemainCnt)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "get_remainingCnt", 0);
            if (m) g_origRemainCnt = il2cpp::hook::Detour(*(void **)m, (void *)DetourRemainCnt);
        }
        if (!g_origRespawnTime)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "get_respawnRemainingTime", 0);
            if (m) g_origRespawnTime = il2cpp::hook::Detour(*(void **)m, (void *)DetourRespawnTime);
        }
        if (!g_origReadyNoCost)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "get_readyToSpawnWithoutCheckCost", 0);
            if (m) g_origReadyNoCost = il2cpp::hook::Detour(*(void **)m, (void *)DetourReadyNoCost);
        }
        if (!g_origRespawnValid)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "get_respawnValid", 0);
            if (m) g_origRespawnValid = il2cpp::hook::Detour(*(void **)m, (void *)DetourRespawnValid);
        }
        if (!g_origRespawnProgress)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "get_respawnProgress", 0);
            if (m) g_origRespawnProgress = il2cpp::hook::Detour(*(void **)m, (void *)DetourRespawnProgress);
        }
        if (!g_origCardCheckBuildable)
        {
            MethodInfo *m = ir::ClassMethod(g_cardCls, "CheckBuildable", 4);
            if (m && *(void **)m) g_origCardCheckBuildable = il2cpp::hook::Detour(*(void **)m, (void *)DetourCardCheckBuildable);
        }
    }
    if (g_buildCondCls)
    {
        if (!g_origBuildCondCheck7)
        {
            MethodInfo *m7 = ir::ClassMethod(g_buildCondCls, "CheckBuildable", 7);
            if (m7 && *(void **)m7) g_origBuildCondCheck7 = il2cpp::hook::Detour(*(void **)m7, (void *)DetourBuildCondCheck7);
        }
        if (!g_origBuildCondCheck8)
        {
            MethodInfo *m8 = ir::ClassMethod(g_buildCondCls, "CheckBuildable", 8);
            if (m8 && *(void **)m8) g_origBuildCondCheck8 = il2cpp::hook::Detour(*(void **)m8, (void *)DetourBuildCondCheck8);
        }
    }
    Log("[bt] 任意部署钩子: buildCond=%p chk7=%p chk8=%p cardChk=%p tile=%p hidden=%p getChar=%p",
        (void *)g_buildCondCls, g_origBuildCondCheck7, g_origBuildCondCheck8,
        g_origCardCheckBuildable, (void *)g_tileCls, (void *)g_mTileIsHidden, (void *)g_mTileGetChar);

    Log("[bt] 就绪 钩子: GetValue=%p isUndeadable=%p setHp=%p getSp=%p setSp=%p spEnough=%p bcTs=%p cardState=%p cost=%p ready=%p",
        g_origGetValue, g_origUndeadable, g_origSetHp, g_origGetSp, g_origSetSp,
        g_origSpEnough, g_origBcSetTs, g_origCardSetState, g_origCardCost, g_origCardReady);
    Log("[bt] Suicide 句柄 = %p", (void *)g_mSuicide);
    if (g_deckCls && !g_origDeployCost)
    {
        MethodInfo *m = ir::ClassMethod(g_deckCls, "ApplyDeployCostPostDelta", 4);
        void *fn = m ? *(void **)m : nullptr;
        if (fn) g_origDeployCost = il2cpp::hook::Detour(fn, (void *)DetourDeployCost);
        Log("[bt] 部署扣费钩子 = %p (fn=%p)", g_origDeployCost, fn);
    }
    Log("[bt] 卡牌读时钩子: remainCnt=%p respawn=%p readyNoCost=%p respawnValid=%p respawnProg=%p",
        g_origRemainCnt, g_origRespawnTime, g_origReadyNoCost, g_origRespawnValid, g_origRespawnProgress);

    // 自动开技能句柄解析
    if (g_bcCls)
    {
        g_mBcGetUnitMgr = ir::ClassMethod(g_bcCls, "get_unitManager", 0);
        if (FieldInfo *f = ArkReflectFindField(g_bcCls, "<playerSide>k__BackingField", nullptr))
            g_offBcPlayerSide = ir::Api().il2cpp_field_get_offset(f);
    }
    if (Il2CppClass *umCls = FindClassEx("Torappu.Battle.UnitManager", "Torappu.Battle", "UnitManager"))
    {
        if (FieldInfo *f = ArkReflectFindField(umCls, "<characters>k__BackingField", nullptr))
            g_offUmChars = ir::Api().il2cpp_field_get_offset(f);
        if (FieldInfo *f = ArkReflectFindField(umCls, "<typCharacters>k__BackingField", nullptr))
            g_offUmTypChars = ir::Api().il2cpp_field_get_offset(f);
    }
    if (Il2CppClass *entCls = FindClassEx("Torappu.Battle.Entity", "Torappu.Battle", "Entity"))
    {
        if (FieldInfo *f = ArkReflectFindField(entCls, "<maxSp>k__BackingField", nullptr))
            g_offEntMaxSp = ir::Api().il2cpp_field_get_offset(f);
    }
    if (g_chCls)
    {
        g_mCharHasSkill    = ir::ClassMethod(g_chCls, "get_hasSkill", 0);
        g_mCharIsInSkill   = ir::ClassMethod(g_chCls, "get_isInSkillState", 0);
        g_mCharGetSkill    = ir::ClassMethod(g_chCls, "get_skill", 0);
        g_mCharOpTrigSkill = ir::ClassMethod(g_chCls, "OpTrigSkill", 2);
        g_mCharRemoteTrig  = ir::ClassMethod(g_chCls, "RemoteTrigSkill", 0);
    }
    if (g_skillCls)
    {
        g_mSkillIsOpTrig = ir::ClassMethod(g_skillCls, "IsOpTriggerable", 1);
        g_mSkillIsAffect = ir::ClassMethod(g_skillCls, "get_isAffecting", 0);
    }
    if (Il2CppClass *kSd = FindClassEx("Torappu.SkillData", "Torappu", "SkillData"))
        g_mSkillDataSpCost = ir::ClassMethod(kSd, "get_spCost", 0);
    Log("[bt] 自动开技句柄 um=%p hasSk=%p inSk=%p getSk=%p opTrig=%p remTrig=%p isOpTrig=%p",
        (void *)g_mBcGetUnitMgr, (void *)g_mCharHasSkill, (void *)g_mCharIsInSkill,
        (void *)g_mCharGetSkill, (void *)g_mCharOpTrigSkill, (void *)g_mCharRemoteTrig, (void *)g_mSkillIsOpTrig);

    // 怪物血条显数字句柄与 UIHudEnemyHpSlider.UpdatePlugin 钩子
    if (!g_origEnemyHpUpdate)
    {
        g_kUnityObj    = BtFindUnityClass("UnityEngine.CoreModule.dll", "UnityEngine", "Object");
        g_kUnityGo     = BtFindUnityClass("UnityEngine.CoreModule.dll", "UnityEngine", "GameObject");
        g_kUnityComp   = BtFindUnityClass("UnityEngine.CoreModule.dll", "UnityEngine", "Component");
        g_kUnityTf     = BtFindUnityClass("UnityEngine.CoreModule.dll", "UnityEngine", "Transform");
        g_kUnityRectTf = BtFindUnityClass("UnityEngine.CoreModule.dll", "UnityEngine", "RectTransform");
        g_kUnityFont   = BtFindUnityClass("UnityEngine.TextRenderingModule.dll", "UnityEngine", "Font");
        if (!g_kUnityFont) g_kUnityFont = BtFindUnityClass("UnityEngine.CoreModule.dll", "UnityEngine", "Font");
        g_kUnityRes    = BtFindUnityClass("UnityEngine.CoreModule.dll", "UnityEngine", "Resources");
        g_kUiText      = BtFindUnityClass("UnityEngine.UI.dll", "UnityEngine.UI", "Text");
        g_kUiShadow    = BtFindUnityClass("UnityEngine.UI.dll", "UnityEngine.UI", "Shadow");
        if (g_kUnityGo)
        {
            g_mGoCtorStr       = BtFindNonGenMethod(g_kUnityGo, ".ctor", 1);
            g_mGoAddComp       = BtFindNonGenMethod(g_kUnityGo, "AddComponent", 1);
            g_mGoSetActive     = BtFindNonGenMethod(g_kUnityGo, "SetActive", 1);
            g_mGoGetActiveSelf = BtFindNonGenMethod(g_kUnityGo, "get_activeSelf", 0);
            g_mGoGetTf         = BtFindNonGenMethod(g_kUnityGo, "get_transform", 0);
        }
        if (g_kUnityComp)
        {
            g_mCompGetTf = BtFindNonGenMethod(g_kUnityComp, "get_transform", 0);
            g_mCompGetGo = BtFindNonGenMethod(g_kUnityComp, "get_gameObject", 0);
        }
        if (g_kUnityTf)
        {
            g_mTfSetParent     = BtFindNonGenMethod(g_kUnityTf, "SetParent", 2);
            g_mTfSetLocalScale = BtFindNonGenMethod(g_kUnityTf, "set_localScale", 1);
        }
        if (g_kUnityRectTf)
        {
            g_mRtSetAnchorMin   = BtFindNonGenMethod(g_kUnityRectTf, "set_anchorMin", 1);
            g_mRtSetAnchorMax   = BtFindNonGenMethod(g_kUnityRectTf, "set_anchorMax", 1);
            g_mRtSetPivot       = BtFindNonGenMethod(g_kUnityRectTf, "set_pivot", 1);
            g_mRtSetAnchoredPos = BtFindNonGenMethod(g_kUnityRectTf, "set_anchoredPosition", 1);
            g_mRtSetSizeDelta   = BtFindNonGenMethod(g_kUnityRectTf, "set_sizeDelta", 1);
        }
        if (g_kUnityObj)
        {
            g_mObjFindOfType = BtFindNonGenMethod(g_kUnityObj, "FindObjectOfType", 1);
            g_mObjGetName    = BtFindNonGenMethod(g_kUnityObj, "get_name", 0);
        }
        if (g_kUnityRes)
        {
            g_mResGetBuiltin = BtFindNonGenMethod(g_kUnityRes, "GetBuiltinResource", 2);
            g_mResFindAll    = BtFindNonGenMethod(g_kUnityRes, "FindObjectsOfTypeAll", 1);
        }
        if (g_kUnityFont)
        {
            g_mFontGetDynamic = BtFindNonGenMethod(g_kUnityFont, "get_dynamic", 0);
            g_mFontHasChar    = BtFindNonGenMethod(g_kUnityFont, "HasCharacter", 1);
        }
        if (g_kUiText)
        {
            g_mTextGetFont     = BtFindNonGenMethod(g_kUiText, "get_font", 0);
            g_mTextSetFont     = BtFindNonGenMethod(g_kUiText, "set_font", 1);
            g_mTextSetFontSize = BtFindNonGenMethod(g_kUiText, "set_fontSize", 1);
            g_mTextSetAlign    = BtFindNonGenMethod(g_kUiText, "set_alignment", 1);
            g_mTextSetHOver    = BtFindNonGenMethod(g_kUiText, "set_horizontalOverflow", 1);
            g_mTextSetVOver    = BtFindNonGenMethod(g_kUiText, "set_verticalOverflow", 1);
            g_mGraphicSetRay   = BtFindNonGenMethod(g_kUiText, "set_raycastTarget", 1);
            g_mGraphicSetColor = BtFindNonGenMethod(g_kUiText, "set_color", 1);
            g_mGraphicGetRt    = BtFindNonGenMethod(g_kUiText, "get_rectTransform", 0);
        }
        if (g_kUiShadow)
        {
            g_mShadowSetColor = BtFindNonGenMethod(g_kUiShadow, "set_effectColor", 1);
            g_mShadowSetDist  = BtFindNonGenMethod(g_kUiShadow, "set_effectDistance", 1);
        }
        g_kEnemyHpSlider = FindClassEx("Torappu.Battle.UI.UIHudEnemyHpSlider", "Torappu.Battle.UI", "UIHudEnemyHpSlider");
        MethodInfo *mUpd = g_kEnemyHpSlider ? ir::ClassMethod(g_kEnemyHpSlider, "UpdatePlugin", 0) : nullptr;
        void *fn = mUpd ? *(void **)mUpd : nullptr;
        if (!fn)
        {
            if (HMODULE gaH = GetModuleHandleA("GameAssembly.dll"))
                fn = (void *)((char *)gaH + 0x13A9FB0);
        }
        if (fn) g_origEnemyHpUpdate = il2cpp::hook::Detour(fn, (void *)DetourEnemyHpUpdate);
        Log("[bt] 怪物血条数字钩子 = %p (cls=%p text=%p font=%p)",
            g_origEnemyHpUpdate, (void *)g_kEnemyHpSlider, (void *)g_kUiText, (void *)g_kUnityFont);
    }
}

void ArkBattleTick()
{
    if (g_infCard) RefillCards();

    static unsigned long s_lastLog = 0;
    const unsigned long nowMs = GetTickCount();
    if (nowMs - s_lastLog > 30000)
    {
        s_lastLog = nowMs;
        Log("[bt] 状态 bc=%p 干员=%d 敌人=%d 无敌=%d/%d hp=%d/%d 技力=%d/%d 卡=%d/%d 属性=%d/%d/%d",
            g_bcCached, (int)g_playerCharN, (int)g_enemyN,
            (int)g_undCall, (int)g_undHit, (int)g_hpCall, (int)g_hpBlock,
            (int)g_spWrite, (int)g_spEnoughHit, (int)g_cardReset, (int)g_cardHold,
            (int)g_attrSeen, (int)g_attrPass, (int)g_attrCall);
    }
}

void ArkBattlePump()
{
    {
        static int s_alive = 0;
        if (!s_alive) { s_alive = 1; Log("[bt] pump 存活（游戏线程已连上）"); }
    }
    // 局内倍速：每 200ms 补一次，防止被游戏速度档位覆盖
    if (g_speedOn && g_speed > 0.0f && (g_speed < 0.999f || g_speed > 1.001f))
    {
        static unsigned long s_lastTs = 0;
        const unsigned long now = GetTickCount();
        if (now - s_lastTs > 200) { s_lastTs = now; ApplyTimeScale(g_speed); }
    }

    // 无限费用：在游戏线程每 100ms（或刚打开开关时立即）通过原生 SetCost 把真实费用补满
    if (g_zeroCost)
    {
        static unsigned long s_lastCost = 0;
        const unsigned long nowC = GetTickCount();
        if (InterlockedExchange(&g_costFillReq, 0) || (nowC - s_lastCost > 100))
        {
            s_lastCost = nowC;
            ForceCostMax();
        }
    }

    // 无再部署时间：开启瞬间及每 250ms 将已在冷却(state==3)的卡牌切回 READY(1)
    if (g_noRedeploy)
    {
        static unsigned long s_lastRd = 0;
        const unsigned long nowRd = GetTickCount();
        if (InterlockedExchange(&g_redeployFlushReq, 0) || (nowRd - s_lastRd > 250))
        {
            s_lastRd = nowRd;
            FlushRespawningCards();
        }
    }

    // 自动开技能：每 150ms 检查我方满技力干员并触发手动技能
    if (g_autoSkill)
    {
        static unsigned long s_lastSk = 0;
        const unsigned long nowSk = GetTickCount();
        if (nowSk - s_lastSk > 150)
        {
            s_lastSk = nowSk;
            AutoCastSkillsTick();
        }
    }

    // 配置落盘：最多 1 秒一次
    if (InterlockedExchange(&g_cfgDirty, 0))
    {
        static unsigned long s_lastCfg = 0;
        const unsigned long nowCfg = GetTickCount();
        if (nowCfg - s_lastCfg > 1000) { s_lastCfg = nowCfg; SaveSettings(); }
        else InterlockedExchange(&g_cfgDirty, 1);   // 还没到点，留到下次
    }

    // 技力冻结请求：必须在游戏线程做（会 invoke 托管方法）
    if (InterlockedExchange(&g_spFreezeReq, 0)) FreezeSpNow();

    // 倍速请求：立刻应用一次
    if (InterlockedExchange(&g_tsReq, 0))
        ApplyTimeScale((g_speedOn && g_speed > 0.0f) ? g_speed : 1.0f);

    // 关闭倍速：把时间缩放恢复回去（游戏线程）
    //
    // ★ 2026-12-03：分两种情况，否则会出现「关了没用」——
    //   · 还在战斗里：走 BattleController.set_timeScale(g_gameTs)，只影响战斗；
    //   · 已离开战斗（例如停在卫戍协议活动界面）：直接 Time.timeScale = 1.0。
    //     以前这里只认控制器，控制器没了就什么都不做，于是被以前的版本留在
    //     全局上的加速值一直挂着，关开关也压不回去。
    if (InterlockedExchange(&g_tsRestoreReq, 0))
    {
        void *bc = g_bcCached;
        if (bc && g_mBcSetTs && ArkBattleLive())
        {
            float t = g_gameTs;
            // 若记录值仍是我们的倍速（历史污染），用 1.0 兜底并说明
            if (t > 10.001f || t < 0.099f) t = 1.0f;
            void *ta[1] = { &t };
            InterlockedExchange(&g_selfTsWrite, 1);
            ir::Invoke(g_mBcSetTs, bc, ta);
            InterlockedExchange(&g_selfTsWrite, 0);
            Log("[bt] 倍速已关闭，恢复游戏原速 %.2f", t);
        }
        else if (g_mUnityTs)
        {
            float t = 1.0f;
            void *ta[1] = { &t };
            InterlockedExchange(&g_selfTsWrite, 1);
            ir::Invoke(g_mUnityTs, nullptr, ta);
            InterlockedExchange(&g_selfTsWrite, 0);
            Log("[bt] 倍速已关闭（不在战斗中）→ Time.timeScale 压回 1.0");
        }
        else if (g_fnUnitySetTs)
        {
            InterlockedExchange(&g_selfTsWrite, 1);
            g_fnUnitySetTs(1.0f);
            InterlockedExchange(&g_selfTsWrite, 0);
            Log("[bt] 倍速已关闭（不在战斗中）→ Time.timeScale(RVA) 压回 1.0");
        }
        else Log("[bt] 倍速已关闭（无控制器，跳过写回）");
    }

    // 牌堆刷新请求：分几次推，UL 才会跟着变
    if (g_cardNotify > 0)
    {
        static unsigned long s_lastNotify = 0;
        const unsigned long nowN = GetTickCount();
        if (nowN - s_lastNotify > 250)
        {
            s_lastNotify = nowN;
            InterlockedDecrement(&g_cardNotify);
            NotifyCardChanged();
        }
    }

    // 战斗/回合切换：清掉上一场/上一回合留下的实体表（否则会拿悬空指针去 Suicide/FreezeSp → 崩）
    {
        static void *s_lastBc = nullptr;
        static int   s_lastBcState = -1;
        if (g_bcCached && !BcReadable(g_bcCached)) g_bcCached = nullptr;
        int curState = -1;
        if (BcReadable(g_bcCached)) BtMemReadable((const char *)g_bcCached + 0x228, &curState, sizeof(curState));
        if (g_bcCached != s_lastBc || (s_lastBcState == 2 && curState != 2))
        {
            s_lastBc = g_bcCached;
            ClearPlayerAndCacheTables();
            ClearEnemyTable();               // 含 ArkGcUnpin
            g_cachedUiFont = nullptr;
            g_cachedUiFontExact = false;
            memset(g_autoSkCdUid, 0, sizeof(g_autoSkCdUid));
            memset(g_autoSkCdTick, 0, sizeof(g_autoSkCdTick));
        }
        s_lastBcState = curState;
    }

    // ------------------------------------------------------------
    // 杀戮光环：分批清掉已记录的敌人
    //
    // ★ 2026-12-03 重写。老版本第一次点就闪退，原因是三个叠加：
    //   1) g_enemies[] 是裸指针累积表，自然死亡的敌人也留在里面。
    //      一次遍历里 `InheritsFrom(e, Enemy)` 要读 *(Il2CppClass**)e，
    //      读的是已被对象池回收的内存 → RV。（现在全部 ArkGcPin 钉住）
    //   2) Suicide 之后又调 SwitchToDeadState。Suicide 已经把实体交回对象池，
    //      再对它调方法就是操作已回收对象 → 崩。（现在只调 Suicide）
    //   3) 一个 tick 里连杀十几个，一次性改动战斗状态机持有的实体集合 → 重入。
    //      现在每 tick 最多杀 KILL_STEP 个，剩下的下一 tick 继续。
    // 另外每步都打日志，万一还崩，日志能指到具体哪一个单位。
    // ------------------------------------------------------------
    if (InterlockedExchange(&g_killReq, 0))
    {
        if (!ArkBattleLive()) Log("[bt] 杀戮光环：不在战斗中，忽略");
        else
        {
            g_killLeft = 64;
            Log("[bt] 杀戮光环：开始扫描（记录 %d 个）", (int)g_enemyN);
        }
    }
    if (g_killLeft > 0)
    {
        if (!ArkBattleLive())
        {
            g_killLeft = 0;
            ClearEnemyTable();
        }
        else
        {
        const int KILL_STEP = 2;
        int done = 0, stale = 0;
        const LONG n = g_enemyN;
        for (LONG i = 0; i < n && done < KILL_STEP; ++i)
        {
            void *e = g_enemies[i];
            if (!Plausible(e)) continue;
            // ★ 2026-12-03：原来这里是 `InheritsFrom(e, Enemy)`。卫戍协议的敌方棋子
            //   是 AutoChessDummyManager 现造的 Character（不是 Enemy 子类），
            //   那个判断会把它们全当「已失效」丢掉 —— 所以卫戍里点杀戮光环没反应。
            //   改成比对「登记时记下的 klass」：仍是同一个类就认为有效，
            //   被对象池换成了别的类型就丢弃。对普通关卡的 Enemy 同样成立。
            if (g_enemyKlass[i] && *(void **)e != g_enemyKlass[i])
            {
                g_enemies[i] = nullptr;
                ++stale;
                continue;
            }
            const long long hp = *(const long long *)((const char *)e + 0x40);
            if (hp <= 0)                                    // 逻辑上已经死了，别再碰
            {
                g_enemies[i] = nullptr;
                ++stale;
                continue;
            }
            if (g_mSuicide)
            {
                int noSource = 0, skipReborn = 0;
                void *sa[2] = { &noSource, &skipReborn };
                Log("[bt] 杀戮 %d: e=%p hp=%lld -> Suicide", (int)i, e, hp);
                ir::Invoke(g_mSuicide, e, sa);
            }
            else
            {
                long long zero = 0;
                void *a[1] = { &zero };
                Log("[bt] 杀戮 %d: e=%p hp=%lld -> 写 0 血", (int)i, e, hp);
                ir::Invoke(g_mSetHp, e, a);
            }
            g_enemies[i] = nullptr;      // 这一格作废，钉子留着（对象可能还在池里被复用）
            ++done;
        }
        g_killLeft -= (done > 0) ? done : g_killLeft;
        if (done == 0)
        {
            g_killLeft = 0;
            Log("[bt] 杀戮光环：本轮结束（本次处理 %d，丢弃失效 %d）", done, stale);
            ClearEnemyTable();
        }
        }
    }

    // 周期性刷新卫戍协议状态标记（供 HTTP 状态接口与立即胜利拦截使用）
    {
        static unsigned long s_lastAcChk = 0;
        const unsigned long nowAc = GetTickCount();
        if (nowAc - s_lastAcChk >= 500)
        {
            s_lastAcChk = nowAc;
            BtCheckAutoChess();
        }
    }

    // 立即胜利：进入普通关卡后按完美结算（卫戍协议中禁止调用，防止破坏状态机）
    if (InterlockedExchange(&g_winReq, 0))
    {
        if (BtCheckAutoChess())
        {
            Log("[bt] 立即胜利已拦截：当前处于卫戍协议，禁止调用普通关卡结算（请改用杀戮光环）");
        }
        else
        {
            static unsigned long s_lastWin = 0;
            void *bc = g_bcCached;
            const unsigned long now = GetTickCount();
            bool finished = false;
            const bool bcAlive = BcReadable(bc);
            if (bcAlive)
            {
                MethodInfo *mf = ir::ClassMethod(g_bcCls, "get_isFinished", 0);
                if (mf)
                {
                    Il2CppObject *r = ir::Invoke(mf, bc, nullptr);
                    finished = r ? UnboxBool(r) : false;
                }
            }
            if (bcAlive && !finished && (now - s_lastWin) > 1500 && g_mMarkWin && g_mFinish)
            {
                s_lastWin = now;
                int on = 1;
                void *ma[1] = { &on };
                ir::Invoke(g_mMarkWin, bc, ma);
                int result = 1, silent = 0;
                void *fa[3] = { &result, &silent, nullptr };
                ir::Invoke(g_mFinish, bc, fa);
                MethodInfo *mDo = ir::ClassMethod(g_bcCls, "_DoFinishGame", 2);
                if (mDo) { int r2 = 1, s2 = 0; void *da[2] = { &r2, &s2 }; ir::Invoke(mDo, bc, da); }
                Log("[bt] 立即胜利：bc=%p 已调用结算", bc);
            }
            else Log("[bt] 立即胜利未执行：bc=%p finished=%d", bc, (int)finished);
        }
    }
}

// ================================================================ web
int ArkBattleStateJson(char *out, int cap)
{
    if (!out || cap <= 0) return 0;
    const int n = snprintf(out, cap,
        "{\"inv\":%d,\"sp\":%d,\"cards\":%d,\"cost\":%d,\"redeploy\":%d,\"anyDeploy\":%d,"
        "\"autoSkill\":%d,\"enemyHpNum\":%d,\"infLimit\":%d,\"noLeak\":%d,"
        "\"atkOn\":%d,\"atk\":%.2f,\"defOn\":%d,\"def\":%.2f,"
        "\"resOn\":%d,\"res\":%.1f,\"speedOn\":%d,\"speed\":%.2f,"
        "\"aspdOn\":%d,\"aspd\":%.2f,"
        "\"atkAbs\":%.0f,\"defAbs\":%.0f,\"aspdAbs\":%.0f,"
        "\"st\":{\"ch\":%d,\"en\":%d,\"bc\":%d,\"ac\":%d}}",
        (int)g_inv, (int)g_infSp, (int)g_infCard, (int)g_zeroCost, (int)g_noRedeploy, (int)g_anyDeploy,
        (int)g_autoSkill, (int)g_enemyHpNum, (int)g_infLimit, (int)g_noLeak,
        (int)g_atkOn, g_atkMul, (int)g_defOn, g_defMul,
        (int)g_resOn, g_resVal, (int)g_speedOn, g_speed,
        (int)g_aspdOn, g_aspdMul,
        g_atkAbs, g_defAbs, g_aspdAbs,
        (int)g_playerCharN, (int)g_enemyN, (int)(BcReadable(g_bcCached) ? 1 : 0), (int)g_inAutoChess);
    return n > 0 ? n : 0;
}

void ArkBattleSet(const char *key, float v)
{
    if (!key) return;
    if (!strcmp(key, "inv"))        { InterlockedExchange(&g_inv, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "sp"))
    {
        const int on = (v > 0.5f) ? 1 : 0;
        if (!on) InterlockedExchange(&g_spFreezeReq, 1);   // 交给游戏线程执行（HTTP 线程调托管会崩）
        InterlockedExchange(&g_infSp, on);
    }
    else if (!strcmp(key, "cards"))    { InterlockedExchange(&g_infCard, v > 0.5f ? 1 : 0); InterlockedExchange(&g_cardNotify, 6); }
    else if (!strcmp(key, "cost"))
    {
        const int on = v > 0.5f ? 1 : 0;
        InterlockedExchange(&g_zeroCost, on);
        if (on) InterlockedExchange(&g_costFillReq, 1);
        InterlockedExchange(&g_cardNotify, 6);
    }
    else if (!strcmp(key, "redeploy"))
    {
        const int on = v > 0.5f ? 1 : 0;
        InterlockedExchange(&g_noRedeploy, on);
        if (on) InterlockedExchange(&g_redeployFlushReq, 1);
        InterlockedExchange(&g_cardNotify, 6);
    }
    else if (!strcmp(key, "anyDeploy")) { InterlockedExchange(&g_anyDeploy, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "autoSkill")) { InterlockedExchange(&g_autoSkill, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "enemyHpNum")){ const int on = v > 0.5f ? 1 : 0; InterlockedExchange(&g_enemyHpNum, on); if (on) { g_cachedUiFont = nullptr; g_cachedUiFontExact = false; } }
    else if (!strcmp(key, "infLimit"))  { InterlockedExchange(&g_infLimit, v > 0.5f ? 1 : 0); InterlockedExchange(&g_cardNotify, 6); }
    else if (!strcmp(key, "noLeak"))    { InterlockedExchange(&g_noLeak, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "atkOn"))    { InterlockedExchange(&g_atkOn, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "defOn"))    { InterlockedExchange(&g_defOn, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "resOn"))    { InterlockedExchange(&g_resOn, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "prepSkin")) { InterlockedExchange(&g_prepSkin, (int)v); }   // 0/1/2
    else if (!strcmp(key, "speedOn"))
    {
        const int on = (v > 0.5f) ? 1 : 0;
        InterlockedExchange(&g_speedOn, on);
        // 只置请求位：托管调用必须在游戏线程做（HTTP 线程调会无效甚至崩）
        if (on) InterlockedExchange(&g_tsReq, 1);
        else    InterlockedExchange(&g_tsRestoreReq, 1);
    }
    else if (!strcmp(key, "atk"))   { if (v < 0.1f) v = 0.1f; if (v > 10.0f) v = 10.0f; g_atkMul = v; }
    else if (!strcmp(key, "def"))   { if (v < 0.1f) v = 0.1f; if (v > 10.0f) v = 10.0f; g_defMul = v; }
    else if (!strcmp(key, "aspdOn")){ InterlockedExchange(&g_aspdOn, v > 0.5f ? 1 : 0); }
    else if (!strcmp(key, "aspd"))  { if (v < 0.1f) v = 0.1f; if (v > 20.0f) v = 20.0f; g_aspdMul = v; }
    // 精确值（绝对值）：v < 0 表示清除，退回用倍率
    else if (!strcmp(key, "atkAbs")) { g_atkAbs = (v < 0.0f) ? -1.0f : (v > 999999.0f ? 999999.0f : v); }
    else if (!strcmp(key, "defAbs")) { g_defAbs = (v < 0.0f) ? -1.0f : (v > 999999.0f ? 999999.0f : v); }
    else if (!strcmp(key, "aspdAbs")){ g_aspdAbs = (v < 0.0f) ? -1.0f : (v > 9999.0f ? 9999.0f : v); }
    else if (!strcmp(key, "res"))   { g_resVal = (v < 0.0f) ? -1.0f : v; }
    else if (!strcmp(key, "speed"))
    {
        if (v < 0.1f) v = 0.1f;
        if (v > 10.0f) v = 10.0f;
        g_speed = v;
        if (g_speedOn) InterlockedExchange(&g_tsReq, 1);
    }
    InterlockedExchange(&g_cfgDirty, 1);   // 拖动滑块时只标脏，不再每次写盘
    Log("[bt] 设置 %s=%.2f", key, v);
}

void ArkBattleKillAura()
{
    Log("[bt] 收到杀戮请求（HTTP → battle_tools）");
    InterlockedExchange(&g_killReq, 1);
}
bool ArkBattleInAutoChess()
{
    return InterlockedCompareExchange(&g_inAutoChess, 0, 0) != 0;
}

void ArkBattleInstantWin()
{
    if (ArkBattleInAutoChess())
    {
        Log("[bt] 立即胜利请求已在入口拦截（当前处于卫戍协议）");
        return;
    }
    Log("[bt] 收到立即胜利请求（HTTP → battle_tools）");
    InterlockedExchange(&g_winReq, 1);
}


// ---------------------------------------------------------------- 卫戍主题覆写开关
// 必须定义在匿名 namespace 之外，否则内部链接，别的编译单元链接不到。
int ArkThemeOnGet() { return g_themeOn; }

void ArkThemeOnSet(int on)
{
    g_themeOn = on ? 1 : 0;
    SaveSettings();                       // 落盘 themeOn=，下次启动沿用
    Log("[bt] 主题覆写：%s", g_themeOn ? "开启" : "关闭");
}
