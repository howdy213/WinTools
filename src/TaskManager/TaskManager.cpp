#define INI_CASE_SENSITIVE
#include "WinUtils/WinUtils.h"
#include "WinUtils/Console.h"
#include "WinUtils/INI.h"
#include "WinUtils/Logger.h"
#include <windows.h>
#include <vector>
#include <string>
#include <sstream>
#include <algorithm>
#include <filesystem>

using namespace std;
using namespace WinUtils;

struct TimedTask {
    wstring name;
    // 精确时间点模式
    bool useExactTime = true;      // true=精确时间点 false=时间段
    int hour = 0, minute = 0, second = 0;  // 精确时间点
    // 时间段模式
    int startHour = 0, startMinute = 0, startSecond = 0;
    int endHour = 0, endMinute = 0, endSecond = 0;
    LaunchItem launch;
};

// 解析时间字符串 "HH:MM:SS"
static bool ParseTime(const wstring& timeStr, int& hour, int& minute, int& second) {
    wstringstream wss(timeStr);
    wstring part;
    int parts[3] = {};
    int idx = 0;
    while (getline(wss, part, L':') && idx < 3)
        parts[idx++] = _wtoi(part.c_str());
    if (idx == 3) {
        hour = parts[0]; minute = parts[1]; second = parts[2];
        return true;
    }
    return false;
}

// 从 INI 结构中读取所有任务
static vector<TimedTask> ReadTasks(const wstring& path) {
    vector<TimedTask> tasks;
    INIFile iniFile(path);
    INIStructure data;

    if (!iniFile.read(data)) {
        WuLog::Error(L"无法读取配置文件：{}", path);
        return tasks;
    }

    for (const auto& sectionPair : data) {
        const wstring& sectionName = sectionPair.first;
        const INIMap<wstring>& kvMap = sectionPair.second;

        TimedTask task;
        task.name = sectionName;

        // 检查是否配置为时间段模式（StartTime 和 EndTime 同时存在）
        wstring startTimeStr = kvMap.get(L"StartTime");
        wstring endTimeStr = kvMap.get(L"EndTime");
        bool hasRange = !startTimeStr.empty() && !endTimeStr.empty();

        if (hasRange) {
            // 时间段模式
            if (!ParseTime(startTimeStr, task.startHour, task.startMinute, task.startSecond) ||
                !ParseTime(endTimeStr, task.endHour, task.endMinute, task.endSecond)) {
                WuLog::Warn(L"跳过 [{}]：StartTime/EndTime 格式无效", sectionName);
                continue;
            }
            // 简单校验：不允许跨天（开始时间 <= 结束时间）
            int startSec = task.startHour * 3600 + task.startMinute * 60 + task.startSecond;
            int endSec = task.endHour * 3600 + task.endMinute * 60 + task.endSecond;
            if (startSec > endSec) {
                WuLog::Warn(L"跳过 [{}]：时间段不支持跨天（StartTime 必须早于 EndTime）", sectionName);
                continue;
            }
            task.useExactTime = false;
        }
        else {
            // 精确时间点模式
            wstring timeStr = kvMap.get(L"Time");
            if (!ParseTime(timeStr, task.hour, task.minute, task.second)) {
                WuLog::Warn(L"跳过 [{}]：时间格式无效", sectionName);
                continue;
            }
            task.useExactTime = true;
        }

        task.launch.program = kvMap.get(L"Program");
        if (task.launch.program.empty()) {
            WuLog::Warn(L"跳过 [{}]：缺少 Program 字段", sectionName);
            continue;
        }
        task.launch.params = kvMap.get(L"Params");
        task.launch.workDir = kvMap.get(L"WorkDir");
        task.launch.runAsAdmin = kvMap.get_as<bool>(L"RunAsAdmin", 0);
        task.launch.showWnd = kvMap.get_as<int>(L"ShowWnd", SW_NORMAL);

        tasks.push_back(move(task));
    }
    return tasks;
}

// 创建示例配置文件（包含精确时间点和时间段示例）
static void CreateSampleIni(const wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w, ccs=UTF-8") == 0 && f) {
        const wchar_t* sample =
            L"[Task1]\n"
            L"Time=09:00:00\n"
            L"Program=notepad.exe\n"
            L"Params=C:\\logs\\daily.txt\n"
            L"WorkDir=C:\\logs\n"
            L"ShowWnd=1\n"
            L"\n"
            L"[Task2]\n"
            L"Time=12:30:00\n"
            L"Program=backup.bat\n"
            L"Params=D:\\data D:\\backup\n"
            L"RunAsAdmin=1\n"
            L"ShowWnd=6\n"
            L"\n"
            L"[WorkHours]\n"
            L"StartTime=09:00:00\n"
            L"EndTime=17:00:00\n"
            L"Program=C:\\Tools\\report.exe\n"
            L"Params=-auto\n"
            L"WorkDir=C:\\Reports\n"
            L"ShowWnd=7\n"
            L"\n"
            L"[Cleanup]\n"
            L"StartTime=22:00:00\n"
            L"EndTime=23:00:00\n"
            L"Program=..\\scripts\\cleanup.cmd\n"
            L"Params=/silent\n"
            L"RunAsAdmin=0\n"
            L"ShowWnd=1\n";
        fwrite(sample, sizeof(wchar_t), wcslen(sample), f);
        fclose(f);
    }
}

