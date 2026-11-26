#define NOMINMAX
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "settings.h"
#include "i18n.h"
#include "webui_server/json.h"
#include "webui_server/fmod_ops.h"
#include "webui_server/watcher.h"

namespace {

constexpr const char *kAppVersion = "1.2.1";
constexpr int kDefaultPort = 19840;
constexpr UINT kTrayCallbackMsg = WM_APP + 42;
constexpr UINT kTrayIconId = 1001;
constexpr UINT kCmdOpenApp = 2001;
constexpr UINT kCmdOpenBrowser = 2002;
constexpr UINT kCmdToggleWatch = 2003;
constexpr UINT kCmdExit = 2004;

struct RunningInstanceInfo {
    DWORD magic;
    DWORD pid;
    int port;
};
constexpr DWORD kInstanceMagic = 0x4C415755; // "LAWU"

static std::atomic<bool> gRunning{ true };
static SOCKET gListenSock = INVALID_SOCKET;
static HWND gTrayHwnd = nullptr;
static int gBoundPort = 0;
static std::string gCsrfToken;
static std::wstring gRootDir;
static std::wstring gWebUiDir;
static std::mutex gConfigMutex;
static std::mutex gLangMutex;

static webui::fmod::AudioController gAudio;
static std::unique_ptr<webui::watcher::StandaloneController> gWatcher;

// Write UTF-8 to stdout handle (works in both console and redirected pipe modes)
void writeStdout(const std::string &text) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, text.data(), DWORD(text.size()), &written, nullptr);
}

void writeStderr(const std::string &text) {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, text.data(), DWORD(text.size()), &written, nullptr);
}

std::string generateRandomHexToken(size_t numBytes = 24) {
    std::vector<unsigned char> buf(numBytes, 0);
    if (BCryptGenRandom(nullptr, buf.data(), ULONG(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        // Fallback mixing QPC + PID + tick
        LARGE_INTEGER qpc = {};
        QueryPerformanceCounter(&qpc);
        uint64_t seed = uint64_t(qpc.QuadPart) ^ (uint64_t(GetCurrentProcessId()) << 32) ^ GetTickCount64();
        for (size_t i = 0; i < numBytes; ++i) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = static_cast<unsigned char>(seed >> 56);
        }
    }
    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(numBytes * 2);
    for (unsigned char b : buf) {
        out.push_back(hex[(b >> 4) & 0xF]);
        out.push_back(hex[b & 0xF]);
    }
    return out;
}

std::wstring ensureTrailingSlash(std::wstring dir) {
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir.push_back(L'\\');
    return dir;
}

std::wstring stripTrailingSlash(std::wstring dir) {
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    return dir;
}

bool dirExists(const std::wstring &path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool fileExists(const std::wstring &path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool readFileBytes(const std::wstring &path, std::string &out, size_t maxBytes = 4 * 1024 * 1024) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0 || uint64_t(sz.QuadPart) > maxBytes) {
        CloseHandle(f);
        return false;
    }
    out.assign(size_t(sz.QuadPart), '\0');
    DWORD total = 0;
    while (total < out.size()) {
        DWORD chunk = 0;
        if (!ReadFile(f, out.data() + total, DWORD(out.size() - total), &chunk, nullptr) || chunk == 0) {
            CloseHandle(f);
            return false;
        }
        total += chunk;
    }
    CloseHandle(f);
    return true;
}

bool writeFileAtomic(const std::wstring &targetPath, const std::string &data, std::string &errorOut) {
    std::wstring tmpPath = targetPath + L".tmp";
    HANDLE f = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        errorOut = "Cannot open temporary file for writing (Win32 error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    DWORD written = 0;
    bool ok = WriteFile(f, data.data(), DWORD(data.size()), &written, nullptr) && written == data.size();
    if (ok) ok = FlushFileBuffers(f) != FALSE;
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(tmpPath.c_str());
        errorOut = "Failed to flush temporary file.";
        return false;
    }
    // Retry briefly in case asio_backend.exe watchSettings holds a transient snapshot handle.
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (MoveFileExW(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) {
            DeleteFileW(tmpPath.c_str());
            errorOut = "MoveFileExW failed (Win32 error " + std::to_string(err) + ")";
            return false;
        }
        Sleep(15);
    }
    DeleteFileW(tmpPath.c_str());
    errorOut = "File busy during atomic replace.";
    return false;
}

std::string formatConfigIni(const asio::Settings &s) {
    char buf[512];
    snprintf(buf, sizeof(buf),
             "[Config]\r\nBuffer Size = %d\r\nASIO Driver ID = %d\r\nSample Rate = %d\r\nOutput Volume = %d\r\nDebug Log = %d\r\nContract Mode = %d\r\n",
             s.buffer, s.driver, s.rate, s.volume, s.debug, s.contractMode);
    return std::string(buf);
}

bool validateSettingsStruct(const asio::Settings &s, std::string &errorOut) {
    asio::Settings parsed;
    return asio::parseSettings(formatConfigIni(s), parsed, errorOut);
}

bool saveConfigIni(const asio::Settings &s, bool writeConfiguredMarker, std::string &errorOut) {
    std::lock_guard<std::mutex> lock(gConfigMutex);
    if (!validateSettingsStruct(s, errorOut)) return false;
    std::wstring path = gRootDir + L"config.ini";
    if (!writeFileAtomic(path, formatConfigIni(s), errorOut)) return false;
    if (writeConfiguredMarker) {
        std::string markerErr;
        writeFileAtomic(gRootDir + L".asio-device-configured", "configured\n", markerErr);
    }
    return true;
}

void readCurrentConfig(asio::Settings &out, bool &valid, bool &filePresent, std::string &errorOut) {
    std::lock_guard<std::mutex> lock(gConfigMutex);
    out = asio::Settings{};
    std::wstring path = gRootDir + L"config.ini";
    filePresent = fileExists(path);
    errorOut.clear();
    valid = asio::loadSettings(path, out, errorOut);
}

// Launch standalone desktop app window (Edge/Chrome --app mode) with graceful fallback to default browser.
bool openClientWindow(int port, bool forceDefaultBrowser = false) {
    std::wstring url = L"http://127.0.0.1:" + std::to_wstring(port) + L"/";
    if (!forceDefaultBrowser) {
        std::vector<std::wstring> browsers;
        auto addIfEnv = [&](const wchar_t *envName, const wchar_t *relPath) {
            wchar_t base[MAX_PATH] = {};
            if (GetEnvironmentVariableW(envName, base, MAX_PATH) > 0) {
                std::wstring full = std::wstring(base) + relPath;
                if (fileExists(full)) browsers.push_back(full);
            }
        };
        addIfEnv(L"ProgramFiles(x86)", L"\\Microsoft\\Edge\\Application\\msedge.exe");
        addIfEnv(L"ProgramFiles", L"\\Microsoft\\Edge\\Application\\msedge.exe");
        addIfEnv(L"LOCALAPPDATA", L"\\Microsoft\\Edge\\Application\\msedge.exe");
        addIfEnv(L"ProgramFiles", L"\\Google\\Chrome\\Application\\chrome.exe");
        addIfEnv(L"ProgramFiles(x86)", L"\\Google\\Chrome\\Application\\chrome.exe");
        addIfEnv(L"LOCALAPPDATA", L"\\Google\\Chrome\\Application\\chrome.exe");

        for (const auto &exe : browsers) {
            std::wstring cmd = L"\"" + exe + L"\" --app=\"" + url + L"\" --window-size=1180,780 --new-window";
            STARTUPINFOW si = {};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi = {};
            if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                return true;
            }
        }
    }
    HINSTANCE res = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
}

