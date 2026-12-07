// panels/graft_lab.h — 跨干员技能缝合
#pragma once

void ArkGraftReady();
void ArkGraftTick();

int ArkWebGraftStateJson(char *out, int cap);
int ArkWebGraftCharMetaJson(const char *charId, char *out, int cap, int timeoutMs);
int ArkWebGraftSkillCfg(int on, const char *action, const char *targetId, const char *srcId,
                        int srcSkillIdx, const char *srcSkillId, int lvl, int infDur, int delIdx,
                        char *out, int cap);
