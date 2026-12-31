// ============================================================================
// dll-single.dll — 最小内部模块: 只剩"共享内存桥 + dwForceJump"
//   - 读 CS2Bridge(Local\CS2CheatBridge_v1) 里的 bhop 开关
//   - 落地写 dwForceJump=0x10001, 空中写 0x100
//   - 旧项目的 UI / ESP / 实体读取 / dumper / GDI+ 全部删除(会跟外部 UI 重, 也多余)
//   - 偏移从 C:\Users\Lenovo\Desktop\test1\output\*.json 读
// ============================================================================
#include "pch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <vector>
#include <math.h>

static char g_dllDir[MAX_PATH] = { 0 };

static void InitDllDir(HMODULE h) {
    GetModuleFileNameA(h, g_dllDir, MAX_PATH);
    char* s = strrchr(g_dllDir, '\\');
    if (s) *(s + 1) = 0; else g_dllDir[0] = 0;
    char ldir[MAX_PATH];
    _snprintf_s(ldir, sizeof(ldir), _TRUNCATE, "%slog", g_dllDir);
    CreateDirectoryA(ldir, NULL);
}

static void DllLog(const char* fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st; GetLocalTime(&st);
    FILE* f = nullptr;
    char lp[MAX_PATH]; _snprintf_s(lp, sizeof(lp), _TRUNCATE, "%slog\\dll_log.txt", g_dllDir); if (fopen_s(&f, lp, "a") == 0 && f) {
        fprintf(f, "[%02u:%02u:%02u] [Bridge] %s\n", st.wHour, st.wMinute, st.wSecond, buf);
        fclose(f);
    }
}

#pragma pack(push, 8)
struct CS2Bridge {
    volatile LONG seq;
    LONG magic;            // 0x43325342
    LONG version;          // 1
    LONG bhop;             // 1 = 自动连跳
    LONG aimActive;
    float aimYaw, aimPitch;
    float forwardMove, sideMove;
    LONG dllAlive;
    LONG dllTicks;
    LONG dllFlags;
    LONG reserved[4];      // [0]=autostrafe [1]=rcs [2]=pattern [3]=scope
    LONG reqReload;        // 换弹请求(原来误用越界的 reserved[4], 会撞到 groundZ 的 float 位)
    LONG reqSubtick;       // 伪 subtick 注入开关(原来误用越界的 reserved[5], 会撞到 groundValid)
    // ---- 落地预测的地面高度(外部射线求, DLL 只用它算落地时刻) ----
    volatile float groundZ;
    volatile LONG  groundValid;
    volatile LONG  groundStamp;
    // ---- AntiAim / RageBot(外部面板写, DLL 读) ----
    volatile LONG aaEnabled;       // 反自瞄开关: 0=关 1=开
    volatile LONG aaMode;          // 0=Static 1=Jitter 2=Spin
    volatile float aaYawOffset;    // 基础偏航偏移(度)
    volatile LONG aaPitchMode;     // 0=Off 1=Down 2=Up
    volatile LONG rageBot;         // 自动射击(rage) 开关
    // ---- 第三人称 + 视图 FOV(外部面板写, DLL 应用) ----
    volatile LONG tpEnabled;       // 第三人称肩视角 0=关 1=开
    volatile float fovOverride;    // 视图 FOV 覆盖(0=关, 否则想要的 fov 值)
};
#pragma pack(pop)

static HANDLE g_hMap = NULL;
static CS2Bridge* g_pBridge = nullptr;
static DWORD64 g_clientBase = 0;
static DWORD64 g_dwLocalPlayerPawn = 0, g_m_fFlags = 0, g_dwForceJump = 0;
static DWORD64 g_dwLocalPlayerController = 0, g_dwCSGOInput = 0, g_dwViewAngles = 0, g_m_vecVelocity = 0, g_m_bIsScoped = 0;
static DWORD64 g_m_pGameSceneNode = 0, g_m_vecAbsOrigin = 0;   // 落地预测: pawn→sceneNode→absOrigin.z
// ---- bhop 落地预测补偿状态 ----
static float g_lastGroundZ = 0.0f;     // 最近一次在地面时的 z
static bool  g_haveGroundZ = false;
static float g_landWhen = -1.0f;       // 本 tick 预测的落地时刻(0..1 = tick 内比例), <0 = 本 tick 不落地
static DWORD64 g_m_pAimPunchServices = 0, g_m_vecCsViewPunchAngle = 0, g_m_iShotsFired = 0;   // 内部压枪
static volatile bool g_running = true;

// ---- usercmd hook ----
typedef bool(__fastcall* CreateMoveFn)(void* input, uint32_t split, char a3);
typedef void(__fastcall* GetUserCmdTickFn)(void* controller, int* tick);
typedef void*(__fastcall* GetCUserCmdArrayFn)(void* pUserCmd, int tick);
typedef void*(__fastcall* GetCUserCmdBySeqFn)(void* controller, uint32_t seq);
static CreateMoveFn       g_origCreateMove = nullptr;
typedef bool(__fastcall* CMI_Fn)(void*, int, void*);
static CMI_Fn g_origCMI = nullptr;
static GetUserCmdTickFn   g_GetCUserCmdTick = nullptr;
static GetCUserCmdArrayFn g_GetCUserCmdArray = nullptr;
static GetCUserCmdBySeqFn g_GetCUserCmdBySeq = nullptr;
static void**             g_pUserCmdBase = nullptr;
typedef void*(__fastcall* SubFn)(void*);
static SubFn g_fnCreateStep = nullptr;
typedef void*(__fastcall* AddFieldFn)(void*, void*);
static AddFieldFn g_fnAddToField = nullptr;
struct CSubStep { uint8_t pad0[16]; uint32_t hasBits; uint32_t cached; uint64_t button; uint8_t pressed; uint8_t pad1[3]; float when; };
struct RepField { void* arena; int cur; int total; void* rep; };
static CSubStep* g_subStep0 = nullptr; static CSubStep* g_subStep1 = nullptr;
static struct { uint64_t allocated; void* el[2]; } g_subRep = { 2, { nullptr, nullptr } };
static RepField g_subSaved = { 0,0,0,nullptr };
static bool g_subActive = false; static void* g_subBase = nullptr;
static DWORD64 g_curBase = 0;        // 本 tick 的 CBaseUserCmdPB (post 阶段要用)
static bool    g_curNewSeq = false;  // 本 tick 是新的 seq (AA 的 jitter/spin 只在换 seq 时转一次)
static DWORD64 g_curCmd = 0;         // 本 tick 的 CUserCmd (post 阶段诊断)
static float   g_patchWhen = -1.0f;  // 本 tick 要改写的 jump press step 的 when (<0 = 无)
static bool    g_jumpChg = false;     // 本 tick 是否是我们把 jump 从 0 按到 1 (post 阶段要保证 nChanged 带这一位)
static bool    g_jumpDown = false;    // 本 tick 我们写的 jump 终态
static bool    g_lastJumpWritten = false;  // 上一 tick 写入的 jump 终态(跨 tick 差分; SubtickFixup 回滚时复位)
static uint32_t g_tickNo = 0;         // 本 tick 序号(诊断)
static uint32_t g_predTick = 0;       // 最近一次预测落地的 tick 序号

