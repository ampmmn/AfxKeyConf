#include <winsock2.h>
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <ws2tcpip.h>
#include <wrl.h>
#include <WebView2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <new>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr int kHtmlResource = 101;
constexpr int kSpecificationResource = 102;
constexpr unsigned long kMaximumRequestBytes = 1024 * 1024;
constexpr wchar_t kMutexName[] = L"Global\\AfxKeyConfigServer.Instance.v1";
constexpr wchar_t kApplicationMappingName[] = L"Local\\AfxKeyConfigServer.Window.v1";
constexpr wchar_t kWindowClassName[] = L"AfxKeyConfigServerWindow.v1";
constexpr wchar_t kAfxwWindowClassName[] = L"TAfxWForm";
constexpr wchar_t kAfxwConfigWindowClassName[] = L"TAfxWCfgForm";
constexpr UINT kDirtyStateMessage = WM_APP + 1;
constexpr DWORD kAfxwShutdownTimeoutMilliseconds = 30000;

struct SharedApplicationState {
    volatile LONG port;
    volatile LONG64 window;
};

struct Entry {
    std::string mode;
    std::string input;
    std::string kind;
    std::string value;
};

struct CatalogItem {
    std::string mode;
    std::string code;
    std::string key;
    std::string description;
};

struct HttpRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
    std::string body;
};

struct ConfigSnapshot {
    std::vector<Entry> entries;
    std::string version;
    bool exists = false;
};

std::filesystem::path g_configPath;
std::string g_html;
std::vector<CatalogItem> g_catalog;
std::atomic_bool g_serverStop{false};
unsigned short g_serverPort = 0;
SOCKET g_serverSocket = INVALID_SOCKET;
std::thread g_serverThread;
HWND g_window = nullptr;
SharedApplicationState* g_sharedState = nullptr;
Microsoft::WRL::ComPtr<ICoreWebView2Environment> g_webViewEnvironment;
Microsoft::WRL::ComPtr<ICoreWebView2Controller> g_webViewController;
Microsoft::WRL::ComPtr<ICoreWebView2> g_webView;
std::wstring g_webViewUserDataPath;
RECT g_commandDropTargetRect{};
bool g_commandDropTargetVisible = false;
IDropTarget* g_fileDropTarget = nullptr;
std::vector<HWND> g_dropTargetWindows;
bool g_isDirty = false;
bool g_webViewReady = false;
bool g_closePending = false;
std::atomic_bool g_restartInProgress{false};
std::thread g_restartThread;

std::string Trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string LowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string WideToUtf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::string JsonEscape(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (const unsigned char ch : value) {
        switch (ch) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\b': result += "\\b"; break;
        case '\f': result += "\\f"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (ch < 0x20) {
                char escaped[7]{};
                sprintf_s(escaped, "\\u%04x", ch);
                result += escaped;
            } else {
                result.push_back(static_cast<char>(ch));
            }
        }
    }
    return result;
}

bool IsPointInCommandDropTarget(POINTL point) {
    return g_commandDropTargetVisible &&
        point.x >= g_commandDropTargetRect.left && point.x < g_commandDropTargetRect.right &&
        point.y >= g_commandDropTargetRect.top && point.y < g_commandDropTargetRect.bottom;
}

bool GetSingleDroppedFile(IDataObject* dataObject, std::wstring& path) {
    if (!dataObject) return false;
    FORMATETC format{};
    format.cfFormat = CF_HDROP;
    format.dwAspect = DVASPECT_CONTENT;
    format.lindex = -1;
    format.tymed = TYMED_HGLOBAL;
    STGMEDIUM medium{};
    if (FAILED(dataObject->GetData(&format, &medium))) return false;
    bool valid = false;
    if (medium.tymed == TYMED_HGLOBAL && medium.hGlobal) {
        const auto drop = reinterpret_cast<HDROP>(medium.hGlobal);
        if (DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) == 1) {
            const UINT length = DragQueryFileW(drop, 0, nullptr, 0);
            if (length > 0) {
                path.assign(static_cast<size_t>(length) + 1, L'\0');
                const UINT copied = DragQueryFileW(drop, 0, path.data(), length + 1);
                path.resize(copied);
                const DWORD attributes = GetFileAttributesW(path.c_str());
                valid = copied == length && attributes != INVALID_FILE_ATTRIBUTES &&
                    (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
            }
        }
    }
    ReleaseStgMedium(&medium);
    if (!valid) path.clear();
    return valid;
}

class FileDropTarget final : public IDropTarget {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID interfaceId, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (interfaceId == IID_IUnknown || interfaceId == IID_IDropTarget) {
            *object = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&referenceCount_));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG remaining = InterlockedDecrement(&referenceCount_);
        if (remaining == 0) delete this;
        return static_cast<ULONG>(remaining);
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* dataObject, DWORD, POINTL point, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const DWORD allowedEffects = *effect;
        *effect = DROPEFFECT_NONE;
        std::wstring path;
        hasSingleFile_ = (allowedEffects & DROPEFFECT_COPY) != 0 && GetSingleDroppedFile(dataObject, path);
        if (hasSingleFile_ && IsPointInCommandDropTarget(point)) *effect = DROPEFFECT_COPY;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL point, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const DWORD allowedEffects = *effect;
        *effect = hasSingleFile_ && (allowedEffects & DROPEFFECT_COPY) != 0 &&
            IsPointInCommandDropTarget(point) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        hasSingleFile_ = false;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* dataObject, DWORD, POINTL point, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const DWORD allowedEffects = *effect;
        *effect = DROPEFFECT_NONE;
        if (!hasSingleFile_ || (allowedEffects & DROPEFFECT_COPY) == 0 || !IsPointInCommandDropTarget(point)) {
            hasSingleFile_ = false;
            return S_OK;
        }
        std::wstring path;
        if (GetSingleDroppedFile(dataObject, path) && g_webView &&
            SUCCEEDED(g_webView->PostWebMessageAsString(path.c_str()))) {
            *effect = DROPEFFECT_COPY;
        }
        hasSingleFile_ = false;
        return S_OK;
    }

