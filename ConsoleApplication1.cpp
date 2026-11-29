#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <objidl.h>    
#include <TlHelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <wchar.h>
#include <vector>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <string>
#include <atomic>
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")
using namespace Gdiplus;

static const char* kDumperDir = "C:\\Users\\Lenovo\\Desktop\\test1";
static const char* kOffsetsFile = "C:\\Users\\Lenovo\\Desktop\\test1\\output\\offsets.json";
static const char* kClientDllFile = "C:\\Users\\Lenovo\\Desktop\\test1\\output\\client_dll.json";

static DWORD64 g_dwEntityList = 0;
static DWORD64 g_dwLocalPlayerController = 0;
static DWORD64 g_dwViewMatrix = 0;
static DWORD64 g_m_iHealth = 0;
static DWORD64 g_m_iTeamNum = 0;
static DWORD64 g_m_pGameSceneNode = 0;
static DWORD64 g_m_vecAbsOrigin = 0;
static DWORD64 g_m_vOldOrigin = 0;
static DWORD64 g_m_hController = 0;
static DWORD64 g_m_iszPlayerName = 0;

struct Vec3 { float x, y, z; };
struct Box {
    int x, y, w, h, hp;
    bool is_team;
    char name[128];
};

struct EntityData {
    DWORD64 ent;
    int index;
    std::string name;
};

static HANDLE   g_hProcess = NULL;
static DWORD64  g_clientBase = 0;
static HWND     g_gameHwnd = NULL;
static int      g_screenWidth = 0, g_screenHeight = 0;

static std::vector<Box> g_boxList;
static CRITICAL_SECTION g_boxListLock;

static std::atomic<bool> g_isEspEnabled{ true };
static bool   g_isDragging = false;
static POINT  g_dragOrigin = { 0, 0 };
static POINT  g_windowOrigin = { 0, 0 };

static HWND   g_panelHwnd = NULL;
static float  g_switchAnim = 1.0f;
static float  g_switchTarget = 1.0f;

static const int  kHotkeyToggleEsp = 1;
static UINT g_hotkeyMods = 0;
static UINT g_hotkeyVk = VK_DELETE;
static bool g_isRebindingKey = false;
static wchar_t g_hotkeyText[64] = L"DEL";

constexpr int kPanelWidth = 260;
constexpr int kPanelHeight = 176;

static void UpdateHotkeyString() {
    if (g_isRebindingKey) {
        wcscpy_s(g_hotkeyText, L"...");
        return;
    }

    wchar_t temp[64] = { 0 };

    if (g_hotkeyMods & MOD_CONTROL) wcscat_s(temp, L"Ctrl+");
    if (g_hotkeyMods & MOD_ALT)     wcscat_s(temp, L"Alt+");
    if (g_hotkeyMods & MOD_SHIFT)   wcscat_s(temp, L"Shift+");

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
    else swprintf_s(temp, L"%s0x%02X", temp, g_hotkeyVk);

    wcscpy_s(g_hotkeyText, temp);
}

template <typename T>
T ReadMemory(DWORD64 addr) {
    T val = {};
    if (addr > 0x10000 && addr < 0x7FFFFFFFFFFF)
        ReadProcessMemory(g_hProcess, (LPCVOID)addr, &val, sizeof(T), NULL);
    return val;
}

// 极致宽容的校验：只要有可见字符，且不是连续乱码，就通过
bool IsValidName(const char* str) {
    if (!str || str[0] == '\0') return false;
    int len = (int)strlen(str);
    if (len < 1 || len > 64) return false;

    // 过滤掉连续 3 个以上的 0xCC 或 0xCD
    for (int i = 0; i < len - 2; ++i) {
        if ((unsigned char)str[i] == 0xCC && (unsigned char)str[i + 1] == 0xCC && (unsigned char)str[i + 2] == 0xCC) return false;
        if ((unsigned char)str[i] == 0xCD && (unsigned char)str[i + 1] == 0xCD && (unsigned char)str[i + 2] == 0xCD) return false;
    }

    // 过滤大部分不可见控制字符
    for (int i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)str[i];
        if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') return false;
    }

    return true;
}

