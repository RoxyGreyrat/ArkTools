# ArkTools v1.3.0

> 明日方舟 PC 端 IL2CPP 运行时增强模组（手动映射 DLL + 局域网响应式 Web 控制台 + 游戏内 ImGui 面板）。  
> 当前发布版本：**`v1.3.0`**

---

## 功能简介

### 1. 作战增强（局外可预设，仅作战内生效）

| 功能 | 说明 |
|---|---|
| **干员无敌** | 我方单位锁定生命值不受损伤 |
| **无限技力** | 我方干员技力瞬间充能就绪 |
| **无限卡牌** | 部署干员不消耗待部署卡牌 |
| **无限费用** | 部署费用通过游戏原生接口自动补满，部署时免扣费（不篡改虚假数值） |
| **无再部署时间** | 干员撤退或重伤后立即就绪，无再部署冷却（状态机 `RESPAWNING → READY` 即时放行） |
| **不限部署位置** | 无视高台/地面与禁用部署地块 |
| **无限部署位** | 解除场上同时部署干员人数上限（下限保障为 `99` 并拦截负向扣减） |
| **蓝门漏怪不掉血** | 拦截敌方进入保护目标导致的关卡生命值扣减 |
| **自动开技能** | 我方干员手动技能就绪且未开启时自动触发（兼容可充能技能单层释放与零耗技能，不误关永续/切换类技能） |
| **怪物血条显数字** | 启用游戏原生 `UITextSlider` 文本层，采样原版费用/等级数字字体并在敌方血条居中显示 `当前/最大` 血量 |
| **作战倍速** | `0.1× – 10×` 自由调节，仅在 `BattleController` 处于 `PLAYING` 时生效，离开战斗自动恢复 |
| **我方干员参数** | 支持 **攻击力 / 防御力 / 攻击速度** 的「倍率增幅」与「数值锁定」双模式，以及 **法术抗性**（`0 – 100`）自定义（攻速倍率严格按实体隔离，仅作用于我方单位） |
| **即时指令** | **杀戮光环**（分批安全清理场上敌方单位，兼容常规关卡与卫戍协议）/ **立即胜利**（基于 `get_isAutoChessMode` 精确识别关卡模式） |

### 2. 干员时装覆写（仅本地显示，不改账号数据）

- 支持 **总开关控制**、**全员最新时装** 一键配置、**重置全部时装**。
- 支持通过 **输入干员代号** 实时检索，为指定干员单独切换时装或 **恢复默认装束**。
- 局外列表、编队、准备界面与局内战斗立绘/模型同步生效。

### 3. 卫戍协议（AutoChess）

- **主题覆写**：本地视图模型级主题切换，无需解锁即可应用，不影响服务端数据。
- **盟约叠层增幅**：支持 `1× – 10×` 实时滑块与 `1× – 100×` 手动倍率设定，放大叠层获取事件效果。
- **指定盟约层数（永久 / 临时，差值不锁死 + 借原生触发同步服务端）**：
  - 面板全量展示全部盟约，右侧独立提供「仅显示已激活」筛选与实时计数；停留本页时 `1.8s` 轻量实时同步（DOM 差分就地更新，保护输入草稿）。
  - 采用**差值偏移**机制，不锁死层数；战斗中该盟约一旦触发任意一次原生叠层（含华法林、佩佩等战中加层特质），即借原生合法通路将目标 `totalCount` 真实写入服务端（已处理 `999` 边界，绝不伪造包触发判负）；未触发前通过 `DataConverter.Refresh`（`BoardStatus` / `PreparationStatus` / `PlayerDeploymentInfo`）在本地跨回合保留永久偏移，临时偏移战后自动清零。
