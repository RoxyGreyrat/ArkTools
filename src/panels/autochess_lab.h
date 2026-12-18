// panels/autochess_lab.h — 卫戍协议普通关卡测试（盟约/大盟约注入 + 卫戍回合出怪数值导入）& 卫戍战中带特质/精锐空降
#pragma once
#include <stdint.h>

void ArkAcLabReady();
void ArkAcLabPump();
void ArkAcLabTick();
void ArkAcLabRevokeAll();

// 由 sandbox_lab.cpp 在预加载阶段收集卫戍空降棋子特质所需的额外预制体路径（如 battle/prefabs/[uc]globalbuffs/<key>）
int ArkAcLabCollectExtraPreloadPaths(const char *charId, char outPaths[][160], int maxN);

// 由 sandbox_lab.cpp 在 FinishDeployRuntimeChar 构造 CharacterCard 前检查是否属于卫戍空降，
// 若是则分配安全的小正整数 cardUid，并在 Deck.SpawnCharacterOrToken 前挂载特质符文。
bool ArkAcLabHasPendingAirdropFor(const char *charId);
void ArkAcLabBeforeCharSpawn(uint32_t cardUid, int playerSide, const char *charId);

// 由 sandbox_lab.cpp 在 FinishDeployRuntimeChar 成功生成干员后调用，
// 绑定盟约归属、激活 GlobalBuff 类特质，并在卫戍模式下注册到自动开技能清单。
void ArkAcLabOnCharDeployed(void *ch, const char *charId);

// Web API
int ArkWebAcCatalogJson(char *out, int cap);
int ArkWebAcNormalStateJson(char *out, int cap);
int ArkWebAcNormalCfg(int enabled, int shareAll, const char *bondsStr, char *out, int cap);
int ArkWebAcRoundEnemiesJson(const char *modeId, int roundNum, const char *levelId,
                             const char *enemyType, int packIdx, int normIdx, int eliteIdx,
                             char *out, int cap);
int ArkWebAcAirdrop(const char *chessId, int isGolden, int withTrait, int useMaxStat,
                    int row, int col, int dir, int team, char *out, int cap);