bool SafeReadString(DWORD64 addr, char* out, int outSize) {
    if (!out || outSize <= 0) return false;
    out[0] = '\0';
    if (!g_hProcess || addr < 0x10000 || addr > 0x7FFFFFFFFFFF) return false;

    const int CHUNK = 16;
    int written = 0;

    for (int offset = 0; offset < outSize - 1; offset += CHUNK) {
        char buf[CHUNK] = { 0 };
        SIZE_T bytesRead = 0;
        if (!ReadProcessMemory(g_hProcess, (LPCVOID)(addr + offset), buf, CHUNK, &bytesRead) || bytesRead == 0) {
            break;
        }

        for (SIZE_T i = 0; i < bytesRead && written < outSize - 1; i++) {
            char c = buf[i];
            if (c == '\0') {
                out[written] = '\0';
                return written > 0;
            }
            if ((unsigned char)c >= 0x20 || (unsigned char)c >= 0x80) {
                out[written++] = c;
            }
        }
    }

    out[written] = '\0';
    return written > 0;
}

char* ReadFileToBuffer(const char* path) {
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return NULL;

    DWORD size = GetFileSize(hFile, NULL);
    if (size == 0 || size == INVALID_FILE_SIZE) { CloseHandle(hFile); return NULL; }

    char* buffer = (char*)malloc(size + 1);
    if (!buffer) { CloseHandle(hFile); return NULL; }

    DWORD bytesRead = 0;
    if (!ReadFile(hFile, buffer, size, &bytesRead, NULL)) {
        free(buffer); CloseHandle(hFile); return NULL;
    }
    buffer[size] = '\0';
    CloseHandle(hFile);
    return buffer;
}

DWORD64 FindJsonOffset(const char* content, const char* key) {
    if (!content) return 0;
    char searchKey[128];
    sprintf_s(searchKey, "\"%s\"", key);
    const char* pos = strstr(content, searchKey);
    if (!pos) return 0;
    pos = strchr(pos, ':');
    if (!pos) return 0;
    return strtoull(pos + 1, NULL, 10);
}

bool InitializeCheat() {
    printf("[Info] Running dumper...\n");
    SetCurrentDirectoryA(kDumperDir);
    system("cs2-dumper.exe > nul 2>&1");

    char* offsetData = ReadFileToBuffer(kOffsetsFile);
    char* clientData = ReadFileToBuffer(kClientDllFile);
    if (!offsetData || !clientData) {
        printf("[Error] JSON not found\n");
        free(offsetData); free(clientData);
        return false;
    }

    g_dwEntityList = FindJsonOffset(offsetData, "dwEntityList");
    g_dwLocalPlayerController = FindJsonOffset(offsetData, "dwLocalPlayerController");
    g_dwViewMatrix = FindJsonOffset(offsetData, "dwViewMatrix");
    g_m_iHealth = FindJsonOffset(clientData, "m_iHealth");
    g_m_iTeamNum = FindJsonOffset(clientData, "m_iTeamNum");
    g_m_pGameSceneNode = FindJsonOffset(clientData, "m_pGameSceneNode");
    g_m_vecAbsOrigin = FindJsonOffset(clientData, "m_vecAbsOrigin");
    g_m_vOldOrigin = FindJsonOffset(clientData, "m_vOldOrigin");

    g_m_hController = FindJsonOffset(clientData, "m_hController");
    if (!g_m_hController) g_m_hController = 0x10C0;

    g_m_iszPlayerName = FindJsonOffset(clientData, "m_iszPlayerName");
    if (!g_m_iszPlayerName) g_m_iszPlayerName = 0x610;

    free(offsetData); free(clientData);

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

    g_hProcess = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!g_hProcess) { printf("[Error] OpenProcess failed (need admin)\n"); return false; }

    HANDLE modSnap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    MODULEENTRY32W me = { sizeof(me) };
    if (Module32FirstW(modSnap, &me)) {
        do {
            if (wcscmp(me.szModule, L"client.dll") == 0) {
                g_clientBase = (DWORD64)me.modBaseAddr;
                break;
            }
        } while (Module32NextW(modSnap, &me));
    }
    CloseHandle(modSnap);
    if (!g_clientBase) { printf("[Error] client.dll not found\n"); return false; }

    g_gameHwnd = FindWindowA(NULL, "Counter-Strike 2");
    if (!g_gameHwnd) { printf("[Error] Game window not found (use borderless)\n"); return false; }

    RECT r; GetClientRect(g_gameHwnd, &r);
    g_screenWidth = r.right - r.left;
    g_screenHeight = r.bottom - r.top;
    return true;
}

