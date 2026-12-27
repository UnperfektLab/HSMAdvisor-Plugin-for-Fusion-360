// HSMAdvisor Plugin for Fusion 360 - native add-in.
// Copyright (c) 2026 UnperfektLab. MIT License; see LICENSE.
//
// Unofficial third-party plugin. Not supported by HSMAdvisor / Eldar Gerfanov.
// It drives a separately installed, licensed copy of HSMAdvisor.

#include <Core/CoreAll.h>
#include <Fusion/FusionAll.h>
#include <Cam/CamAll.h>

#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#include <string>
#include <sstream>
#include <fstream>
#include <vector>
#include <map>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cmath>
#include <mutex>
#include <condition_variable>
#include <regex>
#include <thread>

// HSMAdvisor's native integration client (loaded at run time) and the JSON it exchanges.
#include <hsmadvisor/hsmadvisor_integration_loader.h>
#include <nlohmann/json.hpp>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")

using json = nlohmann::ordered_json;

using namespace adsk::core;
using namespace adsk::fusion;
using namespace adsk::cam;

Ptr<Application> app;
Ptr<UserInterface> ui;

static const char* kCmdId = "HSMAdvisorTestCmd";

// Lowercased copy of a string (ASCII).
static std::string toLower(std::string s)
{
    for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32;
    return s;
}

// Parameter helpers. CAM lengths come back in centimeters (*10 -> mm); we write
// values back as expressions with unit tokens (rpm/mmpm/mm) so Fusion converts them
// to the document's display units.

// Typed value of a parameter (nullptr if absent or wrong type).
template <typename T>
static Ptr<T> paramValue(const Ptr<CAMParameters>& params, const std::string& name)
{
    Ptr<CAMParameter> p = params ? params->itemByName(name) : nullptr;
    return p ? Ptr<T>(p->value()) : nullptr;
}

// Evaluated numeric value of a float parameter (internal units).
static bool readFloatVal(const Ptr<CAMParameters>& params, const std::string& name, double& out)
{
    Ptr<FloatParameterValue> fv = paramValue<FloatParameterValue>(params, name);
    if (!fv) return false;
    out = fv->value();
    return true;
}

static double readLenMm(const Ptr<CAMParameters>& params, const std::string& name, double fallback)
{
    double v;
    return readFloatVal(params, name, v) ? v * 10.0 : fallback; // cm -> mm
}

// Reads the first candidate length that exists on this strategy.
static double readFirstLenMm(const Ptr<CAMParameters>& params,
                             const std::vector<std::string>& candidates)
{
    for (const std::string& name : candidates)
    {
        double v;
        if (readFloatVal(params, name, v)) return v * 10.0; // cm -> mm
    }
    return 0.0;
}

static int readInt(const Ptr<CAMParameters>& params, const std::string& name, int fallback)
{
    Ptr<IntegerParameterValue> iv = paramValue<IntegerParameterValue>(params, name);
    return iv ? iv->value() : fallback;
}

// CAM angle parameters return value() already in degrees. So read it straight, no radian conversion.
static double readAngleDeg(const Ptr<CAMParameters>& params, const std::string& name, double fallback)
{
    double v;
    return readFloatVal(params, name, v) ? v : fallback;
}

static bool readBool(const Ptr<CAMParameters>& params, const std::string& name, bool fallback)
{
    Ptr<BooleanParameterValue> bv = paramValue<BooleanParameterValue>(params, name);
    return bv ? bv->value() : fallback;
}

static std::string readChoice(const Ptr<CAMParameters>& params, const std::string& name, const std::string& fallback)
{
    Ptr<ChoiceParameterValue> cv = paramValue<ChoiceParameterValue>(params, name);
    return cv ? cv->value() : fallback;
}

static std::string readString(const Ptr<CAMParameters>& params, const std::string& name)
{
    Ptr<StringParameterValue> sv = paramValue<StringParameterValue>(params, name);
    return sv ? sv->value() : "";
}

// Current expression of a parameter
static std::string readExpr(const Ptr<CAMParameters>& params, const std::string& name)
{
    Ptr<CAMParameter> p = params ? params->itemByName(name) : nullptr;
    return p ? p->expression() : std::string();
}

// Extra stick-out contributed by the holder.
static double holderNeckExtensionMm(const Ptr<Tool>& tool, double shankMm, double ratio)
{
    if (!tool || shankMm <= 0.0) return 0.0;
    json j = json::parse(tool->toJson(), nullptr, false);
    if (j.is_discarded() || !j.contains("holder") || !j["holder"].is_object()) return 0.0;
    const json& h = j["holder"];
    auto num = [](const json& o, const char* key)
    {
        auto it = o.find(key);
        return (it != o.end() && it->is_number()) ? it->get<double>() : 0.0;
    };
    
    std::string unit = (h.contains("unit") && h["unit"].is_string()) ? h["unit"].get<std::string>() : "";
    double scale = unit == "millimeters" ? 1.0 : unit == "inches" ? 25.4 : 0.0;
    if (scale == 0.0 || !h.contains("segments") || !h["segments"].is_array()) return 0.0;
    double limit = shankMm * ratio, extra = 0.0;
    for (const json& s : h["segments"])
    {
        double widest = (std::max)(num(s, "lower-diameter"), num(s, "upper-diameter")) * scale;
        if (widest <= 0.0 || widest > limit) break;
        extra += num(s, "height") * scale;
    }
    return extra;
}

// Flank half-angle (degrees, measured from the tool axis) used to convert a chamfer's
// radial width to an axial depth.
static double chamferHalfAngleDeg(const Ptr<CAMParameters>& toolParams)
{
    double taper = readAngleDeg(toolParams, "tool_taperAngle", 0.0);
    double tip   = readAngleDeg(toolParams, "tool_tipAngle", 0.0);
    if (taper > 0.0) return taper;
    if (tip   > 0.0) return tip * 0.5;
    return 45.0;
}

// tan(flank angle); 0 is treated as "no axial component" (guard div-by-zero).
static double chamferTan(double halfDeg)
{
    const double kPi = 3.14159265358979323846;
    return std::tan(halfDeg * kPi / 180.0);
}

// Recognizes a chamfer operation by strategy name or by tool type. This is used to decide whether to write chamferWidth/chamferTipOffset instead of maximumStepdown/maximumStepover.
static bool isChamferEngagement(const Ptr<Operation>& op)
{
    if (!op) return false;

    std::string strat = toLower(op->strategy());

    // 2D Chamfer operation (strategy id contains "chamfer").
    if (strat.find("chamfer") != std::string::npos)
        return true;

    // 2D Contour with a chamfer tool.
    if (strat.find("contour") != std::string::npos)
    {
        Ptr<Tool> tool = op->tool();
        std::string toolType = toLower(readChoice(tool ? tool->parameters() : nullptr, "tool_type", ""));
        if (toolType.find("chamfer") != std::string::npos)
            return true;
    }
    return false;
}

// Outcome of trying to set a parameter that may or may not exist on this strategy.
enum class SetResult { NotPresent, Failed, Ok };

// Writes only if the parameter exists; distinguishes "absent on this strategy"
// from "present but rejected".
static SetResult trySet(const Ptr<CAMParameters>& params, const std::string& name,
                        const std::string& expr)
{
    Ptr<CAMParameter> p = params ? params->itemByName(name) : nullptr;
    if (!p) return SetResult::NotPresent;
    
    Ptr<ChoiceParameterValue> cv = p->value();
    if (cv) return cv->value(expr) ? SetResult::Ok : SetResult::Failed;
    return p->expression(expr) ? SetResult::Ok : SetResult::Failed;
}

// True if the parameter exists on this operation.
static bool hasParam(const Ptr<CAMParameters>& params, const std::string& name)
{
    return params && params->itemByName(name);
}

// First of `candidates` that exists on this operation ("" if none), without writing.
static std::string firstExistingName(const Ptr<CAMParameters>& params,
                                     const std::vector<std::string>& candidates)
{
    for (const std::string& name : candidates)
        if (hasParam(params, name)) return name;
    return "";
}

// Label for a CAM parameter id (falls back to the raw id).
static std::string friendlyParamName(const std::string& raw)
{
    if (raw == "tool_spindleSpeed") return "Spindle speed";
    if (raw == "tool_rampSpindleSpeed") return "Ramp spindle speed";
    if (raw == "tool_feedCutting")  return "Cutting feed";
    if (raw == "tool_feedPlunge")   return "Plunge feed";
    if (raw == "tool_feedRamp")     return "Ramp feed";
    if (raw == "peckingDepth")      return "Peck depth";
    if (raw == "maximumStepdown")   return "Depth of cut";
    if (raw == "optimalLoad" || raw == "maximumStepover" || raw == "stepover")
        return "Width of cut";
    if (raw == "chamferWidth")      return "Chamfer width";
    if (raw == "chamferTipOffset")  return "Chamfer tip offset";
    if (raw == "rampType")          return "Ramp type";
    if (raw == "rampAngle")         return "Ramp angle";
    return raw;
}

static std::string numToStr(double v, int decimals)
{
    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    oss.precision(decimals);
    oss << v;
    return oss.str();
}

static std::wstring utf8ToWide(const std::string& s)
{
    if (s.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], len);
    return out;
}

// Folder of this add-in's DLL (manifest, prefs, settings, bundled HSMAdvisorIntegration.dll).
static const std::string& addinFolder()
{
    static const std::string dir = []() -> std::string {
        char pathBuf[MAX_PATH] = {0};
        HMODULE self = nullptr;
        GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)&addinFolder, &self);
        GetModuleFileNameA(self, pathBuf, MAX_PATH);
        std::string full(pathBuf);
        size_t slash = full.find_last_of("\\/");
        return (slash == std::string::npos) ? "." : full.substr(0, slash);
    }();
    return dir;
}

static std::wstring addinFolderW()
{
    wchar_t pathBuf[MAX_PATH] = {0};
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCWSTR)&addinFolder, &self);
    GetModuleFileNameW(self, pathBuf, MAX_PATH);
    std::wstring full(pathBuf);
    size_t slash = full.find_last_of(L"\\/");
    return (slash == std::wstring::npos) ? L"." : full.substr(0, slash);
}

// Which results the user wants written back. Persisted between sessions in settings.txt
// (apply_* keys; see loadApplyPrefs).
static const char* const kApplyCategories[] = {
    "rpm", "feed", "plungeFeed", "ramp", "plungeRpm", "rampType", "rampAngle", "ad", "ae" };
static std::map<std::string, bool> g_apply; // category -> rows start checked (absent = true)

static bool applyChecked(const std::string& category)
{
    auto it = g_apply.find(category);
    return it == g_apply.end() || it->second;
}

