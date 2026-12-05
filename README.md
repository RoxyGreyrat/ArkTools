# ArkTools v1.0.0

> 明日方舟 PC 端 IL2CPP 运行时增强模组（手动映射 DLL + 局域网手机控制台 + 游戏内 ImGui 面板）。  
> 当前发布版本：**`v1.0.0`**

---

## 功能简介

### 1. 作战增强（局外可预设，仅作战内生效）

| 功能 | 说明 |
|---|---|
| **干员无敌** | 我方单位锁定生命值不受损伤 |
| **无限技力** | 我方干员技力瞬间充能就绪 |
| **无限卡牌** | 部署干员不消耗待部署卡牌 |
| **无限费用** | 部署费用通过游戏原生接口自动补满，部署时免扣费（不篡改虚假数值） |
| **无再部署时间** | 干员撤退或重伤后立即就绪，无再部署冷却 |
| **作战倍速** | `0.1× – 10×` 自由调节，仅在 `BattleController` 处于 `PLAYING` 时生效，离开战斗自动恢复 |
| **我方干员参数** | 支持 **攻击力 / 防御力 / 攻击速度** 的「倍率增幅」与「数值锁定」双模式，以及 **法术抗性**（`0 – 100`）自定义 |
| **即时指令** | **杀戮光环**（分批安全清理场上敌方单位，兼容常规关卡与卫戍协议）/ **立即胜利** |

### 2. 干员时装覆写（仅本地显示，不改账号数据）

- 支持 **总开关控制**、**全员最新时装** 一键配置、**重置全部时装**。
- 支持通过 **输入干员代号** 实时检索，为指定干员单独切换时装或 **恢复默认装束**。
- 局外列表、编队、准备界面与局内战斗立绘/模型同步生效。

### 3. 卫戍协议（AutoChess）

- **主题覆写**：本地视图模型级主题切换，无需解锁即可应用，不影响服务端数据。
- **盟约叠层增幅**：支持 `1× – 10×` 实时滑块与 `1× – 100×` 手动倍率设定，放大叠层获取事件效果。
- **棋子时装**：卫戍棋盘单位跟随本地时装规则显示。

### 4. 手机端 PRTS 战术终端

- 零外链纯离线移动端控制台，内置于 DLL 中并随游戏自动拉起本地 HTTP 服务（默认端口 `8791`）。
- 支持连接同一 Wi-Fi 的手机浏览器扫码/输入地址访问，实时同步作战状态。

---

## 快速开始（直接下载使用）