bool WorldToScreen(const float m[16], Vec3 p, int& sx, int& sy) {
    float cx = p.x * m[0] + p.y * m[1] + p.z * m[2] + m[3];
    float cy = p.x * m[4] + p.y * m[5] + p.z * m[6] + m[7];
    float cw = p.x * m[12] + p.y * m[13] + p.z * m[14] + m[15];
    if (cw < 0.001f) return false;
    sx = (int)((g_screenWidth / 2.0f) * (cx / cw + 1.0f));
    sy = (int)((g_screenHeight / 2.0f) * (1.0f - cy / cw));
    return true;
}

void EspWorkerThread() {
    float matrix[16];
    static BYTE chunkBuf[0x78 * 512];

    std::vector<EntityData> cachedEntities;
    DWORD lastFullScan = 0;
    bool firstDiag = true;

    while (true) {
        if (!g_hProcess || !g_clientBase) { Sleep(1000); continue; }

        if (!g_isEspEnabled.load()) {
            std::vector<Box> empty;
            EnterCriticalSection(&g_boxListLock);
            g_boxList.swap(empty);
            LeaveCriticalSection(&g_boxListLock);
            Sleep(50);
            continue;
        }

        ReadProcessMemory(g_hProcess, (LPCVOID)(g_clientBase + g_dwViewMatrix), matrix, sizeof(matrix), NULL);

        DWORD64 ges = ReadMemory<DWORD64>(g_clientBase + g_dwEntityList);
        DWORD64 local = ReadMemory<DWORD64>(g_clientBase + g_dwLocalPlayerController);
        if (!ges || !local) { Sleep(100); continue; }

        DWORD64 elist = ReadMemory<DWORD64>(ges + 0x10);
        if (!elist) { Sleep(100); continue; }

        int myTeam = ReadMemory<int>(local + g_m_iTeamNum);

        DWORD now = GetTickCount();
        if (cachedEntities.empty() || now - lastFullScan > 500) {
            cachedEntities.clear();
            std::unordered_set<DWORD64> seen;

            for (int ci = 0; ci < 256; ci++) {
                DWORD64 chunk = ReadMemory<DWORD64>(elist + 0x8 * ci + 0x8);
                if (!chunk || chunk < 0x100000) continue;

                SIZE_T bytesRead = 0;
                BOOL ok = ReadProcessMemory(g_hProcess, (LPCVOID)chunk, chunkBuf, sizeof(chunkBuf), &bytesRead);
                int itemCount = ok ? (int)(bytesRead / 0x78) : 0;

                for (int item = 0; item < 512; item++) {
                    if (ci == 0 && item == 0) continue;
                    int entIndex = ci * 512 + item;

                    DWORD64 ent = 0;
                    if (item < itemCount) memcpy(&ent, chunkBuf + item * 0x78, 8);
                    else ent = ReadMemory<DWORD64>(chunk + 0x78 * item);

                    if (!ent || ent < 0x100000 || seen.count(ent)) continue;
                    seen.insert(ent);

                    int hp = ReadMemory<int>(ent + g_m_iHealth);
                    int team = ReadMemory<int>(ent + g_m_iTeamNum);
                    if (hp <= 0 || hp > 100 || (team != 2 && team != 3)) continue;

                    EntityData data;
                    data.ent = ent;
                    data.index = entIndex;
                    data.name = "BOT"; // 默认名字

                    DWORD64 ctrl = 0;

                    // 1. 尝试通过 m_hController 找
                    DWORD hController = ReadMemory<DWORD>(ent + g_m_hController);
                    if (hController > 0 && (hController & 0x7FFF) != 0x7FFF) {
                        int ctrlIndex = hController & 0x7FFF;
                        DWORD64 ctrlChunk = ReadMemory<DWORD64>(elist + 0x8 * (ctrlIndex >> 9) + 0x8);
                        if (ctrlChunk > 0x100000) {
                            ctrl = ReadMemory<DWORD64>(ctrlChunk + 0x78 * (ctrlIndex & 0x1FF));
                        }
                    }

                    // 2. 如果找不到，用 entIndex - 64
                    if (ctrl < 0x100000) {
                        int ctrlIndex = entIndex - 64;
                        if (ctrlIndex > 0 && ctrlIndex < 65536) {
                            DWORD64 ctrlChunk = ReadMemory<DWORD64>(elist + 0x8 * (ctrlIndex >> 9) + 0x8);
                            if (ctrlChunk > 0x100000) {
                                ctrl = ReadMemory<DWORD64>(ctrlChunk + 0x78 * (ctrlIndex & 0x1FF));
                            }
                        }
                    }

                    // 3. 读取名字
                    if (ctrl > 0x100000) {
                        char cName[128] = { 0 };
                        SafeReadString(ctrl + g_m_iszPlayerName, cName, sizeof(cName));
                        if (!IsValidName(cName)) {
                            DWORD64 namePtr = ReadMemory<DWORD64>(ctrl + g_m_iszPlayerName);
                            if (namePtr > 0x100000) {
                                memset(cName, 0, sizeof(cName));
                                SafeReadString(namePtr, cName, sizeof(cName));
                            }
                        }
                        if (IsValidName(cName)) {
                            data.name = cName;
                            if (firstDiag) printf("[Found] Idx=%d Name='%s'\n", entIndex, cName);
                        }
                    }

                    cachedEntities.push_back(data);
                }
            }

            if (firstDiag) {
                printf("[Diag] Entities with HP found: %zu\n", cachedEntities.size());
                firstDiag = false;
            }
            lastFullScan = now;
        }

        std::vector<Box> tmp;
        for (size_t k = 0; k < cachedEntities.size(); k++) {
            DWORD64 ent = cachedEntities[k].ent;
            int hp = ReadMemory<int>(ent + g_m_iHealth);
            int team = ReadMemory<int>(ent + g_m_iTeamNum);
            if (hp <= 0 || hp > 100 || (team != 2 && team != 3)) continue;

            DWORD64 node = ReadMemory<DWORD64>(ent + g_m_pGameSceneNode);
            if (!node) continue;

            Vec3 foot = ReadMemory<Vec3>(node + g_m_vecAbsOrigin);
            if (foot.x == 0 && g_m_vOldOrigin) foot = ReadMemory<Vec3>(ent + g_m_vOldOrigin);
            if (foot.x == 0) continue;

            Vec3 head = { foot.x, foot.y, foot.z + 72.0f };
            int fx, fy, hx, hy;
            if (!WorldToScreen(matrix, foot, fx, fy)) continue;
            if (!WorldToScreen(matrix, head, hx, hy)) continue;

            int h = fy - hy;
            if (h <= 4) continue;

            Box b;
            b.x = fx - h / 4; b.y = hy;
            b.w = h / 2;      b.h = h;
            b.hp = hp;        b.is_team = (team == myTeam);

            strncpy_s(b.name, sizeof(b.name), cachedEntities[k].name.c_str(), _TRUNCATE);

            tmp.push_back(b);
        }

        EnterCriticalSection(&g_boxListLock);
        g_boxList.swap(tmp);
        LeaveCriticalSection(&g_boxListLock);

        Sleep(16);
    }
}

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);

        HDC memDC = CreateCompatibleDC(hdc);
        HBITMAP memBmp = CreateCompatibleBitmap(hdc, g_screenWidth, g_screenHeight);
        HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

        RECT full = { 0, 0, g_screenWidth, g_screenHeight };
        HBRUSH bg = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(memDC, &full, bg);
        DeleteObject(bg);

        HPEN penG = CreatePen(PS_SOLID, 2, RGB(0, 255, 0));
        HPEN penB = CreatePen(PS_SOLID, 2, RGB(0, 150, 255));
        HBRUSH brushBg = CreateSolidBrush(RGB(0, 0, 0));
        HBRUSH brushHp = CreateSolidBrush(RGB(255, 0, 0));
        SelectObject(memDC, GetStockObject(NULL_BRUSH));

        HFONT nameFont = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
        HFONT oldFont = (HFONT)SelectObject(memDC, nameFont);
        SetBkMode(memDC, TRANSPARENT);

        EnterCriticalSection(&g_boxListLock);
        for (size_t i = 0; i < g_boxList.size(); i++) {
            Box& b = g_boxList[i];
            SelectObject(memDC, b.is_team ? penB : penG);
            Rectangle(memDC, b.x, b.y, b.x + b.w, b.y + b.h);

            RECT hr = { b.x - 6, b.y, b.x - 2, b.y + b.h };
            FillRect(memDC, &hr, brushBg);
            hr.top = b.y + (int)(b.h * (1.0f - b.hp / 100.0f));
            FillRect(memDC, &hr, brushHp);

            if (b.name[0] != '\0') {
                wchar_t wname[128] = { 0 };
                if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b.name, -1, wname, 128) == 0) {
                    MultiByteToWideChar(CP_ACP, 0, b.name, -1, wname, 128);
                }

                SetTextColor(memDC, b.is_team ? RGB(120, 190, 255) : RGB(255, 255, 255));
                RECT textRect = { b.x - 60, b.y - 22, b.x + b.w + 60, b.y - 2 };
                DrawTextW(memDC, wname, -1, &textRect, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            }
        }
        LeaveCriticalSection(&g_boxListLock);

        SelectObject(memDC, oldFont);
        DeleteObject(nameFont);

        BitBlt(hdc, 0, 0, g_screenWidth, g_screenHeight, memDC, 0, 0, SRCCOPY);

        SelectObject(memDC, oldBmp);
        DeleteObject(memBmp);
        DeleteDC(memDC);
        DeleteObject(penG); DeleteObject(penB);
        DeleteObject(brushBg); DeleteObject(brushHp);

        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}

