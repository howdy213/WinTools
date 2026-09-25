#include "framework.h"
#include "WinUtils/WinUtils.h"
#include "WinUtils/INI.h"
#include "WinUtils/UIAccess.h"
#include <windows.h>
#include <filesystem>
#include <string>
#include <vector>
#include <WinUtils/StrConvert.h>

using namespace std;
using namespace WinUtils;

// 防无限重启守卫参数：出现在命令行里说明本次已经是重启后的进程
static constexpr const wchar_t* kUIAccessRestartFlag = L"--uiaccess_restart";

// 全局配置节名
static constexpr const wchar_t* kConfigSection = L"Config";

static void CreateSampleIni(const std::filesystem::path& path) {
	FILE* f = nullptr;
	if (_wfopen_s(&f, path.c_str(), L"w, ccs=UTF-8") == 0 && f) {
		wstring sample =
			L"\n"
			L"[Config]\n"
			L"UIAccess=0\n"
			L"\n"
			L"[Pro1]\n"
			L"Program=notepad.exe\n"
			L"\n"
			L"[Pro2]\n"
			L"Program=.\\example.exe\n"
			L"Params=arg1 arg2\n"
			L"\n"
			L"[Pro3]\n"
			L"Program=..\\script.bat\n"
			L"RunAsAdmin=1\n"
			L"ShowWnd=7\n";

		fwrite(sample.c_str(), sizeof(wchar_t), sample.length(), f);
		fclose(f);
	}
}

// ------------------------------------------------------------
// 处理 [Config] UIAccess
//
// 返回值恒为 true：无论是否重启成功，都继续走主流程。
//   - 成功重启：RequireUIAccess(exit=true) 内部 ExitProcess，本函数不返回。
//   - 重启失败或无需要：返回 true，进程继续以普通权限运行。
// ------------------------------------------------------------
static bool HandleConfigUIAccess(const INIStructure& data, LPCWSTR lpCmdLine) {
	// 命令行已带守卫参数，说明本次就是重启后的进程，跳过重启
	const bool alreadyRestarted =
		(lpCmdLine != nullptr) &&
		(wcsstr(lpCmdLine, kUIAccessRestartFlag) != nullptr);

	bool wantUIAccess = false;
	if (data.has(kConfigSection)) {
		wantUIAccess = data.get(kConfigSection).get_as<bool>(L"UIAccess", false);
	}

	if (!wantUIAccess || alreadyRestarted) {
		return true;
	}

	if(!RequireAdminPrivilege(true))return false; // 需要管理员权限才能创建 UIAccess Token
	UIAccess::RequireUIAccessWithParams(true, kUIAccessRestartFlag);
	return true;
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance,
	_In_ LPWSTR lpCmdLine, _In_ int nCmdShow) {
	UNREFERENCED_PARAMETER(hInstance);
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(nCmdShow);

	wstring iniPath = GetCurrentProcessPath();
	const size_t dotPos = iniPath.find_last_of(L'.');
	if (dotPos != wstring::npos) {
		iniPath = iniPath.substr(0, dotPos);
	}
	iniPath += L".ini";

	if (!filesystem::exists(iniPath)) {
		CreateSampleIni(iniPath);
		return 0;
	}

	INIFile iniFile(iniPath);
	INIStructure data;
	if (!iniFile.read(data)) {
		return 1; // 读取失败
	}

	HandleConfigUIAccess(data, lpCmdLine);

	for (const auto& sectionPair : data) {
		const string_t& sectionName = sectionPair.first;

		// 跳过全局配置节
		if (sectionName == kConfigSection) {
			continue;
		}

		const INIMap<string_t>& kvMap = sectionPair.second;

		const string_t program = kvMap.get(L"Program");
		if (program.empty()) {
			continue;
		}

		const string_t params = kvMap.get(L"Params");
		const string_t workDir = kvMap.get(L"WorkDir");

		const bool runAsAdmin = kvMap.get_as<bool>(L"RunAsAdmin", false);
		const int  showWnd = kvMap.get_as<int>(L"ShowWnd", SW_NORMAL);

		RunExternalProgram(
			ResolvePath(program),
			runAsAdmin ? L"runas" : L"open",
			params,
			workDir,
			showWnd);

		Sleep(100);
	}

	return 0;
}