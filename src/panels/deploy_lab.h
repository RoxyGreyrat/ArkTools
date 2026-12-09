// deploy_lab.h — 局内部署实验（第一步：只读侦察）
#pragma once

void ArkDeployReady();   // Worker：解析 BattleController / Deck / Map
void ArkDeployPump();    // 游戏线程：消费侦察/部署请求
void ArkDeployTick();    // Worker 线程：只读的列表类请求（技能名），不碰 Unity 对象
void ArkPanelDeploy();   // 渲染线程：面板

// ---------------------------------------------------------------- web 控制台接口
// 网页端只通过这些函数动 mod：状态序列化成 JSON，命令只置标志位。
// 托管调用仍然发生在 ArkDeployTick / ArkDeployPump 里，线程约束不变。

int ArkWebStatusJson(char *out, int cap);                    // 卡组 / 计数 / 规则 / 消息
int ArkWebEnemiesJson(char *out, int cap, const char *q);    // 敌人图鉴（q 空=全部）
int ArkWebTailLog(char *out, int cap, int lines);            // 日志尾部

void ArkWebCmdScan();
void ArkWebCmdLoadEnemies();
void ArkWebCmdDeploy(const char *charId, int skill, int row, int col, int dir);
void ArkWebCmdSpawn(const char *enemyKey, int row, int col);
void ArkWebCmdSetSkin(const char *charId, const char *skinId);
void ArkWebCmdSkinClearOne(const char *charId);   // 清除单个角色的换肤设置
void ArkWebCmdSkinLatestAll();
void ArkWebCmdSkinOn(int on);
void ArkWebCmdSkinClear();       // 清空所有换肤规则
void ArkWebCmdAcUnlock();      // 解锁卫戍协议全部「主题」
void ArkWebCmdAcSelect(const char *id);   // 设置当前主题
void ArkWebCmdAcBondList();               // 请求刷新盟约叠层列表（异步，结果进 ArkWebAcBondJson）
void ArkWebCmdAcBondSet(const char *bondId, int persistVal, int tmpVal, int clearMode); // 指定永久/临时层数（<0=不改；clearMode=1清除覆盖）
void ArkWebCmdAcBondBoost(int n);                                // 加层倍率（特质/技能触发的加层一起放大）
void ArkWebCmdAcTraitBondAdd(int n);                             // 特质「持续叠加」每次的 +8 改成 n（0=还原）
int  ArkWebAcBondJson(char *out, int cap);
int  ArkWebThemesJson(char *out, int cap);
int  ArkWebCheatJson(char *out, int cap);
void ArkWebCmdCheatSet(const char *key, float v);
void ArkWebCmdKillAura();
void ArkWebCmdInstantWin();

// 需要等结果的查询（转到 Tick 执行，最多阻塞 timeoutMs）
// kind: 1 = 角色皮肤列表，2 = 角色技能列表，3 = 全干员列表，4 = 干员天赋列表
int ArkWebQuery(int kind, const char *arg, char *out, int cap, int timeoutMs);

// 高级功能二级菜单接口（卡组 / 拖放换技能 / 技能与天赋数值 / 复制天赋）
int ArkWebAdvStateJson(char *out, int cap);
int ArkWebAdvScan(char *out, int cap);
int ArkWebAdvSelect(unsigned int uid, const char *charId, int skillIdx, char *out, int cap);
int ArkWebAdvSetDrag(int on, int skillIdx, char *out, int cap);
int ArkWebAdvLoadBb(int descSel, char *out, int cap);
int ArkWebAdvAddKey(const char *key, char *out, int cap);
int ArkWebAdvWriteBb(int descSel, int spType, int skillType, int initSp, int spCost, float spRegen, const char *pairs, char *out, int cap);
int ArkWebAdvSetTalent(int on, const char *srcCharId, char *out, int cap);
int ArkWebAdvTalentRuleAdd(const char *targetId, const char *srcId, int talentIdx, int replaceSlot, char *out, int cap);
int ArkWebAdvTalentRuleDel(int idx, int clearAll, char *out, int cap);
int ArkWebAdvReset(char *out, int cap);

// 供 sandbox_lab 动态部署时收集需要预加载的天赋来源干员与伴生召唤物
void ArkDeployCollectTalentPreloadForChar(const char *charId,
                                          char outSrcChars[][48], int maxChars, int *outCharN,
                                          char outTokKeys[][64], int maxToks, int *outTokN);

// 自定义攻击范围（15×15 网格编辑）
int ArkWebAdvRangeOn(int on, char *out, int cap);
int ArkWebAdvRangeGet(const char *charId, char *out, int cap);
int ArkWebAdvRangeSet(const char *charId, int overrideSkill, const char *maskHex, char *out, int cap);
int ArkWebAdvRangeDel(const char *charId, int clearAll, char *out, int cap);
