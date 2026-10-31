#include <WinUtils/WinPch.h>

#include "ServiceUtils.h"
#include "SessionUtils.h"
#include <filesystem>
#include "Common.h"
#include "ConfigHelper.h"
#include <WinUtils/WinUtils.h>
#include <WinUtils/INI.h>
#include <iostream>

using namespace WinUtils;
using namespace std;

bool keepRunning = false;

namespace {
    SERVICE_STATUS g_status = {};
    SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
    UniqueHandle g_stopEvent;
}

// 从 INI 配置文件中读取启动项
static LaunchItem ReadLaunchItemFromIni(const std::wstring& iniPath) {
    LaunchItem item;
    INIFile iniFile(iniPath);
    INIStructure data;
    if (!iniFile.read(data)) {
        return item;
    }
    if (!data.has(L"Config")) return item;
    const INIMap<wstring>& kvMap = data.get(L"Config");

    item.program = kvMap.get(L"Program");
    item.params = kvMap.get(L"Params");
    item.workDir = kvMap.get(L"WorkDir");
    item.runAsAdmin = kvMap.get_as<bool>(L"RunAsAdmin", false);
    keepRunning = kvMap.get_as<bool>(L"KeepRunning", false);
    int showVal = kvMap.get_as<int>(L"ShowWnd", SW_NORMAL);
    showVal = (showVal >= 0 && showVal <= 10) ? showVal : SW_NORMAL;
    item.showWnd = showVal;

    return item;
}

// 工作线程：监控用户登录事件，登录时穿透启动程序
DWORD WINAPI ServiceWorkerThread(LPVOID) {
    std::wstring configPath = GetConfigFilePath();
    LaunchItem item = ReadLaunchItemFromIni(configPath);

    if (item.program.empty()) {
        OutputDebugStringW(L"配置文件中 Program 为空，无法启动\n");
        return 1;
    }

    item.program = ResolvePath(item.program);
    if (item.program.size() >= 2 && item.program[1] == L':') {  // 绝对路径检查
        if (!filesystem::exists(item.program)) {
            OutputDebugStringW(L"配置文件中 Program 路径不存在，无法启动\n");
            return 1;
        }
    }

    // 已处理过的活动会话 ID，用于识别“新的登录”
    DWORD lastSessionId = 0;

    while (true) {
        // 每 1 秒醒一次，或响应停止/关机事件
        DWORD waitRes = WaitForSingleObject(g_stopEvent.get(), 1000);
        if (waitRes == WAIT_OBJECT_0) {
            OutputDebugStringW(L"服务停止，退出工作线程\n");
            return 2;
        }

        // 查询当前是否存在活动会话
        DWORD currentSessionId = 0;
        if (!GetActiveSessionId(currentSessionId)) {
            lastSessionId = 0;  // 无活动会话，重置，便于下次登录重新触发
            continue;
        }

        // 同一会话已处理过，继续等待
        if (currentSessionId == lastSessionId) {
            continue;
        }

        // 检测到新的登录会话
        lastSessionId = currentSessionId;
        OutputDebugStringW(
            (L"检测到用户登录，SessionId=" + std::to_wstring(currentSessionId) + L"\n").c_str());

        // 处理该会话：启动程序；KeepRunning 时保持常驻
        bool sessionActive = true;
        while (sessionActive) {
            if (WaitForSingleObject(g_stopEvent.get(), 0) == WAIT_OBJECT_0) {
                return 2;
            }

            DWORD pid = StartProcessInUserSession(
                item.program, item.params, item.workDir, item.showWnd);

            if (pid == 0) {
                // 启动失败：稍等后重试（会话刚登录时可能尚未完全就绪）
                waitRes = WaitForSingleObject(g_stopEvent.get(), 500);
                if (waitRes == WAIT_OBJECT_0) return 2;

                // 重试前确认该会话仍然活动
                DWORD cur = 0;
                if (!GetActiveSessionId(cur) || cur != currentSessionId) {
                    sessionActive = false;
                    lastSessionId = 0;
                }
                continue;
            }

            OutputDebugStringW(
                (L"进程启动成功，PID=" + std::to_wstring(pid) + L"\n").c_str());

            if (!keepRunning) {
                // 非常驻模式：本次登录只启动一次，回到外层等待下一次登录
                break;
            }

            // KeepRunning：等待进程退出或收到停止事件
            HANDLE hProcess = OpenProcess(SYNCHRONIZE, FALSE, pid);
            if (!hProcess) {
                OutputDebugStringW(L"无法打开进程句柄，退出当前会话处理\n");
                break;
            }
            HANDLE handles[] = { hProcess, g_stopEvent.get() };
            DWORD waitResult = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            CloseHandle(hProcess);

            if (waitResult == WAIT_OBJECT_0 + 1) {
                // 收到停止/关机事件
                return 2;
            }

            // 进程已退出，检查会话是否仍然活动
            DWORD cur = 0;
            if (!GetActiveSessionId(cur) || cur != currentSessionId) {
                sessionActive = false;
                lastSessionId = 0;
            }
            // 否则继续内层循环，在同一会话内重启进程
        }
    }

    return 0;
}