static inline BYTE LerpChannel(BYTE a, BYTE b, float t) {
    int v = (int)(a + (b - a) * t);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (BYTE)v;
}

void RenderPanel(HWND hwnd) {
    if (!hwnd) return;

    HDC screenDC = GetDC(NULL);
    HDC memDC = CreateCompatibleDC(screenDC);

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
        Graphics g(memDC);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.Clear(Color(0, 0, 0, 0));

        GraphicsPath path;
        int r = 16;
        path.AddArc(0, 0, r * 2, r * 2, 180, 90);
        path.AddArc(kPanelWidth - r * 2, 0, r * 2, r * 2, 270, 90);
        path.AddArc(kPanelWidth - r * 2, kPanelHeight - r * 2, r * 2, r * 2, 0, 90);
        path.AddArc(0, kPanelHeight - r * 2, r * 2, r * 2, 90, 90);
        path.CloseFigure();

        LinearGradientBrush bg(Point(0, 0), Point(0, kPanelHeight), Color(255, 32, 32, 38), Color(255, 22, 22, 28));
        g.FillPath(&bg, &path);

        Pen border(Color(255, 60, 60, 70), 1);
        g.DrawPath(&border, &path);

        FontFamily ff(L"Segoe UI");

        Font title(&ff, 18.0f, FontStyleBold, UnitPixel);
        SolidBrush white(Color(255, 245, 245, 245));
        g.DrawString(L"CS2 ESP", -1, &title, PointF(20.0f, 14.0f), &white);

        Font closeF(&ff, 14.0f, FontStyleRegular, UnitPixel);
        SolidBrush gray(Color(255, 120, 120, 130));
        g.DrawString(L"\u00D7", -1, &closeF, PointF(kPanelWidth - 30.0f, 16.0f), &gray);

        Font sub(&ff, 10.0f, FontStyleRegular, UnitPixel);
        SolidBrush subC(Color(255, 110, 110, 120));
        g.DrawString(L"SINGLE-PLAYER", -1, &sub, PointF(20.0f, 42.0f), &subC);

        Pen line(Color(255, 60, 60, 70), 1);
        g.DrawLine(&line, 20, 62, kPanelWidth - 20, 62);

        Font label(&ff, 12.0f, FontStyleRegular, UnitPixel);
        SolidBrush labelC(Color(255, 210, 210, 215));
        g.DrawString(L"OVERLAY", -1, &label, PointF(20.0f, 80.0f), &labelC);

        int sw = 48, sh = 24;
        int sx = kPanelWidth - 20 - sw;
        int sy = 76;
        int sr = sh / 2;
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

        int kr = sh - 6;
        int travel = sw - kr - 6;
        int kx = sx + 3 + (int)(travel * t);

        SolidBrush shadow(Color(60, 0, 0, 0));
        g.FillEllipse(&shadow, kx + 1, sy + 3, kr, kr);

        SolidBrush knob(Color(255, 255, 255, 255));
        g.FillEllipse(&knob, kx, sy + 3, kr, kr);

        Font statusF(&ff, 11.0f, FontStyleBold, UnitPixel);
        wchar_t st[32];
        swprintf_s(st, L"%s", g_isEspEnabled.load() ? L"ACTIVE" : L"PAUSED");

        Color stc(255, LerpChannel(120, 220, t), LerpChannel(120, 130, t), LerpChannel(130, 255, t));
        SolidBrush stBrush(stc);
        g.DrawString(st, -1, &statusF, PointF(20.0f, 112.0f), &stBrush);

        Font hotkeyLabelFont(&ff, 12.0f, FontStyleRegular, UnitPixel);
        Font hint(&ff, 9.0f, FontStyleRegular, UnitPixel);

        g.DrawString(L"Hotkey:", -1, &hotkeyLabelFont, PointF(20.0f, 142.0f), &subC);

        int delX = 78, delY = 137, delH = 24, delW = 54;

        SolidBrush delBg(Color(255, 40, 40, 48));
        if (g_isRebindingKey) delBg.SetColor(Color(255, 80, 50, 90));
        Pen delPen(g_isRebindingKey ? Color(255, 200, 100, 255) : Color(255, 80, 80, 90), 1);

        g.FillRectangle(&delBg, delX, delY, delW, delH);
        g.DrawRectangle(&delPen, delX, delY, delW, delH);

        Font delFont(&ff, 11.0f, FontStyleBold, UnitPixel);
        SolidBrush delTextC(Color(255, 220, 220, 230));
        StringFormat sf;
        sf.SetAlignment(StringAlignmentCenter);
        sf.SetLineAlignment(StringAlignmentCenter);
        g.DrawString(g_hotkeyText, -1, &delFont, RectF((REAL)delX, (REAL)delY, (REAL)delW, (REAL)delH), &sf, &delTextC);

        g.DrawString(L"Drag to move", -1, &hint, PointF(145.0f, 144.0f), &subC);
    }

    POINT ptSrc = { 0, 0 };
    SIZE size = { kPanelWidth, kPanelHeight };
    POINT ptDst;
    RECT wr;
    GetWindowRect(hwnd, &wr);
    ptDst.x = wr.left;
    ptDst.y = wr.top;

    BLENDFUNCTION blend = {};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hwnd, screenDC, &ptDst, &size, memDC, &ptSrc, 0, &blend, ULW_ALPHA);

    SelectObject(memDC, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(NULL, screenDC);
}

