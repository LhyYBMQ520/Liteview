#include "extensions.h"
#include "resource.h"
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <roapi.h>
#include <windows.data.json.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>
#ifdef LITEVIEW_EXTENSION_TESTS
bool (*extensionTestConfirm)(const std::wstring&) = nullptr;
#endif

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
namespace Extensions {
namespace {
constexpr DWORD limit = 100 * 1024 * 1024;
constexpr int kImport = 202, kStore = 203, kToggle = 204, kRemove = 205;
constexpr int kPopup = 206, kOptions = 207, kRefresh = 208, kInstall = 210;
constexpr UINT kBegin = WM_APP + 40;
struct Manager;
std::shared_ptr<Manager> manager;
std::wstring viewedStore;

// Implement just the two options interfaces we need. The SDK's general-purpose
// options helper also pulls in custom-scheme registration code and extra state.
class EnvironmentOptions final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    ICoreWebView2EnvironmentOptions, ICoreWebView2EnvironmentOptions6> {
public:
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* output) override { if (!output) return E_POINTER; *output = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* output) override { if (!output) return E_POINTER; *output = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* output) override {
        if (!output) return E_POINTER;
        constexpr wchar_t version[] = L"120.0.2210.55";
        *output = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(version)));
        if (!*output) return E_OUTOFMEMORY;
        memcpy(*output, version, sizeof(version)); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* output) override { if (!output) return E_POINTER; *output = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_AreBrowserExtensionsEnabled(BOOL* output) override { if (!output) return E_POINTER; *output = TRUE; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AreBrowserExtensionsEnabled(BOOL) override { return E_NOTIMPL; }
};

bool Id(const std::wstring& text) {
    return text.size() == 32 && text.find_first_not_of(L"abcdefghijklmnop") == std::wstring::npos;
}
std::wstring Wide(const std::string& bytes) {
    const int size = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    std::wstring result(static_cast<size_t>(size), 0);
    MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), result.data(), size); return result;
}
std::string Utf8(const std::wstring& text) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(size), 0);
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr); return result;
}
bool Read(const std::wstring& path, std::string& bytes, DWORD maximum = limit) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{}; DWORD count{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart >= 0 && size.QuadPart <= maximum;
    if (ok) { bytes.resize(static_cast<size_t>(size.QuadPart)); ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) && count == bytes.size(); }
    CloseHandle(file); return ok;
}
bool Write(const std::wstring& path, const void* bytes, DWORD size) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD count{}; const bool ok = WriteFile(file, bytes, size, &count, nullptr) && count == size;
    CloseHandle(file); return ok;
}
std::wstring Text(const std::wstring& path) {
    std::string bytes; return Read(path, bytes, 64 * 1024) ? Wide(bytes) : L"";
}

void Text(const std::wstring& path, const std::wstring& text) {
    const auto bytes = Utf8(text); Write(path, bytes.data(), static_cast<DWORD>(bytes.size()));
}

