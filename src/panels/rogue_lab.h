// rogue_lab.h — 集成战略（肉鸽）独立功能：全 6 期藏品自由注入 + 资源叠层自定义
#pragma once

void ArkRogueReady();   // Worker 线程：加载 INI、解析类与方法、预加载 6 期藏品目录、安装集成战略专属 Hook
void ArkRogueTick();    // Worker 线程每秒：延迟补装 DB/Hook、消费 Web 异步查询任务

// Web 控制台接口（返回写入字节数；内部含临界区与线程同步）
int ArkWebRogueStateJson(char *out, int cap);
int ArkWebRogueRelicsJson(const char *topicId, char *out, int cap, int timeoutMs);
int ArkWebRogueSetCfg(int enable, int goldOn, int goldVal, int shieldOn, int shieldVal,
                      int fragOn, int fragVal, int ignoreCond, char *out, int cap);
int ArkWebRogueToggleRelic(const char *topicId, const char *relicId, int on, int layer, char *out, int cap);
int ArkWebRogueClear(const char *topicId, char *out, int cap);