1. 前往本仓库 [Releases](https://github.com/RoxyGreyrat/ArkTools/releases) 下载 `ArkTools-v1.0.0.zip` 并解压到独立目录（**不要放在游戏安装目录**）。
2. 右键 **`ArkTools.exe`** 以管理员身份运行，按提示选择游戏目录下的 `Arknights.exe`。
3. 游戏启动后：
   - 电脑端可在游戏内按 **`INSERT`** 键呼出 / 隐藏 ImGui 面板；
   - 手机与电脑连接同一局域网后，用手机浏览器打开工具同目录下生成的 **`url.txt`** 中的局域网地址即可遥控。

> **使用注意**：
> - 所有配置（`arktools.ini`）、日志（`arktools.log` / `arktools_crash.log`）、端口记录（`web.port`）均写入工具所在目录，**不会污染游戏安装目录**。
> - 替换新版 `arktools.dll` 后需**完全退出游戏再重新启动**方可生效；可在 `arktools.log` 首行查看当前运行的构建时间。
> - 若手机无法打开网页，请检查 Windows 防火墙是否放行 `8791` 端口（以及 `ArkTools.exe` / `Arknights.exe` 的专有网络访问权限）。

---

## 从源码构建

### 环境要求

- Windows 10 / 11 (x64)
- **MinGW-w64**（默认路径 `D:\mingw64`，可通过环境变量 `MINGW` 指定）
- **Python 3.x**（用于将手机端页面打包为字节数组头文件）

### 构建步骤

```powershell
# 1. 若修改了 src\panels\page.html，需重新生成并校验内嵌页面头
python tools\pack_page.py
python tools\pack_page.py --verify

# 2. 编译 arktools.dll（产物生成于根目录 arktools.dll）
$env:PATH = "D:\mingw64\bin;$env:PATH"
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
# 如需全量重编：powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Clean
```

### 发布前硬约束检查

由于本模块通过手动映射器注入（不走系统加载器、不模拟静态 TLS），发布编译产物前务必确认：
- `-fno-exceptions -fno-rtti -DIL2CPP_CORE_NO_STL` 编译选项未移除；
- PE 的 TLS 数据目录为 `(0x0, 0)`；
- 产物中 `__emutls` 与 `winpthread` 出现次数均为 `0`。

---

## 目录结构

```text
ArkTools/
├─ src/
│  ├─ mod_config.h              # 模组基础配置（目标模块、面板标题、互斥体、日志名）
│  ├─ main.cpp                  # 入口与引导流程
│  ├─ user_hooks.cpp            # 钩子接入点与主线程调度泵
│  ├─ core/                     # 反射、调用封装、GC 句柄钉住、崩溃取证(VEH/UEF)、任务总线
│  ├─ panels/
│  │  ├─ battle_tools.cpp       # 作战增强核心逻辑（无敌/技力/费用/卡牌/再部署/倍率/倍速/杀戮）
│  │  ├─ deploy_lab.cpp         # 时装覆写、卫戍协议主题与盟约叠层核心逻辑
│  │  ├─ deploy_web.cpp         # 局域网 HTTP 控制台服务端（24 个 /api/* 路由）
│  │  ├─ page.html              # 手机端 PRTS 战术终端前端源码（纯离线）
│  │  └─ page_blob.h            # 由 tools/pack_page.py 生成的混淆内嵌头
│  └─ ui/                       # 游戏内 DX11 ImGui 覆盖层与日志面板
├─ il2cpp_core/                 # IL2CPP 运行时导出解析与函数体 Detour 引擎
├─ third_party/imgui/           # Dear ImGui 1.91.0（含运行时 D3DCompile 补丁）
├─ tools/                       # 页面打包、启动器源码与辅助分析脚本
├─ test/                        # Detour 与页面解码自测
└─ docs/                        # 版本更新与维护文档
```

---

## 维护与游戏同步更新文档

为方便后续修 Bug 与跟随游戏版本更新，降低排查成本，请优先阅读：

- **[版本更新与维护指南](docs/版本更新与维护指南.md)** —— 新版本 `v1.0.0` 同步 SOP、全部易漂移 RVA/字段偏移清单、十大实战避坑铁律与故障速查表
- **[更新恢复清单](docs/更新恢复清单.md)** —— 拿到新 `dump.cs` 后按步骤勾选的极速核对表
- **[功能与实现对照](docs/功能与实现对照.md)** —— 每个功能对应的具体类、钩子点与偏移依据
- **[架构说明](docs/architecture.md)** / **[踩坑记录](docs/pitfalls.md)** / **[注入器 ABI 约定](docs/injector-abi.md)**

---

## 致谢与声明

- **基础框架致谢**：衷心感谢开源项目 **[Mr-Courage/il2cpp-mod-template](https://github.com/Mr-Courage/il2cpp-mod-template.git)** 提供的手动映射 IL2CPP 模组骨架、线程模型与 DX11 Hook 基础架构。
- **第三方组件**：[Dear ImGui 1.91.0](third_party/imgui/imgui-1.91.0/LICENSE.txt)（MIT License）。
- **AI 辅助开发**：本项目在代码重构、故障定位、移动端界面设计与文档梳理过程中，由 **DeepSeekV4.1Flash-1017** 和 **Gemini 4 Neon** 辅助生成。
- **作者主页**：[RoxyGreyrat (chihayanina)](https://github.com/RoxyGreyrat)

### 开源协议与免责声明

本项目基于 [MIT License](LICENSE) 开源。项目仅供逆向工程学习、个人研究与单机测试使用，使用者需自行承担使用风险并遵守相关法律法规及软件服务条款，请勿将其用于破坏公平性或任何违规商业用途。