// Use Windows' JSON parser, so nested keys and escaped strings cannot be
// mistaken for browser settings. No JSON library is shipped with Liteview.
std::wstring ManifestOverride(const std::wstring& root, bool newTab) {
    std::string bytes;
    if (!Read(root + L"\\extension\\manifest.json", bytes, 2 * 1024 * 1024)) return {};
    const auto json = Wide(bytes);
    const HRESULT initialized = RoInitialize(RO_INIT_SINGLETHREADED);
    if (FAILED(initialized)) return {};
    std::wstring result;
    {
        using namespace ABI::Windows::Data::Json;
        using Microsoft::WRL::Wrappers::HString;
        using Microsoft::WRL::Wrappers::HStringReference;
        ComPtr<IJsonObjectStatics> factory;
        ComPtr<IJsonObject> manifest, overrides;
        HString value;
        if (SUCCEEDED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Data_Json_JsonObject).Get(), IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->Parse(HStringReference(json.c_str()).Get(), &manifest)) &&
            SUCCEEDED(manifest->GetNamedObject(HStringReference(newTab ? L"chrome_url_overrides" : L"chrome_settings_overrides").Get(), &overrides)) &&
            SUCCEEDED(overrides->GetNamedString(HStringReference(newTab ? L"newtab" : L"homepage").Get(), value.GetAddressOf()))) {
            UINT32 length{}; const auto text = WindowsGetStringRawBuffer(value.Get(), &length);
            result.assign(text, length);
        }
    }
    RoUninitialize();
    if (result.empty() || result.size() > 8192 ||
        std::any_of(result.begin(), result.end(), [](wchar_t c) { return c < 32 || c == 127; })) return {};
    if (!newTab) return result.starts_with(L"https://") || result.starts_with(L"http://") ? result : L"";
    // Only use an existing file within this installed package. Never let a
    // new-tab entry become an external URI, traversal or alternate data stream.
    if (result.front() == L'/' || result.find_first_of(L":\\%?#") != std::wstring::npos) return {};
    size_t start = 0;
    while (start <= result.size()) {
        const auto end = result.find(L'/', start);
        const auto part = result.substr(start, end == std::wstring::npos ? end : end - start);
        if (part.empty() || part == L"." || part == L".." || part.back() == L'.' || part.back() == L' ') return {};
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    const DWORD attributes = GetFileAttributesW((root + L"\\extension\\" + result).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ? result : L"";
}
std::wstring Quote(const std::wstring& text) {
    std::wstring result = L"\""; size_t slashes = 0;
    for (wchar_t c : text) {
        if (c == L'\\') { ++slashes; continue; }
        result.append(slashes * (c == L'"' ? 2 : 1), L'\\'); slashes = 0;
        if (c == L'"') result += L'\\'; result += c;
    }
    result.append(slashes * 2, L'\\'); return result + L'"';
}
bool Owned(const std::wstring& value) {
    if (value.size() != 38 || value.front() != L'{' || value.back() != L'}') return false;
    GUID guid{}; return SUCCEEDED(CLSIDFromString(value.c_str(), &guid));
}
void Clean(const std::wstring& parent, const std::wstring& name) {
    if (!Owned(name)) return;
    std::wstring path = parent + L"\\" + name; path.append(2, 0);
    SHFILEOPSTRUCTW op{}; op.wFunc = FO_DELETE; op.pFrom = path.c_str(); op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}
bool Hash(const BYTE* data, DWORD size, BYTE* digest) {
    BCRYPT_ALG_HANDLE algorithm{};
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return false;
    const bool ok = BCRYPT_SUCCESS(BCryptHash(algorithm, nullptr, 0, const_cast<BYTE*>(data), size, digest, 32));
    BCryptCloseAlgorithmProvider(algorithm, 0); return ok;
}
// An ephemeral CNG key gives unsigned local imports a stable ID after moving
// the portable directory; no private key or system key container is retained.
bool FallbackKey(const std::wstring& work) {
    BCRYPT_ALG_HANDLE algorithm{}; BCRYPT_KEY_HANDLE key{};
    bool ok = false;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_RSA_ALGORITHM, nullptr, 0))) return false;
    if (BCRYPT_SUCCESS(BCryptGenerateKeyPair(algorithm, &key, 2048, 0)) && BCRYPT_SUCCESS(BCryptFinalizeKeyPair(key, 0))) {
        DWORD size{};
        if (CryptExportPublicKeyInfoFromBCryptKeyHandle(key, X509_ASN_ENCODING, nullptr, 0, nullptr, nullptr, &size)) {
            std::vector<BYTE> memory(size); auto* info = reinterpret_cast<CERT_PUBLIC_KEY_INFO*>(memory.data());
            if (CryptExportPublicKeyInfoFromBCryptKeyHandle(key, X509_ASN_ENCODING, nullptr, 0, nullptr, info, &size)) {
                BYTE* encoded{}; DWORD length{};
                if (CryptEncodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, info, CRYPT_ENCODE_ALLOC_FLAG, nullptr, &encoded, &length)) {
                    DWORD count{}; CryptBinaryToStringA(encoded, length, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &count);
                    std::string text(count, 0);
                    if (CryptBinaryToStringA(encoded, length, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, text.data(), &count)) {
                        if (!text.empty() && text.back() == 0) text.pop_back();
                        ok = Write(work + L"\\fallback-key.txt", text.data(), static_cast<DWORD>(text.size()));
                    }
                    LocalFree(encoded);
                }
            }
        }
    }
    if (key) BCryptDestroyKey(key);
    BCryptCloseAlgorithmProvider(algorithm, 0); return ok;
}
bool Varint(std::string_view bytes, size_t& pos, uint64_t& value) {
    value = 0;
    for (unsigned shift = 0; shift < 64 && pos < bytes.size(); shift += 7) {
        const auto byte = static_cast<BYTE>(bytes[pos++]);
        if (shift == 63 && byte > 1) return false;
        value |= static_cast<uint64_t>(byte & 127) << shift;
        if (!(byte & 128)) return true;
    }
    return false;
}
bool Field(std::string_view bytes, unsigned field, std::string_view& value, size_t& pos) {
    while (pos < bytes.size()) {
        uint64_t tag{}, size{};
        if (!Varint(bytes, pos, tag) || (tag & 7) != 2 || !Varint(bytes, pos, size) || size > bytes.size() - pos) return false;
        const auto start = pos; pos += static_cast<size_t>(size);
        if ((tag >> 3) == field) { value = bytes.substr(start, static_cast<size_t>(size)); return true; }
    }
    return false;
}
struct Item {
    std::wstring id, name;
    BOOL enabled = FALSE;
    ComPtr<ICoreWebView2BrowserExtension> extension;
};
std::wstring Json(const std::wstring& value) {
    std::wstring result = L"\"";
    for (wchar_t c : value) {
        if (c == L'"' || c == L'\\') { result += L'\\'; result += c; }
        else if (c < 32 || c == 0x2028 || c == 0x2029) { wchar_t escaped[7]{}; swprintf_s(escaped, L"\\u%04x", static_cast<unsigned>(c)); result += escaped; }
        else result += c;
    }
    return result + L'"';
}
struct Binding {
    HWND owner{};
    ComPtr<ICoreWebView2> view;
    std::wstring key;
    bool ready = false;
};
struct Manager : std::enable_shared_from_this<Manager> {
    HWND window{}, owner{}; // window is message-only; it never displays UI.
    ComPtr<ICoreWebView2Profile7> profile;
    std::wstring parent, work, stage, source, storeId, pendingStore, status, lastStore;
    std::vector<Item> items;
    std::vector<Binding> pages;
    ComPtr<ICoreWebView2> pendingView;
    std::wstring pendingAction;
    HANDLE process{};
    ULONGLONG started{};
    bool downloading = false, busy = false;