// Programmatically render a crisp 32x32 ARGB icon (no .ico resource file required).
HICON createBrandTrayIcon() {
    const int w = 32, h = 32;
    BITMAPV5HEADER bi = {};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = w;
    bi.bV5Height = -h;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void *bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP colorBmp = CreateDIBSection(screen, reinterpret_cast<BITMAPINFO *>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!colorBmp || !bits) return LoadIconW(nullptr, MAKEINTRESOURCEW(32512));

    auto *px = static_cast<uint32_t *>(bits);
    auto setPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x < 0 || x >= w || y < 0 || y >= h) return;
        px[y * w + x] = (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
    };

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float dx = (x + 0.5f) - 16.0f;
            float dy = (y + 0.5f) - 16.0f;
            float dist = std::sqrt(dx * dx + dy * dy);
            if (dist <= 14.8f) {
                // Dark studio circle with pink/magenta ring & crisp inner wave bars
                if (dist >= 11.4f && dist <= 14.2f) {
                    setPx(x, y, 244, 63, 140, 255); // osu-rose ring
                } else if (dist < 11.4f) {
                    setPx(x, y, 16, 18, 26, 255); // obsidian core
                } else {
                    setPx(x, y, 244, 63, 140, 140); // soft AA edge
                }
            } else {
                setPx(x, y, 0, 0, 0, 0);
            }
        }
    }
    // Draw 3 crisp equalizer bars inside
    auto drawBar = [&](int cx, int halfH, uint8_t r, uint8_t g, uint8_t b) {
        for (int y = 16 - halfH; y <= 16 + halfH; ++y)
            for (int x = cx - 1; x <= cx + 1; ++x)
                setPx(x, y, r, g, b, 255);
    };
    drawBar(10, 4, 244, 114, 182);
    drawBar(16, 7, 255, 255, 255);
    drawBar(22, 5, 56, 189, 248);

    HBITMAP maskBmp = CreateBitmap(w, h, 1, 1, nullptr);
    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmMask = maskBmp;
    ii.hbmColor = colorBmp;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(colorBmp);
    DeleteObject(maskBmp);
    return icon ? icon : LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
}

void showTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    bool zh = false;
    {
        std::lock_guard<std::mutex> lock(gLangMutex);
        zh = (asio::i18n::language == "zh-CN" || asio::i18n::language == "zh-TW");
    }
    auto snap = gWatcher ? gWatcher->snapshot() : webui::watcher::WatcherSnapshot{};
    bool watching = (snap.state == "watching" || snap.state == "attaching" || snap.state == "ready");

    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"Lazer Hitsound ASIO v1.2.1");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdOpenApp, zh ? L"\u6253\u5f00\u63a7\u5236\u9762\u677f (App)" : L"Open Control Center");
    AppendMenuW(menu, MF_STRING, kCmdOpenBrowser, zh ? L"\u5728\u6d4f\u89c8\u5668\u4e2d\u6253\u5f00" : L"Open in Browser");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (watching) {
        AppendMenuW(menu, MF_STRING, kCmdToggleWatch, zh ? L"\u505c\u6b62\u76d1\u542c" : L"Stop Watching");
    } else {
        AppendMenuW(menu, MF_STRING, kCmdToggleWatch, zh ? L"\u542f\u52a8\u76d1\u542c (osu!.exe)" : L"Start Watching (osu!.exe)");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, zh ? L"\u9000\u51fa" : L"Exit");

    POINT pt = {};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd == kCmdOpenApp) {
        openClientWindow(gBoundPort, false);
    } else if (cmd == kCmdOpenBrowser) {
        openClientWindow(gBoundPort, true);
    } else if (cmd == kCmdToggleWatch && gWatcher) {
        if (watching) gWatcher->stop();
        else {
            std::string err;
            gWatcher->start(snap.targetProcess, snap.diagnosticsOptIn, 0, err);
        }
    } else if (cmd == kCmdExit) {
        gRunning = false;
        if (gListenSock != INVALID_SOCKET) {
            closesocket(gListenSock);
            gListenSock = INVALID_SOCKET;
        }
        PostQuitMessage(0);
    }
}

LRESULT CALLBACK trayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kTrayCallbackMsg) {
        if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) {
            openClientWindow(gBoundPort, false);
        } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            showTrayMenu(hwnd);
        }
        return 0;
    }
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        gRunning = false;
        if (gListenSock != INVALID_SOCKET) {
            closesocket(gListenSock);
            gListenSock = INVALID_SOCKET;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- HTTP Utilities ----

struct HttpRequest {
    std::string method;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers; // lowercase keys
    std::string body;
};

std::string toLowerAscii(std::string s) {
    for (char &c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}

std::string urlDecode(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            char hex[3] = { in[i + 1], in[i + 2], 0 };
            char *end = nullptr;
            long v = strtol(hex, &end, 16);
            if (end == hex + 2) {
                out.push_back(char(v));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

std::map<std::string, std::string> parseQuery(const std::string &q) {
    std::map<std::string, std::string> out;
    size_t pos = 0;
    while (pos < q.size()) {
        size_t amp = q.find('&', pos);
        if (amp == std::string::npos) amp = q.size();
        std::string pair = q.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            out[urlDecode(pair.substr(0, eq))] = urlDecode(pair.substr(eq + 1));
        } else if (!pair.empty()) {
            out[urlDecode(pair)] = "";
        }
        pos = amp + 1;
    }
    return out;
}

bool sendAll(SOCKET s, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, int(std::min<size_t>(len - sent, 65536)), 0);
        if (n <= 0) return false;
        sent += size_t(n);
    }
    return true;
}

bool sendHttpResponse(SOCKET s, int code, const char *statusText, const char *contentType, const std::string &body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << statusText << "\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store, no-cache, must-revalidate\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "X-Frame-Options: DENY\r\n"
        << "Connection: close\r\n\r\n";
    std::string hdr = oss.str();
    return sendAll(s, hdr.data(), hdr.size()) && (body.empty() || sendAll(s, body.data(), body.size()));
}

bool sendJson(SOCKET s, int code, const char *statusText, const std::string &jsonBody) {
    return sendHttpResponse(s, code, statusText, "application/json; charset=utf-8", jsonBody);
}

bool sendJsonError(SOCKET s, int code, const char *statusText, const std::string &message, const std::string &errorCode = "") {
    webui::json::ObjectBuilder o;
    o.boolean("ok", false).str("error", message);
    if (!errorCode.empty()) o.str("code", errorCode);
    return sendJson(s, code, statusText, o.build());
}

bool readHttpRequest(SOCKET s, HttpRequest &req) {
    DWORD timeoutMs = 10000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeoutMs), sizeof(timeoutMs));
    std::string raw;
    raw.reserve(4096);
    char buf[4096];
    size_t headerEnd = std::string::npos;
    while (raw.size() < 65536) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        raw.append(buf, size_t(n));
        headerEnd = raw.find("\r\n\r\n");
        if (headerEnd != std::string::npos) break;
    }
    if (headerEnd == std::string::npos) return false;

    std::string headerPart = raw.substr(0, headerEnd);
    std::istringstream iss(headerPart);
    std::string reqLine;
    if (!std::getline(iss, reqLine)) return false;
    if (!reqLine.empty() && reqLine.back() == '\r') reqLine.pop_back();

    size_t sp1 = reqLine.find(' ');
    size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : reqLine.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    req.method = reqLine.substr(0, sp1);
    std::string target = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qpos = target.find('?');
    if (qpos != std::string::npos) {
        req.path = target.substr(0, qpos);
        req.query = target.substr(qpos + 1);
    } else {
        req.path = target;
    }

    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = toLowerAscii(line.substr(0, colon));
        std::string v = line.substr(colon + 1);
        size_t first = v.find_first_not_of(" \t");
        v = (first == std::string::npos) ? "" : v.substr(first);
        req.headers[k] = v;
    }

    size_t contentLength = 0;
    auto clIt = req.headers.find("content-length");
    if (clIt != req.headers.end()) {
        long long cl = strtoll(clIt->second.c_str(), nullptr, 10);
        if (cl < 0 || cl > 512 * 1024) return false;
        contentLength = size_t(cl);
    }
    req.body = raw.substr(headerEnd + 4);
    while (req.body.size() < contentLength) {
        int n = recv(s, buf, int(std::min<size_t>(sizeof(buf), contentLength - req.body.size())), 0);
        if (n <= 0) return false;
        req.body.append(buf, size_t(n));
    }
    if (req.body.size() > contentLength) req.body.resize(contentLength);
    return true;
}

