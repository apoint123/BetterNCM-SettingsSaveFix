#include "title_change_fix.h"

#include <Windows.h>
#include <detours.h>

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>

#include "include/capi/cef_app_capi.h"
#include "include/capi/cef_browser_capi.h"
#include "include/capi/cef_client_capi.h"
#include "include/capi/cef_display_handler_capi.h"

namespace settings_save_fix {
namespace {

using PfnCefInitialize = int (*)(const struct _cef_main_args_t* args, const struct _cef_settings_t* settings,
                                 cef_app_t* application, void* windows_sandbox_info);

using PfnCefBrowserHostCreateBrowserSync = cef_browser_t* (*)(const cef_window_info_t* windowInfo,
                                                              struct _cef_client_t* client,
                                                              const cef_string_t* url,
                                                              const struct _cef_browser_settings_t* settings,
                                                              struct _cef_dictionary_value_t* extra_info,
                                                              struct _cef_request_context_t* request_context);

using PfnCefStringUserfreeUtf16Free = void (*)(cef_string_userfree_utf16_t str);

using PfnGetDisplayHandler = struct _cef_display_handler_t*(CEF_CALLBACK*)(struct _cef_client_t * self);
using PfnOnTitleChange = void(CEF_CALLBACK*)(struct _cef_display_handler_t* self,
                                             struct _cef_browser_t* browser, const cef_string_t* title);

struct ClientHookState {
	PfnGetDisplayHandler host_get_display_handler = nullptr;
	PfnGetDisplayHandler bncm_get_display_handler = nullptr;
};

struct DisplayHandlerState {
	PfnOnTitleChange host_on_title_change = nullptr;
	PfnOnTitleChange bncm_on_title_change = nullptr;
	bool host_captured = false;
};

void* g_pfnCefCreateBrowserSyncAddr = nullptr;
PfnCefInitialize g_origCefInitialize = nullptr;
PfnCefBrowserHostCreateBrowserSync g_origCreateBrowserOuter = nullptr;
PfnCefBrowserHostCreateBrowserSync g_origCreateBrowserInner = nullptr;
PfnCefStringUserfreeUtf16Free g_pfnUserfreeUtf16Free = nullptr;

std::mutex g_stateMutex;
std::unordered_map<struct _cef_client_t*, ClientHookState> g_clientStates;
std::unordered_map<struct _cef_display_handler_t*, DisplayHandlerState> g_displayStates;

std::once_flag g_installOnce;
std::once_flag g_innerHookOnce;
std::atomic<bool> g_firstTakeoverLogged{false};

void LogDiag(const wchar_t* wideMsg, const char* utf8Msg) {
	OutputDebugStringW(wideMsg);
	std::printf("%s\n", utf8Msg);
	std::fflush(stdout);
}

bool IsDevToolsUrl(const cef_string_userfree_t url) {
	if (!url || !url->str) {
		return false;
	}
	constexpr wchar_t kPrefix[] = L"devtools://";
	constexpr size_t kPrefixLen = (sizeof(kPrefix) / sizeof(wchar_t)) - 1;
	if (url->length < kPrefixLen) {
		return false;
	}
	return std::wcsncmp(reinterpret_cast<const wchar_t*>(url->str), kPrefix, kPrefixLen) == 0;
}

/**
 * @brief 修复后的 `on_title_change` 回调实现。
 *
 * 履行 CEF C API 引用归还契约：及时释放 `get_main_frame()` 与 `get_host()` 返回的对象引用
 * 以及 `get_url()` 返回的 userfree 字符串；若宿主原本注册了 `on_title_change`，先以
 * `add_ref` 保活 `browser` 并转发给宿主回调（由宿主消耗一个引用），再为非 `devtools://` 页面
 * 同步窗口标题，最后通过 `release` 归还剩余引用。
 */
void CEF_CALLBACK HookOnTitleChange(struct _cef_display_handler_t* self, struct _cef_browser_t* browser,
                                    const cef_string_t* title) {
	if (!browser) {
		return;
	}

	PfnOnTitleChange hostOnTitleChange = nullptr;
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		auto it = g_displayStates.find(self);
		if (it != g_displayStates.end()) {
			hostOnTitleChange = it->second.host_on_title_change;
		}
	}

	bool shouldSetTitle = false;
	HWND hwnd = nullptr;
	std::wstring titleText;

	struct _cef_frame_t* frame = browser->get_main_frame(browser);
	if (frame) {
		cef_string_userfree_t url = frame->get_url(frame);
		const bool isDevTools = IsDevToolsUrl(url);
		if (url && g_pfnUserfreeUtf16Free) {
			g_pfnUserfreeUtf16Free(url);
		}
		frame->base.release(&frame->base);

		if (!isDevTools) {
			struct _cef_browser_host_t* host = browser->get_host(browser);
			if (host) {
				hwnd = host->get_window_handle(host);
				host->base.release(&host->base);
				if (hwnd) {
					shouldSetTitle = true;
					if (title && title->str && title->length > 0) {
						titleText.assign(reinterpret_cast<const wchar_t*>(title->str), title->length);
					}
				}
			}
		}
	}