    Binding* Find(ICoreWebView2* view) {
        for (auto& page : pages) if (page.view.Get() == view) return &page;
        return nullptr;
    }
    static bool Internal(const std::wstring& url) {
        return url == L"about:blank" || url.starts_with(L"data:text/html;charset=utf-8;base64,");
    }
    void OpenPage(const std::wstring& url) { SendMessageW(owner, kOpenPage, 0, reinterpret_cast<LPARAM>(url.c_str())); }
    void Render() {
        std::wstring data = L"{status:" + Json(status) + L",busy:" + (busy ? L"true" : L"false") + L",storeId:" + Json(lastStore) + L",items:[";
        bool first = true;
        for (const auto& item : items) {
            if (!first) data += L',';
            first = false;
            data += L"{id:" + Json(item.id) + L",name:" + Json(item.name) + L",enabled:" + (item.enabled ? L"true" : L"false") +
                L",popup:" + (Text(Root(item.id) + L"\\popup.txt").empty() ? L"false" : L"true") +
                L",options:" + (Text(Root(item.id) + L"\\options.txt").empty() ? L"false" : L"true") + L"}";
        }
        data += L"]}";
        for (const auto& page : pages) if (page.ready) {
            // Check the per-document capability inside the document too: a
            // queued script must not disclose extension data after navigation.
            const auto script = L"if(window.__liteviewExtensions===" + Json(page.key) + L")window.__renderExtensions(" + data + L");";
            page.view->ExecuteScript(script.c_str(), nullptr);
        }
    }
    void Status(const std::wstring& text) { status = text; Render(); }
    void Controls(bool enabled) { busy = !enabled; Render(); }
    std::wstring Root(const std::wstring& id) const {
        const auto name = Id(id) ? Text(parent + L"\\" + id + L".txt") : L"";
        return Owned(name) ? parent + L"\\" + name : L"";
    }
    void Refresh() {
        auto self = shared_from_this();
        const HRESULT hr = profile->GetBrowserExtensions(Callback<ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler>(
            [self](HRESULT result, ICoreWebView2BrowserExtensionList* list) -> HRESULT {
                if (!self->window) return S_OK;
                self->items.clear();
                if (SUCCEEDED(result) && list) {
                    UINT count{}; list->get_Count(&count);
                    for (UINT i = 0; i < count; ++i) {
                        Item item; list->GetValueAtIndex(i, &item.extension);
                        if (!item.extension) continue;
                        LPWSTR id{}, name{};
                        item.extension->get_Id(&id); item.extension->get_Name(&name); item.extension->get_IsEnabled(&item.enabled);
                        if (id) item.id = id;
                        if (name) item.name = name;
                        CoTaskMemFree(id); CoTaskMemFree(name);
                        // Runtime components such as the PDF viewer are also in
                        // this API's list. Only expose user-installed packages.
                        if (!Id(item.id) || self->Root(item.id).empty()) continue;
                        self->items.push_back(std::move(item));
                    }
                    self->Render();
                } else self->Status(L"无法读取扩展列表，请更新 WebView2 Runtime 后重试。");
                return S_OK;
            }).Get());
        if (FAILED(hr)) Status(L"无法读取扩展列表。");
    }
    void Finish(bool ok, const std::wstring& text) {
        if (!ok) Clean(parent, stage);
        else for (auto name : {L"import.ps1", L"download.crx", L"payload.zip", L"key.txt", L"fallback-key.txt", L"summary.txt", L"error.txt"}) DeleteFileW((work + L"\\" + name).c_str());
        stage.clear(); work.clear(); source.clear(); storeId.clear();
        if (window) { Controls(true); Status(text); Refresh(); }
    }
    void Run() {
        wchar_t system[MAX_PATH]{}; GetSystemDirectoryW(system, ARRAYSIZE(system));
        const std::wstring exe = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        std::wstring command = Quote(exe) + L" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File " + Quote(work + L"\\import.ps1") +
            L" -Mode " + (downloading ? L"Download" : L"Import") + L" -SourcePath " + Quote(source) + L" -Work " + Quote(work) + L" -StoreId " + Quote(storeId);
        STARTUPINFOW startup{sizeof(startup)}; PROCESS_INFORMATION info{};
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info)) { Finish(false, L"无法启动 Windows 扩展导入工具。"); return; }
        process = info.hProcess; CloseHandle(info.hThread); started = GetTickCount64();
        SetTimer(window, 1, 150, nullptr); Status(downloading ? L"正在从 Edge 官方服务下载扩展…" : L"正在检查并准备扩展文件…");
    }
    void Begin(const std::wstring& path, const std::wstring& id = L"") {
        if (busy) return;
        GUID guid{}; wchar_t name[40]{};
        if (FAILED(CoCreateGuid(&guid))) return;
        StringFromGUID2(guid, name, ARRAYSIZE(name)); stage = name;
        CreateDirectoryW(parent.c_str(), nullptr); work = parent + L"\\" + stage;
        if (!CreateDirectoryW(work.c_str(), nullptr)) { Status(L"无法创建扩展目录。"); return; }
        Controls(false); storeId = id; source = path; downloading = !id.empty();
        if (!downloading && !FallbackKey(work)) { Finish(false, L"无法准备扩展标识。"); return; }
        HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_EXTENSION_IMPORT), RT_RCDATA);
        HGLOBAL loaded = resource ? LoadResource(nullptr, resource) : nullptr;
        if (!loaded || !Write(work + L"\\import.ps1", LockResource(loaded), SizeofResource(nullptr, resource))) { Finish(false, L"无法准备导入工具。"); return; }
        if (!downloading && _wcsicmp(PathFindExtensionW(path.c_str()), L".crx") == 0) {
            source = work + L"\\payload.zip";
            if (!VerifyCrx(path, source)) { Finish(false, L"CRX 签名校验失败，或文件不是支持的 CRX3 格式。"); return; }
        }
        Run();
    }
    void Poll() {
        if (!process) return;
        if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
            if (GetTickCount64() - started < 120000) return;
            TerminateProcess(process, 1); WaitForSingleObject(process, 2000);
        }
        DWORD code{}; GetExitCodeProcess(process, &code); CloseHandle(process); process = nullptr; KillTimer(window, 1);
        if (code != 0) { Finish(false, L"导入失败或超时：" + Text(work + L"\\error.txt")); return; }
        if (downloading) {
            source = work + L"\\payload.zip";
            if (!VerifyCrx(work + L"\\download.crx", source, storeId)) { Finish(false, L"官方包签名或扩展 ID 校验失败，已取消安装。"); return; }
            downloading = false; Run(); return;
        }
        const auto prompt = L"确认安装此扩展？扩展将按清单权限访问网页和浏览数据。\n\n" + Text(work + L"\\summary.txt").substr(0, 6000) +
            (storeId.empty() ? L"\n\n来源：本地文件" : L"\n\n来源：Edge 官方服务\n扩展 ID：" + storeId);
        bool confirmed;