bool isAllowedHost(const HttpRequest &req) {
    auto it = req.headers.find("host");
    if (it == req.headers.end()) return false;
    std::string host = toLowerAscii(it->second);
    std::string p = std::to_string(gBoundPort);
    return host == ("127.0.0.1:" + p) || host == ("localhost:" + p) || host == "127.0.0.1" || host == "localhost";
}

bool isAuthorizedMutation(const HttpRequest &req) {
    auto tok = req.headers.find("x-asio-token");
    if (tok == req.headers.end() || tok->second != gCsrfToken) return false;
    auto org = req.headers.find("origin");
    if (org != req.headers.end()) {
        std::string o = toLowerAscii(org->second);
        std::string p = std::to_string(gBoundPort);
        if (o != ("http://127.0.0.1:" + p) && o != ("http://localhost:" + p)) return false;
    }
    return true;
}

// ---- Serialization Helpers ----

std::string buildStateJson(bool includeRecentLogs = true) {
    asio::Settings cfg;
    bool cfgValid = false, cfgPresent = false;
    std::string cfgErr;
    readCurrentConfig(cfg, cfgValid, cfgPresent, cfgErr);

    std::string langCode;
    bool hasSavedLang = false;
    {
        std::lock_guard<std::mutex> lock(gLangMutex);
        langCode = asio::i18n::language;
        hasSavedLang = asio::i18n::hasSavedLanguage();
    }

    auto snap = gWatcher ? gWatcher->snapshot() : webui::watcher::WatcherSnapshot{};

    webui::json::ObjectBuilder cfgObj;
    cfgObj.num("buffer", cfg.buffer)
          .num("driver", cfg.driver)
          .num("rate", cfg.rate)
          .num("volume", cfg.volume)
          .num("debug", cfg.debug)
          .num("contractMode", cfg.contractMode)
          .boolean("valid", cfgValid)
          .boolean("present", cfgPresent)
          .str("error", cfgErr)
          .boolean("configuredMarker", fileExists(gRootDir + L".asio-device-configured"))
          .boolean("playbackTraceEnabled", fileExists(gRootDir + L"playback-trace.enabled"));

    int localesCount = 0;
    const wchar_t *locFiles[] = { L"zh-CN.lang", L"zh-TW.lang", L"en.lang", L"fr.lang", L"es.lang" };
    for (auto lf : locFiles) if (fileExists(gRootDir + L"locales\\" + lf)) ++localesCount;

    webui::json::ObjectBuilder integObj;
    integObj.boolean("configExe", fileExists(gRootDir + L"config.exe"))
            .boolean("backendExe", fileExists(gRootDir + L"asio_backend.exe"))
            .boolean("hookDll", fileExists(gRootDir + L"osu!asio_sound.dll"))
            .boolean("fmodDll", fileExists(gRootDir + L"fmod.dll"))
            .boolean("deviceCheckExe", fileExists(gRootDir + L"AsioDeviceCheck.exe"))
            .boolean("managedBridge", fileExists(gRootDir + L"managed\\Asio.ManagedBridge.dll") ||
                                      fileExists(gRootDir + L"managed\\bin\\Release\\net10.0\\Asio.ManagedBridge.dll"))
            .num("localesCount", localesCount);

    webui::json::ArrayBuilder stderrArr;
    for (const auto &l : snap.lastStderrTail) stderrArr.str(l);

    webui::json::ObjectBuilder watchObj;
    watchObj.str("state", snap.state)
            .str("targetProcess", snap.targetProcess)
            .boolean("diagnosticsOptIn", snap.diagnosticsOptIn)
            .boolean("externalWatcherRunning", snap.externalWatcherRunning)
            .unum("attachedPid", snap.attachedPid)
            .str("attachedExePath", snap.attachedExePath)
            .unum("attachCount", snap.attachCount)
            .boolean("ready", snap.ready)
            .str("contractVerdict", snap.contractVerdict)
            .str("deviceInfoLine", snap.deviceInfoLine)
            .str("bufferDurationLine", snap.bufferDurationLine)
            .str("lastEventMessage", snap.lastEventMessage)
            .str("lastError", snap.lastError)
            .num("lastExitCode", snap.lastExitCode)
            .raw("lastStderrTail", stderrArr.build())
            .str("currentStdoutLog", snap.currentStdoutLog)
            .str("currentStderrLog", snap.currentStderrLog)
            .str("currentManagedLog", snap.currentManagedLog)
            .unum("revision", snap.revision);

    const auto &t = snap.telemetry;
    webui::json::ObjectBuilder statsObj;
    statsObj.unum("samplesLoaded", t.samplesLoaded)
            .unum("playRequests", t.playRequests)
            .unum("starts", t.starts)
            .unum("finished", t.finished)
            .unum("missingSamples", t.missingSamples)
            .unum("staleRejected", t.staleRejected);

    webui::json::ObjectBuilder qLatObj;
    qLatObj.unum("count", t.queueLatencyCount)
           .real("p50", t.queueLatencyP50)
           .real("p95", t.queueLatencyP95)
           .real("max", t.queueLatencyMax);

    webui::json::ObjectBuilder teleObj;
    teleObj.boolean("liveMappingAvailable", t.liveMappingAvailable)
           .boolean("poolMappingAvailable", t.poolMappingAvailable)
           .num("liveStatus", t.liveStatus)
           .unum("liveError", t.liveError)
           .num("liveContractMode", t.liveContractMode)
           .num("liveContractStatus", t.liveContractStatus)
           .boolean("backendReady", t.backendReady)
           .boolean("hookAttached", t.hookAttached)
           .boolean("heartbeatFresh", t.heartbeatFresh)
           .boolean("hookHeartbeatFresh", t.hookHeartbeatFresh)
           .num("recoveryState", t.recoveryState)
           .str("recoveryStateName", t.recoveryStateName)
           .num("epoch", t.epoch)
           .num("recoveries", t.recoveries)
           .str("recoverySource", t.recoverySource)
           .str("recoveryStale", t.recoveryStale)
           .unum("recoveryAgeMs", t.recoveryAgeMs)
           .boolean("diagnosticsEnabled", t.diagnosticsEnabled)
           .num("queueDepth", t.queueDepth)
           .num("queueCapacity", t.queueCapacity)
           .num("stateLockWaitMaxUs", t.stateLockWaitMaxUs)
           .num("stateLockHoldMaxUs", t.stateLockHoldMaxUs)
           .num("nativeCallMaxUs", t.nativeCallMaxUs)
           .str("nativeCallMaxName", t.nativeCallMaxName)
           .raw("stats", statsObj.build())
           .raw("queueLatency", qLatObj.build());

    webui::json::ObjectBuilder root;
    root.boolean("ok", true)
        .str("version", kAppVersion)
        .num("port", gBoundPort)
        .str("rootDir", webui::watcher::wideToUtf8(stripTrailingSlash(gRootDir)))
        .str("language", langCode)
        .boolean("hasSavedLanguage", hasSavedLang)
        .raw("config", cfgObj.build())
        .raw("integrity", integObj.build())
        .raw("watcher", watchObj.build())
        .raw("telemetry", teleObj.build());

    if (includeRecentLogs && gWatcher) {
        webui::json::ArrayBuilder logsArr;
        for (const auto &entry : gWatcher->logsSince(0, 120)) {
            webui::json::ObjectBuilder lo;
            lo.unum("seq", entry.seq).str("stream", entry.stream).str("text", entry.text);
            logsArr.raw(lo.build());
        }
        root.raw("recentLogs", logsArr.build());
    }
    return root.build();
}

