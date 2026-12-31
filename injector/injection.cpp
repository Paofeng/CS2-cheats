#include <windows.h>
#include <commdlg.h>
#include <TlHelp32.h>
#include <stdio.h>
#include <vector>
#include <string>
#include <algorithm>
#include <string.h>

#pragma comment(lib, "comdlg32.lib")

// 检查目标进程是否为 64 位
bool IsProcess64Bit(DWORD pid) {
    HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProcess) return false;
    BOOL isWow64 = FALSE;
    IsWow64Process(hProcess, &isWow64);
    CloseHandle(hProcess);
    return !isWow64;
}

// 获取当前注入器是否是 64 位
bool IsSelf64Bit() {
#ifdef _WIN64
    return true;
#else
    return false;
#endif
}

// 弹出文件选择框选择 DLL
std::string SelectDllFile() {
    OPENFILENAMEA ofn;
    char szFile[260] = { 0 };
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetConsoleWindow();
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = sizeof(szFile);
    ofn.lpstrFilter = "Dynamic Link Library (*.dll)\0*.dll\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameA(&ofn) == TRUE) {
        return std::string(szFile);
    }
    return "";
}

int main() {
    SetConsoleTitleA("CS2 DLL Injector (Ultimate)");
    system("color 0A");

    printf("==========================================\n");
    printf("           64位 DLL 终极注入器\n");
    printf("==========================================\n\n");

    if (!IsSelf64Bit()) {
        printf("[!] 警告：当前注入器是 32 位编译的，无法注入 64 位进程！\n");
        printf("    请在 Visual Studio 顶部将平台改为 x64 重新编译。\n\n");
        system("pause");
        return 0;
    }

    // 1. 扫描进程列表
    printf("[*] 正在扫描 64 位进程...\n");
    std::vector<PROCESSENTRY32W> processes;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe = { sizeof(pe) };
        if (Process32FirstW(snapshot, &pe)) {
            do {
                if (IsProcess64Bit(pe.th32ProcessID)) {
                    processes.push_back(pe);
                }
            } while (Process32NextW(snapshot, &pe));
        }
        CloseHandle(snapshot);
    }

    if (processes.empty()) {
        printf("[x] 没有找到任何 64 位进程。\n");
        system("pause");
        return 0;
    }

    // 2. 打印进程列表
    printf("=================================================================\n");
    printf("  序号 | PID      | 进程名\n");
    printf("=================================================================\n");
    for (size_t i = 0; i < processes.size(); ++i) {
        const char* tag = "";
        if (_wcsicmp(processes[i].szExeFile, L"cs2.exe") == 0) tag = "  <--- 【游戏本体，不建议选】";
        if (_wcsicmp(processes[i].szExeFile, L"notepad.exe") == 0) tag = "  <--- 【强烈推荐：记事本】";

        wprintf(L"  %4zu | %-8lu | %s%s\n", i, processes[i].th32ProcessID, processes[i].szExeFile, tag);
    }
    printf("=================================================================\n\n");

    // 3. 选择进程
    size_t choice = 0;
    while (true) {
        printf("[?] 请输入要注入的【序号】 (0-%zu): ", processes.size() - 1);
        if (scanf_s("%zu", &choice) == 1 && choice < processes.size()) {
            break;
        }
        printf("[x] 输入无效，请重新输入。\n");
        while (getchar() != '\n'); // 清空缓冲区
    }

    DWORD pid = processes[choice].th32ProcessID;
    wprintf(L"[+] 已选择进程: %s (PID: %lu)\n", processes[choice].szExeFile, pid);

    if (_wcsicmp(processes[choice].szExeFile, L"cs2.exe") == 0) {
        printf("\n[!] 警告：你正尝试注入到 CS2 进程！建议注入到记事本。\n");
        printf("    继续注入？按回车继续，按 Ctrl+C 取消...\n");
        getchar(); getchar(); // 吞掉之前留下的回车
    }

    // 4. 选择 DLL
    printf("\n[*] 请在弹出的窗口中选择你的 DLL 文件...\n");
    std::string dllPath = SelectDllFile();
    if (dllPath.empty()) {
        printf("[x] 未选择 DLL，已取消。\n");
        system("pause");
        return 0;
    }
    printf("[+] 已选择 DLL: %s\n\n", dllPath.c_str());

    // 5. 开始注入
    printf("[*] 开始注入...\n");
    HANDLE hProcess = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!hProcess) {
        printf("[x] 无法打开目标进程！错误码: %lu\n", GetLastError());
        if (GetLastError() == 5) printf("    提示: 请【右键 -> 以管理员身份运行】此注入器。\n");
        system("pause");
        return 0;
    }

    size_t pathSize = dllPath.length() + 1;
    LPVOID remoteMem = VirtualAllocEx(hProcess, NULL, pathSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        printf("[x] 目标进程内存申请失败！错误码: %lu\n", GetLastError());
        CloseHandle(hProcess);
        system("pause");
        return 0;
    }

    if (!WriteProcessMemory(hProcess, remoteMem, dllPath.c_str(), pathSize, NULL)) {
        printf("[x] 写入 DLL 路径失败！错误码: %lu\n", GetLastError());
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProcess);
        system("pause");
        return 0;
    }

    FARPROC loadLibAddr = GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryA");
    HANDLE hThread = CreateRemoteThread(hProcess, NULL, 0, (LPTHREAD_START_ROUTINE)loadLibAddr, remoteMem, 0, NULL);

    if (!hThread) {
        printf("[x] 创建远程线程失败！错误码: %lu\n", GetLastError());
    }
    else {
        printf("[+] 注入成功！等待 DLL 运行...\n");
        WaitForSingleObject(hThread, 2000); // 等 2 秒让 DLL 初始化
        CloseHandle(hThread);
    }

    VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
    CloseHandle(hProcess);

    printf("\n[*] 操作完成。\n");
    printf("    - 如果没看到外挂，请检查日志: C:\\Users\\Lenovo\\Desktop\\test1\\dll_log.txt\n");
    printf("    - 如果你想关闭外挂：直接结束掉目标进程（比如关掉记事本）即可，不会报错。\n\n");
    system("pause");
    return 0;
}