// Parses key=value lines (ignoring CR and blank/keyless lines) into a map.
static std::map<std::string, std::string> parseKvText(const std::string& text)
{
    std::map<std::string, std::string> m;
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line))
    {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        m[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return m;
}

static std::string kvGet(const std::map<std::string, std::string>& m,
                         const std::string& k, const std::string& def)
{
    auto it = m.find(k);
    return (it == m.end()) ? def : it->second;
}

static const char* kHostDoneEventId = "HSMAdvisorHostDoneEvent";

typedef std::map<std::string, std::string> KvMap;

// A length or feed as HSMAdvisor returned it: value + unit system. Written with its native token
// (mm/in, mmpm/inpm; Fusion rejects "ipm"); toMm() is only for arithmetic.
struct HsmQty
{
    double v = 0.0;
    bool mm = true;
    double toMm() const { return mm ? v : v * 25.4; } // lengths -> mm, feeds -> mm/min
    std::string lenNum() const { return numToStr(v, mm ? 3 : 4); }
    std::string feedNum() const { return numToStr(v, mm ? 1 : 3); }
    std::string lenExpr() const { return lenNum() + (mm ? "mm" : "in"); }
    std::string feedExpr() const { return feedNum() + (mm ? "mmpm" : "inpm"); }
    std::string lenDisp() const { return lenNum() + (mm ? " mm" : " in"); }
    std::string feedDisp() const { return feedNum() + (mm ? " mm/min" : " in/min"); }
    HsmQty sameUnitFromMm(double valueMm) const { return { mm ? valueMm : valueMm / 25.4, mm }; }
};

// What a request produced; handed from the worker thread to the main thread under g_outcomeLock.
struct HsmOutcome
{
    enum Status { Error, Cancel, Ok } status = Error;
    std::string error;
    int rpm = 0, rpmPlunge = 0;
    HsmQty feedCut, feedPlunge, doc, woc, peck;
    double rampAngle = 0.0; // degrees
    bool circleRamp = false;
    std::string updateVersion, currentVersion, updateUrl;
};
static std::mutex g_outcomeLock;
static HsmOutcome g_outcome;

// ---- HSMAdvisor integration client -------------------------------------------------------------
// HSMAdvisor runs as its own process and serves integrations over a named pipe; its dialogs open
// in that process, owned by Fusion's window. HSMAdvisorIntegration.dll is the native client: the
// copy installed with HSMAdvisor is preferred, the one shipped next to this add-in is the fallback.

static const char* kMinimumHSMAdvisor = "3.2.1"; // integration server with the "high_speed_machining" cut key
static hsma_api g_hsma;
static hsma_load_result g_hsmaLoad = HSMA_LOAD_NOT_FOUND;
static hsma_client* g_client = nullptr;

// The request in flight and its cancellation token. Both are only touched on Fusion's main thread
// (run, stop, the command handler); the worker only uses the token it was given.
static std::thread g_worker;
static hsma_cancel* g_cancel = nullptr;
static std::atomic<bool> g_stopping(false);

// "Tool not found" notice.
static const char* kToolNotFoundEventId = "HSMAdvisorToolNotFoundEvent";
static std::mutex g_noticeLock;
static std::condition_variable g_noticeDone;
static std::string g_noticeText;
static bool g_noticeShown = false;

// This add-in's version (from its manifest).
static std::string pluginVersion()
{
    std::string version = "0.0.0";
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((addinFolder() + "\\*.manifest").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return version;
    do
    {
        std::ifstream f((addinFolder() + "\\" + fd.cFileName).c_str(), std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        std::string text = ss.str();
        std::smatch m;
        if (std::regex_search(text, m, std::regex("\"version\"\\s*:\\s*\"([^\"]+)\"")))
        {
            version = m[1];
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return version;
}

// ---- update check (GitHub Releases) ----------------------------------------------------------

static std::mutex g_updateLock;
static std::string g_updateVersion, g_updateUrl; // set when a newer release exists
static std::thread g_updateThread;
static bool g_updateStarted = false;
static std::atomic<bool> g_autoUpdateCheck{ true };

static std::vector<int> parseVer(std::string s)
{
    s.erase(0, s.find_first_not_of("vV"));
    std::vector<int> r(3, 0);
    std::istringstream ss(s);
    std::string part;
    for (int i = 0; i < 3 && std::getline(ss, part, '.'); ++i)
        r[i] = std::atoi(part.c_str()); // stops at the first non-digit ("1-beta" -> 1)
    return r;
}

static int compareVersions(const std::string& a, const std::string& b)
{
    std::vector<int> pa = parseVer(a), pb = parseVer(b);
    for (int i = 0; i < 3; ++i)
        if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
    return 0;
}

// HTTPS GET with short timeouts; "" on any failure.
static std::string httpsGet(const wchar_t* host, const wchar_t* path)
{
    std::string body;
    HINTERNET session = WinHttpOpen(L"HSMAdvisorPlugin-update-check", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connect = session ? WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (request)
    {
        WinHttpSetTimeouts(request, 3000, 3000, 3000, 3000);
        DWORD statusCode = 0, size = sizeof(statusCode);
        if (WinHttpSendRequest(request, L"Accept: application/vnd.github+json\r\n", (DWORD)-1L,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr) &&
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &size, WINHTTP_NO_HEADER_INDEX) &&
            statusCode == 200)
        {
            char buf[8192];
            DWORD read = 0;
            while (WinHttpReadData(request, buf, sizeof(buf), &read) && read > 0)
                body.append(buf, read);
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
    return body;
}

struct LatestRelease
{
    bool ok = false; // GitHub answered with a release
    std::string tag, url;
};

static LatestRelease fetchLatestRelease()
{
    LatestRelease r;
    json release = json::parse(httpsGet(L"api.github.com",
        L"/repos/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360/releases/latest"), nullptr, false);
    if (!release.is_object() || !release.contains("tag_name") || !release["tag_name"].is_string()) return r;
    r.ok = true;
    r.tag = release["tag_name"].get<std::string>();
    if (release.contains("assets") && release["assets"].is_array())
    {
        for (const json& asset : release["assets"])
        {
            if (!asset.is_object() || !asset.contains("browser_download_url") || !asset["browser_download_url"].is_string())
                continue;
            std::string u = asset["browser_download_url"].get<std::string>();
            if (u.size() < 4 || toLower(u.substr(u.size() - 4)) != ".exe") continue;
            r.url = u;
            if (toLower(u).find("setup") != std::string::npos) break;
        }
    }
    return r;
}

static void checkForUpdate()
{
    LatestRelease r = fetchLatestRelease();
    if (!r.ok || compareVersions(r.tag, pluginVersion()) <= 0) return;
    std::lock_guard<std::mutex> guard(g_updateLock);
    g_updateVersion = r.tag;
    g_updateUrl = r.url;
}

// "Check now" in Settings: checks on its own thread, the custom event shows the answer.
static const char* kUpdateCheckedEventId = "HSMAdvisorUpdateCheckedEvent";
static std::thread g_manualCheckThread;
static std::atomic<bool> g_manualCheckBusy{ false };
static LatestRelease g_manualCheckResult;

static void startManualUpdateCheck()
{
    if (g_manualCheckBusy.exchange(true)) return;
    if (g_manualCheckThread.joinable()) g_manualCheckThread.join();
    g_manualCheckThread = std::thread([]()
    {
        LatestRelease r = fetchLatestRelease();
        {
            std::lock_guard<std::mutex> guard(g_updateLock);
            g_manualCheckResult = r;
        }
        if (app && !g_stopping)
            app->fireCustomEvent(kUpdateCheckedEventId, "");
        else
            g_manualCheckBusy = false;
    });
}

// Starts the update check once per session, if enabled in Settings.
static void startUpdateCheck()
{
    std::lock_guard<std::mutex> guard(g_updateLock);
    if (g_updateStarted || !g_autoUpdateCheck) return;
    g_updateStarted = true;
    g_updateThread = std::thread(checkForUpdate);
}

// ---- requests -------------------------------------------------------------------------------

struct HsmResult
{
    int status = HSMA_ERROR;
    json payload;
    std::string code, message;
};

// A string field of a JSON record ("" when absent); numbers are returned as text.
static std::string jstr(const json& o, const char* key)
{
    if (!o.is_object()) return "";
    auto it = o.find(key);
    if (it == o.end()) return "";
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number()) return it->dump();
    return "";
}

static std::mutex g_hsmVersionLock;
static std::string g_hsmVersion; // for bug reports, empty until the first request

// One request to HSMAdvisor (blocking; worker thread only).
static HsmResult hsmRequest(const char* type, const json* payload, long long ownerWindow, hsma_cancel* cancel)
{
    HsmResult r;
    char* p = nullptr;
    char* e = nullptr;
    std::string text = payload ? payload->dump(-1, ' ', false, json::error_handler_t::replace) : std::string();
    r.status = g_hsma.request(g_client, type, payload ? text.c_str() : nullptr, ownerWindow, cancel, &p, &e);
    if (p) r.payload = json::parse(p, nullptr, false);
    if (e)
    {
        json err = json::parse(e, nullptr, false);
        if (err.is_object())
        {
            r.code = jstr(err, "code");
            r.message = jstr(err, "message");
        }
    }
    g_hsma.free_memory(p);
    g_hsma.free_memory(e);
    if (char* v = g_hsma.client_server_version(g_client))
    {
        std::lock_guard<std::mutex> guard(g_hsmVersionLock);
        g_hsmVersion = v;
        g_hsma.free_memory(v);
    }
    if (r.status == HSMA_OK && !r.payload.is_object())
    {
        r.status = HSMA_ERROR;
        r.code = HSMA_ERR_IO;
        r.message = "HSMAdvisor sent an invalid response.";
    }
    return r;
}

// Failures of the connection itself (as opposed to a message HSMAdvisor rejected).
static bool isClientFailure(const HsmResult& r)
{
    return r.code == HSMA_ERR_NOT_INSTALLED || r.code == HSMA_ERR_VERSION_TOO_OLD ||
           r.code == HSMA_ERR_TIMEOUT || r.code == HSMA_ERR_IO;
}

static std::string friendlyError(const HsmResult& r)
{
    if (r.status == HSMA_BUSY)
        return "HSMAdvisor already has a dialog open. Finish or close it, then try again.";
    if (r.code == HSMA_ERR_NOT_INSTALLED)
        return "HSMAdvisor could not be started. Make sure HSMAdvisor is installed and licensed "
               "(https://hsmadvisor.com/download), then try again.";
    if (r.code == HSMA_ERR_TIMEOUT)
        return "HSMAdvisor did not start in time. Please try again.";
    // version_too_old: the message names both versions and the download page
    return r.message.empty() ? "HSMAdvisor returned an error (" + r.code + ")." : r.message;
}

static std::string trimmed(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

// ---- Fusion tool -> HSMAdvisor tool -------------------------------------------------------------

// HSMAdvisor tool type ids (name_id).
enum HsmToolType
{
    TT_SolidEndMill = 1, TT_IndexedFaceMill = 5, TT_VbitEngraver = 6, TT_JobberTwistDrill = 9,
    TT_Reamer = 10, TT_ThreadMill = 15, TT_Tap = 19, TT_Counterbore = 21, TT_ChamferMill = 22,
    TT_SolidBallMill = 24, TT_IndexedBallMill = 25, TT_BoringHead = 26, TT_WoodRuff = 27,
    TT_SpotDrill = 29, TT_CounterSink = 30, TT_Unknown = 99
};

// Maps a Fusion tool type to the nearest HSMAdvisor one.
// Notes: the chamfer mill is also Fusion's engraving tool, so engraving is told apart by the
// operation strategy. Types with no equivalent map to Unknown, which writes no geometry at all
// (see fieldsFor) and leaves the dialog for the user to fill in.
static int mapToolType(const std::string& type, const std::string& strategy)
{
    std::string t = toLower(type);
    bool engrave = toLower(strategy).find("engrave") != std::string::npos;

    // --- mills ---
    if (t == "flat end mill" || t == "bull nose end mill" || t == "tapered mill" || t == "form mill") return TT_SolidEndMill;
    if (t == "ball end mill" || t == "circle segment taper") return TT_SolidBallMill;
    if (t == "lollipop mill") return TT_IndexedBallMill;
    if (t == "face mill") return TT_IndexedFaceMill;
    if (t == "thread mill") return TT_ThreadMill;
    if (t == "dovetail mill" || t == "slot mill") return TT_WoodRuff; // nearest to a T-slot cutter
    // Same tool for chamfering and engraving; tell them apart by the operation.
    if (t == "chamfer mill" || t == "corner chamfer end mill") return engrave ? TT_VbitEngraver : TT_ChamferMill;

    // --- drilling ---
    if (t == "drill" || t == "block drill") return TT_JobberTwistDrill;
    if (t == "spot drill" || t == "center drill") return TT_SpotDrill;
    if (t == "counter bore") return TT_Counterbore;
    if (t == "counter sink") return TT_CounterSink;
    if (t == "reamer") return TT_Reamer;
    if (t == "boring bar") return TT_BoringHead;
    if (t == "tap right hand" || t == "tap left hand") return TT_Tap;

    // radius mill, circle segment barrel/oval/lens, turning, jet, probe...: no HSMAdvisor equivalent
    return TT_Unknown;
}

// HSMAdvisor tool material ids (tool_material_id).
static int mapToolMaterial(const std::string& material)
{
    std::string m = toLower(material);
    if (m.find("carbide") != std::string::npos) return 5;
    if (m.find("cobalt") != std::string::npos) return 4;
    if (m.find("hss") != std::string::npos || m.find("high speed steel") != std::string::npos) return 1;
    if (m.find("ceramic") != std::string::npos) return 10;
    if (m.find("pcd") != std::string::npos) return 7;
    return 5;
}

// Which geometry fields each HSMAdvisor tool type actually exposes.
enum GeoField
{
    G_Dia = 1, G_TipDia = 2, G_Flutes = 4, G_FluteLen = 8, G_ShoulderLen = 16, G_ShoulderDia = 32,
    G_Shank = 128, G_Corner = 256, G_Angle = 512, G_Pitch = 1024, G_Stickout = 2048,
    G_All = G_Dia | G_TipDia | G_Flutes | G_FluteLen | G_ShoulderLen | G_ShoulderDia | G_Shank |
            G_Corner | G_Angle | G_Pitch | G_Stickout
};

// Helix angle is deliberately never written for any type (HSMAdvisor uses the type's default).
static int fieldsFor(int tt)
{
    switch (tt)
    {
    case TT_Tap:           return G_Flutes | G_Pitch | G_Shank | G_Stickout;
    case TT_Unknown:       return 0; // unmapped Fusion types: write nothing
    case TT_CounterSink:   return G_Dia | G_TipDia | G_Flutes | G_Shank | G_Angle | G_Stickout;
    case TT_ChamferMill:
    case TT_VbitEngraver:
    case TT_JobberTwistDrill:
    case TT_SpotDrill:     return G_Dia | G_Flutes | G_FluteLen | G_Shank | G_Angle | G_Stickout;
    case TT_Reamer:
    case TT_Counterbore:   return G_Dia | G_Flutes | G_Stickout;
    // Turn dia = diameter, insert length = flute length, "holder size" = shank diameter.
    case TT_BoringHead:    return G_Dia | G_Flutes | G_FluteLen | G_Shank | G_Stickout;
    case TT_ThreadMill:    return G_Dia | G_Flutes | G_FluteLen | G_ShoulderLen | G_ShoulderDia | G_Shank | G_Pitch | G_Stickout;
    case TT_SolidEndMill:
    case TT_IndexedFaceMill:
    case TT_WoodRuff:      return G_Dia | G_Flutes | G_FluteLen | G_ShoulderLen | G_ShoulderDia | G_Shank | G_Corner | G_Angle | G_Stickout;
    case TT_SolidBallMill:
    case TT_IndexedBallMill: return G_Dia | G_Flutes | G_FluteLen | G_ShoulderLen | G_ShoulderDia | G_Shank | G_Angle | G_Stickout;
    default:               return G_All;
    }
}

// What the add-in read from the selected operation (lengths in mm, angles in degrees).
struct HsmRequest
{
    std::string description, productId, strategy, toolType, toolMaterial;
    double diameter = 0, tipDiameter = 0, cornerRadius = 0, taperAngle = 0, tipAngle = 0;
    double shoulderDiameter = 0, threadPitch = 0, fluteLength = 0, shoulderLength = 0, shaftDiameter = 0;
    double stickout = 0, docIn = 0, wocIn = 0, rampAngle = 0;
    int flutes = 0;
    bool rampHelix = false;
    bool metric = true;     // operation/document units
    bool toolMetric = true; // the TOOL's own unit system
    long long ownerWindow = 0;
};

// A metric length: the value plus its unit flag (record values are strings).
static void setMm(json& record, const char* name, const char* flag, double mm)
{
    record[name] = numToStr(mm, 4);
    record[flag] = "1";
}

// A length in the given unit system: millimetres (flag "1") or inches (flag "0").
static void setLen(json& record, const char* name, const char* flag, double mm, bool metric)
{
    if (metric) { setMm(record, name, flag, mm); return; }
    record[name] = numToStr(mm / 25.4, 6);
    record[flag] = "0";
}

// HSMAdvisor's thread-form name for a tap.
static std::string tapThreadForm(const std::string& description, bool toolUnitMetric)
{
    std::string d = toLower(description);
    // Longest / most specific first so "UNEF"/"UNC" win over the bare "UN" series.
    static const struct { const char* token; const char* form; } forms[] = {
        { "unef", "UNEF" }, { "unf", "UNF" }, { "unc", "UNC" }, { "uns", "UNS" }, { "un", "UN" },
    };
    for (const auto& f : forms)
        if (d.find(f.token) != std::string::npos) return f.form;
    for (size_t i = 0; i < d.size(); ++i)
    {
        bool boundary = (i == 0) || !(d[i - 1] >= 'a' && d[i - 1] <= 'z');
        bool digit = (i + 1 < d.size()) && d[i + 1] >= '0' && d[i + 1] <= '9';
        if (d[i] == 'm' && boundary && digit) return "ISO";
    }
    return toolUnitMetric ? "ISO" : "";
}

// The tool record from Fusion's geometry.
static json toolGeometry(const HsmRequest& r)
{
    json tool = json::object();
    int tt = mapToolType(r.toolType, r.strategy);
    int has = fieldsFor(tt);
    if (tt != TT_Unknown) tool["name_id"] = std::to_string(tt); // unknown: HSMAdvisor's default type, the user picks
    tool["tool_material_id"] = std::to_string(mapToolMaterial(r.toolMaterial));
    tool["coating_id"] = "1"; // none
    // Name the tool as Fusion does (else HSMAdvisor generates one): description, else product id.
    std::string desc = trimmed(r.description), pid = trimmed(r.productId);
    if (!desc.empty() || !pid.empty()) tool["comment"] = desc.empty() ? pid : desc;
    if (!pid.empty()) tool["supplier_pid"] = pid;

    const bool tm = r.toolMetric;
    if ((has & G_Flutes) && r.flutes > 0) tool["Flute_N"] = std::to_string(r.flutes);
    if ((has & G_FluteLen) && r.fluteLength > 0) setLen(tool, "Flute_Len", "flute_len_mm", r.fluteLength, tm);
    if ((has & G_ShoulderLen) && r.shoulderLength > 0) setLen(tool, "Shoulder_Len", "shoulder_len_mm", r.shoulderLength, tm);
    if ((has & G_ShoulderDia) && r.shoulderDiameter > 0) setLen(tool, "Shoulder_Dia", "Shoulder_Dia_mm", r.shoulderDiameter, tm);
    // Shank_Dia is shown as "holder size" on a boring head; it still takes Fusion's shaft diameter.
    if ((has & G_Shank) && r.shaftDiameter > 0) setLen(tool, "Shank_Dia", "Shank_Dia_mm", r.shaftDiameter, tm);
    if ((has & G_Corner) && r.cornerRadius > 0) setLen(tool, "corner_rad", "corner_rad_mm", r.cornerRadius, tm);
    if ((has & G_Pitch) && r.threadPitch > 0) setLen(tool, "thread_pitch", "thread_pitch_m", r.threadPitch, tm);
    // For a metric tap, pre-select the thread standard
    if (tt == TT_Tap)
    {
        std::string form = tapThreadForm(r.description, r.toolMetric);
        if (!form.empty()) tool["thread_form"] = form;
    }

    std::string tl = toLower(r.toolType);
    bool isThread = tl.find("thread") != std::string::npos;
    bool isPointTool = tl.find("counter sink") != std::string::npos || tl.find("drill") != std::string::npos;
    if (!isThread && (has & G_Angle))
    {
        // HSMAdvisor stores a lead angle plus the mode the UI shows it in. Point tools (countersink,
        // drills) are defined by their tip angle; everything else by the taper, written even when 0
        // so the tool cannot keep HSMAdvisor's default lead angle.
        if (isPointTool && r.tipAngle > 0)
        {
            tool["leadangle_mode"] = "2"; // tip
            tool["leadangle"] = numToStr(90.0 - r.tipAngle / 2.0, 4);
        }
        else
        {
            double taper = tl.find("dovetail") != std::string::npos ? -r.taperAngle : r.taperAngle;
            tool["leadangle_mode"] = "1"; // taper
            tool["leadangle"] = numToStr(90.0 - taper, 4);
        }
    }

    // HSMAdvisor's single diameter field is labelled "tip diameter", but for most types that is
    // really the tool diameter. Use Fusion's tip diameter only for the genuinely tapered types.
    bool useTipDia = tt == TT_ChamferMill || tt == TT_VbitEngraver;
    // Pointed tools (V-bits) report a 0 tip diameter, which HSMAdvisor rejects: use a tiny one.
    double dia = useTipDia ? (r.tipDiameter > 0.001 ? r.tipDiameter : 0.001) : r.diameter;
    setLen(tool, "diameter", "diameter_mm", dia, tm);
    if (has & G_TipDia) setLen(tool, "Tip_Diameter", "Tip_Diameter_mm", r.tipDiameter > 0 ? r.tipDiameter : r.diameter, tm);
    for (const char* flag : { "diameter_mm", "Tip_Diameter_mm", "flute_len_mm", "shoulder_len_mm",
                              "Shoulder_Dia_mm", "Shank_Dia_mm", "corner_rad_mm", "stickout_mm", "thread_pitch_m" })
        if (!tool.contains(flag)) tool[flag] = tm ? "1" : "0";
    return tool;
}

// Finds the tool in the user's HSMAdvisor library by exact name: description, then product id.
// Returns false (tool untouched) when it is not there; sets error on a connection failure.
static bool findLibraryTool(const HsmRequest& r, hsma_cancel* cancel, json& tool, HsmResult& failure)
{
    for (const std::string* name : { &r.description, &r.productId })
    {
        std::string key = trimmed(*name);
        if (key.empty()) continue;
        json query = { { "comment", key } };
        HsmResult hits = hsmRequest("FindTools", &query, 0, cancel);
        if (hits.status == HSMA_CANCELLED || (hits.status != HSMA_OK && isClientFailure(hits)))
        {
            failure = hits;
            return false;
        }
        if (hits.status != HSMA_OK || !hits.payload.contains("tools") || !hits.payload["tools"].is_array() ||
            hits.payload["tools"].empty())
            continue;

        json get = { { "guid", jstr(hits.payload["tools"][0], "guid") } };
        HsmResult loaded = hsmRequest("GetTool", &get, 0, cancel);
        if (loaded.status == HSMA_CANCELLED || (loaded.status != HSMA_OK && isClientFailure(loaded)))
        {
            failure = loaded;
            return false;
        }
        if (loaded.status == HSMA_OK && loaded.payload.contains("tool") && loaded.payload["tool"].is_object())
        {
            tool = loaded.payload["tool"];
            tool.erase("Cuts"); // the library tool's saved cuts are not part of a calculation
            return true;
        }
    }
    return false;
}

// ---- last-used settings ------------------------------------------------------------------------
// Material / machine / productivity / HSM mode the user last chose, in the add-in folder.
// Units are not remembered: the dialog follows the Fusion document's units.

static std::mutex g_settingsLock;

static std::string settingsPath() { return addinFolder() + "\\settings.txt"; }

static std::string readFile(const std::string& path)
{
    std::ifstream f(path.c_str(), std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static KvMap readSettings()
{
    std::lock_guard<std::mutex> guard(g_settingsLock);
    return parseKvText(readFile(settingsPath()));
}

// Returns whether the new file is in place (on failure the old one is left untouched).
static bool updateSettings(const KvMap& changes)
{
    std::lock_guard<std::mutex> guard(g_settingsLock);
    KvMap m = parseKvText(readFile(settingsPath()));
    for (const auto& c : changes)
    {
        if (c.second.empty()) m.erase(c.first);
        else m[c.first] = c.second;
    }
    const std::string path = settingsPath(), tmp = path + ".tmp";
    {
        std::ofstream f(tmp.c_str(), std::ios::binary | std::ios::trunc);
        for (const auto& kv : m) f << kv.first << "=" << kv.second << "\n";
        f.flush();
        if (!f) { f.close(); DeleteFileA(tmp.c_str()); return false; }
    }
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileA(tmp.c_str());
        return false;
    }
    return true;
}

// Plugin options set in the Settings dialog (stored in settings.txt; absent keys = defaults).
struct PluginOptions
{
    bool holderNeck = true;  // add a slim holder neck to the stick-out
    int holderNeckPct = 105; // a holder segment counts while its widest diameter <= this % of the shank
};
static PluginOptions g_options;
static const int kHolderNeckPctMin = 100, kHolderNeckPctMax = 200;

static int clampHolderNeckPct(int pct) { return (std::min)((std::max)(pct, kHolderNeckPctMin), kHolderNeckPctMax); }

static void loadOptions()
{
    KvMap m = readSettings();
    g_options.holderNeck = kvGet(m, "holder_neck", "1") == "1";
    g_options.holderNeckPct = clampHolderNeckPct(std::atoi(kvGet(m, "holder_neck_pct", "105").c_str()));
    g_autoUpdateCheck = kvGet(m, "auto_update_check", "1") == "1";
}

static void saveOptions()
{
    updateSettings({ { "holder_neck", g_options.holderNeck ? "1" : "0" },
                     { "holder_neck_pct", std::to_string(g_options.holderNeckPct) },
                     { "auto_update_check", g_autoUpdateCheck ? "1" : "0" } });
}

// The apply window's per-category checkboxes, as apply_* keys in settings.txt.
static bool saveApplyPrefs()
{
    KvMap changes = { { "apply_all", "" } }; // drop the old master switch
    for (const char* c : kApplyCategories)
        changes[std::string("apply_") + c] = applyChecked(c) ? "1" : "0";
    return updateSettings(changes);
}

// Earlier versions (up to 0.4.x) kept these in apply_prefs.txt with unprefixed keys.
static void loadApplyPrefs()
{
    KvMap m = readSettings();
    std::string prefix = "apply_";
    const std::string oldPath = addinFolder() + "\\apply_prefs.txt";
    bool fromOldFile = false;
    bool inSettings = false;
    for (const char* c : kApplyCategories)
        inSettings = inSettings || m.count(prefix + c);
    if (!inSettings)
    {
        std::string old = readFile(oldPath);
        if (!old.empty())
        {
            m = parseKvText(old);
            prefix.clear();
            fromOldFile = true;
        }
    }
    g_apply.clear();
    for (const char* c : kApplyCategories)
    {
        auto it = m.find(prefix + c);
        if (it != m.end()) g_apply[c] = it->second == "1";
    }
    if (fromOldFile && saveApplyPrefs())
        DeleteFileA(oldPath.c_str());
}

struct LastSettings
{
    std::string materialId, machineId, productivity, hss;
};

// <tag>value</tag> of the settings.xml earlier versions wrote.
static std::string xmlTag(const std::string& text, const std::string& tag)
{
    size_t b = text.find("<" + tag + ">");
    if (b == std::string::npos) return "";
    b += tag.size() + 2;
    size_t e = text.find("</" + tag + ">", b);
    return e == std::string::npos ? "" : trimmed(text.substr(b, e - b));
}

static LastSettings loadLastSettings()
{
    LastSettings s;
    KvMap m = readSettings();
    s.materialId = kvGet(m, "material_id", "");
    s.machineId = kvGet(m, "machine_id", "");
    s.productivity = kvGet(m, "productivity", "");
    s.hss = kvGet(m, "hss", "");
    if (!s.materialId.empty() || !s.machineId.empty() || !s.productivity.empty() || !s.hss.empty())
        return s;
    std::string xml = readFile(addinFolder() + "\\settings.xml"); // written by versions up to 0.4
    if (!xml.empty())
    {
        s.materialId = xmlTag(xml, "material_id");
        s.machineId = xmlTag(xml, "machine_id");
        s.productivity = xmlTag(xml, "productivity");
        s.hss = xmlTag(xml, "hsm");
    }
    return s;
}

static void saveLastSettings(const json& cut)
{
    std::string material = jstr(cut, "material_id");
    updateSettings({ { "material_id", (!material.empty() && material != "0") ? material : std::string() },
                     { "machine_id", jstr(cut, "machine_id") },
                     { "productivity", jstr(cut, "productivity") },
                     { "hss", jstr(cut, "high_speed_machining") == "1" ? "1" : "0" } });
}

// ---- the request ---------------------------------------------------------------------------------

// Seeds HSMAdvisor with the operation's tool and cut, lets the user edit it in the HSMAdvisor
// calculator and returns the result.
static HsmOutcome processRequest(const HsmRequest& r, hsma_cancel* cancel)
{
    HsmOutcome out;
    if (g_hsmaLoad != HSMA_LOAD_OK || !g_client)
    {
        out.error = g_hsmaLoad == HSMA_LOAD_TOO_OLD
            ? "The HSMAdvisor integration component (HSMAdvisorIntegration.dll) is outdated. Update HSMAdvisor or reinstall the add-in."
            : "The HSMAdvisor integration component (HSMAdvisorIntegration.dll) is missing. Reinstall the add-in.";
        return out;
    }
    startUpdateCheck();

    auto fail = [&](const HsmResult& res) {
        if (res.status == HSMA_CANCELLED) out.status = HsmOutcome::Cancel;
        else out.error = friendlyError(res);
        return out;
    };

    // 1. The tool: the user's library tool when it is there (its saved data), else Fusion's geometry.
    json tool;
    HsmResult failure;
    failure.status = HSMA_OK;
    bool found = findLibraryTool(r, cancel, tool, failure);
    if (failure.status != HSMA_OK) return fail(failure);
    if (!found) tool = toolGeometry(r);

    // 2. The cut. Stick-out is editable even for a library tool, so take Fusion's (body length):
    // deflection and rigidity then reflect the real setup. Skipped for types that don't take it.
    json cut = json::object();
    const bool toolRecMetric = found ? jstr(tool, "diameter_mm") != "0" : r.toolMetric;
    if (r.stickout > 0 && (fieldsFor(mapToolType(r.toolType, r.strategy)) & G_Stickout))
        setLen(tool, "stickout", "stickout_mm", r.stickout, toolRecMetric);
    // The cut's diameter and stick-out win over the tool's (they are what HSMAdvisor's Tool Data shows),
    // and an absent cut unit flag would turn the tool's millimetres into inches: send them on the cut
    // too, with the tool's values and flags. Re-applied after ConvertUnits so they stay in the tool's unit.
    auto toolDimsToCut = [&]()
    {
        for (const char* name : { "diameter", "stickout" })
        {
            std::string flag = std::string(name) + "_mm";
            if (jstr(tool, name).empty()) continue;
            cut[name] = jstr(tool, name);
            cut[flag] = jstr(tool, flag.c_str()).empty() ? "0" : jstr(tool, flag.c_str());
        }
    };
    toolDimsToCut();
    // The operation's engagement seeds HSMAdvisor's cut.
    if (r.docIn > 0) setMm(cut, "doc", "doc_mm", r.docIn);
    if (r.wocIn > 0) setMm(cut, "woc", "woc_mm", r.wocIn);
    if (r.rampAngle > 0) cut["ramp"] = numToStr(r.rampAngle, 4); // degrees
    if (r.rampHelix)
    {
        cut["rampmilling"] = "0";
        cut["circle_comp"] = "1";
    }

    // Open where the previous run left off: material, machine, productivity, HSM.
    LastSettings last = loadLastSettings();
    cut["material_id"] = last.materialId.empty() ? "227" : last.materialId; // default until one is picked
    cut["productivity"] = last.productivity.empty() ? "4" : last.productivity; // slider -> x1.0
    if (!last.machineId.empty()) cut["machine_id"] = last.machineId;
    if (!last.hss.empty()) cut["high_speed_machining"] = last.hss;
    for (const char* flag : { "input_units_mm", "result_units_mm", "feed_mm", "sfm_mm", "ipt_mm", "peck_mm", "depth_mm" })
        cut[flag] = "1";

    json seed = { { "calculation", { { "tool", tool }, { "cut", cut } } }, { "metric", r.metric } };
    HsmResult seeded = hsmRequest("ConvertUnits", &seed, 0, cancel);
    if (seeded.status == HSMA_CANCELLED || (seeded.status != HSMA_OK && isClientFailure(seeded))) return fail(seeded);
    if (seeded.status == HSMA_OK && seeded.payload.contains("calculation") && seeded.payload["calculation"].is_object())
    {
        const json& c = seeded.payload["calculation"];
        if (c.contains("cut") && c["cut"].is_object()) cut = c["cut"];
    }
    toolDimsToCut();

    // 3. The HSMAdvisor calculator, owned by Fusion's window.
    std::string prompt = "Select workpiece material and machine, then click OK to apply to Fusion.";
    if (!found)
    {
        std::string desc = trimmed(r.description), pid = trimmed(r.productId);
        prompt = "Tool not found in your HSMAdvisor library (" + (desc.empty() ? std::string("no description") : desc) +
                 (pid.empty() ? std::string() : ", " + pid) + "). Check the tool and cut values, then click OK to apply to Fusion.";

        {
            std::lock_guard<std::mutex> guard(g_noticeLock);
            g_noticeText = "Tool not found in your HSMAdvisor library: " + (desc.empty() ? std::string("(no description)") : desc) +
                           (pid.empty() ? std::string() : ", " + pid) +
                           ".\nHSMAdvisor will open with the tool geometry from Fusion.";
            g_noticeShown = false;
        }
       
        if (app && !g_stopping)
        {
            app->fireCustomEvent(kToolNotFoundEventId, "");
            std::unique_lock<std::mutex> lock(g_noticeLock);
            g_noticeDone.wait(lock, [] { return g_noticeShown || g_stopping; });
        }
        if (g_stopping)
        {
            out.status = HsmOutcome::Cancel;
            return out;
        }
    }
    // tool_is_new defaults to true: a library tool must say it is not, or auto-save adds it twice.
    json edit = { { "calculation", { { "tool", tool }, { "cut", cut }, { "tool_is_new", !found } } }, { "prompt", prompt }, { "calculate_first", true } };
    HsmResult edited = hsmRequest("EditCalculation", &edit, r.ownerWindow, cancel);
    if (edited.status != HSMA_OK) return fail(edited);
    if (!edited.payload.contains("calculation") || !edited.payload["calculation"].is_object())
    {
        out.error = "HSMAdvisor returned no calculation.";
        return out;
    }
    json calculation = edited.payload["calculation"];
    if (calculation.contains("cut")) saveLastSettings(calculation["cut"]);

    // 4. Report the results exactly as HSMAdvisor returned them, each with its own unit flag.
    json resultCut = calculation.is_object() && calculation.contains("cut") ? calculation["cut"] : json::object();
    auto num = [&](const char* key) { return strtod(jstr(resultCut, key).c_str(), nullptr); };
    auto qty = [&](const char* key, const char* flag) { return HsmQty{ num(key), jstr(resultCut, flag) != "0" }; };

    out.status = HsmOutcome::Ok;
    out.rpm = (int)num("rpm");
    out.rpmPlunge = (int)num("rpm_plunge");
    out.feedCut = qty("feed", "feed_mm");
    out.feedPlunge = qty("feed_plunge", "feed_mm"); // no flag of its own
    out.doc = qty("doc", "doc_mm");
    out.woc = qty("woc", "woc_mm");
    out.peck = qty("peck", "peck_mm");
    out.rampAngle = num("ramp");
    out.circleRamp = jstr(resultCut, "circle_comp") == "1";

    // Attach update info if a newer release was found by now.
    std::lock_guard<std::mutex> guard(g_updateLock);
    if (!g_updateVersion.empty())
    {
        out.updateVersion = g_updateVersion;
        out.currentVersion = pluginVersion();
        out.updateUrl = g_updateUrl;
    }
    return out;
}

// Waits for the previous request's worker and releases its token (main thread).
static void finishWorker()
{
    if (g_worker.joinable()) g_worker.join();
    if (g_cancel)
    {
        g_hsma.cancel_destroy(g_cancel);
        g_cancel = nullptr;
    }
}

// Runs the request on a worker thread, then fires the custom event so the result is applied on
// Fusion's main thread. Never blocks Fusion's UI thread.
static void runHsmAdvisorAsync(const HsmRequest& request)
{
    finishWorker(); // one request at a time: the previous one already delivered its result
    g_cancel = g_hsmaLoad == HSMA_LOAD_OK ? g_hsma.cancel_create() : nullptr;
    hsma_cancel* cancel = g_cancel;
    g_worker = std::thread([request, cancel]()
    {
        HsmOutcome out;
        try // an exception escaping this thread would terminate Fusion
        {
            out = processRequest(request, cancel);
        }
        catch (const std::exception& e)
        {
            out = HsmOutcome();
            out.error = std::string("Unexpected error: ") + e.what();
        }
        catch (...)
        {
            out = HsmOutcome();
            out.error = "Unexpected error.";
        }
        {
            std::lock_guard<std::mutex> guard(g_outcomeLock);
            g_outcome = out;
        }
        if (app && !g_stopping)
            app->fireCustomEvent(kHostDoneEventId, "");
    });
}

// Connects the add-in to the integration client (run()).
static void startHsmAdvisorClient()
{
    g_stopping = false; // the add-in can be stopped and run again in one Fusion session
    std::wstring bundled = addinFolderW() + L"\\HSMAdvisorIntegration.dll";
    g_hsmaLoad = hsma_load(&g_hsma, bundled.c_str());
    if (g_hsmaLoad != HSMA_LOAD_OK) return;
    g_client = g_hsma.client_create("HSMAdvisor Plugin for Fusion 360", pluginVersion().c_str());
    if (g_client) g_hsma.client_set_minimum_version(g_client, kMinimumHSMAdvisor);
}

// Closes an open HSMAdvisor dialog, waits for the request to end and releases the client (stop()).
// HSMAdvisor itself exits a few seconds after Fusion is gone.
static void stopHsmAdvisorClient()
{
    {
        std::lock_guard<std::mutex> guard(g_noticeLock);
        g_stopping = true;
    }
    g_noticeDone.notify_all();
    if (g_cancel) g_hsma.cancel_signal(g_cancel);
    finishWorker();
    if (g_updateThread.joinable()) g_updateThread.join();
    if (g_manualCheckThread.joinable()) g_manualCheckThread.join();
    g_manualCheckBusy = false;
    if (g_client)
    {
        g_hsma.client_destroy(g_client);
        g_client = nullptr;
    }
    if (g_hsmaLoad == HSMA_LOAD_OK) hsma_unload(&g_hsma);
    g_hsmaLoad = HSMA_LOAD_NOT_FOUND;
}

// Finds the CAM operation among the current selections.
static Ptr<Operation> selectedOperation()
{
    Ptr<Selections> sels = ui->activeSelections();
    size_t count = sels ? sels->count() : 0;
    for (size_t i = 0; i < count; ++i)
    {
        Ptr<Selection> sel = sels->item(i);
        Ptr<Base> ent = sel ? sel->entity() : nullptr;
        Ptr<Operation> op = ent;
        if (op) return op;
    }
    return nullptr;
}

// State shared between the launch main thread, the host-done handler, and the
// results dialog (all on the main thread).
static bool g_hostBusy = false;
static Ptr<Operation> g_pendingOp;
static HsmOutcome g_pendingResult; // last result, for the results dialog
static const char* kApplyCmdId = "HSMAdvisorApplyCmd";
static Ptr<CommandDefinition> g_applyCmdDef;

// A single results dialog: one table row per proposed change, each with its own
// checkbox, showing the current (old) and proposed (new) value.
struct PendingWrite { std::string name, expr; };  // parameter + expression to set
struct PlanItem
{
    std::string cbId;        // checkbox input id for this row
    std::string category;    // rpm / feed / ad / ae -- for the persisted default
    std::string name;        // raw CAM parameter id (for old-value lookup + tooltip)
    std::string label;       // name shown in the table
    std::string oldv;        // current value, evaluated, in the same unit as newv
    std::string newv;        // proposed value, in exactly the unit that will be written
    std::string oldTip;      // tooltip for the Old cell: the raw expression/formula
    std::vector<PendingWrite> writes; // what to write if this row is checked
    bool defaultOn;          // initial checkbox state (from saved prefs)
};
static std::vector<PlanItem> g_plan;
static std::vector<std::string> g_planNotes; // parameters that can't be set here
static std::string g_planOpName;

static const std::string kRepoUrl = "https://github.com/UnperfektLab/HSMAdvisor-Plugin-for-Fusion-360";

static void openUrl(const std::string& url)
{
    ShellExecuteW(nullptr, L"open", utf8ToWide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static std::string urlEncode(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s)
    {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out += (char)c;
        else
        {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

// New issue with the versions filled in, the user edits it on GitHub before submitting.
static void openBugReport()
{
    std::string hsm;
    {
        std::lock_guard<std::mutex> guard(g_hsmVersionLock);
        hsm = g_hsmVersion;
    }
    std::string body =
        "**What happened**\n\n\n"
        "**What you expected**\n\n\n"
        "**Steps to reproduce** (operation type, document and tool units)\n\n\n"
        "---\n"
        "Plugin: " + pluginVersion() + "\n"
        "Fusion: " + (app ? app->version() : std::string()) + "\n"
        "HSMAdvisor: " + (hsm.empty() ? std::string("(not used yet in this Fusion session)") : hsm) + "\n";
    openUrl(kRepoUrl + "/issues/new?body=" + urlEncode(body));
}

static void openIdeas()
{
    openUrl(kRepoUrl + "/discussions/new?category=ideas");
}

static bool g_updateOffered = false; // the automatic offer comes at most once per session

static void offerUpdate(const std::string& cur, const std::string& ver, const std::string& url)
{
    g_updateOffered = true;
    const std::string relPage = kRepoUrl + "/releases/latest";

    std::string msg = "A new version of HSMAdvisor Plugin is available.\n\n";
    msg += "Installed: " + (cur.empty() ? std::string("(unknown)") : cur) + "\n";
    msg += "Available: " + ver + "\n\n";
    msg += url.empty()
        ? "Open the download page in your browser?"
        : "Download the installer in your browser?\nThen close Fusion 360 and run the downloaded installer.";

    DialogResults ans = ui->messageBox(msg, "HSMAdvisor Plugin update",
                                       YesNoButtonType, QuestionIconType);
    if (ans != DialogYes) return;

    openUrl(url.empty() ? relPage : url);
}

static void maybeOfferUpdate(const HsmOutcome& out)
{
    if (g_updateOffered || out.updateVersion.empty()) return;
    offerUpdate(out.currentVersion, out.updateVersion, out.updateUrl);
}

class UpdateCheckedHandler : public CustomEventHandler
{
public:
    void notify(const Ptr<CustomEventArgs>& /*args*/) override
    {
        LatestRelease r;
        {
            std::lock_guard<std::mutex> guard(g_updateLock);
            r = g_manualCheckResult;
        }
        g_manualCheckBusy = false;
        if (!ui || g_stopping) return;
        const std::string cur = pluginVersion();
        if (!r.ok)
            ui->messageBox("Could not check for updates. Check your internet connection and try again.",
                           "HSMAdvisor Plugin update", OKButtonType, WarningIconType);
        else if (compareVersions(r.tag, cur) > 0)
            offerUpdate(cur, r.tag, r.url);
        else
            ui->messageBox("You have the latest version (" + cur + ").", "HSMAdvisor Plugin update",
                           OKButtonType, InformationIconType);
    }
};
static UpdateCheckedHandler g_onUpdateChecked;

// Regenerates the toolpath for a single operation, so
// the user doesn't have to regenerate by hand.
static void regenerateOperation(const Ptr<Operation>& op)
{
    if (!op)
        return;
    Ptr<Document> doc = app ? app->activeDocument() : nullptr;
    Ptr<Products> products = doc ? doc->products() : nullptr;
    Ptr<CAM> cam = products ? products->itemByProductType("CAMProductType") : nullptr;
    if (cam)
        cam->generateToolpath(op);
}

// Builds the results-table preview (parameter, old, new) and the list of parameter writes to apply later.
static void planHostResult(const Ptr<Operation>& op, const HsmOutcome& out)
{
    if (!op)
        return;

    const int rpm = out.rpm, rpmPlunge = out.rpmPlunge;
    const HsmQty &feedCut = out.feedCut, &feedPlunge = out.feedPlunge, &doc = out.doc, &woc = out.woc, &peck = out.peck;
    const double rampOut = out.rampAngle;
    const bool circleRamp = out.circleRamp;

    Ptr<CAMParameters> ops = op->parameters();
    if (!ops)
    {
        ui->messageBox("The operation is no longer available to update.", "HSMAdvisor Plugin");
        return;
    }

    // Expressions to actually write, in HSMAdvisor's native units (Fusion converts them).
    std::string rpmExpr = numToStr((double)rpm, 0) + "rpm";
    std::string cutExpr = feedCut.feedExpr();

    // If is drilling operations then set feed as plunge feed, otherwise set as cutting feed.
    bool isDrill = (toLower(op->strategy()) == "drill");
    // Tapping feed is locked to thread pitch x spindle speed (Fusion derives it), so apply RPM only.
    bool isTap = readBool(ops, "isTappingOperation", false);
    bool isChamfer = isChamferEngagement(op);
    const std::string feedParam = isDrill ? "tool_feedPlunge" : "tool_feedCutting";


    g_plan.clear();
    g_planNotes.clear();
    g_planOpName = op->name();

    // Old column: the operation's current value, evaluated (a number, never a formula), in the SAME
    // unit and precision as that row's New value so the two compare 1:1.
    auto oldValue = [&](const std::string& category, const std::string& name, bool newMm) -> std::string
    {
        if (category == "rampType") return readChoice(ops, name, readExpr(ops, name));
        double val;
        if (!readFloatVal(ops, name, val)) return readExpr(ops, name); // no numeric value
        if (category == "rpm" || category == "plungeRpm") return numToStr(val, 0) + " rpm";
        if (category == "rampAngle") return numToStr(val, 3) + " deg"; // val already in degrees
        bool isFeed = (category == "feed" || category == "plungeFeed" || category == "ramp");
        double mmVal = isFeed ? val : val * 10.0;
        HsmQty q{ newMm ? mmVal : mmVal / 25.4, newMm };
        return isFeed ? q.feedDisp() : q.lenDisp();
    };

    // Adds a checkbox row to the plan, checked as the user last left its category.
    // newMm: unit system of newDisplay (lengths/feeds); unit-less rows keep the default.
    auto add = [&](const std::string& category, const std::string& name,
                   const std::string& newDisplay, std::vector<PendingWrite> writes, bool newMm = true)
    {
        PlanItem it;
        it.cbId = "hsm_row" + std::to_string(g_plan.size());
        it.category = category;
        it.name = name;
        it.label = friendlyParamName(name);
        it.oldv = oldValue(category, name, newMm);
        it.oldTip = readExpr(ops, name);
        it.newv = newDisplay;
        it.writes = std::move(writes);
        it.defaultOn = applyChecked(category);
        g_plan.push_back(std::move(it));
    };

    if (rpm > 0 && hasParam(ops, "tool_spindleSpeed"))
        add("rpm", "tool_spindleSpeed", numToStr((double)rpm, 0) + " rpm",
            { { "tool_spindleSpeed", rpmExpr } });

    if (feedCut.v > 0.0 && !isTap && hasParam(ops, feedParam))
    {
        // The row shows the primary feed parameter; for milling the same value also goes
        // to entry/exit/transition.
        std::vector<PendingWrite> w;
        if (isDrill)
            w.push_back({ "tool_feedPlunge", cutExpr });
        else
            for (const char* fn : { "tool_feedCutting", "tool_feedEntry",
                                    "tool_feedExit", "tool_feedTransition" })
                w.push_back({ fn, cutExpr });
        add("feed", feedParam, feedCut.feedDisp(),
            w, feedCut.mm);
    }

    // Plunge feed (HSMAdvisor FEED_Plunge) -> Fusion plunge & ramp feeds.
    if (!isDrill && feedPlunge.v > 0.0)
    {
        std::string plungeExpr = feedPlunge.feedExpr();
        std::string plungeDisp = feedPlunge.feedDisp();
        if (hasParam(ops, "tool_feedPlunge"))
            add("plungeFeed", "tool_feedPlunge", plungeDisp,
                { { "tool_feedPlunge", plungeExpr } }, feedPlunge.mm);
        if (hasParam(ops, "tool_feedRamp"))
            add("ramp", "tool_feedRamp", plungeDisp,
                { { "tool_feedRamp", plungeExpr } }, feedPlunge.mm);
    }

    // Plunge RPM (HSMAdvisor RPM_Plunge -> Fusion ramp spindle speed).
    if (!isDrill && rpmPlunge > 0 && hasParam(ops, "tool_rampSpindleSpeed"))
    {
        std::string rpmPlungeExpr = numToStr((double)rpmPlunge, 0);
        add("plungeRpm", "tool_rampSpindleSpeed", rpmPlungeExpr + " rpm",
            { { "tool_rampSpindleSpeed", rpmPlungeExpr + "rpm" } });
    }

    // Switch the operation to a helix ramp and push HSMAdvisor's ramp angle (res.Ramp) into Fusion.
    if (circleRamp && hasParam(ops, "rampType"))
        add("rampType", "rampType", "helix", { { "rampType", "helix" } });
    if (circleRamp && rampOut > 0.0 && hasParam(ops, "rampAngle"))
        add("rampAngle", "rampAngle", numToStr(rampOut, 3) + " deg",
            { { "rampAngle", numToStr(rampOut, 3) + "deg" } });

    // Depth of cut: milling -> maximumStepdown; drilling -> peckingDepth; chamfer ->
    // chamferTipOffset. Width of cut: milling -> optimalLoad/stepover; chamfer ->
    // chamferWidth.
    if (isDrill)
    {
        if (peck.v > 0.0 && !isTap)
        {
            if (hasParam(ops, "peckingDepth"))
                add("ad", "peckingDepth", peck.lenDisp(), { { "peckingDepth", peck.lenExpr() } }, peck.mm);
            else
                g_planNotes.push_back(friendlyParamName("peckingDepth") + " not set");
        }
    }
    else if (isChamfer)
    {
        // Inverse of the seeding: WOC -> chamferWidth, DOC -> chamferTipOffset, where
        // chamferTipOffset = DOC - chamferWidth / tan(flank angle). effWidth is the width
        // that will be in effect (the new WOC if it is written, else the current width).
        double t = chamferTan(chamferHalfAngleDeg(op->tool() ? op->tool()->parameters() : nullptr));
        double effWidth = (woc.v > 0.0) ? woc.toMm() : readLenMm(ops, "chamferWidth", 0.0);
        if (woc.v > 0.0)
        {
            if (hasParam(ops, "chamferWidth"))
                add("ae", "chamferWidth", woc.lenDisp(), { { "chamferWidth", woc.lenExpr() } }, woc.mm);
            else
                g_planNotes.push_back(friendlyParamName("chamferWidth") + " not set");
        }
        if (doc.v > 0.0)
        {
            if (hasParam(ops, "chamferTipOffset"))
            {
                double depth = (t > 1e-9) ? effWidth / t : 0.0;
                double tipMm = doc.toMm() - depth;
                HsmQty tip = doc.sameUnitFromMm(tipMm);
                add("ad", "chamferTipOffset", tip.lenDisp(),
                    { { "chamferTipOffset", tip.lenExpr() } }, tip.mm);
            }
            else g_planNotes.push_back(friendlyParamName("chamferTipOffset") + " not set");
        }
    }
    else
    {
        if (doc.v > 0.0)
        {
            if (hasParam(ops, "maximumStepdown"))
                add("ad", "maximumStepdown", doc.lenDisp(), { { "maximumStepdown", doc.lenExpr() } }, doc.mm);
            else
                g_planNotes.push_back("no depth param on this strategy");
        }
        if (woc.v > 0.0)
        {
            std::string wp = firstExistingName(ops, { "optimalLoad", "maximumStepover", "stepover" });
            if (!wp.empty())
                add("ae", wp, woc.lenDisp(), { { wp, woc.lenExpr() } }, woc.mm);
            else
                g_planNotes.push_back("no radial param on this strategy");
        }
    }
}

// Fired when the host has returned a result. On success it plans the changes and opens
// the single results dialog (checkbox + old + new per parameter). g_hostBusy stays true
// until that dialog is destroyed.
class HostDoneHandler : public CustomEventHandler
{
public:
    void notify(const Ptr<CustomEventArgs>& /*args*/) override
    {
        HsmOutcome out;
        {
            std::lock_guard<std::mutex> guard(g_outcomeLock);
            out = g_outcome;
        }

        if (out.status == HsmOutcome::Ok)
        {
            g_pendingResult = out;
            planHostResult(g_pendingOp, out);

            if ((!g_plan.empty() || !g_planNotes.empty()) && g_applyCmdDef)
            {
                g_applyCmdDef->execute(); // show the single results dialog
            }
            else
            {
                if (g_plan.empty() && g_planNotes.empty())
                    ui->messageBox("HSMAdvisor returned no values that apply to this operation.",
                                   "HSMAdvisor Plugin");
                g_pendingOp = nullptr;
                g_pendingResult = HsmOutcome();
                g_hostBusy = false;
            }
        }
        else
        {
            if (out.status != HsmOutcome::Cancel)
                ui->messageBox("HSMAdvisor did not return a result:\n" +
                               (out.error.empty() ? std::string("unknown error") : out.error), "HSMAdvisor Plugin");
            g_pendingOp = nullptr;
            g_hostBusy = false;
        }
    }
};
static HostDoneHandler g_onHostDone;

class ToolNotFoundHandler : public CustomEventHandler
{
public:
    void notify(const Ptr<CustomEventArgs>& /*args*/) override
    {
        std::string text;
        {
            std::lock_guard<std::mutex> guard(g_noticeLock);
            text = g_noticeText;
        }
        if (ui && !text.empty() && !g_stopping)
            ui->messageBox(text, "HSMAdvisor Plugin", OKButtonType, InformationIconType);
        {
            std::lock_guard<std::mutex> guard(g_noticeLock);
            g_noticeShown = true;
        }
        g_noticeDone.notify_all();
    }
};
static ToolNotFoundHandler g_onToolNotFound;

// --- single results dialog: a checkbox + old + new per parameter -------------
class ApplyExecuteHandler : public CommandEventHandler
{
public:
    void notify(const Ptr<CommandEventArgs>& eventArgs) override
    {
        Ptr<Command> cmd = eventArgs ? eventArgs->command() : nullptr;
        Ptr<CommandInputs> inputs = cmd ? cmd->commandInputs() : nullptr;
        if (!inputs) return;

        Ptr<CAMParameters> ops = g_pendingOp ? g_pendingOp->parameters() : nullptr;
        std::vector<std::string> failed;

        for (const PlanItem& item : g_plan)
        {
            Ptr<BoolValueCommandInput> cb = inputs->itemById(item.cbId);
            bool on = cb ? cb->value() : item.defaultOn;

            g_apply[item.category] = on; // next run defaults the same way

            if (on && ops)
                for (const PendingWrite& w : item.writes)
                    if (trySet(ops, w.name, w.expr) == SetResult::Failed)
                        failed.push_back(w.name);
        }
        saveApplyPrefs();

        if (!failed.empty())
        {
            std::string m = "Could not set: ";
            for (size_t i = 0; i < failed.size(); ++i)
                m += (i ? ", " : "") + friendlyParamName(failed[i]);
            ui->messageBox(m, "HSMAdvisor Plugin");
        }

        Ptr<BoolValueCommandInput> regen = inputs->itemById("hsm_regen");
        if (!regen || regen->value())
            regenerateOperation(g_pendingOp);

        // Surface any available plugin update (once per session).
        maybeOfferUpdate(g_pendingResult);
    }
};
static ApplyExecuteHandler g_onApplyExecute;

// Fires on OK and Cancel; always clears the shared state.
class ApplyDestroyHandler : public CommandEventHandler
{
public:
    void notify(const Ptr<CommandEventArgs>& /*args*/) override
    {
        g_pendingOp = nullptr;
        g_pendingResult = HsmOutcome();
        g_plan.clear();
        g_planNotes.clear();
        g_planOpName.clear();
        g_hostBusy = false;
    }
};
static ApplyDestroyHandler g_onApplyDestroy;

class ApplyCreatedHandler : public CommandCreatedEventHandler
{
public:
    void notify(const Ptr<CommandCreatedEventArgs>& eventArgs) override
    {
        Ptr<Command> cmd = eventArgs->command();
        if (!cmd) return;
        cmd->execute()->add(&g_onApplyExecute);
        cmd->destroy()->add(&g_onApplyDestroy);

        Ptr<CommandInputs> inputs = cmd->commandInputs();
        if (!inputs) return;

        Ptr<TextBoxCommandInput> title = inputs->addTextBoxCommandInput(
            "hsm_title", "", "<b>Apply to '" + g_planOpName + "'</b>", 1, true);
        if (title) title->isFullWidth(true);

        // Table: [checkbox] | Parameter | Old | New
        Ptr<TableCommandInput> table =
            inputs->addTableCommandInput("hsm_table", "", 4, "1:4:3:3");
        if (table)
        {
            table->hasGrid(true);
            table->isFullWidth(true);
            int visRows = (int)g_plan.size() + 1; // + header
            table->minimumVisibleRows(visRows);
            table->maximumVisibleRows(visRows);

            auto textCell = [&](const std::string& id, const std::string& text,
                                int row, int col, bool header, const std::string& tip = "")
            {
                std::string t = header ? ("<b>" + text + "</b>") : text;
                Ptr<TextBoxCommandInput> tb = inputs->addTextBoxCommandInput(id, "", t, 1, true);
                if (tb)
                {
                    if (!tip.empty()) tb->tooltip(tip);
                    table->addCommandInput(tb, row, col);
                }
            };

            textCell("hsm_h0", "",          0, 0, true);
            textCell("hsm_h1", "Parameter", 0, 1, true);
            textCell("hsm_h2", "Old",       0, 2, true);
            textCell("hsm_h3", "New",       0, 3, true);

            for (size_t i = 0; i < g_plan.size(); ++i)
            {
                const PlanItem& it = g_plan[i];
                int r = (int)i + 1;
                Ptr<BoolValueCommandInput> cb =
                    inputs->addBoolValueInput(it.cbId, "", true, "", it.defaultOn);
                if (cb) table->addCommandInput(cb, r, 0);
                std::string pfx = "hsm_c" + std::to_string(i);
                textCell(pfx + "n", it.label, r, 1, false, it.name);    // hover: raw id
                textCell(pfx + "o", it.oldv, r, 2, false, it.oldTip);   // hover: expression
                textCell(pfx + "w", it.newv, r, 3, false);
            }
        }

        if (!g_planNotes.empty())
        {
            std::string notes = "Not available on this operation: ";
            for (size_t i = 0; i < g_planNotes.size(); ++i)
                notes += (i ? "; " : "") + g_planNotes[i];
            Ptr<TextBoxCommandInput> nb = inputs->addTextBoxCommandInput(
                "hsm_notes", "", notes, 1, true);
            if (nb) nb->isFullWidth(true);
        }

        inputs->addBoolValueInput("hsm_regen", "Regenerate toolpath", true, "", true);
    }
};
static ApplyCreatedHandler g_onApplyCreated;

// Main flow: read the selected operation's tool geometry, then launch the HSMAdvisor
// dialog host without blocking Fusion. The result is applied later, when the host
// exits, via the custom-event handler above.
class OnExecuteHandler : public CommandEventHandler
{
public:
    void notify(const Ptr<CommandEventArgs>& /*eventArgs*/) override
    {
        if (g_hostBusy)
        {
            ui->messageBox(
                "HSMAdvisor is already starting or open.\n"
                "Please wait for the window (first launch can take a few seconds), "
                "or close it before opening another.",
                "HSMAdvisor Plugin");
            return;
        }

        Ptr<Operation> op = selectedOperation();
        if (!op)
        {
            ui->messageBox(
                "Select a CAM operation in the browser first, then click HSMAdvisor.",
                "HSMAdvisor Plugin");
            return;
        }

        Ptr<Tool> tool = op->tool();
        if (!tool)
        {
            ui->messageBox("The selected operation has no tool.", "HSMAdvisor Plugin");
            return;
        }

        // --- read tool geometry (mm) + identity ---
        Ptr<CAMParameters> tp = tool->parameters();

        std::string toolType = readChoice(tp, "tool_type", "flat end mill");
        std::string toolMat  = readChoice(tp, "tool_material", "unspecified");
        bool toolMetric = readChoice(tp, "tool_unit", "millimeters") != "inches";
        std::string toolDesc = readString(tp, "tool_description");
        std::string toolPid  = readString(tp, "tool_productId");
        std::string opStrategy = op->strategy(); //used to pick tool type
        double diameter  = readLenMm(tp, "tool_diameter", 0.0);
        double tipDia    = readLenMm(tp, "tool_tipDiameter", 0.0);
        int    flutes    = readInt(tp, "tool_numberOfFlutes", 0);
        double cornerRad = readLenMm(tp, "tool_cornerRadius", 0.0);
        double taperAngle = readAngleDeg(tp, "tool_taperAngle", 0.0);
        double tipAngle  = readAngleDeg(tp, "tool_tipAngle", 0.0);
        double shoulderDia = readLenMm(tp, "tool_shoulderDiameter", 0.0);
        double threadPitch = readLenMm(tp, "tool_threadPitch", 0.0);
        double fluteLen  = readLenMm(tp, "tool_fluteLength", 0.0);
        double shoulder  = readLenMm(tp, "tool_shoulderLength", 0.0);
        double oal       = readLenMm(tp, "tool_overallLength", 0.0);
        double shaftDia  = readLenMm(tp, "tool_shaftDiameter", 0.0);

        // Stick-out = the Fusion tool body length + any holder neck no wider than the shank
        double stickout = readLenMm(tp, "tool_bodyLength", 0.0);
        if (stickout <= 0.0)
            stickout = oal;
        else if (g_options.holderNeck)
            stickout += holderNeckExtensionMm(tool, shaftDia, g_options.holderNeckPct / 100.0);

        // Operation engagement (ad/ae) to seed HSMAdvisor
        Ptr<CAMParameters> ops = op->parameters();
        double docIn = readLenMm(ops, "maximumStepdown", 0.0);
        double wocIn = readFirstLenMm(ops, {"optimalLoad", "maximumStepover", "stepover"});

        // Ramp angle (deg) -> HSMAdvisor ramp-angle plunge calculation.
        double rampAngle = readAngleDeg(ops, "rampAngle", 0.0);
        bool isHelixRamp = toLower(readChoice(ops, "rampType", "")) == "helix";

        // Chamfer engagements (2D Chamfer, or 2D Contour with a chamfer tool) don't use
        // stepdown/stepover
        //   WOC = chamfer width
        //   DOC = tip offset + chamfer width / tan(flank angle)
        // The flank angle is measured from the tool axis. Chamfer mills carry it as the
        // taper angle; fall back to half the tip/included angle, else 45 deg.
        if (isChamferEngagement(op))
        {
            double chamferWidth = readLenMm(ops, "chamferWidth", 0.0);
            double tipOffset = readLenMm(ops, "chamferTipOffset", 0.0);
            double t = chamferTan(chamferHalfAngleDeg(tp));
            double chamferDepth = (t > 1e-9) ? chamferWidth / t : 0.0;
            wocIn = chamferWidth;
            docIn = tipOffset + chamferDepth;
        }

        if (diameter <= 0.0)
        {
            ui->messageBox("Could not read a valid tool diameter from the operation.", "HSMAdvisor Plugin");
            return;
        }

        // --- send the tool and cut to HSMAdvisor (non-blocking) ---
        HsmRequest req;
        req.description = toolDesc;
        req.productId = toolPid;
        req.strategy = opStrategy;
        req.toolType = toolType;
        req.toolMaterial = toolMat;
        req.diameter = diameter;
        req.tipDiameter = tipDia;
        req.flutes = flutes;
        req.cornerRadius = cornerRad;
        req.taperAngle = taperAngle;
        req.tipAngle = tipAngle;
        req.shoulderDiameter = shoulderDia;
        req.threadPitch = threadPitch;
        req.fluteLength = fluteLen;
        req.shoulderLength = shoulder;
        req.shaftDiameter = shaftDia;
        req.stickout = stickout;
        req.docIn = docIn;
        req.wocIn = wocIn;
        req.rampAngle = rampAngle;
        req.rampHelix = isHelixRamp;
        Ptr<Setup> setup = op->parentSetup();
        Ptr<CAMParameters> setupParams = setup ? setup->parameters() : nullptr;
        req.metric = hasParam(setupParams, "metric") ? readBool(setupParams, "metric", true)
                                                     : readBool(ops, "metric", true);
        req.toolMetric = toolMetric;
        // Unowned: owned by Fusion the dialog is modal and freezes Fusion (fusionMainWindow(): git de4b2a5).
        req.ownerWindow = 0;

        g_pendingOp = op;
        g_hostBusy = true;
        runHsmAdvisorAsync(req);
    }
};


static OnExecuteHandler g_onExecute;

class OnCommandCreatedHandler : public CommandCreatedEventHandler
{
public:
    void notify(const Ptr<CommandCreatedEventArgs>& eventArgs) override
    {
        Ptr<Command> cmd = eventArgs->command();
        if (!cmd) return;
        cmd->execute()->add(&g_onExecute);
    }
};

static OnCommandCreatedHandler g_onCommandCreated;

// ---- Settings dialog --------------------------------------------------------------------------

static const char* kSettingsCmdId = "HSMAdvisorSettingsCmd";

// OK: store the options.
class SettingsExecuteHandler : public CommandEventHandler
{
public:
    void notify(const Ptr<CommandEventArgs>& eventArgs) override
    {
        Ptr<Command> cmd = eventArgs ? eventArgs->command() : nullptr;
        Ptr<CommandInputs> inputs = cmd ? cmd->commandInputs() : nullptr;
        if (!inputs) return;
        Ptr<BoolValueCommandInput> neck = inputs->itemById("opt_holder_neck");
        Ptr<IntegerSpinnerCommandInput> pct = inputs->itemById("opt_holder_neck_pct");
        if (neck) g_options.holderNeck = neck->value();
        if (pct) g_options.holderNeckPct = clampHolderNeckPct(pct->value());
        Ptr<BoolValueCommandInput> autoUpd = inputs->itemById("opt_auto_update");
        if (autoUpd) g_autoUpdateCheck = autoUpd->value();
        saveOptions();
    }
};
static SettingsExecuteHandler g_onSettingsExecute;

// Greys out the neck limit while the holder-neck option is off, handles the buttons.
class SettingsInputChangedHandler : public InputChangedEventHandler
{
public:
    void notify(const Ptr<InputChangedEventArgs>& eventArgs) override
    {
        Ptr<CommandInput> changed = eventArgs ? eventArgs->input() : nullptr;
        if (!changed) return;
        if (changed->id() == "opt_check_now")
        {
            startManualUpdateCheck();
            return;
        }
        if (changed->id() == "opt_report_bug")
        {
            openBugReport();
            return;
        }
        if (changed->id() == "opt_suggest_idea")
        {
            openIdeas();
            return;
        }
        if (changed->id() != "opt_holder_neck") return;
        Ptr<BoolValueCommandInput> neck = changed;
        Ptr<CommandInputs> inputs = eventArgs->inputs();
        Ptr<IntegerSpinnerCommandInput> pct = inputs ? inputs->itemById("opt_holder_neck_pct") : nullptr;
        if (neck && pct) pct->isEnabled(neck->value());
    }
};
static SettingsInputChangedHandler g_onSettingsInputChanged;

class SettingsCreatedHandler : public CommandCreatedEventHandler
{
public:
    void notify(const Ptr<CommandCreatedEventArgs>& eventArgs) override
    {
        Ptr<Command> cmd = eventArgs->command();
        if (!cmd) return;
        cmd->execute()->add(&g_onSettingsExecute);
        cmd->inputChanged()->add(&g_onSettingsInputChanged);

        Ptr<CommandInputs> inputs = cmd->commandInputs();
        if (!inputs) return;
        loadOptions(); // also picks up a hand-edited settings.txt

        Ptr<GroupCommandInput> group = inputs->addGroupCommandInput("opt_grp_stickout", "Stick-out");
        Ptr<CommandInputs> g = group ? group->children() : inputs;
        if (!g) return;
        Ptr<BoolValueCommandInput> neck = g->addBoolValueInput(
            "opt_holder_neck", "Include slim holder neck", true, "", g_options.holderNeck);
        if (neck)
            neck->tooltip("Adds the holder segments next to the tool that are no wider than the limit "
                          "(e.g. a threaded head on a neck of the same diameter) to the stick-out.");
        Ptr<IntegerSpinnerCommandInput> pct = g->addIntegerSpinnerCommandInput(
            "opt_holder_neck_pct", "Neck limit (% of shank dia.)", kHolderNeckPctMin, kHolderNeckPctMax, 1,
            g_options.holderNeckPct);
        if (pct)
        {
            pct->isEnabled(g_options.holderNeck);
            pct->tooltip("A holder segment counts while its widest diameter is at most this percentage "
                         "of the tool's shank diameter.");
        }

        Ptr<GroupCommandInput> updGroup = inputs->addGroupCommandInput("opt_grp_updates", "Updates");
        Ptr<CommandInputs> u = updGroup ? updGroup->children() : inputs;
        if (!u) return;
        Ptr<BoolValueCommandInput> autoUpd = u->addBoolValueInput(
            "opt_auto_update", "Check for updates automatically", true, "", g_autoUpdateCheck);
        if (autoUpd)
            autoUpd->tooltip("Once per Fusion session, on the first HSMAdvisor request, checks GitHub for a newer release.");
        Ptr<BoolValueCommandInput> checkNow = u->addBoolValueInput("opt_check_now", "", false, "", false);
        if (checkNow)
        {
            checkNow->text("Check now");
            checkNow->tooltip("Checks GitHub for a newer release now.");
        }

        Ptr<GroupCommandInput> fbGroup = inputs->addGroupCommandInput("opt_grp_feedback", "Feedback");
        Ptr<CommandInputs> f = fbGroup ? fbGroup->children() : inputs;
        if (!f) return;
        Ptr<BoolValueCommandInput> bug = f->addBoolValueInput("opt_report_bug", "", false, "", false);
        if (bug)
        {
            bug->text("Report a bug");
            bug->tooltip("Opens a new GitHub issue with the plugin, Fusion and HSMAdvisor versions filled in.");
        }
        Ptr<BoolValueCommandInput> idea = f->addBoolValueInput("opt_suggest_idea", "", false, "", false);
        if (idea)
        {
            idea->text("Suggest an idea");
            idea->tooltip("Opens the Ideas category of the GitHub Discussions.");
        }
    }
};
static SettingsCreatedHandler g_onSettingsCreated;

// The "Manage" panel is shared across the Milling, Turning,
// Inspection and Utilities tabs of the Manufacture workspace.
static const char* kPanelId = "CAMManagePanel";

extern "C" XI_EXPORT bool run(const char* context)
{
    app = Application::get();
    if (!app)
        return false;

    ui = app->userInterface();
    if (!ui)
        return false;

    loadApplyPrefs();
    loadOptions();
    startHsmAdvisorClient();

    // Custom event fired when HSMAdvisor has returned a result; its handler applies it
    // on Fusion's main thread.
    Ptr<CustomEvent> ce = app->registerCustomEvent(kHostDoneEventId);
    if (ce)
        ce->add(&g_onHostDone);
    Ptr<CustomEvent> notFound = app->registerCustomEvent(kToolNotFoundEventId);
    if (notFound)
        notFound->add(&g_onToolNotFound);
    Ptr<CustomEvent> updChecked = app->registerCustomEvent(kUpdateCheckedEventId);
    if (updChecked)
        updChecked->add(&g_onUpdateChecked);

    Ptr<CommandDefinitions> cmdDefs = ui->commandDefinitions();
    if (!cmdDefs)
        return false;

    // Reuse an existing definition if the add-in was reloaded without a restart.
    Ptr<CommandDefinition> cmdDef = cmdDefs->itemById(kCmdId);
    if (!cmdDef)
    {
        std::string iconFolder = addinFolder() + "/resources/HSMAdvisorPlugin";
        cmdDef = cmdDefs->addButtonDefinition(
            kCmdId,
            "HSMAdvisor Plugin",
            "Calculate feeds & speeds for the selected operation's tool and apply them.",
            iconFolder);
    }
    if (!cmdDef)
        return false;

    cmdDef->commandCreated()->add(&g_onCommandCreated);

    // The single results dialog shown after HSMAdvisor returns: a checkbox + old + new
    // per parameter; OK writes the checked rows.
    g_applyCmdDef = cmdDefs->itemById(kApplyCmdId);
    if (!g_applyCmdDef)
        g_applyCmdDef = cmdDefs->addButtonDefinition(
            kApplyCmdId, "Apply HSMAdvisor result",
            "Choose which calculated values to apply to the operation.");
    if (g_applyCmdDef)
        g_applyCmdDef->commandCreated()->add(&g_onApplyCreated);

    // The plugin's Settings dialog.
    Ptr<CommandDefinition> settingsDef = cmdDefs->itemById(kSettingsCmdId);
    if (!settingsDef)
        settingsDef = cmdDefs->addButtonDefinition(
            kSettingsCmdId, "HSMAdvisor Plugin Settings", "Options of the HSMAdvisor Plugin.",
            addinFolder() + "/resources/HSMAdvisorPlugin");
    if (settingsDef)
        settingsDef->commandCreated()->add(&g_onSettingsCreated);

    // Place the button in the Manage panel.
    Ptr<Workspaces> workspaces = ui->workspaces();
    Ptr<Workspace> camWs = workspaces ? workspaces->itemById("CAMEnvironment") : nullptr;
    if (camWs)
    {
        Ptr<ToolbarPanels> panels = camWs->toolbarPanels();
        Ptr<ToolbarPanel> panel = panels ? panels->itemById(kPanelId) : nullptr;
        if (panel)
        {
            Ptr<ToolbarControls> controls = panel->controls();
            if (controls && !controls->itemById(kCmdId))
                controls->addCommand(cmdDef);
            if (controls && settingsDef && !controls->itemById(kSettingsCmdId))
            {
                Ptr<CommandControl> sc = controls->addCommand(settingsDef, kCmdId, false);
                if (sc)
                {
                    sc->isPromotedByDefault(false);
                    sc->isPromoted(false);
                }
            }
        }
    }

    return true;
}

extern "C" XI_EXPORT bool stop(const char* context)
{
    if (ui)
    {
        Ptr<Workspaces> workspaces = ui->workspaces();
        Ptr<Workspace> camWs = workspaces ? workspaces->itemById("CAMEnvironment") : nullptr;
        if (camWs)
        {
            Ptr<ToolbarPanels> panels = camWs->toolbarPanels();
            Ptr<ToolbarPanel> panel = panels ? panels->itemById(kPanelId) : nullptr;
            if (panel)
            {
                Ptr<ToolbarControls> controls = panel->controls();
                Ptr<ToolbarControl> ctrl = controls ? controls->itemById(kCmdId) : nullptr;
                if (ctrl)
                    ctrl->deleteMe();
                Ptr<ToolbarControl> settingsCtrl = controls ? controls->itemById(kSettingsCmdId) : nullptr;
                if (settingsCtrl)
                    settingsCtrl->deleteMe();
            }
        }

        Ptr<CommandDefinitions> cmdDefs = ui->commandDefinitions();
        Ptr<CommandDefinition> cmdDef = cmdDefs ? cmdDefs->itemById(kCmdId) : nullptr;
        if (cmdDef)
            cmdDef->deleteMe();
        Ptr<CommandDefinition> applyDef = cmdDefs ? cmdDefs->itemById(kApplyCmdId) : nullptr;
        if (applyDef)
            applyDef->deleteMe();
        g_applyCmdDef = nullptr;
        Ptr<CommandDefinition> settingsDef = cmdDefs ? cmdDefs->itemById(kSettingsCmdId) : nullptr;
        if (settingsDef)
            settingsDef->deleteMe();

        ui = nullptr;
    }

    stopHsmAdvisorClient(); // closes an open HSMAdvisor dialog of this add-in

    if (app)
    {
        app->unregisterCustomEvent(kHostDoneEventId);
        app->unregisterCustomEvent(kToolNotFoundEventId);
        app->unregisterCustomEvent(kUpdateCheckedEventId);
    }

    return true;
}