	// BetterNCM 标题优先：先转发宿主原回调（add_ref 保活以承接宿主消费的引用），再执行 SetWindowTextW
	if (hostOnTitleChange) {
		browser->base.add_ref(&browser->base);
		hostOnTitleChange(self, browser, title);
	}

	if (shouldSetTitle && hwnd) {
		SetWindowTextW(hwnd, titleText.c_str());
	}

	browser->base.release(&browser->base);
}

/**
 * @brief 内层 `get_display_handler` 代理：先于 BetterNCM 捕获宿主原始 `on_title_change`。
 */
struct _cef_display_handler_t* CEF_CALLBACK HookInnerGetDisplayHandler(struct _cef_client_t* self) {
	PfnGetDisplayHandler hostGetDisplayHandler = nullptr;
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		auto it = g_clientStates.find(self);
		if (it != g_clientStates.end()) {
			hostGetDisplayHandler = it->second.host_get_display_handler;
		}
	}

	if (!hostGetDisplayHandler) {
		return nullptr;
	}

	struct _cef_display_handler_t* displayHandler = hostGetDisplayHandler(self);
	if (!displayHandler) {
		return nullptr;
	}

	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		DisplayHandlerState& state = g_displayStates[displayHandler];
		const PfnOnTitleChange currentCallback = displayHandler->on_title_change;
		if (!state.host_captured ||
		    (currentCallback != HookOnTitleChange && currentCallback != state.bncm_on_title_change)) {
			state.host_on_title_change = currentCallback;
			state.host_captured = true;
		}
	}

	return displayHandler;
}

/**
 * @brief 外层 `get_display_handler` 代理：在 BetterNCM 覆写之后接管 `on_title_change`。
 */
struct _cef_display_handler_t* CEF_CALLBACK HookOuterGetDisplayHandler(struct _cef_client_t* self) {
	PfnGetDisplayHandler bncmGetDisplayHandler = nullptr;
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		auto it = g_clientStates.find(self);
		if (it != g_clientStates.end()) {
			bncmGetDisplayHandler = it->second.bncm_get_display_handler;
		}
	}

	if (!bncmGetDisplayHandler) {
		return nullptr;
	}

	struct _cef_display_handler_t* displayHandler = bncmGetDisplayHandler(self);
	if (!displayHandler) {
		return nullptr;
	}

	bool capturedHostCallback = false;
	{
		std::lock_guard<std::mutex> lock(g_stateMutex);
		DisplayHandlerState& state = g_displayStates[displayHandler];
		if (displayHandler->on_title_change != HookOnTitleChange) {
			state.bncm_on_title_change = displayHandler->on_title_change;
		}
		capturedHostCallback = (state.host_on_title_change != nullptr);
	}

	displayHandler->on_title_change = HookOnTitleChange;

	if (!g_firstTakeoverLogged.exchange(true)) {
		if (capturedHostCallback) {
			LogDiag(L"[SettingsSaveFix] Replaced on_title_change (host callback preserved)\n",
			        "[SettingsSaveFix] Replaced on_title_change (host callback preserved)");
		} else {
			LogDiag(L"[SettingsSaveFix] Replaced on_title_change (host callback was null)\n",
			        "[SettingsSaveFix] Replaced on_title_change (host callback was null)");
		}
	}

	return displayHandler;
}

/**
 * @brief 内层 `cef_browser_host_create_browser_sync` Hook：在 BetterNCM 之前记录宿主 `get_display_handler`。
 */
cef_browser_t* HookCreateBrowserSyncInner(const cef_window_info_t* windowInfo, struct _cef_client_t* client,
                                          const cef_string_t* url,
                                          const struct _cef_browser_settings_t* settings,
                                          struct _cef_dictionary_value_t* extra_info,
                                          struct _cef_request_context_t* request_context) {
	if (client && client->get_display_handler) {
		std::lock_guard<std::mutex> lock(g_stateMutex);
		ClientHookState& state = g_clientStates[client];
		if (client->get_display_handler != HookInnerGetDisplayHandler &&
		    client->get_display_handler != HookOuterGetDisplayHandler &&
		    client->get_display_handler != state.bncm_get_display_handler) {
			state.host_get_display_handler = client->get_display_handler;
		}
		// 即使同一 client 重复建窗，也确保 BetterNCM 捕获到内层代理而非外层代理，避免形成递归环
		if (state.host_get_display_handler) {
			client->get_display_handler = HookInnerGetDisplayHandler;
		}
	}

	return g_origCreateBrowserInner(windowInfo, client, url, settings, extra_info, request_context);
}

/**
 * @brief 外层 `cef_browser_host_create_browser_sync` Hook：在 BetterNCM 之后挂载外层 `get_display_handler`
 * 代理。
 */