struct LogFileEntry {
    std::string name;
    std::string category; // stdout, stderr, managed, hook, other
    uint64_t bytes = 0;
    uint64_t modifiedUnixMs = 0;
    bool inRoot = false;
};

uint64_t fileTimeToUnixMs(const FILETIME &ft) {
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    if (uli.QuadPart < 116444736000000000ULL) return 0;
    return (uli.QuadPart - 116444736000000000ULL) / 10000ULL;
}

std::string classifyLogName(const std::string &name) {
    if (name.find(".stdout.log") != std::string::npos) return "stdout";
    if (name.find(".stderr.log") != std::string::npos) return "stderr";
    if (name.rfind("managed-", 0) == 0) return "managed";
    if (name == "asio_hook.log") return "hook";
    return "other";
}

std::vector<LogFileEntry> enumerateLogs() {
    std::vector<LogFileEntry> files;
    auto scanDir = [&](const std::wstring &dir, bool rootOnlyHook) {
        std::wstring pattern = rootOnlyHook ? (dir + L"asio_hook.log") : (dir + L"*.log");
        WIN32_FIND_DATAW fd = {};
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            LogFileEntry e;
            e.name = webui::watcher::wideToUtf8(fd.cFileName);
            e.category = classifyLogName(e.name);
            ULARGE_INTEGER sz;
            sz.LowPart = fd.nFileSizeLow;
            sz.HighPart = fd.nFileSizeHigh;
            e.bytes = sz.QuadPart;
            e.modifiedUnixMs = fileTimeToUnixMs(fd.ftLastWriteTime);
            e.inRoot = rootOnlyHook;
            files.push_back(std::move(e));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    scanDir(gRootDir + L"logs\\", false);
    scanDir(gRootDir, true);
    std::sort(files.begin(), files.end(), [](const LogFileEntry &a, const LogFileEntry &b) {
        return a.modifiedUnixMs > b.modifiedUnixMs;
    });
    return files;
}

bool resolveSafeLogPath(const std::string &name, std::wstring &outPath) {
    if (name.empty() || name.size() > 160) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"') return false;
    }
    if (name.find("..") != std::string::npos) return false;
    if (name.size() < 4 || name.substr(name.size() - 4) != ".log") return false;
    if (name == "asio_hook.log") {
        std::wstring p = gRootDir + L"asio_hook.log";
        if (fileExists(p)) { outPath = p; return true; }
    }
    std::wstring p = gRootDir + L"logs\\" + webui::watcher::utf8ToWide(name);
    if (fileExists(p)) { outPath = p; return true; }
    return false;
}

std::string buildContractInfoJson() {
    // Parse latest managed-*.log for Tier1/Tier2/Tier3 contract evidence
    auto logs = enumerateLogs();
    std::string latestManagedName;
    std::string verdict = "none";
    std::vector<std::string> tier1, tier2, tier3, summaryLines;
    for (const auto &l : logs) {
        if (l.category != "managed") continue;
        latestManagedName = l.name;
        std::wstring fullPath;
        std::string content;
        if (resolveSafeLogPath(l.name, fullPath) && readFileBytes(fullPath, content, 1024 * 1024)) {
            if (content.compare(0, 3, "\xEF\xBB\xBF") == 0) content.erase(0, 3);
            std::istringstream iss(content);
            std::string line;
            while (std::getline(iss, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.find("[Verified Contract]") != std::string::npos) { verdict = "verified"; summaryLines.push_back(line); }
                else if (line.find("[Compat/Adaptive]") != std::string::npos) { verdict = "adaptive"; summaryLines.push_back(line); }
                else if (line.find("[Contract Failed]") != std::string::npos) { verdict = "failed"; summaryLines.push_back(line); }
                else if (line.find("[Contract Tier1]") != std::string::npos) tier1.push_back(line);
                else if (line.find("[Contract Tier2]") != std::string::npos) tier2.push_back(line);
                else if (line.find("[Contract Tier3]") != std::string::npos) tier3.push_back(line);
            }
        }
        break;
    }

    // Try reading reviewedContracts summary from managed/audio-contract.json if present in repo
    webui::json::ArrayBuilder reviewedArr;
    bool loadedCatalog = false;
    std::string catalogText;
    if (readFileBytes(gRootDir + L"managed\\audio-contract.json", catalogText, 2 * 1024 * 1024)) {
        webui::json::Value doc;
        if (webui::json::parse(catalogText, doc)) {
            if (const auto *rc = doc.get("reviewedContracts"); rc && rc->type == webui::json::Value::Array) {
                for (const auto &item : rc->arrVal) {
                    std::string id, policy, gameVer, fwVer;
                    item.getString("id", id);
                    item.getString("policy", policy);
                    if (const auto *g = item.get("game")) g->getString("version", gameVer);
                    if (const auto *f = item.get("framework")) f->getString("version", fwVer);
                    webui::json::ObjectBuilder ro;
                    ro.str("id", id).str("policy", policy).str("gameVersion", gameVer).str("frameworkVersion", fwVer);
                    reviewedArr.raw(ro.build());
                }
                loadedCatalog = true;
            }
        }
    }
    if (!loadedCatalog) {
        // Canonical v1.2.1 reviewed pairs embedded in Asio.ManagedBridge.dll
        const char *pairs[][4] = {
            { "tachyon-2026-1026", "audio-v1", "2026.1026.0-tachyon", "2026.1019.0" },
            { "tachyon-2026-1110", "audio-v1", "2026.1110.0-tachyon", "2026.1030.0" }
        };
        for (const auto &p : pairs) {
            webui::json::ObjectBuilder ro;
            ro.str("id", p[0]).str("policy", p[1]).str("gameVersion", p[2]).str("frameworkVersion", p[3]);
            reviewedArr.raw(ro.build());
        }
    }

    auto toArr = [](const std::vector<std::string> &v) {
        webui::json::ArrayBuilder a;
        for (const auto &s : v) a.str(s);
        return a.build();
    };

    webui::json::ObjectBuilder lastLogObj;
    lastLogObj.str("file", latestManagedName)
              .str("verdict", verdict)
              .raw("summaryLines", toArr(summaryLines))
              .raw("tier1", toArr(tier1))
              .raw("tier2", toArr(tier2))
              .raw("tier3", toArr(tier3));

    webui::json::ObjectBuilder out;
    out.boolean("ok", true)
       .num("schemaVersion", 2)
       .num("projectionRevision", 2)
       .num("tier1RuleCount", 81)
       .num("tier2AnchorCount", 41)
       .str("hitsoundEnumRule", "OsuSetting.HitsoundVolume = 121 -> GameplayMixer.Volume.BindTo")
       .raw("reviewedContracts", reviewedArr.build())
       .raw("latestManagedLog", lastLogObj.build());
    return out.build();
}