private:
    ~FileDropTarget() = default;
    volatile LONG referenceCount_ = 1;
    bool hasSingleFile_ = false;
};

HRESULT RegisterWindowDropTarget(HWND window) {
    if (!window || !IsWindow(window)) return E_INVALIDARG;
    if (std::find(g_dropTargetWindows.begin(), g_dropTargetWindows.end(), window) != g_dropTargetWindows.end()) return S_FALSE;
    bool created = false;
    if (!g_fileDropTarget) {
        g_fileDropTarget = new (std::nothrow) FileDropTarget();
        if (!g_fileDropTarget) return E_OUTOFMEMORY;
        created = true;
    }
    const HRESULT result = RegisterDragDrop(window, g_fileDropTarget);
    if (FAILED(result)) {
        if (created) {
            g_fileDropTarget->Release();
            g_fileDropTarget = nullptr;
        }
        return result;
    }
    try {
        g_dropTargetWindows.push_back(window);
    } catch (...) {
        RevokeDragDrop(window);
        if (created) {
            g_fileDropTarget->Release();
            g_fileDropTarget = nullptr;
        }
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

BOOL CALLBACK RegisterWebViewChildDropTarget(HWND child, LPARAM) {
    if (child != g_window) RegisterWindowDropTarget(child);
    return TRUE;
}

void RegisterWebViewChildDropTargets(HWND window) {
    EnumChildWindows(window, RegisterWebViewChildDropTarget, 0);
}

void UnregisterWindowDropTargets() {
    if (!g_fileDropTarget) return;
    for (auto window = g_dropTargetWindows.rbegin(); window != g_dropTargetWindows.rend(); ++window) {
        if (IsWindow(*window)) RevokeDragDrop(*window);
    }
    g_dropTargetWindows.clear();
    g_fileDropTarget->Release();
    g_fileDropTarget = nullptr;
}

bool ParseDropTargetMessage(std::wstring_view message, RECT& clientRect) {
    constexpr std::wstring_view prefix = L"drop-target|";
    if (!message.starts_with(prefix)) return false;
    message.remove_prefix(prefix.size());
    std::array<LONG, 4> coordinates{};
    for (size_t index = 0; index < coordinates.size(); ++index) {
        const size_t separator = message.find(L'|');
        if ((index < coordinates.size() - 1 && separator == std::wstring_view::npos) ||
            (index == coordinates.size() - 1 && separator != std::wstring_view::npos)) return false;
        const std::wstring value(message.substr(0, separator));
        wchar_t* end = nullptr;
        const long parsed = std::wcstol(value.c_str(), &end, 10);
        if (!end || end == value.c_str() || *end != L'\0') return false;
        coordinates[index] = static_cast<LONG>(parsed);
        if (separator != std::wstring_view::npos) message.remove_prefix(separator + 1);
    }
    clientRect = {coordinates[0], coordinates[1], coordinates[2], coordinates[3]};
    return true;
}

std::string ReadResource(int resourceId) {
    HMODULE module = GetModuleHandleW(nullptr);
    HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(resourceId), RT_RCDATA);
    if (!resource) return {};
    HGLOBAL loaded = LoadResource(module, resource);
    if (!loaded) return {};
    const DWORD size = SizeofResource(module, resource);
    const auto* data = static_cast<const char*>(LockResource(loaded));
    if (!data || size == 0) return {};
    return std::string(data, data + size);
}

void LoadCatalog() {
    const std::string specification = ReadResource(kSpecificationResource);
    std::istringstream input(specification);
    const std::regex keyLine(R"(^\s*(\d{4})\s*:\s*([^:]+?)\s*:\s*(.*?)\s*$)");
    std::string mode;
    std::string line;
    while (std::getline(input, line)) {
        if (line.find("ファイル管理画面") != std::string::npos) {
            mode = "NORMAL";
            continue;
        }
        if (line.find("簡易内蔵テキストビュア画面") != std::string::npos) {
            mode = "TVIEW";
            continue;
        }
        if (line.find("画像ビュア画面") != std::string::npos) {
            mode = "GVIEW";
            continue;
        }
        if (mode.empty()) continue;
        std::smatch match;
        if (!std::regex_match(line, match, keyLine)) continue;
        CatalogItem item;
        item.mode = mode;
        item.code = match[1].str();
        item.key = Trim(match[2].str());
        item.description = Trim(match[3].str());
        if (item.key.empty() || item.description.empty()) continue;
        if (item.key == "TAB") continue;
        g_catalog.push_back(std::move(item));
    }
}

bool IsFourDigits(std::string_view value) {
    return value.size() == 4 && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch >= '0' && ch <= '9';
    });
}

std::string SnapshotVersion(std::string_view bytes, bool exists) {
    unsigned long long hash = 1469598103934665603ull;
    for (const unsigned char ch : bytes) {
        hash ^= ch;
        hash *= 1099511628211ull;
    }
    hash ^= exists ? 1ull : 0ull;
    hash *= 1099511628211ull;
    std::ostringstream result;
    result << std::hex << std::setfill('0') << std::setw(16) << hash;
    return result.str();
}

bool ReadFileBytes(std::string& bytes, bool& exists, std::string& error) {
    std::error_code fileError;
    exists = std::filesystem::exists(g_configPath, fileError);
    if (fileError) {
        error = "AFXW.KEYの状態を確認できません。";
        return false;
    }
    if (!exists) {
        bytes.clear();
        return true;
    }
    std::ifstream file(g_configPath, std::ios::binary);
    if (!file) {
        error = "AFXW.KEYを読み込めません。";
        return false;
    }
    bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    if (file.bad()) {
        error = "AFXW.KEYの読み込み中にエラーが発生しました。";
        return false;
    }
    return true;
}

