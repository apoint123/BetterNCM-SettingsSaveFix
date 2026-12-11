# AGENTS.md

## 项目定位

面向网易云音乐的 BetterNCM 原生插件（Windows DLL），修复 BetterNCM 在 CEF `on_title_change` 回调中未按 C API 契约归还引用，导致客户端退出时 `libcef` 断点崩溃、最近的 `localStorage` 与插件设置未落盘的问题。README 提供用户视角的问题与修复说明。

## 构建与验证

仅支持 Windows。需要 CMake（预设文件为 v4，要求 ≥ 3.23）、Ninja、LLVM `clang-cl` 以及 MSVC/Windows SDK。首次检出后初始化子模块：

```powershell
git submodule update --init --recursive
```

两个架构分别构建，各自使用独立的 build 目录：

```powershell
cmake --preset x86-release
cmake --build --preset x86-release
```

```powershell
cmake --preset x64-release
cmake --build --preset x64-release
```

产物：

- `build/x86/settings_save_fix.dll`
- `build/x64/settings_save_fix.dll.x64.dll`

x64 的双后缀是 BetterNCM 对 64 位原生 DLL 的命名约定。工程通过 `MultiThreaded` 静态链接 MSVC 运行库，插件不依赖外部 VC++ 运行时。CI 会安装 LLVM 23.1.3 并以其中的 `clang-cl` 构建，以满足 VS 2026 MSVC STL 对 Clang 22+ 的要求。

仓库没有自动化测试；CI（`.github/workflows/ci.yml`）在 push/PR 上用上述两个 preset 做双架构构建校验。格式化配置见 `.clang-format`（Google 基础、Tab 缩进、缩进宽度 4、列宽 110），CI 目前只做构建校验。clangd 读取根目录的 `compile_commands.json`（被 `.gitignore` 忽略）；构建时 CMake 会自动把当前架构的编译数据库复制到根目录，交替构建 x86/x64 时以最后一次构建为准。

## 架构

### 入口与加载时机

- 唯一导出为 `BetterNCMPluginMain`（见 `src/plugin.def`），BetterNCM 通过该符号加载原生插件。
- 仅在 `api->processType` 包含 `Main`（浏览器进程）时安装 Hook；其他进程直接返回。
- 安装依赖 `libcef.dll` 已加载并成功解析 `cef_initialize`、`cef_browser_host_create_browser_sync`、`cef_string_userfree_utf16_free`，任一缺失则记录诊断日志并跳过。
- 关键外部前提：插件必须先于 BetterNCM 的 `EasyCEFHooks::InstallHooks()` 执行，整个双阶段链依赖这个时序。

### 双阶段 Detours 链

`InstallTitleChangeFix()` 在两个时机安装 Hook：

1. 插件加载时（BetterNCM 安装 Hook 之前）：Hook `cef_initialize` 与 `cef_browser_host_create_browser_sync` 的外层代理。
2. `cef_initialize` 被调用时（BetterNCM 的 Hook 已就位）：以 `call_once` 在当前 `cef_browser_host_create_browser_sync` 入口之上再挂内层代理。

由此 `create_browser_sync` 的实际调用顺序为 **内层代理 → BetterNCM Hook → 外层代理 → libcef 原始函数**：

- 内层代理先于 BetterNCM 捕获宿主原始的 `client->get_display_handler`，并把 `client->get_display_handler` 换成内层代理，使 BetterNCM 将其当作宿主实现来包裹。
- 外层代理随后记录 BetterNCM 生成的 `get_display_handler` 包装，并把 `client->get_display_handler` 换成外层代理。
- 运行时 `get_display_handler` 依次经过 外层代理 → BetterNCM 包装 → 内层代理 → 宿主实现。返回过程中，内层捕获宿主的原始 `on_title_change`，BetterNCM 写入自己的包装，外层记录该包装并用 `HookOnTitleChange` 覆盖。

`g_clientStates` 与 `g_displayStates`（以 CEF 对象指针为键，`g_stateMutex` 保护）保存宿主与 BetterNCM 的原始回调。各代理都包含自嵌套判断，避免同一 client 重复建窗时把自身代理再次包裹而形成递归。

### 引用所有权契约（修复核心）

`HookOnTitleChange` 不调用 BetterNCM 的 `on_title_change`，而是复刻其窗口标题同步并接管引用管理：

- 对非 `devtools://` 页面获取 `browser->get_main_frame()`、`frame->get_url()`、`browser->get_host()` 与窗口句柄，在回调末尾用 `SetWindowTextW` 同步标题。
- 转发宿主原始 `on_title_change` 前先对 `browser` 执行 `add_ref`，让宿主回调消耗一个引用。
- 最终归还 `get_main_frame`、`get_host` 的对象引用，用 `cef_string_userfree_utf16_free` 释放 `get_url` 字符串，并 `release` 回调收到的 `browser` 引用。

每个取得的 CEF 引用都必须归还。新增 CEF 调用时按同一契约处理，否则会重新引入退出崩溃。

## 第三方依赖

- `third_party/detours`：microsoft/Detours 子模块，编译为静态库，不修改。
- `third_party/cef`：BetterNCM/libcef 子模块，提供 CEF C API 头文件与 `libcef.lib` / `libcef_x64.lib`。
- `third_party/betterncm/BetterNCMNativePlugin.h`：仓库内的 BetterNCM 原生插件 ABI（`PluginAPI`、`NCMProcessType`、`Main`），与 `plugin.def` 的导出保持对齐。

## 打包与发布

- `assets/manifest.json` 是插件元数据的唯一来源（`slug`、`version`、`native_plugin` 等）；`build/`、`dist/`、`compile_commands.json` 均被忽略。
- `assets/banner.png` 是 README 使用的高清横幅（2400×720）；`assets/preview.png` 是插件商店使用的压缩预览图（1200×360），由 `assets/manifest.json` 的 `preview` 字段引用。
- `.plugin` 文件是 zip：根目录包含 `manifest.json`、`settings_save_fix.dll`、`settings_save_fix.dll.x64.dll`。发布工作流按 `assets/manifest.json` 的 `version` 生成 `SettingsSaveFix-<version>.plugin`；`preview.png` 仅随 `release` 插件分支发布，不打进 `.plugin`。
- 发布方式：提升 `assets/manifest.json` 的 `version` 并推送到 `main`。`.github/workflows/release.yml` 检查 `v<version>` Tag——不存在则构建双架构、把整包部署到 `release` 插件分支并创建 GitHub Release；Tag 已存在则跳过构建与发布。
