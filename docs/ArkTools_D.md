# ArkTools 实现手册（给 AI / 维护者看）

> 目标：拿到**新版 SDK / 新 dump.cs** 后，能在 30–60 分钟内把功能全部恢复到可用状态，并且不重犯历史错误。
> 与 `ArkTools.md` 配套：本文只写“怎么实现、怎么改、别做什么”。

---

## 0. 快速事实

| 项 | 值 |
|---|---|
| 工作区 | `E:\ark-test` |
| 源码 | `E:\ark-test\ArkTools\src\`（`panels/*.cpp` 为主要业务） |
| 构建 | `$env:PATH="D:\mingw64\bin;$env:PATH"; powershell -NoProfile -ExecutionPolicy Bypass -File E:\ark-test\ArkTools\build.ps1` |
| 产物 | `E:\ark-test\ArkTools\arktools.dll`（-O2、静态链接、`-s`、`--gc-sections`） |
| 发布 | 复制到 `E:\ark-test\dist\ArkTools\`（同目录还有 `ArkTools.exe`、`arktools.ini`） |
| 日志 | `E:\ark-test\arktools.log`；崩溃现场 `E:\ark-test\arktools_crash.log` |
| 游戏 | `D:\Games\Hypergryph Launcher\games\Arknights\`；`GameAssembly.dll` 225,162,728 B；`global-metadata.dat` 在 `Arknights_Data\il2cpp_data\Metadata\` |
| 现网稳定基线 | 链接时间 `2026-12-03 17:00:15`，6,732,288 B，sha256 `ed05df67e7acfa19`（备份：`E:\Tencent Files\arktools.dll`） |
| 日志首行 | `[mod] 构建时间：%s %s`（`__DATE__ __TIME__`，即**编译该文件**的时刻），判断版本主要靠它 |

---

## 1. 架构

```
启动器 ArkTools.exe
   ├─ 写 %TEMP%\arktools_dir.txt（自身目录 → DLL 才知道配置/日志放哪）
   ├─ 启动游戏
   └─ 调 map_dll_x64.exe --dll arktools.dll --pid <pid> --exec dllmain --apc --replace

arktools.dll（手动映射，不在 PEB 模块列表）
   ├─ main.cpp        引导、日志、IL2CPP API 解析（107 个导出）
   ├─ core/           reflect（类/方法查找）、taskbus（游戏线程队列）、gcobj（GCHandle 钉对象）、guard（VEH/UEF 崩溃取证）、paths（目录解析）、log（限流日志）
   ├─ il2cpp_core/    il2cpp 运行时封装 + **函数体 detour**（hook/il2cpp_hook.cpp）
   ├─ panels/
   │    ├─ battle_tools.cpp   战斗类功能 + 设置读写 + ArkBattleLive
   │    ├─ deploy_lab.cpp     换肤 / 卫戍盟约 / 手机控制台命令处理 / 主题（已停用）
   │    └─ deploy_web.cpp     winsock2 HTTP 服务 + 路由 + 内嵌页面
   └─ panels/page.html → tools/pack_page.py → panels/page_blob.h（XOR 打包，运行时解码一次）
```

**线程模型（必须遵守）**

| 线程 | 允许做什么 |
|---|---|
| 游戏逻辑线程（`Mod_OnGameThread`，由 `il2cpp_class_from_name` 钩子驱动） | 一切托管调用：`ir::Invoke`、`il2cpp_field_set_value`、遍历托管对象 |
| Worker（`Mod_OnTick`，每秒） | 只读本地缓存、置请求标志位 |
| HTTP 线程（winsock） | **只能**置标志位 / 读 DLL 侧缓存；绝不能碰托管对象 |
| 渲染线程（`Mod_OnFrame`） | 只画 ImGui |

网页命令一律走：`HTTP 置 flag → 游戏线程 pump 消费 → 执行 → 写回本地缓存供 HTTP 读取`。

---

## 2. 钩点总表（基线：2026-12-02 版本 dump）

> `RVA` 是相对 `GameAssembly.dll` 映像基址的偏移。标“反射”的表示按类名+方法名查找，不写死地址。
> detour 需要函数头 ≥12 字节可重定位；框架支持 RIP 相对寻址、`E8/E9`、`7x rel8`、`0F 8x rel32`。

### 2.1 战斗（battle_tools.cpp）

| 目标 | 方法（参数数） | RVA | 用途 |
|---|---|---|---|
| `Torappu.Battle.Entity` | `set_hp`(1) `get_hp`(0) `set_sp`(1) `get_sp`(0) `get_maxSp`(0) `Suicide`(2) `get_isUndeadable`(0) | 反射 | 无敌 / 技力 / 杀戮光环 |
| `Torappu.Battle.Attributes` | `GetValue`(1) | 反射 | 攻/防/法抗（`AttributeType`: ATK=1 DEF=2 RES=3 ASPD=7） |
| `Torappu.Battle.BattleFormula` | `CalculateAttackInterval`(2) | 0x6B9530 | 攻速 |
| `Torappu.Battle.BattleController` | `GetCost`(1) `SetCost`(2) `GetCostStatus`(1) `set_timeScale`(1) `FinishGame`(3) `MarkAlwaysWinWhenFinish`(1) | 反射 | 费用 / 倍速 / 立即胜利 |
| `Deck.Card` | `get_cost`(0) `get_readyToSpawn`(0) `get_remainingCnt`(0) `get_respawnRemainingTime`(0) `get_readyToSpawnWithoutCheckCost`(0) `get_respawnValid`(0) `get_respawnProgress`(0) `set_state`(1) | 反射 | 无限卡牌 / 无再部署 |
| `Deck` | `ApplyDeployCostPostDelta`(4) | 反射 | 费用补正 |
| `CodeStage.AntiCheat.ObscuredTypes.ObscuredInt` | `.ctor`(1) `GetDecrypted`(0) | 反射 | 费用必须走它（见 §7 混淆结构） |

`ArkBattleLive()`：判断“是否在战斗中”，唯一依据 `g_bcCached`（由 `set_timeScale` detour 记下的 `BattleController`）+ `m_state(+0x228)==2`。
**旧版没有做探活**，对象回收后再解引用就会崩（见 §9.6，属已知风险）。

### 2.2 换肤（deploy_lab.cpp）

| 目标 | 方法（参数数） | RVA | 用途 |
|---|---|---|---|
| `Torappu.SkinDB` | `TryGetSkinListByCharId`(2) `TryGetCharSkin`(2) `ContainsCharSkin`(1) | 反射 | 皮肤表查询（只有前者能安全做存在性验证） |
| `Torappu.PlayerCharacter` | `get_skinId`(0) | 反射 | 局外主钩子 |
| `Torappu.SharedCharData` | `get_skinId`(0) | 反射 | 共享角色数据 |
| `Torappu.CharUISkinStruct` | `LoadCharUISkinState`(2) | 反射 | UI 皮肤状态 |
| `Torappu.Battle.Character` | `_PreprocessSkin`(1) `LoadCharPortrait`(1) | 反射 | 战斗内立绘/贴图 |
| `Torappu.Battle.ArtCollection` | `GetAvatar(BattleCharacterData)`(1) | 0x67FC40 | 商店小图（同名重载 `GetAvatar(string)` = 0x67FDC0，必须按首参类型挑） |
| `ResourceCollectHandler` | `GatherSkin`(1) | 反射 | 资源收集 |
| `AutoChessSquadModel` | `GetChessSquad`(2) `_GetChessSquadConfig`(4) `CreateDummy`(1) `GetCharacterChessData`(1) | 反射/RVA 兜底 | 卫戍编制皮肤 |
| `AutoChessDeployCharChessCardViewModel` | `get_skinId`(0) | 反射 | 卫戍卡片 |

换肤数据结构（`deploy_lab.cpp`）：
- `SkinRule g_skinRule[SKIN_RULE_MAX]`：`charId / skinId / tmplId / skinCharId / checked / logged`
- `g_skinHash[]`：charId → 规则下标（线性探测）
- `SkinStrFor(ri)`：把 skinId 转成托管字符串并 **`ArkGcPin`**；规则变更时必须 `SkinUnpinRule` 再重建
- `g_pmap[]`：`portraitId → 目标 portraitId` 的映射缓存，**规则变更必须整体失效**
- `g_snap[]`：被改过的对象快照 `{obj, kind, oldPtr}`，`kind 1=PlayerCharacter(off 0x68) 2=ChessSquad(0x48) 3=inst(0x38)`

### 2.3 卫戍盟约（deploy_lab.cpp）

| 目标 | 方法（参数数） | RVA |
|---|---|---|
| `AutoChessDataCenter` | `get_instanceOrNull`(0) | 反射（RVA 兜底 0xB5C290） |
| `AutoChessPlayerDataModel` | `GetPlayerData`(1) | 0xC51ED0 |
| `ScenePlayerData` | `GetBondStackCount`(1) | 0xC5C940 |
| 〃 | `BondIsActive`(1) | 0xC5C7C0 |
| 〃 | `AddBondCount`(4) | 0xC5C620 |
| 〃 | `GetBondStackPersistCount`(1) / `GetBondStackTmpCount`(1) / `RefreshBonds`(0) | 0xC5CA00 / 0xC5CAC0 / 0xC5CB80 |

调用链：`center(+0xF8)=playerDataModel` → `GetPlayerData(selfIndex)` → `ScenePlayerData` → 读/写盟约。
`ScenePlayerData` 是 **嵌套类**，按类名找不到时用 `ir::ClassMethod(*(Il2CppClass**)spd, ...)` 从实例的 klass 解析方法。

### 2.4 卫戍主题（在用） / 商店（不做）

> 主题相关钩子**在本版中是装上的**，是可用功能；商店金币与无限刷新不做，仅保留 RVA 供查阅。
> 主题这条链很敏感，改动前先读 §9 的失败记录。

| 目标 | RVA | 结论 |
|---|---|---|
| `AutoChessVariantSkinUtil.GetLocalSkinId` / `GetSelectedSkinId` | 0x29A6F60 / 0x29A6FD0 | 战斗里几乎不被调用，覆盖无效 |
| `GetBattleSkinId`(3) | 0x29A67D0 | 返回外部 id → 游戏侧查表落空崩溃，**不可改返回值** |
| `GetEffectiveSkinId`(1) | 0x29A6C60 | `GetSkinData`→`IsSkinVisible` 链，`IsSkinVisible` 不判空 |
| `GetDefaultSkinId`(0) | 0x29A6C00 | 取默认主题 |
| `IsSkinVisible(AutoChessSkinData)`(1) | 0x29A76F0 | 空指针守卫点（已加 guard） |
| `GetSkinData(string)`(1) | 0x29A7120 | 查字典，可能返回 null |
| `_CoalesceToDefault(string)`(1) | 0x29A9030 | 崩溃落点（参数有时是**指向字符串槽的栈指针**，不要改写） |
| `AutoChessVariantSkinStyle.Load(string)`(1) | 0x29A5D90 | 通用 UIStyle 入口，**禁止替换入参** |
| `AutoChessBattleUIController._RefreshVariantSkin`(0) | 0x29FF4A0 | 外部主动调用会 `Rip=0` |
| `_BroadcastVariantSkinChanged(style)`(1) | 0x29F5B80 | 铺样式的真正出口 |
| `AutoChessBattleUIViewModel._ApplyData`(0) | 0x2A02E00 | 内部 `0x2A03C51` **直接写** `viewSkinId(+0xD0)`，不走 setter（这也是“setter 接管无效”的原因） |
| 〃 `get_viewSkinId` / `set_viewSkinId` | 0x2A05C20 / 0x2A06DD0 | setter 在该路径上不被调用 |
| `DataConverter.Refresh_4(AutoChessBattlePlayerStaticInfo, StaticScenePlayerData)` | 0xBEEB90 | 写 `autoChessSkin(+0x28)` 会让游戏侧查表崩溃 |
| `DataConverter.Refresh_26(AutoChessBattleStoreInfo, ShopData)` | 0xBF1A00 | 商店报文入口（金币/免费刷新） |
| `AutoChessShopDataModel.UpdateData(ShopData)` | 0xC55D80 | 商店模型（`currentCoin 0x1C` / `freeRefreshCnt 0x2C`） |
| `AutoChessDataBridgeLocalPlayer.ReqShopRefresh` / `_RefreshShopData` | 0xBC91A0 / 0xBCFC40 | 请求/重读商店 |

---

## 3. 结构体偏移（2026-12-02 版，改动需同步）

| 类 | 字段 → 偏移 |
|---|---|
| `BattleController` | `m_levelData 0x160` / `m_state 0x228`（2=PLAYING） |
| `CostStatus` | `cost 0x10` / `minCost 0x24` / `maxCost 0x38` |
| `ObscuredInt` | 20 字节：`key 0x10` / `hidden 0x14` / `inited 0x18` / `fake 0x1C` / `fakeActive 0x20` |
| `Entity` | `hp 0x40`（内联） |
| `ScenePlayerData` | `index 0x10 uid 0x18 bandId 0x20 friendAlias 0x28 autoChessSkin 0x30 squadSlots 0x38 playerCard 0x40 hookedEffectIds 0x48 hp 0x50 bossDamageRatio 0x54 shopLevel 0x58 shopCoin 0x5C maxDeploymentCnt 0x64 streak 0x68 garrisonBonds 0x98 activeBonds 0xA0` |
| `StaticScenePlayerData` | `autoChessSkin 0x28` |
| `GarrisonBond` | `bondId 0x10 charCnt 0x18 isActive 0x1C persist 0x20 tmp 0x24 cnt 0x28` |
| `AutoChessDataCenter` | `gameData 0x20 selfIndex 0x38 playerDataModel 0xF8` |
| `AutoChessPlayerDataModel` | `autochessPerm 0x140` |
| `AutoChessPerm` | `skinSelect 0x38 skins 0x40` |
| `AutoChessSkinData` | `id 0x10 name 0x18 type 0x20 skinTrapId 0x28` |
| `AutoChessData` | `bondInfoDict 0x40 skinDataDict 0xD8` |
| `ChessSquad` | `chessId 0x10 basicInfo 0x18 skinId 0x38 skinData 0x48` |
| `AutoChessSquadSlot` | `chessId 0x10 charId 0x18 tmplId 0x20 skin 0x40` |
| `BattleCharacterData` | `charId 0x10 prefab 0x50 skinData 0x60 playerList 0x170` |
| `PlayerCharacter` | `charId 0x18 m_skinId 0x68` |
| `CharSkinData` | `portraitId 0x58 tmplId 0x98` |
| `AutoChessVariantSkinStyle` | `_skinId 0x18 m_loadedSkinId 0x20 m_isSpec 0x28` |
| `AutoChessShopDataModel` | `level 0x18 currentCoin 0x1C upgradePrice 0x20 refreshPrice 0x24 goodsType 0x28 freeRefreshCnt 0x2C goods 0x38` |
| `AutoChessBattleStoreInfo`（服务器报文） | `level 0x10 coin 0x14 upgradePrice 0x18 refreshPrice 0x1C goodsType 0x20 freeRefreshCnt 0x24` |
| `ShopData`（本地） | `level 0x10 currentCoin 0x14 upgradePrice 0x18 refreshPrice 0x1C goodsType 0x20 freeRefreshCnt 0x24` |
| `AutoChessBattleChessBondInfo`（服务器） | `bondIdentifier 0x10 stackPersistCnt 0x14 stackTmpCnt 0x18 charCnt 0x1C isActive 0x20` |
| `AutoChessBattleUIViewModel` | `_viewSkinId_k__BackingField 0xD0` |
| `AutoChessBattleUIController` | `_skinStyle 0xA8 lastLoadedSkinId 0x158 appliers 0x160` |

---

## 4. 各功能实现配方

### 4.1 干员无敌
`Entity.set_hp` detour：写入值 < 当前值 → 丢弃（或写回原值）。只对玩家侧单位生效（用 `SafeCharData(self)` 判 `charId` 前缀 `char_`）。

### 4.2 无限技力
`Entity.set_sp` 同理；`get_maxSp` 可放大上限。

### 4.3 无限卡牌
`Deck.Card.get_remainingCnt` 返回值固定大值；`get_readyToSpawn` 恒 true；`set_state` 忽略“进入弃牌/消耗”。

### 4.4 无限费用
`BattleController.GetCost` 返回大值；`SetCost` 写 0；同时处理 `ObscuredInt`（见 §7）。

### 4.5 无再部署
`get_respawnRemainingTime` 返回 0、`get_respawnValid` 返回 true、`get_respawnProgress` 返回 1。

### 4.6 属性倍率 / 精确值
`Attributes.GetValue(type)`：`type` 命中 ATK/DEF/RES/ASPD 时，`orig` 结果按倍率放大；若 `*Abs >= 0` 则直接返回绝对值（绝对值优先）。

### 4.7 攻速
`BattleFormula.CalculateAttackInterval(battle, aspd)`：`orig / mul`；`aspdAbs` 生效时跳过。

### 4.8 战斗倍速
`BattleController.set_timeScale(v)`：记录“游戏自己的值”`g_gameTs`，在 `ArkBattleLive()` 为真时替换成 `v*mul`；离开战斗时用 `g_gameTs` 恢复。
另钩 `UnityEngine.Time.set_timeScale` 兜底（全局），同样受 `ArkBattleLive()` 门禁。

### 4.9 杀戮光环
遍历敌人表（`ArkGcEnumObjects` 已禁用，改走 `BattleController` 的敌人列表字段）→ 对每个敌人调 `Entity.Suicide`。

### 4.10 立即胜利
`BattleController.FinishGame(3 参)` 或 `MarkAlwaysWinWhenFinish(1)`。

### 4.11 换肤
```
读：PlayerCharacter.get_skinId / SharedCharData.get_skinId / 卡片 viewmodel.get_skinId
    → 命中规则 → SkinStrFor(ri)（钉住的托管字符串）
写：SkinWriteThrough()：遍历 PlayerData.m_data(0x20).troop(0x30).chars(0x28)
    → PlayerCharacter.tmpl(0x50) 的 PlayerCharPatch.skinId(0x10)
    → 同时写 ChessSquad.skinId(0x38) / skinData(0x48) / slot
    → 每次改动前 SkinSnapAdd 记录原值，可整体/单角色还原
```
清除单个角色：删规则 → 遍历快照只还原该 charId 的对象（kind 1/2 的 `+0x18` 是 charId）→ 失效 `g_rulePortrait` / `g_pmap` → 重建哈希 → 写配置。

### 4.12 卫戍盟约
`AcSelfScenePlayerData()` 拿自己那份 `ScenePlayerData` → 读 `GetBondStackCount` 列表 → 设置时调 `AddBondCount(bondId, delta, isTmp, out)`，倍率由 `g_traitBondAdd` 控制加层事件的放大倍数。

### 4.13 手机控制台
`deploy_web.cpp`：`WSAStartup` + 监听 `web.port`(默认 8791) → 解析 `GET/POST` → 路由到 `ArkWebCmdXxx`（只置 flag）或 `ArkWebQuery`（同步等结果，带超时）。
页面 `page.html` 由 `tools/pack_page.py` XOR 打包成 `page_blob.h`，`MobileHtml()` 首次访问解码。

---

## 5. 配置文件与格式

`arktools.ini`（**与 DLL 同目录**；路径解析顺序：`%TEMP%\arktools_dir.txt` 里的目录 → `ARKTOOLS_DIR` 环境变量 → 模块目录 → 工作区 `E:\ark-test`）：

```ini
; 根级：战斗设置（程序维护，手动改也认）
inv / sp / cards / cost / redeploy
atkOn atk defOn def resOn res speedOn speed aspdOn aspd
atkAbs defAbs aspdAbs      ; -1 = 关闭
themeOn=0                  ; 主题总开关（默认关；本版不写主题）

[Skins]
enable=1
char_499_kaitou=char_499_kaitou@epoque#37
```

写入规则（**必须遵守**）：只替换自己的根级键与自己的段，保留启动器的键与其它段；根级键永远写在第一个 `[` 之前。历史 bug：把根级键追加到文件末尾（落在 `[Theme]` 段里）→ 出现多条 `themeOn=`，开关行为不确定。

其它文件：
- `acthemes.tsv`：主题缓存（主题功能停用后不再更新）
- `actheme_sel.txt`：旧主题选择文件（仅兼容读取）
- `theme_off.txt`：存在即停用主题逻辑

---

## 6. Web API

| 路由 | 方法 | 参数 | 作用 |
|---|---|---|---|
| `/` | GET | — | 控制台页面 |
| `/api/status` | GET | — | 状态 JSON（`state/msg/rules/skinOn/skinMsg/cards/enemies/themeOn`） |
| `/api/chars` | GET | — | 干员列表（游戏线程查，同步等待） |
| `/api/skins` | GET | `char` | 某干员的皮肤列表 + 当前选择 |
| `/api/skin` | POST | `char`,`skin` | 设置单角色皮肤 |
| `/api/skin_clear_one` | POST | `char` | 清除单角色换肤 |
| `/api/skin_clear` | POST | — | 清空全部换肤配置 |
| `/api/skin_on` | POST | `on` | 换肤总开关 |
| `/api/skin_latest` | POST | — | 一键最新 |
| `/api/ac_bond` | GET | — | 盟约列表（含 boost） |
| `/api/ac_bond_set` | POST | `bond`,`n`,`tmp` | 设某条盟约层数 |
| `/api/ac_bond_boost` | POST | `n` | 叠层倍率 |
| `/api/b/state` | GET | — | 战斗状态 |
| `/api/b/set` | POST | `key`,`v` | 战斗开关/数值 |
| `/api/b/kill` `/api/b/win` | POST | — | 杀戮光环 / 立即胜利 |
| `/api/b/scan` `/api/b/list` `/api/b/deploy` `/api/b/spawn` | POST/GET | — | 部署实验（调试用） |

---

## 7. 必须知道的运行时细节

1. **GC 看不见手动映射模块的 data 段**：所有跨调用持有的托管字符串/对象必须 `ArkGcPin`（`core/gcobj.h`）。忘记钉住 → 用一阵子后“跳到堆地址执行”崩。
2. **`ArkGcEnumObjects` 是硬禁用**（返回 -5）：不能枚举托管对象；改走游戏自己的 List/Dict 字段或钩子捕获的实例。
3. **字段写入优先 `il2cpp_field_set_value`**（带写屏障）；不得已直接写偏移时，值必须是已钉住的对象。
4. **`ObscuredInt`**：费用相关字段是 20 字节混淆结构，`0x10` 是 key、`0x14` 存密文；直接写明文会被游戏读成乱值。必须走 `.ctor` / `GetDecrypted`。
5. **日志**：句柄常驻，500ms flush；崩溃前的最后几百毫秒可能丢日志，**不要**用它做精确时序判断。
6. **detour 约束**：函数头需 ≥12 字节可重定位；RIP 相对/rel8/rel32 都支持；装到错函数会直接把游戏改坏，所以 RVA 兜底默认关闭（`g_rvaFallback`）。
7. **启动器不可 strip**：`ArkTools.exe` 尾部是 `[mapper 二进制][ARKMAP01][off(8)][size(8)]`，剥离会破坏“内置映射器”。重新打包用 `tools/pack_launcher.py <base.exe> <map_dll_x64.exe> <out.exe>`。

---

## 8. 游戏更新后的流程

### 步骤 0 — 备份
```powershell
copy dist\ArkTools\arktools.dll tools\arktools_prev.dll /y
copy dump.cs dump_prev.cs /y
copy "<游戏>\GameAssembly.dll" GameAssembly_old.dll /y
```

### 步骤 1 — 得到新 `dump.cs`

**首选：Il2CppDumper**
```powershell
Il2CppDumper.exe "<游戏>\GameAssembly.dll" "<游戏>\Arknights_Data\il2cpp_data\Metadata\global-metadata.dat" out_new
# 产出 out_new\dump.cs（约 60–70MB）与 script.json
```
- `dump.cs` 每行 `// RVA: 0x... VA: 0x...` 后面紧跟方法签名
- 类定义里字段带 `// 0xNN` 偏移

**备选：只有新 `unitysdk`（头文件包）时**
```powershell
python E:\ark-test\tools\extract_sdk.py <新sdk目录> > tools\sdk_report.txt
# 头文件里每个方法都有 #define XXX_OFFSET UNITYSDK_OFFSET(0x...)，字段注释带偏移
```
没有 metadata 或加密时只能靠这个；两者都给就用 dump.cs 交叉验证。

### 步骤 2 — 差分
```powershell
python tools\diff_dump.py dump_prev.cs dump.cs      # 列出新增/删除/改名的方法
```

### 步骤 3 — 反查与核对
```powershell
python tools\find_rva.py 0x29A67D0        # 旧 RVA 现在落在哪个方法（打印类/签名/偏差）
python tools\cls_at.py 361302             # 打印该行所属类的完整字段表
python tools\disasm_rva.py 0x29A67D0 60   # 反汇编确认函数序言（是否仍可 detour）
python tools\find_callers_rva.py 0x29A9030 # 找调用点（方法被内联/改名时定位新入口）
python tools\pe_exports.py 0x4C41B6       # 异常地址落在哪个导出函数附近
```

### 步骤 4 — 改代码
- 反射优先的功能：**通常不用改**（类/方法名不变即可）
- 需改的只有：RVA 兜底常量（`battle_tools.cpp` / `deploy_lab.cpp` 里的 `0x...`）、结构体偏移常量、以及方法改名后的 `FindMethodEx` 名字
- 偏移变了就同步本文件 §3 的表

### 步骤 5 — 构建与自检
```powershell
$env:PATH="D:\mingw64\bin;$env:PATH"
powershell -NoProfile -ExecutionPolicy Bypass -File E:\ark-test\ArkTools\build.ps1
python E:\ark-test\ArkTools\tools\pack_page.py --verify     # identical: True
cd E:\ark-test\ArkTools; g++ -O1 -std=c++17 -o test\hook_selftest.exe test\hook_selftest.cpp build\il2cpp_hook.o -Iil2cpp_core\src -static -Wl,--gc-sections; .\test\hook_selftest.exe   # 结果: PASS
copy arktools.dll E:\ark-test\dist\ArkTools\arktools.dll
```

### 步骤 6 — 进游戏按日志验收

| 功能 | 日志关键字 | 期望 |
|---|---|---|
| 引导 | `[mod] 构建时间：` | 与编译时刻一致 |
| API 解析 | `il2cpp exports resolved: 107` | 数量不为 0 |
| 无敌 | `[bt] set_hp 钩子 = 0x` | 非 0 |
| 费用 | `[bt] GetCost 钩子` / `SetCost 钩子` | 非 0 |
| 卡牌 | `[bt] 卡牌读时钩子:` | 五个都非 0 |
| 攻速 | `[bt] 攻速间隔钩子` | 非 0 |
| 换肤 | `[skin] GetSkinId 钩子` / `UI LoadCharUISkinState 钩子` | 非 0 |
| 换肤命中 | `[skin] 出图替换` / `[skin] 命中` | 出现且 id 正确 |
| 盟约 | `[ac] 盟约钩子(反射) count=... active=... add=...` | 三个都非 0 |
| 崩溃取证 | `[guard] 崩溃取证已安装` | 出现 |

---

## 9. 禁止事项与历史失败记录（重要）

### 9.1 数据层写入（卫戍主题）
写 `ScenePlayerData.autoChessSkin(+0x30)` 或 `StaticScenePlayerData.autoChessSkin(+0x28)`：写完 1–2 秒后游戏侧查皮肤表崩溃（`0xC0000005`，`0x5BD2C0A` 读 `[0+0x160]`，或 `Rip` 跳堆地址）。原因：`GetEffectiveSkinId → GetSkinData(id) → IsSkinVisible(data)` 中 `IsSkinVisible` **不判空**，游戏假定 id 一定来自服务器同步。

### 9.2 getter 伪造 id
从 `get_viewSkinId` / `GetBattleSkinId` 返回外部主题 id：预制体按旧主题建好、样式按新主题装 → 界面白块；`GetBattleSkinId` 还会被拿去查图标/语音 → 崩。

### 9.3 反复重载（振荡）
`_ApplyData` 每次把 `viewSkinId` 重置为服务器值，我们改回 → `_RefreshVariantSkin` 判定变化 → 反复 `Load` + 重建元素 → 十几秒后崩（`GameAssembly+0x49B303 / 0x6ED787C`）。
同一症状在“每次 `_ApplyData` 都写”“只写一次”“setter 接管”“加刹车”四种实现下都出现过，结论：**这条链在开战瞬间状态机不容外部改写**。

### 9.4 主动调用游戏 UI 方法
`ir::Invoke(g_mRefreshVariantSkin, controller, nullptr)` → 同一毫秒 `Rip=0`（跳到空函数指针）。**不要主动调游戏 UI 控制器方法**，只能改数据/字段，让游戏自己的循环消费。

### 9.5 在数据事件里写数据
在 `_ApplyData` 这类“数据变更回调”里写会触发通知 → 再回调 → 递归 → 栈溢出（`rsp` 每次退 0x1080，三条相同 `0xC0000005`）。要写就在游戏线程 tick 里写。

### 9.6 悬垂指针
- **（旧版未修）** `BattleController` 缓存（`g_bcCached`）在战斗结束后被回收 → `ArkBattleLive()` 读已释放内存（`cmp (%rax),%rdx`），表现为从基建回主界面时闪退。
- **（旧版未修）** 离开战斗后 `g_battleUiRef / g_acViewModelRef / g_styleInst / g_snap[]` 都可能悬垂，下一次解引用有崩溃风险。
- 若要修：解引用前加 `ReadProcessMemory` 探活（对象 + klass + vtable），并在离开战斗时清空这些缓存。

### 9.7 其他踩过的坑
| 坑 | 现象 | 处理 |
|---|---|---|
| detour 序言含 `7x rel8` | `rel insn without reloc support; abort detour` | 框架已支持 rel8→rel32 重定位 |
| 剥离启动器 | `[x] 未找到内置映射器` | 尾部索引必须保留，重新打包 |
| 枚举托管对象 | `ArkGcEnumObjects` 返回 -5 | 改走游戏 List/Dict |
| `TryGetCharSkin` 批量调用 | 抛托管异常把游戏带走 | 只用 `TryGetSkinListByCharId` 做存在性验证 |
| 服务器下发数据本地改写 | 显示变了但购买失败/被覆盖 | 金币/商店属服务器权威，不做 |
| 日志 flush 500ms | 崩溃前末尾日志可能丢 | 不要精确到毫秒推断时序 |
| `__TIME__` 做构建戳 | 只反映单文件编译时间，误判版本 | 读自身 PE 头 `TimeDateStamp` |

---

## 10. 工具清单（`E:\ark-test\tools\`）

| 脚本 | 用途 |
|---|---|
| `find_rva.py 0x<RVA>` | dump.cs 里反查：该 RVA 落在哪个类的哪个方法、相对偏移多少 |
| `cls_at.py <行号>` | 打印 dump.cs 某行所属类的完整字段表（含偏移） |
| `diff_dump.py <old> <new>` | 两个 dump.cs 方法级差分 |
| `extract_sdk.py <sdk目录>` | 从 unitysdk 头文件提取全部 `UNITYSDK_OFFSET` 与字段偏移 |
| `disasm_rva.py 0x<RVA> [n]` | 反汇编 GameAssembly 指定 RVA（capstone，带文件偏移换算） |
| `disasm_own.py <dll> 0x<RVA>` | 反汇编我们自己的 DLL（定位崩溃 RVA） |
| `pe_exports.py 0x<RVA>` | 查该地址最近的导出符号 |
| `find_callers_rva.py 0x<RVA>` | 扫 `.text` 找直接 `call` 该地址的位置并标注所属方法 |
| `cmp_markers.py` | 对比两个 DLL 的功能标记字符串（判断版本差异） |
| `pack_page.py` | `page.html` → `page_blob.h`（`--verify` 校验） |
| `clean_ini.py` | 清理 `arktools.ini` 的重复键与段内根级键 |
| `ArkTools\tools\pack_launcher.py` | 重新打包启动器（base.exe + 映射器 + 尾部索引） |
| `ArkTools\tools\strip_keep_mapper.py` | 只剥离符号、保留尾部映射器的工具 |

---

## 11. 交付前检查清单

- [ ] `build.ps1` 无 error，`[OK] arktools.dll`
- [ ] `pack_page.py --verify` → `identical: True`
- [ ] `hook_selftest.exe` → `结果: PASS`
- [ ] 复制到 `dist\ArkTools\arktools.dll`，记录链接时间与 sha256
- [ ] 完全重启游戏，日志首行构建时间与部署文件一致
- [ ] 逐项过 §8 步骤 6 的日志表
- [ ] 切场景（基建 ↔ 主界面）、进出战斗各一次，确认无崩溃记录
