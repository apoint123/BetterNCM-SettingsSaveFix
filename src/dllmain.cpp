#include <Windows.h>

#include "BetterNCMNativePlugin.h"
#include "title_change_fix.h"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID lpReserved) {
  (void)lpReserved;
  if (ulReasonForCall == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(hModule);
  }
  return TRUE;
}

/**
 * @brief BetterNCM 原生插件入口函数，仅在包含主进程（浏览器进程）标志时挂载修复钩子。
 * @param api BetterNCM 注入的插件上下文。
 * @return 返回 1 表示初始化完成。
 */
extern "C" int BetterNCMPluginMain(PluginAPI* api) {
  if (!api || (api->processType & Main) == 0) {
    return 0;
  }

  settings_save_fix::InstallTitleChangeFix();
  return 1;
}