bool ParseConfig(const std::string& bytes, std::vector<Entry>& entries, std::string& error) {
    std::istringstream input(bytes);
    std::string section;
    std::string line;
    const std::regex keyName(R"(^K(\d{4})$)");
    while (std::getline(input, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        if (section != "NORMAL" && section != "GVIEW" && section != "TVIEW") continue;
        const auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        std::smatch keyMatch;
        const std::string name = line.substr(0, equals);
        if (!std::regex_match(name, keyMatch, keyName)) continue;
        std::string value = Trim(line.substr(equals + 1));
        if (value.size() < 2 || value.front() != '"' || value.back() != '"') {
            error = "AFXW.KEYに引用符の形式が不正な割り当てがあります。";
            return false;
        }
        value = value.substr(1, value.size() - 2);
        if (value.size() < 4 || !IsFourDigits(std::string_view(value).substr(0, 4))) {
            error = "AFXW.KEYに入力キーコードが不正な割り当てがあります。";
            return false;
        }
        Entry entry;
        entry.mode = section;
        entry.input = value.substr(0, 4);
        if (value.size() >= 9 && value[4] == ':' && IsFourDigits(std::string_view(value).substr(5, 4)) && value.size() == 9) {
            entry.kind = "swap";
            entry.value = value.substr(5, 4);
        } else {
            entry.kind = "command";
            entry.value = value.substr(4);
        }
        if (entry.kind == "command" && section != "NORMAL") {
            error = "ファイル管理画面以外にコマンド割り当てがあります。";
            return false;
        }
        if (std::any_of(entries.begin(), entries.end(), [&](const Entry& existing) {
            return existing.mode == entry.mode && existing.input == entry.input;
        })) {
            error = "AFXW.KEYに同じ入力キーの割り当てが複数あります。";
            return false;
        }
        entries.push_back(std::move(entry));
    }
    return true;
}

bool LoadSnapshot(ConfigSnapshot& snapshot, std::string& error) {
    std::string bytes;
    if (!ReadFileBytes(bytes, snapshot.exists, error)) return false;
    snapshot.version = SnapshotVersion(bytes, snapshot.exists);
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.erase(0, 3);
    }
    return ParseConfig(bytes, snapshot.entries, error);
}

std::string MakeStateJson(const ConfigSnapshot& snapshot) {
    std::ostringstream json;
    json << "{\"exists\":" << (snapshot.exists ? "true" : "false")
         << ",\"version\":\"" << JsonEscape(snapshot.version)
         << "\",\"filePath\":\"" << JsonEscape(WideToUtf8(g_configPath.wstring())) << "\",\"entries\":{";
    const std::array<std::string, 3> modes = {"NORMAL", "GVIEW", "TVIEW"};
    for (size_t modeIndex = 0; modeIndex < modes.size(); ++modeIndex) {
        const auto& mode = modes[modeIndex];
        if (modeIndex) json << ',';
        json << '"' << mode << "\":[";
        bool first = true;
        for (const auto& entry : snapshot.entries) {
            if (entry.mode != mode) continue;
            if (!first) json << ',';
            first = false;
            json << "{\"input\":\"" << JsonEscape(entry.input)
                 << "\",\"kind\":\"" << JsonEscape(entry.kind)
                 << "\",\"value\":\"" << JsonEscape(entry.value) << "\"}";
        }
        json << ']';
    }
    json << "},\"catalog\":{";
    for (size_t modeIndex = 0; modeIndex < modes.size(); ++modeIndex) {
        const auto& mode = modes[modeIndex];
        if (modeIndex) json << ',';
        json << '"' << mode << "\":[";
        bool first = true;
        for (const auto& item : g_catalog) {
            if (item.mode != mode) continue;
            if (!first) json << ',';
            first = false;
            json << "{\"code\":\"" << JsonEscape(item.code)
                 << "\",\"key\":\"" << JsonEscape(item.key)
                 << "\",\"description\":\"" << JsonEscape(item.description) << "\"}";
        }
        json << ']';
    }
    json << "}}";
    return json.str();
}

bool IsValidMode(std::string_view mode) {
    return mode == "NORMAL" || mode == "GVIEW" || mode == "TVIEW";
}

bool IsValidEntry(const Entry& entry, std::string& error) {
    if (!IsValidMode(entry.mode) || !IsFourDigits(entry.input)) {
        error = "モードまたは入力キーコードが不正です。";
        return false;
    }
    if (entry.kind == "swap") {
        if (!IsFourDigits(entry.value)) {
            error = "割り当て先のキーコードが不正です。";
            return false;
        }
        return true;
    }
    if (entry.kind == "command" && entry.mode == "NORMAL" && !entry.value.empty() &&
        entry.value.find_first_of("\r\n") == std::string::npos) return true;
    error = "コマンドラインまたは割り当て種類が不正です。";
    return false;
}

bool IsValidVirtualCode(std::string_view encoded) {
    if (!IsFourDigits(encoded)) return false;
    const int modifiers = encoded[0] - '0';
    return modifiers >= 0 && modifiers <= 7 && encoded.substr(1) != "009";
}

bool IsFunctionKeyVirtualCode(std::string_view encoded) {
    if (!IsFourDigits(encoded)) return false;
    const int keyCode = (encoded[1] - '0') * 100 + (encoded[2] - '0') * 10 + (encoded[3] - '0');
    return keyCode >= 112 && keyCode <= 123;
}

bool IsNumpadFunctionVirtualCode(std::string_view encoded) {
    if (!IsFourDigits(encoded)) return false;
    const int keyCode = (encoded[1] - '0') * 100 + (encoded[2] - '0') * 10 + (encoded[3] - '0');
    return keyCode >= 97 && keyCode <= 105;
}

bool IsValidInputVirtualCode(std::string_view encoded, std::string_view mode, std::string& error) {
    if (!IsValidVirtualCode(encoded)) return false;
    if (mode == "NORMAL" && IsFunctionKeyVirtualCode(encoded)) {
        error = "ファイル管理画面のF1～F12割り当ては、あふｗ本体の設定画面で行ってください。";
        return false;
    }
    if (mode == "NORMAL" && IsNumpadFunctionVirtualCode(encoded)) {
        error = "ファイル管理画面のテンキー1～9割り当ては、あふｗ本体の設定画面で行ってください。";
        return false;
    }
    return true;
}

