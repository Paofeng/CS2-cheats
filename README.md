[逆向笔记-工具版.md](https://github.com/user-attachments/files/35906054/-.md)
# CS2 逆向结论（一手实测）

> 全部结论均为外部只读实测，工具能跑通 = 偏移有效。游戏更新后 dumper 重新生成 JSON，工具自动适配。

## 1. 实体系统

- 实体列表入口：`client.dll + dwEntityList`（dumper 全局偏移）；
- 结构：256 个 chunk × 每 chunk 512 个 identity（步长 **0x70**），覆盖 131072 槽位；
- identity 里的句柄 → 实体索引公式：`(handle & 0x7FFF) + 5119`；
- 玩家过滤：血量 1~100 且队伍 T(2)/CT(3)；hp/team 相邻可一次 RPM 读回。

## 2. 关键偏移（client.dll，实测版本）

| 字段 | 偏移 | 说明 |
|---|---|---|
| m_hController | 0x14BC | 玩家 → 控制器（档案） |[README.md](https://github.com/user-attachments/files/35906056/README.md)

| m_sSanitizedPlayerName | 0x878 | 控制器上的名字（UTF-8） |
| m_iHealth / m_iTeamNum | 相邻 | 一次读回，过滤用 |
| m_entitySpottedState | 0x1EB8 | 雷达侦察状态 |
| m_bSpottedByMask | 0xC | 掩体判断备用数据（bit=谁 spot 了它） |
| m_vecViewOffset | 0xF60 | 眼睛相对脚底（射线起点） |
| m_pWeaponServices | 0x12F0 | → m_hActiveWeapon 0x60 |
| m_iClip1 | 0x1928 | 当前弹匣 |
| m_iRecoilIndex | 0x1A64 | 压枪发数 |
| m_iShotsFired | 0x1EE8 | 总开枪数 |
| m_pAimPunchServices | 0x1598 | → m_vecCsViewPunchAngle 0x48（累计弹道） |
| m_angEyeAngles | 0x3630 | 视角（校准用） |

**C_PlantedC4**（已安放的 C4；C_C4 是未安放的，字段不同）：

| 字段 | 偏移 | 说明 |
|---|---|---|
| m_bBombTicking | 4744 | 走表标志（检测 C4 的唯一可靠特征） |
| m_flC4Blow | 4792 | 绝对爆炸时刻（基于游戏时间） |
| m_flTimerLength | 4800 | C4 总时长（40 秒） |
| m_nBombSite | 4748 | 炸弹点编号（交叉验证） |

## 3. 时间与全局

- **CS2 的 `dwGlobalVars` 全局里存的是指针**（不是对象），要先解引用一层；CS:GO 时代是对象，这里变了；
- 解引用后 `+0x00` = realtime（挂钟秒，实测有效，用于 C4 差值计时）；
- `+0x10` curtime 实测恒 0（CS2 布局与 CS:GO 不同，已弃用）；地图名 `+0x188` 也失效；
- engine2.dll 的 `dwNetworkGameClient + 920` 读出垃圾值（不是 tick），未继续验证；
- **结论**：本工具时间源 = realtime 差值计时（与游戏时钟无关，本地对局足够）。

## 4. 地图几何管线（掩体判断）

```
vpk → 资源容器(*_c) → 两代网格格式 → 三角形 → BVH → Möller-Trumbore 射线
```

- **VPK v2**：魔数 0x55AA1234，目录树 12+16 偏移起（前 16 字节是 md5 段），条目 18 字节，尾 term 0xFFFF；部分官方图树尾有截断条目（容错跳过即可）；
- **资源容器**：标准头 16B（hdrVer=12）+ 12B 块表；worldnode 文件头部还有 16 字节外层前缀；
- **老格式**：`MDAT` + `MBUF`（VBIB 自包含：buffer offset/count + ElementCount/stride/属性表）；
- **新格式**：`MVTX`（顶点块）+ `MIDX`（索引块）+ `CTRL`（**KV3 v5** 描述）+ `MDAT`；buffer 描述在 `embedded_meshes → m_vertexBuffers/m_indexBuffers`（m_nBlockIndex→块表下标、m_nElementCount、m_nElementSizeInBytes、m_bMeshoptCompressed/m_bCompressedZSTD、m_inputLayoutFields[m_pSemanticName/m_Format/m_nOffset]）；
- 解压：meshopt vertex/index codec、zstd（单文件 zstddeclib.c）；
- 成果：de_dust2 517/517 nodes、450 万三角形；40 张官方图缓存约 3.7GB。

## 5. KV3 v5 二进制格式（一手实测，文档没写清的坑）

- 头：magic `0x4B563305` + GUID 16B + compression（0无/1 LZ4/2 zstd）→ v2+ 段 → **v4 段只有一个字段 countBytes2**（sizeBlockCompressedSizes 在 v5 实测不存在）→ v5 段（uncB1/compB1/uncB2/compB2/b1c1~b1c8/countNodes/obj2/countArrays/countArrayElements）；
- **验证恒等式**：uncB1+uncB2 == 未压缩总、compB1+compB2 == 压缩总；
- buffer1（辅助）：bytes1|bytes2|bytes4|bytes8；bytes4 第一个 int = 字符串数量；v5 字符串表在 bytes1 段开头；
- buffer2（主）：objLens 表（每 object 成员数）| bytes1|bytes2|bytes4|bytes8 | **types 表** | trailer 0xFFEEDD00；
- **★对齐只在 lane 存在（count>0）时做**（无条件对齐会让 types 段错位 4~8 字节）；
- type 字节：bit0x80=flag 跳 1 字节、bit0x40=再跳 1 字节、低 6 位=类型（枚举见 kv3.cpp：NULL=1…UINT32_ONE=27）；
- ARRAY_TYPE_BYTE_LENGTH(24)/AUXILIARY_BUFFER(25) 的数组长度是 1 字节；ARRAY_TYPED(10) 是 4 字节；typed array 元素类型只读一次；普通 ARRAY 元素无名字，仅 object 成员读 string index；
- LZ4 = 单 block 解码（match 可回指已输出区）。

## 6. 工具红线（项目边界）

- 纯外部只读（ReadProcessMemory）；不写内存、不移动鼠标、不注入；
- 明确拒绝过：自瞄/准心跟踪/穿墙（noclip）——写内存行为，做不到也不做；
- 数据文件：`config\` 相对路径；`kMapsDir`（游戏目录）是唯一绝对路径。

# CS2 练枪辅助 —— 使用说明书

> 纯外部只读工具（ReadProcessMemory + GDI 覆盖层）。不写内存、不动鼠标、不注入。
> 定位：练枪辅助（信息显示），不是作弊。

## 一、启动

1. **先启动 CS2**（进大厅或对局都行）——dumper 要附加游戏进程才能生成偏移 JSON；
2. 再运行 `ConsoleApplication1.exe`；
3. 黑窗自动跑 dumper → 解析偏移 → 附加进程 → 覆盖层出现（约几秒）。

> 报 `JSON not found` = 游戏没开，先开游戏再跑。

## 二、功能一览

| 功能 | 说明 |
|---|---|
| 玩家 ESP | 敌人绿框、队友蓝框；框左血条+血量；头顶名字；金框+锁定`+` = 离准星最近的目标 |
| 追踪线 | 屏幕中心 → 最近敌人的线，按距离显示米数/像素距离/评分 |
| 压枪辅助 | 屏幕下方 30 发弹道预览 + 剩余子弹 + 偏差 DEV（度）；内置模板 + 实测 ini |
| 掩体判断 | spotted 雷达数据 + 地图几何射线双重判定；被墙挡住的敌人画灰色虚线框 |
| C4 倒计时 | 中上方大字 `C4 mm:ss`，剩余 <10 秒变红 |
| 日志面板 | 300 行环形缓冲；SAVE 导出、UP/DN 翻页、CLS 清空 |
| 性能 | GDI 资源缓存、批量 RPM、30fps、低于普通优先级（游戏不掉帧） |

## 三、快捷键

| 按键 | 功能 |
|---|---|
| F7 | 压枪辅助开关 |
| F8 | 重新校准弹道（按住打一梭子，松开保存到 ini） |
| HOME | 面板显示/隐藏 |
| = (等号) | 校准热键（可在 display.ini 改） |

热键配置：`config\display.ini`（`mods=0 vk=187` 这类，vk 是虚拟键码）。

## 四、面板

- 左侧按钮：EspMode（显示模式）、热键提示、最小化；
- **Log 页**：日志列表；SAVE 导出到 `log_export.txt`、UP/DN 翻页、CLS 清空、GEO 重新加载掩体几何（地图换了/缓存更新后点这个）。

## 五、目录结构

```
x64\Release\
├── ConsoleApplication1.exe   ← 主程序
├── cs2-dumper.exe            ← 偏移自动适配（游戏更新后自动重跑）
├── output\                   ← dumper 生成的偏移 JSON（自动）
└── config\                   ← 数据目录
    ├── recoil_pattern.ini    ← 实测弹道（F8 校准自动生成）
    ├── display.ini           ← 热键配置
    ├── mesh_dump.exe         ← 地图几何提取器（自动调用）
    ├── *_geo.bin             ← 官方图几何缓存（40 张，约 3.7GB）
    └── geo_gen.log           ← 几何生成日志
```

整个目录随便挪（U 盘/别的机器都行），config 和 exe 的相对关系不变就能用。
唯一例外：地图目录是绝对路径（代码里 `kMapsDir`），换机器要改一行。

## 六、注意事项

1. **只读工具**：不要提出自瞄/写内存/移动鼠标类需求（项目红线，做不了（ps：其实是懒得写XD））；
2. 几何缓存首次生成大图要几十秒（后台自动补，一次性的）；
3. 掩体判断在新格式官方图（dust2/inferno/mirage 等 40 张）全图生效；枪战图无缓存时自动降级；
4. 练枪图（创意工坊）不维护战绩数据，无战绩显示；
5. **线上慎用**：任何外部工具都有风险，本工具定位是本地练枪。