// 判断当前时间是否在时间段内（不跨天）
static bool IsInTimeRange(const SYSTEMTIME& now, const TimedTask& task) {
    int nowSec = now.wHour * 3600 + now.wMinute * 60 + now.wSecond;
    int startSec = task.startHour * 3600 + task.startMinute * 60 + task.startSecond;
    int endSec = task.endHour * 3600 + task.endMinute * 60 + task.endSecond;
    return (nowSec >= startSec && nowSec <= endSec);
}

// 判断当前时间是否满足触发条件（精确点或时间段）
static bool IsTimeToExecute(const TimedTask& task, const SYSTEMTIME& now) {
    if (task.useExactTime) {
        int taskTotal = task.hour * 3600 + task.minute * 60 + task.second;
        int nowTotal = now.wHour * 3600 + now.wMinute * 60 + now.wSecond;
        int diff = abs(taskTotal - nowTotal);
        diff = min(diff, 86400 - diff);
        return diff <= 3;
    }
    else {
        return IsInTimeRange(now, task);
    }
}

// 获取文件最后写入时间
static FILETIME GetFileLastWriteTime(const wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info))
        return FILETIME{};
    return info.ftLastWriteTime;
}

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance,
    _In_ LPWSTR lpCmdLine, _In_ int nShowCmd) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Console console;
    console.attach();
    console.setLocale();

    EnsureSingleInstance(false);

    // ---- 统一日志输出：文件 + 控制台 + Debug ----
    LoggerCore::Inst().SetDefaultStrategies(
        GetCurrentProcessDir() + L"TaskManager.log");
    LoggerCore::Inst().AddConsoleStrategy();
    LoggerCore::Inst().EnableApartment(DftLogger);

    WuLog::Info(L"程序启动");

    wstring iniPath = lpCmdLine ? lpCmdLine : L"";
    if (iniPath.empty())
        iniPath = GetCurrentProcessDir() + L"tasks.ini";

    if (GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        CreateSampleIni(iniPath);
        WuLog::Warn(L"未找到配置文件，已创建示例文件：{}", iniPath);
        WuLog::Info(L"请编辑后重新运行程序。");
        return 0;
    }

    auto tasks = ReadTasks(iniPath);
    if (tasks.empty()) {
        WuLog::Error(L"INI 配置文件无效，未找到任何有效任务：{}", iniPath);
        return 1;
    }

    vector<char> executed(tasks.size(), 0);
    FILETIME lastWrite = GetFileLastWriteTime(iniPath);
    WuLog::Info(L"已加载 {} 个任务，监视文件修改中...", tasks.size());

    while (true) {
        SYSTEMTIME st;
        GetLocalTime(&st);

        // 跨天重置执行标记（每天0点后5秒内重置）
        if (st.wHour == 0 && st.wMinute == 0 && st.wSecond < 5)
            fill(executed.begin(), executed.end(), 0);

        // 检查 INI 文件是否被修改
        FILETIME curWrite = GetFileLastWriteTime(iniPath);
        if (CompareFileTime(&lastWrite, &curWrite) != 0) {
            lastWrite = curWrite;
            auto newTasks = ReadTasks(iniPath);
            if (!newTasks.empty()) {
                tasks = move(newTasks);
                executed.assign(tasks.size(), 0);
                WuLog::Info(L"重新加载配置，当前任务数：{}", tasks.size());
            }
            else {
                WuLog::Warn(L"配置文件无效，保留原有任务：{}", iniPath);
            }
        }

        // 执行到时的任务
        for (size_t i = 0; i < tasks.size(); ++i) {
            if (!executed[i] && IsTimeToExecute(tasks[i], st)) {
                if (RunExternalProgram(ResolvePath(tasks[i].launch.program),
                    tasks[i].launch.runAsAdmin ? L"runas" : L"open",
                    tasks[i].launch.params,
                    tasks[i].launch.workDir,
                    tasks[i].launch.showWnd))
                    WuLog::Info(L"执行任务 [{}] 成功", tasks[i].name);
                else
                    WuLog::Error(L"执行任务 [{}] 失败", tasks[i].name);
                executed[i] = 1;
            }
        }

        Sleep(1000);
    }
    return 0;
}