std::string BuildConfig(const std::vector<Entry>& entries) {
    std::ostringstream result;
    result << "\xEF\xBB\xBF[KEYCUST]\r\nON=1\r\n\r\n";
    const std::array<std::string, 3> modes = {"NORMAL", "GVIEW", "TVIEW"};
    for (const auto& mode : modes) {
        result << '[' << mode << "]\r\n";
        size_t number = 0;
        for (const auto& entry : entries) {
            if (entry.mode != mode) continue;
            result << 'K' << std::setfill('0') << std::setw(4) << number++ << "=\"";
            if (entry.kind == "swap") result << entry.input << ':' << entry.value;
            else result << entry.input << entry.value;
            result << "\"\r\n";
        }
        result << "\r\n";
    }
    return result.str();
}

bool WriteConfig(const std::vector<Entry>& entries, std::string& error) {
    const auto temporary = g_configPath.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId());
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "AFXW.KEYの一時ファイルを作成できません。";
        return false;
    }
    const std::string data = BuildConfig(entries);
    DWORD written = 0;
    const BOOL writeResult = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    const BOOL flushResult = writeResult && written == data.size() ? FlushFileBuffers(file) : FALSE;
    CloseHandle(file);
    if (!flushResult) {
        DeleteFileW(temporary.c_str());
        error = "AFXW.KEYの書き込みに失敗しました。";
        return false;
    }
    if (!MoveFileExW(temporary.c_str(), g_configPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        error = "AFXW.KEYを更新できません。ファイルのアクセス権を確認してください。";
        return false;
    }
    return true;
}

std::string UrlDecode(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '+') {
            result.push_back(' ');
        } else if (value[index] == '%' && index + 2 < value.size()) {
            auto hexValue = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') return ch - '0';
                if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                return -1;
            };
            const int high = hexValue(value[index + 1]);
            const int low = hexValue(value[index + 2]);
            if (high < 0 || low < 0) return {};
            result.push_back(static_cast<char>((high << 4) | low));
            index += 2;
        } else {
            result.push_back(value[index]);
        }
    }
    return result;
}

