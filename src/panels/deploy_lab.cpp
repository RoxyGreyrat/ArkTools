// panels/deploy_lab.cpp — 局内实验：换数据部署 / 点选格子 / 敌人图鉴召唤
// ============================================================================
// 已跑通的链路：
//   1) 换数据部署：FindCardById → 克隆 BattleCharacterData（新 uid + 指定技能）
//      → 临时换到原卡 m_data/m_dataToShow → SpawnCharacterOrToken → 立刻还原
//   2) 点选格子：GetMapPosByScreenPos(四种候选坐标) → 四舍五入得 row/col
//   3) 敌人图鉴：EnemyDB.instData → EnemyDatabase.enemies(List<KeyValuePair>) → 2048 条
//      → 召唤前先 ResourceRouter.GetEnemyPath + ResourceManager.LoadAsync 预加载
// ============================================================================
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include <imgui.h>

#include "il2cpp/il2cpp_runtime.h"
#include "core/log.h"
#include <cmath>
#include "core/reflect.h"
#include "core/taskbus.h"
#include "core/guard.h"
#include "hook/il2cpp_hook.h"
#include "core/gcobj.h"
#include "mod_config.h"
#include "panels/deploy_lab.h"
#include "panels/battle_tools.h"
#include "panels/graft_lab.h"

/*@NSALIAS@*/namespace ir = il2cpp::runtime;

static void SkinSnapAdd(void *obj, int kind, void *oldPtr);
static void SkinSnapRestoreAll();

// ---------------------------------------------------------------- 状态
static char  g_msg[256] = { 0 };
static volatile LONG g_state = 0;
static int   g_side = -1;

// 部署请求
struct DeployReq
{
    char charId[48];
    int  skill;
    int  row;
    int  col;
    int  dir;
};
static DeployReq g_req = { {0}, -1, 0, 0, 1 };
static volatile LONG g_scanReq = 0;
static volatile LONG g_listReq = 0;
static volatile LONG g_swapReq = 0;
static volatile LONG g_pickReq = 0;
static volatile LONG g_pickMode = 0;
static volatile LONG g_enemyListReq = 0;
static volatile LONG g_enemySpawnReq = 0;

// 技能
static volatile LONG g_skillCount = 0;
static char  g_skillNames[10][64];
static volatile LONG g_listSkillReq = 0;

// 卡组缓存
struct LastCard { char id[48]; int skill; char name[64]; unsigned int uid; int talents; };
static LastCard g_last[32];
static volatile LONG g_lastN = 0;

// 敌人图鉴
#define ENEMY_MAX 4096
struct EnemyEntry { char name[64]; char key[64]; int inStage; };
static EnemyEntry g_enemies[ENEMY_MAX];
static volatile LONG g_enemyCount = 0;
static char g_enemyKey[64] = { 0 };
static char g_enemyFilter[32] = { 0 };
static bool g_stageOnly = false;

// 敌人预加载状态
static void *g_pendingRes = nullptr;
static char  g_pendingKey[64] = { 0 };
static void *g_pendingTile = nullptr;
static unsigned long g_pendingSince = 0;
static volatile LONG g_pendingActive = 0;

// ---------------------------------------------------------------- 句柄
static Il2CppClass *g_bcCls = nullptr;
static MethodInfo *g_mGetDeck = nullptr;
static size_t g_offMap = 0;
static size_t g_offLevelData = 0;
static size_t g_offScheduler = 0;

static MethodInfo *g_mFindCardById = nullptr;
static MethodInfo *g_mGetCards = nullptr;
static MethodInfo *g_mFindCard = nullptr;
static MethodInfo *g_mSpawn7 = nullptr;
static MethodInfo *g_mSpawn12 = nullptr;

static MethodInfo *g_mGetTile = nullptr;
static MethodInfo *g_mMapW = nullptr;
static MethodInfo *g_mMapH = nullptr;
static MethodInfo *g_mMapPos = nullptr;
static MethodInfo *g_mMapCenter = nullptr;

static Il2CppClass *g_charTblCls = nullptr;
static void *g_charDb = nullptr;
static MethodInfo *g_mCharTryGet = nullptr;
static size_t g_offCharSkills = 0;

static MethodInfo *g_mSkillData = nullptr;
static bool AcObjReadable(void *obj);
static bool LookupCharData(const char *charId, void **outCharData);
static void CharNameFromCache(const char *charId, char *out, int cap);

static Il2CppClass *g_enemyDbCls = nullptr;
static MethodInfo *g_mEnemyName = nullptr;
static MethodInfo *g_mEnemyPath = nullptr;
static MethodInfo *g_mLoadAsync = nullptr;
static MethodInfo *g_mLoadAsyncCb = nullptr;
static MethodInfo *g_mCheckExists = nullptr;
static MethodInfo *g_mGetFactory = nullptr;
static MethodInfo *g_mCreateEnemy = nullptr;
static volatile LONG g_probeReq = 0;
static char g_descBuf[2048] = { 0 };
static char g_descOrig[2048] = { 0 };   // 读取时的原文，用于全量替换
static int  g_descSel = 0;            // 0=技能，1..=天赋
static volatile LONG g_descLoadReq = 0;
static volatile LONG g_descWriteReq = 0;
static volatile LONG g_descResolveReq = 0;
// blackboard 数值编辑
static char  g_bbKey[16][48];
static float g_bbVal[16];
static volatile LONG g_bbN = 0;
static volatile LONG g_bbLoadReq = 0;
static volatile LONG g_bbWriteReq = 0;
static char g_bbStatus[128] = { 0 };
static char g_keyAdd[32] = { 0 };
static volatile LONG g_addKeyReq = 0;
static int  g_spCost = -1;
static float g_spRegen = -1.0f;   // 每秒回复（自动回复时生效）
static int  g_initSp = -1;
static int  g_spType = 1;      // 1=自动回复 2=攻击回复 3=受击回复
static int  g_skillType = 1;   // 0=被动 1=手动 2=自动
static volatile LONG g_typeWriteReq = 0;
static char g_targetSkillId[64] = { 0 };   // 已改过的技能 id，部署重建时按它套用
static void *g_origSkillData = nullptr;
static void *g_origSpCost = nullptr;
static void *g_origMaxSp = nullptr;
static void *g_origUnitMaxSp = nullptr;   // Entity.get_maxSp（技力条上限）   // SkillData.get_spCost 原实现    // DataConvertUtil.GetSkillData 的原始实现
static char g_find[32] = { 0 };
static char g_repl[32] = { 0 };
static volatile LONG g_descReq = 0;   // 替换描述数字
static volatile LONG g_waveOn = 0;        // 进战斗时替换出怪
static void *g_origLoadGame = nullptr;
static void *g_origPreload = nullptr;
static void *g_lastRewritten = nullptr;   // 同一 LevelData 只改一次

// 部署录制（供重放）
struct ReplayEntry { char id[48]; int skill; int row; int col; int dir; };
static ReplayEntry g_rec[64];
static volatile LONG g_recN = 0;
static volatile LONG g_replayReq = 0;
// 拖放模式：目标卡 uid + 开关
static unsigned int g_targetUid = 0;
static volatile LONG g_dragOn = 0;
static void *g_origSpawn7 = nullptr;
static void *g_origGetCost = nullptr;
static void *g_origReady = nullptr;
static volatile LONG g_zeroCost = 0;      // 全部 0 费
static volatile LONG g_infinite = 0;      // 无限卡牌（拖放后不消耗）
static int g_stateReady = 0;
static char g_talentSrc[48] = { 0 };     // 天赋来源 charId（旧单卡兜底，规则为主）
static size_t g_offCharData = 0x558;    // Character.<data>k__BackingField 偏移（ArkDeployReady 动态解析）
static volatile LONG g_talentMergeActive = 0; // 保留兼容字段
static unsigned int  g_talentMergeUid = 0;
static unsigned int  g_mergedTalentsPin = 0;  // 合并后天赋 List 的 GC Pin 槽位
static Il2CppClass *g_charCls = nullptr;
static void *g_srcTalents = nullptr;
static bool  g_suppressTalentFix = false;
static unsigned int g_pendingTalentUid = 0;
static unsigned long g_talentDue = 0;
static void *g_restoreCard = nullptr;   // 延迟还原（让 Character.Init 读到克隆数据）
static void *g_restoreData = nullptr;
static void *g_restoreShow = nullptr;
static unsigned long g_restoreDue = 0;
static int  g_talentSel = -1;
static volatile LONG g_copyTalent = 0;   // 复制天赋总开关

// ---------------------------------------------------------------- 跨干员真·复制天赋规则 & 句柄
#define TALENT_RULE_MAX 32
struct TalentRule
{
    char targetId[48];
    char targetName[64];
    char srcId[48];
    char srcName[64];
    int  talentIdx;         // -1 = 全部天赋, 0..3 = CharacterData.talents 下标
    int  replaceSlot;       // -1 = 追加保留原天赋, -2 = 替换全部原天赋, 0..2 = 替换目标第 1..3 天赋
    char talentName[64];
    char prefabKey[48];
    char tokenKey[64];
    int  enabled;
};
static TalentRule g_talentRules[TALENT_RULE_MAX];
static volatile LONG g_talentRuleN = 0;
static volatile LONG g_talentIniLoaded = 0;
static volatile LONG g_talentEnableSet = 0;

struct CharTalentInfo
{
    int   idx;
    char  name[64];
    char  prefabKey[48];
    char  tokenKey[64];
    char  desc[256];
    void *talentData;
};

static size_t g_offCharTalents = 0xF8;      // CharacterData.talents
static size_t g_offCharDispTokens = 0xF0;   // CharacterData.displayTokenDict
static Il2CppClass *g_kUnit = nullptr;
static size_t g_offUnitTalents = 0x280;     // Unit.<talents>k__BackingField
static Il2CppClass *g_kBasicTalent = nullptr;
static Il2CppObject *g_tBasicTalent = nullptr;
static unsigned int g_tBasicTalentPin = 0;
static MethodInfo *g_mBtGetKey = nullptr;
static MethodInfo *g_mBtIsRoot = nullptr;
static MethodInfo *g_mBtAwake = nullptr;
static size_t g_offBtOverwriteKey = 0x18;   // BasicTalent._overwriteTalentKey
static size_t g_offBtSkillIdxList = 0x28;   // BasicTalent._checkValidBySkillIndex
static size_t g_offBtAbility = 0x38;        // BasicTalent.m_ability
static size_t g_offBtParentMode = 0x40;     // BasicTalent.<parentMode>k__BackingField
static Il2CppClass *g_kTalentData = nullptr;
static MethodInfo *g_mTalentDup = nullptr;
static MethodInfo *g_mTalentGetDesc = nullptr;
static MethodInfo *g_mFormatRichText = nullptr;
static void *g_origUiUpdateTalent = nullptr;
static size_t g_offUiTalentPrefab = 0x78;  // UICharacterInfoTabGroupSubPanel._talentTextPair
static size_t g_offUiTalentLayout = 0x80;  // UICharacterInfoTabGroupSubPanel._talentLayoutGroup
static size_t g_offUiTalentList   = 0x88;  // UICharacterInfoTabGroupSubPanel.m_talentTextPair
static Il2CppObject *g_tTalentPair = nullptr;
static unsigned int  g_tTalentPairPin = 0;
static MethodInfo *g_mTalentPairUpdate = nullptr;
static MethodInfo *g_mGoGetActiveSelf = nullptr;
static MethodInfo *g_mGetCharPath = nullptr;
static MethodInfo *g_mGetTokenPath = nullptr;
static MethodInfo *g_mGetEquipPath = nullptr;
static size_t      g_offCharDirTf = 0x368;   // Character._directionTransform
static Il2CppClass *g_kEquipTalentData = nullptr;
static void       *g_origAddEquipTalentData = nullptr;
static void       *g_origReplaceTalentPrefab = nullptr;
static MethodInfo *g_mResLoad = nullptr;
static MethodInfo *g_mObjInst1 = nullptr;
static MethodInfo *g_mObjInst2 = nullptr;
static MethodInfo *g_mCompGetGo = nullptr;
static MethodInfo *g_mCompGetTf = nullptr;
static MethodInfo *g_mCompGetInChildren2 = nullptr;
static MethodInfo *g_mGoGetComp = nullptr;
static MethodInfo *g_mGoGetTf = nullptr;
static MethodInfo *g_mGoGetInChildren2 = nullptr;
static MethodInfo *g_mGoSetActive = nullptr;
static MethodInfo *g_mTfSetParent2 = nullptr;
static MethodInfo *g_mBdcConvertInternal = nullptr;
static Il2CppClass *g_kAdvCharInst = nullptr;
static MethodInfo *g_mAdvCharCtor5 = nullptr;
static Il2CppClass *g_kCharQuery = nullptr;
static MethodInfo *g_mCharQuerySimple = nullptr;
static size_t g_offCharQueryIsToken = 0x08; // CharQuery struct 拆箱后 isToken 偏移
static MethodInfo *g_mRcCreateTask = nullptr;
static void *g_origGatherPlayerData = nullptr;
static Il2CppClass *g_kBcd = nullptr;
static void *g_origSpawnTokenFreely = nullptr;
static void *g_fnDeckSpawnCard = nullptr;
static MethodInfo *g_mDeckFindCard = nullptr;
static size_t g_offDeckTokenMap = 0x48;
static size_t g_offCardData = 0x20;
static MethodInfo *g_mTokIsMaxDeployed = nullptr;
static MethodInfo *g_mCardResetRespawn = nullptr;
static size_t g_offUnitModes = 0x1A8;       // Unit._modes
static size_t g_offUnitCurMode = 0x210;     // Unit.m_currentMode
static size_t g_offModeBodyTf = 0x18;       // UnitMode._bodyTransform
static MethodInfo *g_mUnitGetBodyTf = nullptr;
static void *g_origDeckSpawnCard = nullptr;
static void *g_origDeckRecycleCard = nullptr;
static MethodInfo *g_mTokOnHostSpawned = nullptr;
static MethodInfo *g_mTokOnHostRecycled = nullptr;
static MethodInfo *g_mDeckOnCardListChanged = nullptr;
static volatile LONG g_stateSampled = 0;
static volatile LONG g_replayActive = 0;
static volatile LONG g_replayIdx = 0;
static unsigned long g_replayLast = 0;
static Il2CppString *g_heldKey = nullptr; // 钉住的 key 字符串
static Il2CppObject *g_heldEnemy = nullptr;

// ---------------------------------------------------------------- 自定义攻击范围（15×15 网格）
#define RANGE_RULE_MAX 64
#define RANGE_ORIG_MAX 128
struct RangeOrigBackup
{
    char          charId[48];
    int           phaseN;
    Il2CppString *phaseRange[8];
    Il2CppString *bcdRange;
    char          topRangeId[48];
};
struct CustomRangeRule
{
    char          charId[48];
    char          charName[64];
    char          customRangeId[64];
    Il2CppString *customRangeStr;
    unsigned int  customRangePin;
    int           ver;
    int           overrideSkill;
    char          maskHex[60];
    int           gridCount;
    int           applied;
};
static RangeOrigBackup g_rangeOrigBackups[RANGE_ORIG_MAX];
static volatile LONG   g_rangeOrigN = 0;
static CustomRangeRule g_rangeRules[RANGE_RULE_MAX];
static volatile LONG   g_rangeRuleN = 0;
static volatile LONG   g_rangeOn = 1;
static volatile LONG   g_rangeIniLoaded = 0;
static volatile LONG   g_rangeEnableSet = 0;
static volatile LONG   g_rangeVerSeq = 1;
static volatile LONG   g_rangeDeckSyncReq = 0;
static volatile LONG   g_rangeSyncPending = 0;

static Il2CppClass *g_rangeDbCls = nullptr;
static void        *g_rangeDb = nullptr;
static size_t       g_offRangeDataMap = 0x58;
static Il2CppClass *g_kRangeData = nullptr;
static MethodInfo  *g_mRangeCtor = nullptr;
static MethodInfo  *g_mRangeOnInit = nullptr;
static size_t       g_offRangeId = 0x10;
static size_t       g_offRangeDir = 0x18;
static size_t       g_offRangeGrids = 0x20;
static size_t       g_offCharPhases = 0xE0;
static size_t       g_offPhaseRangeId = 0x18;
static size_t       g_offSkillRangeId = 0x20;
static MethodInfo  *g_mSkillDup = nullptr;
static void        *g_origCharDefaultRangeId = nullptr;
static void        *g_origCharModeRangeId = nullptr;
static void        *g_origCharAssignSkill = nullptr;

// ---------------------------------------------------------------- 本地换肤
// 只做本地显示：ini 里 charId=skinId，进关前把 BattleCharacterData.skinData 换掉。
// 不走玩家数据、不发网络包，换账号仍是这一套。
#define SKIN_RULE_MAX 1024
#define SKIN_HASH_SIZE 4096
struct SkinRule {
    char charId[48];
    char skinId[96];
    char tmplId[64];
    char skinCharId[48];
    int checked;
    int logged;
    int overwritePrefab;
    int battleSkinValid;
    Il2CppString *skinOrPrefabStr;
};
static SkinRule g_skinRule[SKIN_RULE_MAX];
static volatile LONG g_skinRuleN = 0;
static int g_skinHash[SKIN_HASH_SIZE];      // charId -> 规则下标，-1 空
static int g_skinEnableSet = 0;             // ini 里是否显式写了 enable=
static volatile LONG g_skinOn = 0;
static volatile LONG g_skinIniLoaded = 0;
static char g_skinStatus[160] = { 0 };
// 规则皮肤预解析出的 portraitId（CharSkinData.m_portraitId 的常驻引用）。
// (Il2CppString*)-1 表示已尝试但该皮肤没有静态立绘。
// ★ 只由游戏线程 pump 填充；DetourLoadCharPortrait 只读，绝不在 hook 里 ir::Invoke。
static Il2CppString *g_rulePortrait[SKIN_RULE_MAX];
// 规则皮肤对应的 CharSkinData 对象（在同一个 pump 里解析，供「小图」等读取点直接用）。
// 必须 pin：这些对象要跨帧持有，GC 移动后指针就废了。
static void *g_ruleSkinObj[SKIN_RULE_MAX];
static unsigned int g_ruleSkinPin[SKIN_RULE_MAX];
// 本场战斗中 GatherSkin 真正预加载过的 skinId（用于 _PreprocessSkin 防卫戍未预加载皮肤卡转阶段）
#define SKIN_GATHERED_MAX 128
static char g_gatheredSkins[SKIN_GATHERED_MAX][96];
static int  g_gatheredSkinN = 0;
static unsigned long g_gatheredLastTick = 0;

// ★ RVA 兜底总开关（默认 0 = 禁用）。
//
// 游戏大版本更新后所有 RVA 都会漂移。这些兜底地址如果还按旧值用，detour
// 会装到**新版的错误函数**上 —— 不是「失效」，而是直接把别人的函数改坏，
// 一进游戏就崩。所以默认关掉：先只走反射解析，拿不到就明确记一条日志，
// 等人把新 SDK 里的地址核对好之后再逐个打开。
//
// 打开方法：把下面改成 1，并确认每个 RVA 都已在
// deploy_lab.cpp / battle_tools.cpp 里更新成当前版本的正确值。
static volatile LONG g_rvaFallback = 0;

static Il2CppClass *g_skinDbCls = nullptr;
static void    *g_skinDb = nullptr;
static MethodInfo *g_mSkinList = nullptr;   // SkinDB.TryGetSkinListByCharId(string, out List<string>)
static MethodInfo *g_mSkinGet = nullptr;    // SkinDB.TryGetCharSkin(string, out CharSkinData)
static MethodInfo *g_mSkinHas = nullptr;    // SkinDB.ContainsCharSkin(string)  ← 前置判断，不抛
static size_t g_offBcdCharId = 0x10;        // BattleCharacterData.charId
static size_t g_offBcdSkin = 0x60;          // BattleCharacterData.skinData
static size_t g_offBcdPrefab = 0x50;        // BattleCharacterData.prefabKey
static size_t g_offPlayerList = 0;          // BattleController.m_playerDataList

static char g_skinChar[48] = { 0 };         // 面板里当前编辑的 charId
static char g_skinIds[64][96];
static char g_skinNames[64][64];
static volatile LONG g_skinIdsN = 0;
static volatile LONG g_skinListReq = 0;
static int  g_skinPick = 0;
static volatile LONG g_skinApplyReq = 0;
static volatile LONG g_skinClearOneReq = 0;   // 清除单个角色的换肤设置
static volatile LONG g_skinLatestReq = 0;
static volatile LONG g_skinReloadReq = 0;
static void *g_origGatherSkin = nullptr;

// 局外换肤：钩 PlayerCharacter.GetSkinId，让整个 UI 都认为角色穿的是目标皮肤
static void *g_origGetSkinId = nullptr;
static Il2CppClass *g_pcCls = nullptr;   // 校验钩子收到的 self 真是 PlayerCharacter
static void *g_origSharedSkin = nullptr; // SharedCharData.GetSkinId()
static Il2CppClass *g_sharedCls = nullptr;
static size_t g_offSharedCharId = 0x10;  // SharedCharData.charId
// ================================================================
// 卡片换肤钩子总开关。
//
// 0 = 关（当前默认）：这两个 getter 是底层 UI 热路径，调用方不保证是
//     BasicCharInfoModel 本体，未命中规则时也会走到 CsToUtf8(self+0x20)，
//     实测会让游戏卡在加载界面。先关掉保证可玩。
//
// 1 = 开：重新启用 AutoChessDeployCharChessCardViewModel.get_skinId
//     与 BasicCharInfoModel.get_skinId / get_skinStruct。
//     开启前必须先补 klass 校验（见 TODO），否则同样卡加载。
// ================================================================
#define UI_CARD_SKIN_HOOK 0

// 卫戍协议「准备期」小卡片：AutoChessDeployCharChessCardViewModel.get_skinId()  RVA 0x28585E0
static void *g_origCardSkinId = nullptr;
static size_t g_offCardCharQuery = 0x28; // vm.charQuery（CharQuery 内嵌，charId 相对偏移 0）
// 通用角色卡模型（准备期选人卡片走这条）：Torappu.UI.BasicCharInfoModel
static void *g_origBasicSkinId = nullptr;     // get_skinId()       RVA 0x1477D00
static void *g_origBasicSkinStruct = nullptr; // get_skinStruct()   RVA 0x1477D70
static size_t g_offBasicCharId = 0x20;        // BasicCharInfoModel.charId

// ---------------------------------------------------------------
// 只读探针：CharUISkinStruct.LoadCharPortrait(string portraitId)  RVA 0x26955D0
//
// 静态方法、sret 返回。ABI 已由 _RenderCharCardInfo 的汇编证实：
//   rcx = 返回缓冲(SpriteRenderData, 0x40 字节)   rdx = portraitId
// 只读参数、只记日志，不改任何返回值，因此不可能影响游戏。
// 目的：确定「准备期小卡片」真正请求的是哪个 portraitId，
//       从而定位它是哪个 View —— 不再靠猜类名。
// ---------------------------------------------------------------
static void *g_origLoadCharPortrait = nullptr;
static volatile LONG g_portraitProbe = 1;   // 1=记录 0=停

// 卫戍协议（AutoChess）：SquadSlot.charId +0x18 / skinId +0x38
static void *g_origAcGather = nullptr;
static MethodInfo *g_mGetChessSquad = nullptr;
static void *g_origGetSquad = nullptr;
// 卫戍里的皮肤写回（槽位/ChessSquad）默认关闭：这条路径写坏过对象，导致 0x49B303 崩溃
static int g_acSkinWrite = 1;      // AutoChessSquadModel.GetChessSquad(chessId, playerIndex)
static void *g_origGetSquadCfg = nullptr;   // AutoChessSquadModel._GetChessSquadConfig(...)
// 准备期是否改写棋子皮肤数据：0=不动 1=只改 inst.skinId(默认) 2=也改 skinData
extern volatile LONG g_prepSkin;
static void *g_acModel = nullptr;      // 上次 gather 的 model
static void *g_acSlots = nullptr;      // 上次 gather 的 slots（编制，小表）   // AutoChessSquadModel.GetChessSquad(string chessId, int playerIndex) RVA 0xC2B940
static size_t g_offSlotChar = 0x18;
static size_t g_offSlotSkin = 0x40;
static size_t g_offSquadChar = 0x18;   // ChessSquad.basicInfo.charId
static size_t g_offSquadSkin = 0x48;   // ChessSquad.skinData

static void *g_origAcLoadPlayer = nullptr;   // AutoChessBattleDataModel._LoadBattlePlayerData
static Il2CppClass *g_playerDataCls = nullptr;
static Il2CppClass *g_acSlotCls = nullptr;      // 活动编队槽 AutoChessSquadSlot
static Il2CppClass *g_acCardCls = nullptr;      // 活动卡片 AutoChessCharCard
static void *g_origCreateDummy1 = nullptr;      // AutoChessSquadModel.CreateDummy(BattleCharacterData)
static void *g_origGetChessData = nullptr;      // AutoChessSquadModel.GetCharacterChessData(string)
static void *g_origCreateDummy3 = nullptr;      // AutoChessSquadModel.CreateDummy(string,bool,int)
static Il2CppClass *g_chessSquadCls = nullptr;
static volatile LONG g_acSlotLogged = 0;
// ---------------------------------------------------------------- 战斗作弊（全局，作用于场上所有角色）
struct BattleCheatCfg
{
    int   invincible;     // 1 = 干员无敌
    float atkMul;         // 攻击倍率 0.1 - 10
    float defMul;         // 防御倍率 0.1 - 10
    float resAdd;         // 法抗（具体值，直接覆盖）
    int   infiniteSp;     // 1 = 无限技力
    float speed;          // 战斗倍速 0.1 - 10
};
static BattleCheatCfg g_cheat = { 0, 1.0f, 1.0f, -1.0f, 0, 1.0f };
static void *g_origSetTimeScale = nullptr;   // BattleController.set_timeScale(float)
static volatile LONG g_killAuraReq = 0;    // 杀戮光环：一次性
static volatile LONG g_instantWinReq = 0;  // 立即胜利：一次性

static volatile LONG g_acApplyReq = 0;      // 卫戍数据待套皮肤（延后到游戏线程）
static void *g_acApplyDb = nullptr;
static void *g_acApplySlots = nullptr;
static volatile LONG g_skinRuleVer = 0;      // 规则版本号，变化才需要重新套
static volatile LONG g_acAppliedVer = -1;
static volatile LONG g_acPiecesDirty = 0;   // 棋盘造过棋子 → 需要重刷 ChessSquad.skinData
static volatile LONG g_skinWritePasses = 0;  // 写回剩余次数（0 = 完全不扫描）
static volatile LONG g_skinApplied = 0;      // 至少成功写回过一次
static volatile LONG g_acThemePasses = 0;   // 主题下发到场景数据的剩余次数
static volatile LONG g_skinDirty = 0;        // 规则变更后需要重刷（避免轮询 GC 枚举导致卡顿）
static volatile LONG g_acUnlockReq = 0;      // 解锁全部卫戍主题
static volatile LONG g_acSelectReq = 0;      // 选择主题
// 最近一次 GetChessSquad / _GetChessSquadConfig 命中时间。
// 用来判断「现在在卫戍里」—— AutoChessDataCenter.get_instanceOrNull 在非卫戍状态
// 会抛托管异常（每次都在 VEH 里记一条 0xE06D7363），所以不能盲目每 3 秒轮询。
static volatile LONG g_acSquadTick = 0;
static char g_acSelectId[64] = { 0 };
// 本地选中的卫戍主题（纯客户端覆盖，不写账号数据）与其皮肤陷阱 id
static char g_acThemeWant[48] = { 0 };
static char g_acThemeWantTrap[64] = { 0 };
static Il2CppString *g_acThemeWantTrapStr = nullptr;   // 缓存托管字符串，避免每次 new
static void *g_origUISkinState = nullptr;   // CharUISkinStruct.LoadCharUISkinState(int,string)
static void *g_origPreprocessSkin = nullptr; // Character._PreprocessSkin(CharSkinData)
static volatile LONG g_skinWriteLog = 0;
static size_t g_offPcCharId = 0x18;         // PlayerCharacter.charId
static size_t g_offPcSkin = 0x68;           // PlayerCharacter.m_skinId
static size_t g_offSkinTmpl = 0x98;         // CharSkinData.tmplId
static unsigned int g_skinStrPin[SKIN_RULE_MAX];   // 每条规定 pin 住的 skinId 字符串

// 全部角色（局外用；卡组列表只有队内那几个）
#define SKIN_ALL_MAX 2048
static char g_allCharId[SKIN_ALL_MAX][48];
static char g_allCharName[SKIN_ALL_MAX][64];
static volatile LONG g_allCharN = 0;
static volatile LONG g_allCharReq = 0;
static char g_allCharFilter[32] = { 0 };

// ---------------------------------------------------------------- 基础工具
static bool AcObjReadable(void *obj);
static int CsToUtf8(Il2CppString *s, char *out, int cap)
{
    if (!out || cap <= 1) return 0;
    out[0] = 0;
    if (!s) return 0;
    // ★ 伪造/错位的小整数会被当成字符串指针（实测崩在 [0x12+0x10] = 0x22 或 0x400000010）。
    //   先用 ReadProcessMemory 探长度与字符数组，探不通就当空串，避免直接解引用崩溃。
    if ((uintptr_t)s < 0x10000 || ((uintptr_t)s & 7) != 0) return 0;
    HANDLE hp = GetCurrentProcess();
    int32_t len = 0;
    SIZE_T got = 0;
    if (!ReadProcessMemory(hp, (const char *)s + 0x10, &len, sizeof(len), &got) || got != sizeof(len))
        return 0;
    if (len <= 0 || len > 4096) return 0;
    int n = len > cap - 1 ? cap - 1 : (int)len;
    if (n > 512) n = 512;
    unsigned short chars[512];
    const size_t bytes = (size_t)n * sizeof(unsigned short);
    if (!ReadProcessMemory(hp, (const char *)s + 0x14, chars, bytes, &got) || got != bytes)
        return 0;
    int o = 0;
    for (int i = 0; i < n && o < cap - 1; ++i)
    {
        const unsigned int ch = chars[i];
        if (ch < 0x80) out[o++] = (char)ch;
        else if (ch < 0x800 && o + 1 < cap) { out[o++] = (char)(0xC0 | (ch >> 6)); out[o++] = (char)(0x80 | (ch & 0x3F)); }
        else if (o + 2 < cap) { out[o++] = (char)(0xE0 | (ch >> 12)); out[o++] = (char)(0x80 | ((ch >> 6) & 0x3F)); out[o++] = (char)(0x80 | (ch & 0x3F)); }
    }
    out[o] = 0;
    return o;
}

static Il2CppClass *FindClassEx(const char *fullName, const char *ns, const char *name)
{
    const ArkClassEntry *ce = ArkReflectFindClass(fullName);
    if (ce && ce->klass) return ce->klass;
    Il2CppImage *img = ir::Image(MOD_MAIN_IMAGE);
    if (img) return ir::ClassFromNS(img, ns, name);
    return nullptr;
}

static void *ReadSingleton(Il2CppClass *klass)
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
            if (inst) return inst;
        }
    }
    return nullptr;
}

static MethodInfo *FindMethodEx(Il2CppClass *k, const char *name, int argc)
{
    Il2CppApi &api = ir::Api();
    for (Il2CppClass *c = k; c; c = api.il2cpp_class_get_parent ? api.il2cpp_class_get_parent(c) : nullptr)
    {
        MethodInfo *m = ir::ClassMethod(c, name, argc);
        if (m) return m;
    }
    return nullptr;
}

static MethodInfo *FindNonGenericMethod(Il2CppClass *k, const char *name, int argc,
                                        const char *param0Substr = nullptr,
                                        const char *param1Substr = nullptr)
{
    Il2CppApi &api = ir::Api();
    if (!k || !name || !api.il2cpp_class_get_methods || !api.il2cpp_method_get_name || !api.il2cpp_method_get_param_count)
        return FindMethodEx(k, name, argc);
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
            if (*(void **)m == nullptr) continue;
            if (param0Substr && argc >= 1 && api.il2cpp_method_get_param && api.il2cpp_type_get_name)
            {
                Il2CppType *pt = api.il2cpp_method_get_param(m, 0);
                const char *tn = pt ? api.il2cpp_type_get_name(pt) : nullptr;
                if (!tn || !strstr(tn, param0Substr)) continue;
            }
            if (param1Substr && argc >= 2 && api.il2cpp_method_get_param && api.il2cpp_type_get_name)
            {
                Il2CppType *pt = api.il2cpp_method_get_param(m, 1);
                const char *tn = pt ? api.il2cpp_type_get_name(pt) : nullptr;
                if (!tn || !strstr(tn, param1Substr)) continue;
            }
            return m;
        }
    }
    return nullptr;
}

static void *FieldPtr(void *obj, size_t off)
{
    void *v = nullptr;
    if (obj && off) memcpy(&v, (const char *)obj + off, sizeof(v));
    return v;
}

static bool UnboxBool(Il2CppObject *boxed)
{
    if (!boxed || !ir::Api().il2cpp_object_unbox) return false;
    const unsigned char *p = (const unsigned char *)ir::Api().il2cpp_object_unbox(boxed);
    return p && *p != 0;
}

static bool Plausible(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 7) == 0);
}

// 结构体内部值类型字段（如 SpData.spCost +0x34、increment +0x5C）可能为 4 字节对齐
static bool PlausibleField(const void *p)
{
    return p && (uintptr_t)p >= 0x10000 && (((uintptr_t)p & 3) == 0);
}

// 托管对象探活：对象本身 + 它的 klass 指针都要能读，否则视为已销毁。
// 所有「缓存的托管对象」在解引用/写入之前先过一遍，避免踩已释放内存。
static bool AcObjReadable(void *obj)
{
    if (!Plausible(obj)) return false;
    void *klass = nullptr;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), obj, &klass, sizeof(klass), &got) ||
        got != sizeof(klass)) return false;
    if ((uintptr_t)klass < 0x10000 || ((uintptr_t)klass & 7)) return false;
    void *vtable = nullptr;
    if (!ReadProcessMemory(GetCurrentProcess(), klass, &vtable, sizeof(vtable), &got) ||
        got != sizeof(vtable)) return false;
    return vtable != nullptr;
}

// ---------------------------------------------------------------
// ★ Character._data(+0x538) 的安全读取
//
// Entity.get_maxSp / Character._AssignTalents / _PreprocessTalents 都是**基类方法**，
// 敌人、陷阱、召唤物、Token 全都会进来，此时 self 根本不是 Character，
// 0x538 指向的是别的字段（或纯垃圾）。把垃圾当 Il2CppString* 交给
// il2cpp_string_length / il2cpp_string_chars，就会崩在 runtime 读对象 klass 的指令上
// （实测 GameAssembly RVA 0x4B9F06：`and ~1` + `movzbl 0x136(%rax)`）。
//
// 判据：+0x538 指向的对象，其类名必须是 BattleCharacterData。
// 这一条同时挡住 Trap / Enemy / Token，且不需要知道 self 的具体类型。
// ---------------------------------------------------------------
static void *SafeCharData(void *self)
{
    if (!Plausible(self)) return nullptr;
    void *data = nullptr;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (const char *)self + g_offCharData, &data, sizeof(data), &got) ||
        got != sizeof(data)) return nullptr;
    if (!AcObjReadable(data)) return nullptr;
    Il2CppClass *kd = *(Il2CppClass **)data;
    Il2CppApi &api = ir::Api();
    const char *dn = (kd && api.il2cpp_class_get_name) ? api.il2cpp_class_get_name(kd) : nullptr;
    if (!dn || !strstr(dn, "BattleCharacterData")) return nullptr;
    return data;
}

static Il2CppString *NewStr(const char *utf8)
{
    Il2CppApi &api = ir::Api();
    return (api.il2cpp_string_new && utf8 && utf8[0]) ? api.il2cpp_string_new(utf8) : nullptr;
}

// ---------------------------------------------------------------- 扫描卡组
static int DetourGetCost(void *self);
static void DetourPreprocessTalents(void *, void *, void *, void *, void *);
static void *g_origPreprocess = nullptr;
static void *g_origAssign = nullptr;
static void *g_origBtAttach = nullptr;
static unsigned char DetourSpawnTokenFreely(
    void *self, Il2CppString *key, void *host, int direction,
    void *tile, unsigned char strict, unsigned char spawnManually,
    unsigned char refreshCooldown, void **charOrToken,
    unsigned char ignoreAdvancedBuildableMask, unsigned char forceSpawn,
    unsigned char dontUpdateState, void *methodInfo);
static unsigned char DetourDeckSpawnCard(
    void *self, void *card, int direction, void *tile,
    unsigned char strict, unsigned char spawnManually, unsigned char freely,
    void **charOrToken, unsigned char ignoreAdvancedBuildableMask,
    unsigned char forceSpawn, unsigned char ignoreHostAlive,
    unsigned char forceReduceRemainingCnt, unsigned char dontUpdateState,
    void *methodInfo);
static void DetourDeckRecycleCard(void *self, unsigned int instanceUid, void *methodInfo);
static bool DetourGetReady(void *self);
static void RefillCard(void *deck, void *card);
static void DoScan()
{
    Il2CppApi &api = ir::Api();
    if (!ArkBattleLive()) { snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡"); g_state = 3; return; }
    g_state = 1;
    void *bc = ReadSingleton(g_bcCls);
    if (!bc) { snprintf(g_msg, sizeof(g_msg), "不在战斗里"); g_state = 3; Log("[deploy] %s", g_msg); return; }
    void *map = FieldPtr(bc, g_offMap);
    const int side = (g_side >= 0) ? g_side : 0;
    void *sa[1] = { (void *)&side };
    void *deck = ir::Invoke(g_mGetDeck, bc, sa);
    if (!deck) { snprintf(g_msg, sizeof(g_msg), "deck 为空"); g_state = 3; return; }
    g_side = side;

    if (g_mMapW && g_mMapH && map)
    {
        Il2CppObject *b1 = ir::Invoke(g_mMapW, map, nullptr);
        Il2CppObject *b2 = ir::Invoke(g_mMapH, map, nullptr);
        Log("[deploy] 地图 %d x %d", b1 ? ir::UnboxInt(b1) : -1, b2 ? ir::UnboxInt(b2) : -1);
    }

    Il2CppObject *cards = ir::Invoke(g_mGetCards, deck, nullptr);
    if (!cards) { snprintf(g_msg, sizeof(g_msg), "卡组为空"); g_state = 3; return; }
    const int32_t n = *(const int32_t *)((const char *)cards + 0x18);
    void **items = (void **)((const char *)cards + 0x20);
    g_lastN = 0;
    for (int32_t i = 0; i < n && g_lastN < 32; ++i)
    {
        void *card = items[i];
        if (!AcObjReadable(card)) continue;
        void *data = *(void **)((const char *)card + 0x20);
        if (!AcObjReadable(data)) continue;
        char id[48] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)data + 0x10), id, sizeof(id));
        int skill = 0;
        memcpy(&skill, (const char *)data + 0x108, 4);
        char nm[64] = { 0 };
        if (id[0])
        {
            CharNameFromCache(id, nm, sizeof(nm));
            if (!nm[0])
            {
                void *cd = nullptr;
                if (LookupCharData(id, &cd) && AcObjReadable(cd))
                    CsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), nm, sizeof(nm));
            }
        }
        LONG k = g_lastN;
        snprintf(g_last[k].id, sizeof(g_last[k].id), "%s", id);
        snprintf(g_last[k].name, sizeof(g_last[k].name), "%s", nm);
        g_last[k].skill = skill;
        memcpy(&g_last[k].uid, (const char *)data + 0x6C, 4);
        {
            void *tl = *(void **)((const char *)data + 0x118);
            int tn = 0;
            if (Plausible(tl)) { int32_t c = *(const int32_t *)((const char *)tl + 0x18); if (c > 0 && c < 8) tn = c; }
            g_last[k].talents = tn;
        }
        if (!g_stateSampled)
        {
            memcpy(&g_stateReady, (const char *)card + 0x1C0, 4);
            g_stateSampled = 1;
            Log("[inf] 采样 READY 状态值 = %d", g_stateReady);
        }
        g_lastN = k + 1;
    }
    Log("[deploy] 卡组 %d 张已缓存", (int)g_lastN);
    snprintf(g_msg, sizeof(g_msg), "卡组 %d 张", (int)g_lastN);
    g_state = 2;
    (void)api;
}

// ---------------------------------------------------------------- 技能列表
static void DoListSkills()
{
    Il2CppApi &api = ir::Api();
    g_skillCount = 0;
    if (!g_charDb || !g_mCharTryGet || !g_offCharSkills || !g_mSkillData) { Log("[skill] 句柄不全"); return; }
    Il2CppString *cs = NewStr(g_req.charId);
    if (!cs) return;
    void *cd = nullptr;
    void *ca[2] = { cs, &cd };
    Il2CppObject *ok = ir::Invoke(g_mCharTryGet, g_charDb, ca);
    if (!ok || !UnboxBool(ok) || !cd) { Log("[skill] 查不到 %s", g_req.charId); return; }
    void *arr = *(void **)((const char *)cd + g_offCharSkills);
    if (!arr) { Log("[skill] skills 为空"); return; }
    const int32_t n = *(const int32_t *)((const char *)arr + 0x18);
    for (int32_t i = 0; i < n && g_skillCount < 10; ++i)
    {
        void *ms = ((void **)((const char *)arr + 0x20))[i];
        if (!ms) continue;
        Il2CppString *sid = *(Il2CppString **)((const char *)ms + 0x10);
        if (!sid) continue;
        int lvl = 7, spec = 0;
        void *sa[3] = { sid, &lvl, &spec };
        Il2CppObject *sd = ir::Invoke(g_mSkillData, nullptr, sa);
        char nm[64] = { 0 };
        if (sd)
        {
            FieldInfo *fn = ArkReflectFindField(*(Il2CppClass **)sd, "name", nullptr);
            if (fn && api.il2cpp_field_get_offset)
                CsToUtf8((Il2CppString *)FieldPtr(sd, api.il2cpp_field_get_offset(fn)), nm, sizeof(nm));
        }
        if (!nm[0]) CsToUtf8(sid, nm, sizeof(nm));
        LONG k = g_skillCount;
        snprintf(g_skillNames[k], 64, "%s", nm);
        g_skillCount = k + 1;
    }
    Log("[skill] %s 技能 %d 个", g_req.charId, (int)g_skillCount);
}

// ---------------------------------------------------------------- 换数据部署
static void DoSwapSpawn()
{
    Il2CppApi &api = ir::Api();
    g_state = 1;
    void *bc = ReadSingleton(g_bcCls);
    if (!bc) { snprintf(g_msg, sizeof(g_msg), "不在战斗里"); g_state = 3; return; }
    void *map = FieldPtr(bc, g_offMap);
    const int side = (g_side >= 0) ? g_side : 0;
    void *sa[1] = { (void *)&side };
    void *deck = ir::Invoke(g_mGetDeck, bc, sa);
    if (!map || !deck) { snprintf(g_msg, sizeof(g_msg), "map/deck 为空"); g_state = 3; return; }

    int row = g_req.row, col = g_req.col;
    void *ta[2] = { &row, &col };
    void *tile = ir::Invoke(g_mGetTile, map, ta);
    if (!tile) { snprintf(g_msg, sizeof(g_msg), "格子 (%d,%d) 不存在", row, col); g_state = 3; Log("[swap] %s", g_msg); return; }

    Il2CppString *cs = NewStr(g_req.charId);
    void *ca[1] = { cs };
    void *card = cs ? ir::Invoke(g_mFindCardById, deck, ca) : nullptr;
    if (!card) { snprintf(g_msg, sizeof(g_msg), "队伍里没有 %s", g_req.charId); g_state = 3; Log("[swap] %s", g_msg); return; }

    void *origData = *(void **)((const char *)card + 0x20);
    void *origShow = *(void **)((const char *)card + 0x28);
    if (!origData) { Log("[swap] 原数据为空"); g_state = 3; return; }
    Il2CppClass *kData = *(Il2CppClass **)origData;
    const int dataSize = api.il2cpp_class_instance_size ? api.il2cpp_class_instance_size(kData) : 0;

    Il2CppObject *cd = (dataSize && api.il2cpp_object_new) ? api.il2cpp_object_new(kData) : nullptr;
    if (!cd) { Log("[swap] 克隆失败"); g_state = 3; return; }
    if (ArkGcPin) { unsigned int h = ArkGcPin(cd); (void)h; }
    memcpy((void *)cd, origData, (size_t)dataSize);

    uint32_t oldUid = 0, newUid = 0;
    memcpy(&oldUid, (const char *)origData + 0x6C, 4);
    newUid = oldUid ^ 0x5A5A0000u;
    if (newUid == 0 || newUid == oldUid) newUid = oldUid + 100000u;
    memcpy((char *)cd + 0x6C, &newUid, 4);

    if (g_req.skill >= 0 && g_mSkillData && g_charDb && g_offCharSkills)
    {
        Il2CppString *cs2 = NewStr(g_req.charId);
        void *cdata = nullptr;
        void *ca2[2] = { cs2, &cdata };
        Il2CppObject *ok = cs2 ? ir::Invoke(g_mCharTryGet, g_charDb, ca2) : nullptr;
        if (ok && UnboxBool(ok) && cdata)
        {
            void *arr = *(void **)((const char *)cdata + g_offCharSkills);
            const int32_t len = arr ? *(const int32_t *)((const char *)arr + 0x18) : 0;
            const int idx = g_req.skill;
            if (arr && idx >= 0 && idx < len)
            {
                void *ms = ((void **)((const char *)arr + 0x20))[idx];
                if (ms)
                {
                    Il2CppString *sid = *(Il2CppString **)((const char *)ms + 0x10);
                    int lvl = 7, spec = 0;
                    void *sa2[3] = { sid, &lvl, &spec };
                    Il2CppObject *sd = sid ? ir::Invoke(g_mSkillData, nullptr, sa2) : nullptr;
                    if (sd)
                    {
                        if (ArkGcPin) { unsigned int h = ArkGcPin(sd); (void)h; }
                        memcpy((char *)cd + 0x110, &sd, sizeof(void *));
                        int si = idx;
                        memcpy((char *)cd + 0x108, &si, 4);
                        char sidb[64] = { 0 };
                        CsToUtf8(sid, sidb, sizeof(sidb));
                        Log("[swap] 技能 -> idx=%d %s", idx, sidb);
                    }
                }
            }
            else if (arr) Log("[swap] 技能序号 %d 越界（共 %d）", idx, len);
        }
    }

    void *cdv = cd;
    memcpy((char *)card + 0x20, &cdv, sizeof(void *));
    memcpy((char *)card + 0x28, &cdv, sizeof(void *));

    int dir = g_req.dir, strict = 1, manual = 1, freely = 1, ignore = 0;
    int force = 1, hostAlive = 0, forceReduce = 0, dontUpdate = 0;
    void *chOut = nullptr;
    bool spawned = false;
    if (g_mSpawn12)
    {
        void *pa[12] = { card, &dir, tile, &strict, &manual, &freely,
                         &chOut, &ignore, &force, &hostAlive, &forceReduce, &dontUpdate };
        Il2CppObject *r = ir::Invoke(g_mSpawn12, deck, pa);
        spawned = r ? UnboxBool(r) : false;
    }
    if (!spawned && g_mSpawn7)
    {
        uint32_t u = newUid;
        void *pa7[7] = { &u, &dir, tile, &strict, &manual, &freely, &ignore };
        Il2CppObject *r = ir::Invoke(g_mSpawn7, deck, pa7);
        spawned = r ? UnboxBool(r) : false;
    }

    memcpy((char *)card + 0x20, &origData, sizeof(void *));
    memcpy((char *)card + 0x28, &origShow, sizeof(void *));

    snprintf(g_msg, sizeof(g_msg), "%s %s (%d,%d) dir=%d uid=%u", g_req.charId,
             spawned ? "部署成功" : "部署被拒绝", row, col, g_req.dir, newUid);
    g_state = spawned ? 2 : 3;
    Log("[swap] %s", g_msg);

    // 录制：成功才记，便于重放
    if (spawned && g_recN < 64)
    {
        LONG k = g_recN;
        snprintf(g_rec[k].id, sizeof(g_rec[k].id), "%s", g_req.charId);
        g_rec[k].skill = g_req.skill;
        g_rec[k].row = row;
        g_rec[k].col = col;
        g_rec[k].dir = g_req.dir;
        g_recN = k + 1;
        Log("[replay] #%d %s skill=%d row=%d col=%d dir=%d", (int)(k + 1), g_rec[k].id,
            g_rec[k].skill, g_rec[k].row, g_rec[k].col, g_rec[k].dir);
    }
}

// ---------------------------------------------------------------- 点选格子
static void DoPickTile()
{
    void *bc = ReadSingleton(g_bcCls);
    if (!bc) { Log("[pick] 不在战斗里"); return; }
    void *map = FieldPtr(bc, g_offMap);
    if (!map || !g_mMapPos) { Log("[pick] 缺句柄"); return; }

    POINT pt;
    if (!GetCursorPos(&pt)) return;
    HWND hwnd = GetForegroundWindow();
    RECT rc = { 0, 0, 0, 0 };
    POINT c = pt;
    if (hwnd) { GetClientRect(hwnd, &rc); ScreenToClient(hwnd, &c); }
    const float W = (float)(rc.right - rc.left);
    const float H = (float)(rc.bottom - rc.top);
    Log("[pick] screen=(%ld,%ld) client=(%ld,%ld) 窗口=%.0fx%.0f",
        (long)pt.x, (long)pt.y, (long)c.x, (long)c.y, W, H);

    struct V2 { float x, y; };
    V2 cand[4];
    cand[0].x = (float)c.x;  cand[0].y = H - (float)c.y;
    cand[1].x = (float)c.x;  cand[1].y = (float)c.y;
    cand[2].x = (float)pt.x; cand[2].y = (float)pt.y;
    cand[3].x = (float)pt.x; cand[3].y = H - (float)pt.y;

    for (int i = 0; i < 4; ++i)
    {
        V2 mp; mp.x = 0.0f; mp.y = 0.0f;
        void *a[2] = { &cand[i], &mp };
        Il2CppObject *ok = ir::Invoke(g_mMapPos, map, a);
        const bool good = ok ? UnboxBool(ok) : false;
        Log("[pick] 候选%d (%.0f,%.0f) ok=%d map=(%.3f,%.3f)", i, cand[i].x, cand[i].y, good ? 1 : 0, mp.x, mp.y);
        if (good)
        {
            g_req.row = (int)(mp.y + 0.5f);
            g_req.col = (int)(mp.x + 0.5f);
            Log("[pick] 采用候选%d -> row=%d col=%d", i, g_req.row, g_req.col);
            snprintf(g_msg, sizeof(g_msg), "已选格子 (%d,%d)", g_req.row, g_req.col);
            return;
        }
    }
    Log("[pick] 四候选全部失败");
    snprintf(g_msg, sizeof(g_msg), "点选失败");
}

// ---------------------------------------------------------------- 敌人图鉴
static void DoLoadEnemies()
{
    Il2CppApi &api = ir::Api();
    g_enemyCount = 0;
    if (!g_enemyDbCls) { Log("[enemy] EnemyDB 类未解析"); return; }
    void *db = ReadSingleton(g_enemyDbCls);
    if (!db) { Log("[enemy] EnemyDB 单例为空"); snprintf(g_msg, sizeof(g_msg), "EnemyDB 为空"); return; }

    MethodInfo *mInst = FindMethodEx(g_enemyDbCls, "get_instData", 0);
    Il2CppObject *inst = mInst ? ir::Invoke(mInst, db, nullptr) : nullptr;
    if (!inst) { Log("[enemy] instData 为空"); snprintf(g_msg, sizeof(g_msg), "instData 为空"); return; }

    void *list = *(void **)((const char *)inst + 0x10);
    if (!Plausible(list)) { Log("[enemy] enemies 集合无效"); snprintf(g_msg, sizeof(g_msg), "enemies 无效"); return; }

    Il2CppClass *kl = *(Il2CppClass **)list;
    const char *ln = api.il2cpp_class_get_name ? api.il2cpp_class_get_name(kl) : "?";
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) { Log("[enemy] List 字段缺失 class=%s", ln); snprintf(g_msg, sizeof(g_msg), "List 字段缺失"); return; }
    void *arr = *(void **)((const char *)list + api.il2cpp_field_get_offset(fi));
    const int count = *(const int *)((const char *)list + api.il2cpp_field_get_offset(fs));
    Log("[enemy] class=%s arr=%p count=%d", ln, arr, count);
    if (!Plausible(arr) || count <= 0 || count > 8000) { snprintf(g_msg, sizeof(g_msg), "集合异常"); return; }

    Il2CppClass *kArr = *(Il2CppClass **)arr;
    Il2CppClass *kElem = api.il2cpp_class_get_element_class ? api.il2cpp_class_get_element_class(kArr) : nullptr;
    if (!kElem) { Log("[enemy] 元素类失败"); return; }
    const char *en = api.il2cpp_class_get_name(kElem);
    const bool isKV = en && strstr(en, "KeyValuePair");
    const int elemSize = isKV ? 16 : 8;

    const char *base = (const char *)arr + 0x20;
    for (int i = 0; i < count && g_enemyCount < ENEMY_MAX; ++i)
    {
        const char *slot = base + (size_t)i * (size_t)elemSize;
        Il2CppString *key = nullptr;
        void *val = nullptr;
        memcpy(&key, slot, sizeof(key));
        if (isKV) memcpy(&val, slot + 8, sizeof(val));
        if (!Plausible(key)) continue;
        char kyb[64] = { 0 }, nmb[64] = { 0 };
        CsToUtf8(key, kyb, sizeof(kyb));
        if (!kyb[0]) continue;
        if (Plausible(val))
        {
            Il2CppString *ns = *(Il2CppString **)((const char *)val + 0x10);
            if (Plausible(ns)) CsToUtf8(ns, nmb, sizeof(nmb));
        }
        if (!nmb[0] && g_mEnemyName)
        {
            Il2CppString *ks = NewStr(kyb);
            if (ks) { void *a[1] = { ks }; Il2CppObject *r = ir::Invoke(g_mEnemyName, db, a); CsToUtf8((Il2CppString *)r, nmb, sizeof(nmb)); }
        }
        if (!nmb[0]) continue;
        LONG k = g_enemyCount;
        snprintf(g_enemies[k].name, 64, "%s", nmb);
        snprintf(g_enemies[k].key, 64, "%s", kyb);
        g_enemies[k].inStage = 0;
        g_enemyCount = k + 1;
    }
    {
        void *bc2 = ReadSingleton(g_bcCls);
        void *ld = (bc2 && g_offLevelData) ? FieldPtr(bc2, g_offLevelData) : nullptr;
        void *larr = ld ? *(void **)((const char *)ld + 0x70) : nullptr;
        int marked = 0;
        auto markKey = [&](const char *sk) {
            if (!sk || !sk[0]) return;
            for (LONG j = 0; j < g_enemyCount; ++j)
                if (strcmp(g_enemies[j].key, sk) == 0 && !g_enemies[j].inStage) { g_enemies[j].inStage = 1; ++marked; break; }
        };
        if (Plausible(larr))
        {
            const int32_t ln2 = *(const int32_t *)((const char *)larr + 0x18);
            for (int32_t i = 0; i < ln2; ++i)
            {
                void *e = ((void **)((const char *)larr + 0x20))[i];
                if (!Plausible(e)) continue;
                char sk[64] = { 0 };
                CsToUtf8(*(Il2CppString **)((const char *)e + 0x20), sk, sizeof(sk));
                markKey(sk);
            }
        }
        void *drefs = ld ? *(void **)((const char *)ld + 0x78) : nullptr;
        if (Plausible(drefs))
        {
            const int32_t dn = *(const int32_t *)((const char *)drefs + 0x18);
            for (int32_t i = 0; i < dn; ++i)
            {
                void *r = ((void **)((const char *)drefs + 0x20))[i];
                if (!Plausible(r)) continue;
                char sk[64] = { 0 };
                CsToUtf8(*(Il2CppString **)((const char *)r + 0x18), sk, sizeof(sk));
                markKey(sk);
            }
        }
        Log("[enemy] 本关可用 %d 个，图鉴共 %d 条", marked, (int)g_enemyCount);
        snprintf(g_msg, sizeof(g_msg), "图鉴 %d 条 / 本关 %d", (int)g_enemyCount, marked);
    }
}

// 多角色/多技能的改动表：钩子按 skillId（或单位的 mainSkill id）查表返回
struct SkillOv
{
    char  skillId[64];
    char  charId[48];
    int   spCost, initSp, skillType, spType;
    float spRegen;
    char  keys[16][48];
    float vals[16];
    int   nKeys;
};
static SkillOv g_ov[16];
static int     g_ovN = 0;

static SkillOv *FindOvBySkill(const char *skillId)
{
    if (!skillId || !skillId[0]) return nullptr;
    for (int i = 0; i < g_ovN; ++i)
        if (strcmp(g_ov[i].skillId, skillId) == 0) return &g_ov[i];
    return nullptr;
}

static SkillOv *UpsertOv(const char *skillId, const char *charId)
{
    if (!skillId || !skillId[0]) return nullptr;
    SkillOv *o = FindOvBySkill(skillId);
    if (o) return o;
    if (g_ovN >= 16) return nullptr;
    o = &g_ov[g_ovN++];
    memset(o, 0, sizeof(*o));
    snprintf(o->skillId, sizeof(o->skillId), "%s", skillId);
    snprintf(o->charId, sizeof(o->charId), "%s", charId ? charId : "");
    o->spCost = -1; o->initSp = -1; o->skillType = 1; o->spType = 1; o->spRegen = -1.0f;
    return o;
}
// ---------------------------------------------------------------- 描述/数值目标定位
// 当用户选中某干员的其它技能序号（准备拖放换技能）且尚未更换卡片本身技能时，
// 也允许通过 DataConvertUtil.GetSkillData 解析并临时缓存该 SkillData，以便读取/修改目标技能参数。
struct EditSkillSlot { char charId[48]; int skillIdx; void *skillData; unsigned int pin; };
static EditSkillSlot g_editSkillCache = { {0}, -1, nullptr, 0 };

static void *GetSkillDataByIdx(const char *charId, int skillIdx, int lvl, int spec)
{
    if (!charId || !charId[0] || skillIdx < 0 || !g_mSkillData || !g_charDb || !g_offCharSkills) return nullptr;
    if (g_editSkillCache.skillData && AcObjReadable(g_editSkillCache.skillData) &&
        strcmp(g_editSkillCache.charId, charId) == 0 && g_editSkillCache.skillIdx == skillIdx)
        return g_editSkillCache.skillData;

    Il2CppString *cs = NewStr(charId);
    void *cdata = nullptr;
    void *ca[2] = { cs, &cdata };
    Il2CppObject *ok = cs ? ir::Invoke(g_mCharTryGet, g_charDb, ca) : nullptr;
    if (!ok || !UnboxBool(ok) || !cdata) return nullptr;
    void *arr = *(void **)((const char *)cdata + g_offCharSkills);
    const int32_t len = Plausible(arr) ? *(const int32_t *)((const char *)arr + 0x18) : 0;
    if (!arr || skillIdx >= len) return nullptr;
    void *ms = ((void **)((const char *)arr + 0x20))[skillIdx];
    if (!Plausible(ms)) return nullptr;
    Il2CppString *sid = *(Il2CppString **)((const char *)ms + 0x10);
    if (!Plausible(sid)) return nullptr;
    int L = (lvl >= 1 && lvl <= 7) ? lvl : 7;
    int S = (spec >= 0 && spec <= 3) ? spec : 0;
    void *sa[3] = { sid, &L, &S };
    Il2CppObject *sd = ir::Invoke(g_mSkillData, nullptr, sa);
    if (!AcObjReadable(sd)) return nullptr;
    if (g_editSkillCache.pin && ArkGcUnpin) { ArkGcUnpin(g_editSkillCache.pin); g_editSkillCache.pin = 0; }
    if (ArkGcPin) g_editSkillCache.pin = ArkGcPin(sd);
    snprintf(g_editSkillCache.charId, sizeof(g_editSkillCache.charId), "%s", charId);
    g_editSkillCache.skillIdx = skillIdx;
    g_editSkillCache.skillData = sd;
    return sd;
}

static void *GetSelectedDescField(Il2CppApi &api, void **outObj)
{
    *outObj = nullptr;
    if (!ArkBattleLive()) return nullptr;
    void *bc = ReadSingleton(g_bcCls);
    if (!bc) return nullptr;
    const int side = (g_side >= 0) ? g_side : 0;
    void *sa[1] = { (void *)&side };
    void *deck = ir::Invoke(g_mGetDeck, bc, sa);
    if (!Plausible(deck) || !g_mFindCardById) return nullptr;
    Il2CppString *cs = NewStr(g_req.charId);
    void *ca[1] = { cs };
    void *card = cs ? ir::Invoke(g_mFindCardById, deck, ca) : nullptr;
    if (!AcObjReadable(card)) return nullptr;
    void *data = *(void **)((const char *)card + 0x20);
    if (!AcObjReadable(data)) return nullptr;

    if (g_descSel <= 0)
    {
        void *origSkill = *(void **)((const char *)data + 0x110);
        int origIdx = *(const int *)((const char *)data + 0x108);
        void *skill = origSkill;
        if (g_req.skill >= 0 && g_req.skill != origIdx)
        {
            int lvl = 7, spec = 0;
            if (AcObjReadable(origSkill))
            {
                int skLvl = 0;
                memcpy(&skLvl, (const char *)origSkill + 0x30, 4);
                if (skLvl >= 1 && skLvl <= 7) { lvl = skLvl; spec = 0; }
                else if (skLvl > 7 && skLvl <= 10) { lvl = 7; spec = skLvl - 7; }
            }
            void *alt = GetSkillDataByIdx(g_req.charId, g_req.skill, lvl, spec);
            if (AcObjReadable(alt)) skill = alt;
        }
        if (!AcObjReadable(skill)) return nullptr;
        *outObj = skill;
        return (char *)skill + 0x38;
    }
    void *talents = *(void **)((const char *)data + 0x118);
    if (!Plausible(talents)) return nullptr;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)talents, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)talents, "_size");
    if (!fi || !fs) return nullptr;
    void *arr = *(void **)((const char *)talents + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)talents + api.il2cpp_field_get_offset(fs));
    const int i = g_descSel - 1;
    if (!Plausible(arr) || i >= n) return nullptr;
    void *td = ((void **)((const char *)arr + 0x20))[i];
    if (!Plausible(td)) return nullptr;
    *outObj = td;
    return (char *)td + 0x30;
}

static void *GetSelectedBlackboard(Il2CppApi &api, void **outObj)
{
    void *obj = nullptr;
    void *field = GetSelectedDescField(api, &obj);
    if (!field || !Plausible(obj)) return nullptr;
    void *bb = *(void **)((const char *)obj + (g_descSel > 0 ? 0x40 : 0x60));
    *outObj = obj;
    return Plausible(bb) ? bb : nullptr;
}

// ---------------------------------------------------------------- 本地换肤（实现）
// 规则查找走哈希：GetSkinId 是 UI 热路径，一秒能被问上千次，线性扫 1000 条会掉帧
static unsigned SkinHashOf(const char *s)
{
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static void SkinHashRebuild()
{
    for (int i = 0; i < SKIN_HASH_SIZE; ++i) g_skinHash[i] = -1;
    const int n = (int)g_skinRuleN;
    for (int i = 0; i < n; ++i)
    {
        unsigned h = SkinHashOf(g_skinRule[i].charId) & (SKIN_HASH_SIZE - 1);
        while (g_skinHash[h] >= 0) h = (h + 1) & (SKIN_HASH_SIZE - 1);
        g_skinHash[h] = i;
    }
}

static int SkinFindRule(const char *charId)
{
    if (!charId || !charId[0] || g_skinRuleN <= 0) return -1;
    unsigned h = SkinHashOf(charId) & (SKIN_HASH_SIZE - 1);
    for (int probe = 0; probe < 128; ++probe)
    {
        const int idx = g_skinHash[h];
        if (idx < 0) return -1;
        if (idx < (int)g_skinRuleN && strcmp(g_skinRule[idx].charId, charId) == 0) return idx;
        h = (h + 1) & (SKIN_HASH_SIZE - 1);
    }
    return -1;
}

static void SkinTrim(char *s)
{
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) s[--n] = 0;
}

// 只入表，不落盘、不重建哈希（批量导入时最后统一做）
static void SkinUnpinRule(int ri);

static bool SkinPutRule(const char *charId, const char *skinId)
{
    if (!charId || !charId[0] || !skinId || !skinId[0]) return false;
    int i = SkinFindRule(charId);
    if (i < 0)
    {
        // 解析阶段哈希还没重建，线性兜底一次，避免同一 charId 出现两条
        for (int j = 0; j < (int)g_skinRuleN; ++j)
            if (strcmp(g_skinRule[j].charId, charId) == 0) { i = j; break; }
    }
    if (i < 0)
    {
        if (g_skinRuleN >= SKIN_RULE_MAX) return false;
        i = (int)g_skinRuleN;
        InterlockedExchange(&g_skinRuleN, i + 1);
        snprintf(g_skinRule[i].charId, sizeof(g_skinRule[i].charId), "%s", charId);
    }
    // ★ 必须先把旧字符串解钉：SkinStrFor 会缓存一份 ArkGcPin 住的 skinId，
    //   不解钉的话钩子永远返回第一次钉住的那份 → 改了配置却不生效（表现为"卡在旧皮肤"）。
    SkinUnpinRule(i);
    if (g_ruleSkinObj[i])
    {
        ArkGcUnpin(g_ruleSkinPin[i]);
        g_ruleSkinObj[i] = nullptr;
        g_ruleSkinPin[i] = 0;
    }
    g_rulePortrait[i] = nullptr;
    snprintf(g_skinRule[i].skinId, sizeof(g_skinRule[i].skinId), "%s", skinId);
    g_skinRule[i].tmplId[0] = 0;
    g_skinRule[i].skinCharId[0] = 0;
    g_skinRule[i].checked = 0;
    g_skinRule[i].logged = 0;
    g_skinRule[i].overwritePrefab = 0;
    g_skinRule[i].battleSkinValid = 0;
    g_skinRule[i].skinOrPrefabStr = nullptr;
    return true;
}

static bool SkinEqNoCase(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *b)
    {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return false;
    }
    return *a == 0 && *b == 0;
}

// 一个文件两种格式都吃：
//   A) ASA 那种  [Skins] / Count=149 / 0=charId|skinId|
//   B) 我们自己的 charId=skinId（无节区）
static int SkinParseFile(const wchar_t *rel, bool plainOk);
static int SkinParseFileEx(const wchar_t *rel, bool plainOk, bool settingsDir);

static int SkinParseFile(const wchar_t *rel, bool plainOk)
{
    return SkinParseFileEx(rel, plainOk, false);
}

// settingsDir=true 时按「启动器目录」解析（arktools.ini 就在那里）
static int SkinParseFileEx(const wchar_t *rel, bool plainOk, bool settingsDir)
{
    wchar_t path[MAX_PATH];
    if (!(settingsDir ? ArkSettingsPathW(path, MAX_PATH, rel) : ArkPathW(path, MAX_PATH, rel))) return -1;
    FILE *f = _wfopen(path, L"r");
    if (!f) { Log("[skin] 没有 %ls", rel); return -1; }

    char sect[32] = { 0 };
    int added = 0;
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
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = p, *v = eq + 1;
        SkinTrim(k); SkinTrim(v);
        if (!k[0] || !v[0]) continue;

        // 开关：enable=1 在 [opts] 或 [Skins] 里都认
        if (SkinEqNoCase(k, "enable"))
        {
            InterlockedExchange(&g_skinOn, (atoi(v) != 0) ? 1 : 0);
            g_skinEnableSet = 1;      // 用户显式设过，就不再自动开
            continue;
        }
        if (SkinEqNoCase(sect, "opts")) continue;

        const bool ruleSection = (sect[0] == 0 && plainOk) || SkinEqNoCase(sect, "Skins");
        if (!ruleSection) continue;
        if (SkinEqNoCase(k, "count")) continue;

        char cid[48] = { 0 }, sid[96] = { 0 };
        bool keyIsIndex = true;
        for (char *q = k; *q; ++q)
            if (*q < '0' || *q > '9') { keyIsIndex = false; break; }

        if (keyIsIndex)
        {
            // 0=charId|skinId|（第三个字段是备注，忽略）
            char *bar = strchr(v, '|');
            if (!bar) continue;
            *bar = 0;
            snprintf(cid, sizeof(cid), "%s", v);
            char *bar2 = strchr(bar + 1, '|');
            if (bar2) *bar2 = 0;
            snprintf(sid, sizeof(sid), "%s", bar + 1);
            SkinTrim(cid); SkinTrim(sid);
        }
        else
        {
            snprintf(cid, sizeof(cid), "%s", k);
            snprintf(sid, sizeof(sid), "%s", v);
        }
        if (!cid[0] || !sid[0]) continue;
        if (strncmp(cid, "char_", 5) != 0) continue;   // 只认干员规则，防止 enable/game 之类混入
        if (SkinPutRule(cid, sid)) ++added;
    }
    fclose(f);
    Log("[skin] %ls -> 新增/覆盖 %d 条（共 %d）", rel, added, (int)g_skinRuleN);
    return added;
}

// skinId 里带 '#'（char_xxx@epoque#4），所以 '#' 绝不能当注释符，只认行首 ';'
static void SkinLoadIni()
{
    InterlockedExchange(&g_skinIniLoaded, 1);
    InterlockedExchange(&g_skinRuleN, 0);
    g_skinEnableSet = 0;
    SkinHashRebuild();

    // ★ 主存储：和 DLL 一起的 arktools.ini 的 [Skins] 段。
    //   arktools_settings.ini / skin.ini / skins.cfg 只作早期兼容兜底。
    const int c = SkinParseFileEx(L"arktools.ini", false, true);
    int a = 0, b = 0;
    if (g_skinRuleN <= 0)
    {
        SkinParseFile(L"arktools_settings.ini", false);
        a = SkinParseFile(L"skins.cfg", false);
        b = SkinParseFile(L"skin.ini", true);
    }
    SkinHashRebuild();

    // 有规则默认开；但 ini 里显式写了 enable=0 就尊重它
    if (g_skinRuleN > 0 && !g_skinEnableSet) InterlockedExchange(&g_skinOn, 1);

    snprintf(g_skinStatus, sizeof(g_skinStatus), "规则 %d 条（cfg=%d ini=%d）%s",
             (int)g_skinRuleN, a, b, g_skinOn ? "" : " · 已关闭");
    InterlockedExchange(&g_skinWritePasses, 6);
    Log("[skin] 载入完成：%d 条规则，开关=%d", (int)g_skinRuleN, (int)g_skinOn);
}

// 钩子里用：懒加载 + 确保 SkinDB 句柄
static bool skinRulesReady()
{
    if (!g_skinIniLoaded) SkinLoadIni();
    if (!g_skinDb && g_skinDbCls) g_skinDb = ReadSingleton(g_skinDbCls);
    return g_skinRuleN > 0 && g_skinDb != nullptr;
}


// ────────────────────────────────────────────────────────────────
// arktools.ini 的「段」读写（保留其它段与启动器自己的键）
// 所有设置统一落在这里：根级键（battle_tools 写）+ [Skins] + [Theme]
// ────────────────────────────────────────────────────────────────
static void IniWriteSection(const char *section, const char *body)
{
    if (!section || !section[0]) return;
    wchar_t wp[MAX_PATH] = { 0 };
    if (!ArkSettingsPathW(wp, MAX_PATH, L"arktools.ini")) return;

    static char keep[65536];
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
            if (ko + ln + 1 < sizeof(keep)) { memcpy(keep + ko, line, ln); ko += ln; keep[ko] = 0; }
        }
        fclose(in);
    }
    FILE *out = _wfopen(wp, L"wt");
    if (!out) return;
    if (ko)
    {
        fwrite(keep, 1, ko, out);
        if (keep[ko - 1] != '\n') fputc('\n', out);
    }
    fprintf(out, "[%s]\r\n", section);
    if (body && body[0]) fputs(body, out);
    fclose(out);
}

static bool IniReadSectionKV(const char *section, const char *key, char *out, int cap)
{
    if (!out || cap <= 0) return false;
    out[0] = 0;
    if (!section || !key) return false;
    wchar_t wp[MAX_PATH] = { 0 };
    if (!ArkSettingsPathW(wp, MAX_PATH, L"arktools.ini")) return false;
    FILE *f = _wfopen(wp, L"rt");
    if (!f) return false;
    bool inSec = false;
    bool got = false;
    char line[1024];
    while (fgets(line, sizeof(line), f))
    {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '[')
        {
            char nm[64] = { 0 };
            const char *e = strchr(p, ']');
            size_t n = (e && e > p + 1) ? (size_t)(e - p - 1) : 0;
            if (n >= sizeof(nm)) n = sizeof(nm) - 1;
            if (n) memcpy(nm, p + 1, n);
            inSec = !strcmp(nm, section);
            continue;
        }
        if (!inSec) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char k[64] = { 0 };
        snprintf(k, sizeof(k), "%s", p);
        // trim
        size_t kl = strlen(k);
        while (kl > 0 && (k[kl-1] == ' ' || k[kl-1] == '\t' || k[kl-1] == '\r' || k[kl-1] == '\n')) k[--kl] = 0;
        if (strcmp(k, key) != 0) continue;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') ++v;
        char *nl = strpbrk(v, "\r\n");
        if (nl) *nl = 0;
        size_t vl = strlen(v);
        while (vl > 0 && (v[vl-1] == ' ' || v[vl-1] == '\t')) v[--vl] = 0;
        snprintf(out, cap, "%s", v);
        got = true;
        break;
    }
    fclose(f);
    return got;
}

// 只有「用户明确点了清空」才允许把空表写进 skin.ini，
// 否则任何一次“读失败 → 规则数 0 → 保存”都会把用户配置抹掉。
static volatile LONG g_skinClearAllowed = 0;

static void SkinSaveIni()
{
    if (g_skinRuleN <= 0 && InterlockedCompareExchange(&g_skinClearAllowed, 0, 0) == 0)
    {
        Log("[skin] 跳过写盘：当前规则为 0 条，且未点过“清空配置”（防止误擦除）");
        return;
    }

    // 全部写进**和 DLL 一起的 arktools.ini** 的 [Skins] 段（保留启动器的键和其它段）。
    static char body[8192];
    size_t o = 0;
    o += (size_t)snprintf(body + o, sizeof(body) - o, "; ArkTools 本地换肤 —— 只影响本机显示，和账号数据无关\r\n");
    o += (size_t)snprintf(body + o, sizeof(body) - o, "; charId=skinId；skinId 里的 # 是 id 的一部分\r\n");
    o += (size_t)snprintf(body + o, sizeof(body) - o, "enable=%d\r\n", g_skinOn ? 1 : 0);
    for (int i = 0; i < g_skinRuleN && o + 200 < sizeof(body); ++i)
        o += (size_t)snprintf(body + o, sizeof(body) - o, "%s=%s\r\n",
                              g_skinRule[i].charId, g_skinRule[i].skinId);

    IniWriteSection("Skins", body);
    InterlockedExchange(&g_skinClearAllowed, 0);   // 用完复位
    Log("[skin] 已写 %d 条到 arktools.ini 的 [Skins]", (int)g_skinRuleN);
}

// ---------------------------------------------------------------- 天赋规则持久化 & 静态查表
static void StripRichTags(const char *src, char *dst, int cap);

static void TalentSaveIni()
{
    static char body[8192];
    size_t o = 0;
    o += (size_t)snprintf(body + o, sizeof(body) - o, "; ArkTools 跨干员天赋改装规则（格式：ruleN=目标charId|来源charId|来源天赋(-1=全部)|替换模式(-1追加,-2全替,0~2替槽位)）\r\n");
    o += (size_t)snprintf(body + o, sizeof(body) - o, "enable=%d\r\n", g_copyTalent ? 1 : 0);
    const LONG n = g_talentRuleN;
    for (LONG i = 0; i < n && o + 200 < sizeof(body); ++i)
    {
        if (!g_talentRules[i].targetId[0] || !g_talentRules[i].srcId[0]) continue;
        o += (size_t)snprintf(body + o, sizeof(body) - o, "rule%d=%s|%s|%d|%d\r\n",
                              (int)i, g_talentRules[i].targetId, g_talentRules[i].srcId,
                              g_talentRules[i].talentIdx, g_talentRules[i].replaceSlot);
    }
    IniWriteSection("TalentRules", body);
    Log("[talent] 已保存 %d 条规则到 arktools.ini [TalentRules]（enable=%d）", (int)n, g_copyTalent ? 1 : 0);
}

static void TalentLoadIni()
{
    InterlockedExchange(&g_talentIniLoaded, 1);
    InterlockedExchange(&g_talentRuleN, 0);
    InterlockedExchange(&g_talentEnableSet, 0);

    wchar_t path[MAX_PATH] = { 0 };
    if (!ArkSettingsPathW(path, MAX_PATH, L"arktools.ini")) return;
    FILE *f = _wfopen(path, L"r");
    if (!f) return;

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
        if (!SkinEqNoCase(sect, "TalentRules")) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = p, *v = eq + 1;
        SkinTrim(k); SkinTrim(v);
        if (!k[0] || !v[0]) continue;
        if (SkinEqNoCase(k, "enable"))
        {
            InterlockedExchange(&g_copyTalent, (atoi(v) != 0) ? 1 : 0);
            InterlockedExchange(&g_talentEnableSet, 1);
            continue;
        }
        if (g_talentRuleN >= TALENT_RULE_MAX) continue;
        char *b1 = strchr(v, '|');
        if (!b1) continue;
        *b1 = 0;
        char *s2 = b1 + 1;
        char *b2 = strchr(s2, '|');
        int idx = -1;
        int rep = -1;
        if (b2)
        {
            *b2 = 0;
            char *s3 = b2 + 1;
            char *b3 = strchr(s3, '|');
            if (b3) { *b3 = 0; rep = atoi(b3 + 1); }
            idx = atoi(s3);
        }
        SkinTrim(v); SkinTrim(s2);
        if (!v[0] || !s2[0]) continue;

        LONG ri = g_talentRuleN;
        memset(&g_talentRules[ri], 0, sizeof(g_talentRules[ri]));
        snprintf(g_talentRules[ri].targetId, sizeof(g_talentRules[ri].targetId), "%s", v);
        snprintf(g_talentRules[ri].srcId, sizeof(g_talentRules[ri].srcId), "%s", s2);
        g_talentRules[ri].talentIdx = idx;
        g_talentRules[ri].replaceSlot = rep;
        g_talentRules[ri].enabled = 1;
        InterlockedIncrement(&g_talentRuleN);
    }
    fclose(f);
    if (g_talentRuleN > 0 && !g_talentEnableSet) InterlockedExchange(&g_copyTalent, 1);
    Log("[talent] 载入完成：%d 条规则，开关=%d", (int)g_talentRuleN, (int)g_copyTalent);
}

static bool LookupCharData(const char *charId, void **outCharData)
{
    if (outCharData) *outCharData = nullptr;
    if (!charId || !charId[0]) return false;
    if (!g_charDb && g_charTblCls) g_charDb = ReadSingleton(g_charTblCls);
    if (!g_charDb || !g_mCharTryGet) return false;
    Il2CppString *cs = NewStr(charId);
    if (!cs) return false;
    void *cd = nullptr;
    void *ca[2] = { cs, &cd };
    Il2CppObject *ok = ir::Invoke(g_mCharTryGet, g_charDb, ca);
    if (!ok || !UnboxBool(ok) || !AcObjReadable(cd)) return false;
    if (outCharData) *outCharData = cd;
    return true;
}

static void CharNameFromCache(const char *charId, char *out, int cap)
{
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!charId || !charId[0]) return;
    const LONG n = g_allCharN;
    for (LONG i = 0; i < n && i < SKIN_ALL_MAX; ++i)
    {
        if (strcmp(g_allCharId[i], charId) == 0 && g_allCharName[i][0])
        {
            snprintf(out, cap, "%s", g_allCharName[i]);
            return;
        }
    }
}

static void AddUniqueStr64(char (*arr)[64], int *ioN, int maxN, const char *s)
{
    if (!arr || !ioN || !s || !s[0] || *ioN >= maxN) return;
    for (int i = 0; i < *ioN; ++i)
        if (strcmp(arr[i], s) == 0) return;
    snprintf(arr[*ioN], 64, "%s", s);
    (*ioN)++;
}

// ================================================================ 自定义攻击范围引擎（15×15）
static void RangeMaskClear(char out[60])
{
    for (int i = 0; i < 57; ++i) out[i] = '0';
    out[57] = 0;
}

static int RangeHexVal(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static char RangeHexChar(int v)
{
    static const char kHex[] = "0123456789ABCDEF";
    return kHex[v & 0xF];
}

static int RangeMaskGetBit(const char *hex, int idx)
{
    if (!hex || idx < 0 || idx >= 225) return 0;
    const int k = idx >> 2;
    const int v = RangeHexVal(hex[k]);
    if (v < 0) return 0;
    return (v >> (idx & 3)) & 1;
}

static void RangeMaskSetBit(char *hex, int idx)
{
    if (!hex || idx < 0 || idx >= 225) return;
    const int k = idx >> 2;
    int v = RangeHexVal(hex[k]);
    if (v < 0) v = 0;
    v |= (1 << (idx & 3));
    hex[k] = RangeHexChar(v);
}

static int RangeMaskCount(const char *hex)
{
    if (!hex) return 0;
    int c = 0;
    for (int i = 0; i < 225; ++i)
        if (RangeMaskGetBit(hex, i)) ++c;
    return c;
}

static int RangeMaskNormalize(const char *in, char out[60])
{
    RangeMaskClear(out);
    if (!in) return 0;
    for (int k = 0; k < 57 && in[k]; ++k)
    {
        int v = RangeHexVal(in[k]);
        if (v < 0) v = 0;
        if (k == 56) v &= 0x1;   // 第 225 位起为填充位（225 = 56*4 + 1，仅 bit 0 有效）
        out[k] = RangeHexChar(v);
    }
    out[57] = 0;
    return RangeMaskCount(out);
}

static int RangeFindRuleIdx(const char *charId)
{
    if (!charId || !charId[0]) return -1;
    const LONG n = g_rangeRuleN;
    for (LONG i = 0; i < n && i < RANGE_RULE_MAX; ++i)
        if (strcmp(g_rangeRules[i].charId, charId) == 0) return (int)i;
    return -1;
}

static RangeOrigBackup *RangeFindBackup(const char *charId)
{
    if (!charId || !charId[0]) return nullptr;
    const LONG n = g_rangeOrigN;
    for (LONG i = 0; i < n && i < RANGE_ORIG_MAX; ++i)
        if (strcmp(g_rangeOrigBackups[i].charId, charId) == 0) return &g_rangeOrigBackups[i];
    return nullptr;
}

static RangeOrigBackup *RangeEnsureBackupSlot(const char *charId)
{
    RangeOrigBackup *b = RangeFindBackup(charId);
    if (b) return b;
    if (g_rangeOrigN >= RANGE_ORIG_MAX) return nullptr;
    LONG idx = g_rangeOrigN;
    memset(&g_rangeOrigBackups[idx], 0, sizeof(g_rangeOrigBackups[idx]));
    snprintf(g_rangeOrigBackups[idx].charId, sizeof(g_rangeOrigBackups[idx].charId), "%s", charId);
    InterlockedIncrement(&g_rangeOrigN);
    return &g_rangeOrigBackups[idx];
}

static void RangeSaveIni()
{
    static char body[16384];
    size_t o = 0;
    o += (size_t)snprintf(body + o, sizeof(body) - o,
                          "; ArkTools 自定义攻击范围（格式：ruleN=charId|overrideSkill|maskHex57）\r\n");
    o += (size_t)snprintf(body + o, sizeof(body) - o, "enable=%d\r\n", g_rangeOn ? 1 : 0);
    const LONG n = g_rangeRuleN;
    for (LONG i = 0; i < n && o + 200 < sizeof(body); ++i)
    {
        if (!g_rangeRules[i].charId[0] || !g_rangeRules[i].maskHex[0]) continue;
        o += (size_t)snprintf(body + o, sizeof(body) - o, "rule%d=%s|%d|%s\r\n",
                              (int)i, g_rangeRules[i].charId, g_rangeRules[i].overrideSkill ? 1 : 0,
                              g_rangeRules[i].maskHex);
    }
    IniWriteSection("CustomRanges", body);
    Log("[range] 已保存 %d 条规则到 arktools.ini [CustomRanges]（enable=%d）",
        (int)n, g_rangeOn ? 1 : 0);
}

static void RangeLoadIni()
{
    InterlockedExchange(&g_rangeIniLoaded, 1);
    InterlockedExchange(&g_rangeRuleN, 0);
    InterlockedExchange(&g_rangeEnableSet, 0);

    wchar_t path[MAX_PATH] = { 0 };
    if (!ArkSettingsPathW(path, MAX_PATH, L"arktools.ini")) return;
    FILE *f = _wfopen(path, L"r");
    if (!f) return;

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
        if (!SkinEqNoCase(sect, "CustomRanges")) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = p, *v = eq + 1;
        SkinTrim(k); SkinTrim(v);
        if (!k[0] || !v[0]) continue;
        if (SkinEqNoCase(k, "enable"))
        {
            InterlockedExchange(&g_rangeOn, (atoi(v) != 0) ? 1 : 0);
            InterlockedExchange(&g_rangeEnableSet, 1);
            continue;
        }
        if (g_rangeRuleN >= RANGE_RULE_MAX) continue;
        char *b1 = strchr(v, '|');
        if (!b1) continue;
        *b1 = 0;
        char *s2 = b1 + 1;
        char *b2 = strchr(s2, '|');
        if (!b2) continue;
        *b2 = 0;
        char *s3 = b2 + 1;
        SkinTrim(v); SkinTrim(s2); SkinTrim(s3);
        if (!v[0] || !s3[0]) continue;

        char norm[60];
        const int cnt = RangeMaskNormalize(s3, norm);
        if (cnt <= 0) continue;

        LONG ri = g_rangeRuleN;
        memset(&g_rangeRules[ri], 0, sizeof(g_rangeRules[ri]));
        snprintf(g_rangeRules[ri].charId, sizeof(g_rangeRules[ri].charId), "%s", v);
        g_rangeRules[ri].overrideSkill = (atoi(s2) != 0) ? 1 : 0;
        snprintf(g_rangeRules[ri].maskHex, sizeof(g_rangeRules[ri].maskHex), "%s", norm);
        g_rangeRules[ri].gridCount = cnt;
        g_rangeRules[ri].ver = (int)InterlockedIncrement(&g_rangeVerSeq);
        snprintf(g_rangeRules[ri].customRangeId, sizeof(g_rangeRules[ri].customRangeId),
                 "ark_cr_%s_v%d", g_rangeRules[ri].charId, g_rangeRules[ri].ver);
        g_rangeRules[ri].applied = 0;
        InterlockedIncrement(&g_rangeRuleN);
    }
    fclose(f);
    if (g_rangeRuleN > 0 && !g_rangeEnableSet) InterlockedExchange(&g_rangeOn, 1);
    if (g_rangeRuleN > 0) InterlockedExchange(&g_rangeSyncPending, 1);
    Log("[range] 载入完成：%d 条规则，开关=%d", (int)g_rangeRuleN, (int)g_rangeOn);
}

static void *RangeEnsureDb()
{
    if (!g_rangeDbCls) g_rangeDbCls = FindClassEx("Torappu.RangeDB", "Torappu", "RangeDB");
    if (!g_rangeDb && g_rangeDbCls) g_rangeDb = ReadSingleton(g_rangeDbCls);
    if (!AcObjReadable(g_rangeDb)) return nullptr;
    void *dict = *(void **)((const char *)g_rangeDb + g_offRangeDataMap);
    return AcObjReadable(dict) ? dict : nullptr;
}

static void RangeFillCharName(const char *charId, char *out, int cap)
{
    if (!out || cap <= 0) return;
    if (out[0]) return;
    CharNameFromCache(charId, out, cap);
    if (out[0]) return;
    void *cd = nullptr;
    if (LookupCharData(charId, &cd) && AcObjReadable(cd))
        CsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), out, cap);
}

static bool RangeBackupCharPhases(const char *charId, void *charData)
{
    if (!charId || !charId[0] || !AcObjReadable(charData)) return false;
    RangeOrigBackup *bk = RangeEnsureBackupSlot(charId);
    if (!bk) return false;
    void *phases = *(void **)((const char *)charData + g_offCharPhases);
    if (!AcObjReadable(phases)) return false;
    const int32_t len = *(const int32_t *)((const char *)phases + 0x18);
    if (len <= 0 || len > 16) return false;

    void **items = (void **)((const char *)phases + 0x20);
    if (bk->phaseN == 0)
    {
        const int lim = (len < 8) ? len : 8;
        for (int p = 0; p < lim; ++p)
        {
            void *ph = items[p];
            if (!AcObjReadable(ph)) continue;
            if (p == 0)
            {
                FieldInfo *fr = ArkReflectFindField(*(Il2CppClass **)ph, "rangeId", nullptr);
                if (fr && ir::Api().il2cpp_field_get_offset)
                    g_offPhaseRangeId = ir::Api().il2cpp_field_get_offset(fr);
            }
            Il2CppString *rs = *(Il2CppString **)((const char *)ph + g_offPhaseRangeId);
            char buf[64] = { 0 };
            CsToUtf8(rs, buf, sizeof(buf));
            if (strncmp(buf, "ark_cr_", 7) == 0) continue;
            if (AcObjReadable(rs) && ArkGcPin)
            {
                unsigned int pin = ArkGcPin((Il2CppObject *)rs);
                (void)pin;
            }
            bk->phaseRange[p] = rs;
            if (buf[0]) snprintf(bk->topRangeId, sizeof(bk->topRangeId), "%s", buf);
        }
        bk->phaseN = lim;
    }
    return true;
}

static int RangeReadGridsToMask(const char *rangeId, char outMask[60])
{
    RangeMaskClear(outMask);
    if (!rangeId || !rangeId[0]) return 0;
    void *dict = RangeEnsureDb();
    if (!dict) return 0;
    MethodInfo *mTry = ir::ClassMethod(*(Il2CppClass **)dict, "TryGetValue", 2);
    if (!mTry) return 0;

    Il2CppString *rs = NewStr(rangeId);
    if (!rs) return 0;
    void *rd = nullptr;
    void *ta[2] = { rs, &rd };
    Il2CppObject *ok = ir::Invoke(mTry, dict, ta);
    if (!ok || !UnboxBool(ok) || !AcObjReadable(rd)) return 0;

    void *grids = *(void **)((const char *)rd + g_offRangeGrids);
    if (!AcObjReadable(grids)) return 0;
    Il2CppClass *kList = *(Il2CppClass **)grids;
    MethodInfo *mCnt = ir::ClassMethod(kList, "get_Count", 0);
    MethodInfo *mItem = ir::ClassMethod(kList, "get_Item", 1);
    if (!mCnt || !mItem || !ir::Api().il2cpp_object_unbox) return 0;

    Il2CppObject *cntObj = ir::Invoke(mCnt, grids, nullptr);
    const int cnt = cntObj ? ir::UnboxInt(cntObj) : 0;
    for (int i = 0; i < cnt && i < 256; ++i)
    {
        int idxParam = i;
        void *ia[1] = { &idxParam };
        Il2CppObject *box = ir::Invoke(mItem, grids, ia);
        if (!box) continue;
        const int32_t *gp = (const int32_t *)ir::Api().il2cpp_object_unbox(box);
        if (!gp) continue;
        const int row = gp[0];
        const int col = gp[1];
        if (row >= -7 && row <= 7 && col >= -7 && col <= 7)
        {
            const int vr = 7 - row;
            const int vc = col + 7;
            RangeMaskSetBit(outMask, vr * 15 + vc);
        }
    }
    return cnt;
}

static bool RangeBuildAndRegister(CustomRangeRule &r)
{
    Il2CppApi &api = ir::Api();
    void *dict = RangeEnsureDb();
    if (!dict || !g_kRangeData || !g_mRangeCtor || !g_mRangeOnInit || !api.il2cpp_object_new) return false;
    if (r.gridCount <= 0) return false;

    if (!r.customRangeId[0])
    {
        r.ver = (int)InterlockedIncrement(&g_rangeVerSeq);
        snprintf(r.customRangeId, sizeof(r.customRangeId), "ark_cr_%s_v%d", r.charId, r.ver);
    }

    Il2CppObject *rd = api.il2cpp_object_new(g_kRangeData);
    if (!rd) return false;
    ir::Invoke(g_mRangeCtor, rd, nullptr);

    Il2CppString *idStr = NewStr(r.customRangeId);
    if (!idStr) return false;
    const unsigned int oldPin = r.customRangePin;
    const unsigned int newPin = ArkGcPin ? ArkGcPin((Il2CppObject *)idStr) : 0;

    int32_t dirRight = 1;
    memcpy((char *)rd + g_offRangeId, &idStr, sizeof(void *));
    memcpy((char *)rd + g_offRangeDir, &dirRight, 4);

    void *grids = *(void **)((const char *)rd + g_offRangeGrids);
    if (!AcObjReadable(grids)) { if (newPin && ArkGcUnpin) ArkGcUnpin(newPin); return false; }
    MethodInfo *mAdd = ir::ClassMethod(*(Il2CppClass **)grids, "Add", 1);
    if (!mAdd) { if (newPin && ArkGcUnpin) ArkGcUnpin(newPin); return false; }

    struct GridPosPod { int32_t row; int32_t col; };
    for (int idx = 0; idx < 225; ++idx)
    {
        if (!RangeMaskGetBit(r.maskHex, idx)) continue;
        const int vr = idx / 15;
        const int vc = idx % 15;
        GridPosPod gp;
        gp.row = 7 - vr;
        gp.col = vc - 7;
        void *aa[1] = { &gp };
        ir::Invoke(mAdd, grids, aa);
    }

    ir::Invoke(g_mRangeOnInit, rd, nullptr);

    MethodInfo *mSet = ir::ClassMethod(*(Il2CppClass **)dict, "set_Item", 2);
    if (!mSet) { if (newPin && ArkGcUnpin) ArkGcUnpin(newPin); return false; }
    void *sa[2] = { idStr, rd };
    ir::Invoke(mSet, dict, sa);

    r.customRangeStr = idStr;
    r.customRangePin = newPin;
    if (oldPin && ArkGcUnpin) ArkGcUnpin(oldPin);
    return true;
}

static void RangeApplyCharPhases(const char *charId, Il2CppString *newRangeStr, bool restoreOrig)
{
    void *cd = nullptr;
    if (!LookupCharData(charId, &cd) || !AcObjReadable(cd)) return;
    RangeBackupCharPhases(charId, cd);
    RangeOrigBackup *bk = RangeFindBackup(charId);

    void *phases = *(void **)((const char *)cd + g_offCharPhases);
    if (!AcObjReadable(phases)) return;
    const int32_t len = *(const int32_t *)((const char *)phases + 0x18);
    if (len <= 0 || len > 16) return;
    void **items = (void **)((const char *)phases + 0x20);
    const int lim = (len < 8) ? len : 8;
    for (int p = 0; p < lim; ++p)
    {
        void *ph = items[p];
        if (!AcObjReadable(ph)) continue;
        Il2CppString *val = restoreOrig ? (bk ? bk->phaseRange[p] : nullptr) : newRangeStr;
        if (restoreOrig && !val) continue;
        if (!restoreOrig && !val) continue;
        memcpy((char *)ph + g_offPhaseRangeId, &val, sizeof(void *));
    }
}

static void RangeSyncAll(const char *restoreTarget)
{
    if (!RangeEnsureDb() && !(restoreTarget && restoreTarget[0])) return;
    if (restoreTarget && restoreTarget[0])
    {
        if (strcmp(restoreTarget, "*") == 0)
        {
            const LONG bn = g_rangeOrigN;
            for (LONG i = 0; i < bn && i < RANGE_ORIG_MAX; ++i)
                if (g_rangeOrigBackups[i].charId[0])
                    RangeApplyCharPhases(g_rangeOrigBackups[i].charId, nullptr, true);
        }
        else
        {
            RangeApplyCharPhases(restoreTarget, nullptr, true);
        }
    }

    const LONG n = g_rangeRuleN;
    for (LONG i = 0; i < n && i < RANGE_RULE_MAX; ++i)
    {
        CustomRangeRule &r = g_rangeRules[i];
        if (!r.charId[0]) continue;
        RangeFillCharName(r.charId, r.charName, sizeof(r.charName));
        if (g_rangeOn)
        {
            if (!r.applied || !r.customRangeStr)
            {
                if (RangeBuildAndRegister(r))
                {
                    RangeApplyCharPhases(r.charId, r.customRangeStr, false);
                    r.applied = 1;
                }
            }
            else
            {
                RangeApplyCharPhases(r.charId, r.customRangeStr, false);
            }
        }
        else
        {
            RangeApplyCharPhases(r.charId, nullptr, true);
            r.applied = 0;
        }
    }

    if (ArkBattleLive())
    {
        InterlockedExchange(&g_rangeDeckSyncReq, 1);
        ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "range.deck");
    }
}

static void RangeSyncDeckOnMain()
{
    if (!ArkBattleLive() || !g_bcCls || !g_mGetDeck || !g_mGetCards) return;
    void *bc = ReadSingleton(g_bcCls);
    if (!AcObjReadable(bc)) return;
    const int side = (g_side >= 0) ? g_side : 0;
    void *sa[1] = { (void *)&side };
    void *deck = ir::Invoke(g_mGetDeck, bc, sa);
    if (!AcObjReadable(deck)) return;
    Il2CppObject *cards = ir::Invoke(g_mGetCards, deck, nullptr);
    if (!AcObjReadable(cards)) return;

    const int32_t n = *(const int32_t *)((const char *)cards + 0x18);
    void **items = (void **)((const char *)cards + 0x20);
    for (int32_t i = 0; i < n && i < 128; ++i)
    {
        void *card = items[i];
        if (!AcObjReadable(card)) continue;
        void *datas[2] = {
            *(void **)((const char *)card + 0x20),
            *(void **)((const char *)card + 0x28)
        };
        for (int di = 0; di < 2; ++di)
        {
            void *bcd = datas[di];
            if (!AcObjReadable(bcd)) continue;
            if (di == 1 && bcd == datas[0]) continue;
            const unsigned char isTok = *(const unsigned char *)((const char *)bcd + 0x90);
            if (isTok != 0) continue;

            char cid[48] = { 0 };
            CsToUtf8(*(Il2CppString **)((const char *)bcd + 0x10), cid, sizeof(cid));
            if (!cid[0]) continue;

            Il2CppString *curRid = *(Il2CppString **)((const char *)bcd + 0x58);
            char curBuf[64] = { 0 };
            CsToUtf8(curRid, curBuf, sizeof(curBuf));
            RangeOrigBackup *bk = RangeEnsureBackupSlot(cid);
            if (bk && curBuf[0] && strncmp(curBuf, "ark_cr_", 7) != 0 && !bk->bcdRange)
            {
                if (AcObjReadable(curRid) && ArkGcPin) { unsigned int p = ArkGcPin((Il2CppObject *)curRid); (void)p; }
                bk->bcdRange = curRid;
            }

            const int ri = g_rangeOn ? RangeFindRuleIdx(cid) : -1;
            if (ri >= 0 && g_rangeRules[ri].customRangeStr)
            {
                Il2CppString *ns = g_rangeRules[ri].customRangeStr;
                memcpy((char *)bcd + 0x58, &ns, sizeof(void *));
            }
            else if (bk)
            {
                int ep = 0;
                memcpy(&ep, (const char *)bcd + 0x44, 4);
                if (ep < 0) ep = 0;
                if (bk->phaseN > 0 && ep >= bk->phaseN) ep = bk->phaseN - 1;
                Il2CppString *origStr = bk->bcdRange ? bk->bcdRange : (bk->phaseN > 0 ? bk->phaseRange[ep] : nullptr);
                if (origStr) memcpy((char *)bcd + 0x58, &origStr, sizeof(void *));
            }
        }
    }
}

static const CustomRangeRule *RangeFindMatchForCharObj(void *charObj)
{
    if (!g_rangeOn || g_rangeRuleN <= 0 || !AcObjReadable(charObj)) return nullptr;
    void *bcd = *(void **)((const char *)charObj + g_offCharData);
    if (!AcObjReadable(bcd)) return nullptr;
    if (*(const unsigned char *)((const char *)bcd + 0x90) != 0) return nullptr;
    char cid[48] = { 0 };
    CsToUtf8(*(Il2CppString **)((const char *)bcd + 0x10), cid, sizeof(cid));
    if (!cid[0]) return nullptr;
    const LONG n = g_rangeRuleN;
    for (LONG i = 0; i < n && i < RANGE_RULE_MAX; ++i)
    {
        if (strcmp(g_rangeRules[i].charId, cid) == 0 && g_rangeRules[i].customRangeStr)
            return &g_rangeRules[i];
    }
    return nullptr;
}

static Il2CppString *DetourCharDefaultRangeId(void *self, void *talentMap, void *mi)
{
    typedef Il2CppString *(*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origCharDefaultRangeId;
    Il2CppString *ret = orig ? orig(self, talentMap, mi) : nullptr;
    const CustomRangeRule *r = RangeFindMatchForCharObj(self);
    if (r && r->customRangeStr) return r->customRangeStr;
    return ret;
}

static Il2CppString *DetourCharModeRangeId(void *self, void *mode, unsigned char usage, void *mi)
{
    typedef Il2CppString *(*Fn)(void *, void *, unsigned char, void *);
    Fn orig = (Fn)g_origCharModeRangeId;
    Il2CppString *ret = orig ? orig(self, mode, usage, mi) : nullptr;
    const CustomRangeRule *r = RangeFindMatchForCharObj(self);
    if (r && r->overrideSkill && r->customRangeStr) return r->customRangeStr;
    return ret;
}

static void DetourCharAssignSkill(void *self, void *skillData, void *extBb, void *talentMap, void *mi)
{
    typedef void (*Fn)(void *, void *, void *, void *, void *);
    Fn orig = (Fn)g_origCharAssignSkill;
    if (!orig) return;

    void *useData = skillData;
    const CustomRangeRule *r = RangeFindMatchForCharObj(self);
    if (r && r->overrideSkill && r->customRangeStr && AcObjReadable(skillData) && g_mSkillDup)
    {
        Il2CppObject *dup = ir::Invoke(g_mSkillDup, skillData, nullptr);
        if (AcObjReadable(dup))
        {
            Il2CppString *ns = r->customRangeStr;
            memcpy((char *)dup + g_offSkillRangeId, &ns, sizeof(void *));
            useData = dup;
        }
    }
    orig(self, useData, extBb, talentMap, mi);
}

static int CollectCharTalents(const char *charId, CharTalentInfo *outArr, int maxN,
                              char (*outTokens)[64], int *outTokN, int maxTok,
                              char *outCharName, int charNameCap)
{
    if (outTokN) *outTokN = 0;
    if (outCharName && charNameCap > 0) outCharName[0] = 0;
    if (!charId || !charId[0]) return 0;

    void *cd = nullptr;
    if (!LookupCharData(charId, &cd))
    {
        if (outCharName && charNameCap > 0) CharNameFromCache(charId, outCharName, charNameCap);
        return 0;
    }

    if (outCharName && charNameCap > 0)
    {
        Il2CppString *ns = *(Il2CppString **)((const char *)cd + 0x10); // CharacterData.name
        CsToUtf8(ns, outCharName, charNameCap);
        if (!outCharName[0]) CharNameFromCache(charId, outCharName, charNameCap);
    }

    int count = 0;
    void *tArr = g_offCharTalents ? *(void **)((const char *)cd + g_offCharTalents) : nullptr;
    if (AcObjReadable(tArr))
    {
        const int32_t bn = *(const int32_t *)((const char *)tArr + 0x18);
        for (int32_t bi = 0; bi < bn && bi < 8; ++bi)
        {
            void *bundle = ((void **)((const char *)tArr + 0x20))[bi];
            if (!AcObjReadable(bundle)) continue;
            void *cands = *(void **)((const char *)bundle + 0x10); // TalentDataBundle.candidates
            if (!AcObjReadable(cands)) continue;
            const int32_t cn = *(const int32_t *)((const char *)cands + 0x18);
            void *best = nullptr;
            int bestScore = -1;
            bool bestHidden = true;
            for (int32_t ci = 0; ci < cn && ci < 32; ++ci)
            {
                void *td = ((void **)((const char *)cands + 0x20))[ci];
                if (!AcObjReadable(td)) continue;
                const bool hid = (*(const unsigned char *)((const char *)td + 0x50)) != 0;
                int phase = 0, lvl = 0, pot = 0;
                memcpy(&phase, (const char *)td + 0x10, 4);
                memcpy(&lvl, (const char *)td + 0x14, 4);
                memcpy(&pot, (const char *)td + 0x18, 4);
                const int score = (phase << 20) + (lvl << 8) + pot;
                if (!best || (bestHidden && !hid) || (bestHidden == hid && score >= bestScore))
                {
                    best = td;
                    bestScore = score;
                    bestHidden = hid;
                }
            }
            if (!best) continue;
            if (outArr && count < maxN)
            {
                CharTalentInfo &ti = outArr[count];
                memset(&ti, 0, sizeof(ti));
                ti.idx = bi;
                ti.talentData = best;
                CsToUtf8(*(Il2CppString **)((const char *)best + 0x20), ti.prefabKey, sizeof(ti.prefabKey));
                CsToUtf8(*(Il2CppString **)((const char *)best + 0x28), ti.name, sizeof(ti.name));
                CsToUtf8(*(Il2CppString **)((const char *)best + 0x48), ti.tokenKey, sizeof(ti.tokenKey));
                char rawD[512] = { 0 };
                CsToUtf8(*(Il2CppString **)((const char *)best + 0x30), rawD, sizeof(rawD));
                StripRichTags(rawD, ti.desc, sizeof(ti.desc));
                if (!ti.name[0]) snprintf(ti.name, sizeof(ti.name), "天赋 %d", bi + 1);
                if (outTokens && outTokN && ti.tokenKey[0])
                    AddUniqueStr64(outTokens, outTokN, maxTok, ti.tokenKey);
                ++count;
            }
            else if (outTokens && outTokN)
            {
                char tk[64] = { 0 };
                CsToUtf8(*(Il2CppString **)((const char *)best + 0x48), tk, sizeof(tk));
                if (tk[0]) AddUniqueStr64(outTokens, outTokN, maxTok, tk);
            }
        }
    }

    // 额外采集 CharacterData.displayTokenDict 中的全部召唤物（不少干员天赋生成物只列在此表而不在 TalentData.tokenKey）
    if (outTokens && outTokN && g_offCharDispTokens)
    {
        void *dict = *(void **)((const char *)cd + g_offCharDispTokens);
        if (AcObjReadable(dict))
        {
            Il2CppApi &api = ir::Api();
            Il2CppClass *dc = *(Il2CppClass **)dict;
            FieldInfo *fe = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(dc, "_entries") : nullptr;
            if (!fe && api.il2cpp_class_get_field_from_name) fe = api.il2cpp_class_get_field_from_name(dc, "entries");
            FieldInfo *fc = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(dc, "_count") : nullptr;
            if (!fc && api.il2cpp_class_get_field_from_name) fc = api.il2cpp_class_get_field_from_name(dc, "count");
            if (fe && fc)
            {
                void *entries = *(void **)((const char *)dict + api.il2cpp_field_get_offset(fe));
                const int cnt = *(const int *)((const char *)dict + api.il2cpp_field_get_offset(fc));
                if (AcObjReadable(entries) && cnt > 0 && cnt <= 64)
                {
                    const int32_t arrLen = *(const int32_t *)((const char *)entries + 0x18);
                    int stride = api.il2cpp_array_element_size ? api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 0x18;
                    if (stride < 16 || stride > 64) stride = 0x18;
                    const int lim = (cnt < arrLen) ? cnt : arrLen;
                    for (int ei = 0; ei < lim; ++ei)
                    {
                        const char *ent = (const char *)entries + 0x20 + (size_t)ei * (size_t)stride;
                        if (*(const int *)ent < 0) continue;
                        Il2CppString *tk = *(Il2CppString **)(ent + 0x08);
                        char tkUtf[64] = { 0 };
                        CsToUtf8(tk, tkUtf, sizeof(tkUtf));
                        if (tkUtf[0]) AddUniqueStr64(outTokens, outTokN, maxTok, tkUtf);
                    }
                }
            }
        }
    }
    return count;
}

static void TalentFillRuleNames(TalentRule &r)
{
    if (!r.targetName[0])
    {
        CharNameFromCache(r.targetId, r.targetName, sizeof(r.targetName));
        if (!r.targetName[0])
        {
            void *tcd = nullptr;
            if (LookupCharData(r.targetId, &tcd))
                CsToUtf8(*(Il2CppString **)((const char *)tcd + 0x10), r.targetName, sizeof(r.targetName));
        }
    }
    CharTalentInfo infos[8];
    char toks[8][64];
    int tokN = 0;
    char sname[64] = { 0 };
    const int n = CollectCharTalents(r.srcId, infos, 8, toks, &tokN, 8, sname, sizeof(sname));
    if (sname[0]) snprintf(r.srcName, sizeof(r.srcName), "%s", sname);
    else if (!r.srcName[0]) CharNameFromCache(r.srcId, r.srcName, sizeof(r.srcName));

    if (r.talentIdx < 0)
    {
        snprintf(r.talentName, sizeof(r.talentName), "全部天赋");
        r.prefabKey[0] = 0;
        if (tokN > 0) snprintf(r.tokenKey, sizeof(r.tokenKey), "%s", toks[0]);
    }
    else
    {
        bool matched = false;
        for (int i = 0; i < n; ++i)
        {
            if (infos[i].idx == r.talentIdx)
            {
                snprintf(r.talentName, sizeof(r.talentName), "%s", infos[i].name);
                snprintf(r.prefabKey, sizeof(r.prefabKey), "%s", infos[i].prefabKey);
                snprintf(r.tokenKey, sizeof(r.tokenKey), "%s", infos[i].tokenKey[0] ? infos[i].tokenKey : (tokN > 0 ? toks[0] : ""));
                matched = true;
                break;
            }
        }
        if (!matched && !r.talentName[0])
            snprintf(r.talentName, sizeof(r.talentName), "天赋 %d", r.talentIdx + 1);
    }
}

// 规则变了必须让两处缓存失效，否则「第一次指定皮肤有效、之后再改就不动」：
//   1) g_rulePortrait[ri] / g_ruleSkinObj[ri] 是在 pump 里一次性预解析的，不失效就永远用旧的
//   2) g_pmap（portraitId → 目标）按 from 字符串命中，不失效就一直返回旧目标
static void SkinInvalidateCaches();   // 定义在 g_pmap 之后

static void SkinSetRule(const char *charId, const char *skinId, bool saveNow)
{
    if (!SkinPutRule(charId, skinId)) return;
    SkinInvalidateCaches();                       // ★ 先失效，再让 pump 重新解析
    InterlockedIncrement(&g_skinRuleVer);
    SkinHashRebuild();
    InterlockedExchange(&g_skinDirty, 1);
    InterlockedExchange(&g_skinWritePasses, 4);   // 4 次写回（约 4 秒）后自动停
    if (saveNow) SkinSaveIni();
}

static int SkinRestoreChar(const char *charId);   // 定义在快照那一段之后

// 清除**单个角色**的换肤：删规则 + 还原已改对象 + 落盘。
// 其它角色的规则不受影响（全局清空还是走 ArkWebCmdSkinClear）。
static bool SkinClearOne(const char *charId, bool saveNow)
{
    if (!charId || !charId[0]) return false;
    int i = SkinFindRule(charId);
    if (i < 0)
        for (int j = 0; j < (int)g_skinRuleN; ++j)
            if (strcmp(g_skinRule[j].charId, charId) == 0) { i = j; break; }

    const int restored = SkinRestoreChar(charId);      // 先把界面上改过的还原
    if (i < 0)
    {
        if (restored)
        {
            Log("[skin] %s 没有规则，只还原了 %d 处已改对象", charId, restored);
            snprintf(g_skinStatus, sizeof(g_skinStatus), "%s 无规则，已还原 %d 处", charId, restored);
            InterlockedExchange(&g_skinWritePasses, 4);
            InterlockedIncrement(&g_skinRuleVer);
            InterlockedExchange(&g_acAppliedVer, -1);
            return true;
        }
        Log("[skin] 清除失败：%s 没有对应规则", charId);
        return false;
    }

    SkinUnpinRule(i);
    const int n = (int)g_skinRuleN;
    if (i != n - 1)
    {
        SkinUnpinRule(n - 1);
        g_skinRule[i] = g_skinRule[n - 1];
        g_skinStrPin[i] = g_skinStrPin[n - 1];         // pin 是独立数组，要一起搬
        g_skinStrPin[n - 1] = 0;
    }
    memset(&g_skinRule[n - 1], 0, sizeof(g_skinRule[0]));
    InterlockedExchange(&g_skinRuleN, n - 1);

    SkinInvalidateCaches();
    InterlockedIncrement(&g_skinRuleVer);
    SkinHashRebuild();
    InterlockedExchange(&g_skinDirty, 1);
    InterlockedExchange(&g_skinWritePasses, 4);
    InterlockedExchange(&g_acAppliedVer, -1);           // 允许重新走应用分支
    if (saveNow) SkinSaveIni();

    snprintf(g_skinStatus, sizeof(g_skinStatus), "已清除 %s（剩 %d 条规则）", charId, (int)g_skinRuleN);
    Log("[skin] 已清除单角色换肤 %s（还原 %d 处，剩 %d 条规则）", charId, restored, (int)g_skinRuleN);
    return true;
}

// skinId -> CharSkinData*（走游戏自己的表，查不到就返回 null）
// 该角色的皮肤 id 列表里是否真有这个 skinId。
// TryGetSkinListByCharId 按 charId 查（charId 一定存在），不会因为 skinId 不存在而抛，
// 是这套 API 里唯一能安全做「存在性验证」的入口。
// ContainsCharSkin 不能用来做这件事——实测它说「有」的时候 TryGetCharSkin 照样抛。
static int SkinListHas(const char *charId, const char *skinId)
{
    if (!g_mSkinList || !g_skinDb || !charId || !charId[0] || !skinId || !skinId[0]) return 0;
    Il2CppString *cid = NewStr(charId);
    if (!cid) return 0;
    void *outList = nullptr;
    void *a[2] = { cid, &outList };
    Il2CppObject *ok = ir::Invoke(g_mSkinList, g_skinDb, a);
    if (!ok || !UnboxBool(ok) || !Plausible(outList)) return 0;
    Il2CppApi &api = ir::Api();
    Il2CppClass *lc = *(Il2CppClass **)outList;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(lc, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(lc, "_size");
    if (!fi || !fs) return 0;
    void *arr = *(void **)((char *)outList + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((char *)outList + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 4096) return 0;
    for (int i = 0; i < n; ++i)
    {
        Il2CppString *s = ((Il2CppString **)((char *)arr + 0x20))[i];
        if (!Plausible(s)) continue;
        char id[128] = { 0 };
        CsToUtf8(s, id, sizeof(id));
        if (strcmp(id, skinId) == 0) return 1;
    }
    return 0;
}

// 规则表里 skinId 对应的 charId（反向查）。账号自带皮肤不在规则表里，返回 null。
static const char *RuleCharIdOfSkin(const char *skinId)
{
    const int n = (int)g_skinRuleN;
    for (int i = 0; i < n; ++i)
        if (strcmp(g_skinRule[i].skinId, skinId) == 0) return g_skinRule[i].charId;
    return nullptr;
}

// ruleOnly = true  ：只解析规则表里的皮肤（用于实际换肤，防止 TryGetCharSkin 对
//                   不在 SkinDB 里的 id 抛异常、残留后二次崩溃）
// ruleOnly = false ：不查规则表（用于「列出某个角色有哪些皮肤」——
//                   那些 id 都由 TryGetSkinListByCharId 给出来，本身一定存在）
static void *SkinResolveImpl(const char *skinId, bool ruleOnly)
{
    // ★ 每次都重新取 SkinDB 单例。
    //   SkinDB 是懒加载的 ConstTable（启动时 inst=0，之后才创建），我们缓存的实例
    //   指针会失效变成野指针。在野对象上调 TryGetCharSkin 会抛异常，异常残留导致
    //   二次崩溃——典型症状：开局正常、用一阵子之后突然 skin.resolve 闪退。
    if (g_skinDbCls)
    {
        void *fresh = ReadSingleton(g_skinDbCls);
        if (fresh) g_skinDb = fresh;
    }
    if (!g_skinDb || !g_mSkinGet || !skinId || !skinId[0]) return nullptr;
    // 缓存指针也可能已经烂掉：klass 读不出来就直接放弃，不要硬调
    if (!AcObjReadable(g_skinDb)) return nullptr;

    ArkGuardSetAction("skin.resolve");
    {
        const char *cid = RuleCharIdOfSkin(skinId);
        if (ruleOnly && !cid) return nullptr;
        if (cid && g_mSkinList && !SkinListHas(cid, skinId)) return nullptr;
    }
    Il2CppString *cs = NewStr(skinId);
    if (!cs) return nullptr;
    void *out = nullptr;
    void *a[2] = { cs, &out };
    Il2CppObject *ok = ir::Invoke(g_mSkinGet, g_skinDb, a);
    ArkGuardSetAction("skin.idle");     // 出口重置，避免崩溃时误报成 skin.resolve
    if (!ok || !UnboxBool(ok)) return nullptr;
    return out;
}

static void *SkinResolve(const char *skinId)
{
    return SkinResolveImpl(skinId, true);
}

// 列出/取名用：允许解析不在规则表里的皮肤（账号自带皮肤）。
static void *SkinResolveListed(const char *skinId)
{
    return SkinResolveImpl(skinId, false);
}

static void SkinRecordGathered(const char *skinId)
{
    if (!skinId || !skinId[0]) return;
    const unsigned long now = GetTickCount();
    if (g_gatheredLastTick && (now - g_gatheredLastTick) > 5000)
        g_gatheredSkinN = 0;
    g_gatheredLastTick = now;
    for (int i = 0; i < g_gatheredSkinN; ++i)
        if (strcmp(g_gatheredSkins[i], skinId) == 0) return;
    if (g_gatheredSkinN < SKIN_GATHERED_MAX)
    {
        snprintf(g_gatheredSkins[g_gatheredSkinN], sizeof(g_gatheredSkins[0]), "%s", skinId);
        ++g_gatheredSkinN;
    }
}

static bool SkinWasGathered(const char *skinId)
{
    if (!skinId || !skinId[0]) return false;
    for (int i = 0; i < g_gatheredSkinN; ++i)
        if (strcmp(g_gatheredSkins[i], skinId) == 0) return true;
    return false;
}

static bool SkinTmplCompatible(const SkinRule *r, const char *wantCharId, const char *wantTmplId)
{
    if (!r) return false;
    if (r->skinCharId[0] && wantCharId && wantCharId[0] && strcmp(r->skinCharId, wantCharId) != 0)
        return false;
    // 升变干员（如阿米娅 术师/近卫/医疗）共用 char_002_amiya，tmplId 不同绝不能混穿皮肤，
    // 否则 GatherSkin 按 skin.tmplId 预加载，_PreprocessSkin 按 entity.tmplId 查找导致资源缺失/协程卡死
    if (r->tmplId[0] && wantTmplId && wantTmplId[0] && strcmp(r->tmplId, wantTmplId) != 0)
        return false;
    return true;
}

// 缓存并 GC-pin 规则对应的 CharSkinData，避免卫戍高频 hook 中反复 ir::Invoke / 分配托管对象
static void *SkinResolveRuleCached(int ri)
{
    if (ri < 0 || ri >= SKIN_RULE_MAX) return nullptr;
    SkinRule *r = &g_skinRule[ri];
    if (r->checked < 0) return nullptr;
    if (r->checked > 0 && g_ruleSkinObj[ri] && AcObjReadable(g_ruleSkinObj[ri]))
        return g_ruleSkinObj[ri];

    if (!g_skinDb && g_skinDbCls) g_skinDb = ReadSingleton(g_skinDbCls);
    void *sk = SkinResolve(r->skinId);
    if (!sk || !AcObjReadable(sk))
    {
        if (g_skinDb && AcObjReadable(g_skinDb))
        {
            r->checked = -1;
            Log("[skin] %s 的皮肤 %s 在 SkinDB 里无效，忽略", r->charId, r->skinId);
        }
        return nullptr;
    }

    if (g_ruleSkinPin[ri]) { ArkGcUnpin(g_ruleSkinPin[ri]); g_ruleSkinPin[ri] = 0; }
    g_ruleSkinObj[ri] = sk;
    g_ruleSkinPin[ri] = ArkGcPin((Il2CppObject *)sk);

    // 缓存模板/归属/立绘/BattleSkin 元信息
    r->tmplId[0] = 0;
    r->skinCharId[0] = 0;
    if (Plausible(*(void **)((const char *)sk + g_offSkinTmpl)))
        CsToUtf8(*(Il2CppString **)((const char *)sk + g_offSkinTmpl), r->tmplId, sizeof(r->tmplId));
    if (Plausible(*(void **)((const char *)sk + 0x18)))
        CsToUtf8(*(Il2CppString **)((const char *)sk + 0x18), r->skinCharId, sizeof(r->skinCharId));
    Il2CppString *rp = *(Il2CppString **)((const char *)sk + 0x58);
    if (Plausible(rp)) g_rulePortrait[ri] = rp;

    // CharSkinData.m_battleSkin (+0x80): bool overwritePrefab (+0x80), string skinOrPrefabId (+0x88)
    const unsigned char ow = *(const unsigned char *)((const char *)sk + 0x80);
    Il2CppString *sp = *(Il2CppString **)((const char *)sk + 0x88);
    char spBuf[96] = { 0 };
    if (Plausible(sp)) CsToUtf8(sp, spBuf, sizeof(spBuf));
    r->overwritePrefab = ow ? 1 : 0;
    r->battleSkinValid = (spBuf[0] != 0) ? 1 : 0;
    r->skinOrPrefabStr = r->battleSkinValid ? sp : nullptr;
    r->checked = 1;
    return sk;
}

// 规则皮肤的 portraitId 预解析。
// ★ 只能在游戏线程 pump 里调用。
//   绝不能在 DetourLoadCharPortrait 里直接调 SkinResolve：那是 UI 热路径，
//   一遇到查不到的 id，TryGetCharSkin 就会抛托管异常，异常穿过 native 边界
//   直接把游戏带走（实测 0xE06D7363，最近动作 skin.resolve）。
static int SkinPreloadPortraits(int budget)
{
    if (!g_skinDb && g_skinDbCls) g_skinDb = ReadSingleton(g_skinDbCls);
    if (!g_skinDb) return 0;
    int done = 0;
    const int n = (int)g_skinRuleN;
    for (int i = 0; i < n && done < budget; ++i)
    {
        if (g_rulePortrait[i]) continue;
        ++done;
        const char *sid = g_skinRule[i].skinId;
        if (strncmp(sid, "char_", 5) != 0) { g_rulePortrait[i] = (Il2CppString *)-1; continue; }
        void *sk = SkinResolve(sid);          // 这里已在游戏线程，且 sid 来自 ini，受控
        // 查不到就永久跳过（标记 -1）：否则每帧重试同一条无效 id，
        // 在“作战转准备期”那种高调用密度下必然反复撞异常。
        if (!sk) { g_rulePortrait[i] = (Il2CppString *)-1; continue; }
        Il2CppString *rp = *(Il2CppString **)((char *)sk + 0x58);   // CharSkinData.m_portraitId
        g_rulePortrait[i] = Plausible(rp) ? rp : (Il2CppString *)-1;
        // 顺便把 CharSkinData 本体存下来（小图/头像那条路要用），并 pin 住
        if (!g_ruleSkinObj[i])
        {
            g_ruleSkinObj[i] = sk;
            g_ruleSkinPin[i] = ArkGcPin((Il2CppObject *)sk);
        }
    }
    return done;
}

static void SkinTextOf(void *obj, size_t off, char *dst, int cap){
    dst[0] = 0;
    if (!Plausible(obj)) return;
    Il2CppString *str = *(Il2CppString **)((const char *)obj + off);
    if (!Plausible(str)) return;      // 字段不是字符串（偏移写错 / 对象类型不对）就别硬读
    CsToUtf8(str, dst, cap);
}

// 给一个 BattleCharacterData 套规则。返回是否真的改了
static int SkinApplyToData(void *bcd, const char *why)
{
    if (!AcObjReadable(bcd)) return 0;
    // 召唤物（isToken @ +0x90）不套干员皮肤规则，召唤物皮肤由 BattleDataConverter 通过主干员的 tokenSkinMap 生成
    if (*(const unsigned char *)((const char *)bcd + 0x90) != 0) return 0;
    char charId[48];
    SkinTextOf(bcd, g_offBcdCharId, charId, sizeof(charId));
    if (strncmp(charId, "char_", 5) != 0) return 0;
    const int ri = SkinFindRule(charId);
    if (ri < 0) return 0;

    void *oldSkin = *(void **)((const char *)bcd + g_offBcdSkin);
    char oldId[96];
    SkinTextOf(oldSkin, 0x10, oldId, sizeof(oldId));

    void *ns = SkinResolveRuleCached(ri);
    if (!ns) return 0;
    SkinRule *r = &g_skinRule[ri];
    if (!r->battleSkinValid) return 0;

    char bcdTmpl[64] = { 0 };
    SkinTextOf(bcd, 0x20, bcdTmpl, sizeof(bcdTmpl)); // BattleEntityData.tmplId (+0x20)
    if (!SkinTmplCompatible(r, charId, bcdTmpl)) return 0;
    if (ns == oldSkin) return 0;

    // 同步 prefabKey (+0x50)：overwritePrefab=true 的皮肤在 GatherSkin 里会被跳过，
    // 必须像 BattleDataConverter._ConvertInternal (0xB38C48) 那样改写 bcd.prefabKey = skinOrPrefabId，
    // 反之从 overwritePrefab=true 切回普通皮肤时需还原 prefabKey，否则资源预加载/生成错配导致卫戍卡转阶段
    const bool oldOw = AcObjReadable(oldSkin) && (*(const unsigned char *)((const char *)oldSkin + 0x80) != 0);
    if (r->overwritePrefab && Plausible(r->skinOrPrefabStr))
    {
        *(void **)((char *)bcd + g_offBcdPrefab) = r->skinOrPrefabStr;
    }
    else if (oldOw && !r->overwritePrefab)
    {
        Il2CppString *baseKey = *(Il2CppString **)((const char *)bcd + 0x20); // tmplId
        if (!Plausible(baseKey)) baseKey = *(Il2CppString **)((const char *)bcd + g_offBcdCharId);
        if (Plausible(baseKey)) *(void **)((char *)bcd + g_offBcdPrefab) = baseKey;
    }

    *(void **)((const char *)bcd + g_offBcdSkin) = ns;

    char prefab[96];
    SkinTextOf(bcd, g_offBcdPrefab, prefab, sizeof(prefab));
    Log("[skin] %s  %s -> %s  (%s)  prefabKey=%s overwrite=%d", charId,
        oldId[0] ? oldId : "(空)", r->skinId, why,
        prefab[0] ? prefab : "(空)", r->overwritePrefab);
    return 1;
}

// ---------------------------------------------------------------
// 小图 / 头像
//
// 实测：大图（立绘）换肤全部正常，只有商店卡片那种「小头像」不刷新。
// dump 核实，小图走的是另一个类：
//   class Torappu.Battle.ArtCollection : SingletonMonoBehaviour
//       public Sprite GetAvatar(BattleCharacterData data)   RVA 0x67FC40
//       public Sprite GetAvatar(string avatarId)            RVA 0x67FDC0
// 它按 data 里的 skinData 取头像资源，所以只要在调用期间把 skinData 临时换成
// 规则对应的 CharSkinData，返回的就是新皮肤的小图；调用完立刻还原，不留副作用。
// ---------------------------------------------------------------
static MethodInfo *g_mArtGetAvatarData = nullptr;
static void *g_origGetAvatarData = nullptr;

static void *DetourGetAvatarData(void *self, void *bcd)
{
    typedef void *(*Fn)(void *, void *);
    Fn orig = (Fn)g_origGetAvatarData;
    if (!orig) return nullptr;
    if (!g_skinOn || g_skinRuleN <= 0 || !Plausible(bcd)) return orig(self, bcd);

    char charId[48] = { 0 };
    SkinTextOf(bcd, g_offBcdCharId, charId, sizeof(charId));
    if (strncmp(charId, "char_", 5) != 0) return orig(self, bcd);
    const int ri = SkinFindRule(charId);
    if (ri < 0 || ri >= SKIN_RULE_MAX) return orig(self, bcd);

    void *want = g_ruleSkinObj[ri];               // 预解析时存下的 CharSkinData
    if (!Plausible(want)) return orig(self, bcd); // 还没预解析完就先按原样

    void *old = *(void **)((const char *)bcd + g_offBcdSkin);
    if (old == want) return orig(self, bcd);

    *(void **)((const char *)bcd + g_offBcdSkin) = want;
    void *ret = orig(self, bcd);
    *(void **)((const char *)bcd + g_offBcdSkin) = old;   // ★ 必须还原

    static int s_n = 0;
    if (s_n < 10) { ++s_n; Log("[skin] 小图替换 %s（GetAvatar）", charId); }
    return ret;
}

// 遍历 List<BattlePlayerData> → characters[] → 每个 BattleCharacterData
static int SkinApplyToList(void *listObj, const char *why)
{
    Il2CppApi &api = ir::Api();
    if (!Plausible(listObj) || !api.il2cpp_class_get_field_from_name) return 0;
    Il2CppClass *kl = *(Il2CppClass **)listObj;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) { Log("[skin] 拿不到列表结构（why=%s）", why); return 0; }
    void *arr = *(void **)((const char *)listObj + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)listObj + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 8) { Log("[skin] 玩家数据列表异常 n=%d（%s）", n, why); return 0; }

    int hit = 0;
    for (int i = 0; i < n; ++i)
    {
        void *pd = ((void **)((const char *)arr + 0x20))[i];
        if (!Plausible(pd)) continue;
        void *chars = *(void **)((const char *)pd + 0x18);   // BattlePlayerData.characters
        if (!Plausible(chars)) continue;
        const int cn = *(const int *)((const char *)chars + 0x18);
        if (cn <= 0 || cn > 32) continue;
        for (int j = 0; j < cn; ++j)
        {
            void *bcd = ((void **)((const char *)chars + 0x20))[j];
            hit += SkinApplyToData(bcd, why);
        }
    }
    if (hit) Log("[skin] 本轮替换 %d 个（%s）", hit, why);
    return hit;
}

static int SkinApplyController(void *bc, const char *why)
{
    if (!Plausible(bc) || !g_offPlayerList) return 0;
    void *list = *(void **)((const char *)bc + g_offPlayerList);
    if (!Plausible(list)) { Log("[skin] %s：m_playerDataList 还是空（+0x%zx）", why, g_offPlayerList); return 0; }
    return SkinApplyToList(list, why);
}

// 该角色的全部皮肤 id（走 SkinDB，含付费与限定）
static int SkinListOf(const char *charId, char ids[][96], char names[][64], int cap)
{
    Il2CppApi &api = ir::Api();
    if (!g_skinDb || !g_mSkinList || !charId || !charId[0]) return 0;
    Il2CppString *cs = NewStr(charId);
    if (!cs) return 0;
    void *lst = nullptr;
    void *a[2] = { cs, &lst };
    Il2CppObject *ok = ir::Invoke(g_mSkinList, g_skinDb, a);
    if (!ok || !UnboxBool(ok) || !Plausible(lst)) return 0;

    Il2CppClass *kl = *(Il2CppClass **)lst;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) return 0;
    void *arr = *(void **)((const char *)lst + api.il2cpp_field_get_offset(fi));
    int n = *(const int *)((const char *)lst + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0) return 0;
    if (n > cap) n = cap;

    int got = 0;
    for (int i = 0; i < n; ++i)
    {
        Il2CppString *sid = ((Il2CppString **)((const char *)arr + 0x20))[i];
        if (!sid) continue;
        CsToUtf8(sid, ids[got], 96);
        names[got][0] = 0;
        void *sk = SkinResolveListed(ids[got]);   // 账号皮肤也要取到名字
        if (Plausible(sk))
        {
            void *ds = *(void **)((const char *)sk + 0xB0);   // CharSkinData.displaySkin
            if (Plausible(ds)) SkinTextOf(ds, 0x10, names[got], 64);   // DisplaySkin.skinName
        }
        if (!names[got][0]) snprintf(names[got], 64, "%s", ids[got]);
        ++got;
    }
    return got;
}

static volatile LONG g_skinLatestOffInit = 0;
static size_t g_offSkDisp     = 0xB0;
static size_t g_offSkDynId    = 0x38;
static size_t g_offDsSort     = 0x80;
static size_t g_offDsGetTime  = 0x90;
static size_t g_offDsOnYear   = 0x98;
static size_t g_offDsOnPeriod = 0x9C;

static void SkinEnsureLatestOffsets(void *sk, void *ds)
{
    if (InterlockedCompareExchange(&g_skinLatestOffInit, 1, 0) != 0) return;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_field_get_offset) return;
    Il2CppClass *own = nullptr;
    if (AcObjReadable(sk))
    {
        Il2CppClass *ks = *(Il2CppClass **)sk;
        if (FieldInfo *f = ArkReflectFindField(ks, "displaySkin", &own))   g_offSkDisp  = api.il2cpp_field_get_offset(f);
        if (FieldInfo *f = ArkReflectFindField(ks, "m_dynIllustId", &own)) g_offSkDynId = api.il2cpp_field_get_offset(f);
    }
    if (AcObjReadable(ds))
    {
        Il2CppClass *kd = *(Il2CppClass **)ds;
        if (FieldInfo *f = ArkReflectFindField(kd, "sortId", &own))   g_offDsSort     = api.il2cpp_field_get_offset(f);
        if (FieldInfo *f = ArkReflectFindField(kd, "getTime", &own))  g_offDsGetTime  = api.il2cpp_field_get_offset(f);
        if (FieldInfo *f = ArkReflectFindField(kd, "onYear", &own))   g_offDsOnYear   = api.il2cpp_field_get_offset(f);
        if (FieldInfo *f = ArkReflectFindField(kd, "onPeriod", &own)) g_offDsOnPeriod = api.il2cpp_field_get_offset(f);
    }
    Log("[skin] 最新排序偏移 disp=0x%zx dyn=0x%zx getTime=0x%zx year=0x%zx period=0x%zx sort=0x%zx",
        g_offSkDisp, g_offSkDynId, g_offDsGetTime, g_offDsOnYear, g_offDsOnPeriod, g_offDsSort);
}

// 按真实实装时间选最新皮肤：isCustom('@') > getTime > onYear > onPeriod > hasDyn > sortId
static bool SkinLatestOf(const char *charId, char *outId, int cap,
                         long long *outGt = nullptr, int *outYr = nullptr, int *outPd = nullptr, int *outSort = nullptr)
{
    static char ids[64][96];
    static char names[64][64];
    const int n = SkinListOf(charId, ids, names, 64);
    if (n <= 0) return false;

    int best = -1;
    int bestCustom = -1, bestYear = -1, bestPeriod = -1, bestDyn = -1, bestSort = -2147483647;
    long long bestGt = -1;

    Il2CppApi &api = ir::Api();
    for (int i = 0; i < n; ++i)
    {
        const int isCustom = (strchr(ids[i], '@') != nullptr) ? 1 : 0;
        long long gt = 0;
        int yr = 0, pd = 0, hasDyn = 0, sort = 0;

        void *sk = SkinResolveListed(ids[i]);
        if (AcObjReadable(sk))
        {
            void *ds = *(void **)((const char *)sk + g_offSkDisp);
            if (!g_skinLatestOffInit && AcObjReadable(ds)) SkinEnsureLatestOffsets(sk, ds);
            ds = *(void **)((const char *)sk + g_offSkDisp);
            if (AcObjReadable(ds))
            {
                memcpy(&sort, (const char *)ds + g_offDsSort, 4);
                memcpy(&gt,   (const char *)ds + g_offDsGetTime, 8);
                memcpy(&yr,   (const char *)ds + g_offDsOnYear, 4);
                memcpy(&pd,   (const char *)ds + g_offDsOnPeriod, 4);
                if (gt < 0) gt = 0;
                if (yr < 0) yr = 0;
                if (pd < 0) pd = 0;
            }
            Il2CppString *dynStr = *(Il2CppString **)((const char *)sk + g_offSkDynId);
            if (AcObjReadable(dynStr) && api.il2cpp_string_length && api.il2cpp_string_length(dynStr) > 0)
                hasDyn = 1;
        }

        bool better = (best < 0);
        if (!better && isCustom != bestCustom) better = isCustom > bestCustom;
        else if (!better && gt != bestGt)      better = gt > bestGt;
        else if (!better && yr != bestYear)    better = yr > bestYear;
        else if (!better && pd != bestPeriod)  better = pd > bestPeriod;
        else if (!better && hasDyn != bestDyn) better = hasDyn > bestDyn;
        else if (!better && sort != bestSort)  better = sort > bestSort;

        if (better)
        {
            best = i;
            bestCustom = isCustom; bestGt = gt; bestYear = yr; bestPeriod = pd; bestDyn = hasDyn; bestSort = sort;
        }
    }
    if (best < 0) return false;
    snprintf(outId, cap, "%s", ids[best]);
    if (outGt)   *outGt   = bestGt;
    if (outYr)   *outYr   = bestYear;
    if (outPd)   *outPd   = bestPeriod;
    if (outSort) *outSort = bestSort;
    return true;
}

static void DoListSkins()
{
    if (!g_skinDb)
    {
        if (g_skinDbCls) g_skinDb = ReadSingleton(g_skinDbCls);
        if (!g_skinDb) { Log("[skin] SkinDB 还没就绪"); return; }
    }
    static char ids[64][96];
    static char names[64][64];
    const int n = SkinListOf(g_skinChar, ids, names, 64);
    for (int i = 0; i < n; ++i)
    {
        snprintf(g_skinIds[i], 96, "%s", ids[i]);
        snprintf(g_skinNames[i], 64, "%s", names[i]);
    }
    InterlockedExchange(&g_skinIdsN, n);
    if (g_skinPick >= n) g_skinPick = 0;
    Log("[skin] %s 共 %d 款皮肤", g_skinChar, n);
    snprintf(g_skinStatus, sizeof(g_skinStatus), "%s 有 %d 款皮肤", g_skinChar, n);
}

static void DoSkinApplyPick()
{
    if (g_skinIdsN <= 0 || g_skinPick < 0 || g_skinPick >= g_skinIdsN) return;
    SkinSetRule(g_skinChar, g_skinIds[g_skinPick], true);
    snprintf(g_skinStatus, sizeof(g_skinStatus), "%s -> %s", g_skinChar, g_skinIds[g_skinPick]);
}

// 导出全部皮肤清单：charId \t skinId \t 皮肤名（供人工/脚本检索“某皮肤名对应哪个 charId”）
static void DoDumpSkinIds()
{
    if (g_allCharN <= 0 || !g_skinDb) { Log("[skin] 导出清单跳过：全角色或 SkinDB 未就绪"); return; }
    wchar_t path[MAX_PATH];
    if (!ArkPathW(path, MAX_PATH, L"skin_ids.txt")) return;
    FILE *f = _wfopen(path, L"wt");
    if (!f) { Log("[skin] 写不了 skin_ids.txt"); return; }
    static char ids[32][96];
    static char names[32][64];
    int lines = 0;
    for (LONG i = 0; i < g_allCharN; ++i)
    {
        const int n = SkinListOf(g_allCharId[i], ids, names, 32);
        for (int j = 0; j < n; ++j) { fprintf(f, "%s\t%s\t%s\r\n", g_allCharId[i], ids[j], names[j]); ++lines; }
    }
    fclose(f);
    Log("[skin] 皮肤清单已导出：%d 行 -> skin_ids.txt", lines);
}

// 一键：全角色 → 各自最新皮肤（不用一个个挑）
static void DoLoadAllChars();

static void DoSkinLatestAll()
{
    if (g_allCharN <= 0) DoLoadAllChars();
    if (g_allCharN <= 0) { Log("[skin] 全角色列表为空，无法一键"); return; }
    const LONG total = g_allCharN;
    int got = 0, miss = 0, sampleLogged = 0;
    for (LONG i = 0; i < total; ++i)
    {
        char sid[96] = { 0 };
        long long gt = 0;
        int yr = 0, pd = 0, sort = 0;
        if (!SkinLatestOf(g_allCharId[i], sid, sizeof(sid), &gt, &yr, &pd, &sort)) { ++miss; continue; }
        SkinSetRule(g_allCharId[i], sid, false);
        ++got;
        if (sampleLogged < 5 && strchr(sid, '@'))
        {
            Log("[skin] 一键样例 %s -> %s (getTime=%lld onYear=%d onPeriod=%d sort=%d)",
                g_allCharId[i], sid, gt, yr, pd, sort);
            ++sampleLogged;
        }
        if ((i % 200) == 0) Log("[skin] 一键进度 %d/%d（已定 %d）", (int)i, (int)total, got);
    }
    SkinHashRebuild();
    InterlockedExchange(&g_skinOn, 1);   // 生成完整表就该启用；否则会把 enable=0 写回去，下次进来自己关掉
    SkinSaveIni();
    Log("[skin] 一键完成：%d 个角色有皮肤，%d 个没有", got, miss);
    snprintf(g_skinStatus, sizeof(g_skinStatus), "一键完成：%d 个角色 → 最新皮肤（%d 个无皮肤）", got, miss);
}

static Il2CppObject *DetourGatherSkin(void *self, void *skin)
{
    typedef Il2CppObject *(*Fn)(void *, void *);
    if (Plausible(skin))
    {
        char id[96];
        SkinTextOf(skin, 0x10, id, sizeof(id));
        if (id[0]) SkinRecordGathered(id);
        Log("[skin] GatherSkin 预加载 %s", id[0] ? id : "(空)");
    }
    Fn orig = (Fn)g_origGatherSkin;
    return orig ? orig(self, skin) : nullptr;
}

// skinId 字符串钉住复用：GetSkinId 在 UI 里每帧被调很多次，不能每次都 new + 泄漏
static Il2CppString *SkinStrFor(int ri)
{
    if (ri < 0 || ri >= SKIN_RULE_MAX) return nullptr;
    if (g_skinStrPin[ri])
        return (Il2CppString *)ArkGcTarget(g_skinStrPin[ri]);
    Il2CppString *s = NewStr(g_skinRule[ri].skinId);
    if (!s) return nullptr;
    g_skinStrPin[ri] = ArkGcPin((Il2CppObject *)s);
    return s;
}

static void SkinUnpinRule(int ri)
{
    if (ri >= 0 && ri < SKIN_RULE_MAX && g_skinStrPin[ri])
    {
        ArkGcUnpin(g_skinStrPin[ri]);
        g_skinStrPin[ri] = 0;
    }
}

// 局外换肤的主钩子：整个游戏问「这个角色穿哪件皮肤」都经过这里
// ---- 自动皮肤表：记录「账号自己装备的皮肤」（没写进 skin.ini 的干员用它）----
//     卫戍棋盘/小卡片不认账号皮肤，所以必须由我们补。
#define AUTO_SKIN_MAX 256
static struct { char charId[48]; char skinId[96]; } g_autoSkin[AUTO_SKIN_MAX];
static volatile LONG g_autoSkinN = 0;

static void SkinAutoRemember(const char *charId, Il2CppString *skinIdStr)
{
    if (!charId || !charId[0] || !skinIdStr) return;
    char sid[96] = { 0 };
    CsToUtf8(skinIdStr, sid, sizeof(sid));
    if (!sid[0] || strncmp(sid, "char_", 5) != 0) return;
    const int n = (int)g_autoSkinN;
    for (int i = 0; i < n; ++i)
        if (strcmp(g_autoSkin[i].charId, charId) == 0)
        {
            if (strcmp(g_autoSkin[i].skinId, sid) != 0)
                snprintf(g_autoSkin[i].skinId, sizeof(g_autoSkin[i].skinId), "%s", sid);
            return;
        }
    if (n >= AUTO_SKIN_MAX) return;
    snprintf(g_autoSkin[n].charId, sizeof(g_autoSkin[n].charId), "%s", charId);
    snprintf(g_autoSkin[n].skinId, sizeof(g_autoSkin[n].skinId), "%s", sid);
    InterlockedIncrement(&g_autoSkinN);
}

static bool SkinAutoStrPut(const char *charId, const char *skinId);
static const char *SkinAutoFind(const char *charId)
{
    if (!charId || !charId[0]) return nullptr;
    const int n = (int)g_autoSkinN;
    for (int i = 0; i < n; ++i)
        if (strcmp(g_autoSkin[i].charId, charId) == 0) return g_autoSkin[i].skinId;
    return nullptr;
}

// 探针：记录各个 UI 皮肤入口实际被谁调用（限前 12 次），用于定位“大图/卡片”各走哪条
static void SkinProbeLog(const char *tag, const char *charId)
{
    static int s_n = 0;
    if (s_n >= 12) return;
    ++s_n;
    Log("[skin] %s 被调用 charId=%s", tag, charId && charId[0] ? charId : "(空)");
}

// 探针：ResourceManager.LoadAsync(string, Action) —— 把 UI 请求的立绘路径打出来
static void *g_origLoadAsyncCb = nullptr;

static void *DetourLoadAsyncCb(void *self, Il2CppString *path, void *cb)
{
    typedef void *(*Fn)(void *, Il2CppString *, void *);
    Fn orig = (Fn)g_origLoadAsyncCb;
    if (path)
    {
        char p[192] = { 0 };
        CsToUtf8(path, p, sizeof(p));
        if (p[0] && strstr(p, "char"))
        {
            static int s_n = 0;
            if (s_n < 30) { ++s_n; Log("[skin] LoadAsync 路径 %s", p); }
        }
    }
    return orig ? orig(self, path, cb) : nullptr;
}

static Il2CppString *DetourGetSkinId(void *self, Il2CppString *tmplId)
{
    typedef Il2CppString *(*Fn)(void *, Il2CppString *);
    // 注意：这里**不再**做批量预解析（SkinPreloadPortraits）。
    // 实测批量调 TryGetCharSkin 会抛托管异常（0xE06D7363 / skin.resolve）
    // 并穿透 native 边界把游戏带走。portraitId 改为在本函数下面
    // 「每条规则首次解析」那段里顺手取，复用已经跑过上万次的稳健路径。
    if (g_skinOn && g_skinRuleN > 0 && Plausible(self) && g_pcCls &&
        *(void **)self != (void *)g_pcCls)
    {
        static int s_klassLogged = 0;
        if (!s_klassLogged)
        {
            s_klassLogged = 1;
            char nm[64] = { 0 };
            if (ir::Api().il2cpp_class_get_name) snprintf(nm, sizeof(nm), "%s", ir::Api().il2cpp_class_get_name(*(Il2CppClass **)self));
            Log("[skin] GetSkinId 的 self 不是 PlayerCharacter（实际 %s），这次放行", nm[0] ? nm : "?");
        }
    }
    if (g_skinOn && g_skinRuleN > 0 && Plausible(self) &&
        (!g_pcCls || *(void **)self == (void *)g_pcCls))
    {
        char charId[48];
        SkinTextOf(self, g_offPcCharId, charId, sizeof(charId));
        SkinProbeLog("PlayerCharacter.GetSkinId", charId);
        const int ri = SkinFindRule(charId);
        if (ri >= 0)
        {
            // 皮肤的 tmplId 首次用到时解析一次并缓存：GetSkinId 是热路径，不能每次 runtime_invoke
            SkinRule *r = &g_skinRule[ri];
            if (!r->checked)
                SkinResolveRuleCached(ri);
            if (r->checked > 0)
            {
                // 异格/升变（如阿米娅 术师/近卫/医疗）：皮肤 tmplId 若与请求的 wantTmpl 均非空且不同，绝不能混穿
                char wantTmpl[64] = { 0 };
                CsToUtf8(tmplId, wantTmpl, sizeof(wantTmpl));
                if (SkinTmplCompatible(r, charId, wantTmpl))
                {
                    Il2CppString *cached = SkinStrFor(ri);
                    if (cached)
                    {
                        if (!r->logged)
                        {
                            r->logged = 1;
                            Log("[skin] 命中 %s -> %s（tmpl=%s 皮肤tmpl=%s 皮肤char=%s）", charId, r->skinId,
                                wantTmpl[0] ? wantTmpl : "(空)",
                                r->tmplId[0] ? r->tmplId : "(空)",
                                r->skinCharId[0] ? r->skinCharId : "(空)");
                        }
                        return cached;
                    }
                }
                else if (!r->logged)
                {
                    r->logged = 1;
                    Log("[skin] 跳过 %s：皮肤 tmpl=%s char=%s，游戏请求 tmpl=%s", charId,
                        r->tmplId[0] ? r->tmplId : "(空)",
                        r->skinCharId[0] ? r->skinCharId : "(空)",
                        wantTmpl[0] ? wantTmpl : "(空)");
                }
            }
        }
    }
    Fn orig = (Fn)g_origGetSkinId;
    Il2CppString *base = orig ? orig(self, tmplId) : tmplId;
    // ★ 没有规则时，把「账号自己装备的皮肤」记下来：
    //   卫戍棋盘/小卡片不认账号皮肤，后面就用这张表补上。
    if (g_skinOn && Plausible(self) && base && (!g_pcCls || *(void **)self == (void *)g_pcCls))
    {
        char cid[48] = { 0 };
        SkinTextOf(self, g_offPcCharId, cid, sizeof(cid));
        if (cid[0] && SkinFindRule(cid) < 0) SkinAutoRemember(cid, base);
    }
    return base;
}

// SharedCharData.GetSkinId()：异格/助战/局内数据走这条路，和 PlayerCharacter 那条并行
static Il2CppString *DetourSharedSkinId(void *self)
{
    typedef Il2CppString *(*Fn)(void *);
    if (g_skinOn && g_skinRuleN > 0 && Plausible(self) &&
        (!g_sharedCls || *(void **)self == (void *)g_sharedCls))
    {
        char charId[48];
        SkinTextOf(self, g_offSharedCharId, charId, sizeof(charId));
        const int ri = SkinFindRule(charId);
        if (ri >= 0)
        {
            // ★ 之前这里要求 checked > 0，但 checked 只在 PlayerCharacter 那条链里被置过。
            //   小卡片走的是 SharedCharData，规则没被“检查”过就落到 orig → 显示原皮。
            //   这里改成按需解析一次。
            SkinRule *r = &g_skinRule[ri];
            if (r->checked == 0)
                SkinResolveRuleCached(ri);
            if (r->checked > 0)
            {
                Il2CppString *cached = SkinStrFor(ri);
                if (cached)
                {
                    SkinProbeLog("SharedCharData.GetSkinId", charId);
                    return cached;
                }
            }
        }
    }
    Fn orig = (Fn)g_origSharedSkin;
    return orig ? orig(self) : nullptr;
}

// ================================================================
// 卫戍协议「准备期」小卡片的皮肤（这才是「大图是皮肤、小图是原皮」的正解）
//
// 依据：AutoChessDeployCharChessCardView._RenderCharCardInfo   RVA 0x28710A0
// 反汇编实测链路（不是推测）：
//   charId  = vm.charQuery.charId            ; CharQuery 内嵌于 vm+0x28，charId 相对偏移 0
//   skinId  = vm.get_skinId()                ; 0x28585E0，字段 <skinId> 在 vm+0x90
//   uiSkin  = CharUISkinStruct(charId, skinId, showSpDynIllust)   ; .ctor 0x2689960
//   id      = uiSkin.GetPortraitId()         ; 0x26894B0
//   sprite  = CharUISkinStruct.LoadCharPortrait(id)               ; 0x26955D0
//   _imgPortrait(+0x90).SetSprite(sprite)    ; UIAtlasImage.SetSprite 0x1437040
//
// 结论：小卡片只认 vm.get_skinId()。之前改 ChessSquad.skinData / SquadSlot.skinId
//       全都到不了这里，所以卡片一直是原皮。让这个 getter 返回规则皮肤即可。
// ================================================================
static Il2CppString *DetourCardSkinId(void *self)
{
    typedef Il2CppString *(*Fn)(void *);
    Fn orig = (Fn)g_origCardSkinId;
    Il2CppString *ret = orig ? orig(self) : nullptr;
    if (!g_skinOn || g_skinRuleN <= 0 || !Plausible(self)) return ret;

    char charId[64] = { 0 };
    SkinTextOf(self, g_offCardCharQuery, charId, sizeof(charId));
    if (strncmp(charId, "char_", 5) != 0) return ret;

    const int ri = SkinFindRule(charId);
    if (ri < 0) return ret;
    Il2CppString *want = SkinStrFor(ri);
    if (!want || want == ret) return ret;

    static int s_dbg = 0;
    if (s_dbg < 10)
    {
        ++s_dbg;
        char old[96] = { 0 };
        if (Plausible(ret)) CsToUtf8(ret, old, sizeof(old));
        // 规则里的皮肤必须在游戏 SkinDB 里查得到，否则 CharUISkinStruct 构造失败 →
        // 卡片会回退成游戏默认皮肤，看起来就像「换了没反应」。这里提前说清楚。
        const int have = (SkinResolve(g_skinRule[ri].skinId) != nullptr) ? 1 : 0;
        Log("[skin] 卡片皮肤 %s  %s -> %s  (SkinDB=%s)", charId,
            old[0] ? old : "(空)", g_skinRule[ri].skinId, have ? "有" : "查无此皮肤/未下载");
    }
    return want;
}

// ================================================================
// 通用角色卡模型：Torappu.UI.BasicCharInfoModel
//
// 这是「准备期小图」真正的总闸。实测汇编（RVA 已核对）：
//   BasicCharInfoModel.get_portraitId()   0x1477900
//       → get_skinStruct()                0x1477D70
//       → CharUISkinStruct.GetPortraitId() 0x26894B0
//   卡片再把 portraitId 交给 LoadCharPortrait / LoadCharAvatarBySkin 出图。
//
// 因此只要让 get_skinStruct 返回的结构体里 skinId(相对偏移 0x8) 是规则皮肤，
// 小卡片就必然换成该皮肤——不依赖任何拥有校验、不依赖 ChessSquad。
// 顺带钩 get_skinId()，覆盖直接读 id 的调用点。
// ================================================================
static Il2CppString *DetourBasicSkinId(void *self)
{
    typedef Il2CppString *(*Fn)(void *);
    Fn orig = (Fn)g_origBasicSkinId;
    Il2CppString *ret = orig ? orig(self) : nullptr;
    if (!g_skinOn || g_skinRuleN <= 0 || !Plausible(self)) return ret;

    char charId[64] = { 0 };
    SkinTextOf(self, g_offBasicCharId, charId, sizeof(charId));
    if (strncmp(charId, "char_", 5) != 0) return ret;

    const int ri = SkinFindRule(charId);
    // 盯三个实测样本：卡片 id 读取路径到底有没有被走到
    if (!strcmp(charId, "char_4133_logos") || !strcmp(charId, "char_367_swllow") ||
        !strcmp(charId, "char_499_kaitou"))
    {
        static int s_w = 0;
        if (s_w < 12)
        {
            ++s_w;
            char old[96] = { 0 };
            if (Plausible(ret)) CsToUtf8(ret, old, sizeof(old));
            Log("[skin][盯2] BasicSkinId %s rule=%d 原=%s", charId, ri, old[0] ? old : "(空)");
        }
    }
    if (ri < 0) return ret;
    Il2CppString *want = SkinStrFor(ri);
    if (!want || want == ret) return ret;

    static int s_dbg = 0;
    if (s_dbg < 10)
    {
        ++s_dbg;
        char old[96] = { 0 };
        if (Plausible(ret)) CsToUtf8(ret, old, sizeof(old));
        Log("[skin] 卡片id %s  %s -> %s", charId, old[0] ? old : "(空)", g_skinRule[ri].skinId);
    }
    return want;
}

// get_skinStruct 是 sret 返回：rcx=返回缓冲, rdx=this
// 返回的 CharUISkinStruct 内嵌布局：charId +0x0, skinId +0x8, showSpDynIllust +0x10
// 同 DetourLoadSkinState：必须返回 ret 让 rax 保持 sret 指针。
static void *DetourBasicSkinStruct(void *ret, void *self)
{
    typedef void (*Fn)(void *, void *);
    Fn orig = (Fn)g_origBasicSkinStruct;
    if (orig) orig(ret, self);
    if (!g_skinOn || g_skinRuleN <= 0 || !Plausible(ret) || !Plausible(self)) return ret;

    char charId[64] = { 0 };
    Il2CppString *cid = *(Il2CppString **)((char *)ret + 0x00);
    if (Plausible(cid)) CsToUtf8(cid, charId, sizeof(charId));
    if (strncmp(charId, "char_", 5) != 0)
    {
        charId[0] = 0;
        SkinTextOf(self, g_offBasicCharId, charId, sizeof(charId));
    }
    if (strncmp(charId, "char_", 5) != 0) return ret;

    const int ri = SkinFindRule(charId);
    if (ri < 0) return ret;
    Il2CppString *want = SkinStrFor(ri);
    if (!want) return ret;

    Il2CppString **slot = (Il2CppString **)((char *)ret + 0x08);
    if (*slot == want) return ret;
    *slot = want;

    static int s_dbg = 0;
    if (s_dbg < 10)
    {
        ++s_dbg;
        Log("[skin] 卡片struct %s -> %s", charId, g_skinRule[ri].skinId);
    }
    return ret;
}

// ---------------------------------------------------------------
// ★★ 所有 UI 出图的最后一环：CharUISkinStruct.LoadCharPortrait(portraitId)
//    RVA 0x26955D0，静态方法，sret 返回（rcx=缓冲, rdx=portraitId）
//
// 实测（2026-12-01 23:55 日志）：传进来的 portraitId 就是 skinId，形如
//   char_222_bpipe_epoque#40 / char_1050_chen3_1 / char_328_cammou_witch#2
// 卫戍准备期小卡片请求的就是账号皮肤（char_328_cammou_witch#2 等），
// 所以之前改 ChessSquad / SquadSlot / BasicCharInfoModel 都到不了它 ——
// 它们是这条链的上游，不是它本身。
//
// 这里直接把入参换成规则皮肤即可，58 个调用方一起生效。
// charId 必须由 SkinResolve(skinId).charId 反查，不能截字符串：
// 异格皮肤的 skinId 前缀不是 charId（如 char_1037_amiya3 属于 char_002_amiya）。
// ---------------------------------------------------------------
#define PORTRAIT_MAP_MAX 512
static struct { char from[96]; Il2CppString *to; LONG ver; } g_pmap[PORTRAIT_MAP_MAX];

// 规则变更后清掉所有派生缓存（详见 SkinSetRule 处注释）
static void SkinInvalidateCaches()
{
    for (int i = 0; i < SKIN_RULE_MAX; ++i)
    {
        g_rulePortrait[i] = nullptr;
        if (g_ruleSkinObj[i])
        {
            ArkGcUnpin(g_ruleSkinPin[i]);
            g_ruleSkinObj[i] = nullptr;
            g_ruleSkinPin[i] = 0;
        }
        g_skinRule[i].checked = 0;
        g_skinRule[i].overwritePrefab = 0;
        g_skinRule[i].battleSkinValid = 0;
        g_skinRule[i].skinOrPrefabStr = nullptr;
    }
    for (int i = 0; i < PORTRAIT_MAP_MAX; ++i)
    {
        g_pmap[i].from[0] = 0;
        g_pmap[i].to = nullptr;
    }
    Log("[skin] 规则缓存已清空（portrait/skinObj/pmap）");
}

static unsigned PmapHash(const char *s)
{
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

// 返回要替换成的 portraitId 字符串；null 表示保持原样。
// 直接映射缓存：命中 O(1)，未命中才走 SkinResolve（runtime_invoke，很慢）。
//
// portraitId 的形态是「charId + _ + 皮肤后缀/#序号」，例如
//   char_1050_chen3_1          → charId char_1050_chen3
//   char_222_bpipe_epoque#40   → charId char_222_bpipe
//   char_328_cammou_witch#2    → charId char_328_cammou
// 所以从右往左按 '_' 截断，第一个能命中规则的即视为 charId。
// 不能直接用 SkinResolve(portraitId)：portraitId 不是 skinId，查不到。
static int CharIdFromPortraitId(const char *pid, char *out, int cap)
{
    char buf[96];
    strncpy(buf, pid, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    char *hash = strchr(buf, '#');
    if (hash) *hash = 0;
    // ★ 先截掉 '@' 后面的皮肤名。
    //   portraitId 的实际格式是 char_002_amiya@nian#12 这种：'@' 后面是皮肤，
    //   如果只按 '_' 回退截断，会把它截成 char_002_amiya@nian → char_002 → char，
    //   永远命中不了规则。以前只有 char_143_ghost_2 这类纯 "_数字" 后缀能成功，
    //   所以大图一直大面积不换（日志里出图替换只有十来条，命中却有上千条）。
    char *at = strchr(buf, '@');
    if (at) *at = 0;
    for (;;)
    {
        if (SkinFindRule(buf) >= 0)
        {
            strncpy(out, buf, cap - 1);
            out[cap - 1] = 0;
            return 1;
        }
        char *us = strrchr(buf, '_');
        if (!us || us <= buf + 5) return 0;   // 再截就吃掉 "char_" 前缀了
        *us = 0;
    }
}

static Il2CppString *PortraitRemap(const char *pid, const char **why)
{
    *why = nullptr;
    const int i = (int)(PmapHash(pid) % PORTRAIT_MAP_MAX);
    // 2026-12-03：这里曾加过「带版本号的缓存 + 只缓存命中」，
    //   实测反而让商店全身图标全都不刷新（规则刚变更、预解析尚未完成时会连续返回无映射），
    //   已回退为原来的实现。要动这里必须先在商店里逐角色实测，不能只看战斗内表现。
    if (g_pmap[i].from[0] && strcmp(g_pmap[i].from, pid) == 0)
    {
        if (g_pmap[i].to) *why = "缓存";
        return g_pmap[i].to;
    }

    Il2CppString *to = nullptr;
    char charId[48] = { 0 };
    if (CharIdFromPortraitId(pid, charId, sizeof(charId)))
    {
        const int ri = SkinFindRule(charId);
        if (ri >= 0)
        {
            // ★ 只读预解析表，绝不在这里调 SkinResolve（会抛托管异常崩游戏）
            Il2CppString *rp = g_rulePortrait[ri];
            if (!rp) return nullptr;                       // 尚未预解析：不写缓存，等 pump 填
            if (rp != (Il2CppString *)-1) { to = rp; *why = "规则"; }
        }
    }

    strncpy(g_pmap[i].from, pid, sizeof(g_pmap[i].from) - 1);
    g_pmap[i].from[sizeof(g_pmap[i].from) - 1] = 0;
    g_pmap[i].to = to;
    g_pmap[i].ver = (LONG)g_skinRuleVer;
    return to;
}

// 必须返回 ret：sret 方法，调用方可能从 rax 取返回缓冲。
static void *DetourLoadCharPortrait(void *ret, Il2CppString *portraitId)
{
    typedef void (*Fn)(void *, Il2CppString *);
    Fn orig = (Fn)g_origLoadCharPortrait;
    ArkGuardSetAction("skin.portrait");

    Il2CppString *use = portraitId;
    if (g_skinOn && g_skinRuleN > 0 && Plausible(portraitId))
    {
        char sid[96] = { 0 };
        CsToUtf8(portraitId, sid, sizeof(sid));
        if (sid[0])
        {
            const char *why = nullptr;
            Il2CppString *mapped = PortraitRemap(sid, &why);
            // 诊断：每个「首次出现的 portraitId」都记一条，标明走到了哪条分支。
            //   有【】标记的就是没被替换的，能直接看出是「无规则」还是「尚未预解析」。
            {
                static char seen[300][96];
                static int seenN = 0;
                int found = 0;
                for (int k = 0; k < seenN; ++k)
                    if (!strcmp(seen[k], sid)) { found = 1; break; }
                if (!found && seenN < 300)
                {
                    snprintf(seen[seenN], sizeof(seen[seenN]), "%s", sid);
                    ++seenN;
                    char cid[48] = { 0 };
                    CharIdFromPortraitId(sid, cid, sizeof(cid));
                    const int ri = cid[0] ? SkinFindRule(cid) : -1;
                    const char *st = mapped ? (why ? why : "映射") :
                                     (ri < 0 ? "无规则" : "尚未预解析");
                    Log("[skin][诊断] %s | char=%s | rule=%d | %s", sid,
                        cid[0] ? cid : "-", ri, st);
                }
            }
            if (mapped && mapped != portraitId)
            {
                use = mapped;
                static int s_log = 0;
                if (s_log < 16)
                {
                    ++s_log;
                    char dst[96] = { 0 };
                    CsToUtf8(mapped, dst, sizeof(dst));
                    Log("[skin] 出图替换 %s -> %s（%s）", sid, dst, why ? why : "?");
                }
            }
        }
    }
    if (orig) orig(ret, use);
    return ret;
}

// 渲染前最后一道关：Character._PreprocessSkin(skinData)
// 不管是哪个模式、哪条数据链造出来的单位，挂 spine 之前都要过这里。
// 我们不能改调用方持有的引用，但可以把"我们想要的 skinData"传给原函数。
static void DetourPreprocessSkin(void *self, void *skinData)
{
    typedef void (*Fn)(void *, void *);
    Fn orig = (Fn)g_origPreprocessSkin;
    if (!orig) return;
    if (!g_skinOn || g_skinRuleN <= 0 || !AcObjReadable(skinData))
    {
        orig(self, skinData);
        return;
    }
    char charId[48] = { 0 };
    SkinTextOf(skinData, 0x18, charId, sizeof(charId));   // CharSkinData.charId
    if (strncmp(charId, "char_", 5) != 0)
    {
        orig(self, skinData);
        return;
    }
    {
        static int s_seen = 0;
        if (s_seen < 10) { ++s_seen; Log("[skin] 单位上场 %s", charId[0] ? charId : "(空 charId)"); }
    }
    void *use = skinData;
    int ri = SkinFindRule(charId);
    if (ri >= 0)
    {
        void *ns = SkinResolveRuleCached(ri);
        SkinRule *r = &g_skinRule[ri];
        if (ns && ns != skinData && r->battleSkinValid && !r->overwritePrefab)
        {
            char origTmpl[64] = { 0 };
            SkinTextOf(skinData, g_offSkinTmpl, origTmpl, sizeof(origTmpl));
            const LONG lastSq = InterlockedCompareExchange(&g_acSquadTick, 0, 0);
            const bool inAutoChess = (lastSq != 0 && ((LONG)GetTickCount() - lastSq) < 120000);
            // 卫戍协议进入战斗时，DoBattlePreSpawn 在协程内批量调用 _PreprocessSkin：
            // 仅当目标皮肤已在 PreloadDataInBattle -> GatherSkin 中预加载过才允许此处替换，
            // 避免强行塞入未预加载的皮肤导致 BattleFactory.CreateSkin 异常、协程卡死在转阶段画面
            if (SkinTmplCompatible(r, charId, origTmpl) && (!inAutoChess || SkinWasGathered(r->skinId)))
            {
                use = ns;
                static int s_logged = 0;
                if (s_logged < 6) { ++s_logged; Log("[skin] 挂 spine 前替换 %s -> %s", charId, r->skinId); }
            }
        }
    }
    orig(self, use);
}

// 界面统一入口：CharUISkinStruct.LoadCharUISkinState(instId, tmplId) → 返回结构体
// 所有"这个角色该显示哪件皮肤"的 UI 都过这里。结构体按值返回，走隐藏的 sret 指针。
//
// ★★ 崩溃修复（2026-12-01 23:53，RVA 0x3E9B103）：
//    BuildingCharModel.CreateModel 调用后立刻 `movups (%rax),%xmm0` —— 它从 rax
//    取 sret 返回缓冲。原函数 ret 前会把 sret 指针放进 rax；detour 一旦返回 void，
//    rax 就变成我们局部代码的残留值（实测为 0xffffffff），调用方拿它当指针解引用
//    → 0xC0000005 闪退。所以 detour 必须返回 ret，让 rax 回到 sret 指针。
static void *DetourLoadSkinState(void *ret, int instId, Il2CppString *tmplId)
{
    typedef void (*Fn)(void *, int, Il2CppString *);
    Fn orig = (Fn)g_origUISkinState;
    if (orig) orig(ret, instId, tmplId);
    if (!g_skinOn || g_skinRuleN <= 0 || !Plausible(ret)) return ret;

    // 按值返回的结构体字段从偏移 0 开始（dump 里的 0x10/0x18 是装箱布局，差 0x10）
    char *base = (char *)ret;
    Il2CppString *cid = *(Il2CppString **)(base + 0x00);
    Il2CppString **skinSlot = (Il2CppString **)(base + 0x08);
    char charId[48] = { 0 };
    if (Plausible(cid)) CsToUtf8(cid, charId, sizeof(charId));
    if (strncmp(charId, "char_", 5) != 0)
    {
        cid = *(Il2CppString **)(base + 0x10);
        skinSlot = (Il2CppString **)(base + 0x18);
        charId[0] = 0;
        if (Plausible(cid)) CsToUtf8(cid, charId, sizeof(charId));
    }
    if (strncmp(charId, "char_", 5) != 0) return ret;

    const int ri = SkinFindRule(charId);
    if (ri < 0) return ret;
    Il2CppString *want = SkinStrFor(ri);
    if (!want || *skinSlot == want) return ret;
    *skinSlot = want;

    static int s_logged = 0;
    if (s_logged < 5) { ++s_logged; Log("[skin] UI 皮肤结构 %s -> %s", charId, g_skinRule[ri].skinId); }
    return ret;
}

// 探针：记录三个 UI 皮肤入口实际被谁调用（前几次），用于定位“大图/卡片”各走哪条
static void SkinProbeLog(const char *tag, const char *charId);

// 3 参数重载：CreateDummy(chessId, isToken, instId) —— 棋盘很可能是这条
static void *DetourCreateDummy3(Il2CppString *chessId, bool isToken, int instId)
{
    typedef void *(*Fn)(Il2CppString *, bool, int);
    static int s_n = 0;
    if (s_n < 8)
    {
        ++s_n;
        char cid[64] = { 0 };
        CsToUtf8(chessId, cid, sizeof(cid));
        Log("[skin] CreateDummy3(chessId=%s token=%d inst=%d)", cid[0] ? cid : "(空)", isToken ? 1 : 0, instId);
    }
    Fn orig = (Fn)g_origCreateDummy3;
    void *ret = orig ? orig(chessId, isToken, instId) : nullptr;
    // ★ 棋子是这里现造的，造出来立刻按规则改皮肤 —— O(1)，不需要枚举 228 个 ChessSquad。
    //   这样准备期与战斗内都走同一条路径，皮肤必然一致。
    if (ret && g_skinOn && g_skinRuleN > 0)
    {
        // 棋盘造过棋子 → 标记“需要重刷 ChessSquad.skinData”（pump 里合并 1 秒执行）
        InterlockedExchange(&g_acPiecesDirty, 1);
        static int s_once = 0;
        if (!s_once)
        {
            s_once = 1;
            Il2CppClass *k = *(Il2CppClass **)ret;
            Il2CppApi &a2 = ir::Api();
            const char *nm = (k && a2.il2cpp_class_get_name) ? a2.il2cpp_class_get_name(k) : "?";
            Log("[skin] CreateDummy3 返回类型 = %s (ptr=%p)", nm, ret);
        }
        // ★ ret 可能是 Character，也可能是 Trap（日志实测两种都出现过）。
        //   只有 +0x538 指向 BattleCharacterData 时才敢当 _data 用。
        void *data = SafeCharData(ret);
        int h = 0;
        if (Plausible(data))
        {
            char cid2[48] = { 0 };
            SkinTextOf(data, 0x10, cid2, sizeof(cid2));
            if (strncmp(cid2, "char_", 5) == 0)
            {
                h = SkinApplyToData(data, "卫戍-棋子");
                if (h)
                {
                    static int s_dbg = 0;
                    if (s_dbg < 3) { ++s_dbg; Log("[skin] 棋子实体套皮 %s -> %s", cid2, g_skinRule[SkinFindRule(cid2)].skinId); }
                }
            }
        }
    }
    return ret;
}

// ChessSquad：卫戍棋子定义，charId 在 basicInfo(+0x18)，皮肤在 skinData(+0x48)
//   dump 实测字段（Torappu.Battle.AutoChess.ChessSquad）：
//     chessId 0x10 / basicInfo 0x18（内联结构体，首字段 charId 落在 0x18）
//     inst(AdvancedCharacterInst) 0x38 / skinData(CharSkinData) 0x48
//   而 AdvancedCharacterInst : CharacterInst → skinId(System.String) 0x38, tmplId 0x40。
//
// ★ 2026-12-02 重新接回：卫戍局内单位由 AutoChessDummyManager.CreateDummy(ChessInst)
//   现造，造之前只读 ChessSquad（GetChessSquad / _GetChessSquadConfig 都在造之前命中），
//   而 Character._PreprocessSkin 在这些单位上根本不会被调用（实测 0 次）。
//   所以唯一有效落点就是这两个 ChessSquad 字段。
static int SkinPatchChessSquadOld(void *sq);
static int SkinPatchChessSquad(void *sq)
{
    if (!g_skinOn || g_skinRuleN <= 0 || !Plausible(sq)) return 0;
    return SkinPatchChessSquadOld(sq);
}

// 账号皮肤 id → 钉住的 Il2CppString 缓存。
// ★ 卫戍这条路径**不允许分配**：游戏可能正在遍历 List，一旦触发 GC/扩容，
//   它持有的 items 指针就会失效，随后按索引取元素崩溃（GameAssembly+0x49B303 / 0x6ED787C）。

static int SkinPatchChessSquadOld(void *sq)
{
    if (!AcObjReadable(sq)) return 0;
    char charId[48];
    SkinTextOf(sq, 0x18, charId, sizeof(charId));
    if (strncmp(charId, "char_", 5) != 0) return 0;
    const int ri = SkinFindRule(charId);
    // 没有规则时直接放行（禁止在这里 NewStr / SkinResolve 触发托管分配与 GC）
    if (ri < 0) return 0;

    void *ns = SkinResolveRuleCached(ri);
    if (!ns) return 0;
    SkinRule *r = &g_skinRule[ri];
    if (!r->battleSkinValid) return 0;

    void *inst = *(void **)((const char *)sq + 0x38);
    char instTmpl[64] = { 0 };
    if (AcObjReadable(inst))
        SkinTextOf(inst, 0x40, instTmpl, sizeof(instTmpl)); // CharacterInst.tmplId (+0x40)

    if (!SkinTmplCompatible(r, charId, instTmpl))
    {
        ArkLogThrottled(0x736B6E31, "[skin] 跳过不匹配的皮肤：棋子=%s(tmpl=%s) 皮肤归属=%s(tmpl=%s)",
                        charId, instTmpl[0] ? instTmpl : "-",
                        r->skinCharId[0] ? r->skinCharId : "-",
                        r->tmplId[0] ? r->tmplId : "-");
        return 0;
    }

    int hit = 0;
    if (g_prepSkin >= 2)
    {
        if (*(void **)((const char *)sq + 0x48) != ns)
        {
            SkinSnapAdd(sq, 2, *(void **)((const char *)sq + 0x48));
            *(void **)((const char *)sq + 0x48) = ns;
            ++hit;
        }
    }
    if (AcObjReadable(inst))
    {
        Il2CppString *want = SkinStrFor(ri);
        if (want && *(void **)((const char *)inst + 0x38) != (void *)want)
        {
            SkinSnapAdd(inst, 3, *(void **)((const char *)inst + 0x38));
            *(void **)((const char *)inst + 0x38) = want;
            ++hit;
        }
    }
    if (hit)
    {
        static int s_dbg = 0;
        if (s_dbg < 6) { ++s_dbg; Log("[skin] ChessSquad %s -> %s", charId, r->skinId); }
    }
    return hit;
}

static int SkinWriteThroughChessSquad()
{
    if (!g_chessSquadCls)
    {
        const ArkClassEntry *e = ArkReflectFindClass("ChessSquad");
        g_chessSquadCls = e ? e->klass : nullptr;
        if (!g_chessSquadCls)
        {
            // 兜底：全镜像按类名精确匹配（包含命名空间的情况）
            Il2CppApi &a3 = ir::Api();
            Il2CppImage *img = ir::Image(MOD_MAIN_IMAGE);
            if (img && a3.il2cpp_image_get_class_count && a3.il2cpp_image_get_class)
            {
                const size_t total = a3.il2cpp_image_get_class_count(img);
                for (size_t i = 0; i < total; ++i)
                {
                    Il2CppClass *k = a3.il2cpp_image_get_class(img, i);
                    if (!k || !a3.il2cpp_class_get_name) continue;
                    const char *nm = a3.il2cpp_class_get_name(k);
                    if (nm && !strcmp(nm, "ChessSquad")) { g_chessSquadCls = k; break; }
                }
            }
        }
        Log("[skin] ChessSquad 类 = %p", (void *)g_chessSquadCls);
    }
    if (!g_chessSquadCls) return 0;
    static Il2CppObject *buf[512];
    const int n = ArkGcEnumObjects(g_chessSquadCls, buf, 512, 0);
    static int s_last = -1;
    if (n != s_last) { s_last = n; Log("[skin] ChessSquad 实例 %d 个", n); }
    int hit = 0;
    for (int i = 0; i < n && i < 512; ++i) hit += SkinPatchChessSquad(buf[i]);
    return hit;
}

// 棋盘展示单位：CreateDummy(data) —— 数据先改，再交给原函数造单位
static void *DetourCreateDummy1(void *data)
{
    typedef void *(*Fn)(void *);
    Fn orig = (Fn)g_origCreateDummy1;
    if (g_skinOn && g_skinRuleN > 0 && Plausible(data))
    {
        const int hit = SkinApplyToData(data, "卫戍-棋子预览");
        if (hit) Log("[skin] 棋盘棋子数据已替换");
    }
    return orig ? orig(data) : nullptr;
}

// 棋子数据来源：GetCharacterChessData(chessId) → 返回的 data 里改 skinData
static int SkinPatchChessSquad(void *sq);   // 前置声明（下面两个 hook 要用）

static void *DetourGetChessData(Il2CppString *chessId)
{
    typedef void *(*Fn)(Il2CppString *);
    Fn orig = (Fn)g_origGetChessData;
    void *d = orig ? orig(chessId) : nullptr;
    if (d && g_skinOn && g_skinRuleN > 0) SkinApplyToData(d, "卫戍-棋子数据");
    return d;
}

// ★ 零枚举方案：拦截「按 chessId 取 ChessSquad」的两个入口，
//   返回前把它的 skinData 换掉。棋盘造棋子必然经过这里。
//   GetChessSquad(chessId, playerIndex) → ChessSquad*        RVA 0xC2B940
static void *DetourGetSquad(void *self, Il2CppString *chessId, int playerIndex)
{
    typedef void *(*Fn)(void *, Il2CppString *, int);
    Fn orig = (Fn)g_origGetSquad;
    void *sq = orig ? orig(self, chessId, playerIndex) : nullptr;
    InterlockedExchange(&g_acSquadTick, (LONG)GetTickCount());
    {   // 探针：前 6 次调用，记录入口是否被走到
        static int s_dbg = 0;
        if (s_dbg < 6)
        {
            ++s_dbg;
            char cid[64] = { 0 };
            CsToUtf8(chessId, cid, sizeof(cid));
            char squadChar[48] = { 0 };
            if (Plausible(sq)) SkinTextOf(sq, 0x18, squadChar, sizeof(squadChar));
            Log("[skin] GetChessSquad(%s, pi=%d) -> sq=%p charId=%s", cid[0] ? cid : "(空)",
                playerIndex, sq, squadChar[0] ? squadChar : "(空)");
        }
    }
    if (sq && g_acSkinWrite && g_skinOn && g_skinRuleN > 0) SkinPatchChessSquad(sq);
    return sq;
}
// 卫戍编队槽（AutoChessSquadSlot）的类型校验。
// ★ 2026-12-03 崩溃修复：以前这里不看类型直接把 skinId 字符串写到 slot+0x38，
//   而 AutoChessSquadSlot 的 skin 字段在 +0x40（+0x38 是 currentEquip 模组字段），
//   写坏之后游戏按索引取集合元素就崩（GameAssembly+0x49B303 / 0x6ED787C）。
static bool IsAutoChessSquadSlot(void *obj)
{
    if (!AcObjReadable(obj)) return false;
    Il2CppClass *k = *(Il2CppClass **)obj;
    if (!k) return false;
    Il2CppApi &api = ir::Api();
    const char *n = api.il2cpp_class_get_name ? api.il2cpp_class_get_name(k) : nullptr;
    return n && strstr(n, "AutoChessSquadSlot");
}

// _GetChessSquadConfig(chessId, shopChessData, slot, isGolden) → ChessSquad*   RVA 0xC2C490
static void *DetourGetSquadCfg(void *self, Il2CppString *chessId, void *shopChessData, void *slot, bool isGolden)
{
    typedef void *(*Fn)(void *, Il2CppString *, void *, void *, bool);
    Fn orig = (Fn)g_origGetSquadCfg;
    void *sq = orig ? orig(self, chessId, shopChessData, slot, isGolden) : nullptr;
    InterlockedExchange(&g_acSquadTick, (LONG)GetTickCount());
    if (!sq || !g_acSkinWrite || !g_skinOn || g_skinRuleN <= 0) return sq;

    SkinPatchChessSquad(sq);
    // ★ 小卡片/图标读的是 AutoChessSquadSlot.skin(+0x40)，不是 ChessSquad。
    //   这里正好拿得到 slot，顺手把它也改成规则里的皮肤 id。
    if (IsAutoChessSquadSlot(slot))
    {
        char squadChar[48] = { 0 };
        SkinTextOf(sq, 0x18, squadChar, sizeof(squadChar));
        const int ri = squadChar[0] ? SkinFindRule(squadChar) : -1;
        if (ri >= 0)
        {
            Il2CppString *want = SkinStrFor(ri);
            const size_t off = g_offSlotSkin;
            if (want && *(void **)((const char *)slot + off) != (void *)want)
            {
                char cur[128] = { 0 };
                SkinTextOf(slot, off, cur, sizeof(cur));
                SkinSnapAdd(slot, 4, *(void **)((const char *)slot + off));
                *(void **)((char *)slot + off) = want;
                static int s_dbg = 0;
                if (s_dbg < 8)
                {
                    ++s_dbg;
                    Log("[skin] 槽皮肤 %s  %s -> %s（字段 +%#x）", squadChar,
                        cur[0] ? cur : "(空)", g_skinRule[ri].skinId, (unsigned)off);
                }
            }
        }
    }
    return sq;
}

// 卫戍协议「准备阶段」的棋盘棋子：读的是活动数据里的编队槽
// AutoChessSquadSlot { chessId+0x10, charId+0x18, tmplId+0x20, ..., skin+0x40 }
static int SkinPatchAcSlot(void *obj)
{
    if (!Plausible(obj)) return 0;
    char charId[48];
    SkinTextOf(obj, 0x18, charId, sizeof(charId));
    if (!charId[0]) return 0;
    const int ri = SkinFindRule(charId);
    if (ri < 0) return 0;
    Il2CppString *want = SkinStrFor(ri);
    if (!want) return 0;
    if (*(void **)((const char *)obj + 0x40) == (void *)want) return 0;
    static int s_dbg = 0;
    if (s_dbg < 8)
    {
        ++s_dbg;
        char oldId[96];
        CsToUtf8(*(Il2CppString **)((const char *)obj + 0x40), oldId, sizeof(oldId));
        Log("[skin] 活动槽 %s  %s -> %s", charId, oldId[0] ? oldId : "(空)", g_skinRule[ri].skinId);
    }
    *(void **)((const char *)obj + 0x40) = want;
    return 1;
}

// 活动卡片：AutoChessCharCard { chessId+0x10, diyChar+0x20, skin+0x48 }
// 没有 charId 字段，但 skin 形如 char_325_bison@yun#7，前缀就是 charId
static int SkinPatchAcCard(void *obj)
{
    if (!Plausible(obj)) return 0;
    Il2CppString *cur = *(Il2CppString **)((const char *)obj + 0x48);
    if (!Plausible(cur)) return 0;
    char sid[96];
    CsToUtf8(cur, sid, sizeof(sid));
    if (!sid[0]) return 0;
    char charId[48];
    int k = 0;
    for (const char *p = sid; *p && *p != '@' && *p != '#' && k < (int)sizeof(charId) - 1; ++p)
        charId[k++] = *p;
    charId[k] = 0;
    if (strncmp(charId, "char_", 5) != 0) return 0;
    const int ri = SkinFindRule(charId);
    if (ri < 0) return 0;
    Il2CppString *want = SkinStrFor(ri);
    if (!want || want == cur) return 0;
    *(void **)((const char *)obj + 0x48) = want;
    static int s_dbg = 0;
    if (s_dbg < 8) { ++s_dbg; Log("[skin] 活动卡片 %s  %s -> %s", charId, sid, g_skinRule[ri].skinId); }
    return 1;
}

static int SkinWriteThroughAcCards()
{
    if (!g_acCardCls)
    {
        const ArkClassEntry *e = ArkReflectFindClass("AutoChessCharCard");
        g_acCardCls = e ? e->klass : nullptr;
        Log("[skin] 活动卡片类 = %p", (void *)g_acCardCls);
    }
    if (!g_acCardCls) return 0;
    static Il2CppObject *buf[512];
    const int n = ArkGcEnumObjects(g_acCardCls, buf, 512, 0);
    static int s_lastN = -1;
    if (n != s_lastN) { s_lastN = n; Log("[skin] 活动卡片实例 %d 个", n); }
    if (n <= 0) return 0;
    int hit = 0;
    for (int i = 0; i < n && i < 512; ++i)
    {
        if (i < 3)
        {
            char cid[64] = { 0 }, sid[96] = { 0 };
            CsToUtf8(*(Il2CppString **)((const char *)buf[i] + 0x10), cid, sizeof(cid));
            CsToUtf8(*(Il2CppString **)((const char *)buf[i] + 0x48), sid, sizeof(sid));
            static int s_s3 = 0;
            if (s_s3 < 3) { ++s_s3; Log("[skin] 卡片样例 chessId=%s skin=%s", cid[0] ? cid : "(空)", sid[0] ? sid : "(空)"); }
        }
        hit += SkinPatchAcCard(buf[i]);
    }
    return hit;
}

// AutoChessSquadModel 是单例式对象，GC 枚举一次即可（通常 1 个）
static Il2CppClass *g_acModelCls = nullptr;
static void *g_acModelInst = nullptr;
static void *GetAcModelInst()
{
    if (Plausible(g_acModelInst)) return g_acModelInst;
    if (!g_acModelCls)
        g_acModelCls = FindClassEx("Torappu.Battle.AutoChess.AutoChessSquadModel",
                                   "Torappu.Battle.AutoChess", "AutoChessSquadModel");
    if (!g_acModelCls) return nullptr;
    void *buf[4] = { 0 };
    const int n = ArkGcEnumObjects(g_acModelCls, (Il2CppObject **)buf, 4, 0);
    for (int i = 0; i < n; ++i) if (Plausible(buf[i])) { g_acModelInst = buf[i]; break; }
    return g_acModelInst;
}
static int SkinWriteThroughAcSlots()
{
    if (!g_acSlotCls)
    {
        // 嵌套类三种写法都试一遍，看哪种能解析到
        // 嵌套类按名字硬凑命名空间不可靠，直接走类索引按短名找
        const ArkClassEntry *e = ArkReflectFindClass("AutoChessSquadSlot");
        g_acSlotCls = e ? e->klass : nullptr;
        Log("[skin] 活动编队槽类 = %p", (void *)g_acSlotCls);
    }
    if (!g_acSlotCls) return 0;
    static Il2CppObject *buf[512];
    const int n = ArkGcEnumObjects(g_acSlotCls, buf, 512, 0);
    if (n <= 0) return 0;
    int hit = 0, sqhit = 0;
    // ★ 默认不改 ChessSquad.skinData：改了会让卫戍棋子创建失败（无法部署）。
    //   只有显式打开 prepSkin 才走这条实验路径。
    void *model = (g_prepSkin != 0) ? GetAcModelInst() : nullptr;
    for (int i = 0; i < n && i < 512; ++i)
    {
        void *slot = buf[i];
        hit += SkinPatchAcSlot(slot);
        // 槽 → chessId → ChessSquad（SDK: GetChessSquad(string,int)）→ 改 skinData
        if (model && g_mGetChessSquad && Plausible(slot))
        {
            Il2CppString *chessId = *(Il2CppString **)((const char *)slot + 0x10);
            if (Plausible(chessId))
            {
                for (int pi = 0; pi < 2; ++pi)
                {
                    void *aa[2] = { chessId, &pi };
                    void *sq = ir::Invoke(g_mGetChessSquad, model, aa);
                    if (sq) { sqhit += SkinPatchChessSquad(sq); break; }
                }
            }
        }
    }
    static int s_seen = 0;
    if (!s_seen) { s_seen = 1; Log("[skin] 活动编队槽 %d 个，槽改 %d 处 / squad 改 %d 处", n, hit, sqhit); }
    if (sqhit) Log("[skin] 准备期 ChessSquad 改写 %d 处（chessId→GetChessSquad）", sqhit);
    return hit;
}

// ================================================================
// 卫戍主题表（GC-free 版）
//
// 数据链（dump.cs 核实，和「盟约」用的是同一个入口）：
//   AutoChessDataCenter.get_instanceOrNull()        RVA 0xB5C290 (static)
//     → +0x20 gameData  (Torappu.AutoChessData)
//     → +0xD8 skinDataDict : Dictionary<string, AutoChessSkinData>
// Dictionary.Entry = { int hashCode; int next; key; value; }，步长 0x18，
//   string key 在 +0x08、value 在 +0x10（与 bondInfoDict 的枚举方式一致，已实测可用）。
// AutoChessSkinData: id +0x10 / name +0x18。
//
// ★ 为什么必须换掉原来的做法：以前用 ArkGcEnumObjects 扫活体 AutoChessSkinData，
//   而该版本的 liveness 枚举会在 free_struct 抛 C++ 异常直接杀进程，已硬停用（返回 -5）。
//   于是主题列表恒为空 → 「主题切换入口没了」。现在改成走数据字典。
// ================================================================
struct AcThemeRow;
static int          AcThemeCollect();        // 游戏线程刷新缓存，返回条数
static void         AcThemeSaveFile();
static void         AcThemeLoadFile();
static int          AcThemeCount();
static const char  *AcThemeId(int i);
static const char  *AcThemeName(int i);
static int          AcThemeOwned(int i);
static const char  *AcThemeCur();
static void         AcThemeSetCur(const char *id);
static volatile LONG g_acThemeRefreshReq = 0;

// 解锁卫戍协议的「主题」：PlayerDataModel.autochessPerm(+0x140) → skins(+0x40)
static int DoAcUnlock()
{
    Il2CppApi &api = ir::Api();
    if (!g_playerDataCls) g_playerDataCls = FindClassEx("Torappu.PlayerData", "Torappu", "PlayerData");
    void *pd = g_playerDataCls ? ReadSingleton(g_playerDataCls) : nullptr;
    if (!Plausible(pd)) { Log("[ac] PlayerData 没拿到"); return 0; }
    void *model = *(void **)((const char *)pd + 0x20);
    if (!Plausible(model)) { Log("[ac] 数据模型为空"); return 0; }
    void *perm = *(void **)((const char *)model + 0x140);
    if (!Plausible(perm)) { Log("[ac] autochessPerm 为空（可能没开过这个模式）"); return 0; }
    void *dict = *(void **)((const char *)perm + 0x40);
    if (!Plausible(dict)) { Log("[ac] skins 字典为空"); return 0; }

    Il2CppClass *dk = *(Il2CppClass **)dict;
    MethodInfo *miSet = ir::ClassMethod(dk, "set_Item", 2);
    MethodInfo *miHas = ir::ClassMethod(dk, "ContainsKey", 1);
    if (!miSet) { Log("[ac] 拿不到 set_Item"); return 0; }

    Il2CppClass *itemCls = nullptr;
    if (ArkReflectFindClass("AutoChessSkinItem")) itemCls = ArkReflectFindClass("AutoChessSkinItem")->klass;
    if (!itemCls || !api.il2cpp_object_new) { Log("[ac] 拿不到 AutoChessSkinItem"); return 0; }

    // ★ 主题清单来自 gameData.skinDataDict（GC-free），不再扫活体对象
    const int n = AcThemeCollect();
    Log("[ac] 主题数据 %d 条", n);
    if (n <= 0) return 0;

    int added = 0, total = 0;
    for (int i = 0; i < n; ++i)
    {
        const char *ids = AcThemeId(i);
        if (!ids || !ids[0]) continue;
        if (AcThemeOwned(i)) { ++total; continue; }   // 已有：不用重写
        Il2CppString *id = NewStr(ids);
        if (!Plausible(id)) continue;
        ++total;
        // 关键：字典里有条目 ≠ 已解锁，锁定态看 unlockTs。所以一律覆盖成已解锁
        Il2CppObject *item = (Il2CppObject *)api.il2cpp_object_new(itemCls);
        if (!item) continue;
        const long long ts = 1600000000LL;   // 一个过去的解锁时间
        memcpy((char *)item + 0x10, &ts, sizeof(ts));
        void *a2[2] = { id, item };
        ir::Invoke(miSet, dict, a2);            // void 方法，返回值恒为 null，不能当成功标志
        if (miHas)
        {
            void *a1[1] = { id };
            if (UnboxBool(ir::Invoke(miHas, dict, a1)))
            {
                ++added;
                Log("[ac] 已写入 %s", ids);
            }
        }
        else ++added;
    }
    Log("[ac] 主题共 %d 条，新解锁 %d 条", total, added);
    if (added) AcThemeCollect();     // 重新统计 own 状态
    return added;
}

// 游戏内部（TimeManager / 战斗控制器）最终都会落到 UnityEngine.Time.set_timeScale。
// ★ 2026-12-03 修：这个钩子是**全局**的，以前只要倍率 != 1 就把所有时间缩放写入都乘一遍，
//   结果进了卫戍协议活动界面（非战斗场景，UI 会自己设 timeScale）整个世界一起加速。
//   现在加门禁：只有真的在战斗里（ArkBattleLive）才放大，其它场景一律原样透传。
static void *g_origUnityTimeScale = nullptr;
static volatile LONG g_cheatSelfSet = 0;   // 我们自己在设值时不要再乘一次
static void DetourUnityTimeScale(float v)
{
    typedef void (*Fn)(float);
    Fn orig = (Fn)g_origUnityTimeScale;
    if (!orig) return;
    if (InterlockedCompareExchange(&g_cheatSelfSet, 0, 0)) { orig(v); return; }
    if (!ArkBattleLive()) { orig(v); return; }          // 非战斗场景：不碰
    float mul = g_cheat.speed;
    if (mul < 0.1f) mul = 0.1f;
    if (mul > 10.0f) mul = 10.0f;
    float base = v;
    if (mul > 1.001f || mul < 0.999f) v *= mul;
    static int s_n = 0;
    if (s_n < 6) { ++s_n; Log("[cheat] 游戏设速度 %.3f × %.2f -> %.3f", base, mul, v); }
    orig(v);
}

// 游戏自己设速度时会覆盖引擎时间缩放，所以钩住它的 setter，把值乘上倍率。
// 同样加战斗门禁：只有战斗内才放大，避免活动界面里被连带加速。
static void DetourSetTimeScale(void *self, float v)
{
    typedef void (*Fn)(void *, float);
    Fn orig = (Fn)g_origSetTimeScale;
    if (!orig) return;
    if (!ArkBattleLive()) { orig(self, v); return; }
    float mul = g_cheat.speed;
    if (mul < 0.1f) mul = 0.1f;
    if (mul > 10.0f) mul = 10.0f;
    if (mul > 1.001f || mul < 0.999f) v *= mul;
    orig(self, v);
}

// 战斗倍速：直接改引擎时间缩放，对所有战斗生效（不改战斗内部逻辑）
// ★ 只在战斗内执行：非战斗场景（如卫戍协议活动界面、主菜单）一律不动全局 timeScale。
static void ApplyBattleSpeed()
{
    static float last = -1.0f;
    float v = g_cheat.speed;
    if (v < 0.1f) v = 0.1f;
    if (v > 10.0f) v = 10.0f;
    if (!ArkBattleLive())
    {
        // 离开战斗时清掉"已应用"标记，下次进战斗能重新写一次
        last = -1.0f;
        return;
    }
    if (last > 0 && std::fabs(v - last) < 0.001f) return;

    static Il2CppClass *kTime = nullptr;
    static MethodInfo *miSet = nullptr;
    if (!miSet)
    {
        kTime = FindClassEx("UnityEngine.Time", "UnityEngine", "Time");
        miSet = kTime ? ir::ClassMethod(kTime, "set_timeScale", 1) : nullptr;
        if (!miSet) { Log("[cheat] 拿不到 Time.set_timeScale"); return; }
    }
    void *args[1] = { &v };
    InterlockedExchange(&g_cheatSelfSet, 1);
    ir::Invoke(miSet, nullptr, args);
    InterlockedExchange(&g_cheatSelfSet, 0);
    last = v;
    Log("[cheat] 战斗倍速 = %.2fx", v);
}

// web 端读写战斗设置
int ArkWebCheatJson(char *out, int cap)
{
    return snprintf(out, cap,
                    "{\"inv\":%d,\"sp\":%d,\"atk\":%.3f,\"def\":%.3f,\"res\":%.1f,\"speed\":%.3f}",
                    g_cheat.invincible, g_cheat.infiniteSp,
                    g_cheat.atkMul, g_cheat.defMul, g_cheat.resAdd, g_cheat.speed);
}

void ArkWebCmdCheatSet(const char *key, float v)
{
    if (!strcmp(key, "inv"))        g_cheat.invincible = v > 0.5f ? 1 : 0;
    else if (!strcmp(key, "sp"))    g_cheat.infiniteSp = v > 0.5f ? 1 : 0;
    else if (!strcmp(key, "atk"))   { g_cheat.atkMul = v < 0.1f ? 0.1f : (v > 10 ? 10 : v); }
    else if (!strcmp(key, "def"))   { g_cheat.defMul = v < 0.1f ? 0.1f : (v > 10 ? 10 : v); }
    else if (!strcmp(key, "res"))   g_cheat.resAdd = v;
    else if (!strcmp(key, "speed")) { g_cheat.speed = v < 0.1f ? 0.1f : (v > 10 ? 10 : v); }
    else return;
    Log("[cheat] %s = %.3f", key, v);
}

void ArkWebCmdKillAura()   { ArkBattleKillAura(); }    // 统一走 battle_tools
void ArkWebCmdInstantWin() { ArkBattleInstantWin(); }  // 同上

void ArkWebCmdAcUnlock() { InterlockedExchange(&g_acUnlockReq, 1); }

void ArkWebCmdAcSelect(const char *id)
{
    if (!id || !id[0]) return;
    snprintf(g_acSelectId, sizeof(g_acSelectId), "%s", id);
    AcThemeSetCur(id);
    InterlockedExchange(&g_acSelectReq, 1);
}

// 把主题写进战斗场景数据（真正决定场景外观的字段）
//
//   ScenePlayerData.autoChessSkin(+0x30)  ← GetBattleSkinId 读它 → 战斗 UI 按它构建
//   （dump.cs: class ScenePlayerData { bandId 0x20 / friendAlias 0x28 / autoChessSkin 0x30 }）
//
// ★ 2026-12-03 定位：旧实现是用 ArkGcEnumObjects 枚举所有 ScenePlayerData 实例再改字段，
//   而枚举在本版本是**硬禁用**的（返回 -5），所以这段代码一直是空转：
//   日志只会打「场景数据里没有实例」，主题永远进不到场景里。
//   现在改成直接拿**自己那份** ScenePlayerData（AutoChessPlayerDataModel.GetPlayerData(自己索引)），
//   再走 il2cpp_field_set_value 写字段 —— 顺带把 GC 写屏障做对。
static void *AcSelfScenePlayerData();     // 定义在盟约那一段
static void *AcPlayerDataAt(int idx);   // 定义在盟约那一段
static Il2CppString *AcThemeWantStr();    // 定义在主题那一段
static Il2CppString *AcThemeBattleStr();  // 本场锁定的主题（战斗中不变）
static bool AcThemeSceneGuard(Il2CppString *tid);   // 写之前校验 id 是否真实存在
static MethodInfo *AcCenterInstMethod();  // 定义在盟约那一段（AutoChessDataCenter.get_instanceOrNull）
static void AcThemeOpenWriteWindow();     // 让下一次 tick 立刻补写
static int AcThemeIsOff();                // 应急总闸（theme_off.txt）
static int AcThemeEnabled();              // 主题写入开关（theme_on.txt，默认关）

// 把 autoChessSkin 写进任意一个带该字段的对象（ScenePlayerData 0x30 / StaticScenePlayerData 0x28），
// 偏移按字段名从元数据取，不硬编码。
static void LogIlsStr(const char *tag, Il2CppString *s);
static int AcWriteSkinField(void *obj, const char *tag)
{
    if (!Plausible(obj)) return 0;
    Il2CppString *want = AcThemeBattleStr();
    if (!want) return 0;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name || !api.il2cpp_field_set_value) return 0;
    Il2CppClass *k = *(Il2CppClass **)obj;
    FieldInfo *f = api.il2cpp_class_get_field_from_name(k, "autoChessSkin");
    if (!f) return 0;
    Il2CppString *cur = *(Il2CppString **)((char *)obj + api.il2cpp_field_get_offset(f));
    if (cur == want) return 0;
    // il2cpp_field_set_value 对引用类型(IL2CPP_TYPE_STRING)直接存 value 指针本身，绝不能传 &v
    if (!ir::WriteField((Il2CppObject *)obj, f, (const void *)want)) return 0;
    char a[48] = { 0 }, b[48] = { 0 };
    CsToUtf8(cur, a, sizeof(a));
    CsToUtf8(want, b, sizeof(b));
    Log("[ac] 主题写入(%s)：%s -> %s", tag, a[0] ? a : "(空)", b);
    return 1;
}

// ★ DataConverter.Refresh_4(AutoChessBattlePlayerStaticInfo from, StaticScenePlayerData to)
//   SDK: TORAPPU_BATTLE_AUTOCHESS_DATACONVERTER_REFRESH_4_OFFSET = 0xbeeb90
//   StaticScenePlayerData.autoChessSkin 在 +0x28（你截图里的第二项）。
//   战斗界面读的就是这份「静态场景数据」，所以这里必须一起写。
static void *g_origDcRefresh4 = nullptr;
static void DetourDcRefresh4(void *from, void *to)
{
    typedef void (*Fn)(void *, void *);
    Fn o = (Fn)g_origDcRefresh4;
    if (o) o(from, to);
    // 只观察，不写。往数据里塞主题 id 会让游戏在 _CoalesceToDefault 里查皮肤表时崩。
    static int s_n = 0;
    if (s_n < 4)
    {
        ++s_n;
        Log("[ac] DataConverter.Refresh_4 to=%p（只观察）", to);
    }
}

// ★★ 崩溃真正落地的地方：_CoalesceToDefault(string id)
//   SDK/dump: AutoChessVariantSkinUtil._CoalesceToDefault  RVA 0x29A9030
//   崩溃栈（三次都一样）：
//     _ApplyData → GetBattleSkinId → GetEffectiveSkinId → _CoalesceToDefault
//   它内部会拿 id 去查字典；id 为 null / 空串时游戏自己没兜住，直接 0xC0000005
//   （GameAssembly+0x5BD2C0A / 0x5BD2C18，info1=0）。这里补一层：
//     id 为空 → 先换成游戏自己的默认主题 id 再走原逻辑。
static void *g_origCoalesce = nullptr;
static void *g_mGetDefaultSkin = nullptr;   // AutoChessVariantSkinUtil.GetDefaultSkinId

static void *DetourCoalesceToDefault(void *id)
{
    typedef void *(*Fn)(void *);
    Fn o = (Fn)g_origCoalesce;
    static int s_n = 0;
    if (s_n < 20)
    {
        ++s_n;
        LogIlsStr("[ac] _CoalesceToDefault 入参", (Il2CppString *)id);
    }
    if (!id)
    {
        static int s_fix = 0;
        if (s_fix < 10) { ++s_fix; Log("[ac] _CoalesceToDefault(null)（只记录，不再改写参数）"); }
        return nullptr;
    }
    // ★ 实测这个函数拿到的参数有时是**指向栈上字符串槽的指针**（rcx=0x13F2xx），
    //   不是 Il2CppString*。按原样透传，绝不改写它的参数 —— 改写会把野指针交给游戏内部。
    return o ? o(id) : nullptr;
}

// 观察 GetEffectiveSkinId 的入参/返回：崩溃就发生在这个函数里（_CoalesceToDefault）。
// 前 20 条全记，崩之前的现场就留下来了。
static void *g_origGetEffective = nullptr;
static void *DetourGetEffective(void *id)
{
    typedef void *(*Fn)(void *);
    Fn o = (Fn)g_origGetEffective;
    void *r = o ? o(id) : nullptr;
    static int s_n = 0;
    if (s_n < 20)
    {
        ++s_n;
        LogIlsStr("[ac] GetEffectiveSkinId 入参", (Il2CppString *)id);
        LogIlsStr("[ac]   -> 返回", (Il2CppString *)r);
    }
    if (Plausible(id) && Plausible(r))
    {
        char inBuf[64] = { 0 }, outBuf[64] = { 0 };
        CsToUtf8((Il2CppString *)id, inBuf, sizeof(inBuf));
        CsToUtf8((Il2CppString *)r, outBuf, sizeof(outBuf));
        if (inBuf[0] && strcmp(inBuf, outBuf) != 0)
        {
            static int s_fb = 0;
            if (s_fb < 8)
            {
                ++s_fb;
                Log("[ac] GetEffectiveSkinId 回退：%s -> %s", inBuf, outBuf[0] ? outBuf : "(空)");
            }
        }
    }
    return r;
}

static int ApplyAcThemeToScene()
{
    // ★★★ 数据层写入已彻底停用（2026-12-03 结论）：
    //   只要把主题 id 写进 ScenePlayerData.autoChessSkin，游戏随后就会拿它去查
    //   skinDataDict / _CoalesceToDefault，实测 1~2 秒内直接崩
    //   （0x5BD2C0A 读 [0+0x160]，或 IP 跳到堆地址 0x325F7E940）。
    //   主题只从视图模型 viewSkinId(+0xD0) 注入，这一层永远不写数据。
    //   函数保留是为了让调用点编译通过，行为恒为“什么都没做”。
    ArkLogThrottled(0x61637444, "[ac] 主题：数据写入已停用（只走视图模型）");
    return 0;
}

static int ApplyAcThemeToScene_Disabled()
{
    Il2CppString *tid = AcThemeBattleStr();
    if (!tid || AcThemeIsOff() || !AcThemeEnabled()) return 0;
    // ★ 写入前校验：清单是从游戏现读的（g_acThemeLive=1）时，id 必须真在里面。
    //   以前网页显示的是磁盘旧表，可能给出本版本根本不存在的主题 id，
    //   写进去之后游戏按它查皮肤数据 → 查空 → 崩。
    if (!AcThemeSceneGuard(tid)) return 0;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name || !api.il2cpp_field_set_value) return 0;

    void *spd = AcSelfScenePlayerData();
    if (!Plausible(spd))
    {
        ArkLogThrottled(0x61637438, "[ac] 主题：拿不到自己的 ScenePlayerData（还没进战斗）");
        return 0;
    }
    (void)api;
    return AcWriteSkinField(spd, "ScenePlayerData");
}

// 当前 autochessPerm（面板/网页共用）
static void *AcPerm()
{
    if (!g_playerDataCls) g_playerDataCls = FindClassEx("Torappu.PlayerData", "Torappu", "PlayerData");
    void *pd = g_playerDataCls ? ReadSingleton(g_playerDataCls) : nullptr;
    if (!Plausible(pd)) return nullptr;
    void *model = *(void **)((const char *)pd + 0x20);
    if (!Plausible(model)) return nullptr;
    void *perm = *(void **)((const char *)model + 0x140);
    return Plausible(perm) ? perm : nullptr;
}

static int JsonEsc(char *dst, int cap, const char *src);   // 定义在文件末尾

// 主题清单（id / 名称 / 是否已解锁 / 是否当前选中）
// ★ 这里跑在 **HTTP 工作线程** 上，绝对不能调托管方法 —— 只读游戏线程刷好的缓存。
//   缓存为空时置一次刷新请求，下一次轮询就有数据。
int ArkWebThemesJson(char *out, int cap)
{
    if (!out || cap < 256) return 0;
    const int n = AcThemeCount();
    if (n <= 0) InterlockedExchange(&g_acThemeRefreshReq, 1);

    int o = snprintf(out, cap, "{\"cur\":\"%s\",\"n\":%d,\"list\":[", AcThemeCur(), n);
    for (int i = 0; i < n && o < cap - 300; ++i)
    {
        char e1[96], e2[200];
        JsonEsc(e1, sizeof(e1), AcThemeId(i));
        JsonEsc(e2, sizeof(e2), AcThemeName(i));
        const char *id = AcThemeId(i);
        o += snprintf(out + o, cap - o, "%s{\"id\":\"%s\",\"name\":\"%s\",\"own\":%d}",
                      i ? "," : "", e1, e2[0] ? e2 : e1, AcThemeOwned(i));
        (void)id;
    }
    snprintf(out + o, cap - o, "]}");
    return (int)strlen(out);
}

// “使用这个主题”：把该主题标为可用（客户端校验要它）+ 写成当前选择，一步到位
// 主题表缓存（结构体与数组要放在使用点之前）
#define AC_THEME_MAX 160
struct AcThemeRow
{
    char id[48];
    char name[96];
    char trapId[64];      // AutoChessSkinData.skinTrapId(+0x28)：主题真正的运行时载体
    unsigned char own;
};
static AcThemeRow g_acTheme[AC_THEME_MAX];
static volatile LONG g_acThemeN = 0;
static volatile LONG g_acThemeLive = 0;   // 1 = 这份清单是从游戏现读的（不是磁盘旧数据）
static char g_acThemeCur[48] = { 0 };

// 切换主题：**纯客户端覆盖**，和换肤一个思路 —— 不去游戏的解锁列表里动手，
// 也不改账号存档，只在读取「当前主题 id」的地方换成我们选的。
//
// 依据（dump.cs + 调用点扫描）：
//   class AutoChessVariantSkinUtil (Torappu.UI.AutoChess)
//       GetLocalSkinId()                        RVA 0x29A6F60   ← 准备界面用
//       GetSelectedSkinId()                     RVA 0x29A6FD0   ← 战斗用（GetBattleSkinId 调它）
//       GetEffectiveSkinId(string)              RVA 0x29A6C60
//   调用点证据（扫描 GameAssembly 的 E8 目标）：
//       GetLocalSkinId    ← AutoChessPrepareController.OnCreate
//                           AutoChessPrepareController._InitVariantSkinStyle
//                           AutoChessDataBridgeLocalPlayer._GenerateSelfStaticData
//       GetSelectedSkinId ← AutoChessVariantSkinUtil.GetBattleSkinId
//                           AutoChessVariantSkinListViewModel.InitData / _RefreshAllItemStatus
//   ⇒ 把这两个 0 参静态方法接管，准备界面与战斗都会拿到我们选的主题。
static int          AcThemeIsOff();          // 应急总闸（theme_off.txt）
static void *g_origGetLocalSkin = nullptr;
static void *g_origGetSelectedSkin = nullptr;
static Il2CppString *g_acThemeWantStr = nullptr;   // 选中主题 id 的托管字符串
static Il2CppString *AcThemeWantStr() { return g_acThemeWantStr; }

// ★★ 2026-12-03 闪退根因（两次崩溃的共同点）：
//   本 DLL 是**手动映射**进来的，Boehm GC 不认识它的数据段 ——
//   我们塞在全局变量里的 Il2CppString* **不在 GC 根集合里**，随时可能被回收。
//   把这种已回收的指针写进游戏对象字段、或从钩子里返回给游戏，
//   下游就是「跳到堆地址执行」的 BEX64 / 读野指针的 AV。
//   （换肤那条链一直有 ArkGcPin 钉对象，主题这条链以前漏了。）
//   现在主题的两个 id 字符串全部挂 GC handle 钉死，替换时先解旧的再钉新的。
static unsigned int g_acThemeWantPin = 0;
static unsigned int g_acThemeWantTrapPin = 0;

static void AcThemeSetWantStr(Il2CppString *s)
{
    if (g_acThemeWantPin) { ArkGcUnpin(g_acThemeWantPin); g_acThemeWantPin = 0; }
    g_acThemeWantStr = s;
    if (s) g_acThemeWantPin = ArkGcPin((Il2CppObject *)s);
}

static void AcThemeSetWantTrapStr(Il2CppString *s)
{
    if (g_acThemeWantTrapPin) { ArkGcUnpin(g_acThemeWantTrapPin); g_acThemeWantTrapPin = 0; }
    g_acThemeWantTrapStr = s;
    if (s) g_acThemeWantTrapPin = ArkGcPin((Il2CppObject *)s);
}

// ══════════════════════════════════════════════════════════════════
// 「本场锁定」主题
//
// 崩溃的两个直接诱因都是「一场战斗打到一半，主题 id 变了」：
//   战斗 UI 是按开战时的 id 建好的，之后换 id 会让后续代码去找另一套
//   预制体/图标/皮肤数据 → 白块，或直接跳到野地址执行（BEX64）。
// 所以拆成两个值：
//   g_acThemeWant      用户选的（随时可改）
//   g_acThemeBattleId  本场锁定的（只在非战斗期与 want 同步）
// 战斗里 want 改了也不动 battleId，下一场离开战斗后自动同步。
// ══════════════════════════════════════════════════════════════════
static char g_acThemeBattleId[48] = { 0 };
static Il2CppString *g_acThemeBattleStr = nullptr;
static unsigned int g_acThemeBattlePin = 0;
static Il2CppString *AcThemeBattleStr() { return g_acThemeBattleStr; }

static void AcThemeSetBattleStr(Il2CppString *s)
{
    if (g_acThemeBattlePin) { ArkGcUnpin(g_acThemeBattlePin); g_acThemeBattlePin = 0; }
    g_acThemeBattleStr = s;
    if (s) g_acThemeBattlePin = ArkGcPin((Il2CppObject *)s);
}

// 非战斗期把「用户选择」同步成「本场锁定值」
static void AcThemeSyncBattleId(){
    if (AcThemeIsOff() || !AcThemeEnabled()) return;
    if (!g_acThemeWant[0]) return;
    if (ArkBattleLive()) return;                       // 战斗里绝不改锁定值
    if (g_acThemeBattleStr && !strcmp(g_acThemeBattleId, g_acThemeWant)) return;
    snprintf(g_acThemeBattleId, sizeof(g_acThemeBattleId), "%s", g_acThemeWant);
    AcThemeSetBattleStr(NewStr(g_acThemeBattleId));
    Log("[ac] 本场主题锁定 -> %s（进战斗后全程不变）", g_acThemeBattleId);
}

// 写进场景数据之前的校验：
//   2026-12-03 16:02 那次闪退的调用栈是
//     _ApplyData → GetBattleSkinId → GetEffectiveSkinId → IsSkinVisible(null) → 读 [0+0x160]
//   也就是说：**主题 id 在本版本的数据里不存在**，GetSkinData 返回 null，
//   游戏自己从不做判空（它以为 id 都来自服务器），于是直接崩。
//   所以只要拿到的主题表是「从游戏现读的」，就用它把 id 卡一遍。
static bool AcThemeSceneGuard(Il2CppString *tid)
{
    if (!tid) return false;
    if (g_acThemeLive != 1) return true;              // 没有实时表就不拦（保持旧行为）
    for (int i = 0; i < (int)g_acThemeN; ++i)
        if (strcmp(g_acTheme[i].id, g_acThemeBattleId) == 0) return true;
    ArkLogThrottled(0x61637443,
                    "[ac] 主题 %s 不在游戏真实主题表里，拒绝写入（否则会崩）", g_acThemeBattleId);
    return false;
}

// 主题样式加载器（把主题画出来的那一步）
//   class AutoChessVariantSkinStyle (Torappu.UI.AutoChess) : UIStyle
//       public bool Load(string skinId)   RVA 0x29A5D90
//   ★ 只用来「记住实例」+ 判断主题是否已被应用，**绝不改写传入的 skinId**：
//     这个 Load 是 UIStyle 的通用加载入口，局内换肤等流程也会走它，
//     以前在这里强行把参数换成我们的主题 id，会把所有样式加载都顶掉 —— 那正是换肤坏掉的原因。
//     主题改由 GetLocalSkinId / GetSelectedSkinId 两个读取点接管，选主题时再显式调一次 Load。
static void *g_styleInst = nullptr;
static MethodInfo *g_mStyleLoad = nullptr;
static void *g_origStyleLoad = nullptr;

// 主题刷新入口（真正把新样式铺到界面上的地方）
//   AutoChessBattleUIController._RefreshVariantSkin()        (Torappu.UI.AutoChess.Battle)
//   AutoChessPrepareController._InitVariantSkinStyle()       (Torappu.UI.AutoChess)
// 只装 Load 不够：样式换了但界面已经建好，不会自己重读颜色/素材。
// 这两个 private 方法才是「重读并刷新」的入口 —— 钩住它们记下实例，选主题后主动调一次。
static void *g_battleUiRef = nullptr;
static MethodInfo *g_mRefreshVariantSkin = nullptr;
static void *g_origRefreshVariantSkin = nullptr;

static void *g_prepUiRef = nullptr;
static MethodInfo *g_mInitVariantSkinStyle = nullptr;
static void *g_origInitVariantSkinStyle = nullptr;

static unsigned long g_battleUiTick = 0;   // 控制器最近一次刷新样式的时间（判断指针是否还活着）

static void DetourRefreshVariantSkin(void *self)
{
    typedef void (*Fn)(void *);
    static int s_n = 0;
    if (s_n < 8) { ++s_n; Log("[ac] 战斗UI 刷新主题 (self=%p)", self); }
    if (Plausible(self)) { g_battleUiRef = self; g_battleUiTick = GetTickCount(); }

    Fn o = (Fn)g_origRefreshVariantSkin;
    if (o) o(self);
}

static void DetourInitVariantSkinStyle(void *self)
{
    typedef void (*Fn)(void *);
    static int s_n = 0;
    if (s_n < 8) { ++s_n; Log("[ac] 准备界面 初始化主题样式 (self=%p)", self); }
    if (Plausible(self)) g_prepUiRef = self;
    Fn o = (Fn)g_origInitVariantSkinStyle;
    if (o) o(self);
    // 准备界面：先把选择同步成「本场锁定」，再写进战斗数据
    AcThemeSyncBattleId();
    ApplyAcThemeToScene();
}

// ★★ 战斗界面的真正构建入口（SDK 头文件确认）
//   Torappu.UI.AutoChess.Battle.AutoChessBattleUIViewModel._ApplyData   RVA 0x2A02E00
//   它把数据模型翻译成界面用的 viewSkinId（_viewSkinId_k__BackingField，+0xD0），
//   之后 AutoChessBattleUIController._RefreshVariantSkin(0x29FF4A0) 再按这个 id
//   Load 样式、给每个 applier 铺预制体/贴图/颜色。
//
//   所以正确做法是：在 _ApplyData 读数据**之前**，把本场锁定的主题写进
//   ScenePlayerData.autoChessSkin —— 模型拿到的就是我们的主题，
//   整套界面从构建那一刻就一致。不需要改任何 getter 的返回值。
static void *g_origApplyData = nullptr;
static MethodInfo *g_mApplyData = nullptr;
static void LogIlsStr(const char *tag, Il2CppString *s);

static void* g_acViewModelRef = nullptr;      // AutoChessBattleUIViewModel（_ApplyData 的 self）
// 视图模型 viewSkinId 的写入：优先走字段 API（自带 GC 写屏障），
// 字段名取不到时退回固定偏移 +0xD0（行为相同，只是没有写屏障）。
// 只做一次字段名解析并缓存，避免每帧枚举。
static Il2CppClass *g_vmSkinCls = nullptr;
static FieldInfo   *g_vmSkinField = nullptr;

static bool AcWriteModelSkin(void *self, Il2CppString *v)
{
    if (!Plausible(self) || !v) return false;
    Il2CppApi &api = ir::Api();
    Il2CppClass *k = *(Il2CppClass **)self;
    if (k != g_vmSkinCls)
    {
        g_vmSkinCls = k;
        g_vmSkinField = nullptr;
        if (api.il2cpp_class_get_fields && api.il2cpp_field_get_offset)
        {
            void *it = nullptr;
            while (FieldInfo *f = (FieldInfo *)api.il2cpp_class_get_fields(k, &it))
            {
                if (api.il2cpp_field_get_offset(f) != 0xD0) continue;
                g_vmSkinField = f;          // 偏移 0xD0 的那个字段就是 viewSkinId
                break;
            }
        }
    }
    // il2cpp_field_set_value 对引用类型(IL2CPP_TYPE_STRING)直接存 v 本身，传 &v 会把栈地址写进字段导致 0x49B303 崩溃
    if (g_vmSkinField && api.il2cpp_field_set_value)
        return ir::WriteField((Il2CppObject *)self, g_vmSkinField, (const void *)v);
    *(Il2CppString **)((char *)self + 0xD0) = v;   // 兜底：与之前行为一致
    return true;
}

static void DetourApplyData(void *self)
{
    typedef void (*Fn)(void *);
    if (Plausible(self)) g_acViewModelRef = self;
    // ★ 这里**绝不能**写数据：写字段会触发数据变更通知 → 又回到 _ApplyData
    //   → 再写 → 递归，实测一秒后栈溢出（三条相同 0xC0000005，rsp 每次退 0x1080）。
    //   只在这里开一个「补写窗口」，真正的写入交给游戏线程的 tick（不在事件里）。
    AcThemeOpenWriteWindow();
    const int hit = 0;
    Fn o = (Fn)g_origApplyData;
    if (o) o(self);
    // ★★ 最后一层：只改**视图模型**里的 viewSkinId（+0xD0），不碰任何数据/字典。
    //   _ApplyData 之后紧跟着就是 _RefreshVariantSkin，它会按这个 id 去 Load 样式并铺界面。
    //   走这条路不会让游戏拿我们的 id 去查 skinDataDict，也就不会踩 _CoalesceToDefault。
    if (AcThemeEnabled() && !AcThemeIsOff() && Plausible(self) && g_acThemeBattleStr)
    {
        // ★ 直接写视图模型的 viewSkinId：SDK 里是 _viewSkinId_k__BackingField，偏移 0xD0。
        //   之前用 il2cpp_class_get_field_from_name 按名字取，名字对不上时**静默失败**，
        //   日志里一条都没有 —— 就是"没效果"的真正原因。
        Il2CppString **slot = (Il2CppString **)((char *)self + 0xD0);
        // ★ 每个视图模型只强制一次。
        //   以前是「只要不一致就改回去」，而游戏每次 _ApplyData 都会把 viewSkinId 重置成
        //   服务器值 → 我们再改 → 游戏判定主题变化 → 再 Load + 重建元素，如此循环，
        //   跑十几秒后界面元素状态就坏了（实测崩溃：GameAssembly+0x49B303 / 0x6ED787C）。
        //   现在同一个视图模型只写一次，之后完全交给游戏自己。
        if (*slot != g_acThemeBattleStr)
        {
            Il2CppString *oldV = *slot;
            if (AcWriteModelSkin(self, g_acThemeBattleStr))
            {
                char a[48] = { 0 };
                CsToUtf8(oldV, a, sizeof(a));
                // 节流：这个函数被调用得很频繁，逐条打日志会刷屏
                ArkLogThrottled(0x61637445, "[ac] 视图模型 viewSkinId 改为 %s -> %s",
                                a[0] ? a : "(空)", g_acThemeBattleId);
            }
        }
    }
    static int s_n = 0;
    if (s_n < 8)
    {
        ++s_n;
        Log("[ac] 战斗视图模型 _ApplyData：场景写入 %d 处", hit);
        if (Plausible(self))
            LogIlsStr("[ac]   模型 viewSkinId(+0xD0)", *(Il2CppString **)((char *)self + 0xD0));
    }
}

static void LogIlsStr(const char *tag, Il2CppString *s);

static bool DetourStyleLoad(void *self, Il2CppString *skinId)
{
    typedef bool (*Fn)(void *, Il2CppString *);
    Fn orig = (Fn)g_origStyleLoad;
    if (!orig) return false;
    if (Plausible(self)) g_styleInst = self;      // 记住实例，供「立即套用」用
    const bool r = orig(self, skinId);             // 原样透传
    if (!r)
    {
        // 主题资源加载失败（缺 bundle / 缺 prefab）时不能再让界面继续用它：
        // 后面 applier 会拿着空数据去铺，实测会崩（GameAssembly+0x49B303 / 0x6ED787C）。
        char sid[64] = { 0 };
        CsToUtf8(skinId, sid, sizeof(sid));
        static int s_n = 0;
        if (s_n < 5) { ++s_n; Log("[ac] 主题 Load 失败：%s（停止强制，回退游戏原主题）", sid[0] ? sid : "(空)"); }
        if (g_acThemeBattleId[0] && !strcmp(sid, g_acThemeBattleId))
        {
            g_acThemeBattleId[0] = 0;
            AcThemeSetBattleStr(nullptr);
            Log("[ac] 已停止强制主题：%s 在本机加载不了", sid);
        }
    }
    // 实际数据：谁在调 Load、传入的是什么 id、装完之后实例里存的又是什么
    static int s_n = 0;
    if (s_n < 14)
    {
        ++s_n;
        LogIlsStr("[ac] 游戏调用 Load(入参)", skinId);
        Log("[ac]   -> ret=%d inst=%p", r ? 1 : 0, self);
        if (Plausible(self))
        {
            LogIlsStr("[ac]   实例 _skinId(+0x18)", *(Il2CppString **)((char *)self + 0x18));
            LogIlsStr("[ac]   实例 m_loadedSkinId(+0x20)", *(Il2CppString **)((char *)self + 0x20));
        }
    }
    return r;
}

// 把托管字符串打到日志里（只取前 60 字符），用于「看实际数据」而不是猜
// ★ 2026-12-03 加固：任何来路不明的 Il2CppString* 先用 ReadProcessMemory 探一遍，
//   探不通就只打地址 —— 以前直接把它交给 il2cpp_string_length，
//   一旦上游给的是野指针，崩在 GameAssembly 里连日志都留不下。
static bool IlsReadable(const void *p, void *out, size_t n)
{
    SIZE_T got = 0;
    if (!p) return false;
    if (!ReadProcessMemory(GetCurrentProcess(), p, out, n, &got)) return false;
    return got == n;
}

static void LogIlsStr(const char *tag, Il2CppString *s)
{
    if (!s) { Log("%s = <null>", tag); return; }
    void *klass = nullptr;
    if (((uintptr_t)s & 7) || !IlsReadable(s, &klass, sizeof(klass)))
    {
        Log("%s = %p (指针不可读，跳过解析)", tag, (void *)s);
        return;
    }
    if ((uintptr_t)klass < 0x10000 || ((uintptr_t)klass & 7))
    {
        Log("%s = %p (klass=%p 非法，跳过解析)", tag, (void *)s, klass);
        return;
    }
    auto &api = ir::Api();
    const int32_t len = api.il2cpp_string_length ? api.il2cpp_string_length(s) : -1;
    Il2CppChar *ch = api.il2cpp_string_chars ? api.il2cpp_string_chars(s) : nullptr;
    if (len < 0 || !ch) { Log("%s = %p (取不到字符)", tag, (void *)s); return; }
    char buf[96];
    int n = len < 60 ? len : 60;
    for (int i = 0; i < n; ++i) buf[i] = (char)(ch[i] < 0x80 ? ch[i] : '?');
    buf[n] = 0;
    Log("%s = \"%s\" (len=%d)", tag, buf, (int)len);
}

static Il2CppString *DetourGetLocalSkin()
{
    typedef Il2CppString *(*Fn)();
    Fn orig = (Fn)g_origGetLocalSkin;
    // ★ 先调原函数：它开头是「懒初始化 + 早退」结构，
    //   il2cpp_codegen_initialize_method 的副作用必须保留，否则后续调用可能拿到未初始化的静态数据。
    Il2CppString *real = orig ? orig() : nullptr;
    static int s_n = 0;
    if (s_n < 8)
    {
        ++s_n;
        LogIlsStr("[ac] GetLocalSkinId 原值", real);
    }
    // ★ 只记录，不改返回值：主题不再从 getter 注入。
    //   注入会让「预制体按 ac_s_closur 建、样式按 ac_n_initial 装」两边打架，
    //   表现就是界面上出现一块块白框（缺图）。主题统一从
    //   ScenePlayerData.autoChessSkin 写进去（见 ApplyAcThemeToScene）。
    return real;
}

static Il2CppString *DetourGetSelectedSkin()
{
    typedef Il2CppString *(*Fn)();
    Fn orig = (Fn)g_origGetSelectedSkin;
    Il2CppString *real = orig ? orig() : nullptr;
    static int s_l = 0;
    if (s_l < 8) { ++s_l; LogIlsStr("[ac] GetSelectedSkinId 原值", real); }
    return real;
}

// 主题陷阱（卫戍里那枚特殊棋子）也用同一份选择
static void *g_origGetSkinTrapId = nullptr;
static Il2CppString *DetourGetSkinTrapId(void *self, int playerIndex)
{
    typedef Il2CppString *(*Fn)(void *, int);
    Fn orig = (Fn)g_origGetSkinTrapId;
    if (AcThemeEnabled() && !AcThemeIsOff() && g_acThemeWantTrapStr && g_acThemeWantTrap[0])
    {
        static int s_n = 0;
        if (s_n < 8) { ++s_n; Log("[ac] 主题陷阱覆盖 -> %s (pi=%d)", g_acThemeWantTrap, playerIndex); }
        return g_acThemeWantTrapStr;
    }
    return orig ? orig(self, playerIndex) : nullptr;
}

// ★ 真正的主题下发点（2026-12-03 反汇编确认，不是猜的）
//
//   AutoChessBattleUIController._RefreshVariantSkin()   RVA 0x29FF4A0
//     0x29FF5D2  rsi = viewModel.get_viewSkinId()      ← RVA 0x2A05C20
//     0x29FF635  if (style.skinId == rsi) return;       // 已经一致，不再动
//     0x29FF66A  style.Load(rsi)                       ← 这里才是决定画哪套主题的地方
//     0x29FF756  for (item in appliers) item.Apply(style)
//
//   也就是说：界面上画的永远是 **viewSkinId 的返回值**。
//   以前只接管 GetLocalSkinId / GetSelectedSkinId，而这两个在卫戍战斗里根本没被调用：
//   GetBattleSkinId 的实参来自玩家数据模型 [player+0x30]，非空就直接用，
//   于是 _RefreshVariantSkin 拿到的还是游戏自己的 ac_s_xxx，
//   我们手动 Load 一次立刻被它覆盖 —— 日志里「立即套用 ac_n_initial」紧跟着
//   「游戏调用 Load(ac_s_closur)」就是这个过程。
//
//   现在直接接管这两个最终出口：
//     AutoChessBattleUIViewModel.get_viewSkinId()  RVA 0x2A05C20  ← 界面实际用到的 id
//     AutoChessVariantSkinUtil.GetBattleSkinId     RVA 0x29A67D0  ← 各类图标/语音查表用的 id
// 应急总闸：DLL 同目录放一个 theme_off.txt（内容随意），所有主题覆盖立刻退回游戏原值。
// 用途：主题一旦引起异常/闪退，不用重新编译、不用删 DLL，放个空文件重启即可恢复原生。
static volatile LONG g_acThemeOff = -1;
static int AcThemeIsOff()
{
    LONG v = g_acThemeOff;
    if (v < 0)
    {
        char path[MAX_PATH] = { 0 };
        v = (ArkPathA(path, MAX_PATH, "theme_off.txt") && path[0] &&
             GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) ? 1 : 0;
        InterlockedExchange(&g_acThemeOff, v);
        if (v) Log("[ac] 发现 theme_off.txt：主题覆盖全部关闭（按游戏原样运行）");
    }
    return (int)v;
}

// ★★ 主题写入总开关：**面板/网页上的开关**（落盘 arktools_settings.ini 的 themeOn=），默认关。
//   2026-12-03 16:08 的栈溢出就是写活对象自激造成的，所以默认不写；
//   theme_off.txt 保留为应急硬关（文件在就一律不写）。
static int AcThemeEnabled()
{
    if (AcThemeIsOff()) return 0;
    return ArkThemeOnGet();
}

static void *g_origGetBattleSkinId = nullptr;
static void *g_origGetViewSkinId = nullptr;
static bool AcSkinIdValid(Il2CppString *sid);

static Il2CppString *DetourGetBattleSkinId(int playerIdx, void *pdm, int selfIdx)
{
    typedef Il2CppString *(*Fn)(int, void *, int);
    Fn o = (Fn)g_origGetBattleSkinId;
    Il2CppString *real = o ? o(playerIdx, pdm, selfIdx) : nullptr;
    static int s_n = 0;
    if (s_n < 6)
    {
        ++s_n;
        Log("[ac] GetBattleSkinId pi=%d self=%d", playerIdx, selfIdx);
        LogIlsStr("[ac]   -> 原值", real);
    }
    if (AcThemeEnabled() && !AcThemeIsOff() && playerIdx == selfIdx)
    {
        Il2CppString *want = g_acThemeBattleStr ? g_acThemeBattleStr : g_acThemeWantStr;
        if (AcSkinIdValid(want))
        {
            static int s_ov = 0;
            if (s_ov < 8)
            {
                ++s_ov;
                LogIlsStr("[ac] GetBattleSkinId 覆盖为", want);
            }
            return want;
        }
    }
    return real;
}

static Il2CppString *DetourGetViewSkinId(void *self)
{
    typedef Il2CppString *(*Fn)(void *);
    Fn o = (Fn)g_origGetViewSkinId;
    Il2CppString *real = o ? o(self) : nullptr;
    static int s_n = 0;
    if (s_n < 6)
    {
        ++s_n;
        LogIlsStr("[ac] viewSkinId 原值", real);
    }
    // ★ 同样只记录不改：改这里会变成「预制体旧主题 + 样式新主题」，界面出现白块。
    //   正确做法是写 ScenePlayerData.autoChessSkin，让游戏自己按我们的主题建整套。
    return real;
}

// ══════════════════════════════════════════════════════════════
// 主题的正确入口（SDK 确认的数据链）
//
//   服务器 AutoChessBattlePlayerStaticInfo
//     → DataConverter.Refresh_4(from, to)                     0xbeeb90
//         to = StaticScenePlayerData { index 0x10 / uid 0x18 / bandId 0x20 / autoChessSkin 0x28 }
//     → ScenePlayerStaticData { data(+0x10) = 上面那个对象 }
//     → AutoChessPlayerDataModel.UpdateData(ScenePlayerStaticData)  0xc52530
//         → ScenePlayerData.autoChessSkin(+0x30)     ← GetBattleSkinId 读它
//         → AutoChessBattleUIViewModel._ApplyData → viewSkinId(+0xD0) → 界面用这个 id
//
// 旧做法直接改「活」的 ScenePlayerData，变更通知回到 _ApplyData → 再写 → 栈溢出。
// 现在改「静态源数据」：在 UpdateData 把源数据拷进 ScenePlayerData **之前**替换字段，
// 剩下的拷贝由游戏自己做 —— 不碰活对象，不会再有回路。
// ══════════════════════════════════════════════════════════════
static void *g_origPdUpdateData = nullptr;
static MethodInfo *g_mPdUpdateData = nullptr;

// 把静态源数据里的 autoChessSkin 换成我们选的主题（不动活对象）
static void AcThemePatchStaticData(void *staticData)
{
    if (!staticData) return;
    Il2CppString *want = AcThemeBattleStr();
    if (!want) return;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name || !api.il2cpp_field_set_value) return;
    void *payload = *(void **)((char *)staticData + 0x10);      // ScenePlayerStaticData.data
    if (!Plausible(payload)) return;
    Il2CppClass *k = *(Il2CppClass **)payload;
    // StaticScenePlayerData 与 ScenePlayerData 字段同名，按名字取偏移最稳
    FieldInfo *f = api.il2cpp_class_get_field_from_name(k, "autoChessSkin");
    if (!f) return;
    Il2CppString *cur = *(Il2CppString **)((char *)payload + api.il2cpp_field_get_offset(f));
    if (cur == want) return;
    // il2cpp_field_set_value 对引用类型(IL2CPP_TYPE_STRING)直接存 want 指针本身，绝不能传 &v
    if (!ir::WriteField((Il2CppObject *)payload, f, (const void *)want)) return;
    char a[48] = { 0 }, b[48] = { 0 };
    CsToUtf8(cur, a, sizeof(a));
    CsToUtf8(want, b, sizeof(b));
    Log("[ac] 主题改源数据 autoChessSkin：%s -> %s", a[0] ? a : "(空)", b);
}

static void DetourPdUpdateData(void *self, void *staticData)
{
    typedef void (*Fn)(void *, void *);
    // 只观察；写入统一交给 tick（在事件里写会自激）
    Fn o = (Fn)g_origPdUpdateData;
    if (o) o(self, staticData);
    static int s_n = 0;
    if (s_n < 8)
    {
        ++s_n;
        Log("[ac] PlayerDataModel.UpdateData(static) self=%p data=%p", self, staticData);
        if (AcObjReadable(staticData))
        {
            void *p = *(void **)((char *)staticData + 0x10);
            if (AcObjReadable(p))
                LogIlsStr("[ac]   静态数据 autoChessSkin(+0x28)", *(Il2CppString **)((char *)p + 0x28));
        }
    }
}

static unsigned long g_acThemeLastWrite = 0;

static void AcThemeOpenWriteWindow()
{
    g_acThemeLastWrite = 0;          // 下一次 tick 立刻写
}



static volatile LONG g_acThemeSwitchReq = 0;   // 局内切换请求（Worker 登记，游戏线程执行）

static void *g_acEmotionalMgr = nullptr;
static void *g_origGetEmotionalChess = nullptr;
static MethodInfo *g_mEmFinishAll = nullptr;
static MethodInfo *g_mEmReqPrepare = nullptr;
static MethodInfo *g_mEmReqBattle = nullptr;

static void *DetourGetEmotionalChess(void *self, int playerIndex)
{
    typedef void *(*Fn)(void *, int);
    if (Plausible(self)) g_acEmotionalMgr = self;
    Fn o = (Fn)g_origGetEmotionalChess;
    void *r = o ? o(self, playerIndex) : nullptr;
    static int s_n = 0;
    if (s_n < 8) { ++s_n; Log("[ac] _GetEmotionalChess(pi=%d) -> %p (mgr=%p)", playerIndex, r, self); }
    return r;
}

static void AcThemeRefreshEmotionalNow()
{
    if (!AcObjReadable(g_acEmotionalMgr)) return;
    MethodInfo *mc = AcCenterInstMethod();
    void *center = mc ? ir::Invoke(mc, nullptr, nullptr) : nullptr;
    if (!Plausible(center)) return;

    if (g_mEmFinishAll) ir::Invoke(g_mEmFinishAll, g_acEmotionalMgr, nullptr);
    void *dict = *(void **)((const char *)g_acEmotionalMgr + 0x10);
    if (Plausible(dict))
    {
        MethodInfo *miClear = ir::ClassMethod(*(Il2CppClass **)dict, "Clear", 0);
        if (miClear) ir::Invoke(miClear, dict, nullptr);
    }

    static Il2CppClass *kGs = nullptr;
    static MethodInfo *mGsInst = nullptr;
    static MethodInfo *mInSelf = nullptr;
    static MethodInfo *mInBoss = nullptr;
    static MethodInfo *mInPrep = nullptr;
    static MethodInfo *mInSpPrep = nullptr;
    static MethodInfo *mInMainPrep = nullptr;
    if (!kGs)
    {
        kGs = FindClassEx("Torappu.Battle.AutoChess.AutoChessGameStatus",
                          "Torappu.Battle.AutoChess", "AutoChessGameStatus");
        if (kGs)
        {
            mGsInst = FindMethodEx(kGs, "get_instanceOrNull", 0);
            mInSelf = FindMethodEx(kGs, "get_inSelfBattleState", 0);
            mInBoss = FindMethodEx(kGs, "get_inBossBattleState", 0);
            mInPrep = FindMethodEx(kGs, "get_inPrepareState", 0);
            mInSpPrep = FindMethodEx(kGs, "get_inSpPrepareState", 0);
            mInMainPrep = FindMethodEx(kGs, "get_inMainPrepareState", 0);
        }
    }
    void *gs = mGsInst ? ir::Invoke(mGsInst, nullptr, nullptr) : nullptr;
    if (!Plausible(gs)) return;

    const bool battle = (mInSelf && UnboxBool(ir::Invoke(mInSelf, gs, nullptr))) ||
                        (mInBoss && UnboxBool(ir::Invoke(mInBoss, gs, nullptr)));
    const bool prep = !battle &&
                      ((mInPrep && UnboxBool(ir::Invoke(mInPrep, gs, nullptr))) ||
                       (mInSpPrep && UnboxBool(ir::Invoke(mInSpPrep, gs, nullptr))) ||
                       (mInMainPrep && UnboxBool(ir::Invoke(mInMainPrep, gs, nullptr))));
    if (battle && g_mEmReqBattle)
        ir::Invoke(g_mEmReqBattle, g_acEmotionalMgr, nullptr);
    else if (prep && g_mEmReqPrepare)
        ir::Invoke(g_mEmReqPrepare, g_acEmotionalMgr, nullptr);
    Log("[ac] 局内切换：已刷新地图互动装置 (battle=%d prep=%d)", battle ? 1 : 0, prep ? 1 : 0);
}

// 游戏线程执行：把本场锁定值改成用户选择，改视图模型 viewSkinId，再让控制器重读一次。
static void AcThemeApplySwitchNow()
{
    if (!AcThemeEnabled() || AcThemeIsOff()) return;
    if (!g_acThemeWant[0]) return;

    snprintf(g_acThemeBattleId, sizeof(g_acThemeBattleId), "%s", g_acThemeWant);
    AcThemeSetBattleStr(NewStr(g_acThemeBattleId));
    Log("[ac] 局内切换：本场锁定 -> %s", g_acThemeBattleId);

    if (g_acThemeBattleStr && AcObjReadable(g_acViewModelRef))
    {
        AcWriteModelSkin(g_acViewModelRef, g_acThemeBattleStr);
        Log("[ac] 局内切换：视图模型 viewSkinId 已改");
    }
    else
    {
        Log("[ac] 局内切换：还没有视图模型实例（没在战斗界面里）");
    }

    // 旧版行为：改完 viewSkinId 后主动让控制器重读一次样式。
    const unsigned long now = GetTickCount();
    const bool fresh = g_battleUiTick && (now - g_battleUiTick < 5000);
    if (fresh && AcObjReadable(g_battleUiRef) && g_mRefreshVariantSkin)
    {
        ir::Invoke(g_mRefreshVariantSkin, g_battleUiRef, nullptr);
        Log("[ac] 局内切换：已触发 _RefreshVariantSkin");
    }
    else
    {
        Log("[ac] 局内切换：控制器不新鲜（%lu ms 未刷新），留到下一场生效",
            (unsigned long)(now - g_battleUiTick));
    }
    AcThemeRefreshEmotionalNow();
}

static void AcThemeTick()
{
    if (!AcThemeEnabled() || AcThemeIsOff()) return;
    // ★ 这里**什么都不做**。
    //   实测：在 tick 里主动调 _RefreshVariantSkin 会崩
    //   （0x29FF56E = _RefreshVariantSkin+0xCE，它内部重新 Load + 铺 applier 时炸）。
    //   能正常生效的只有一条路径：游戏自己在 _ApplyData 之后去刷新。
    //   所以主题的注入点只有 DetourApplyData 里那一次 viewSkinId 赋值，tick 不插手。
    static int s_n = 0;
    if (s_n < 1) { ++s_n; Log("[ac] 主题：tick 不介入（只由 _ApplyData 注入 viewSkinId）"); }
}

// IsSkinVisible 的空指针守卫：游戏没判空，这里补上（否则 GetSkinData 返 null 就崩）
static void *g_origIsSkinVisible = nullptr;
static MethodInfo *g_mIsSkinVisible = nullptr;
static bool DetourIsSkinVisible(void *skinData)
{
    typedef bool (*Fn)(void *);
    Fn o = (Fn)g_origIsSkinVisible;
    if (!Plausible(skinData))
    {
        static int s_n = 0;
        if (s_n < 5) { ++s_n; Log("[ac] IsSkinVisible(null) -> false（已挡掉一次崩溃）"); }
        return false;
    }
    const bool real = o ? o(skinData) : false;
    if (real) return true;
    if (AcThemeEnabled() && !AcThemeIsOff())
    {
        Il2CppString *sid = *(Il2CppString **)((const char *)skinData + 0x10);
        if (Plausible(sid))
        {
            char buf[64] = { 0 };
            CsToUtf8(sid, buf, sizeof(buf));
            if (buf[0] &&
                ((g_acThemeBattleId[0] && strcmp(buf, g_acThemeBattleId) == 0) ||
                 (g_acThemeWant[0] && strcmp(buf, g_acThemeWant) == 0)))
            {
                static int s_ov = 0;
                if (s_ov < 8)
                {
                    ++s_ov;
                    Log("[ac] IsSkinVisible(%s) 原=false -> 覆盖为 true（已下架/未拥有主题放行）", buf);
                }
                return true;
            }
        }
    }
    return false;
}

// 观察 GetSkinData(string)：返回 null 时把 id / 是否在我们的实时表里 / 字典规模都打出来。
// 这一步是为了回答「为什么查不到」：是 id 不对，还是战斗侧根本还没建好那张表。
static void *g_origGetSkinData = nullptr;
static void *DetourGetSkinData(void *skinId)
{
    typedef void *(*Fn)(void *);
    Fn o = (Fn)g_origGetSkinData;
    void *r = o ? o(skinId) : nullptr;
    if (!Plausible(r))
    {
        static int s_n = 0;
        if (s_n < 8)
        {
            ++s_n;
            char id[64] = { 0 };
            CsToUtf8((Il2CppString *)skinId, id, sizeof(id));
            bool inLive = false;
            for (int i = 0; i < (int)g_acThemeN; ++i)
                if (!strcmp(g_acTheme[i].id, id)) { inLive = true; break; }

            // 战斗侧字典：AutoChessDataCenter(+0xF8 前是 gameData) → +0x20 → +0xD8 skinDataDict
            int dictCnt = -1;
            void *dictPtr = nullptr;
            if (AcCenterInstMethod())
            {
                void *c = ir::Invoke(AcCenterInstMethod(), nullptr, nullptr);
                if (Plausible(c))
                {
                    void *gd = *(void **)((char *)c + 0x20);
                    if (Plausible(gd))
                    {
                        dictPtr = *(void **)((char *)gd + 0xD8);
                        if (Plausible(dictPtr))
                        {
                            Il2CppApi &api = ir::Api();
                            FieldInfo *fc = api.il2cpp_class_get_field_from_name
                                                ? api.il2cpp_class_get_field_from_name(*(Il2CppClass **)dictPtr, "_count")
                                                : nullptr;
                            if (fc) dictCnt = *(int *)((char *)dictPtr + api.il2cpp_field_get_offset(fc));
                        }
                    }
                }
            }
            Log("[ac] GetSkinData 返回 null：id=\"%s\" 在实时表=%d dict=%p 条数=%d",
                id[0] ? id : "(空)", inLive ? 1 : 0, dictPtr, dictCnt);
        }
    }
    return r;
}

static bool AcSkinIdValid(Il2CppString *sid)
{
    if (!Plausible(sid)) return false;
    typedef void *(*Fn)(void *);
    Fn gsd = (Fn)g_origGetSkinData;
    if (!gsd) return true;
    return Plausible(gsd((void *)sid));
}
static void AcThemeSaveSelect()
{
    // 和所有其它设置一样，写进 arktools.ini 的 [Theme] 段
    char body[256];
    snprintf(body, sizeof(body), "select=%s\r\ntrap=%s\r\n", g_acThemeWant, g_acThemeWantTrap);
    IniWriteSection("Theme", body);
    Log("[ac] 主题选择已保存 -> arktools.ini [Theme] select=%s", g_acThemeWant);
}

static void AcThemeLoadSelect()
{
    if (g_acThemeWant[0]) return;

    char sel[64] = { 0 }, trap[64] = { 0 };
    IniReadSectionKV("Theme", "select", sel, sizeof(sel));
    IniReadSectionKV("Theme", "trap", trap, sizeof(trap));

    if (!sel[0])
    {
        // 兼容旧文件 actheme_sel.txt（格式：select \t trap）
        char path[MAX_PATH] = { 0 };
        if (ArkPathA(path, MAX_PATH, "actheme_sel.txt") && path[0])
        {
            FILE *f = fopen(path, "rt");
            if (f)
            {
                char line[200] = { 0 };
                if (fgets(line, sizeof(line), f))
                {
                    char *nl = strpbrk(line, "\r\n");
                    if (nl) *nl = 0;
                    char *tab = strchr(line, '\t');
                    if (tab) { *tab = 0; snprintf(trap, sizeof(trap), "%s", tab + 1); }
                    snprintf(sel, sizeof(sel), "%s", line);
                }
                fclose(f);
            }
        }
    }
    if (!sel[0]) return;

    snprintf(g_acThemeWant, sizeof(g_acThemeWant), "%s", sel);
    snprintf(g_acThemeWantTrap, sizeof(g_acThemeWantTrap), "%s", trap);
    snprintf(g_acThemeCur, sizeof(g_acThemeCur), "%s", g_acThemeWant);
    AcThemeSetWantStr(NewStr(g_acThemeWant));
    if (g_acThemeWantTrap[0]) AcThemeSetWantTrapStr(NewStr(g_acThemeWantTrap));
    Log("[ac] 恢复上次的主题选择 -> %s（trap=%s）", g_acThemeWant,
        g_acThemeWantTrap[0] ? g_acThemeWantTrap : "无");
}

static void DoAcSelect()
{
    // 1) 记下本地选择；缓存里没有就先刷一次（会顺带取到 skinTrapId）
    snprintf(g_acThemeWant, sizeof(g_acThemeWant), "%s", g_acSelectId);
    g_acThemeWantTrap[0] = 0;
    AcThemeSetWantTrapStr(nullptr);
    AcThemeSetWantStr(nullptr);
    if ((int)g_acThemeN <= 0) AcThemeCollect();

    // 2) 主题 id 本身就是要交给游戏的 skinId；再找出它的 skinTrapId
    if (g_acThemeWant[0]) AcThemeSetWantStr(NewStr(g_acThemeWant));
    for (int i = 0; i < (int)g_acThemeN; ++i)
    {
        if (!strcmp(g_acTheme[i].id, g_acThemeWant))
        {
            snprintf(g_acThemeWantTrap, sizeof(g_acThemeWantTrap), "%s", g_acTheme[i].trapId);
            break;
        }
    }
    if (g_acThemeWantTrap[0]) AcThemeSetWantTrapStr(NewStr(g_acThemeWantTrap));

    // 3) 让缓存里的「当前主题」显示成本地选择
    snprintf(g_acThemeCur, sizeof(g_acThemeCur), "%s", g_acThemeWant);

    // 4) 落盘：下一把（甚至下次启动）继续用这套
    AcThemeSaveSelect();

    // 5) 局内切换：这里只发请求。
    //    ★ DoAcSelect 跑在 Worker 线程（WebRunPendingJob），绝对不能在这里碰托管对象；
    //      真正执行放到游戏线程的 ArkDeployPump → AcThemeApplySwitchNow()。
    AcThemeSyncBattleId();
    InterlockedExchange(&g_acThemeSwitchReq, 1);
    Log("[ac] 局内切换请求已登记 -> %s（等游戏线程执行）", g_acThemeWant);
    const int hit = ApplyAcThemeToScene();

    Log("[ac] 主题已选中 -> %s（本场锁定 %s，写入 %d 处）", g_acThemeWant,
        g_acThemeBattleId[0] ? g_acThemeBattleId : "(未锁定)", hit);
    Log("[ac] 主题已本地覆盖 -> %s（skinTrapId=%s）", g_acThemeWant,
        g_acThemeWantTrap[0] ? g_acThemeWantTrap : "(空，该主题无专属陷阱)");
}


// ================================================================
// 卫戍协议「盟约」局内叠层
//
// 数据链（已按 dump.cs 核对）：
//   AutoChessDataCenter.get_instanceOrNull()        RVA 0xB5C290  (static)
//     → +0xF8  playerDataModel  (AutoChessPlayerDataModel)
//     → GetPlayerData(selfPlayerIndex)              RVA 0xC27420
//     → ScenePlayerData
//     → AddBondCount(bondId, count, isTmp, out ret) RVA 0xC31B30
//
// 层数真正存在 ScenePlayerData 里。证据：ActionNode
// AutoChessAssignBondStackCntToBB._GetBondStackCnt 的参数就是
// ScenePlayerData —— 战斗判定读这份**本地**数据，不是 Server 命名空间里
// 那份带 Read/Write 的协议镜像（改镜像只影响 UI）。
//
// ScenePlayerData 是嵌套类，按名字查类不稳，方法统一从实际对象的 klass 解析。
// ================================================================
#define AC_BOND_MAX 64
struct AcBondRow { char id[40]; char name[64]; int total, persist, tmp, noStack, active; };
static AcBondRow g_acBond[AC_BOND_MAX];
static volatile LONG g_acBondN = 0;
static volatile LONG g_acBondListReq = 0;
static volatile LONG g_acBondSetReq = 0;
static volatile LONG g_acBondSetTick = 0;
static char g_acBondSetId[40] = { 0 };
static volatile LONG g_acBondWantPersist = -1;
static volatile LONG g_acBondWantTmp = -1;
static volatile LONG g_acBondClearMode = 0;
static volatile LONG g_acBondResult = -1;
static volatile LONG g_acBondOk = 0;
static volatile LONG g_acInBattle = 0;
static volatile LONG g_acWasInBattle = 0;
static volatile LONG g_acRefreshIsSelf = 0;
static void *g_acSelfSpdCached = nullptr;
static volatile LONG g_acSelfIdxCached = -1;

static Il2CppClass *g_acCenterCls = nullptr;
static MethodInfo *g_mAcCenterInst = nullptr;   // AutoChessDataCenter.get_instanceOrNull
static MethodInfo *g_mAcGetPlayerData = nullptr;// AutoChessPlayerDataModel.GetPlayerData(int)
static MethodInfo *AcCenterInstMethod() { return g_mAcCenterInst; }
static MethodInfo *g_mAcAddBond = nullptr;      // ScenePlayerData.AddBondCount
static MethodInfo *g_mAcBondAll = nullptr;      // GetBondStackCount
static MethodInfo *g_mAcBondPersist = nullptr;  // GetBondStackPersistCount
static MethodInfo *g_mAcBondTmp = nullptr;      // GetBondStackTmpCount
static MethodInfo *g_mAcRefreshBonds = nullptr; // RefreshBonds
static MethodInfo *g_mAcBondActive = nullptr;   // BondIsActive
static size_t g_offCenterPdm = 0xF8;
static size_t g_offCenterSelfIdx = 0x38;
static size_t g_offSceneActiveBonds = 0xA0;

static Il2CppClass *g_kAcGameMgr = nullptr;
static MethodInfo  *g_mAcGameMgrInst = nullptr;     // AutoChessGameManager.get_instanceOrNull(0)
static size_t       g_offAcGmStatus = 0x38;         // AutoChessGameManager.gameStatus
static Il2CppClass *g_kAcGameStatus = nullptr;
static MethodInfo  *g_mAcStatusInst = nullptr;      // AutoChessGameStatus.get_instanceOrNull(0)
static MethodInfo  *g_mAcInSelfBattle = nullptr;    // AutoChessGameStatus.get_inSelfBattleState(0)
static MethodInfo  *g_mAcInBossBattle = nullptr;    // AutoChessGameStatus.get_inBossBattleState(0)
static void        *g_origAcRefreshBoard = nullptr; // DataConverter.Refresh(BoardStatus, ScenePlayerRunTimeData)
static void        *g_origAcRefreshPrep  = nullptr; // DataConverter.Refresh(PreparationStatus, ScenePlayerRunTimeData)
static void        *g_origAcRefreshDep   = nullptr; // DataConverter.Refresh(PlayerDeploymentInfo, ScenePlayerRunTimeData)
static void        *g_origAcRefreshBond  = nullptr; // DataConverter.Refresh(AutoChessBattleChessBondInfo, GarrisonBond)

// ---------------------------------------------------------------
// 卫戍主题缓存（实现在这里，因为要用上面的 g_mAcCenterInst）
//   AutoChessDataCenter+0x20 gameData → +0xD8 skinDataDict
// ---------------------------------------------------------------
static int AcThemeCount() { return (int)g_acThemeN; }
static const char *AcThemeId(int i)
{
    return (i >= 0 && i < (int)g_acThemeN) ? g_acTheme[i].id : "";
}
static const char *AcThemeName(int i)
{
    return (i >= 0 && i < (int)g_acThemeN) ? g_acTheme[i].name : "";
}
static int AcThemeOwned(int i)
{
    return (i >= 0 && i < (int)g_acThemeN) ? (int)g_acTheme[i].own : 0;
}
static const char *AcThemeCur() { return g_acThemeCur[0] ? g_acThemeCur : g_acThemeWant; }
static void AcThemeSetCur(const char *id)
{
    if (!id) return;
    snprintf(g_acThemeCur, sizeof(g_acThemeCur), "%s", id);
}

static int AcThemeCollect()
{
    Il2CppApi &api = ir::Api();
    InterlockedExchange(&g_acThemeN, 0);
    if (!g_mAcCenterInst)
    {
        ArkLogThrottled(0x61637431, "[ac] 主题：没有 AutoChessDataCenter.get_instanceOrNull 句柄");
        return 0;
    }
    void *center = ir::Invoke(g_mAcCenterInst, nullptr, nullptr);
    if (!Plausible(center))
    {
        ArkLogThrottled(0x61637432, "[ac] 主题：AutoChessDataCenter 实例为空（还没进卫戍）");
        return 0;
    }
    void *gameData = *(void **)((const char *)center + 0x20);
    if (!Plausible(gameData))
    {
        ArkLogThrottled(0x61637433, "[ac] 主题：gameData(+0x20) 为空");
        return 0;
    }
    void *dict = *(void **)((const char *)gameData + 0xD8);
    if (!Plausible(dict))
    {
        ArkLogThrottled(0x61637434, "[ac] 主题：skinDataDict(+0xD8) 为空（gameData=%p）", gameData);
        return 0;
    }

    // 已解锁判定 / 当前选择：PlayerDataModel.autochessPerm(+0x140) → skins(+0x40) / skinSelect(+0x38)
    void *perm = AcPerm();
    void *ownDict = Plausible(perm) ? *(void **)((const char *)perm + 0x40) : nullptr;
    MethodInfo *miHas = Plausible(ownDict)
                            ? ir::ClassMethod(*(Il2CppClass **)ownDict, "ContainsKey", 1)
                            : nullptr;
    if (g_acThemeWant[0])
    {
        snprintf(g_acThemeCur, sizeof(g_acThemeCur), "%s", g_acThemeWant);
    }
    else
    {
        g_acThemeCur[0] = 0;
        if (Plausible(perm)) CsToUtf8(*(Il2CppString **)((const char *)perm + 0x38), g_acThemeCur, sizeof(g_acThemeCur));
    }

    Il2CppClass *dc = *(Il2CppClass **)dict;
    FieldInfo *fe = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(dc, "_entries") : nullptr;
    FieldInfo *fc = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(dc, "_count") : nullptr;
    if (!fe || !fc)
    {
        ArkLogThrottled(0x61637435, "[ac] 主题：拿不到字典内部结构");
        return 0;
    }
    void *entries = *(void **)((const char *)dict + api.il2cpp_field_get_offset(fe));
    const int cnt = *(int *)((const char *)dict + api.il2cpp_field_get_offset(fc));
    if (!Plausible(entries) || cnt <= 0 || cnt > 4096)
    {
        ArkLogThrottled(0x61637436, "[ac] 主题：字典条数异常 cnt=%d entries=%p", cnt, entries);
        return 0;
    }

    int n = 0;
    for (int i = 0; i < cnt && n < AC_THEME_MAX; ++i)
    {
        char *e = (char *)entries + 0x20 + (size_t)i * 0x18;
        if (*(int *)e < 0) continue;                     // 空闲槽
        Il2CppString *k = *(Il2CppString **)(e + 0x08);
        void *v = *(void **)(e + 0x10);
        if (!Plausible(k) || !Plausible(v)) continue;
        AcThemeRow *r = &g_acTheme[n];
        memset(r, 0, sizeof(*r));
        CsToUtf8(k, r->id, sizeof(r->id));
        if (!r->id[0]) continue;
        SkinTextOf(v, 0x18, r->name, sizeof(r->name));   // AutoChessSkinData.name
        SkinTextOf(v, 0x28, r->trapId, sizeof(r->trapId)); // AutoChessSkinData.skinTrapId
        if (miHas)
        {
            void *a[1] = { k };
            r->own = UnboxBool(ir::Invoke(miHas, ownDict, a)) ? 1 : 0;
        }
        ++n;
    }
    InterlockedExchange(&g_acThemeN, n);
    InterlockedExchange(&g_acThemeLive, n > 0 ? 1 : 0);
    ArkLogThrottled(0x61637437, "[ac] 主题表刷新：%d 条（当前=%s）", n, g_acThemeCur[0] ? g_acThemeCur : "(空)");
    // 前几条 id 直接打出来：网页上看到的是磁盘旧表，这里才是游戏里真实存在的主题
    {
        char ids[512] = { 0 };
        size_t o = 0;
        for (int i = 0; i < n && i < 12 && o + 52 < sizeof(ids); ++i)
            o += (size_t)snprintf(ids + o, sizeof(ids) - o, "%s%s(%d)",
                                  i ? " " : "", g_acTheme[i].id, (int)g_acTheme[i].own);
        Log("[ac] 主题清单(实时)：%s", ids[0] ? ids : "(空)");
    }
    if (n > 0) AcThemeSaveFile();     // 落盘：下次没进卫戍也能把清单显示出来
    return n;
}

// ---------------------------------------------------------------
// 主题清单落盘 / 读盘
//
// 为什么要：主题定义只在 AutoChessDataCenter 存在时拿得到（也就是必须在卫戍里），
// 否则页面永远是空的。把成功拿到的清单存一份到工作区，下次启动先读盘，
// 页面就有内容；进卫戍后再用真数据覆盖（届时 own 状态才是准的）。
// 格式：每行  id \t name
// ---------------------------------------------------------------
static void AcThemeSaveFile()
{
    char path[MAX_PATH] = { 0 };
    if (!ArkPathA(path, MAX_PATH, "acthemes.tsv") || !path[0]) return;
    FILE *f = fopen(path, "wt");
    if (!f) return;
    const int n = (int)g_acThemeN;
    for (int i = 0; i < n; ++i)
        fprintf(f, "%s\t%s\t%s\n", g_acTheme[i].id, g_acTheme[i].name, g_acTheme[i].trapId);
    fclose(f);
}

static void AcThemeLoadFile()
{
    if ((int)g_acThemeN > 0) return;
    char path[MAX_PATH] = { 0 };
    if (!ArkPathA(path, MAX_PATH, "acthemes.tsv") || !path[0]) return;
    FILE *f = fopen(path, "rt");
    if (!f) return;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof(line), f) && n < AC_THEME_MAX)
    {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char *nl = strpbrk(tab + 1, "\r\n");
        if (nl) *nl = 0;
        if (!line[0]) continue;
        AcThemeRow *r = &g_acTheme[n];
        memset(r, 0, sizeof(*r));
        snprintf(r->id, sizeof(r->id), "%s", line);
        char *tab2 = strchr(tab + 1, '\t');
        if (tab2)
        {
            *tab2 = 0;
            snprintf(r->trapId, sizeof(r->trapId), "%s", tab2 + 1);
        }
        snprintf(r->name, sizeof(r->name), "%s", tab + 1);
        r->own = 0;
        ++n;
    }
    fclose(f);
    if (n > 0)
    {
        InterlockedExchange(&g_acThemeN, n);
        Log("[ac] 主题表从磁盘载入 %d 条（进卫戍后会用真数据覆盖）", n);
    }
}

// ---------------------------------------------------------------
// 层数覆盖表 + getter 接管
//
// 为什么必须 hook：AddBondCount 改的是 ScenePlayerData.garrisonBonds(+0x98)
// 里的 GarrisonBond{isActive+0x1C, stackPersistCnt+0x20, stackTmpCnt+0x24,
// stackCnt+0x28}。这份是**本地对象**，进战斗时数据同步会把它重建，
// 于是改动被覆盖——实测「只能显示一会儿」就是这个原因。
//
// 而战斗判定读层数的路径是（反汇编 AutoChessAssignBondStackCntToBB.
// _GetBondStackCnt @0x10926B0）：
//     call BondIsActive(bondId)        0xC31CD0
//     call GetBondStackCount(bondId)   0xC31E50   ← 累加进效果
//
// 所以直接把这两个 getter 接管：无论底层数据怎么重建，判定读到的都是
// 我们设定的值。同时仍调一次 AddBondCount，让 UI 原始数据尽量同步。
// ---------------------------------------------------------------
#define BOND_OVR_MAX 64
struct AcBondOvr
{
    char id[40];
    int  deltaPersist;   // 永久层数差值偏移（不锁死数值，随原生加减同步变动）
    int  deltaTmp;       // 临时层数差值偏移（战斗结束后自动清零）
    int  onGb;           // 1 = 偏移已直接写在 GarrisonBond 上（getter 直接返回原值，不重复叠加）
};
static AcBondOvr g_bondOvr[BOND_OVR_MAX];
static volatile LONG g_bondOvrN = 0;
static void *g_origBondAll = nullptr;      // GetBondStackCount
static void *g_origBondPersist = nullptr;  // GetBondStackPersistCount
static void *g_origBondTmp = nullptr;      // GetBondStackTmpCount
static void *g_origBondActive = nullptr;   // BondIsActive
static volatile LONG g_bondHookTried = 0;

static void *AcFindGarrisonBond(void *spd, const char *bondId);

static int ClampBond(int v)
{
    if (v < 0) return 0;
    if (v > 999) return 999;
    return v;
}

static int BondOvrFind(const char *id)
{
    if (!id || !id[0]) return -1;
    const int n = (int)g_bondOvrN;
    for (int i = 0; i < n; ++i)
        if (strcmp(g_bondOvr[i].id, id) == 0) return i;
    return -1;
}

static void BondOvrRemoveAt(int idx)
{
    const int n = (int)g_bondOvrN;
    if (idx < 0 || idx >= n) return;
    for (int i = idx; i + 1 < n; ++i) g_bondOvr[i] = g_bondOvr[i + 1];
    memset(&g_bondOvr[n - 1], 0, sizeof(g_bondOvr[n - 1]));
    InterlockedExchange(&g_bondOvrN, n - 1);
}

static int BondOvrAddDelta(const char *id, int stepP, int stepT, int onGb)
{
    if (!id || !id[0]) return -1;
    int idx = BondOvrFind(id);
    if (idx < 0)
    {
        if (stepP == 0 && stepT == 0) return -1;
        const int cnt = (int)g_bondOvrN;
        if (cnt >= BOND_OVR_MAX) return -1;
        idx = cnt;
        memset(&g_bondOvr[idx], 0, sizeof(g_bondOvr[idx]));
        snprintf(g_bondOvr[idx].id, sizeof(g_bondOvr[idx].id), "%s", id);
        g_bondOvrN = cnt + 1;
    }
    g_bondOvr[idx].deltaPersist += stepP;
    g_bondOvr[idx].deltaTmp += stepT;
    if (g_bondOvr[idx].deltaPersist > 999)  g_bondOvr[idx].deltaPersist = 999;
    if (g_bondOvr[idx].deltaPersist < -999) g_bondOvr[idx].deltaPersist = -999;
    if (g_bondOvr[idx].deltaTmp > 999)      g_bondOvr[idx].deltaTmp = 999;
    if (g_bondOvr[idx].deltaTmp < -999)     g_bondOvr[idx].deltaTmp = -999;
    g_bondOvr[idx].onGb = onGb;
    if (g_bondOvr[idx].deltaPersist == 0 && g_bondOvr[idx].deltaTmp == 0)
    {
        BondOvrRemoveAt(idx);
        return -1;
    }
    return idx;
}

static void BondOvrRollbackGb(void *spd, const AcBondOvr &e)
{
    if (!e.onGb || !Plausible(spd)) return;
    void *gb = AcFindGarrisonBond(spd, e.id);
    if (!Plausible(gb)) return;
    int np = ClampBond(*(int *)((char *)gb + 0x20) - e.deltaPersist);
    int nt = ClampBond(*(int *)((char *)gb + 0x24) - e.deltaTmp);
    *(int *)((char *)gb + 0x20) = np;
    *(int *)((char *)gb + 0x24) = nt;
    *(int *)((char *)gb + 0x28) = ClampBond(np + nt);
}

static void BondOvrClear(void *spd, const char *id)
{
    if (!id || !id[0])
    {
        const int n = (int)g_bondOvrN;
        for (int i = 0; i < n; ++i) BondOvrRollbackGb(spd, g_bondOvr[i]);
        InterlockedExchange(&g_bondOvrN, 0);
        memset(g_bondOvr, 0, sizeof(g_bondOvr));
        return;
    }
    int idx = BondOvrFind(id);
    if (idx < 0) return;
    BondOvrRollbackGb(spd, g_bondOvr[idx]);
    BondOvrRemoveAt(idx);
}

static void BondOvrClearTmpOnBattleEnd(void *spd)
{
    const int n = (int)g_bondOvrN;
    if (n <= 0) return;
    int cleared = 0;
    int w = 0;
    for (int i = 0; i < n; ++i)
    {
        if (g_bondOvr[i].deltaTmp != 0)
        {
            if (g_bondOvr[i].onGb && Plausible(spd))
            {
                void *gb = AcFindGarrisonBond(spd, g_bondOvr[i].id);
                if (Plausible(gb))
                {
                    int nt = ClampBond(*(int *)((char *)gb + 0x24) - g_bondOvr[i].deltaTmp);
                    *(int *)((char *)gb + 0x24) = nt;
                    *(int *)((char *)gb + 0x28) = ClampBond(*(int *)((char *)gb + 0x20) + nt);
                }
            }
            g_bondOvr[i].deltaTmp = 0;
            ++cleared;
        }
        if (g_bondOvr[i].deltaPersist != 0 || g_bondOvr[i].deltaTmp != 0)
        {
            if (w != i) g_bondOvr[w] = g_bondOvr[i];
            ++w;
        }
    }
    for (int i = w; i < n; ++i)
        memset(&g_bondOvr[i], 0, sizeof(g_bondOvr[i]));
    InterlockedExchange(&g_bondOvrN, w);
    if (cleared > 0)
        Log("[ac] 战斗结束，已清理 %d 项临时盟约偏移，保留 %d 项永久偏移", cleared, w);
}

static bool AcIsSelfSpd(void *self)
{
    if (!Plausible(self)) return false;
    void *cached = g_acSelfSpdCached;
    if (cached)
    {
        if (self == cached) return true;
        const int si = (int)g_acSelfIdxCached;
        if (si >= 0) return *(const int *)((const char *)self + 0x10) == si;
    }
    return true;
}

static void *AcGetGameManager()
{
    if (!g_mAcGameMgrInst) return nullptr;
    void *gm = ir::Invoke(g_mAcGameMgrInst, nullptr, nullptr);
    return Plausible(gm) ? gm : nullptr;
}

static int AcIsInBattle()
{
    void *st = nullptr;
    if (void *gm = AcGetGameManager())
        st = *(void **)((const char *)gm + g_offAcGmStatus);
    else if (g_mAcStatusInst)
        st = ir::Invoke(g_mAcStatusInst, nullptr, nullptr);
    if (!Plausible(st)) return 0;
    if (g_mAcInSelfBattle)
    {
        Il2CppObject *o = ir::Invoke(g_mAcInSelfBattle, st, nullptr);
        if (o && UnboxBool(o)) return 1;
    }
    if (g_mAcInBossBattle)
    {
        Il2CppObject *o = ir::Invoke(g_mAcInBossBattle, st, nullptr);
        if (o && UnboxBool(o)) return 1;
    }
    return 0;
}

// GetBondStackPersistCount(bondId) → int
// 当偏移已直接写入 GarrisonBond (onGb==1) 时直接透传原函数，确保数值随战局自然加减不锁死；
// 仅在 GarrisonBond 尚未建立 (onGb==0) 时叠加差值兜底。
static int DetourBondPersist(void *self, Il2CppString *bondId)
{
    typedef int (*Fn)(void *, Il2CppString *);
    Fn orig = (Fn)g_origBondPersist;
    int base = orig ? orig(self, bondId) : 0;
    if (g_bondOvrN > 0 && AcIsSelfSpd(self))
    {
        char id[40] = { 0 };
        if (Plausible(bondId)) CsToUtf8(bondId, id, sizeof(id));
        int idx = BondOvrFind(id);
        if (idx >= 0 && !g_bondOvr[idx].onGb && g_bondOvr[idx].deltaPersist != 0)
            return ClampBond(base + g_bondOvr[idx].deltaPersist);
    }
    return base;
}

// GetBondStackTmpCount(bondId) → int
static int DetourBondTmp(void *self, Il2CppString *bondId)
{
    typedef int (*Fn)(void *, Il2CppString *);
    Fn orig = (Fn)g_origBondTmp;
    int base = orig ? orig(self, bondId) : 0;
    if (g_bondOvrN > 0 && AcIsSelfSpd(self))
    {
        char id[40] = { 0 };
        if (Plausible(bondId)) CsToUtf8(bondId, id, sizeof(id));
        int idx = BondOvrFind(id);
        if (idx >= 0 && !g_bondOvr[idx].onGb && g_bondOvr[idx].deltaTmp != 0)
            return ClampBond(base + g_bondOvr[idx].deltaTmp);
    }
    return base;
}

// GetBondStackCount(bondId) → int（永久 + 临时，上限 999 与原版 AddBondCount 一致）
static int DetourBondAll(void *self, Il2CppString *bondId)
{
    typedef int (*Fn)(void *, Il2CppString *);
    Fn origAll = (Fn)g_origBondAll;
    Fn origP   = (Fn)g_origBondPersist;
    Fn origT   = (Fn)g_origBondTmp;
    if (g_bondOvrN > 0 && AcIsSelfSpd(self))
    {
        char id[40] = { 0 };
        if (Plausible(bondId)) CsToUtf8(bondId, id, sizeof(id));
        int idx = BondOvrFind(id);
        if (idx >= 0 && !g_bondOvr[idx].onGb &&
            (g_bondOvr[idx].deltaPersist != 0 || g_bondOvr[idx].deltaTmp != 0))
        {
            int p = ClampBond((origP ? origP(self, bondId) : 0) + g_bondOvr[idx].deltaPersist);
            int t = ClampBond((origT ? origT(self, bondId) : 0) + g_bondOvr[idx].deltaTmp);
            return ClampBond(p + t);
        }
    }
    return origAll ? origAll(self, bondId) : 0;
}

// BondIsActive(bondId) → bool
static bool DetourBondActive(void *self, Il2CppString *bondId)
{
    typedef bool (*Fn)(void *, Il2CppString *);
    Fn orig = (Fn)g_origBondActive;
    bool base = orig ? orig(self, bondId) : false;
    if (base) return true;
    if (g_bondOvrN > 0 && AcIsSelfSpd(self))
    {
        char id[40] = { 0 };
        if (Plausible(bondId)) CsToUtf8(bondId, id, sizeof(id));
        int idx = BondOvrFind(id);
        if (idx >= 0 && !g_bondOvr[idx].onGb &&
            (g_bondOvr[idx].deltaPersist > 0 || g_bondOvr[idx].deltaTmp > 0))
            return true;
    }
    return false;
}

// AddBondCount(bondId, count, isTmp, out result) —— 所有加层的共同出口。
// 卫戍「持续叠加」这类特质的本质是 ActionNode AutoChessAddBondStackCount
// （RVA 0x109D710，_countDefault+0x20 = 8、_countKey+0x28、_isTemp+0x30），
// 它最终经由加层出口把层数写进 GarrisonBond。改配置对象只对新实例有效，
// 所以在出口处按倍率放大 count 更可靠，且对所有加层来源一起生效。
static void *g_origAddBond = nullptr;
static volatile LONG g_bondBoost = 1;   // 加层倍率，1 = 不放大

// 手动往 garrisonBonds(+0x98) 里的 GarrisonBond 加层。
// 用于 AddBondCount 因为 isActive=0 而拒绝的情况（灰喉「获得时 +2 层精准」就是这种：
// 触发那一刻精准盟约还没激活，原函数直接返回 false，层数一点没加）。
//   GarrisonBond: bondId+0x10  charCnt+0x18  isActive+0x1C
//                 stackPersistCnt+0x20  stackTmpCnt+0x24  stackCnt+0x28
static int AcManualAddBond(void *spd, const char *bondId, int count, bool isTmp)
{
    if (!Plausible(spd) || !bondId || !bondId[0] || count <= 0) return 0;
    void *list = *(void **)((const char *)spd + 0x98);
    if (!Plausible(list)) return 0;
    Il2CppApi &api = ir::Api();
    Il2CppClass *lc = *(Il2CppClass **)list;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(lc, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(lc, "_size");
    if (!fi || !fs) return 0;
    void *arr = *(void **)((const char *)list + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)list + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 256) return 0;
    for (int i = 0; i < n; ++i)
    {
        void *gb = ((void **)((char *)arr + 0x20))[i];
        if (!Plausible(gb)) continue;
        char gid[40] = { 0 };
        SkinTextOf(gb, 0x10, gid, sizeof(gid));
        if (strcmp(gid, bondId) != 0) continue;
        *(unsigned char *)((char *)gb + 0x1C) = 1;                       // isActive
        int *p = (int *)((char *)gb + (isTmp ? 0x24 : 0x20));
        *p += count;
        if (*p > 999) *p = 999;
        *(int *)((char *)gb + 0x28) =
            *(int *)((char *)gb + 0x20) + *(int *)((char *)gb + 0x24);   // stackCnt = 永久 + 临时
        return 1;
    }
    return 0;
}

static bool DetourAddBond(void *self, Il2CppString *bondId, int count, bool isTmp, int *result)
{
    typedef bool (*Fn)(void *, Il2CppString *, int, bool, int *);
    Fn orig = (Fn)g_origAddBond;
    const int boost = (int)g_bondBoost;
    int effCount = count;
    if (boost > 1 && count > 0 && count < 100000)
        effCount = count * boost;

    int ovrIdx = -1;
    int hasPendingOvr = 0;
    char id[40] = { 0 };
    if (g_bondOvrN > 0 && count > 0 && count < 100000 && AcIsSelfSpd(self) && Plausible(bondId))
    {
        CsToUtf8(bondId, id, sizeof(id));
        ovrIdx = BondOvrFind(id);
        if (ovrIdx >= 0)
        {
            hasPendingOvr = isTmp ? (g_bondOvr[ovrIdx].deltaTmp != 0) : (g_bondOvr[ovrIdx].deltaPersist != 0);
            if (hasPendingOvr)
            {
                void *gb = AcFindGarrisonBond(self, id);
                if (Plausible(gb))
                {
                    int *slot = (int *)((char *)gb + (isTmp ? 0x24 : 0x20));
                    // 原版 AddBondCount 在当前层数已达 999 时会因 r9d==999 直接返回 false，
                    // 导致外层跳过 ReqAddBondStackCount；临时退 1 使其正常返回 true 并把 999 上报给服务端。
                    if (*slot >= 999) *slot = 998;
                }
            }
        }
    }

    const bool ok = orig ? orig(self, bondId, effCount, isTmp, result) : false;

    // 与「倍数叠层」同原理：外层 AutoChessGarrisonManager.AddBondStackCount 随即会用
    // 真实触发棋子的 sourceInstId + 原始合法 addCount + 本次 result(totalCount) 上报服务端。
    // 服务端据此真实保存 totalCount；此处清掉已合入的本地偏移，避免战后刷新时重复叠加。
    if (ok && hasPendingOvr && ovrIdx >= 0)
    {
        const int idx2 = BondOvrFind(id);
        if (idx2 >= 0)
        {
            if (isTmp) g_bondOvr[idx2].deltaTmp = 0;
            else       g_bondOvr[idx2].deltaPersist = 0;
            if (g_bondOvr[idx2].deltaPersist == 0 && g_bondOvr[idx2].deltaTmp == 0)
                BondOvrRemoveAt(idx2);
            Log("[ac] 借原生触发同步服务端 %s (tmp=%d, totalCount=%d)，已清本地待叠加偏移",
                id, isTmp ? 1 : 0, result ? *result : -1);
        }
    }

    if (boost > 1 && count > 0 && count < 100000)
    {
        if (!id[0] && Plausible(bondId)) CsToUtf8(bondId, id, sizeof(id));
        static int s_n = 0;
        if (s_n < 120)
        {
            ++s_n;
            Log("[ac] AddBondCount(%s, +%d, tmp=%d, boost=%d) ok=%d result=%d",
                id, effCount, isTmp ? 1 : 0, boost, ok ? 1 : 0, result ? *result : -1);
        }
    }
    return ok;
}

// ================================================================
// 干员「获得时 +N 层某某盟约」这类特质的执行体：
//   AutoChessAddCharacterExtraBondCnt.Execute   RVA 0x109DD50
//     +0x10 _additionalExtraBondCntKey
//     +0x18 _defaultAdditionalExtraBondCnt   ← 那个 +4
//     +0x1C _actionTargetType
//     +0x20 _isMinus
//
// 它加的是「干员对盟约的额外贡献数」，和 AddBondCount 是两套东西，
// 所以倍率滑块对「获得时 +N」完全无效（实测设置 10× 后该会话零次
// AddBondCount 调用，层数仍然只 +4）。
// ================================================================
static void *g_origAddExtraBond = nullptr;

static bool DetourAddExtraBond(void *self, void *blackboard, int sourceType, void *snapshot)
{
    typedef bool (*Fn)(void *, void *, int, void *);
    Fn orig = (Fn)g_origAddExtraBond;
    if (Plausible(self))
    {
        int *p = (int *)((char *)self + 0x18);          // _defaultAdditionalExtraBondCnt
        const int boost = (int)g_bondBoost;
        {
            static int s_n = 0;
            if (s_n < 40) { ++s_n; Log("[ac] 获得时加层 原始=%d boost=%d", *p, boost); }
        }
        if (boost > 1 && *p > 0 && *p < 100000) *p *= boost;
    }
    return orig ? orig(self, blackboard, sourceType, snapshot) : false;
}

void ArkWebCmdAcBondBoost(int n)
{
    g_bondBoost = (n < 1) ? 1 : (n > 100 ? 100 : n);   // 上限 100，与网页输入框一致
    Log("[ac] 加层倍率设为 %d×（生效值 %d）", n, (int)g_bondBoost);
}

// ================================================================
// 干员特质「持续叠加」的 +8：AutoChessAddBondStackCount.Execute
//   RVA 0x109D710，节点字段 _countDefault 在 +0x20。
//
// 这个 +8 就存在 _countDefault 里（另一条路是从 _countKey+0x28 读 blackboard）。
// 直接改配置对象不可靠（只对新实例生效），所以在 Execute 入口把 _countDefault
// 改成用户要的值——self 一定是本节点，改 +0x20 不会误伤别的字段。
// 只在原值 >0 时才动，避免把「从 blackboard 读数量」的节点也强行钉死。
// ================================================================
static void *g_origAddBondStack = nullptr;
static volatile LONG g_traitBondAdd = 0;   // 0 = 不改；>0 = 把 +8 换成这个值

static bool DetourAddBondStack(void *self, void *blackboard, int sourceType, void *snapshot)
{
    typedef bool (*Fn)(void *, void *, int, void *);
    Fn orig = (Fn)g_origAddBondStack;
    const int want = (int)g_traitBondAdd;
    if (want > 0 && Plausible(self))
    {
        int *p = (int *)((char *)self + 0x20);
        if (*p > 0 && *p < 100000 && *p != want)
        {
            static int s_lg = 0;
            if (s_lg < 20) { ++s_lg; Log("[ac] 特质加层 %d -> %d", *p, want); }
            *p = want;
        }
    }
    return orig ? orig(self, blackboard, sourceType, snapshot) : false;
}

void ArkWebCmdAcTraitBondAdd(int n)
{
    g_traitBondAdd = (n <= 0) ? 0 : (n > 100000 ? 100000 : n);
}

static void AcInstallBondHooks(Il2CppClass *kc)
{
    if (InterlockedExchange(&g_bondHookTried, 1) || !kc) return;
    MethodInfo *mAll = ir::ClassMethod(kc, "GetBondStackCount", 1);
    MethodInfo *mPer = ir::ClassMethod(kc, "GetBondStackPersistCount", 1);
    MethodInfo *mTmp = ir::ClassMethod(kc, "GetBondStackTmpCount", 1);
    MethodInfo *mAct = ir::ClassMethod(kc, "BondIsActive", 1);
    MethodInfo *mAdd = ir::ClassMethod(kc, "AddBondCount", 4);
    void *fAll = mAll ? *(void **)mAll : nullptr;
    void *fPer = mPer ? *(void **)mPer : nullptr;
    void *fTmp = mTmp ? *(void **)mTmp : nullptr;
    void *fAct = mAct ? *(void **)mAct : nullptr;
    void *fAdd = mAdd ? *(void **)mAdd : nullptr;
    // 已经由启动时的 RVA 直钩装过就不要重复装（重复 hook 会套两层 detour）
    if (fAll && !g_origBondAll)     g_origBondAll     = il2cpp::hook::Detour(fAll, (void *)DetourBondAll);
    if (fPer && !g_origBondPersist) g_origBondPersist = il2cpp::hook::Detour(fPer, (void *)DetourBondPersist);
    if (fTmp && !g_origBondTmp)     g_origBondTmp     = il2cpp::hook::Detour(fTmp, (void *)DetourBondTmp);
    if (fAct && !g_origBondActive)  g_origBondActive  = il2cpp::hook::Detour(fAct, (void *)DetourBondActive);
    if (fAdd && !g_origAddBond)     g_origAddBond     = il2cpp::hook::Detour(fAdd, (void *)DetourAddBond);
    Log("[ac] 盟约 getter 钩子 count=%p persist=%p tmp=%p active=%p add=%p",
        g_origBondAll, g_origBondPersist, g_origBondTmp, g_origBondActive, g_origAddBond);
}

// 按索引取 ScenePlayerData（不依赖 center+0x38 的「自己索引」是否正确）
static void *AcPlayerDataAt(int idx)
{
    if (!g_mAcCenterInst || !g_mAcGetPlayerData) return nullptr;
    void *center = ir::Invoke(g_mAcCenterInst, nullptr, nullptr);
    if (!Plausible(center)) return nullptr;
    void *pdm = *(void **)((const char *)center + g_offCenterPdm);
    if (!Plausible(pdm)) return nullptr;
    int i = idx;
    void *a[1] = { &i };
    return ir::Invoke(g_mAcGetPlayerData, pdm, a);
}

static void *AcSelfScenePlayerData()
{
    if (!g_mAcCenterInst || !g_mAcGetPlayerData) return nullptr;
    void *center = ir::Invoke(g_mAcCenterInst, nullptr, nullptr);
    if (!Plausible(center)) return nullptr;
    void *pdm = *(void **)((const char *)center + g_offCenterPdm);
    if (!Plausible(pdm)) return nullptr;
    int idx = *(int *)((const char *)center + g_offCenterSelfIdx);
    void *a[1] = { &idx };
    void *spd = ir::Invoke(g_mAcGetPlayerData, pdm, a);
    if (!Plausible(spd)) return nullptr;
    g_acSelfSpdCached = spd;
    InterlockedExchange(&g_acSelfIdxCached, *(const int *)((const char *)spd + 0x10));
    Il2CppClass *kc = *(Il2CppClass **)spd;
    AcInstallBondHooks(kc);
    if (!g_mAcAddBond)      g_mAcAddBond      = ir::ClassMethod(kc, "AddBondCount", 4);
    if (!g_mAcBondAll)      g_mAcBondAll      = ir::ClassMethod(kc, "GetBondStackCount", 1);
    if (!g_mAcBondPersist)  g_mAcBondPersist  = ir::ClassMethod(kc, "GetBondStackPersistCount", 1);
    if (!g_mAcBondTmp)      g_mAcBondTmp      = ir::ClassMethod(kc, "GetBondStackTmpCount", 1);
    if (!g_mAcRefreshBonds) g_mAcRefreshBonds = ir::ClassMethod(kc, "RefreshBonds", 0);
    if (!g_mAcBondActive)   g_mAcBondActive   = ir::ClassMethod(kc, "BondIsActive", 1);
    return spd;
}

static int AcBondInt(MethodInfo *m, void *spd, Il2CppString *bid)
{
    if (!m || !spd || !bid) return 0;
    void *a[1] = { bid };
    Il2CppObject *o = ir::Invoke(m, spd, a);
    return o ? ir::UnboxInt(o) : 0;
}

// Il2CppString 长度合理性检查：遍历 Dictionary 时 key 可能是垃圾，
// 直接 CsToUtf8 会按垃圾长度越界读。Il2CppString.length 在 +0x10。
static int PlausibleStr(Il2CppString *s, int maxLen)
{
    if (!Plausible(s)) return 0;
    const int len = *(const int *)((const char *)s + 0x10);
    return (len >= 0 && len <= maxLen);
}

static int AcBondIndexOf(const char *id)
{
    const int n = (int)g_acBondN;
    for (int i = 0; i < n; ++i) if (strcmp(g_acBond[i].id, id) == 0) return i;
    return -1;
}

static void DoAcBondList()
{
    g_acBondN = 0;
    void *spd = AcSelfScenePlayerData();
    const int inB = spd ? AcIsInBattle() : 0;
    InterlockedExchange(&g_acInBattle, inB);
    if (inB)
        InterlockedExchange(&g_acWasInBattle, 1);
    else if (InterlockedExchange(&g_acWasInBattle, 0) != 0)
        BondOvrClearTmpOnBattleEnd(spd);

    static int s_lastLogState = -1;
    static int s_lastLogN = -1;
    static int s_lastLogAct = -1;
    static int s_lastLogInB = -1;
    if (!spd)
    {
        if (s_lastLogState != 0)
        {
            s_lastLogState = 0;
            Log("[ac] 盟约：拿不到 ScenePlayerData（不在卫戍局内？）");
        }
        return;
    }
    Il2CppApi &api = ir::Api();

    // (1) 已激活的：ScenePlayerData.activeBonds(+0xA0) → List<ActAutoChessBondInfo>
    //     这份带 noStack 和显示名，优先采用。
    void *list = *(void **)((const char *)spd + g_offSceneActiveBonds);
    if (Plausible(list))
    {
        Il2CppClass *lc = *(Il2CppClass **)list;
        FieldInfo *fi = api.il2cpp_class_get_field_from_name(lc, "_items");
        FieldInfo *fs = api.il2cpp_class_get_field_from_name(lc, "_size");
        if (fi && fs)
        {
            void *arr = *(void **)((const char *)list + api.il2cpp_field_get_offset(fi));
            const int n = *(const int *)((const char *)list + api.il2cpp_field_get_offset(fs));
            if (Plausible(arr) && n > 0 && n <= 512)
            {
                for (int i = 0; i < n && (int)g_acBondN < AC_BOND_MAX; ++i)
                {
                    void *it = ((void **)((char *)arr + 0x20))[i];
                    if (!Plausible(it)) continue;
                    AcBondRow *r = &g_acBond[g_acBondN];
                    memset(r, 0, sizeof(*r));
                    SkinTextOf(it, 0x10, r->id, sizeof(r->id));       // ActAutoChessBondInfo.bondId
                    if (!r->id[0]) continue;
                    SkinTextOf(it, 0x18, r->name, sizeof(r->name));   // .name
                    r->noStack = (*(unsigned char *)((char *)it + 0x64)) ? 1 : 0;   // .noStack
                    r->active = 1;
                    Il2CppString *bid = NewStr(r->id);
                    if (bid)
                    {
                        r->total = AcBondInt(g_mAcBondAll, spd, bid);
                        r->persist = AcBondInt(g_mAcBondPersist, spd, bid);
                        r->tmp = AcBondInt(g_mAcBondTmp, spd, bid);
                    }
                    g_acBondN = g_acBondN + 1;
                }
            }
            else if (n > 512) Log("[ac] 盟约：activeBonds 条数异常 n=%d", n);
        }
    }

    // (2) 全量补充：AutoChessDataCenter.gameData(+0x20) → AutoChessData.bondInfoDict(+0x40)
    //     Dictionary<string, AutoChessBondInfoData>。**未激活的盟约只在这里**。
    const int activeCnt = (int)g_acBondN;
    int added = 0;
    void *center = ir::Invoke(g_mAcCenterInst, nullptr, nullptr);
    void *gameData = Plausible(center) ? *(void **)((const char *)center + 0x20) : nullptr;
    void *dict = Plausible(gameData) ? *(void **)((const char *)gameData + 0x40) : nullptr;
    if (Plausible(dict))
    {
        Il2CppClass *dc = *(Il2CppClass **)dict;
        FieldInfo *fe = api.il2cpp_class_get_field_from_name(dc, "_entries");
        FieldInfo *fc = api.il2cpp_class_get_field_from_name(dc, "_count");
        if (fe && fc)
        {
            void *entries = *(void **)((const char *)dict + api.il2cpp_field_get_offset(fe));
            const int cnt = *(const int *)((const char *)dict + api.il2cpp_field_get_offset(fc));
            if (Plausible(entries) && cnt > 0 && cnt <= 4096)
            {
                for (int i = 0; i < cnt && (int)g_acBondN < AC_BOND_MAX; ++i)
                {
                    char *e = (char *)entries + 0x20 + (size_t)i * 0x18;
                    if (*(int *)e < 0) continue;                       // 空闲槽
                    Il2CppString *k = *(Il2CppString **)(e + 0x08);
                    void *v = *(void **)(e + 0x10);
                    if (!PlausibleStr(k, 64) || !Plausible(v)) continue;
                    char id[40] = { 0 };
                    CsToUtf8(k, id, sizeof(id));
                    if (!id[0] || AcBondIndexOf(id) >= 0) continue;    // 已在激活列表里
                    AcBondRow *r = &g_acBond[g_acBondN];
                    memset(r, 0, sizeof(*r));
                    snprintf(r->id, sizeof(r->id), "%s", id);
                    SkinTextOf(v, 0x28, r->name, sizeof(r->name));     // AutoChessBondInfoData.name
                    Il2CppString *bid = NewStr(r->id);
                    if (bid)
                    {
                        r->total = AcBondInt(g_mAcBondAll, spd, bid);
                        r->persist = AcBondInt(g_mAcBondPersist, spd, bid);
                        r->tmp = AcBondInt(g_mAcBondTmp, spd, bid);
                        if (g_mAcBondActive)
                        {
                            void *a[1] = { bid };
                            Il2CppObject *o = ir::Invoke(g_mAcBondActive, spd, a);
                            r->active = (o && UnboxBool(o)) ? 1 : 0;
                        }
                    }
                    g_acBondN = g_acBondN + 1;
                    ++added;
                }
            }
        }
    }
    if (s_lastLogState != 1 || s_lastLogN != (int)g_acBondN || s_lastLogAct != activeCnt || s_lastLogInB != inB)
    {
        s_lastLogState = 1;
        s_lastLogN = (int)g_acBondN;
        s_lastLogAct = activeCnt;
        s_lastLogInB = inB;
        Log("[ac] 盟约 %d 条（激活 %d / 表内补充 %d / inBattle=%d）",
            (int)g_acBondN, activeCnt, added, inB);
    }
}

static void *AcFindGarrisonBond(void *spd, const char *bondId)
{
    if (!Plausible(spd) || !bondId || !bondId[0]) return nullptr;
    void *list = *(void **)((const char *)spd + 0x98);   // ListDict<string, GarrisonBond> : List<KeyValuePair<string, GarrisonBond>>
    if (!Plausible(list)) return nullptr;
    Il2CppApi &api = ir::Api();
    Il2CppClass *lc = *(Il2CppClass **)list;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(lc, "_items") : nullptr;
    FieldInfo *fs = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(lc, "_size") : nullptr;
    if (!fi || !fs || !api.il2cpp_field_get_offset) return nullptr;
    void *arr = *(void **)((const char *)list + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)list + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 256) return nullptr;
    int stride = api.il2cpp_array_element_size ? (int)api.il2cpp_array_element_size(*(Il2CppClass **)arr) : 16;
    if (stride < 8 || stride > 64) stride = 16;
    for (int i = 0; i < n; ++i)
    {
        const char *elem = (const char *)arr + 0x20 + (size_t)i * (size_t)stride;
        void *gb = (stride >= 16) ? *(void **)(elem + 8) : *(void **)elem;
        if (!Plausible(gb)) continue;
        char id[40] = { 0 };
        SkinTextOf(gb, 0x10, id, sizeof(id));
        if (strcmp(id, bondId) == 0) return gb;
    }
    return nullptr;
}

// 公共包装：BoardStatus / PreparationStatus / PlayerDeploymentInfo 三类刷新包的 +0x10 均为 uidIndex。
// 仅在 uidIndex == 己方 playerIndex 时置位 g_acRefreshIsSelf，使内层 DetourAcRefreshBond 精确回填偏移。
static void AcRunRefreshWithSelfFlag(void *origFn, void *from, void *to, void *mi)
{
    typedef void (*Fn)(void *, void *, void *);
    Fn orig = (Fn)origFn;

    if (g_bondOvrN > 0)
    {
        const int inB = AcIsInBattle();
        InterlockedExchange(&g_acInBattle, inB);
        if (inB)
            InterlockedExchange(&g_acWasInBattle, 1);
        else if (InterlockedExchange(&g_acWasInBattle, 0) != 0)
            BondOvrClearTmpOnBattleEnd(AcSelfScenePlayerData());
    }

    int isSelf = 0;
    if (g_bondOvrN > 0 && Plausible(from))
    {
        int si = (int)g_acSelfIdxCached;
        if (si < 0)
        {
            void *spd = AcSelfScenePlayerData();
            if (Plausible(spd)) si = *(const int *)((const char *)spd + 0x10);
        }
        const int uidIdx = *(const int *)((const char *)from + 0x10);
        if (si >= 0 && uidIdx == si) isSelf = 1;
    }

    const LONG prev = InterlockedExchange(&g_acRefreshIsSelf, isSelf);
    if (orig) orig(from, to, mi);
    InterlockedExchange(&g_acRefreshIsSelf, prev);
}

static void DetourAcRefreshBoard(void *from, void *to, void *mi)
{
    AcRunRefreshWithSelfFlag(g_origAcRefreshBoard, from, to, mi);
}

static void DetourAcRefreshPrep(void *from, void *to, void *mi)
{
    AcRunRefreshWithSelfFlag(g_origAcRefreshPrep, from, to, mi);
}

static void DetourAcRefreshDep(void *from, void *to, void *mi)
{
    AcRunRefreshWithSelfFlag(g_origAcRefreshDep, from, to, mi);
}

// 钩住 DataConverter.Refresh(AutoChessBattleChessBondInfo from, GarrisonBond to)
// orig 刚把服务端原始层数写入 to，我们在己方刷新时按差值叠加（raw + delta），
// 既不会在战后回退，也不会把层数锁死在固定值，更不会重复累加或伪造网络包。
static void DetourAcRefreshBond(void *from, void *to, void *mi)
{
    typedef void (*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origAcRefreshBond;
    if (orig) orig(from, to, mi);
    if (!g_acRefreshIsSelf || g_bondOvrN <= 0 || !Plausible(to)) return;

    char id[40] = { 0 };
    SkinTextOf(to, 0x10, id, sizeof(id));
    const int idx = BondOvrFind(id);
    if (idx < 0) return;

    const int rawP = *(const int *)((const char *)to + 0x20);
    const int rawT = *(const int *)((const char *)to + 0x24);
    const int p = ClampBond(rawP + g_bondOvr[idx].deltaPersist);
    const int t = ClampBond(rawT + g_bondOvr[idx].deltaTmp);
    const int s = ClampBond(p + t);
    *(int *)((char *)to + 0x20) = p;
    *(int *)((char *)to + 0x24) = t;
    *(int *)((char *)to + 0x28) = s;
    g_bondOvr[idx].onGb = 1;
    Log("[ac] 刷新叠加偏移 %s: 原始(%d,%d) + 偏移(%+d,%+d) -> (%d,%d)",
        id, rawP, rawT, g_bondOvr[idx].deltaPersist, g_bondOvr[idx].deltaTmp, p, t);
}

static void DoAcBondSet(bool onMainThread)
{
    g_acBondResult = -1;
    g_acBondOk = 0;
    const int clr = (int)g_acBondClearMode;
    void *spd = AcSelfScenePlayerData();
    if (clr)
    {
        BondOvrClear(spd, g_acBondSetId[0] ? g_acBondSetId : nullptr);
        if (Plausible(spd) && onMainThread && g_mAcRefreshBonds)
            ir::Invoke(g_mAcRefreshBonds, spd, nullptr);
        g_acBondOk = 1;
        g_acBondResult = 0;
        Log("[ac] 盟约偏移已清除：%s", g_acBondSetId[0] ? g_acBondSetId : "(全部)");
        DoAcBondList();
        return;
    }
    if (!g_acBondSetId[0]) return;
    if (!spd)
    {
        Log("[ac] 盟约：拿不到 ScenePlayerData（不在卫戍局内），未写入");
        return;
    }
    Il2CppString *s = NewStr(g_acBondSetId);
    if (!s) return;
    const int wantP = (int)g_acBondWantPersist;
    const int wantT = (int)g_acBondWantTmp;

    // 读取当前实际生效的层数（含既有偏移与战局内自然变动），按差值步进，绝不锁死数值
    int curP = AcBondInt(g_mAcBondPersist, spd, s);
    int curT = AcBondInt(g_mAcBondTmp, spd, s);
    int effP = (wantP >= 0) ? ClampBond(wantP) : curP;
    int effT = (wantT >= 0) ? ClampBond(wantT) : curT;
    int stepP = effP - curP;
    int stepT = effT - curT;

    void *gb = AcFindGarrisonBond(spd, g_acBondSetId);
    int touchedGb = 0;
    int gbActive = 0;
    if (Plausible(gb))
    {
        int np = ClampBond(*(int *)((char *)gb + 0x20) + stepP);
        int nt = ClampBond(*(int *)((char *)gb + 0x24) + stepT);
        int ns = ClampBond(np + nt);
        *(int *)((char *)gb + 0x20) = np;
        *(int *)((char *)gb + 0x24) = nt;
        *(int *)((char *)gb + 0x28) = ns;
        gbActive = (*(unsigned char *)((char *)gb + 0x1C)) ? 1 : 0;
        touchedGb = 1;
        effP = np; effT = nt;
    }

    int idx = BondOvrAddDelta(g_acBondSetId, stepP, stepT, touchedGb);
    const int effTot = ClampBond(effP + effT);

    const int inB = AcIsInBattle();
    InterlockedExchange(&g_acInBattle, inB);
    if (inB) InterlockedExchange(&g_acWasInBattle, 1);

    // 仅纯本地刷新 UI，严禁向服务端伪造 ReqAddBondStackCount（会触发服务端校验并立刻判负）
    if (gbActive && g_mAcRefreshBonds && onMainThread)
        ir::Invoke(g_mAcRefreshBonds, spd, nullptr);

    g_acBondOk = 1;
    g_acBondResult = effTot;
    Log("[ac] 盟约 %s -> 永久=%d 临时=%d 总计=%d (步进 %+d/%+d, 累计偏移 %+d/%+d, gb=%d act=%d inBattle=%d)",
        g_acBondSetId, effP, effT, effTot, stepP, stepT,
        idx >= 0 ? g_bondOvr[idx].deltaPersist : 0,
        idx >= 0 ? g_bondOvr[idx].deltaTmp : 0,
        touchedGb, gbActive, inB);
    DoAcBondList();
}

void ArkWebCmdAcBondList() { InterlockedExchange(&g_acBondListReq, 1); }

void ArkWebCmdAcBondSet(const char *bondId, int persistVal, int tmpVal, int clearMode)
{
    snprintf(g_acBondSetId, sizeof(g_acBondSetId), "%s", (bondId && bondId[0]) ? bondId : "");
    g_acBondWantPersist = persistVal;
    g_acBondWantTmp = tmpVal;
    g_acBondClearMode = clearMode ? 1 : 0;
    g_acBondResult = -1;
    g_acBondOk = 0;
    InterlockedExchange(&g_acBondSetTick, (LONG)GetTickCount());
    InterlockedExchange(&g_acBondSetReq, 1);
    ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "web.acbondset");
}

int ArkWebAcBondJson(char *out, int cap)
{
    const int n = (int)g_acBondN;
    int w = snprintf(out, cap,
                     "{\"ok\":1,\"n\":%d,\"boost\":%d,\"ovrN\":%d,\"inBattle\":%d,\"okSet\":%ld,\"result\":%ld,\"bonds\":[",
                     n, (int)g_bondBoost, (int)g_bondOvrN, (int)g_acInBattle,
                     (long)g_acBondOk, (long)g_acBondResult);
    for (int i = 0; i < n && w < cap - 420; ++i)
    {
        int oi = BondOvrFind(g_acBond[i].id);
        int dP = (oi >= 0) ? g_bondOvr[oi].deltaPersist : 0;
        int dT = (oi >= 0) ? g_bondOvr[oi].deltaTmp : 0;
        int ovrP = (dP != 0) ? 1 : 0;
        int ovrT = (dT != 0) ? 1 : 0;
        char en[128], eid[64];
        JsonEsc(en, sizeof(en), g_acBond[i].name);
        JsonEsc(eid, sizeof(eid), g_acBond[i].id);
        w += snprintf(out + w, cap - w,
            "%s{\"id\":\"%s\",\"name\":\"%s\",\"total\":%d,\"persist\":%d,\"tmp\":%d,"
            "\"noStack\":%d,\"active\":%d,\"ovrP\":%d,\"ovrT\":%d,\"dP\":%d,\"dT\":%d}",
            i ? "," : "", eid, en,
            g_acBond[i].total, g_acBond[i].persist, g_acBond[i].tmp,
            g_acBond[i].noStack, g_acBond[i].active, ovrP, ovrT, dP, dT);
    }
    w += snprintf(out + w, cap - w, "]}");
    return w;
}

// ---------------------------------------------------------------- 换肤快照
// 写回前把原值记下来（并钉住，防止被 GC 回收），清空配置时反写回去。
struct SkinSnap { void *obj; int kind; void *oldPtr; };
static SkinSnap g_snap[1024];
static int g_snapN = 0;

static void SkinSnapAdd(void *obj, int kind, void *oldPtr)
{
    if (!Plausible(obj)) return;
    for (int i = 0; i < g_snapN; ++i)
        if (g_snap[i].obj == obj && g_snap[i].kind == kind) return;   // 已记录
    // 卫戍瞬态对象（kind != 1）上限 512，防止多局卫戍把快照槽位填满且长期 pin 住旧局对象
    if (g_snapN >= 1024 || (kind != 1 && g_snapN >= 512)) return;
    if (Plausible(oldPtr) && ArkGcPin) ArkGcPin((Il2CppObject *)oldPtr);
    g_snap[g_snapN].obj = obj;
    g_snap[g_snapN].kind = kind;
    g_snap[g_snapN].oldPtr = oldPtr;
    ++g_snapN;
}

static void SkinSnapRestoreAll()
{
    int n = 0;
    for (int i = 0; i < g_snapN; ++i)
    {
        void *o = g_snap[i].obj;
        if (!AcObjReadable(o)) continue;
        size_t off = (g_snap[i].kind == 1) ? g_offPcSkin
                   : (g_snap[i].kind == 2 ? 0x48 : (g_snap[i].kind == 4 ? g_offSlotSkin : 0x38));
        *(void **)((char *)o + off) = g_snap[i].oldPtr;
        ++n;
    }
    g_snapN = 0;
    Log("[skin] 已还原 %d 处原皮肤", n);
}

// 把某个角色身上已经改过的皮肤还原成原值（快照里只留「不是这个角色」的条目）。
// 快照不记 charId，但 kind=1(PlayerCharacter) / kind=2(ChessSquad) / kind=4(AutoChessSquadSlot) 的对象自身
// 偏移 0x18 就是 charId，能按角色精确挑出来。
static int SkinRestoreChar(const char *charId)
{
    if (!charId || !charId[0]) return 0;
    int restored = 0, keep = 0;
    for (int i = 0; i < g_snapN; ++i)
    {
        void *o = g_snap[i].obj;
        char cid[48] = { 0 };
        if (AcObjReadable(o) && (g_snap[i].kind == 1 || g_snap[i].kind == 2 || g_snap[i].kind == 4))
            SkinTextOf(o, 0x18, cid, sizeof(cid));
        if (cid[0] && strcmp(cid, charId) == 0 && AcObjReadable(o))
        {
            const size_t off = (g_snap[i].kind == 1) ? g_offPcSkin
                             : (g_snap[i].kind == 2 ? 0x48 : (g_snap[i].kind == 4 ? g_offSlotSkin : 0x38));
            *(void **)((char *)o + off) = g_snap[i].oldPtr;
            ++restored;
            continue;                       // 这条快照已用掉，不再保留
        }
        g_snap[keep++] = g_snap[i];
    }
    g_snapN = keep;
    return restored;
}

static int SkinPatchCharObject(void *pc)
{
    Il2CppApi &api = ir::Api();
    if (!Plausible(pc)) return 0;
    char charId[48];
    SkinTextOf(pc, 0x18, charId, sizeof(charId));
    if (!charId[0]) return 0;
    const int ri = SkinFindRule(charId);
    if (ri < 0) return 0;
    Il2CppString *want = SkinStrFor(ri);
    if (!want) return 0;

    int hit2 = 0;
    // ★ 主字段：PlayerCharacter.m_skinId(+0x68)，GetSkinId() 就是返回它
    if (*(void **)((const char *)pc + g_offPcSkin) != (void *)want)
    {
        SkinSnapAdd(pc, 1, *(void **)((const char *)pc + g_offPcSkin));
        *(void **)((const char *)pc + g_offPcSkin) = want;
        ++hit2;
    }

    void *patches = *(void **)((const char *)pc + 0x50);
    // 盯三个实测样本（逻各斯能刷、灰喉/折光不刷），把它们各自走到哪一步打出来
    {
        const char *watch[3] = { "char_4133_logos", "char_367_swllow", "char_499_kaitou" };
        for (int w = 0; w < 3; ++w)
        {
            if (strcmp(charId, watch[w]) != 0) continue;
            static int s_w[3] = { 0, 0, 0 };
            if (s_w[w] < 3)
            {
                ++s_w[w];
                char pv[24] = "-";
                if (Plausible(patches))
                {
                    FieldInfo *fsz = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)patches, "_size");
                    snprintf(pv, sizeof(pv), "n=%d", fsz ? *(int *)((const char *)patches + api.il2cpp_field_get_offset(fsz)) : -1);
                }
                Log("[skin][盯] %s rule=%d skinId改动=%d patches=%p %s", charId, ri, hit2, patches, pv);
            }
            break;
        }
    }
    if (!Plausible(patches)) return hit2;
    Il2CppClass *kl = *(Il2CppClass **)patches;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) return 0;
    void *arr = *(void **)((const char *)patches + api.il2cpp_field_get_offset(fi));
    const int n = *(int *)((const char *)patches + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 16) return hit2;
    int hit = hit2;
    for (int j = 0; j < n; ++j)
    {
        void *patch = ((void **)((const char *)arr + 0x20))[j];
        if (!Plausible(patch)) continue;
        if (*(void **)((const char *)patch + 0x10) != (void *)want)
        {
            *(void **)((const char *)patch + 0x10) = want;
            ++hit;
        }
    }
    return hit;
}

static int SkinWriteThroughEnum()
{
    if (!g_pcCls) return 0;
    static Il2CppObject *buf[1024];
    const int n = ArkGcEnumObjects(g_pcCls, buf, 1024, 0);
    if (n <= 0) return 0;
    int hit = 0;
    for (int i = 0; i < n && i < 1024; ++i)
        hit += SkinPatchCharObject(buf[i]);
    static int s_logged = 0;
    if (!s_logged) { s_logged = 1; Log("[skin] 活体枚举 %d 个 PlayerCharacter，写回 %d 处", n, hit); }
    return hit;
}

// ---------------------------------------------------------------- 写回玩家数据
// 其他 mod 能做到"局外局内都生效"，靠的就是直接改数据，而不是钩一堆读取函数。
// 位置：PlayerData.m_data(+0x20) → troop(+0x30) → chars(+0x28) →
//       PlayerCharacter.tmpl(+0x50) → PlayerCharPatch.skinId(+0x10)
static int SkinWriteThrough()
{
    Il2CppApi &api = ir::Api();
    if (!g_skinOn || g_skinRuleN <= 0) return 0;
    // ★ 常态零开销：只有"刚改过规则/刚切过主题"时才有几次写回窗口，
    //   窗口结束就彻底不碰托管堆（不做枚举、不遍历角色表）。
    if (g_skinWritePasses <= 0 && g_acThemePasses <= 0) return 0;
    {
        static unsigned long s_lastScan = 0;
        const unsigned long n0 = GetTickCount();
        if (n0 - s_lastScan < 1000) return 0;
        s_lastScan = n0;
    }
    if (!g_playerDataCls) g_playerDataCls = FindClassEx("Torappu.PlayerData", "Torappu", "PlayerData");
    static int s_diag = 0;
    auto diag = [](const char *msg) {
        static int once = 0;
        if (once < 6) { ++once; Log("[skin] 写回中断：%s", msg); }
    };
    void *pd = g_playerDataCls ? ReadSingleton(g_playerDataCls) : nullptr;
    if (!Plausible(pd)) { if (!s_diag) { s_diag = 1; Log("[skin] PlayerData 单例没拿到（class=%p）", (void *)g_playerDataCls); } return 0; }
    void *model = *(void **)((const char *)pd + 0x20);
    if (!Plausible(model)) { diag("m_data 为空"); return 0; }
    void *troop = *(void **)((const char *)model + 0x30);
    if (!Plausible(troop)) { diag("troop 为空"); return 0; }
    void *dict = *(void **)((const char *)troop + 0x28);
    if (!Plausible(dict)) { diag("chars 字典为空"); return 0; }
    void *entries = *(void **)((const char *)dict + 0x18);   // Dictionary._entries
    const int count = *(int *)((const char *)dict + 0x20);   // Dictionary._count
    if (!Plausible(entries) || count <= 0 || count > 2048)
    {
        static int s_n = 0;
        if (!s_n) { s_n = 1; Log("[skin] chars 数量异常 count=%d entries=%p", count, entries); }
        return 0;
    }
    {
        static int s_n2 = 0;
        if (!s_n2) { s_n2 = 1; Log("[skin] chars 字典 %d 项", count); }
    }

    static int s_sampled = 0;
    int hit = 0, sampled = 0;
    for (int i = 0; i < count; ++i)
    {
        // Entry: hashCode(4) next(4) key(8) value(8) = 24 字节，value 在 +0x10
        const char *entry = (const char *)entries + 0x20 + (size_t)i * 24;
        void *pc = *(void **)(entry + 0x10);
        if (!s_sampled && sampled < 4 && Plausible(pc))
        {
            char cid[48];
            SkinTextOf(pc, 0x18, cid, sizeof(cid));
            void *pt = *(void **)((const char *)pc + 0x50);
            Log("[skin] 采样[%d] pc=%p charId=%s patches=%p", i, pc, cid[0] ? cid : "(空)", pt);
            ++sampled;
            if (sampled >= 4) s_sampled = 1;
        }
        hit += SkinPatchCharObject(pc);
    }
    if (hit == 0 && s_diag)
    {
        static unsigned long s_lastEnum = 0;
        const unsigned long now = GetTickCount();
        if (now - s_lastEnum > 8000) { s_lastEnum = now; hit += SkinWriteThroughEnum(); }
    }
    // ★ 这几步会暂停托管堆（GC 枚举），只在规则变化后刷，绝不能当心跳轮询——
    //   每 10 秒跑一次的表现就是"游戏时不时卡一下"。
    if (g_skinDirty)
    {
        static unsigned long s_acLast = 0;
        static int s_passes = 0;
        const unsigned long now2 = GetTickCount();
        if (now2 - s_acLast > 1500)
        {
            s_acLast = now2;
            hit += SkinWriteThroughAcSlots();   // 只改小表；ChessSquad 已在生成时改
            if (++s_passes >= 3) { s_passes = 0; InterlockedExchange(&g_skinDirty, 0); }
        }
    }
    {
        static unsigned long s_thLast = 0;
        const unsigned long now3 = GetTickCount();
        if (now3 - s_thLast > 1000)
        {
            s_thLast = now3;
            // 主题：tick 里每 2 秒补写一次（**不**在数据事件里写，事件里写会自激栈溢出）。
            // 服务器进战斗时会把 autoChessSkin 同步回去，所以必须持续补写。
            AcThemeTick();
            if (g_acThemePasses > 0) { ApplyAcThemeToScene(); InterlockedDecrement(&g_acThemePasses); }
        }
    }
    if (g_skinWritePasses > 0) InterlockedDecrement(&g_skinWritePasses);
    if (hit)
    {
        InterlockedExchange(&g_skinApplied, 1);
        static unsigned long s_last = 0;
        const unsigned long now = GetTickCount();
        if (now - s_last > 5000) { s_last = now; Log("[skin] 写回玩家数据 %d 处（局外全界面）", hit); }
    }
    return hit;
}

// List<BattleCharacterData> 批量套规则（卫戍协议生成数据后调用）
static int SkinApplyToCharList(void *listObj, const char *why)
{
    Il2CppApi &api = ir::Api();
    if (!AcObjReadable(listObj) || !api.il2cpp_class_get_field_from_name) return 0;
    Il2CppClass *kl = *(Il2CppClass **)listObj;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) return 0;
    void *arr = *(void **)((const char *)listObj + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)listObj + api.il2cpp_field_get_offset(fs));
    if (!AcObjReadable(arr) || n <= 0 || n > 64) return 0;
    int hit = 0;
    for (int i = 0; i < n; ++i)
        hit += SkinApplyToData(((void **)((const char *)arr + 0x20))[i], why);
    return hit;
}

static void AcPreloadCopiedTalents(void *chars, void *tokens);

static void DetourAcLoadPlayer(void *self, void *dict, int side, void *chars, void *tokens)
{
    typedef void (*Fn)(void *, void *, int, void *, void *);
    Fn orig = (Fn)g_origAcLoadPlayer;
    if (orig) orig(self, dict, side, chars, tokens);
    // ★ 主题必须在这里写：_LoadBattlePlayerData 之后、战斗 UI 构建之前，
    //   游戏读 ScenePlayerData.autoChessSkin 决定预制体/样式/图标。
    //   以前这段挂在 `if (g_skinOn && g_skinRuleN > 0)` 里面，没配换肤规则就永远不执行。
    if (g_skinOn && g_skinRuleN > 0)
    {
        static int s_diag = 0;
        if (s_diag < 3 && (Plausible(chars) || Plausible(tokens)))
        {
            ++s_diag;
            Log("[skin] 卫戍战斗数据：chars=%p tokens=%p", chars, tokens);
        }
        // 只对 chars 套干员规则；召唤物（tokens）的皮肤已由 BattleDataConverter 通过主干员 inst.skinId 的 tokenSkinMap 正确派生
        const int a = SkinApplyToCharList(chars, "卫戍-角色");
        if (a) Log("[skin] 卫戍战斗数据替换 %d 角色", a);
    }
    if (g_copyTalent && g_talentRuleN > 0 && Plausible(chars))
        AcPreloadCopiedTalents(chars, tokens);
}

// 按 slot 里的 chessId 逐个取 ChessSquad（SDK: GetChessSquad(string, int) -> ChessSquad*），
// O(slots) 次调用，不触发 GC 枚举，不会卡顿。
static int SkinPatchSlotsViaModel(void *model, void *slots)
{
    if (!g_mGetChessSquad || !Plausible(model) || !Plausible(slots)) return 0;
    Il2CppApi &api = ir::Api();
    Il2CppClass *kl = *(Il2CppClass **)slots;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) return 0;
    void *arr = *(void **)((const char *)slots + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)slots + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 64) return 0;

    int hit = 0;
    static int s_idxHit = -1;
    for (int i = 0; i < n; ++i)
    {
        void *slot = ((void **)((const char *)arr + 0x20))[i];
        if (!Plausible(slot)) continue;
        Il2CppString *chessId = *(Il2CppString **)((const char *)slot + 0x10);
        if (!Plausible(chessId)) continue;
        void *sq = nullptr;
        int idx = (s_idxHit >= 0) ? s_idxHit : 0;
        for (int tries = 0; tries < 2 && !sq; ++tries)
        {
            int pi = (s_idxHit >= 0) ? s_idxHit : tries;
            void *aa[2] = { chessId, &pi };
            sq = ir::Invoke(g_mGetChessSquad, model, aa);
            if (sq) { if (s_idxHit < 0) { s_idxHit = pi; Log("[skin] GetChessSquad playerIndex=%d 命中", pi); } }
        }
        if (sq) hit += SkinPatchChessSquad(sq);
        (void)idx;
    }
    return hit;
}
// 卫戍协议：把每个格子的 skinId 换成规则里的值，后续 ChessSquad.skinData 与预加载都会跟着变
static int SkinApplyToSquadSlots(void *listObj, const char *why)
{
    Il2CppApi &api = ir::Api();
    if (!Plausible(listObj) || !api.il2cpp_class_get_field_from_name) return 0;
    Il2CppClass *kl = *(Il2CppClass **)listObj;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) { Log("[skin] 卫戍：拿不到格子列表结构"); return 0; }
    void *arr = *(void **)((const char *)listObj + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)listObj + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 64) return 0;

    int hit = 0;
    for (int i = 0; i < n; ++i)
    {
        void *slot = ((void **)((const char *)arr + 0x20))[i];
        if (!Plausible(slot)) continue;
        char charId[48];
        SkinTextOf(slot, g_offSlotChar, charId, sizeof(charId));
        if (!charId[0]) continue;
        const int ri = SkinFindRule(charId);
        if (ri < 0) continue;
        Il2CppString *want = SkinStrFor(ri);
        if (!want) continue;
        Il2CppString *old = *(Il2CppString **)((const char *)slot + g_offSlotSkin);
        char oldId[96];
        CsToUtf8(old, oldId, sizeof(oldId));
        if (old == want) continue;
        *(void **)((const char *)slot + g_offSlotSkin) = want;
        ++hit;
        if (hit <= 8) Log("[skin] 卫戍 %s  %s -> %s（%s）", charId, oldId[0] ? oldId : "(空)",
                          g_skinRule[ri].skinId, why);
    }
    if (hit) Log("[skin] 卫戍本轮替换 %d 个格子", hit);
    return hit;
}

// 真正管用的那个：chessSquadDB 是 ListDict<string,ChessSquad>（ListDict : List<V>，可当数组遍历）
// 每个 ChessSquad 的 charId 来自 basicInfo(+0x18)，皮肤在 skinData(+0x48)
static int SkinApplyToChessSquads(void *dbList, const char *why)
{
    Il2CppApi &api = ir::Api();
    if (!Plausible(dbList) || !api.il2cpp_class_get_field_from_name) return 0;
    Il2CppClass *kl = *(Il2CppClass **)dbList;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) { Log("[skin] 卫戍：拿不到 ChessSquad 表结构"); return 0; }
    void *arr = *(void **)((const char *)dbList + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)dbList + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0 || n > 512) { Log("[skin] 卫戍：ChessSquad 表 n=%d", n); return 0; }

    int hit = 0;
    for (int i = 0; i < n; ++i)
    {
        void *sq = ((void **)((const char *)arr + 0x20))[i];
        if (!Plausible(sq)) continue;
        char charId[48];
        SkinTextOf(sq, g_offSquadChar, charId, sizeof(charId));   // basicInfo.charId
        if (!charId[0]) continue;
        const int ri = SkinFindRule(charId);
        if (ri < 0) continue;

        void *oldSkin = *(void **)((const char *)sq + g_offSquadSkin);
        void *ns = SkinResolve(g_skinRule[ri].skinId);
        if (!ns) { Log("[skin] 卫戍 %s 目标 %s 解析失败", charId, g_skinRule[ri].skinId); continue; }
        if (ns == oldSkin) continue;

        char oldId[96];
        SkinTextOf(oldSkin, 0x10, oldId, sizeof(oldId));
        *(void **)((const char *)sq + g_offSquadSkin) = ns;

        // 棋子实例里还有一份 skinId（CharacterInst.skinId +0x38），出怪时可能直接读它
        void *inst = *(void **)((const char *)sq + 0x38);
        if (Plausible(inst))
        {
            Il2CppString *want = SkinStrFor(ri);
            if (want && *(void **)((const char *)inst + 0x38) != (void *)want)
                *(void **)((const char *)inst + 0x38) = want;
        }
        ++hit;
        if (hit <= 10) Log("[skin] 卫戍(棋子) %s  %s -> %s（%s）", charId,
                          oldId[0] ? oldId : "(空)", g_skinRule[ri].skinId, why);
    }
    if (hit) Log("[skin] 卫戍 ChessSquad 替换 %d 个", hit);
    return hit;
}

static void DetourAcGather(void *self, void *db, void *slots)
{
    typedef void (*Fn)(void *, void *, void *);
    Fn orig = (Fn)g_origAcGather;
    if (orig) orig(self, db, slots);
    // ★ 只改「当前编制」这张小表（通常 12~24 项），当场改完：
    //   准备期 UI 与战斗用的是同一批 slot 数据，所以两边显示才会一致。
    //   ★ 绝不能在这里全局枚举 ChessSquad（512 个实例 = stop_gc_world = 卡几秒）。
    if (g_skinOn && g_skinRuleN > 0)
    {
        g_acModel = self;
        g_acSlots = slots;
        const int h = SkinApplyToSquadSlots(slots, "_GatherSquadsViaPlayer");
        const int hs = (g_prepSkin != 0) ? SkinPatchSlotsViaModel(self, slots) : 0;   // 默认关
        if (h || hs) Log("[skin] 准备期套皮 slots=%d squad=%d（O(slots)，无枚举）", h, hs);
        (void)db;   // ChessSquad 全局枚举已取消：改由 CreateDummy3 生成时直接套皮
    }
}

// 全部角色（CharacterDB.m_allCharacterIds）
// 注意：这张表不是"干员表"，是角色表的所有 key：
// 干员 char_ / 召唤物 token_ / 陷阱 trap_ / NPC 全在里面，所以条数远大于 440。
// 这里按前缀分类，只有 char_ 进换肤清单。
static void DoLoadAllChars()
{
    Il2CppApi &api = ir::Api();
    g_allCharN = 0;
    if (!g_charDb && g_charTblCls) g_charDb = ReadSingleton(g_charTblCls);
    if (!g_charDb) { Log("[skin] CharacterDB 未就绪"); return; }
    FieldInfo *f = ArkReflectFindField(g_charTblCls, "m_allCharacterIds", nullptr);
    if (!f) { Log("[skin] 找不到 m_allCharacterIds"); return; }
    void *lst = *(void **)((const char *)g_charDb + api.il2cpp_field_get_offset(f));
    if (!Plausible(lst)) { Log("[skin] m_allCharacterIds 为空"); return; }
    Il2CppClass *kl = *(Il2CppClass **)lst;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) return;
    void *arr = *(void **)((const char *)lst + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)lst + api.il2cpp_field_get_offset(fs));
    if (!Plausible(arr) || n <= 0) { Log("[skin] 全角色列表异常 n=%d", n); return; }

    wchar_t dpath[MAX_PATH];
    FILE *dump = ArkPathW(dpath, MAX_PATH, L"skin_chars.txt") ? _wfopen(dpath, L"w") : nullptr;

    int nChar = 0, nToken = 0, nTrap = 0, nNpc = 0, nOther = 0, k = 0;
    for (int i = 0; i < n; ++i)
    {
        Il2CppString *sid = ((Il2CppString **)((const char *)arr + 0x20))[i];
        if (!sid) continue;
        char id[48] = { 0 };
        CsToUtf8(sid, id, sizeof(id));
        if (!id[0]) continue;
        if (dump) fprintf(dump, "%s\r\n", id);

        if (strncmp(id, "char_", 5) == 0)
        {
            ++nChar;
            if (k < SKIN_ALL_MAX) { snprintf(g_allCharId[k], 48, "%s", id); ++k; }
        }
        else if (strncmp(id, "token_", 6) == 0) ++nToken;
        else if (strncmp(id, "trap_", 5) == 0)  ++nTrap;
        else if (strncmp(id, "npc_", 4) == 0)   ++nNpc;
        else ++nOther;
    }
    if (dump) fclose(dump);

    for (int j = 0; j < k; ++j)
    {
        g_allCharName[j][0] = 0;
        void *cd = nullptr;
        if (LookupCharData(g_allCharId[j], &cd))
            CsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), g_allCharName[j], 64);
    }

    InterlockedExchange(&g_allCharN, k);
    Log("[skin] CharacterDB 共 %d 条：char_=%d token_=%d trap_=%d npc_=%d 其他=%d",
        n, nChar, nToken, nTrap, nNpc, nOther);
    Log("[skin] 换肤候选 %d 个干员（清单见 skin_chars.txt）", k);
    snprintf(g_skinStatus, sizeof(g_skinStatus), "干员 %d 个（全表 %d 条）", k, n);
}

// ---------------------------------------------------------------- 混淆整数（ACTk）
static Il2CppClass *g_obCls = nullptr;
static Il2CppClass *g_stringCls = nullptr;   // System.String，用于校验候选指针
static MethodInfo  *g_mEncrypt = nullptr;
static MethodInfo  *g_mDecrypt = nullptr;

static void EnsureObscured()
{
    if (!g_obCls)
    {
        Il2CppImage *tp = ir::Image("ThirdPartyAssembly.dll");
        if (tp) g_obCls = ir::ClassFromNS(tp, "CodeStage.AntiCheat.ObscuredTypes", "ObscuredInt");
        if (!g_obCls)
        {
            const ArkClassEntry *ce = ArkReflectFindClass("ObscuredInt");
            if (ce && ce->klass) g_obCls = ce->klass;
        }
        if (!g_obCls)
            g_obCls = FindClassEx("CodeStage.AntiCheat.ObscuredTypes.ObscuredInt",
                                  "CodeStage.AntiCheat.ObscuredTypes", "ObscuredInt");
    }
    if (g_obCls && !g_mDecrypt) g_mDecrypt = ir::ClassMethod(g_obCls, "Decrypt", 2);
    if (g_obCls && !g_mEncrypt) g_mEncrypt = ir::ClassMethod(g_obCls, "Encrypt", 2);
}

// 判断 p 是否真的指向 Il2CppString：读 p 的对象头 klass，与 System.String 类指针严格比对
static bool IsRealString(void *p)
{
    if (!Plausible(p)) return false;
    if (!g_stringCls)
    {
        g_stringCls = FindClassEx("System.String", "System", "String");
        if (!g_stringCls)
        {
            Il2CppString *any = NewStr("probe");
            if (Plausible(any)) { void *k = nullptr; memcpy(&k, any, sizeof(k)); g_stringCls = (Il2CppClass *)k; }
            Log("[bb] String 类兜底 = %p", (void *)g_stringCls);
        }
    }
    if (!g_stringCls) return false;
    void *klass = nullptr;
    memcpy(&klass, p, sizeof(klass));
    return klass == (void *)g_stringCls;
}

// 安全枚举 Blackboard（List<DataPair>）：只有 klass==String 的槽才算 key
// 安全枚举：走 List<DataPair> 的 get_Count / get_Item（纯托管调用，不读裸内存）
static int EnumBlackboard(void *bb, int maxItems)
{
    Il2CppApi &api = ir::Api();
    if (!Plausible(bb)) return 0;
    Il2CppClass *kbb = *(Il2CppClass **)bb;
    MethodInfo *mCount = FindMethodEx(kbb, "get_Count", 0);
    MethodInfo *mItem  = FindMethodEx(kbb, "get_Item", 1);
    if (!mCount || !mItem) { Log("[bb] 拿不到 get_Count/get_Item（bbClass=%s）",
                                api.il2cpp_class_get_name ? api.il2cpp_class_get_name(kbb) : "?"); return 0; }

    Il2CppObject *c = ir::Invoke(mCount, bb, nullptr);
    const int cnt = c ? ir::UnboxInt(c) : -1;
    Log("[bb] blackboard 条目 %d", cnt);
    if (cnt <= 0 || cnt > 128) return 0;

    int got = 0;
    for (int i = 0; i < cnt && g_bbN < maxItems; ++i)
    {
        int idx = i;
        void *a[1] = { &idx };
        Il2CppObject *pair = ir::Invoke(mItem, bb, a);
        if (!Plausible(pair)) continue;
        Il2CppClass *kp = *(Il2CppClass **)pair;
        Il2CppClass *own = nullptr;
        FieldInfo *fk = ArkReflectFindField(kp, "key", &own);
        FieldInfo *fv = ArkReflectFindField(kp, "value", &own);
        if (!fk) continue;
        {
            static int s_dump = 0;
            if (!s_dump++)
                Log("[bb] pairClass=%s keyOff=0x%zx valOff=0x%zx",
                    api.il2cpp_class_get_name ? api.il2cpp_class_get_name(kp) : "?",
                    api.il2cpp_field_get_offset(fk),
                    fv ? api.il2cpp_field_get_offset(fv) : (size_t)0);
        }
        Il2CppString *ks = *(Il2CppString **)((const char *)pair + api.il2cpp_field_get_offset(fk));
        char kbuf[48] = { 0 };
        CsToUtf8(ks, kbuf, sizeof(kbuf));
        if (!kbuf[0]) continue;
        float v = 0.0f;
        if (fv) memcpy(&v, (const char *)pair + api.il2cpp_field_get_offset(fv), 4);
        LONG n = g_bbN;
        snprintf(g_bbKey[n], 48, "%s", kbuf);
        g_bbVal[n] = v;
        g_bbN = n + 1;
        ++got;
    }
    for (int i = 0; i < g_bbN; ++i) Log("[bb]   %s = %.4f", g_bbKey[i], g_bbVal[i]);
    return got;
}

static int ReadObscuredInt(void *field)
{
    if (!PlausibleField(field)) return 0;
    int key = 0, hidden = 0;
    memcpy(&key, (const char *)field + 0x0, 4);
    memcpy(&hidden, (const char *)field + 0x4, 4);
    EnsureObscured();
    if (g_mDecrypt && ir::Api().il2cpp_object_unbox)
    {
        int hv = hidden, kv = key, v = 0;
        void *a[2] = { &hv, &kv };
        Il2CppObject *r = ir::Invoke(g_mDecrypt, nullptr, a);
        if (r) { memcpy(&v, ir::Api().il2cpp_object_unbox(r), 4); return v; }
    }
    return hidden ^ key;
}

static void WriteObscuredInt(void *field, int value)
{
    if (!PlausibleField(field)) return;
    int key = 0;
    memcpy(&key, (const char *)field + 0x0, 4);
    if (key == 0) key = (int)(GetTickCount() | 1);
    EnsureObscured();
    int hidden = value ^ key;
    if (g_mEncrypt && ir::Api().il2cpp_object_unbox)
    {
        int vv = value, kv = key, out = 0;
        void *a[2] = { &vv, &kv };
        Il2CppObject *r = ir::Invoke(g_mEncrypt, nullptr, a);
        if (r) { memcpy(&out, ir::Api().il2cpp_object_unbox(r), 4); hidden = out; }
    }
    const int fake = value;
    unsigned char one = 1;
    memcpy((char *)field + 0x0, &key, 4);
    memcpy((char *)field + 0x4, &hidden, 4);
    memcpy((char *)field + 0x8, &one, 1);
    memcpy((char *)field + 0xC, &fake, 4);
    memcpy((char *)field + 0x10, &one, 1);
    Log("[sp] 混淆写入 %d -> 回读 %d", value, ReadObscuredInt(field));
}

static void ApplySpValues(void *skill, int spCost, int initSp, float spRegen);
// ObscuredFloat：key@0 hidden(int)@4 inited@0xC fakeValue(float)@0x10 fakeActive@0x14
static Il2CppClass *g_ofCls = nullptr;
static MethodInfo  *g_mFEnc = nullptr;
static MethodInfo  *g_mFDec = nullptr;

static void EnsureObscuredFloat()
{
    if (!g_ofCls)
    {
        Il2CppImage *tp = ir::Image("ThirdPartyAssembly.dll");
        if (tp) g_ofCls = ir::ClassFromNS(tp, "CodeStage.AntiCheat.ObscuredTypes", "ObscuredFloat");
        if (!g_ofCls)
        {
            const ArkClassEntry *ce = ArkReflectFindClass("ObscuredFloat");
            if (ce && ce->klass) g_ofCls = ce->klass;
        }
        if (!g_ofCls)
            g_ofCls = FindClassEx("CodeStage.AntiCheat.ObscuredTypes.ObscuredFloat",
                                  "CodeStage.AntiCheat.ObscuredTypes", "ObscuredFloat");
    }
    if (g_ofCls && !g_mFEnc) g_mFEnc = ir::ClassMethod(g_ofCls, "Encrypt", 2);
    if (g_ofCls && !g_mFDec) g_mFDec = ir::ClassMethod(g_ofCls, "Decrypt", 2);
}

static float ReadObscuredFloat(void *field)
{
    if (!PlausibleField(field)) return 0.0f;
    int key = 0, hidden = 0;
    memcpy(&key, (const char *)field + 0x0, 4);
    memcpy(&hidden, (const char *)field + 0x4, 4);
    EnsureObscuredFloat();
    if (g_mFDec && ir::Api().il2cpp_object_unbox)
    {
        int hv = hidden, kv = key;
        float out = 0.0f;
        void *a[2] = { &hv, &kv };
        Il2CppObject *r = ir::Invoke(g_mFDec, nullptr, a);
        if (r) { memcpy(&out, ir::Api().il2cpp_object_unbox(r), 4); return out; }
    }
    int raw = hidden ^ key;
    float f = 0.0f;
    memcpy(&f, &raw, 4);
    return f;
}

static void WriteObscuredFloat(void *field, float value)
{
    if (!PlausibleField(field)) return;
    int key = 0;
    memcpy(&key, (const char *)field + 0x0, 4);
    if (key == 0) key = (int)(GetTickCount() | 1);
    EnsureObscuredFloat();
    int hidden = 0;
    memcpy(&hidden, &value, 4);
    hidden ^= key;
    if (g_mFEnc && ir::Api().il2cpp_object_unbox)
    {
        float vv = value;
        int kv = key, out = 0;
        void *a[2] = { &vv, &kv };
        Il2CppObject *r = ir::Invoke(g_mFEnc, nullptr, a);
        if (r) { memcpy(&out, ir::Api().il2cpp_object_unbox(r), 4); hidden = out; }
    }
    unsigned char one = 1;
    memcpy((char *)field + 0x0, &key, 4);
    memcpy((char *)field + 0x4, &hidden, 4);
    memcpy((char *)field + 0xC, &one, 1);
    memcpy((char *)field + 0x10, &value, 4);
    memcpy((char *)field + 0x14, &one, 1);
    Log("[sp] 每秒回复写入 %.3f -> 回读 %.3f", value, ReadObscuredFloat(field));
}
static void ApplySpValues(void *skill, int spCost, int initSp, float spRegen)
{
    if (!AcObjReadable(skill)) return;
    void *sp = *(void **)((const char *)skill + 0x48);
    if (!AcObjReadable(sp)) return;
    if (spCost >= 0) WriteObscuredInt((char *)sp + 0x34, spCost);   // 所需技力
    if (initSp >= 0) WriteObscuredInt((char *)sp + 0x48, initSp);   // 初始技力
    if (spRegen >= 0.0f)
    {
        WriteObscuredFloat((char *)sp + 0x5C, spRegen);
        // ★ 同步写回 m_incrementsForAllSpTypes(+0x78) 缓存数组，否则自动/攻击/受击回复仍用旧速率
        void *incArr = *(void **)((const char *)sp + 0x78);
        if (AcObjReadable(incArr))
        {
            const int32_t len = *(const int32_t *)((const char *)incArr + 0x18);
            if (len > 0 && len <= 16)
            {
                float *vals = (float *)((char *)incArr + 0x20);
                int spT = *(const int *)((const char *)sp + 0x10);
                for (int i = 0; i < len; ++i)
                {
                    if (vals[i] > 0.0001f || i == spT || i == 0 || i == 1 || i == 2)
                        vals[i] = spRegen;
                }
            }
        }
        Log("[sp] REGEN-APPLY %.3f", spRegen);
    }
}

static int DetourSpCost(void *self);
static MethodInfo *g_mGetUnitMgr = nullptr;
static MethodInfo *g_mUmGetCharByUid = nullptr;
static MethodInfo *g_mUmGetCharById = nullptr;
static MethodInfo *g_mEntUpdateSpData = nullptr;

static void ReadSpValues(void *skill, int *spCost, int *initSp, int *skillType, int *spType, float *spRegen)
{
    if (spCost) *spCost = -1;
    if (initSp) *initSp = -1;
    if (!AcObjReadable(skill)) return;

    if (skillType) *skillType = *(const int *)((const char *)skill + 0x40);

    int costVal = -1;
    // ★ 必须绕过我们自己的 detour，否则读到的是覆盖表里的假值
    if (g_origSpCost)
    {
        typedef int (*Fn)(void *);
        costVal = ((Fn)g_origSpCost)(skill);
    }
    if (costVal < 0)
    {
        Il2CppClass *k = *(Il2CppClass **)skill;
        MethodInfo *mGet = ir::ClassMethod(k, "get_spCost", 0);
        if (mGet)
        {
            Il2CppObject *r = ir::Invoke(mGet, skill, nullptr);
            if (r) costVal = ir::UnboxInt(r);
        }
    }

    void *sp = *(void **)((const char *)skill + 0x48);
    if (!AcObjReadable(sp))
    {
        if (spCost) *spCost = costVal;
        return;
    }
    const int fieldCost = ReadObscuredInt((char *)sp + 0x34);
    if (costVal <= 0 && fieldCost > 0) costVal = fieldCost;
    if (spCost) *spCost = costVal;
    if (initSp) *initSp = ReadObscuredInt((char *)sp + 0x48);
    if (spType) *spType = *(const int *)((const char *)sp + 0x10);
    if (spRegen)
    {
        float rg = ReadObscuredFloat((char *)sp + 0x5C);
        if (rg < 0.0f || rg > 10000.0f || rg != rg)
        {
            void *incArr = *(void **)((const char *)sp + 0x78);
            if (AcObjReadable(incArr))
            {
                const int32_t len = *(const int32_t *)((const char *)incArr + 0x18);
                if (len > 0 && len <= 16)
                    rg = ((const float *)((const char *)incArr + 0x20))[0];
            }
        }
        *spRegen = rg;
    }
    Log("[sp] 实际值 spCost=%d initSp=%d skillType=%d spType=%d regen=%.3f",
        spCost ? *spCost : -1, initSp ? *initSp : -1,
        skillType ? *skillType : -1, spType ? *spType : -1, spRegen ? *spRegen : -1.0f);
}

static int DetourUnitMaxSp(void *self)
{
    typedef int (*Fn)(void *);
    Fn orig = (Fn)g_origUnitMaxSp;
    ArkGuardSetAction("sp.maxsp");
    int overrideSp = -1;
    if (g_ovN > 0 && ArkBattleLive() && Plausible(self))
    {
        void *data = SafeCharData(self);
        if (AcObjReadable(data))
        {
            void *sk = *(void **)((const char *)data + 0x110);
            if (AcObjReadable(sk))
            {
                char sid[64] = { 0 };
                CsToUtf8(*(Il2CppString **)((const char *)sk + 0x18), sid, sizeof(sid));
                SkillOv *o = FindOvBySkill(sid);
                if (o && o->spCost >= 0) overrideSp = o->spCost;
            }
        }
    }
    ArkGuardSetAction("idle");
    if (overrideSp >= 0) return overrideSp;
    return orig ? orig(self) : 0;
}
// get_maxSp 的 detour（面板常用它显示"需要技力"）
static int DetourMaxSp(void *self);
static int DetourUnitMaxSp(void *self);
static int DetourMaxSp(void *self)
{
    typedef int (*Fn)(void *);
    Fn orig = (Fn)g_origMaxSp;
    if (g_ovN > 0 && ArkBattleLive() && AcObjReadable(self))
    {
        char sid[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)self + 0x18), sid, sizeof(sid));
        SkillOv *o = FindOvBySkill(sid);
        if (o && o->spCost >= 0) return o->spCost;
    }
    return orig ? orig(self) : 0;
}

// get_spCost 的 detour：目标技能返回我们设定的值
static int DetourSpCost(void *self)
{
    typedef int (*Fn)(void *);
    Fn orig = (Fn)g_origSpCost;
    if (g_ovN > 0 && ArkBattleLive() && AcObjReadable(self))
    {
        char sid[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)self + 0x18), sid, sizeof(sid));
        SkillOv *o = FindOvBySkill(sid);
        if (o && o->spCost >= 0) return o->spCost;
    }
    return orig ? orig(self) : 0;
}
static void ApplySkillTypes(void *skill, int skillType, int spType)
{
    if (!AcObjReadable(skill)) return;
    memcpy((char *)skill + 0x40, &skillType, 4);
    void *sp = *(void **)((const char *)skill + 0x48);
    if (AcObjReadable(sp)) memcpy((char *)sp + 0x10, &spType, 4);
}

// 遍历当前战斗卡组中的卡片，即时同步同 skillId 的活体 SkillData 实例
static int PatchDeckSkillData(const char *skillId, const SkillOv *ov)
{
    if (!skillId || !skillId[0] || !ov || !ArkBattleLive()) return 0;
    void *bc = ReadSingleton(g_bcCls);
    if (!bc || !g_mGetDeck || !g_mGetCards) return 0;
    const int side = (g_side >= 0) ? g_side : 0;
    void *sa[1] = { (void *)&side };
    void *deck = ir::Invoke(g_mGetDeck, bc, sa);
    if (!AcObjReadable(deck)) return 0;
    Il2CppObject *cards = ir::Invoke(g_mGetCards, deck, nullptr);
    if (!AcObjReadable(cards)) return 0;
    const int32_t n = *(const int32_t *)((const char *)cards + 0x18);
    void **items = (void **)((const char *)cards + 0x20);
    int hit = 0;
    for (int32_t i = 0; i < n && i < 64; ++i)
    {
        void *card = items[i];
        if (!AcObjReadable(card)) continue;
        void *data = *(void **)((const char *)card + 0x20);
        if (!AcObjReadable(data)) continue;
        void *sk = *(void **)((const char *)data + 0x110);
        if (!AcObjReadable(sk)) continue;
        char sid[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)sk + 0x18), sid, sizeof(sid));
        if (strcmp(sid, skillId) != 0) continue;
        ApplySkillTypes(sk, ov->skillType, ov->spType);
        ApplySpValues(sk, ov->spCost, ov->initSp, ov->spRegen);
        void *bb = *(void **)((const char *)sk + 0x60);
        if (AcObjReadable(bb) && ov->nKeys > 0)
        {
            MethodInfo *mSet = ir::ClassMethod(*(Il2CppClass **)bb, "Assign", 2);
            if (mSet)
                for (int j = 0; j < ov->nKeys; ++j)
                {
                    Il2CppString *ks = NewStr(ov->keys[j]);
                    float v = ov->vals[j];
                    if (!ks) continue;
                    void *a[2] = { ks, &v };
                    ir::Invoke(mSet, bb, a);
                }
        }
        ++hit;
    }
    Log("[skill] 同步卡组 %d 个 SkillData（skillId=%s）", hit, skillId);

    // 实时同步场上已部署单位的 m_spController / maxSp 与角色下方技力条
    if (g_mGetUnitMgr && g_mEntUpdateSpData)
    {
        Il2CppObject *um = ir::Invoke(g_mGetUnitMgr, bc, nullptr);
        if (AcObjReadable(um))
        {
            void *ch = nullptr;
            if (g_targetUid != 0 && g_mUmGetCharByUid)
            {
                unsigned int u = g_targetUid;
                void *ua[1] = { &u };
                ch = ir::Invoke(g_mUmGetCharByUid, um, ua);
            }
            if (!AcObjReadable(ch) && ov->charId[0] && g_mUmGetCharById)
            {
                Il2CppString *cs = NewStr(ov->charId);
                if (cs)
                {
                    void *ua[1] = { cs };
                    ch = ir::Invoke(g_mUmGetCharById, um, ua);
                }
            }
            if (AcObjReadable(ch))
            {
                void *cdata = SafeCharData(ch);
                void *chSk = AcObjReadable(cdata) ? *(void **)((const char *)cdata + 0x110) : nullptr;
                if (AcObjReadable(chSk))
                {
                    char csid[64] = { 0 };
                    CsToUtf8(*(Il2CppString **)((const char *)chSk + 0x18), csid, sizeof(csid));
                    if (strcmp(csid, skillId) == 0)
                    {
                        ApplySkillTypes(chSk, ov->skillType, ov->spType);
                        ApplySpValues(chSk, ov->spCost, ov->initSp, ov->spRegen);
                        void *cbb = *(void **)((const char *)chSk + 0x60);
                        if (AcObjReadable(cbb) && ov->nKeys > 0)
                        {
                            MethodInfo *mSet = ir::ClassMethod(*(Il2CppClass **)cbb, "Assign", 2);
                            if (mSet)
                                for (int j = 0; j < ov->nKeys; ++j)
                                {
                                    Il2CppString *ks = NewStr(ov->keys[j]);
                                    float v = ov->vals[j];
                                    if (!ks) continue;
                                    void *a[2] = { ks, &v };
                                    ir::Invoke(mSet, cbb, a);
                                }
                        }
                        void *chSp = *(void **)((const char *)chSk + 0x48);
                        if (AcObjReadable(chSp))
                        {
                            int onlyCost = 0;
                            void *ua[2] = { chSp, &onlyCost };
                            ir::Invoke(g_mEntUpdateSpData, ch, ua);
                            Log("[sp] 已实时刷新场上单位技力条 (uid=%u skill=%s)", g_targetUid, skillId);
                        }
                    }
                }
            }
        }
    }
    return hit;
}

static char g_advDesc[1024] = { 0 };

static void StripRichTags(const char *src, char *dst, int cap)
{
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    int o = 0;
    for (size_t i = 0; src[i] && o < cap - 1; )
    {
        if (src[i] == '<')
        {
            const char *gt = strchr(src + i, '>');
            if (gt) { i = (size_t)(gt - src) + 1; continue; }
        }
        if (src[i] == '\\' && src[i + 1] == 'n')
        {
            dst[o++] = ' ';
            i += 2;
            continue;
        }
        dst[o++] = src[i++];
    }
    dst[o] = 0;
}

// ---------------------------------------------------------------- 读数值
static void DoLoadBlackboard()
{
    Il2CppApi &api = ir::Api();
    g_bbN = 0;
    g_advDesc[0] = 0;
    if (!ArkBattleLive()) { snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡"); snprintf(g_bbStatus, sizeof(g_bbStatus), "未在战斗中"); return; }
    void *obj = nullptr;
    void *descField = GetSelectedDescField(api, &obj);
    if (descField)
    {
        char rawDesc[1536] = { 0 };
        CsToUtf8(*(Il2CppString **)descField, rawDesc, sizeof(rawDesc));
        StripRichTags(rawDesc, g_advDesc, sizeof(g_advDesc));
    }
    void *bb = GetSelectedBlackboard(api, &obj);
    if (!bb)
    {
        if (g_descSel <= 0 && AcObjReadable(obj))
            ReadSpValues(obj, &g_spCost, &g_initSp, &g_skillType, &g_spType, &g_spRegen);
        Log("[bb] 没有 blackboard（sel=%d）", g_descSel);
        snprintf(g_msg, sizeof(g_msg), "没有 blackboard");
        snprintf(g_bbStatus, sizeof(g_bbStatus), "无 blackboard");
        return;
    }

    // 1) 安全枚举（klass == System.String 才当 key）
    if (EnumBlackboard(bb, 16) > 0)
    {
        if (g_descSel <= 0 && AcObjReadable(obj))
            ReadSpValues(obj, &g_spCost, &g_initSp, &g_skillType, &g_spType, &g_spRegen);
        snprintf(g_bbStatus, sizeof(g_bbStatus), "已读取 %d 个参数", (int)g_bbN);
        snprintf(g_msg, sizeof(g_msg), "读到 %d 个数值", (int)g_bbN);
        return;
    }

    // 2) 回退：按描述里的 {key} 占位符查值
    char src[2048] = { 0 };
    void *field = GetSelectedDescField(api, &obj);
    if (field) CsToUtf8(*(Il2CppString **)field, src, sizeof(src));
    MethodInfo *mF = ir::ClassMethod(*(Il2CppClass **)bb, "TryGetFloat", 2);
    for (size_t i = 0; src[i] && g_bbN < 16; )
    {
        if (src[i] != '{') { ++i; continue; }
        const char *close = strchr(src + i, '}');
        if (!close) break;
        char token[64] = { 0 };
        size_t tl = (size_t)(close - (src + i)) - 1;
        if (tl && tl < sizeof(token))
        {
            memcpy(token, src + i + 1, tl);
            char key[48] = { 0 };
            const char *colon = strchr(token, ':');
            size_t kl = colon ? (size_t)(colon - token) : strlen(token);
            if (kl < sizeof(key))
            {
                memcpy(key, token, kl);
                bool dup = false;
                for (int k2 = 0; k2 < g_bbN; ++k2) if (strcmp(g_bbKey[k2], key) == 0) dup = true;
                if (!dup && mF && api.il2cpp_string_new)
                {
                    Il2CppString *ks = api.il2cpp_string_new(key);
                    float v = 0.0f;
                    void *a[2] = { ks, &v };
                    Il2CppObject *r = ks ? ir::Invoke(mF, bb, a) : nullptr;
                    if (r && UnboxBool(r))
                    {
                        LONG n2 = g_bbN;
                        snprintf(g_bbKey[n2], 48, "%s", key);
                        g_bbVal[n2] = v;
                        g_bbN = n2 + 1;
                    }
                }
            }
        }
        i = (size_t)(close - src) + 1;
    }
    Log("[bb] 占位符回退读到 %d 个 key", (int)g_bbN);

    if (g_descSel <= 0 && AcObjReadable(obj))
        ReadSpValues(obj, &g_spCost, &g_initSp, &g_skillType, &g_spType, &g_spRegen);
    snprintf(g_bbStatus, sizeof(g_bbStatus), "已读取 %d 个 key", (int)g_bbN);
    snprintf(g_msg, sizeof(g_msg), "读到 %d 个 key", (int)g_bbN);
}

// ---------------------------------------------------------------- 天赋合并
static void *MergeLists(void *a, void *b)
{
    Il2CppApi &api = ir::Api();
    if (!AcObjReadable(a)) return b;
    if (!AcObjReadable(b)) return a;
    Il2CppClass *ka = *(Il2CppClass **)a;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(ka, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(ka, "_size");
    FieldInfo *fv = api.il2cpp_class_get_field_from_name(ka, "_version");
    if (!fi || !fs || !api.il2cpp_object_new || !api.il2cpp_array_new) return b;
    const size_t offI = api.il2cpp_field_get_offset(fi);
    const size_t offS = api.il2cpp_field_get_offset(fs);
    void *arrA = *(void **)((const char *)a + offI);
    void *arrB = *(void **)((const char *)b + offI);
    int nA = *(const int *)((const char *)a + offS);
    int nB = *(const int *)((const char *)b + offS);
    if (!AcObjReadable(arrA) || !AcObjReadable(arrB) || nA < 0 || nB < 0 || nA + nB > 64) return b;
    Il2CppClass *kElem = api.il2cpp_class_get_element_class(*(Il2CppClass **)arrA);
    if (!kElem) return b;
    _Il2CppArray *na = api.il2cpp_array_new(kElem, (il2cpp_array_size_t)(nA + nB));
    if (!na) return b;
    void **srcA = (void **)((const char *)arrA + 0x20);
    void **srcB = (void **)((const char *)arrB + 0x20);
    void **dst = (void **)((const char *)na + 0x20);
    for (int i = 0; i < nA; ++i) dst[i] = srcA[i];
    for (int i = 0; i < nB; ++i) dst[nA + i] = srcB[i];
    Il2CppObject *nl = api.il2cpp_object_new(ka);
    if (!nl) return b;
    if (g_mergedTalentsPin && ArkGcUnpin) { ArkGcUnpin(g_mergedTalentsPin); g_mergedTalentsPin = 0; }
    if (ArkGcPin) g_mergedTalentsPin = ArkGcPin(nl);
    void *av = na;
    memcpy((char *)nl + offI, &av, sizeof(void *));
    int total = nA + nB;
    memcpy((char *)nl + offS, &total, sizeof(int));
    if (fv) { int z = 0; memcpy((char *)nl + api.il2cpp_field_get_offset(fv), &z, sizeof(int)); }
    Log("[talent] 合并 %d + %d = %d", nA, nB, total);
    return nl;
}

// ---------------------------------------------------------------- 技能重建钩子
// Character._AssignTalents(talentMap) 的 detour：只做命中规则目标的诊断，确认 AssignData 无异常
static void DetourAssignTalents(void *self, void *talentMap)
{
    typedef void (*Fn)(void *, void *);
    Fn orig = (Fn)g_origAssign;
    ArkGuardSetAction("talent.assign");
    char cid[48] = { 0 };
    bool matched = false;
    if (g_copyTalent && g_talentRuleN > 0 && AcObjReadable(self))
    {
        void *data = SafeCharData(self);
        if (AcObjReadable(data))
        {
            CsToUtf8(*(Il2CppString **)((const char *)data + 0x10), cid, sizeof(cid));
            for (LONG i = 0; i < g_talentRuleN; ++i)
                if (g_talentRules[i].enabled && strcmp(g_talentRules[i].targetId, cid) == 0) { matched = true; break; }
        }
    }
    if (orig) orig(self, talentMap);
    if (matched && g_offUnitTalents && g_mBtGetKey)
    {
        void *arr = *(void **)((const char *)self + g_offUnitTalents);
        const int32_t n = AcObjReadable(arr) ? *(const int32_t *)((const char *)arr + 0x18) : 0;
        void **items = AcObjReadable(arr) ? (void **)((const char *)arr + 0x20) : nullptr;
        for (int32_t i = 0; i < n && i < 32; ++i)
        {
            void *bt = items[i];
            if (!AcObjReadable(bt)) continue;
            Il2CppObject *ks = ir::Invoke(g_mBtGetKey, bt, nullptr);
            char kb[96] = { 0 };
            CsToUtf8((Il2CppString *)ks, kb, sizeof(kb));
            if (strncmp(kb, "arkcopy_", 8) != 0) continue;
            void *td = *(void **)((const char *)bt + 0x48);
            void *ab = *(void **)((const char *)bt + g_offBtAbility);
            Log("[talent] Assign 完成：%s key=%s valid=%d ability=%p", cid, kb, AcObjReadable(td) ? 1 : 0, ab);
        }
    }
}

static void DetourBtAttach(void *self, void *owner)
{
    typedef void (*Fn)(void *, void *);
    Fn orig = (Fn)g_origBtAttach;
    if (orig) orig(self, owner);
    if (!AcObjReadable(self) || !g_offBtOverwriteKey) return;
    Il2CppString *ow = *(Il2CppString **)((const char *)self + g_offBtOverwriteKey);
    char kb[96] = { 0 };
    CsToUtf8(ow, kb, sizeof(kb));
    if (strncmp(kb, "arkcopy_", 8) != 0) return;

    char cid[48] = { 0 };
    void *data = SafeCharData(owner);
    if (AcObjReadable(data)) CsToUtf8(*(Il2CppString **)((const char *)data + 0x10), cid, sizeof(cid));
    void *ab = *(void **)((const char *)self + g_offBtAbility);
    unsigned char isAtt = AcObjReadable(ab) ? *(const unsigned char *)((const char *)ab + 0x90) : 0;
    Il2CppApi &api = ir::Api();
    const char *btNm = (api.il2cpp_class_get_name) ? api.il2cpp_class_get_name(*(Il2CppClass **)self) : "?";
    const char *abNm = (AcObjReadable(ab) && api.il2cpp_class_get_name) ? api.il2cpp_class_get_name(*(Il2CppClass **)ab) : "null";
    Log("[talent] Attach 完成：%s key=%s bt=%s ab=%s attached=%d", cid[0] ? cid : "?", kb, btNm, abNm, (int)isAtt);
}
// ---------------------------------------------------------------- 天赋规则资源预加载 & 真·BasicTalent 挂载
static void *CreateBcdForPreload(const char *charId, bool isToken, int level, int evolvePhase, int potRank, int playerSide, void *levelData)
{
    Il2CppApi &api = ir::Api();
    if (!charId || !charId[0] || !g_mCharQuerySimple || !g_kAdvCharInst || !g_mAdvCharCtor5 || !g_mBdcConvertInternal)
        return nullptr;
    if (!api.il2cpp_object_new || !api.il2cpp_object_unbox) return nullptr;

    Il2CppString *cidStr = NewStr(charId);
    if (!cidStr) return nullptr;
    void *qa[1] = { cidStr };
    Il2CppObject *qBox = ir::Invoke(g_mCharQuerySimple, nullptr, qa);
    if (!qBox) return nullptr;
    void *qRaw = api.il2cpp_object_unbox(qBox);
    if (!qRaw) return nullptr;
    if (isToken)
    {
        unsigned char t = 1;
        memcpy((char *)qRaw + g_offCharQueryIsToken, &t, 1);
    }

    Il2CppObject *adv = api.il2cpp_object_new(g_kAdvCharInst);
    if (!adv) return nullptr;
    void *ca[5] = { qRaw, &level, &evolvePhase, &potRank, nullptr };
    ir::Invoke(g_mAdvCharCtor5, adv, ca);

    unsigned char tokFlag = isToken ? 1 : 0;
    unsigned char assistFlag = 0;
    unsigned char genUidFlag = isToken ? 1 : 0;
    int side = playerSide;
    void *ba[8] = { cidStr, adv, &tokFlag, &assistFlag, nullptr, &genUidFlag, &side, levelData };
    Il2CppObject *bcd = ir::Invoke(g_mBdcConvertInternal, nullptr, ba);
    return AcObjReadable(bcd) ? (void *)bcd : nullptr;
}

static bool TokenArrHas(void *arr, const char *tokId, unsigned int hostUid)
{
    if (!AcObjReadable(arr) || !tokId || !tokId[0]) return false;
    const int32_t n = *(const int32_t *)((const char *)arr + 0x18);
    void **items = (void **)((const char *)arr + 0x20);
    for (int32_t i = 0; i < n && i < 128; ++i)
    {
        void *d = items[i];
        if (!AcObjReadable(d)) continue;
        char id[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)d + 0x10), id, sizeof(id));
        if (strcmp(id, tokId) != 0) continue;
        unsigned int h = 0;
        memcpy(&h, (const char *)d + 0xA0, 4);
        if (h == hostUid) return true;
    }
    return false;
}

static bool TokenListHas(void *listObj, const char *tokId, unsigned int hostUid)
{
    Il2CppApi &api = ir::Api();
    if (!AcObjReadable(listObj) || !tokId || !tokId[0] || !api.il2cpp_class_get_field_from_name) return false;
    Il2CppClass *kl = *(Il2CppClass **)listObj;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) return false;
    void *arr = *(void **)((const char *)listObj + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)listObj + api.il2cpp_field_get_offset(fs));
    if (!AcObjReadable(arr) || n <= 0) return false;
    void **items = (void **)((const char *)arr + 0x20);
    for (int i = 0; i < n && i < 128; ++i)
    {
        void *d = items[i];
        if (!AcObjReadable(d)) continue;
        char id[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)d + 0x10), id, sizeof(id));
        if (strcmp(id, tokId) != 0) continue;
        unsigned int h = 0;
        memcpy(&h, (const char *)d + 0xA0, 4);
        if (h == hostUid) return true;
    }
    return false;
}

static void CollectTokensForRule(const TalentRule &rule, char (*outTokens)[64], int *ioTokN, int maxTok)
{
    CharTalentInfo infos[8];
    char allToks[8][64];
    int allTokN = 0;
    const int n = CollectCharTalents(rule.srcId, infos, 8, allToks, &allTokN, 8, nullptr, 0);
    if (rule.talentIdx < 0)
    {
        for (int i = 0; i < allTokN; ++i) AddUniqueStr64(outTokens, ioTokN, maxTok, allToks[i]);
        return;
    }
    bool addedExplicit = false;
    for (int i = 0; i < n; ++i)
    {
        if (infos[i].idx == rule.talentIdx && infos[i].tokenKey[0])
        {
            AddUniqueStr64(outTokens, ioTokN, maxTok, infos[i].tokenKey);
            addedExplicit = true;
        }
    }
    // 很多干员（如维什戴尔）召唤物不填在 TalentData.tokenKey，而是只挂在 displayTokenDict；一律补充以确保预加载不漏
    if (!addedExplicit)
    {
        for (int i = 0; i < allTokN; ++i) AddUniqueStr64(outTokens, ioTokN, maxTok, allToks[i]);
    }
}

static void InjectCopiedTokensIntoPlayerData(void *pd, void *levelData, char (*outSrcIds)[48], int *ioSrcN, int maxSrc)
{
    if (!AcObjReadable(pd)) return;
    int playerSide = 0;
    memcpy(&playerSide, (const char *)pd + 0x10, 4);
    void *chars = *(void **)((const char *)pd + 0x18);
    void *toks = *(void **)((const char *)pd + 0x20);
    if (!AcObjReadable(chars)) return;

    const int32_t cn = *(const int32_t *)((const char *)chars + 0x18);
    void **cItems = (void **)((const char *)chars + 0x20);

    auto addSrcUnique = [&](const char *sid) {
        if (!sid || !sid[0] || *ioSrcN >= maxSrc) return;
        // 如果本局本来就带了这个干员，原生流程已经会预加载，但加上去重也安全
        for (int i = 0; i < *ioSrcN; ++i)
            if (strcmp(outSrcIds[i], sid) == 0) return;
        for (int32_t ci = 0; ci < cn && ci < 64; ++ci)
        {
            void *cd = cItems[ci];
            if (!AcObjReadable(cd)) continue;
            char cid[48] = { 0 };
            CsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), cid, sizeof(cid));
            if (strcmp(cid, sid) == 0) return;
        }
        snprintf(outSrcIds[*ioSrcN], 48, "%s", sid);
        (*ioSrcN)++;
    };

    struct PendingTok { char tokId[64]; void *hostBcd; unsigned int hostUid; int lvl; int ph; int pot; };
    PendingTok pt[24];
    int ptN = 0;

    const LONG rn = g_talentRuleN;
    for (int32_t ci = 0; ci < cn && ci < 64; ++ci)
    {
        void *hb = cItems[ci];
        if (!AcObjReadable(hb)) continue;
        char hid[48] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)hb + 0x10), hid, sizeof(hid));
        if (!hid[0]) continue;
        unsigned int huid = 0;
        int hlvl = 90, hph = 2, hpot = 5;
        memcpy(&huid, (const char *)hb + 0x6C, 4);
        memcpy(&hlvl, (const char *)hb + 0x40, 4);
        memcpy(&hph, (const char *)hb + 0x44, 4);
        memcpy(&hpot, (const char *)hb + 0x48, 4);

        for (LONG ri = 0; ri < rn; ++ri)
        {
            if (!g_talentRules[ri].enabled) continue;
            if (strcmp(g_talentRules[ri].targetId, hid) != 0) continue;
            addSrcUnique(g_talentRules[ri].srcId);

            char rToks[8][64];
            int rTokN = 0;
            CollectTokensForRule(g_talentRules[ri], rToks, &rTokN, 8);
            for (int ti = 0; ti < rTokN && ptN < 24; ++ti)
            {
                if (TokenArrHas(toks, rToks[ti], huid)) continue;
                bool dup = false;
                for (int pi = 0; pi < ptN; ++pi)
                    if (strcmp(pt[pi].tokId, rToks[ti]) == 0 && pt[pi].hostUid == huid) { dup = true; break; }
                if (dup) continue;
                snprintf(pt[ptN].tokId, 64, "%s", rToks[ti]);
                pt[ptN].hostBcd = hb;
                pt[ptN].hostUid = huid;
                pt[ptN].lvl = hlvl;
                pt[ptN].ph = hph;
                pt[ptN].pot = hpot;
                ++ptN;
            }
        }
    }

    if (ptN <= 0 || !g_kBcd || !ir::Api().il2cpp_array_new) return;

    void *created[24];
    int cN = 0;
    for (int i = 0; i < ptN; ++i)
    {
        void *tb = CreateBcdForPreload(pt[i].tokId, true, pt[i].lvl, pt[i].ph, pt[i].pot, playerSide, levelData);
        if (!tb) continue;
        unsigned char one = 1;
        memcpy((char *)tb + 0x90, &one, 1); // isToken
        Il2CppString *hk = *(Il2CppString **)((const char *)pt[i].hostBcd + 0x10);
        memcpy((char *)tb + 0x98, &hk, sizeof(void *)); // tokenOrHostKey
        memcpy((char *)tb + 0xA0, &pt[i].hostUid, 4);   // tokenOrHostUniqueId
        int32_t initCnt = 0;
        memcpy(&initCnt, (const char *)tb + 0xA4, 4);   // tokenInitialCnt
        if (initCnt <= 0)
        {
            initCnt = 5;
            memcpy((char *)tb + 0xA4, &initCnt, 4);
        }
        created[cN++] = tb;
        Log("[talent] 注入召唤物卡：%s -> 宿主 uid=%u initCnt=%d", pt[i].tokId, pt[i].hostUid, initCnt);

        uint32_t curHostTok = 0;
        memcpy(&curHostTok, (const char *)pt[i].hostBcd + 0xA0, 4);
        if (curHostTok == 0)
        {
            uint32_t newTokUid = 0;
            memcpy(&newTokUid, (const char *)tb + 0x6C, 4);
            Il2CppString *tokKeyStr = *(Il2CppString **)((const char *)tb + 0x10);
            if (newTokUid != 0 && AcObjReadable(tokKeyStr))
            {
                memcpy((char *)pt[i].hostBcd + 0x98, &tokKeyStr, sizeof(void *));
                memcpy((char *)pt[i].hostBcd + 0xA0, &newTokUid, 4);
                Log("[talent] 绑定宿主原生召唤位：hostUid=%u -> tokUid=%u (%s)",
                    pt[i].hostUid, newTokUid, pt[i].tokId);
            }
        }
    }
    if (cN <= 0) return;

    const int32_t oldN = AcObjReadable(toks) ? *(const int32_t *)((const char *)toks + 0x18) : 0;
    _Il2CppArray *na = ir::Api().il2cpp_array_new(g_kBcd, (il2cpp_array_size_t)(oldN + cN));
    if (!na) return;
    void **dst = (void **)((const char *)na + 0x20);
    if (oldN > 0 && AcObjReadable(toks))
    {
        void **src = (void **)((const char *)toks + 0x20);
        for (int32_t i = 0; i < oldN; ++i) dst[i] = src[i];
    }
    for (int i = 0; i < cN; ++i) dst[oldN + i] = created[i];
    void *naPtr = na;
    memcpy((char *)pd + 0x20, &naPtr, sizeof(void *));
}

static void *DetourGatherPlayerData(void *self, void *playerDataList)
{
    typedef void *(*Fn)(void *, void *);
    Fn orig = (Fn)g_origGatherPlayerData;
    if (!orig) return nullptr;

    char srcIds[16][48];
    int srcN = 0;
    auto pushSrcId = [&](const char *cid) {
        if (!cid || !cid[0] || srcN >= 16) return;
        for (int i = 0; i < srcN; ++i)
            if (strcmp(srcIds[i], cid) == 0) return;
        snprintf(srcIds[srcN++], 48, "%s", cid);
    };

    if (AcObjReadable(self) && AcObjReadable(playerDataList))
    {
        void *levelData = nullptr;
        if (g_bcCls && g_offLevelData)
        {
            void *bc = ReadSingleton(g_bcCls);
            if (AcObjReadable(bc)) levelData = *(void **)((const char *)bc + g_offLevelData);
        }
        Il2CppApi &api = ir::Api();
        Il2CppClass *kl = *(Il2CppClass **)playerDataList;
        FieldInfo *fi = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(kl, "_items") : nullptr;
        FieldInfo *fs = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(kl, "_size") : nullptr;
        if (fi && fs)
        {
            void *arr = *(void **)((const char *)playerDataList + api.il2cpp_field_get_offset(fi));
            const int n = *(const int *)((const char *)playerDataList + api.il2cpp_field_get_offset(fs));
            if (AcObjReadable(arr) && n > 0 && n <= 16)
            {
                void **pds = (void **)((const char *)arr + 0x20);
                for (int i = 0; i < n; ++i)
                {
                    if (g_copyTalent && g_talentRuleN > 0)
                        InjectCopiedTokensIntoPlayerData(pds[i], levelData, srcIds, &srcN, 16);
                    // 跨干员模组预加载：若队内干员配置了其他干员的模组，预加载原模组干员的预制体以支持 TALENT_DATA_ONLY
                    if (AcObjReadable(pds[i]))
                    {
                        void *chars = *(void **)((const char *)pds[i] + 0x18);
                        if (AcObjReadable(chars))
                        {
                            const int32_t cn = *(const int32_t *)((const char *)chars + 0x18);
                            void **citems = (void **)((const char *)chars + 0x20);
                            for (int32_t ci = 0; ci < cn && ci < 32; ++ci)
                            {
                                if (!AcObjReadable(citems[ci])) continue;
                                char hid[48] = { 0 };
                                CsToUtf8(*(Il2CppString **)((const char *)citems[ci] + 0x10), hid, sizeof(hid));
                                if (!hid[0]) continue;
                                char owns[4][48];
                                int on = ArkGraftCollectEquipOwnersForChar(hid, owns, 4);
                                for (int oi = 0; oi < on; ++oi) pushSrcId(owns[oi]);
                            }
                        }
                    }
                }
            }
        }
    }

    void *ret = orig(self, playerDataList);

    if (srcN > 0 && g_mRcCreateTask && AcObjReadable(self))
    {
        void *levelData = nullptr;
        if (g_bcCls && g_offLevelData)
        {
            void *bc = ReadSingleton(g_bcCls);
            if (AcObjReadable(bc)) levelData = *(void **)((const char *)bc + g_offLevelData);
        }
        for (int i = 0; i < srcN; ++i)
        {
            void *srcBcd = CreateBcdForPreload(srcIds[i], false, 90, 2, 5, 0, levelData);
            if (srcBcd)
            {
                int preloadChar = 0; // PreloadType.CHARACTER
                void *ta[2] = { &preloadChar, srcBcd };
                ir::Invoke(g_mRcCreateTask, self, ta);
                Log("[talent] 预加载来源干员资源：%s", srcIds[i]);
            }
        }
    }
    return ret;
}

static void *FindTokenCardInDeck(void *deck, const char *tokKey, unsigned int hostUid, bool *outExact)
{
    if (outExact) *outExact = false;
    if (!AcObjReadable(deck) || !tokKey || !tokKey[0] || !g_offDeckTokenMap) return nullptr;
    void *dict = *(void **)((const char *)deck + g_offDeckTokenMap);
    if (!AcObjReadable(dict)) return nullptr;

    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name) return nullptr;
    Il2CppClass *dc = *(Il2CppClass **)dict;
    FieldInfo *fe = api.il2cpp_class_get_field_from_name(dc, "_entries");
    if (!fe) fe = api.il2cpp_class_get_field_from_name(dc, "entries");
    FieldInfo *fc = api.il2cpp_class_get_field_from_name(dc, "_count");
    if (!fc) fc = api.il2cpp_class_get_field_from_name(dc, "count");
    if (!fe || !fc) return nullptr;

    void *entries = *(void **)((const char *)dict + api.il2cpp_field_get_offset(fe));
    int count = 0;
    memcpy(&count, (const char *)dict + api.il2cpp_field_get_offset(fc), 4);
    if (!AcObjReadable(entries) || count <= 0) return nullptr;

    const int32_t arrLen = *(const int32_t *)((const char *)entries + 0x18);
    if (count > arrLen) count = arrLen;
    if (count > 128) count = 128;

    Il2CppClass *ek = api.il2cpp_class_get_element_class ? api.il2cpp_class_get_element_class(*(Il2CppClass **)entries) : nullptr;
    int stride = api.il2cpp_array_element_size ? (int)api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 24;
    if (stride < 16 || stride > 64) stride = 24;

    int offHash = 0;
    int offVal = 0x10;
    if (ek)
    {
        FieldInfo *fHash = api.il2cpp_class_get_field_from_name(ek, "hashCode");
        FieldInfo *fVal = api.il2cpp_class_get_field_from_name(ek, "value");
        if (fHash && api.il2cpp_field_get_offset)
        {
            const int o = (int)api.il2cpp_field_get_offset(fHash);
            if (o >= 0x10) offHash = o - 0x10;
        }
        if (fVal && api.il2cpp_field_get_offset)
        {
            const int o = (int)api.il2cpp_field_get_offset(fVal);
            if (o >= 0x10) offVal = o - 0x10;
        }
    }

    const char *base = (const char *)entries + 0x20;
    void *bestAny = nullptr;
    for (int i = 0; i < count; ++i)
    {
        const char *ent = base + (size_t)i * (size_t)stride;
        int32_t hashCode = -1;
        memcpy(&hashCode, ent + offHash, 4);
        if (hashCode < 0) continue;
        void *tc = nullptr;
        memcpy(&tc, ent + offVal, sizeof(void *));
        if (!AcObjReadable(tc)) continue;
        void *tcData = *(void **)((const char *)tc + g_offCardData);
        if (!AcObjReadable(tcData)) continue;
        char id[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)tcData + 0x10), id, sizeof(id));
        if (strcmp(id, tokKey) != 0) continue;
        uint32_t tcHostUid = 0;
        memcpy(&tcHostUid, (const char *)tcData + 0xA0, 4);
        if (tcHostUid == hostUid)
        {
            if (outExact) *outExact = true;
            return tc;
        }
        if (!bestAny) bestAny = tc;
    }
    return bestAny;
}

static unsigned char DetourSpawnTokenFreely(
    void *self, Il2CppString *key, void *host, int direction,
    void *tile, unsigned char strict, unsigned char spawnManually,
    unsigned char refreshCooldown, void **charOrToken,
    unsigned char ignoreAdvancedBuildableMask, unsigned char forceSpawn,
    unsigned char dontUpdateState, void *methodInfo)
{
    typedef unsigned char (*Fn)(
        void *, Il2CppString *, void *, int, void *,
        unsigned char, unsigned char, unsigned char, void **,
        unsigned char, unsigned char, unsigned char, void *);
    Fn orig = (Fn)g_origSpawnTokenFreely;
    if (!orig) return 0;

    if (!g_copyTalent || g_talentRuleN <= 0 || !AcObjReadable(self) || !AcObjReadable(key) ||
        !AcObjReadable(host) || !g_fnDeckSpawnCard)
    {
        return orig(self, key, host, direction, tile, strict, spawnManually, refreshCooldown,
                    charOrToken, ignoreAdvancedBuildableMask, forceSpawn, dontUpdateState, methodInfo);
    }

    void *hostData = SafeCharData(host);
    if (!AcObjReadable(hostData))
    {
        return orig(self, key, host, direction, tile, strict, spawnManually, refreshCooldown,
                    charOrToken, ignoreAdvancedBuildableMask, forceSpawn, dontUpdateState, methodInfo);
    }
    const unsigned char hostIsToken = *(const unsigned char *)((const char *)hostData + 0x90);
    if (hostIsToken != 0)
    {
        return orig(self, key, host, direction, tile, strict, spawnManually, refreshCooldown,
                    charOrToken, ignoreAdvancedBuildableMask, forceSpawn, dontUpdateState, methodInfo);
    }

    char keyUtf8[64] = { 0 };
    CsToUtf8(key, keyUtf8, sizeof(keyUtf8));
    if (!keyUtf8[0])
    {
        return orig(self, key, host, direction, tile, strict, spawnManually, refreshCooldown,
                    charOrToken, ignoreAdvancedBuildableMask, forceSpawn, dontUpdateState, methodInfo);
    }

    char hostCharId[48] = { 0 };
    CsToUtf8(*(Il2CppString **)((const char *)hostData + 0x10), hostCharId, sizeof(hostCharId));
    unsigned int hostUid = 0;
    unsigned int hostTokUid = 0;
    memcpy(&hostUid, (const char *)hostData + 0x6C, 4);
    memcpy(&hostTokUid, (const char *)hostData + 0xA0, 4);

    // 原生召唤物：若宿主自己的 tokenOrHostUniqueId 对应的卡 key 与请求一致，交还原生路径
    if (hostTokUid != 0 && g_mDeckFindCard)
    {
        void *fa[1] = { &hostTokUid };
        Il2CppObject *nativeCard = ir::Invoke(g_mDeckFindCard, self, fa);
        if (AcObjReadable(nativeCard))
        {
            void *ncData = *(void **)((const char *)nativeCard + g_offCardData);
            if (AcObjReadable(ncData))
            {
                char ncId[64] = { 0 };
                CsToUtf8(*(Il2CppString **)((const char *)ncData + 0x10), ncId, sizeof(ncId));
                if (strcmp(ncId, keyUtf8) == 0)
                {
                    return orig(self, key, host, direction, tile, strict, spawnManually, refreshCooldown,
                                charOrToken, ignoreAdvancedBuildableMask, forceSpawn, dontUpdateState, methodInfo);
                }
            }
        }
    }

    bool exact = false;
    void *tokCard = FindTokenCardInDeck(self, keyUtf8, hostUid, &exact);
    if (!AcObjReadable(tokCard))
    {
        Log("[talent] 跨干员召唤未找到卡：%s (host=%s uid=%u)", keyUtf8, hostCharId, hostUid);
        return orig(self, key, host, direction, tile, strict, spawnManually, refreshCooldown,
                    charOrToken, ignoreAdvancedBuildableMask, forceSpawn, dontUpdateState, methodInfo);
    }

    if (g_mTokIsMaxDeployed)
    {
        Il2CppObject *rMax = ir::Invoke(g_mTokIsMaxDeployed, tokCard, nullptr);
        if (rMax && UnboxBool(rMax))
        {
            Log("[talent] 跨干员召唤已达上限：%s (host=%s)", keyUtf8, hostCharId);
            if (charOrToken) *charOrToken = nullptr;
            return 0;
        }
    }

    if (charOrToken) *charOrToken = nullptr;
    typedef unsigned char (*FnSpawnCard)(
        void *deck, void *card, int direction, void *tile,
        unsigned char strict, unsigned char spawnManually, unsigned char freely,
        void **charOrToken, unsigned char ignoreAdvancedBuildableMask,
        unsigned char forceSpawn, unsigned char ignoreHostAlive,
        unsigned char forceReduceRemainingCnt, unsigned char dontUpdateState,
        void *methodInfo);
    FnSpawnCard fnSpawnCard = (FnSpawnCard)(g_origDeckSpawnCard ? g_origDeckSpawnCard : g_fnDeckSpawnCard);
    if (!fnSpawnCard) return 0;
    unsigned char ok = fnSpawnCard(
        self, tokCard, direction, tile,
        strict, spawnManually, 1,
        charOrToken, ignoreAdvancedBuildableMask,
        forceSpawn, 1,
        0, dontUpdateState, nullptr);

    void *spawned = charOrToken ? *charOrToken : nullptr;
    if (ok && refreshCooldown && AcObjReadable(spawned) && g_mCardResetRespawn)
    {
        unsigned char wfp = 0;
        void *ra[1] = { &wfp };
        ir::Invoke(g_mCardResetRespawn, tokCard, ra);
    }
    Log("[talent] 跨干员召唤：%s -> host=%s(uid=%u) dir=%d card=%p exact=%d ok=%d spawned=%p",
        keyUtf8, hostCharId, hostUid, direction, tokCard, exact ? 1 : 0, (int)ok, spawned);
    return ok;
}

static void NotifyExtraTokensForHost(void *deck, unsigned int hostUid, unsigned int nativeTokUid, bool spawned)
{
    if (!AcObjReadable(deck) || hostUid == 0 || !g_offDeckTokenMap) return;
    MethodInfo *mHostEvt = spawned ? g_mTokOnHostSpawned : g_mTokOnHostRecycled;
    if (!mHostEvt) return;

    void *dict = *(void **)((const char *)deck + g_offDeckTokenMap);
    if (!AcObjReadable(dict)) return;

    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name) return;
    Il2CppClass *dc = *(Il2CppClass **)dict;
    FieldInfo *fe = api.il2cpp_class_get_field_from_name(dc, "_entries");
    if (!fe) fe = api.il2cpp_class_get_field_from_name(dc, "entries");
    FieldInfo *fc = api.il2cpp_class_get_field_from_name(dc, "_count");
    if (!fc) fc = api.il2cpp_class_get_field_from_name(dc, "count");
    if (!fe || !fc) return;

    void *entries = *(void **)((const char *)dict + api.il2cpp_field_get_offset(fe));
    int count = 0;
    memcpy(&count, (const char *)dict + api.il2cpp_field_get_offset(fc), 4);
    if (!AcObjReadable(entries) || count <= 0) return;

    const int32_t arrLen = *(const int32_t *)((const char *)entries + 0x18);
    if (count > arrLen) count = arrLen;
    if (count > 128) count = 128;

    Il2CppClass *ek = api.il2cpp_class_get_element_class ? api.il2cpp_class_get_element_class(*(Il2CppClass **)entries) : nullptr;
    int stride = api.il2cpp_array_element_size ? (int)api.il2cpp_array_element_size(*(Il2CppClass **)entries) : 24;
    if (stride < 16 || stride > 64) stride = 24;

    int offHash = 0;
    int offVal = 0x10;
    if (ek)
    {
        FieldInfo *fHash = api.il2cpp_class_get_field_from_name(ek, "hashCode");
        FieldInfo *fVal = api.il2cpp_class_get_field_from_name(ek, "value");
        if (fHash && api.il2cpp_field_get_offset)
        {
            const int o = (int)api.il2cpp_field_get_offset(fHash);
            if (o >= 0x10) offHash = o - 0x10;
        }
        if (fVal && api.il2cpp_field_get_offset)
        {
            const int o = (int)api.il2cpp_field_get_offset(fVal);
            if (o >= 0x10) offVal = o - 0x10;
        }
    }

    const char *base = (const char *)entries + 0x20;
    for (int i = 0; i < count; ++i)
    {
        const char *ent = base + (size_t)i * (size_t)stride;
        int32_t hashCode = -1;
        memcpy(&hashCode, ent + offHash, 4);
        if (hashCode < 0) continue;
        void *tc = nullptr;
        memcpy(&tc, ent + offVal, sizeof(void *));
        if (!AcObjReadable(tc)) continue;
        void *tcData = *(void **)((const char *)tc + g_offCardData);
        if (!AcObjReadable(tcData)) continue;

        uint32_t tcHostUid = 0;
        uint32_t tcUid = 0;
        memcpy(&tcHostUid, (const char *)tcData + 0xA0, 4);
        memcpy(&tcUid, (const char *)tcData + 0x6C, 4);
        if (tcHostUid != hostUid || tcUid == nativeTokUid) continue;

        ir::Invoke(mHostEvt, tc, nullptr);
        if (g_mDeckOnCardListChanged)
        {
            void *ca[1] = { tc };
            ir::Invoke(g_mDeckOnCardListChanged, deck, ca);
        }
        char tokId[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)tcData + 0x10), tokId, sizeof(tokId));
        Log("[talent] 部署区召唤物%s：%s (hostUid=%u tokUid=%u card=%p)",
            spawned ? "就绪" : "回收", tokId, hostUid, tcUid, tc);
    }
}

static unsigned char DetourDeckSpawnCard(
    void *self, void *card, int direction, void *tile,
    unsigned char strict, unsigned char spawnManually, unsigned char freely,
    void **charOrToken, unsigned char ignoreAdvancedBuildableMask,
    unsigned char forceSpawn, unsigned char ignoreHostAlive,
    unsigned char forceReduceRemainingCnt, unsigned char dontUpdateState,
    void *methodInfo)
{
    typedef unsigned char (*Fn)(
        void *, void *, int, void *,
        unsigned char, unsigned char, unsigned char, void **,
        unsigned char, unsigned char, unsigned char,
        unsigned char, unsigned char, void *);
    Fn orig = (Fn)g_origDeckSpawnCard;
    if (!orig) return 0;

    unsigned char ok = orig(
        self, card, direction, tile,
        strict, spawnManually, freely, charOrToken,
        ignoreAdvancedBuildableMask, forceSpawn, ignoreHostAlive,
        forceReduceRemainingCnt, dontUpdateState, methodInfo);

    if (ok && g_copyTalent && g_talentRuleN > 0 && AcObjReadable(self) && AcObjReadable(card))
    {
        void *cData = *(void **)((const char *)card + g_offCardData);
        if (AcObjReadable(cData))
        {
            const unsigned char isTok = *(const unsigned char *)((const char *)cData + 0x90);
            if (isTok == 0)
            {
                unsigned int hostUid = 0;
                unsigned int nativeTokUid = 0;
                memcpy(&hostUid, (const char *)cData + 0x6C, 4);
                memcpy(&nativeTokUid, (const char *)cData + 0xA0, 4);
                NotifyExtraTokensForHost(self, hostUid, nativeTokUid, true);
            }
        }
    }
    return ok;
}

static void DetourDeckRecycleCard(void *self, unsigned int instanceUid, void *methodInfo)
{
    typedef void (*Fn)(void *, unsigned int, void *);
    Fn orig = (Fn)g_origDeckRecycleCard;
    if (!orig) return;

    unsigned int nativeTokUid = 0;
    bool isHost = false;
    if (g_copyTalent && g_talentRuleN > 0 && AcObjReadable(self) && instanceUid != 0 && g_mDeckFindCard)
    {
        void *fa[1] = { &instanceUid };
        Il2CppObject *card = ir::Invoke(g_mDeckFindCard, self, fa);
        if (AcObjReadable(card))
        {
            void *cData = *(void **)((const char *)card + g_offCardData);
            if (AcObjReadable(cData) && *(const unsigned char *)((const char *)cData + 0x90) == 0)
            {
                isHost = true;
                memcpy(&nativeTokUid, (const char *)cData + 0xA0, 4);
            }
        }
    }

    orig(self, instanceUid, methodInfo);

    if (isHost && AcObjReadable(self) && instanceUid != 0)
        NotifyExtraTokensForHost(self, instanceUid, nativeTokUid, false);
}

static void AcPreloadCopiedTalents(void *chars, void *tokens)
{
    Il2CppApi &api = ir::Api();
    if (!g_copyTalent || g_talentRuleN <= 0 || !AcObjReadable(chars) || !api.il2cpp_class_get_field_from_name) return;
    Il2CppClass *kl = *(Il2CppClass **)chars;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    if (!fi || !fs) return;
    void *arr = *(void **)((const char *)chars + api.il2cpp_field_get_offset(fi));
    const int n = *(const int *)((const char *)chars + api.il2cpp_field_get_offset(fs));
    if (!AcObjReadable(arr) || n <= 0) return;
    void **items = (void **)((const char *)arr + 0x20);

    MethodInfo *mTokAdd = AcObjReadable(tokens) ? ir::ClassMethod(*(Il2CppClass **)tokens, "Add", 1) : nullptr;
    const LONG rn = g_talentRuleN;
    for (int i = 0; i < n && i < 64; ++i)
    {
        void *hb = items[i];
        if (!AcObjReadable(hb)) continue;
        char hid[48] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)hb + 0x10), hid, sizeof(hid));
        if (!hid[0]) continue;
        unsigned int huid = 0;
        int hlvl = 90, hph = 2, hpot = 5;
        memcpy(&huid, (const char *)hb + 0x6C, 4);
        memcpy(&hlvl, (const char *)hb + 0x40, 4);
        memcpy(&hph, (const char *)hb + 0x44, 4);
        memcpy(&hpot, (const char *)hb + 0x48, 4);

        for (LONG ri = 0; ri < rn; ++ri)
        {
            if (!g_talentRules[ri].enabled || strcmp(g_talentRules[ri].targetId, hid) != 0) continue;
            if (g_mGetCharPath && g_mLoadAsync)
            {
                Il2CppString *sId = NewStr(g_talentRules[ri].srcId);
                void *pa[1] = { sId };
                Il2CppString *path = sId ? (Il2CppString *)ir::Invoke(g_mGetCharPath, nullptr, pa) : nullptr;
                if (path) { void *la[1] = { path }; ir::Invoke(g_mLoadAsync, nullptr, la); }
            }
            if (mTokAdd && AcObjReadable(tokens))
            {
                char rToks[8][64];
                int rTokN = 0;
                CollectTokensForRule(g_talentRules[ri], rToks, &rTokN, 8);
                for (int ti = 0; ti < rTokN; ++ti)
                {
                    if (TokenListHas(tokens, rToks[ti], huid)) continue;
                    void *tb = CreateBcdForPreload(rToks[ti], true, hlvl, hph, hpot, 0, nullptr);
                    if (tb)
                    {
                        unsigned char one = 1;
                        memcpy((char *)tb + 0x90, &one, 1);
                        Il2CppString *hk = *(Il2CppString **)((const char *)hb + 0x10);
                        memcpy((char *)tb + 0x98, &hk, sizeof(void *));
                        memcpy((char *)tb + 0xA0, &huid, 4);
                        int32_t initCnt = 0;
                        memcpy(&initCnt, (const char *)tb + 0xA4, 4);
                        if (initCnt <= 0)
                        {
                            initCnt = 5;
                            memcpy((char *)tb + 0xA4, &initCnt, 4);
                        }
                        void *aa[1] = { tb };
                        ir::Invoke(mTokAdd, tokens, aa);
                        uint32_t curHostTok = 0;
                        memcpy(&curHostTok, (const char *)hb + 0xA0, 4);
                        if (curHostTok == 0)
                        {
                            uint32_t newTokUid = 0;
                            memcpy(&newTokUid, (const char *)tb + 0x6C, 4);
                            Il2CppString *tokKeyStr = *(Il2CppString **)((const char *)tb + 0x10);
                            if (newTokUid != 0 && AcObjReadable(tokKeyStr))
                            {
                                memcpy((char *)hb + 0x98, &tokKeyStr, sizeof(void *));
                                memcpy((char *)hb + 0xA0, &newTokUid, 4);
                            }
                        }
                        if (g_mGetTokenPath && g_mLoadAsync)
                        {
                            Il2CppString *tId = NewStr(rToks[ti]);
                            void *tpa[1] = { tId };
                            Il2CppString *tp = tId ? (Il2CppString *)ir::Invoke(g_mGetTokenPath, nullptr, tpa) : nullptr;
                            if (tp) { void *la2[1] = { tp }; ir::Invoke(g_mLoadAsync, nullptr, la2); }
                        }
                        Log("[talent] 卫戍预加载召唤物：%s -> 宿主 uid=%u", rToks[ti], huid);
                    }
                }
            }
        }
    }
}

static int UnitTalentsCountKey(void *unit, const char *key)
{
    if (!AcObjReadable(unit) || !g_offUnitTalents || !g_mBtGetKey || !key || !key[0]) return 0;
    void *arr = *(void **)((const char *)unit + g_offUnitTalents);
    if (!AcObjReadable(arr)) return 0;
    const int32_t n = *(const int32_t *)((const char *)arr + 0x18);
    void **items = (void **)((const char *)arr + 0x20);
    int cnt = 0;
    for (int32_t i = 0; i < n && i < 64; ++i)
    {
        void *bt = items[i];
        if (!AcObjReadable(bt)) continue;
        Il2CppObject *ks = ir::Invoke(g_mBtGetKey, bt, nullptr);
        char kb[96] = { 0 };
        CsToUtf8((Il2CppString *)ks, kb, sizeof(kb));
        if (strcmp(kb, key) == 0) ++cnt;
    }
    return cnt;
}

static bool UnitAppendBasicTalent(void *unit, void *bt)
{
    Il2CppApi &api = ir::Api();
    if (!AcObjReadable(unit) || !AcObjReadable(bt) || !g_offUnitTalents || !g_kBasicTalent || !api.il2cpp_array_new)
        return false;
    void *oldArr = *(void **)((const char *)unit + g_offUnitTalents);
    const int32_t oldN = AcObjReadable(oldArr) ? *(const int32_t *)((const char *)oldArr + 0x18) : 0;
    _Il2CppArray *na = api.il2cpp_array_new(g_kBasicTalent, (il2cpp_array_size_t)(oldN + 1));
    if (!na) return false;
    void **dst = (void **)((const char *)na + 0x20);
    if (oldN > 0 && AcObjReadable(oldArr))
    {
        void **src = (void **)((const char *)oldArr + 0x20);
        for (int32_t i = 0; i < oldN; ++i) dst[i] = src[i];
    }
    dst[oldN] = bt;
    void *naPtr = na;
    memcpy((char *)unit + g_offUnitTalents, &naPtr, sizeof(void *));
    return true;
}

static int CollectSrcTalentObjects(void *prefabBts, void *prefab, const char *origKey,
                                     void **outGos, int maxGos)
{
    if (!AcObjReadable(prefabBts) || !g_mBtGetKey || !origKey || !origKey[0]) return 0;
    const int32_t n = *(const int32_t *)((const char *)prefabBts + 0x18);
    void **items = (void **)((const char *)prefabBts + 0x20);
    int matchCnt = 0;
    int goN = 0;
    for (int32_t i = 0; i < n && i < 64; ++i)
    {
        void *bt = items[i];
        if (!AcObjReadable(bt)) continue;
        Il2CppObject *ks = ir::Invoke(g_mBtGetKey, bt, nullptr);
        char kb[64] = { 0 };
        CsToUtf8((Il2CppString *)ks, kb, sizeof(kb));
        if (strcmp(kb, origKey) != 0) continue;
        ++matchCnt;
        Il2CppObject *go = ir::Invoke(g_mCompGetGo, bt, nullptr);
        if (!AcObjReadable(go) || go == prefab) continue;
        bool dup = false;
        for (int j = 0; j < goN; ++j) if (outGos[j] == go) { dup = true; break; }
        if (!dup && goN < maxGos) outGos[goN++] = go;
    }
    return matchCnt;
}

static void *MergeTalentListWithExtras(void *origList, void **extras, int extraN,
                                       bool dropAll = false, unsigned int dropMask = 0)
{
    Il2CppApi &api = ir::Api();
    if ((extraN <= 0 && !dropAll && dropMask == 0) || !api.il2cpp_object_new || !api.il2cpp_array_new) return origList;
    Il2CppClass *kl = AcObjReadable(origList) ? *(Il2CppClass **)origList : nullptr;
    if (!kl) return origList;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
    FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
    FieldInfo *fv = api.il2cpp_class_get_field_from_name(kl, "_version");
    if (!fi || !fs) return origList;
    const size_t offI = api.il2cpp_field_get_offset(fi);
    const size_t offS = api.il2cpp_field_get_offset(fs);
    void *arrA = *(void **)((const char *)origList + offI);
    const int nA = *(const int *)((const char *)origList + offS);
    if (!AcObjReadable(arrA) || nA < 0 || nA + extraN > 64) return origList;
    void **srcA = (void **)((const char *)arrA + 0x20);
    int keepN = 0;
    void *kept[64];
    if (!dropAll)
    {
        for (int i = 0; i < nA && keepN < 64; ++i)
        {
            if (i < 32 && ((dropMask >> i) & 1u) != 0) continue;
            kept[keepN++] = srcA[i];
        }
    }
    Il2CppClass *kElem = api.il2cpp_class_get_element_class(*(Il2CppClass **)arrA);
    if (!kElem) kElem = g_kTalentData;
    if (!kElem) return origList;
    const int total = keepN + extraN;
    _Il2CppArray *na = api.il2cpp_array_new(kElem, (il2cpp_array_size_t)(total > 0 ? total : 1));
    if (!na) return origList;
    void **dst = (void **)((const char *)na + 0x20);
    for (int i = 0; i < keepN; ++i) dst[i] = kept[i];
    for (int i = 0; i < extraN; ++i) dst[keepN + i] = extras[i];
    Il2CppObject *nl = api.il2cpp_object_new(kl);
    if (!nl) return origList;
    if (g_mergedTalentsPin && ArkGcUnpin) { ArkGcUnpin(g_mergedTalentsPin); g_mergedTalentsPin = 0; }
    if (ArkGcPin) g_mergedTalentsPin = ArkGcPin(nl);
    void *av = na;
    memcpy((char *)nl + offI, &av, sizeof(void *));
    memcpy((char *)nl + offS, &total, sizeof(int));
    if (fv) { int z = 0; memcpy((char *)nl + api.il2cpp_field_get_offset(fv), &z, sizeof(int)); }
    return nl;
}

static void *GetUnitMountTransform(void *unit, void *fallbackTf, bool *outIsBody)
{
    if (outIsBody) *outIsBody = false;
    if (!AcObjReadable(unit)) return fallbackTf;

    // 优先挂在 Character._directionTransform（+0x368）：
    //   1) 随干员朝向旋转，方向型范围天赋（如薇薇安娜「燃烛施明」）四向均准确；
    //   2) 不属于任何 UnitMode，切换技能形态（如史尔特尔 S3/银灰 S3）时绝不会被 SetActive(false) 关闭！
    if (g_offCharDirTf)
    {
        void *dtf = *(void **)((const char *)unit + g_offCharDirTf);
        if (AcObjReadable(dtf))
        {
            if (outIsBody) *outIsBody = true;
            return dtf;
        }
    }
    return fallbackTf;
}

static void MountCopiedTalentsForUnit(void *self, const char *charId, void **ioTalentsData)
{
    if (!AcObjReadable(self) || !charId || !charId[0] || !ioTalentsData || !*ioTalentsData) return;
    if (!g_mGetCharPath || !g_mResLoad || (!g_mObjInst1 && !g_mObjInst2) || !g_mCompGetGo || !g_mCompGetTf ||
        !g_mGoGetComp || !g_mGoSetActive || !g_tBasicTalent || !g_mTalentDup || !g_mBtGetKey)
        return;

    void *selfTf = ir::Invoke(g_mCompGetTf, self, nullptr);
    if (!AcObjReadable(selfTf)) return;
    bool isBodyTf = false;
    void *mountTf = GetUnitMountTransform(self, selfTf, &isBodyTf);

    void *extras[16];
    char extraKeys[16][96];
    int extraN = 0;
    bool dropAll = false;
    unsigned int dropMask = 0;
    const LONG rn = g_talentRuleN;
    for (LONG ri = 0; ri < rn && extraN < 16; ++ri)
    {
        const TalentRule &rule = g_talentRules[ri];
        if (!rule.enabled || strcmp(rule.targetId, charId) != 0) continue;
        if (rule.replaceSlot == -2) dropAll = true;
        else if (rule.replaceSlot >= 0 && rule.replaceSlot < 8) dropMask |= (1u << rule.replaceSlot);

        CharTalentInfo infos[8];
        const int tn = CollectCharTalents(rule.srcId, infos, 8, nullptr, nullptr, 0, nullptr, 0);
        if (tn <= 0) { Log("[talent] 来源 %s 查不到天赋数据", rule.srcId); continue; }

        Il2CppString *sIdStr = NewStr(rule.srcId);
        void *gpa[1] = { sIdStr };
        Il2CppString *srcPath = (sIdStr) ? (Il2CppString *)ir::Invoke(g_mGetCharPath, nullptr, gpa) : nullptr;
        void *rla[1] = { srcPath };
        Il2CppObject *prefab = srcPath ? ir::Invoke(g_mResLoad, nullptr, rla) : nullptr;
        if (!AcObjReadable(prefab)) { Log("[talent] 未能加载来源预制体 %s", rule.srcId); continue; }

        Il2CppObject *prefabBts = nullptr;
        unsigned char incInact = 1;
        MethodInfo *mGetKids = g_mGoGetInChildren2;
        if (mGetKids)
        {
            void *ka[2] = { g_tBasicTalent, &incInact };
            prefabBts = ir::Invoke(mGetKids, prefab, ka);
        }
        if (!AcObjReadable(prefabBts) && g_mCompGetInChildren2)
        {
            void *ka[2] = { g_tBasicTalent, &incInact };
            prefabBts = ir::Invoke(g_mCompGetInChildren2, prefab, ka);
        }
        if (!AcObjReadable(prefabBts))
        {
            // 若 ResourceManager.Load 返回的是预制体上的 Component（而非 GameObject），取其 gameObject 再试一次
            Il2CppObject *pgo = ir::Invoke(g_mCompGetGo, prefab, nullptr);
            if (AcObjReadable(pgo) && g_mGoGetInChildren2)
            {
                void *ka[2] = { g_tBasicTalent, &incInact };
                prefabBts = ir::Invoke(g_mGoGetInChildren2, pgo, ka);
            }
        }
        if (!AcObjReadable(prefabBts)) { Log("[talent] 来源预制体 %s 上无 BasicTalent 组件", rule.srcId); continue; }

        for (int ti = 0; ti < tn && extraN < 16; ++ti)
        {
            if (rule.talentIdx >= 0 && infos[ti].idx != rule.talentIdx) continue;
            if (!infos[ti].prefabKey[0] || !AcObjReadable(infos[ti].talentData)) continue;

            char mountedKey[96];
            snprintf(mountedKey, sizeof(mountedKey), "arkcopy_%s_%s", rule.srcId, infos[ti].prefabKey);

            // 统计 Prefab 上匹配的同名 BasicTalent 总数，支持同一天赋对应多个组件（如战斗主天赋+形态/子能力）
            void *srcGos[8];
            memset(srcGos, 0, sizeof(srcGos));
            const int srcMatchCnt = CollectSrcTalentObjects(prefabBts, prefab, infos[ti].prefabKey, srcGos, 8);
            if (srcMatchCnt <= 0)
            {
                Log("[talent] 找不到 %s.BasicTalent(key=%s)", rule.srcId, infos[ti].prefabKey);
                continue;
            }

            // 若对象池复用后所有匹配组件均已挂在 Unit.talents 上，跳过再 Instantiate，只补 TalentData 供重绑
            int curCnt = UnitTalentsCountKey(self, mountedKey);
            bool haveBt = (curCnt >= srcMatchCnt);
            if (!haveBt)
            {
                Il2CppApi &api = ir::Api();
                for (int gi = 0; gi < 8 && srcGos[gi] && curCnt < srcMatchCnt; ++gi)
                {
                    if (gi >= srcMatchCnt) break;
                    void *srcBtGo = srcGos[gi];
                    if (!AcObjReadable(srcBtGo)) break;

                    // 必须先在场景根节点实例化并激活，再 SetParent 到未激活的 selfTf！
                    // 否则 activeInHierarchy=false，Unity 不会触发 BasicTalent.Awake / Ability.Awake，导致 m_ability=null。
                    Il2CppObject *clonedGo = nullptr;
                    bool usedRootInst = false;
                    if (g_mObjInst1)
                    {
                        void *oia1[1] = { srcBtGo };
                        clonedGo = ir::Invoke(g_mObjInst1, nullptr, oia1);
                        usedRootInst = AcObjReadable(clonedGo);
                    }
                    if (!AcObjReadable(clonedGo) && g_mObjInst2)
                    {
                        void *oia[2] = { srcBtGo, mountTf };
                        clonedGo = ir::Invoke(g_mObjInst2, nullptr, oia);
                    }
                    if (!AcObjReadable(clonedGo)) { Log("[talent] Instantiate 天赋物体失败 %s[%d]", mountedKey, gi); continue; }
                    unsigned char act = 1;
                    void *saa[1] = { &act };
                    ir::Invoke(g_mGoSetActive, clonedGo, saa);

                    Il2CppObject *clonedBts = nullptr;
                    if (g_mGoGetInChildren2)
                    {
                        void *ka[2] = { g_tBasicTalent, &incInact };
                        clonedBts = ir::Invoke(g_mGoGetInChildren2, clonedGo, ka);
                    }
                    int32_t cbn = AcObjReadable(clonedBts) ? *(const int32_t *)((const char *)clonedBts + 0x18) : 0;
                    void *singleBt = nullptr;
                    if (cbn <= 0)
                    {
                        void *gca[1] = { g_tBasicTalent };
                        singleBt = ir::Invoke(g_mGoGetComp, clonedGo, gca);
                        if (AcObjReadable(singleBt)) cbn = 1;
                    }
                    if (cbn <= 0) { Log("[talent] 克隆物体上无 BasicTalent %s[%d]", mountedKey, gi); continue; }

                    void *nullPtr = nullptr;
                    for (int32_t bi = 0; bi < cbn && bi < 16; ++bi)
                    {
                        void *clonedBt = singleBt ? singleBt : ((void **)((const char *)clonedBts + 0x20))[bi];
                        if (!AcObjReadable(clonedBt)) continue;
                        if (cbn > 1)
                        {
                            Il2CppObject *ks = ir::Invoke(g_mBtGetKey, clonedBt, nullptr);
                            char kb[64] = { 0 };
                            CsToUtf8((Il2CppString *)ks, kb, sizeof(kb));
                            if (strcmp(kb, infos[ti].prefabKey) != 0) continue;
                        }
                        void *ab = *(void **)((const char *)clonedBt + g_offBtAbility);
                        if (!AcObjReadable(ab) && g_mBtAwake)
                        {
                            ir::Invoke(g_mBtAwake, clonedBt, nullptr);
                            ab = *(void **)((const char *)clonedBt + g_offBtAbility);
                        }
                        if (g_offBtParentMode) memcpy((char *)clonedBt + g_offBtParentMode, &nullPtr, sizeof(void *));

                        Il2CppString *mkStr = NewStr(mountedKey);
                        if (!mkStr) continue;
                        memcpy((char *)clonedBt + g_offBtOverwriteKey, &mkStr, sizeof(void *));
                        if (g_offBtSkillIdxList) memcpy((char *)clonedBt + g_offBtSkillIdxList, &nullPtr, sizeof(void *));
                        if (AcObjReadable(ab))
                        {
                            FieldInfo *fChk = ArkReflectFindField(*(Il2CppClass **)ab, "_checkTokenMaxDeployCnt", nullptr);
                            if (fChk && api.il2cpp_field_get_offset)
                            {
                                const size_t offChk = api.il2cpp_field_get_offset(fChk);
                                unsigned char zero = 0;
                                memcpy((char *)ab + offChk, &zero, 1);
                                Log("[talent] 清除 _checkTokenMaxDeployCnt (key=%s off=0x%zx)", mountedKey, offChk);
                            }
                        }

                        const bool okAdd = UnitAppendBasicTalent(self, clonedBt);
                        if (okAdd) { haveBt = true; ++curCnt; }
                        const char *btNm = api.il2cpp_class_get_name ? api.il2cpp_class_get_name(*(Il2CppClass **)clonedBt) : "?";
                        const char *abNm = (AcObjReadable(ab) && api.il2cpp_class_get_name) ? api.il2cpp_class_get_name(*(Il2CppClass **)ab) : "null";
                        Log("[talent] 挂载组件：%s <- %s.%s (key=%s, bt=%s, ab=%s(%p), bodyTf=%d, ok=%d)",
                            charId, rule.srcId, infos[ti].name, mountedKey, btNm, abNm, ab, isBodyTf ? 1 : 0, okAdd ? 1 : 0);
                    }

                    if (usedRootInst && g_mGoGetTf && g_mTfSetParent2)
                    {
                        Il2CppObject *clonedTf = ir::Invoke(g_mGoGetTf, clonedGo, nullptr);
                        if (AcObjReadable(clonedTf))
                        {
                            unsigned char worldStays = 0;
                            void *spa[2] = { mountTf, &worldStays };
                            ir::Invoke(g_mTfSetParent2, clonedTf, spa);
                        }
                    }
                    // 清空数组防止下一轮循环误用未初始化的尾部元素
                    srcGos[gi] = nullptr;
                }
            }
            if (!haveBt) continue;

            bool dupKey = false;
            for (int ei = 0; ei < extraN; ++ei)
                if (strcmp(extraKeys[ei], mountedKey) == 0) { dupKey = true; break; }
            if (dupKey) continue;

            Il2CppObject *clonedTd = ir::Invoke(g_mTalentDup, infos[ti].talentData, nullptr);
            if (!AcObjReadable(clonedTd)) continue;
            Il2CppString *pkStr = NewStr(mountedKey);
            if (!pkStr) continue;
            memcpy((char *)clonedTd + 0x20, &pkStr, sizeof(void *));
            snprintf(extraKeys[extraN], 96, "%s", mountedKey);
            extras[extraN++] = clonedTd;
        }
    }

    if (extraN > 0)
    {
        void *merged = MergeTalentListWithExtras(*ioTalentsData, extras, extraN, dropAll, dropMask);
        if (merged) *ioTalentsData = merged;
        Log("[talent] _PreprocessTalents 挂载完成：%s 新增 %d 个天赋 (dropAll=%d dropMask=0x%x)",
            charId, extraN, dropAll ? 1 : 0, dropMask);
    }
}

// 从 BattleCharacterData.uniEquipQueries (+0x128) 查找跨干员模组的原属干员 ownerId
static bool FindCrossOpEquipOwnerInBcd(void *bcd, const char *charId, char *outOwner, int cap)
{
    if (outOwner && cap > 0) outOwner[0] = 0;
    if (!AcObjReadable(bcd) || !charId || !charId[0]) return false;
    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name || !api.il2cpp_field_get_offset) return false;

    // 召唤物（isToken != 0）会继承宿主的 uniEquipQueries，应拿宿主 tokenOrHostKey (+0x98) 与模组原属干员比对，
    // 防止把原配模组作用于自家召唤物（如维什戴尔魂灵之影、莫菲丝卡尔顿）误判为跨干员模组！
    const char *effSelfId = charId;
    char hostBuf[48] = { 0 };
    if (*(const unsigned char *)((const char *)bcd + 0x90) != 0)
    {
        Il2CppString *hk = *(Il2CppString **)((const char *)bcd + 0x98);
        if (AcObjReadable(hk))
        {
            CsToUtf8(hk, hostBuf, sizeof(hostBuf));
            if (hostBuf[0]) effSelfId = hostBuf;
        }
    }

    void *qList = *(void **)((const char *)bcd + 0x128);
    if (!AcObjReadable(qList)) return false;
    FieldInfo *qFi = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)qList, "_items");
    FieldInfo *qFs = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)qList, "_size");
    if (!qFi || !qFs) return false;
    void *qArr = *(void **)((const char *)qList + api.il2cpp_field_get_offset(qFi));
    const int qN = *(const int *)((const char *)qList + api.il2cpp_field_get_offset(qFs));
    if (!AcObjReadable(qArr) || qN <= 0 || qN > 8) return false;

    int qStride = api.il2cpp_array_element_size ? (int)api.il2cpp_array_element_size(*(Il2CppClass **)qArr) : 16;
    if (qStride < 8 || qStride > 32) qStride = 16;
    for (int qi = 0; qi < qN; ++qi)
    {
        Il2CppString *ek = *(Il2CppString **)((const char *)qArr + 0x20 + (size_t)qi * (size_t)qStride);
        if (!AcObjReadable(ek)) continue;
        char eid[64] = { 0 };
        CsToUtf8(ek, eid, sizeof(eid));
        if (!eid[0]) continue;
        char own[48] = { 0 };
        if (ArkGraftLookupEquipOwner(eid, own, sizeof(own)) && own[0] && strcmp(own, effSelfId) != 0)
        {
            if (outOwner && cap > 0) snprintf(outOwner, (size_t)cap, "%s", own);
            return true;
        }
    }
    return false;
}

// UniEquipUtil.AddEquipTalentData(battleChar, equip, level, phase, potential, equipTargetTypes, talentsData)
// ★ 跨干员模组保底核心：
//   游戏原版会以 prefabKey="1" 加入模组天赋，随后 BattleDataConverter._ConvertInternal 看到 "1" 已存在就会跳过接收者的原生 1 天赋！
//   这里将跨干员模组新增的 EquipTalentData 克隆后重命名为 "arkeq_<ownerId>_<origKey>" 并清空 validModeIndices，
//   从而 100% 保留接收者全部原天赋，并让模组天赋在所有技能形态下生效。
static void DetourAddEquipTalentData(void *battleChar, void *equip, int level, int phase, int potential,
                                     void *equipTargetTypes, void *talentsData, void *mi)
{
    typedef void (*Fn)(void *, void *, int, int, int, void *, void *, void *);
    Fn orig = (Fn)g_origAddEquipTalentData;
    if (!orig) return;

    char charId[48] = { 0 }, ownerId[48] = { 0 };
    bool isCrossOp = false;
    if (AcObjReadable(battleChar))
    {
        CsToUtf8(*(Il2CppString **)((const char *)battleChar + 0x10), charId, sizeof(charId));
        if (charId[0]) isCrossOp = FindCrossOpEquipOwnerInBcd(battleChar, charId, ownerId, sizeof(ownerId));
    }

    Il2CppApi &api = ir::Api();
    int beforeN = 0;
    size_t offItems = 0, offSize = 0;
    if (isCrossOp && AcObjReadable(talentsData) && api.il2cpp_class_get_field_from_name && api.il2cpp_field_get_offset)
    {
        Il2CppClass *kl = *(Il2CppClass **)talentsData;
        FieldInfo *fi = api.il2cpp_class_get_field_from_name(kl, "_items");
        FieldInfo *fs = api.il2cpp_class_get_field_from_name(kl, "_size");
        if (fi && fs)
        {
            offItems = api.il2cpp_field_get_offset(fi);
            offSize  = api.il2cpp_field_get_offset(fs);
            beforeN  = *(const int *)((const char *)talentsData + offSize);
        }
    }

    orig(battleChar, equip, level, phase, potential, equipTargetTypes, talentsData, mi);

    if (isCrossOp && offItems && offSize && g_mTalentDup && AcObjReadable(talentsData))
    {
        void *arr = *(void **)((const char *)talentsData + offItems);
        const int afterN = *(const int *)((const char *)talentsData + offSize);
        if (AcObjReadable(arr) && afterN > beforeN && afterN <= 64)
        {
            void **items = (void **)((const char *)arr + 0x20);
            for (int i = beforeN; i < afterN; ++i)
            {
                void *td = items[i];
                if (!AcObjReadable(td)) continue;
                char pk[64] = { 0 };
                CsToUtf8(*(Il2CppString **)((const char *)td + 0x20), pk, sizeof(pk));
                if (!pk[0] || strncmp(pk, "arkeq_", 6) == 0) continue;
                Il2CppObject *dup = ir::Invoke(g_mTalentDup, td, nullptr);
                if (!AcObjReadable(dup)) continue;
                char newKey[96];
                snprintf(newKey, sizeof(newKey), "arkeq_%s_%s", ownerId, pk);
                Il2CppString *nk = NewStr(newKey);
                if (!nk) continue;
                memcpy((char *)dup + 0x20, &nk, sizeof(void *));
                if (g_kEquipTalentData && *(Il2CppClass **)dup == g_kEquipTalentData)
                {
                    void *nullPtr = nullptr;
                    memcpy((char *)dup + 0x70, &nullPtr, sizeof(void *)); // validModeIndices = null（全形态生效）
                }
                items[i] = dup;
                Log("[equip] 跨干员模组天赋重命名保留原天赋：%s <- %s (%s -> %s)", charId, ownerId, pk, newKey);
            }
        }
    }
}

// UniEquipUtil.ReplaceTalentPrefab(unit, unitModes, equips, level, phase, potential, charDirection, onEquipProcessed)
// ★ 跨干员模组时跳过原版 ReplaceTalentPrefab，防止它按同名 "1"/"2" 覆盖并摧毁接收者的原天赋组件；
//   改由 MountCrossOpEquipTalentsForUnit 在 _directionTransform 上以追加方式挂载（含 TALENT 预制体与 TALENT_DATA_ONLY）。
static void DetourReplaceTalentPrefab(void *unit, void *unitModes, void *equips, int level, int phase, int potential,
                                      void *charDirection, void *onEquipProcessed, void *mi)
{
    typedef void (*Fn)(void *, void *, void *, int, int, int, void *, void *, void *);
    Fn orig = (Fn)g_origReplaceTalentPrefab;
    if (!orig) return;

    if (AcObjReadable(unit))
    {
        void *bcd = SafeCharData(unit);
        if (AcObjReadable(bcd))
        {
            char cid[48] = { 0 }, own[48] = { 0 };
            CsToUtf8(*(Il2CppString **)((const char *)bcd + 0x10), cid, sizeof(cid));
            if (cid[0] && FindCrossOpEquipOwnerInBcd(bcd, cid, own, sizeof(own)))
            {
                Log("[equip] 跨干员模组跳过原版 ReplaceTalentPrefab（保留 %s 原天赋，模组来自 %s）", cid, own);
                return;
            }
        }
    }
    orig(unit, unitModes, equips, level, phase, potential, charDirection, onEquipProcessed, mi);
}

// 跨干员模组挂载（同时支持 target==TALENT(3) 独立预制体 与 target==TALENT_DATA_ONLY(4) 来源干员本体 BasicTalent）：
//   1) 所有组件统一挂在 Character._directionTransform（不随 UnitMode 切换被禁用，开技能全形态生效）；
//   2) 将 *ioTalentsData 重排为「接收者原天赋在前，跨干员模组天赋在后」。
static void MountCrossOpEquipTalentsForUnit(void *self, void *bcd, const char *charId, void **ioTalentsData)
{
    if (!AcObjReadable(self) || !AcObjReadable(bcd) || !charId || !charId[0] || !ioTalentsData || !*ioTalentsData) return;
    if (!g_mGetCharPath || !g_mResLoad || (!g_mObjInst1 && !g_mObjInst2) || !g_mCompGetGo || !g_mCompGetTf ||
        !g_mGoGetComp || !g_mGoSetActive || !g_tBasicTalent || !g_mTalentDup || !g_mBtGetKey)
        return;

    Il2CppApi &api = ir::Api();
    if (!api.il2cpp_class_get_field_from_name || !api.il2cpp_field_get_offset) return;

    char ownerId[48] = { 0 };
    if (!FindCrossOpEquipOwnerInBcd(bcd, charId, ownerId, sizeof(ownerId))) return;

    // 1) 收集 bcd.uniEquips (+0x130) 中所有 TALENT(3) 与 TALENT_DATA_ONLY(4) 部件
    void *ueList = *(void **)((const char *)bcd + 0x130);
    if (!AcObjReadable(ueList)) return;
    FieldInfo *uFi = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)ueList, "_items");
    FieldInfo *uFs = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)ueList, "_size");
    if (!uFi || !uFs) return;
    void *uArr = *(void **)((const char *)ueList + api.il2cpp_field_get_offset(uFi));
    const int uN = *(const int *)((const char *)ueList + api.il2cpp_field_get_offset(uFs));
    if (!AcObjReadable(uArr) || uN <= 0 || uN > 16) return;

    struct CrossEqPart { int target; char origKey[48]; char resKey[96]; };
    CrossEqPart parts[8];
    int partN = 0;
    void **uItems = (void **)((const char *)uArr + 0x20);
    for (int ui = 0; ui < uN && partN < 8; ++ui)
    {
        void *ue = uItems[ui];
        if (!AcObjReadable(ue)) continue;
        void *ed = *(void **)((const char *)ue + 0x10); // BattleUniEquipData
        if (!AcObjReadable(ed)) continue;
        const int target = *(const int *)((const char *)ed + 0x18);
        const unsigned char isTok = *(const unsigned char *)((const char *)ed + 0x1C);
        if ((target != 3 && target != 4) || isTok != 0) continue;
        char rk[96] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)ed + 0x10), rk, sizeof(rk));
        void *bundle = *(void **)((const char *)ed + 0x30); // EquipTalentDataBundle
        if (!AcObjReadable(bundle)) continue;
        void *cands = *(void **)((const char *)bundle + 0x18); // EquipTalentData[] candidates
        if (!AcObjReadable(cands)) continue;
        const int32_t cn = *(const int32_t *)((const char *)cands + 0x18);
        void **cItems = (void **)((const char *)cands + 0x20);
        for (int32_t ci = 0; ci < cn && ci < 16 && partN < 8; ++ci)
        {
            if (!AcObjReadable(cItems[ci])) continue;
            char pk[48] = { 0 };
            CsToUtf8(*(Il2CppString **)((const char *)cItems[ci] + 0x20), pk, sizeof(pk));
            if (!pk[0]) continue;
            bool dup = false;
            for (int k = 0; k < partN; ++k)
                if (strcmp(parts[k].origKey, pk) == 0 && parts[k].target == target) { dup = true; break; }
            if (!dup)
            {
                parts[partN].target = target;
                snprintf(parts[partN].origKey, sizeof(parts[partN].origKey), "%s", pk);
                snprintf(parts[partN].resKey, sizeof(parts[partN].resKey), "%s", rk);
                ++partN;
            }
        }
    }
    if (partN <= 0) return;

    void *selfTf = ir::Invoke(g_mCompGetTf, self, nullptr);
    if (!AcObjReadable(selfTf)) return;
    bool isDirTf = false;
    void *mountTf = GetUnitMountTransform(self, selfTf, &isDirTf);

    // 预备原模组干员预制体（仅当存在 target==4 时加载）
    Il2CppObject *ownerPrefab = nullptr;
    Il2CppObject *ownerPrefabBts = nullptr;
    unsigned char incInact = 1;
    auto loadBtsFromPrefab = [&](Il2CppObject *pf) -> Il2CppObject * {
        if (!AcObjReadable(pf)) return nullptr;
        Il2CppObject *bts = nullptr;
        if (g_mGoGetInChildren2) { void *ka[2] = { g_tBasicTalent, &incInact }; bts = ir::Invoke(g_mGoGetInChildren2, pf, ka); }
        if (!AcObjReadable(bts) && g_mCompGetInChildren2) { void *ka[2] = { g_tBasicTalent, &incInact }; bts = ir::Invoke(g_mCompGetInChildren2, pf, ka); }
        if (!AcObjReadable(bts))
        {
            Il2CppObject *pgo = ir::Invoke(g_mCompGetGo, pf, nullptr);
            if (AcObjReadable(pgo) && g_mGoGetInChildren2) { void *ka[2] = { g_tBasicTalent, &incInact }; bts = ir::Invoke(g_mGoGetInChildren2, pgo, ka); }
        }
        return bts;
    };

    auto mountPrefabGo = [&](void *srcGo, const char *origKey, const char *mountedKey, bool matchKey) -> int {
        if (!AcObjReadable(srcGo)) return 0;
        Il2CppObject *clonedGo = nullptr;
        bool usedRootInst = false;
        if (g_mObjInst1) { void *oia1[1] = { srcGo }; clonedGo = ir::Invoke(g_mObjInst1, nullptr, oia1); usedRootInst = AcObjReadable(clonedGo); }
        if (!AcObjReadable(clonedGo) && g_mObjInst2) { void *oia[2] = { srcGo, mountTf }; clonedGo = ir::Invoke(g_mObjInst2, nullptr, oia); }
        if (!AcObjReadable(clonedGo)) return 0;
        unsigned char act = 1;
        void *saa[1] = { &act };
        ir::Invoke(g_mGoSetActive, clonedGo, saa);

        Il2CppObject *clonedBts = nullptr;
        if (g_mGoGetInChildren2) { void *ka[2] = { g_tBasicTalent, &incInact }; clonedBts = ir::Invoke(g_mGoGetInChildren2, clonedGo, ka); }
        int32_t cbn = AcObjReadable(clonedBts) ? *(const int32_t *)((const char *)clonedBts + 0x18) : 0;
        void *singleBt = nullptr;
        if (cbn <= 0) { void *gca[1] = { g_tBasicTalent }; singleBt = ir::Invoke(g_mGoGetComp, clonedGo, gca); if (AcObjReadable(singleBt)) cbn = 1; }
        void *nullPtr = nullptr;
        int addedCnt = 0;
        for (int32_t bi = 0; bi < cbn && bi < 16; ++bi)
        {
            void *clonedBt = singleBt ? singleBt : ((void **)((const char *)clonedBts + 0x20))[bi];
            if (!AcObjReadable(clonedBt)) continue;
            if (matchKey && cbn > 1)
            {
                Il2CppObject *ks = ir::Invoke(g_mBtGetKey, clonedBt, nullptr);
                char kb[64] = { 0 };
                CsToUtf8((Il2CppString *)ks, kb, sizeof(kb));
                if (strcmp(kb, origKey) != 0) continue;
            }
            void *ab = *(void **)((const char *)clonedBt + g_offBtAbility);
            if (!AcObjReadable(ab) && g_mBtAwake) { ir::Invoke(g_mBtAwake, clonedBt, nullptr); ab = *(void **)((const char *)clonedBt + g_offBtAbility); }
            if (g_offBtParentMode) memcpy((char *)clonedBt + g_offBtParentMode, &nullPtr, sizeof(void *));
            Il2CppString *mkStr = NewStr(mountedKey);
            if (!mkStr) continue;
            memcpy((char *)clonedBt + g_offBtOverwriteKey, &mkStr, sizeof(void *));
            if (g_offBtSkillIdxList) memcpy((char *)clonedBt + g_offBtSkillIdxList, &nullPtr, sizeof(void *));
            if (UnitAppendBasicTalent(self, clonedBt)) ++addedCnt;
        }
        if (usedRootInst && g_mGoGetTf && g_mTfSetParent2)
        {
            Il2CppObject *clonedTf = ir::Invoke(g_mGoGetTf, clonedGo, nullptr);
            if (AcObjReadable(clonedTf)) { unsigned char ws = 0; void *spa[2] = { mountTf, &ws }; ir::Invoke(g_mTfSetParent2, clonedTf, spa); }
        }
        return addedCnt;
    };

    int mountedParts = 0;
    for (int pi = 0; pi < partN; ++pi)
    {
        char mountedKey[96];
        snprintf(mountedKey, sizeof(mountedKey), "arkeq_%s_%s", ownerId, parts[pi].origKey);
        if (UnitTalentsCountKey(self, mountedKey) > 0) { ++mountedParts; continue; }

        if (parts[pi].target == 3 && parts[pi].resKey[0] && g_mGetEquipPath)
        {
            Il2CppString *rks = NewStr(parts[pi].resKey);
            void *epa[1] = { rks };
            Il2CppString *epath = rks ? (Il2CppString *)ir::Invoke(g_mGetEquipPath, nullptr, epa) : nullptr;
            void *rla[1] = { epath };
            Il2CppObject *eqPf = epath ? ir::Invoke(g_mResLoad, nullptr, rla) : nullptr;
            if (AcObjReadable(eqPf))
            {
                int ac = mountPrefabGo(eqPf, parts[pi].origKey, mountedKey, false);
                if (ac > 0) ++mountedParts;
                Log("[equip] 挂载跨干员模组预制体(TALENT)：%s <- %s (%s -> %s, dirTf=%d, cnt=%d)",
                    charId, ownerId, parts[pi].resKey, mountedKey, isDirTf ? 1 : 0, ac);
            }
        }
        else if (parts[pi].target == 4)
        {
            if (!ownerPrefab)
            {
                Il2CppString *oIdStr = NewStr(ownerId);
                void *gpa[1] = { oIdStr };
                Il2CppString *srcPath = oIdStr ? (Il2CppString *)ir::Invoke(g_mGetCharPath, nullptr, gpa) : nullptr;
                void *rla[1] = { srcPath };
                ownerPrefab = srcPath ? ir::Invoke(g_mResLoad, nullptr, rla) : nullptr;
                ownerPrefabBts = loadBtsFromPrefab(ownerPrefab);
            }
            if (!AcObjReadable(ownerPrefabBts)) continue;
            void *srcGos[8];
            memset(srcGos, 0, sizeof(srcGos));
            const int srcMatchCnt = CollectSrcTalentObjects(ownerPrefabBts, ownerPrefab, parts[pi].origKey, srcGos, 8);
            int curCnt = 0;
            for (int gi = 0; gi < 8 && srcGos[gi] && curCnt < srcMatchCnt; ++gi)
                curCnt += mountPrefabGo(srcGos[gi], parts[pi].origKey, mountedKey, true);
            if (curCnt > 0) ++mountedParts;
            Log("[equip] 挂载跨干员模组天赋(TALENT_DATA_ONLY)：%s <- %s (%s -> %s, dirTf=%d, cnt=%d)",
                charId, ownerId, parts[pi].origKey, mountedKey, isDirTf ? 1 : 0, curCnt);
        }
    }

    // 2) 重排 *ioTalentsData：保证接收者原生天赋排在前面，跨干员模组天赋（arkeq_*）排在后面
    void *tList = *ioTalentsData;
    Il2CppClass *tlCls = *(Il2CppClass **)tList;
    FieldInfo *tFi = api.il2cpp_class_get_field_from_name(tlCls, "_items");
    FieldInfo *tFs = api.il2cpp_class_get_field_from_name(tlCls, "_size");
    if (tFi && tFs)
    {
        void *tArr = *(void **)((const char *)tList + api.il2cpp_field_get_offset(tFi));
        const int tN = *(const int *)((const char *)tList + api.il2cpp_field_get_offset(tFs));
        if (AcObjReadable(tArr) && tN > 1 && tN <= 64)
        {
            void **tItems = (void **)((const char *)tArr + 0x20);
            void *reordered[64];
            int rn = 0;
            bool needReorder = false;
            bool seenEq = false;
            for (int i = 0; i < tN; ++i)
            {
                char pk[64] = { 0 };
                if (AcObjReadable(tItems[i]))
                    CsToUtf8(*(Il2CppString **)((const char *)tItems[i] + 0x20), pk, sizeof(pk));
                if (strncmp(pk, "arkeq_", 6) == 0) seenEq = true;
                else
                {
                    if (seenEq) needReorder = true;
                    reordered[rn++] = tItems[i];
                }
            }
            if (needReorder)
            {
                for (int i = 0; i < tN && rn < 64; ++i)
                {
                    char pk[64] = { 0 };
                    if (AcObjReadable(tItems[i]))
                        CsToUtf8(*(Il2CppString **)((const char *)tItems[i] + 0x20), pk, sizeof(pk));
                    if (strncmp(pk, "arkeq_", 6) == 0) reordered[rn++] = tItems[i];
                }
                for (int i = 0; i < rn; ++i) tItems[i] = reordered[i];
            }
        }
    }
}

// Character._PreprocessTalents(talentsData, trait, out talentMap, blackboard)
static void DetourPreprocessTalents(void *self, void *talentsData, void *traitData, void *talentMapRef, void *blackboard)
{
    typedef void (*Fn)(void *, void *, void *, void *, void *);
    Fn orig = (Fn)g_origPreprocess;
    if (!orig) return;
    if (AcObjReadable(self))
    {
        void *data = SafeCharData(self);
        if (AcObjReadable(data))
        {
            char cid[48] = { 0 };
            CsToUtf8(*(Il2CppString **)((const char *)data + 0x10), cid, sizeof(cid));
            if (cid[0])
            {
                MountCrossOpEquipTalentsForUnit(self, data, cid, &talentsData);
                if (g_copyTalent && g_talentRuleN > 0)
                    MountCopiedTalentsForUnit(self, cid, &talentsData);
            }
        }
    }
    orig(self, talentsData, traitData, talentMapRef, blackboard);
}

static unsigned char DetourUiUpdateTalent(void *self, void *data, void *queries,
                                          unsigned char isToken, int level, int phase,
                                          int potential, void *mi)
{
    typedef unsigned char (*Fn)(void *, void *, void *, unsigned char, int, int, int, void *);
    Fn orig = (Fn)g_origUiUpdateTalent;

    // 检测 queries (List<UniqueEquipPair>) 里是否包含跨干员模组
    struct CrossUiEq { char equipId[64]; int lv; };
    CrossUiEq crossEqs[4];
    int crossEqN = 0;
    Il2CppApi &api = ir::Api();
    if (!isToken && AcObjReadable(data) && AcObjReadable(queries) &&
        api.il2cpp_class_get_field_from_name && api.il2cpp_field_get_offset)
    {
        Il2CppClass *qlc = *(Il2CppClass **)queries;
        FieldInfo *qFi = api.il2cpp_class_get_field_from_name(qlc, "_items");
        FieldInfo *qFs = api.il2cpp_class_get_field_from_name(qlc, "_size");
        if (qFi && qFs)
        {
            void *qArr = *(void **)((const char *)queries + api.il2cpp_field_get_offset(qFi));
            const int qN = *(const int *)((const char *)queries + api.il2cpp_field_get_offset(qFs));
            if (AcObjReadable(qArr) && qN > 0 && qN <= 8)
            {
                int qStride = api.il2cpp_array_element_size ? (int)api.il2cpp_array_element_size(*(Il2CppClass **)qArr) : 16;
                if (qStride < 8 || qStride > 32) qStride = 16;
                for (int qi = 0; qi < qN && crossEqN < 4; ++qi)
                {
                    const char *el = (const char *)qArr + 0x20 + (size_t)qi * (size_t)qStride;
                    Il2CppString *ek = *(Il2CppString **)el;
                    int elv = *(const int *)(el + 8);
                    if (!AcObjReadable(ek) || elv <= 0) continue;
                    char eid[64] = { 0 }, own[48] = { 0 };
                    CsToUtf8(ek, eid, sizeof(eid));
                    if (!eid[0] || !ArkGraftLookupEquipOwner(eid, own, sizeof(own))) continue;
                    void *ocd = nullptr;
                    if (LookupCharData(own, &ocd) && ocd != data)
                    {
                        snprintf(crossEqs[crossEqN].equipId, sizeof(crossEqs[crossEqN].equipId), "%s", eid);
                        crossEqs[crossEqN].lv = elv;
                        ++crossEqN;
                    }
                }
            }
        }
    }

    // 跨干员模组：给原版传入 queries=nullptr，保证原版完整显示接收者的全部原有天赋，再把模组效果追加在后面！
    void *passQueries = (crossEqN > 0) ? nullptr : queries;
    unsigned char shown = orig ? orig(self, data, passQueries, isToken, level, phase, potential, mi) : 0;

    if (isToken || !AcObjReadable(self) || !AcObjReadable(data))
        return shown;
    if (crossEqN <= 0 && (!g_copyTalent || g_talentRuleN <= 0))
        return shown;
    if (!g_mTalentPairUpdate || !g_mCompGetGo || !g_mGoSetActive)
        return shown;

    void *list = *(void **)((const char *)self + g_offUiTalentList);
    if (!AcObjReadable(list)) return shown;

    Il2CppClass *kList = *(Il2CppClass **)list;
    FieldInfo *fi = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(kList, "_items") : nullptr;
    FieldInfo *fs = api.il2cpp_class_get_field_from_name ? api.il2cpp_class_get_field_from_name(kList, "_size") : nullptr;
    MethodInfo *mListAdd = FindNonGenericMethod(kList, "Add", 1);
    if (!fi || !fs || !api.il2cpp_field_get_offset) return shown;
    const size_t offItems = api.il2cpp_field_get_offset(fi);
    const size_t offSize  = api.il2cpp_field_get_offset(fs);

    int added = 0;
    int scanIdx = 0;
    auto appendUiTalentPair = [&](const char *titleUtf8, void *talentDataObj, const char *fallbackDesc) -> bool {
        if (!titleUtf8 || !titleUtf8[0]) return false;
        void *pair = nullptr;
        void *arr = *(void **)((const char *)list + offItems);
        const int32_t sz = *(const int32_t *)((const char *)list + offSize);
        if (AcObjReadable(arr) && g_mGoGetActiveSelf)
        {
            void **items = (void **)((const char *)arr + 0x20);
            for (; scanIdx < sz; ++scanIdx)
            {
                void *cand = items[scanIdx];
                if (!AcObjReadable(cand)) continue;
                Il2CppObject *go = ir::Invoke(g_mCompGetGo, cand, nullptr);
                if (!AcObjReadable(go)) continue;
                Il2CppObject *actR = ir::Invoke(g_mGoGetActiveSelf, go, nullptr);
                if (actR && !UnboxBool(actR)) { pair = cand; ++scanIdx; break; }
            }
        }
        if (!pair && g_mObjInst2 && g_mCompGetTf && g_mGoGetComp && g_tTalentPair && mListAdd)
        {
            void *prefabPair = *(void **)((const char *)self + g_offUiTalentPrefab);
            void *layoutGrp  = *(void **)((const char *)self + g_offUiTalentLayout);
            if (AcObjReadable(prefabPair) && AcObjReadable(layoutGrp))
            {
                Il2CppObject *prefabGo = ir::Invoke(g_mCompGetGo, prefabPair, nullptr);
                Il2CppObject *layoutTf = ir::Invoke(g_mCompGetTf, layoutGrp, nullptr);
                if (AcObjReadable(prefabGo) && AcObjReadable(layoutTf))
                {
                    void *ia[2] = { prefabGo, layoutTf };
                    Il2CppObject *clonedGo = ir::Invoke(g_mObjInst2, nullptr, ia);
                    if (AcObjReadable(clonedGo))
                    {
                        void *ga[1] = { g_tTalentPair };
                        Il2CppObject *comp = ir::Invoke(g_mGoGetComp, clonedGo, ga);
                        if (AcObjReadable(comp))
                        {
                            pair = comp;
                            void *la[1] = { pair };
                            ir::Invoke(mListAdd, list, la);
                            scanIdx = *(const int32_t *)((const char *)list + offSize);
                        }
                    }
                }
            }
        }
        if (!AcObjReadable(pair)) return false;
        Il2CppObject *pairGo = ir::Invoke(g_mCompGetGo, pair, nullptr);
        if (AcObjReadable(pairGo)) { unsigned char act = 1; void *sa[1] = { &act }; ir::Invoke(g_mGoSetActive, pairGo, sa); }
        Il2CppString *titleStr = NewStr(titleUtf8);
        Il2CppString *descStr = nullptr;
        if (AcObjReadable(talentDataObj))
        {
            Il2CppString *rawDesc = nullptr;
            if (g_mTalentGetDesc) rawDesc = (Il2CppString *)ir::Invoke(g_mTalentGetDesc, talentDataObj, nullptr);
            if (!AcObjReadable(rawDesc)) rawDesc = *(Il2CppString **)((const char *)talentDataObj + 0x30);
            if (AcObjReadable(rawDesc) && g_mFormatRichText)
            {
                void *fa[1] = { rawDesc };
                Il2CppObject *fmt = ir::Invoke(g_mFormatRichText, nullptr, fa);
                if (AcObjReadable(fmt)) descStr = (Il2CppString *)fmt;
            }
            if (!AcObjReadable(descStr) && AcObjReadable(rawDesc)) descStr = rawDesc;
        }
        if (!AcObjReadable(descStr)) descStr = NewStr((fallbackDesc && fallbackDesc[0]) ? fallbackDesc : "");
        if (!titleStr) return false;
        void *ua[2] = { titleStr, descStr };
        ir::Invoke(g_mTalentPairUpdate, pair, ua);
        ++added;
        return true;
    };

    // 1) 将跨干员模组效果追加在原有天赋之后（含模组天赋与特性强化）
    for (int ci = 0; ci < crossEqN && added < 8; ++ci)
    {
        void *pack = ArkGraftLookupEquipPack(crossEqs[ci].equipId);
        if (!AcObjReadable(pack)) continue;
        void *phList = *(void **)((const char *)pack + 0x10); // List<BattleEquipPerLevelPack>
        if (!AcObjReadable(phList)) continue;
        FieldInfo *pFi = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)phList, "_items");
        FieldInfo *pFs = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)phList, "_size");
        if (!pFi || !pFs) continue;
        void *pArr = *(void **)((const char *)phList + api.il2cpp_field_get_offset(pFi));
        const int pN = *(const int *)((const char *)phList + api.il2cpp_field_get_offset(pFs));
        if (!AcObjReadable(pArr) || pN <= 0 || pN > 10) continue;
        void *lvPack = nullptr;
        void **pItems = (void **)((const char *)pArr + 0x20);
        for (int pi = 0; pi < pN; ++pi)
        {
            if (!AcObjReadable(pItems[pi])) continue;
            if (*(const int *)((const char *)pItems[pi] + 0x10) == crossEqs[ci].lv) { lvPack = pItems[pi]; break; }
        }
        if (!lvPack && pN > 0) lvPack = pItems[pN - 1];
        if (!AcObjReadable(lvPack)) continue;

        void *partsList = *(void **)((const char *)lvPack + 0x18); // List<BattleUniEquipData>
        if (!AcObjReadable(partsList)) continue;
        FieldInfo *ptFi = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)partsList, "_items");
        FieldInfo *ptFs = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)partsList, "_size");
        if (!ptFi || !ptFs) continue;
        void *ptArr = *(void **)((const char *)partsList + api.il2cpp_field_get_offset(ptFi));
        const int ptN = *(const int *)((const char *)partsList + api.il2cpp_field_get_offset(ptFs));
        if (!AcObjReadable(ptArr) || ptN <= 0 || ptN > 16) continue;
        void **ptItems = (void **)((const char *)ptArr + 0x20);
        for (int k = 0; k < ptN && added < 8; ++k)
        {
            void *ed = ptItems[k];
            if (!AcObjReadable(ed)) continue;
            const int tgt = *(const int *)((const char *)ed + 0x18);
            const unsigned char isTok = *(const unsigned char *)((const char *)ed + 0x1C);
            if ((tgt != 3 && tgt != 4) || isTok != 0) continue;
            void *bundle = *(void **)((const char *)ed + 0x30);
            if (!AcObjReadable(bundle)) continue;
            void *cands = *(void **)((const char *)bundle + 0x18);
            if (!AcObjReadable(cands)) continue;
            const int32_t cn = *(const int32_t *)((const char *)cands + 0x18);
            void **cItems = (void **)((const char *)cands + 0x20);
            void *best = nullptr;
            for (int32_t j = 0; j < cn && j < 16; ++j)
            {
                void *cand = cItems[j];
                if (!AcObjReadable(cand)) continue;
                const int reqPh  = *(const int *)((const char *)cand + 0x10);
                const int reqLv  = *(const int *)((const char *)cand + 0x14);
                const int reqPot = *(const int *)((const char *)cand + 0x18);
                if (reqPh <= phase && reqLv <= level && reqPot <= potential) best = cand;
            }
            if (!best && cn > 0 && AcObjReadable(cItems[cn - 1])) best = cItems[cn - 1];
            if (!AcObjReadable(best)) continue;
            char enm[96] = { 0 };
            CsToUtf8(*(Il2CppString **)((const char *)best + 0x28), enm, sizeof(enm));
            char title[128];
            snprintf(title, sizeof(title), "[模组] %s", enm[0] ? enm : crossEqs[ci].equipId);
            appendUiTalentPair(title, best, "");
        }
    }

    if (!g_copyTalent || g_talentRuleN <= 0)
        return (shown || added > 0) ? 1 : 0;

    char seenKeys[8][96];
    int  seenN = 0;
    const LONG rn = g_talentRuleN;

    for (LONG ri = 0; ri < rn && ri < TALENT_RULE_MAX && added < 8; ++ri)
    {
        const TalentRule &rule = g_talentRules[ri];
        if (!rule.enabled || !rule.targetId[0] || !rule.srcId[0]) continue;
        void *tcd = nullptr;
        if (!LookupCharData(rule.targetId, &tcd) || tcd != data) continue;

        CharTalentInfo infos[8];
        const int tn = CollectCharTalents(rule.srcId, infos, 8, nullptr, nullptr, 0, nullptr, 0);
        for (int ti = 0; ti < tn && added < 8; ++ti)
        {
            if (rule.talentIdx >= 0 && infos[ti].idx != rule.talentIdx) continue;
            if (!infos[ti].name[0]) continue;

            char ukey[96];
            snprintf(ukey, sizeof(ukey), "%s|%s|%d", rule.srcId, infos[ti].prefabKey, infos[ti].idx);
            bool dup = false;
            for (int si = 0; si < seenN; ++si)
                if (strcmp(seenKeys[si], ukey) == 0) { dup = true; break; }
            if (dup) continue;

            char title[96];
            snprintf(title, sizeof(title), "[复制] %s", infos[ti].name);
            if (appendUiTalentPair(title, infos[ti].talentData, infos[ti].desc) && seenN < 8)
                snprintf(seenKeys[seenN++], sizeof(seenKeys[0]), "%s", ukey);
        }
    }

    return (shown || added > 0) ? 1 : 0;
}

static void *DetourGetSkillData(void *skillId, int lvl, int spec)
{
    typedef void *(*Fn)(void *, int, int);
    Fn orig = (Fn)g_origSkillData;
    if (!orig) return nullptr;
    void *r = orig(skillId, lvl, spec);
    if (!AcObjReadable(r) || g_ovN <= 0) return r;
    char sid[64] = { 0 };
    CsToUtf8((Il2CppString *)skillId, sid, sizeof(sid));
    SkillOv *o = FindOvBySkill(sid);
    if (!o) return r;
    ApplySkillTypes(r, o->skillType, o->spType);
    ApplySpValues(r, o->spCost, o->initSp, o->spRegen);
    void *bb = *(void **)((const char *)r + 0x60);
    if (AcObjReadable(bb) && o->nKeys > 0)
    {
        MethodInfo *mSet = ir::ClassMethod(*(Il2CppClass **)bb, "Assign", 2);
        if (mSet)
            for (int i = 0; i < o->nKeys; ++i)
            {
                Il2CppString *ks = NewStr(o->keys[i]);
                float v = o->vals[i];
                if (!ks) continue;
                void *a[2] = { ks, &v };
                ir::Invoke(mSet, bb, a);
            }
    }
    Log("[skill] 重建时套用改动：%s（spCost=%d keys=%d）", sid, o->spCost, o->nKeys);
    return r;
}

// 手动加一个 key（天赋描述里常没有占位符，靠这个补）
static void DoAddKey()
{
    if (!g_keyAdd[0]) return;
    if (!ArkBattleLive()) { snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡"); return; }
    Il2CppApi &api = ir::Api();
    void *obj = nullptr;
    void *bb = GetSelectedBlackboard(api, &obj);
    if (!bb) { Log("[bb] 加 key 失败：没有 blackboard"); snprintf(g_msg, sizeof(g_msg), "没有 blackboard"); return; }
    MethodInfo *mF = ir::ClassMethod(*(Il2CppClass **)bb, "TryGetFloat", 2);
    if (!mF) { Log("[bb] TryGetFloat 未解析"); return; }
    Il2CppString *ks = NewStr(g_keyAdd);
    if (!ks) return;
    float v = 0.0f;
    void *a[2] = { ks, &v };
    Il2CppObject *r = ir::Invoke(mF, bb, a);
    if (!r || !UnboxBool(r)) { Log("[bb] 没有这个 key：%s", g_keyAdd); snprintf(g_msg, sizeof(g_msg), "没有这个 key"); return; }
    for (int i = 0; i < g_bbN; ++i)
    {
        if (strcmp(g_bbKey[i], g_keyAdd) == 0)
        {
            g_bbVal[i] = v;
            snprintf(g_msg, sizeof(g_msg), "已刷新 %s", g_keyAdd);
            return;
        }
    }
    if (g_bbN < 16)
    {
        LONG n = g_bbN;
        snprintf(g_bbKey[n], 48, "%s", g_keyAdd);
        g_bbVal[n] = v;
        g_bbN = n + 1;
        Log("[bb] 已添加 %s = %.4f", g_keyAdd, v);
        snprintf(g_msg, sizeof(g_msg), "添加 %s", g_keyAdd);
    }
}
static void DoWriteBlackboard()
{
    if (!ArkBattleLive()) { snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡"); snprintf(g_bbStatus, sizeof(g_bbStatus), "未在战斗中"); return; }
    Il2CppApi &api = ir::Api();
    void *obj = nullptr;
    void *bb = GetSelectedBlackboard(api, &obj);
    if (!bb && g_descSel > 0) { Log("[bb] 没有 blackboard"); snprintf(g_bbStatus, sizeof(g_bbStatus), "没有 blackboard"); return; }

    int n = 0;
    if (AcObjReadable(bb) && g_bbN > 0)
    {
        MethodInfo *mSet = ir::ClassMethod(*(Il2CppClass **)bb, "Assign", 2);
        if (!mSet) { Log("[bb] Assign(key,float) 未解析"); }
        else
        {
            for (int i = 0; i < g_bbN; ++i)
            {
                Il2CppString *ks = NewStr(g_bbKey[i]);
                float v = g_bbVal[i];
                if (!ks) continue;
                void *a[2] = { ks, &v };
                ir::Invoke(mSet, bb, a);
                ++n;
                Log("[bb] %s <- %.4f", g_bbKey[i], v);
            }
        }
    }

    // 技能专属：类型 / 技力 / 全量同步 / 重建钩子。天赋不走这些
    if (g_descSel <= 0 && AcObjReadable(obj))
    {
        char sid[64] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)obj + 0x18), sid, sizeof(sid));
        snprintf(g_targetSkillId, sizeof(g_targetSkillId), "%s", sid);
        ApplySkillTypes(obj, g_skillType, g_spType);
        ApplySpValues(obj, g_spCost, g_initSp, g_spRegen);
        if (sid[0])
        {
            SkillOv *o = UpsertOv(sid, g_req.charId);
            if (o)
            {
                o->spCost = g_spCost;
                o->initSp = g_initSp;
                o->skillType = g_skillType;
                o->spType = g_spType;
                o->spRegen = g_spRegen;
                o->nKeys = (int)(g_bbN < 16 ? g_bbN : 16);
                for (int i = 0; i < o->nKeys; ++i)
                {
                    snprintf(o->keys[i], 48, "%s", g_bbKey[i]);
                    o->vals[i] = g_bbVal[i];
                }
                Log("[ov] 覆盖表 += %s（spCost=%d initSp=%d regen=%.2f keys=%d，共 %d 条）",
                    sid, o->spCost, o->initSp, o->spRegen, o->nKeys, g_ovN);
                PatchDeckSkillData(sid, o);
            }
        }
        Log("[bb] 技能写入完成（%d 项，skillId=%s）", n, sid);
    }
    else
    {
        Log("[bb] 天赋写入完成（%d 项，不触碰技能）", n);
    }

    int ok = 0;
    if (AcObjReadable(bb) && g_bbN > 0)
    {
        MethodInfo *mF = ir::ClassMethod(*(Il2CppClass **)bb, "TryGetFloat", 2);
        for (int i = 0; i < g_bbN; ++i)
        {
            Il2CppString *ks = NewStr(g_bbKey[i]);
            float v = -999.0f;
            void *a[2] = { ks, &v };
            Il2CppObject *r = (ks && mF) ? ir::Invoke(mF, bb, a) : nullptr;
            const bool got = r && UnboxBool(r);
            Log("[bb]   %s = %.4f（写入 %.4f）%s", g_bbKey[i], v, g_bbVal[i], got ? "ok" : "读不到");
            if (got && v - g_bbVal[i] < 0.0001f && g_bbVal[i] - v < 0.0001f) ++ok;
        }
    }
    SYSTEMTIME st; GetLocalTime(&st);
    snprintf(g_bbStatus, sizeof(g_bbStatus), "已写入 %d/%d 项 + 技力参数 @%02d:%02d:%02d",
             ok, (int)g_bbN, st.wHour, st.wMinute, st.wSecond);
    Log("[bb] %s", g_bbStatus);
    snprintf(g_msg, sizeof(g_msg), "%s", g_bbStatus);
}

// 把 {key:fmt} 占位符按 blackboard 当前值解析成字面数字，保留 <@ba.vup> 富文本标签
static void DoResolveDesc()
{
    Il2CppApi &api = ir::Api();
    void *obj = nullptr;
    void *field = GetSelectedDescField(api, &obj);
    if (!field || !Plausible(obj)) { Log("[desc] 解析失败：目标为空"); return; }
    void *bb = *(void **)((const char *)obj + (g_descSel > 0 ? 0x40 : 0x60));
    if (!Plausible(bb)) { Log("[desc] 没有 blackboard"); }

    MethodInfo *mF = nullptr, *mI = nullptr;
    if (Plausible(bb))
    {
        Il2CppClass *kb = *(Il2CppClass **)bb;
        mF = ir::ClassMethod(kb, "TryGetFloat", 2);
        mI = ir::ClassMethod(kb, "TryGetInt", 2);
    }

    char out[4096] = { 0 };
    size_t o = 0;
    int replaced = 0, missed = 0;
    for (size_t i = 0; g_descBuf[i] && o + 32 < sizeof(out); )
    {
        if (g_descBuf[i] == '{')
        {
            const char *close = strchr(g_descBuf + i, '}');
            if (close)
            {
                char token[64] = { 0 };
                size_t tl = (size_t)(close - (g_descBuf + i)) - 1;
                if (tl < sizeof(token))
                {
                    memcpy(token, g_descBuf + i + 1, tl);
                    token[tl] = 0;
                    char key[48] = { 0 };
                    const char *fmt = "";
                    const char *colon = strchr(token, ':');
                    if (colon) { size_t kl = (size_t)(colon - token); if (kl < sizeof(key)) { memcpy(key, token, kl); key[kl] = 0; fmt = colon + 1; } }
                    else snprintf(key, sizeof(key), "%s", token);

                    char numTxt[64] = { 0 };
                    bool got = false;
                    if (mF && api.il2cpp_string_new)
                    {
                        Il2CppString *ks = api.il2cpp_string_new(key);
                        float v = 0.0f;
                        if (ks) { void *a[2] = { ks, &v }; Il2CppObject *r = ir::Invoke(mF, bb, a); got = r && UnboxBool(r); }
                        if (got)
                        {
                            if (strchr(fmt, '%')) snprintf(numTxt, sizeof(numTxt), "%.0f%%", v * 100.0f);
                            else if (strchr(fmt, '.')) snprintf(numTxt, sizeof(numTxt), "%.1f", v);
                            else snprintf(numTxt, sizeof(numTxt), "%.0f", v);
                        }
                    }
                    if (!got && mI && api.il2cpp_string_new)
                    {
                        Il2CppString *ks = api.il2cpp_string_new(key);
                        int iv = 0;
                        if (ks) { void *a[2] = { ks, &iv }; Il2CppObject *r = ir::Invoke(mI, bb, a); got = r && UnboxBool(r); }
                        if (got) snprintf(numTxt, sizeof(numTxt), "%d", iv);
                    }
                    if (got) { memcpy(out + o, numTxt, strlen(numTxt)); o += strlen(numTxt); ++replaced; }
                    else { memcpy(out + o, g_descBuf + i, (size_t)(close - (g_descBuf + i)) + 1); o += (size_t)(close - (g_descBuf + i)) + 1; ++missed; }
                    i = (size_t)(close - g_descBuf) + 1;
                    continue;
                }
            }
        }
        out[o++] = g_descBuf[i++];
    }
    out[o] = 0;
    snprintf(g_descBuf, sizeof(g_descBuf), "%s", out);
    Log("[desc] 占位符解析：替换 %d 个，未解析 %d 个", replaced, missed);
    snprintf(g_msg, sizeof(g_msg), "解析 %d 个占位符", replaced);
}
static void DoWriteDesc()
{
    Il2CppApi &api = ir::Api();
    void *obj = nullptr;
    void *field = GetSelectedDescField(api, &obj);
    if (!field) { Log("[desc] 目标为空，写入失败"); return; }
    Il2CppString *ns = NewStr(g_descBuf);
    if (!ns) { Log("[desc] 构造字符串失败"); return; }
    if (ArkGcPin) { unsigned int h = ArkGcPin((Il2CppObject *)ns); (void)h; }
    memcpy(field, &ns, sizeof(void *));
    // DB / 卡牌 / 场上单位各持有一份 description，逐份按原文替换
    if (false)
        // (全量描述替换已移除)
    Log("[desc] 已写入 sel=%d（%d 字节）", g_descSel, (int)strlen(g_descBuf));
    snprintf(g_msg, sizeof(g_msg), "描述已写入（%d 字）", (int)strlen(g_descBuf));
    (void)api;
}
// ---------------------------------------------------------------- 描述数字替换
// SkillData.description +0x38 / TalentData.description +0x30，均为纯显示字符串
static Il2CppString *ReplaceText(Il2CppString *src, const char *find, const char *repl)
{
    if (!src || !find || !find[0]) return src;
    char buf[4096] = { 0 };
    CsToUtf8(src, buf, sizeof(buf));
    char out[4096] = { 0 };
    const size_t fl = strlen(find);
    size_t o = 0;
    for (size_t i = 0; buf[i] && o + 1 < sizeof(out); )
    {
        if (strncmp(buf + i, find, fl) == 0)
        {
            const size_t rl = strlen(repl);
            if (o + rl + 1 < sizeof(out)) { memcpy(out + o, repl, rl); o += rl; }
            i += fl;
        }
        else out[o++] = buf[i++];
    }
    out[o] = 0;
    if (strcmp(buf, out) == 0) return src;
    return NewStr(out);
}

static void DoEditDescriptions()
{
    Il2CppApi &api = ir::Api();
    void *bc = ReadSingleton(g_bcCls);
    if (!bc) { Log("[desc] 不在战斗里"); return; }
    const int side = (g_side >= 0) ? g_side : 0;
    void *sa[1] = { (void *)&side };
    void *deck = ir::Invoke(g_mGetDeck, bc, sa);
    if (!deck || !g_mFindCardById) { Log("[desc] deck 为空"); return; }

    Il2CppString *cs = NewStr(g_req.charId);
    void *ca[1] = { cs };
    void *card = cs ? ir::Invoke(g_mFindCardById, deck, ca) : nullptr;
    if (!Plausible(card)) { Log("[desc] 找不到 %s 的卡", g_req.charId); return; }
    void *data = *(void **)((const char *)card + 0x20);
    if (!Plausible(data)) return;

    int changed = 0;
    // 技能描述
    void *skill = *(void **)((const char *)data + 0x110);
    if (Plausible(skill))
    {
        Il2CppString *old = *(Il2CppString **)((const char *)skill + 0x38);
        Il2CppString *nw = ReplaceText(old, g_find, g_repl);
        if (nw && nw != old)
        {
            memcpy((char *)skill + 0x38, &nw, sizeof(void *));
            if (ArkGcPin) { unsigned int h = ArkGcPin((Il2CppObject *)nw); (void)h; }
            ++changed;
            Log("[desc] 技能描述已替换 %s -> %s", g_find, g_repl);
        }
    }
    // 天赋描述
    void *talents = *(void **)((const char *)data + 0x118);
    if (Plausible(talents))
    {
        FieldInfo *fi = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)talents, "_items");
        FieldInfo *fs = api.il2cpp_class_get_field_from_name(*(Il2CppClass **)talents, "_size");
        if (fi && fs)
        {
            void *arr = *(void **)((const char *)talents + api.il2cpp_field_get_offset(fi));
            const int n = *(const int *)((const char *)talents + api.il2cpp_field_get_offset(fs));
            if (Plausible(arr))
            {
                void **items = (void **)((const char *)arr + 0x20);
                for (int i = 0; i < n; ++i)
                {
                    void *td = items[i];
                    if (!Plausible(td)) continue;
                    Il2CppString *old = *(Il2CppString **)((const char *)td + 0x30);
                    Il2CppString *nw = ReplaceText(old, g_find, g_repl);
                    if (nw && nw != old)
                    {
                        memcpy((char *)td + 0x30, &nw, sizeof(void *));
                        if (ArkGcPin) { unsigned int h = ArkGcPin((Il2CppObject *)nw); (void)h; }
                        ++changed;
                    }
                }
            }
        }
    }
    Log("[desc] %s 共替换 %d 处", g_req.charId, changed);
    snprintf(g_msg, sizeof(g_msg), "描述替换 %d 处", changed);
}
// ---------------------------------------------------------------- 拖放生效（钩子）
// 目标卡被玩家拖动部署时：临时换成"克隆数据（指定技能，保持原 uid 以便 FindCard 命中）"，spawn 后还原。
static void *BuildCloneData(void *deck, void *srcData, int skill, unsigned int *outUid)
{
    (void)deck;
    Il2CppApi &api = ir::Api();
    if (!AcObjReadable(srcData) || !api.il2cpp_object_new) return nullptr;
    Il2CppClass *kData = *(Il2CppClass **)srcData;
    const int size = api.il2cpp_class_instance_size ? api.il2cpp_class_instance_size(kData) : 0;
    if (size <= 0) return nullptr;
    Il2CppObject *cd = api.il2cpp_object_new(kData);
    if (!cd) return nullptr;
    if (ArkGcPin) { unsigned int h = ArkGcPin(cd); (void)h; }
    memcpy((void *)cd, srcData, (size_t)size);

    uint32_t oldUid = 0;
    memcpy(&oldUid, (const char *)srcData + 0x6C, 4);
    // ★ 必须保留原 uniqueId，否则 orig SpawnCharacterOrToken(uid, ...) 内部重查卡片或退场回收会失配！
    if (outUid) *outUid = oldUid;

    if (skill >= 0 && g_mSkillData && g_charDb && g_offCharSkills)
    {
        char cid[48] = { 0 };
        CsToUtf8(*(Il2CppString **)((const char *)srcData + 0x10), cid, sizeof(cid));
        Il2CppString *cs = NewStr(cid[0] ? cid : g_req.charId);
        void *cdata = nullptr;
        void *ca[2] = { cs, &cdata };
        Il2CppObject *ok = cs ? ir::Invoke(g_mCharTryGet, g_charDb, ca) : nullptr;
        if (ok && UnboxBool(ok) && cdata)
        {
            void *arr = *(void **)((const char *)cdata + g_offCharSkills);
            const int32_t len = arr ? *(const int32_t *)((const char *)arr + 0x18) : 0;
            if (arr && skill < len)
            {
                void *ms = ((void **)((const char *)arr + 0x20))[skill];
                if (ms)
                {
                    Il2CppString *sid = *(Il2CppString **)((const char *)ms + 0x10);
                    int lvl = 7, spec = 0;
                    void *origSk = *(void **)((const char *)srcData + 0x110);
                    if (AcObjReadable(origSk))
                    {
                        int skLvl = 0;
                        memcpy(&skLvl, (const char *)origSk + 0x30, 4);
                        if (skLvl >= 1 && skLvl <= 7) { lvl = skLvl; spec = 0; }
                        else if (skLvl > 7 && skLvl <= 10) { lvl = 7; spec = skLvl - 7; }
                    }
                    void *sa[3] = { sid, &lvl, &spec };
                    Il2CppObject *sd = sid ? ir::Invoke(g_mSkillData, nullptr, sa) : nullptr;
                    if (sd)
                    {
                        if (ArkGcPin) { unsigned int h = ArkGcPin(sd); (void)h; }
                        memcpy((char *)cd + 0x110, &sd, sizeof(void *));
                        int si = skill;
                        memcpy((char *)cd + 0x108, &si, 4);
                    }
                }
            }
        }
    }
    return cd;
}

// Deck_Card.get_readyToSpawn() → 无限卡牌时恒 true
static bool DetourGetReady(void *self)
{
    typedef bool (*Fn)(void *);
    Fn orig = (Fn)g_origReady;
    if (g_infinite) return true;
    return orig ? orig(self) : true;
}
// 无限卡牌：把卡恢复成可用（次数回满 + 通知 deck 刷新）
static void RefillCard(void *deck, void *card)
{
    if (!Plausible(deck) || !Plausible(card)) return;
    int before = 0, stBefore = 0, queued = 0;
    memcpy(&before, (const char *)card + 0x18, 4);
    memcpy(&stBefore, (const char *)card + 0x1C0, 4);
    memcpy(&queued, (const char *)card + 0x170, 4);

    int cnt = 99;
    memcpy((char *)card + 0x18, &cnt, 4);                       // m_remainingCnt
    if (g_stateSampled) memcpy((char *)card + 0x1C0, &g_stateReady, 4);   // _state → READY
    int zero = 0;
    memcpy((char *)card + 0x170, &zero, 4);                     // m_queuedRespawnCnt

    MethodInfo *mOn = ir::ClassMethod(*(Il2CppClass **)deck, "OnCardListChanged", 1);
    if (mOn)
    {
        void *a[1] = { card };
        ir::Invoke(mOn, deck, a);
    }
    Log("[inf] 复位卡：remaining %d→99, state %d→%d, queued %d→0",
        before, stBefore, g_stateSampled ? g_stateReady : stBefore, queued);
}
// Deck.SpawnCharacterOrToken(uid, dir, tile, strict, spawnManually, freely, ignore) 7 参
static bool DetourSpawn7(void *self, unsigned int uid, int dir, void *tile,
                         bool strict, bool manual, bool freely, bool ignore)
{
    typedef bool (*Fn)(void *, unsigned int, int, void *, bool, bool, bool, bool);
    Fn orig = (Fn)g_origSpawn7;
    if (!orig) return false;

    const bool wantDrag = (g_dragOn != 0 && uid == g_targetUid && g_req.skill >= 0);
    if (!wantDrag)
        return orig(self, uid, dir, tile, strict, manual, freely, ignore);

    // 若上一次拖放还在等待延迟还原，先安全还原再继续
    if (g_restoreCard)
    {
        if (ArkBattleLive() && AcObjReadable(g_restoreCard))
        {
            memcpy((char *)g_restoreCard + 0x20, &g_restoreData, sizeof(void *));
            memcpy((char *)g_restoreCard + 0x28, &g_restoreShow, sizeof(void *));
        }
        g_restoreCard = nullptr;
    }

    void *card = nullptr;
    if (g_mFindCard)
    {
        unsigned int u = uid;
        void *fa[1] = { &u };
        card = ir::Invoke(g_mFindCard, self, fa);
    }
    if (!AcObjReadable(card))
    {
        Log("[drag] uid=%u 找不到卡", uid);
        return orig(self, uid, dir, tile, strict, manual, freely, ignore);
    }

    void *origData = *(void **)((const char *)card + 0x20);
    void *origShow = *(void **)((const char *)card + 0x28);
    unsigned int newUid = 0;
    void *cd = BuildCloneData(self, origData, g_req.skill, &newUid);
    if (!cd)
    {
        Log("[drag] 克隆数据失败");
        return orig(self, uid, dir, tile, strict, manual, freely, ignore);
    }

    void *cdv = cd;
    memcpy((char *)card + 0x20, &cdv, sizeof(void *));
    memcpy((char *)card + 0x28, &cdv, sizeof(void *));
    const bool r = orig(self, uid, dir, tile, strict, manual, freely, ignore);

    // 延迟还原：Character.Init 可能在 spawn 返回之后才读 data.talents / mainSkill
    g_restoreCard = card;
    g_restoreData = origData;
    g_restoreShow = origShow;
    g_restoreDue = GetTickCount() + 600;
    Log("[drag] %s 拖放部署 skill=%d uid=%u -> %s", g_req.charId, g_req.skill, newUid, r ? "成功" : "拒绝");
    return r;
}

// Deck_Card.get_cost() → 目标卡返回 0
static int DetourGetCost(void *self)
{
    typedef int (*Fn)(void *);
    Fn orig = (Fn)g_origGetCost;
    if (!orig) return 0;
    if (g_zeroCost) return 0;
    if (g_dragOn && g_targetUid)
    {
        void *data = *(void **)((const char *)self + 0x20);
        if (Plausible(data))
        {
            unsigned int u = 0;
            memcpy(&u, (const char *)data + 0x6C, 4);
            if (u == g_targetUid) return 0;
        }
    }
    return orig(self);
}

// ---------------------------------------------------------------- 关卡出怪改写
// 在 BattleController.LoadGame(levelData, ...) 期间把本关所有刷怪 key 换成目标敌人，
// 并把目标敌人的 LevelData_EnemyData 塞进 levelData.enemies，保证属性/资源都按游戏正规流程走。
static void RewriteLevelWaves(void *levelData)
{
    Il2CppApi &api = ir::Api();
    if (!levelData || !g_enemyKey[0]) { Log("[wave] 没设置目标敌人"); return; }
    if (!g_enemyDbCls) { Log("[wave] EnemyDB 未解析"); return; }

    void *db = ReadSingleton(g_enemyDbCls);
    MethodInfo *mTry = FindMethodEx(g_enemyDbCls, "TryGet", 3);
    if (!db || !mTry) { Log("[wave] EnemyDB.TryGet 不可用"); return; }

    g_heldKey = NewStr(g_enemyKey);
    if (!g_heldKey) return;
    if (ArkGcPin) { unsigned int h = ArkGcPin((Il2CppObject *)g_heldKey); (void)h; }

    // 1) 取目标敌人的 LevelData_EnemyData
    if (!g_heldEnemy)
    {
        for (int lvl = 0; lvl < 6 && !g_heldEnemy; ++lvl)
        {
            int L = lvl;
            void *outv = nullptr;
            void *a[3] = { g_heldKey, &L, &outv };
            Il2CppObject *r = ir::Invoke(mTry, db, a);
            if (r && UnboxBool(r) && Plausible(outv)) g_heldEnemy = (Il2CppObject *)outv;
        }
        if (g_heldEnemy && ArkGcPin) { unsigned int h = ArkGcPin(g_heldEnemy); (void)h; }
    }
    Log("[wave] 目标 %s -> data=%p", g_enemyKey, g_heldEnemy);

    // 2) 把目标塞进 levelData.enemies：数量为 0 时扩数组，失败就放弃
    if (!g_heldEnemy) { Log("[wave] 目标敌人数据为空，放弃改写"); return; }
    {
        Il2CppApi &a2 = ir::Api();
        void *enemies = *(void **)((const char *)levelData + 0x70);
        int n = 0;
        void **items = nullptr;
        if (Plausible(enemies))
        {
            n = *(const int *)((const char *)enemies + 0x18);
            items = (void **)((const char *)enemies + 0x20);
        }
        bool ok = false;
        if (n > 0 && items)
        {
            items[0] = g_heldEnemy;
            ok = true;
            Log("[wave] enemies 共 %d，[0] 已替换为目标", n);
        }
        else if (a2.il2cpp_array_new && a2.il2cpp_class_get_element_class && Plausible(enemies))
        {
            Il2CppClass *kArr = *(Il2CppClass **)enemies;
            Il2CppClass *kElem = a2.il2cpp_class_get_element_class(kArr);
            if (kElem)
            {
                _Il2CppArray *na = a2.il2cpp_array_new(kElem, 1);
                if (na)
                {
                    ((void **)((const char *)na + 0x20))[0] = g_heldEnemy;
                    if (ArkGcPin) { unsigned int h = ArkGcPin((Il2CppObject *)na); (void)h; }
                    *(void **)((const char *)levelData + 0x70) = na;
                    ok = true;
                    Log("[wave] enemies 原为空，已新建 1 条定义");
                }
            }
        }
        if (!ok) { Log("[wave] 插入敌人定义失败，放弃改写（避免资源损坏）"); return; }
    }

    // 3) 改写所有波次动作的 key
    int changed = 0;
    void *waves = *(void **)((const char *)levelData + 0x80);
    if (Plausible(waves))
    {
        const int wn = *(const int *)((const char *)waves + 0x18);
        void **witems = (void **)((const char *)waves + 0x20);
        for (int i = 0; i < wn; ++i)
        {
            void *w = witems[i];
            if (!Plausible(w)) continue;
            void *frags = *(void **)((const char *)w + 0x20);
            if (!Plausible(frags)) continue;
            const int fn = *(const int *)((const char *)frags + 0x18);
            void **fitems = (void **)((const char *)frags + 0x20);
            for (int j = 0; j < fn; ++j)
            {
                void *f = fitems[j];
                if (!Plausible(f)) continue;
                void *acts = *(void **)((const char *)f + 0x18);
                if (!Plausible(acts)) continue;
                const int an = *(const int *)((const char *)acts + 0x18);
                void **aitems = (void **)((const char *)acts + 0x20);
                for (int k = 0; k < an; ++k)
                {
                    void *act = aitems[k];
                    if (!Plausible(act)) continue;
                    Il2CppString *old = *(Il2CppString **)((const char *)act + 0x18);
                    if (!old) continue;                       // 非刷怪动作
                    *(Il2CppString **)((const char *)act + 0x18) = g_heldKey;
                    ++changed;
                }
            }
        }
        Log("[wave] 波次 %d 组，改写动作 %d 个", wn, changed);
    }
    else Log("[wave] waves 为空");

    (void)api;
    snprintf(g_msg, sizeof(g_msg), "出怪已改写 -> %s（%d 个动作）", g_enemyKey, changed);
}

// LoadGame(playerDataList, levelData, mapData, difficulty)  detour
static void DetourLoadGame(void *self, void *playerDataList, void *levelData, void *mapData, int difficulty)
{
    Log("[wave] LoadGame 命中，levelData=%p", levelData);
    // ★ 已停用这里的换肤兜底（SkinApplyToList）。
    //   它遍历 playerDataList 改每个角色的 skinData，而新版这个容器的结构变了，
    //   读到错位的字段就直接崩 —— 实测两次闪退都停在这一行之后，
    //   日志永远停在 "[wave] LoadGame 命中" 没有下文。
    //   换肤主路径是 DetourGetSkinId（日志里大量 "命中" 证明它是好的），
    //   这里本来只是「预加载那步没生效时」的备用，去掉不影响局外换肤。
    if (g_origLoadGame)
        ((void (*)(void *, void *, void *, void *, int))g_origLoadGame)(self, playerDataList, levelData, mapData, difficulty);
}

// _PreLoadGameInternal(LevelData)  detour：资源预加载之前改写，保证 prefab 被正确加载
static void DetourPreLoadGame(void *self, void *levelData)
{
    InterlockedExchange(&g_skinWritePasses, 3);   // 每进一次战斗补写几次（游戏可能已从服务器刷新数据）
    Log("[wave] 预加载命中，levelData=%p", levelData);
    if (g_waveOn && levelData && levelData != g_lastRewritten)
    {
        RewriteLevelWaves(levelData);
        g_lastRewritten = levelData;
    }
    // 换肤必须在资源收集之前：GatherSkin 读的是 data.skinData，
    // 在这里改完，目标皮肤的 prefab 才会被一起预加载。
    if (g_skinOn && skinRulesReady())
        SkinApplyController(self, "预加载前");
    if (g_origPreload)
        ((void (*)(void *, void *))g_origPreload)(self, levelData);
}

// ---------------------------------------------------------------- 敌人资源探测
static void DoEnemyProbe()
{
    void *bc = ReadSingleton(g_bcCls);
    if (!bc) { Log("[probe] 不在战斗里"); return; }
    Il2CppString *ks = NewStr(g_enemyKey);
    if (!ks) return;
    void *pa[1] = { ks };
    Il2CppObject *pobj = g_mEnemyPath ? ir::Invoke(g_mEnemyPath, nullptr, pa) : nullptr;
    char path[256] = { 0 };
    CsToUtf8((Il2CppString *)pobj, path, sizeof(path));
    Log("[probe] key=%s path=%s", g_enemyKey, path[0] ? path : "(空)");

    if (g_mCheckExists && path[0])
    {
        Il2CppString *ps = NewStr(path);
        void *a1[1] = { ps };
        Il2CppObject *r = ir::Invoke(g_mCheckExists, nullptr, a1);
        Log("[probe] CheckExists -> %s", (r && UnboxBool(r)) ? "true" : "false");
    }
    if (g_mLoadAsync && path[0])
    {
        Il2CppString *ps = NewStr(path);
        void *a1[1] = { ps };
        Il2CppObject *r = ir::Invoke(g_mLoadAsync, nullptr, a1);
        Log("[probe] LoadAsync(path) -> %p", r);
    }
    if (g_mLoadAsyncCb && path[0])
    {
        Il2CppString *ps = NewStr(path);
        void *a2[2] = { ps, nullptr };
        Il2CppObject *r = ir::Invoke(g_mLoadAsyncCb, nullptr, a2);
        Log("[probe] LoadAsync(path,null) -> %p", r);
    }
    if (g_mGetFactory && g_mCreateEnemy)
    {
        Il2CppObject *fac = ir::Invoke(g_mGetFactory, bc, nullptr);
        Log("[probe] factory=%p", fac);
        if (fac)
        {
            void *a3[1] = { ks };
            Il2CppObject *en = ir::Invoke(g_mCreateEnemy, fac, a3);
            Log("[probe] CreateEnemy(%s) -> %p", g_enemyKey, en);
        }
    }
}

// 预加载 + 召唤（异步轮询，避免资源未加载就 spawn 造成“战斗资源损坏”）
static void DoEnemySpawnStep()
{
    Il2CppApi &api = ir::Api();
    void *bc = ReadSingleton(g_bcCls);
    if (!bc) { Log("[enemy] 不在战斗里"); return; }
    void *map = FieldPtr(bc, g_offMap);
    void *sched = FieldPtr(bc, g_offScheduler);
    if (!Plausible(map) || !Plausible(sched)) { Log("[enemy] map/scheduler 为空"); return; }

    int row = g_req.row, col = g_req.col;
    void *ta[2] = { &row, &col };
    void *tile = ir::Invoke(g_mGetTile, map, ta);
    if (!Plausible(tile)) { snprintf(g_msg, sizeof(g_msg), "格子 (%d,%d) 不存在", row, col); Log("[enemy] %s", g_msg); return; }

    if (!g_mEnemyPath || !g_mLoadAsync) { Log("[enemy] 缺预加载句柄"); return; }

    Il2CppString *ks = NewStr(g_enemyKey);
    if (!ks) { Log("[enemy] key 为空"); return; }
    void *pa[1] = { ks };
    Il2CppObject *pathObj = ir::Invoke(g_mEnemyPath, nullptr, pa);
    char path[256] = { 0 };
    CsToUtf8((Il2CppString *)pathObj, path, sizeof(path));
    Log("[enemy] %s -> path=%s", g_enemyKey, path[0] ? path : "(空)");
    if (!path[0]) { snprintf(g_msg, sizeof(g_msg), "%s 没有 prefab 路径", g_enemyKey); return; }

    Il2CppString *ps = NewStr(path);
    void *la[1] = { ps };
    Il2CppObject *res = ps ? ir::Invoke(g_mLoadAsync, nullptr, la) : nullptr;
    if (!res) { Log("[enemy] LoadAsync 返回空"); snprintf(g_msg, sizeof(g_msg), "预加载失败"); return; }

    g_pendingRes = res;
    g_pendingTile = tile;
    snprintf(g_pendingKey, sizeof(g_pendingKey), "%s", g_enemyKey);
    g_pendingSince = GetTickCount();
    g_pendingActive = 1;
    Log("[enemy] 预加载中… res=%p", res);
    snprintf(g_msg, sizeof(g_msg), "预加载 %s …", g_enemyKey);
}

// 由泵轮询：加载完成后再真正 spawn
static void DoEnemySpawnPoll()
{
    Il2CppApi &api = ir::Api();
    if (!g_pendingActive) return;
    if (!Plausible(g_pendingRes)) { g_pendingActive = 0; return; }

    const unsigned long now = GetTickCount();
    if (now - g_pendingSince > 20000) { g_pendingActive = 0; Log("[enemy] 预加载超时，放弃"); snprintf(g_msg, sizeof(g_msg), "预加载超时"); return; }
    if (now - g_pendingSince < 150) return;

    // AsyncResource.m_isLoaded (+0x30)
    unsigned char loaded = *(const unsigned char *)((const char *)g_pendingRes + 0x30);
    if (!loaded)
    {
        MethodInfo *mDone = ir::ClassMethod(*(Il2CppClass **)g_pendingRes, "get_isDone", 0);
        if (mDone)
        {
            Il2CppObject *r = ir::Invoke(mDone, g_pendingRes, nullptr);
            loaded = (r && UnboxBool(r)) ? 1 : 0;
        }
    }
    if (!loaded) return;

    void *bc = ReadSingleton(g_bcCls);
    void *sched = bc ? FieldPtr(bc, g_offScheduler) : nullptr;
    if (!Plausible(sched)) { g_pendingActive = 0; return; }

    void *tile = g_pendingTile;
    Il2CppString *ks = NewStr(g_pendingKey);
    {
        Il2CppClass *kSched = *(Il2CppClass **)sched;
        FieldInfo *fMap = ArkReflectFindField(kSched, "m_enemyMap", nullptr);
        size_t offMap = (fMap && api.il2cpp_field_get_offset) ? api.il2cpp_field_get_offset(fMap) : 0xA8;
        void *dict = *(void **)((const char *)sched + offMap);
        if (Plausible(dict) && ks)
        {
            Il2CppClass *kDict = *(Il2CppClass **)dict;
            MethodInfo *mHas = FindMethodEx(kDict, "ContainsKey", 1);
            bool has = false;
            if (mHas)
            {
                void *ha[1] = { ks };
                Il2CppObject *hr = ir::Invoke(mHas, dict, ha);
                if (hr && UnboxBool(hr)) has = true;
            }
            if (!has && g_enemyDbCls)
            {
                void *db = ReadSingleton(g_enemyDbCls);
                MethodInfo *mTry = FindMethodEx(g_enemyDbCls, "TryGet", 3);
                void *ed = nullptr;
                for (int lvl = 0; lvl <= 5 && !Plausible(ed) && db && mTry; ++lvl)
                {
                    int L = lvl;
                    void *outv = nullptr;
                    void *ta[3] = { ks, &L, &outv };
                    Il2CppObject *r = ir::Invoke(mTry, db, ta);
                    if (r && UnboxBool(r) && Plausible(outv)) ed = outv;
                }
                if (Plausible(ed))
                {
                    struct EnemyItemVal { void *data; void *handbook; float delayToBorn; int pad; };
                    EnemyItemVal val = { ed, nullptr, 0.0f, 0 };
                    MethodInfo *mSet = FindMethodEx(kDict, "set_Item", 2);
                    if (!mSet) mSet = FindMethodEx(kDict, "Add", 2);
                    if (mSet)
                    {
                        void *ma[2] = { ks, &val };
                        ir::Invoke(mSet, dict, ma);
                        Log("[enemy] 跨关注册 %s -> ed=%p", g_pendingKey, ed);
                    }
                }
            }
        }
    }
    void *mapb = FieldPtr(bc, g_offMap);
    (void)tile;
    Il2CppObject *route = nullptr;
    if (Plausible(mapb))
    {
        FieldInfo *fr = ArkReflectFindField(*(Il2CppClass **)mapb, "m_routes", nullptr);
        size_t offR = (fr && api.il2cpp_field_get_offset) ? api.il2cpp_field_get_offset(fr) : 0x70;
        void *rArr = *(void **)((const char *)mapb + offR);
        if (Plausible(rArr) && *(const int *)((const char *)rArr + 0x18) > 0)
        {
            void *r0 = ((void **)((const char *)rArr + 0x20))[0];
            if (Plausible(r0)) route = (Il2CppObject *)r0;
        }
    }
    if (!route)
    {
        g_pendingActive = 0;
        Log("[enemy] %s 无法生成有效路径 @ (%d,%d)", g_pendingKey, g_req.row, g_req.col);
        snprintf(g_msg, sizeof(g_msg), "无法生成有效路径");
        return;
    }
    int dontBlockWave = 1, unharmful = 0, alwaysKilled = 0, isSummon = 1, managed = 1, noBornTween = 1;
    void *sa[8] = { ks, route, &dontBlockWave, &unharmful, &alwaysKilled, &isSummon, &managed, &noBornTween };
    void *e = ir::Invoke(FindNonGenericMethod(*(Il2CppClass **)sched, "SpawnEnemyWithRoute", 8), sched, sa);
    g_pendingActive = 0;
    if (!e) { Log("[enemy] %s 加载后仍 spawn 失败", g_pendingKey); snprintf(g_msg, sizeof(g_msg), "%s spawn 失败", g_pendingKey); return; }
    Log("[enemy] 已召唤 %s -> %p", g_pendingKey, e);

    {
        struct { int row, col; } gp = { g_req.row, g_req.col };
        MethodInfo *mSetGp = FindNonGenericMethod(*(Il2CppClass **)e, "SetPosition", 1, "GridPosition");
        if (mSetGp) { void *pa[1] = { &gp }; ir::Invoke(mSetGp, e, pa); }
        if (Plausible(mapb) && api.il2cpp_object_unbox)
        {
            MethodInfo *mTryW = FindMethodEx(*(Il2CppClass **)mapb, "TryGetWorldPositionByGridPosition", 2);
            struct { float x, y, z; } v3 = { 0.0f, 0.0f, 0.0f };
            void *wa[2] = { &gp, &v3 };
            Il2CppObject *wr = mTryW ? ir::Invoke(mTryW, mapb, wa) : nullptr;
            MethodInfo *mSetPos = FindMethodEx(*(Il2CppClass **)e, "ForceSetPositionByWorldCoords", 1);
            if (wr && UnboxBool(wr) && mSetPos)
            {
                struct { float x, y; } v2 = { v3.x, v3.y };
                void *ua[1] = { &v2 };
                ir::Invoke(mSetPos, e, ua);
            }
        }
        if (mSetGp) { void *pa[1] = { &gp }; ir::Invoke(mSetGp, e, pa); }
    }
    snprintf(g_msg, sizeof(g_msg), "已召唤 %s", g_pendingKey);
}

// ---------------------------------------------------------------- 对外
static const char *MethodParamClassName(MethodInfo *m, uint32_t idx)
{
    Il2CppApi &api = ir::Api();
    if (!m || !api.il2cpp_method_get_param || !api.il2cpp_class_get_name) return nullptr;
    Il2CppType *pt = api.il2cpp_method_get_param(m, idx);
    if (!pt) return nullptr;
    Il2CppClass *pk = api.il2cpp_class_from_type ? api.il2cpp_class_from_type(pt)
                    : (api.il2cpp_class_from_il2cpp_type ? api.il2cpp_class_from_il2cpp_type(pt) : nullptr);
    return pk ? api.il2cpp_class_get_name(pk) : nullptr;
}

void ArkDeployReady()
{
    if (!ir::Ready()) return;

    g_bcCls = FindClassEx("Torappu.Battle.BattleController", "Torappu.Battle", "BattleController");
    Il2CppClass *deckCls = FindClassEx("Torappu.Battle.Deck", "Torappu.Battle", "Deck");
    Il2CppClass *mapCls = FindClassEx("Torappu.Battle.Map", "Torappu.Battle", "Map");

    if (g_bcCls)
    {
        g_mGetDeck = ir::ClassMethod(g_bcCls, "GetDeck", 1);
        Il2CppClass *own = nullptr;
        FieldInfo *f = ArkReflectFindField(g_bcCls, "_map", &own);
        if (f && ir::Api().il2cpp_field_get_offset) g_offMap = ir::Api().il2cpp_field_get_offset(f);
        f = ArkReflectFindField(g_bcCls, "m_levelData", &own);
        if (f && ir::Api().il2cpp_field_get_offset) g_offLevelData = ir::Api().il2cpp_field_get_offset(f);
        f = ArkReflectFindField(g_bcCls, "_scheduler", &own);
        if (f && ir::Api().il2cpp_field_get_offset) g_offScheduler = ir::Api().il2cpp_field_get_offset(f);
    }
    if (deckCls)
    {
        g_mFindCardById = ir::ClassMethod(deckCls, "FindCardById", 1);
        g_mGetCards = ir::ClassMethod(deckCls, "get_cards", 0);
        g_mFindCard = ir::ClassMethod(deckCls, "FindCard", 1);
        g_mSpawn7 = ir::ClassMethod(deckCls, "SpawnCharacterOrToken", 7);
        g_mSpawn12 = ir::ClassMethod(deckCls, "SpawnCharacterOrToken", 12);
    }
    if (mapCls)
    {
        g_mGetTile = ir::ClassMethod(mapCls, "GetTile", 2);
        g_mMapW = ir::ClassMethod(mapCls, "get_width", 0);
        g_mMapH = ir::ClassMethod(mapCls, "get_height", 0);
        g_mMapPos = ir::ClassMethod(mapCls, "GetMapPosByScreenPos", 2);
        g_mMapCenter = ir::ClassMethod(mapCls, "GetTilesCenterWorldPosition", 1);
    }

    g_charTblCls = FindClassEx("Torappu.CharacterDB", "Torappu", "CharacterDB");
    if (g_charTblCls)
    {
        g_charDb = ReadSingleton(g_charTblCls);
        g_mCharTryGet = ir::ClassMethod(g_charTblCls, "CharUtilOnlyTryGetValue", 2);
    }
    Il2CppClass *cdCls = FindClassEx("Torappu.CharacterData", "Torappu", "CharacterData");
    if (cdCls)
    {
        Il2CppClass *own = nullptr;
        FieldInfo *f = ArkReflectFindField(cdCls, "skills", &own);
        if (f && ir::Api().il2cpp_field_get_offset) g_offCharSkills = ir::Api().il2cpp_field_get_offset(f);
        f = ArkReflectFindField(cdCls, "talents", &own);
        if (f && ir::Api().il2cpp_field_get_offset) g_offCharTalents = ir::Api().il2cpp_field_get_offset(f);
        f = ArkReflectFindField(cdCls, "displayTokenDict", &own);
        if (f && ir::Api().il2cpp_field_get_offset) g_offCharDispTokens = ir::Api().il2cpp_field_get_offset(f);
        f = ArkReflectFindField(cdCls, "phases", &own);
        if (f && ir::Api().il2cpp_field_get_offset) g_offCharPhases = ir::Api().il2cpp_field_get_offset(f);
    }

    // ---- 换肤：SkinDB 单例 + 三个字段偏移 + GatherSkin 观测钩子
    g_skinDbCls = FindClassEx("Torappu.SkinDB", "Torappu", "SkinDB");
    if (g_skinDbCls)
    {
        if (!g_skinDb) g_skinDb = ReadSingleton(g_skinDbCls);
        if (!g_mSkinList) g_mSkinList = FindMethodEx(g_skinDbCls, "TryGetSkinListByCharId", 2);
        if (!g_mSkinGet)  g_mSkinGet  = FindMethodEx(g_skinDbCls, "TryGetCharSkin", 2);
        if (!g_mSkinHas)  g_mSkinHas  = FindMethodEx(g_skinDbCls, "ContainsCharSkin", 1);
        Log("[skin] SkinDB=%p inst=%p list=%p get=%p has=%p", (void *)g_skinDbCls, g_skinDb,
            (void *)g_mSkinList, (void *)g_mSkinGet, (void *)g_mSkinHas);
    }
    else Log("[skin] 找不到 Torappu.SkinDB");

    // ---- 卫戍盟约叠层入口
    if (!g_mAcCenterInst)
    {
        g_acCenterCls = FindClassEx("Torappu.Battle.DataCenter.AutoChessDataCenter",
                                    "Torappu.Battle.DataCenter", "AutoChessDataCenter");
        if (g_acCenterCls) g_mAcCenterInst = FindMethodEx(g_acCenterCls, "get_instanceOrNull", 0);
    // 主题清单：先读上次落盘的结果，页面立刻有内容；进卫戍后由 AcThemeCollect 覆盖成真数据
    AcThemeLoadFile();
    // 上次选的主题：启动即恢复，进第一把卫戍就是这套（不依赖账号存档）
    AcThemeLoadSelect();
        Il2CppClass *kpdm = FindClassEx("Torappu.Battle.AutoChess.AutoChessPlayerDataModel",
                                        "Torappu.Battle.AutoChess", "AutoChessPlayerDataModel");
        if (kpdm) g_mAcGetPlayerData = FindMethodEx(kpdm, "GetPlayerData", 1);
        Log("[ac] 盟约入口 center=%p inst=%p getPlayerData=%p",
            (void *)g_acCenterCls, (void *)g_mAcCenterInst, (void *)g_mAcGetPlayerData);
    }

    // ---- 卫戍主题：接管「当前主题 id」的两处读取
    //   和换肤同一思路：只在读取处替换返回值，不碰账号数据、不依赖游戏内解锁列表。
    if (!g_origGetLocalSkin || !g_origGetSelectedSkin)
    {
        Il2CppClass *ksu = FindClassEx("Torappu.UI.AutoChess.AutoChessVariantSkinUtil",
                                       "Torappu.UI.AutoChess", "AutoChessVariantSkinUtil");
        if (!g_origGetLocalSkin)
        {
            MethodInfo *m = ksu ? FindMethodEx(ksu, "GetLocalSkinId", 0) : nullptr;
            void *fn = m ? *(void **)m : nullptr;
            if (fn) g_origGetLocalSkin = il2cpp::hook::Detour(fn, (void *)DetourGetLocalSkin);
            Log("[ac] 主题钩子 GetLocalSkinId = %p (class=%p fn=%p)", g_origGetLocalSkin, (void *)ksu, fn);
        }
        if (!g_origGetSelectedSkin)
        {
            MethodInfo *m = ksu ? FindMethodEx(ksu, "GetSelectedSkinId", 0) : nullptr;
            void *fn = m ? *(void **)m : nullptr;
            if (fn) g_origGetSelectedSkin = il2cpp::hook::Detour(fn, (void *)DetourGetSelectedSkin);
            Log("[ac] 主题钩子 GetSelectedSkinId = %p (class=%p fn=%p)", g_origGetSelectedSkin, (void *)ksu, fn);
        }
    }
    // ---- 主题最终出口：viewSkinId（界面画哪套）+ GetBattleSkinId（图标/语音查哪套）
    //   这两个是反汇编确认的实际下发点，见 DetourGetViewSkinId 上方注释。
    if (!g_origGetViewSkinId)
    {
        Il2CppClass *kvm = FindClassEx("Torappu.UI.AutoChess.Battle.AutoChessBattleUIViewModel",
                                       "Torappu.UI.AutoChess.Battle", "AutoChessBattleUIViewModel");
        MethodInfo *m = kvm ? FindMethodEx(kvm, "get_viewSkinId", 0) : nullptr;
        void *fn = m ? *(void **)m : nullptr;
        if (fn) g_origGetViewSkinId = il2cpp::hook::Detour(fn, (void *)DetourGetViewSkinId);
        Log("[ac] 主题钩子 viewSkinId = %p (class=%p fn=%p)", g_origGetViewSkinId, (void *)kvm, fn);
    }
    if (!g_origGetBattleSkinId)
    {
        Il2CppClass *ksu2 = FindClassEx("Torappu.UI.AutoChess.AutoChessVariantSkinUtil",
                                        "Torappu.UI.AutoChess", "AutoChessVariantSkinUtil");
        MethodInfo *m = ksu2 ? FindMethodEx(ksu2, "GetBattleSkinId", 3) : nullptr;
        void *fn = m ? *(void **)m : nullptr;
        if (fn) g_origGetBattleSkinId = il2cpp::hook::Detour(fn, (void *)DetourGetBattleSkinId);
        Log("[ac] 主题钩子 GetBattleSkinId = %p (class=%p fn=%p)", g_origGetBattleSkinId, (void *)ksu2, fn);
    }
        // ---- 崩溃兜底：IsSkinVisible(AutoChessSkinData) 空指针守卫
    //   游戏自己的调用链是 GetEffectiveSkinId → GetSkinData(id) → IsSkinVisible(data)，
    //   而 IsSkinVisible **不判空**。GetSkinData 一旦返回 null（id 查不到 / 数据还没就绪），
    //   就是 0xC0000005（实测 GameAssembly+0x5BD2C0A，两次都崩在这里）。
    //   这里把 null 变成 false —— 游戏会退回默认主题，不崩。
    if (!g_origIsSkinVisible)
    {
        Il2CppClass *ksu3 = FindClassEx("Torappu.UI.AutoChess.AutoChessVariantSkinUtil",
                                        "Torappu.UI.AutoChess", "AutoChessVariantSkinUtil");
        void *fn = nullptr;
        if (ksu3)
        {
            auto &api = ir::Api();
            void *it = nullptr;
            while (MethodInfo *m = (MethodInfo *)api.il2cpp_class_get_methods(ksu3, &it))
            {
                const char *nm = *(const char **)((const char *)m + 0x10);
                if (!nm || strcmp(nm, "IsSkinVisible") != 0) continue;
                if (api.il2cpp_method_get_param_count(m) != 1) continue;
                Il2CppType *pt = api.il2cpp_method_get_param(m, 0);
                const char *tn = pt ? api.il2cpp_type_get_name(pt) : nullptr;
                if (!tn || !strstr(tn, "AutoChessSkinData")) continue;
                if (strstr(tn, "String")) continue;
                g_mIsSkinVisible = m;
                fn = *(void **)m;
                break;
            }
        }
        // 名字匹配常常因为拿不到参数类型名而失败（il2cpp_type_get_name 不一定解析得到），
        // 此时用 SDK 里的确定地址兜底：IsSkinVisible(AutoChessSkinData) = 0x29A76F0
        if (!fn)
        {
            HMODULE ga = GetModuleHandleA("GameAssembly.dll");
            if (ga) fn = (void *)((char *)ga + 0x29A76F0);
        }
        if (fn) g_origIsSkinVisible = il2cpp::hook::Detour(fn, (void *)DetourIsSkinVisible);
        Log("[ac] 崩溃守卫 IsSkinVisible(skinData) = %p (class=%p fn=%p)", g_origIsSkinVisible, (void *)ksu3, fn);
    }
    // ---- 观察：GetSkinData(string) 返回 null 时把 id 打出来（只记日志）
    if (!g_origGetSkinData)
    {
        Il2CppClass *ksu4 = FindClassEx("Torappu.UI.AutoChess.AutoChessVariantSkinUtil",
                                        "Torappu.UI.AutoChess", "AutoChessVariantSkinUtil");
        MethodInfo *m = ksu4 ? FindMethodEx(ksu4, "GetSkinData", 1) : nullptr;
        void *fn = m ? *(void **)m : nullptr;
        if (fn) g_origGetSkinData = il2cpp::hook::Detour(fn, (void *)DetourGetSkinData);
        Log("[ac] 观察钩子 GetSkinData = %p (class=%p fn=%p)", g_origGetSkinData, (void *)ksu4, fn);
    }
// ---- viewSkinId setter 接管（RVA 0x2A06DD0）：防主题反复重载
// ---- 主题注入点：战斗视图模型构建前写入 ScenePlayerData.autoChessSkin
    if (!g_origApplyData)
    {
        Il2CppClass *kvm = FindClassEx("Torappu.UI.AutoChess.Battle.AutoChessBattleUIViewModel",
                                       "Torappu.UI.AutoChess.Battle", "AutoChessBattleUIViewModel");
        g_mApplyData = kvm ? FindMethodEx(kvm, "_ApplyData", 0) : nullptr;
        void *fn = g_mApplyData ? *(void **)g_mApplyData : nullptr;
        if (fn) g_origApplyData = il2cpp::hook::Detour(fn, (void *)DetourApplyData);
        Log("[ac] 主题注入钩子 _ApplyData = %p (class=%p fn=%p)", g_origApplyData, (void *)kvm, fn);
    }
    // ---- 运行时核对两个主题字段的真实偏移（不靠任何 dump/SDK，直接问游戏元数据）
    //   日志形如：ScenePlayerData.autoChessSkin=0x30  StaticScenePlayerData.autoChessSkin=0x28
    {
        Il2CppApi &api = ir::Api();
        auto offOf = [&api](const char *cls, const char *field) -> long long {
            const ArkClassEntry *ce = ArkReflectFindClass(cls);
            if (!ce || !ce->klass || !api.il2cpp_class_get_field_from_name) return -1;
            FieldInfo *f = api.il2cpp_class_get_field_from_name(ce->klass, field);
            if (!f) return -1;
            return (long long)api.il2cpp_field_get_offset(f);
        };
        const long long o1 = offOf("ScenePlayerData", "autoChessSkin");
        const long long o2 = offOf("StaticScenePlayerData", "autoChessSkin");
        Log("[ac] 字段核对(运行时)：ScenePlayerData.autoChessSkin=0x%llX  StaticScenePlayerData.autoChessSkin=0x%llX",
            (unsigned long long)o1, (unsigned long long)o2);
    }
    // ---- _CoalesceToDefault 守卫（崩溃真正落地的地方，RVA 0x29A9030）
    if (!g_origCoalesce)
    {
        HMODULE ga = GetModuleHandleA("GameAssembly.dll");
        void *fn = ga ? (void *)((char *)ga + 0x29A9030) : nullptr;
        if (fn) g_origCoalesce = il2cpp::hook::Detour(fn, (void *)DetourCoalesceToDefault);
        Il2CppClass *ksu6 = FindClassEx("Torappu.UI.AutoChess.AutoChessVariantSkinUtil",
                                        "Torappu.UI.AutoChess", "AutoChessVariantSkinUtil");
        MethodInfo *md = ksu6 ? FindMethodEx(ksu6, "GetDefaultSkinId", 0) : nullptr;
        g_mGetDefaultSkin = (void *)md;
        Log("[ac] 崩溃守卫 _CoalesceToDefault = %p (fn=%p defaultIds=%p)",
            g_origCoalesce, fn, g_mGetDefaultSkin);
    }
    // ---- StaticScenePlayerData 的填充入口：DataConverter.Refresh_4（RVA 0xbeeb90）
    if (!g_origDcRefresh4)
    {
        HMODULE ga = GetModuleHandleA("GameAssembly.dll");
        void *fn = ga ? (void *)((char *)ga + 0xBEEB90) : nullptr;
        if (fn) g_origDcRefresh4 = il2cpp::hook::Detour(fn, (void *)DetourDcRefresh4);
        Log("[ac] 主题钩子 DataConverter.Refresh_4 = %p (fn=%p)", g_origDcRefresh4, fn);
    }
    // ---- GetEffectiveSkinId 探针（崩溃就发生在它内部）
    if (!g_origGetEffective)
    {
        Il2CppClass *ksu5 = FindClassEx("Torappu.UI.AutoChess.AutoChessVariantSkinUtil",
                                        "Torappu.UI.AutoChess", "AutoChessVariantSkinUtil");
        MethodInfo *m = ksu5 ? FindMethodEx(ksu5, "GetEffectiveSkinId", 1) : nullptr;
        void *fn = m ? *(void **)m : nullptr;
        if (fn) g_origGetEffective = il2cpp::hook::Detour(fn, (void *)DetourGetEffective);
        Log("[ac] 观察钩子 GetEffectiveSkinId = %p (fn=%p)", g_origGetEffective, fn);
    }
    // ---- 主题数据入口：AutoChessPlayerDataModel.UpdateData(ScenePlayerStaticData)
    //   同名重载有 3 个（UpdateData / UpdateData_1 / UpdateData_2），
    //   按「参数类型名里含 ScenePlayerStaticData」挑，不能只按参数个数挑。
    if (!g_origPdUpdateData)
    {
        Il2CppClass *kpdm2 = FindClassEx("Torappu.Battle.AutoChess.AutoChessPlayerDataModel",
                                         "Torappu.Battle.AutoChess", "AutoChessPlayerDataModel");
        void *fn = nullptr;
        if (kpdm2)
        {
            auto &api = ir::Api();
            void *it = nullptr;
            while (MethodInfo *m = (MethodInfo *)api.il2cpp_class_get_methods(kpdm2, &it))
            {
                const char *nm = *(const char **)((const char *)m + 0x10);
                if (!nm || strcmp(nm, "UpdateData") != 0) continue;
                if (api.il2cpp_method_get_param_count(m) != 1) continue;
                const char *tn = MethodParamClassName(m, 0);
                if (!tn || !strstr(tn, "ScenePlayerStaticData")) continue;
                g_mPdUpdateData = m;
                fn = *(void **)m;
                break;
            }
        }
        if (!fn)
        {
            HMODULE ga = GetModuleHandleA("GameAssembly.dll");
            if (ga) fn = (void *)((char *)ga + 0xC52530);
        }
        if (fn) g_origPdUpdateData = il2cpp::hook::Detour(fn, (void *)DetourPdUpdateData);
        Log("[ac] 主题数据入口钩子 UpdateData(static) = %p (class=%p fn=%p)",
            g_origPdUpdateData, (void *)kpdm2, fn);
    }
    // 主题陷阱（皮肤 trapId）—— 卫戍里那枚特殊棋子
    if (!g_origGetSkinTrapId || !g_origGetEmotionalChess)
    {
        Il2CppClass *kem = FindClassEx("Torappu.Battle.AutoChess.AutoChessEmotionalManager",
                                       "Torappu.Battle.AutoChess", "AutoChessEmotionalManager");
        if (!g_origGetSkinTrapId)
        {
            MethodInfo *mt = kem ? FindMethodEx(kem, "_GetPlayerSkinTrapId", 1) : nullptr;
            void *ft = mt ? *(void **)mt : nullptr;
            if (ft) g_origGetSkinTrapId = il2cpp::hook::Detour(ft, (void *)DetourGetSkinTrapId);
            Log("[ac] 主题陷阱钩子 = %p (class=%p fn=%p)", g_origGetSkinTrapId, (void *)kem, ft);
        }
        if (kem)
        {
            if (!g_mEmFinishAll) g_mEmFinishAll = FindMethodEx(kem, "_FinishAllEmotionalChess", 0);
            if (!g_mEmReqPrepare) g_mEmReqPrepare = FindMethodEx(kem, "_ReqEmotionalChessInPrepare", 0);
            if (!g_mEmReqBattle) g_mEmReqBattle = FindMethodEx(kem, "_ReqEmotionalChessInBattle", 0);
        }
        if (!g_origGetEmotionalChess)
        {
            MethodInfo *me = kem ? FindMethodEx(kem, "_GetEmotionalChess", 1) : nullptr;
            void *fe = me ? *(void **)me : nullptr;
            if (!fe)
            {
                HMODULE ga = GetModuleHandleA("GameAssembly.dll");
                if (ga) fe = (void *)((char *)ga + 0xBFE5E0);
            }
            if (fe) g_origGetEmotionalChess = il2cpp::hook::Detour(fe, (void *)DetourGetEmotionalChess);
            Log("[ac] 主题互动装置钩子 _GetEmotionalChess = %p (class=%p fn=%p)",
                g_origGetEmotionalChess, (void *)kem, fe);
        }
    }
    // 主题样式加载器（真正画出来的那一步）
    if (!g_origStyleLoad)
    {
        Il2CppClass *kss = FindClassEx("Torappu.UI.AutoChess.AutoChessVariantSkinStyle",
                                       "Torappu.UI.AutoChess", "AutoChessVariantSkinStyle");
        g_mStyleLoad = kss ? FindMethodEx(kss, "Load", 1) : nullptr;
        void *fs = g_mStyleLoad ? *(void **)g_mStyleLoad : nullptr;
        if (fs) g_origStyleLoad = il2cpp::hook::Detour(fs, (void *)DetourStyleLoad);
        Log("[ac] 主题样式钩子 Load = %p (class=%p fn=%p)", g_origStyleLoad, (void *)kss, fs);
    }
    // 小图 / 头像：ArtCollection.GetAvatar(BattleCharacterData)
    //   ★ 这个类有两个同名重载 GetAvatar(data) / GetAvatar(string)，参数个数都是 1，
    //     必须按第一个参数的类型名挑，否则会把字符串当对象指针传进去。
    if (!g_origGetAvatarData)
    {
        Il2CppClass *kart = FindClassEx("Torappu.Battle.ArtCollection", "Torappu.Battle", "ArtCollection");
        void *fa = nullptr;
        if (kart)
        {
            void *iter = nullptr;
            while (MethodInfo *m = (MethodInfo *)ir::Api().il2cpp_class_get_methods(kart, &iter))
            {
                const char *nm = *(const char **)((const char *)m + 0x10);
                if (!nm || strcmp(nm, "GetAvatar") != 0) continue;
                if (ir::Api().il2cpp_method_get_param_count(m) != 1) continue;
                const char *pn = ir::Api().il2cpp_method_get_param_name(m, 0);
                if (!pn || strcmp(pn, "data") != 0) continue;
                g_mArtGetAvatarData = m;
                fa = *(void **)m;
                break;
            }
        }
        if (fa) g_origGetAvatarData = il2cpp::hook::Detour(fa, (void *)DetourGetAvatarData);
        Log("[skin] 小图钩子 GetAvatar(data) = %p (class=%p fn=%p)", g_origGetAvatarData, (void *)kart, fa);
    }
    // 主题刷新入口：钩住记实例，选主题后主动触发重读
    if (!g_origRefreshVariantSkin)
    {
        Il2CppClass *kbu = FindClassEx("Torappu.UI.AutoChess.Battle.AutoChessBattleUIController",
                                       "Torappu.UI.AutoChess.Battle", "AutoChessBattleUIController");
        g_mRefreshVariantSkin = kbu ? FindMethodEx(kbu, "_RefreshVariantSkin", 0) : nullptr;
        void *fr = g_mRefreshVariantSkin ? *(void **)g_mRefreshVariantSkin : nullptr;
        if (fr) g_origRefreshVariantSkin = il2cpp::hook::Detour(fr, (void *)DetourRefreshVariantSkin);
        Log("[ac] 主题刷新钩子 _RefreshVariantSkin = %p (class=%p fn=%p)",
            g_origRefreshVariantSkin, (void *)kbu, fr);
    }
    if (!g_origInitVariantSkinStyle)
    {
        Il2CppClass *kpc = FindClassEx("Torappu.UI.AutoChess.AutoChessPrepareController",
                                       "Torappu.UI.AutoChess", "AutoChessPrepareController");
        g_mInitVariantSkinStyle = kpc ? FindMethodEx(kpc, "_InitVariantSkinStyle", 0) : nullptr;
        void *fp2 = g_mInitVariantSkinStyle ? *(void **)g_mInitVariantSkinStyle : nullptr;
        if (fp2) g_origInitVariantSkinStyle = il2cpp::hook::Detour(fp2, (void *)DetourInitVariantSkinStyle);
        Log("[ac] 主题刷新钩子 _InitVariantSkinStyle = %p (class=%p fn=%p)",
            g_origInitVariantSkinStyle, (void *)kpc, fp2);
    }
    // 盟约三个入口一律按 RVA 直钩，**必须启动时就装**：
    //   GetBondStackCount 0xC31E50 / BondIsActive 0xC31CD0 / AddBondCount 0xC31B30
    // 以前这三个是在 AcInstallBondHooks 里装的，而那个函数要等
    // AcSelfScenePlayerData 被调用（盟约列表/设层数）才会跑。
    // UI 精简掉「刷新盟约」按钮之后这条链就断了，AddBondCount 从未被 hook，
    // 表现就是「战斗中叠层又不生效」而滑块日志一切正常。
    // 盟约三个入口：**反射优先**，RVA 只作兜底。
    //
    // 为什么要这样写：游戏大版本更新后所有 RVA 都会变，而类名/方法名通常不变。
    // 反射能活着跨版本，RVA 不能。ScenePlayerData 是 AutoChessPlayerDataModel
    // 的嵌套类，FindClose 按全名找不到，所以先用 ArkReflectFindClass 按短名
    // 全镜像搜一遍，再走方法名解析。
    if (!g_origAddBond || !g_origBondAll || !g_origBondPersist || !g_origBondTmp || !g_origBondActive)
    {
        Il2CppClass *kspd = nullptr;
        const ArkClassEntry *ce = ArkReflectFindClass("ScenePlayerData");
        if (ce) kspd = ce->klass;
        if (kspd)
        {
            MethodInfo *mAll = ir::ClassMethod(kspd, "GetBondStackCount", 1);
            MethodInfo *mPer = ir::ClassMethod(kspd, "GetBondStackPersistCount", 1);
            MethodInfo *mTmp = ir::ClassMethod(kspd, "GetBondStackTmpCount", 1);
            MethodInfo *mAct = ir::ClassMethod(kspd, "BondIsActive", 1);
            MethodInfo *mAdd = ir::ClassMethod(kspd, "AddBondCount", 4);
            if (mAll && !g_origBondAll)     g_origBondAll     = il2cpp::hook::Detour(*(void **)mAll, (void *)DetourBondAll);
            if (mPer && !g_origBondPersist) g_origBondPersist = il2cpp::hook::Detour(*(void **)mPer, (void *)DetourBondPersist);
            if (mTmp && !g_origBondTmp)     g_origBondTmp     = il2cpp::hook::Detour(*(void **)mTmp, (void *)DetourBondTmp);
            if (mAct && !g_origBondActive)  g_origBondActive  = il2cpp::hook::Detour(*(void **)mAct, (void *)DetourBondActive);
            if (mAdd && !g_origAddBond)     g_origAddBond     = il2cpp::hook::Detour(*(void **)mAdd, (void *)DetourAddBond);
            Log("[ac] 盟约钩子(反射) class=%p count=%p persist=%p tmp=%p active=%p add=%p",
                (void *)kspd, g_origBondAll, g_origBondPersist, g_origBondTmp, g_origBondActive, g_origAddBond);
        }
        if (!g_origAddBond || !g_origBondAll || !g_origBondPersist || !g_origBondTmp || !g_origBondActive)
        {
            HMODULE gaH = GetModuleHandleA("GameAssembly.dll");
            if (gaH)
            {
                if (!g_origBondAll)     g_origBondAll     = il2cpp::hook::Detour((void *)((char *)gaH + 0xC5C940), (void *)DetourBondAll);
                if (!g_origBondPersist) g_origBondPersist = il2cpp::hook::Detour((void *)((char *)gaH + 0xC5CA00), (void *)DetourBondPersist);
                if (!g_origBondTmp)     g_origBondTmp     = il2cpp::hook::Detour((void *)((char *)gaH + 0xC5CAC0), (void *)DetourBondTmp);
                if (!g_origBondActive)  g_origBondActive  = il2cpp::hook::Detour((void *)((char *)gaH + 0xC5C7C0), (void *)DetourBondActive);
                if (!g_origAddBond)     g_origAddBond     = il2cpp::hook::Detour((void *)((char *)gaH + 0xC5C620), (void *)DetourAddBond);
            }
            Log("[ac] 盟约钩子(RVA 兜底) count=%p persist=%p tmp=%p active=%p add=%p",
                g_origBondAll, g_origBondPersist, g_origBondTmp, g_origBondActive, g_origAddBond);
        }
    }
    // 卫戍状态句柄与 DataConverter 刷新偏移持久钩子（纯本地，不发送伪造网络包）
    if (!g_kAcGameMgr)
    {
        g_kAcGameMgr = FindClassEx("Torappu.Battle.AutoChess.AutoChessGameManager",
                                   "Torappu.Battle.AutoChess", "AutoChessGameManager");
        if (g_kAcGameMgr)
        {
            g_mAcGameMgrInst = FindMethodEx(g_kAcGameMgr, "get_instanceOrNull", 0);
            Il2CppClass *own = nullptr;
            if (FieldInfo *f = ArkReflectFindField(g_kAcGameMgr, "gameStatus", &own))
                g_offAcGmStatus = ir::Api().il2cpp_field_get_offset(f);
        }
        g_kAcGameStatus = FindClassEx("Torappu.Battle.AutoChess.AutoChessGameStatus",
                                      "Torappu.Battle.AutoChess", "AutoChessGameStatus");
        if (g_kAcGameStatus)
        {
            g_mAcStatusInst   = FindMethodEx(g_kAcGameStatus, "get_instanceOrNull", 0);
            g_mAcInSelfBattle = FindMethodEx(g_kAcGameStatus, "get_inSelfBattleState", 0);
            g_mAcInBossBattle = FindMethodEx(g_kAcGameStatus, "get_inBossBattleState", 0);
        }
        Log("[ac] 卫戍状态句柄 gm=%p inst=%p st=%p selfB=%p bossB=%p",
            (void *)g_kAcGameMgr, (void *)g_mAcGameMgrInst,
            (void *)g_kAcGameStatus, (void *)g_mAcInSelfBattle, (void *)g_mAcInBossBattle);
    }
    if (!g_origAcRefreshBoard || !g_origAcRefreshPrep || !g_origAcRefreshDep || !g_origAcRefreshBond)
    {
        Il2CppClass *kdc = FindClassEx("Torappu.Battle.AutoChess.DataConverter",
                                       "Torappu.Battle.AutoChess", "DataConverter");
        HMODULE gaH = GetModuleHandleA("GameAssembly.dll");
        if (!g_origAcRefreshBoard)
        {
            MethodInfo *mRef = kdc ? FindNonGenericMethod(kdc, "Refresh", 2, "AutoChessBattleBoardStatus", "ScenePlayerRunTimeData") : nullptr;
            void *fn = mRef ? *(void **)mRef : (gaH ? (void *)((char *)gaH + 0xBEF750) : nullptr);
            if (fn) g_origAcRefreshBoard = il2cpp::hook::Detour(fn, (void *)DetourAcRefreshBoard);
        }
        if (!g_origAcRefreshPrep)
        {
            MethodInfo *mPrep = kdc ? FindNonGenericMethod(kdc, "Refresh", 2, "AutoChessBattlePreparationStatus", "ScenePlayerRunTimeData") : nullptr;
            void *fn = mPrep ? *(void **)mPrep : (gaH ? (void *)((char *)gaH + 0xBEF000) : nullptr);
            if (fn) g_origAcRefreshPrep = il2cpp::hook::Detour(fn, (void *)DetourAcRefreshPrep);
        }
        if (!g_origAcRefreshDep)
        {
            MethodInfo *mDep = kdc ? FindNonGenericMethod(kdc, "Refresh", 2, "AutoChessBattlePlayerDeploymentInfo", "ScenePlayerRunTimeData") : nullptr;
            void *fn = mDep ? *(void **)mDep : (gaH ? (void *)((char *)gaH + 0xBF0190) : nullptr);
            if (fn) g_origAcRefreshDep = il2cpp::hook::Detour(fn, (void *)DetourAcRefreshDep);
        }
        if (!g_origAcRefreshBond)
        {
            MethodInfo *mBond = kdc ? FindNonGenericMethod(kdc, "Refresh", 2, "AutoChessBattleChessBondInfo", "GarrisonBond") : nullptr;
            void *fn = mBond ? *(void **)mBond : (gaH ? (void *)((char *)gaH + 0xBEE9F0) : nullptr);
            if (fn) g_origAcRefreshBond = il2cpp::hook::Detour(fn, (void *)DetourAcRefreshBond);
        }
        Log("[ac] DataConverter 刷新持久钩子 board=%p prep=%p dep=%p bond=%p",
            g_origAcRefreshBoard, g_origAcRefreshPrep, g_origAcRefreshDep, g_origAcRefreshBond);
    }
    // ★ 已摘除：AutoChessAddCharacterExtraBondCnt.Execute(0x109DD50) 的 hook。
    //   已验证「获得时 +N」是准备期服务端计算下发，这个节点从未被调用；
    //   留着只会增加 ABI 风险（它的 prologue 是 rsp 相对的寄存器保存）。
    {
        Il2CppClass *kbcd = FindClassEx("Torappu.Battle.BattleCharacterData", "Torappu.Battle", "BattleCharacterData");
        Il2CppClass *own = nullptr;
        FieldInfo *f = kbcd ? ArkReflectFindField(kbcd, "charId", &own) : nullptr;
        if (f) g_offBcdCharId = ir::Api().il2cpp_field_get_offset(f);
        f = kbcd ? ArkReflectFindField(kbcd, "skinData", &own) : nullptr;
        if (f) g_offBcdSkin = ir::Api().il2cpp_field_get_offset(f);
        f = kbcd ? ArkReflectFindField(kbcd, "prefabKey", &own) : nullptr;
        if (f) g_offBcdPrefab = ir::Api().il2cpp_field_get_offset(f);
        f = g_bcCls ? ArkReflectFindField(g_bcCls, "m_playerDataList", &own) : nullptr;
        if (f) g_offPlayerList = ir::Api().il2cpp_field_get_offset(f);
        Log("[skin] 偏移 charId=0x%zx skinData=0x%zx prefab=0x%zx playerList=0x%zx",
            g_offBcdCharId, g_offBcdSkin, g_offBcdPrefab, g_offPlayerList);
    }
    if (!g_origGatherSkin)
    {
        // ResourceCollectHandler 是 ResourceCollector 的嵌套类，优先短名全镜像搜索
        const ArkClassEntry *ceRc = ArkReflectFindClass("ResourceCollectHandler");
        Il2CppClass *krc = ceRc ? ceRc->klass : nullptr;
        if (!krc) krc = FindClassEx("Torappu.Battle.ResourceCollector.ResourceCollectHandler",
                                    "Torappu.Battle.ResourceCollector", "ResourceCollectHandler");
        MethodInfo *mg = krc ? FindMethodEx(krc, "GatherSkin", 1) : nullptr;
        void *fn = mg ? *(void **)mg : nullptr;
        if (fn) g_origGatherSkin = il2cpp::hook::Detour(fn, (void *)DetourGatherSkin);
        Log("[skin] GatherSkin 钩子 = %p (class=%p fn=%p)", g_origGatherSkin, (void *)krc, fn);
    }
    // 局外换肤：UI / 战斗数据都问 PlayerCharacter.GetSkinId，一个钩子覆盖全局
    {
        Il2CppClass *kpc = FindClassEx("Torappu.PlayerCharacter", "Torappu", "PlayerCharacter");
        g_pcCls = kpc;
        FieldInfo *f = kpc ? ArkReflectFindField(kpc, "charId", nullptr) : nullptr;
        if (f) g_offPcCharId = ir::Api().il2cpp_field_get_offset(f);
        f = kpc ? ArkReflectFindField(kpc, "m_skinId", nullptr) : nullptr;
        if (f) g_offPcSkin = ir::Api().il2cpp_field_get_offset(f);
        Il2CppClass *ksk = FindClassEx("Torappu.CharSkinData", "Torappu", "CharSkinData");
        f = ksk ? ArkReflectFindField(ksk, "tmplId", nullptr) : nullptr;
        if (f) g_offSkinTmpl = ir::Api().il2cpp_field_get_offset(f);
        Log("[skin] PlayerCharacter.charId=0x%zx m_skinId=0x%zx  CharSkinData.tmplId=0x%zx",
            g_offPcCharId, g_offPcSkin, g_offSkinTmpl);
    }
    if (!g_origGetSkinId)
    {
        g_origGetSkinId = il2cpp::hook::HookMethod("Torappu.PlayerCharacter", "GetSkinId", 1,
                                                   (void *)DetourGetSkinId);
        Log("[skin] GetSkinId 钩子 = %p", g_origGetSkinId);
    }
    // ★★ 卫戍换肤：只接回「棋子单位」这条（CreateDummy / GetCharacterChessData），
    //   绕开 _GatherSquadsViaPlayer（编队槽遍历，进卫戍最密集、最容易崩）。
    //
    //   2026-12-02 大版本核对结果（新 dump.cs）：
    //     ChessSquad.skinData   = 0x48   （未变）
    //     ChessSquad.inst       = 0x38   （未变）
    //     CharacterInst.skinId  = 0x38   （未变）
    //     BattleCharacterData.skinData = 0x60 （未变）
    //   所以 old hook 是能用的，之前闪退的元凶是天��那组（已按操作者要求停用）。
    //
    //   下面保留 _GatherSquadsViaPlayer 的 #if 0：它要枚举槽位，
    //   是旧版已知最危险的路径，先不接。
#if 0
    if (!g_origAcGather)
    {
        Il2CppClass *ksq = FindClassEx("Torappu.Battle.AutoChess.ChessSquad",
                                       "Torappu.Battle.AutoChess", "ChessSquad");
        FieldInfo *fsq = ksq ? ArkReflectFindField(ksq, "skinData", nullptr) : nullptr;
        if (fsq) g_offSquadSkin = ir::Api().il2cpp_field_get_offset(fsq);
        FieldInfo *fbi = ksq ? ArkReflectFindField(ksq, "basicInfo", nullptr) : nullptr;
        if (fbi) g_offSquadChar = ir::Api().il2cpp_field_get_offset(fbi);   // 结构体内 charId 在 +0
        Log("[skin] ChessSquad skinData=0x%zx basicInfo=0x%zx", g_offSquadSkin, g_offSquadChar);
        Il2CppClass *kac = FindClassEx("Torappu.Battle.AutoChess.AutoChessSquadModel",
                                       "Torappu.Battle.AutoChess", "AutoChessSquadModel");
        MethodInfo *mg = kac ? FindMethodEx(kac, "_GatherSquadsViaPlayer", 2) : nullptr;
        void *fn = mg ? *(void **)mg : nullptr;
        if (fn) g_origAcGather = il2cpp::hook::Detour(fn, (void *)DetourAcGather);
        Log("[skin] 卫戍 _GatherSquadsViaPlayer 钩子 = %p (class=%p fn=%p)", g_origAcGather, (void *)kac, fn);
    }
#endif
#if 1
    if (!g_origCreateDummy1)
    {
        Il2CppClass *ksm = FindClassEx("Torappu.Battle.AutoChess.AutoChessSquadModel",
                                       "Torappu.Battle.AutoChess", "AutoChessSquadModel");
        // ★ 这三个其实是 AutoChessBattleUtil 上的静态方法（SDK 已核对）：
        //   CreateDummy(BattleCharacterData*)            RVA 0xC1DB60
        //   GetCharacterChessData(string chessId)        RVA 0xC1EC10
        //   CreateDummy(string chessId, bool, int)       RVA 0xC1D790
        Il2CppClass *kutil = FindClassEx("Torappu.Battle.AutoChess.AutoChessBattleUtil",
                                         "Torappu.Battle.AutoChess", "AutoChessBattleUtil");
        HMODULE ga = GetModuleHandleA("GameAssembly.dll");
        void *f1 = nullptr, *f2 = nullptr, *f3 = nullptr;
        MethodInfo *m1 = kutil ? FindMethodEx(kutil, "CreateDummy", 1) : nullptr;
        MethodInfo *m2 = kutil ? FindMethodEx(kutil, "GetCharacterChessData", 1) : nullptr;
        MethodInfo *m3 = kutil ? FindMethodEx(kutil, "CreateDummy", 3) : nullptr;
        if (m1) f1 = *(void **)m1;
        if (m2) f2 = *(void **)m2;
        if (m3) f3 = *(void **)m3;
        // RVA 兜底：默认禁用（旧地址会装到新版错误函数上）。见 g_rvaFallback 注释。
        if (g_rvaFallback)
        {
            if (!f1 && ga) f1 = (void *)((char *)ga + 0xC1DB60);
            if (!f2 && ga) f2 = (void *)((char *)ga + 0xC1EC10);
            if (!f3 && ga) f3 = (void *)((char *)ga + 0xC1D790);
        }
        if (f1) g_origCreateDummy1 = il2cpp::hook::Detour(f1, (void *)DetourCreateDummy1);
        // ★ 已摘除 CreateDummy3(string chessId, bool, int)。
        //   实测崩在 DetourCreateDummy3 内部：日志最后一行是
        //   "CreateDummy3(chessId=chess_char_1_09_a token=0 inst=30)" 之后进程消失。
        //   原因：该函数返回的既可能是 Character 也可能是 Trap（旧版日志两种都出现过），
        //   而 detour 里用 SafeCharData(ret) 去读 ret+0x538 当 _data —— Trap 上没有这个字段，
        //   拿到的是垃圾指针，Plausible 拦不住，解引用即崩。
        //   CreateDummy1（按 BattleCharacterData 造）已经覆盖了棋子单位这条，先保留它就够。
        // if (f3) g_origCreateDummy3 = il2cpp::hook::Detour(f3, (void *)DetourCreateDummy3);
        (void)f3;
        if (f2) g_origGetChessData = il2cpp::hook::Detour(f2, (void *)DetourGetChessData);
        if (ksm && !g_mGetChessSquad) g_mGetChessSquad = ir::ClassMethod(ksm, "GetChessSquad", 2);
        // ★ 零枚举方案：钩「按 chessId 取 ChessSquad」的入口，返回前换掉 skinData
        if (ksm)
        {
            if (!g_origGetSquad)
            {
                MethodInfo *msg = FindMethodEx(ksm, "GetChessSquad", 2);
                void *fsg = msg ? *(void **)msg : nullptr;
                if (fsg) g_origGetSquad = il2cpp::hook::Detour(fsg, (void *)DetourGetSquad);
                Log("[skin] GetChessSquad 钩子 = %p (fn=%p)", g_origGetSquad, fsg);
            }
            if (!g_origGetSquadCfg)
            {
                MethodInfo *mcfg = FindMethodEx(ksm, "_GetChessSquadConfig", 4);
                void *fcfg = mcfg ? *(void **)mcfg : nullptr;
                if (fcfg) g_origGetSquadCfg = il2cpp::hook::Detour(fcfg, (void *)DetourGetSquadCfg);
                Log("[skin] _GetChessSquadConfig 钩子 = %p (fn=%p)", g_origGetSquadCfg, fcfg);
            }
        }
        Log("[skin] 棋盘 util=%p CreateDummy=%p GetChessData(fn=%p -> hook=%p) CreateDummy3=%p GetChessSquad=%p",
            (void *)kutil, g_origCreateDummy1, f2, g_origGetChessData, g_origCreateDummy3, (void *)g_mGetChessSquad);
    }
    if (!g_origAcLoadPlayer)
    {
        // HookMethod 按字符串类名解析不到嵌套命名空间，统一走 FindClose + Detour
        Il2CppClass *kbd = FindClassEx("Torappu.Battle.AutoChess.AutoChessBattleDataModel",
                                       "Torappu.Battle.AutoChess", "AutoChessBattleDataModel");
        MethodInfo *ml = kbd ? FindMethodEx(kbd, "_LoadBattlePlayerData", 4) : nullptr;
        void *fn = ml ? *(void **)ml : nullptr;
        if (fn) g_origAcLoadPlayer = il2cpp::hook::Detour(fn, (void *)DetourAcLoadPlayer);
        Log("[skin] 卫戍 _LoadBattlePlayerData 钩子 = %p (class=%p fn=%p)", g_origAcLoadPlayer, (void *)kbd, fn);
    }
#endif // 卫戍换肤整组 hook 已摘除
    // ★ 已停用：RVA 直钩 + sret 约定验证不通过，会让 UI 线程崩在 GameAssembly 里。
    //   保留代码备查，等确认 ABI 后用构造函数据替代（this 是普通引用，安全得多）。
    // ★ 2026-12-03 停用：倍速统一由 battle_tools 负责（g_speed + BattleController.set_timeScale
    //   + 战斗内门禁）。这里再挂一份会变成「同一方法两个 detour 链式相乘」，
    //   而且 UnityEngine.Time.set_timeScale 是全局的 —— 一旦在非战斗场景生效，
    //   整个游戏（含卫戍协议活动界面的 UI 动画）都会被加速，关掉开关也压不回去。
    //   保留代码备查，不要再启用。
#if 0
    if (!g_origSetTimeScale)
    {
        Il2CppClass *kbc = FindClassEx("Torappu.Battle.BattleController", "Torappu.Battle", "BattleController");
        MethodInfo *mts = kbc ? FindMethodEx(kbc, "set_timeScale", 1) : nullptr;
        void *fts = mts ? *(void **)mts : nullptr;
        if (!fts)
        {
            HMODULE ga2 = GetModuleHandleA("GameAssembly.dll");
            if (g_rvaFallback && ga2) fts = (void *)((char *)ga2 + 0x6741C0);
        }
        if (fts) g_origSetTimeScale = il2cpp::hook::Detour(fts, (void *)DetourSetTimeScale);
        Log("[cheat] set_timeScale 钩子 = %p (class=%p fn=%p)", g_origSetTimeScale, (void *)kbc, fts);

        Il2CppClass *kt = FindClassEx("UnityEngine.Time", "UnityEngine", "Time");
        MethodInfo *mt = kt ? ir::ClassMethod(kt, "set_timeScale", 1) : nullptr;
        void *ft = mt ? *(void **)mt : nullptr;
        if (ft) g_origUnityTimeScale = il2cpp::hook::Detour(ft, (void *)DetourUnityTimeScale);
        Log("[cheat] Time.set_timeScale 钩子 = %p (fn=%p)", g_origUnityTimeScale, ft);
    }
#endif
    if (!g_origUISkinState)
    {
        // ★ 新版（2026-12-02）这两个静态方法挂在 CharacterUtil 上，不在 CharUISkinStruct：
        //   CharacterUtil.LoadCharUISkinState(int instId, string tmplId)  RVA 0x2691C40
        //   CharacterUtil.LoadCharPortrait(string portraitId)             RVA 0x2691B60
        //   老代码在 CharUISkinStruct 上找，结果 class 找到了、方法永远匹配不上（fn=0），
        //   换肤的数据层改了、UI 出图却一直用原图，表现就是「皮肤没换」。
        Il2CppClass *kus = FindClassEx("Torappu.CharacterUtil", "Torappu", "CharacterUtil");
        MethodInfo *mu = kus ? FindMethodEx(kus, "LoadCharUISkinState", 2) : nullptr;
        void *fu = mu ? *(void **)mu : nullptr;
        if (!fu)
        {
            HMODULE ga = GetModuleHandleA("GameAssembly.dll");
            if (g_rvaFallback && ga) fu = (void *)((char *)ga + 0x2691C40);
        }
        if (fu) g_origUISkinState = il2cpp::hook::Detour(fu, (void *)DetourLoadSkinState);
        Log("[skin] UI LoadCharUISkinState 钩子 = %p (class=%p fn=%p)", g_origUISkinState, (void *)kus, fu);
    }
    // ★ 逐个加回中：先只恢复 _PreprocessSkin（改 skinData，风险最高的一项）。
#if 1
    if (!g_origPreprocessSkin)
    {
        Il2CppClass *kc = FindClassEx("Torappu.Battle.Character", "Torappu.Battle", "Character");
        MethodInfo *mp = kc ? FindMethodEx(kc, "_PreprocessSkin", 1) : nullptr;
        void *fp = mp ? *(void **)mp : nullptr;
        if (fp) g_origPreprocessSkin = il2cpp::hook::Detour(fp, (void *)DetourPreprocessSkin);
        Log("[skin] _PreprocessSkin 钩子 = %p (class=%p fn=%p)", g_origPreprocessSkin, (void *)kc, fp);
    }
#endif
#if 1
    if (!g_origSharedSkin)
    {
        Il2CppClass *ksc = FindClassEx("Torappu.SharedCharData", "Torappu", "SharedCharData");
        g_sharedCls = ksc;
        FieldInfo *fc = ksc ? ArkReflectFindField(ksc, "charId", nullptr) : nullptr;
        if (fc) g_offSharedCharId = ir::Api().il2cpp_field_get_offset(fc);
        g_origSharedSkin = il2cpp::hook::HookMethod("Torappu.SharedCharData", "GetSkinId", 0,
                                                    (void *)DetourSharedSkinId);
        Log("[skin] SharedCharData.GetSkinId 钩子 = %p (class=%p charId=0x%zx)",
            g_origSharedSkin, (void *)ksc, g_offSharedCharId);
    }
#endif
#if UI_CARD_SKIN_HOOK
    if (!g_origCardSkinId)
    {
        // ★ 卫戍协议准备期小卡片：卡片头像只认 AutoChessDeployCharChessCardViewModel.get_skinId()。
        //   改 ChessSquad / SquadSlot 都到不了这条链，所以单独钩它。
        Il2CppClass *kcard = FindClassEx("Torappu.UI.AutoChess.AutoChessDeployCharChessCardViewModel",
                                         "Torappu.UI.AutoChess", "AutoChessDeployCharChessCardViewModel");
        MethodInfo *mg = kcard ? FindMethodEx(kcard, "get_skinId", 0) : nullptr;
        void *fg = mg ? *(void **)mg : nullptr;
        if (!fg)
        {
            // 名字解析不到就退回 dump 里已核对的 RVA（函数长 92 字节，Detour 可安全编码）
            HMODULE ga3 = GetModuleHandleA("GameAssembly.dll");
            if (ga3) fg = (void *)((char *)ga3 + 0x28585E0);
            Log("[skin] 卡片 get_skinId 名字解析失败，退回 RVA 0x28585E0 -> %p", fg);
        }
        if (fg) g_origCardSkinId = il2cpp::hook::Detour(fg, (void *)DetourCardSkinId);
        Log("[skin] 卡片 get_skinId 钩子 = %p (class=%p fn=%p)", g_origCardSkinId, (void *)kcard, fg);
    }
    if (!g_origBasicSkinId || !g_origBasicSkinStruct)
    {
        // ★★ 准备期小卡片的真正总闸：BasicCharInfoModel。
        //    get_portraitId() 内部就是 get_skinStruct().GetPortraitId()（已反汇编核对 0x1477900）。
        //    之前钩的 AutoChessDeployCharChessCardViewModel 在准备期从不被调用，白钩。
        Il2CppClass *kbi = FindClassEx("Torappu.UI.BasicCharInfoModel", "Torappu.UI", "BasicCharInfoModel");
        MethodInfo *mb1 = kbi ? FindMethodEx(kbi, "get_skinId", 0) : nullptr;
        MethodInfo *mb2 = kbi ? FindMethodEx(kbi, "get_skinStruct", 0) : nullptr;
        void *fb1 = mb1 ? *(void **)mb1 : nullptr;
        void *fb2 = mb2 ? *(void **)mb2 : nullptr;
        HMODULE ga4 = GetModuleHandleA("GameAssembly.dll");
        if (!fb1 && ga4) fb1 = (void *)((char *)ga4 + 0x1477D00);
        if (!fb2 && ga4) fb2 = (void *)((char *)ga4 + 0x1477D70);
        if (fb1 && !g_origBasicSkinId) g_origBasicSkinId = il2cpp::hook::Detour(fb1, (void *)DetourBasicSkinId);
        if (fb2 && !g_origBasicSkinStruct) g_origBasicSkinStruct = il2cpp::hook::Detour(fb2, (void *)DetourBasicSkinStruct);
        Log("[skin] BasicCharInfoModel 钩子 get_skinId=%p get_skinStruct=%p (class=%p fn=%p/%p)",
            g_origBasicSkinId, g_origBasicSkinStruct, (void *)kbi, fb1, fb2);
    }
#endif // UI_CARD_SKIN_HOOK
    if (!g_origLoadCharPortrait)
    {
        // ★ 只读探针（始终启用）：记录 LoadCharPortrait 实际被请求的 portraitId。
        //   方法在 CharacterUtil 上（见上面 LoadCharUISkinState 的说明）。
        Il2CppClass *kus2 = FindClassEx("Torappu.CharacterUtil", "Torappu", "CharacterUtil");
        MethodInfo *mpp = kus2 ? FindMethodEx(kus2, "LoadCharPortrait", 1) : nullptr;
        void *fpp = mpp ? *(void **)mpp : nullptr;
        if (!fpp)
        {
            HMODULE gap = GetModuleHandleA("GameAssembly.dll");
            if (g_rvaFallback && gap) fpp = (void *)((char *)gap + 0x2691B60);
        }
        if (fpp) g_origLoadCharPortrait = il2cpp::hook::Detour(fpp, (void *)DetourLoadCharPortrait);
        Log("[skin] LoadCharPortrait 探针 = %p (class=%p fn=%p)", g_origLoadCharPortrait, (void *)kus2, fpp);
    }
    Il2CppClass *dcCls = FindClassEx("Torappu.DataConvertUtil", "Torappu", "DataConvertUtil");
    if (dcCls) g_mSkillData = ir::ClassMethod(dcCls, "GetSkillData", 3);

    g_charCls = FindClassEx("Torappu.Battle.Character", "Torappu.Battle", "Character");
    if (g_charCls)
    {
        FieldInfo *fd = ArkReflectFindField(g_charCls, "<data>k__BackingField", nullptr);
        if (!fd) fd = ArkReflectFindField(g_charCls, "m_data", nullptr);
        if (!fd) fd = ArkReflectFindField(g_charCls, "data", nullptr);
        if (fd && ir::Api().il2cpp_field_get_offset)
            g_offCharData = ir::Api().il2cpp_field_get_offset(fd);
    }
    Log("[talent] Character 类 = %p dataOff=0x%zx", (void *)g_charCls, g_offCharData);

    g_enemyDbCls = FindClassEx("Torappu.EnemyDB", "Torappu", "EnemyDB");
    if (g_enemyDbCls) g_mEnemyName = FindMethodEx(g_enemyDbCls, "GetEnemyName", 1);
    Il2CppClass *rrCls = FindClassEx("Torappu.Battle.ResourceRouter", "Torappu.Battle", "ResourceRouter");
    if (rrCls)
    {
        g_mEnemyPath = ir::ClassMethod(rrCls, "GetEnemyPath", 1);
        g_mGetCharPath = FindNonGenericMethod(rrCls, "GetCharacterPath", 1, "String");
        g_mGetTokenPath = FindNonGenericMethod(rrCls, "GetTokenPath", 1, "String");
    }
    Il2CppClass *rmCls = FindClassEx("Torappu.Resource.ResourceManager", "Torappu.Resource", "ResourceManager");
    if (rmCls)
    {
        g_mResLoad = FindNonGenericMethod(rmCls, "Load", 1, "String");
        g_mLoadAsync = FindNonGenericMethod(rmCls, "LoadAsync", 1, "String");
        g_mLoadAsyncCb = FindNonGenericMethod(rmCls, "LoadAsync", 2, "String");
        g_mCheckExists = ir::ClassMethod(rmCls, "CheckExists", 1);
        // ★ 探针：看 UI（小卡片）到底请求了哪个立绘资源路径
        if (!g_origLoadAsyncCb && g_mLoadAsyncCb)
        {
            void *fn = *(void **)g_mLoadAsyncCb;
            if (fn) g_origLoadAsyncCb = il2cpp::hook::Detour(fn, (void *)DetourLoadAsyncCb);
            Log("[skin] LoadAsync(2) 钩子 = %p (fn=%p)", g_origLoadAsyncCb, fn);
        }
    }
    if (g_bcCls)
    {
        g_mGetFactory = ir::ClassMethod(g_bcCls, "get_factory", 0);
        g_mGetUnitMgr = ir::ClassMethod(g_bcCls, "get_unitManager", 0);
    }
    Il2CppClass *umCls = FindClassEx("Torappu.Battle.UnitManager", "Torappu.Battle", "UnitManager");
    if (umCls)
    {
        g_mUmGetCharByUid = ir::ClassMethod(umCls, "GetFirstCharacterByUid", 1);
        g_mUmGetCharById  = ir::ClassMethod(umCls, "GetCharacterById", 1);
    }
    Il2CppClass *bfCls = FindClassEx("Torappu.Battle.BattleFactory", "Torappu.Battle", "BattleFactory");
    if (bfCls) g_mCreateEnemy = ir::ClassMethod(bfCls, "CreateEnemy", 1);

    if (!g_origSpCost)
    {
        Il2CppClass *ksd = FindClassEx("Torappu.SkillData", "Torappu", "SkillData");
        MethodInfo *mg = ksd ? ir::ClassMethod(ksd, "get_spCost", 0) : nullptr;
        void *fn = mg ? *(void **)mg : nullptr;
        if (fn) g_origSpCost = il2cpp::hook::Detour(fn, (void *)DetourSpCost);
        Log("[sp] get_spCost 钩子 = %p (fn=%p)", g_origSpCost, fn);
        MethodInfo *mm = ksd ? ir::ClassMethod(ksd, "get_maxSp", 0) : nullptr;
        void *fn2 = mm ? *(void **)mm : nullptr;
        if (fn2) g_origMaxSp = il2cpp::hook::Detour(fn2, (void *)DetourMaxSp);
        Log("[sp] get_maxSp 钩子 = %p (fn=%p)", g_origMaxSp, fn2);
        Il2CppClass *kEnt = FindClassEx("Torappu.Battle.Entity", "Torappu.Battle", "Entity");
        if (kEnt) g_mEntUpdateSpData = ir::ClassMethod(kEnt, "UpdateSpData", 2);
        MethodInfo *me = kEnt ? ir::ClassMethod(kEnt, "get_maxSp", 0) : nullptr;
        void *fe = me ? *(void **)me : nullptr;
        if (fe) g_origUnitMaxSp = il2cpp::hook::Detour(fe, (void *)DetourUnitMaxSp);
        Log("[sp] Entity.get_maxSp 钩子 = %p (fn=%p), um=%p updateSp=%p",
            g_origUnitMaxSp, fe, (void *)g_mGetUnitMgr, (void *)g_mEntUpdateSpData);
    }
    if (!g_origSkillData && g_mSkillData)
    {
        void *fn = *(void **)g_mSkillData;
        if (fn) g_origSkillData = il2cpp::hook::Detour(fn, (void *)DetourGetSkillData);
        Log("[skill] GetSkillData 钩子 = %p (fn=%p)", g_origSkillData, fn);
    }
    if (!g_origPreprocess)
    {
        g_origPreprocess = il2cpp::hook::HookMethod("Torappu.Battle.Character", "_PreprocessTalents", 4, (void *)DetourPreprocessTalents);
        Log("[talent] _PreprocessTalents 钩子 = %p (dataOff=0x%zx)", g_origPreprocess, g_offCharData);
    }
    if (!g_origAssign)
    {
        g_origAssign = il2cpp::hook::HookMethod("Torappu.Battle.Character", "_AssignTalents", 1, (void *)DetourAssignTalents);
        Log("[talent] _AssignTalents 钩子 = %p", g_origAssign);
    }
    // ---- 跨干员真·复制天赋全部句柄 + 预加载钩子
    {
        Il2CppApi &api = ir::Api();
        g_kUnit = FindClassEx("Torappu.Battle.Unit", "Torappu.Battle", "Unit");
        if (g_kUnit)
        {
            FieldInfo *fu = ArkReflectFindField(g_kUnit, "<talents>k__BackingField", nullptr);
            if (fu && api.il2cpp_field_get_offset) g_offUnitTalents = api.il2cpp_field_get_offset(fu);
            FieldInfo *fum = ArkReflectFindField(g_kUnit, "_modes", nullptr);
            if (fum && api.il2cpp_field_get_offset) g_offUnitModes = api.il2cpp_field_get_offset(fum);
            FieldInfo *fucm = ArkReflectFindField(g_kUnit, "m_currentMode", nullptr);
            if (fucm && api.il2cpp_field_get_offset) g_offUnitCurMode = api.il2cpp_field_get_offset(fucm);
            g_mUnitGetBodyTf = FindNonGenericMethod(g_kUnit, "get_bodyTransform", 0);
        }
        Il2CppClass *kUm = FindClassEx("Torappu.Battle.UnitMode", "Torappu.Battle", "UnitMode");
        if (kUm)
        {
            FieldInfo *fmb = ArkReflectFindField(kUm, "_bodyTransform", nullptr);
            if (fmb && api.il2cpp_field_get_offset) g_offModeBodyTf = api.il2cpp_field_get_offset(fmb);
        }
        g_kBasicTalent = FindClassEx("Torappu.Battle.BasicTalent", "Torappu.Battle", "BasicTalent");
        if (g_kBasicTalent)
        {
            g_mBtGetKey = FindNonGenericMethod(g_kBasicTalent, "get_talentKey", 0);
            g_mBtIsRoot = FindNonGenericMethod(g_kBasicTalent, "get_isRootTalent", 0);
            g_mBtAwake  = FindNonGenericMethod(g_kBasicTalent, "Awake", 0);
            if (!g_origBtAttach)
            {
                MethodInfo *mAtt = FindNonGenericMethod(g_kBasicTalent, "Attach", 1);
                void *fAtt = mAtt ? *(void **)mAtt : nullptr;
                if (fAtt) g_origBtAttach = il2cpp::hook::Detour(fAtt, (void *)DetourBtAttach);
                Log("[talent] BasicTalent.Attach 钩子 = %p (fn=%p)", g_origBtAttach, fAtt);
            }
            FieldInfo *fo = ArkReflectFindField(g_kBasicTalent, "_overwriteTalentKey", nullptr);
            if (fo && api.il2cpp_field_get_offset) g_offBtOverwriteKey = api.il2cpp_field_get_offset(fo);
            FieldInfo *fs = ArkReflectFindField(g_kBasicTalent, "_checkValidBySkillIndex", nullptr);
            if (fs && api.il2cpp_field_get_offset) g_offBtSkillIdxList = api.il2cpp_field_get_offset(fs);
            FieldInfo *fa = ArkReflectFindField(g_kBasicTalent, "m_ability", nullptr);
            if (fa && api.il2cpp_field_get_offset) g_offBtAbility = api.il2cpp_field_get_offset(fa);
            FieldInfo *fp = ArkReflectFindField(g_kBasicTalent, "<parentMode>k__BackingField", nullptr);
            if (fp && api.il2cpp_field_get_offset) g_offBtParentMode = api.il2cpp_field_get_offset(fp);
            if (!g_tBasicTalent && api.il2cpp_class_get_type && api.il2cpp_type_get_object)
            {
                Il2CppType *ty = api.il2cpp_class_get_type(g_kBasicTalent);
                Il2CppObject *to = ty ? api.il2cpp_type_get_object(ty) : nullptr;
                if (to)
                {
                    if (g_tBasicTalentPin && ArkGcUnpin) ArkGcUnpin(g_tBasicTalentPin);
                    if (ArkGcPin) g_tBasicTalentPin = ArkGcPin(to);
                    g_tBasicTalent = to;
                }
            }
        }
        g_kTalentData = FindClassEx("Torappu.TalentData", "Torappu", "TalentData");
        if (g_kTalentData)
        {
            g_mTalentDup     = FindNonGenericMethod(g_kTalentData, "Duplicate", 0);
            g_mTalentGetDesc = FindNonGenericMethod(g_kTalentData, "GetDescription", 0);
        }
        g_kEquipTalentData = FindClassEx("Torappu.EquipTalentData", "Torappu", "EquipTalentData");
        if (g_charCls)
        {
            FieldInfo *fdir = ArkReflectFindField(g_charCls, "_directionTransform", nullptr);
            if (fdir && api.il2cpp_field_get_offset) g_offCharDirTf = api.il2cpp_field_get_offset(fdir);
        }
        {
            Il2CppClass *kRr = FindClassEx("Torappu.Battle.ResourceRouter", "Torappu.Battle", "ResourceRouter");
            if (kRr && !g_mGetEquipPath) g_mGetEquipPath = FindNonGenericMethod(kRr, "GetEquipPath", 1);
            Il2CppClass *kUeu = FindClassEx("Torappu.Battle.UniEquip.UniEquipUtil", "Torappu.Battle.UniEquip", "UniEquipUtil");
            HMODULE gaH = GetModuleHandleA("GameAssembly.dll");
            if (!g_origAddEquipTalentData)
            {
                MethodInfo *mAet = kUeu ? FindNonGenericMethod(kUeu, "AddEquipTalentData", 7) : nullptr;
                void *fAet = (mAet && *(void **)mAet) ? *(void **)mAet : (gaH ? (void *)((char *)gaH + 0xF4BA70) : nullptr);
                if (fAet) g_origAddEquipTalentData = il2cpp::hook::Detour(fAet, (void *)DetourAddEquipTalentData);
            }
            if (!g_origReplaceTalentPrefab)
            {
                MethodInfo *mRtp = kUeu ? FindNonGenericMethod(kUeu, "ReplaceTalentPrefab", 8) : nullptr;
                void *fRtp = (mRtp && *(void **)mRtp) ? *(void **)mRtp : (gaH ? (void *)((char *)gaH + 0xF4CFF0) : nullptr);
                if (fRtp) g_origReplaceTalentPrefab = il2cpp::hook::Detour(fRtp, (void *)DetourReplaceTalentPrefab);
            }
            Log("[equip] 跨干员模组保底钩子 addTal=%p repPf=%p dirTfOff=0x%zx eqPath=%p",
                g_origAddEquipTalentData, g_origReplaceTalentPrefab, g_offCharDirTf, (void *)g_mGetEquipPath);
        }
        Il2CppClass *kFmt = FindClassEx("Torappu.FormatUtil", "Torappu", "FormatUtil");
        if (kFmt) g_mFormatRichText = FindNonGenericMethod(kFmt, "FormatRichTextFromData", 1, "String");

        Il2CppClass *kTp = FindClassEx("Torappu.Battle.UI.UICharacterTalentPair", "Torappu.Battle.UI", "UICharacterTalentPair");
        if (kTp)
        {
            g_mTalentPairUpdate = FindNonGenericMethod(kTp, "UpdateLayout", 2);
            if (!g_tTalentPair && api.il2cpp_class_get_type && api.il2cpp_type_get_object)
            {
                Il2CppType *ty = api.il2cpp_class_get_type(kTp);
                Il2CppObject *to = ty ? api.il2cpp_type_get_object(ty) : nullptr;
                if (to)
                {
                    if (g_tTalentPairPin && ArkGcUnpin) ArkGcUnpin(g_tTalentPairPin);
                    if (ArkGcPin) g_tTalentPairPin = ArkGcPin(to);
                    g_tTalentPair = to;
                }
            }
        }

        Il2CppImage *coreImg = ir::Image("UnityEngine.CoreModule.dll");
        Il2CppClass *kUObj = coreImg ? ir::ClassFromNS(coreImg, "UnityEngine", "Object") : FindClassEx("UnityEngine.Object", "UnityEngine", "Object");
        Il2CppClass *kUComp = coreImg ? ir::ClassFromNS(coreImg, "UnityEngine", "Component") : FindClassEx("UnityEngine.Component", "UnityEngine", "Component");
        Il2CppClass *kUGo = coreImg ? ir::ClassFromNS(coreImg, "UnityEngine", "GameObject") : FindClassEx("UnityEngine.GameObject", "UnityEngine", "GameObject");
        Il2CppClass *kUTf = coreImg ? ir::ClassFromNS(coreImg, "UnityEngine", "Transform") : FindClassEx("UnityEngine.Transform", "UnityEngine", "Transform");
        if (kUObj)
        {
            g_mObjInst1 = FindNonGenericMethod(kUObj, "Instantiate", 1, "Object");
            g_mObjInst2 = FindNonGenericMethod(kUObj, "Instantiate", 2, "Object", "Transform");
        }
        if (kUComp)
        {
            g_mCompGetGo = FindNonGenericMethod(kUComp, "get_gameObject", 0);
            g_mCompGetTf = FindNonGenericMethod(kUComp, "get_transform", 0);
            g_mCompGetInChildren2 = FindNonGenericMethod(kUComp, "GetComponentsInChildren", 2, "Type");
        }
        if (kUGo)
        {
            g_mGoGetComp = FindNonGenericMethod(kUGo, "GetComponent", 1, "Type");
            g_mGoGetTf = FindNonGenericMethod(kUGo, "get_transform", 0);
            g_mGoGetInChildren2 = FindNonGenericMethod(kUGo, "GetComponentsInChildren", 2, "Type");
            g_mGoSetActive = FindNonGenericMethod(kUGo, "SetActive", 1);
            g_mGoGetActiveSelf = FindNonGenericMethod(kUGo, "get_activeSelf", 0);
        }
        Il2CppClass *kUiTab = FindClassEx("Torappu.Battle.UI.UICharacterInfoTabGroupSubPanel",
                                          "Torappu.Battle.UI", "UICharacterInfoTabGroupSubPanel");
        if (kUiTab)
        {
            FieldInfo *ftp = ArkReflectFindField(kUiTab, "_talentTextPair", nullptr);
            if (ftp && api.il2cpp_field_get_offset) g_offUiTalentPrefab = api.il2cpp_field_get_offset(ftp);
            FieldInfo *flg = ArkReflectFindField(kUiTab, "_talentLayoutGroup", nullptr);
            if (flg && api.il2cpp_field_get_offset) g_offUiTalentLayout = api.il2cpp_field_get_offset(flg);
            FieldInfo *fml = ArkReflectFindField(kUiTab, "m_talentTextPair", nullptr);
            if (fml && api.il2cpp_field_get_offset) g_offUiTalentList = api.il2cpp_field_get_offset(fml);
            if (!g_origUiUpdateTalent)
            {
                MethodInfo *mut = FindNonGenericMethod(kUiTab, "_UpdateTalent", 6);
                void *fut = mut ? *(void **)mut : nullptr;
                if (fut) g_origUiUpdateTalent = il2cpp::hook::Detour(fut, (void *)DetourUiUpdateTalent);
            }
            Log("[talent] UI天赋面板钩子 = %p (pairUpd=%p fmt=%p active=%p)",
                g_origUiUpdateTalent, (void *)g_mTalentPairUpdate, (void *)g_mFormatRichText, (void *)g_mGoGetActiveSelf);
        }
        if (kUTf) g_mTfSetParent2 = FindNonGenericMethod(kUTf, "SetParent", 2, "Transform");

        Il2CppClass *kBdc = FindClassEx("Torappu.Battle.BattleDataConverter", "Torappu.Battle", "BattleDataConverter");
        if (kBdc) g_mBdcConvertInternal = FindNonGenericMethod(kBdc, "_ConvertInternal", 8);
        g_kAdvCharInst = FindClassEx("Torappu.AdvancedCharacterInst", "Torappu", "AdvancedCharacterInst");
        if (g_kAdvCharInst) g_mAdvCharCtor5 = FindNonGenericMethod(g_kAdvCharInst, ".ctor", 5, "CharQuery");
        g_kCharQuery = FindClassEx("Torappu.CharQuery", "Torappu", "CharQuery");
        if (g_kCharQuery)
        {
            g_mCharQuerySimple = FindNonGenericMethod(g_kCharQuery, "SimpleChar", 1, "String");
            FieldInfo *ftok = ArkReflectFindField(g_kCharQuery, "isToken", nullptr);
            if (ftok && api.il2cpp_field_get_offset)
            {
                const size_t off = api.il2cpp_field_get_offset(ftok);
                if (off >= 0x10) g_offCharQueryIsToken = off - 0x10;
            }
        }
        g_kBcd = FindClassEx("Torappu.Battle.BattleCharacterData", "Torappu.Battle", "BattleCharacterData");

        const ArkClassEntry *ceRc = ArkReflectFindClass("ResourceCollectHandler");
        Il2CppClass *kRc = ceRc ? ceRc->klass : nullptr;
        if (!kRc) kRc = FindClassEx("Torappu.Battle.ResourceCollector.ResourceCollectHandler",
                                    "Torappu.Battle.ResourceCollector", "ResourceCollectHandler");
        if (kRc)
        {
            g_mRcCreateTask = FindNonGenericMethod(kRc, "_CreateTask", 2);
            if (!g_origGatherPlayerData)
            {
                MethodInfo *mgp = FindNonGenericMethod(kRc, "GatherFromPlayerDataList", 1);
                void *fgp = mgp ? *(void **)mgp : nullptr;
                if (fgp) g_origGatherPlayerData = il2cpp::hook::Detour(fgp, (void *)DetourGatherPlayerData);
            }
        }
        Log("[talent] 跨干员句柄 bt=%p type=%p dup=%p charPath=%p resLoad=%p inst1=%p setParent=%p awake=%p bdc=%p kRc=%p gather=%p createTask=%p",
            (void *)g_kBasicTalent, (void *)g_tBasicTalent, (void *)g_mTalentDup,
            (void *)g_mGetCharPath, (void *)g_mResLoad, (void *)g_mObjInst1,
            (void *)g_mTfSetParent2, (void *)g_mBtAwake, (void *)g_mBdcConvertInternal,
            (void *)kRc, g_origGatherPlayerData, (void *)g_mRcCreateTask);

        Il2CppClass *kDeck = FindClassEx("Torappu.Battle.Deck", "Torappu.Battle", "Deck");
        if (kDeck)
        {
            FieldInfo *ftm = ArkReflectFindField(kDeck, "m_tokenMap", nullptr);
            if (ftm && api.il2cpp_field_get_offset) g_offDeckTokenMap = api.il2cpp_field_get_offset(ftm);
            g_mDeckFindCard = FindNonGenericMethod(kDeck, "FindCard", 1);
            g_mDeckOnCardListChanged = FindNonGenericMethod(kDeck, "OnCardListChanged", 1);
            MethodInfo *mSpawnCard = FindNonGenericMethod(kDeck, "SpawnCharacterOrToken", 12);
            if (mSpawnCard)
            {
                g_fnDeckSpawnCard = *(void **)mSpawnCard;
                if (!g_origDeckSpawnCard && g_fnDeckSpawnCard)
                    g_origDeckSpawnCard = il2cpp::hook::Detour(g_fnDeckSpawnCard, (void *)DetourDeckSpawnCard);
            }
            if (!g_origDeckRecycleCard)
            {
                MethodInfo *mRec = FindNonGenericMethod(kDeck, "RecycleCard", 1);
                void *frec = mRec ? *(void **)mRec : nullptr;
                if (frec) g_origDeckRecycleCard = il2cpp::hook::Detour(frec, (void *)DetourDeckRecycleCard);
            }
            if (!g_origSpawnTokenFreely)
            {
                MethodInfo *mSpawnTok = FindNonGenericMethod(kDeck, "SpawnTokenFreely", 11);
                void *fst = mSpawnTok ? *(void **)mSpawnTok : nullptr;
                if (fst) g_origSpawnTokenFreely = il2cpp::hook::Detour(fst, (void *)DetourSpawnTokenFreely);
            }
        }
        const ArkClassEntry *ceTc = ArkReflectFindClass("TokenCard");
        Il2CppClass *kTokCard = ceTc ? ceTc->klass : nullptr;
        if (!kTokCard) kTokCard = FindClassEx("Torappu.Battle.Deck.TokenCard", "Torappu.Battle.Deck", "TokenCard");
        if (kTokCard)
        {
            g_mTokIsMaxDeployed = FindNonGenericMethod(kTokCard, "get_isMaxDeployed", 0);
            g_mCardResetRespawn = FindNonGenericMethod(kTokCard, "ResetRespawnTime", 1);
            g_mTokOnHostSpawned = FindNonGenericMethod(kTokCard, "OnHostSpawned", 0);
            g_mTokOnHostRecycled = FindNonGenericMethod(kTokCard, "OnHostRecycled", 0);
            FieldInfo *fmd = ArkReflectFindField(kTokCard, "m_data", nullptr);
            if (fmd && api.il2cpp_field_get_offset) g_offCardData = api.il2cpp_field_get_offset(fmd);
        }
        Log("[talent] SpawnTokenFreely 钩子 = %p (spawnCardHook=%p recycleHook=%p findCard=%p listChg=%p hostSpw=%p hostRec=%p bodyTf=0x%zx)",
            g_origSpawnTokenFreely, g_origDeckSpawnCard, g_origDeckRecycleCard,
            (void *)g_mDeckFindCard, (void *)g_mDeckOnCardListChanged,
            (void *)g_mTokOnHostSpawned, (void *)g_mTokOnHostRecycled, g_offModeBodyTf);
        if (!g_talentIniLoaded) TalentLoadIni();
    }
    if (!g_origSpawn7)
    {
        g_origSpawn7 = il2cpp::hook::HookMethod("Torappu.Battle.Deck", "SpawnCharacterOrToken", 7, (void *)DetourSpawn7);
        Log("[drag] spawn7 钩子 = %p", g_origSpawn7);
    }
    // ---- 自定义攻击范围：RangeDB / RangeData / SkillData.Duplicate + 3 个战斗钩子
    {
        Il2CppApi &api = ir::Api();
        g_rangeDbCls = FindClassEx("Torappu.RangeDB", "Torappu", "RangeDB");
        if (g_rangeDbCls)
        {
            g_rangeDb = ReadSingleton(g_rangeDbCls);
            FieldInfo *fm = ArkReflectFindField(g_rangeDbCls, "m_dataMap", nullptr);
            if (fm && api.il2cpp_field_get_offset) g_offRangeDataMap = api.il2cpp_field_get_offset(fm);
        }
        g_kRangeData = FindClassEx("Torappu.RangeData", "Torappu", "RangeData");
        if (g_kRangeData)
        {
            g_mRangeCtor = ir::ClassMethod(g_kRangeData, ".ctor", 0);
            g_mRangeOnInit = ir::ClassMethod(g_kRangeData, "OnInit", 0);
            FieldInfo *fid = ArkReflectFindField(g_kRangeData, "id", nullptr);
            FieldInfo *fdir = ArkReflectFindField(g_kRangeData, "direction", nullptr);
            FieldInfo *fgr = ArkReflectFindField(g_kRangeData, "grids", nullptr);
            if (fid && api.il2cpp_field_get_offset) g_offRangeId = api.il2cpp_field_get_offset(fid);
            if (fdir && api.il2cpp_field_get_offset) g_offRangeDir = api.il2cpp_field_get_offset(fdir);
            if (fgr && api.il2cpp_field_get_offset) g_offRangeGrids = api.il2cpp_field_get_offset(fgr);
        }
        Il2CppClass *ksd = FindClassEx("Torappu.SkillData", "Torappu", "SkillData");
        if (ksd)
        {
            g_mSkillDup = ir::ClassMethod(ksd, "Duplicate", 0);
            FieldInfo *fsr = ArkReflectFindField(ksd, "rangeId", nullptr);
            if (fsr && api.il2cpp_field_get_offset) g_offSkillRangeId = api.il2cpp_field_get_offset(fsr);
        }
        if (g_charCls)
        {
            if (!g_origCharDefaultRangeId)
            {
                MethodInfo *m = FindNonGenericMethod(g_charCls, "_GetDefaultRangeId", 1);
                void *fn = m ? *(void **)m : nullptr;
                if (!fn && g_rvaFallback)
                {
                    HMODULE ga = GetModuleHandleA("GameAssembly.dll");
                    if (ga) fn = (void *)((char *)ga + 0xAC7130);
                }
                if (fn) g_origCharDefaultRangeId = il2cpp::hook::Detour(fn, (void *)DetourCharDefaultRangeId);
            }
            if (!g_origCharModeRangeId)
            {
                MethodInfo *m = FindNonGenericMethod(g_charCls, "GetModeRangeId", 2);
                void *fn = m ? *(void **)m : nullptr;
                if (!fn && g_rvaFallback)
                {
                    HMODULE ga = GetModuleHandleA("GameAssembly.dll");
                    if (ga) fn = (void *)((char *)ga + 0xABB890);
                }
                if (fn) g_origCharModeRangeId = il2cpp::hook::Detour(fn, (void *)DetourCharModeRangeId);
            }
            if (!g_origCharAssignSkill)
            {
                MethodInfo *m = FindNonGenericMethod(g_charCls, "_AssignSkill", 3);
                void *fn = m ? *(void **)m : nullptr;
                if (!fn && g_rvaFallback)
                {
                    HMODULE ga = GetModuleHandleA("GameAssembly.dll");
                    if (ga) fn = (void *)((char *)ga + 0xAC5290);
                }
                if (fn) g_origCharAssignSkill = il2cpp::hook::Detour(fn, (void *)DetourCharAssignSkill);
            }
        }
        if (!g_rangeIniLoaded) RangeLoadIni();
        Log("[range] 就绪 db=%p(+0x%zx) rd=%p ctor=%p init=%p dup=%p hooks=%p/%p/%p",
            g_rangeDb, g_offRangeDataMap, (void *)g_kRangeData,
            (void *)g_mRangeCtor, (void *)g_mRangeOnInit, (void *)g_mSkillDup,
            g_origCharDefaultRangeId, g_origCharModeRangeId, g_origCharAssignSkill);
    }
    // ★ 两个 wave hook 已摘除（2026-12-02 大版本更新后）。
    //
    //   症状：日志永远停在 "[wave] LoadGame 命中" 之后没有下文，游戏闪退。
    //   LoadGame 的签名核对过是对的（4 参数 + self），detour 也装上了，
    //   说明崩在「跳回原函数」这一步 —— 新版 prologue 的重定位（栈相对寻址）
    //   在 trampoline 里失效。这类问题要先把新版 prologue 反汇编出来才能修。
    //
    //   波次改写不是核心功能，先摘掉换稳定；换肤/盟约/倍速都不依赖它。
    //   要恢复时把下面两段恢复，并先反汇编 LoadGame 开头确认可重定位。
#if 0
    if (!g_origPreload)
    {
        g_origPreload = il2cpp::hook::HookMethod("Torappu.Battle.BattleController", "_PreLoadGameInternal", 1, (void *)DetourPreLoadGame);
        Log("[wave] 预加载钩子 = %p", g_origPreload);
    }
    if (!g_origLoadGame)
    {
        g_origLoadGame = il2cpp::hook::HookMethod("Torappu.Battle.BattleController", "LoadGame", 4, (void *)DetourLoadGame);
        Log("[wave] LoadGame 钩子 = %p", g_origLoadGame);
    }
#endif

    Log("[deploy] 就绪 BC=%p deck=%p map=%p(+0x%x) lvl=%p(+0x%x) sched=%p(+0x%x)",
        (void *)g_bcCls, (void *)deckCls, (void *)mapCls, (unsigned)g_offMap,
        (void *)g_mGetDeck, (unsigned)g_offLevelData, (void *)g_mEnemyPath, (unsigned)g_offScheduler);
    Log("[deploy] 句柄 spawn7=%p spawn12=%p find=%p skills=%p skillData=%p enemyPath=%p loadAsync=%p",
        (void *)g_mSpawn7, (void *)g_mSpawn12, (void *)g_mFindCardById, (void *)g_mCharTryGet,
        (void *)g_mSkillData, (void *)g_mEnemyPath, (void *)g_mLoadAsync);
}

static void WebRunPendingJob();   // 文件末尾，web 控制台的命令执行入口

static volatile LONG g_advOp = 0;
static volatile LONG g_advState = 0;   // 0=空闲 1=待主线程执行 2=执行中

void ArkDeployTick()
{
    if (!g_charDb && g_charTblCls) g_charDb = ReadSingleton(g_charTblCls);
    {
        static unsigned long s_lastArm = 0;
        static int s_armCnt = 0;
        const unsigned long now = GetTickCount();
        if (g_skinOn && g_skinRuleN > 0 && g_skinApplied == 0 && s_armCnt < 60 && (now - s_lastArm) > 5000)
        {
            s_lastArm = now;
            ++s_armCnt;
            InterlockedExchange(&g_skinWritePasses, 1);
        }
    }
    if (!g_skinIniLoaded) SkinLoadIni();
    if (!g_talentIniLoaded) TalentLoadIni();
    if (!g_rangeIniLoaded) RangeLoadIni();
    if (!g_rangeDb && g_rangeDbCls) g_rangeDb = ReadSingleton(g_rangeDbCls);
    if (RangeEnsureDb() && g_charDb)
    {
        bool needSync = (InterlockedExchange(&g_rangeSyncPending, 0) != 0);
        if (!needSync && g_rangeOn && g_rangeRuleN > 0)
        {
            const LONG rn = g_rangeRuleN;
            for (LONG i = 0; i < rn && i < RANGE_RULE_MAX; ++i)
                if (g_rangeRules[i].charId[0] && !g_rangeRules[i].applied) { needSync = true; break; }
        }
        if (needSync) RangeSyncAll(nullptr);
    }
    if (g_talentRuleN > 0 && g_charDb)
    {
        const LONG rn = g_talentRuleN;
        for (LONG i = 0; i < rn; ++i)
        {
            if (!g_talentRules[i].talentName[0] || !g_talentRules[i].srcName[0] || !g_talentRules[i].targetName[0])
                TalentFillRuleNames(g_talentRules[i]);
        }
    }
    if (InterlockedExchange(&g_skinReloadReq, 0)) { InterlockedExchange(&g_skinIniLoaded, 0); SkinLoadIni(); }
    WebRunPendingJob();
    if (InterlockedExchange(&g_listSkillReq, 0)) DoListSkills();
    if (InterlockedExchange(&g_enemyListReq, 0)) DoLoadEnemies();
}

void ArkDeployPump()
{
    // ★ 这里只做「必须游戏线程」的部分：含 GC 枚举的写回。
    //   网页请求的响应不能依赖这里——pump 只在战斗内跑，主界面会 504。
    if (InterlockedExchange(&g_allCharReq, 0)) DoLoadAllChars();
    // 全角色就绪后导出一次皮肤清单（供检索“折桠”这类名称到底对应什么）
    {
        static volatile LONG s_dumped = 0;
        if (!s_dumped && g_allCharN > 0 && g_skinDb)
        {
            InterlockedExchange(&s_dumped, 1);
            DoDumpSkinIds();
        }
    }
    if (InterlockedExchange(&g_skinListReq, 0)) DoListSkins();
    if (InterlockedExchange(&g_skinApplyReq, 0)) DoSkinApplyPick();
    if (InterlockedExchange(&g_skinClearOneReq, 0))
    {
        if (g_skinChar[0]) SkinClearOne(g_skinChar, true);
    }
    if (InterlockedExchange(&g_skinLatestReq, 0)) DoSkinLatestAll();
    if (InterlockedExchange(&g_rangeDeckSyncReq, 0)) RangeSyncDeckOnMain();
    // ★ 主题补写必须在**这里**、不在 SkinWriteThrough 里面：
    //   那个函数开头就 `if (!g_skinOn || g_skinRuleN <= 0) return 0;`，
    //   没配换肤（或换肤关着）时整段都不执行 —— 主题就永远写不进去。
    AcThemeTick();
    // ★ 局内切换与锁定值同步必须放在这里（pump 顶层，每帧都跑）。
    //   以前放在 SkinWriteThrough 的 1 秒块里，而那个块被
    //   `if (g_skinWritePasses <= 0 && g_acThemePasses <= 0) return 0;` 挡住，
    //   换肤没有写回窗口时整段不执行 —— 请求永远没人消费。
    AcThemeSyncBattleId();
    if (InterlockedExchange(&g_acThemeSwitchReq, 0)) AcThemeApplySwitchNow();
    // 规则皮肤的 portraitId 预解析（战斗内每次推进 8 条）
    // ★ 已停用：批量调 TryGetCharSkin 会抛托管异常把游戏带走。
    //   portraitId 改由 DetourGetSkinId 的既有解析路径顺手填充。
    SkinWriteThrough();          // 写回玩家数据/编队槽（含枚举，游戏线程合法）
    // 规则变过（例如局内改皮肤）→ 用上次的编制重刷一次，准备期立刻跟上
    // ★ 默认只刷小表（slot）；改 ChessSquad.skinData 由 prepSkin 控制（默认关）
    if (g_skinOn && g_skinRuleN > 0 && (LONG)g_acAppliedVer != (LONG)g_skinRuleVer)
    {
        static unsigned long s_lastTry = 0;
        const unsigned long now = GetTickCount();
        if (now - s_lastTry > 1000)
        {
            s_lastTry = now;
            int hs = 0;
            if (g_prepSkin != 0)
                hs = (g_acModel && g_acSlots) ? SkinPatchSlotsViaModel(g_acModel, g_acSlots)
                                              : SkinWriteThroughAcSlots();
            else
                hs = SkinWriteThroughAcSlots();    // 只改 slot（不动 squad.skinData）
            InterlockedExchange(&g_acAppliedVer, (LONG)g_skinRuleVer);
            Log("[skin] 准备期刷新（版本 %d，squad=%d，prepSkin=%d）", (int)g_skinRuleVer, hs, (int)g_prepSkin);
        }
    }
    // ★ 准备期棋盘读的是 ChessSquad.skinData，生成棋子时并不会重新查规则，
    //   所以规则一变就必须主动刷一次（这正是 CreateDummy3 直改没效果的原因）。
    //   只在版本变化后做一次，之后同版本不再枚举，不会持续卡顿。
    if (g_skinOn && g_skinRuleN > 0 && (LONG)g_acAppliedVer != (LONG)g_skinRuleVer)
    {
        static unsigned long s_lastTry = 0;
        const unsigned long now = GetTickCount();
        if (now - s_lastTry > 2000)
        {
            s_lastTry = now;
            static int s_tries = 0;
            const int a = 0;   // ChessSquad 改由 GetChessSquad 按 slot 直取，不再枚举
            const int b = SkinWriteThroughAcSlots();
            const int c = SkinWriteThroughAcCards();
            if (a + b + c > 0)
            {
                s_tries = 0;
                // 命中才记版本：说明这次的 data 真的改到了
                InterlockedExchange(&g_acAppliedVer, (LONG)g_skinRuleVer);
                Log("[skin] 准备期数据刷新 squad=%d slots=%d cards=%d（版本 %d）", a, b, c, (int)g_skinRuleVer);
            }
            else if (++s_tries >= 10)
            {
                s_tries = 0;
                InterlockedExchange(&g_acAppliedVer, (LONG)g_skinRuleVer);
                Log("[skin] 准备期数据刷新：连续 10 次没命中，放弃本轮（下次进准备期再试）");
            }
        }
    }

    // ★ 已知可行的做法（交接手册 11.6）：ChessSquad 不在任何容器里，
    //   只能 GC 活体枚举全部实例，改 skinData(+0x48)。棋子重建时按 chessId 回查它。
    //   ★ 改成事件触发：改规则 / 棋盘重建过棋子时才刷，1 秒合并一次，平时完全不枚举。
    // ★ 2026-12-02：GC 活体枚举在本版本会抛异常（ArkGcEnumObjects 已硬停用，返回 -5），
    //   这条路走不通了；改由 GetChessSquad / _GetChessSquadConfig 钩子按返回值就地改写。
    //   保留 g_prepSkin>=3 作为「有人把枚举修好后」的开关。
    if (g_skinOn && g_skinRuleN > 0 && g_prepSkin >= 3)
    {
        const bool rulesChanged = ((LONG)g_acAppliedVer != (LONG)g_skinRuleVer);
        const bool piecesRebuilt = (InterlockedCompareExchange(&g_acPiecesDirty, 0, 0) != 0);
        if (rulesChanged || piecesRebuilt)
        {
            static unsigned long s_lastSquad = 0;
            const unsigned long nowSq = GetTickCount();
            if (nowSq - s_lastSquad > 1000)
            {
                s_lastSquad = nowSq;
                InterlockedExchange(&g_acPiecesDirty, 0);
                const int n = SkinWriteThroughChessSquad();
                InterlockedExchange(&g_acAppliedVer, (LONG)g_skinRuleVer);
                Log("[skin] 准备期 ChessSquad 刷新 %d 处（触发：%s）", n, rulesChanged ? "规则变化" : "棋子重建");
            }
        }
    }

    // 离开战斗时清理临时恢复指针与合并状态，避免跨场悬空指针
    if (!ArkBattleLive())
    {
        g_restoreCard = nullptr;
        g_srcTalents = nullptr;
        g_talentMergeActive = 0;
    }

    if (InterlockedExchange(&g_scanReq, 0)) DoScan();
    if (InterlockedExchange(&g_bbLoadReq, 0)) DoLoadBlackboard();
    if (InterlockedExchange(&g_addKeyReq, 0)) DoAddKey();
    if (InterlockedExchange(&g_bbWriteReq, 0)) DoWriteBlackboard();
    if (InterlockedExchange(&g_swapReq, 0)) DoSwapSpawn();
    if (InterlockedExchange(&g_acBondSetReq, 0)) { ArkGuardSetAction("pump.acbondset"); DoAcBondSet(true); }

    if (InterlockedCompareExchange(&g_advState, 2, 1) == 1)
    {
        const LONG op = g_advOp;
        if (op == 1)
        {
            DoScan();
            if (g_lastN > 0 && (!g_targetUid || !g_req.charId[0]))
            {
                snprintf(g_req.charId, sizeof(g_req.charId), "%s", g_last[0].id);
                g_req.skill = g_last[0].skill;
                g_targetUid = g_last[0].uid;
                g_descSel = 0;
                g_bbN = 0;
            }
            if (g_req.charId[0]) DoListSkills();
        }
        else if (op == 2) DoListSkills();
        else if (op == 3) DoLoadBlackboard();
        else if (op == 4) DoAddKey();
        else if (op == 5) DoWriteBlackboard();
        InterlockedExchange(&g_advState, 0);
    }
    // 重放：每 400ms 复现一条
    if (g_replayActive)
    {
        const unsigned long now = GetTickCount();
        if (now - g_replayLast > 400)
        {
            g_replayLast = now;
            const LONG i = g_replayIdx;
            if (i >= g_recN) { g_replayActive = 0; Log("[replay] 重放结束（%d 条）", (int)g_recN); }
            else
            {
                snprintf(g_req.charId, sizeof(g_req.charId), "%s", g_rec[i].id);
                g_req.skill = g_rec[i].skill;
                g_req.row = g_rec[i].row;
                g_req.col = g_rec[i].col;
                g_req.dir = g_rec[i].dir;
                Log("[replay] 执行 #%d %s (技%d) (%d,%d) dir=%d", (int)(i + 1), g_rec[i].id,
                    g_rec[i].skill, g_rec[i].row, g_rec[i].col, g_rec[i].dir);
                DoSwapSpawn();
                g_replayIdx = i + 1;
            }
        }
    }
    if (InterlockedExchange(&g_replayReq, 0))
    {
        if (g_recN > 0) { g_replayActive = 1; g_replayIdx = 0; g_replayLast = GetTickCount() - 1000; Log("[replay] 开始重放 %d 条", (int)g_recN); }
        else Log("[replay] 没有可重放的记录");
    }
    if (g_restoreCard && GetTickCount() >= g_restoreDue)
    {
        if (ArkBattleLive() && AcObjReadable(g_restoreCard))
        {
            memcpy((char *)g_restoreCard + 0x20, &g_restoreData, sizeof(void *));
            memcpy((char *)g_restoreCard + 0x28, &g_restoreShow, sizeof(void *));
            Log("[drag] 已延迟还原卡数据");
        }
        g_restoreCard = nullptr;
    }
    if (InterlockedExchange(&g_descResolveReq, 0)) DoResolveDesc();
    if (InterlockedExchange(&g_descWriteReq, 0)) DoWriteDesc();
    if (InterlockedExchange(&g_descReq, 0)) DoEditDescriptions();
    if (InterlockedExchange(&g_probeReq, 0)) DoEnemyProbe();
    if (InterlockedExchange(&g_enemySpawnReq, 0)) DoEnemySpawnStep();
    DoEnemySpawnPoll();

    if (g_pickMode)
    {
        static int s_prev = 0;
        static unsigned long s_arm = 0;
        if (!s_arm) s_arm = GetTickCount();
        const int down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? 1 : 0;
        if (down && !s_prev && (GetTickCount() - s_arm) > 350) InterlockedExchange(&g_pickReq, 1);
        s_prev = down;
    }
    if (InterlockedExchange(&g_pickReq, 0)) DoPickTile();
}

void ArkPanelDeploy()
{
    // ── 顶部：一行开关
    bool zc = g_zeroCost != 0, inf = g_infinite != 0, wv = g_waveOn != 0, dg = g_dragOn != 0;
    if (ImGui::Checkbox("全部0费", &zc)) InterlockedExchange(&g_zeroCost, zc ? 1 : 0);
    ImGui::SameLine();
    if (ImGui::Checkbox("无限卡牌", &inf)) InterlockedExchange(&g_infinite, inf ? 1 : 0);
    ImGui::SameLine();
    if (ImGui::Checkbox("替换出怪", &wv)) InterlockedExchange(&g_waveOn, wv ? 1 : 0);
    ImGui::SameLine();
    if (ImGui::Checkbox("拖放换技能", &dg)) InterlockedExchange(&g_dragOn, dg ? 1 : 0);

    ImGui::Separator();
    ImGui::TextDisabled("%s", g_msg);
    ImGui::Separator();

    // ── 卡组
    if (ImGui::Button("扫描卡组", ImVec2(110, 0)))
    {
        InterlockedExchange(&g_scanReq, 1);
        ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "deploy.scan");
        snprintf(g_msg, sizeof(g_msg), "扫描中…");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("点卡片选中，然后拖它上场");

    if (g_lastN > 0)
    {
        ImGui::BeginChild("##cards", ImVec2(0, 74), true);
        for (LONG i = 0; i < g_lastN; ++i)
        {
            ImGui::PushID((int)(i + 100));
            const bool sel = (g_last[i].uid == g_targetUid);
            char lb[128];
            snprintf(lb, sizeof(lb), "%s%s", sel ? "▶ " : "",
                     g_last[i].name[0] ? g_last[i].name : g_last[i].id);
            if (ImGui::Selectable(lb, sel, 0, ImVec2(120, 0)))
            {
                snprintf(g_req.charId, sizeof(g_req.charId), "%s", g_last[i].id);
                g_req.skill = g_last[i].skill;
                g_targetUid = g_last[i].uid;
            }
            ImGui::PopID();
            if ((i % 5) != 4) ImGui::SameLine();
        }
        ImGui::EndChild();
    }

    // ── 技能
    ImGui::SetNextItemWidth(90);
    ImGui::InputInt("技能序号", &g_req.skill);
    ImGui::SameLine();
    if (ImGui::Button("列出技能")) InterlockedExchange(&g_listSkillReq, 1);
    if (g_skillCount > 0)
    {
        ImGui::SetNextItemWidth(220);
        int cur = (g_req.skill >= 0 && g_req.skill < (int)g_skillCount) ? g_req.skill : 0;
        const char *items[10];
        for (int i = 0; i < (int)g_skillCount && i < 10; ++i) items[i] = g_skillNames[i];
        if (ImGui::Combo("技能名", &cur, items, (int)g_skillCount)) g_req.skill = cur;
    }

    ImGui::Separator();
    // ── 描述自由编辑（选目标 → 读取 → 编辑 → 写回）
    {
        // 天赋数量按当前选中卡片的实际数量生成（最多 4 项）
        int tCount = 0;
        for (LONG ci = 0; ci < g_lastN; ++ci)
            if (g_last[ci].uid == g_targetUid) { tCount = g_last[ci].talents; break; }
        if (tCount < 0) tCount = 0;
        if (tCount > 4) tCount = 4;
        static char s_items[5][16];
        static const char *s_itemsP[5];
        snprintf(s_items[0], 16, "当前技能");
        s_itemsP[0] = s_items[0];
        for (int ti = 0; ti < tCount; ++ti)
        {
            snprintf(s_items[ti + 1], 16, "天赋%d", ti + 1);
            s_itemsP[ti + 1] = s_items[ti + 1];
        }
        ImGui::SetNextItemWidth(110);
        int sel = g_descSel;
        if (sel < 0) sel = 0;
        if (sel > tCount) sel = tCount;
        if (ImGui::Combo("编辑对象", &sel, s_itemsP, tCount + 1))
        {
            g_descSel = sel;
            g_bbN = 0;                       // 换目标就清空，技能/天赋互不串
        }
        ImGui::SameLine();
        if (ImGui::Button("读取数值"))
        {
            InterlockedExchange(&g_bbLoadReq, 1);
            ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "deploy.bbload");
        }
        ImGui::SameLine();
        if (ImGui::Button("写回数值"))
        {
            InterlockedExchange(&g_bbWriteReq, 1);
            ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "deploy.bbwrite");
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_bbStatus[0] ? g_bbStatus : "未写入");

        // 回复方式 / 触发方式（跟着写回一起生效；SpType: 1=自动 2=攻击 4=受击）
        ImGui::SetNextItemWidth(130);
        const char *spTypes[] = { "自动回复", "攻击回复", "受击回复" };
        int spSel = (g_spType == 2) ? 1 : ((g_spType == 4 || g_spType == 3) ? 2 : 0);
        if (ImGui::Combo("回复方式", &spSel, spTypes, 3))
            g_spType = (spSel == 1) ? 2 : ((spSel == 2) ? 4 : 1);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(110);
        const char *skTypes[] = { "被动", "手动触发", "自动触发" };
        int skSel = g_skillType;
        if (skSel < 0 || skSel > 2) skSel = 1;
        if (ImGui::Combo("触发方式", &skSel, skTypes, 3)) g_skillType = skSel;
        ImGui::SetNextItemWidth(90);
        ImGui::InputInt("初始技力", &g_initSp);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        ImGui::InputInt("所需技力", &g_spCost);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        ImGui::InputFloat("每秒回复", &g_spRegen, 0.0f, 0.0f, "%.2f");
        ImGui::SameLine();
        ImGui::TextDisabled("写回生效");

        for (int i = 0; i < (int)g_bbN; ++i)
        {
            ImGui::PushID(7000 + i);
            ImGui::SetNextItemWidth(150);
            if (ImGui::InputFloat(g_bbKey[i], &g_bbVal[i], 0.0f, 0.0f, "%.4f"))
                ;  // 改动只存在本地，点写回才生效
            ImGui::PopID();
            if ((i % 2) == 0) ImGui::SameLine();
        }
        if (g_bbN > 0) ImGui::NewLine();
    }

    ImGui::Separator();
    // ── 天赋复制
    bool ct = g_copyTalent != 0;
    if (ImGui::Checkbox("复制天赋", &ct)) InterlockedExchange(&g_copyTalent, ct ? 1 : 0);
    if (g_lastN > 0)
    {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(180);
        static char s_buf[32][96];
        const char *items[32];
        for (LONG i = 0; i < g_lastN && i < 32; ++i)
        {
            snprintf(s_buf[i], 96, "%s", g_last[i].name[0] ? g_last[i].name : g_last[i].id);
            items[i] = s_buf[i];
        }
        int sel = (g_talentSel >= 0 && g_talentSel < (int)g_lastN) ? g_talentSel : 0;
        if (ImGui::Combo("天赋来源", &sel, items, (int)g_lastN))
        {
            g_talentSel = sel;
            snprintf(g_talentSrc, sizeof(g_talentSrc), "%s", g_last[sel].id);
        }
    }
    ImGui::SameLine();
    ImGui::TextDisabled("从本局卡组选");

    ImGui::Separator();
    // ── 敌人
    if (ImGui::Button("载入敌人图鉴", ImVec2(130, 0)))
    {
        InterlockedExchange(&g_enemyListReq, 1);
        snprintf(g_msg, sizeof(g_msg), "载入图鉴中…");
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150);
    ImGui::InputTextWithHint("##eflt", "中文搜索", g_enemyFilter, sizeof(g_enemyFilter));
    ImGui::SameLine();
    ImGui::Checkbox("只看本关", &g_stageOnly);
    ImGui::SameLine();
    ImGui::TextDisabled("共 %d", (int)g_enemyCount);

    ImGui::SetNextItemWidth(240);
    ImGui::InputText("目标敌人", g_enemyKey, sizeof(g_enemyKey));

    if (g_enemyCount > 0)
    {
        ImGui::BeginChild("##enemies", ImVec2(0, 96), true);
        int shown = 0;
        for (LONG i = 0; i < g_enemyCount && shown < 300; ++i)
        {
            if (g_stageOnly && !g_enemies[i].inStage) continue;
            if (g_enemyFilter[0] && !strstr(g_enemies[i].name, g_enemyFilter) &&
                !strstr(g_enemies[i].key, g_enemyFilter)) continue;
            ImGui::PushID((int)(i + 900));
            if (ImGui::Selectable(g_enemies[i].name, false, 0, ImVec2(110, 0)))
                snprintf(g_enemyKey, sizeof(g_enemyKey), "%s", g_enemies[i].key);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", g_enemies[i].key);
            ImGui::PopID();
            if ((shown % 6) != 5) ImGui::SameLine();
            ++shown;
        }
        ImGui::EndChild();
    }

    ImGui::Separator();
    // ── 本地换肤（只改本机显示，不动账号数据）
    {
        bool so = g_skinOn != 0;
        if (ImGui::Checkbox("启用换肤", &so))
        {
            InterlockedExchange(&g_skinOn, so ? 1 : 0);
            SkinSaveIni();          // 开关写进 [opts]，热重载后不会自己关掉
        }
        ImGui::SameLine();
        if (ImGui::Button("重读配置")) InterlockedExchange(&g_skinReloadReq, 1);
        ImGui::SameLine();
        ImGui::TextDisabled("%d 条规则 · %s", (int)g_skinRuleN,
                            g_skinStatus[0] ? g_skinStatus : "未载入");

        if (g_lastN > 0)
        {
            ImGui::SetNextItemWidth(180);
            static char s_cbuf[32][96];
            const char *citems[32];
            int cur = 0;
            for (LONG i = 0; i < g_lastN && i < 32; ++i)
            {
                snprintf(s_cbuf[i], 96, "%s", g_last[i].name[0] ? g_last[i].name : g_last[i].id);
                citems[i] = s_cbuf[i];
                if (strcmp(g_last[i].id, g_skinChar) == 0) cur = (int)i;
            }
            if (ImGui::Combo("本局角色", &cur, citems, (int)g_lastN))
            {
                snprintf(g_skinChar, sizeof(g_skinChar), "%s", g_last[cur].id);
                g_skinPick = 0;
                InterlockedExchange(&g_skinListReq, 1);
            }
            ImGui::SameLine();
            if (ImGui::Button("列出皮肤")) InterlockedExchange(&g_skinListReq, 1);
        }

        // 全部角色（局外换肤用，跟编队无关）
        if (ImGui::Button("一键：全角色 → 最新皮肤"))
        {
            InterlockedExchange(&g_skinLatestReq, 1);
            snprintf(g_skinStatus, sizeof(g_skinStatus), "生成中…（看日志，要几秒）");
        }
        ImGui::SameLine();
        if (ImGui::Button("导出当前表 → skin.ini")) SkinSaveIni();
        ImGui::SameLine();
        ImGui::TextDisabled("读 skins.cfg / skin.ini");

        ImGui::TextDisabled("当前角色：%s", g_skinChar[0] ? g_skinChar : "(未选)");
        if (g_skinIdsN > 0)
        {
            ImGui::SetNextItemWidth(320);
            int pick = g_skinPick;
            if (pick < 0 || pick >= (int)g_skinIdsN) pick = 0;
            const char *sitems[64];
            for (int i = 0; i < (int)g_skinIdsN && i < 64; ++i) sitems[i] = g_skinNames[i];
            if (ImGui::Combo("皮肤", &pick, sitems, (int)g_skinIdsN))
                g_skinPick = pick;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", g_skinIds[pick]);
            ImGui::SameLine();
            if (ImGui::Button("设为该角色皮肤")) InterlockedExchange(&g_skinApplyReq, 1);
        }
        // 清除单个角色的换肤设置（只删这一条，其它角色不动）
        if (g_skinChar[0])
        {
            ImGui::SameLine();
            if (ImGui::Button("清除该角色换肤")) InterlockedExchange(&g_skinClearOneReq, 1);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("删除 %s 的换肤规则并还原成原皮肤", g_skinChar);
        }
        ImGui::TextDisabled("局外立即生效；局内下次进关");
    }

    // ---------------- 战斗作弊（全局，对场上所有角色生效）----------------
    ImGui::Separator();
    ImGui::TextUnformatted("战斗");
    ImGui::Checkbox("干员无敌", (bool *)&g_cheat.invincible);
    ImGui::SameLine();
    ImGui::Checkbox("无限技力", (bool *)&g_cheat.infiniteSp);
    ImGui::PushItemWidth(170);
    ImGui::SliderFloat("攻击倍率", &g_cheat.atkMul, 0.1f, 10.0f, "%.2fx");
    ImGui::SliderFloat("防御倍率", &g_cheat.defMul, 0.1f, 10.0f, "%.2fx");
    ImGui::SliderFloat("战斗倍速", &g_cheat.speed, 0.1f, 10.0f, "%.2fx");
    ImGui::InputFloat("自定义攻击", &g_cheat.atkMul, 0.1f, 1.0f, "%.3f");
    ImGui::InputFloat("自定义防御", &g_cheat.defMul, 0.1f, 1.0f, "%.3f");
    ImGui::InputFloat("自定义倍速", &g_cheat.speed, 0.1f, 1.0f, "%.3f");
    // ★ 2026-12-03：倍速的唯一实现搬到了 battle_tools（g_speed + 战斗内门禁）。
    //   面板上这两个控件改成「镜像」：改动即写进 battle_tools，和网页端同一份状态，
    //   不再各存一份导致「网页拖了没反应 / 面板关了不生效」。
    {
        static float s_lastPanelSpeed = 1.0f;
        if (fabsf(g_cheat.speed - s_lastPanelSpeed) > 0.0005f)
        {
            s_lastPanelSpeed = g_cheat.speed;
            ArkBattleSet("speed", g_cheat.speed);
            ArkBattleSet("speedOn", (g_cheat.speed > 1.001f || g_cheat.speed < 0.999f) ? 1.0f : 0.0f);
        }
    }
    ImGui::InputFloat("法抗覆盖(-1=不改)", &g_cheat.resAdd, 1.0f, 10.0f, "%.1f");
    ImGui::PopItemWidth();
    if (ImGui::Button("杀戮光环（敌人立即死亡）")) InterlockedExchange(&g_killAuraReq, 1);
    ImGui::SameLine();
    if (ImGui::Button("立即胜利")) InterlockedExchange(&g_instantWinReq, 1);
    ImGui::TextDisabled("倍速已生效，其余项见日志");
}

// ================================================================ web 控制台接口
// 网页端跑在独立线程上，绝对不碰托管堆：命令只置标志位，结果由 Tick 序列化好再给它。
// 需要返回数据的查询走「请求 → Tick 执行 → 服务器忙等」的小握手。
enum { WEBJOB_NONE = 0, WEBJOB_SKINS = 1, WEBJOB_SKILLS = 2, WEBJOB_CHARS = 3, WEBJOB_CHAR_TALENTS = 4, WEBJOB_FILL_TALENT_RULE = 5, WEBJOB_RANGE_GET = 6, WEBJOB_RANGE_SYNC = 7 };
static volatile LONG g_webJobKind = 0;
static volatile LONG g_webJobState = 0;      // 1=待执行 2=执行中 0=空闲
static char g_webJobArg[64] = { 0 };
static char g_webJobOut[65536] = { 0 };
static CRITICAL_SECTION g_webJobCs;
static volatile LONG g_webJobCsState = 0;    // 0=未初始化 1=初始化中 2=就绪

static void EnsureWebJobCs()
{
    if (InterlockedCompareExchange(&g_webJobCsState, 2, 2) == 2) return;
    if (InterlockedCompareExchange(&g_webJobCsState, 1, 0) == 0)
    {
        InitializeCriticalSection(&g_webJobCs);
        InterlockedExchange(&g_webJobCsState, 2);
    }
    else
    {
        while (InterlockedCompareExchange(&g_webJobCsState, 2, 2) != 2) Sleep(0);
    }
}

static volatile LONG g_webSkinSetReq = 0;
static volatile LONG g_webSkinClearOneReq = 0;   // 清除单个角色
static char g_webSkinChar[48] = { 0 };
static char g_webSkinId[96] = { 0 };
static volatile LONG g_webSkinLatestReq = 0;
static volatile LONG g_webSkinOnReq = -1;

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
    n += snprintf(out + n, cap - n, "],\"enemies\":%d,\"themeOn\":%d}",
                  (int)g_enemyCount, ArkThemeOnGet() ? 1 : 0);
    return n;
}

int ArkWebEnemiesJson(char *out, int cap, const char *q)
{
    if (!out || cap < 256) return 0;
    int n = snprintf(out, cap, "{\"total\":%d,\"list\":[", (int)g_enemyCount);
    int shown = 0;
    for (LONG i = 0; i < g_enemyCount && shown < ENEMY_MAX && n < cap - 300; ++i)
    {
        if (q && q[0] && !strstr(g_enemies[i].name, q) && !strstr(g_enemies[i].key, q)) continue;
        char nm[96], kk[96];
        JsonEsc(nm, sizeof(nm), g_enemies[i].name);
        JsonEsc(kk, sizeof(kk), g_enemies[i].key);
        n += snprintf(out + n, cap - n, "%s{\"name\":\"%s\",\"key\":\"%s\",\"in\":%d}",
                      shown ? "," : "", nm, kk, g_enemies[i].inStage);
        ++shown;
    }
    n += snprintf(out + n, cap - n, "],\"rangeOn\":%d,\"rangeRules\":[", g_rangeOn ? 1 : 0);
    for (LONG i = 0; i < g_rangeRuleN && i < RANGE_RULE_MAX && n < cap - 400; ++i)
    {
        const CustomRangeRule &rr = g_rangeRules[i];
        if (!rr.charId[0]) continue;
        char cnm[128] = { 0 };
        if (!rr.charName[0]) CharNameFromCache(rr.charId, cnm, sizeof(cnm));
        char cidEsc[96], cnmEsc[128], mskEsc[80];
        JsonEsc(cidEsc, sizeof(cidEsc), rr.charId);
        JsonEsc(cnmEsc, sizeof(cnmEsc), rr.charName[0] ? rr.charName : (cnm[0] ? cnm : rr.charId));
        JsonEsc(mskEsc, sizeof(mskEsc), rr.maskHex);
        n += snprintf(out + n, cap - n,
            "%s{\"char\":\"%s\",\"name\":\"%s\",\"overrideSkill\":%d,\"count\":%d,\"mask\":\"%s\"}",
            i ? "," : "", cidEsc, cnmEsc, rr.overrideSkill ? 1 : 0, rr.gridCount, mskEsc);
    }
    n += snprintf(out + n, cap - n, "]}");
    return n;
}

int ArkWebTailLog(char *out, int cap, int lines)
{
    if (!out || cap < 64) return 0;
    out[0] = 0;
    wchar_t path[MAX_PATH];
    if (!ArkPathW(path, MAX_PATH, MOD_LOG_FILE)) return 0;
    FILE *f = _wfopen(path, L"rb");
    if (!f) { snprintf(out, cap, "(读不到 arktools.log)"); return (int)strlen(out); }
    _fseeki64(f, 0, SEEK_END);
    const long long sz = _ftelli64(f);
    const long long want = 64 * 1024;
    const long long from = sz > want ? sz - want : 0;
    _fseeki64(f, from, SEEK_SET);
    char *buf = (char *)malloc((size_t)(sz - from) + 1);
    if (!buf) { fclose(f); snprintf(out, cap, "(内存不足)"); return (int)strlen(out); }
    const size_t rd = fread(buf, 1, (size_t)(sz - from), f);
    buf[rd] = 0;
    fclose(f);
    // 取最后 lines 行
    int count = 0;
    char *p = buf + rd;
    while (p > buf && count <= lines) { --p; if (*p == '\n') ++count; }
    if (p > buf) ++p;
    char esc[4000];
    JsonEsc(esc, sizeof(esc), p);
    snprintf(out, cap, "{\"log\":\"%s\"}", esc);
    free(buf);
    return (int)strlen(out);
}

void ArkWebCmdScan()
{
    InterlockedExchange(&g_scanReq, 1);
    ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "web.scan");
}

void ArkWebCmdLoadEnemies() { InterlockedExchange(&g_enemyListReq, 1); }

void ArkWebCmdDeploy(const char *charId, int skill, int row, int col, int dir)
{
    if (!charId || !charId[0]) return;
    snprintf(g_req.charId, sizeof(g_req.charId), "%s", charId);
    g_req.skill = skill;
    g_req.row = row;
    g_req.col = col;
    g_req.dir = dir;
    InterlockedExchange(&g_swapReq, 1);
    ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "web.deploy");
}

void ArkWebCmdSpawn(const char *enemyKey, int row, int col)
{
    if (!enemyKey || !enemyKey[0]) return;
    g_req.row = row;
    g_req.col = col;
    snprintf(g_enemyKey, sizeof(g_enemyKey), "%s", enemyKey);
    InterlockedExchange(&g_enemySpawnReq, 1);
    ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "web.spawn");
}

void ArkWebCmdSetSkin(const char *charId, const char *skinId)
{
    if (!charId || !skinId) return;
    snprintf(g_webSkinChar, sizeof(g_webSkinChar), "%s", charId);
    snprintf(g_webSkinId, sizeof(g_webSkinId), "%s", skinId);
    InterlockedExchange(&g_webSkinSetReq, 1);
}

// 清除单个角色的换肤设置（只删这一条规则，其它角色不动）
void ArkWebCmdSkinClearOne(const char *charId)
{
    if (!charId || !charId[0]) return;
    snprintf(g_webSkinChar, sizeof(g_webSkinChar), "%s", charId);
    InterlockedExchange(&g_webSkinClearOneReq, 1);
}

void ArkWebCmdSkinLatestAll() { InterlockedExchange(&g_webSkinLatestReq, 1); }

// 卫戍：自定义金币 / 无限刷新
// 清空换肤配置：删掉所有规则、关开关、把 skin.ini 写成空表
void ArkWebCmdSkinClear()
{
    SkinSnapRestoreAll();                       // 先把已改的皮肤还原
    InterlockedExchange(&g_skinRuleN, 0);
    InterlockedExchange(&g_skinOn, 0);
    SkinHashRebuild();
    InterlockedIncrement(&g_skinRuleVer);          // 版本变化 → 允许重新套用
    InterlockedExchange(&g_acAppliedVer, -1);
    InterlockedExchange(&g_skinClearAllowed, 1);   // 只有这里允许写空表
    SkinSaveIni();
    snprintf(g_skinStatus, sizeof(g_skinStatus), "配置已清空（0 条规则）");
    Log("[skin] 配置已清空：规则 0 条，开关=0，skin.ini 已重写");
}
void ArkWebCmdSkinOn(int on) { InterlockedExchange(&g_webSkinOnReq, on ? 1 : 0); }

int ArkWebQuery(int kind, const char *arg, char *out, int cap, int timeoutMs)
{
    if (!out || cap <= 0) return 0;
    out[0] = 0;

    // 快速直读路径：全图鉴干员清单已缓存完毕时直接序列化，不经过 Worker 握手、绝不与 /api/skins 等并发互踩
    if (kind == WEBJOB_CHARS)
    {
        const LONG n = InterlockedCompareExchange(&g_allCharN, 0, 0);
        if (n > 0 && g_allCharName[0][0])
        {
            int o = snprintf(out, (size_t)cap, "{\"kind\":\"chars\",\"list\":[");
            for (LONG i = 0; i < n && i < SKIN_ALL_MAX && o < cap - 300; ++i)
            {
                char id[96], name[128];
                JsonEsc(id, sizeof(id), g_allCharId[i]);
                JsonEsc(name, sizeof(name), g_allCharName[i][0] ? g_allCharName[i] : g_allCharId[i]);
                o += snprintf(out + o, (size_t)(cap - o), "%s{\"id\":\"%s\",\"name\":\"%s\"}",
                              i ? "," : "", id, name);
            }
            o += snprintf(out + o, (size_t)(cap - o), "]}");
            return o;
        }
    }

    EnsureWebJobCs();
    EnterCriticalSection(&g_webJobCs);
    // 若上一笔请求超时尚未释放，先等 Worker 归零再覆盖，避免污染结果缓冲区
    const DWORD waitFree = GetTickCount() + 1500;
    while (InterlockedCompareExchange(&g_webJobState, 0, 0) != 0)
    {
        if ((long)(GetTickCount() - waitFree) >= 0) break;
        Sleep(5);
    }
    snprintf(g_webJobArg, sizeof(g_webJobArg), "%s", arg ? arg : "");
    InterlockedExchange(&g_webJobKind, kind);
    InterlockedExchange(&g_webJobState, 1);
    const DWORD until = GetTickCount() + (DWORD)(timeoutMs > 0 ? timeoutMs : 1500);
    bool ok = true;
    while (InterlockedCompareExchange(&g_webJobState, 0, 0) != 0)
    {
        if ((long)(GetTickCount() - until) >= 0) { ok = false; break; }
        Sleep(5);
    }
    int len = 0;
    if (ok)
    {
        snprintf(out, (size_t)cap, "%s", g_webJobOut);
        len = (int)strlen(out);
    }
    LeaveCriticalSection(&g_webJobCs);
    return len;
}

// Tick 里执行：一切都是托管调用，必须在 Worker 线程
static void WebRunPendingJob()
{
    if (g_webSkinOnReq >= 0)
    {
        const LONG v = InterlockedExchange(&g_webSkinOnReq, -1);
        if (v >= 0) { InterlockedExchange(&g_skinOn, v); SkinSaveIni(); }
    }
    if (InterlockedExchange(&g_webSkinSetReq, 0))
    {
        SkinSetRule(g_webSkinChar, g_webSkinId, true);
        Log("[web] 换肤规则 %s -> %s", g_webSkinChar, g_webSkinId);
    }
    if (InterlockedExchange(&g_webSkinClearOneReq, 0))
    {
        const bool ok = SkinClearOne(g_webSkinChar, true);
        Log("[web] 清除单角色换肤 %s -> %s", g_webSkinChar, ok ? "已清除" : "无此规则");
    }
    if (InterlockedExchange(&g_webSkinLatestReq, 0)) { ArkGuardSetAction("job.latest"); DoSkinLatestAll(); }
    // 主题表缓存：网页点开「卫戍主题」时置请求位；
    // 自动补只在「最近 60 秒内真的调过 GetChessSquad / _GetChessSquadConfig」时做，
    // 因为 AutoChessDataCenter.get_instanceOrNull 在非卫戍状态会抛托管异常。
    {
        const LONG lastSq = (LONG)InterlockedCompareExchange(&g_acSquadTick, 0, 0);
        const bool inAutoChess = lastSq != 0 && ((LONG)GetTickCount() - lastSq) < 60000;
        const bool want = InterlockedExchange(&g_acThemeRefreshReq, 0) != 0;
        // 在卫戍里每 5 秒重读一次真实主题表（以前只在缓存为空时读，
        // 结果页面永远显示磁盘旧表，可能给出本版本不存在的主题 → 写进去就崩）
        if (want)
        {
            static unsigned long s_lastTheme = 0;
            const unsigned long nowTh = GetTickCount();
            if (want || nowTh - s_lastTheme > 5000)
            {
                s_lastTheme = nowTh;
                ArkGuardSetAction("job.acthemes");
                AcThemeCollect();
            }
        }
    }
    if (InterlockedExchange(&g_acUnlockReq, 0)) { ArkGuardSetAction("job.acunlock"); DoAcUnlock(); }
    // ★ 2026-12-03：ApplyBattleSpeed() 已停用。它直接写 UnityEngine.Time.timeScale（全局），
    //   是「倍速泄漏到非战斗场景」的根源。倍速统一由 battle_tools 的 ApplyTimeScale 处理。
    // ApplyBattleSpeed();
    if (InterlockedExchange(&g_killAuraReq, 0)) ArkBattleKillAura();
    if (InterlockedExchange(&g_instantWinReq, 0)) ArkBattleInstantWin();
    if (InterlockedExchange(&g_instantWinReq, 0)) Log("[cheat] 立即胜利：待接入（需要结算入口）");
    if (InterlockedExchange(&g_acSelectReq, 0)) { ArkGuardSetAction("job.acselect"); DoAcSelect(); }
    if (InterlockedExchange(&g_acBondListReq, 0)) { ArkGuardSetAction("job.acbondlist"); DoAcBondList(); }
    if (InterlockedCompareExchange(&g_acBondSetReq, 0, 0) != 0)
    {
        // 战斗内由游戏主线程 ArkDeployPump 执行（安全调用 ReqAddBondStackCount）；
        // 非战斗、清除覆写或超过 250ms 未被主线程消费时，由 Worker 兜底执行，避免请求挂起。
        const DWORD age = GetTickCount() - (DWORD)InterlockedCompareExchange(&g_acBondSetTick, 0, 0);
        if (!ArkBattleLive() || g_acBondClearMode || age >= 250)
        {
            if (InterlockedExchange(&g_acBondSetReq, 0))
            {
                ArkGuardSetAction("job.acbondset");
                DoAcBondSet(false);
            }
        }
    }
    // ★ 已删除：每 500ms 把覆盖值回写 GarrisonBond 字段 + 调 RefreshBonds。
    //   那会形成正反馈：写字段 → 游戏判定层数变化 → 触发加层 → 又变化 → 循环。
    //   实测 0.2 秒一批 AddBondCount、层数暴涨、并且每轮还调一次重函数 RefreshBonds，
    //   最终表现是游戏卡死（无 UEF，不是崩溃）。
    //   现在只在用户主动「设层数」时写一次，不主动轮询。

    if (InterlockedCompareExchange(&g_webJobState, 2, 1) != 1) return;

    const int kind = (int)g_webJobKind;
    g_webJobOut[0] = 0;
    if (kind == WEBJOB_SKINS)
    {
        ArkGuardSetAction("job.skins");
        if (!g_skinDb && g_skinDbCls) g_skinDb = ReadSingleton(g_skinDbCls);
        static char ids[64][96], names[64][64];
        const int n = SkinListOf(g_webJobArg, ids, names, 64);
        const int ri = SkinFindRule(g_webJobArg);
        int o = snprintf(g_webJobOut, sizeof(g_webJobOut), "{\"char\":\"%s\",\"cur\":\"%s\",\"list\":[",
                         g_webJobArg, ri >= 0 ? g_skinRule[ri].skinId : "");
        for (int i = 0; i < n && o < (int)sizeof(g_webJobOut) - 300; ++i)
        {
            char nm[96], id[96];
            JsonEsc(nm, sizeof(nm), names[i]);
            JsonEsc(id, sizeof(id), ids[i]);
            o += snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "%s{\"id\":\"%s\",\"name\":\"%s\"}",
                          i ? "," : "", id, nm);
        }
        snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "]}");
    }
    else if (kind == WEBJOB_SKILLS)
    {
        ArkGuardSetAction("job.skills");
        char saved[48];
        snprintf(saved, sizeof(saved), "%s", g_req.charId);
        snprintf(g_req.charId, sizeof(g_req.charId), "%s", g_webJobArg);
        DoListSkills();
        snprintf(g_req.charId, sizeof(g_req.charId), "%s", saved);
        int o = snprintf(g_webJobOut, sizeof(g_webJobOut), "{\"char\":\"%s\",\"list\":[", g_webJobArg);
        for (LONG i = 0; i < g_skillCount && i < 10 && o < (int)sizeof(g_webJobOut) - 200; ++i)
        {
            char nm[128];
            JsonEsc(nm, sizeof(nm), g_skillNames[i]);
            o += snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "%s{\"i\":%d,\"name\":\"%s\"}",
                          i ? "," : "", (int)i, nm);
        }
        snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "]}");
    }
    else if (kind == WEBJOB_CHARS)
    {
        ArkGuardSetAction("job.chars");
        if (g_allCharN <= 0) DoLoadAllChars();
        int o = snprintf(g_webJobOut, sizeof(g_webJobOut), "{\"kind\":\"chars\",\"list\":[");
        for (LONG i = 0; i < g_allCharN && o < (int)sizeof(g_webJobOut) - 300; ++i)
        {
            char nm[96] = { 0 };
            if (g_allCharName[i][0])
                snprintf(nm, sizeof(nm), "%s", g_allCharName[i]);
            else
            {
                void *cd = nullptr;
                if (LookupCharData(g_allCharId[i], &cd) && AcObjReadable(cd))
                {
                    CsToUtf8(*(Il2CppString **)((const char *)cd + 0x10), nm, sizeof(nm));
                    if (nm[0]) snprintf(g_allCharName[i], 64, "%s", nm);
                }
            }
            char id[96], name[128];
            JsonEsc(id, sizeof(id), g_allCharId[i]);
            JsonEsc(name, sizeof(name), nm[0] ? nm : g_allCharId[i]);
            o += snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "%s{\"id\":\"%s\",\"name\":\"%s\"}",
                          i ? "," : "", id, name);
        }
        snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "]}");
    }
    else if (kind == WEBJOB_CHAR_TALENTS)
    {
        ArkGuardSetAction("job.chartalents");
        CharTalentInfo infos[8];
        char toks[8][64];
        int tokN = 0;
        char cname[64] = { 0 };
        const int n = CollectCharTalents(g_webJobArg, infos, 8, toks, &tokN, 8, cname, sizeof(cname));
        char cidEsc[96], cnameEsc[128];
        JsonEsc(cidEsc, sizeof(cidEsc), g_webJobArg);
        JsonEsc(cnameEsc, sizeof(cnameEsc), cname[0] ? cname : g_webJobArg);
        int o = snprintf(g_webJobOut, sizeof(g_webJobOut), "{\"char\":\"%s\",\"name\":\"%s\",\"talents\":[", cidEsc, cnameEsc);
        for (int i = 0; i < n && o < (int)sizeof(g_webJobOut) - 800; ++i)
        {
            char tn[128], pk[64], tk[96], ds[512];
            JsonEsc(tn, sizeof(tn), infos[i].name);
            JsonEsc(pk, sizeof(pk), infos[i].prefabKey);
            JsonEsc(tk, sizeof(tk), infos[i].tokenKey[0] ? infos[i].tokenKey : (tokN > 0 ? toks[0] : ""));
            JsonEsc(ds, sizeof(ds), infos[i].desc);
            o += snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o,
                          "%s{\"i\":%d,\"name\":\"%s\",\"prefabKey\":\"%s\",\"tokenKey\":\"%s\",\"desc\":\"%s\"}",
                          i ? "," : "", infos[i].idx, tn, pk, tk, ds);
        }
        o += snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "],\"tokens\":[");
        for (int i = 0; i < tokN && o < (int)sizeof(g_webJobOut) - 128; ++i)
        {
            char tk[96];
            JsonEsc(tk, sizeof(tk), toks[i]);
            o += snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "%s\"%s\"", i ? "," : "", tk);
        }
        snprintf(g_webJobOut + o, sizeof(g_webJobOut) - o, "]}");
    }
    else if (kind == WEBJOB_FILL_TALENT_RULE)
    {
        ArkGuardSetAction("job.filltalent");
        const int idx = atoi(g_webJobArg);
        if (idx >= 0 && idx < (int)g_talentRuleN)
            TalentFillRuleNames(g_talentRules[idx]);
        snprintf(g_webJobOut, sizeof(g_webJobOut), "{\"ok\":1}");
    }
    else if (kind == WEBJOB_RANGE_GET)
    {
        ArkGuardSetAction("job.rangeget");
        char cname[64] = { 0 };
        RangeFillCharName(g_webJobArg, cname, sizeof(cname));

        char origRangeId[48] = { 0 };
        char origMask[60];
        RangeMaskClear(origMask);
        int origCount = 0;

        void *cd = nullptr;
        if (LookupCharData(g_webJobArg, &cd) && AcObjReadable(cd))
        {
            RangeBackupCharPhases(g_webJobArg, cd);
            RangeOrigBackup *bk = RangeFindBackup(g_webJobArg);
            if (bk && bk->topRangeId[0])
            {
                snprintf(origRangeId, sizeof(origRangeId), "%s", bk->topRangeId);
                origCount = RangeReadGridsToMask(origRangeId, origMask);
            }
        }

        const int ri = RangeFindRuleIdx(g_webJobArg);
        char cidEsc[96], cnmEsc[128], oridEsc[96];
        JsonEsc(cidEsc, sizeof(cidEsc), g_webJobArg);
        JsonEsc(cnmEsc, sizeof(cnmEsc), cname[0] ? cname : g_webJobArg);
        JsonEsc(oridEsc, sizeof(oridEsc), origRangeId);

        if (ri >= 0)
        {
            const CustomRangeRule &r = g_rangeRules[ri];
            snprintf(g_webJobOut, sizeof(g_webJobOut),
                "{\"char\":\"%s\",\"name\":\"%s\",\"origRangeId\":\"%s\",\"origMask\":\"%s\",\"origCount\":%d,"
                "\"hasCustom\":1,\"customMask\":\"%s\",\"customCount\":%d,\"overrideSkill\":%d}",
                cidEsc, cnmEsc, oridEsc, origMask, origCount,
                r.maskHex, r.gridCount, r.overrideSkill ? 1 : 0);
        }
        else
        {
            snprintf(g_webJobOut, sizeof(g_webJobOut),
                "{\"char\":\"%s\",\"name\":\"%s\",\"origRangeId\":\"%s\",\"origMask\":\"%s\",\"origCount\":%d,"
                "\"hasCustom\":0,\"customMask\":\"\",\"customCount\":0,\"overrideSkill\":0}",
                cidEsc, cnmEsc, oridEsc, origMask, origCount);
        }
    }
    else if (kind == WEBJOB_RANGE_SYNC)
    {
        ArkGuardSetAction("job.rangesync");
        const char *restoreTarget = nullptr;
        if (strncmp(g_webJobArg, "restore:", 8) == 0)
            restoreTarget = g_webJobArg + 8;
        RangeSyncAll(restoreTarget);
        snprintf(g_webJobOut, sizeof(g_webJobOut), "{\"ok\":1}");
    }
    InterlockedExchange(&g_webJobState, 0);
}

// ================================================================ 高级功能二级菜单 Web 桥接
static volatile LONG g_advWebLock = 0;

static bool AdvRunOnMain(int op, int timeoutMs)
{
    if (op != 2 && !ArkBattleLive())
    {
        snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡");
        return false;
    }
    const DWORD waitLockUntil = GetTickCount() + 1500;
    while (InterlockedCompareExchange(&g_advWebLock, 1, 0) != 0)
    {
        if ((long)(GetTickCount() - waitLockUntil) >= 0) return false;
        Sleep(5);
    }
    InterlockedExchange(&g_advOp, op);
    InterlockedExchange(&g_advState, 1);
    ArkTaskPostMain([](void *) { ArkDeployPump(); }, nullptr, "web.adv");
    const DWORD until = GetTickCount() + (DWORD)(timeoutMs > 0 ? timeoutMs : 2500);
    bool done = false;
    while (true)
    {
        if (InterlockedCompareExchange(&g_advState, 0, 0) == 0) { done = true; break; }
        if ((long)(GetTickCount() - until) >= 0)
        {
            InterlockedExchange(&g_advState, 0);
            break;
        }
        Sleep(5);
    }
    InterlockedExchange(&g_advWebLock, 0);
    return done;
}

int ArkWebAdvStateJson(char *out, int cap)
{
    if (!out || cap < 256) return 0;
    const int live = ArkBattleLive() ? 1 : 0;
    char escMsg[512], escBbSt[256], escChar[96], escTSrc[96], escDesc[1024];
    JsonEsc(escMsg, sizeof(escMsg), g_msg);
    JsonEsc(escBbSt, sizeof(escBbSt), g_bbStatus);
    JsonEsc(escChar, sizeof(escChar), g_req.charId);
    JsonEsc(escTSrc, sizeof(escTSrc), g_talentSrc);
    JsonEsc(escDesc, sizeof(escDesc), g_advDesc);

    int tCount = 0;
    for (LONG ci = 0; ci < g_lastN; ++ci)
        if (g_last[ci].uid == g_targetUid) { tCount = g_last[ci].talents; break; }
    if (tCount < 0) tCount = 0;
    if (tCount > 4) tCount = 4;

    int n = snprintf(out, cap,
        "{\"live\":%d,\"msg\":\"%s\",\"bbStatus\":\"%s\",\"desc\":\"%s\","
        "\"targetUid\":%u,\"targetChar\":\"%s\",\"talents\":%d,"
        "\"dragOn\":%d,\"skillIdx\":%d,\"skills\":[",
        live, escMsg, escBbSt, escDesc,
        g_targetUid, escChar, tCount,
        g_dragOn ? 1 : 0, g_req.skill);

    for (LONG i = 0; i < g_skillCount && i < 10 && n < cap - 400; ++i)
    {
        char nm[128];
        JsonEsc(nm, sizeof(nm), g_skillNames[i]);
        n += snprintf(out + n, cap - n, "%s{\"i\":%d,\"name\":\"%s\"}", i ? "," : "", (int)i, nm);
    }

    n += snprintf(out + n, cap - n,
        "],\"descSel\":%d,\"spType\":%d,\"skillType\":%d,"
        "\"initSp\":%d,\"spCost\":%d,\"spRegen\":%.2f,"
        "\"copyTalent\":%d,\"talentSrc\":\"%s\",\"ovCount\":%d,\"bb\":[",
        g_descSel, g_spType, g_skillType,
        g_initSp, g_spCost, g_spRegen,
        g_copyTalent ? 1 : 0, escTSrc, g_ovN);

    for (LONG i = 0; i < g_bbN && i < 16 && n < cap - 400; ++i)
    {
        char kb[96];
        JsonEsc(kb, sizeof(kb), g_bbKey[i]);
        n += snprintf(out + n, cap - n, "%s{\"k\":\"%s\",\"v\":%.4f}", i ? "," : "", kb, g_bbVal[i]);
    }

    n += snprintf(out + n, cap - n, "],\"cards\":[");
    for (LONG i = 0; i < g_lastN && n < cap - 300; ++i)
    {
        char nm[128], id[96];
        JsonEsc(nm, sizeof(nm), g_last[i].name[0] ? g_last[i].name : g_last[i].id);
        JsonEsc(id, sizeof(id), g_last[i].id);
        n += snprintf(out + n, cap - n,
            "%s{\"id\":\"%s\",\"name\":\"%s\",\"skill\":%d,\"uid\":%u,\"talents\":%d}",
            i ? "," : "", id, nm, g_last[i].skill, g_last[i].uid, g_last[i].talents);
    }
    n += snprintf(out + n, cap - n, "],\"talentRules\":[");
    for (LONG i = 0; i < g_talentRuleN && n < cap - 400; ++i)
    {
        const TalentRule &r = g_talentRules[i];
        char tnm[128] = { 0 }, snm[128] = { 0 };
        if (!r.targetName[0]) CharNameFromCache(r.targetId, tnm, sizeof(tnm));
        if (!r.srcName[0]) CharNameFromCache(r.srcId, snm, sizeof(snm));
        char tid[96], sid[96], tnEsc[128], snEsc[128], talEsc[128], tokEsc[96];
        JsonEsc(tid, sizeof(tid), r.targetId);
        JsonEsc(sid, sizeof(sid), r.srcId);
        JsonEsc(tnEsc, sizeof(tnEsc), r.targetName[0] ? r.targetName : (tnm[0] ? tnm : r.targetId));
        JsonEsc(snEsc, sizeof(snEsc), r.srcName[0] ? r.srcName : (snm[0] ? snm : r.srcId));
        if (r.talentName[0]) JsonEsc(talEsc, sizeof(talEsc), r.talentName);
        else
        {
            char tmp[64];
            if (r.talentIdx < 0) snprintf(tmp, sizeof(tmp), "全部天赋");
            else snprintf(tmp, sizeof(tmp), "天赋 %d", r.talentIdx + 1);
            JsonEsc(talEsc, sizeof(talEsc), tmp);
        }
        JsonEsc(tokEsc, sizeof(tokEsc), r.tokenKey);
        n += snprintf(out + n, cap - n,
            "%s{\"i\":%d,\"target\":\"%s\",\"targetName\":\"%s\",\"src\":\"%s\",\"srcName\":\"%s\",\"idx\":%d,\"rep\":%d,\"talentName\":\"%s\",\"token\":\"%s\"}",
            i ? "," : "", (int)i, tid, tnEsc, sid, snEsc, r.talentIdx, r.replaceSlot, talEsc, tokEsc);
    }
    n += snprintf(out + n, cap - n, "],\"rangeOn\":%d,\"rangeRules\":[", g_rangeOn ? 1 : 0);
    for (LONG i = 0; i < g_rangeRuleN && i < RANGE_RULE_MAX && n < cap - 400; ++i)
    {
        const CustomRangeRule &rr = g_rangeRules[i];
        if (!rr.charId[0]) continue;
        char cnm[128] = { 0 };
        if (!rr.charName[0]) CharNameFromCache(rr.charId, cnm, sizeof(cnm));
        char cidEsc[96], cnmEsc[128], mskEsc[80];
        JsonEsc(cidEsc, sizeof(cidEsc), rr.charId);
        JsonEsc(cnmEsc, sizeof(cnmEsc), rr.charName[0] ? rr.charName : (cnm[0] ? cnm : rr.charId));
        JsonEsc(mskEsc, sizeof(mskEsc), rr.maskHex);
        n += snprintf(out + n, cap - n,
            "%s{\"char\":\"%s\",\"name\":\"%s\",\"overrideSkill\":%d,\"count\":%d,\"mask\":\"%s\"}",
            i ? "," : "", cidEsc, cnmEsc, rr.overrideSkill ? 1 : 0, rr.gridCount, mskEsc);
    }
    n += snprintf(out + n, cap - n, "]}");
    return n > 0 ? n : 0;
}

int ArkWebAdvScan(char *out, int cap)
{
    if (!ArkBattleLive())
    {
        snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡");
        return ArkWebAdvStateJson(out, cap);
    }
    AdvRunOnMain(1, 2500);
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvSelect(unsigned int uid, const char *charId, int skillIdx, char *out, int cap)
{
    if (uid) g_targetUid = uid;
    if (charId && charId[0]) snprintf(g_req.charId, sizeof(g_req.charId), "%s", charId);
    if (skillIdx >= 0) g_req.skill = skillIdx;
    else
    {
        for (LONG i = 0; i < g_lastN; ++i)
            if (g_last[i].uid == g_targetUid) { g_req.skill = g_last[i].skill; break; }
    }
    g_descSel = 0;
    g_bbN = 0;
    g_spCost = -1;
    g_initSp = -1;
    g_spRegen = -1.0f;
    g_bbStatus[0] = 0;
    g_advDesc[0] = 0;
    if (g_req.charId[0])
    {
        // 通过已有 WEBJOB_SKILLS 在已 attach 的 Worker 线程安全解析技能名（局内外均可）
        char tmp[2048];
        ArkWebQuery(WEBJOB_SKILLS, g_req.charId, tmp, sizeof(tmp), 2500);
    }
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvSetDrag(int on, int skillIdx, char *out, int cap)
{
    if (on >= 0) InterlockedExchange(&g_dragOn, on ? 1 : 0);
    if (skillIdx >= 0) g_req.skill = skillIdx;
    Log("[web.adv] 拖放换技能=%d char=%s skill=%d", (int)g_dragOn, g_req.charId, g_req.skill);
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvLoadBb(int descSel, char *out, int cap)
{
    if (descSel >= 0) { g_descSel = descSel; g_bbN = 0; }
    if (!ArkBattleLive())
    {
        snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡");
        snprintf(g_bbStatus, sizeof(g_bbStatus), "未在战斗中");
        return ArkWebAdvStateJson(out, cap);
    }
    AdvRunOnMain(3, 2500);
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvAddKey(const char *key, char *out, int cap)
{
    if (key && key[0])
    {
        snprintf(g_keyAdd, sizeof(g_keyAdd), "%s", key);
        if (ArkBattleLive()) AdvRunOnMain(4, 2500);
        else snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡");
    }
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvWriteBb(int descSel, int spType, int skillType, int initSp, int spCost, float spRegen, const char *pairs, char *out, int cap)
{
    if (descSel >= 0) g_descSel = descSel;
    if (g_descSel <= 0)
    {
        if (spType == 1 || spType == 2 || spType == 4) g_spType = spType;
        if (skillType >= 0 && skillType <= 2) g_skillType = skillType;
        g_initSp = initSp;
        g_spCost = spCost;
        g_spRegen = spRegen;
    }

    if (pairs && pairs[0])
    {
        const char *p = pairs;
        while (*p)
        {
            while (*p == ';' || *p == ' ') ++p;
            if (!*p) break;
            const char *semi = strchr(p, ';');
            size_t segLen = semi ? (size_t)(semi - p) : strlen(p);
            const char *eq = nullptr;
            for (size_t k = 0; k < segLen; ++k) if (p[k] == '=') { eq = p + k; break; }
            if (eq && eq > p)
            {
                char kb[48] = { 0 };
                size_t kl = (size_t)(eq - p);
                if (kl >= sizeof(kb)) kl = sizeof(kb) - 1;
                memcpy(kb, p, kl);
                kb[kl] = 0;
                char vb[32] = { 0 };
                size_t vl = segLen - (size_t)(eq - p) - 1;
                if (vl >= sizeof(vb)) vl = sizeof(vb) - 1;
                if (vl > 0) memcpy(vb, eq + 1, vl);
                vb[vl] = 0;
                if (kb[0] && vb[0])
                {
                    float fv = (float)atof(vb);
                    bool updated = false;
                    for (int i = 0; i < g_bbN; ++i)
                    {
                        if (strcmp(g_bbKey[i], kb) == 0) { g_bbVal[i] = fv; updated = true; break; }
                    }
                    if (!updated && g_bbN < 16)
                    {
                        LONG n = g_bbN;
                        snprintf(g_bbKey[n], 48, "%s", kb);
                        g_bbVal[n] = fv;
                        g_bbN = n + 1;
                    }
                }
            }
            if (!semi) break;
            p = semi + 1;
        }
    }

    if (!ArkBattleLive())
    {
        snprintf(g_msg, sizeof(g_msg), "请先进入作战关卡");
        snprintf(g_bbStatus, sizeof(g_bbStatus), "未在战斗中");
        return ArkWebAdvStateJson(out, cap);
    }
    AdvRunOnMain(5, 2500);
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvSetTalent(int on, const char *srcCharId, char *out, int cap)
{
    if (on >= 0) InterlockedExchange(&g_copyTalent, on ? 1 : 0);
    if (srcCharId && srcCharId[0]) snprintf(g_talentSrc, sizeof(g_talentSrc), "%s", srcCharId);
    TalentSaveIni();
    Log("[web.adv] 复制天赋=%d", (int)g_copyTalent);
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvTalentRuleAdd(const char *targetId, const char *srcId, int talentIdx, int replaceSlot, char *out, int cap)
{
    if (!targetId || !targetId[0] || !srcId || !srcId[0])
    {
        snprintf(g_msg, sizeof(g_msg), "请选择目标干员与来源干员");
        return ArkWebAdvStateJson(out, cap);
    }
    if (replaceSlot < -2 || replaceSlot > 2) replaceSlot = -1;
    int pos = -1;
    const LONG n = g_talentRuleN;
    for (LONG i = 0; i < n; ++i)
    {
        if (strcmp(g_talentRules[i].targetId, targetId) == 0 &&
            strcmp(g_talentRules[i].srcId, srcId) == 0 &&
            g_talentRules[i].talentIdx == talentIdx)
        {
            pos = (int)i;
            g_talentRules[pos].replaceSlot = replaceSlot;
            break;
        }
    }
    if (pos < 0)
    {
        if (n >= TALENT_RULE_MAX)
        {
            snprintf(g_msg, sizeof(g_msg), "天赋规则数量已达上限(%d)", TALENT_RULE_MAX);
            return ArkWebAdvStateJson(out, cap);
        }
        pos = (int)n;
        memset(&g_talentRules[pos], 0, sizeof(g_talentRules[pos]));
        snprintf(g_talentRules[pos].targetId, sizeof(g_talentRules[pos].targetId), "%s", targetId);
        snprintf(g_talentRules[pos].srcId, sizeof(g_talentRules[pos].srcId), "%s", srcId);
        g_talentRules[pos].talentIdx = talentIdx;
        g_talentRules[pos].replaceSlot = replaceSlot;
        g_talentRules[pos].enabled = 1;
        InterlockedExchange(&g_talentRuleN, n + 1);
    }
    char idxArg[16], tmp[128];
    snprintf(idxArg, sizeof(idxArg), "%d", pos);
    ArkWebQuery(WEBJOB_FILL_TALENT_RULE, idxArg, tmp, sizeof(tmp), 2500);
    InterlockedExchange(&g_copyTalent, 1);
    TalentSaveIni();
    snprintf(g_msg, sizeof(g_msg), "已添加规则：%s ← %s",
             g_talentRules[pos].targetName[0] ? g_talentRules[pos].targetName : targetId,
             g_talentRules[pos].talentName[0] ? g_talentRules[pos].talentName : srcId);
    Log("[talent] 新增规则 #%d：%s(%s) <- %s(%s) idx=%d rep=%d (%s)",
        pos, g_talentRules[pos].targetName, targetId, g_talentRules[pos].srcName, srcId,
        talentIdx, replaceSlot, g_talentRules[pos].talentName);
    return ArkWebAdvStateJson(out, cap);
}

void ArkDeployCollectTalentPreloadForChar(const char *charId,
                                          char outSrcChars[][48], int maxChars, int *outCharN,
                                          char outTokKeys[][64], int maxToks, int *outTokN)
{
    if (outCharN) *outCharN = 0;
    if (outTokN) *outTokN = 0;
    if (!g_copyTalent || g_talentRuleN <= 0 || !charId || !charId[0]) return;
    const LONG rn = g_talentRuleN;
    for (LONG ri = 0; ri < rn; ++ri)
    {
        const TalentRule &rule = g_talentRules[ri];
        if (!rule.enabled || strcmp(rule.targetId, charId) != 0) continue;
        if (outSrcChars && outCharN && *outCharN < maxChars && rule.srcId[0])
        {
            bool dup = false;
            for (int i = 0; i < *outCharN; ++i)
                if (strcmp(outSrcChars[i], rule.srcId) == 0) { dup = true; break; }
            if (!dup) snprintf(outSrcChars[(*outCharN)++], 48, "%s", rule.srcId);
        }
        if (outTokKeys && outTokN && *outTokN < maxToks)
            CollectTokensForRule(rule, outTokKeys, outTokN, maxToks);
    }
}

int ArkWebAdvTalentRuleDel(int idx, int clearAll, char *out, int cap)
{
    if (clearAll)
    {
        InterlockedExchange(&g_talentRuleN, 0);
        memset(g_talentRules, 0, sizeof(g_talentRules));
        TalentSaveIni();
        snprintf(g_msg, sizeof(g_msg), "已清空所有天赋复制规则");
        Log("[talent] 已清空全部规则");
        return ArkWebAdvStateJson(out, cap);
    }
    const LONG n = g_talentRuleN;
    if (idx >= 0 && idx < n)
    {
        Log("[talent] 删除规则 #%d：%s <- %s", idx, g_talentRules[idx].targetId, g_talentRules[idx].srcId);
        for (LONG i = idx; i + 1 < n; ++i)
            g_talentRules[i] = g_talentRules[i + 1];
        memset(&g_talentRules[n - 1], 0, sizeof(g_talentRules[n - 1]));
        InterlockedExchange(&g_talentRuleN, n - 1);
        TalentSaveIni();
        snprintf(g_msg, sizeof(g_msg), "已删除该条天赋规则");
    }
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvReset(char *out, int cap)
{
    InterlockedExchange(&g_dragOn, 0);
    InterlockedExchange(&g_copyTalent, 0);
    InterlockedExchange(&g_rangeOn, 0);
    g_talentMergeActive = 0;
    g_srcTalents = nullptr;
    g_ovN = 0;
    g_targetSkillId[0] = 0;
    g_bbN = 0;
    g_spCost = -1;
    g_initSp = -1;
    g_spRegen = -1.0f;
    g_bbStatus[0] = 0;
    g_advDesc[0] = 0;
    TalentSaveIni();
    RangeSaveIni();
    {
        char tmp[64];
        ArkWebQuery(WEBJOB_RANGE_SYNC, "", tmp, sizeof(tmp), 2500);
    }
    snprintf(g_msg, sizeof(g_msg), "高级功能设置已复位");
    Log("[web.adv] 高级功能已复位");
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvRangeOn(int on, char *out, int cap)
{
    if (on == 0 || on == 1)
        InterlockedExchange(&g_rangeOn, on ? 1 : 0);
    else
        InterlockedExchange(&g_rangeOn, g_rangeOn ? 0 : 1);
    RangeSaveIni();
    char tmp[64];
    ArkWebQuery(WEBJOB_RANGE_SYNC, "", tmp, sizeof(tmp), 2500);
    snprintf(g_msg, sizeof(g_msg), g_rangeOn ? "自定义攻击范围已开启" : "自定义攻击范围已关闭");
    Log("[range] 总开关=%d", (int)g_rangeOn);
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvRangeGet(const char *charId, char *out, int cap)
{
    if (!out || cap < 64) return 0;
    if (!charId || !charId[0])
    {
        snprintf(out, cap, "{\"err\":\"missing char\"}");
        return (int)strlen(out);
    }
    if (!ArkWebQuery(WEBJOB_RANGE_GET, charId, out, cap, 4000))
    {
        snprintf(out, cap, "{\"err\":\"timeout\"}");
        return (int)strlen(out);
    }
    return (int)strlen(out);
}

int ArkWebAdvRangeSet(const char *charId, int overrideSkill, const char *maskHex, char *out, int cap)
{
    if (!charId || !charId[0])
    {
        snprintf(g_msg, sizeof(g_msg), "请先选择干员");
        return ArkWebAdvStateJson(out, cap);
    }
    char norm[60];
    const int cnt = RangeMaskNormalize(maskHex, norm);
    if (cnt <= 0)
    {
        snprintf(g_msg, sizeof(g_msg), "请至少选择一个攻击范围方格");
        return ArkWebAdvStateJson(out, cap);
    }

    int pos = RangeFindRuleIdx(charId);
    if (pos < 0)
    {
        const LONG n = g_rangeRuleN;
        if (n >= RANGE_RULE_MAX)
        {
            snprintf(g_msg, sizeof(g_msg), "自定义范围规则已达上限(%d)", RANGE_RULE_MAX);
            return ArkWebAdvStateJson(out, cap);
        }
        pos = (int)n;
        memset(&g_rangeRules[pos], 0, sizeof(g_rangeRules[pos]));
        snprintf(g_rangeRules[pos].charId, sizeof(g_rangeRules[pos].charId), "%s", charId);
        InterlockedExchange(&g_rangeRuleN, n + 1);
    }

    CustomRangeRule &r = g_rangeRules[pos];
    r.overrideSkill = overrideSkill ? 1 : 0;
    snprintf(r.maskHex, sizeof(r.maskHex), "%s", norm);
    r.gridCount = cnt;
    r.ver = (int)InterlockedIncrement(&g_rangeVerSeq);
    snprintf(r.customRangeId, sizeof(r.customRangeId), "ark_cr_%s_v%d", r.charId, r.ver);
    r.applied = 0;

    InterlockedExchange(&g_rangeOn, 1);
    RangeSaveIni();

    char tmp[64];
    ArkWebQuery(WEBJOB_RANGE_SYNC, "", tmp, sizeof(tmp), 4000);
    snprintf(g_msg, sizeof(g_msg), "已保存自定义范围：%s（%d 格%s）",
             r.charName[0] ? r.charName : r.charId, r.gridCount,
             r.overrideSkill ? "·含技能" : "");
    Log("[range] 保存规则：%s(%s) %d 格 skill=%d id=%s",
        r.charName, r.charId, r.gridCount, r.overrideSkill, r.customRangeId);
    return ArkWebAdvStateJson(out, cap);
}

int ArkWebAdvRangeDel(const char *charId, int clearAll, char *out, int cap)
{
    if (clearAll)
    {
        const LONG n = g_rangeRuleN;
        for (LONG i = 0; i < n && i < RANGE_RULE_MAX; ++i)
        {
            if (g_rangeRules[i].customRangePin && ArkGcUnpin)
                ArkGcUnpin(g_rangeRules[i].customRangePin);
        }
        InterlockedExchange(&g_rangeRuleN, 0);
        memset(g_rangeRules, 0, sizeof(g_rangeRules));
        RangeSaveIni();
        char tmp[64];
        ArkWebQuery(WEBJOB_RANGE_SYNC, "restore:*", tmp, sizeof(tmp), 4000);
        snprintf(g_msg, sizeof(g_msg), "已清空所有自定义攻击范围");
        Log("[range] 已清空所有自定义攻击范围");
        return ArkWebAdvStateJson(out, cap);
    }

    const int pos = RangeFindRuleIdx(charId);
    if (pos >= 0)
    {
        char cidCopy[48];
        snprintf(cidCopy, sizeof(cidCopy), "%s", g_rangeRules[pos].charId);
        if (g_rangeRules[pos].customRangePin && ArkGcUnpin)
            ArkGcUnpin(g_rangeRules[pos].customRangePin);
        const LONG n = g_rangeRuleN;
        for (LONG i = pos; i + 1 < n; ++i)
            g_rangeRules[i] = g_rangeRules[i + 1];
        if (n > 0)
        {
            memset(&g_rangeRules[n - 1], 0, sizeof(g_rangeRules[n - 1]));
            InterlockedExchange(&g_rangeRuleN, n - 1);
        }
        RangeSaveIni();
        char arg[64], tmp[64];
        snprintf(arg, sizeof(arg), "restore:%s", cidCopy);
        ArkWebQuery(WEBJOB_RANGE_SYNC, arg, tmp, sizeof(tmp), 4000);
        snprintf(g_msg, sizeof(g_msg), "已还原默认攻击范围：%s", cidCopy);
        Log("[range] 已删除并还原：%s", cidCopy);
    }
    return ArkWebAdvStateJson(out, cap);
}
