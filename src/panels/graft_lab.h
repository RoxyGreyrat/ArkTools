// panels/graft_lab.h — 跨干员技能缝合 + 跨干员模组改装
#pragma once

void ArkGraftReady();
void ArkGraftTick();

int ArkWebGraftStateJson(char *out, int cap);
int ArkWebGraftCharMetaJson(const char *charId, char *out, int cap, int timeoutMs);
int ArkWebGraftCharEquipsJson(const char *charId, char *out, int cap, int timeoutMs);
int ArkWebGraftSkillCfg(int on, const char *action, const char *targetId, const char *srcId,
                        int srcSkillIdx, const char *srcSkillId, int lvl, int infDur, int delIdx,
                        char *out, int cap);
int ArkWebGraftEquipCfg(int on, const char *action, const char *targetId, const char *equipId,
                        int equipLv, const char *ownerId, int delIdx, char *out, int cap);

// 供 sandbox_lab / deploy_lab 在游戏线程复用的跨模块桥接接口
bool ArkGraftApplySkillToBcd(void *bcd, int playerSide, void *levelData, void **outTokBcd);
bool ArkGraftLookupEquipRule(const char *charId, char *outEquipId, int idCap, int *outLv,
                             char *outOwnerId, int ownCap);
bool ArkGraftLookupEquipOwner(const char *equipId, char *outOwnerId, int ownCap);
void *ArkGraftLookupEquipPack(const char *equipId);
int  ArkGraftCollectEquipOwnersForChar(const char *charId, char outOwners[][48], int maxN);