#ifdef LITEVIEW_EXTENSION_TESTS
        confirmed = extensionTestConfirm ? extensionTestConfirm(prompt) : false;
#else
        confirmed = MessageBoxW(owner, prompt.c_str(), L"安装扩展 · Liteview", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
#endif
        if (!confirmed) { Finish(false, L"已取消安装。"); return; }
        auto self = shared_from_this();
        const HRESULT hr = profile->AddBrowserExtension((work + L"\\extension").c_str(), Callback<ICoreWebView2ProfileAddBrowserExtensionCompletedHandler>(
            [self](HRESULT result, ICoreWebView2BrowserExtension* extension) -> HRESULT {
                if (!self->window) return S_OK;
                bool ok = SUCCEEDED(result) && extension;
                if (ok) {
                    LPWSTR id{}; extension->get_Id(&id); ok = id && Id(id);
                    if (ok) {
                        const auto index = self->parent + L"\\" + id + L".txt", old = Text(index);
                        Text(index, self->stage);
                        Text(self->work + L"\\enabled.txt", L"1");
                        Text(self->work + L"\\location.txt", self->work);
                        if (old != self->stage) Clean(self->parent, old);
                    }
                    CoTaskMemFree(id);
                }
                self->Finish(ok, ok ? L"扩展已安装并启用，请刷新原网页。" : L"安装失败，扩展可能与 WebView2 不兼容，请检查清单或更新运行时。");
                return S_OK;
            }).Get());
        if (FAILED(hr)) Finish(false, L"扩展安装失败，请检查清单及 WebView2 Runtime 版本。");
    }
    void Command(int command, const std::wstring& selected = L"") {
        if (command == kStore) { OpenPage(L"https://microsoftedge.microsoft.com/addons"); return; }
        if (busy) return;
        if (command == kRefresh) { Refresh(); return; }
        if (command == kInstall) {
            const auto id = lastStore;
            if (id.empty()) { Status(L"请先在 Liteview 中查看官方商店的扩展详情页，再安装。"); return; }
            Begin(L"", id); return;
        }
        if (command == kImport) {
            ComPtr<IFileOpenDialog> dialog;
            if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return;
            const COMDLG_FILTERSPEC filter[] = {{L"扩展包或清单", L"*.zip;*.crx;manifest.json"}};
            dialog->SetFileTypes(1, filter); dialog->SetTitle(L"导入扩展：选择 ZIP、CRX 或 manifest.json");
            dialog->SetOptions(FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
            ComPtr<IShellItem> item; LPWSTR path{};
            if (SUCCEEDED(dialog->Show(owner)) && SUCCEEDED(dialog->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) Begin(path);
            CoTaskMemFree(path); return;
        }
        auto found = std::find_if(items.begin(), items.end(), [&](const Item& item) { return item.id == selected; });
        if (found == items.end()) { Status(L"扩展已不在列表中，请刷新后重试。"); return; }
        const auto item = *found; auto self = shared_from_this();
        if (command == kPopup || command == kOptions) {
            const auto path = Text(Root(item.id) + (command == kPopup ? L"\\popup.txt" : L"\\options.txt"));
            if (!item.enabled) { Status(L"请先启用此扩展。"); return; }
            if (path.empty() || path.find_first_of(L":\\?#\r\n") != std::wstring::npos || path.find(L"..") != std::wstring::npos) { Status(L"此扩展没有对应的面板或选项页。"); return; }
            OpenPage(L"chrome-extension://" + item.id + L"/" + path); return;
        }
        HRESULT hr = E_INVALIDARG;
        if (command == kToggle) {
            Controls(false);
            hr = item.extension->Enable(!item.enabled, Callback<ICoreWebView2BrowserExtensionEnableCompletedHandler>([self, item](HRESULT result) -> HRESULT {
                if (SUCCEEDED(result)) Text(self->Root(item.id) + L"\\enabled.txt", item.enabled ? L"0" : L"1");
                if (self->window) { self->Controls(true); self->Status(SUCCEEDED(result) ? L"扩展状态已更新，请刷新原网页。" : L"更改状态失败。"); self->Refresh(); } return S_OK;
            }).Get());
        }
        if (command == kRemove) {
#ifndef LITEVIEW_EXTENSION_TESTS
            if (MessageBoxW(owner, (L"移除扩展“" + item.name + L"”？").c_str(), L"Liteview", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
#endif
            Controls(false);
            hr = item.extension->Remove(Callback<ICoreWebView2BrowserExtensionRemoveCompletedHandler>([self, id = item.id](HRESULT result) -> HRESULT {
                if (self->window) {
                    if (SUCCEEDED(result)) {
                        Clean(self->parent, Text(self->parent + L"\\" + id + L".txt"));
                        DeleteFileW((self->parent + L"\\" + id + L".txt").c_str());
                    }
                    self->Controls(true); self->Status(SUCCEEDED(result) ? L"扩展已移除。" : L"移除扩展失败。"); self->Refresh();
                }
                return S_OK;
            }).Get());
        }
        if (FAILED(hr)) { Controls(true); Status(L"扩展操作失败，请刷新后重试。"); }
    }
};

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<Manager*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        self = static_cast<Manager*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self)); self->window = window;
    }
    if (!self) return DefWindowProcW(window, message, wp, lp);
    if (message == WM_TIMER && wp == 1) { self->Poll(); return 0; }
    if (message == kBegin) {
        if (!self->pendingStore.empty()) { const auto id = std::move(self->pendingStore); self->pendingStore.clear(); self->Begin(L"", id); return 0; }
        const auto view = std::move(self->pendingView); const auto action = std::move(self->pendingAction); self->pendingAction.clear();
        auto* page = self->Find(view.Get());
        if (!page || !page->ready || !IsWindow(page->owner)) return 0;
        self->owner = page->owner;
        const auto colon = action.find(L':');
        const auto verb = action.substr(0, colon), selected = colon == std::wstring::npos ? L"" : action.substr(colon + 1);
        const std::pair<const wchar_t*, int> commands[] = {{L"import", kImport}, {L"store", kStore}, {L"install", kInstall}, {L"refresh", kRefresh}, {L"toggle", kToggle}, {L"remove", kRemove}, {L"popup", kPopup}, {L"options", kOptions}};
        for (const auto& command : commands) if (verb == command.first) { self->Command(command.second, selected); break; }
        return 0;
    }
    return DefWindowProcW(window, message, wp, lp);
}
} // namespace