// 引擎反汇编确认的 CSubtickMoveStep 布局(本构建, 0x4F8D00 工厂 + 0xB60E00 填充点):
//   vtable +0x00; arena +0x08; has_bits +0x10(u32); button +0x18(u64);
//   pressed +0x20(bool); when +0x24(float); 之后 +0x28/+0x2C/+0x30/+0x34 四个 float
static void SubtickInject(void* pBase, uint64_t button, float when) {
    if (!g_fnCreateStep || !g_fnAddToField || !pBase) return;
    __try {
        RepField* rf = (RepField*)((uint8_t*)pBase + 0x18);
        // 追加: RepeatedPtrField::AddAllocated 自己处理 cur<total 复用与扩容(cur!=0 也照加)
        void* el = g_fnCreateStep(rf->arena);  // 真 CSubtickMoveStep 工厂(0x38 字节对象)
        if (el) {
            *(uint32_t*)((uint8_t*)el + 0x10) |= 7;       // hasbits: button|pressed|when
            *(uint64_t*)((uint8_t*)el + 0x18) = button;   // button (u64)
            *(uint8_t*)((uint8_t*)el + 0x20) = 1;         // pressed (bool)
            *(float*)((uint8_t*)el + 0x24) = when;        // when (tick 内 0..1 的比例)
            g_fnAddToField((void*)((uint8_t*)pBase + 0x18), el);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// ---- 落地 subtick 修正(原 CreateMove 之后调用) ----
// 引擎本 tick 会按按钮状态变化自己生成 jump press step; 我们只把它生成的那条 step 的 when
// 改成预测落地时刻(全精度 float 0..1, 不截断), 保证:
//   ① usercmd 的按钮终态(按下)与 step 的 pressed 一致(服务器校验不再判为不一致而吞掉/修正)
//   ② step 列表按 when 升序
static inline uint64_t SubBtn(void* e) { return *(uint64_t*)((uint8_t*)e + 0x18); }
static inline bool SubPressed(void* e) { return *(uint8_t*)((uint8_t*)e + 0x20) != 0; }
static inline float SubWhen(void* e) { return *(float*)((uint8_t*)e + 0x24); }
static inline void SubSetWhen(void* e, float w) { *(float*)((uint8_t*)e + 0x24) = w; }

// 引擎在 orig CreateMove 里用自己算的按钮状态覆盖 cmd/proto: 日志见过 nv=2 / pnv=2 / pchg=0
// (我们按下跳, 但"变化位"被清 0)。服务器侧 subtick 校验要求 step 的 button 与 nChanged 一致,
// 否则把这条 step 判非法吞掉 → 所以在 post 阶段(写完/改完 jump step 之后)把 nValue/nChanged/
// hasbits 强补一致, 保证发出去的 usercmd = "跳在 when 那一刻从 0→1"。
static void SubForceJumpState(DWORD64 pBase, DWORD64 pCmd) {
    __try {
        const uint64_t bit = 2ULL;
        if (pCmd) *(uint64_t*)((uint8_t*)pCmd + 0x60) |= bit;
        if (pBase) {
            uint64_t pb = *(uint64_t*)((uint8_t*)pBase + 0x38);
            if (pb > 0x10000) {
                uint8_t* p = (uint8_t*)pb;
                *(uint32_t*)(p + 0x10) |= 3;
                *(uint64_t*)(p + 0x18) |= bit;
                *(uint64_t*)(p + 0x20) |= bit;
            }
        }
        // (已撤) 输入层写入 CCSGOInput+0x250/+0x258: 会覆盖玩家真实按键状态, 用户禁止。
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// 回滚: 本 tick 没有可用候选 when → 不起跳, 清掉本 tick 写进去的 jump 位(不留下悬空 step)
static void SubReleaseJump(DWORD64 pBase, DWORD64 pCmd) {
    __try {
        const uint64_t bit = 2ULL;
        if (pCmd) *(uint64_t*)((uint8_t*)pCmd + 0x60) &= ~bit;
        if (pBase) {
            uint64_t pb = *(uint64_t*)((uint8_t*)pBase + 0x38);
            if (pb > 0x10000) {
                uint8_t* p = (uint8_t*)pb;
                *(uint64_t*)(p + 0x18) &= ~bit;
                *(uint64_t*)(p + 0x20) &= ~bit;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static void SubtickFixup(void* pBase) {
    if (!pBase || g_patchWhen < 0.0f) return;
    __try {
        RepField* rf = (RepField*)((uint8_t*)pBase + 0x18);
        void** els = (rf->rep && rf->cur > 0) ? (void**)((uint8_t*)rf->rep + 8) : NULL;
        int found = -1;
        for (int i = 0; i < rf->cur && els; i++) {
            void* e = els[i];
            if (!e) continue;
            if ((SubBtn(e) & 2ULL) && SubPressed(e)) found = i;
        }
        // ---- neverlose 式候选 when 枚举 ----
        // 引擎的 when 量化在 1/64 网格(手动空格实测: 0.8125=52/64, 0.3750=24/64)。
        // 从 ceil(预测落地*64)/64 起在 1/64 网格上枚举, 取第一个 >= 预测落地时刻的网格值。
        // 找不到(预测落地落在 tick 最后 1/64 内) → 本 tick 不起跳, 回滚释放跳跃位。
        int k = (int)ceilf(g_patchWhen * 64.0f);
        float w = -1.0f;
        for (int i = (k < 0 ? 0 : k); i < 64; i++) {
            float c = (float)i / 64.0f;
            if (c + 1e-5f >= g_patchWhen) { w = c; break; }
        }
        if (w < 0.0f) {
            SubReleaseJump((DWORD64)pBase, g_curCmd);
            g_jumpChg = false; g_jumpDown = false; g_lastJumpWritten = false;
            static DWORD lastRbLog = 0;
            if (GetTickCount() - lastRbLog > 400) {
                lastRbLog = GetTickCount();
                DllLog("bhop none when=%.5f → released", g_patchWhen);
            }
            return;
        }
        if (found >= 0) SubSetWhen(els[found], w);
        else            SubtickInject(pBase, 2ULL, w);
        if (g_jumpChg && g_jumpDown) SubForceJumpState((DWORD64)pBase, g_curCmd);

        rf = (RepField*)((uint8_t*)pBase + 0x18);       // 可能已扩容, 重读
        void** e2 = (rf->rep && rf->cur > 0) ? (void**)((uint8_t*)rf->rep + 8) : NULL;
        for (int i = 1; e2 && i < rf->cur; i++) {        // 按 when 插入排序(换指针)
            void* key = e2[i];
            float kw = SubWhen(key);
            int j = i - 1;
            while (j >= 0 && SubWhen(e2[j]) > kw) { e2[j + 1] = e2[j]; j--; }
            e2[j + 1] = key;
        }
        uint64_t pbLog = *(uint64_t*)((uint8_t*)pBase + 0x38);
        uint64_t pchg = (pbLog > 0x10000) ? *(uint64_t*)(pbLog + 0x20) : 0;
        static DWORD lastFixLog = 0;
        if (GetTickCount() - lastFixLog > 400) {
            lastFixLog = GetTickCount();
            char buf[220]; int off = 0; buf[0] = 0;
            int n = rf->cur; if (n > 5) n = 5;
            for (int i = 0; i < n && e2; i++) {
                void* e = e2[i];
                if (!e) continue;
                off += snprintf(buf + off, sizeof(buf) - off, " [%d]b=%llX p=%d w=%.4f", i,
                                (unsigned long long)SubBtn(e), (int)SubPressed(e), SubWhen(e));
                if (off >= (int)sizeof(buf) - 48) break;
            }
            DllLog("subfix T=%u cur=%d found=%d when=%.5f pchg=%llX |%s", g_tickNo, rf->cur, found, g_patchWhen,
                   (unsigned long long)pchg, buf);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// 诊断: 原 CreateMove 之后打印本 tick 实际要发出去的 usercmd 状态
// (cmd nValue / proto nValue+nChanged / subtick 列表), 用来核对引擎是否真把我们写的按钮位保留下来。
static void SubtickDump(void* pBase, void* pCmd) {
    if (!pBase) return;
    __try {
        RepField* rf = (RepField*)((uint8_t*)pBase + 0x18);
        uint64_t nv = pCmd ? *(uint64_t*)((uint8_t*)pCmd + 0x60) : 0;
        uint64_t pv = 0, pc = 0;
        uint64_t pb = *(uint64_t*)((uint8_t*)pBase + 0x38);
        if (pb > 0x10000) { pv = *(uint64_t*)(pb + 0x18); pc = *(uint64_t*)(pb + 0x20); }
        char buf[260]; int off = 0; buf[0] = 0;
        int n = rf->cur; if (n > 6) n = 6;
        void** els = (rf->rep && rf->cur > 0) ? (void**)((uint8_t*)rf->rep + 8) : NULL;
        for (int i = 0; i < n && els; i++) {
            void* e = els[i];
            if (!e) continue;
            off += snprintf(buf + off, sizeof(buf) - off, " [%d]b=%llX p=%d w=%.4f", i,
                            (unsigned long long)SubBtn(e), (int)SubPressed(e), SubWhen(e));
            if (off >= (int)sizeof(buf) - 56) break;
        }
        DllLog("subdump T=%u cur=%d nv=%llX pnv=%llX pchg=%llX |%s", g_tickNo, rf->cur,
               (unsigned long long)nv, (unsigned long long)pv, (unsigned long long)pc, buf);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// 诊断: 原 CreateMove 之后扫 usercmd 视角字段(antiaim 要用)。
// 引擎在 orig CreateMove 里才把视角写进 usercmd → 必须在 post 阶段扫(g_curBase/g_curCmd)。
static void ScanViewAngles() {
    if (!g_curBase || !g_curCmd) return;
    static DWORD last = 0;
    if (GetTickCount() - last < 1500) return;
    last = GetTickCount();
    float va[3] = {0,0,0};
    __try { if (g_dwViewAngles) memcpy(va, (void*)(g_clientBase + g_dwViewAngles), 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    char b2[1400]; int o2 = snprintf(b2, sizeof(b2), "va %.2f %.2f %.2f |", va[0], va[1], va[2]);
    uint8_t* B = (uint8_t*)g_curBase; uint8_t* C = (uint8_t*)g_curCmd;
    float ap = fabsf(va[0]), ay = fabsf(va[1]);
    auto hit = [&](float f) {
        float a = fabsf(f);
        return fabsf(a - ap) < 1.5f || fabsf(a - ay) < 1.5f || fabsf(a - (360.0f - ay)) < 1.5f;
    };
    __try {
        for (int off = 0; off < 0x400 && o2 < (int)sizeof(b2) - 64; off += 4) {
            float f0 = *(float*)(B + off), f1 = *(float*)(B + off + 4);
            if (hit(f0) || hit(f1))
                o2 += snprintf(b2 + o2, sizeof(b2) - o2, " b%X=%.2f/%.2f", off, f0, f1);
        }
        for (int off = 0; off < 0x400 && o2 < (int)sizeof(b2) - 64; off += 8) {
            uint64_t q = *(uint64_t*)(B + off);
            if (q > 0x10000 && q < 0x7FFFFFFFFFFF) {
                __try {
                    for (int k = 0; k < 0x40 && o2 < (int)sizeof(b2) - 64; k += 4) {
                        float f = *(float*)(q + k);
                        if (hit(f)) o2 += snprintf(b2 + o2, sizeof(b2) - o2, " Bp%X+%X=%.2f", off, k, f);
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
        }
        for (int off = 0; off < 0x400 && o2 < (int)sizeof(b2) - 64; off += 4) {
            float f0 = *(float*)(C + off), f1 = *(float*)(C + off + 4);
            if (hit(f0) || hit(f1))
                o2 += snprintf(b2 + o2, sizeof(b2) - o2, " c%X=%.2f/%.2f", off, f0, f1);
        }
        for (int off = 0; off < 0x400 && o2 < (int)sizeof(b2) - 64; off += 8) {
            uint64_t q = *(uint64_t*)(C + off);
            if (q > 0x10000 && q < 0x7FFFFFFFFFFF) {
                __try {
                    for (int k = 0; k < 0x40 && o2 < (int)sizeof(b2) - 64; k += 4) {
                        float f = *(float*)(q + k);
                        if (hit(f)) o2 += snprintf(b2 + o2, sizeof(b2) - o2, " Cp%X+%X=%.2f", off, k, f);
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    DllLog("baa %s", b2);
}


static bool SafeRead64(DWORD64 addr, DWORD64& out);
static bool SafeRead32(DWORD64 addr, int& out);

static uint8_t* FindSig(uint8_t* base, size_t size, const char* sig) {
    std::vector<int> pat; std::vector<bool> wild;
    const char* p = sig;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (p[0] == '?') { pat.push_back(0); wild.push_back(true); p += 2; }
        else { char tmp[3] = { p[0], p[1], 0 }; pat.push_back((int)strtol(tmp, nullptr, 16)); wild.push_back(false); p += 2; }
    }
    size_t n = pat.size();
    for (size_t i = 0; i + n <= size; i++) {
        bool ok = true;
        for (size_t j = 0; j < n; j++) if (!wild[j] && base[i + j] != pat[j]) { ok = false; break; }
        if (ok) return base + i;
    }
    return nullptr;
}

static bool __fastcall Hook_CreateMove(void* input, uint32_t split, char a3);
static bool __fastcall Hook_CMI(void* input, int slot, void* cmd);

static void InitCreateMoveHook() {
    HMODULE cl = GetModuleHandleA("client.dll");
    if (!cl) return;
    auto* dos = (IMAGE_DOS_HEADER*)cl;
    auto* nt = (IMAGE_NT_HEADERS*)((uint8_t*)cl + dos->e_lfanew);
    size_t sz = nt->OptionalHeader.SizeOfImage;
    uint8_t* base = (uint8_t*)cl;

    g_GetCUserCmdTick = (GetUserCmdTickFn)FindSig(base, sz, "48 83 EC ? 4C 8B 0D ? ? ? ? 4C 8B DA");
    g_GetCUserCmdArray = (GetCUserCmdArrayFn)FindSig(base, sz, "48 89 4C 24 ? 41 56 41 57");
    g_GetCUserCmdBySeq = (GetCUserCmdBySeqFn)FindSig(base, sz, "40 53 48 83 EC ? 8B DA E8 ? ? ? ? 4C 8B C0");
    uint8_t* g = FindSig(base, sz, "48 8B 0D ? ? ? ? E8 ? ? ? ? 48 8B CF 4C 8B F8");
    if (g) {
        int32_t disp = *(int32_t*)(g + 3);
        void** tgt = (void**)(g + 7 + disp);
        g_pUserCmdBase = *(void***)tgt;
    }
    // 真 CSubtickMoveStep 填充点(反汇编 0xB60E00 附近, 签名在 client.dll 唯一):
    //   48 8B C8            mov rcx,rax
    //   8B 51 10            mov edx,[rcx+0x10]
    //   F3 0F 10 47 F0      movss xmm0,[rdi-0x10]
    //   83 CA 04            or edx,4            ; hasbit when
    //   89 51 10            mov [rcx+0x10],edx
    //   F3 0F 11 41 24      movss [rcx+0x24],xmm0
    //   48 8B 47 F8         mov rax,[rdi-8]
    uint8_t* sub = FindSig(base, sz, "48 8B C8 8B 51 10 F3 0F 10 47 F0 83 CA 04 89 51 10 F3 0F 11 41 24 48 8B 47 F8");
    if (sub && sub >= base + 16 && sub[-5] == 0xE8 && sub[-16] == 0xE8) {
        uint8_t* ca = sub - 5;   // call add (RepeatedPtrField<CSubtickMoveStep>::AddAllocated)
        g_fnAddToField = (AddFieldFn)(ca + 5 + *(int32_t*)(ca + 1));
        uint8_t* cc = sub - 16;  // call create (真 CSubtickMoveStep 工厂, 0x38 字节)
        g_fnCreateStep = (SubFn)(cc + 5 + *(int32_t*)(cc + 1));
    }
    DllLog("subtick fns: create=%p add=%p", g_fnCreateStep, g_fnAddToField);
    if (g_dwCSGOInput) {
        void* obj = (void*)(g_clientBase + g_dwCSGOInput);
        void** vt = *(void***)obj;
        if (vt) {
            g_origCreateMove = (CreateMoveFn)vt[5];
            DWORD old = 0;
            if (VirtualProtect(&vt[5], sizeof(void*), PAGE_READWRITE, &old)) {
                vt[5] = (void*)&Hook_CreateMove;
                VirtualProtect(&vt[5], sizeof(void*), old, &old);
            }
        }
    }
        // vtable[22] hook 已停用: 这版第 22 项不是 inner CreateMove, 挂上去会闪退
    DllLog("hook: tick=%p arr=%p seq=%p base=%p cm=%p", g_GetCUserCmdTick, g_GetCUserCmdArray,
           g_GetCUserCmdBySeq, g_pUserCmdBase, g_origCreateMove);
}

// ---- AntiAim: 读桥上 AA 配置, 把 usercmd 里 sent 的视角写偏(不改全局 dwViewAngles, 本地视角不动) ----
static void ApplyAntiAim(uint8_t* base) {
    if (!g_pBridge || !base || !g_pBridge->aaEnabled) return;
    // 实测(baa 探针): baa va 11.54 15.74 | Bp40+18=11.54 Bp40+1C=15.74
    //   usercmd base+0x40 = 指向 CMsgQAngle 对象, 目标 +0x18 = pitch, +0x1C = yaw。
    // 必须在 orig CreateMove 之后调用(引擎在 orig 里才把视角写进 usercmd)。
    uint8_t* vo = nullptr;
    __try { vo = *(uint8_t**)(base + 0x40); } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (!vo || (uintptr_t)vo < 0x10000) return;
    static DWORD lastAaLog = 0;
    __try {
        float* ap = (float*)(vo + 0x18);
        float basePitch = ap[0], baseYaw = ap[1];
        if (!(fabsf(baseYaw) <= 360.0f) || !(fabsf(basePitch) <= 90.5f)) return;   // 非法值不写
        float add = g_pBridge->aaYawOffset;
        static int jitPhase = 0;
        static float spin = 0.0f;
        LONG mode = g_pBridge->aaMode;
        if (g_curNewSeq) {   // 每 tick 只转一次(CreateMove 一 tick 会被调多次, 之前每次调都 +45° → 乱转)
            if (mode == 1) jitPhase++;
            else if (mode == 2) { spin += 45.0f; if (spin >= 360.0f) spin -= 360.0f; }
        }
        if (mode == 1) add += (jitPhase & 1) ? 180.0f : -180.0f;             // Jitter: ±180 交替
        else if (mode == 2) add += spin;                                      // Spin: 每 tick +45°
        ap[1] = baseYaw + add;
        LONG pm = g_pBridge->aaPitchMode;
        if (pm == 1) ap[0] = 89.0f;        // Down
        else if (pm == 2) ap[0] = -89.0f;  // Up
        // 移动方向补偿(move fix): usercmd 视角被改了 add 度 → 把 base+0x58/0x5C 的 forward/side
        // 反向转 -add, 让服务器算出的 wishdir 仍与玩家按键方向一致(边按方向走边转头)。
        float f0 = 0.0f, s0 = 0.0f;
        {
            float* fm = (float*)(base + 0x58);
            float* sm = (float*)(base + 0x5C);
            f0 = *fm; s0 = *sm;
            if (f0 != 0.0f || s0 != 0.0f) {
                float rad = add * 0.0174532925f;
                float cs = cosf(rad), sn = sinf(rad);
                *fm = f0 * cs + s0 * sn;
                *sm = -f0 * sn + s0 * cs;
            }
        }
        if (GetTickCount() - lastAaLog > 1000) {
            lastAaLog = GetTickCount();
            DllLog("aa write obj=%p p/y %.1f/%.1f -> %.1f/%.1f mode=%ld off=%.1f fwd %.2f/%.2f -> %.2f/%.2f",
                   vo, basePitch, baseYaw, ap[0], ap[1], mode, g_pBridge->aaYawOffset,
                   f0, s0, *(float*)(base + 0x58), *(float*)(base + 0x5C));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// ---- 第三人称 + 视图 FOV(外部面板写桥, DLL 每 tick 应用) ----
// 第三人称: 直接调 client.dll 里 thirdperson 命令的 handler (base+0xB5E960):
//   它就是控制台敲 thirdperson 执行的那段: iface->slot(=0 本地) → 设置相机对象(r8=*[base+0x237210]:
//   +0x229 标志=1, +0x230/+0x234 存视角, +0x238=30.0f, +0x6A8=0) → 本地玩家实体 vtable+0x9D8(ent, 1)。
//   (之前只写 base+0x255A698[slot] 是 thirdpersonshoulder 的开关字节, 不是三视主开关 → 没效果。)
//   slot 由 [base+0x255A0D0] 接口的 vtable+0x310(&out) 给出(和引擎命令里一模一样)。
// 关闭: 复刻 handler 尾部, 把 vtable+0x9D8 的参数换成 false, 并清 +0x229 标志。
// FOV: 本地 pawn→m_pCameraServices(4904)→m_iFOV(664)/m_iFOVStart(668)。
static LONG g_tpLast = -1;
static DWORD g_tpLogTick = 0;
static void ApplyViewHacks() {
    if (!g_pBridge) return;
    LONG tp = g_pBridge->tpEnabled ? 1 : 0;
    if (tp == 1) {
        // neverlose 式 (nl_view): 直接写相机对象的字段, 不每 tick 调 handler。
        //   229=1 (第三人称开), 238=距离(30.0), 6A8=0 (清过渡)
        //   handler 只在刚打开时调一次(它负责 230/234 取视角 + 本地玩家 vtable+0x9D8(ent,1))。
        DWORD64 iface = 0;
        if (SafeRead64(g_clientBase + 0x255A0D0, iface) && iface > 0x10000) {
            int slot = -1;
            bool vtOk = false;
            __try {
                void** vt = *(void***)iface;
                ((void(__fastcall*)(void*, int*))vt[0x310 / 8])((void*)iface, &slot);
                vtOk = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                DWORD now = GetTickCount();
                if (now - g_tpLogTick > 1000) { g_tpLogTick = now; DllLog("tp exc A vtcall iface=0x%llX", iface); }
            }
            if (vtOk && slot == 0) {
                DWORD64 mgr = 0;
                if (SafeRead64(g_clientBase + 0x237210, mgr) && mgr > 0x10000) {
                    if (g_tpLast != 1) {
                        __try { ((void (*)(void))(g_clientBase + 0xB5E960))(); }
                        __except (EXCEPTION_EXECUTE_HANDLER) {
                            DWORD now = GetTickCount();
                            if (now - g_tpLogTick > 1000) { g_tpLogTick = now; DllLog("tp exc B handler"); }
                        }
                    }
                    bool wrote = false;
                    __try {
                        *(uint8_t*)(mgr + 0x229) = 1;
                        *(float*)(mgr + 0x238) = 30.0f;
                        *(uint32_t*)(mgr + 0x6A8) = 0;
                        wrote = true;
                    } __except (EXCEPTION_EXECUTE_HANDLER) {
                        DWORD now = GetTickCount();
                        if (now - g_tpLogTick > 1000) { g_tpLogTick = now; DllLog("tp exc C write mgr=0x%llX", mgr); }
                    }
                    if (wrote) {
                        DWORD now = GetTickCount();
                        if (now - g_tpLogTick > 1000) {
                            g_tpLogTick = now;
                            DllLog("tp fields 229=%d 238=%.1f 6a8=%d mgr=0x%llX", (int)*(uint8_t*)(mgr + 0x229),
                                   *(float*)(mgr + 0x238), (int)*(uint32_t*)(mgr + 0x6A8), mgr);
                        }
                    }
                } else {
                    DWORD now = GetTickCount();
                    if (now - g_tpLogTick > 1000) { g_tpLogTick = now; DllLog("tp mgr bad mgr=0x%llX", mgr); }
                }
            } else if (vtOk) {
                DWORD now = GetTickCount();
                if (now - g_tpLogTick > 1000) { g_tpLogTick = now; DllLog("tp slot=%d (skip)", slot); }
            }
        } else {
            DWORD now = GetTickCount();
            if (now - g_tpLogTick > 1000) { g_tpLogTick = now; DllLog("tp iface bad iface=0x%llX", iface); }
        }
    } else if (g_tpLast == 1) {
        // 关: 引擎 OFF 函数 0xB5E150(mgr, slot) 把 camera mode 置 1/2, 再清 +0x229 标志
        DWORD64 iface = 0;
        if (SafeRead64(g_clientBase + 0x255A0D0, iface) && iface > 0x10000) {
            __try {
                int slot = -1;
                void** vt = *(void***)iface;
                ((void(__fastcall*)(void*, int*))vt[0x310 / 8])((void*)iface, &slot);
                if (slot == 0) {
                    DWORD64 mgr = 0;
                    if (SafeRead64(g_clientBase + 0x237210, mgr) && mgr > 0x10000) {
                        typedef void (*OffFn)(void*, int);
                        ((OffFn)(g_clientBase + 0xB5E150))((void*)mgr, slot);
                        *(uint8_t*)(mgr + 0x229) = 0;
                    }
                }
                DllLog("tp OFF (0xB5E150)");
            } __except (EXCEPTION_EXECUTE_HANDLER) { DllLog("tp off exception"); }
        }
    }
    g_tpLast = tp;
    float fov = g_pBridge->fovOverride;
    if (fov > 1.0f && fov < 180.0f) {
        DWORD64 pawn = 0;
        if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, pawn) && pawn > 0x100000) {
            DWORD64 cs = 0;
            if (SafeRead64(pawn + 4904, cs) && cs > 0x100000) {
                int v = (int)(fov + 0.5f);
                __try { *(int*)(cs + 664) = v; *(int*)(cs + 668) = v; } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
        }
    }
}

// ---- bhop: 内部 usercmd 按键(post 阶段改 g_curCmd+0x60 / g_curBase+0x38 proto) ----
// (已撤) SendInput 空格脉冲: 会被判定成自动化输入。
// (已撤) 输入层保留的 g_bhopAutoStart/g_bhopKeyDown 状态同样不用了。
static bool g_bhopStarted = false;   // 用户按过一次空格后自动连跳
static bool g_bhopDown = false;      // 上一 tick 我们写进 usercmd 的跳键终态

static void ApplyUserCmd() {
    static DWORD lastUcLog = 0;
    static int st = 0;
    static DWORD64 ctrl = 0, arr = 0, cmd = 0, base = 0, lp = 0;
    static int tick = 0, flags = 0;
    static uint32_t seq = 0;
    static bool wasGround = false, landed = false;   // 落地沿检测(跨 bhop/移动两个块共用)
    st = 1; ctrl = arr = cmd = base = lp = 0; tick = 0; seq = 0; flags = 0;
    g_patchWhen = -1.0f; g_curBase = 0; g_curCmd = 0; g_jumpChg = false; g_jumpDown = false;
    g_curNewSeq = false;
    g_tickNo++;
    static int sgCalls = 0, sgSeqs = 0;
    sgCalls++;

    if (g_pBridge && g_GetCUserCmdTick && g_GetCUserCmdArray && g_GetCUserCmdBySeq && g_pUserCmdBase) {
        st = 2;
        if (SafeRead64(g_clientBase + g_dwLocalPlayerController, ctrl) && ctrl > 0x100000) {
            st = 3;
            g_GetCUserCmdTick((void*)ctrl, &tick);
            int t = tick - 1; if (tick == -1) t = -1;
            arr = (DWORD64)g_GetCUserCmdArray(g_pUserCmdBase, t);
            if (arr) {
                st = 4;
                seq = *(uint32_t*)(arr + 0x5910);
                cmd = (DWORD64)g_GetCUserCmdBySeq((void*)ctrl, seq);
                if (cmd) {
                    st = 5;
                    base = *(DWORD64*)(cmd + 0x40);
                    if (base) {
                        st = 6;
                        g_curBase = base;
                        g_curCmd = cmd;
                        uint64_t* nValue = (uint64_t*)(cmd + 0x60);
                        float* forwardMove = (float*)(base + 0x58);
                        float* sideMove = (float*)(base + 0x5C);
                        SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp);
                        if (lp > 0x100000) SafeRead32(lp + g_m_fFlags, flags);
                        bool onGround = (flags & 1) != 0;

                        // 同一个 seq 的 CreateMove 会被引擎调用多次(实测 g_tickNo:seq ≈ 3:1)。
                        // 所有按 tick 翻转/边沿判断的 static 状态必须按 seq 幂等, 否则同一 tick 内翻多次 →
                        // jump 边沿/落地沿随机 → bhop 跳不好。
                        static uint32_t lastSeqSeen = 0;
                        static bool sgNewSeq = false, sgLanded = false, sgWasGround = false;
                        sgNewSeq = (seq != lastSeqSeen);
                        g_curNewSeq = sgNewSeq;
                        if (sgNewSeq) {
                            lastSeqSeen = seq;
                            sgSeqs++;
                            sgLanded = onGround && !sgWasGround;
                            sgWasGround = onGround;
                        }
                        landed = sgLanded;   // 每 seq 一份, 给 bhop/autostrafe 共用
                        // (AA 改到 Hook_CreateMove 的 post 阶段: orig 里引擎才把视角写进 usercmd)

                        // ---- bhop 落地预测补偿: 空中用 z + 竖直速度 + 重力 800 预测落地时刻 ----
                        // 记录最近一次在地面时的 z(地面高度), 空中解 400t² - vz·t - dz = 0 得落地时间,
                        // 若落在本 tick 内 → g_landWhen = t / 0.015625(0..1, tick 内比例), 供伪 subtick 用。
                        g_landWhen = -1.0f;
                        static float dbgPz = 0, dbgVz = 0, dbgDz = 0;
                        float extGz = 0.0f; bool extGzOk = false;
                        {
                            float pz = 0.0f, vz = 0.0f;
                            bool havePz = false;
                            if (lp > 0x100000 && g_m_pGameSceneNode && g_m_vecAbsOrigin) {
                                DWORD64 pnode = 0;
                                if (SafeRead64(lp + g_m_pGameSceneNode, pnode) && pnode > 0x100000) {
                                    __try {
                                        pz = *(float*)(pnode + g_m_vecAbsOrigin + 8);
                                        havePz = true;
                                        if (g_m_vecVelocity) vz = *(float*)(lp + g_m_vecVelocity + 8);
                                    } __except (EXCEPTION_EXECUTE_HANDLER) { havePz = false; }
                                }
                            }
                            // 外部射线求出的"预测落点下方真实地面"优先(能覆盖斜板/台阶/箱子/门板);
                            // 没有或过期(>500ms)才回退到"上次站立高度"的平地假设
                            if (g_pBridge && g_pBridge->groundValid) {
                                DWORD age = GetTickCount() - (DWORD)g_pBridge->groundStamp;
                                if (age < 500) { extGz = g_pBridge->groundZ; extGzOk = true; }
                            }
                            if (onGround) {
                                if (havePz) { g_lastGroundZ = pz; g_haveGroundZ = true; }
                            } else if (havePz && (g_haveGroundZ || extGzOk) && vz < -1.0f) {
                                dbgPz = pz; dbgVz = vz;
                                float gRef = extGzOk ? extGz : g_lastGroundZ;
                                float dz = pz - gRef;          // 离地高度
                                dbgDz = dz;
                                if (dz > 0.0001f) {                     // 低于起跳面(掉崖)→无法预测, 交给落地沿兜底
                                    float disc = vz * vz + 1600.0f * dz;   // vz² + 2g·dz
                                    float tl = (vz + sqrtf(disc)) / 800.0f; // 落地剩余时间(s)
                                    tl += 0.0008f;                         // 略微偏晚一点, 保证落地后再按
                                    if (tl >= 0.0f && tl <= 0.015625f) {
                                        g_landWhen = tl / 0.015625f;
                                        if (g_landWhen > 0.999f) g_landWhen = 0.999f;
                                    }
                                }
                            }
                        }

                        // ---- 起跳/落地诊断: 每次落地打印 "touchdown T=.. airTicks=.. sincePred=.." ----
                        // 若 pred 那一 tick 的 subtick 起跳真的生效 → 下一 tick 在空中(airTicks≥1) 且
                        // 直到下一次落地 airTicks≈45(0.75s*64); 若没生效 → 下一 tick 立即 touchdown 且 airTicks=1。
                        if (g_landWhen >= 0.0f) g_predTick = g_tickNo;
                        {
                            static bool dbgWasGround = false; static int dbgAir = 0;
                            if (onGround) {
                                if (!dbgWasGround) DllLog("touchdown T=%u airTicks=%d sincePred=%d", g_tickNo, dbgAir,
                                                          (g_predTick ? (int)(g_tickNo - g_predTick) : -1));
                                dbgAir = 0;
                            } else dbgAir++;
                            dbgWasGround = onGround;
                        }

                        // 请求驱动的按键(不劫持用户输入, 全由外部自己调用):
                        //   reserved[3]=1 → 开镜: 读 m_bIsScoped, 未开镜才发一次 IN_ATTACK2(按下→下一 tick 松开), 已开镜不重复按
                        //   reqReload=1 → 换弹: 边沿按一次 IN_RELOAD(外部现在恒 0, 不自动换弹)
                        if (g_pBridge) {
                            const uint64_t A2 = (1ULL << 11);
                            const uint64_t RL = (1ULL << 13);
                            auto userHolding = [&](uint64_t bit) -> bool {
                                if (bit == A2) return (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
                                if (bit == RL) return (GetAsyncKeyState('R') & 0x8000) != 0;
                                if (bit == (1ULL << 1)) return (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
                                return false;
                            };
                            auto setBtn = [&](uint64_t bit, bool down) {
                                // 用户自己按着这个键 → 不抢: 松开时不清他的位(否则"开镜/换弹不听指挥")
                                if (!down && userHolding(bit)) return;
                                if (down) *nValue |= bit; else *nValue &= ~bit;
                                // (已撤) 输入层写入 CCSGOInput+0x250/+0x258: 会覆盖玩家真实按键状态, 用户禁止。
                                uint64_t pbb = *(uint64_t*)((uint8_t*)base + 0x38);
                                if (pbb > 0x10000) {
                                    uint8_t* p = (uint8_t*)pbb;
                                    *(uint32_t*)(p + 0x10) |= 3;
                                    if (down) *(uint64_t*)(p + 0x18) |= bit; else *(uint64_t*)(p + 0x18) &= ~bit;
                                    *(uint64_t*)(p + 0x20) |= bit;
                                }
                            };
                            static bool a2Down = false;   // 当前是否由我们按住 IN_ATTACK2(按住直到 m_bIsScoped=1)
                            static bool a2Suppress = false;   // 用户自己取消了开镜 → 本段需求内不再抢镜
                            static DWORD a2SuppressT = 0;
                            static bool wasScoped = false;
                            static bool rlDown = false;
                            DWORD nowT = GetTickCount();
                            bool wantA2 = g_pBridge->reserved[3] != 0;
                            bool scoped = true;       // 偏移缺失时视为已开镜, 避免乱按
                            if (g_m_bIsScoped) {
                                scoped = false;
                                DWORD64 lpS = 0;
                                if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lpS) && lpS > 0x100000) {
                                    __try { scoped = *(volatile uint8_t*)(lpS + g_m_bIsScoped) != 0; } __except (EXCEPTION_EXECUTE_HANDLER) {}
                                }
                            }
                            if (!wantA2) a2Suppress = false;
                            else if (wasScoped && !scoped && !a2Down) { a2Suppress = true; a2SuppressT = nowT; }   // 已开镜状态下变回未开镜 = 用户自己关了
                            if (a2Suppress && nowT - a2SuppressT > 1200) a2Suppress = false;   // 1.2s 后恢复自动开镜
                            wasScoped = scoped;
                            // 开镜: 按住 IN_ATTACK2 直到 m_bIsScoped=1 再松(单 tick 脉冲太短, 引擎采样不到)
                            if (wantA2 && !scoped && !a2Suppress) {
                                if (!a2Down) { setBtn(A2, true); a2Down = true; }
                            } else if (a2Down) {
                                setBtn(A2, false); a2Down = false;
                            }
                            bool wantRl = g_pBridge->reqReload != 0;
                            if (wantRl != rlDown) { setBtn(RL, wantRl); rlDown = wantRl; }
                            static int a2Logged = -1; static DWORD lastA2Log = 0;
                            if ((int)a2Down != a2Logged || (wantA2 && nowT - lastA2Log > 2000)) {
                                a2Logged = (int)a2Down; lastA2Log = nowT;
                                DllLog("a2 down=%d want=%d scoped=%d", (int)a2Down, (int)wantA2, (int)scoped);
                            }
                        }

                        // ---- bhop: 内部 usercmd 按键, 见 ApplyBhopPost(Hook_CreateMove post 阶段) ----
                        // (已撤) SendInput 空格脉冲: 被判自动化输入。
                        if (g_pBridge->reserved[0] && !g_pBridge->aimActive) {
                            // 移动也走输入层(和跳跃同一套路): IN_FORWARD=1<<3 IN_BACK=1<<4 IN_MOVELEFT=1<<9 IN_MOVERIGHT=1<<10
                            // 引擎会自己把按钮变成 forward/side + subtick。
                            // 落地那一 tick 不按移动键(zer0k: 落地瞬间带移动键会掉速, 破坏 bhop)。
                            DWORD64 lp2 = 0;
                            if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp2) && lp2 < 0x100000) lp2 = 0;
                            float vx = 0, vy = 0;
                            if (lp2 && g_m_vecVelocity) {
                                float v[3] = {0,0,0};
                                __try { memcpy(v, (void*)(lp2 + g_m_vecVelocity), 8); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                                vx = v[0]; vy = v[1];
                            }
                            float spd = sqrtf(vx * vx + vy * vy);
                            uint64_t bf = (1ULL << 3);
                            float rr = 0.0f;
                            // 落地 tick: 不按移动键(保速); 预测落地 tick 同样不按
                            if (landed || g_landWhen >= 0.0f) bf = 0;
                            else if (!onGround && spd > 30.0f) {
                                static bool side = false;
                                if (sgNewSeq) side = !side;
                                bf = side ? (1ULL << 10) : (1ULL << 9);
                                float velYaw = atan2f(vy, vx);
                                float off = asinf(fminf(8.0f / spd, 0.99f));   // dot 目标 15→8: 摆幅减半(250速 ±1.8°)
                                float tYaw = velYaw + (side ? off : -off);
                                if (g_dwViewAngles) {
                                    float ang[3] = {0,0,0};
                                    __try { memcpy(ang, (void*)(g_clientBase + g_dwViewAngles), 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                                    float tDeg = tYaw * 57.2957795f;
                                    float dy = tDeg - ang[1];
                                    while (dy > 180.0f) dy -= 360.0f;
                                    while (dy < -180.0f) dy += 360.0f;
                                    // 撞墙时速度方向突变 → 目标角反向/翻转: 本 tick 不写视角, 防疯狂旋转
                                    if (fabsf(dy) <= 60.0f) {
                                        if (dy > 6.0f) dy = 6.0f;
                                        if (dy < -6.0f) dy = -6.0f;
                                        ang[1] += dy;
                                        __try { memcpy((void*)(g_clientBase + g_dwViewAngles), ang, 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                                    }
                                }
                                rr = (side ? off : -off) * 57.2957795f;
                            }
                            uint64_t moveMask = (1ULL << 3) | (1ULL << 4) | (1ULL << 9) | (1ULL << 10);
                            // nChanged 只报"真翻了的位": 引擎自己生成的 tick 里 pchg 是单 bit(pchg=2 等),
                            // 我们之前每 tick |= 整个 moveMask, 结果 pchg=61A 恒挂着 → 服务器判不一致吞步。
                            static uint64_t lastBf = 0, sgChgBits = 0;
                            if (sgNewSeq) {
                                sgChgBits = (bf ^ lastBf) & moveMask;
                                lastBf = bf;
                            }
                            uint64_t chgBits = sgChgBits;
                            // CUserCmd 内联 nButtons.nValue 也同步(跳跃的 toggle 就是在这里生效的)
                            *nValue = (*nValue & ~moveMask) | bf;
                            {
                                uint64_t pb2 = *(uint64_t*)((uint8_t*)base + 0x38);
                                if (pb2 > 0x10000) {
                                    uint8_t* p2b = (uint8_t*)pb2;
                                    uint32_t* hb2 = (uint32_t*)(p2b + 0x10);
                                    uint64_t* val2 = (uint64_t*)(p2b + 0x18);
                                    uint64_t* chg2 = (uint64_t*)(p2b + 0x20);
                                    *hb2 |= 3;
                                    *val2 = (*val2 & ~moveMask) | bf;
                                    *chg2 = (*chg2 & ~moveMask) | chgBits;
                                }
                            }
                            // (已撤) 输入层写入 CCSGOInput+0x250/+0x258: 会覆盖玩家真实按键状态, 用户禁止。
                            static DWORD lastMv2 = 0;
                            if (GetTickCount() - lastMv2 > 2000) {
                                lastMv2 = GetTickCount();
                                DllLog("mvbtn spd=%.0f rr=%.0f bf=0x%llX", spd, rr, bf);
                            }
                        }
                        // forward/side 的 post 写入已废弃(实测无效); 移动改走输入层按钮
                    }
                }
            }
        }
    }

    if (GetTickCount() - lastUcLog > 2000) {
        lastUcLog = GetTickCount();
        DllLog("uc T=%u call=%d seqs=%d st=%d ctrl=%llX tick=%d arr=%llX seq=%u cmd=%llX base=%llX flags=%d fwd=%.0f side=%.0f",
               g_tickNo, sgCalls, sgSeqs, st, ctrl, tick, arr, seq, cmd, base, flags,
               base ? *(float*)(base + 0x58) : 0.0f, base ? *(float*)(base + 0x5C) : 0.0f);
        sgCalls = 0; sgSeqs = 0;
    }
}

static void* GetCurrentCmd(int* flagsOut) {
    if (!g_GetCUserCmdTick || !g_GetCUserCmdArray || !g_GetCUserCmdBySeq || !g_pUserCmdBase) return nullptr;
    DWORD64 ctrl = 0;
    if (!SafeRead64(g_clientBase + g_dwLocalPlayerController, ctrl) || ctrl < 0x100000) return nullptr;
    int tick = 0;
    g_GetCUserCmdTick((void*)ctrl, &tick);
    int t = tick - 1; if (tick == -1) t = -1;
    void* arr = g_GetCUserCmdArray(g_pUserCmdBase, t);
    if (!arr) return nullptr;
    uint32_t seq = *(uint32_t*)((uint8_t*)arr + 0x5910);
    void* cmd = g_GetCUserCmdBySeq((void*)ctrl, seq);
    if (!cmd) return nullptr;
    void* base = *(void**)((uint8_t*)cmd + 0x40);
    if (!base) return nullptr;
    if (flagsOut) {
        DWORD64 lp = 0;
        if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp) && lp > 0x100000) SafeRead32(lp + g_m_fFlags, *flagsOut);
    }
    return base;
}

// 原 CreateMove 之后写 forward/side(引擎已经用真实按键算完, 我们最后改 → 发给服务器的 usercmd 用我们的值)
static void ApplyMovePost() {
    if (!g_pBridge || !g_pBridge->reserved[0]) return;
    int flags = 0;
    void* base = GetCurrentCmd(&flags);
    if (!base) return;
    bool onGround = (flags & 1) != 0;

    DWORD64 lp = 0;
    if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp) && lp < 0x100000) lp = 0;
    float vx = 0, vy = 0;
    if (lp && g_m_vecVelocity) {
        float v[3] = {0,0,0};
        __try { memcpy(v, (void*)(lp + g_m_vecVelocity), 8); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        vx = v[0]; vy = v[1];
    }
    float spd = sqrtf(vx * vx + vy * vy);
    float* forwardMove = (float*)((uint8_t*)base + 0x58);
    float* sideMove = (float*)((uint8_t*)base + 0x5C);
    float preF = *forwardMove;   // 原函数刚算完的值(真实按键), 用来对照量纲和"引擎是否真在这里写"

    if (!onGround && spd > 30.0f) {
        float velYaw = atan2f(vy, vx);
        float theta = acosf(fminf(15.0f / spd, 0.99f));
        float sign = ((uint32_t)GetTickCount() & 1) ? 1.0f : -1.0f;   // 每 tick 换边
        float wishYaw = velYaw + sign * theta;
        float yaw = 0;
        if (g_dwViewAngles) {
            float ang[3] = {0,0,0};
            __try { memcpy(ang, (void*)(g_clientBase + g_dwViewAngles), 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            yaw = ang[1] * 0.017453292f;
        }
        float r = wishYaw - yaw;
        *forwardMove = cosf(r);
        *sideMove = -sinf(r);
    } else {
        // 起跳初期(低速)或地面: 沿视线自动前进
        *forwardMove = 1.0f;
        *sideMove = 0.0f;
    }

    static DWORD lastMv = 0;
    if (GetTickCount() - lastMv > 2000) {
        lastMv = GetTickCount();
        DllLog("mv spd=%.0f ong=%d preF=%.0f fwd=%.2f side=%.2f", spd, (int)onGround, preF, *forwardMove, *sideMove);
    }
}

// ---- bhop(内部): post 阶段直接改本 tick 发出去的 usercmd 按键 ----
// 地面 → 置 IN_JUMP(bit1), 空中 → 清 bit1; 跳键的 nChanged(proto +0x20) 同步写 bit1,
// 服务器会把"按下"当作 tick 起点的 jump press。用户自己按着空格时完全不动(引擎自己生成)。
static void ApplyBhopPost() {
    if (!g_pBridge) return;
    if (!g_pBridge->bhop) { g_bhopStarted = false; g_bhopDown = false; g_patchWhen = -1.0f; g_lastJumpWritten = false; return; }
    if (!g_curCmd || !g_curBase) return;

    uint64_t bit = 1ULL << 1;
    uint64_t* nValue = (uint64_t*)((uint8_t*)g_curCmd + 0x60);

    bool userSpace = (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
    if (userSpace) {
        // 用户自己按着空格 → 引擎自己生成 jump 输入(我不碰), 只同步状态
        g_bhopStarted = true;
        g_lastJumpWritten = (*nValue & bit) != 0;
        g_jumpChg = false; g_jumpDown = g_lastJumpWritten; g_patchWhen = -1.0f;
        return;
    }
    if (!g_bhopStarted) return;

    int flags = 0; DWORD64 lp = 0;
    if (!SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp) || lp < 0x100000) return;
    if (!SafeRead32(lp + g_m_fFlags, flags)) return;
    bool onG = (flags & 1) != 0;

    // neverlose 式落地预测: 预测落地落在本 tick 内时, 在 when=落地比例 处用 subtick 按下跳,
    // 落地瞬间立刻起跳(不经过一 tick 的地面摩擦)。之前只在落地后下一 tick 才按 → 速度一大一小。
    bool want = onG;
    float landWhen = -1.0f;
    if (g_landWhen >= 0.0f) { want = true; landWhen = g_landWhen; }
    g_patchWhen = landWhen;

    bool changed = (want != g_lastJumpWritten);
    g_lastJumpWritten = want;
    g_jumpChg = changed;
    g_jumpDown = want;

    // 同一个 seq 的 CreateMove 一 tick 会被引擎调多次, 每次 orig 都从输入层重建按钮 → 每次重写(幂等)。
    if (want) *nValue |= bit; else *nValue &= ~bit;
    uint64_t pb = *(uint64_t*)((uint8_t*)g_curBase + 0x38);
    if (pb > 0x10000) {
        uint8_t* p = (uint8_t*)pb;
        uint64_t* val = (uint64_t*)(p + 0x18);
        uint64_t* chg = (uint64_t*)(p + 0x20);
        *(uint32_t*)(p + 0x10) |= 3;
        if (want) *val |= bit; else *val &= ~bit;
        if (changed) *chg |= bit; else *chg &= ~bit;   // 只在真的变了才报变化位
    }
    g_bhopDown = want;
    static DWORD lastB = 0;
    if (GetTickCount() - lastB > 1000) {
        lastB = GetTickCount();
        DllLog("bhop int down=%d ong=%d landWhen=%.3f nval=0x%llX", (int)want, (int)onG, landWhen, *nValue);
    }
}

static bool __fastcall Hook_CMI(void* input, int slot, void* cmd) {
    if (cmd && g_pBridge && g_pBridge->bhop) {
        DWORD64 lp = 0; int flags = 0;
        if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp) && lp > 0x100000) SafeRead32(lp + g_m_fFlags, flags);
        bool onG = (flags & 1) != 0;
        uint64_t* nValue = (uint64_t*)((uint8_t*)cmd + 0x60);
        if (onG) *nValue |= (1ULL << 1); else *nValue &= ~(1ULL << 1);
        uint64_t base = *(uint64_t*)((uint8_t*)cmd + 0x40);
        if (base) {
            uint64_t pb = *(uint64_t*)(base + 0x38);
            if (pb > 0x10000) {
                uint8_t* p = (uint8_t*)pb;
                uint32_t* hb = (uint32_t*)(p + 0x10);
                uint64_t* val = (uint64_t*)(p + 0x18);
                uint64_t* chg = (uint64_t*)(p + 0x20);
                *hb |= 3;
                if (onG) *val |= (1ULL << 1); else *val &= ~(1ULL << 1);
                *chg |= (1ULL << 1);
            }
        }
        static DWORD lastL = 0;
        if (GetTickCount() - lastL > 3000) { lastL = GetTickCount(); DllLog("innerCM: cmd=%p ong=%d nval=0x%llX", cmd, (int)onG, *nValue); }
    }
    return g_origCMI(input, slot, cmd);
}
static void ApplyRcs();   // 前向声明

static bool __fastcall Hook_CreateMove(void* input, uint32_t split, char a3) {
    ApplyUserCmd();                       // 跳跃边沿 + 输入层移动按钮(都在原函数前, 引擎自己转成 subtick/forward)
    bool r = g_origCreateMove(input, split, a3);
    ScanViewAngles();                     // post 阶段扫 usercmd 视角字段偏移
    ApplyBhopPost();                      // 内部 bhop: post 阶段写本 tick 的 jump 键(不用 SendInput)
    // AntiAim(post): orig 把视角写进 usercmd 之后再改 sent 视角(base+0x40 → +0x18/+0x1C)
    // 闸门: 自瞄锁定/按着攻击/连跳空中时不写(与自动加速开关无关, 避免关加速才突然生效)
    if (g_pBridge && g_pBridge->aaEnabled && g_curBase && g_curCmd) {
        uint64_t nvAA = *(uint64_t*)((uint8_t*)g_curCmd + 0x60);
        int flAA = 0; DWORD64 lpAA = 0;
        if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lpAA) && lpAA > 0x100000) SafeRead32(lpAA + g_m_fFlags, flAA);
        bool onGAA = (flAA & 1) != 0;
        if (!g_pBridge->aimActive && !(nvAA & 1ULL) && !(g_pBridge->bhop && !onGAA))
            ApplyAntiAim((uint8_t*)g_curBase);
    }
    if (g_curNewSeq) ApplyViewHacks();    // 第三人称 + 视图 FOV(每 tick 一次, 面板开关在 external)
    if (g_curBase && g_patchWhen >= 0.0f)
        SubtickFixup((void*)g_curBase);   // bhop 落地预测: 在 when=预测落地比例 处注入/改写 jump press step
    if (g_pBridge && g_pBridge->reqSubtick && g_curBase) {
        static DWORD lastDumpT = 0;
        if (GetTickCount() - lastDumpT > 1500) {
            lastDumpT = GetTickCount();
            SubtickDump((void*)g_curBase, (void*)g_curCmd);
        }
        // 诊断: 引擎自己认到 jump 变化(用户手动按空格)的 tick → 看引擎是否生成 b=2 的 step
        if (g_patchWhen < 0.0f) {
            __try {
                uint64_t pb = *(uint64_t*)((uint8_t*)g_curBase + 0x38);
                if (pb > 0x10000) {
                    uint64_t pc = *(uint64_t*)(pb + 0x20);
                    if (pc & 2ULL) {
                        static DWORD lastJ = 0;
                        if (GetTickCount() - lastJ > 500) {
                            lastJ = GetTickCount();
                            SubtickDump((void*)g_curBase, (void*)g_curCmd);
                        }
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
    ApplyRcs();                           // 内部压枪: 每 tick 从视角减去 2×punch(在引擎算完弹道之后)
    return r;
}

// 内部压枪: bridge.reserved[1]=1 时, 每 tick 用本地 punch 把视角拉回
// 实测弹道表(自采 30 发): 从 config\recoil_pattern.ini 加载
static float g_patPitch[30] = {0};
static float g_patYaw[30] = {0};

static void LoadPattern() {
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%sconfig\\recoil_pattern.ini", g_dllDir);
    FILE* f = NULL;
    fopen_s(&f, path, "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int n = 0; float p = 0, y = 0;
        if (sscanf_s(line, "bullet%d=%f,%f", &n, &p, &y) == 3 && n >= 1 && n <= 30) {
            g_patPitch[n - 1] = p;
            g_patYaw[n - 1] = y;
        }
    }
    fclose(f);
    DllLog("pattern loaded: 30 shots");
}

// 内部压枪: bridge.reserved[1]=1 开启。
// reserved[2]=1 → 用自己采的弹道表(每发应用一次, 换弹重置);
// reserved[2]=0 → 用 punch×2(通用武器)。
static void ApplyRcs() {
    if (!g_pBridge || !g_pBridge->reserved[1]) return;
    DWORD64 lp = 0;
    if (!SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp) || lp < 0x100000) return;
    if (!g_m_iShotsFired) return;
    int shots = 0;
    if (!SafeRead32(lp + g_m_iShotsFired, shots)) return;   // pawn 失效(菜单/换图)时不再裸读崩溃
    static int lastShots = 0;
    float ang[3] = {0,0,0};
    __try { memcpy(ang, (void*)(g_clientBase + g_dwViewAngles), 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (g_pBridge->reserved[2]) {
        // 弹道表模式: 每发一次, 应用两发之间的增量
        if (shots <= 1) { lastShots = 0; return; }
        if (shots < lastShots) lastShots = 0;          // 换弹重置
        if (shots != lastShots) {
            int iNew = shots - 1, iOld = lastShots - 1;
            if (iNew >= 0 && iNew < 30 && iOld < 30) {
                ang[0] -= (g_patPitch[iNew] - (iOld >= 0 ? g_patPitch[iOld] : 0.0f));
                ang[1] -= (g_patYaw[iNew] - (iOld >= 0 ? g_patYaw[iOld] : 0.0f));
            }
            lastShots = shots;
        }
        __try { memcpy((void*)(g_clientBase + g_dwViewAngles), ang, 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return;
    }
    // punch 模式
    if (!g_m_pAimPunchServices || !g_m_vecCsViewPunchAngle) return;
    if (shots <= 1) return;
    DWORD64 ps = 0;
    if (!SafeRead64(lp + g_m_pAimPunchServices, ps) || ps < 0x100000) return;
    float pp = 0.0f, py = 0.0f;
    __try {
        pp = *(float*)(ps + g_m_vecCsViewPunchAngle);
        py = *(float*)(ps + g_m_vecCsViewPunchAngle + 4);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (pp == 0.0f && py == 0.0f) return;
    ang[0] -= pp * 2.0f;
    ang[1] -= py * 2.0f;
    __try { memcpy((void*)(g_clientBase + g_dwViewAngles), ang, 12); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static DWORD64 FindClassField(const char* content, const char* cls, const char* field) {
    if (!content) return 0;
    char k1[128]; sprintf_s(k1, "\"%s\":", cls);
    const char* p = strstr(content, k1);
    if (!p) return 0;
    char k2[128]; sprintf_s(k2, "\"%s\"", field);
    p = strstr(p, k2);
    if (!p) return 0;
    p = strchr(p, ':');
    if (!p) return 0;
    return strtoull(p + 1, NULL, 10);
}
static DWORD64 FindJsonOffset(const char* content, const char* key) {
    if (!content) return 0;
    char search[128];
    sprintf_s(search, "\"%s\"", key);
    const char* p = strstr(content, search);
    if (!p) return 0;
    p = strchr(p, ':');
    if (!p) return 0;
    return strtoull(p + 1, NULL, 10);
}

static char* ReadFileToBuffer(const char* path) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    DWORD size = GetFileSize(h, NULL);
    if (size == 0 || size == INVALID_FILE_SIZE) { CloseHandle(h); return NULL; }
    char* buf = (char*)malloc(size + 1);
    if (!buf) { CloseHandle(h); return NULL; }
    DWORD rd = 0;
    BOOL ok = ReadFile(h, buf, size, &rd, NULL);
    CloseHandle(h);
    if (!ok) { free(buf); return NULL; }
    buf[size] = '\0';
    return buf;
}

static void LoadOffsets() {
    char basep[MAX_PATH]; char tmp[MAX_PATH];
    _snprintf_s(basep, sizeof(basep), _TRUNCATE, "%soutput\\", g_dllDir);
    char* o = ReadFileToBuffer((_snprintf_s(tmp, sizeof(tmp), _TRUNCATE, "%soffsets.json", basep), tmp));
    char* c = ReadFileToBuffer((_snprintf_s(tmp, sizeof(tmp), _TRUNCATE, "%sclient_dll.json", basep), tmp));
    char* b = ReadFileToBuffer((_snprintf_s(tmp, sizeof(tmp), _TRUNCATE, "%sbuttons.json", basep), tmp));
    if (o) {
        g_dwLocalPlayerPawn = FindJsonOffset(o, "dwLocalPlayerPawn");
        g_dwLocalPlayerController = FindJsonOffset(o, "dwLocalPlayerController");
        g_dwCSGOInput = FindJsonOffset(o, "dwCSGOInput");
        g_dwViewAngles = FindJsonOffset(o, "dwViewAngles");
        free(o);
    }
    if (c) { g_m_fFlags = FindClassField(c, "C_BaseEntity", "m_fFlags"); g_m_vecVelocity = FindJsonOffset(c, "m_vecVelocity");
        g_m_bIsScoped = FindClassField(c, "C_CSPlayerPawn", "m_bIsScoped");
        g_m_pGameSceneNode = FindClassField(c, "C_BaseEntity", "m_pGameSceneNode");
        g_m_vecAbsOrigin = FindClassField(c, "CGameSceneNode", "m_vecAbsOrigin");
        g_m_pAimPunchServices = FindJsonOffset(c, "m_pAimPunchServices");
        g_m_vecCsViewPunchAngle = FindJsonOffset(c, "m_vecCsViewPunchAngle");
        g_m_iShotsFired = FindJsonOffset(c, "m_iShotsFired"); free(c); }
    if (b) { g_dwForceJump = FindJsonOffset(b, "jump"); free(b); }
}

static bool SafeRead64(DWORD64 addr, DWORD64& out) {
    __try { out = *(volatile DWORD64*)addr; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SafeRead32(DWORD64 addr, int& out) {
    __try { out = *(volatile int*)addr; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void RunBridge() {
    g_clientBase = (DWORD64)GetModuleHandleA("client.dll");
    LoadOffsets();
    LoadPattern();
    DllLog("start: client=0x%llX pawn=0x%llX flags=0x%llX jump=0x%llX",
           g_clientBase, g_dwLocalPlayerPawn, g_m_fFlags, g_dwForceJump);
    InitCreateMoveHook();

    g_hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                sizeof(CS2Bridge), L"Local\\CS2CheatBridge_v1");
    if (!g_hMap) { DllLog("CreateFileMapping failed err=%lu", GetLastError()); return; }
    g_pBridge = (CS2Bridge*)MapViewOfFile(g_hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CS2Bridge));
    if (!g_pBridge) { DllLog("MapViewOfFile failed err=%lu", GetLastError()); CloseHandle(g_hMap); g_hMap = NULL; return; }
    if (g_pBridge->magic != 0x43325342) {
        memset((void*)g_pBridge, 0, sizeof(CS2Bridge));
        g_pBridge->magic = 0x43325342;
        g_pBridge->version = 1;
    }
    g_pBridge->dllFlags = g_dwForceJump ? 1 : 0;
    DllLog("bridge ready");

    DWORD lastLog = GetTickCount();
    while (g_running) {
        bool bhop = g_pBridge->bhop != 0;
        bool onGround = false;
        if (bhop && g_clientBase && g_dwLocalPlayerPawn && g_m_fFlags) {
            DWORD64 lp = 0;
            if (SafeRead64(g_clientBase + g_dwLocalPlayerPawn, lp) && lp > 0x100000) {
                int flags = 0;
                if (SafeRead32(lp + g_m_fFlags, flags)) onGround = (flags & 1) != 0;
            }
        }
        // dwForceJump 全局写入已移除: 它在 1ms 线程里按 onGround 切 0x10001/0x100,
        // 与 ApplyUserCmd 的输入层跳跃位抢同一个按键 → 引擎采样到随机相位 → 乱跳。
        // 跳跃只走 ApplyUserCmd 的输入层/usercmd 一条路径。
        g_pBridge->dllAlive++;
        g_pBridge->dllTicks++;

        if (GetTickCount() - lastLog > 5000) {
            lastLog = GetTickCount();
            DllLog("bhop=%d onground=%d alive=%d", (int)bhop, (int)onGround, (int)g_pBridge->dllAlive);
        }
        Sleep(1);
    }
}

static DWORD WINAPI StartProc(LPVOID) { RunBridge(); return 0; }

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        InitDllDir(hModule);
        DisableThreadLibraryCalls(hModule);
        CreateThread(NULL, 0, StartProc, NULL, 0, NULL);
    }
    return TRUE;
}
