// panels/visual_lab.h — 解锁高帧率 & 主界面场景 / UI 主题自由替换
#pragma once

void ArkVisualReady();
void ArkVisualPump();
void ArkVisualTick();

int ArkWebVisStateJson(char *out, int cap);
int ArkWebVisCatalogJson(char *out, int cap);
int ArkWebVisSetFps(int on, int fpsVal, char *out, int cap);
int ArkWebVisSetHome(int bgOn, const char *bgId, int themeOn, const char *themeId,
                     int unlockPreview, int applyNow, char *out, int cap);
