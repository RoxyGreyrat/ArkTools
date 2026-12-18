// panels/battle_tools.h —— 战斗增强（全局生效，含卫戍协议）
#pragma once

void ArkBattleReady();   // 解析类/方法 + 装钩子
void ArkBattlePump();    // 游戏线程：倍速 / 杀戮光环 / 立即胜利
void ArkBattleTick();    // Worker：刷新玩家单位表 + 无限技力

// 当前是否真的有一场战斗在跑（BattleController 实例存在且类型正确）。
// ★ 给「倍速」用：倍速只允许作用在战斗内，绝不能改全局 Time.timeScale ——
//   否则进了卫戍协议活动界面这类非战斗场景，UI 动画也会被一起加速。
bool ArkBattleLive();

// web 接口
int  ArkBattleStateJson(char *out, int cap);
void ArkBattleSet(const char *key, float v);
void ArkBattleKillAura();
void ArkBattleInstantWin();
bool ArkBattleInAutoChess();

// 卫戍主题覆写总开关（面板/网页共用，落盘到 arktools_settings.ini 的 themeOn=）
// 默认 0 = 关闭：主题一句都不写，完全按游戏原样。
int  ArkThemeOnGet();
void ArkThemeOnSet(int on);
