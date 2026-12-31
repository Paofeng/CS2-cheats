// ============================================================================
// CS2 外部 ESP 辅助（单机练习版）
// ----------------------------------------------------------------------------
// 技术路线: 纯外部读取(ReadProcessMemory)，不注入游戏进程:
//   [cs2-dumper.exe] --生成 JSON--> [解析偏移] --读内存--> [扫描实体/读名字] --GDI/GDI+--> [Overlay 画框 + 控制面板]
//
// 文件结构总览:
//   1. 偏移与状态区   : dumper 路径、游戏偏移、全局状态变量
//   2. 内存工具       : ReadMemory / SafeReadString / IsValidName / FindJsonOffset
//   3. InitializeCheat: 跑 dumper → 解析 JSON → 附加 cs2.exe → 拿 client.dll 基址
//   4. EspWorkerThread: 独立线程, 每 800ms 全量扫描实体列表, 每 33ms 刷新画框数据
//   5. OverlayWndProc : 全屏透明置顶窗口(色彩键透明), GDI 画 ESP 框/血条/名字
//   6. RenderPanel    : 控制面板(GDI+ 分层窗口逐像素 alpha), 开关/热键/拖动
//
// 逆向关键结论(一手实测, 详见 CS2-逆向笔记.md):
//   - 实体列表: ges=[client+dwEntityList] → elist=[ges+0x10] → chunk=[elist+8*块号+8]
//   - identity 步长 = 0x70(不是 0x78!), 实体指针在 identity 偏移 0x00
//   - 玩家名字: pawn.m_hController 低 15 位 = 玩家槽位(1~10), controller 位于
//     entity index 5120+(槽位-1), 名字字段 m_sSanitizedPlayerName 是 CUtlString
//
// ⚠ 警告: 仅限离线 BOT 图 + sv_cheats 环境使用, 严禁带入任何官方服务器对局(VAC 不认"练枪")。
// ============================================================================

// ---------- Windows 头文件 ----------
#define WIN32_LEAN_AND_MEAN   // 裁剪 windows.h, 去掉不常用部分加快编译
#define NOMINMAX              // 禁用 windows.h 的 min/max 宏, 避免与 std::min/max 冲突

#include <windows.h>          // Win32 API 核心
#include <objidl.h>           // GDI+ 相关接口声明
#include <TlHelp32.h>         // 进程快照/模块枚举(CreateToolhelp32Snapshot)
#include <stdio.h>            // printf / sprintf_s
#include <stdarg.h>           // va_list(LogPrintf 可变参数)
#include <stdlib.h>           // system / malloc / free
#include <string.h>           // strstr / strlen / memcpy
#include <math.h>             // fabsf
#include <wchar.h>            // wcscmp 等宽字符函数
#include <vector>             // 画框列表/实体缓存
#include <thread>             // ESP 工作线程
#include <unordered_set>      // 全量扫描去重(seen)
#include <unordered_map>
#include <string>             // 玩家名字
#include <atomic>             // 线程安全的 ESP 开关标志
#include <algorithm>          // std::sort(BVH 构建)
#include <gdiplus.h>          // 面板绘制(抗锯齿/渐变/圆角)
#include <timeapi.h>          // timeBeginPeriod(1): 让 Sleep(4) 真的睡 4ms, 而不是默认 15.6ms

#pragma comment(lib, "gdiplus.lib")   // 链接 GDI+ 静态库
#pragma comment(lib, "winmm.lib")     // timeBeginPeriod/timeEndPeriod
using namespace Gdiplus;

// ========== 日志系统: 把 printf 重定向为 LogPrintf(控制台 + 面板日志页环形缓冲) ==========
// 面板 Log 页显示最近 300 条环形缓冲的尾部; 控制台输出保留(调试用)
#define printf LogPrintf

static CRITICAL_SECTION g_logLock;        // 环形缓冲锁(worker/main 多线程写, UI 线程读)
static char g_logBuf[300][256];           // 环形缓冲: 300 条日志
static int  g_logCount = 0;               // 已写条数(单调递增, 槽位 = count % 300)
static int  g_logPageOffset = 0;          // 日志页翻页偏移(0=最新页, 每页 12 条)
static char g_baseDir[MAX_PATH];          // 前置声明(exe 目录, 后面 InitPaths 里正式定义+初始化)
static FILE* g_logFile = NULL;            // 额外落盘日志: exe\log\ext_log.txt(与 dll 日志同目录)

static void LogPrintf(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    fputs(line, stdout);   // 控制台保留输出(与 printf 行为一致, 行缓冲)

    EnterCriticalSection(&g_logLock);
    if (!g_logFile && g_baseDir[0]) {
        char lp[MAX_PATH];
        _snprintf_s(lp, _TRUNCATE, "%slog\\ext_log.txt", g_baseDir);
        g_logFile = _fsopen(lp, "a", _SH_DENYNO);
    }
    if (g_logFile) { fputs(line, g_logFile); fflush(g_logFile); }
    char* slot = g_logBuf[g_logCount % 300];
    strncpy_s(slot, 256, line, _TRUNCATE);
    size_t L = strlen(slot);
    while (L > 0 && (slot[L - 1] == '\n' || slot[L - 1] == '\r')) slot[--L] = '\0';   // 单行显示
    g_logCount++;
    LeaveCriticalSection(&g_logLock);
}

// ---------- 路径(相对 exe 目录下的 config\ 子目录, InitPaths 在 main 开头初始化) ----------
// g_baseDir 的定义已提前到日志区上方(LogPrintf 落盘要用), 这里不再重复定义
static char kDumperDir[MAX_PATH];               // dumper 目录 = exe\config
static char kOffsetsFile[MAX_PATH];             // config\output\offsets.json(全局偏移 dwEntityList 等)
static char kClientDllFile[MAX_PATH];           // config\output\client_dll.json(类字段偏移 m_iHealth 等)
static char kDataDir[MAX_PATH];                 // 配置/数据目录 = exe\config(ini/geo/mesh_dump 都在这)

// exe 基准目录 + 各数据路径
// 查找顺序: 1) exe 所在目录\config; 2) 同级另一个构建目录(Debug<->Release)\config
// 这样 VS 里跑 Debug 也能自动用上 Release 目录里那份 config
static void InitPaths() {
    GetModuleFileNameA(NULL, g_baseDir, MAX_PATH);
    char* slash = strrchr(g_baseDir, '\\');
    if (slash) slash[1] = '\0';
    else g_baseDir[0] = '\0';

    char cfgA[MAX_PATH];
    _snprintf_s(cfgA, _TRUNCATE, "%sconfig\\", g_baseDir);
    const char* cfgDir = cfgA;
    if (GetFileAttributesA(cfgA) == INVALID_FILE_ATTRIBUTES) {
        // exe 目录没有 config → 试同级兄弟目录(Debug<->Release)
        char parent[MAX_PATH];
        strncpy_s(parent, g_baseDir, _TRUNCATE);
        size_t L = strlen(parent);
        if (L > 1) {
            parent[L - 1] = '\0';                       // 去掉末尾反斜杠
            char* s2 = strrchr(parent, '\\');
            if (s2) s2[1] = '\0';
        }
        const char* other = strstr(g_baseDir, "\\Debug\\") ? "Release" : "Debug";
        char cfgB[MAX_PATH];
        _snprintf_s(cfgB, _TRUNCATE, "%s%s\\config\\", parent, other);
        if (GetFileAttributesA(cfgB) != INVALID_FILE_ATTRIBUTES) cfgDir = cfgB;
    }

    _snprintf_s(kDumperDir, _TRUNCATE, "%s", cfgDir);
    // dumper 放在 config 的上一级(exe 构建目录), 与 config 平级
    // ★"config\" 是 7 个字符(strlen), 截掉后 kDumperDir = "...\Release\"
    {
        size_t L = strlen(kDumperDir);
        if (L > 7 && strcmp(kDumperDir + L - 7, "config\\") == 0) kDumperDir[L - 7] = '\0';
    }
    _snprintf_s(kOffsetsFile, _TRUNCATE, "%soutput\\offsets.json", kDumperDir);
    _snprintf_s(kClientDllFile, _TRUNCATE, "%soutput\\client_dll.json", kDumperDir);
    _snprintf_s(kDataDir, _TRUNCATE, "%s", cfgDir);
}

// ---------- 游戏偏移(每次运行 dumper 后从 JSON 重新解析, 版本更新自动适配) ----------
static DWORD64 g_dwEntityList = 0;            // 实体列表入口
static DWORD64 g_dwLocalPlayerController = 0; // 本地玩家 controller(档案) 指针
static DWORD64 g_dwLocalPlayerPawn = 0;       // 本地玩家 pawn(身体) 指针
static DWORD64 g_dwViewMatrix = 0;            // 视角矩阵(4x4, 用于世界坐标→屏幕坐标)
static DWORD64 g_dwViewAngles = 0;            // 视角角全局(pitch,yaw,roll — 自瞄写入用)
// ---------- 自瞄参数 ----------
static std::atomic<bool> g_aimbotEnabled{ true };   // 自瞄开关
static float g_aimbotFov = 10.0f;             // 触发 FOV(度): 目标与准星角度差超过就不跟(加大, 开镜更快锁上)
static float g_aimbotSmooth = 0.05f;          // 平滑: 每帧走剩余偏差的 95%(越小越快)
static bool  g_rcsEnabled = true;             // 压枪补偿(自瞄时减去累计后坐力)
static float g_rcsScale = 2.0f;               // 压枪补偿比例(CS2 标准 2.0: 视角上跳=punch×2)
// ---------- BunnyHop / AutoStrafe 参数 ----------
static std::atomic<bool> g_bhopEnabled{ false };       // BunnyHop 开关(Move 页)
static DWORD64 g_m_fFlags = 0;                         // C_BaseEntity::m_fFlags(FL_ONGROUND=1)
static DWORD64 g_m_hGroundEntity = 0;                  // C_BaseEntity::m_hGroundEntity(fFlags 不准时的兜底)
static std::atomic<bool> g_autostrafeEnabled{ false }; // AutoStrafe(空中自动加速, 会写视角)
// ---------- AntiAim / RageBot 参数(面板 AntiAim / Rage 页) ----------
static std::atomic<bool> g_aaEnabled{ false };       // AntiAim 开关
static std::atomic<int>  g_aaMode{ 0 };              // 0=Static 1=Jitter 2=Spin
static std::atomic<int>  g_aaYawOffset{ 0 };         // 偏航偏移(度) -180..180
static std::atomic<int>  g_aaPitchMode{ 0 };         // 0=Off 1=Down 2=Up
static std::atomic<bool> g_rageBotEnabled{ false };  // RageBot(自动射击) 开关
static std::atomic<bool> g_thirdPerson{ false };     // 第三人称肩视角(DLL 写 client.dll+0x255A698[slot])
static std::atomic<float> g_viewFov{ 0.0f };         // 视图 FOV 覆盖(0=关, 1..140)

// ---- 外部 ↔ 内部(DLL) 共享内存桥: 布局必须和 cs2-dllcheat\dll-single\dllmain.cpp 里的 CS2Bridge 一模一样 ----
#pragma pack(push, 8)
struct CS2BridgeExt {
    volatile LONG seq;
    LONG magic;            // 0x43325342
    LONG version;          // 1
    LONG bhop;
    LONG aimActive;
    float aimYaw, aimPitch;
    float forwardMove, sideMove;
    LONG dllAlive;
    LONG dllTicks;
    LONG dllFlags;
    LONG reserved[4];      // [0]=autostrafe [1]=rcs [2]=pattern [3]=scope
    LONG reqReload;        // 换弹请求(原来误用越界的 reserved[4], 正好是 groundZ 的 float 位 → 地面非 0 就自动换弹)
    LONG reqSubtick;       // 伪 subtick 注入开关(原来误用越界的 reserved[5], 正好是 groundValid)
    // ---- 落地预测的地面高度(外部射线求, DLL 只用这两个值算落地时刻) ----
    volatile float groundZ;      // 预测落点(xy)正下方的真实地面高度(静态 BVH + 动态 OBB, 不含烟雾)
    volatile LONG  groundValid;  // 1 = groundZ 可用
    volatile LONG  groundStamp;  // GetTickCount() 写入时刻(新鲜度)
    // ---- AntiAim / RageBot(外部面板写, DLL 读) ----
    volatile LONG aaEnabled;       // 反自瞄开关: 0=关 1=开
    volatile LONG aaMode;          // 0=Static 1=Jitter 2=Spin
    volatile float aaYawOffset;    // 基础偏航偏移(度)
    volatile LONG aaPitchMode;     // 0=Off 1=Down 2=Up
    volatile LONG rageBot;         // 自动射击(rage) 开关
    // ---- 第三人称 + 视图 FOV(DLL 应用) ----
    volatile LONG tpEnabled;       // 第三人称肩视角 0=关 1=开
    volatile float fovOverride;    // 视图 FOV 覆盖(0=关)
};
#pragma pack(pop)
static HANDLE g_hBridge = NULL;
static CS2BridgeExt* g_pBridge = nullptr;
static std::atomic<bool> g_aimActive{ false };         // 自瞄正在接管视角 → AutoStrafe 必须让位(否则互相写 dwViewAngles, 自瞄被当成"鼠标在动"而停手)
static std::atomic<bool> g_triggerEnabled{ false };   // 自动扳机开关(面板 Trigger 页)
static std::atomic<bool> g_scopeReq{ false };         // 触发侧请求开镜(DLL 通过 reserved[3] 读)
static std::atomic<bool> g_aimScopeReq{ false };      // 自瞄锁定侧请求开镜
static std::atomic<int>  g_localWeaponDef{ 0 };       // 本地武器 m_iItemDefinitionIndex(0=未知)
static bool IsScopedWeaponIdx(int idx) {              // AWP/SSG08/SCAR20/G3SG1/AUG/SG553
    switch (idx) { case 8: case 9: case 11: case 38: case 39: case 40: return true; default: return false; }
}
static void UpdateBridge() {
    if (!g_pBridge) {
        g_hBridge = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                       sizeof(CS2BridgeExt), L"Local\\CS2CheatBridge_v1");
        if (g_hBridge) g_pBridge = (CS2BridgeExt*)MapViewOfFile(g_hBridge, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CS2BridgeExt));
    }
    if (g_pBridge) {
        // Bhop 与 AutoStrafe 各自独立开关
        g_pBridge->bhop = g_bhopEnabled.load() ? 1 : 0;
        // 自瞄锁定期间临时把 AutoStrafe 位拉 0: 当前 cs2 里的 DLL 每 tick 读这个位,
        // 它一看到 0 就停下视角微摆 → 自瞄立刻能锁, 不用换 DLL、不用重启 cs2
        bool aiming = g_aimActive.load();
        g_pBridge->aimActive = aiming ? 1 : 0;
        g_pBridge->reserved[0] = (g_autostrafeEnabled.load() && !aiming) ? 1 : 0;
        g_pBridge->reserved[1] = g_rcsEnabled ? 1 : 0;   // 内部压枪开关(DLL 每 tick 读)
        g_pBridge->reserved[2] = 1;                       // 压枪模式: 1=自采弹道表 0=punch×2
        g_pBridge->reqSubtick = 0;                        // (关闭) 伪 subtick 注入 = 改 CBaseUserCmdPB 的 repeated field, 实测 1 分钟后 client.dll/panorama.dll 崩; bhop 改走 SendInput 脉冲
        // 开镜: 触发/自瞄只要请求, 由 DLL 读 m_bIsScoped 后按"按一次→松开"的边沿发 attack2
        g_pBridge->reserved[3] = (g_scopeReq.load() || g_aimScopeReq.load()) ? 1 : 0;
        // AntiAim / RageBot 面板参数(整块结构体对齐两侧同改, 见 CS2BridgeExt)
        g_pBridge->aaEnabled = g_aaEnabled.load() ? 1 : 0;
        g_pBridge->aaMode = g_aaMode.load();
        g_pBridge->aaYawOffset = (float)g_aaYawOffset.load();
        g_pBridge->aaPitchMode = g_aaPitchMode.load();
        g_pBridge->rageBot = g_rageBotEnabled.load() ? 1 : 0;
        g_pBridge->tpEnabled = g_thirdPerson.load() ? 1 : 0;
        g_pBridge->fovOverride = g_viewFov.load();
        if (!g_aimActive.load()) g_aimScopeReq.store(false);
        if (!g_triggerEnabled.load()) { g_scopeReq.store(false); g_pBridge->reqReload = 0; }   // Trigger 关时松换弹
        static DWORD lastBLog = 0;
        if (GetTickCount() - lastBLog > 2000) {
            lastBLog = GetTickCount();
            printf("[Bridge] bhop=%d autostrafe=%d aim=%d -> reserved0=%d\n",
                   (int)g_pBridge->bhop, (int)g_autostrafeEnabled.load(), (int)aiming, (int)g_pBridge->reserved[0]);
        }
    }
}
static std::atomic<bool> g_strafeActive{ false };      // AutoStrafe 正在转视角 → 自瞄的"鼠标让位"检测不能把它的 yaw 当成鼠标
static std::atomic<DWORD64> g_aimTargetEnt{ 0 };        // ESP 线程发布的自瞄目标实体(0=无); AimThread 消费
static std::atomic<float> g_aimNorm{ 999.0f };          // 当前视角到目标头的角度误差(度); rage 用它判断"已锁上"
// ---------- 自动扳机参数 ----------
static float g_triggerDelay = 90.0f;          // 扳机延迟(ms): 准星落在敌人框内后间隔
static float g_triggerRadius = 12.0f;          // 扳机触发半径(px): 准星离可见敌人头部屏幕点小于它才开火
static DWORD64 g_m_bIsScoped = 0;             // C_CSPlayerPawn::m_bIsScoped 是否开镜(7888)
static DWORD64 g_m_AttributeManager = 0, g_m_AttributeContainerItem = 0, g_m_iItemDefinitionIndex = 0;  // weapon→m_AttributeManager→m_Item→item def
static DWORD64 g_m_vecVelocity = 0;           // C_BaseEntity::m_vecVelocity 玩家速度(1072)
static float g_triggerMaxVel = 5.0f;          // 停稳阈值(单位/秒): 玩家速度低于它才算停稳
static DWORD64 g_dwGlobalVars = 0;            // 全局变量(读地图名 m_szMapName 用)
static DWORD64 g_dwForceJump = 0;             // buttons.json 的 client.dll.jump(force-button +jump 全局)
static DWORD64 g_dwForceAttack = 0;           // buttons.json 的 client.dll.attack(force-button 攻击全局, rage 开火用)
static DWORD64 g_dwForceAttack2 = 0;          // buttons.json 的 client.dll.attack2(开镜/副攻击, rage 自动开镜用)
static DWORD64 g_dwForceZoom = 0;             // buttons.json 的 client.dll.zoom(开镜全局, 与 attack2 一起写)
static DWORD64 g_engineBase = 0;              // engine2.dll 模块基址(游戏时间 tick 用)
static DWORD64 g_dwNetworkGameClient = 0;     // engine2.dll: CNetworkGameClient(全局, 内容可能是指针)
static DWORD64 g_m_iHealth = 0;               // C_BaseEntity::m_iHealth 血量
static DWORD64 g_m_iTeamNum = 0;              // C_BaseEntity::m_iTeamNum 队伍(2=T 3=CT)
static DWORD64 g_m_pGameSceneNode = 0;        // C_BaseEntity::m_pGameSceneNode 场景节点指针
static DWORD64 g_m_vecAbsOrigin = 0;          // CGameSceneNode::m_vecAbsOrigin 世界坐标
static DWORD64 g_m_vOldOrigin = 0;            // C_BasePlayerPawn::m_vOldOrigin 坐标兜底
static DWORD64 g_m_hController = 0;           // C_BasePlayerPawn::m_hController 控制器句柄
static DWORD64 g_m_sSanitizedPlayerName = 0;  // CBasePlayerController::m_sSanitizedPlayerName 名字(CUtlString)

// ---------- 压枪路径相关偏移 ----------
static DWORD64 g_m_pWeaponServices = 0;       // C_BasePlayerPawn::m_pWeaponServices 武器服务指针
static DWORD64 g_m_hActiveWeapon = 0;         // CPlayer_WeaponServices::m_hActiveWeapon 当前武器句柄
static DWORD64 g_m_iClip1 = 0;                // C_BasePlayerWeapon::m_iClip1 弹匣子弹数
static DWORD64 g_m_iRecoilIndex = 0;          // C_CSWeaponBaseGun::m_iRecoilIndex 后坐力索引(当前第几发)
static DWORD64 g_m_pAimPunchServices = 0;     // C_CSPlayerPawnBase::m_pAimPunchServices 后坐力服务指针
static DWORD64 g_m_vecCsViewPunchAngle = 0;   // CCSPlayer_AimPunchServices::m_vecCsViewPunchAngle 累计后坐力角
static DWORD64 g_m_iShotsFired = 0;           // C_CSPlayerPawnBase::m_iShotsFired 累计开枪数(每发+1)
static DWORD64 g_m_angEyeAngles = 0;          // C_CSPlayerPawn::m_angEyeAngles 视角角(开火瞬间被后坐力推走)

// ---------- 掩体判断(spotted 可见性)相关偏移 ----------
static DWORD64 g_m_entitySpottedState = 0;    // C_CSPlayerPawn::m_entitySpottedState(内嵌结构, 不是指针!)
static DWORD64 g_m_bSpotted = 0;              // EntitySpottedState_t::m_bSpotted(本地客户端汇总 bool)
static DWORD64 g_m_bSpottedByMask = 0;        // EntitySpottedState_t::m_bSpottedByMask(bit=哪个玩家 spotted 了它)

// ---------- 爆头点/射线起点偏移 ----------
static DWORD64 g_m_vecViewOffset = 0;         // C_BaseModelEntity::m_vecViewOffset(眼睛相对脚底偏移, 射线起点)

// ---------- 动态障碍(实体碰撞盒 + 烟雾)偏移 ----------
static DWORD64 g_m_pCollision = 0;            // C_BaseEntity::m_pCollision → CCollisionProperty*
static DWORD64 g_m_vecMins = 0;               // CCollisionProperty::m_vecMins(局部包围盒最小点)
static DWORD64 g_m_vecMaxs = 0;               // CCollisionProperty::m_vecMaxs(局部包围盒最大点)
static DWORD64 g_m_usSolidFlags = 0;          // CCollisionProperty::m_usSolidFlags
static DWORD64 g_m_nSolidType = 0;            // CCollisionProperty::m_nSolidType
static DWORD64 g_m_angAbsRotation = 0;        // CGameSceneNode::m_angAbsRotation(世界旋转角)
static DWORD64 g_m_bDormant = 0;              // CGameSceneNode::m_bDormant
static DWORD64 g_m_vSmokeDetonationPos = 0;   // C_SmokeGrenadeProjectile::m_vSmokeDetonationPos
static DWORD64 g_m_bSmokeEffectSpawned = 0;   // C_SmokeGrenadeProjectile::m_bSmokeEffectSpawned
static DWORD64 g_m_bDidSmokeEffect = 0;       // C_SmokeGrenadeProjectile::m_bDidSmokeEffect

// ---------- C4 爆炸倒计时 ----------
static DWORD64 g_m_flC4Blow = 0;              // C_PlantedC4::m_flC4Blow 绝对爆炸时刻(游戏时间, 与 realtime 不同钟, 仅诊断用)
static DWORD64 g_m_bBombTicking = 0;          // C_PlantedC4::m_bBombTicking 走表标志(1=C4 在倒计时)
static DWORD64 g_m_flTimerLength = 0;         // C_PlantedC4::m_flTimerLength C4 总时长(40 秒)
static DWORD64 g_m_nBombSite = 0;             // C_PlantedC4::m_nBombSite 炸弹点编号(0~4, 交叉验证用)
static float   g_c4BlowTime = 0.0f;           // 已安放 C4 的爆炸时刻(0=无 C4, 仅诊断)
static float   g_c4TimeLeft = 0.0f;           // C4 剩余时间(秒, 0=无 C4/已爆炸)
static float   g_c4PlantReal = 0.0f;          // 检测到 C4 走表的时刻(realtime, 差值计时起点)
static float   g_c4TimerLen = 40.0f;          // C4 总时长(读 m_flTimerLength, 兜底 40)
static float   g_c4PosX = 0.0f, g_c4PosY = 0.0f, g_c4PosZ = 0.0f;   // C4 世界坐标(爆炸物位置)
static bool    g_c4PosValid = false;          // C4 位置是否有效
static float   g_c4DistM = 0.0f;              // 玩家到 C4 的距离(米)
static int     g_c4ScreenX = -1;              // C4 屏幕投影坐标(-1=不可见)
static int     g_c4ScreenY = -1;

// HSV → RGB(彩虹色用)
static void HSVtoRGB(float h, float s, float v, int& r, int& g, int& b) {
    h = fmodf(h, 360.0f);
    if (h < 0.0f) h += 360.0f;
    float c = v * s;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    float rr = 0, gg = 0, bb = 0;
    if (h < 60.0f) { rr = c; gg = x; }
    else if (h < 120.0f) { rr = x; gg = c; }
    else if (h < 180.0f) { gg = c; bb = x; }
    else if (h < 240.0f) { gg = x; bb = c; }
    else if (h < 300.0f) { rr = x; bb = c; }
    else { rr = c; bb = x; }
    r = (int)((rr + m) * 255.0f);
    g = (int)((gg + m) * 255.0f);
    b = (int)((bb + m) * 255.0f);
}

// 全骨架统一变色: 60 档色相 PEN 缓存(亮芯 + 暗光晕), 整个骨架颜色随时间在色环上缓慢转动
static HPEN g_hueGlow[60] = { 0 };
static HPEN g_hueCore[60] = { 0 };
static void EnsureHuePens() {
    static bool inited = false;
    if (inited) return;
    inited = true;
    for (int i = 0; i < 60; i++) {
        int r, g, b;
        HSVtoRGB(i * 6.0f, 1.0f, 1.0f, r, g, b);
        g_hueCore[i] = CreatePen(PS_SOLID, 1, RGB(r, g, b));
        g_hueGlow[i] = CreatePen(PS_SOLID, 3, RGB(r * 20 / 100, g * 20 / 100, b * 20 / 100));
    }
}

// C4 倒计时颜色: 全程线性渐变(满时绿 → 爆时红, 中间自然经过黄橙) + 最后 4 秒闪烁
static COLORREF C4Color(float t) {
    float len = g_c4TimerLen > 1.0f ? g_c4TimerLen : 40.0f;
    float k = 1.0f - t / len;                  // 0=刚安包(绿) → 1=要炸(红)
    if (k < 0.0f) k = 0.0f;
    if (k > 1.0f) k = 1.0f;
    k = (float)pow((double)k, 1.3);            // 后段加速变红, 前段多留绿
    int r = (int)(80 + 175 * k);
    int g = (int)(220 + (50 - 220) * k);
    int b = (int)(120 + (50 - 120) * k);
    if (t <= 4.0f) {                           // 最后 4 秒闪烁(提醒冲刺)
        DWORD ms = GetTickCount();
        if ((ms / 300) & 1) { r = 255; g = 130; b = 30; }
        else { r = 255; g = 50; b = 50; }
    }
    return RGB(r, g, b);
}

// 掩体判断运行状态
static bool  g_spotDegraded = false;    // true=环境无 spotted 数据(练枪图常关雷达), 已降级: 全部按可见
static DWORD g_spotStartTick = 0;       // worker 首次观察时刻(降级计时)
static DWORD g_spotLastSeenTick = 0;    // 最近一次观察到 spotted 非零的时刻(0=从未)
static DWORD g_spotLogTick = 0;         // 诊断打印节流

// 压枪弹道表(度, [i][0]=水平偏移 [i][1]=垂直偏移): 优先实测 ini, 缺省内置近似模板
static float g_pattern[30][2];
static int   g_patternCount = 30;   // 有效发数(实测 ini 可能不满 30 发)
static std::atomic<bool> g_patternFromIni{ false };  // true = 弹道表来自 recoil_pattern.ini(面板提示用)

// 游戏 maps 目录仍是绝对路径(游戏安装位置, 不属于工具数据; 换机器改这里)
static const char* kMapsDir = "D:\\Steam1\\steamapps\\common\\Counter-Strike Global Offensive\\game\\csgo\\maps\\";

// 掩体判断几何模块的前置声明(实现定义在后面 GeoInit 处; InitializeCheat/worker 都要用)
struct GeoBvhNode { float mn[3], mx[3]; int left, right; int first, count; };
static bool g_geoReady = false;
static std::vector<float> g_geoTris;
static std::vector<GeoBvhNode> g_geoBvh;
static std::vector<int> g_geoLeafTris;
static void GeoInit(const char* geoPath);
static bool GeoInitRetry(const char* geoPath);   // 加载失败重试 3 次
static bool GeoRayBlocked(const float a[3], const float b[3]);
static float GeoRayHitT(const float a[3], const float b[3], bool* outBackface = NULL, float* outCos = NULL);   // 最近命中距离(-1=没挡)

static float g_recoilDevDeg = 0.0f;         // 当前发实际弹道 vs 模板偏差(度)

// ---------- 弹道采样器状态(worker 采样线程写, F8 热键/初始化重置) ----------
// ★提前声明到这里: InitializeCheat 加载 ini 成功时要把它置 true(启动即用, 不用每次校准)
static std::atomic<bool> g_recoilSamplerDone{ false }; // true = 已校准完成, 不再采样/落盘
static int    g_recoilLastShots = -1;         // 上一帧累计开枪数
static float  g_recoilSamples[30][2] = {};    // 本轮采样缓冲
static int    g_recoilSampleCount = 0;        // 本轮已采样发数
static DWORD  g_recoilLastShotTime = 0;       // 最近一次开火时间
static float  g_recoilBasePitch = 0, g_recoilBaseYaw = 0;   // 第 1 发的基准视角

// ---------- 连射发数跟踪(替代会振荡的 m_iRecoilIndex, 供状态栏/红点显示) ----------
static int    g_burstShots = 0;        // 当前连射第几发(停火 400ms 归零, 1 起)
static int    g_burstLastShots = -1;   // 上一帧累计开枪数
static DWORD  g_burstLastTime = 0;     // 上次开火时间

// ---------- 掩体判断(spot 位) ----------
static int    g_localSlotBit = 0;      // 本地玩家槽位对应的 spotted 位(0 起 = slot-1; 启动后不变)

// 前置声明(实现定义在后面 InitializeCheat 之后)
extern const float kAkPattern[30][2];                 // 内置近似弹道模板
void SavePatternToIni(const float pattern[30][2], int count);   // 实测弹道写 ini(打几发记几发)
bool LoadPatternFromIni(float pattern[30][2]);        // 从 ini 读实测弹道(成功返回 true)
static void ReloadGeo();                              // 重新获取遮挡关系(启动/Log 页 GEO 按钮调用)

// ---------- 数据结构 ----------
struct Vec3 { float x, y, z; };   // 三维坐标/向量(与游戏内存布局一致, 可整块 ReadMemory)

// 一个要画在屏幕上的框
struct Box {
    int x, y, w, h;      // 框的屏幕位置与尺寸
    int hp;              // 血量(画血条用)
    bool is_team;        // true=队友(蓝色) false=敌人(绿色)
    bool visible;        // true=无掩体遮挡(被 spotted, 正常画) false=墙后(灰色虚线)
    char name[128];      // 玩家名字(UTF-8)
    bool is_closest;     // 是否为离准星最近的敌人(追踪线终点, 金色高亮)
    float bx[128], by[128];  // 按骨骼 ID 索引的屏幕坐标(连线按 ID 取, 投影失败留空)
    bool  bv[128];           // 该骨骼 ID 是否投影成功
    int   boneCount;         // 骨骼总数(通常 111)
};

// 全量扫描阶段缓存的实体信息
struct EntityData {
    DWORD64 ent;         // 实体指针(pawn)
    int index;           // 实体索引(槽位号)
    std::string name;    // 玩家名字
};

// ---------- 游戏进程 / 窗口状态 ----------
static HANDLE   g_hProcess = NULL;        // cs2.exe 进程句柄(读内存用)
static DWORD64  g_clientBase = 0;         // client.dll 模块基址
static HWND     g_gameHwnd = NULL;        // 游戏窗口句柄(定位 overlay 用)
static int      g_screenWidth = 0, g_screenHeight = 0;   // 游戏客户区尺寸

// ---------- 线程共享数据 ----------
static std::vector<Box> g_boxList;        // 当前帧要画的框列表(worker 写, 渲染线程读)
static CRITICAL_SECTION g_boxListLock;    // 保护 g_boxList 的临界区

// 练枪追踪线共享数据(与 g_boxList 同一把锁保护)
static POINT g_closestScreen = { -1, -1 };// 离准星最近敌人的屏幕坐标(-1 = 无目标)
static int   g_closestDist = -1;          // 该敌人到准星的像素距离(-1 = 无目标)
static float g_aimDeltaYaw = 0.0f;        // 到目标头部的角度差: Yaw(度, 正=向左转)
static float g_aimDeltaPitch = 0.0f;      // 到目标头部的角度差: Pitch(度, 正=向上抬)
static bool  g_aimDeltaValid = false;     // 是否有角度差可显示
static bool  g_showAimDelta = true;       // 角度差 HUD 显示开关(仅显示, 不动视角)

// 压枪路径共享数据(本地武器信息, 同一把锁保护)
static int g_clipAmmo = -1;               // 当前武器弹匣子弹数(-1 = 未持枪)
static int g_recoilStep = 0;              // 当前弹道第几发(1 起; 0 = 未开火)

// ---------- ESP 开关与面板拖动状态 ----------
static std::atomic<bool> g_isEspEnabled{ true };  // ESP 总开关(原子, 跨线程)
static std::atomic<bool> g_showRecoilPath{ true }; // 压枪弹道显示开关(原子, 面板可切)
static std::atomic<bool> g_showBones{ true };      // 骨骼骨架显隐开关(原子, F6 切换)
static std::atomic<bool> g_showBoxes{ true };      // 玩家方框显隐开关(原子, 面板划纽)
static std::atomic<bool> g_anyAimMode{ false };    // AnyAim 模式: true=队友也参与最近计算
static bool   g_isDragging = false;               // 面板是否正在被拖动
static bool   g_dragTriggerDelay = false;         // 正在拖动 Trigger 页的延迟滑块
static bool   g_dragAimSmooth = false;            // 正在拖动通用页的 AimMode 平滑滑块
static bool   g_dragAimFov = false;               // 正在拖动 Control 页的 Aim FOV 滑块
static bool   g_dragViewFov = false;              // 正在拖动 Move 页的 View FOV 滑块
static POINT  g_dragOrigin = { 0, 0 };            // 拖动起始鼠标位置
static POINT  g_windowOrigin = { 0, 0 };          // 拖动起始窗口位置

