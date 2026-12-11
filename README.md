![SettingsSaveFix](./assets/banner.png)

# BetterNCM 设置保存修复插件

用于修复 BetterNCM 在处理 CEF `on_title_change` 回调时未归还引用所有权，进而引发网易云音乐退出时触发 `libcef` 断点崩溃（`0x80000003`）、截断 DOMStorage 收尾刷盘并导致最近写入的 `localStorage` 与插件设置丢失的问题。

## 修复原理

插件在主进程先于 `EasyCEFHooks::InstallHooks()` 加载的时机，通过纯运行时 CEF C API 双阶段 Detours 链式拦截接管 `cef_client_t::get_display_handler` 与 `cef_display_handler_t::on_title_change`：

1. 在 BetterNCM 之前捕获宿主原始的 `get_display_handler` 与 `on_title_change`；
2. 在 BetterNCM 覆写 `on_title_change` 之后将其替换为合规回调；
3. 回调内妥善释放 `get_main_frame()`、`get_url()`、`get_host()` 与 `browser` 引用，并在保留 BetterNCM 窗口标题同步的前提下转发宿主原回调。

## 许可

[GPL 3.0](./LICENSE)