const char *mimeTypeForPath(const std::string &path) {
    auto endsWith = [&](const char *ext) {
        size_t el = strlen(ext);
        return path.size() >= el && _stricmp(path.c_str() + path.size() - el, ext) == 0;
    };
    if (endsWith(".html")) return "text/html; charset=utf-8";
    if (endsWith(".css")) return "text/css; charset=utf-8";
    if (endsWith(".js")) return "application/javascript; charset=utf-8";
    if (endsWith(".svg")) return "image/svg+xml";
    if (endsWith(".json")) return "application/json; charset=utf-8";
    if (endsWith(".png")) return "image/png";
    if (endsWith(".ico")) return "image/x-icon";
    return "application/octet-stream";
}

// ---- HTTP Request Router ----

void handleSseClient(SOCKET client) {
    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream; charset=utf-8\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "X-Accel-Buffering: no\r\n\r\n";
    if (!sendAll(client, hdr, strlen(hdr))) return;

    unsigned long long lastLogSeq = 0;
    if (gWatcher) {
        auto initial = gWatcher->logsSince(0, 120);
        if (!initial.empty()) lastLogSeq = initial.back().seq;
    }

    // Immediate initial state push
    {
        std::string payload = "event: state\ndata: " + buildStateJson(true) + "\n\n";
        if (!sendAll(client, payload.data(), payload.size())) return;
    }

    int tick = 0;
    while (gRunning) {
        Sleep(350);
        ++tick;
        // Send any new live logs
        if (gWatcher) {
            auto delta = gWatcher->logsSince(lastLogSeq, 100);
            if (!delta.empty()) {
                lastLogSeq = delta.back().seq;
                webui::json::ArrayBuilder arr;
                for (const auto &entry : delta) {
                    webui::json::ObjectBuilder o;
                    o.unum("seq", entry.seq).str("stream", entry.stream).str("text", entry.text);
                    arr.raw(o.build());
                }
                std::string msg = "event: logs\ndata: " + arr.build() + "\n\n";
                if (!sendAll(client, msg.data(), msg.size())) return;
            }
        }
        // Push live telemetry & state snapshot regularly
        std::string stateMsg = "event: state\ndata: " + buildStateJson(false) + "\n\n";
        if (!sendAll(client, stateMsg.data(), stateMsg.size())) return;
    }
}