// ---------- 面板与开关动画 ----------
static HWND   g_panelHwnd = NULL;         // 控制面板窗口句柄
static float  g_switchAnim = 1.0f;        // 开关滑块动画当前值(0~1)
static float  g_switchTarget = 1.0f;      // 开关滑块动画目标值(0 或 1)
static float  g_pathAnim = 1.0f;          // 弹道开关滑块动画当前值(0~1)
static float  g_pathTarget = 1.0f;        // 弹道开关滑块动画目标值(0 或 1)
static float  g_navAnim = 68.0f;          // 导航高亮块当前位置(y, 浮点平滑移动)
static float  g_navTarget = 68.0f;        // 导航高亮块目标位置(y)
static float  g_anyAnim = 0.0f;           // AnyAim 开关滑块动画当前值(0~1)
static float  g_anyTarget = 0.0f;         // AnyAim 开关滑块动画目标值(0 或 1)
static float  g_boxAnim = 1.0f;           // 方框开关划纽动画当前值(0~1)
static float  g_boxTarget = 1.0f;         // 方框开关划纽动画目标值(0 或 1)
static float  g_boneAnim = 1.0f;          // 骨骼开关划纽动画当前值(0~1)
static float  g_boneTarget = 1.0f;        // 骨骼开关划纽动画目标值(0 或 1)
static float  g_aimbotAnim = 1.0f;        // 自瞄开关划纽动画当前值(0~1)
static float  g_aimbotTarget = 1.0f;      // 自瞄开关划纽动画目标值(0 或 1)
static float  g_triggerAnim = 0.0f;       // 自动扳机开关划纽动画当前值(0~1)
static float  g_triggerTarget = 0.0f;     // 自动扳机开关划纽动画目标值(0 或 1)
static float  g_bhopAnim = 0.0f;          // BunnyHop 开关划纽动画当前值(0~1)
static float  g_bhopTarget = 0.0f;        // BunnyHop 开关划纽动画目标值(0 或 1)
static float  g_astrafeAnim = 0.0f;       // AutoStrafe 开关划纽动画当前值(0~1)
static float  g_astrafeTarget = 0.0f;     // AutoStrafe 开关划纽动画目标值(0 或 1)

// ---------- 热键状态 ----------
static const int  kHotkeyToggleEsp = 1;   // RegisterHotKey 用的热键 ID(切换 ESP, 默认 DEL)
static const int  kHotkeyHidePanel = 3;   // 切换控制面板显示/隐藏的热键 ID(固定 HOME)
static const int  kHotkeyRage = 4;        // Rage 模式开关热键(可重绑)
static const int  kHotkeyBhop = 5;        // Bhop 开关热键(可重绑)
static std::atomic<bool> g_rageMode{ false };   // rage: 开着就一直秒锁+秒开枪, 不管是否按左键
static UINT g_bhopHotkeyVk = VK_F5;       // Bhop 热键(默认 F5)
static bool g_isRebindingBhop = false;
static wchar_t g_bhopHotkeyText[64] = L"F5";

static void UpdateBhopHotkeyString() {
    wchar_t temp[64] = L"";
    if (g_bhopHotkeyVk >= 'A' && g_bhopHotkeyVk <= 'Z') { wchar_t c[2] = { (wchar_t)g_bhopHotkeyVk, 0 }; wcscat_s(temp, c); }
    else if (g_bhopHotkeyVk >= '0' && g_bhopHotkeyVk <= '9') { wchar_t c[2] = { (wchar_t)g_bhopHotkeyVk, 0 }; wcscat_s(temp, c); }
    else if (g_bhopHotkeyVk == VK_DELETE) wcscat_s(temp, L"DEL");
    else if (g_bhopHotkeyVk == VK_INSERT) wcscat_s(temp, L"INS");
    else if (g_bhopHotkeyVk == VK_HOME)   wcscat_s(temp, L"HOME");
    else if (g_bhopHotkeyVk == VK_END)    wcscat_s(temp, L"END");
    else if (g_bhopHotkeyVk == VK_XBUTTON1) wcscat_s(temp, L"MOUSE4");
    else if (g_bhopHotkeyVk == VK_XBUTTON2) wcscat_s(temp, L"MOUSE5");
    else if (g_bhopHotkeyVk >= VK_F1 && g_bhopHotkeyVk <= VK_F12) swprintf_s(temp, L"F%d", g_bhopHotkeyVk - VK_F1 + 1);
    else swprintf_s(temp, L"VK%d", g_bhopHotkeyVk);
    wcscpy_s(g_bhopHotkeyText, temp);
}
static UINT g_hotkeyMods = 0;             // 修饰键(MOD_CONTROL/MOD_ALT/MOD_SHIFT)
static UINT g_hotkeyVk = VK_DELETE;       // 主按键虚拟键码(默认 DEL)
static bool g_isRebindingKey = false;     // 是否正在等待用户按新热键
static wchar_t g_hotkeyText[64] = L"DEL"; // 热键显示文本
static UINT g_rageHotkeyVk = VK_XBUTTON1;   // Rage 热键(可重绑, 默认鼠标前侧键)
static bool g_isRebindingRage = false;
static wchar_t g_rageHotkeyText[64] = L"MOUSE4";

// 把 Rage 热键格式化成面板显示文本
static void UpdateRageHotkeyString() {
    wchar_t temp[64] = L"";
    if (g_rageHotkeyVk >= 'A' && g_rageHotkeyVk <= 'Z') { wchar_t c[2] = { (wchar_t)g_rageHotkeyVk, 0 }; wcscat_s(temp, c); }
    else if (g_rageHotkeyVk >= '0' && g_rageHotkeyVk <= '9') { wchar_t c[2] = { (wchar_t)g_rageHotkeyVk, 0 }; wcscat_s(temp, c); }
    else if (g_rageHotkeyVk == VK_DELETE) wcscat_s(temp, L"DEL");
    else if (g_rageHotkeyVk == VK_INSERT) wcscat_s(temp, L"INS");
    else if (g_rageHotkeyVk == VK_HOME)   wcscat_s(temp, L"HOME");
    else if (g_rageHotkeyVk == VK_END)    wcscat_s(temp, L"END");
    else if (g_rageHotkeyVk == VK_XBUTTON1) wcscat_s(temp, L"MOUSE4");
    else if (g_rageHotkeyVk == VK_XBUTTON2) wcscat_s(temp, L"MOUSE5");
    else if (g_rageHotkeyVk >= VK_F1 && g_rageHotkeyVk <= VK_F12) swprintf_s(temp, L"F%d", g_rageHotkeyVk - VK_F1 + 1);
    else swprintf_s(temp, L"VK%d", g_rageHotkeyVk);
    wcscpy_s(g_rageHotkeyText, temp);
}

// ---------- 面板尺寸(逻辑像素) ----------
constexpr int kPanelWidth = 360;    // 导航栏 64 + 内容区(加宽: 6 个 tab)
constexpr int kPanelHeight = 360;   // 6 个导航 tab + 日志页 13 行
static int g_panelPage = 0;         // 当前页面: 0=通用 1=热键 2=弹道 3=日志

// 把当前热键(修饰键 + 主按键)格式化成面板上的显示文本, 结果写入 g_hotkeyText
static void UpdateHotkeyString() {
    // 正在重绑定时显示 "...", 提示用户按键
    if (g_isRebindingKey) {
        wcscpy_s(g_hotkeyText, L"...");
        return;
    }

    wchar_t temp[64] = { 0 };

    // 依次拼接修饰键前缀
    if (g_hotkeyMods & MOD_CONTROL) wcscat_s(temp, L"Ctrl+");
    if (g_hotkeyMods & MOD_ALT)     wcscat_s(temp, L"Alt+");
    if (g_hotkeyMods & MOD_SHIFT)   wcscat_s(temp, L"Shift+");

    // 主按键 → 可读文本
    if (g_hotkeyVk >= 'A' && g_hotkeyVk <= 'Z') {
        wchar_t c[2] = { (wchar_t)g_hotkeyVk, 0 };
        wcscat_s(temp, c);
    }
    else if (g_hotkeyVk >= '0' && g_hotkeyVk <= '9') {
        wchar_t c[2] = { (wchar_t)g_hotkeyVk, 0 };
        wcscat_s(temp, c);
    }
    else if (g_hotkeyVk == VK_DELETE) wcscat_s(temp, L"DEL");
    else if (g_hotkeyVk == VK_INSERT) wcscat_s(temp, L"INS");
    else if (g_hotkeyVk == VK_HOME)   wcscat_s(temp, L"HOME");
    else if (g_hotkeyVk == VK_END)    wcscat_s(temp, L"END");
    else if (g_hotkeyVk == VK_PRIOR)  wcscat_s(temp, L"PGUP");
    else if (g_hotkeyVk == VK_NEXT)   wcscat_s(temp, L"PGDN");
    else if (g_hotkeyVk >= VK_F1 && g_hotkeyVk <= VK_F12) swprintf_s(temp, L"%sF%d", temp, g_hotkeyVk - VK_F1 + 1);
    else swprintf_s(temp, L"%s0x%02X", temp, g_hotkeyVk);   // 其他按键显示十六进制码

    wcscpy_s(g_hotkeyText, temp);
}

// 模板化安全内存读取: 地址非法(过小/过大)或读取失败时返回零值, 绝不抛异常
template <typename T>
T ReadMemory(DWORD64 addr) {
    T val = {};
    if (addr > 0x10000 && addr < 0x7FFFFFFFFFFF)   // 有效用户态地址范围
        ReadProcessMemory(g_hProcess, (LPCVOID)addr, &val, sizeof(T), NULL);
    return val;
}

// 名字合法性校验: 内存里读出的"名字"很可能是垃圾, 用宽松规则过滤
// 通过条件: 非空、长度 1~64、无连续 0xCC/0xCD(未初始化堆的填充字节)、无控制字符
bool IsValidName(const char* str) {
    if (!str || str[0] == '\0') return false;
    int len = (int)strlen(str);
    if (len < 1 || len > 64) return false;

    // 过滤掉连续 3 个以上的 0xCC 或 0xCD(MSVC 调试堆填充, 典型垃圾内存特征)
    for (int i = 0; i < len - 2; ++i) {
        if ((unsigned char)str[i] == 0xCC && (unsigned char)str[i + 1] == 0xCC && (unsigned char)str[i + 2] == 0xCC) return false;
        if ((unsigned char)str[i] == 0xCD && (unsigned char)str[i + 1] == 0xCD && (unsigned char)str[i + 2] == 0xCD) return false;
    }

    // 过滤大部分不可见控制字符(保留 tab/回车/换行; >=0x80 的 UTF-8 中文字节放行)
    for (int i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)str[i];
        if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') return false;
    }

    return true;
}

// 安全读字符串: 每 16 字节一小块地读(避免跨内存页边界读失败), 遇 '\0' 结束
// 返回 false 表示一个有效字符都没读到
bool SafeReadString(DWORD64 addr, char* out, int outSize) {
    if (!out || outSize <= 0) return false;
    out[0] = '\0';
    if (!g_hProcess || addr < 0x10000 || addr > 0x7FFFFFFFFFFF) return false;

    const int CHUNK = 16;   // 分块大小: 小于内存页(4KB), 单块读取不会跨页失败
    int written = 0;

    for (int offset = 0; offset < outSize - 1; offset += CHUNK) {
        char buf[CHUNK] = { 0 };
        SIZE_T bytesRead = 0;
        if (!ReadProcessMemory(g_hProcess, (LPCVOID)(addr + offset), buf, CHUNK, &bytesRead) || bytesRead == 0) {
            break;   // 读不动了(页边界/地址无效), 停止
        }

        for (SIZE_T i = 0; i < bytesRead && written < outSize - 1; i++) {
            char c = buf[i];
            if (c == '\0') {             // 字符串结束符
                out[written] = '\0';
                return written > 0;      // 至少读到 1 个字符才算成功
            }
            if ((unsigned char)c >= 0x20 || (unsigned char)c >= 0x80) {
                out[written++] = c;      // 跳过不可见字符(保留 UTF-8 多字节)
            }
        }
    }

    out[written] = '\0';
    return written > 0;
}

// ================= 可见性数值工具 + 动态障碍(门/道具/烟雾) =================
// 静态几何 BVH 只看得到固化地图网格; 门/可破坏物/物理道具/烟雾会动, 单列一个小列表,
// 射线检测时先测它们(数量少、线性扫), 再走静态 BVH。列表由 EspWorkerThread 的实体扫描重建。

// ---- 线段 [0,maxT] 与 AABB 求交(d 已归一化, 平行轴单独判定, tmin 从 0 起) ----
static inline bool GeoSlab(const float mn[3], const float mx[3], const float o[3], const float d[3],
                           float maxT, float& tEnter) {
    float tmin = 0.0f, tmax = maxT;
    for (int k = 0; k < 3; k++) {
        if (fabsf(d[k]) < 1e-7f) {                       // 平行轴: 只看起点是否在 slab 内
            if (o[k] < mn[k] - 1e-4f || o[k] > mx[k] + 1e-4f) return false;
            continue;
        }
        float inv = 1.0f / d[k];
        float t1 = (mn[k] - o[k]) * inv, t2 = (mx[k] - o[k]) * inv;
        if (t1 > t2) { float t = t1; t1 = t2; t2 = t; }
        tmin = fmaxf(tmin, t1);
        tmax = fminf(tmax, t2);
        if (tmin > tmax) return false;
    }
    tEnter = tmin;
    return true;
}

// ---- 角度 → 基向量(Source: x=pitch, y=yaw, z=roll; 输出前/右/上) ----
static void GeoAngleVectors(const Vec3& ang, float fwd[3], float right[3], float up[3]) {
    const float D2R = 3.14159265358979f / 180.0f;
    float sp = sinf(ang.x * D2R), cp = cosf(ang.x * D2R);
    float sy = sinf(ang.y * D2R), cy = cosf(ang.y * D2R);
    float sr = sinf(ang.z * D2R), cr = cosf(ang.z * D2R);
    fwd[0] = cp * cy; fwd[1] = cp * sy; fwd[2] = -sp;
    right[0] = -sr * sp * cy + -cr * -sy;
    right[1] = -sr * sp * sy + -cr * cy;
    right[2] = -sr * cp;
    up[0] = cr * sp * cy + sr * -sy;
    up[1] = cr * sp * sy + sr * cy;
    up[2] = cr * cp;
}

// ---- 实体类名(RTTI) ----
// vtable[-8] = CompleteObjectLocator; rva 在 COL+0xC(相对模块基址) → TypeDescriptor; 名字在 TD+0x10
// 形如 ".?AVC_BasePropDoor@@"; 输出去掉 ".?AV" 前缀与末尾 '@'
static bool GetEntityClassName(DWORD64 ent, char* out, size_t outSize) {
    if (!out || outSize < 8) return false;
    out[0] = 0;
    DWORD64 vt = ReadMemory<DWORD64>(ent + 0);
    if (vt < 0x100000) return false;
    DWORD64 col = ReadMemory<DWORD64>(vt - 8);
    if (col < 0x100000) return false;
    DWORD rva = ReadMemory<DWORD>(col + 0x0C);
    if (!rva) return false;
    char raw[160] = { 0 };
    if (!SafeReadString(g_clientBase + (DWORD64)rva + 0x10, raw, (int)sizeof(raw))) return false;
    const char* p = strstr(raw, ".?AV");
    if (!p) return false;
    p += 4;
    size_t n = 0;
    while (p[n] && p[n] != '@' && n + 1 < outSize) { out[n] = p[n]; n++; }
    out[n] = 0;
    return n > 0;
}

// ---- 动态障碍结构: kind 0=OBB 1=球体(烟雾) ----
struct GeoDynBox {
    float c[3];          // 世界中心(kind=0) 或 球心(kind=1)
    float ax[3][3];      // 局部三轴(单位向量, 世界空间)
    float h[3];          // 三半长
    float lc[3];         // 局部中心(刷新变换用)
    float mn[3], mx[3];  // 世界 AABB(快速剔除)
    int   kind;          // 0=OBB 1=球体
    float rad;           // 球半径
    DWORD64 ent;         // 来源实体
    DWORD64 node;        // CGameSceneNode(每 200ms 刷新变换)
};
static std::vector<GeoDynBox> g_geoDyn;

// ---- 可见性滞回: 变可见立即；变墙后需连续 70ms 才翻(消门框/掩体边灰白闪) ----
struct VisSmoothState { bool visible = false; DWORD lastVisible = 0; float score = 0.0f; DWORD lastTick = 0; };
static std::unordered_map<DWORD64, VisSmoothState> g_visSmooth;

static void GeoDynSetTransform(GeoDynBox& d, const Vec3& origin, const Vec3& ang) {
    float fwd[3], rgt[3], up[3];
    GeoAngleVectors(ang, fwd, rgt, up);
    // Source 局部坐标: x=前, y=左, z=上 → 轴 = {前, -右, 上}
    for (int k = 0; k < 3; k++) { d.ax[0][k] = fwd[k]; d.ax[1][k] = -rgt[k]; d.ax[2][k] = up[k]; }
    float o[3] = { origin.x, origin.y, origin.z };
    for (int k = 0; k < 3; k++)
        d.c[k] = o[k] + d.ax[0][k] * d.lc[0] + d.ax[1][k] * d.lc[1] + d.ax[2][k] * d.lc[2];
    for (int k = 0; k < 3; k++) {
        float e = fabsf(d.ax[0][k]) * d.h[0] + fabsf(d.ax[1][k]) * d.h[1] + fabsf(d.ax[2][k]) * d.h[2];
        d.mn[k] = d.c[k] - e; d.mx[k] = d.c[k] + e;
    }
}

static void GeoDynAddObb(const Vec3& origin, const Vec3& ang, const Vec3& bmin, const Vec3& bmax, DWORD64 ent, DWORD64 node) {
    GeoDynBox d = {};
    d.kind = 0; d.ent = ent; d.node = node; d.rad = 0.0f;
    d.h[0] = (bmax.x - bmin.x) * 0.5f; d.h[1] = (bmax.y - bmin.y) * 0.5f; d.h[2] = (bmax.z - bmin.z) * 0.5f;
    d.lc[0] = (bmax.x + bmin.x) * 0.5f; d.lc[1] = (bmax.y + bmin.y) * 0.5f; d.lc[2] = (bmax.z + bmin.z) * 0.5f;
    GeoDynSetTransform(d, origin, ang);
    g_geoDyn.push_back(d);
}

static void GeoDynAddSmoke(const Vec3& c, float rad, DWORD64 ent) {
    GeoDynBox d = {};
    d.kind = 1; d.rad = rad; d.ent = ent; d.node = 0;
    d.c[0] = c.x; d.c[1] = c.y; d.c[2] = c.z;
    for (int k = 0; k < 3; k++) { d.h[k] = rad; d.mn[k] = d.c[k] - rad; d.mx[k] = d.c[k] + rad; }
    g_geoDyn.push_back(d);
}

// ---- 每 200ms 刷新现有动态障碍的世界变换(门在动; 半长/局部中心不变) ----
static void GeoDynRefresh() {
    static DWORD lastRef = 0;
    DWORD t = GetTickCount();
    if (t - lastRef < 200) return;
    lastRef = t;
    for (size_t i = 0; i < g_geoDyn.size(); i++) {
        GeoDynBox& d = g_geoDyn[i];
        if (d.kind != 0 || !d.node) continue;
        Vec3 origin = ReadMemory<Vec3>(d.node + g_m_vecAbsOrigin);
        Vec3 ang = g_m_angAbsRotation ? ReadMemory<Vec3>(d.node + g_m_angAbsRotation) : Vec3{ 0, 0, 0 };
        if (g_m_bDormant && ReadMemory<BYTE>(d.node + g_m_bDormant)) continue;
        if (origin.x == 0 && origin.y == 0 && origin.z == 0) continue;
        GeoDynSetTransform(d, origin, ang);
    }
}

// ---- 动态障碍命中距离: 先 world AABB 剔除, OBB 转局部 slab, 烟雾走线段-球 ----
static bool g_geoSkipSmoke = false;   // 落地预测的地面射线要跳过烟雾球(烟雾不是地面)
static bool g_geoUpOnly = false;      // 落地预测: 只认"平"的面(|法线·方向| >= 0.65; 滤掉墙侧面/窄边/竖面; 朝下的射线先碰到的平面就是可站顶面)
static float g_geoDynCos = 1.0f;      // 最近一次动态命中面的 cos(法线·方向)
static float GeoDynRayHitT(const float o[3], const float d[3], float maxT) {
    float best = -1.0f; g_geoDynCos = 1.0f;
    for (size_t i = 0; i < g_geoDyn.size(); i++) {
        const GeoDynBox& g = g_geoDyn[i];
        float lim = best > 0.0f ? best : maxT;
        float tA;
        if (!GeoSlab(g.mn, g.mx, o, d, lim, tA)) continue;
        if (g.kind == 1) {
            if (g_geoSkipSmoke) continue;
            float oc[3] = { o[0] - g.c[0], o[1] - g.c[1], o[2] - g.c[2] };
            float b = oc[0] * d[0] + oc[1] * d[1] + oc[2] * d[2];
            float cc = oc[0] * oc[0] + oc[1] * oc[1] + oc[2] * oc[2] - g.rad * g.rad;
            float disc = b * b - cc;
            if (disc < 0.0f) continue;
            float sq = sqrtf(disc);
            float t = -b - sq;
            if (t <= 0.0f) t = -b + sq;      // 起点在球内 → 用出口(依然算被挡)
            if (t > 0.0f && t < lim) {
                float hinv = 1.0f / (g.rad > 1e-6f ? g.rad : 1e-6f);
                float hc = (d[0] * (o[0] + d[0] * t - g.c[0]) + d[1] * (o[1] + d[1] * t - g.c[1]) +
                            d[2] * (o[2] + d[2] * t - g.c[2])) * hinv;
                if (g_geoUpOnly && fabsf(hc) < 0.65f) continue;
                best = (t > 0.001f) ? t : 0.001f;
                g_geoDynCos = hc;
            }
        } else {
            float rel[3] = { o[0] - g.c[0], o[1] - g.c[1], o[2] - g.c[2] };
            float lo[3], ld[3];
            for (int k = 0; k < 3; k++) {
                lo[k] = rel[0] * g.ax[k][0] + rel[1] * g.ax[k][1] + rel[2] * g.ax[k][2];
                ld[k] = d[0] * g.ax[k][0] + d[1] * g.ax[k][1] + d[2] * g.ax[k][2];
            }
            float hmn[3] = { -g.h[0], -g.h[1], -g.h[2] };
            float hmx[3] = { g.h[0], g.h[1], g.h[2] };
            float t;
            if (!GeoSlab(hmn, hmx, lo, ld, lim, t)) continue;
            // 命中面法线(局部 slab 哪一轴出界 → 该轴 ±1, 再转世界系) → cos=(面法线·射线方向)
            float hc = -1.0f;
            {
                float hp[3] = { lo[0] + ld[0] * t, lo[1] + ld[1] * t, lo[2] + ld[2] * t };
                int face = 0; float bf = -1.0f;
                for (int k = 0; k < 3; k++) {
                    float hh = g.h[k] > 1e-6f ? g.h[k] : 1e-6f;
                    float v = fabsf(hp[k]) / hh;
                    if (v > bf) { bf = v; face = k; }
                }
                float nsc = hp[face] >= 0.0f ? 1.0f : -1.0f;
                hc = nsc * (d[0] * g.ax[face][0] + d[1] * g.ax[face][1] + d[2] * g.ax[face][2]);
            }
            if (g_geoUpOnly && fabsf(hc) < 0.65f) continue;
            best = (t > 0.001f) ? t : 0.001f;
            g_geoDynCos = hc;
        }
    }
    return best;
}

// ---- 落地预测用的垂直向下的地面射线(静态 BVH + 动态 OBB, 跳过烟雾球, 只认可站朝上表面) ----
static float g_groundCos = 0.0f;   // 最近一次地面射线命中的 面法线·方向(≈-1 平地, >-0.65 已被过滤)
static bool  g_groundHitDyn = false; // 最近一次地面射线命中是否来自动态障碍(门/道具)
static bool GeoGroundTrace(float x, float y, float zFrom, float zTo, float* outZ) {
    float a[3] = { x, y, zFrom }, b[3] = { x, y, zTo };
    bool old = g_geoSkipSmoke; g_geoSkipSmoke = true;
    bool oldUp = g_geoUpOnly;  g_geoUpOnly = true;
    float cs = 0.0f;
    float t = GeoRayHitT(a, b, NULL, &cs);
    g_geoSkipSmoke = old; g_geoUpOnly = oldUp;
    g_groundCos = cs;
    if (t <= 0.0f) return false;
    float len = zFrom - zTo;
    if (t > len + 0.01f) return false;
    *outZ = zFrom - t;
    return true;
}

// 把整个文件读进内存缓冲(调用方负责 free), 失败返回 NULL
char* ReadFileToBuffer(const char* path) {
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return NULL;

    DWORD size = GetFileSize(hFile, NULL);
    if (size == 0 || size == INVALID_FILE_SIZE) { CloseHandle(hFile); return NULL; }

    char* buffer = (char*)malloc(size + 1);   // +1 放结尾 '\0'
    if (!buffer) { CloseHandle(hFile); return NULL; }

    DWORD bytesRead = 0;
    if (!ReadFile(hFile, buffer, size, &bytesRead, NULL)) {
        free(buffer); CloseHandle(hFile); return NULL;
    }
    buffer[size] = '\0';
    CloseHandle(hFile);
    return buffer;
}

// 极简 JSON 偏移解析(不引入第三方 JSON 库):
// 在文本里找 "key" 子串, 再取其后冒号后的十进制数
// 局限: 取第一个同名 key; 不支持十六进制值(0x...)——够用, 但脆弱
DWORD64 FindJsonOffset(const char* content, const char* key) {
    if (!content) return 0;
    char searchKey[128];
    sprintf_s(searchKey, "\"%s\"", key);        // 拼成 "key" 形式避免子串误匹配
    const char* pos = strstr(content, searchKey);
    if (!pos) return 0;
    pos = strchr(pos, ':');                     // 跳到冒号后
    if (!pos) return 0;
    return strtoull(pos + 1, NULL, 10);         // 解析十进制数值
}

// 在指定类的 fields 区里找字段偏移
// 为什么需要: 同名字段分布在多个类(如 m_entitySpottedState 在 C4/人质/玩家 pawn 都有),
// 全局取第一匹配会拿到错误类的偏移; 这里先定位类, 再限定在该类的 fields 内搜索
DWORD64 FindClassFieldOffset(const char* content, const char* className, const char* fieldName) {
    if (!content) return 0;
    char classKey[160];
    sprintf_s(classKey, "\"%s\":", className);   // 完整 key 带冒号, 不会误匹配派生类名
    const char* cls = strstr(content, classKey);
    if (!cls) return 0;
    const char* meta = strstr(cls, "\"metadata\"");   // fields 区结束标志(每个类第一个 metadata)
    if (!meta) return 0;
    char fieldKey[128];
    sprintf_s(fieldKey, "\"%s\":", fieldName);
    const char* f = strstr(cls, fieldKey);
    if (!f || f > meta) return 0;   // 字段不在本类 fields 内
    const char* colon = strchr(f, ':');
    if (!colon) return 0;
    return strtoull(colon + 1, NULL, 10);
}