HRESULT CreateEnvironment(const std::wstring& data, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* handler) {
    auto options = Microsoft::WRL::Make<EnvironmentOptions>();
    return options ? CreateCoreWebView2EnvironmentWithOptions(nullptr, data.c_str(), options.Get(), handler) : E_OUTOFMEMORY;
}

void HomeUrl(ICoreWebView2* web, const std::wstring& data, bool newTab, std::function<void(std::wstring)> completed) {
    ComPtr<ICoreWebView2_13> view; ComPtr<ICoreWebView2Profile> base; ComPtr<ICoreWebView2Profile7> profile;
    if (!web || FAILED(web->QueryInterface(IID_PPV_ARGS(&view))) || FAILED(view->get_Profile(&base)) || FAILED(base.As(&profile))) { completed(L""); return; }
    const HRESULT hr = profile->GetBrowserExtensions(Callback<ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler>(
        [data, newTab, completed](HRESULT result, ICoreWebView2BrowserExtensionList* list) -> HRESULT {
            std::wstring selected, selectedId; FILETIME newest{};
            if (SUCCEEDED(result) && list) {
                UINT count{}; list->get_Count(&count);
                for (UINT i = 0; i < count; ++i) {
                    ComPtr<ICoreWebView2BrowserExtension> extension; BOOL enabled = FALSE;
                    if (FAILED(list->GetValueAtIndex(i, &extension)) || !extension || FAILED(extension->get_IsEnabled(&enabled)) || !enabled) continue;
                    LPWSTR rawId{}; extension->get_Id(&rawId); const std::wstring id = rawId ? rawId : L""; CoTaskMemFree(rawId);
                    if (!Id(id)) continue;
                    const auto index = data + L"\\Extensions\\" + id + L".txt";
                    const auto name = Text(index);
                    if (!Owned(name)) continue;
                    const auto target = ManifestOverride(data + L"\\Extensions\\" + name, newTab);
                    WIN32_FILE_ATTRIBUTE_DATA attributes{};
                    if (target.empty() || !GetFileAttributesExW(index.c_str(), GetFileExInfoStandard, &attributes)) continue;
                    const int order = CompareFileTime(&attributes.ftLastWriteTime, &newest);
                    if (selected.empty() || order > 0 || (order == 0 && id > selectedId)) {
                        selected = newTab ? L"chrome-extension://" + id + L"/" + target : target;
                        selectedId = id; newest = attributes.ftLastWriteTime;
                    }
                }
            }
            completed(selected); return S_OK;
        }).Get());
    if (FAILED(hr)) completed(L"");
}