void handleClient(SOCKET client) {
    struct SockCloser {
        SOCKET s;
        ~SockCloser() { if (s != INVALID_SOCKET) closesocket(s); }
    } closer{ client };

    HttpRequest req;
    if (!readHttpRequest(client, req)) return;
    if (!isAllowedHost(req)) {
        sendJsonError(client, 403, "Forbidden", "Invalid Host header.");
        return;
    }

    // SSE stream
    if (req.method == "GET" && req.path == "/api/events") {
        handleSseClient(client);
        return;
    }

    // API GET routes
    if (req.method == "GET" && req.path == "/api/state") {
        sendJson(client, 200, "OK", buildStateJson(true));
        return;
    }
    if (req.method == "GET" && req.path == "/api/devices") {
        auto res = gAudio.listDrivers();
        webui::json::ArrayBuilder arr;
        for (const auto &d : res.drivers) {
            webui::json::ObjectBuilder o;
            o.num("id", d.id).str("name", d.name).num("defaultRate", d.defaultRate).num("channels", d.channels);
            arr.raw(o.build());
        }
        webui::json::ObjectBuilder out;
        out.boolean("ok", res.ok).raw("drivers", arr.build()).str("error", res.error);
        sendJson(client, res.ok ? 200 : 500, res.ok ? "OK" : "Internal Server Error", out.build());
        return;
    }
    if (req.method == "GET" && req.path == "/api/processes") {
        auto q = parseQuery(req.query);
        std::string name = q.count("name") ? q["name"] : (gWatcher ? gWatcher->snapshot().targetProcess : "osu!");
        if (name.empty()) name = "osu!";
        auto list = webui::watcher::scanProcesses(name);
        webui::json::ArrayBuilder arr;
        for (const auto &p : list) {
            webui::json::ObjectBuilder o;
            o.unum("pid", p.pid)
             .str("exeName", p.exeName)
             .str("fullPath", p.fullPath)
             .boolean("validClient", p.validClient)
             .str("missingFiles", p.missingFiles);
            arr.raw(o.build());
        }
        webui::json::ObjectBuilder out;
        out.boolean("ok", true).str("queryName", webui::watcher::normalizeProcessName(name)).raw("processes", arr.build());
        sendJson(client, 200, "OK", out.build());
        return;
    }
    if (req.method == "GET" && req.path == "/api/contract") {
        sendJson(client, 200, "OK", buildContractInfoJson());
        return;
    }
    if (req.method == "GET" && req.path == "/api/logs") {
        auto files = enumerateLogs();
        webui::json::ArrayBuilder arr;
        for (const auto &f : files) {
            webui::json::ObjectBuilder o;
            o.str("name", f.name).str("category", f.category).unum("bytes", f.bytes).unum("modifiedMs", f.modifiedUnixMs);
            arr.raw(o.build());
        }
        webui::json::ObjectBuilder out;
        out.boolean("ok", true).raw("files", arr.build());
        sendJson(client, 200, "OK", out.build());
        return;
    }
    if (req.method == "GET" && req.path == "/api/logs/read") {
        auto q = parseQuery(req.query);
        std::string name = q.count("file") ? q["file"] : "";
        int tailLines = 500;
        if (q.count("tail")) {
            int parsed = atoi(q["tail"].c_str());
            if (parsed > 0 && parsed <= 5000) tailLines = parsed;
        }
        std::wstring fullPath;
        if (!resolveSafeLogPath(name, fullPath)) {
            sendJsonError(client, 404, "Not Found", "Log file not found.");
            return;
        }
        std::string content;
        if (!readFileBytes(fullPath, content, 2 * 1024 * 1024)) {
            sendJsonError(client, 500, "Internal Server Error", "Cannot read log file (too large or locked).");
            return;
        }
        if (content.compare(0, 3, "\xEF\xBB\xBF") == 0) content.erase(0, 3);
        std::vector<std::string> lines;
        std::istringstream iss(content);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(std::move(line));
        }
        bool truncated = false;
        size_t totalLines = lines.size();
        if (int(lines.size()) > tailLines) {
            lines.erase(lines.begin(), lines.end() - tailLines);
            truncated = true;
        }
        webui::json::ArrayBuilder arr;
        for (const auto &l : lines) arr.str(l);
        webui::json::ObjectBuilder out;
        out.boolean("ok", true)
           .str("file", name)
           .unum("totalLines", totalLines)
           .boolean("truncated", truncated)
           .raw("lines", arr.build());
        sendJson(client, 200, "OK", out.build());
        return;
    }

    // Mutating API routes require CSRF token
    if (req.method == "POST" || req.method == "DELETE") {
        if (!isAuthorizedMutation(req)) {
            sendJsonError(client, 403, "Forbidden", "Missing or invalid session token.", "csrf");
            return;
        }
    }

    if (req.method == "POST" && req.path == "/api/config") {
        webui::json::Value body;
        if (!webui::json::parse(req.body, body) || body.type != webui::json::Value::Object) {
            sendJsonError(client, 400, "Bad Request", "Invalid JSON body.");
            return;
        }
        asio::Settings prev;
        bool prevValid = false, prevPresent = false;
        std::string prevErr;
        readCurrentConfig(prev, prevValid, prevPresent, prevErr);

        asio::Settings next = prev;
        body.getInt("buffer", next.buffer);
        body.getInt("driver", next.driver);
        body.getInt("rate", next.rate);
        body.getInt("volume", next.volume);
        body.getInt("debug", next.debug);
        body.getInt("contractMode", next.contractMode);

        bool verifyDevice = false;
        bool markConfigured = false;
        body.getBool("verifyDevice", verifyDevice);
        body.getBool("markConfigured", markConfigured);

        std::string valErr;
        if (!validateSettingsStruct(next, valErr)) {
            sendJsonError(client, 422, "Unprocessable Entity", valErr, "validation");
            return;
        }

        webui::fmod::VerifyResult verifyRes;
        if (verifyDevice) {
            if (gWatcher && gWatcher->isAttached()) {
                sendJsonError(client, 409, "Conflict", "ASIO device is currently in use by an attached session. Stop watching or save without device probe.", "device_busy");
                return;
            }
            verifyRes = gAudio.verifyDevice(next.driver, next.buffer, next.rate);
            if (!verifyRes.ok) {
                sendJsonError(client, 422, "Unprocessable Entity", verifyRes.error, "device_check_failed");
                return;
            }
            if (next.rate == 0 && verifyRes.resolvedRate >= 8000) {
                next.rate = verifyRes.resolvedRate;
            }
            markConfigured = true;
        }

        std::string saveErr;
        if (!saveConfigIni(next, markConfigured, saveErr)) {
            sendJsonError(client, 500, "Internal Server Error", saveErr, "save_failed");
            return;
        }

        bool restartRequired = (next.driver != prev.driver) || (next.buffer != prev.buffer) ||
                               (next.rate != prev.rate) || (next.contractMode != prev.contractMode);
        bool liveApplied = (next.volume != prev.volume) || (next.debug != prev.debug);

        webui::json::ObjectBuilder out;
        out.boolean("ok", true)
           .boolean("verified", verifyDevice)
           .boolean("restartRequired", restartRequired)
           .boolean("liveApplied", liveApplied)
           .str("driverName", verifyRes.driverName)
           .num("resolvedRate", next.rate)
           .unum("actualBufferLen", verifyRes.actualBufferLen)
           .num("actualBufferNum", verifyRes.actualBufferNum);
        sendJson(client, 200, "OK", out.build());
        return;
    }

    if (req.method == "POST" && req.path == "/api/volume") {
        webui::json::Value body;
        int vol = -1;
        if (!webui::json::parse(req.body, body) || !body.getInt("volume", vol) || vol < 0 || vol > 100) {
            sendJsonError(client, 400, "Bad Request", "Volume must be an integer between 0 and 100.");
            return;
        }
        asio::Settings cur;
        bool valid = false, present = false;
        std::string err;
        readCurrentConfig(cur, valid, present, err);
        if (present && !valid) {
            sendJsonError(client, 422, "Unprocessable Entity", err, "invalid_existing_config");
            return;
        }
        cur.volume = vol;
        std::string saveErr;
        if (!saveConfigIni(cur, false, saveErr)) {
            sendJsonError(client, 500, "Internal Server Error", saveErr);
            return;
        }
        webui::json::ObjectBuilder out;
        out.boolean("ok", true).num("volume", vol);
        sendJson(client, 200, "OK", out.build());
        return;
    }

    if (req.method == "POST" && req.path == "/api/language") {
        webui::json::Value body;
        std::string code;
        if (!webui::json::parse(req.body, body) || !body.getString("code", code) || !asio::i18n::valid(code)) {
            sendJsonError(client, 400, "Bad Request", "Unsupported language code.");
            return;
        }
        bool saved = false;
        {
            std::lock_guard<std::mutex> lock(gLangMutex);
            saved = asio::i18n::save(code);
        }
        if (!saved) {
            sendJsonError(client, 500, "Internal Server Error", "Failed to save language.ini.");
            return;
        }
        webui::json::ObjectBuilder out;
        out.boolean("ok", true).str("language", code);
        sendJson(client, 200, "OK", out.build());
        return;
    }

    if (req.method == "POST" && req.path == "/api/trace") {
        webui::json::Value body;
        bool enabled = false;
        if (!webui::json::parse(req.body, body) || !body.getBool("enabled", enabled)) {
            sendJsonError(client, 400, "Bad Request", "Expected boolean 'enabled'.");
            return;
        }
        std::wstring marker = gRootDir + L"playback-trace.enabled";
        if (enabled) {
            std::string err;
            if (!writeFileAtomic(marker, "", err)) {
                sendJsonError(client, 500, "Internal Server Error", err);
                return;
            }
        } else {
            if (fileExists(marker) && !DeleteFileW(marker.c_str())) {
                sendJsonError(client, 500, "Internal Server Error", "Could not remove playback-trace.enabled.");
                return;
            }
        }
        webui::json::ObjectBuilder out;
        out.boolean("ok", true).boolean("enabled", enabled);
        sendJson(client, 200, "OK", out.build());
        return;
    }

    if (req.method == "POST" && req.path == "/api/watcher/start") {
        webui::json::Value body;
        std::string processName = "osu!";
        bool diag = false;
        int specificPid = 0;
        if (!req.body.empty()) {
            if (!webui::json::parse(req.body, body) || body.type != webui::json::Value::Object) {
                sendJsonError(client, 400, "Bad Request", "Invalid JSON body.");
                return;
            }
            body.getString("processName", processName);
            body.getBool("diagnostics", diag);
            body.getInt("targetPid", specificPid);
        }
        if (specificPid < 0) specificPid = 0;
        std::string err;
        if (!gWatcher->start(processName, diag, DWORD(specificPid), err)) {
            sendJsonError(client, 409, "Conflict", err);
            return;
        }
        sendJson(client, 200, "OK", buildStateJson(false));
        return;
    }

    if (req.method == "POST" && req.path == "/api/watcher/stop") {
        if (gWatcher) gWatcher->stop();
        sendJson(client, 200, "OK", buildStateJson(false));
        return;
    }

    if (req.method == "POST" && req.path == "/api/device/test-stereo") {
        if (gWatcher && gWatcher->isAttached()) {
            sendJsonError(client, 409, "Conflict", "Cannot run hardware audio test while attached to a game. Stop watching first.", "device_busy");
            return;
        }
        webui::json::Value body;
        int driverId = 0;
        std::string side = "both";
        int bufferSize = 16;
        int sampleRate = 48000;
        if (!webui::json::parse(req.body, body) || !body.getInt("driverId", driverId)) {
            sendJsonError(client, 400, "Bad Request", "Expected integer 'driverId'.");
            return;
        }
        body.getString("side", side);
        body.getInt("bufferSize", bufferSize);
        body.getInt("sampleRate", sampleRate);
        if (side != "left" && side != "right" && side != "both") {
            sendJsonError(client, 400, "Bad Request", "side must be 'left', 'right', or 'both'.");
            return;
        }
        auto res = gAudio.runStereoTest(driverId, side, bufferSize, sampleRate);
        webui::json::ArrayBuilder chArr;
        for (const auto &ch : res.channels) {
            webui::json::ObjectBuilder co;
            co.num("index", ch.index).str("name", ch.name).num("speaker", ch.speaker);
            chArr.raw(co.build());
        }
        webui::json::ArrayBuilder sidesArr;
        for (const auto &sd : res.playedSides) sidesArr.str(sd);

        webui::json::ObjectBuilder out;
        out.boolean("ok", res.ok)
           .str("driverName", res.driverName)
           .num("actualRate", res.actualRate)
           .raw("channels", chArr.build())
           .raw("playedSides", sidesArr.build())
           .str("error", res.error);
        sendJson(client, res.ok ? 200 : 422, res.ok ? "OK" : "Unprocessable Entity", out.build());
        return;
    }

    if (req.method == "POST" && req.path == "/api/device/self-test") {
        auto res = gAudio.runSelfTest();
        webui::json::ObjectBuilder out;
        out.boolean("ok", res.ok)
           .boolean("pcmOk", res.pcmOk)
           .real("peak", res.peak)
           .real("durationSec", res.durationSec)
           .str("silentFmodResult", res.silentFmodResult)
           .str("error", res.error);
        sendJson(client, res.ok ? 200 : 500, res.ok ? "OK" : "Internal Server Error", out.build());
        return;
    }

    if (req.method == "DELETE" && req.path == "/api/logs") {
        auto files = enumerateLogs();
        int deleted = 0, skipped = 0;
        for (const auto &f : files) {
            if (f.inRoot) continue; // Only clear logs/ directory files
            std::wstring p = gRootDir + L"logs\\" + webui::watcher::utf8ToWide(f.name);
            if (DeleteFileW(p.c_str())) ++deleted;
            else ++skipped;
        }
        webui::json::ObjectBuilder out;
        out.boolean("ok", true).num("deleted", deleted).num("skipped", skipped);
        sendJson(client, 200, "OK", out.build());
        return;
    }

    if (req.method == "POST" && req.path == "/api/open-logs-folder") {
        std::wstring logsDir = gRootDir + L"logs";
        CreateDirectoryW(logsDir.c_str(), nullptr);
        HINSTANCE r = ShellExecuteW(nullptr, L"open", logsDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        bool ok = reinterpret_cast<intptr_t>(r) > 32;
        webui::json::ObjectBuilder out;
        out.boolean("ok", ok);
        if (!ok) out.str("error", "Could not open logs folder.");
        sendJson(client, ok ? 200 : 500, ok ? "OK" : "Internal Server Error", out.build());
        return;
    }

    if (req.method == "POST" && req.path == "/api/shutdown") {
        sendJson(client, 200, "OK", "{\"ok\":true}");
        gRunning = false;
        if (gListenSock != INVALID_SOCKET) {
            closesocket(gListenSock);
            gListenSock = INVALID_SOCKET;
        }
        if (gTrayHwnd) PostMessageW(gTrayHwnd, WM_CLOSE, 0, 0);
        return;
    }

    // Static asset serving from webui/
    if (req.method == "GET") {
        std::string rel = (req.path == "/" || req.path.empty()) ? "index.html" : req.path.substr(1);
        if (rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos || rel.find(':') != std::string::npos) {
            sendHttpResponse(client, 403, "Forbidden", "text/plain; charset=utf-8", "Forbidden");
            return;
        }
        std::wstring full = gWebUiDir + webui::watcher::utf8ToWide(rel);
        wchar_t canonical[32768] = {};
        wchar_t webCanonical[32768] = {};
        if (!GetFullPathNameW(full.c_str(), 32768, canonical, nullptr) ||
            !GetFullPathNameW(gWebUiDir.c_str(), 32768, webCanonical, nullptr)) {
            sendHttpResponse(client, 404, "Not Found", "text/plain; charset=utf-8", "Not Found");
            return;
        }
        std::wstring cStr(canonical), wStr = ensureTrailingSlash(webCanonical);
        if (cStr.size() < wStr.size() || _wcsnicmp(cStr.c_str(), wStr.c_str(), wStr.size()) != 0 || !fileExists(cStr)) {
            sendHttpResponse(client, 404, "Not Found", "text/plain; charset=utf-8", "Not Found");
            return;
        }
        std::string content;
        if (!readFileBytes(cStr, content, 4 * 1024 * 1024)) {
            sendHttpResponse(client, 500, "Internal Server Error", "text/plain; charset=utf-8", "Read error");
            return;
        }
        // Inject per-session CSRF token into index.html
        if (rel == "index.html") {
            std::string meta = "<meta name=\"asio-token\" content=\"" + gCsrfToken + "\">\n</head>";
            size_t headEnd = content.find("</head>");
            if (headEnd != std::string::npos) {
                content.replace(headEnd, 7, meta);
            }
        }
        sendHttpResponse(client, 200, "OK", mimeTypeForPath(rel), content);
        return;
    }

    sendJsonError(client, 404, "Not Found", "Endpoint not found.");
}