- **棋子时装**：卫戍棋盘单位跟随本地时装规则显示，并内置本局 `GatherSkin` 预加载白名单防转阶段资源加载阻塞。
- **卫戍实验室（`autochess_lab`）**：
  - **普通关卡卫戍盟约与大盟约模拟**：支持在常规关卡启用任意卫戍盟约与大盟约（如 3 人 / 6 人档位）并自定义层数（可选「按干员所属盟约匹配」或「全队共享已选盟约」），便于使用满练度干员进行伤害与机制验证。
  - **卫戍战中棋子空降**：支持在卫戍战斗中直接空降指定棋子（可选普通/精锐、自动挂载盟约特质并补齐自动开技），同时完善卫戍地图地形识别。
  - **普通关精准导入卫戍回合出怪**：复刻原生 `RandomEnemyGenerater` 与 `AutoChessLevelEnemyManager` 算法，支持按回合及频次 / 空袭 / 隐匿等具体敌方包精确计算数量、间隔、词条与 BOSS 数值，一键导入自定义波次编排器。

### 4. 战术沙盒、自定义出怪、全图鉴改装部署与干员斗蛐蛐

- **实时小地图、单位快捷操作与 DPS 统计**：局内实时采样地块属性（高台/地面/红蓝门/三角箭头传送门）与存活单位状态，分阵营统计物理 / 法术 / 真实 / 元素伤害、治疗与承伤；支持点击小地图单位直接编辑属性、撤退干员或删除敌方单位，退出关卡自动清空重置；支持**沙盘一键控制我方干员开技**（全部开技 / 全部自动 / 勾选多选批量开技与自动开关 / 单单位控制，按 `(row, col)` 精确区分同名干员）。
- **自定义出怪与可视化路径/传送门编排**：提供图形化多波次与路线编辑器（至多 24 条路线 / 32 波次 / 单波 64 条目 / 96 种预加载敌人），支持路径点与传送门节点标注、单波/单条目数值覆写及地面/空中路线自动匹配。
- **子弹时间与波次控制**：支持时间定帧冻结与逐帧步进（`1 – 120` 帧），以及暂停原版波次出怪以供无限打桩测试。
- **刷怪与木桩测试**：支持在任意格投放自定义数值固定木桩（锁定回血 / 朝向 / 双抗 / 重量）或原版行为敌人（本关预加载与全图鉴通用）。
- **全图鉴任意练度干员动态部署（含皮肤 / 模组 / 改装联动）**：点击小地图格子即可按任意精英化阶段、等级、潜能、技能与专精、**任意皮肤**、**模组与模组等级（1–3 级，支持跨干员模组）**动态构建并部署干员（支持未持有及编队外角色，完整走通 `BattleDataConverter` + 宿主/召唤物双向 UID 绑定 + `displayTokenDict` 辅助召唤物预加载 + `Deck` 手动部署流程，维什戴尔等召唤系干员进场即正常触发初始召唤物，并自动套用沙盒内启用的技能缝合、天赋替换/复制与跨干员模组规则）。
- **原生蓝方多阵营斗蛐蛐（1v1 / NvN）**：所有参战干员底层保持原生蓝方（完整保留技能、天赋、再部署与形态切换），按阵营 1–4 仅改变血条颜色（红/橙/绿/紫）并跨阵营互打；支持**按阵营多选自动开启技能**、列表按 UID 稳定排序不跳动、单单位四维（血量/攻击/防御/法抗）独立自定义、自动在敌对目标附近部署召唤物/棋子（如望的棋子），并兼容逻各斯 S3 飞行物拦截与莫菲丝卡尔顿生成/一格堆叠等高阶光环与自击交互。

### 5. 改装实验室（已合并入沙盒页：技能缝合 / 天赋替换复制 / 跨干员模组 / 攻击范围）

