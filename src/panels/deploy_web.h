// panels/deploy_web.h — 局域网网页控制台
#pragma once

// 起一次就够；port<=0 用默认 8791。重复调用安全。
void ArkWebStart(int port);
void ArkWebStop();   // 卸载/热重载时调用：关监听 socket，释放端口
