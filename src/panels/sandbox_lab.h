// panels/sandbox_lab.h — 战术沙盒（子弹时间/单帧步进 + 态势小地图 + 实时DPS + 打桩/波次 + Buff/真伤/剥离 + 斗蛐蛐/全角色部署）
#pragma once
#include <stdint.h>

void ArkSandboxReady();
void ArkSandboxPump();
void ArkSandboxTick();

int ArkWebSbStateJson(int includeTiles, char *out, int cap);
int ArkWebSbTime(int freeze, int stepFrames, float speed, int speedOn, char *out, int cap);
int ArkWebSbWave(int pause, char *out, int cap);
int ArkWebSbDummy(const char *action, int row, int col, int hp, int def, int res,
                  int weight, int lockHp, int dir, const char *enemyKey, char *out, int cap);
int ArkWebSbDpsReset(char *out, int cap);
int ArkWebSbBuff(const char *target, const char *tag, float val, float dur, char *out, int cap);
int ArkWebSbStrip(const char *target, int zeroDef, int persist, char *out, int cap);

int ArkWebSbDuelCfg(int on, int phase, float hpMul, int initSpPct, int autoSkill, char *out, int cap);
int ArkWebSbDuelTeam(uint32_t uid, int team, char *out, int cap);
int ArkWebSbDuelAction(const char *action, char *out, int cap);
int ArkWebSbDuelStats(uint32_t uid, double hp, double atk, double def, double res, int reset, char *out, int cap);
int ArkWebSbDeployChar(const char *charId, int phase, int level, int pot, int skill, int skillLvl,
                       int row, int col, int dir, int team, const char *skinId,
                       const char *equipId, int equipLv, char *out, int cap);