- **跨干员天赋替换与真·复制**：支持局内跨干员复制或替换目标干员天赋，并支持 Blackboard 参数实时读写。
- **跨干员技能缝合**：自由为目标干员挂载来自其他干员的指定技能、技能等级与无限持续开关。
- **跨干员模组挂载（保留原天赋 & 技能内持续生效）**：支持为任意干员（含控制台点格部署干员）装备其他干员的模组与等级；克隆的模组天赋挂载于 `Character._directionTransform` 跨 `UnitMode` 保持生效（开技能不失效），同时完整保留干员所有原有天赋，并将模组效果排在原有天赋之后显示与生效。
- **自定义攻击范围**：提供 15×15 网格攻击范围编辑器，支持保存按干员生效的自定义攻击范围并可选同步覆盖技能范围。

### 6. 集成战略（肉鸽）实验室

- **全 6 期主题藏品注入**：支持浏览与搜索全 6 期肉鸽主题的藏品/道具目录，自由勾选并设置自定义层数在进战时注入（仅对集成战略关卡生效，与主线/活动/卫戍协议隔离）。
- **成长类藏品资源自定义**：支持在 `RoguelikeBattleManager.Init` 阶段注入临时源石锭、护盾与思绪等计数，用于自定义“金酒之杯”等成长藏品层数而不篡改局外背包或真实关卡护盾。

### 7. 主界面视觉自定义

- **主界面视觉覆写**：支持本地自由切换主界面背景场景与 UI 主题，配置持久化保存（已移除存在兼容性隐患的高帧率解锁工具）。

### 8. PRTS v4 响应式离线 Web 控制台

- 零外链纯离线桌面 / 移动端响应式控制台，内置于 DLL 中并随游戏自动拉起本地 HTTP 服务（默认端口 `8791`，提供 **76 个 `/api/*` 路由**）。
- 支持浅色 / 深色双主题实时切换、移动端适配排版与切关状态自动重置，可通过局域网手机浏览器或本机浏览器实时同步作战状态、态势小地图与各实验面板。

---

## 快速开始（直接下载使用）