bool bindLoopbackSocket(int requestedPort, bool allowFallback) {
    auto tryPort = [&](int port) -> SOCKET {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return INVALID_SOCKET;
        int opt = 1;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&opt), sizeof(opt));
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(u_short(port));
        if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 && listen(s, SOMAXCONN) == 0) {
            int addrLen = sizeof(addr);
            if (getsockname(s, reinterpret_cast<sockaddr *>(&addr), &addrLen) == 0) {
                gBoundPort = ntohs(addr.sin_port);
            }
            return s;
        }
        closesocket(s);
        return INVALID_SOCKET;
    };

    if (requestedPort == 0) {
        gListenSock = tryPort(0);
        return gListenSock != INVALID_SOCKET;
    }
    gListenSock = tryPort(requestedPort);
    if (gListenSock != INVALID_SOCKET) return true;
    if (!allowFallback) return false;
    for (int p = requestedPort + 1; p <= requestedPort + 20; ++p) {
        gListenSock = tryPort(p);
        if (gListenSock != INVALID_SOCKET) return true;
    }
    gListenSock = tryPort(0);
    return gListenSock != INVALID_SOCKET;
}

BOOL WINAPI consoleCtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        gRunning = false;
        if (gListenSock != INVALID_SOCKET) {
            closesocket(gListenSock);
            gListenSock = INVALID_SOCKET;
        }
        if (gTrayHwnd) PostMessageW(gTrayHwnd, WM_CLOSE, 0, 0);
        return TRUE;
    }
    return FALSE;
}

} // namespace