std::map<std::string, std::string> ParseForm(std::string_view body) {
    std::map<std::string, std::string> values;
    size_t start = 0;
    while (start <= body.size()) {
        const size_t end = body.find('&', start);
        const auto pair = body.substr(start, end == std::string_view::npos ? body.size() - start : end - start);
        const size_t equals = pair.find('=');
        const std::string key = UrlDecode(pair.substr(0, equals));
        const std::string value = equals == std::string_view::npos ? std::string{} : UrlDecode(pair.substr(equals + 1));
        if (!key.empty()) values[key] = value;
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return values;
}

std::string HttpResponse(int status, std::string_view reason, std::string_view contentType, std::string_view body) {
    std::ostringstream response;
    response << "HTTP/1.1 " << status << ' ' << reason << "\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Referrer-Policy: no-referrer\r\n"
        << "Connection: close\r\n\r\n";
    response << body;
    return response.str();
}

bool SendAll(SOCKET socket, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const int result = send(socket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (result <= 0) return false;
        sent += static_cast<size_t>(result);
    }
    return true;
}

bool ReceiveRequest(SOCKET socket, HttpRequest& request) {
    std::string data;
    data.reserve(4096);
    std::array<char, 4096> buffer{};
    size_t headerEnd = std::string::npos;
    size_t contentLength = 0;
    while (data.size() <= kMaximumRequestBytes) {
        const int received = recv(socket, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (received <= 0) return false;
        data.append(buffer.data(), static_cast<size_t>(received));
        if (headerEnd == std::string::npos) {
            headerEnd = data.find("\r\n\r\n");
            if (headerEnd == std::string::npos) continue;
            std::istringstream headers(data.substr(0, headerEnd));
            std::string requestLine;
            if (!std::getline(headers, requestLine)) return false;
            std::istringstream firstLine(requestLine);
            std::string target;
            std::string protocol;
            if (!(firstLine >> request.method >> target >> protocol)) return false;
            request.path = target.substr(0, target.find('?'));
            std::string line;
            while (std::getline(headers, line)) {
                line = Trim(line);
                const size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                request.headers[LowerAscii(Trim(line.substr(0, colon)))] = Trim(line.substr(colon + 1));
            }
            if (const auto found = request.headers.find("content-length"); found != request.headers.end()) {
                try { contentLength = static_cast<size_t>(std::stoull(found->second)); }
                catch (...) { return false; }
            }
            if (contentLength > kMaximumRequestBytes) return false;
        }
        if (headerEnd != std::string::npos && data.size() >= headerEnd + 4 + contentLength) {
            request.body = data.substr(headerEnd + 4, contentLength);
            return true;
        }
    }
    return false;
}

void SendError(SOCKET client, int status, std::string_view reason, std::string_view message) {
    SendAll(client, HttpResponse(status, reason, "text/plain; charset=utf-8", message));
}

bool IsExpectedHost(const HttpRequest& request) {
    const auto host = request.headers.find("host");
    if (host == request.headers.end()) return false;
    const std::string expected = "127.0.0.1:" + std::to_string(g_serverPort);
    return LowerAscii(host->second) == expected || LowerAscii(host->second) == "localhost:" + std::to_string(g_serverPort);
}

bool IsSameOrigin(const HttpRequest& request) {
    const auto origin = request.headers.find("origin");
    if (origin == request.headers.end()) return false;
    const std::string expected = "http://127.0.0.1:" + std::to_string(g_serverPort);
    const std::string alternate = "http://localhost:" + std::to_string(g_serverPort);
    return origin->second == expected || origin->second == alternate;
}

void HandleState(SOCKET client) {
    ConfigSnapshot snapshot;
    std::string error;
    if (!LoadSnapshot(snapshot, error)) {
        SendError(client, 500, "Internal Server Error", error);
        return;
    }
    const std::string body = MakeStateJson(snapshot);
    SendAll(client, HttpResponse(200, "OK", "application/json; charset=utf-8", body));
}

void HandleSave(SOCKET client, const HttpRequest& request) {
    if (!IsSameOrigin(request)) {
        SendError(client, 403, "Forbidden", "許可されていないアクセスです。");
        return;
    }
    const auto form = ParseForm(request.body);
    ConfigSnapshot current;
    std::string error;
    if (!LoadSnapshot(current, error)) {
        SendError(client, 500, "Internal Server Error", error);
        return;
    }
    const auto expectedVersion = form.find("version");
    if (expectedVersion == form.end() || expectedVersion->second != current.version) {
        SendError(client, 409, "Conflict", "AFXW.KEYが別の操作で変更されています。");
        return;
    }
    const auto deleteFile = form.find("deleteFile");
    if (deleteFile != form.end() && deleteFile->second == "1") {
        if (!DeleteFileW(g_configPath.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
            SendError(client, 500, "Internal Server Error", "AFXW.KEYを削除できません。");
            return;
        }
        ConfigSnapshot updated;
        if (!LoadSnapshot(updated, error)) {
            SendError(client, 500, "Internal Server Error", error);
            return;
        }
        const std::string body = "{\"deleted\":true,\"version\":\"" + JsonEscape(updated.version) + "\"}";
        SendAll(client, HttpResponse(200, "OK", "application/json; charset=utf-8", body));
        return;
    }
    const auto countValue = form.find("count");
    if (countValue == form.end()) {
        SendError(client, 400, "Bad Request", "保存する割り当てがありません。");
        return;
    }
    size_t count = 0;
    try { count = static_cast<size_t>(std::stoul(countValue->second)); }
    catch (...) {
        SendError(client, 400, "Bad Request", "割り当て件数が不正です。");
        return;
    }
    if (count > 3000) {
        SendError(client, 400, "Bad Request", "割り当て件数が上限を超えています。");
        return;
    }
    std::vector<Entry> entries;
    entries.reserve(count);
    for (size_t index = 0; index < count; ++index) {
        const std::string suffix = std::to_string(index);
        Entry entry;
        const auto mode = form.find("mode_" + suffix);
        const auto input = form.find("input_" + suffix);
        const auto kind = form.find("kind_" + suffix);
        const auto value = form.find("value_" + suffix);
        if (mode == form.end() || input == form.end() || kind == form.end() || value == form.end()) {
            SendError(client, 400, "Bad Request", "割り当てデータが不足しています。");
            return;
        }
        entry = {mode->second, input->second, kind->second, value->second};
        if (!IsValidEntry(entry, error) || !IsValidInputVirtualCode(entry.input, entry.mode, error) ||
            (entry.kind == "swap" && !IsValidVirtualCode(entry.value))) {
            SendError(client, 400, "Bad Request", error.empty() ? "使用できない仮想キーコードです。" : error);
            return;
        }
        if (std::any_of(entries.begin(), entries.end(), [&](const Entry& other) {
            return other.mode == entry.mode && other.input == entry.input;
        })) {
            SendError(client, 400, "Bad Request", "同じ入力キーへの割り当てが重複しています。");
            return;
        }
        entries.push_back(std::move(entry));
    }
    if (!WriteConfig(entries, error)) {
        SendError(client, 500, "Internal Server Error", error);
        return;
    }
    ConfigSnapshot updated;
    if (!LoadSnapshot(updated, error)) {
        SendError(client, 500, "Internal Server Error", error);
        return;
    }
    const std::string body = "{\"deleted\":false,\"version\":\"" + JsonEscape(updated.version) + "\"}";
    SendAll(client, HttpResponse(200, "OK", "application/json; charset=utf-8", body));
}

void HandleClient(SOCKET client) {
    DWORD timeout = 5000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    HttpRequest request;
    if (!ReceiveRequest(client, request)) {
        SendError(client, 400, "Bad Request", "HTTPリクエストを読み取れません。");
        return;
    }
    if (!IsExpectedHost(request)) {
        SendError(client, 403, "Forbidden", "許可されていない接続先です。");
        return;
    }
    if (request.method == "GET" && request.path == "/") {
        SendAll(client, HttpResponse(200, "OK", "text/html; charset=utf-8", g_html));
    } else if (request.method == "GET" && request.path == "/api/state") {
        HandleState(client);
    } else if (request.method == "POST" && request.path == "/api/save") {
        HandleSave(client, request);
    } else {
        SendError(client, 404, "Not Found", "見つかりません。");
    }
}

SOCKET StartServer(unsigned short& port) {
    SOCKET server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server == INVALID_SOCKET) return INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    InetPtonW(AF_INET, L"127.0.0.1", &address.sin_addr);
    if (bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
        listen(server, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(server);
        return INVALID_SOCKET;
    }
    int addressLength = sizeof(address);
    if (getsockname(server, reinterpret_cast<sockaddr*>(&address), &addressLength) == SOCKET_ERROR) {
        closesocket(server);
        return INVALID_SOCKET;
    }
    port = ntohs(address.sin_port);
    return server;
}

void ShowError(std::wstring_view message) {
    MessageBoxW(g_window, std::wstring(message).c_str(), L"あふｗ キー設定", MB_OK | MB_ICONERROR);
}

bool WaitForExistingWindow(HANDLE mapping, HWND& window) {
    auto* state = static_cast<const SharedApplicationState*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(SharedApplicationState)));
    if (!state) return false;
    for (int attempt = 0; attempt < 50; ++attempt) {
        const LONG64 current = state->window;
        const HWND currentWindow = reinterpret_cast<HWND>(static_cast<INT_PTR>(current));
        if (currentWindow && IsWindow(currentWindow)) {
            window = currentWindow;
            UnmapViewOfFile(state);
            return true;
        }
        Sleep(100);
    }
    UnmapViewOfFile(state);
    return false;
}

void FocusWindow(HWND window) {
    if (!IsWindow(window)) return;
    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    if (!SetForegroundWindow(window)) {
        FLASHWINFO flash{};
        flash.cbSize = sizeof(flash);
        flash.hwnd = window;
        flash.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
        flash.uCount = 3;
        FlashWindowEx(&flash);
    }
}

struct AfxwWindowSearch {
    std::vector<HWND> windows;
};

BOOL CALLBACK FindAfxwWindows(HWND window, LPARAM parameter) {
    auto* search = reinterpret_cast<AfxwWindowSearch*>(parameter);
    wchar_t className[256]{};
    if (GetClassNameW(window, className, static_cast<int>(std::size(className))) > 0 &&
        wcscmp(className, kAfxwWindowClassName) == 0) {
        try {
            search->windows.push_back(window);
        } catch (...) {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL CALLBACK FindAfxwConfigWindow(HWND window, LPARAM parameter) {
    auto* found = reinterpret_cast<bool*>(parameter);
    wchar_t className[256]{};
    if (GetClassNameW(window, className, static_cast<int>(std::size(className))) > 0 &&
        wcscmp(className, kAfxwConfigWindowClassName) == 0) {
        *found = true;
    }
    return TRUE;
}

bool IsAfxwConfigWindowOpen() {
    bool found = false;
    if (!EnumWindows(FindAfxwConfigWindow, reinterpret_cast<LPARAM>(&found))) return true;
    return found;
}

bool IsSamePath(std::wstring_view left, std::wstring_view right) {
    return left.size() <= INT_MAX && right.size() <= INT_MAX &&
        CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
            right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool FindSingleAfxwWindow(HWND& window, HANDLE& process, std::wstring& executablePath,
    std::wstring& workingDirectory) {
    const std::filesystem::path targetPath = g_configPath.parent_path() / L"afxw.exe";
    std::error_code fileError;
    if (!std::filesystem::is_regular_file(targetPath, fileError) || fileError) return false;

    AfxwWindowSearch search;
    if (!EnumWindows(FindAfxwWindows, reinterpret_cast<LPARAM>(&search)) || search.windows.size() != 1) return false;

    DWORD processId = 0;
    if (GetWindowThreadProcessId(search.windows.front(), &processId) == 0 || processId == 0) return false;
    HANDLE processHandle = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!processHandle) return false;

    std::wstring processPath(32768, L'\0');
    DWORD processPathLength = static_cast<DWORD>(processPath.size());
    if (!QueryFullProcessImageNameW(processHandle, 0, processPath.data(), &processPathLength)) {
        CloseHandle(processHandle);
        return false;
    }
    processPath.resize(processPathLength);

    const std::wstring targetPathString = targetPath.lexically_normal().wstring();
    if (!IsSamePath(processPath, targetPathString)) {
        CloseHandle(processHandle);
        return false;
    }

    window = search.windows.front();
    process = processHandle;
    executablePath = targetPathString;
    workingDirectory = targetPath.parent_path().wstring();
    return true;
}

bool LaunchAfxw(const std::wstring& executablePath, const std::wstring& workingDirectory) {
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", executablePath.c_str(), nullptr,
        workingDirectory.c_str(), SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
}

void RestartAfxwAfterClose(HWND window, HANDLE process, std::wstring executablePath,
    std::wstring workingDirectory) {
    if (IsAfxwConfigWindowOpen()) {
        CloseHandle(process);
        g_restartInProgress.store(false);
        return;
    }

    DWORD windowProcessId = 0;
    GetWindowThreadProcessId(window, &windowProcessId);
    const DWORD processId = GetProcessId(process);
    const bool closePosted = processId != 0 && windowProcessId == processId &&
        PostMessageW(window, WM_CLOSE, 0, 0) != FALSE;
    const DWORD waitResult = closePosted
        ? WaitForSingleObject(process, kAfxwShutdownTimeoutMilliseconds)
        : WaitForSingleObject(process, 0);
    if (waitResult == WAIT_OBJECT_0) {
        LaunchAfxw(executablePath, workingDirectory);
    }
    CloseHandle(process);
    g_restartInProgress.store(false);
}

void RequestAfxwRestart() {
    bool expected = false;
    if (!g_restartInProgress.compare_exchange_strong(expected, true)) return;
    if (g_restartThread.joinable()) g_restartThread.join();

    HWND window = nullptr;
    HANDLE process = nullptr;
    std::wstring executablePath;
    std::wstring workingDirectory;
    if (!FindSingleAfxwWindow(window, process, executablePath, workingDirectory)) {
        g_restartInProgress.store(false);
        return;
    }

    try {
        g_restartThread = std::thread(RestartAfxwAfterClose, window, process,
            std::move(executablePath), std::move(workingDirectory));
    } catch (...) {
        CloseHandle(process);
        g_restartInProgress.store(false);
    }
}

bool CheckWebView2Runtime() {
    LPWSTR version = nullptr;
    const HRESULT result = GetAvailableCoreWebView2BrowserVersionString(nullptr, &version);
    const bool available = SUCCEEDED(result) && version != nullptr;
    if (version) CoTaskMemFree(version);
    if (available) return true;

    const int choice = MessageBoxW(nullptr,
        L"Microsoft Edge WebView2 Runtimeが見つかりません。\r\n"
        L"Runtimeをインストールしてから、あらためて起動してください。\r\n\r\n"
        L"ダウンロードページを開きますか？\r\n"
        L"https://developer.microsoft.com/microsoft-edge/webview2/",
        L"あふｗ キー設定", MB_YESNO | MB_ICONWARNING | MB_SETFOREGROUND);
    if (choice == IDYES) {
        ShellExecuteW(nullptr, L"open", L"https://developer.microsoft.com/microsoft-edge/webview2/",
            nullptr, nullptr, SW_SHOWNORMAL);
    }
    return false;
}

bool PrepareWebView2UserDataPath() {
    PWSTR localAppData = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)) || !localAppData) {
        return false;
    }
    g_webViewUserDataPath = (std::filesystem::path(localAppData) / L"AfxKeyConfigServer" / L"WebView2").wstring();
    CoTaskMemFree(localAppData);
    std::error_code error;
    std::filesystem::create_directories(g_webViewUserDataPath, error);
    return !error;
}

void ServerLoop() {
    while (!g_serverStop.load()) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(g_serverSocket, &readSet);
        timeval timeout{0, 200000};
        const int ready = select(0, &readSet, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) {
            if (!g_serverStop.load()) Sleep(100);
            continue;
        }
        if (ready <= 0 || !FD_ISSET(g_serverSocket, &readSet)) continue;
        SOCKET client = accept(g_serverSocket, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        HandleClient(client);
        shutdown(client, SD_SEND);
        closesocket(client);
    }
}

void ResizeWebView() {
    if (!g_webViewController || !g_window) return;
    RECT bounds{};
    GetClientRect(g_window, &bounds);
    g_webViewController->put_Bounds(bounds);
}

void InitializeWebView(HWND window) {
    const HRESULT result = CreateCoreWebView2EnvironmentWithOptions(nullptr, g_webViewUserDataPath.c_str(), nullptr,
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [window](HRESULT environmentResult, ICoreWebView2Environment* environment) -> HRESULT {
                if (FAILED(environmentResult) || !environment) {
                    ShowError(L"WebView2 Runtimeを初期化できませんでした。");
                    DestroyWindow(window);
                    return S_OK;
                }
                g_webViewEnvironment = environment;
                const HRESULT controllerResult = environment->CreateCoreWebView2Controller(window,
                    Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [window](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                            if (FAILED(result) || !controller) {
                                ShowError(L"設定画面を作成できませんでした。");
                                DestroyWindow(window);
                                return S_OK;
                            }
                            g_webViewController = controller;
                            if (FAILED(controller->get_CoreWebView2(&g_webView)) || !g_webView) {
                                ShowError(L"WebView2の画面を取得できませんでした。");
                                DestroyWindow(window);
                                return S_OK;
                            }

                            Microsoft::WRL::ComPtr<ICoreWebView2Controller4> controller4;
                            if (FAILED(controller->QueryInterface(IID_PPV_ARGS(&controller4))) ||
                                FAILED(controller4->put_AllowExternalDrop(FALSE))) {
                                ShowError(L"WebView2の外部ファイルドロップを設定できませんでした。");
                                DestroyWindow(window);
                                return S_OK;
                            }
                            RegisterWebViewChildDropTargets(window);

                            EventRegistrationToken messageToken{};
                            HRESULT eventResult = g_webView->add_WebMessageReceived(
                                Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                    [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                                        LPWSTR message = nullptr;
                                        if (SUCCEEDED(args->TryGetWebMessageAsString(&message)) && message) {
                                            const std::wstring_view text(message);
                                            if (text.starts_with(L"drop-target|")) {
                                                RECT clientRect{};
                                                POINT screenOrigin{};
                                                if (ParseDropTargetMessage(text, clientRect) &&
                                                    clientRect.right > clientRect.left && clientRect.bottom > clientRect.top &&
                                                    ClientToScreen(g_window, &screenOrigin)) {
                                                    OffsetRect(&clientRect, screenOrigin.x, screenOrigin.y);
                                                    g_commandDropTargetRect = clientRect;
                                                    g_commandDropTargetVisible = true;
                                                } else {
                                                    SetRectEmpty(&g_commandDropTargetRect);
                                                    g_commandDropTargetVisible = false;
                                                }
                                            } else if (wcscmp(message, L"dirty") == 0) {
                                                g_isDirty = true;
                                            } else if (wcscmp(message, L"clean") == 0) {
                                                g_isDirty = false;
                                            } else if (wcscmp(message, L"restart-afxw") == 0) {
                                                RequestAfxwRestart();
                                            }
                                            CoTaskMemFree(message);
                                        }
                                        return S_OK;
                                    }).Get(), &messageToken);
                            if (FAILED(eventResult)) {
                                ShowError(L"画面状態の通知を設定できませんでした。");
                                DestroyWindow(window);
                                return S_OK;
                            }

                            EventRegistrationToken navigationToken{};
                            eventResult = g_webView->add_NavigationCompleted(
                                Microsoft::WRL::Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                    [window](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT {
                                        RegisterWebViewChildDropTargets(window);
                                        return S_OK;
                                    }).Get(), &navigationToken);
                            if (FAILED(eventResult)) {
                                ShowError(L"画面のナビゲーション通知を設定できませんでした。");
                                DestroyWindow(window);
                                return S_OK;
                            }

                            EventRegistrationToken dialogToken{};
                            eventResult = g_webView->add_ScriptDialogOpening(
                                Microsoft::WRL::Callback<ICoreWebView2ScriptDialogOpeningEventHandler>(
                                    [window](ICoreWebView2*, ICoreWebView2ScriptDialogOpeningEventArgs* args) -> HRESULT {
                                        COREWEBVIEW2_SCRIPT_DIALOG_KIND kind{};
                                        if (FAILED(args->get_Kind(&kind))) return S_OK;
                                        LPWSTR message = nullptr;
                                        args->get_Message(&message);
                                        if (kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT) {
                                            MessageBoxW(window, message ? message : L"", L"あふｗ キー設定", MB_OK | MB_ICONINFORMATION);
                                            args->Accept();
                                        } else if (kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM) {
                                            if (MessageBoxW(window, message ? message : L"続行しますか？",
                                                L"あふｗ キー設定", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                                                args->Accept();
                                            }
                                        }
                                        if (message) CoTaskMemFree(message);
                                        return S_OK;
                                    }).Get(), &dialogToken);
                            if (FAILED(eventResult)) {
                                ShowError(L"画面ダイアログを設定できませんでした。");
                                DestroyWindow(window);
                                return S_OK;
                            }

                            ResizeWebView();
                            controller->put_IsVisible(TRUE);
                            g_webViewReady = true;
                            const std::wstring url = L"http://127.0.0.1:" + std::to_wstring(g_serverPort) + L"/";
                            const HRESULT navigationResult = g_webView->Navigate(url.c_str());
                            if (FAILED(navigationResult)) {
                                ShowError(L"設定画面を読み込めませんでした。");
                                DestroyWindow(window);
                                return S_OK;
                            }
                            if (g_closePending) PostMessageW(window, WM_CLOSE, 0, 0);
                            return S_OK;
                        }).Get());
                if (FAILED(controllerResult)) {
                    ShowError(L"WebView2の画面を作成できませんでした。");
                    DestroyWindow(window);
                }
                return S_OK;
            }).Get());
    if (FAILED(result)) {
        ShowError(L"WebView2 Runtimeを初期化できませんでした。");
        DestroyWindow(window);
    }
}

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_SIZE:
        ResizeWebView();
        return 0;
    case WM_CLOSE:
        if (!g_webViewReady) {
            g_closePending = true;
            return 0;
        }
        if (g_isDirty && MessageBoxW(window,
            L"保存していない変更があります。変更を破棄して終了しますか？",
            L"あふｗ キー設定", MB_YESNO | MB_ICONWARNING) != IDYES) {
            return 0;
        }
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        UnregisterWindowDropTargets();
        if (g_sharedState) InterlockedExchange64(&g_sharedState->window, 0);
        g_serverStop.store(true);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void StopServer() {
    g_serverStop.store(true);
    if (g_serverThread.joinable()) g_serverThread.join();
    if (g_serverSocket != INVALID_SOCKET) {
        closesocket(g_serverSocket);
        g_serverSocket = INVALID_SOCKET;
    }
}