std::wstring StoreId(const std::wstring& url) {
    constexpr wchar_t prefix[] = L"https://microsoftedge.microsoft.com/addons/detail/";
    if (!url.starts_with(prefix)) return {};
    auto path = url.substr(ARRAYSIZE(prefix) - 1);
    const auto end = path.find_first_of(L"?#"); if (end != std::wstring::npos) path.resize(end);
    if (!path.empty() && path.back() == L'/') path.pop_back();
    const auto pos = path.find_last_of(L'/'); auto id = path.substr(pos == std::wstring::npos ? 0 : pos + 1);
    return Id(id) ? id : L"";
}

bool VerifyCrx(const std::wstring& source, const std::wstring& output, const std::wstring& expectedId) {
    std::string data;
    if (!Read(source, data) || data.size() < 12 || data.compare(0, 4, "Cr24") != 0) return false;
    DWORD version{}, headerSize{};
    memcpy(&version, data.data() + 4, 4); memcpy(&headerSize, data.data() + 8, 4);
    if (version != 3 || headerSize > 1024 * 1024 || headerSize > data.size() - 12) return false;
    const std::string_view header(data.data() + 12, headerSize);
    size_t pos = 0; std::string_view signedHeader, crxId;
    if (!Field(header, 10000, signedHeader, pos)) return false;
    pos = 0; if (!Field(signedHeader, 1, crxId, pos) || crxId.size() != 16) return false;
    std::wstring id;
    for (BYTE c : crxId) { id += static_cast<wchar_t>(L'a' + (c >> 4)); id += static_cast<wchar_t>(L'a' + (c & 15)); }
    if (!expectedId.empty() && id != expectedId) return false;
    std::string signedBytes("CRX3 SignedData\0", 16);
    const DWORD signedSize = static_cast<DWORD>(signedHeader.size());
    signedBytes.append(reinterpret_cast<const char*>(&signedSize), 4); signedBytes.append(signedHeader);
    signedBytes.append(data.data() + 12 + headerSize, data.size() - 12 - headerSize);
    BYTE digest[32]{};
    if (!Hash(reinterpret_cast<const BYTE*>(signedBytes.data()), static_cast<DWORD>(signedBytes.size()), digest)) return false;
    bool valid = false; pos = 0; std::string_view proof, verifiedKey;
    while (Field(header, 2, proof, pos)) {
        size_t p = 0; std::string_view key, signature;
        if (!Field(proof, 1, key, p)) continue;
        p = 0; if (!Field(proof, 2, signature, p)) continue;
        BYTE keyHash[32]{};
        if (!Hash(reinterpret_cast<const BYTE*>(key.data()), static_cast<DWORD>(key.size()), keyHash) || memcmp(keyHash, crxId.data(), 16)) continue;
        CERT_PUBLIC_KEY_INFO* info{}; DWORD infoSize{};
        if (!CryptDecodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, reinterpret_cast<const BYTE*>(key.data()), static_cast<DWORD>(key.size()), CRYPT_DECODE_ALLOC_FLAG, nullptr, &info, &infoSize)) continue;
        BCRYPT_KEY_HANDLE keyHandle{};
        if (CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, info, 0, nullptr, &keyHandle)) {
            BCRYPT_PKCS1_PADDING_INFO padding{BCRYPT_SHA256_ALGORITHM};
            valid = BCRYPT_SUCCESS(BCryptVerifySignature(keyHandle, &padding, digest, 32, reinterpret_cast<BYTE*>(const_cast<char*>(signature.data())), static_cast<DWORD>(signature.size()), BCRYPT_PAD_PKCS1));
            BCryptDestroyKey(keyHandle);
        }
        LocalFree(info); if (valid) { verifiedKey = key; break; }
    }
    if (!valid) return false;
    DWORD size{};
    CryptBinaryToStringA(reinterpret_cast<const BYTE*>(verifiedKey.data()), static_cast<DWORD>(verifiedKey.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &size);
    std::string key(size, 0);
    if (!CryptBinaryToStringA(reinterpret_cast<const BYTE*>(verifiedKey.data()), static_cast<DWORD>(verifiedKey.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, key.data(), &size)) return false;
    if (!key.empty() && key.back() == 0) key.pop_back();
    const auto directory = output.substr(0, output.find_last_of(L"\\/"));
    return Write(directory + L"\\key.txt", key.data(), static_cast<DWORD>(key.size())) && Write(output, data.data() + 12 + headerSize, static_cast<DWORD>(data.size() - 12 - headerSize));
}

void Navigating(ICoreWebView2* web) {
    if (manager) if (auto* page = manager->Find(web)) page->ready = false;
}

void Message(ICoreWebView2* web, ICoreWebView2WebMessageReceivedEventArgs* args) {
    auto self = manager;
    if (!self || !self->window) return;
    auto* page = self->Find(web);
    if (!page) return;
    LPWSTR message{}, source{}, current{};
    args->TryGetWebMessageAsString(&message); args->get_Source(&source); web->get_Source(&current);
    const std::wstring text = message ? message : L"", url = source ? source : L"";
    // Restored NavigateToString documents can report about:blank with an
    // empty native source. Require their capability, deny external sources,
    // and guard render scripts inside the receiving document as well.
    const bool trusted = Manager::Internal(url) && text.starts_with(page->key + L":") &&
        (!current || !*current || Manager::Internal(current));
    CoTaskMemFree(message); CoTaskMemFree(source); CoTaskMemFree(current);
    if (!trusted) return;
    const auto action = text.substr(page->key.size() + 1);
    if (action == L"ready") { page->ready = true; self->Render(); SendMessageW(page->owner, kPageReady, 0, reinterpret_cast<LPARAM>(web)); }
    else if (page->ready && self->pendingAction.empty()) { self->pendingAction = action; self->pendingView = web; PostMessageW(self->window, kBegin, 0, 0); }
}

void Active(ICoreWebView2* web) {
    if (!web) return;
    LPWSTR url{}; web->get_Source(&url); const auto id = StoreId(url ? url : L""); CoTaskMemFree(url);
    if (!id.empty()) viewedStore = id;
    if (!manager) return;
    if (!viewedStore.empty() && viewedStore != manager->lastStore) { manager->lastStore = viewedStore; manager->Render(); }
}

bool IsPage(ICoreWebView2* web) {
    if (!manager) return false;
    auto* page = manager->Find(web);
    if (!page || !page->ready) return false;
    LPWSTR source{}; web->get_Source(&source); const bool internal = !source || !*source || Manager::Internal(source); CoTaskMemFree(source);
    return internal;
}

void Close(ICoreWebView2* web) {
    if (!manager) return;
    auto& pages = manager->pages;
    pages.erase(std::remove_if(pages.begin(), pages.end(), [&](const Binding& page) { return page.view.Get() == web; }), pages.end());
    if (manager->pendingView.Get() == web) { manager->pendingView.Reset(); manager->pendingAction.clear(); }
    if (pages.empty() && manager->process) {
        TerminateProcess(manager->process, 1); WaitForSingleObject(manager->process, 2000);
        CloseHandle(manager->process); manager->process = nullptr; KillTimer(manager->window, 1);
        manager->Finish(false, L"已取消安装。");
    }
}

void Shutdown() {
    if (!manager) return;
    auto self = std::move(manager);
    if (self->process) { TerminateProcess(self->process, 1); WaitForSingleObject(self->process, 2000); CloseHandle(self->process); self->process = nullptr; }
    if (!self->stage.empty()) Clean(self->parent, self->stage);
    if (self->window) { KillTimer(self->window, 1); DestroyWindow(self->window); self->window = nullptr; }
    self->pages.clear(); self->pendingView.Reset();
}

void Restore(ICoreWebView2* web, const std::wstring& data) {
    ComPtr<ICoreWebView2_13> view; ComPtr<ICoreWebView2Profile> base; ComPtr<ICoreWebView2Profile7> profile;
    if (FAILED(web->QueryInterface(IID_PPV_ARGS(&view))) || FAILED(view->get_Profile(&base)) || FAILED(base.As(&profile))) return;
    const auto parent = data + L"\\Extensions";
    WIN32_FIND_DATAW entry{}; HANDLE search = FindFirstFileW((parent + L"\\*.txt").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring filename = entry.cFileName;
        if (filename.size() != 36 || !Id(filename.substr(0, 32))) continue;
        const auto name = Text(parent + L"\\" + filename);
        if (!Owned(name)) continue;
        const auto root = parent + L"\\" + name;
        if (Text(root + L"\\location.txt") == root) continue;
        const auto enabled = Text(root + L"\\enabled.txt") != L"0";
        profile->AddBrowserExtension((root + L"\\extension").c_str(), Callback<ICoreWebView2ProfileAddBrowserExtensionCompletedHandler>(
            [root, enabled, parent, filename, name](HRESULT result, ICoreWebView2BrowserExtension* extension) -> HRESULT {
                if (SUCCEEDED(result) && extension) {
                    LPWSTR id{}; extension->get_Id(&id);
                    if (id && Id(id)) {
                        const auto index = std::wstring(id) + L".txt";
                        Text(parent + L"\\" + index, name);
                        if (index != filename) DeleteFileW((parent + L"\\" + filename).c_str());
                        Text(root + L"\\location.txt", root);
                    }
                    CoTaskMemFree(id);
                    if (!enabled) extension->Enable(FALSE, Callback<ICoreWebView2BrowserExtensionEnableCompletedHandler>([](HRESULT) -> HRESULT { return S_OK; }).Get());
                    if (manager) manager->Refresh();
                }
                return S_OK;
            }).Get());
    } while (FindNextFileW(search, &entry));
    FindClose(search);
}

void Show(HWND owner, ICoreWebView2* web, const std::wstring& data, const std::wstring& storeId) {
    if (!web) return;
    if (!manager) {
        auto self = std::make_shared<Manager>(); self->parent = data + L"\\Extensions"; self->lastStore = viewedStore;
        ComPtr<ICoreWebView2_13> view; ComPtr<ICoreWebView2Profile> profile;
        if (FAILED(web->QueryInterface(IID_PPV_ARGS(&view))) || FAILED(view->get_Profile(&profile)) || FAILED(profile.As(&self->profile))) {
            web->NavigateToString(L"<!doctype html><meta charset='utf-8'><title>扩展 · Liteview</title><p>当前 WebView2 Runtime 不支持扩展，请更新运行时。</p>"); return;
        }
        WNDCLASSW cls{}; cls.lpfnWndProc = WindowProc; cls.hInstance = GetModuleHandleW(nullptr); cls.lpszClassName = L"Liteview.ExtensionService";
        RegisterClassW(&cls);
        HWND service = CreateWindowExW(0, cls.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, cls.hInstance, self.get());
        if (!service) return;
        manager = self;
    }
    auto self = manager; self->owner = owner;
    auto* existing = self->Find(web);
    if (!existing || !existing->ready) {
        GUID guid{}; wchar_t key[40]{};
        if (FAILED(CoCreateGuid(&guid))) return;
        StringFromGUID2(guid, key, ARRAYSIZE(key));
        std::wstring capability = key;
        capability.erase(std::remove_if(capability.begin(), capability.end(), [](wchar_t c) { return c == L'{' || c == L'}' || c == L'-'; }), capability.end());
        if (existing) { existing->key = capability; existing->owner = owner; }
        else self->pages.push_back({owner, web, capability, false});
        HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_EXTENSIONS_PAGE), RT_RCDATA);
        HGLOBAL loaded = resource ? LoadResource(nullptr, resource) : nullptr;
        if (!loaded) return;
        auto html = Wide(std::string(static_cast<const char*>(LockResource(loaded)), SizeofResource(nullptr, resource)));
        const std::wstring placeholder = L"%KEY%";
        for (size_t pos = 0; (pos = html.find(placeholder, pos)) != std::wstring::npos;) { html.replace(pos, placeholder.size(), capability); pos += capability.size(); }
        web->NavigateToString(html.c_str());
    }
    self->Refresh();
    if (Id(storeId) && !self->busy) { self->lastStore = storeId; self->pendingStore = storeId; PostMessageW(self->window, kBegin, 0, 0); }
}
} // namespace Extensions