int main(int argc, char **argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

    int requestedPort = kDefaultPort;
    bool portExplicit = false;
    bool noOpen = false;
    bool noTray = false;
    bool forceBrowser = false;
    bool selfCheck = false;
    std::wstring customRoot;

    // Use wide command line so Unicode paths in --root work beyond ACP.
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    for (int i = 1; wargv && i < wargc; ++i) {
        std::string arg = webui::watcher::wideToUtf8(wargv[i]);
        if (arg == "--help" || arg == "-h") {
            LocalFree(wargv);
            writeStdout("Usage: asio_webui.exe [--port <num>] [--no-open] [--browser] [--no-tray] [--root <dir>] [--self-check]\n");
            return 0;
        } else if (arg == "--port" && i + 1 < wargc) {
            requestedPort = _wtoi(wargv[++i]);
            portExplicit = true;
            if (requestedPort < 0 || requestedPort > 65535) {
                LocalFree(wargv);
                writeStderr("Invalid port number.\n");
                return 2;
            }
        } else if (arg == "--no-open") {
            noOpen = true;
        } else if (arg == "--no-tray") {
            noTray = true;
        } else if (arg == "--browser") {
            forceBrowser = true;
        } else if (arg == "--self-check") {
            selfCheck = true;
        } else if (arg == "--root" && i + 1 < wargc) {
            customRoot = wargv[++i];
        } else {
            LocalFree(wargv);
            writeStderr("Unknown argument: " + arg + "\n");
            return 2;
        }
    }
    if (wargv) LocalFree(wargv);

    gRootDir = customRoot.empty() ? asio::executableDirectory() : ensureTrailingSlash(customRoot);
    if (gRootDir.empty()) {
        writeStderr("Cannot resolve executable directory.\n");
        return 1;
    }
    SetCurrentDirectoryW(gRootDir.c_str());

    // Locate webui/ next to executable (or parent directory when running from release/)
    if (dirExists(gRootDir + L"webui")) {
        gWebUiDir = gRootDir + L"webui\\";
    } else if (dirExists(gRootDir + L"..\\webui")) {
        wchar_t resolved[32768] = {};
        if (GetFullPathNameW((gRootDir + L"..\\webui").c_str(), 32768, resolved, nullptr)) {
            gWebUiDir = ensureTrailingSlash(resolved);
        }
    }

    asio::i18n::initialize(stripTrailingSlash(gRootDir));

    if (selfCheck) {
        bool ok = !gWebUiDir.empty() &&
                  fileExists(gWebUiDir + L"index.html") &&
                  fileExists(gWebUiDir + L"styles.css") &&
                  fileExists(gWebUiDir + L"i18n.js") &&
                  fileExists(gWebUiDir + L"app.js");
        auto selfTest = gAudio.runSelfTest();
        if (!ok || !selfTest.ok) {
            writeStderr("Self-check failed.\n");
            return 1;
        }
        writeStdout("PASS asio_webui self-check: static assets OK, FMOD NOSOUND self-test OK.\n");
        return 0;
    }

    if (gWebUiDir.empty() || !fileExists(gWebUiDir + L"index.html")) {
        writeStderr("Missing webui/index.html beside asio_webui.exe.\n");
        return 1;
    }

    // Single-instance handoff (only when using default port & tray mode, not custom test ports)
    HANDLE hInstanceMap = nullptr;
    RunningInstanceInfo *instanceView = nullptr;
    if (!portExplicit && !noOpen) {
        HANDLE existing = OpenFileMappingA(FILE_MAP_READ, FALSE, "Local\\OsuAsioWebUiInstance");
        if (existing) {
            const auto *info = static_cast<const RunningInstanceInfo *>(MapViewOfFile(existing, FILE_MAP_READ, 0, 0, sizeof(RunningInstanceInfo)));
            if (info && info->magic == kInstanceMagic && info->port > 0) {
                HANDLE hOther = OpenProcess(SYNCHRONIZE, FALSE, info->pid);
                bool alive = hOther && WaitForSingleObject(hOther, 0) == WAIT_TIMEOUT;
                if (hOther) CloseHandle(hOther);
                if (alive) {
                    openClientWindow(info->port, forceBrowser);
                    UnmapViewOfFile(info);
                    CloseHandle(existing);
                    return 0;
                }
            }
            if (info) UnmapViewOfFile(info);
            CloseHandle(existing);
        }
    }

    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        writeStderr("WSAStartup failed.\n");
        return 1;
    }

    gCsrfToken = generateRandomHexToken(24);
    gWatcher = std::make_unique<webui::watcher::StandaloneController>(gRootDir);

    if (!bindLoopbackSocket(requestedPort, !portExplicit)) {
        writeStderr("Failed to bind loopback HTTP port.\n");
        WSACleanup();
        return 1;
    }

    if (!portExplicit) {
        hInstanceMap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                          sizeof(RunningInstanceInfo), "Local\\OsuAsioWebUiInstance");
        if (hInstanceMap) {
            instanceView = static_cast<RunningInstanceInfo *>(MapViewOfFile(hInstanceMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RunningInstanceInfo)));
            if (instanceView) {
                instanceView->magic = kInstanceMagic;
                instanceView->pid = GetCurrentProcessId();
                instanceView->port = gBoundPort;
            }
        }
    }

    writeStdout("ASIO_WEBUI_URL=http://127.0.0.1:" + std::to_string(gBoundPort) + "/\n");

    // Accept loop in background thread
    std::thread acceptThread([&]() {
        while (gRunning) {
            sockaddr_in clientAddr = {};
            int len = sizeof(clientAddr);
            SOCKET client = accept(gListenSock, reinterpret_cast<sockaddr *>(&clientAddr), &len);
            if (client == INVALID_SOCKET) {
                if (!gRunning) break;
                Sleep(10);
                continue;
            }
            std::thread(handleClient, client).detach();
        }
    });

    if (!noOpen) {
        openClientWindow(gBoundPort, forceBrowser);
    }

    if (!noTray) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = trayWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"LazerAsioWebUiTrayClass";
        RegisterClassW(&wc);

        gTrayHwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Lazer Hitsound ASIO", WS_POPUP,
                                    0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
        HICON trayIcon = createBrandTrayIcon();
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = gTrayHwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = kTrayCallbackMsg;
        nid.hIcon = trayIcon;
        wcsncpy_s(nid.szTip, L"Lazer Hitsound ASIO - Control Center", _TRUNCATE);
        Shell_NotifyIconW(NIM_ADD, &nid);

        MSG msg;
        while (gRunning && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        Shell_NotifyIconW(NIM_DELETE, &nid);
        if (trayIcon) DestroyIcon(trayIcon);
        if (gTrayHwnd) { DestroyWindow(gTrayHwnd); gTrayHwnd = nullptr; }
    } else {
        while (gRunning) Sleep(100);
    }

    gRunning = false;
    if (gListenSock != INVALID_SOCKET) {
        closesocket(gListenSock);
        gListenSock = INVALID_SOCKET;
    }
    if (acceptThread.joinable()) acceptThread.join();
    if (gWatcher) gWatcher->stop();

    if (instanceView) UnmapViewOfFile(instanceView);
    if (hInstanceMap) CloseHandle(hInstanceMap);
    WSACleanup();
    return 0;
}
