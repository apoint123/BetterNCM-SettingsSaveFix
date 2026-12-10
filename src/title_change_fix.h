#pragma once

namespace settings_save_fix {

/**
 * @brief 在主进程中安装双阶段 CEF Hook 链，修复 BetterNCM `on_title_change` 引发的引用泄漏与关机崩溃。
 * @return 安装成功返回 true；若 libcef.dll 未就绪或 Detours 事务失败则返回 false。
 */
bool InstallTitleChangeFix();

}  // namespace settings_save_fix
