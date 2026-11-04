#pragma once
#include <windows.h>
#include <objbase.h>
#include <string>
#include <functional>
#include "WebView2.h"

namespace Extensions {
constexpr UINT kOpenPage = WM_APP + 41, kPageReady = WM_APP + 42;
inline constexpr wchar_t kPage[] = L"liteview://extensions";
// The ID is accepted only from an HTTPS detail page on the official store.
std::wstring StoreId(const std::wstring& url);
void Show(HWND owner, ICoreWebView2* web, const std::wstring& data, const std::wstring& storeId = L"");
bool IsPage(ICoreWebView2* web);
void Navigating(ICoreWebView2* web);
void Message(ICoreWebView2* web, ICoreWebView2WebMessageReceivedEventArgs* args);
void Close(ICoreWebView2* web);
void Shutdown();
void Restore(ICoreWebView2* web, const std::wstring& data);
void Active(ICoreWebView2* web);
void HomeUrl(ICoreWebView2* web, const std::wstring& data, bool newTab, std::function<void(std::wstring)> completed);
HRESULT CreateEnvironment(const std::wstring& data, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* handler);
bool VerifyCrx(const std::wstring& source, const std::wstring& output, const std::wstring& expectedId = L"");
}