// 控制处理器：处理停止与关机
void WINAPI ServiceCtrlHandler(DWORD ctrlCode) {
    if ((ctrlCode == SERVICE_CONTROL_STOP || ctrlCode == SERVICE_CONTROL_SHUTDOWN)
        && g_status.dwCurrentState == SERVICE_RUNNING) {
        g_status.dwCurrentState = SERVICE_STOP_PENDING;
        g_status.dwControlsAccepted = 0;   // 已进入停止流程，不再接受控制
        SetServiceStatus(g_statusHandle, &g_status);
        SetEvent(g_stopEvent.get());       // 通知工作线程退出
    }
}

std::wstring GetServiceBinaryPath(const std::wstring& serviceName) {
    UniqueScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm) {
        return L"";
    }

    UniqueScHandle svc(OpenServiceW(scm.get(), serviceName.c_str(), SERVICE_QUERY_CONFIG));
    if (!svc) {
        return L"";
    }
    DWORD bytesNeeded = 0;
    if (!QueryServiceConfigW(svc.get(), nullptr, 0, &bytesNeeded) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return L"";
    }
    std::vector<BYTE> buffer(bytesNeeded);
    LPQUERY_SERVICE_CONFIGW pConfig = reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(buffer.data());
    if (!QueryServiceConfigW(svc.get(), pConfig, bytesNeeded, &bytesNeeded)) {
        return L"";
    }
    if (pConfig->lpBinaryPathName && wcslen(pConfig->lpBinaryPathName) > 0) {
        return std::wstring(pConfig->lpBinaryPathName);
    }
    return L"";
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    // 获取动态服务名（必须与分发表中的名称完全一致）
    std::wstring serviceName = GetConfiguredServiceName();

    g_statusHandle = RegisterServiceCtrlHandlerW(serviceName.c_str(), ServiceCtrlHandler);
    if (!g_statusHandle) return;

    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = SERVICE_START_PENDING;
    g_status.dwControlsAccepted = 0;
    SetServiceStatus(g_statusHandle, &g_status);

    g_stopEvent.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!g_stopEvent) {
        g_status.dwCurrentState = SERVICE_STOPPED;
        SetServiceStatus(g_statusHandle, &g_status);
        return;
    }

    // 同时接受 STOP 与 SHUTDOWN，使关机时工作线程能被唤醒并干净退出
    g_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_status.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(g_statusHandle, &g_status);

    HANDLE hThread = CreateThread(nullptr, 0, ServiceWorkerThread, nullptr, 0, nullptr);
    if (hThread) {
        // 只等线程结束；线程内部通过 g_stopEvent 被唤醒后自行退出
        // 避免在停止事件先触发时过早置 STOPPED，导致工作线程被强杀
        WaitForSingleObject(hThread, INFINITE);
        CloseHandle(hThread);
    }

    g_status.dwCurrentState = SERVICE_STOPPED;
    g_status.dwControlsAccepted = 0;
    SetServiceStatus(g_statusHandle, &g_status);
}