void UpdateSwitchAnimation() {
    if (!g_panelHwnd) return;
    float diff = g_switchTarget - g_switchAnim;
    if (fabsf(diff) < 0.002f) {
        if (g_switchAnim != g_switchTarget) {
            g_switchAnim = g_switchTarget;
            RenderPanel(g_panelHwnd);
        }
        return;
    }
    g_switchAnim += diff * 0.28f;
    RenderPanel(g_panelHwnd);
}

static void ToggleEsp() {
    bool next = !g_isEspEnabled.load();
    g_isEspEnabled.store(next);
    g_switchTarget = next ? 1.0f : 0.0f;
    RenderPanel(g_panelHwnd);
}

LRESULT CALLBACK PanelWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HOTKEY: {
        if (wp == (WPARAM)kHotkeyToggleEsp) ToggleEsp();
        return 0;
    }

    case WM_KEYDOWN: {
        if (g_isRebindingKey) {
            UINT vk = (UINT)wp;

            if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT || vk == VK_LWIN || vk == VK_RWIN) return 0;

            if (vk == VK_ESCAPE) {
                g_isRebindingKey = false;
                UpdateHotkeyString();
                RenderPanel(hwnd);
                return 0;
            }

            g_hotkeyMods = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) g_hotkeyMods |= MOD_CONTROL;
            if (GetKeyState(VK_MENU) & 0x8000)    g_hotkeyMods |= MOD_ALT;
            if (GetKeyState(VK_SHIFT) & 0x8000)   g_hotkeyMods |= MOD_SHIFT;

            g_hotkeyVk = vk;
            g_isRebindingKey = false;
            UpdateHotkeyString();

            UnregisterHotKey(hwnd, kHotkeyToggleEsp);
            if (!RegisterHotKey(hwnd, kHotkeyToggleEsp, g_hotkeyMods, g_hotkeyVk)) {
                printf("[Warn] RegisterHotKey failed, err=%lu\n", GetLastError());
            }

            RenderPanel(hwnd);
            return 0;
        }
        break;
    }

    case WM_LBUTTONDOWN: {
        if (g_isRebindingKey) {
            g_isRebindingKey = false;
            UpdateHotkeyString();
            RenderPanel(hwnd);
            return 0;
        }

        int mx = LOWORD(lp);
        int my = HIWORD(lp);

        if (mx >= kPanelWidth - 36 && mx <= kPanelWidth - 14 && my >= 14 && my <= 36) {
            PostQuitMessage(0);
            return 0;
        }

        int sw = 48, sh = 24;
        int sx = kPanelWidth - 20 - sw;
        int sy = 76;
        if (mx >= sx && mx <= sx + sw && my >= sy && my <= sy + sh) {
            ToggleEsp();
            return 0;
        }

        int delX = 78, delY = 137, delH = 24, delW = 54;
        if (mx >= delX && mx <= delX + delW && my >= delY && my <= delY + delH) {
            g_isRebindingKey = true;
            UpdateHotkeyString();
            RenderPanel(hwnd);
            SetFocus(hwnd);
            return 0;
        }

        g_isDragging = true;
        GetCursorPos(&g_dragOrigin);
        RECT wr;
        GetWindowRect(hwnd, &wr);
        g_windowOrigin.x = wr.left;
        g_windowOrigin.y = wr.top;
        SetCapture(hwnd);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (g_isDragging) {
            POINT pt;
            GetCursorPos(&pt);
            int nx = g_windowOrigin.x + (pt.x - g_dragOrigin.x);
            int ny = g_windowOrigin.y + (pt.y - g_dragOrigin.y);
            SetWindowPos(hwnd, NULL, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
            RenderPanel(hwnd);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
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

int main() {
    GdiplusStartupInput gsi;
    ULONG_PTR gdiplusToken;
    if (GdiplusStartup(&gdiplusToken, &gsi, NULL) != Ok) {
        printf("[Error] GdiplusStartup failed\n");
        system("pause");
        return 0;
    }

    InitializeCriticalSection(&g_boxListLock);

    UpdateHotkeyString();

    if (!InitializeCheat()) {
        printf("[Fatal] Init failed\n");
        system("pause");
        GdiplusShutdown(gdiplusToken);
        return 0;
    }

    std::thread(EspWorkerThread).detach();

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = L"ESPOverlay";
    RegisterClassExW(&wc);

    POINT pt = { 0, 0 };
    ClientToScreen(g_gameHwnd, &pt);
    HWND ov = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"ESP", WS_POPUP,
        pt.x, pt.y, g_screenWidth, g_screenHeight,
        NULL, NULL, wc.hInstance, NULL);

    SetLayeredWindowAttributes(ov, RGB(0, 0, 0), 0, LWA_COLORKEY);
    ShowWindow(ov, SW_SHOW);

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
        g_switchAnim = g_isEspEnabled.load() ? 1.0f : 0.0f;
        g_switchTarget = g_switchAnim;
        RenderPanel(g_panelHwnd);
        ShowWindow(g_panelHwnd, SW_SHOW);
        SetWindowPos(g_panelHwnd, HWND_TOPMOST, 60, 60, kPanelWidth, kPanelHeight, SW_SHOW);
    }

    if (!RegisterHotKey(g_panelHwnd, kHotkeyToggleEsp, g_hotkeyMods, g_hotkeyVk)) {
        printf("[Warn] RegisterHotKey failed, err=%lu\n", GetLastError());
    }

    MSG msg;
    while (true) {
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }

        UpdateSwitchAnimation();
        InvalidateRect(ov, NULL, FALSE);
        Sleep(16);
    }
done:
    UnregisterHotKey(g_panelHwnd, kHotkeyToggleEsp);
    GdiplusShutdown(gdiplusToken);
    return 0;
}