1. 前往本仓库 [Releases](https://github.com/RoxyGreyrat/ArkTools/releases) 下载 `ArkTools-v1.3.0.zip`（压缩包内仅含 `ArkTools.exe` 与 `arktools.dll`）并解压到独立目录（**不要放在游戏安装目录**，已全面兼容含中文字符路径）。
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
│  │  ├─ battle_tools.cpp       # 作战增强核心逻辑（无敌/技力/费用/卡牌/再部署/无限部署位/蓝门免扣血/自动开技/血条数字/倍率/倍速/杀戮）
│  │  ├─ deploy_lab.cpp         # 时装覆写、卫戍协议主题/盟约差值与原生触发同步、跨干员天赋/模组与 15×15 攻击范围覆写
│  │  ├─ autochess_lab.cpp      # 卫戍实验室（普通关卫戍盟约/大盟约模拟、卫戍战中棋子空降与自动开技、卫戍回合出怪精准导入）
│  │  ├─ graft_lab.cpp          # 跨干员技能缝合与模组配置/查询（源干员/技能/模组与等级/无限持续）
│  │  ├─ rogue_lab.cpp          # 集成战略全 6 期藏品注入与源石锭/护盾/思绪成长层数自定义
│  │  ├─ sandbox_lab.cpp        # 战术沙盒（小地图/单位快捷操作/自定义出怪与传送门路线/DPS/木桩/定帧步进/全图鉴部署/多阵营斗蛐蛐）
│  │  ├─ visual_lab.cpp         # 主界面背景场景与 UI 主题本地替换
│  │  ├─ deploy_web.cpp         # 局域网 HTTP 控制台服务端（76 个 `/api/*` 路由）
│  │  ├─ page.html              # PRTS v4 响应式离线 Web 控制台前端源码（亮/暗双主题）
│  │  └─ page_blob.h            # 由 tools/pack_page.py 生成的混淆内嵌头
│  └─ ui/                       # 游戏内 DX11 ImGui 覆盖层与日志面板
├─ il2cpp_core/                 # IL2CPP 运行时导出解析与函数体 Detour 引擎
├─ third_party/imgui/           # Dear ImGui 1.91.0（含运行时 D3DCompile 补丁）
├─ tools/                       # 页面打包、启动器源码与辅助分析脚本
├─ test/                        # Detour 与页面解码自测
└─ docs/                        # 版本更新与维护文档
```

---

## 更新日志（Changelog）

### `v1.3.0`（2026-12-18）

- **新增卫戍实验室（`autochess_lab.cpp`）**：
  - 支持在常规关卡启用卫戍协议盟约与大盟约（含自定义层数与按干员匹配/全队共享模式）；
  - 支持在卫戍协议战中直接空降指定棋子（普通/精锐、自动挂载盟约特质与自动开技），并修复卫戍地图小地图识别；
  - 完整复刻原生 `RandomEnemyGenerater` 与 `AutoChessLevelEnemyManager` 逻辑，支持按回合及频次 / 空袭 / 隐匿等敌方包精准导入对应数量、间隔、词条与 BOSS 数值。
- **新增自定义出怪与可视化路径/传送门编排（`sandbox_lab.cpp`）**：
  - 提供图形化自定义路线、传送门标记与多波次出怪编辑器，支持数值覆写与地面/空中路线自动匹配；
  - 小地图新增点选单位快捷编辑、我方撤退与敌方删除（`/api/sb/unit_act`），并在退出关卡时自动清空重置。
- **PRTS v4 控制台重构与清理（`page.html` / `visual_lab.cpp`）**：
  - 全面重构桌面与移动端响应式界面，新增浅色 / 深色双主题实时切换；
  - 移除存在兼容性问题的高帧率解锁工具及 `/api/vis/fps` 路由，HTTP 控制台扩展至 **76 个 `/api/*` 路由**。
- **作战增强与稳定性修复（`battle_tools.cpp` / `deploy_lab.cpp` / `paths.cpp`）**：
  - 新增 **无限部署位**（`GetNumCharacterLimit` / `GetRemainingAvailableCharacterCnt` / `ModifyCharacterLimit`）与 **蓝门漏怪不掉血**（`ModifyLifePoint`）；
  - 攻速倍率改挂实例方法 `Entity.get_attackTime()` 并按 `IsFriendlyUnit(self)` 过滤，修复误作用于敌方单位的问题；
  - 怪物血条数字统一采样原版费用/等级数字字体；改用 `BattleController.get_isAutoChessMode()` 修复常规关卡误判卫戍导致「立即胜利」失效的问题；
  - 卫戍模式引入 `GatherSkin` 本局预加载白名单，修复开启换肤后准备期转战阶段偶发卡死；
  - 修复含中文路径下 `arktools.ini` 无法持久化的问题；新增 [隐匿与迷彩机制代码解析](docs/隐匿与迷彩机制代码解析.md)。

### `v1.2.1`（2026-12-10）

- **作战增强新增与修复**：
  - 新增 **自动开技能**（`autoSkill`）：每 `150ms` 扫描我方存活干员，满技力且未在技能中时通过 `OpTrigSkill` 自动释放手动技能（支持多名同名干员并存，修复 `BObject.instanceUid` 偏移 `+0x18` 误读问题）。
  - 新增 **怪物血条显数字**（`enemyHpNum`）：Hook `UIHudEnemyHpSlider.UpdatePlugin`（`0x13A9FB0`），将 `UnityEngine.UI.Text` 挂载至内层 `_slider (+0x18)` 的 `RectTransform` 并铺满居中，配合 `UITextSlider._text` / `_textMode = 0 (A_SLASH_B)` 与轻阴影白字样式，在常规怪与 Boss 血条正中央精准显示 `当前/最大` 血量。
  - 修复 **无再部署时间**（`redeploy`）：修正 `Deck.Card.get_respawnValid` 反向布尔语义，在 `Deck.Card.set_state` 拦截 `RESPAWNING (3) → READY (1)` 并通过 `FlushRespawningCards()` 立即刷新已处于倒计时的卡牌。
- **沙盒功能精简、批量开技与控制台部署修复**：
  - 新增 **沙盘指定我方单位开技能**（`POST /api/sb/cast_skill`）：支持全部开技、全部自动、清空自动、复选框多选批量开技/自动托管，以及单单位精准开技/自动（带 `(row, col)` 区分同名干员）。
  - **彻底移除**沙盒「局内 Buff 与词条注入器 / 剥离敌人减伤」模块（同步清理前端 UI/JS、后端 `ArkWebSbBuff`/`ArkWebSbStrip`、`/api/sb/buff`、`/api/sb/strip` 与 `BattleFormula.CalculateDamage` 钩子，保留木桩锚定与斗蛐蛐备战所需的 `InjectCustomBuff`）。
  - 修复 **控制台点格部署干员的潜在机制缺漏**（如维什戴尔部署无魂灵之影及斗蛐蛐下误在其他阵营周围持续补放技能召唤物）：补齐 `bcd + 0xA0 / 0x98` 宿主-召唤物双向 UID 绑定、保留 `_ConvertToTokenData`/`_ConvertInternal` 原生 `tokenInitialCnt (+0xA4)`（绝不给 `0` 初始手牌的技能/天赋专属召唤物伪造手牌数）、同步结算 `Deck._PostProcessDeckModifiers` 并由 `SpawnCharacterOrToken` 自然触发 `OnHostSpawned`，同时加固 `AutoDeployDuelTokens`（校验 `Card.State.READY`/`isInHand`/`isAvailable`/真实地块可部署性）与「无限卡牌」对 `NONE(0)` 隐藏召唤物卡的隔离。
- **斗蛐蛐高阶机制修复（逻各斯 / 莫菲丝 / 光环与条件节点）**：
  - 修复 **逻各斯 3 技能拦截敌对阵营干员飞行物**：改由 `ProjectileValidator.VerifyTarget`（`0xAD7FD0`）与 `AdvancedProjectileSelector._ValidateProjectile`（`0xA830E0`）按发射源实时阵营精确判定，并通过 `EnsureDuelProjAdjustable` 对 `AUTOMATIC` 干员弹道补齐可调速/可消除标记。
  - 修复 **莫菲丝斗蛐蛐下召唤物及一格双卡尔顿堆叠失效**：
    - `DetourApplyModifier` 放行宿主与自有召唤物间伤害/转移（`IsHostTokenPair`），恢复莫菲丝 S1/S3 自击卡尔顿触发必重生、亡语与堆叠循环；
    - `DetourAuraOnTick`（`0xFC5440`）刷新 `m_layerMask` 或检测开战/阵营切换周期变化时同步重启 `AuraAbility.m_colliders (+0x190)` 强制 Unity Physics2D 重发 `OnTriggerEnter2D`；
    - 新增 `GlobalAuraAbility.OnTick`（`0xFDB720`）、`GlobalBuff.OnTick`（`0x78B4C0`）、`IfTarget.Execute`（`0x121AAE0`）与 `IfTargetSide.Execute`（`0x121A920`）钩子，并在 `TargetOptions._VerifyAdvanced` 对跨阵营敌对检查放行 `UnitTypeMask.ENEMY → | CHARACTER | TOKEN`。
- **Web 控制台 UI 可读性整体优化**：
  - 重构暗色 PRTS 配色层级与字体排版（提升次级文案/标签/占位符/禁用态卡片对比度、补齐缺失的 `--tx3` 变量、放大过小字号与行高、增强输入框焦点与卡片层次）；PC 端 8 项基础战术协议升级为对称 `4×2` 网格且完整展示副标题不截断；HTTP 控制台共 **68 个 `/api/*` 路由**。

### `v1.2.0`（2026-12-09）

- **点格放干员与改装全面融合**：
  - 将「改装」模块（技能缝合、天赋替换/复制、跨干员模组、自定义范围、黑板读写）正式合并进「沙盒」页；控制台点格部署干员新增**皮肤选择、模组选择与模组等级（1–3 级）**，并自动联动全部改装规则。
  - 修复跨干员模组（如薇薇安娜模组给史尔特尔）**开技能切换 `UnitMode` 后失效**与**覆盖目标干员原有 1 天赋**的问题：改挂至 `Character._directionTransform (+0x368)`，Hook `UniEquipUtil.AddEquipTalentData`（`0xF4BA70`）/ `ReplaceTalentPrefab`（`0xF4CFF0`）与 `UICharacterInfoTabGroupSubPanel._UpdateTalent`，完整保留原有天赋并将跨干员模组排在原有天赋后显示与生效。
- **卫戍协议盟约层数升级与防判负修复**：
  - 新增指定任意盟约的**永久层数 / 临时层数**功能；前端取消搜索框改为全量展示、右侧置放「仅显示已激活」筛选，支持停留本页时 `1.8s` 轻量实时同步与输入草稿保护。
  - 彻底移除会触发联机服务端判负的伪造 `ReqAddBondStackCount` 发包，改为**差值偏移（不锁死数值）+ 借游戏原生战中叠层（`DetourAddBond`）顺带将最新 `totalCount` 真实写入服务端**（同步修复 `999` 上限边界），并完整钩住 `DataConverter.Refresh` 三类刷新包（`BoardStatus` `0xBEF750` / `PreparationStatus` `0xBEF000` / `PlayerDeploymentInfo` `0xBF0190`）+ `GarrisonBond`（`0xBEE9F0`）实现跨回合保留。
- **斗蛐蛐体验与兼容性修复**：
  - 支持**蓝方原生参战**与红方 1–4 阵营混战，通过 `cardUid` 继承表修复再部署类技能（如赤刃明霄陈 2 技能、结城理 3 技能）变回蓝方或特性消失的问题。
  - 支持按阵营位掩码多选自动开启技能、修复列表因选阵营上下跳动、修复点击停战弹窗文案延迟一拍及望自动下棋排序空指针闪退、修复控制台部署莫菲丝开技无召唤物问题。
- **接口与文档**：
  - 新增 `/api/equips` 与 `/api/graft/equip_cfg` 路由，HTTP 控制台扩展至 **69 个 `/api/*` 路由**；新增完整技术总结文档 [功能实现与踩坑总结](docs/功能实现与踩坑总结.md)。

### `v1.1.0`（`b26901c`）

- **新增模块**：
  - **战术沙盒与干员斗蛐蛐**（`sandbox_lab.cpp` / `sandbox_lab.h`）：实现态势小地图、分类型 DPS 统计、定帧步进、自定义木桩/原版敌人投放、Buff/真伤/剥离、全图鉴任意练度点格部署，以及支持 1–4 阵营手动分队的红方干员斗蛐蛐模式。
  - **跨干员技能缝合**（`graft_lab.cpp` / `graft_lab.h`）与 **15×15 自定义攻击范围**（`deploy_lab.cpp` / `deploy_lab.h`）。
  - **集成战略藏品注入**（`rogue_lab.cpp` / `rogue_lab.h`）：全 6 期肉鸽藏品目录浏览、自由勾选叠层与成长藏品资源自定义。
  - **高帧率与主界面视觉覆写**（`visual_lab.cpp` / `visual_lab.h`）。
  - **Web 控制台扩展**（`deploy_web.cpp` / `page.html` / `page_blob.h`）：整合全部新面板交互。
- **斗蛐蛐与动态部署核心修复**：
  - 修复红方切阵营与弹道/AOE 索敌的 `TargetOptions.Init`（`0xA978D0`）、`ProjectileValidator.SetData`（`0xAD7F30`）等侧别掩码翻转问题，解决塔露拉 S3 穿人、维什戴尔等单位弹道/溅射 0 伤害问题。
  - 修复贝洛内 S3 重生消失与自残索敌：动态部署走通完整 `BattleDataConverter` + 8 槽预加载 + `Deck.CharacterCard`/`TokenCard` 注册，并 Hook `Character._MoveLikeRespawn`（`0xAC75E0`）继承阵营与四维属性。
  - 修复莫菲丝 3 技能召唤物亡语不触发、元素损伤不生效（`IfDamageTargetSide.Execute` + `ApplyElementDamage.PreprocessForProjectile` + 死亡单位 UID 阵营兜底）。
  - 修复维什戴尔迷彩/隐匿不生效：`TargetOptions._VerifyAdvanced` / `TargetSelector` / `SelectorTrigger` 在跨阵营判定时临时以异侧视之，确保正常触发不可选中/迷彩校验。
  - 修复结城理 S3 形态切换真伤与望棋子引爆链路：`SetUnitDuelFaction` 先登记阵营再切侧；Hook `UnitManager` 6 个干员查找方法切换至 `typCharacters`；补全 `InverseDamage.Execute`、`GlobalBuff.IsTargetSide`、`AdvancedProjectileSelector.Reset`、`SpawnMultiTokenBySkill._SpecifySide`、`SpawnTokenOnTargetTile._SpecifySide` 及 `WangTileSelector._CheckContainsEnemies`。
  - 新增 **战斗阶段自动在敌对目标附近部署召唤物/棋子**（`AutoDeployDuelTokens`），兼顾望的连线爆破优先级与各类可部署召唤物干员。

---

## 维护与游戏同步更新文档

为方便后续修 Bug 与跟随游戏版本更新，降低排查成本，请优先阅读：

- **[功能实现与踩坑总结](docs/功能实现与踩坑总结.md)** —— `v1.3.0` 全模块调用接口（76 个 `/api/*` + 核心 IL2CPP Hook）、实现架构、缺陷复盘与工程实践总览
- **[版本更新与维护指南](docs/版本更新与维护指南.md)** —— 游戏大版本同步 SOP、易漂移 RVA/字段偏移清单、工程约束铁律与故障速查表
- **[更新恢复清单](docs/更新恢复清单.md)** —— 获取新版本 `dump.cs` 后按序核对的极速检查表
- **[隐匿与迷彩机制代码解析](docs/隐匿与迷彩机制代码解析.md)** —— 隐匿与迷彩的底层代码差异及其在斗蛐蛐模式下的表现解析
- **[功能与实现对照](docs/功能与实现对照.md)** —— 基础模块功能对应的具体类、钩子点与偏移依据
- **[架构说明](docs/architecture.md)** / **[踩坑记录](docs/pitfalls.md)** / **[注入器 ABI 约定](docs/injector-abi.md)**

---

## 致谢与声明

- **基础框架致谢**：衷心感谢开源项目 **[Mr-Courage/il2cpp-mod-template](https://github.com/Mr-Courage/il2cpp-mod-template.git)** 提供的手动映射 IL2CPP 模组骨架、线程模型与 DX11 Hook 基础架构。
- **第三方组件**：[Dear ImGui 1.91.0](third_party/imgui/imgui-1.91.0/LICENSE.txt)（MIT License）。
- **AI 辅助开发**：本项目在代码重构、故障定位、移动端界面设计与文档梳理过程中，由 **DeepSeekV4.1Flash-1017** 和 **Gemini 4 Neon** 辅助生成。
- **作者主页**：[RoxyGreyrat (chihayanina)](https://github.com/RoxyGreyrat)

### 开源协议与免责声明

本项目基于 [MIT License](LICENSE) 开源。项目仅供逆向工程学习、个人研究与单机测试使用，使用者需自行承担使用风险并遵守相关法律法规及软件服务条款，请勿将其用于破坏公平性或任何违规商业用途。