// 初始化全流程: 跑 dumper → 解析偏移 → 附加进程 → 找 client.dll → 定位游戏窗口
// 成功后 g_hProcess / g_clientBase / g_screenWidth/Height 就绪
bool InitializeCheat() {
    // 1. 每次启动都实时跑 dumper 生成偏移 JSON(用户要求: 每局都重新获取, 保证偏移最新)
    printf("[Info] Running dumper...\n");
    SetCurrentDirectoryA(kDumperDir);
    system("cs2-dumper.exe > nul 2>&1");

    // 2. 读取两个 JSON 文件
    char* offsetData = ReadFileToBuffer(kOffsetsFile);
    char* clientData = ReadFileToBuffer(kClientDllFile);
    if (!offsetData || !clientData) {
        printf("[Error] JSON not found: %s\n", kOffsetsFile);
        printf("[Error] dumper 未生成输出 —— 请先启动游戏(cs2.exe, 进入大厅或对局)再开本工具\n");
        free(offsetData); free(clientData);
        return false;
    }

    // 3. 解析全局偏移(offsets.json: client.dll 里的全局变量地址)
    g_dwEntityList = FindJsonOffset(offsetData, "dwEntityList");
    g_dwLocalPlayerController = FindJsonOffset(offsetData, "dwLocalPlayerController");
    g_dwLocalPlayerPawn = FindJsonOffset(offsetData, "dwLocalPlayerPawn");
    g_dwViewMatrix = FindJsonOffset(offsetData, "dwViewMatrix");
    g_dwViewAngles = FindJsonOffset(offsetData, "dwViewAngles");
    g_dwGlobalVars = FindJsonOffset(offsetData, "dwGlobalVars");
    g_dwNetworkGameClient = FindJsonOffset(offsetData, "dwNetworkGameClient");

    // 3.1 force-button 全局(buttons.json): jump/left/right/forward/duck... — bhop 用 jump
    {
        char buttonsPath[MAX_PATH];
        _snprintf_s(buttonsPath, _TRUNCATE, "%soutput\\buttons.json", kDumperDir);
        char* buttonsData = ReadFileToBuffer(buttonsPath);
        if (buttonsData) {
            g_dwForceJump = FindJsonOffset(buttonsData, "jump");
            g_dwForceAttack = FindJsonOffset(buttonsData, "attack");
            g_dwForceAttack2 = FindJsonOffset(buttonsData, "attack2");
            g_dwForceZoom = FindJsonOffset(buttonsData, "zoom");
            printf("[Info] 按钮全局: dwForceJump=0x%llX dwForceAttack=0x%llX attack2=0x%llX zoom=0x%llX\n", g_dwForceJump, g_dwForceAttack, g_dwForceAttack2, g_dwForceZoom);
            free(buttonsData);
        }
    }

    // 4. 解析类字段偏移(client_dll.json: 各类字段相对实体基址的偏移)
    g_m_iHealth = FindJsonOffset(clientData, "m_iHealth");
    g_m_iTeamNum = FindJsonOffset(clientData, "m_iTeamNum");
    g_m_pGameSceneNode = FindJsonOffset(clientData, "m_pGameSceneNode");
    g_m_vecAbsOrigin = FindJsonOffset(clientData, "m_vecAbsOrigin");
    g_m_vOldOrigin = FindJsonOffset(clientData, "m_vOldOrigin");

    g_m_hController = FindJsonOffset(clientData, "m_hController");
    if (!g_m_hController) g_m_hController = 0x10C0;   // 解析失败时用旧版本兜底值

    g_m_sSanitizedPlayerName = FindJsonOffset(clientData, "m_sSanitizedPlayerName");
    // 不再用 m_iszPlayerName：它是 CUtlSymbolLarge（4 字节符号索引），不是字符串
    // 若 dumper 没导出该字段则保持 0，名字功能自动停用（显示 BOT）

    // 5. 解析压枪路径相关偏移
    g_m_pWeaponServices = FindJsonOffset(clientData, "m_pWeaponServices");
    g_m_hActiveWeapon = FindJsonOffset(clientData, "m_hActiveWeapon");
    g_m_iClip1 = FindJsonOffset(clientData, "m_iClip1");
    g_m_iRecoilIndex = FindJsonOffset(clientData, "m_iRecoilIndex");
    g_m_pAimPunchServices = FindJsonOffset(clientData, "m_pAimPunchServices");
    g_m_vecCsViewPunchAngle = FindJsonOffset(clientData, "m_vecCsViewPunchAngle");
    g_m_iShotsFired = FindJsonOffset(clientData, "m_iShotsFired");
    g_m_angEyeAngles = FindJsonOffset(clientData, "m_angEyeAngles");
    printf("[Info] 压枪偏移: pWeaponServices=0x%llX hActiveWeapon=0x%llX iClip1=0x%llX iRecoilIndex=0x%llX\n",
           g_m_pWeaponServices, g_m_hActiveWeapon, g_m_iClip1, g_m_iRecoilIndex);
    printf("[Info] AimPunch: pAimPunchServices=0x%llX vecPunchAngle=0x%llX iShotsFired=0x%llX angEyeAngles=0x%llX\n",
           g_m_pAimPunchServices, g_m_vecCsViewPunchAngle, g_m_iShotsFired, g_m_angEyeAngles);

    // 5.4 自动扳机: 开镜 + 停稳判定字段
    g_m_bIsScoped = FindClassFieldOffset(clientData, "C_CSPlayerPawn", "m_bIsScoped");
    g_m_vecVelocity = FindClassFieldOffset(clientData, "C_BaseEntity", "m_vecVelocity");
    g_m_fFlags = FindClassFieldOffset(clientData, "C_BaseEntity", "m_fFlags");
    g_m_hGroundEntity = FindClassFieldOffset(clientData, "C_BaseEntity", "m_hGroundEntity");
    g_m_AttributeManager = FindClassFieldOffset(clientData, "C_EconEntity", "m_AttributeManager");
    g_m_AttributeContainerItem = FindClassFieldOffset(clientData, "C_AttributeContainer", "m_Item");
    g_m_iItemDefinitionIndex = FindClassFieldOffset(clientData, "C_EconItemView", "m_iItemDefinitionIndex");
    printf("[Info] 扳机: bIsScoped=0x%llX vecVelocity=0x%llX\n", g_m_bIsScoped, g_m_vecVelocity);
    printf("[Info] 武器定义: attrMgr=0x%llX item=0x%llX defIdx=0x%llX\n", g_m_AttributeManager, g_m_AttributeContainerItem, g_m_iItemDefinitionIndex);

    // 5.5 掩体判断偏移(★按类限定查找: 同名字段在多个类都有, 全局取第一会拿到 C4/人质的偏移)
    g_m_entitySpottedState = FindClassFieldOffset(clientData, "C_CSPlayerPawn", "m_entitySpottedState");
    g_m_bSpotted = FindClassFieldOffset(clientData, "EntitySpottedState_t", "m_bSpotted");
    g_m_bSpottedByMask = FindClassFieldOffset(clientData, "EntitySpottedState_t", "m_bSpottedByMask");
    printf("[Info] 掩体判断: entitySpottedState=0x%llX bSpotted=0x%llX bSpottedByMask=0x%llX\n",
           g_m_entitySpottedState, g_m_bSpotted, g_m_bSpottedByMask);

    // 5.6 眼位偏移(掩体射线起点/头部点)
    g_m_vecViewOffset = FindClassFieldOffset(clientData, "C_BaseModelEntity", "m_vecViewOffset");
    printf("[Info] 眼位偏移: viewOffset=0x%llX\n", g_m_vecViewOffset);

    // 5.6b 动态障碍偏移(实体碰撞盒 + 烟雾): 门/可破坏物/物理道具/烟雾弹
    g_m_pCollision = FindClassFieldOffset(clientData, "C_BaseEntity", "m_pCollision");
    g_m_vecMins = FindClassFieldOffset(clientData, "CCollisionProperty", "m_vecMins");
    g_m_vecMaxs = FindClassFieldOffset(clientData, "CCollisionProperty", "m_vecMaxs");
    g_m_usSolidFlags = FindClassFieldOffset(clientData, "CCollisionProperty", "m_usSolidFlags");
    g_m_nSolidType = FindClassFieldOffset(clientData, "CCollisionProperty", "m_nSolidType");
    g_m_angAbsRotation = FindClassFieldOffset(clientData, "CGameSceneNode", "m_angAbsRotation");
    g_m_bDormant = FindClassFieldOffset(clientData, "CGameSceneNode", "m_bDormant");
    g_m_vSmokeDetonationPos = FindClassFieldOffset(clientData, "C_SmokeGrenadeProjectile", "m_vSmokeDetonationPos");
    g_m_bSmokeEffectSpawned = FindClassFieldOffset(clientData, "C_SmokeGrenadeProjectile", "m_bSmokeEffectSpawned");
    g_m_bDidSmokeEffect = FindClassFieldOffset(clientData, "C_SmokeGrenadeProjectile", "m_bDidSmokeEffect");
    printf("[Info] 动态障碍: pCollision=0x%llX mins=0x%llX maxs=0x%llX solidFlags=0x%llX solidType=0x%llX rot=0x%llX dormant=0x%llX\n",
           g_m_pCollision, g_m_vecMins, g_m_vecMaxs, g_m_usSolidFlags, g_m_nSolidType, g_m_angAbsRotation, g_m_bDormant);
    printf("[Info] 烟雾: detPos=0x%llX spawned=0x%llX did=0x%llX\n",
           g_m_vSmokeDetonationPos, g_m_bSmokeEffectSpawned, g_m_bDidSmokeEffect);

    // 5.7 C4 偏移(C_PlantedC4 = 已安放的 C4; C_C4 是未安放的, 没有这些字段!)
    g_m_flC4Blow = FindClassFieldOffset(clientData, "C_PlantedC4", "m_flC4Blow");
    g_m_bBombTicking = FindClassFieldOffset(clientData, "C_PlantedC4", "m_bBombTicking");
    g_m_flTimerLength = FindClassFieldOffset(clientData, "C_PlantedC4", "m_flTimerLength");
    g_m_nBombSite = FindClassFieldOffset(clientData, "C_PlantedC4", "m_nBombSite");
    printf("[Info] C4: m_flC4Blow=0x%llX m_bBombTicking=0x%llX m_flTimerLength=0x%llX m_nBombSite=0x%llX\n",
           g_m_flC4Blow, g_m_bBombTicking, g_m_flTimerLength, g_m_nBombSite);

    // 5.8 骨骼链入口(第一轮诊断用; 后续按诊断结果写正式骨骼读取)
    g_m_pGameSceneNode = FindJsonOffset(clientData, "m_pGameSceneNode");
    printf("[Info] 骨骼: m_pGameSceneNode=0x%llX\n", g_m_pGameSceneNode);

    // 6. 弹道表: 先内置近似, 再用实测 ini 覆盖(如果有)
    // ★加载成功 → 采样器直接休眠: 启动即用实测弹道, 不用每次重新校准;
    //   只有按 F8(或面板 RESET)才会重新采样, 避免开火误覆盖已保存的 ini
    memcpy(g_pattern, kAkPattern, sizeof(g_pattern));
    g_patternCount = 30;
    if (LoadPatternFromIni(g_pattern)) {
        g_recoilSamplerDone.store(true);
        printf("[Recoil] 弹道已从 ini 加载, 采样器休眠; 按 F8 才会重新校准\n");
    }

    printf("[Info] 名字链路偏移: m_hController=0x%llX  m_sSanitizedPlayerName=0x%llX\n",
           g_m_hController, g_m_sSanitizedPlayerName);
    printf("[Info] dwLocalPlayerController=0x%llX  dwLocalPlayerPawn=0x%llX\n",
           g_dwLocalPlayerController, g_dwLocalPlayerPawn);

    free(offsetData); free(clientData);

    // 5. 进程快照遍历, 找 cs2.exe 的 PID
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe = { sizeof(pe) };
    if (Process32FirstW(snap, &pe)) {
        do {
            if (wcscmp(pe.szExeFile, L"cs2.exe") == 0) { pid = pe.th32ProcessID; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (!pid) { printf("[Error] cs2.exe not found\n"); return false; }

    // 6. 打开进程句柄(只读+查询权限, 外部 ESP 不需要写内存)
    g_hProcess = OpenProcess(PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!g_hProcess) { printf("[Error] OpenProcess failed (need admin)\n"); return false; }

    // 7. 模块快照遍历, 找 client.dll 基址(所有偏移都相对它)
    HANDLE modSnap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    MODULEENTRY32W me = { sizeof(me) };
    if (Module32FirstW(modSnap, &me)) {
        do {
            if (wcscmp(me.szModule, L"client.dll") == 0) {
                g_clientBase = (DWORD64)me.modBaseAddr;
            }
            else if (wcscmp(me.szModule, L"engine2.dll") == 0) {
                g_engineBase = (DWORD64)me.modBaseAddr;   // 游戏时间 tick 用
            }
        } while (Module32NextW(modSnap, &me));
    }
    CloseHandle(modSnap);
    if (!g_clientBase) { printf("[Error] client.dll not found\n"); return false; }

    // 8. 找游戏窗口(overlay 要盖在它上面; 无边框窗口模式才有这个标题)
    g_gameHwnd = FindWindowA(NULL, "Counter-Strike 2");
    if (!g_gameHwnd) { printf("[Error] Game window not found (use borderless)\n"); return false; }

    // 9. 客户区尺寸 = overlay 覆盖范围
    RECT r; GetClientRect(g_gameHwnd, &r);
    g_screenWidth = r.right - r.left;
    g_screenHeight = r.bottom - r.top;

    // 10. 掩体判断几何: 读当前地图名 → 加载 <map>_geo.bin
    ReloadGeo();
    return true;
}

// 取 CGlobalVarsBase 对象指针(CS2 的 dwGlobalVars 全局里存的是指针, 要解引用一层!)
static DWORD64 GetGlobalVarsPtr() {
    DWORD64 gv = ReadMemory<DWORD64>(g_clientBase + g_dwGlobalVars);
    return (gv > 0x100000 && gv < 0x7FFFFFFFFFFF) ? gv : 0;
}

// 游戏时间(秒): 主路径 engine2 tick(tick/64); 兜底 GlobalVars realtime(实测在涨, 本地对局与游戏时间基本同步)
static float GetGameTime() {
    if (g_engineBase && g_dwNetworkGameClient) {
        DWORD64 ngc = ReadMemory<DWORD64>(g_engineBase + g_dwNetworkGameClient);
        if (ngc > 0x100000 && ngc < 0x7FFFFFFFFFFF) {
            // ★ clientTickCount 是 int32(offsets.json: dwNetworkGameClient_clientTickCount=920)。
            //   以前按 long long 读, 会把相邻字段拼进高 32 位(实测 83210696412078), 校验不过 → 永远退回 realtime。
            int tick = ReadMemory<int>(ngc + 920);
            if (tick > 0) return (float)tick / 64.0f;
        }
    }
    DWORD64 gv = GetGlobalVarsPtr();
    if (gv) {
        float rt = ReadMemory<float>(gv + 0x00);   // realtime 兜底(挂钟秒, 已验证有效)
        if (rt > 1.0f) return rt;
    }
    return 0.0f;
}

// 地图名诊断: dump CGlobalVarsBase 前 0x400 字节里的可打印字符串(找 m_szMapName 的真实偏移)
static void DumpGlobalVarsStrings() {
    DWORD64 gv = GetGlobalVarsPtr();
    if (!gv) return;
    BYTE buf[0x400] = { 0 };
    if (!ReadProcessMemory(g_hProcess, (LPCVOID)gv, buf, sizeof(buf), NULL)) return;
    printf("[GeoDiag] GlobalVars 字符串扫描:\n");
    char cur[64] = { 0 };
    int n = 0;
    DWORD start = 0;
    for (DWORD i = 0; i <= sizeof(buf); i++) {
        BYTE c = i < sizeof(buf) ? buf[i] : 0;
        if ((c >= 32 && c < 127) && n < 63) {
            if (n == 0) start = i;
            cur[n++] = (char)c;
        }
        else {
            if (n >= 3) printf("[GeoDiag] +0x%03X: '%s'\n", start, cur);
            n = 0;
        }
    }
    // 指针扫描: GlobalVars 里的地图名是 const char*(实测 +0x188 → "de_dust2", +0x180 → "maps/de_dust2.vpk")
    // 内联扫描只找连续字节, 看不到指针指向的内容, 所以这里单独列出
    printf("[GeoDiag] GlobalVars 指针指向的字符串:\n");
    for (DWORD i = 0; i + 8 <= sizeof(buf); i += 8) {
        DWORD64 p = 0;
        memcpy(&p, buf + i, 8);
        if (p < 0x10000 || p > 0x7FFFFFFFFFFF) continue;
        char s[64] = { 0 };
        if (!SafeReadString(p, s, sizeof(s)) || !IsValidName(s)) continue;
        printf("[GeoDiag] +0x%03X -> '%s'\n", i, s);
    }
    // C4 倒计时用 curtime: 打印前 0x20 字节的 float 候选(找单调增长的字段)
    printf("[GeoDiag] GlobalVars 前 8 个 float:");
    for (int i = 0; i < 32 && i + 4 <= (int)sizeof(buf); i += 4) {
        float f;
        memcpy(&f, buf + i, 4);
        printf(" [%02X]=%.1f", i, f);
    }
    printf("\n");
}

// 重新获取遮挡关系(启动时/Log 页 GEO 按钮): 重读内存地图名 → 重载几何缓存 → 重建 BVH
// 官方图(de_/cs_/ar_ 前缀)缓存缺失时自动调用 mesh_dump.exe 现场生成; 枪战图跳过(掩体判断降级)
// 官方图判定: de_/cs_/ar_ 前缀 + 官方新出的 rush_ 模式地图; 其余(5e_/aim_/awp_ 等枪战图)跳过
static bool IsOfficialMap(const char* name) {
    return strncmp(name, "de_", 3) == 0 || strncmp(name, "cs_", 3) == 0 ||
           strncmp(name, "ar_", 3) == 0 || strncmp(name, "rush_", 5) == 0;
}

// 检查 geo 缓存是否有效(存在且比 vpk 新); 无效则调用 mesh_dump.exe 现场生成(同步等待)
static bool EnsureGeoCache(const char* vpkPath, const char* geoPath) {
    WIN32_FILE_ATTRIBUTE_DATA vpkA = {}, geoA = {};
    bool vpkOk = GetFileAttributesExA(vpkPath, GetFileExInfoStandard, &vpkA) != 0;
    bool geoOk = GetFileAttributesExA(geoPath, GetFileExInfoStandard, &geoA) != 0 && geoA.nFileSizeLow != 0;   // 0 字节 = 生成失败的残骸
    if (geoOk && vpkOk && CompareFileTime(&geoA.ftLastWriteTime, &vpkA.ftLastWriteTime) >= 0) return true;
    if (!vpkOk) { printf("[Geo] 找不到地图文件: %s\n", vpkPath); return false; }

    printf("[Geo] 几何缓存缺失/过期, 正在生成(大图可能要几十秒)...\n");
    char cmd[1024];
    _snprintf_s(cmd, _TRUNCATE, "\"%smesh_dump.exe\" \"%s\" \"%s\"", kDataDir, vpkPath, geoPath);

    // 把 mesh_dump 的 stdout/stderr 重定向到 geo_gen.log(生成失败时能看到原因)
    char logPath[MAX_PATH];
    _snprintf_s(logPath, _TRUNCATE, "%sgeo_gen.log", kDataDir);
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE hLog = CreateFileA(logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOA si = { sizeof(si) };
    if (hLog != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hLog;
        si.hStdError = hLog;
        si.hStdInput = NULL;
    }
    PROCESS_INFORMATION pi = { 0 };
    BOOL okProc = CreateProcessA(NULL, cmd, NULL, NULL, hLog != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    if (!okProc) {
        printf("[Geo] 无法启动 mesh_dump.exe (err=%lu), 请确认它在 %s\n", GetLastError(), kDataDir);
        if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
    if (code != 0) { printf("[Geo] 生成失败 (exit=%lu), 原因见 %s\n", code, logPath); return false; }
    printf("[Geo] 生成完成\n");
    return true;
}

// 后台线程: 为所有官方图补齐几何缓存(首次启动慢慢生成, 不阻塞主流程; 已有缓存秒过; 失败过的不再重试)
static void GeoPrefetchThread() {
    static std::unordered_set<std::string> failedMaps;
    char pattern[MAX_PATH];
    _snprintf_s(pattern, _TRUNCATE, "%s*.vpk", kMapsDir);
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) { printf("[Geo] 无法枚举地图目录\n"); return; }
    do {
        char name[128];
        strncpy_s(name, fd.cFileName, _TRUNCATE);
        char* dot = strstr(name, ".vpk");
        if (!dot) continue;
        *dot = '\0';
        if (!IsOfficialMap(name)) continue;   // 只补官方图, 枪战图不看
        if (failedMaps.count(name)) continue; // 本次运行已失败过, 不再刷屏
        char geoPath[MAX_PATH], vpkPath[MAX_PATH];
        _snprintf_s(geoPath, _TRUNCATE, "%s%s_geo.bin", kDataDir, name);
        _snprintf_s(vpkPath, _TRUNCATE, "%s%s.vpk", kMapsDir, name);
        if (!EnsureGeoCache(vpkPath, geoPath)) {
            // 生成失败重试 3 次
            bool ok = false;
            for (int attempt = 2; attempt <= 3 && !ok; attempt++) {
                Sleep(500);
                ok = EnsureGeoCache(vpkPath, geoPath);
                if (!ok) printf("[Geo] %s 生成失败 (第 %d/3 次)\n", name, attempt);
            }
            if (!ok) failedMaps.insert(name);
        }
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    printf("[Geo] 官方图缓存补齐完成\n");
}

// 在 GlobalVars 内存里扫描地图名字符串(CS2 的 m_szMapName 偏移与 CS:GO 不同, 0x188 已失效)
static bool FindMapNameByScan(char* out, size_t outSize) {
    DWORD64 gv = GetGlobalVarsPtr();
    if (!gv) return false;
    const int N = 0x2000;
    std::vector<BYTE> buf(N);
    if (!ReadProcessMemory(g_hProcess, (LPCVOID)gv, buf.data(), N, NULL)) {
        return false;
    }
    const char* prefixes[] = { "de_", "cs_", "ar_", "rush_" };
    for (int i = 0; i + 8 < N; i++) {
        for (const char* pfx : prefixes) {
            int L = (int)strlen(pfx);
            if (memcmp(buf.data() + i, pfx, L) != 0) continue;
            int j = i;
            while (j < N && j - i < 63) {
                char c = (char)buf[j];
                if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) break;
                j++;
            }
            int len = j - i;
            if (len >= 5 && (size_t)len < outSize) {
                if (i > 0) {
                    char pc = (char)buf[i - 1];
                    if ((pc >= 'a' && pc <= 'z') || (pc >= 'A' && pc <= 'Z') || (pc >= '0' && pc <= '9') || pc == '_') continue;
                }
                memcpy(out, buf.data() + i, len);
                out[len] = '\0';
                printf("[Geo] 地图名扫描命中: gv+0x%X '%s'\n", i, out);
                return true;
            }
        }
    }
    // 指针扫描: CS2 的 GlobalVars 把地图名存成 const char*(实测 +0x188 → "de_dust2"),
    // 上面的内联扫描只看连续字节, 看不到指针目标; 这里按 8 字节对齐读指针再校验
    for (int off = 0; off + 8 <= N; off += 8) {
        DWORD64 p = 0;
        memcpy(&p, buf.data() + off, 8);
        if (p < 0x10000 || p > 0x7FFFFFFFFFFF) continue;
        char s[64] = { 0 };
        if (!SafeReadString(p, s, sizeof(s))) continue;
        bool pfxOk = false;
        for (const char* pfx : prefixes) {
            if (strncmp(s, pfx, strlen(pfx)) == 0) { pfxOk = true; break; }
        }
        if (!pfxOk) continue;
        int len = (int)strlen(s);
        if (len < 5 || (size_t)len >= outSize) continue;
        bool charsOk = true;
        for (int k = 0; k < len; k++) {
            char c = s[k];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) { charsOk = false; break; }
        }
        if (!charsOk) continue;
        memcpy(out, s, (size_t)len);
        out[len] = '\0';
        printf("[Geo] 地图名指针扫描命中: gv+0x%X -> '%s'\n", off, out);
        return true;
    }
    return false;
}

static void ReloadGeo() {
    if (!g_hProcess || !g_clientBase) { printf("[Geo] 游戏未初始化, 无法获取遮挡关系\n"); return; }
    static bool geoDiagDone = false;
    if (!geoDiagDone) { DumpGlobalVarsStrings(); geoDiagDone = true; }   // 首次诊断地图名偏移
    char mapName[128] = { 0 };
    {
        DWORD64 gv = GetGlobalVarsPtr();
        if (gv) {
            // ★ GlobalVars+0x188 是 const char*(实测指向 "de_dust2"), +0x180 是 "maps/de_dust2.vpk"。
            //   它们是字符串指针, 不是内联 char[]; 直接 SafeReadString(gv+0x188) 读到的是指针字节 → 判无效。
            DWORD64 pName = ReadMemory<DWORD64>(gv + 0x188);
            if (pName > 0x10000 && pName < 0x7FFFFFFFFFFF) SafeReadString(pName, mapName, sizeof(mapName));
            if (mapName[0] == '\0' || !IsValidName(mapName)) {
                DWORD64 pPath = ReadMemory<DWORD64>(gv + 0x180);   // maps/de_dust2.vpk
                if (pPath > 0x10000 && pPath < 0x7FFFFFFFFFFF) SafeReadString(pPath, mapName, sizeof(mapName));
            }
        }
    }
    if (mapName[0] == '\0' || !IsValidName(mapName)) {
        // 偏移读不到(CS2 改变了 mapname 位置): 扫描 GlobalVars 内存找官方地图名前缀
        char scanName[128] = { 0 };
        if (FindMapNameByScan(scanName, sizeof(scanName))) strcpy_s(mapName, scanName);
        else strcpy_s(mapName, "aim_map");   // 扫描也失败时兜底练枪图
    }
    char* slash = strrchr(mapName, '/');   // 路径形如 maps/aim_map 时取最后一段
    if (slash) memmove(mapName, slash + 1, strlen(slash + 1) + 1);
    char* vpkExt = strrchr(mapName, '.');   // maps/de_dust2.vpk → de_dust2
    if (vpkExt && _stricmp(vpkExt, ".vpk") == 0) *vpkExt = '\0';
    // 地图名只允许字母数字下划线(偏移读错时会拿到乱码, 直接判无效)
    bool nameOk = mapName[0] != '\0';
    for (int i = 0; mapName[i]; i++) {
        char c = mapName[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) { nameOk = false; break; }
    }
    if (!nameOk) { printf("[Geo] 地图名读取失败(偏移需修正), 掩体判断降级\n"); g_geoReady = false; return; }

    char geoPath[MAX_PATH];
    _snprintf_s(geoPath, _TRUNCATE, "%s%s_geo.bin", kDataDir, mapName);
    char vpkPath[MAX_PATH];
    _snprintf_s(vpkPath, _TRUNCATE, "%s%s.vpk", kMapsDir, mapName);

    WIN32_FILE_ATTRIBUTE_DATA geoA = {};
    bool geoOk = GetFileAttributesExA(geoPath, GetFileExInfoStandard, &geoA) != 0 && geoA.nFileSizeLow != 0;   // 0 字节缓存按缺失处理
    if (geoOk) {
        printf("[Geo] 当前地图: %s (缓存命中)\n", mapName);
        GeoInitRetry(geoPath);
        return;
    }
    if (IsOfficialMap(mapName)) {
        printf("[Geo] 当前地图: %s (官方图, 缓存缺失, 自动生成)\n", mapName);
        // 生成/加载失败都重试, 总共最多 3 次
        bool genOk = false;
        for (int attempt = 1; attempt <= 3 && !genOk; attempt++) {
            genOk = EnsureGeoCache(vpkPath, geoPath);
            if (!genOk) {
                printf("[Geo] 生成失败 (第 %d/3 次)%s\n", attempt, attempt < 3 ? ", 重试..." : "");
                if (attempt < 3) Sleep(500);
            }
        }
        if (genOk) GeoInitRetry(geoPath);
    } else {
        printf("[Geo] 当前地图: %s (非官方图, 跳过几何; 掩体判断降级为 spotted/全可见)\n", mapName);
        g_geoReady = false;
    }
}

// 世界坐标 → 屏幕坐标(标准 4x4 视角矩阵投影变换)
// m: dwViewMatrix 读出的 16 个 float(列主序 4x4)
// 返回 false = 目标在屏幕外/身后(透视除法分母 <= 0)
bool WorldToScreen(const float m[16], Vec3 p, int& sx, int& sy) {
    // 变换: clip = M * (x,y,z,1)
    float cx = p.x * m[0] + p.y * m[1] + p.z * m[2] + m[3];      // X 行
    float cy = p.x * m[4] + p.y * m[5] + p.z * m[6] + m[7];      // Y 行
    float cw = p.x * m[12] + p.y * m[13] + p.z * m[14] + m[15];  // W 行(深度)
    if (cw < 0.001f) return false;   // W <= 0: 点在身后或过近, 不可见
    // 透视除法 + 视口变换(NDC [-1,1] → 像素坐标)
    sx = (int)((g_screenWidth / 2.0f) * (cx / cw + 1.0f));
    sy = (int)((g_screenHeight / 2.0f) * (1.0f - cy / cw));
    return true;
}

// 读玩家名字的完整链路（四层跳转，对照 CE 手工走链）：
//   pawn(身体) --m_hController(CHandle)--> 玩家槽位 --查实体列表--> controller(档案)
//   --m_sSanitizedPlayerName(CUtlString)--> char* --> 字符串
// 参数: pawn = 扫描到的玩家实体指针, elist = 实体列表 chunk 指针数组基址
// 成功时 out 填入 UTF-8 名字并返回 true
bool ReadPlayerName(DWORD64 pawn, DWORD64 elist, char* out, int outSize) {
    if (!pawn || !elist || !out || outSize <= 0) return false;
    if (!g_m_hController || !g_m_sSanitizedPlayerName) return false;   // 偏移没解析到, 直接放弃

    // ① pawn 上读 m_hController（CHandle，4 字节），低 15 位 = 玩家槽位(1~10)
    DWORD handle = ReadMemory<DWORD>(pawn + g_m_hController);
    int slot = handle & 0x7FFF;
    if (slot == 0 || slot == 0x7FFF) return false;   // 空/无效句柄

    // ② 玩家槽位 -> controller 实体（实测: controller 区从 entity index 5120 起，
    //    identity 步长 = 0x70，实体指针在 identity 偏移 0x00）
    int ctrlIndex = 5120 + (slot - 1);                      // 槽位换算(一手逆向结论)
    DWORD64 chunk = ReadMemory<DWORD64>(elist + 0x8 * (ctrlIndex >> 9) + 0x8);   // 块指针
    if (chunk < 0x100000) return false;
    DWORD64 ctrl = ReadMemory<DWORD64>(chunk + 0x70 * (ctrlIndex & 0x1FF));      // identity 偏移 0 = 实体指针
    if (ctrl < 0x100000) return false;

    // ③ m_sSanitizedPlayerName 是 CUtlString，前 8 字节是字符串指针
    //    （m_iszPlayerName 是 CUtlSymbolLarge 符号索引，不能当字符串读）
    DWORD64 strPtr = ReadMemory<DWORD64>(ctrl + g_m_sSanitizedPlayerName);
    if (strPtr < 0x100000) return false;

    // ④ 去指针处读字符串
    return SafeReadString(strPtr, out, outSize);
}

// AK-47 30 发近似弹道模板(单位: 度, 相对开火前准星; 水平正=右, 垂直正=上)
// 形状: 前 8 发直上 → 向右摆动(+2°) → 向左摆动(-2.8°) → 后段回摆 —— 经典「上左右左」7 字型
// 注: 仅作占位与横向形状参考; 垂直幅度以实测采样为准(实测横向全 0 时用本表补横向)
static const float kAkPattern[30][2] = {
    { 0.00f, 0.5f}, { 0.00f, 1.0f}, { 0.00f, 1.5f}, { 0.00f, 2.0f}, { 0.00f, 2.5f},
    { 0.00f, 3.0f}, { 0.00f, 3.5f}, { 0.00f, 4.0f}, { 0.10f, 4.5f}, { 0.25f, 5.0f},
    { 0.50f, 5.5f}, { 0.80f, 6.0f}, { 1.10f, 6.5f}, { 1.40f, 7.0f}, { 1.70f, 7.5f},
    { 1.90f, 8.0f}, { 2.00f, 8.5f}, { 1.90f, 9.0f}, { 1.60f, 9.5f}, { 1.20f,10.0f},
    { 0.70f,10.5f}, { 0.10f,11.0f}, {-0.60f,11.5f}, {-1.30f,12.0f}, {-2.00f,12.5f},
    {-2.50f,13.0f}, {-2.80f,13.5f}, {-2.50f,14.0f}, {-1.80f,14.5f}, {-1.00f,15.0f}
};

// 把实测弹道写入 ini(供下次启动加载, 替代内置近似模板)
// count = 本轮实际采样的发数(≥2 即可落盘, 不必打满 30 发)
void SavePatternToIni(const float pattern[30][2], int count) {
    FILE* f = NULL;
    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%srecoil_pattern.ini", kDataDir);   // 绝对路径, 不依赖工作目录
    fopen_s(&f, path, "w");
    if (!f) { printf("[Recoil] 写 ini 失败: %s\n", path); return; }
    fprintf(f, "[Recoil]\n");
    fprintf(f, "count=%d\n", count);
    for (int i = 0; i < count && i < 30; i++) {
        fprintf(f, "bullet%02d=%.2f,%.2f\n", i + 1, pattern[i][0], pattern[i][1]);
    }
    fclose(f);
    g_patternCount = count;
    g_patternFromIni.store(true);
    printf("[Recoil] 实测弹道 %d 发已保存到 %s 并立即生效\n", count, path);
}

// 从 ini 加载实测弹道(绝对路径, 不依赖工作目录)
// 返回 true = 加载到有效数据(≥2 发); 失败时保持调用方传入的表不变(内置模板)
bool LoadPatternFromIni(float pattern[30][2]) {
    FILE* f = NULL;
    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%srecoil_pattern.ini", kDataDir);
    fopen_s(&f, path, "r");
    if (!f) return false;   // 没有实测文件, 用内置近似模板

    char line[128];
    int n = 0;
    int want = 30;
    bool hasCount = false;
    while (fgets(line, sizeof(line), f)) {
        int c;
        if (sscanf_s(line, "count=%d", &c) == 1) { want = c; hasCount = true; continue; }
        if (n >= 30) break;
        float x, y;
        if (sscanf_s(line, "bullet%*d=%f,%f", &x, &y) == 2) {
            pattern[n][0] = x; pattern[n][1] = y;
            n++;
        }
    }
    fclose(f);

    // 有效条件: 至少解析出 2 发即可用; count 与实读数不一致时按实读发生效并提示
    // (兼容没有 count 行的旧版文件 / 写文件中断的半截文件)
    if (n >= 2) {
        g_patternCount = n;
        g_patternFromIni.store(true);
        if (hasCount && n != want)
            printf("[Recoil] ini count=%d 但实读 %d 发(文件不完整?), 按 %d 发生效\n", want, n, n);
        printf("[Recoil] 已从 %s 加载实测弹道 %d 发\n", path, n);
        return true;
    }

    printf("[Recoil] ini 无有效弹道数据(%d 发), 使用内置近似模板\n", n);
    return false;
}

// 把当前热键配置写入 display.ini(重绑定后保存, 下次启动自动恢复)
void SaveHotkeyToIni() {
    FILE* f = NULL;
    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%sdisplay.ini", kDataDir);   // 绝对路径: 加载/保存指向同一个文件
    fopen_s(&f, path, "w");
    if (!f) return;
    fprintf(f, "[Hotkey]\n");
    fprintf(f, "mods=%u\n", g_hotkeyMods);   // MOD_CONTROL=2 / MOD_ALT=1 / MOD_SHIFT=4
    fprintf(f, "vk=%u\n", g_hotkeyVk);       // 虚拟键码(如 VK_DELETE=46)
    fprintf(f, "ragevk=%u\n", g_rageHotkeyVk);   // Rage 热键
    fprintf(f, "bhopvk=%u\n", g_bhopHotkeyVk);   // Bhop 热键
    fclose(f);
    printf("[Hotkey] 已保存到 display.ini\n");
}

// 从 display.ini 读取热键配置(文件不存在则保持默认 DEL)
void LoadHotkeyFromIni() {
    FILE* f = NULL;
    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%sdisplay.ini", kDataDir);   // 绝对路径: 加载/保存指向同一个文件
    fopen_s(&f, path, "r");
    if (!f) return;
    char line[128];
    unsigned mods = 0, vk = VK_DELETE;
    bool hasVk = false, hasRageVk = false;
    while (fgets(line, sizeof(line), f)) {
        unsigned v;
        if (sscanf_s(line, "mods=%u", &v) == 1)      { mods = v; }
        else if (sscanf_s(line, "vk=%u", &v) == 1)   { vk = v; hasVk = true; }
        else if (sscanf_s(line, "ragevk=%u", &v) == 1) { g_rageHotkeyVk = v; hasRageVk = true; }
        else if (sscanf_s(line, "bhopvk=%u", &v) == 1) { g_bhopHotkeyVk = v; }
    }
    fclose(f);
    if (hasVk) {
        g_hotkeyMods = mods & ~MOD_WIN;   // Win 不作热键修饰符(否则 Win+X 被系统热键吞掉)
        g_hotkeyVk = vk;
        printf("[Hotkey] 已从 display.ini 加载热键(mods=%u vk=%u)\n", mods, vk);
    }
    if (hasRageVk) UpdateRageHotkeyString();
    UpdateBhopHotkeyString();
    printf("[Hotkey] Rage 热键: %u, Bhop 热键: %u\n", g_rageHotkeyVk, g_bhopHotkeyVk);
}

// F8 热键: 重置采样器, 下一帧重建基线, 可重新校准
static void ResetRecoilSampler() {
    g_recoilSamplerDone.store(false);
    g_recoilLastShots = -1;
    g_recoilSampleCount = 0;
    g_recoilLastShotTime = 0;
    g_recoilBasePitch = 0; g_recoilBaseYaw = 0;
    memset(g_recoilSamples, 0, sizeof(g_recoilSamples));
    printf("[Recoil] 采样器已重置, 对墙打一梭子可重新校准\n");
}

// 把同一实体上相邻的 node/hp/team 三个字段一次 RPM 读回
// (跨进程 ReadProcessMemory 是最贵的调用, 帧循环热路径从 4 次降到 1 次)
// 字段意外拉得太开(>0x200)时回退逐个读, 保证游戏版本变化后仍正确
static bool ReadEntityBase(DWORD64 ent, DWORD64& node, int& hp, int& team) {
    DWORD64 lo = g_m_pGameSceneNode;
    if (g_m_iHealth < lo) lo = g_m_iHealth;
    if (g_m_iTeamNum < lo) lo = g_m_iTeamNum;
    DWORD64 hi = g_m_pGameSceneNode + 8;
    if (g_m_iHealth + 4 > hi) hi = g_m_iHealth + 4;
    if (g_m_iTeamNum + 4 > hi) hi = g_m_iTeamNum + 4;

    if (hi - lo > 0x200) {   // 回退路径: 逐个读(正确性优先)
        node = ReadMemory<DWORD64>(ent + g_m_pGameSceneNode);
        hp = ReadMemory<int>(ent + g_m_iHealth);
        team = ReadMemory<int>(ent + g_m_iTeamNum);
        return true;
    }

    BYTE buf[0x200];
    if (!ReadProcessMemory(g_hProcess, (LPCVOID)(ent + lo), buf, (SIZE_T)(hi - lo), NULL)) return false;
    node = *(DWORD64*)(buf + (g_m_pGameSceneNode - lo));
    hp = *(int*)(buf + (g_m_iHealth - lo));
    team = *(int*)(buf + (g_m_iTeamNum - lo));
    return true;
}

// ESP 工作线程(独立线程, 循环执行):
//   - 每 800ms: 全量扫描实体列表, 筛出玩家实体(血/队伍有效), 读名字, 更新缓存
//   - 每 33ms:  对缓存实体读实时坐标/血量, 世界坐标转屏幕坐标, 产出画框列表

// (已撤) SendKey / SendInput 键盘与相对鼠标 / mouse_event / dwForceJump 全局写入:
// 都属于"劫持客户端操作" — 用户多次要求不要碰 OS 输入与 force-button 全局。
// 外置这里只保留线程本身(读桥), 移动完全交给内部 DLL 的 usercmd 写入(用户按键不被动改)。

// ============ 移动线程: 只读桥状态, 不做任何输入注入 ============
static void MovementThread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    while (true) {
        UpdateBridge();
        g_strafeActive.store(false);   // 外部不再模拟转向 → 自瞄的"鼠标让位"检测始终有效
        Sleep(50);
    }
}

// ============ 自瞄线程(4ms): 读最新视角/目标头骨 → 时间基准平滑 → 写回 dwViewAngles ============
// ESP 主循环 30~60ms 才跑一帧(每个敌人 5 条 BVH 射线 + 读骨骼), 原来在那里每帧 95% 步进
// 等于每隔几十毫秒把视角"甩"一次, 目标一动就是抖。这里 4ms 采一次视角, 用 dt 折算步进:
// g_aimbotSmooth 语义不变(33ms 后还剩的比例), 但运动变成连续的。
static bool ReadTargetHeadWorld(DWORD64 ent, Vec3& head)
{
    int hp = ReadMemory<int>(ent + g_m_iHealth);
    if (hp <= 0 || hp > 100) return false;
    DWORD64 node = ReadMemory<DWORD64>(ent + g_m_pGameSceneNode);
    if (node < 0x100000) return false;
    // 与 ESP 相同的头部取法: 骨骼 6(头骨); 用根骨骼做距离异常过滤, 失败回退 脚底+72
    DWORD64 bms = node + 320;
    DWORD64 bArr = ReadMemory<DWORD64>(bms + 0x80);
    int bcnt = (int)ReadMemory<unsigned>(bms + 0x90);
    if (bArr > 0x100000 && bcnt > 6 && bcnt <= 200) {
        float bb[7 * 8];   // 骨骼 0..6, 每根 32 字节 = 8 个 float
        if (ReadProcessMemory(g_hProcess, (LPCVOID)bArr, bb, sizeof(bb), NULL)) {
            float dx = bb[6 * 8 + 0] - bb[0], dy = bb[6 * 8 + 1] - bb[1], dz = bb[6 * 8 + 2] - bb[2];
            if (dx * dx + dy * dy + dz * dz <= 300.0f * 300.0f) {
                head = { bb[6 * 8 + 0], bb[6 * 8 + 1], bb[6 * 8 + 2] };
                return true;
            }
        }
    }
    Vec3 foot = ReadMemory<Vec3>(node + g_m_vecAbsOrigin);
    if (foot.x == 0 && foot.y == 0 && foot.z == 0) return false;
    head = { foot.x, foot.y, foot.z + 72.0f };
    return true;
}

static void AimThread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);   // 进程整体 BELOW_NORMAL, 自瞄线程提到最高
    LARGE_INTEGER lastQ = { 0 };   // QPC: 4ms 线程不能用 15.6ms 分辨率的 GetTickCount 算 dt
    static float lastOutYaw = 0.0f;   // 上次写出去的 yaw/pitch(用来识别玩家鼠标转动)
    static float lastOutPitch = 0.0f;
    static float prevReadYaw = 0.0f, prevReadPitch = 0.0f;   // 上一轮读到的视角(没写的时候用它当基准)
    static bool havePrevRead = false;
    static bool haveLastOut = false;
    static DWORD lastWriteTick = 0;
    static DWORD yieldUntil = 0;      // 玩家鼠标在动 → 让位到该时刻
    DWORD lastLog = 0;
    int frames = 0, flips = 0, lastSign = 0;
    while (true) {
        DWORD64 ent = g_aimTargetEnt.load();
        g_aimNorm.store(999.0f);
        bool rageNow = g_rageMode.load();
        if ((!g_aimbotEnabled.load() && !rageNow) || !g_dwViewAngles || ent == 0) {
            if (g_pBridge) g_pBridge->aimActive = 0;
            haveLastOut = false; g_aimActive.store(false);
            Sleep(1);
            continue;
        }
        DWORD64 lp = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
        if (lp < 0x100000) { g_aimActive.store(false); Sleep(1); continue; }
        int myHp = ReadMemory<int>(lp + g_m_iHealth);
        if (myHp <= 0 || myHp > 100) { haveLastOut = false; g_aimActive.store(false); Sleep(1); continue; }

        DWORD64 myNode = ReadMemory<DWORD64>(lp + g_m_pGameSceneNode);
        if (myNode < 0x100000) { g_aimActive.store(false); Sleep(1); continue; }
        Vec3 myPos = ReadMemory<Vec3>(myNode + g_m_vecAbsOrigin);
        Vec3 vo = { 0, 0, 64.0f };
        if (g_m_vecViewOffset) {
            Vec3 v = ReadMemory<Vec3>(lp + g_m_vecViewOffset);
            if (v.z > 40.0f && v.z < 90.0f) vo = v;
        }
        Vec3 va = ReadMemory<Vec3>(g_clientBase + g_dwViewAngles);
        if (!(fabsf(va.x) < 90.0f && fabsf(va.y) < 360.0f)) { g_aimActive.store(false); Sleep(1); continue; }

        // 玩家鼠标让权: 自瞄每 4ms 写一次视角, 玩家想转去别处会被一直拽回来。
        // 用"读到的 yaw - 我们上次写入的 yaw"识别真实鼠标转动, 超过阈值就暂停 250ms。
        DWORD nowT = GetTickCount();
        if (g_strafeActive.load()) {
            // AutoStrafe 正在写 dwViewAngles: 这个 yaw 变化不是鼠标 → 不触发让位, 只把基准跟上
            haveLastOut = false;
            prevReadYaw = va.y; prevReadPitch = va.x; havePrevRead = true;
        }
        else {
            // 基准: 上轮写过 → 用写进去的值(差值 = 纯鼠标); 上轮让位没写 → 用上轮读到的值(逐帧鼠标增量)。
            // 这样"玩家一直转鼠标"时可以让位一直续期, 停下后 250ms 自动恢复锁定。
            if (haveLastOut || havePrevRead) {
                float baseYaw = haveLastOut ? lastOutYaw : prevReadYaw;
                float basePitch = haveLastOut ? lastOutPitch : prevReadPitch;
                float mdy = va.y - baseYaw;
                while (mdy > 180.0f) mdy -= 360.0f;
                while (mdy < -180.0f) mdy += 360.0f;
                float mdp = va.x - basePitch;
                // rage 模式下不让位: 你动鼠标它也不松手(暴力锁)
                if (!g_rageMode.load() && (fabsf(mdy) > 0.12f || fabsf(mdp) > 0.12f)) {   // 约 25°/s 以上算玩家在转视角(4.7ms 一轮)
                    yieldUntil = nowT + 250;
                    haveLastOut = false;
                }
            }
            prevReadYaw = va.y; prevReadPitch = va.x; havePrevRead = true;
        }
        if (nowT < yieldUntil && !g_rageMode.load()) { g_aimActive.store(false); Sleep(1); continue; }

        Vec3 head;
        if (!ReadTargetHeadWorld(ent, head)) { haveLastOut = false; g_aimActive.store(false); Sleep(1); continue; }

        float ex = myPos.x, ey = myPos.y, ez = myPos.z + vo.z;
        float vx = head.x - ex, vy = head.y - ey, vz = head.z - ez;
        float d2 = sqrtf(vx * vx + vy * vy);
        float yawTo = atan2f(vy, vx) * 57.2957795f;
        float pitchTo = -atan2f(vz, d2) * 57.2957795f;
        float dyaw = yawTo - va.y;
        while (dyaw > 180.0f) dyaw -= 360.0f;
        while (dyaw < -180.0f) dyaw += 360.0f;
        float dpitch = pitchTo - va.x;
        float aimNorm = sqrtf(dyaw * dyaw + dpitch * dpitch);
        g_aimNorm.store(aimNorm);
        // rage: 无视 FOV, 只要 ESP 选了可见敌人就锁(锁头颗秒)
        bool engage = rageNow || aimNorm <= g_aimbotFov;
        // Trigger 开启时: rage 热键开着 或 按住开火键 才锁 —— bhop 赶路时自瞄不抢视角
        bool fireHeld = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (g_triggerEnabled.load() && !fireHeld && !rageNow) engage = false;
        g_aimActive.store(engage);
        g_aimScopeReq.store(engage && IsScopedWeaponIdx(g_localWeaponDef.load()));   // 锁定时请求开镜(开镜类武器)
        if (g_pBridge) g_pBridge->aimActive = engage ? 1 : 0;   // 告诉 DLL: 锁定中别动视角
        if (!engage) { g_aimNorm.store(999.0f); haveLastOut = false; Sleep(1); continue; }

        // ★ GetTickCount 只有 ~15.6ms 分辨率: 4ms 线程会得到 dt=0 与 dt=15ms 交替, 步进在 0.04 / 0.74 之间跳(还是抖)。
        //   这里用 QueryPerformanceCounter 取真实 dt。
        static LARGE_INTEGER qpf = { 0 };
        if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
        LARGE_INTEGER nowQ; QueryPerformanceCounter(&nowQ);
        float dt = lastQ.QuadPart ? (float)((double)(nowQ.QuadPart - lastQ.QuadPart) / (double)qpf.QuadPart) : 0.004f;
        lastQ = nowQ;
        if (dt < 0.001f) dt = 0.001f;
        if (dt > 0.05f) dt = 0.05f;

        // g_aimbotSmooth 语义 = 33ms 后剩余比例(0.05 → 33ms 走 95%); 按实际 dt 折算
        float s = g_aimbotSmooth;
        if (s < 0.002f) s = 0.002f;
        if (s > 0.95f) s = 0.95f;
        // rage 模式(热键开 或 按住开火): 跳过平滑, 一步到位秒到头
        float step = (rageNow || (g_triggerEnabled.load() && fireHeld)) ? 1.0f : (1.0f - powf(s, dt / 0.033f));

        float yaw = va.y + dyaw * step;
        float pitch = va.x + dpitch * step;

        // 压枪补偿: 减去累计后坐力角度(punch)。DLL 活着时由内部压枪接管, 外部跳过避免双份
        float rcsP = 0.0f, rcsY = 0.0f;
        bool dllRcs = (g_pBridge && g_pBridge->dllAlive != 0 && g_pBridge->reserved[1] != 0);
        if (g_rcsEnabled && !dllRcs && g_m_pAimPunchServices && g_m_vecCsViewPunchAngle) {
            int shots = ReadMemory<int>(lp + g_m_iShotsFired);
            if (shots > 1) {
                DWORD64 ps = ReadMemory<DWORD64>(lp + g_m_pAimPunchServices);
                if (ps > 0x100000) {
                    float ppitch = ReadMemory<float>(ps + g_m_vecCsViewPunchAngle);
                    float pyaw = ReadMemory<float>(ps + g_m_vecCsViewPunchAngle + 4);
                    rcsP = ppitch * g_rcsScale;
                    rcsY = pyaw * g_rcsScale;
                    yaw -= rcsY;
                    pitch -= rcsP;
                }
            }
        }

        Vec3 out = { pitch, yaw, 0.0f };
        WriteProcessMemory(g_hProcess, (LPVOID)(g_clientBase + g_dwViewAngles), &out, sizeof(out), NULL);
        lastOutYaw = out.y; lastOutPitch = out.x; lastWriteTick = GetTickCount(); haveLastOut = true;

        // 抖动诊断(节流 2 秒): flips = 相邻帧 dyaw 变号次数(理想为 0), err 越小越贴头
        frames++;
        int sign = dyaw > 0.02f ? 1 : (dyaw < -0.02f ? -1 : 0);
        if (sign != 0) { if (lastSign != 0 && sign != lastSign) flips++; lastSign = sign; }
        if (nowT - lastLog > 2000) {
            printf("[AimT] err=(%.2f, %.2f) step=%.2f flips=%d/%d\n", dyaw, dpitch, step, flips, frames);
            lastLog = nowT; flips = 0; frames = 0; lastSign = 0;
        }
        Sleep(1);
    }
}

void EspWorkerThread() {
    float matrix[16];                             // 视角矩阵(每轮刷新)
    static BYTE chunkBuf[0x70 * 512];             // 单块实体数据缓冲(identity 步长 0x70, 实测)

    std::vector<EntityData> cachedEntities;       // 玩家实体缓存(800ms 全量扫描一次)
    DWORD lastFullScan = 0;                       // 上次全量扫描时间
    bool firstDiag = true;                        // 首轮扫描打印诊断

    while (true) {
        if (!g_hProcess || !g_clientBase) { Sleep(1000); continue; }   // 未初始化, 等待

        // 实体列表入口: ges=[client+dwEntityList] → elist=[ges+0x10](chunk 指针数组)
        // (提前到这里: 本地武器查表也要用; 3 次轻量读取, 与 ESP 开关无关)
        DWORD64 ges = ReadMemory<DWORD64>(g_clientBase + g_dwEntityList);
        DWORD64 elist = ReadMemory<DWORD64>(ges + 0x10);
        if (!ges || !elist) { Sleep(100); continue; }

        // 诊断(节流 3 秒): 游戏更新后实体扫描结果异常时, 打印 ges 周边指针候选定位新布局
        {
            static DWORD lastEntLog = 0;
            DWORD ten = GetTickCount();
            if (ten - lastEntLog > 3000) {
                printf("[Ent] ges=0x%llX elist=0x%llX:", ges, elist);
                for (int o = 0; o < 0x50; o += 8) {
                    DWORD64 v = ReadMemory<DWORD64>(ges + o);
                    if (v > 0x100000) printf(" +%X=0x%llX", o, v);
                }
                DWORD64 ch0 = ReadMemory<DWORD64>(elist + 0x8);
                printf(" chunk0=0x%llX", ch0);
                if (ch0 > 0x100000) {
                    printf(" ent0=0x%llX ent1=0x%llX",
                           ReadMemory<DWORD64>(ch0), ReadMemory<DWORD64>(ch0 + 0x70));
                }
                printf("\n");
                lastEntLog = ten;
            }
        }

        // ============ 读取本地武器(压枪路径用, 与 ESP 开关无关) ============
        // 链路: 本地pawn → m_pWeaponServices → m_hActiveWeapon(句柄) → 查表 → 武器实体
        int clipAmmo = -1, recoilStep = 0;
        g_localWeaponDef.store(0);
        {
            static bool dbgW = true;   // 首轮打印全链路诊断
            DWORD64 lp = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
            DWORD64 ws = 0, wchunk = 0, weapon = 0;
            DWORD wh = 0;
            int widx = -1;
            if (lp > 0x100000) {
                // 本地玩家槽位 → spotted 掩码位(0 起 = slot-1)
                if (g_m_hController) {
                    DWORD lh = ReadMemory<DWORD>(lp + g_m_hController);
                    int lslot = lh & 0x7FFF;
                    if (lslot >= 1 && lslot <= 64) g_localSlotBit = lslot - 1;
                }
                ws = ReadMemory<DWORD64>(lp + g_m_pWeaponServices);
                if (ws > 0x100000) {
                    wh = ReadMemory<DWORD>(ws + g_m_hActiveWeapon);
                    widx = wh & 0x7FFF;
                    int wslot = widx + 5119;   // ★实测: 句柄低15位 + 5119 = identity 槽位(与 controller 同一规律)
                    wchunk = ReadMemory<DWORD64>(elist + 0x8 * (wslot >> 9) + 0x8);
                    if (wchunk > 0x100000) {
                        weapon = ReadMemory<DWORD64>(wchunk + 0x70 * (wslot & 0x1FF));
                        if (weapon > 0x100000) {
                            int c = ReadMemory<int>(weapon + g_m_iClip1);
                            if (c >= 0 && c <= 250) {   // 弹匣数在合理范围 = 确实是武器实体
                                clipAmmo = c;
                                recoilStep = ReadMemory<int>(weapon + g_m_iRecoilIndex) + 1;
                            }
                            if (g_m_AttributeManager && g_m_AttributeContainerItem && g_m_iItemDefinitionIndex) {
                                unsigned short def = ReadMemory<unsigned short>
                                    (weapon + g_m_AttributeManager + g_m_AttributeContainerItem + g_m_iItemDefinitionIndex);
                                if (def > 0 && def <= 2000) g_localWeaponDef.store((int)def);
                            }
                        }
                    }
                }
            }
            if (dbgW) {
                printf("[Wpn] widx=%d slot=%d weapon=0x%llX clip=%d recoil=%d\n",
                       widx, widx + 5119, weapon, clipAmmo, recoilStep);
                dbgW = false;
            }
        }

        // ============ 弹道自动采样(用累计开枪数触发, 无限子弹也可靠) ============
        // 触发信号: m_iShotsFired 每发单调 +1(与弹匣/无限子弹无关, m_iRecoilIndex 会振荡不可靠)
        // 落盘规则: 只写一次! 采满 30 发或停火 400ms 落盘后采样器休眠(F8 重置后可重新校准)
        {
            DWORD64 lp3 = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
            int shots = 0;
            if (lp3 > 0x100000) shots = ReadMemory<int>(lp3 + g_m_iShotsFired);

            if (g_recoilLastShots < 0) {
                g_recoilLastShots = shots;   // 启动基线, 不采样(避免未开火假采样)
            }
            else if (!g_recoilSamplerDone.load() && shots > g_recoilLastShots) {
                // 新开了一发: 记录累计弹道
                // ★实测结论: m_vecCsViewPunchAngle 的第 3 个 float(+8) 是累计垂直弹道,
                //   第 1 个(+0) 是横向, 第 2 个(+4) 是瞬态脉冲(会衰减, 不可用)
                g_recoilLastShots = shots;
                g_recoilLastShotTime = GetTickCount();
                if (g_recoilSampleCount < 30) {
                    DWORD64 ps = ReadMemory<DWORD64>(lp3 + g_m_pAimPunchServices);
                    if (ps > 0x100000) {
                        float px = ReadMemory<float>(ps + g_m_vecCsViewPunchAngle + 0);  // 水平偏移
                        float pz = ReadMemory<float>(ps + g_m_vecCsViewPunchAngle + 8);  // 累计垂直弹道
                        g_recoilSamples[g_recoilSampleCount][0] = px;
                        g_recoilSamples[g_recoilSampleCount][1] = -pz;   // 取正 = 弹道上移方向
                        g_recoilSampleCount++;
                        // ★采样期间不 printf: 控制台逐行渲染非常慢, 开火 30 发连打 30 次
                        //   printf 正是"一开火就掉帧"的元凶之一; 落盘时一次性打印
                        if (g_recoilSampleCount >= 30) {
                            // 采满 30 发: 落盘一次并休眠
                            SavePatternToIni(g_recoilSamples, 30);
                            memcpy(g_pattern, g_recoilSamples, sizeof(g_pattern));
                            g_recoilSamplerDone.store(true);
                            printf("[Recoil] 校准完成(30 发), 已保存, 采样器休眠; 按 F8 可重新校准\n");
                        }
                    }
                }
            }
            else if (!g_recoilSamplerDone.load() && g_recoilSampleCount >= 2 && GetTickCount() - g_recoilLastShotTime > 400) {
                // 停火 400ms 且未满 30 发: 按实际发数落盘一次并休眠
                SavePatternToIni(g_recoilSamples, g_recoilSampleCount);
                memcpy(g_pattern, g_recoilSamples, sizeof(g_pattern));
                g_recoilSamplerDone.store(true);
                printf("[Recoil] 停火落盘 %d 发, 采样器休眠, 按 F8 可重新校准\n", g_recoilSampleCount);
            }
        }

        // ============ 连射发数跟踪(供状态栏/红点显示, 替代会振荡的 m_iRecoilIndex) ============
        // m_iRecoilIndex 在无限子弹下 ±1 振荡不可靠; 这里用 m_iShotsFired 自己数"本梭打了几发":
        // 连续射击(间隔 <400ms)每发 +1, 停火 400ms 归零
        {
            DWORD64 lp4 = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
            int shotsNow = 0;
            if (lp4 > 0x100000) shotsNow = ReadMemory<int>(lp4 + g_m_iShotsFired);

            if (g_burstLastShots < 0) {
                g_burstLastShots = shotsNow;
            }
            else if (shotsNow > g_burstLastShots) {
                DWORD nowB = GetTickCount();
                g_burstShots = (nowB - g_burstLastTime < 400) ? g_burstShots + 1 : 1;
                g_burstLastTime = nowB;
                if (g_burstShots > 30) g_burstShots = 30;
            }
            else if (g_burstShots > 0 && GetTickCount() - g_burstLastTime > 400) {
                g_burstShots = 0;   // 停火, 归零等下一梭
            }
            g_burstLastShots = shotsNow;
        }

        // ESP 被关闭: 只清空画框/追踪线, 仍发布武器信息(弹道路径/状态栏继续显示), 低占空比轮询
        if (!g_isEspEnabled.load()) {
            std::vector<Box> empty;
            EnterCriticalSection(&g_boxListLock);
            g_boxList.swap(empty);
            g_closestScreen.x = -1; g_closestScreen.y = -1;
            g_closestDist = -1;
            g_clipAmmo = clipAmmo;
            g_recoilStep = g_burstShots;
            g_aimTargetEnt.store(0);              // ESP 关闭时不要留着一个过期目标给 AimThread
            LeaveCriticalSection(&g_boxListLock);
            Sleep(50);
            continue;
        }

        // 刷新视角矩阵(每帧都要, 玩家视角在动)
        ReadProcessMemory(g_hProcess, (LPCVOID)(g_clientBase + g_dwViewMatrix), matrix, sizeof(matrix), NULL);

        DWORD64 local = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerController);
        if (!local) { Sleep(100); continue; }

        int myTeam = ReadMemory<int>(local + g_m_iTeamNum);   // 本地队伍(画框配色用)

        // ============ 全量扫描(500ms 一次) ============
        DWORD now = GetTickCount();
        // C4 检测用当前游戏时间(engine2 tick/64, CS2 专用)
        float curtime = GetGameTime();
        static bool hadC4 = false;
        bool foundC4 = false;
        if (cachedEntities.empty() || now - lastFullScan > 800) {
            cachedEntities.clear();
            g_geoDyn.clear();                   // 动态障碍列表随扫描重建(门/道具/烟雾)
            std::unordered_set<DWORD64> seen;   // 实体指针去重(防跨块重复扫描)
            int scanIds = 0, scanChunks = 0;    // 诊断: 有效 chunk 数 / identity 数
            long long scanRead = 0;

            // 遍历 256 个 chunk（每块 512 个 identity、步长 0x70），覆盖 131072 槽位
            for (int ci = 0; ci < 256; ci++) {
                DWORD64 chunk = ReadMemory<DWORD64>(elist + 0x8 * ci + 0x8);   // 第 ci 块指针
                if (!chunk || chunk < 0x100000) continue;
                scanChunks++;

                // 整块一次性读进本地缓冲(快), 再在缓冲里解析(微秒级)
                SIZE_T bytesRead = 0;
                BOOL ok = ReadProcessMemory(g_hProcess, (LPCVOID)chunk, chunkBuf, sizeof(chunkBuf), &bytesRead);
                int itemCount = ok ? (int)(bytesRead / 0x70) : 0;   // 实际读到的 identity 数量
                scanRead += bytesRead;

                for (int item = 0; item < 512; item++) {
                    if (ci == 0 && item == 0) continue;   // 跳过槽位 0(世界实体)
                    int entIndex = ci * 512 + item;       // 实体索引(槽位号)

                    DWORD64 ent = 0;
                    // identity 偏移 0x00 = 实体指针; 缓冲内有的从缓冲读, 没有的直接读内存
                    if (item < itemCount) memcpy(&ent, chunkBuf + item * 0x70, 8);
                    else ent = ReadMemory<DWORD64>(chunk + 0x70 * item);

                    if (!ent || ent < 0x100000 || seen.count(ent)) continue;   // 空槽/无效/重复
                    seen.insert(ent);
                    scanIds++;

                    // C4 检测(不依赖游戏时钟): m_bBombTicking=1 表示 C4 在走表
                    // ★多重交叉验证(防垃圾数据误判): 走表=1 且 时长≈40 且 炸弹点编号合法
                    if (g_m_bBombTicking && g_m_flTimerLength && g_m_nBombSite) {
                        BYTE ticking = ReadMemory<BYTE>(ent + g_m_bBombTicking);
                        if (ticking) {
                            float tlen = ReadMemory<float>(ent + g_m_flTimerLength);
                            int site = ReadMemory<int>(ent + g_m_nBombSite);
                            if (tlen >= 38.0f && tlen <= 42.0f && site >= 0 && site <= 5) {
                                if (!hadC4) {   // ★跨轮状态: 上一轮没有、本轮首次发现 = 安放/重新安放时刻
                                    g_c4PlantReal = curtime;   // 差值计时起点(realtime 兜底钟)
                                    g_c4TimerLen = tlen;
                                    g_c4BlowTime = ReadMemory<float>(ent + g_m_flC4Blow);   // 仅记录(诊断用)
                                }
                                // C4 世界坐标: 场景节点 → m_vecAbsOrigin(爆炸物位置标记用)
                                DWORD64 c4Node = ReadMemory<DWORD64>(ent + g_m_pGameSceneNode);
                                if (c4Node > 0x100000) {
                                    Vec3 cp = ReadMemory<Vec3>(c4Node + g_m_vecAbsOrigin);
                                    if (cp.x != 0 || cp.y != 0 || cp.z != 0) {
                                        g_c4PosX = cp.x; g_c4PosY = cp.y; g_c4PosZ = cp.z;
                                        g_c4PosValid = true;
                                    }
                                }
                                foundC4 = true;
                            }
                        }
                    }

                    // 玩家过滤器: 血量 1~100 且队伍是 T(2)/CT(3) (hp/team 相邻, 一次 RPM 读回)
                    int hp = 0, team = 0;
                    {
                        DWORD64 slo = g_m_iHealth < g_m_iTeamNum ? g_m_iHealth : g_m_iTeamNum;
                        DWORD64 shi = (g_m_iHealth > g_m_iTeamNum ? g_m_iHealth : g_m_iTeamNum) + 4;
                        BYTE sbuf[0x200];
                        if (shi - slo <= sizeof(sbuf) &&
                            ReadProcessMemory(g_hProcess, (LPCVOID)(ent + slo), sbuf, (SIZE_T)(shi - slo), NULL)) {
                            hp = *(int*)(sbuf + (g_m_iHealth - slo));
                            team = *(int*)(sbuf + (g_m_iTeamNum - slo));
                        }
                    }
                    // 玩家过滤器: 血量 1~100 且队伍是 T(2)/CT(3) (hp/team 相邻, 一次 RPM 读回)
                    if (hp <= 0 || hp > 100 || (team != 2 && team != 3)) {
                        // ---- 非玩家实体: 收集动态障碍(门/可破坏物/物理道具/烟雾弹) ----
                        if (g_m_pCollision && g_m_vecMins && g_m_vecMaxs && g_m_nSolidType && g_m_usSolidFlags) {
                            DWORD64 colPtr = ReadMemory<DWORD64>(ent + g_m_pCollision);
                            if (colPtr > 0x100000) {
                                BYTE cb[0x70] = { 0 };
                                SIZE_T got = 0;
                                if (ReadProcessMemory(g_hProcess, (LPCVOID)colPtr, cb, sizeof(cb), &got) && got >= 0x60) {
                                    Vec3 bmin, bmax;
                                    memcpy(&bmin, cb + g_m_vecMins, 12);
                                    memcpy(&bmax, cb + g_m_vecMaxs, 12);
                                    BYTE solidType = cb[g_m_nSolidType];
                                    unsigned short solidFlags = 0;
                                    memcpy(&solidFlags, cb + g_m_usSolidFlags, 2);
                                    char cls[96] = { 0 };
                                    bool haveCls = GetEntityClassName(ent, cls, sizeof(cls));
                                    if (haveCls && strstr(cls, "SmokeGrenadeProjectile")) {
                                        // 烟雾投掷物: 不走固体判定(投掷物碰撞在飞行/爆开后常被引擎清掉)
                                        bool spawned = g_m_bSmokeEffectSpawned && ReadMemory<BYTE>(ent + g_m_bSmokeEffectSpawned) != 0;
                                        bool did = g_m_bDidSmokeEffect && ReadMemory<BYTE>(ent + g_m_bDidSmokeEffect) != 0;
                                        if (spawned || did) {
                                            Vec3 dp = g_m_vSmokeDetonationPos ? ReadMemory<Vec3>(ent + g_m_vSmokeDetonationPos) : Vec3{ 0, 0, 0 };
                                            if (fabsf(dp.x) < 20000.0f && fabsf(dp.y) < 20000.0f && fabsf(dp.z) < 20000.0f && (dp.x != 0 || dp.y != 0 || dp.z != 0))
                                                GeoDynAddSmoke(dp, 144.0f, ent);
                                        }
                                    } else if (haveCls && (strstr(cls, "Prop") || strstr(cls, "Door"))) {
                                        // SOLID_BSP/BBOX/OBB/OBB_YAW + SOLID_VPHYSICS(6):
                                        // 实测 CS2 里门/动态道具全是 solidType=6(SOLID_VPHYSICS), 之前只认 1..4 → g_geoDyn 恒空
                                        bool solidOk = ((solidType >= 1 && solidType <= 4) || solidType == 6) && !(solidFlags & 0x0C);
                                        if (solidOk) {
                                            float ex = bmax.x - bmin.x, ey = bmax.y - bmin.y, ez = bmax.z - bmin.z;
                                            if (ex > 4.0f && ey > 4.0f && ez > 4.0f &&
                                                ex < 2000.0f && ey < 2000.0f && ez < 2000.0f && (ex + ey + ez) > 30.0f) {
                                                DWORD64 dnode = ReadMemory<DWORD64>(ent + g_m_pGameSceneNode);
                                                if (dnode > 0x100000) {
                                                    BYTE dorm = g_m_bDormant ? ReadMemory<BYTE>(dnode + g_m_bDormant) : 0;
                                                    if (!dorm) {
                                                        Vec3 origin = ReadMemory<Vec3>(dnode + g_m_vecAbsOrigin);
                                                        Vec3 ang = g_m_angAbsRotation ? ReadMemory<Vec3>(dnode + g_m_angAbsRotation) : Vec3{ 0, 0, 0 };
                                                        if (origin.x != 0 || origin.y != 0 || origin.z != 0)
                                                            GeoDynAddObb(origin, ang, bmin, bmax, ent, dnode);
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        continue;
                    }

                    EntityData data;
                    data.ent = ent;
                    data.index = entIndex;
                    data.name = "BOT"; // 默认名字（读不到名字时保持）

                    // 读玩家名字(四层跳转), 失败则保持默认名
                    char cName[128] = { 0 };
                    if (ReadPlayerName(ent, elist, cName, sizeof(cName)) && IsValidName(cName)) {
                        data.name = cName;
                        if (firstDiag) printf("[Found] Idx=%d Name='%s'\n", entIndex, cName);
                    }

                    cachedEntities.push_back(data);
                }
            }

            // 清理已不存在实体的可见性滞回状态
            for (auto it = g_visSmooth.begin(); it != g_visSmooth.end();)
                if (!seen.count(it->first)) it = g_visSmooth.erase(it); else ++it;

            if (firstDiag) {
                printf("[Diag] Entities with HP found: %zu\n", cachedEntities.size());
                firstDiag = false;
            }
            // 扫描进度诊断(节流 3 秒): 有效 chunk 数 / identity 数 / 读到的字节数, 定位是没扫到还是被过滤
            {
                static DWORD lastScanLog = 0;
                DWORD tsn = GetTickCount();
                if (tsn - lastScanLog > 3000) {
                    printf("[Scan] chunks=%d identities=%d readMB=%.1f players=%zu\n",
                           scanChunks, scanIds, scanRead / 1048576.0, cachedEntities.size());
                    lastScanLog = tsn;
                }
            }
            // C4 已拆/爆炸(本轮未再发现走表的 C4) → 清除倒计时与位置
            if (!foundC4 && hadC4) {
                g_c4BlowTime = 0.0f; g_c4TimeLeft = 0.0f; g_c4PlantReal = 0.0f;
                g_c4PosValid = false; g_c4ScreenX = -1; g_c4ScreenY = -1; g_c4DistM = 0.0f;
            }
            hadC4 = foundC4;
            lastFullScan = now;
        }

        // ============ 每帧更新: 缓存实体 → 屏幕框 ============
        GeoDynRefresh();   // 动态障碍(门/道具)每 200ms 刷新一次世界变换
        // 先读本地玩家世界坐标与眼位偏移(掩体射线起点/找「离我实体最近」的敌人用)
        Vec3 myPos = { 0, 0, 0 };
        Vec3 myViewOffset = { 0, 0, 64.0f };   // 默认眼高 64(读不到 viewOffset 时兜底)
        Vec3 myViewAng = { 0, 0, 0 };          // 本地视角角(pitch, yaw, roll) — 只读, 算角度差显示用
        bool myViewAngOk = false;
        {
            DWORD64 myPawn = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
            if (myPawn > 0x100000) {
                DWORD64 myNode = ReadMemory<DWORD64>(myPawn + g_m_pGameSceneNode);
                if (myNode > 0x100000) myPos = ReadMemory<Vec3>(myNode + g_m_vecAbsOrigin);
                if (g_m_vecViewOffset) {
                    Vec3 vo = ReadMemory<Vec3>(myPawn + g_m_vecViewOffset);
                    if (vo.z > 40.0f && vo.z < 90.0f) myViewOffset = vo;   // 合理眼高范围
                }
                // 当前视角: 优先读 dwViewAngles(与自瞄写入的是同一块数据, 无延迟); m_angEyeAngles 是同步值,
                // 快速转视角时实测滞后 0.1~0.35°, 喂给自瞄做反馈会让视角在目标上小幅来回摆 → "头抖"
                bool angOk = false;
                if (g_dwViewAngles) {
                    Vec3 va = ReadMemory<Vec3>(g_clientBase + g_dwViewAngles);
                    if (fabsf(va.x) < 90.0f && fabsf(va.y) < 360.0f) { myViewAng = va; myViewAngOk = true; angOk = true; }
                }
                if (!angOk && g_m_angEyeAngles) {
                    Vec3 va = ReadMemory<Vec3>(myPawn + g_m_angEyeAngles);
                    if (fabsf(va.x) < 90.0f && fabsf(va.y) < 360.0f) { myViewAng = va; myViewAngOk = true; }
                }
            }
        }

        // ---- 落地预测: 迭代求未来落点(水平速度 × 落地时间), 在落点正下方打向下的射线 ----
        // 静态 BVH + 动态 OBB(门板/箱子/道具), 跳过烟雾; 结果(真实地面高度)写桥给 DLL 算 when。
        if (g_pBridge && g_geoReady && (myPos.x != 0.0f || myPos.y != 0.0f || myPos.z != 0.0f)) {
            DWORD64 mp = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
            if (mp > 0x100000) {
                Vec3 pv = g_m_vecVelocity ? ReadMemory<Vec3>(mp + g_m_vecVelocity) : Vec3{ 0, 0, 0 };
                int pf = g_m_fFlags ? ReadMemory<int>(mp + g_m_fFlags) : 0;
                bool pOnGround = (pf & 1) != 0;
                float gz = myPos.z; bool gok = false;
                if (pOnGround) {
                    gok = GeoGroundTrace(myPos.x, myPos.y, myPos.z + 8.0f, myPos.z - 160.0f, &gz);
                } else if (pv.z < -1.0f) {
                    float guess = myPos.z - 6.0f;
                    for (int it = 0; it < 4; it++) {
                        float dz = myPos.z - guess;
                        if (dz < 0.0f) dz = 0.0f;
                        float disc = pv.z * pv.z + 1600.0f * dz;
                        if (disc < 0.0f) { gok = false; break; }
                        float tl = (pv.z + sqrtf(disc)) / 800.0f;
                        if (tl < 0.0f) tl = 0.0f;
                        if (tl > 0.4f) tl = 0.4f;
                        float hz = 0.0f;
                        if (!GeoGroundTrace(myPos.x + pv.x * tl, myPos.y + pv.y * tl, myPos.z + 40.0f, myPos.z - 600.0f, &hz)) { gok = false; break; }
                        gok = true; guess = hz;
                    }
                    gz = guess;
                }
                if (gok) {
                    g_pBridge->groundZ = gz;
                    g_pBridge->groundStamp = (LONG)GetTickCount();
                    g_pBridge->groundValid = 1;
                } else g_pBridge->groundValid = 0;
                static DWORD lastGLog = 0;
                if (GetTickCount() - lastGLog > 1500) {
                    lastGLog = GetTickCount();
                    printf("[Gnd] og=%d pz=%.1f vz=%.1f gz=%.1f dz=%.2f ok=%d cs=%.2f hd=%d\n", (int)pOnGround, myPos.z, pv.z, gz, myPos.z - gz, (int)gok, g_groundCos, (int)g_groundHitDyn);
                }
            }
        }

        std::vector<Box> tmp;
        std::vector<Vec3> tmpHead;   // 每个框对应的头部世界坐标(算角度差用)
        std::vector<DWORD64> tmpEnt; // 每个框对应的实体指针(目标粘滞用)
        int bestIdx = -1;                          // 综合评分最低(最该打)的敌人下标
        float bestScore = 3.4e38f;                 // 综合评分 = 准星距离归一化 + 世界距离归一化
        float bestWorldM = 0;                      // 选中者的世界距离(米, 用于显示)
        static DWORD64 lastBestEnt = 0;            // 上帧选中的实体(目标粘滞)
        int stickyIdx = -1;                        // 本帧候选里上帧实体的下标
        float stickyScore = 0, stickyWorld = 0;
        static DWORD lastDistLog = 0;              // 距离诊断日志节流(每 10 秒一轮, 不再每 2 秒刷屏)
        bool doDistLog = (now - lastDistLog > 10000);
        static DWORD lastVisLog = 0;               // 掩体判定诊断节流(每 3 秒一行)
        bool doVisLog = (GetTickCount() - lastVisLog > 3000);
        std::string visDiag;                       // [Vis] 本轮每个敌人的几何掩体判定结果
        std::string visRayDiag; int visRayCnt = 0; // [Ray] 逐个命中点(最多 2 个敌人)
        for (size_t k = 0; k < cachedEntities.size(); k++) {
            DWORD64 ent = cachedEntities[k].ent;
            int dbgBlocked = -1; float dbgNear = -1.0f;   // 诊断: 墙后判定的 blocked 数/贴脸距离
            int visClear = -1; float dbgFrac = -1.0f;     // 诊断: 采样里"清"的条数 / 加权可见比例

            // 实时读血量/队伍/场景节点(合并成一次跨进程读, 死亡/离场实体自然被过滤)
            DWORD64 node = 0; int hp = 0, team = 0;
            if (!ReadEntityBase(ent, node, hp, team)) continue;
            if (hp <= 0 || hp > 100 || (team != 2 && team != 3)) continue;
            if (!node) continue;

            // 世界坐标: GameSceneNode → m_vecAbsOrigin; 失败兜底 m_vOldOrigin
            Vec3 foot = ReadMemory<Vec3>(node + g_m_vecAbsOrigin);
            if (foot.x == 0 && g_m_vOldOrigin) foot = ReadMemory<Vec3>(ent + g_m_vOldOrigin);
            if (foot.x == 0) continue;

            // ---- 屏幕剔除提前到遮挡射线之前: 屏幕外/身后/太小 → 不浪费 9 条射线 ----
            Vec3 head = { foot.x, foot.y, foot.z + 72.0f };
            int fx, fy, hx, hy;
            if (!WorldToScreen(matrix, foot, fx, fy)) continue;   // 脚底→屏幕
            if (!WorldToScreen(matrix, head, hx, hy)) continue;   // 头顶→屏幕
            int h = fy - hy;         // 框高 = 头顶与脚底的屏幕距离
            if (h <= 4) continue;    // 太小不画(贴脸/身后/无效)
            int halfW = h / 4;
            if (fx + halfW < 0 || fx - halfW >= g_screenWidth) continue;   // 水平完全出界
            if (fy < 0 || hy >= g_screenHeight) continue;                   // 垂直完全出界

            Box b;
            b.x = fx - h / 4; b.y = hy;    // 框宽约框高一半, 水平居中
            b.w = h / 2;      b.h = h;
            b.hp = hp;        b.is_team = (team == myTeam);
            b.visible = true;
            b.is_closest = false;
            strncpy_s(b.name, sizeof(b.name), cachedEntities[k].name.c_str(), _TRUNCATE);

            // 骨骼提前读取(视线采样要用真实头/胸高度): node 即 CSkeletonInstance → modelState 内嵌 node+320
            // → boneArray = +0x80, 数量 = +0x90; 每骨骼 32 字节: pos(12) + scale(4) + quat(16)
            Vec3 headBoneW = head;      // 默认头点: 脚底+72; 能读到骨骼 6 就用真实头骨世界坐标
            bool hasHeadBone = false;
            b.boneCount = 0;
            memset(b.bv, 0, sizeof(b.bv));
            {
                DWORD64 bms = node + 320;
                DWORD64 bArr = ReadMemory<DWORD64>(bms + 0x80);
                int bcnt = (int)ReadMemory<unsigned>(bms + 0x90);
                if (bArr > 0x100000 && bcnt > 0 && bcnt <= 200) {
                    std::vector<uint8_t> bbuf((size_t)bcnt * 32);
                    if (ReadProcessMemory(g_hProcess, (LPCVOID)bArr, bbuf.data(), bbuf.size(), NULL)) {
                        float* r0 = (float*)bbuf.data();   // 根骨骼(参考点, 过滤异常骨骼用)
                        int nmax = bcnt > 128 ? 128 : bcnt;
                        for (int bi = 0; bi < nmax; bi++) {
                            float* bb = (float*)(bbuf.data() + (size_t)bi * 32);
                            // 过滤异常骨骼: 与根距离 > 300 的是武器挂点等垃圾(如 27 号, y 偏 1004)
                            float dx = bb[0] - r0[0], dy = bb[1] - r0[1], dz = bb[2] - r0[2];
                            if (dx * dx + dy * dy + dz * dz > 300.0f * 300.0f) continue;
                            Vec3 bp = { bb[0], bb[1], bb[2] };
                            if (bi == 6) { headBoneW = bp; hasHeadBone = true; }   // 头骨(真实头部位置)
                            int psx = 0, psy = 0;
                            // ★同时在屏幕范围内才记录(否则腿/手在画面外时会画出一条拉到屏外的长线, 骨架错乱)
                            if (WorldToScreen(matrix, bp, psx, psy) &&
                                psx > -150 && psx < g_screenWidth + 150 &&
                                psy > -150 && psy < g_screenHeight + 150) {
                                b.bx[bi] = (float)psx;
                                b.by[bi] = (float)psy;
                                b.bv[bi] = true;
                            }
                        }
                        b.boneCount = nmax;
                    }
                }
            }

            // 掩体判断: 只对"参与最近计算"的目标做(敌人; AnyAim 开启时队友也参与), 其余恒可见
            bool visible = true;
            float dbgRayT[8] = { -1,-1,-1,-1,-1,-1,-1,-1 };
            int   dbgRayD[8] = { 0,0,0,0,0,0,0,0 };
            float dbgHitX[8] = { 0 }, dbgHitY[8] = { 0 }, dbgHitZ[8] = { 0 };
            if ((team != myTeam) || g_anyAimMode.load()) {
                bool rawVisible = true;   // 本帧原始判定(滞回之前)
                if (g_geoReady) {
                    // 眼位现读: 不复用循环顶部那次 myPos(多敌人 × 9 条射线期间可能已跑了几 ms,
                    // bhop/急停时差好几个单位, 造成"人在眼前却判墙后")。
                    {
                        DWORD64 lpNow = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
                        if (lpNow > 0x100000) {
                            DWORD64 nNow = ReadMemory<DWORD64>(lpNow + g_m_pGameSceneNode);
                            if (nNow > 0x100000) {
                                Vec3 pNow = ReadMemory<Vec3>(nNow + g_m_vecAbsOrigin);
                                if (pNow.x != 0 || pNow.y != 0 || pNow.z != 0) myPos = pNow;
                            }
                            if (g_m_vecViewOffset) {
                                Vec3 vNow = ReadMemory<Vec3>(lpNow + g_m_vecViewOffset);
                                if (vNow.z > 40.0f && vNow.z < 90.0f) myViewOffset = vNow;
                            }
                        }
                    }
                    bool myOk = (myPos.x != 0 || myPos.y != 0 || myPos.z != 0);
                    float eye[3] = { myOk ? myPos.x : foot.x, myOk ? myPos.y : foot.y, (myOk ? myPos.z : foot.z) + myViewOffset.z };
                    // 真实头骨(读不到用脚+72); 身高 H 用来放胸/腰/腿采样点
                    Vec3 hdW = headBoneW;
                    float H = hdW.z - foot.z;
                    if (H < 20.0f || H > 120.0f) { hdW.x = foot.x; hdW.y = foot.y; hdW.z = foot.z + 68.0f; H = 68.0f; }
                    // 横向轴: 敌人自身朝向; 读不到退回世界 Y
                    float rgt[3] = { 0, 1, 0 };
                    if (g_m_angAbsRotation) {
                        Vec3 ea = ReadMemory<Vec3>(node + g_m_angAbsRotation);
                        if (fabsf(ea.x) < 90.0f && fabsf(ea.y) < 400.0f) {
                            float fwdT[3], upT[3];
                            GeoAngleVectors(ea, fwdT, rgt, upT);
                        }
                    }
                    // 采样点(权重 11): 头 3 + 头两侧 1/1, 胸 2 + 胸两侧 1/1, 腰 1, 腿 1
                    const float wt[8] = { 3, 1, 1, 2, 1, 1, 1, 1 };
                    float pts[8][3] = {
                        { hdW.x, hdW.y, hdW.z },
                        { hdW.x + rgt[0] * 4.0f, hdW.y + rgt[1] * 4.0f, hdW.z },
                        { hdW.x - rgt[0] * 4.0f, hdW.y - rgt[1] * 4.0f, hdW.z },
                        { foot.x, foot.y, foot.z + H * 0.62f },
                        { foot.x + rgt[0] * 5.5f, foot.y + rgt[1] * 5.5f, foot.z + H * 0.62f },
                        { foot.x - rgt[0] * 5.5f, foot.y - rgt[1] * 5.5f, foot.z + H * 0.62f },
                        { foot.x, foot.y, foot.z + H * 0.42f },
                        { foot.x, foot.y, foot.z + H * 0.22f },
                    };
                    int blocked = 0, clearCnt = 0; float wVis = 0.0f, wTot = 0.0f;
                    for (int si = 0; si < 8; si++) {
                        wTot += wt[si];
                        float dx = eye[0] - pts[si][0], dy = eye[1] - pts[si][1], dz = eye[2] - pts[si][2];
                        float len = sqrtf(dx * dx + dy * dy + dz * dz);
                        if (len < 6.0f) { wVis += wt[si]; clearCnt++; continue; }   // 贴脸
                        // 反向投射(采样点 → 眼睛): 挡视线的面从目标侧看一定是正面, 不用判背面/眼位在墙里;
                        // 也不再忽略 6 单位内的命中(那会隔着薄墙透人); 眼睛前 2 单位的命中由 GeoRayHitT 留缝。
                        float t = GeoRayHitT(pts[si], eye, NULL, NULL);
                        dbgRayT[si] = t; dbgRayD[si] = g_groundHitDyn ? 1 : 0;
                        if (t > 0.0f) {
                            float il = 1.0f / len;
                            dbgHitX[si] = pts[si][0] + dx * il * t;
                            dbgHitY[si] = pts[si][1] + dy * il * t;
                            dbgHitZ[si] = pts[si][2] + dz * il * t;
                        }
                        if (t <= 0.0f) { wVis += wt[si]; clearCnt++; }
                        else blocked++;
                    }
                    float frac = wTot > 0.0f ? wVis / wTot : 0.0f;
                    float hdx = hdW.x - eye[0], hdy = hdW.y - eye[1];
                    dbgBlocked = blocked; dbgNear = sqrtf(hdx * hdx + hdy * hdy); visClear = clearCnt; dbgFrac = frac;
                    rawVisible = frac >= 0.09f;     // 任一点(权重≥1/11)露出来就算可见(之前 0.20 太严 → 人都露了还判墙后)
                } else if (!g_spotDegraded && g_m_entitySpottedState) {
                    // spotted 双指标(m_bSpotted 本地汇总 + 位掩码), 任一命中=可见
                    bool spotted = false;
                    DWORD mask = 0;
                    if (g_m_bSpotted)       spotted = ReadMemory<BYTE>(ent + g_m_entitySpottedState + g_m_bSpotted) != 0;
                    if (g_m_bSpottedByMask) mask = ReadMemory<DWORD>(ent + g_m_entitySpottedState + g_m_bSpottedByMask);
                    rawVisible = spotted || ((mask >> g_localSlotBit) & 1);
                    // 这张图如果从来没出现过任何 spotted 数据(雷达侦察未启用), "spotted==0" 不代表墙后
                    // —— 按"全可见"处理, 否则 geo 不可用(加载中/失败)时全图都会被判灰、锁直接没了
                    if (!g_spotLastSeenTick) rawVisible = true;

                    DWORD tnow = GetTickCount();
                    if (!g_spotStartTick) g_spotStartTick = tnow;
                    if (spotted || mask) g_spotLastSeenTick = tnow;
                    if (!g_spotLogTick) g_spotLogTick = tnow;

                    // 诊断(节流 2 秒): 确认 spotted 机制在当前图是否工作
                    if (tnow - g_spotLogTick > 2000) {
                        printf("[Spot] slotBit=%d spotted=%d mask=0x%X visible=%d\n",
                               g_localSlotBit, (int)spotted, mask, (int)rawVisible);
                        g_spotLogTick = tnow;
                    }
                    // 自动降级: 启动 10 秒内从未观察到 spotted 数据
                    if (!g_spotLastSeenTick && tnow - g_spotStartTick > 10000) {
                        g_spotDegraded = true;
                        printf("[Spot] 10 秒未见 spotted 数据(该图可能不启用雷达侦察), 掩体判断自动降级: 全部按可见\n");
                    }
                }
                // 可见性平滑: 变可见快(50ms 时间常数) / 变墙后慢(180ms), 阈值 0.18 → 消灰/绿闪
                DWORD tvis = GetTickCount();
                VisSmoothState& vs = g_visSmooth[ent];
                if (vs.lastTick == 0) { vs.score = rawVisible ? 1.0f : 0.0f; vs.lastTick = tvis; }
                DWORD dt = tvis - vs.lastTick; if (dt < 1) dt = 1; if (dt > 200) dt = 200; vs.lastTick = tvis;
                float target = rawVisible ? 1.0f : 0.0f;
                float tau = (target > vs.score) ? 50.0f : 180.0f;
                vs.score += (target - vs.score) * ((float)dt / (tau + (float)dt));
                vs.visible = vs.score >= 0.18f;
                visible = vs.visible;
            }   // end if (敌人 或 AnyAim): 队友默认不做遮挡判断, 恒可见

            // 诊断: 记录本帧几何掩体判定(geo=1 表示走 BVH 射线, geo=0 表示走 spotted/降级)
            if (doVisLog && team != myTeam) {
                visDiag += cachedEntities[k].name;
                visDiag += visible ? "=可见 " : "=墙后 ";
                if (dbgBlocked >= 0) {
                    char buf2[80];
                    sprintf_s(buf2, "(n=%.0f,b=%d,c=%d,f=%.2f) ", dbgNear, dbgBlocked, visClear, dbgFrac);
                    visDiag += buf2;
                }
                if (dbgNear < 1500.0f && dbgBlocked > 0 && visRayCnt < 2) {
                    visRayCnt++;
                    char rb[400]; int rp = 0;
                    rp += sprintf_s(rb + rp, sizeof(rb) - rp, "%s foot=(%.0f %.0f %.0f) eye=(%.0f %.0f %.0f) ray[",
                        cachedEntities[k].name, foot.x, foot.y, foot.z, myPos.x, myPos.y, myPos.z + myViewOffset.z);
                    for (int q = 0; q < 8; q++) {
                        if (dbgRayT[q] > 0.0f)
                            rp += sprintf_s(rb + rp, sizeof(rb) - rp, "%s%.0f@(%.0f,%.0f,%.0f)%s", q ? " " : "",
                                dbgRayT[q], dbgHitX[q], dbgHitY[q], dbgHitZ[q], dbgRayD[q] ? "D" : "");
                        else
                            rp += sprintf_s(rb + rp, sizeof(rb) - rp, "%sclear", q ? " " : "");
                    }
                    sprintf_s(rb + rp, sizeof(rb) - rp, "] ");
                    visRayDiag += rb;
                }
            }

            b.visible = visible;
            // 练枪追踪: 综合评分 = 准星距离(归一化) + 世界距离(归一化)
            // AnyAim 模式: 队友也参与; 关闭时只算敌人
            // 掩体判断: 墙后(未 spotted)目标不参与"最近"选取(追踪线/锁定只跟可见目标)
            if (visible && (!b.is_team || g_anyAimMode.load())) {
                float dx = (b.x + b.w / 2.0f) - g_screenWidth / 2.0f;
                float dy = (b.y + b.h / 2.0f) - g_screenHeight / 2.0f;
                float screenPx = sqrtf(dx * dx + dy * dy);   // 准星到框中心的屏幕像素距离
                float wm = 25.0f;                            // 世界距离(米), 读不到时给中性值
                if (myPos.x != 0 || myPos.y != 0 || myPos.z != 0) {
                    float wdx = foot.x - myPos.x, wdy = foot.y - myPos.y, wdz = foot.z - myPos.z;
                    wm = sqrtf(wdx * wdx + wdy * wdy + wdz * wdz) * 0.019f;
                }
                float score = (screenPx / 800.0f) + (wm / 25.0f);
                if (doDistLog) {
                    printf("[Dist] %s: 准星 %.0f px | 世界 %.1f m | 评分 %.2f\n",
                           b.name, screenPx, wm, score);
                }
                if (ent == lastBestEnt) { stickyIdx = (int)tmp.size(); stickyScore = score; stickyWorld = wm; }
                if (g_rageMode.load()) {
                    // rage: 锁最近(世界距离)的可见敌人 — 胡乱开枪也能锁人
                    if (wm < bestWorldM) { bestWorldM = wm; bestIdx = (int)tmp.size(); bestScore = score; }
                } else if (score < bestScore) { bestScore = score; bestIdx = (int)tmp.size(); bestWorldM = wm; }
            }

            tmp.push_back(b);
            tmpEnt.push_back(ent);
            tmpHead.push_back(hasHeadBone ? headBoneW : head);   // 优先真实头骨坐标(骨骼 6)
        }

        // 目标粘滞: 上帧锁定的目标仍在可见候选内、且评分不比最优差太多 → 继续用它。
        // 两名敌人评分接近时(实测差 0.01)没有粘滞会逐帧切换目标, 视角在两个头之间来回跳 → "头抖"。
        if (stickyIdx >= 0 && stickyScore <= bestScore + 0.10f) {
            bestIdx = stickyIdx; bestScore = stickyScore; bestWorldM = stickyWorld;
        }
        lastBestEnt = (bestIdx >= 0 && bestIdx < (int)tmpEnt.size()) ? tmpEnt[bestIdx] : 0;
        g_aimTargetEnt.store(bestIdx >= 0 ? tmpEnt[bestIdx] : 0);   // 发布给 AimThread(4ms 线程读头骨/写视角)

        if (doDistLog) {
            if (bestIdx >= 0) printf("[Dist] selected: %s (评分 %.2f, 世界 %.1f m)\n",
                                     tmp[bestIdx].name, bestScore, bestWorldM);
            else              printf("[Dist] no enemy selected\n");
            lastDistLog = now;
        }
        if (doVisLog) {
            if (!visDiag.empty()) printf("[Vis] geo=%d dyn=%zu eye=(%.0f %.0f %.0f) %s\n", (int)g_geoReady, g_geoDyn.size(),
                                         myPos.x, myPos.y, myPos.z + myViewOffset.z, visDiag.c_str());
            if (!visRayDiag.empty()) printf("[Ray] %s\n", visRayDiag.c_str());
            for (size_t di = 0; di < g_geoDyn.size() && di < 6; di++) {
                const GeoDynBox& d = g_geoDyn[di];
                printf("[Dyn] i=%zu k=%d ent=%llX c=(%.0f %.0f %.0f) h=(%.0f %.0f %.0f) rad=%.0f\n",
                       di, d.kind, (unsigned long long)d.ent, d.c[0], d.c[1], d.c[2],
                       d.h[0], d.h[1], d.h[2], d.rad);
            }
            lastVisLog = GetTickCount();
        }

        // 角度差提示(只读视角, 不写): 到目标头部还差多少 Yaw/Pitch(度)
        // 只用于 HUD 显示"该往哪转、转多少", 视角仍由用户自己的鼠标控制
        if (bestIdx >= 0 && myViewAngOk && bestIdx < (int)tmpHead.size()) {
            const Vec3& hd = tmpHead[bestIdx];
            float ex = myPos.x, ey = myPos.y, ez = myPos.z + myViewOffset.z;
            float vx = hd.x - ex, vy = hd.y - ey, vz = hd.z - ez;
            float d2 = sqrtf(vx * vx + vy * vy);
            float yawTo = atan2f(vy, vx) * 57.2957795f;
            float pitchTo = -atan2f(vz, d2) * 57.2957795f;
            float dyaw = yawTo - myViewAng.y;
            while (dyaw > 180.0f) dyaw -= 360.0f;
            while (dyaw < -180.0f) dyaw += 360.0f;
            g_aimDeltaYaw = dyaw;
            g_aimDeltaPitch = pitchTo - myViewAng.x;
            g_aimDeltaValid = true;

            // 自瞄本体已搬到独立的 AimThread(4ms 周期, 见下方): 这个循环 30~60ms 才跑一帧
            // (每帧还要对每个敌人打 5 条 BVH 射线 + 读骨骼), 用 95% 步进每帧"跳"一次,
            // 目标一移动就是肉眼可见的顿挫/抖动; 无论怎么调 smooth 在 30Hz 下都不平滑。
            // 这里只算 HUD 用的角度差。
        }
        else {
            g_aimDeltaValid = false;
           
        }

        // ============ 自动扳机(TriggerBot): 准星贴近可见敌人头部屏幕点(≤触发半径) → 延迟后开火 ============
        if (g_triggerEnabled.load() || g_rageMode.load()) {   // rage 打开时无需先开 Trigger
            static DWORD lastTriggerShot = 0;
            static DWORD lastScopeTry = 0;
            DWORD ttnow = GetTickCount();
            bool scopedKind = IsScopedWeaponIdx(g_localWeaponDef.load());
            bool scoped = false;
            if (g_m_bIsScoped) {
                DWORD64 lpTrig = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
                if (lpTrig > 0x100000) scoped = ReadMemory<BYTE>(lpTrig + g_m_bIsScoped) != 0;
            }
            // (已撤) dwForceAttack/attack2/zoom 全局写入 = 劫持客户端输入, 不再写。
            if (g_rageMode.load()) {
                // 换弹交给用户: 只监听 R 按下 → 暂停开火 2.5 秒; 不再替他发换弹
                // (之前 clip==0 每帧都往 reserved[4] 写 1, DLL 一直按着 IN_RELOAD, 换弹被反复打断/随时重开)
                static DWORD reloadUntil = 0;
                if (GetAsyncKeyState(0x52) & 0x8000) reloadUntil = ttnow + 2500;
                // 敌人在场 → 请求按住开镜(桥 reserved[3]); reserved[4] 恒 0(不自动换弹)
                bool anyEnemy = false;
                for (size_t ti = 0; ti < tmp.size(); ti++) { if (!tmp[ti].is_team && tmp[ti].visible) { anyEnemy = true; break; } }
                g_scopeReq.store(anyEnemy && scopedKind);
                if (g_pBridge) g_pBridge->reqReload = 0;
                if (ttnow < reloadUntil) lastTriggerShot = ttnow + 2500;   // 换弹期间不开火
                // 狂暴: 先锁(自瞄锁最近可见敌人) → 准星确实在敌人头上(≤90px)才开火, 不乱打
                bool onTarget = false;
                int scx = g_screenWidth / 2, scy = g_screenHeight / 2;
                for (size_t ti = 0; ti < tmp.size(); ti++) {
                    const Box& tb = tmp[ti];
                    if (tb.is_team || !tb.visible) continue;
                    int hx = 0, hy = 0;
                    if (ti < tmpHead.size() && WorldToScreen(matrix, tmpHead[ti], hx, hy)) {
                        // 头部屏幕点
                    } else {
                        hx = tb.x + tb.w / 2;   // 兜底: 框中心
                        hy = tb.y + tb.h / 2;
                    }
                    float dx = (float)(hx - scx), dy = (float)(hy - scy);
                    if (dx * dx + dy * dy <= 90.0f * 90.0f) { onTarget = true; break; }   // 更暴力: 90px 半径
                }
                // 开镜由 DLL 按 reserved[3] 发 attack2 边沿; 开镜类武器必须先看到 m_bIsScoped 才开火
                // 弹匣打空(clipAmmo==0)绝不代按开火: 空弹匣按开火会被游戏自动换弹 → 改成只在有弹时开火
                bool settled = g_aimNorm.load() <= 1.5f;   // 自瞄线程已把准心贴到头上(角度 <1.5°) → 立刻开火
                {
                    static DWORD lastRageChk = 0;
                    if (ttnow - lastRageChk > 800) {
                        lastRageChk = ttnow;
                        printf("[RageChk] onT=%d settle=%d clip=%d kind=%d scoped=%d def=%d aimNorm=%.2f force=%llX gap=%lu tmpsz=%zu\n",
                               (int)onTarget, (int)settled, clipAmmo, (int)scopedKind, (int)scoped,
                               g_localWeaponDef.load(), g_aimNorm.load(), g_dwForceAttack,
                               (unsigned long)(ttnow - lastTriggerShot), tmp.size());
                    }
                }
                // (已撤) rage 自动开火: 写 dwForceAttack 0x10001 + mouse_event 都属劫持客户端输入。
                // 现在只把"该开火了"的判定结果保留在日志里(开火由玩家自己的左键触发)。
            } else {
                if (g_pBridge) g_pBridge->reqReload = 0;   // rage 关: 松换弹
                bool onTarget = false;
                int scx = g_screenWidth / 2, scy = g_screenHeight / 2;
                for (size_t ti = 0; ti < tmp.size(); ti++) {
                    const Box& tb = tmp[ti];
                    if (tb.is_team || !tb.visible) continue;
                    if (ti >= tmpHead.size()) continue;
                    int hx = 0, hy = 0;
                    if (!WorldToScreen(matrix, tmpHead[ti], hx, hy)) continue;
                    float dx = (float)(hx - scx), dy = (float)(hy - scy);
                    if (dx * dx + dy * dy <= g_triggerRadius * g_triggerRadius) { onTarget = true; break; }
                }
                g_scopeReq.store(onTarget && scopedKind);
                // (已撤) TriggerBot 模拟左键: 属劫持客户端输入, 不再 mouse_event。
            }
        }
        else { g_scopeReq.store(false); }

        // 线程安全地交换画框列表, 同时发布最近敌人/武器信息(渲染线程读取)
        EnterCriticalSection(&g_boxListLock);
        g_boxList.swap(tmp);
        g_clipAmmo = clipAmmo;
        g_recoilStep = g_burstShots;   // 用连射计数(可靠), 不用会振荡的 m_iRecoilIndex
        if (bestIdx >= 0) {
            g_boxList[bestIdx].is_closest = true;                    // 最近敌人框金色高亮
            g_closestScreen.x = g_boxList[bestIdx].x + g_boxList[bestIdx].w / 2;
            g_closestScreen.y = g_boxList[bestIdx].y + g_boxList[bestIdx].h / 2;
            g_closestDist = (int)bestWorldM;                         // 显示选中者的世界距离(米)
        }
        else {
            g_closestScreen.x = -1; g_closestScreen.y = -1;          // 视野内无敌人
            g_closestDist = -1;
        }
        LeaveCriticalSection(&g_boxListLock);

        // ============ C4 剩余时间(realtime 差值计时, 与游戏时钟无关) ============
        if (g_c4PlantReal > 0.0f) {
            float left = g_c4TimerLen - (GetGameTime() - g_c4PlantReal);
            g_c4TimeLeft = left > 0.0f ? left : 0.0f;
            if (g_c4TimeLeft <= 0.0f) g_c4PlantReal = 0.0f;   // 走完(爆炸)
        }
        // ============ C4 位置: 屏幕投影 + 玩家距离(米) ============
        if (g_c4PosValid && g_c4TimeLeft > 0.0f) {
            Vec3 c4v = { g_c4PosX, g_c4PosY, g_c4PosZ };
            int csx = 0, csy = 0;
            if (WorldToScreen(matrix, c4v, csx, csy)) {
                g_c4ScreenX = csx; g_c4ScreenY = csy;
            }
            else { g_c4ScreenX = -1; g_c4ScreenY = -1; }
            if (myPos.x != 0 || myPos.y != 0 || myPos.z != 0) {
                float ddx = g_c4PosX - myPos.x, ddy = g_c4PosY - myPos.y, ddz = g_c4PosZ - myPos.z;
                g_c4DistM = sqrtf(ddx * ddx + ddy * ddy + ddz * ddz) * 0.019f;
            }
        }

        // ============ 压枪偏差: 当前发实际累计弹道 vs 模板(度, 开火期间才有意义) ============
        if (g_burstShots >= 1 && g_burstShots <= g_patternCount && g_m_pAimPunchServices && g_m_vecCsViewPunchAngle) {
            DWORD64 lp6 = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerPawn);
            if (lp6 > 0x100000) {
                DWORD64 ps = ReadMemory<DWORD64>(lp6 + g_m_pAimPunchServices);
                if (ps > 0x100000) {
                    float pz = ReadMemory<float>(ps + g_m_vecCsViewPunchAngle + 8);   // 累计垂直弹道
                    float actual = -pz;                                                // 与采样同符号(向上为正)
                    g_recoilDevDeg = actual - g_pattern[g_burstShots - 1][1];
                }
            }
        }

        // 骨骼链诊断第 4 轮(节流 3 秒): 对照 实体原点 / 骨骼0(根) / 头骨骼 的世界坐标与屏幕投影
        {
            static DWORD lastBoneLog = 0;
            DWORD tbn = GetTickCount();
            if (tbn - lastBoneLog > 3000 && g_m_pGameSceneNode && !cachedEntities.empty()) {
                DWORD64 pawn = cachedEntities[0].ent;
                DWORD64 node = ReadMemory<DWORD64>(pawn + g_m_pGameSceneNode);
                if (node > 0x100000) {
                    Vec3 ao = ReadMemory<Vec3>(node + g_m_vecAbsOrigin);
                    DWORD64 bms = node + 320;
                    DWORD64 bArr = ReadMemory<DWORD64>(bms + 0x80);
                    int bcnt = (int)ReadMemory<unsigned>(bms + 0x90);
                    printf("[Bone4] absOrigin=(%.0f %.0f %.0f)", ao.x, ao.y, ao.z);
                    if (bArr > 0x100000 && bcnt > 6 && bcnt <= 200) {
                        std::vector<uint8_t> bbuf((size_t)bcnt * 32);
                        if (ReadProcessMemory(g_hProcess, (LPCVOID)bArr, bbuf.data(), bbuf.size(), NULL)) {
                            float* b0 = (float*)bbuf.data();
                            float* b6 = (float*)(bbuf.data() + 6 * 32);
                            printf(" bone0=(%.0f %.0f %.0f) diff0=(%.0f %.0f %.0f) head6=(%.0f %.0f %.0f)",
                                   b0[0], b0[1], b0[2], b0[0] - ao.x, b0[1] - ao.y, b0[2] - ao.z,
                                   b6[0], b6[1], b6[2]);
                            // 屏幕投影对照: 脚底(absOrigin) / 骨骼0 / 头
                            float mtx[16] = { 0 };
                            // ★ dwViewMatrix 本身就是静态 float[16], 直接读 clientBase+偏移。
                            //   之前又把它的内容当指针解引用(得到 0x3E7FC0C4BF77E30A 这类非法地址), 读取失败后
                            //   mtx 是未初始化栈内存 → 诊断里 screen 三个点恒为 (0,0,0) 或 (1,1706,0)。
                            ReadProcessMemory(g_hProcess, (LPCVOID)(g_clientBase + g_dwViewMatrix), mtx, 64, NULL);
                            Vec3 p0 = { b0[0], b0[1], b0[2] }, p6 = { b6[0], b6[1], b6[2] };
                            int fx2 = 0, fy2 = 0, sx0 = 0, sy0 = 0, sx6 = 0, sy6 = 0;
                            bool okF = WorldToScreen(mtx, ao, fx2, fy2);
                            bool ok0 = WorldToScreen(mtx, p0, sx0, sy0);
                            bool ok6 = WorldToScreen(mtx, p6, sx6, sy6);
                            printf(" | screen foot=(%d,%d,%d) bone0=(%d,%d,%d) head=(%d,%d,%d)\n",
                                   okF, fx2, fy2, ok0, sx0, sy0, ok6, sx6, sy6);
                        }
                    }
                    printf("\n");
                }
                lastBoneLog = tbn;
            }
        }

        // gameTime 诊断(节流 3 秒): C4 倒计时依赖游戏时间, 先确认它在走
        {
            static DWORD lastGtLog = 0;
            DWORD tgt = GetTickCount();
            if (tgt - lastGtLog > 3000) {
                DWORD64 ngc = g_engineBase && g_dwNetworkGameClient ? ReadMemory<DWORD64>(g_engineBase + g_dwNetworkGameClient) : 0;
                int tick = ngc ? ReadMemory<int>(ngc + 920) : 0;   // clientTickCount 是 int32
                printf("[Time] gameTime=%.1f engine=0x%llX ngc=0x%llX tick=%d (tick/64=%.1f)\n",
                       GetGameTime(), g_engineBase, ngc, tick, tick > 0 ? tick / 64.0f : 0.0f);
                lastGtLog = tgt;
            }
        }

        // 地图切换检测(节流 1 秒): GlobalVars+0x188 的字符串指针变化 = 换图/换局
        // 之前 ReloadGeo() 只在启动时调用一次 → 换图后还在用旧地图的 BVH, 掩体判定全乱
        {
            static DWORD lastMapChk = 0;
            static char lastMap[64] = { 0 };
            DWORD tmc = GetTickCount();
            if (tmc - lastMapChk > 1000) {
                lastMapChk = tmc;
                char mn[64] = { 0 };
                DWORD64 gv = GetGlobalVarsPtr();
                if (gv) {
                    DWORD64 pName = ReadMemory<DWORD64>(gv + 0x188);
                    if (pName > 0x10000 && pName < 0x7FFFFFFFFFFF) SafeReadString(pName, mn, sizeof(mn));
                }
                if (mn[0] && IsValidName(mn)) {
                    if (lastMap[0] == 0) strncpy_s(lastMap, mn, _TRUNCATE);   // 首次只建基线
                    else if (strcmp(mn, lastMap) != 0) {
                        printf("[Geo] 地图切换: %s -> %s, 重新加载缓存\n", lastMap, mn);
                        strncpy_s(lastMap, mn, _TRUNCATE);
                        ReloadGeo();
                    }
                }
            }
        }

        Sleep(10);   // 100Hz 数据刷新: 自瞄锁定更快(目标发布间隔从 33ms 降到 10ms)
    }
}

// ================= 掩体判断: 地图几何 + BVH 射线(纯文件解析, 只读) =================
// 几何来源: mesh_dump.exe 从地图 vpk 提取的 <map>_geo.bin(每三角形 9 个 float = 3 顶点, 世界坐标)
// 全局变量与结构体声明在文件顶部(kDataDir 之后)

// 参数 t 的单位 = 世界单位(方向已归一化)。
// 数值容限统一: 平行轴单独判定(不再用 invD=1e7 的巨数近似), 线段范围 [0,maxT], slab eps 1e-4。

// Möller-Trumbore: 射线(o, 单位方向 d, 最大距离 maxT)与第 tri 号三角形求交。
// 命中返回 t(>0), 否则 -1; outN 返回未归一化面法线(用于背面/掠射判断)
static float GeoTriHitInfo(const float o[3], const float d[3], float maxT, int tri, float outN[3]) {
    const float* p = g_geoTris.data() + (size_t)tri * 9;
    float e1[3] = { p[3] - p[0], p[4] - p[1], p[5] - p[2] };
    float e2[3] = { p[6] - p[0], p[7] - p[1], p[8] - p[2] };
    float h[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0] };
    if (outN) {
        outN[0] = e1[1] * e2[2] - e1[2] * e2[1];
        outN[1] = e1[2] * e2[0] - e1[0] * e2[2];
        outN[2] = e1[0] * e2[1] - e1[1] * e2[0];
    }
    float a = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
    if (fabsf(a) < 1e-9f) return -1.0f;
    float f = 1.0f / a;
    float s[3] = { o[0] - p[0], o[1] - p[1], o[2] - p[2] };
    float u = f * (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]);
    if (u < -1e-5f || u > 1.0f + 1e-5f) return -1.0f;
    float q[3] = { s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0] };
    float v = f * (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]);
    if (v < -1e-5f || u + v > 1.0f + 1e-5f) return -1.0f;
    float t = f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
    return (t > 0.001f && t < maxT) ? t : -1.0f;
}

// 从 a 到 b 的线段是否被遮挡(命中 t < 全长即遮挡)
static bool GeoRayBlocked(const float a[3], const float b[3]) {
    return GeoRayHitT(a, b) > 0.0f;
}

// 射线与场景求交(动态障碍 + 静态 BVH): 返回最近命中距离(没挡住返回 -1)。
// outBackface: 最近静态命中是否为背面(法线·方向 > 0 → 眼位在几何体内);
// outCos: 法线·方向(掠射命中 |cos| 很小, 不可靠)
static float GeoRayHitT(const float a[3], const float b[3], bool* outBackface, float* outCos) {
    if (outBackface) *outBackface = false;
    if (outCos) *outCos = 1.0f;
    float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    float len2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    if (len2 < 1e-6f) return -1.0f;
    float len = sqrtf(len2);
    float invLen = 1.0f / len;
    float dir[3] = { d[0] * invLen, d[1] * invLen, d[2] * invLen };

    // 动态障碍(门/道具/烟雾): 数量少, 先测; 同时作为静态遍历的距离上限
    float dynT = GeoDynRayHitT(a, dir, len);
    float dynCos = g_geoDynCos;
    float best = dynT;
    bool bestBack = false; float bestCos = (dynT > 0.0f) ? dynCos : 1.0f;
    float maxT = len - 2.0f;          // 端点留 2 单位缝(避免打到目标紧贴的表面自身)
    if (maxT < 1.0f) maxT = len;

    if (g_geoReady && !g_geoBvh.empty()) {
        int stack[128];
        int sp = 0;
        stack[sp++] = 0;
        while (sp > 0) {
            int idx = stack[--sp];
            const GeoBvhNode& n = g_geoBvh[idx];
            float lim = best > 0.0f ? best : maxT;
            float te;
            if (!GeoSlab(n.mn, n.mx, a, dir, lim, te)) continue;
            if (n.left < 0) {
                for (int i = n.first; i < n.first + n.count; i++) {
                    float nrm[3];
                    float t = GeoTriHitInfo(a, dir, best > 0.0f ? best : maxT, g_geoLeafTris[i], nrm);
                    if (t <= 0.0f) continue;
                    float nl = sqrtf(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
                    if (nl < 1e-12f) continue;
                    float c = (dir[0] * nrm[0] + dir[1] * nrm[1] + dir[2] * nrm[2]) / nl;
                    if (g_geoUpOnly && fabsf(c) < 0.65f) continue;   // 只要"平"的面(滤墙侧面/竖边/斜板侧面)
                    best = t;
                    bestCos = c;
                    bestBack = (bestCos > 0.0f);
                }
            } else {
                if (sp + 2 > 128) break;
                stack[sp++] = n.left;
                stack[sp++] = n.right;
            }
        }
    }
    if (best > 0.0f) {
        if (outBackface) *outBackface = bestBack;
        if (outCos) *outCos = (dynT > 0.0f && best == dynT) ? dynCos : bestCos;
    }
    g_groundHitDyn = (dynT > 0.0f && best == dynT);
    return best;
}

// 递归构建 BVH: 对 refs[first..first+count) 按最长轴质心排序划分, 返回节点下标
struct GeoRef { float c[3]; int tri; };

static int GeoBuildBvh(std::vector<GeoRef>& refs, int first, int count, int depth) {
    int idx = (int)g_geoBvh.size();
    g_geoBvh.push_back({});
    GeoBvhNode& n = g_geoBvh[idx];
    for (int k = 0; k < 3; k++) { n.mn[k] = 1e30f; n.mx[k] = -1e30f; }
    for (int i = first; i < first + count; i++) {
        const float* p = g_geoTris.data() + (size_t)refs[i].tri * 9;
        for (int v = 0; v < 9; v++) {
            float val = p[v];
            int k = v % 3;
            if (val < n.mn[k]) n.mn[k] = val;
            if (val > n.mx[k]) n.mx[k] = val;
        }
    }
    n.left = n.right = -1;
    n.first = first; n.count = count;

    if (count <= 4 || depth > 40) return idx;   // 叶节点

    int axis = 0;
    if ((n.mx[1] - n.mn[1]) > (n.mx[0] - n.mn[0])) axis = 1;
    if ((n.mx[2] - n.mn[2]) > (n.mx[axis] - n.mn[axis])) axis = 2;
    int mid = count / 2;
    // ★ 只需要"按轴劈成两半", 不需要全排序: nth_element 平均 O(n), 整棵树 O(n log n)。
    //   原来每层都 std::sort(O(n log n) 每层 → 总体 O(n log²n)), de_dust2 4,535,419 个三角形
    //   在 Debug 构建里要跑几分钟, InitializeCheat 卡在 ReloadGeo → 面板/overlay 迟迟不出现。
    std::nth_element(refs.begin() + first, refs.begin() + first + mid, refs.begin() + first + count,
                     [axis](const GeoRef& a, const GeoRef& b) { return a.c[axis] < b.c[axis]; });
    int l = GeoBuildBvh(refs, first, mid, depth + 1);
    int r = GeoBuildBvh(refs, first + mid, count - mid, depth + 1);
    g_geoBvh[idx].left = l;
    g_geoBvh[idx].right = r;
    return idx;
}

// 加载 <map>_geo.bin(纯 float 流)并构建 BVH; 失败时掩体判断自动降级(全按可见)
static void GeoInit(const char* geoPath) {
    g_geoReady = false;
    FILE* f = NULL;
    fopen_s(&f, geoPath, "rb");
    if (!f) { printf("[Geo] 几何缓存不存在: %s (先用 mesh_dump.exe 生成)\n", geoPath); return; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz % 36 != 0) { fclose(f); printf("[Geo] 几何缓存损坏\n"); return; }
    long nTris = sz / 36;
    printf("[Geo] 读取几何缓存 %s (%.1f MB, %ld 三角形), 构建 BVH...\n", geoPath, sz / 1048576.0, nTris);
    g_geoTris.resize((size_t)sz / 4);
    if (fread(g_geoTris.data(), 1, sz, f) != (size_t)sz) { fclose(f); g_geoTris.clear(); return; }
    fclose(f);

    std::vector<GeoRef> refs(nTris);
    for (long i = 0; i < nTris; i++) {
        const float* p = g_geoTris.data() + (size_t)i * 9;
        refs[i].tri = (int)i;
        refs[i].c[0] = (p[0] + p[3] + p[6]) / 3.0f;
        refs[i].c[1] = (p[1] + p[4] + p[7]) / 3.0f;
        refs[i].c[2] = (p[2] + p[5] + p[8]) / 3.0f;
    }
    g_geoBvh.clear();
    g_geoBvh.reserve((size_t)nTris * 2);
    GeoBuildBvh(refs, 0, (int)nTris, 0);
    g_geoLeafTris.resize(nTris);
    for (long i = 0; i < nTris; i++) g_geoLeafTris[i] = refs[i].tri;
    g_geoReady = true;
    printf("[Geo] 掩体判断几何就绪: %ld 三角形, BVH 节点 %zu\n", nTris, g_geoBvh.size());
}

// 加载几何缓存, 失败重试最多 3 次(读文件/BVH 构建失败都会重试)
static bool GeoInitRetry(const char* geoPath) {
    for (int attempt = 1; attempt <= 3; attempt++) {
        GeoInit(geoPath);
        if (g_geoReady) return true;
        printf("[Geo] 几何缓存加载失败 (第 %d/3 次)%s\n", attempt, attempt < 3 ? ", 重试..." : "");
        if (attempt < 3) Sleep(300);
    }
    printf("[Geo] 几何缓存加载连续失败 3 次, 掩体判断降级\n");
    return false;
}

// ---------- Overlay 渲染资源缓存 ----------
// 原来每帧 CreateCompatibleBitmap(全屏约 8MB!) + 创建/销毁全部 GDI 对象, 是"太卡"的最大来源;
// 改为一次创建全程复用, 只有屏幕尺寸变化才重建背缓冲
static HDC     g_ovMemDC = NULL;          // 背缓冲 DC
static HBITMAP g_ovMemBmp = NULL;         // 背缓冲位图
static int     g_ovBmpW = 0, g_ovBmpH = 0;
static HGDIOBJ g_ovOldBmp = NULL;         // DC 上原来的位图(重建时恢复用)
static HPEN    g_ovPenG = NULL, g_ovPenB = NULL, g_ovPenC = NULL;   // 绿/蓝/金框画笔
static HPEN    g_ovPenHidden = NULL;                                // 墙后敌人灰色虚线笔(掩体判断)
static HBRUSH  g_ovBrushBg = NULL, g_ovBrushHp = NULL;              // 血条底/血条红画刷
static HFONT   g_ovNameFont = NULL;       // 名字字体
static HFONT   g_ovC4Font = NULL;         // C4 倒计时大字字体

// 首次使用或屏幕尺寸变化时(重)建所有渲染资源
static void EnsureOverlayResources(HDC hdc) {
    if (g_ovMemDC && g_ovMemBmp && g_ovBmpW == g_screenWidth && g_ovBmpH == g_screenHeight) return;

    if (g_ovMemBmp) { SelectObject(g_ovMemDC, g_ovOldBmp); DeleteObject(g_ovMemBmp); g_ovMemBmp = NULL; }
    if (g_ovMemDC)  { DeleteDC(g_ovMemDC); g_ovMemDC = NULL; }

    g_ovMemDC = CreateCompatibleDC(hdc);
    g_ovMemBmp = CreateCompatibleBitmap(hdc, g_screenWidth, g_screenHeight);
    g_ovOldBmp = SelectObject(g_ovMemDC, g_ovMemBmp);
    g_ovBmpW = g_screenWidth; g_ovBmpH = g_screenHeight;

    if (!g_ovPenG)     g_ovPenG = CreatePen(PS_SOLID, 2, RGB(0, 255, 0));
    if (!g_ovPenB)     g_ovPenB = CreatePen(PS_SOLID, 2, RGB(0, 150, 255));
    if (!g_ovPenC)     g_ovPenC = CreatePen(PS_SOLID, 3, RGB(255, 200, 0));
    if (!g_ovPenHidden) g_ovPenHidden = CreatePen(PS_DOT, 2, RGB(150, 150, 150));   // 墙后=灰色虚线
    if (!g_ovBrushBg)  g_ovBrushBg = CreateSolidBrush(RGB(0, 0, 0));
    if (!g_ovBrushHp)  g_ovBrushHp = CreateSolidBrush(RGB(255, 0, 0));
    if (!g_ovNameFont) g_ovNameFont = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
    if (!g_ovC4Font)   g_ovC4Font = CreateFontW(30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
}

// 全屏透明 Overlay 的窗口过程
// 透明原理: SetLayeredWindowAttributes 色彩键——渲染里所有纯黑 RGB(0,0,0) 都会被抠掉
// (局限: 不能画黑色内容; 因此 ESP 框用绿/蓝, 血条底用半透明黑画在框上)
LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);

        // 双缓冲资源一次创建全程复用(见 EnsureOverlayResources)
        EnsureOverlayResources(hdc);
        HDC memDC = g_ovMemDC;
        HGDIOBJ oldFont = SelectObject(memDC, g_ovNameFont);
        SelectObject(memDC, GetStockObject(NULL_BRUSH));   // 空心框(不填充内部)

        // 背景填纯黑(会被色彩键抠成透明); 用系统黑刷, 不再每帧建刷子
        RECT full = { 0, 0, g_screenWidth, g_screenHeight };
        FillRect(memDC, &full, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(memDC, TRANSPARENT);   // 文字背景透明

        // 加锁读画框列表(worker 线程在写, 必须临界区保护)
        EnterCriticalSection(&g_boxListLock);
        for (size_t i = 0; i < g_boxList.size(); i++) {
            Box& b = g_boxList[i];

            // 方框开关关闭时只画骨骼(框体/血条/名字整组隐藏)
            if (g_showBoxes.load()) {
            // 1) 框体: 墙后灰色虚线 > 最近敌人金色粗框 > 队友蓝 / 敌人绿
            if (!b.visible) {
                SelectObject(memDC, g_ovPenHidden);
                Rectangle(memDC, b.x, b.y, b.x + b.w, b.y + b.h);
            }
            else if (b.is_closest) {
                SelectObject(memDC, g_ovPenC);
                Rectangle(memDC, b.x, b.y, b.x + b.w, b.y + b.h);
            }
            else {
                SelectObject(memDC, b.is_team ? g_ovPenB : g_ovPenG);
                Rectangle(memDC, b.x, b.y, b.x + b.w, b.y + b.h);
            }

            // 2) 血条: 统一在循环末尾绘制(框/骨架右侧), 此处不再画

            // 3) 名字: 框上方居中, UTF-8 转宽字符(失败回退系统代码页)
            if (b.name[0] != '\0') {
                wchar_t wname[128] = { 0 };
                if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b.name, -1, wname, 128) == 0) {
                    MultiByteToWideChar(CP_ACP, 0, b.name, -1, wname, 128);
                }

                SetTextColor(memDC, b.visible ? (b.is_team ? RGB(120, 190, 255) : RGB(255, 255, 255)) : RGB(140, 140, 140));   // 墙后名字灰显
                RECT textRect = { b.x - 60, b.y - 22, b.x + b.w + 60, b.y - 2 };
                DrawTextW(memDC, wname, -1, &textRect, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            }
            }

            // 4) 骨骼点云: 全部 111 个骨骼点(含手指), 不连线(用户要的"全是点点"版本)
            if (b.boneCount > 0 && g_showBones.load()) {
                HBRUSH dotBr = CreateSolidBrush(RGB(80, 255, 130));
                for (int bi = 0; bi < b.boneCount; bi++) {
                    if (!b.bv[bi] || bi == 6) continue;
                    RECT jr = { (int)b.bx[bi] - 1, (int)b.by[bi] - 1, (int)b.bx[bi] + 2, (int)b.by[bi] + 2 };
                    FillRect(memDC, &jr, dotBr);
                }
                DeleteObject(dotBr);

                // 头部: 红色实心圆 + 亮白内核(一眼锁头)
                if (b.bv[6]) {
                    int hx6 = (int)b.bx[6], hy6 = (int)b.by[6];
                    HBRUSH headBr = CreateSolidBrush(RGB(255, 50, 50));
                    HGDIOBJ oldHb = SelectObject(memDC, headBr);
                    Ellipse(memDC, hx6 - 6, hy6 - 6, hx6 + 6, hy6 + 6);
                    DeleteObject(headBr);
                    HBRUSH headCore = CreateSolidBrush(RGB(255, 235, 235));
                    SelectObject(memDC, headCore);
                    Ellipse(memDC, hx6 - 2, hy6 - 2, hx6 + 3, hy6 + 3);
                    SelectObject(memDC, oldHb);
                    DeleteObject(headCore);
                }
            }

            // 统一血条(只画一处): 框左侧竖条 + 血量数字, 与 BOX/BONES 开关无关
            {
                int barX = b.x - 6;
                RECT bg = { barX, b.y, barX + 4, b.y + b.h };
                FillRect(memDC, &bg, g_ovBrushBg);
                RECT hpr = { barX, b.y + (int)(b.h * (1.0f - b.hp / 100.0f)), barX + 4, b.y + b.h };
                FillRect(memDC, &hpr, g_ovBrushHp);
                char hpbuf[16];
                sprintf_s(hpbuf, "%d", b.hp);
                SetTextColor(memDC, b.hp <= 30 ? RGB(255, 90, 90) : RGB(230, 230, 230));
                RECT hpRect = { barX - 64, b.y + b.h / 2 - 10, barX - 4, b.y + b.h / 2 + 12 };
                DrawTextA(memDC, hpbuf, -1, &hpRect, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);
            }
        }

        // 锁内拷贝追踪线终点与武器信息(锁外用, 避免与 worker 竞争同一共享变量)
        POINT closestPt = g_closestScreen;
        int closestDist = g_closestDist;
        int clipAmmo = g_clipAmmo;
        int recoilStep = g_recoilStep;
        int targetBoxH = 0;   // 最近敌人的框高(弹道轨迹按它等比例缩放)
        int targetX = 0, targetY = 0, targetW = 0;   // 锁定目标框位置(画头部锁定标记用)
        char targetName[128] = { 0 };
        float aimDY = 0.0f, aimDP = 0.0f;   // 角度差拷贝(锁内)
        bool aimValid = g_aimDeltaValid;
        aimDY = g_aimDeltaYaw;
        aimDP = g_aimDeltaPitch;
        for (size_t i = 0; i < g_boxList.size(); i++) {
            if (g_boxList[i].is_closest) {
                targetBoxH = g_boxList[i].h;
                targetX = g_boxList[i].x; targetY = g_boxList[i].y; targetW = g_boxList[i].w;
                strncpy_s(targetName, sizeof(targetName), g_boxList[i].name, _TRUNCATE);
                break;
            }
        }
        LeaveCriticalSection(&g_boxListLock);

        // 4) 准星红点: 屏幕中心画醒目红点(练拉枪的视觉锚点, 与游戏准星重合)
        //    练法: 眼看红点, 手动把红点"拉"向金色目标框, 不自动瞄准
        {
            HBRUSH dotBrush = CreateSolidBrush(RGB(255, 0, 0));
            HPEN dotPen = CreatePen(PS_SOLID, 1, RGB(255, 0, 0));
            HGDIOBJ oldBr = SelectObject(memDC, dotBrush);
            HGDIOBJ oldPn = SelectObject(memDC, dotPen);
            Ellipse(memDC, g_screenWidth / 2 - 3, g_screenHeight / 2 - 3,
                    g_screenWidth / 2 + 3, g_screenHeight / 2 + 3);   // 半径 3px 实心红点
            SelectObject(memDC, oldPn);
            SelectObject(memDC, oldBr);
            DeleteObject(dotPen);
            DeleteObject(dotBrush);
        }

        // 4.5) 视觉锁定: 锁定目标框中心画金色 "+" 号(与名字同款正常字号) + 准星下方显示锁定名字
        //      纯视觉辅助——你手动把红点甩到加号上, 鼠标仍由自己控制
        if (targetBoxH > 0) {
            int cx = targetX + targetW / 2;        // 框中心 x
            int cy = targetY + targetBoxH / 2;     // 框中心 y(原来在框顶=头部, 现在放身体中心)
            SetTextColor(memDC, RGB(255, 200, 0));
            RECT plusRect = { cx - 20, cy - 12, cx + 20, cy + 12 };
            // 用普通字符 "+" 绘制(当前选中的 nameFont 14px), 大小与名字一致
            DrawTextA(memDC, "+", 1, &plusRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            char lockText[160];
            sprintf_s(lockText, "LOCK: %s", targetName);
            SetTextColor(memDC, RGB(255, 200, 0));
            RECT lockRect = { g_screenWidth / 2 - 140, g_screenHeight / 2 + 40,
                              g_screenWidth / 2 + 140, g_screenHeight / 2 + 64 };
            DrawTextA(memDC, lockText, -1, &lockRect, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }

        // 4.6) 角度差图形提示(只读, 不写视角): 准星下方水平条(左右) + 右侧垂直条(上下)
        //      条往哪边指 = 该往哪转, 条越长/越红 = 偏差越大; 颜色: 绿(0°)→黄(3°)→红(6°+)
        if (targetBoxH > 0 && aimValid && g_showAimDelta) {
            int cx = g_screenWidth / 2, cy = g_screenHeight / 2;
            auto devColor = [](float deg) -> COLORREF {
                float k = fabsf(deg) / 6.0f;
                if (k > 1.0f) k = 1.0f;
                int r = (int)(80 + (255 - 80) * k);
                int g = (int)(235 - 170 * k);
                return RGB(r, g, 80);
            };
            const float pxPerDeg = 22.0f;     // 1 度 = 22 像素
            const int maxLen = 120;

            // --- 水平条(Yaw): 中心 = 准星正下方 ---
            int hbY = cy + 64, hbH = 8;
            {
                RECT slot = { cx - maxLen - 6, hbY, cx + maxLen + 6, hbY + hbH };
                HBRUSH bg = CreateSolidBrush(RGB(20, 20, 26));
                FillRect(memDC, &slot, bg);
                DeleteObject(bg);
                int len = (int)(fabsf(aimDY) * pxPerDeg);
                if (len < 4 && fabsf(aimDY) > 0.05f) len = 4;
                if (len > maxLen) len = maxLen;
                COLORREF cc = devColor(aimDY);
                if (len > 0) {
                    HBRUSH fb = CreateSolidBrush(cc);
                    RECT fill = (aimDY >= 0) ? RECT{ cx - len, hbY, cx, hbY + hbH }
                                             : RECT{ cx, hbY, cx + len, hbY + hbH };
                    FillRect(memDC, &fill, fb);
                    DeleteObject(fb);
                }
                POINT tri[3];
                if (aimDY >= 0) { tri[0] = { cx - len - 8, hbY + hbH / 2 }; tri[1] = { cx - len, hbY - 3 }; tri[2] = { cx - len, hbY + hbH + 3 }; }
                else { tri[0] = { cx + len + 8, hbY + hbH / 2 }; tri[1] = { cx + len, hbY - 3 }; tri[2] = { cx + len, hbY + hbH + 3 }; }
                HBRUSH arb = CreateSolidBrush(cc);
                HGDIOBJ oldP = SelectObject(memDC, GetStockObject(NULL_PEN));
                HGDIOBJ oldB = SelectObject(memDC, arb);
                Polygon(memDC, tri, 3);
                SelectObject(memDC, oldB);
                SelectObject(memDC, oldP);
                DeleteObject(arb);
            }

            // --- 垂直条(Pitch): 中心 = 准星右侧 ---
            int vbX = cx + 140, vbW = 8;
            {
                RECT slot = { vbX, cy - maxLen - 6, vbX + vbW, cy + maxLen + 6 };
                HBRUSH bg = CreateSolidBrush(RGB(20, 20, 26));
                FillRect(memDC, &slot, bg);
                DeleteObject(bg);
                int len = (int)(fabsf(aimDP) * pxPerDeg);
                if (len < 4 && fabsf(aimDP) > 0.05f) len = 4;
                if (len > maxLen) len = maxLen;
                COLORREF cc = devColor(aimDP);
                if (len > 0) {
                    HBRUSH fb = CreateSolidBrush(cc);
                    RECT fill = (aimDP >= 0) ? RECT{ vbX, cy - len, vbX + vbW, cy }
                                             : RECT{ vbX, cy, vbX + vbW, cy + len };
                    FillRect(memDC, &fill, fb);
                    DeleteObject(fb);
                }
                POINT tri[3];
                if (aimDP >= 0) { tri[0] = { vbX + vbW / 2, cy - len - 8 }; tri[1] = { vbX - 3, cy - len }; tri[2] = { vbX + vbW + 3, cy - len }; }
                else { tri[0] = { vbX + vbW / 2, cy + len + 8 }; tri[1] = { vbX - 3, cy + len }; tri[2] = { vbX + vbW + 3, cy + len }; }
                HBRUSH arb = CreateSolidBrush(cc);
                HGDIOBJ oldP = SelectObject(memDC, GetStockObject(NULL_PEN));
                HGDIOBJ oldB = SelectObject(memDC, arb);
                Polygon(memDC, tri, 3);
                SelectObject(memDC, oldB);
                SelectObject(memDC, oldP);
                DeleteObject(arb);
            }
        }

        // 5) 练枪追踪线: 准星(屏幕中心) → 最近敌人, 红色细线 + 距离标注
        if (closestPt.x >= 0) {
            HPEN penLine = CreatePen(PS_SOLID, 1, RGB(255, 60, 60));
            SelectObject(memDC, penLine);
            MoveToEx(memDC, g_screenWidth / 2, g_screenHeight / 2, NULL);
            LineTo(memDC, closestPt.x, closestPt.y);
            DeleteObject(penLine);

            char distText[32];
            sprintf_s(distText, "%d m", closestDist);   // 最近敌人的世界距离(米)
            SetTextColor(memDC, RGB(255, 140, 140));
            RECT distRect = { g_screenWidth / 2 + 12, g_screenHeight / 2 + 10,
                              g_screenWidth / 2 + 160, g_screenHeight / 2 + 32 };
            DrawTextA(memDC, distText, -1, &distRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
        }

        // 6) 压枪弹道路径: 30 发模板折线(从准星向上) + 当前发红点高亮 + 阶段提示
        if (clipAmmo >= 0 && g_showRecoilPath.load()) {
            // 等比例缩放: 弹道总视觉长度锚定"最近敌人的框高"(敌人近→大, 敌人远→小)
            // 无敌人时按屏高兜底(1080p 下 24px/度, 换分辨率比例不变)
            float maxPitch = 0.01f;
            for (int i = 0; i < g_patternCount; i++) {
                if (g_pattern[i][1] > maxPitch) maxPitch = g_pattern[i][1];
            }
            const float kDegToPx = (targetBoxH > 0)
                ? (targetBoxH * 0.9f) / maxPitch      // 跟随最近敌人框高: 轨迹总长 ≈ 敌人身高×0.9
                : (g_screenHeight / 45.0f);           // 无敌人: 按屏高等比
            // 实测横向全 0 时(视角 punch 只有垂直分量), 用内置模板形状补横向摆动, 视觉呈 7 字型
            bool yawIsZero = true;
            for (int i = 0; i < g_patternCount; i++) {
                if (fabsf(g_pattern[i][0]) > 0.01f) { yawIsZero = false; break; }
            }
            POINT pts[30];
            for (int i = 0; i < g_patternCount; i++) {
                float xoff = yawIsZero ? kAkPattern[i][0] : g_pattern[i][0];   // 横向: 实测优先, 全0时用模板「上左右左」形状
                pts[i].x = g_screenWidth / 2 + (int)(xoff * kDegToPx);            // 水平偏移
                // 垂直方向取反 = 显示"鼠标该拉的压枪方向"(弹道往上飘 → 轨迹往下指)
                pts[i].y = g_screenHeight / 2 + (int)(g_pattern[i][1] * kDegToPx);
            }

            // 绿色弹道折线(按实测发数画)
            HPEN pathPen = CreatePen(PS_SOLID, 1, RGB(0, 220, 140));
            HGDIOBJ oldPn2 = SelectObject(memDC, pathPen);
            Polyline(memDC, pts, g_patternCount);
            SelectObject(memDC, oldPn2);
            DeleteObject(pathPen);

            // 当前打到的发数 → 红点高亮在路径上
            int cur = recoilStep - 1;
            if (cur < 0) cur = 0;
            if (cur > g_patternCount - 1) cur = g_patternCount - 1;
            HBRUSH curBr = CreateSolidBrush(RGB(255, 60, 60));
            HGDIOBJ oldBr2 = SelectObject(memDC, curBr);
            Ellipse(memDC, pts[cur].x - 4, pts[cur].y - 4, pts[cur].x + 4, pts[cur].y + 4);
            SelectObject(memDC, oldBr2);
            DeleteObject(curBr);

            // 左下角状态: 弹匣 / 第几发 / 压枪阶段提示(英文, 避免 GBK/UTF-8 编码乱码)
            const char* stage = (recoilStep <= 8) ? "PULL DOWN"
                              : (recoilStep <= 18) ? "DRAG + ADJUST"
                              : "SWAY LEFT/RIGHT";
            char st[128];
            if (recoilStep > 0)
                sprintf_s(st, "AMMO %d/30 | SHOT %d | %s | DEV %.2f deg", clipAmmo, recoilStep, stage, g_recoilDevDeg);
            else
                sprintf_s(st, "AMMO %d/30 | SHOT %d | %s", clipAmmo, recoilStep, stage);
            SetTextColor(memDC, RGB(0, 220, 140));
            RECT stRect = { 20, g_screenHeight - 44, 640, g_screenHeight - 16 };
            DrawTextA(memDC, st, -1, &stRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
        }

        // 9) C4 爆炸倒计时进度条(屏幕中上方): 槽 + 按剩余比例收缩的填充条 + 秒数, 颜色随时间渐变闪烁
        if (g_c4TimeLeft > 0.0f) {
            float total = g_c4TimerLen > 1.0f ? g_c4TimerLen : 40.0f;
            float ratio = g_c4TimeLeft / total;             // 1=刚安包 0=要爆炸
            if (ratio < 0.0f) ratio = 0.0f;
            if (ratio > 1.0f) ratio = 1.0f;

            int barW = 400, barH = 16;
            int bx = g_screenWidth / 2 - barW / 2;
            int by = 60;
            // 外槽(暗底, 稍微大一圈)
            RECT slot = { bx - 2, by - 2, bx + barW + 2, by + barH + 2 };
            FillRect(memDC, &slot, g_ovBrushBg);
            // 填充条: 从右往左收缩, 颜色 = C4Color(绿→黄→红+闪烁); 乘 0.55 亮度做半透明观感
            RECT fill = { bx, by, bx + (int)(barW * ratio), by + barH };
            COLORREF cc = C4Color(g_c4TimeLeft);
            COLORREF cd = RGB(GetRValue(cc) * 55 / 100, GetGValue(cc) * 55 / 100, GetBValue(cc) * 55 / 100);
            HBRUSH c4Brush = CreateSolidBrush(cd);
            FillRect(memDC, &fill, c4Brush);
            DeleteObject(c4Brush);
            // 亮边框勾勒(不透明, 保持可读性)
            HGDIOBJ oldC4B = SelectObject(memDC, GetStockObject(NULL_BRUSH));
            HPEN c4Edge = CreatePen(PS_SOLID, 1, cc);
            HGDIOBJ oldC4P = SelectObject(memDC, c4Edge);
            Rectangle(memDC, bx - 2, by - 2, bx + barW + 2, by + barH + 2);
            SelectObject(memDC, oldC4P);
            DeleteObject(c4Edge);
            SelectObject(memDC, oldC4B);
            // 条内居中秒数
            char c4Text[64];
            int sec = (int)(g_c4TimeLeft + 0.5f);
            sprintf_s(c4Text, "C4  %d s", sec);
            SetTextColor(memDC, RGB(255, 255, 255));
            RECT c4Rect = { bx, by + 1, bx + barW, by + barH };
            DrawTextA(memDC, c4Text, -1, &c4Rect, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        // 10) C4 位置标记: 红色方框 + 距离米数(爆炸物实际位置, 屏幕外不画)
        if (g_c4TimeLeft > 0.0f && g_c4ScreenX >= 0) {
            HGDIOBJ oldC4B = SelectObject(memDC, GetStockObject(NULL_BRUSH));
            HPEN c4Pen = CreatePen(PS_SOLID, 2, C4Color(g_c4TimeLeft));
            HGDIOBJ oldC4P = SelectObject(memDC, c4Pen);
            Rectangle(memDC, g_c4ScreenX - 7, g_c4ScreenY - 7, g_c4ScreenX + 7, g_c4ScreenY + 7);
            SelectObject(memDC, oldC4P);
            DeleteObject(c4Pen);
            SelectObject(memDC, oldC4B);

            char c4p[48];
            sprintf_s(c4p, "C4 %.0f m", g_c4DistM);
            SetTextColor(memDC, C4Color(g_c4TimeLeft));
            RECT c4pr = { g_c4ScreenX - 70, g_c4ScreenY - 30, g_c4ScreenX + 70, g_c4ScreenY - 9 };
            DrawTextA(memDC, c4p, -1, &c4pr, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        SelectObject(memDC, oldFont);

        // 把内存帧贴到窗口(GDI 对象已缓存, 帧末不再删除)
        BitBlt(hdc, 0, 0, g_screenWidth, g_screenHeight, memDC, 0, 0, SRCCOPY);

        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

// 颜色单通道线性插值(开关滑块渐变色用)
static inline BYTE LerpChannel(BYTE a, BYTE b, float t) {
    int v = (int)(a + (b - a) * t);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (BYTE)v;
}

// 日志清空(按钮 CLR / Log 页聚焦时按 C 键)
static void ClearLog() {
    EnterCriticalSection(&g_logLock);
    g_logCount = 0;
    LeaveCriticalSection(&g_logLock);
    g_logPageOffset = 0;
    printf("[Log] 日志已清空\n");
}

// 日志导出(按钮 SAVE): 环形缓冲全部日志按时间顺序写到 <kDataDir>log_export.txt
static void SaveLogToFile() {
    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%slog_export.txt", kDataDir);
    FILE* f = NULL;
    fopen_s(&f, path, "w");
    if (!f) { printf("[Log] 导出失败: %s\n", path); return; }
    EnterCriticalSection(&g_logLock);
    int total = g_logCount;
    int start = total - 300;
    if (start < 0) start = 0;
    for (int i = start; i < total; i++) {
        fprintf(f, "%s\n", g_logBuf[i % 300]);
    }
    LeaveCriticalSection(&g_logLock);
    fclose(f);
    printf("[Log] 日志已导出: %s (%d 条)\n", path, total - start);
}

// 渲染控制面板: GDI+ 画到内存位图 → UpdateLayeredWindow 逐像素 alpha 贴到屏幕
// (与 Overlay 的色彩键透明是两套方案: 面板用逐像素 alpha, 可以画半透明圆角)
void RenderPanel(HWND hwnd) {
    if (!hwnd) return;

    HDC screenDC = GetDC(NULL);
    HDC memDC = CreateCompatibleDC(screenDC);

    // 32 位 DIB(带 alpha 通道), 负高度 = 自上而下扫描线
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kPanelWidth;
    bmi.bmiHeader.biHeight = -kPanelHeight;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp) { DeleteDC(memDC); ReleaseDC(NULL, screenDC); return; }

    HGDIOBJ oldBmp = SelectObject(memDC, bmp);

    {
        // ===== GDI+ 绘制区(对象栈上创建, 出作用域自动释放) =====
        Graphics g(memDC);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.Clear(Color(0, 0, 0, 0));   // 全透明背景

        // 圆角矩形路径(4 个 90° 圆弧 + 闭合)
        GraphicsPath path;
        int r = 16;   // 圆角半径
        path.AddArc(0, 0, r * 2, r * 2, 180, 90);
        path.AddArc(kPanelWidth - r * 2, 0, r * 2, r * 2, 270, 90);
        path.AddArc(kPanelWidth - r * 2, kPanelHeight - r * 2, r * 2, r * 2, 0, 90);
        path.AddArc(0, kPanelHeight - r * 2, r * 2, r * 2, 90, 90);
        path.CloseFigure();

        // 面板背景: 深色垂直渐变 + 描边
        LinearGradientBrush bg(Point(0, 0), Point(0, kPanelHeight), Color(255, 32, 32, 38), Color(255, 22, 22, 28));
        g.FillPath(&bg, &path);

        Pen border(Color(255, 60, 60, 70), 1);
        g.DrawPath(&border, &path);

        FontFamily ff(L"Segoe UI");

        // 标题 "CS2 ESP" + 右上角关闭按钮 "×"
        Font title(&ff, 16.0f, FontStyleBold, UnitPixel);
        SolidBrush white(Color(255, 245, 245, 245));
        g.DrawString(L"CS2 ESP", -1, &title, PointF(16.0f, 12.0f), &white);

        Font closeF(&ff, 13.0f, FontStyleRegular, UnitPixel);
        SolidBrush gray(Color(255, 120, 120, 130));
        g.DrawString(L"\u00D7", -1, &closeF, PointF(kPanelWidth - 26.0f, 14.0f), &gray);

        // 最小化按钮: 画一条短横线(点击隐藏面板, 按 HOME 恢复)
        Pen minPen(Color(255, 120, 120, 130), 2);
        g.DrawLine(&minPen, kPanelWidth - 54, 25, kPanelWidth - 44, 25);

        // 副标题 + 分隔线
        Font sub(&ff, 9.0f, FontStyleRegular, UnitPixel);
        SolidBrush subC(Color(255, 110, 110, 120));
        g.DrawString(L"SINGLE-PLAYER", -1, &sub, PointF(16.0f, 36.0f), &subC);

        Pen line(Color(255, 60, 60, 70), 1);
        g.DrawLine(&line, 16, 54, kPanelWidth - 16, 54);

        // ===== 左侧导航栏(8 个页面 tab) =====
        Font navFont(&ff, 10.0f, FontStyleBold, UnitPixel);
        const wchar_t* navNames[8] = { L"General", L"Hotkey", L"Recoil", L"Log", L"Control", L"Move", L"AntiAim", L"Rage" };
        int navX = 12, navY = 68, navW = 64, navH = 28, navGap = 4;

        // 滑动高亮块: 位置用 g_navAnim 插值, 切换页面时平滑滑向新 tab
        {
            int selY = (int)g_navAnim;
            SolidBrush sel(Color(255, 70, 70, 92));          // 选中页背景
            g.FillRectangle(&sel, navX, selY, navW, navH);
            Pen selBorder(Color(255, 200, 100, 255), 1);     // 选中页描边
            g.DrawRectangle(&selBorder, navX, selY, navW, navH);
        }

        for (int i = 0; i < 8; i++) {
            int ny = navY + i * (navH + navGap);
            SolidBrush navText(i == g_panelPage ? Color(255, 255, 255, 255) : Color(255, 150, 150, 160));
            StringFormat nf;
            nf.SetAlignment(StringAlignmentCenter);
            nf.SetLineAlignment(StringAlignmentCenter);
            g.DrawString(navNames[i], -1, &navFont,
                         RectF((REAL)navX, (REAL)ny, (REAL)navW, (REAL)navH), &nf, &navText);
        }

        // ===== 右侧内容区(按当前页面渲染) =====
        Font label(&ff, 11.0f, FontStyleRegular, UnitPixel);
        SolidBrush labelC(Color(255, 210, 210, 215));
        Font hint(&ff, 9.0f, FontStyleRegular, UnitPixel);
        int cx = 88;   // 内容区左边界

        if (g_panelPage == 0) {
            // ---- 通用页: OVERLAY 开关 ----
            g.DrawString(L"OVERLAY", -1, &label, PointF((REAL)cx, 86.0f), &labelC);

            int sw = 44, sh = 22, sx = kPanelWidth - 16 - sw, sy = 82, sr = sh / 2;
            float t = g_switchAnim;
            Color cLeft(255, LerpChannel(56, 180, t), LerpChannel(56, 80, t), LerpChannel(70, 255, t));
            Color cRight(255, LerpChannel(56, 255, t), LerpChannel(56, 80, t), LerpChannel(70, 180, t));

            GraphicsPath sp;
            sp.AddArc(sx, sy, sr * 2, sr * 2, 90, 180);
            sp.AddArc(sx + sw - sr * 2, sy, sr * 2, sr * 2, 270, 180);
            sp.CloseFigure();
            LinearGradientBrush track(Point(sx, sy), Point(sx + sw, sy), cLeft, cRight);
            g.FillPath(&track, &sp);

            if (t > 0.02f) {
                Pen shine(Color((BYTE)(40 * t), 255, 255, 255), 1);
                GraphicsPath spIn;
                spIn.AddArc(sx + 1, sy + 1, sr * 2 - 2, sr * 2 - 2, 90, 180);
                spIn.AddArc(sx + sw - sr * 2 + 1, sy + 1, sr * 2 - 2, sr * 2 - 2, 270, 180);
                spIn.CloseFigure();
                g.DrawPath(&shine, &spIn);
            }

            int kr = sh - 6, travel = sw - kr - 6, kx = sx + 3 + (int)(travel * t);
            SolidBrush shadow(Color(60, 0, 0, 0));
            g.FillEllipse(&shadow, kx + 1, sy + 3, kr, kr);
            SolidBrush knob(Color(255, 255, 255, 255));
            g.FillEllipse(&knob, kx, sy + 3, kr, kr);

            Font statusF(&ff, 10.0f, FontStyleBold, UnitPixel);
            wchar_t st[32];
            swprintf_s(st, L"%s", g_isEspEnabled.load() ? L"ACTIVE" : L"PAUSED");
            Color stc(255, LerpChannel(120, 220, t), LerpChannel(120, 130, t), LerpChannel(130, 255, t));
            SolidBrush stBrush(stc);
            g.DrawString(st, -1, &statusF, PointF((REAL)cx, 108.0f), &stBrush);

            // ---- AnyAim 开关: 开启后队友也参与"最近"计算 ----
            g.DrawString(L"ANYAIM", -1, &label, PointF((REAL)cx, 134.0f), &labelC);
            {
                int asy = 130, asr = sh / 2;
                float at = g_anyAnim;
                Color acL(255, LerpChannel(56, 180, at), LerpChannel(56, 80, at), LerpChannel(70, 255, at));
                Color acR(255, LerpChannel(56, 255, at), LerpChannel(56, 80, at), LerpChannel(70, 180, at));

                GraphicsPath asp;
                asp.AddArc(sx, asy, asr * 2, asr * 2, 90, 180);
                asp.AddArc(sx + sw - asr * 2, asy, asr * 2, asr * 2, 270, 180);
                asp.CloseFigure();
                LinearGradientBrush atrack(Point(sx, asy), Point(sx + sw, asy), acL, acR);
                g.FillPath(&atrack, &asp);

                int akr = sh - 6, atravel = sw - akr - 6, akx = sx + 3 + (int)(atravel * at);
                SolidBrush ashadow(Color(60, 0, 0, 0));
                g.FillEllipse(&ashadow, akx + 1, asy + 3, akr, akr);
                SolidBrush aknob(Color(255, 255, 255, 255));
                g.FillEllipse(&aknob, akx, asy + 3, akr, akr);
            }

            g.DrawString(L"Drag to move", -1, &hint, PointF((REAL)cx, 210.0f), &subC);

            // ---- BOX 划纽: 玩家方框显隐 ----
            g.DrawString(L"BOX", -1, &label, PointF((REAL)cx, 160.0f), &labelC);
            {
                int bsy = 156, bsr = sh / 2;
                float bt = g_boxAnim;
                Color bcL(255, LerpChannel(56, 180, bt), LerpChannel(56, 80, bt), LerpChannel(70, 255, bt));
                Color bcR(255, LerpChannel(56, 255, bt), LerpChannel(56, 80, bt), LerpChannel(70, 180, bt));
                GraphicsPath bsp;
                bsp.AddArc(sx, bsy, bsr * 2, bsr * 2, 90, 180);
                bsp.AddArc(sx + sw - bsr * 2, bsy, bsr * 2, bsr * 2, 270, 180);
                bsp.CloseFigure();
                LinearGradientBrush btrack(Point(sx, bsy), Point(sx + sw, bsy), bcL, bcR);
                g.FillPath(&btrack, &bsp);
                int bkr = sh - 6, btravel = sw - bkr - 6, bkx = sx + 3 + (int)(btravel * bt);
                SolidBrush bshadow(Color(60, 0, 0, 0));
                g.FillEllipse(&bshadow, bkx + 1, bsy + 3, bkr, bkr);
                SolidBrush bknob(Color(255, 255, 255, 255));
                g.FillEllipse(&bknob, bkx, bsy + 3, bkr, bkr);
            }

            // ---- BONES 划纽: 骨骼骨架显隐 ----
            g.DrawString(L"BONES", -1, &label, PointF((REAL)cx, 186.0f), &labelC);
            {
                int nsy = 182, nsr = sh / 2;
                float nt = g_boneAnim;
                Color ncL(255, LerpChannel(56, 180, nt), LerpChannel(56, 80, nt), LerpChannel(70, 255, nt));
                Color ncR(255, LerpChannel(56, 255, nt), LerpChannel(56, 80, nt), LerpChannel(70, 180, nt));
                GraphicsPath nsp;
                nsp.AddArc(sx, nsy, nsr * 2, nsr * 2, 90, 180);
                nsp.AddArc(sx + sw - nsr * 2, nsy, nsr * 2, nsr * 2, 270, 180);
                nsp.CloseFigure();
                LinearGradientBrush ntrack(Point(sx, nsy), Point(sx + sw, nsy), ncL, ncR);
                g.FillPath(&ntrack, &nsp);
                int nkr = sh - 6, ntravel = sw - nkr - 6, nkx = sx + 3 + (int)(ntravel * nt);
                SolidBrush nshadow(Color(60, 0, 0, 0));
                g.FillEllipse(&nshadow, nkx + 1, nsy + 3, nkr, nkr);
                SolidBrush nknob(Color(255, 255, 255, 255));
                g.FillEllipse(&nknob, nkx, nsy + 3, nkr, nkr);
            }
        }
        else if (g_panelPage == 1) {
            // ---- 热键页: 热键按钮 + 重置按钮 ----
            g.DrawString(L"Display:", -1, &label, PointF((REAL)cx, 86.0f), &labelC);

            int delX = 172, delY = 82, delH = 22, delW = 50;
            SolidBrush delBg(Color(255, 40, 40, 48));
            if (g_isRebindingKey) delBg.SetColor(Color(255, 80, 50, 90));
            Pen delPen(g_isRebindingKey ? Color(255, 200, 100, 255) : Color(255, 80, 80, 90), 1);
            g.FillRectangle(&delBg, delX, delY, delW, delH);
            g.DrawRectangle(&delPen, delX, delY, delW, delH);

            Font delFont(&ff, 10.0f, FontStyleBold, UnitPixel);
            SolidBrush delTextC(Color(255, 220, 220, 230));
            StringFormat sf;
            sf.SetAlignment(StringAlignmentCenter);
            sf.SetLineAlignment(StringAlignmentCenter);
            g.DrawString(g_hotkeyText, -1, &delFont,
                         RectF((REAL)delX, (REAL)delY, (REAL)delW, (REAL)delH), &sf, &delTextC);

            g.DrawString(L"Reset:", -1, &label, PointF((REAL)cx, 118.0f), &labelC);

            int rstX = 172, rstY = 114, rstH = 22, rstW = 50;
            SolidBrush rstBg(Color(255, 40, 40, 48));
            Pen rstPen(Color(255, 80, 80, 90), 1);
            g.FillRectangle(&rstBg, rstX, rstY, rstW, rstH);
            g.DrawRectangle(&rstPen, rstX, rstY, rstW, rstH);
            Font rstFont(&ff, 10.0f, FontStyleBold, UnitPixel);
            g.DrawString(L"RESET", -1, &rstFont,
                         RectF((REAL)rstX, (REAL)rstY, (REAL)rstW, (REAL)rstH), &sf, &delTextC);

            wchar_t rlbl[64];
            swprintf_s(rlbl, L"Rage key: %s", g_rageMode.load() ? L"[ON]" : L"[OFF]");
            g.DrawString(rlbl, -1, &label, PointF((REAL)cx, 150.0f), &labelC);

            int rgX = 172, rgY = 146, rgH = 22, rgW = 50;
            SolidBrush rgBg(g_isRebindingRage ? Color(255, 80, 50, 90) : Color(255, 40, 40, 48));
            Pen rgPen(g_isRebindingRage ? Color(255, 200, 100, 255) : Color(255, 80, 80, 90), 1);
            g.FillRectangle(&rgBg, rgX, rgY, rgW, rgH);
            g.DrawRectangle(&rgPen, rgX, rgY, rgW, rgH);
            g.DrawString(g_rageHotkeyText, -1, &delFont,
                         RectF((REAL)rgX, (REAL)rgY, (REAL)rgW, (REAL)rgH), &sf, &delTextC);

            wchar_t blbl[64];
            swprintf_s(blbl, L"Bhop key: %s", g_bhopEnabled.load() ? L"[ON]" : L"[OFF]");
            g.DrawString(blbl, -1, &label, PointF((REAL)cx, 182.0f), &labelC);

            int bhX = 172, bhY = 178, bhH = 22, bhW = 50;
            SolidBrush bhBg(g_isRebindingBhop ? Color(255, 80, 50, 90) : Color(255, 40, 40, 48));
            Pen bhPen(g_isRebindingBhop ? Color(255, 200, 100, 255) : Color(255, 80, 80, 90), 1);
            g.FillRectangle(&bhBg, bhX, bhY, bhW, bhH);
            g.DrawRectangle(&bhPen, bhX, bhY, bhW, bhH);
            g.DrawString(g_bhopHotkeyText, -1, &delFont,
                         RectF((REAL)bhX, (REAL)bhY, (REAL)bhW, (REAL)bhH), &sf, &delTextC);

            g.DrawString(L"HOME = hide/show panel", -1, &hint, PointF((REAL)cx, 208.0f), &subC);
        }
        else if (g_panelPage == 2) {
            // ---- 弹道页: 弹道开关 + 说明 ----
            g.DrawString(L"RECOIL PATH", -1, &label, PointF((REAL)cx, 86.0f), &labelC);

            int bx = kPanelWidth - 16 - 44, by = 82, bsw = 44, bsh = 22, bsr = 11;
            float pt = g_pathAnim;
            Color bcLeft(255, LerpChannel(56, 180, pt), LerpChannel(56, 80, pt), LerpChannel(70, 255, pt));
            Color bcRight(255, LerpChannel(56, 255, pt), LerpChannel(56, 80, pt), LerpChannel(70, 180, pt));

            GraphicsPath bp;
            bp.AddArc(bx, by, bsr * 2, bsr * 2, 90, 180);
            bp.AddArc(bx + bsw - bsr * 2, by, bsr * 2, bsr * 2, 270, 180);
            bp.CloseFigure();
            LinearGradientBrush btrack(Point(bx, by), Point(bx + bsw, by), bcLeft, bcRight);
            g.FillPath(&btrack, &bp);

            int bkr = bsh - 6, btravel = bsw - bkr - 6, bkx = bx + 3 + (int)(btravel * pt);
            SolidBrush bshadow(Color(60, 0, 0, 0));
            g.FillEllipse(&bshadow, bkx + 1, by + 3, bkr, bkr);
            SolidBrush bknob(Color(255, 255, 255, 255));
            g.FillEllipse(&bknob, bkx, by + 3, bkr, bkr);

            // 显示当前弹道来源: 已加载 ini 就明确告诉用户"不用再校准"
            if (g_patternFromIni.load()) {
                wchar_t src[48];
                swprintf_s(src, L"Pattern: INI (%d shots)", g_patternCount);
                g.DrawString(src, -1, &hint, PointF((REAL)cx, 100.0f), &subC);
            }
            else {
                g.DrawString(L"Pattern: built-in template", -1, &hint, PointF((REAL)cx, 100.0f), &subC);
            }
            g.DrawString(L"Fire full mag at wall", -1, &hint, PointF((REAL)cx, 124.0f), &subC);
            g.DrawString(L"to auto-save pattern", -1, &hint, PointF((REAL)cx, 142.0f), &subC);
            g.DrawString(L"RESET = re-calibrate", -1, &hint, PointF((REAL)cx, 160.0f), &subC);
        }
        else if (g_panelPage == 3) {
            // ---- 日志页: 按钮行(SAVE/UP/DN/CLS/GEO) + 最近 12 条日志(可翻页) ----
            const wchar_t* btnNames[5] = { L"SAVE", L"UP", L"DN", L"CLS", L"GEO" };
            int bw = 36, bh = 20, by = 68;
            for (int i = 0; i < 5; i++) {
                int x = cx + i * (bw + 4);
                SolidBrush btnBg(Color(255, 40, 40, 48));
                Pen btnPen(Color(255, 80, 80, 90), 1);
                g.FillRectangle(&btnBg, x, by, bw, bh);
                g.DrawRectangle(&btnPen, x, by, bw, bh);
                StringFormat bf;
                bf.SetAlignment(StringAlignmentCenter);
                bf.SetLineAlignment(StringAlignmentCenter);
                g.DrawString(btnNames[i], -1, &hint, RectF((REAL)x, (REAL)by, (REAL)bw, (REAL)bh), &bf, &subC);
            }

            // 日志显示区背景(深色块, 与面板底色区分开, 文字对比度更高)
            {
                SolidBrush logBg(Color(255, 14, 14, 18));
                g.FillRectangle(&logBg, cx - 4, 94, kPanelWidth - cx - 4, 12 * 14 + 8);
            }

            EnterCriticalSection(&g_logLock);
            int total = g_logCount;
            int start = total - (g_logPageOffset + 1) * 12;
            if (start < 0) start = 0;
            int endIdx = total - g_logPageOffset * 12;
            char lines[12][256] = { 0 };
            int n = 0;
            for (int i = start; i < endIdx && n < 12; i++) {
                strncpy_s(lines[n], g_logBuf[i % 300], _TRUNCATE);
                n++;
            }
            LeaveCriticalSection(&g_logLock);

            StringFormat logFmt;
            logFmt.SetFormatFlags(StringFormatFlagsNoWrap);   // 超宽行截断, 不画出界
            SolidBrush logText(Color(255, 205, 205, 210));    // 亮色日志文字
            for (int i = 0; i < n; i++) {
                wchar_t wl[256] = { 0 };
                MultiByteToWideChar(CP_UTF8, 0, lines[i], -1, wl, 256);
                g.DrawString(wl, -1, &hint, RectF((REAL)cx, 100.0f + i * 14.0f, (REAL)(kPanelWidth - cx - 8), 14.0f), &logFmt, &logText);
            }
        }
        else if (g_panelPage == 4) {
            // ---- Control 页: AimMode + Trigger 合并 ----
            int sw = 44, sh = 22, sx = kPanelWidth - 16 - sw;
            // AimMode 划纽: 自瞄开关(aimmode)
            g.DrawString(L"AimMode", -1, &label, PointF((REAL)cx, 86.0f), &labelC);
            {
                int aY2 = 82, aR2 = sh / 2;
                float aT2 = g_aimbotAnim;
                Color acL2(255, LerpChannel(56, 180, aT2), LerpChannel(56, 80, aT2), LerpChannel(70, 255, aT2));
                Color acR2(255, LerpChannel(56, 255, aT2), LerpChannel(56, 80, aT2), LerpChannel(70, 180, aT2));
                GraphicsPath asp2;
                asp2.AddArc(sx, aY2, aR2 * 2, aR2 * 2, 90, 180);
                asp2.AddArc(sx + sw - aR2 * 2, aY2, aR2 * 2, aR2 * 2, 270, 180);
                asp2.CloseFigure();
                LinearGradientBrush atrack2(Point(sx, aY2), Point(sx + sw, aY2), acL2, acR2);
                g.FillPath(&atrack2, &asp2);
                int aKr2 = sh - 6, aTravel2 = sw - aKr2 - 6, aKx2 = sx + 3 + (int)(aTravel2 * aT2);
                SolidBrush aShadow2(Color(60, 0, 0, 0));
                g.FillEllipse(&aShadow2, aKx2 + 1, aY2 + 3, aKr2, aKr2);
                SolidBrush aKnob2(Color(255, 255, 255, 255));
                g.FillEllipse(&aKnob2, aKx2, aY2 + 3, aKr2, aKr2);
            }

            // AimMode 平滑系数滑块: 0.00(瞬移最快) ~ 0.50(最慢)
            {
                wchar_t sm[64];
                swprintf_s(sm, L"AM smooth: %.2f", g_aimbotSmooth);
                g.DrawString(sm, -1, &hint, PointF((REAL)cx, 106.0f), &subC);

                int slX = cx, slY = 122, slW = kPanelWidth - cx - 20, slH = 6;
                SolidBrush back(Color(255, 45, 45, 55));
                g.FillRectangle(&back, slX, slY, slW, slH);
                float frac = g_aimbotSmooth / 0.5f;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                SolidBrush fill(Color(255, 200, 100, 255));
                g.FillRectangle(&fill, slX, slY, (int)(slW * frac), slH);
                SolidBrush knob(Color(255, 255, 255, 255));
                g.FillEllipse(&knob, slX + (int)(slW * frac) - 6, slY - 3, 12, 12);
            }

            // Trigger 划纽: 自动扳机开关
            g.DrawString(L"TRIGGER", -1, &label, PointF((REAL)cx, 148.0f), &labelC);
            {
                int sw2 = 44, sh2 = 22, sx2 = kPanelWidth - 16 - sw2, sy2 = 144, sr2 = sh2 / 2;
                float t2 = g_triggerAnim;
                Color cL2(255, LerpChannel(56, 180, t2), LerpChannel(56, 80, t2), LerpChannel(70, 255, t2));
                Color cR2(255, LerpChannel(56, 255, t2), LerpChannel(56, 80, t2), LerpChannel(70, 180, t2));
                GraphicsPath sp3;
                sp3.AddArc(sx2, sy2, sr2 * 2, sr2 * 2, 90, 180);
                sp3.AddArc(sx2 + sw2 - sr2 * 2, sy2, sr2 * 2, sr2 * 2, 270, 180);
                sp3.CloseFigure();
                LinearGradientBrush track2(Point(sx2, sy2), Point(sx2 + sw2, sy2), cL2, cR2);
                g.FillPath(&track2, &sp3);
                int kr3 = sh2 - 6, travel2 = sw2 - kr3 - 6, kx3 = sx2 + 3 + (int)(travel2 * t2);
                SolidBrush shadow2(Color(60, 0, 0, 0));
                g.FillEllipse(&shadow2, kx3 + 1, sy2 + 3, kr3, kr3);
                SolidBrush knob2(Color(255, 255, 255, 255));
                g.FillEllipse(&knob2, kx3, sy2 + 3, kr3, kr3);
            }
            {
                Font statusF2(&ff, 10.0f, FontStyleBold, UnitPixel);
                SolidBrush stB2(g_triggerEnabled.load() ? Color(255, 120, 255, 140) : Color(255, 160, 160, 170));
                g.DrawString(g_triggerEnabled.load() ? L"ACTIVE" : L"PAUSED", -1, &statusF2,
                             PointF((REAL)cx, 170.0f), &stB2);
            }
            g.DrawString(L"Scoped + steady -> fire", -1, &hint, PointF((REAL)cx, 192.0f), &subC);
            {
                // 反应速度(扳机延迟)滑块: 0~300ms
                wchar_t dl[64];
                swprintf_s(dl, L"Delay: %d ms", (int)g_triggerDelay);
                g.DrawString(dl, -1, &hint, PointF((REAL)cx, 208.0f), &subC);

                int slX = cx, slY = 224, slW = kPanelWidth - cx - 20, slH = 6;
                SolidBrush back(Color(255, 45, 45, 55));
                g.FillRectangle(&back, slX, slY, slW, slH);
                float frac = g_triggerDelay / 300.0f;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                SolidBrush fill(Color(255, 200, 100, 255));
                g.FillRectangle(&fill, slX, slY, (int)(slW * frac), slH);
                SolidBrush knob(Color(255, 255, 255, 255));
                g.FillEllipse(&knob, slX + (int)(slW * frac) - 6, slY - 3, 12, 12);
            }
            // Aim FOV 滑块: 1~60 度(敌人离准星多近才开始锁; rage 模式下=见人就秒的范围)
            {
                wchar_t fv[64];
                swprintf_s(fv, L"Aim FOV: %.0f deg", g_aimbotFov);
                g.DrawString(fv, -1, &hint, PointF((REAL)cx, 252.0f), &subC);

                int slX = cx, slY = 266, slW = kPanelWidth - cx - 20, slH = 6;
                SolidBrush back(Color(255, 45, 45, 55));
                g.FillRectangle(&back, slX, slY, slW, slH);
                float frac = (g_aimbotFov - 1.0f) / 179.0f;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                SolidBrush fill(Color(255, 200, 100, 255));
                g.FillRectangle(&fill, slX, slY, (int)(slW * frac), slH);
                SolidBrush knob(Color(255, 255, 255, 255));
                g.FillEllipse(&knob, slX + (int)(slW * frac) - 6, slY - 3, 12, 12);
            }
            g.DrawString(L"LMB held: no extra click", -1, &hint, PointF((REAL)cx, 284.0f), &subC);
        }
        else if (g_panelPage == 5) {
            // ---- Move 页: BunnyHop 开关 ----
            int sw2 = 44, sh2 = 22, sx2 = kPanelWidth - 16 - sw2, sy2 = 82, sr2 = sh2 / 2;
            g.DrawString(L"BunnyHop", -1, &label, PointF((REAL)cx, 86.0f), &labelC);
            {
                float t2 = g_bhopAnim;
                Color cL2(255, LerpChannel(56, 180, t2), LerpChannel(56, 80, t2), LerpChannel(70, 255, t2));
                Color cR2(255, LerpChannel(56, 255, t2), LerpChannel(56, 80, t2), LerpChannel(70, 180, t2));
                GraphicsPath sp4;
                sp4.AddArc(sx2, sy2, sr2 * 2, sr2 * 2, 90, 180);
                sp4.AddArc(sx2 + sw2 - sr2 * 2, sy2, sr2 * 2, sr2 * 2, 270, 180);
                sp4.CloseFigure();
                LinearGradientBrush track4(Point(sx2, sy2), Point(sx2 + sw2, sy2), cL2, cR2);
                g.FillPath(&track4, &sp4);
                int kr4 = sh2 - 6, travel4 = sw2 - kr4 - 6, kx4 = sx2 + 3 + (int)(travel4 * t2);
                SolidBrush shadow4(Color(60, 0, 0, 0));
                g.FillEllipse(&shadow4, kx4 + 1, sy2 + 3, kr4, kr4);
                SolidBrush knob4(Color(255, 255, 255, 255));
                g.FillEllipse(&knob4, kx4, sy2 + 3, kr4, kr4);
            }
            {
                Font statusF4(&ff, 10.0f, FontStyleBold, UnitPixel);
                SolidBrush stB4(g_bhopEnabled.load() ? Color(255, 120, 255, 140) : Color(255, 160, 160, 170));
                g.DrawString(g_bhopEnabled.load() ? L"ACTIVE" : L"PAUSED", -1, &statusF4,
                             PointF((REAL)cx, 108.0f), &stB4);
            }
            // AutoStrafe 划纽: 纯按键空中加速(不写视角)
            g.DrawString(L"AutoStrafe", -1, &label, PointF((REAL)cx, 134.0f), &labelC);
            {
                int asy4 = 130, asr4 = sh2 / 2;
                float at4 = g_astrafeAnim;
                Color acL4(255, LerpChannel(56, 180, at4), LerpChannel(56, 80, at4), LerpChannel(70, 255, at4));
                Color acR4(255, LerpChannel(56, 255, at4), LerpChannel(56, 80, at4), LerpChannel(70, 180, at4));
                GraphicsPath asp4;
                asp4.AddArc(sx2, asy4, asr4 * 2, asr4 * 2, 90, 180);
                asp4.AddArc(sx2 + sw2 - asr4 * 2, asy4, asr4 * 2, asr4 * 2, 270, 180);
                asp4.CloseFigure();
                LinearGradientBrush atrack4(Point(sx2, asy4), Point(sx2 + sw2, asy4), acL4, acR4);
                g.FillPath(&atrack4, &asp4);
                int akr4 = sh2 - 6, atravel4 = sw2 - akr4 - 6, akx4 = sx2 + 3 + (int)(atravel4 * at4);
                SolidBrush ashadow4(Color(60, 0, 0, 0));
                g.FillEllipse(&ashadow4, akx4 + 1, asy4 + 3, akr4, akr4);
                SolidBrush aknob4(Color(255, 255, 255, 255));
                g.FillEllipse(&aknob4, akx4, asy4 + 3, akr4, akr4);
            }
            g.DrawString(L"Hold SPACE to auto-jump", -1, &hint, PointF((REAL)cx, 164.0f), &subC);
            g.DrawString(L"Air strafe: A/D keys only (no view)", -1, &hint, PointF((REAL)cx, 182.0f), &subC);
            g.DrawString(L"Server air-accel, view stays yours", -1, &hint, PointF((REAL)cx, 200.0f), &subC);
            // 第三人称肩视角(DLL 写 client.dll+0x255A698[slot], 与引擎 thirdpersonshoulder 命令同一字节)
            {
                int bw = 96, bh = 24, bx = kPanelWidth - 16 - bw;
                int ty = 228;
                g.DrawString(L"Third Person", -1, &label, PointF((REAL)cx, (REAL)ty + 4.0f), &labelC);
                SolidBrush bg(g_thirdPerson.load() ? Color(255, 70, 110, 200) : Color(255, 52, 52, 62));
                g.FillRectangle(&bg, bx, ty, bw, bh);
                StringFormat sf; sf.SetAlignment(StringAlignmentCenter); sf.SetLineAlignment(StringAlignmentCenter);
                g.DrawString(g_thirdPerson.load() ? L"ON" : L"OFF", -1, &label,
                             RectF((REAL)bx, (REAL)ty, (REAL)bw, (REAL)bh), &sf, &labelC);
            }
            // 视图 FOV 滑块(0=关, 最高 140)
            {
                wchar_t fv[64];
                swprintf_s(fv, L"View FOV: %d (0=off)", (int)(g_viewFov.load() + 0.5f));
                g.DrawString(fv, -1, &hint, PointF((REAL)cx, 262.0f), &subC);
                int slX = cx, slY = 278, slW = kPanelWidth - cx - 20, slH = 6;
                SolidBrush back(Color(255, 45, 45, 55));
                g.FillRectangle(&back, slX, slY, slW, slH);
                float frac = g_viewFov.load() / 140.0f;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                SolidBrush fill(Color(255, 200, 100, 255));
                g.FillRectangle(&fill, slX, slY, (int)(slW * frac), slH);
                SolidBrush knob(Color(255, 255, 255, 255));
                g.FillEllipse(&knob, slX + (int)(slW * frac) - 6, slY - 3, 12, 12);
            }
        }
        else if (g_panelPage == 6) {
            // ---- AntiAim 页: 开关 / Yaw 模式 / Yaw 偏移 / Pitch ----
            auto aaBtn = [&](int y, const wchar_t* txt, bool on) {
                int bw = 96, bh = 24, bx = kPanelWidth - 16 - bw;
                SolidBrush bg(on ? Color(255, 70, 110, 200) : Color(255, 52, 52, 62));
                g.FillRectangle(&bg, bx, y, bw, bh);
                StringFormat sf; sf.SetAlignment(StringAlignmentCenter); sf.SetLineAlignment(StringAlignmentCenter);
                g.DrawString(txt, -1, &label, RectF((REAL)bx, (REAL)y, (REAL)bw, (REAL)bh), &sf, &labelC);
            };
            static const wchar_t* kAaMode[3] = { L"Static", L"Jitter", L"Spin" };
            static const wchar_t* kAaPitch[3] = { L"Off", L"Down", L"Up" };
            int ay = 86;
            g.DrawString(L"AntiAim", -1, &label, PointF((REAL)cx, (REAL)ay + 4.0f), &labelC);
            aaBtn(ay, g_aaEnabled.load() ? L"ON" : L"OFF", g_aaEnabled.load());
            ay += 44;
            g.DrawString(L"Yaw mode", -1, &label, PointF((REAL)cx, (REAL)ay + 4.0f), &labelC);
            aaBtn(ay, kAaMode[(g_aaMode.load() % 3 + 3) % 3], true);
            ay += 44;
            wchar_t aabuf[48]; swprintf_s(aabuf, L"%+d deg", g_aaYawOffset.load());
            g.DrawString(L"Yaw offset", -1, &label, PointF((REAL)cx, (REAL)ay + 4.0f), &labelC);
            aaBtn(ay, aabuf, g_aaYawOffset.load() != 0);
            ay += 44;
            g.DrawString(L"Pitch", -1, &label, PointF((REAL)cx, (REAL)ay + 4.0f), &labelC);
            aaBtn(ay, kAaPitch[(g_aaPitchMode.load() % 3 + 3) % 3], g_aaPitchMode.load() != 0);
            g.DrawString(L"Click to toggle / cycle", -1, &hint, PointF((REAL)cx, 270.0f), &subC);
            g.DrawString(L"Applied in DLL to sent view cmd", -1, &hint, PointF((REAL)cx, 288.0f), &subC);
        }
        else {
            // ---- Rage 页: 自动射击开关 ----
            int ry = 86;
            g.DrawString(L"RageBot", -1, &label, PointF((REAL)cx, (REAL)ry + 4.0f), &labelC);
            int rbw = 96, rbh = 24, rbx = kPanelWidth - 16 - rbw;
            SolidBrush rbg(g_rageBotEnabled.load() ? Color(255, 70, 110, 200) : Color(255, 52, 52, 62));
            g.FillRectangle(&rbg, rbx, ry, rbw, rbh);
            StringFormat rsf; rsf.SetAlignment(StringAlignmentCenter); rsf.SetLineAlignment(StringAlignmentCenter);
            g.DrawString(g_rageBotEnabled.load() ? L"ON" : L"OFF", -1, &label,
                         RectF((REAL)rbx, (REAL)ry, (REAL)rbw, (REAL)rbh), &rsf, &labelC);
            g.DrawString(L"Auto fire on visible target (DLL reads)", -1, &hint, PointF((REAL)cx, 140.0f), &subC);
        }
    }

    // ===== 用 UpdateLayeredWindow 把带 alpha 的位图贴到屏幕(面板当前位置) =====
    POINT ptSrc = { 0, 0 };
    SIZE size = { kPanelWidth, kPanelHeight };
    POINT ptDst;
    RECT wr;
    GetWindowRect(hwnd, &wr);
    ptDst.x = wr.left;
    ptDst.y = wr.top;

    BLENDFUNCTION blend = {};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;   // 整体不透明, 透明度由位图 alpha 通道决定
    blend.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hwnd, screenDC, &ptDst, &size, memDC, &ptSrc, 0, &blend, ULW_ALPHA);

    // 清理
    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(NULL, screenDC);
}

// 开关滑块的缓动动画: 每帧把 g_switchAnim 向目标值逼近(指数平滑), 到位后停止重绘
void UpdateSwitchAnimation() {
    if (!g_panelHwnd) return;
    bool needRedraw = false;

    // OVERLAY 开关缓动
    float diff = g_switchTarget - g_switchAnim;
    if (fabsf(diff) < 0.002f) {          // 足够接近, 视为到位
        if (g_switchAnim != g_switchTarget) {
            g_switchAnim = g_switchTarget;
            needRedraw = true;           // 最后精确归位重绘一次
        }
    }
    else {
        g_switchAnim += diff * 0.28f;    // 每帧走剩余距离的 28%, 先快后慢的缓动
        needRedraw = true;
    }

    // 弹道开关缓动(同样节奏)
    float pdiff = g_pathTarget - g_pathAnim;
    if (fabsf(pdiff) < 0.002f) {
        if (g_pathAnim != g_pathTarget) {
            g_pathAnim = g_pathTarget;
            needRedraw = true;
        }
    }
    else {
        g_pathAnim += pdiff * 0.28f;
        needRedraw = true;
    }

    // 导航高亮块缓动(像素级滑动)
    float ndiff = g_navTarget - g_navAnim;
    if (fabsf(ndiff) < 0.5f) {
        if (g_navAnim != g_navTarget) {
            g_navAnim = g_navTarget;
            needRedraw = true;
        }
    }
    else {
        g_navAnim += ndiff * 0.28f;
        needRedraw = true;
    }

    // AnyAim 开关缓动
    float adiff = g_anyTarget - g_anyAnim;
    if (fabsf(adiff) < 0.002f) {
        if (g_anyAnim != g_anyTarget) {
            g_anyAnim = g_anyTarget;
            needRedraw = true;
        }
    }
    else {
        g_anyAnim += adiff * 0.28f;
        needRedraw = true;
    }

    // BOX 方框开关缓动
    float bdiff = g_boxTarget - g_boxAnim;
    if (fabsf(bdiff) < 0.002f) {
        if (g_boxAnim != g_boxTarget) {
            g_boxAnim = g_boxTarget;
            needRedraw = true;
        }
    }
    else {
        g_boxAnim += bdiff * 0.28f;
        needRedraw = true;
    }

    // BONES 骨骼开关缓动
    float ndiff2 = g_boneTarget - g_boneAnim;
    if (fabsf(ndiff2) < 0.002f) {
        if (g_boneAnim != g_boneTarget) {
            g_boneAnim = g_boneTarget;
            needRedraw = true;
        }
    }
    else {
        g_boneAnim += ndiff2 * 0.28f;
        needRedraw = true;
    }

    // AIMBOT 自瞄开关缓动
    float aimDiff = g_aimbotTarget - g_aimbotAnim;
    if (fabsf(aimDiff) < 0.002f) {
        if (g_aimbotAnim != g_aimbotTarget) {
            g_aimbotAnim = g_aimbotTarget;
            needRedraw = true;
        }
    }
    else {
        g_aimbotAnim += aimDiff * 0.28f;
        needRedraw = true;
    }

    // Trigger 自动扳机开关缓动
    float trigDiff = g_triggerTarget - g_triggerAnim;
    if (fabsf(trigDiff) < 0.002f) {
        if (g_triggerAnim != g_triggerTarget) {
            g_triggerAnim = g_triggerTarget;
            needRedraw = true;
        }
    }
    else {
        g_triggerAnim += trigDiff * 0.28f;
        needRedraw = true;
    }

    // BunnyHop 开关缓动
    float bhDiff = g_bhopTarget - g_bhopAnim;
    if (fabsf(bhDiff) < 0.002f) {
        if (g_bhopAnim != g_bhopTarget) { g_bhopAnim = g_bhopTarget; needRedraw = true; }
    }
    else { g_bhopAnim += bhDiff * 0.28f; needRedraw = true; }

    // AutoStrafe 开关缓动
    float asDiff = g_astrafeTarget - g_astrafeAnim;
    if (fabsf(asDiff) < 0.002f) {
        if (g_astrafeAnim != g_astrafeTarget) { g_astrafeAnim = g_astrafeTarget; needRedraw = true; }
    }
    else { g_astrafeAnim += asDiff * 0.28f; needRedraw = true; }

    if (needRedraw) RenderPanel(g_panelHwnd);
}

// 切换 ESP 开关: 翻转原子标志 + 设定动画目标
static void ToggleEsp() {
    bool next = !g_isEspEnabled.load();
    g_isEspEnabled.store(next);
    g_switchTarget = next ? 1.0f : 0.0f;
    RenderPanel(g_panelHwnd);
}

// 控制面板窗口过程: 处理全局热键 / 按键重绑定 / 鼠标点击(关闭/开关/热键/拖动)
LRESULT CALLBACK PanelWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    // 系统级热键(RegisterHotKey 注册, 游戏在前台也能触发)
    case WM_HOTKEY: {
        if (wp == (WPARAM)kHotkeyToggleEsp) { ToggleEsp(); RenderPanel(hwnd); }
        if (wp == (WPARAM)kHotkeyRage) {
            g_rageMode.store(!g_rageMode.load());
            printf("[Rage] %s (看到就秒)\n", g_rageMode.load() ? "ON" : "OFF");
            RenderPanel(hwnd);   // 立即刷新面板上的 [ON]/[OFF] 显示
        }
        if (wp == (WPARAM)kHotkeyBhop) {
            bool nv = !g_bhopEnabled.load();
            g_bhopEnabled.store(nv);
            g_bhopTarget = nv ? 1.0f : 0.0f;
            printf("[Bhop] %s\n", nv ? "ON" : "OFF");
            RenderPanel(hwnd);   // 立即刷新 Move 页粉色开关状态
        }
        if (wp == (WPARAM)kHotkeyHidePanel) {                          // HOME: 隐藏/恢复控制面板
            if (IsWindowVisible(g_panelHwnd)) {
                ShowWindow(g_panelHwnd, SW_HIDE);
                printf("[Info] 面板已隐藏, 再按 HOME 恢复\n");
            }
            else {
                ShowWindow(g_panelHwnd, SW_SHOW);
                RenderPanel(g_panelHwnd);   // 分层窗口重新显示后重贴一次位图
            }
        }
        return 0;
    }

    // 键盘: 重绑定时捕获用户按下的新热键
    case WM_KEYDOWN: {
        if (g_isRebindingKey) {
            UINT vk = (UINT)wp;

            // 忽略纯修饰键(它们作为组合的一部分, 通过 GetKeyState 判断)
            if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT || vk == VK_LWIN || vk == VK_RWIN) return 0;

            // ESC 取消重绑定
            if (vk == VK_ESCAPE) {
                g_isRebindingKey = false;
                UpdateHotkeyString();
                RenderPanel(hwnd);
                return 0;
            }

            // 读取当前按下的修饰键组合
            g_hotkeyMods = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) g_hotkeyMods |= MOD_CONTROL;
            if (GetKeyState(VK_MENU) & 0x8000)    g_hotkeyMods |= MOD_ALT;
            if (GetKeyState(VK_SHIFT) & 0x8000)   g_hotkeyMods |= MOD_SHIFT;
            // 不允许把 Win 写进全局热键: MOD_WIN 组合会被 RegisterHotKey 吞掉 → Win+X 全失效
            g_hotkeyMods &= ~MOD_WIN;

            // 记录新热键并重新注册系统热键
            g_hotkeyVk = vk;
            g_isRebindingKey = false;
            UpdateHotkeyString();

            UnregisterHotKey(hwnd, kHotkeyToggleEsp);
            if (!RegisterHotKey(hwnd, kHotkeyToggleEsp, g_hotkeyMods, g_hotkeyVk)) {
                printf("[Warn] RegisterHotKey failed, err=%lu\n", GetLastError());
            }
            SaveHotkeyToIni();   // 热键配置持久化到 display.ini

            RenderPanel(hwnd);
            return 0;
        }

        // Rage 热键重绑定(点面板 Hotkey 页的 Rage 键按钮后进入)
        if (g_isRebindingRage) {
            UINT vk = (UINT)wp;
            if (vk == VK_ESCAPE) {
                g_isRebindingRage = false;
                UpdateRageHotkeyString();
                RenderPanel(hwnd);
                return 0;
            }
            g_rageHotkeyVk = vk;
            g_isRebindingRage = false;
            UpdateRageHotkeyString();
            UnregisterHotKey(hwnd, kHotkeyRage);
            if (!RegisterHotKey(hwnd, kHotkeyRage, 0, g_rageHotkeyVk)) {
                printf("[Warn] RegisterHotKey(RAGE) failed, err=%lu\n", GetLastError());
            }
            SaveHotkeyToIni();
            RenderPanel(hwnd);
            return 0;
        }

        // Bhop 热键重绑定
        if (g_isRebindingBhop) {
            UINT vk = (UINT)wp;
            if (vk == VK_ESCAPE) {
                g_isRebindingBhop = false;
                UpdateBhopHotkeyString();
                RenderPanel(hwnd);
                return 0;
            }
            g_bhopHotkeyVk = vk;
            g_isRebindingBhop = false;
            UpdateBhopHotkeyString();
            UnregisterHotKey(hwnd, kHotkeyBhop);
            if (!RegisterHotKey(hwnd, kHotkeyBhop, 0, g_bhopHotkeyVk)) {
                printf("[Warn] RegisterHotKey(BHOP) failed, err=%lu\n", GetLastError());
            }
            SaveHotkeyToIni();
            RenderPanel(hwnd);
            return 0;
        }
        // Log 页聚焦时: C 键清空日志(键盘快捷方式)
        if (g_panelPage == 3 && (UINT)wp == 'C') {
            ClearLog();
            RenderPanel(hwnd);
            return 0;
        }
        break;
    }

    // 鼠标左键按下: 命中检测面板上的交互区域
    case WM_LBUTTONDOWN: {
        // 重绑定时任意点击 = 取消
        if (g_isRebindingKey) {
            g_isRebindingKey = false;
            UpdateHotkeyString();
            RenderPanel(hwnd);
            return 0;
        }

        int mx = LOWORD(lp);   // 点击位置(客户区坐标)
        int my = HIWORD(lp);

        // 左侧导航 tab: 切换页面(坐标与 RenderPanel 一致, 高亮块带动画滑动)
        int navX = 12, navY = 68, navW = 64, navH = 28, navGap = 4;
        for (int i = 0; i < 8; i++) {
            int ny = navY + i * (navH + navGap);
            if (mx >= navX && mx <= navX + navW && my >= ny && my <= ny + navH) {
                if (g_panelPage != i) {
                    g_panelPage = i;
                    g_navTarget = (float)ny;   // 触发高亮块滑动动画
                    RenderPanel(hwnd);
                }
                return 0;
            }
        }

        // 右上角 × 区域 → 退出程序
        if (mx >= kPanelWidth - 36 && mx <= kPanelWidth - 14 && my >= 14 && my <= 36) {
            PostQuitMessage(0);
            return 0;
        }

        // 标题栏最小化 "—" 区域 → 隐藏面板(不退出, 按 HOME 恢复)
        if (mx >= kPanelWidth - 58 && mx <= kPanelWidth - 40 && my >= 14 && my <= 36) {
            ShowWindow(hwnd, SW_HIDE);
            printf("[Info] 面板已隐藏, 按 HOME 恢复显示\n");
            return 0;
        }

        // 页内控件命中
        if (g_panelPage == 0) {
            // 通用页: OVERLAY 开关
            int sw = 44, sh = 22, sx = kPanelWidth - 16 - sw, sy = 82;
            if (mx >= sx && mx <= sx + sw && my >= sy && my <= sy + sh) {
                ToggleEsp();
                return 0;
            }
            // 通用页: AnyAim 开关(队友也参与最近计算)
            int asy = 130;
            if (mx >= sx && mx <= sx + sw && my >= asy && my <= asy + sh) {
                bool next = !g_anyAimMode.load();
                g_anyAimMode.store(next);
                g_anyTarget = next ? 1.0f : 0.0f;   // 触发滑块动画
                RenderPanel(hwnd);
                return 0;
            }
            // 通用页: BOX 开关(方框显隐)
            int bsy = 156;
            if (mx >= sx && mx <= sx + sw && my >= bsy && my <= bsy + sh) {
                bool next = !g_showBoxes.load();
                g_showBoxes.store(next);
                g_boxTarget = next ? 1.0f : 0.0f;
                RenderPanel(hwnd);
                return 0;
            }
            // 通用页: BONES 开关(骨骼骨架显隐)
            int nsy = 182;
            if (mx >= sx && mx <= sx + sw && my >= nsy && my <= nsy + sh) {
                bool next = !g_showBones.load();
                g_showBones.store(next);
                g_boneTarget = next ? 1.0f : 0.0f;
                RenderPanel(hwnd);
                return 0;
            }
        }
        else if (g_panelPage == 1) {
            // 热键页: 热键按钮 + RESET 按钮
            int delX = 172, delY = 82, delH = 22, delW = 50;
            if (mx >= delX && mx <= delX + delW && my >= delY && my <= delY + delH) {
                g_isRebindingKey = true;
                UpdateHotkeyString();
                RenderPanel(hwnd);
                SetFocus(hwnd);   // 让键盘事件到达本窗口
                return 0;
            }
            int rstX = 172, rstY = 114, rstH = 22, rstW = 50;
            if (mx >= rstX && mx <= rstX + rstW && my >= rstY && my <= rstY + rstH) {
                ResetRecoilSampler();
                RenderPanel(hwnd);
                return 0;
            }
            int rgX = 172, rgY = 146, rgH = 22, rgW = 50;
            if (mx >= rgX && mx <= rgX + rgW && my >= rgY && my <= rgY + rgH) {
                g_isRebindingRage = true;   // 点按钮 → 按下想要绑的键
                UpdateRageHotkeyString();
                RenderPanel(hwnd);
                SetFocus(hwnd);
                return 0;
            }
            int bhX = 172, bhY = 178, bhH = 22, bhW = 50;
            if (mx >= bhX && mx <= bhX + bhW && my >= bhY && my <= bhY + bhH) {
                g_isRebindingBhop = true;   // 点按钮 → 按下想要绑的键
                UpdateBhopHotkeyString();
                RenderPanel(hwnd);
                SetFocus(hwnd);
                return 0;
            }
        }
        else if (g_panelPage == 2) {
            // 弹道页: 弹道开关
            int ptX = kPanelWidth - 16 - 44, ptY = 82, ptH = 22, ptW = 44;
            if (mx >= ptX && mx <= ptX + ptW && my >= ptY && my <= ptY + ptH) {
                bool next = !g_showRecoilPath.load();
                g_showRecoilPath.store(next);
                g_pathTarget = next ? 1.0f : 0.0f;   // 触发滑块动画
                RenderPanel(hwnd);
                return 0;
            }
        }
        else if (g_panelPage == 3) {
            // 日志页按钮: SAVE 导出 / UP 上翻(更旧) / DN 下翻(更新) / CLS 清空 / GEO 重新获取遮挡关系
            int bw = 36, bh = 20, by = 68;
            int contentX = 88;
            for (int i = 0; i < 5; i++) {
                int x = contentX + i * (bw + 4);
                if (mx >= x && mx <= x + bw && my >= by && my <= by + bh) {
                    if (i == 0) { SaveLogToFile(); RenderPanel(hwnd); return 0; }
                    if (i == 1) {   // UP: 更旧一页(每页 12 条)
                        if ((g_logPageOffset + 1) * 12 < g_logCount) g_logPageOffset++;
                        RenderPanel(hwnd); return 0;
                    }
                    if (i == 2) {   // DN: 更新一页
                        if (g_logPageOffset > 0) g_logPageOffset--;
                        RenderPanel(hwnd); return 0;
                    }
                    if (i == 3) { ClearLog(); RenderPanel(hwnd); return 0; }
                    if (i == 4) { ReloadGeo(); RenderPanel(hwnd); return 0; }
                }
            }
        }
        else if (g_panelPage == 4) {
            // Control 页: AimMode 开关(自瞄) + 平滑滑块
            int asx = kPanelWidth - 16 - 44, asy = 82, ash = 22, asW = 44;
            if (mx >= asx && mx <= asx + asW && my >= asy && my <= asy + ash) {
                bool next = !g_aimbotEnabled.load();
                g_aimbotEnabled.store(next);
                g_aimbotTarget = next ? 1.0f : 0.0f;
                RenderPanel(hwnd);
                return 0;
            }
            // AimMode 平滑系数滑块(0~0.5)
            int smX = 88, smY = 122, smW = kPanelWidth - 88 - 20;
            if (mx >= smX - 8 && mx <= smX + smW + 8 && my >= smY - 12 && my <= smY + 18) {
                float frac = (float)(mx - smX) / (float)smW;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                g_aimbotSmooth = frac * 0.5f;
                g_dragAimSmooth = true;
                SetCapture(hwnd);
                RenderPanel(hwnd);
                return 0;
            }
            // Trigger 开关划纽(自动扳机)
            int tsx = kPanelWidth - 16 - 44, tsy = 144, tsh = 22, tsW = 44;
            if (mx >= tsx && mx <= tsx + tsW && my >= tsy && my <= tsy + tsh) {
                bool next = !g_triggerEnabled.load();
                g_triggerEnabled.store(next);
                g_triggerTarget = next ? 1.0f : 0.0f;
                RenderPanel(hwnd);
                return 0;
            }
            // 反应速度滑块(0~300ms): 点击/拖动设置 g_triggerDelay
            int slX = 88, slY = 224, slW = kPanelWidth - 88 - 20;
            if (mx >= slX - 8 && mx <= slX + slW + 8 && my >= slY - 12 && my <= slY + 18) {
                float frac = (float)(mx - slX) / (float)slW;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                g_triggerDelay = (float)(int)(frac * 300.0f + 0.5f);
                g_dragTriggerDelay = true;
                SetCapture(hwnd);
                RenderPanel(hwnd);
                return 0;
            }
            // Aim FOV 滑块(1~60°)
            int fvX = 88, fvY = 266, fvW = kPanelWidth - 88 - 20;
            if (mx >= fvX - 8 && mx <= fvX + fvW + 8 && my >= fvY - 12 && my <= fvY + 18) {
                float frac = (float)(mx - fvX) / (float)fvW;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                g_aimbotFov = 1.0f + frac * 179.0f;
                g_dragAimFov = true;
                SetCapture(hwnd);
                RenderPanel(hwnd);
                return 0;
            }
        }
        else if (g_panelPage == 5) {
            // Move 页: BunnyHop 开关
            int bhx = kPanelWidth - 16 - 44, bhy = 82, bhh = 22, bhw = 44;
            if (mx >= bhx && mx <= bhx + bhw && my >= bhy && my <= bhy + bhh) {
                bool next = !g_bhopEnabled.load();
                g_bhopEnabled.store(next);
                g_bhopTarget = next ? 1.0f : 0.0f;
                RenderPanel(hwnd);
                return 0;
            }
            // Move 页: AutoStrafe 开关
            int asy5 = 130;
            if (mx >= bhx && mx <= bhx + bhw && my >= asy5 && my <= asy5 + bhh) {
                bool next = !g_autostrafeEnabled.load();
                g_autostrafeEnabled.store(next);
                g_astrafeTarget = next ? 1.0f : 0.0f;
                RenderPanel(hwnd);
                return 0;
            }
            // Move 页: 第三人称开关
            if (mx >= bhx && mx <= bhx + bhw && my >= 228 && my <= 228 + bhh) {
                g_thirdPerson.store(!g_thirdPerson.load());
                RenderPanel(hwnd);
                return 0;
            }
            // Move 页: View FOV 滑块(0~140, 0=关)
            int vfX = 88, vfY = 278, vfW = kPanelWidth - 88 - 20;
            if (mx >= vfX - 8 && mx <= vfX + vfW + 8 && my >= vfY - 12 && my <= vfY + 18) {
                float frac = (float)(mx - vfX) / (float)vfW;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                g_viewFov.store(frac * 140.0f);
                g_dragViewFov = true;
                SetCapture(hwnd);
                RenderPanel(hwnd);
                return 0;
            }
        }
        else if (g_panelPage == 6) {
            // AntiAim 页: 开关 / Yaw 模式循环 / Yaw 偏移循环 / Pitch 循环
            int bw = 96, bh = 24, bx = kPanelWidth - 16 - bw;
            if (mx >= bx && mx <= bx + bw && my >= 86 && my <= 86 + bh) {
                g_aaEnabled.store(!g_aaEnabled.load()); RenderPanel(hwnd); return 0;
            }
            if (mx >= bx && mx <= bx + bw && my >= 130 && my <= 130 + bh) {
                g_aaMode.store((g_aaMode.load() + 1) % 3); RenderPanel(hwnd); return 0;
            }
            if (mx >= bx && mx <= bx + bw && my >= 174 && my <= 174 + bh) {
                int v = g_aaYawOffset.load() + 15; if (v > 180) v = -180; g_aaYawOffset.store(v);
                RenderPanel(hwnd); return 0;
            }
            if (mx >= bx && mx <= bx + bw && my >= 218 && my <= 218 + bh) {
                g_aaPitchMode.store((g_aaPitchMode.load() + 1) % 3); RenderPanel(hwnd); return 0;
            }
        }
        else if (g_panelPage == 7) {
            // Rage 页: 自动射击开关(同步旧 g_rageMode, 复用现成 rage 开火链路)
            int bw = 96, bh = 24, bx = kPanelWidth - 16 - bw;
            if (mx >= bx && mx <= bx + bw && my >= 86 && my <= 86 + bh) {
                bool nv = !g_rageBotEnabled.load();
                g_rageBotEnabled.store(nv);
                g_rageMode.store(nv);
                RenderPanel(hwnd); return 0;
            }
        }
        // 日志页空白区域 = 拖动窗口

        // 其他区域 → 开始拖动窗口
        g_isDragging = true;
        GetCursorPos(&g_dragOrigin);   // 记录鼠标屏幕坐标
        RECT wr;
        GetWindowRect(hwnd, &wr);
        g_windowOrigin.x = wr.left;    // 记录窗口屏幕坐标
        g_windowOrigin.y = wr.top;
        SetCapture(hwnd);              // 捕获鼠标(拖出窗口也能收到 MOVE/UP)
        return 0;
    }

    // 鼠标移动: 拖动中跟随鼠标移动窗口
    case WM_MOUSEMOVE: {
        if (g_dragAimSmooth) {
            int slX = 88, slW = kPanelWidth - 88 - 20;
            int mx2 = LOWORD(lp);
            float frac = (float)(mx2 - slX) / (float)slW;
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            g_aimbotSmooth = frac * 0.5f;
            RenderPanel(hwnd);
        }
        if (g_dragTriggerDelay) {
            int slX = 88, slW = kPanelWidth - 88 - 20;
            int mx2 = LOWORD(lp);
            float frac = (float)(mx2 - slX) / (float)slW;
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            g_triggerDelay = (float)(int)(frac * 300.0f + 0.5f);
            RenderPanel(hwnd);
        }
        if (g_dragAimFov) {
            int slX = 88, slW = kPanelWidth - 88 - 20;
            int mx2 = LOWORD(lp);
            float frac = (float)(mx2 - slX) / (float)slW;
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            g_aimbotFov = 1.0f + frac * 179.0f;
            RenderPanel(hwnd);
        }
        if (g_dragViewFov) {
            int slX = 88, slW = kPanelWidth - 88 - 20;
            int mx2 = LOWORD(lp);
            float frac = (float)(mx2 - slX) / (float)slW;
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            g_viewFov.store(frac * 140.0f);
            RenderPanel(hwnd);
        }
        if (g_isDragging) {
            POINT pt;
            GetCursorPos(&pt);
            int nx = g_windowOrigin.x + (pt.x - g_dragOrigin.x);   // 新位置 = 原位置 + 鼠标位移
            int ny = g_windowOrigin.y + (pt.y - g_dragOrigin.y);
            SetWindowPos(hwnd, NULL, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
            RenderPanel(hwnd);   // 分层窗口移动后需重贴
        }
        return 0;
    }

    // 鼠标左键松开: 结束拖动
    case WM_LBUTTONUP: {
        if (g_dragAimSmooth) {
            g_dragAimSmooth = false;
            ReleaseCapture();
        }
        if (g_dragTriggerDelay) {
            g_dragTriggerDelay = false;
            ReleaseCapture();
        }
        if (g_dragAimFov) {
            g_dragAimFov = false;
            ReleaseCapture();
        }
        if (g_dragViewFov) {
            g_dragViewFov = false;
            ReleaseCapture();
        }
        if (g_isDragging) {
            g_isDragging = false;
            ReleaseCapture();
        }
        return 0;
    }

    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

// ---------- 设置持久化: 开关状态 + 滑块参数 → config\settings.ini ----------
static void SaveSettings() {
    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%ssettings.ini", kDataDir);
    FILE* f = NULL;
    fopen_s(&f, path, "w");
    if (!f) return;
    fprintf(f, "[Toggles]\n");
    fprintf(f, "overlay=%d\n", g_isEspEnabled.load() ? 1 : 0);
    fprintf(f, "boxes=%d\n", g_showBoxes.load() ? 1 : 0);
    fprintf(f, "bones=%d\n", g_showBones.load() ? 1 : 0);
    fprintf(f, "anyaim=%d\n", g_anyAimMode.load() ? 1 : 0);
    fprintf(f, "recoilpath=%d\n", g_showRecoilPath.load() ? 1 : 0);
    fprintf(f, "aimmode=%d\n", g_aimbotEnabled.load() ? 1 : 0);
    fprintf(f, "trigger=%d\n", g_triggerEnabled.load() ? 1 : 0);
    fprintf(f, "bhop=%d\n", g_bhopEnabled.load() ? 1 : 0);
    fprintf(f, "autostrafe=%d\n", g_autostrafeEnabled.load() ? 1 : 0);
    fprintf(f, "aa=%d\n", g_aaEnabled.load() ? 1 : 0);
    fprintf(f, "aamode=%d\n", g_aaMode.load());
    fprintf(f, "aayaw=%d\n", g_aaYawOffset.load());
    fprintf(f, "aapitch=%d\n", g_aaPitchMode.load());
    fprintf(f, "rage=%d\n", g_rageBotEnabled.load() ? 1 : 0);
    fprintf(f, "tp=%d\n", g_thirdPerson.load() ? 1 : 0);
    fprintf(f, "[Params]\n");
    fprintf(f, "aimsmooth=%.3f\n", g_aimbotSmooth);
    fprintf(f, "aimfov=%.1f\n", g_aimbotFov);
    fprintf(f, "triggerdelay=%.0f\n", g_triggerDelay);
    fprintf(f, "rcs=%.2f\n", g_rcsScale);
    fprintf(f, "vfov=%.0f\n", g_viewFov.load());
    fclose(f);
}

static void LoadSettings() {
    char path[MAX_PATH];
    _snprintf_s(path, _TRUNCATE, "%ssettings.ini", kDataDir);
    FILE* f = NULL;
    fopen_s(&f, path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char key[64] = { 0 };
        float val = 0.0f;
        if (sscanf_s(line, "%63[^=]=%f", key, (unsigned)sizeof(key), &val) != 2) continue;
        if (strcmp(key, "overlay") == 0) g_isEspEnabled.store(val != 0.0f);
        else if (strcmp(key, "boxes") == 0) g_showBoxes.store(val != 0.0f);
        else if (strcmp(key, "bones") == 0) g_showBones.store(val != 0.0f);
        else if (strcmp(key, "anyaim") == 0) g_anyAimMode.store(val != 0.0f);
        else if (strcmp(key, "recoilpath") == 0) g_showRecoilPath.store(val != 0.0f);
        else if (strcmp(key, "aimmode") == 0) g_aimbotEnabled.store(val != 0.0f);
        else if (strcmp(key, "trigger") == 0) g_triggerEnabled.store(val != 0.0f);
        else if (strcmp(key, "bhop") == 0) g_bhopEnabled.store(val != 0.0f);
        else if (strcmp(key, "autostrafe") == 0) g_autostrafeEnabled.store(val != 0.0f);
        else if (strcmp(key, "aa") == 0) g_aaEnabled.store(val != 0.0f);
        else if (strcmp(key, "aamode") == 0) g_aaMode.store((int)val);
        else if (strcmp(key, "aayaw") == 0) g_aaYawOffset.store((int)val);
        else if (strcmp(key, "aapitch") == 0) g_aaPitchMode.store((int)val);
        else if (strcmp(key, "rage") == 0) { g_rageBotEnabled.store(val != 0.0f); g_rageMode.store(val != 0.0f); }   // 同步: 读档后面板 ON 但 g_rageMode 没开 → 不锁
        else if (strcmp(key, "tp") == 0) g_thirdPerson.store(val != 0.0f);
        else if (strcmp(key, "aimsmooth") == 0) g_aimbotSmooth = val;
        else if (strcmp(key, "aimfov") == 0) g_aimbotFov = val;
        else if (strcmp(key, "triggerdelay") == 0) g_triggerDelay = (float)(int)(val + 0.5f);
        else if (strcmp(key, "rcs") == 0) g_rcsScale = val;
        else if (strcmp(key, "vfov") == 0) g_viewFov.store(val);
    }
    fclose(f);
    printf("[Info] 设置已加载: %s\n", path);
}

// 程序入口: 初始化 → 启动 ESP 线程 → 创建 overlay 与面板 → 消息循环
// ============================================================================
//  自动注入: 把 exe 同目录的 dll-single.dll 注入 cs2.exe (省掉单独的注入器)
// ============================================================================
static bool IsModuleLoaded(DWORD pid, const wchar_t* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me = { sizeof(me) };
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do { if (_wcsicmp(me.szModule, name) == 0) { found = true; break; } } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static void AutoInjectDll() {
    char dllPath[MAX_PATH];
    _snprintf_s(dllPath, _TRUNCATE, "%sdll-single.dll", g_baseDir);
    if (GetFileAttributesA(dllPath) == INVALID_FILE_ATTRIBUTES) {
        printf("[Inject] 找不到 %s\n", dllPath);
        return;
    }
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe = { sizeof(pe) };
        if (Process32FirstW(snap, &pe)) {
            do { if (_wcsicmp(pe.szExeFile, L"cs2.exe") == 0) { pid = pe.th32ProcessID; break; } } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    if (!pid) { printf("[Inject] cs2.exe 未运行\n"); return; }
    if (IsModuleLoaded(pid, L"dll-single.dll")) { printf("[Inject] dll-single.dll 已经在了, 不重复注入\n"); return; }

    HANDLE h = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE |
                           PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!h) { printf("[Inject] OpenProcess 失败 err=%lu (需管理员)\n", GetLastError()); return; }
    size_t len = strlen(dllPath) + 1;
    LPVOID mem = VirtualAllocEx(h, NULL, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) { printf("[Inject] VirtualAllocEx 失败 err=%lu\n", GetLastError()); CloseHandle(h); return; }
    WriteProcessMemory(h, mem, dllPath, len, NULL);
    FARPROC loadLib = GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryA");
    HANDLE th = CreateRemoteThread(h, NULL, 0, (LPTHREAD_START_ROUTINE)loadLib, mem, 0, NULL);
    if (th) {
        WaitForSingleObject(th, 5000);
        DWORD exitCode = 0; GetExitCodeThread(th, &exitCode);
        printf("[Inject] LoadLibraryA 返回 0x%lX (0=失败)\n", exitCode);
        CloseHandle(th);
    } else {
        printf("[Inject] CreateRemoteThread 失败 err=%lu\n", GetLastError());
    }
    VirtualFreeEx(h, mem, 0, MEM_RELEASE);
    CloseHandle(h);
}

int main() {
    SetConsoleOutputCP(CP_UTF8);   // 控制台按 UTF-8 解码，printf 中文不再乱码
    timeBeginPeriod(1);            // ★ 4ms 周期的自瞄/移动线程: 默认 15.6ms 定时器精度下 Sleep(4) 变 15.6ms, 抖
    InitPaths();                   // 先解析 exe 基准目录(所有相对路径的根)
    InitializeCriticalSection(&g_logLock);   // 日志锁必须先于任何 printf 初始化(LoadSettings 会 printf)
    LoadSettings();                // 读取 settings.ini(开关状态 + 滑块参数) — 必须在面板初始化前

    // ★把本工具进程优先级降到 BELOW_NORMAL: 外部辅助不能跟游戏抢 CPU,
    //   工具慢几帧无所谓, 游戏必须满帧(否则就是"开了工具游戏变卡")
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    // 1. GDI+ 初始化(面板绘制依赖)
    GdiplusStartupInput gsi;
    ULONG_PTR gdiplusToken;
    if (GdiplusStartup(&gdiplusToken, &gsi, NULL) != Ok) {
        printf("[Error] GdiplusStartup failed\n");
        system("pause");
        return 0;
    }

    // 2. 临界区(保护 worker 与渲染线程共享的画框列表)
    InitializeCriticalSection(&g_boxListLock);

    LoadHotkeyFromIni();   // 先恢复上次保存的热键配置
    UpdateHotkeyString();

    // 3. 核心初始化: dumper → 偏移 → 进程 → client.dll
    if (!InitializeCheat()) {
        printf("[Fatal] Init failed\n");
        system("pause");
        GdiplusShutdown(gdiplusToken);
        return 0;
    }

    // 3.1 自动把同目录 dll-single.dll 注入 cs2.exe (外部的手启动内部, 不用再开注入器)
    AutoInjectDll();

    // 4. 启动 ESP 工作线程(分离线程, 与 UI 并行)
    std::thread(EspWorkerThread).detach();

    // 4.1 高频移动线程: BunnyHop + 纯按键 AutoStrafe(不写视角)
    std::thread(MovementThread).detach();


    // 4.2 高频自瞄线程(4ms 周期): 只跟 ESP 线程发布的目标实体, 自己读头骨 + 时间基准平滑
    std::thread(AimThread).detach();

    // 4.5 后台线程: 为所有官方图补齐几何缓存(首次启动慢补, 不阻塞)
    std::thread(GeoPrefetchThread).detach();

    // 5. 注册并创建全屏透明 Overlay 窗口(盖在游戏客户区上)
    //    扩展样式: TOPMOST 置顶 | TRANSPARENT 鼠标穿透 | LAYERED 分层 | TOOLWINDOW 不出现在任务栏
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = L"ESPOverlay";
    RegisterClassExW(&wc);

    POINT pt = { 0, 0 };
    ClientToScreen(g_gameHwnd, &pt);   // 游戏客户区左上角 → 屏幕坐标(overlay 对齐它)
    HWND ov = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"ESP", WS_POPUP,
        pt.x, pt.y, g_screenWidth, g_screenHeight,
        NULL, NULL, wc.hInstance, NULL);

    // 色彩键透明: 纯黑 RGB(0,0,0) 全部变透明
    SetLayeredWindowAttributes(ov, RGB(0, 0, 0), 0, LWA_COLORKEY);
    ShowWindow(ov, SW_SHOW);

    // 6. 注册并创建控制面板窗口(GDI+ 分层窗口, 逐像素 alpha)
    WNDCLASSEXW pc = { sizeof(pc) };
    pc.lpfnWndProc = PanelWndProc;
    pc.hInstance = GetModuleHandle(NULL);
    pc.lpszClassName = L"ESPPanel";
    pc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassExW(&pc);

    g_panelHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW,
        L"ESPPanel", L"CS2 ESP", WS_POPUP,
        60, 60, kPanelWidth, kPanelHeight,
        NULL, NULL, pc.hInstance, NULL);

    if (!g_panelHwnd) {
        printf("[Error] Panel create failed\n");
    }
    else {
        // 初始状态与开关同步, 渲染并置顶显示
        g_switchAnim = g_isEspEnabled.load() ? 1.0f : 0.0f;
        g_switchTarget = g_switchAnim;
        g_pathAnim = g_showRecoilPath.load() ? 1.0f : 0.0f;   // 弹道开关初始状态
        g_pathTarget = g_pathAnim;
        g_anyAnim = g_anyAimMode.load() ? 1.0f : 0.0f;        // AnyAim 开关初始状态
        g_anyTarget = g_anyAnim;
        g_boxAnim = g_showBoxes.load() ? 1.0f : 0.0f;         // 方框开关初始状态
        g_boxTarget = g_boxAnim;
        g_boneAnim = g_showBones.load() ? 1.0f : 0.0f;        // 骨骼开关初始状态
        g_boneTarget = g_boneAnim;
        g_aimbotAnim = g_aimbotEnabled.load() ? 1.0f : 0.0f;  // 自瞄开关初始状态
        g_aimbotTarget = g_aimbotAnim;
        g_triggerAnim = g_triggerEnabled.load() ? 1.0f : 0.0f; // 自动扳机开关初始状态
        g_triggerTarget = g_triggerAnim;
        g_bhopAnim = g_bhopEnabled.load() ? 1.0f : 0.0f;
        g_bhopTarget = g_bhopAnim;
        g_astrafeAnim = g_autostrafeEnabled.load() ? 1.0f : 0.0f;
        g_astrafeTarget = g_astrafeAnim;
        RenderPanel(g_panelHwnd);
        ShowWindow(g_panelHwnd, SW_SHOW);
        SetWindowPos(g_panelHwnd, HWND_TOPMOST, 60, 60, kPanelWidth, kPanelHeight, SW_SHOW);
    }

    // 7. 注册系统级热键: DEL 切换 ESP(可重绑) + F8 重置弹道采样器(固定)
    if (!RegisterHotKey(g_panelHwnd, kHotkeyToggleEsp, g_hotkeyMods & ~MOD_WIN, g_hotkeyVk)) {
        printf("[Warn] RegisterHotKey failed, err=%lu\n", GetLastError());
    }
    if (!RegisterHotKey(g_panelHwnd, kHotkeyHidePanel, 0, VK_HOME)) {
        printf("[Warn] RegisterHotKey(HOME) failed, err=%lu\n", GetLastError());
    }
    if (!RegisterHotKey(g_panelHwnd, kHotkeyRage, 0, g_rageHotkeyVk)) {
        printf("[Warn] RegisterHotKey(RAGE %u) failed, err=%lu\n", g_rageHotkeyVk, GetLastError());
    }
    if (!RegisterHotKey(g_panelHwnd, kHotkeyBhop, 0, g_bhopHotkeyVk)) {
        printf("[Warn] RegisterHotKey(BHOP %u) failed, err=%lu\n", g_bhopHotkeyVk, GetLastError());
    }

    // 8. 消息循环: 处理窗口消息 + 每帧驱动开关动画和 overlay 重绘
    MSG msg;
    while (true) {
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {   // 非阻塞取消息
            if (msg.message == WM_QUIT) goto done;           // 面板 × 触发退出
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }

        UpdateSwitchAnimation();          // 开关滑块缓动

        // Win 键被按住时暂时隐藏全屏 overlay: 它是 HWND_TOPMOST 且铺满屏幕,
        // 否则 Win 键弹出的开始菜单/任务栏会被压在 topmost overlay 后面 → 看起来"Win 键用不了"。
        {
            static bool hidByWin = false;
            bool winDown = (GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000);
            if (winDown != hidByWin) {
                hidByWin = winDown;
                ShowWindow(ov, winDown ? SW_HIDE : SW_SHOWNOACTIVATE);
            }
        }

        InvalidateRect(ov, NULL, FALSE);  // 触发 overlay 重绘(WM_PAINT 画 ESP 框)
        {                                 // 每 3 秒自动保存一次设置(开关状态 + 滑块参数)
            static DWORD lastCfgSave = 0;
            DWORD tncfg = GetTickCount();
            if (tncfg - lastCfgSave > 3000) { SaveSettings(); lastCfgSave = tncfg; }
        }
        Sleep(33);                        // 约 30fps(全屏 BitBlt 每 16ms 一次会与游戏抢 DWM 合成, 降到 30 帧)
    }
done:
    SaveSettings();                       // 退出前保存
    // 清理: 注销热键 + 关闭 GDI+
    UnregisterHotKey(g_panelHwnd, kHotkeyToggleEsp);
    UnregisterHotKey(g_panelHwnd, kHotkeyHidePanel);
    GdiplusShutdown(gdiplusToken);
    return 0;
}
