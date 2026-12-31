# CS2-All —— CS2 外部 + 内部辅助

CS2 的自用辅助工具：**外部程序**（ESP 覆盖层 + 控制面板 + 自瞄/压枪/扳机）+ **内部 DLL**（写 usercmd：连跳、自动加速、AntiAim、第三人称、FOV）。

**提示：本项目引用了:**
[a2x's Project]:[Cs2-dumper](https://github.com/a2x/cs2-dumper)
~~(**（啊二叉（a2x）developer power!!!!）（！？强强？！）**)~~

> 建议仅限本地/离线研究与自用；不建议线上使用，使用后果自负。
> 逆向结论与偏移笔记见 [逆向笔记-工具版.md](逆向笔记-工具版.md)。

## 目录结构

```
CS2-All.slnx                 VS 解决方案（三个项目）
dll/                         内部 DLL（dllmain.cpp / dll-single.vcxproj）
external/                    外部主程序（ConsoleApplication1.cpp）
injector/                    手动注入器（injection.cpp）
x64/Release/                 运行目录（.gitignore 忽略，不入库）
 ├─ ConsoleApplication1.exe    外部主程序（启动时自动注入 dll-single.dll）
 ├─ dll-single.dll             内部 DLL
 ├─ cs2-dumper.exe             偏移 dumper（外部启动时自动跑）
 ├─ injection.exe              可选：手动注入器
 ├─ output/                    偏移 JSON（offsets.json / client_dll.json …）
 ├─ config/settings.ini        开关与参数
 ├─ config/display.ini         热键
 ├─ config/mesh_dump.exe      地图几何提取器（自动调用）
 ├─ config/*_geo.bin           地图几何缓存（40 张约 3.7GB，本地生成）
 └─ log/                       ext_log.txt / dll_log.txt
```

## 构建

用 Visual Studio 打开 `CS2-All.slnx`，选 `Release | x64`，生成三个项目（external / dll / injector），把产物复制到 `x64\Release\`。命令行：

```powershell
msbuild external\ConsoleApplication1.vcxproj /p:Configuration=Release /p:Platform=x64
msbuild dll\dll-single.vcxproj             /p:Configuration=Release /p:Platform=x64
msbuild injector\injection.vcxproj         /p:Configuration=Release /p:Platform=x64
```

## 运行

1. 启动 CS2（大厅或对局都行）——dumper 要附加进程才能生成偏移。
2. 运行 `x64\Release\ConsoleApplication1.exe`：自动跑 `cs2-dumper.exe` → 解析 `output\offsets.json` 与 `output\client_dll.json` → 附加进程（仅读内存）→ 自动注入同目录 `dll-single.dll` → ESP 覆盖层 + 控制面板出现。
3. 自动注入失败时，可用 `injector\injection.exe` 手动选择 `dll-single.dll` 注入 `cs2.exe`。

> 报 `JSON not found` = 游戏没开，先开游戏再跑。

## 热键（默认值，可在 Hotkey 页重绑）

| 按键 | 功能 |
|---|---|
| DEL | ESP 总开关 |
| HOME | 面板显示/隐藏（固定） |
| MOUSE4（鼠标侧前键） | Rage 模式开关 |
| F5 | BunnyHop 开关 |

热键保存在 `config\display.ini`（`[Hotkey] mods= vk= ragevk= bhopvk=`）。

## 面板（8 页：General / Hotkey / Recoil / Log / Control / Move / AntiAim / Rage）

| 页 | 控件 |
|---|---|
| General | OVERLAY（总开关）、ANYAIM（队友也参与目标选择）、BOX（方框）、BONES（骨骼点云） |
| Hotkey | ESP 热键、RESET、Rage 热键、Bhop 热键、HOME 提示 |
| Recoil | RECOIL PATH（压枪路径预览）、对墙打一梭子自动存弹道、RESET 重新标定 |
| Log | 运行日志（SAVE 导出 / UP DN 翻页 / CLS / GEO 重新加载几何） |
| Control | AimMode、AM smooth、TRIGGER、Delay、Aim FOV 滑块 |
| Move | BunnyHop、AutoStrafe、Third Person、View FOV 滑块（0=关） |
| AntiAim | AA 开关、Yaw mode（Static / Jitter / Spin）、Yaw offset、Pitch（Off / Down / Up） |
| Rage | RageBot 开关（rage 模式：无视 FOV、一步锁头） |

## 外部程序功能（`external/`）

**ESP 覆盖层**
- 敌人/队友方框（不同颜色）、墙后灰色虚线框、最近敌人金色高亮
- 血条 + 血量数字、名字（墙后变灰）
- 骨骼点云（全部骨点 + 头部红点白芯）
- 最近敌人追踪线 + 距离（米）、锁定目标金色「+」与名字
- 准星到目标头部的 yaw/pitch 角度差
- C4 爆炸倒计时进度条（顶部大字，最后 4 秒闪烁）+ C4 位置方框与距离
- 压枪路径可视化（绿色轨迹线）

**逻辑**
- 实体扫描、名字读取（四层跳转）、C4 检测、骨骼投影
- 可见性：地图几何 BVH 射线 + spotted 雷达数据
- 目标选择：距离/屏幕距离评分 + 粘滞防抖
- 自瞄线程（4ms）：读头骨 → 平滑 → 写全局 `dwViewAngles`；FOV、平滑、RCS 偏移
- 开镜类武器请求开镜（经共享内存桥给 DLL）
- TriggerBot / RageBot：只做判定与日志，不模拟鼠标/不发键（不劫持客户端输入）

## 内部 DLL 功能（`dll/`）

通过共享内存 `Local\CS2CheatBridge_v1` 与外部交换开关与状态。

| 功能 | 说明 |
|---|---|
| BunnyHop | usercmd 的 jump 位；按住空格=自动连跳，松开=停；带落地预测 |
| AutoStrafe | usercmd 移动位 + 全局视角 yaw 限幅 ±6°，空中按速度侧移 |
| AntiAim | 写 usercmd 视角对象（pitch/yaw）：Static / Jitter(±180 交替) / Spin(+45°/seq)，Pitch 固定 ±89；带移动方向补偿（转头时仍按玩家按键方向走） |
| RCS | `ApplyRcs()` 写全局视角 |
| 第三人称 | CViewRender vtable slot → thirdperson handler + 直接写相机字段 |
| View FOV | pawn → cameraServices → `m_iFOV` / `m_iFOVStart` |
| 开镜 / 换弹 | usercmd 按钮位（`reqScope` → IN_ATTACK2；`reqReload` → 换弹） |
| Subtick 修正 | 代码保留（`SubtickInject / Fixup`），默认关闭 |

## 配置文件

- `config\settings.ini` — `[Toggles]`：overlay boxes bones anyaim recoilpath aimmode trigger bhop autostrafe aa aamode aayaw aapitch rage tp；`[Params]`：aimsmooth aimfov triggerdelay rcs vfov
- `config\display.ini` — 热键（`mods` / `vk` / `ragevk` / `bhopvk`）
- `output\offsets.json`、`output\client_dll.json` — dumper 生成（每次启动自动刷新）
- `config\*_geo.bin` — 地图几何缓存（缺失/过期时由 `mesh_dump.exe` 自动生成）

## 已撤掉 / 关闭的东西

- 外部所有输入劫持：`SendInput` 键盘鼠标、`mouse_event`、`dwForceJump` / `dwForceAttack` / `Attack2` / `Zoom` 全局写入 —— 已删除
- TriggerBot / RageBot 的自动开火与模拟左键 —— 已删除（只保留判定日志）
- 伪 subtick 注入（改 `CBaseUserCmdPB` repeated field）—— 关闭（曾导致崩溃）
- 不写 CCSGOInput 输入层（+0x250/+0x258）

## 已知/解决问题

- **✔解决** 注入：有一段时间 cs2 里 `LoadLibraryA` 返回句柄但模块不入模块表（DLL 没跑起来） 
- **✔解决** 第三人称：有 `tp exc A/B/C` 阶段日志，需确认哪一步抛异常
- **✔解决** 可见性：BVH 可能把敌人附近的小竖直面当墙 → 频繁判「墙后」→ 选不到目标 
- **?待查**bhop：落地那一 tick 摩擦 → 速度「一大一小」
- **✔解决**崩溃：历史上有 `client.dll+0x12355AF` / `client.dll+0x962A3A` 等 access violation dump（`crash*.mdmp` 不入库）