cef_browser_t* HookCreateBrowserSyncOuter(const cef_window_info_t* windowInfo, struct _cef_client_t* client,
                                          const cef_string_t* url,
                                          const struct _cef_browser_settings_t* settings,
                                          struct _cef_dictionary_value_t* extra_info,
                                          struct _cef_request_context_t* request_context) {
	if (client && client->get_display_handler) {
		std::lock_guard<std::mutex> lock(g_stateMutex);
		ClientHookState& state = g_clientStates[client];
		if (client->get_display_handler != HookInnerGetDisplayHandler &&
		    client->get_display_handler != HookOuterGetDisplayHandler) {
			state.bncm_get_display_handler = client->get_display_handler;
			client->get_display_handler = HookOuterGetDisplayHandler;
		} else if (state.bncm_get_display_handler) {
			client->get_display_handler = HookOuterGetDisplayHandler;
		}
	}

	return g_origCreateBrowserOuter(windowInfo, client, url, settings, extra_info, request_context);
}

/**
 * @brief `cef_initialize` 代理：在 `EasyCEFHooks::InstallHooks()` 完成后追加内层 `create_browser_sync` Hook。
 */
int HookCefInitialize(const struct _cef_main_args_t* args, const struct _cef_settings_t* settings,
                      cef_app_t* application, void* windows_sandbox_info) {
	std::call_once(g_innerHookOnce, []() {
		g_origCreateBrowserInner =
		    reinterpret_cast<PfnCefBrowserHostCreateBrowserSync>(g_pfnCefCreateBrowserSyncAddr);
		if (!g_origCreateBrowserInner) {
			return;
		}

		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(g_origCreateBrowserInner),
		             reinterpret_cast<PVOID>(HookCreateBrowserSyncInner));
		const LONG err = DetourTransactionCommit();
		if (err == NO_ERROR) {
			LogDiag(L"[SettingsSaveFix] Inner create_browser_sync hook installed\n",
			        "[SettingsSaveFix] Inner create_browser_sync hook installed");
		} else {
			wchar_t wbuf[128];
			char buf[128];
			std::swprintf(wbuf, sizeof(wbuf) / sizeof(wchar_t),
			              L"[SettingsSaveFix] Inner hook commit failed: %ld\n", err);
			std::snprintf(buf, sizeof(buf), "[SettingsSaveFix] Inner hook commit failed: %ld", err);
			LogDiag(wbuf, buf);
		}
	});

	return g_origCefInitialize(args, settings, application, windows_sandbox_info);
}

}  // namespace

bool InstallTitleChangeFix() {
	bool ok = false;
	std::call_once(g_installOnce, [&ok]() {
		HMODULE hLibCef = GetModuleHandleW(L"libcef.dll");
		if (!hLibCef) {
			LogDiag(L"[SettingsSaveFix] libcef.dll not loaded yet, skip\n",
			        "[SettingsSaveFix] libcef.dll not loaded yet, skip");
			return;
		}

		auto pfnCefInit = reinterpret_cast<PfnCefInitialize>(GetProcAddress(hLibCef, "cef_initialize"));
		void* pfnCreateBrowserSync =
		    reinterpret_cast<void*>(GetProcAddress(hLibCef, "cef_browser_host_create_browser_sync"));
		g_pfnUserfreeUtf16Free = reinterpret_cast<PfnCefStringUserfreeUtf16Free>(
		    GetProcAddress(hLibCef, "cef_string_userfree_utf16_free"));

		if (!pfnCefInit || !pfnCreateBrowserSync || !g_pfnUserfreeUtf16Free) {
			LogDiag(L"[SettingsSaveFix] Failed to resolve required libcef.dll exports\n",
			        "[SettingsSaveFix] Failed to resolve required libcef.dll exports");
			return;
		}

		g_pfnCefCreateBrowserSyncAddr = pfnCreateBrowserSync;
		g_origCefInitialize = pfnCefInit;
		g_origCreateBrowserOuter = reinterpret_cast<PfnCefBrowserHostCreateBrowserSync>(pfnCreateBrowserSync);

		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(&reinterpret_cast<PVOID&>(g_origCefInitialize),
		             reinterpret_cast<PVOID>(HookCefInitialize));
		DetourAttach(&reinterpret_cast<PVOID&>(g_origCreateBrowserOuter),
		             reinterpret_cast<PVOID>(HookCreateBrowserSyncOuter));
		const LONG err = DetourTransactionCommit();

		if (err == NO_ERROR) {
			LogDiag(L"[SettingsSaveFix] Stage-1 hooks installed\n",
			        "[SettingsSaveFix] Stage-1 hooks installed");
			ok = true;
		} else {
			wchar_t wbuf[128];
			char buf[128];
			std::swprintf(wbuf, sizeof(wbuf) / sizeof(wchar_t),
			              L"[SettingsSaveFix] Stage-1 hook commit failed: %ld\n", err);
			std::snprintf(buf, sizeof(buf), "[SettingsSaveFix] Stage-1 hook commit failed: %ld", err);
			LogDiag(wbuf, buf);
		}
	});

	return ok;
}

}  // namespace settings_save_fix