int RunApplication() {
    wchar_t executablePath[32768]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, executablePath, static_cast<DWORD>(std::size(executablePath)));
    if (pathLength == 0 || pathLength >= std::size(executablePath)) {
        ShowError(L"実行ファイルの場所を取得できません。");
        return 1;
    }
    g_configPath = std::filesystem::path(executablePath).parent_path() / L"AFXW.KEY";
    g_html = ReadResource(kHtmlResource);
    LoadCatalog();
    if (g_html.empty() || g_catalog.empty()) {
        ShowError(L"画面またはキー一覧を読み込めません。アプリケーションを再ビルドしてください。");
        return 1;
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (!mutex) {
        ShowError(L"多重起動を確認するためのWindowsオブジェクトを作成できません。");
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HANDLE mapping = nullptr;
        for (int attempt = 0; attempt < 50 && !mapping; ++attempt) {
            mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, kApplicationMappingName);
            if (!mapping) Sleep(100);
        }
        HWND existingWindow = nullptr;
        const bool ready = mapping && WaitForExistingWindow(mapping, existingWindow);
        if (mapping) CloseHandle(mapping);
        if (ready) FocusWindow(existingWindow);
        else ShowError(L"起動中の設定画面を前面にできませんでした。少し待ってから再実行してください。");
        CloseHandle(mutex);
        return ready ? 0 : 1;
    }

    const HRESULT comResult = OleInitialize(nullptr);
    if (FAILED(comResult)) {
        ShowError(L"WebView2を初期化するためのCOMを開始できません。");
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    if (!CheckWebView2Runtime()) {
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    if (!PrepareWebView2UserDataPath()) {
        ShowError(L"WebView2のユーザーデータ保存先を準備できません。");
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }

    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
        sizeof(SharedApplicationState), kApplicationMappingName);
    if (!mapping) {
        ShowError(L"設定画面情報を作成できません。");
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    g_sharedState = static_cast<SharedApplicationState*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS,
        0, 0, sizeof(SharedApplicationState)));
    if (!g_sharedState) {
        ShowError(L"設定画面情報を初期化できません。");
        CloseHandle(mapping);
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    InterlockedExchange(&g_sharedState->port, 0);
    InterlockedExchange64(&g_sharedState->window, 0);

    WSADATA winsock{};
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        ShowError(L"Windowsソケットを初期化できません。");
        UnmapViewOfFile(g_sharedState);
        g_sharedState = nullptr;
        CloseHandle(mapping);
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    g_serverSocket = StartServer(g_serverPort);
    if (g_serverSocket == INVALID_SOCKET) {
        ShowError(L"ローカルWebサーバーを起動できません。");
        WSACleanup();
        UnmapViewOfFile(g_sharedState);
        g_sharedState = nullptr;
        CloseHandle(mapping);
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    InterlockedExchange(&g_sharedState->port, g_serverPort);
    try {
        g_serverStop.store(false);
        g_serverThread = std::thread(ServerLoop);
    } catch (...) {
        ShowError(L"ローカルWebサーバーの処理を開始できません。");
        closesocket(g_serverSocket);
        g_serverSocket = INVALID_SOCKET;
        WSACleanup();
        UnmapViewOfFile(g_sharedState);
        g_sharedState = nullptr;
        CloseHandle(mapping);
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }

    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.hInstance = instance;
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    windowClass.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&windowClass)) {
        ShowError(L"設定画面のウィンドウを登録できません。");
        StopServer();
        WSACleanup();
        UnmapViewOfFile(g_sharedState);
        g_sharedState = nullptr;
        CloseHandle(mapping);
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }

    g_window = CreateWindowExW(0, kWindowClassName, L"あふｗ キー設定",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1400, 900,
        nullptr, nullptr, instance, nullptr);
    if (!g_window) {
        ShowError(L"設定画面のウィンドウを作成できません。");
        StopServer();
        WSACleanup();
        UnregisterClassW(kWindowClassName, instance);
        UnmapViewOfFile(g_sharedState);
        g_sharedState = nullptr;
        CloseHandle(mapping);
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    if (FAILED(RegisterWindowDropTarget(g_window))) {
        ShowError(L"ファイルドロップを初期化できません。");
        DestroyWindow(g_window);
        StopServer();
        WSACleanup();
        UnregisterClassW(kWindowClassName, instance);
        UnmapViewOfFile(g_sharedState);
        g_sharedState = nullptr;
        CloseHandle(mapping);
        OleUninitialize();
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        return 1;
    }
    InterlockedExchange64(&g_sharedState->window,
        static_cast<LONG64>(reinterpret_cast<INT_PTR>(g_window)));
    ShowWindow(g_window, SW_SHOW);
    UpdateWindow(g_window);
    InitializeWebView(g_window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    if (g_restartThread.joinable()) g_restartThread.join();
    StopServer();
    WSACleanup();
    if (g_webViewController) g_webViewController->Close();
    g_webView.Reset();
    g_webViewController.Reset();
    g_webViewEnvironment.Reset();
    if (g_sharedState) {
        UnmapViewOfFile(g_sharedState);
        g_sharedState = nullptr;
    }
    UnregisterClassW(kWindowClassName, instance);
    CloseHandle(mapping);
    OleUninitialize();
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return 0;
}

}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    return RunApplication();
}
