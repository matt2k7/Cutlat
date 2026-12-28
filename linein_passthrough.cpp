// linein_passthrough.cpp
// Low-latency WASAPI (Exclusive/Shared) Line-In -> Speakers passthrough
// Win32 GUI + System Tray + CLI + Built-in 64-bit 2.1 DSP (LR4 Crossover, EAPO EQ, Delay) + Task Scheduler Auto-Start.

#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <sddl.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ksmedia.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

static constexpr double kPi = 3.14159265358979323846;
static constexpr double kSqrt2Inv = 0.70710678118654752440;
static constexpr wchar_t kAppClass[] = L"LineInPassthroughWnd";
static constexpr wchar_t kAppTitle[] = L"Line-In Passthrough & 2.1 DSP";
static constexpr wchar_t kTaskName[] = L"LineInPassthrough";
static constexpr wchar_t kMutexName[] = L"Local\\LineInPassthrough_SingleInstance_V2";

// Custom window messages
static constexpr UINT WM_APP_TRAY        = WM_APP + 1;
static constexpr UINT WM_APP_LOG         = WM_APP + 2;
static constexpr UINT WM_APP_STATE       = WM_APP + 3;
static constexpr UINT WM_APP_SHOW_WINDOW = WM_APP + 4;

// Embedded Icon Resource IDs (resource.rc)
static constexpr UINT IDI_APP_RUNNING    = 101;
static constexpr UINT IDI_APP_STOPPED    = 102;

// Tray menu IDs
static constexpr UINT IDM_TRAY_SHOW   = 4001;
static constexpr UINT IDM_TRAY_TOGGLE = 4002;
static constexpr UINT IDM_TRAY_RELOAD = 4003;
static constexpr UINT IDM_TRAY_EXIT   = 4004;

// Control IDs
enum CtrlId {
    IDC_CB_INPUT = 1001,
    IDC_CB_OUTPUT,
    IDC_BTN_REFRESH,
    IDC_CHK_EXCL_IN,
    IDC_CHK_EXCL_OUT,

    IDC_CHK_DSP_EN,
    IDC_ED_XO_HZ,
    IDC_ED_SUB_PREAMP,
    IDC_ED_MASTER_TRIM,
    IDC_ED_LR_DELAY,
    IDC_ED_SUB_DELAY,
    IDC_CHK_LR_HS,
    IDC_ED_LR_HS_FREQ,
    IDC_ED_LR_HS_GAIN,
    IDC_ED_LR_EQ,
    IDC_BTN_BROWSE_LR,
    IDC_BTN_CLEAR_LR,
    IDC_ED_SUB_EQ,
    IDC_BTN_BROWSE_SUB,
    IDC_BTN_CLEAR_SUB,
    IDC_BTN_RELOAD_DSP,

    IDC_BTN_START_STOP,
    IDC_BTN_SAVE,
    IDC_BTN_TRAY,
    IDC_BTN_TASK,
    IDC_CHK_CLOSE_TRAY,
    IDC_ST_TASK_STATUS,
    IDC_ED_LOG
};

// ============================================================================
// Utilities & COM Helper
// ============================================================================

template <typename T>
struct ComPtr {
    T* ptr = nullptr;
    ~ComPtr() { Reset(); }
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    void Reset() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T** Put() {
        Reset();
        return &ptr;
    }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::string ToLowerA(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::wstring TrimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string TrimA(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring GetExePath() {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::wstring(buf, len);
}

std::wstring GetExeDir() {
    std::wstring p = GetExePath();
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : p.substr(0, pos);
}

std::wstring GetIniPath() {
    return GetExeDir() + L"\\linein_passthrough.ini";
}

std::wstring FormatDouble(double v, int prec = 2) {
    std::wostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

double ParseDoubleSafe(const std::wstring& s, double defVal) {
    try {
        std::wstring t = TrimW(s);
        if (t.empty()) return defVal;
        size_t idx = 0;
        double v = std::stod(t, &idx);
        return std::isfinite(v) ? v : defVal;
    } catch (...) {
        return defVal;
    }
}

std::wstring XmlEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 16);
    for (wchar_t c : s) {
        switch (c) {
            case L'&':  out += L"&amp;";  break;
            case L'<':  out += L"&lt;";   break;
            case L'>':  out += L"&gt;";   break;
            case L'"':  out += L"&quot;"; break;
            case L'\'': out += L"&apos;"; break;
            default:    out += c;         break;
        }
    }
    return out;
}

// ============================================================================
// Configuration Structure & INI Persistence
// ============================================================================

struct AppConfig {
    std::wstring inDevice   = L"Line (Realtek USB2.0 Audio)";
    std::wstring outDevice  = L"Speakers (Realtek USB2.0 Audio)";
    bool exclusiveIn        = true;
    bool exclusiveOut       = false;

    bool dspEnabled         = true;
    double crossoverHz      = 80.0;
    double subPreampDb      = 1.0;
    double masterTrimDb     = 0.0;
    double lrDelayMs        = 3.75;
    double subDelayMs       = 0.0;

    bool lrHsEnabled        = true;
    double lrHsFreqHz       = 13000.0;
    double lrHsGainDb       = -5.0;

    std::wstring lrEqFile;
    std::wstring subEqFile;

    bool closeToTray        = true;
};

static std::wstring ReadIniStr(const wchar_t* sec, const wchar_t* key, const std::wstring& defVal, const std::wstring& ini) {
    wchar_t buf[2048] = {};
    GetPrivateProfileStringW(sec, key, defVal.c_str(), buf, 2048, ini.c_str());
    return buf;
}

static bool ReadIniBool(const wchar_t* sec, const wchar_t* key, bool defVal, const std::wstring& ini) {
    return GetPrivateProfileIntW(sec, key, defVal ? 1 : 0, ini.c_str()) != 0;
}

static double ReadIniDouble(const wchar_t* sec, const wchar_t* key, double defVal, const std::wstring& ini) {
    std::wstring s = ReadIniStr(sec, key, FormatDouble(defVal, 4), ini);
    return ParseDoubleSafe(s, defVal);
}

void LoadConfigIni(AppConfig& cfg) {
    std::wstring ini = GetIniPath();
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    cfg.inDevice      = ReadIniStr(L"Audio", L"InputDevice", cfg.inDevice, ini);
    cfg.outDevice     = ReadIniStr(L"Audio", L"OutputDevice", cfg.outDevice, ini);
    cfg.exclusiveIn   = ReadIniBool(L"Audio", L"ExclusiveIn", cfg.exclusiveIn, ini);
    cfg.exclusiveOut  = ReadIniBool(L"Audio", L"ExclusiveOut", cfg.exclusiveOut, ini);

    cfg.dspEnabled    = ReadIniBool(L"DSP", L"Enabled", cfg.dspEnabled, ini);
    cfg.crossoverHz   = ReadIniDouble(L"DSP", L"CrossoverHz", cfg.crossoverHz, ini);
    cfg.subPreampDb   = ReadIniDouble(L"DSP", L"SubPreampDb", cfg.subPreampDb, ini);
    cfg.masterTrimDb  = ReadIniDouble(L"DSP", L"MasterTrimDb", cfg.masterTrimDb, ini);
    cfg.lrDelayMs     = ReadIniDouble(L"DSP", L"LrDelayMs", cfg.lrDelayMs, ini);
    cfg.subDelayMs    = ReadIniDouble(L"DSP", L"SubDelayMs", cfg.subDelayMs, ini);

    cfg.lrHsEnabled   = ReadIniBool(L"DSP", L"LrHsEnabled", cfg.lrHsEnabled, ini);
    cfg.lrHsFreqHz    = ReadIniDouble(L"DSP", L"LrHsFreqHz", cfg.lrHsFreqHz, ini);
    cfg.lrHsGainDb    = ReadIniDouble(L"DSP", L"LrHsGainDb", cfg.lrHsGainDb, ini);

    cfg.lrEqFile      = ReadIniStr(L"DSP", L"LrEqFile", cfg.lrEqFile, ini);
    cfg.subEqFile     = ReadIniStr(L"DSP", L"SubEqFile", cfg.subEqFile, ini);

    cfg.closeToTray   = ReadIniBool(L"UI", L"CloseToTray", cfg.closeToTray, ini);
}

void SaveConfigIni(const AppConfig& cfg) {
    std::wstring ini = GetIniPath();
    WritePrivateProfileStringW(L"Audio", L"InputDevice",  cfg.inDevice.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Audio", L"OutputDevice", cfg.outDevice.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Audio", L"ExclusiveIn",  cfg.exclusiveIn ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"Audio", L"ExclusiveOut", cfg.exclusiveOut ? L"1" : L"0", ini.c_str());

    WritePrivateProfileStringW(L"DSP", L"Enabled",      cfg.dspEnabled ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"CrossoverHz",  FormatDouble(cfg.crossoverHz, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"SubPreampDb",  FormatDouble(cfg.subPreampDb, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"MasterTrimDb", FormatDouble(cfg.masterTrimDb, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"LrDelayMs",    FormatDouble(cfg.lrDelayMs, 3).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"SubDelayMs",   FormatDouble(cfg.subDelayMs, 3).c_str(), ini.c_str());

    WritePrivateProfileStringW(L"DSP", L"LrHsEnabled",  cfg.lrHsEnabled ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"LrHsFreqHz",   FormatDouble(cfg.lrHsFreqHz, 2).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"LrHsGainDb",   FormatDouble(cfg.lrHsGainDb, 2).c_str(), ini.c_str());

    WritePrivateProfileStringW(L"DSP", L"LrEqFile",     cfg.lrEqFile.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"DSP", L"SubEqFile",    cfg.subEqFile.c_str(), ini.c_str());

    WritePrivateProfileStringW(L"UI",  L"CloseToTray",  cfg.closeToTray ? L"1" : L"0", ini.c_str());
}

// ============================================================================
// 64-bit Double-Precision DSP Engine (RBJ Biquads + EAPO Parser + Delay)
// ============================================================================

enum class FilterType {
    Peaking,
    LowPass,
    HighPass,
    LowShelf,
    HighShelf,
    Notch
};

struct FilterSpec {
    FilterType type = FilterType::Peaking;
    double freqHz   = 1000.0;
    double gainDb   = 0.0;
    double q        = kSqrt2Inv;
    bool useShelfSlope = false; // true when HS/LS has no explicit Q (EAPO default S=0.9)
};

struct Biquad {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    void Reset() { z1 = z2 = 0.0; }

    inline double Process(double x) {
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

    static Biquad FromSpec(const FilterSpec& spec, double sampleRate) {
        Biquad bq;
        if (sampleRate <= 0.0) return bq;

        double fc = std::clamp(spec.freqHz, 5.0, sampleRate * 0.495);
        double q  = std::clamp(spec.q, 0.05, 100.0);
        double w0 = 2.0 * kPi * fc / sampleRate;
        double c  = std::cos(w0);
        double s  = std::sin(w0);
        double A  = std::pow(10.0, spec.gainDb / 40.0);

        double a0 = 1.0, a1 = 0.0, a2 = 0.0;
        double b0 = 1.0, b1 = 0.0, b2 = 0.0;

        switch (spec.type) {
            case FilterType::Peaking: {
                if (std::abs(spec.gainDb) < 1e-6) return bq;
                double alpha = s / (2.0 * q);
                b0 = 1.0 + alpha * A;
                b1 = -2.0 * c;
                b2 = 1.0 - alpha * A;
                a0 = 1.0 + alpha / A;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha / A;
                break;
            }
            case FilterType::LowPass: {
                double alpha = s / (2.0 * q);
                b0 = (1.0 - c) * 0.5;
                b1 = 1.0 - c;
                b2 = (1.0 - c) * 0.5;
                a0 = 1.0 + alpha;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha;
                break;
            }
            case FilterType::HighPass: {
                double alpha = s / (2.0 * q);
                b0 = (1.0 + c) * 0.5;
                b1 = -(1.0 + c);
                b2 = (1.0 + c) * 0.5;
                a0 = 1.0 + alpha;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha;
                break;
            }
            case FilterType::LowShelf: {
                if (std::abs(spec.gainDb) < 1e-6) return bq;
                double alpha = spec.useShelfSlope
                    ? (s * 0.5 * std::sqrt(std::max(0.0, (A + 1.0 / A) * (1.0 / 0.9 - 1.0) + 2.0)))
                    : (s / (2.0 * q));
                double t = 2.0 * std::sqrt(A) * alpha;
                b0 = A * ((A + 1.0) - (A - 1.0) * c + t);
                b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * c);
                b2 = A * ((A + 1.0) - (A - 1.0) * c - t);
                a0 = (A + 1.0) + (A - 1.0) * c + t;
                a1 = -2.0 * ((A - 1.0) + (A + 1.0) * c);
                a2 = (A + 1.0) + (A - 1.0) * c - t;
                break;
            }
            case FilterType::HighShelf: {
                if (std::abs(spec.gainDb) < 1e-6) return bq;
                double alpha = spec.useShelfSlope
                    ? (s * 0.5 * std::sqrt(std::max(0.0, (A + 1.0 / A) * (1.0 / 0.9 - 1.0) + 2.0)))
                    : (s / (2.0 * q));
                double t = 2.0 * std::sqrt(A) * alpha;
                b0 = A * ((A + 1.0) + (A - 1.0) * c + t);
                b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * c);
                b2 = A * ((A + 1.0) + (A - 1.0) * c - t);
                a0 = (A + 1.0) - (A - 1.0) * c + t;
                a1 = 2.0 * ((A - 1.0) - (A + 1.0) * c);
                a2 = (A + 1.0) - (A - 1.0) * c - t;
                break;
            }
            case FilterType::Notch: {
                double alpha = s / (2.0 * q);
                b0 = 1.0;
                b1 = -2.0 * c;
                b2 = 1.0;
                a0 = 1.0 + alpha;
                a1 = -2.0 * c;
                a2 = 1.0 - alpha;
                break;
            }
        }

        if (std::abs(a0) > 1e-12) {
            bq.b0 = b0 / a0;
            bq.b1 = b1 / a0;
            bq.b2 = b2 / a0;
            bq.a1 = a1 / a0;
            bq.a2 = a2 / a0;
        }
        return bq;
    }
};

struct DelayLine {
    std::vector<double> buf;
    size_t delaySamples = 0;
    size_t pos = 0;

    void Init(size_t samples) {
        delaySamples = samples;
        buf.assign(std::max<size_t>(samples, 1), 0.0);
        pos = 0;
    }

    inline double Process(double x) {
        if (delaySamples == 0) return x;
        double y = buf[pos];
        buf[pos] = x;
        pos = (pos + 1) % delaySamples;
        return y;
    }
};

struct ParsedEqFile {
    std::vector<FilterSpec> filters;
    double preampDb = 0.0;
    bool loaded = false;
};

ParsedEqFile ParseEapoEqFile(const std::wstring& path) {
    ParsedEqFile res;
    if (path.empty()) return res;

    // Open using wide path (MSVC supports std::ifstream(const wchar_t*))
    std::ifstream in{ std::filesystem::path(path) };
    if (!in.is_open()) return res;
    res.loaded = true;

    std::string line;
    while (std::getline(in, line)) {
        // Strip UTF-8 BOM if present
        if (line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        line = TrimA(line);
        if (line.empty() || line[0] == '#') continue;

        std::string lower = ToLowerA(line);

        // Parse "Preamp: X dB"
        if (lower.rfind("preamp:", 0) == 0) {
            std::istringstream iss(line.substr(7));
            double db = 0.0;
            if (iss >> db) res.preampDb += db;
            continue;
        }

        // Parse "Filter [N]: ON <TYPE> Fc <f> Hz [Gain <g> dB] [Q <q>]"
        if (lower.rfind("filter", 0) != 0) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;

        std::istringstream iss(line.substr(colon + 1));
        std::vector<std::string> tok;
        std::string t;
        while (iss >> t) tok.push_back(t);
        if (tok.size() < 2) continue;

        if (ToLowerA(tok[0]) != "on") continue;
        std::string ftype = ToLowerA(tok[1]);
        if (ftype == "none") continue;

        FilterSpec spec;
        bool validType = true;
        if (ftype == "pk" || ftype == "peq") {
            spec.type = FilterType::Peaking;
            spec.q = 1.41;
        } else if (ftype == "lp" || ftype == "lpq") {
            spec.type = FilterType::LowPass;
            spec.q = kSqrt2Inv;
        } else if (ftype == "hp" || ftype == "hpq") {
            spec.type = FilterType::HighPass;
            spec.q = kSqrt2Inv;
        } else if (ftype == "ls" || ftype == "lsc" || ftype == "lsq") {
            spec.type = FilterType::LowShelf;
            spec.useShelfSlope = (ftype != "lsq");
            spec.q = kSqrt2Inv;
        } else if (ftype == "hs" || ftype == "hsc" || ftype == "hsq") {
            spec.type = FilterType::HighShelf;
            spec.useShelfSlope = (ftype != "hsq");
            spec.q = kSqrt2Inv;
        } else if (ftype == "no") {
            spec.type = FilterType::Notch;
            spec.q = 30.0;
        } else {
            validType = false;
        }
        if (!validType) continue;

        bool hasFc = false;
        for (size_t i = 2; i < tok.size(); ++i) {
            std::string k = ToLowerA(tok[i]);
            if (k == "fc" && i + 1 < tok.size()) {
                try { spec.freqHz = std::stod(tok[++i]); hasFc = true; } catch (...) {}
            } else if (k == "gain" && i + 1 < tok.size()) {
                try { spec.gainDb = std::stod(tok[++i]); } catch (...) {}
            } else if (k == "q" && i + 1 < tok.size()) {
                try { spec.q = std::stod(tok[++i]); spec.useShelfSlope = false; } catch (...) {}
            }
        }

        if (hasFc && spec.freqHz > 0.0) {
            res.filters.push_back(spec);
        }
    }
    return res;
}

struct DspProcessor {
    bool enabled = false;
    double masterGain = 1.0;
    double lrGain     = 1.0;
    double subGain    = 1.0;

    std::vector<Biquad> chainL;
    std::vector<Biquad> chainR;
    std::vector<Biquad> chainSub;

    DelayLine delayL;
    DelayLine delayR;
    DelayLine delaySub;

    // Summary info for logging
    size_t lrEqCount = 0;
    size_t subEqCount = 0;
    size_t lrDelaySamples = 0;
    size_t subDelaySamples = 0;
    bool lrFileLoaded = false;
    bool subFileLoaded = false;

    void Build(const AppConfig& cfg, double sampleRate) {
        enabled = cfg.dspEnabled;
        chainL.clear();
        chainR.clear();
        chainSub.clear();
        lrEqCount = subEqCount = 0;
        lrDelaySamples = subDelaySamples = 0;
        lrFileLoaded = subFileLoaded = false;

        masterGain = std::pow(10.0, cfg.masterTrimDb / 20.0);
        lrGain     = 1.0;
        subGain    = std::pow(10.0, cfg.subPreampDb / 20.0);

        if (!enabled) {
            delayL.Init(0);
            delayR.Init(0);
            delaySub.Init(0);
            return;
        }

        // 1. 4th-order Linkwitz-Riley (2x cascaded 2nd-order Butterworth, Q=0.7071) crossover
        if (cfg.crossoverHz >= 20.0 && cfg.crossoverHz < sampleRate * 0.45) {
            FilterSpec hpSpec;
            hpSpec.type = FilterType::HighPass;
            hpSpec.freqHz = cfg.crossoverHz;
            hpSpec.q = kSqrt2Inv;

            FilterSpec lpSpec;
            lpSpec.type = FilterType::LowPass;
            lpSpec.freqHz = cfg.crossoverHz;
            lpSpec.q = kSqrt2Inv;

            Biquad hp = Biquad::FromSpec(hpSpec, sampleRate);
            Biquad lp = Biquad::FromSpec(lpSpec, sampleRate);

            chainL.push_back(hp);
            chainL.push_back(hp);
            chainR.push_back(hp);
            chainR.push_back(hp);
            chainSub.push_back(lp);
            chainSub.push_back(lp);
        }

        // 2. Parse & append LR calibration EQ
        if (!cfg.lrEqFile.empty()) {
            ParsedEqFile lrEq = ParseEapoEqFile(cfg.lrEqFile);
            lrFileLoaded = lrEq.loaded;
            lrGain *= std::pow(10.0, lrEq.preampDb / 20.0);
            for (const auto& f : lrEq.filters) {
                Biquad bq = Biquad::FromSpec(f, sampleRate);
                chainL.push_back(bq);
                chainR.push_back(bq);
                ++lrEqCount;
            }
        }

        // 3. Optional LR High-Shelf (matches config.txt: Filter: ON HS Fc 13000 Hz Gain -5 dB)
        if (cfg.lrHsEnabled && std::abs(cfg.lrHsGainDb) > 1e-4) {
            FilterSpec hs;
            hs.type = FilterType::HighShelf;
            hs.freqHz = cfg.lrHsFreqHz;
            hs.gainDb = cfg.lrHsGainDb;
            hs.useShelfSlope = true;
            Biquad bq = Biquad::FromSpec(hs, sampleRate);
            chainL.push_back(bq);
            chainR.push_back(bq);
        }

        // 4. Parse & append Sub calibration EQ
        if (!cfg.subEqFile.empty()) {
            ParsedEqFile subEq = ParseEapoEqFile(cfg.subEqFile);
            subFileLoaded = subEq.loaded;
            subGain *= std::pow(10.0, subEq.preampDb / 20.0);
            for (const auto& f : subEq.filters) {
                chainSub.push_back(Biquad::FromSpec(f, sampleRate));
                ++subEqCount;
            }
        }

        // 5. Channel alignment delays
        double clampedLrMs  = std::clamp(cfg.lrDelayMs,  0.0, 200.0);
        double clampedSubMs = std::clamp(cfg.subDelayMs, 0.0, 200.0);
        lrDelaySamples  = static_cast<size_t>(std::llround(clampedLrMs  * sampleRate / 1000.0));
        subDelaySamples = static_cast<size_t>(std::llround(clampedSubMs * sampleRate / 1000.0));
        delayL.Init(lrDelaySamples);
        delayR.Init(lrDelaySamples);
        delaySub.Init(subDelaySamples);
    }

    inline void ProcessFrame(double inL, double inR, double& outL, double& outR, double& outSub) {
        if (!enabled) {
            outL = inL;
            outR = inR;
            outSub = 0.0;
            return;
        }

        double l = inL * masterGain;
        double r = inR * masterGain;
        double s = 0.5 * (l + r);

        for (auto& bq : chainL)   l = bq.Process(l);
        for (auto& bq : chainR)   r = bq.Process(r);
        for (auto& bq : chainSub) s = bq.Process(s);

        l = delayL.Process(l) * lrGain;
        r = delayR.Process(r) * lrGain;
        s = delaySub.Process(s) * subGain;

        outL   = std::clamp(l, -1.0, 1.0);
        outR   = std::clamp(r, -1.0, 1.0);
        outSub = std::clamp(s, -1.0, 1.0);
    }
};

// ============================================================================
// Audio Engine (WASAPI Exclusive/Shared Capture + Exclusive/Shared Render)
// ============================================================================

struct DeviceInfo {
    std::wstring id;
    std::wstring name;
};

enum class SampleFmt {
    Float32,
    Int32,
    Int24In32,
    Int24Packed,
    Int16
};

struct StereoRingBuffer {
    std::vector<float> data;
    size_t capacityFrames = 0;
    size_t readPos = 0;
    size_t writePos = 0;
    size_t count = 0;

    void Init(size_t frames) {
        capacityFrames = std::max<size_t>(frames, 64);
        data.assign(capacityFrames * 2, 0.0f);
        readPos = writePos = count = 0;
    }

    void Push(float l, float r) {
        if (count == capacityFrames) {
            readPos = (readPos + 1) % capacityFrames;
            --count;
        }
        data[writePos * 2]     = l;
        data[writePos * 2 + 1] = r;
        writePos = (writePos + 1) % capacityFrames;
        ++count;
    }

    bool Pop(float& l, float& r) {
        if (count == 0) return false;
        l = data[readPos * 2];
        r = data[readPos * 2 + 1];
        readPos = (readPos + 1) % capacityFrames;
        --count;
        return true;
    }

    void TrimTo(size_t maxFrames) {
        if (count > maxFrames) {
            size_t drop = count - maxFrames;
            readPos = (readPos + drop) % capacityFrames;
            count = maxFrames;
        }
    }
};

std::vector<DeviceInfo> EnumerateDevices(IMMDeviceEnumerator* enumerator, EDataFlow flow) {
    std::vector<DeviceInfo> result;
    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.Put()))) {
        return result;
    }

    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, dev.Put()))) continue;

        LPWSTR id = nullptr;
        dev->GetId(&id);

        std::wstring name = L"Unknown Device";
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, props.Put()))) {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var)) && var.vt == VT_LPWSTR) {
                name = var.pwszVal;
            }
            PropVariantClear(&var);
        }

        if (id) {
            result.push_back({ id, name });
            CoTaskMemFree(id);
        }
    }
    return result;
}

HRESULT FindDevice(IMMDeviceEnumerator* enumerator, EDataFlow flow,
                   const std::wstring& query, IMMDevice** outDev, std::wstring& matchedName) {
    if (query.empty()) {
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, outDev);
        if (SUCCEEDED(hr)) matchedName = L"(Default Device)";
        return hr;
    }

    if (SUCCEEDED(enumerator->GetDevice(query.c_str(), outDev))) {
        matchedName = query;
        return S_OK;
    }

    std::wstring qLower = ToLower(query);
    auto devs = EnumerateDevices(enumerator, flow);
    // Exact case-insensitive name match first
    for (const auto& d : devs) {
        if (ToLower(d.name) == qLower) {
            matchedName = d.name;
            return enumerator->GetDevice(d.id.c_str(), outDev);
        }
    }
    // Substring match fallback
    for (const auto& d : devs) {
        if (ToLower(d.name).find(qLower) != std::wstring::npos) {
            matchedName = d.name;
            return enumerator->GetDevice(d.id.c_str(), outDev);
        }
    }
    return E_NOTFOUND;
}

bool IsFloat32Format(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->wBitsPerSample == 32) {
        auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

DWORD ExtractChannelMask(const WAVEFORMATEX* wf) {
    if (wf && wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wf->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (wfe->dwChannelMask != 0) return wfe->dwChannelMask;
    }
    if (!wf) return KSAUDIO_SPEAKER_STEREO;
    if (wf->nChannels == 1) return SPEAKER_FRONT_CENTER;
    if (wf->nChannels == 2) return KSAUDIO_SPEAKER_STEREO;
    if (wf->nChannels == 6) return KSAUDIO_SPEAKER_5POINT1_SURROUND;
    if (wf->nChannels == 8) return KSAUDIO_SPEAKER_7POINT1_SURROUND;
    return 0;
}

WAVEFORMATEXTENSIBLE MakeExtensibleFormat(DWORD sampleRate, WORD channels,
                                          WORD containerBits, WORD validBits,
                                          DWORD channelMask, const GUID& subFormat) {
    WAVEFORMATEXTENSIBLE wfe{};
    wfe.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    wfe.Format.nChannels       = channels;
    wfe.Format.nSamplesPerSec  = sampleRate;
    wfe.Format.wBitsPerSample  = containerBits;
    wfe.Format.nBlockAlign     = channels * (containerBits / 8);
    wfe.Format.nAvgBytesPerSec = sampleRate * wfe.Format.nBlockAlign;
    wfe.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wfe.Samples.wValidBitsPerSample = validBits;
    wfe.dwChannelMask          = channelMask;
    wfe.SubFormat              = subFormat;
    return wfe;
}

inline double ReadSampleAsDouble(const BYTE* data, UINT32 frameIdx, UINT32 chIdx, UINT32 totalCh, SampleFmt fmt) {
    size_t idx = static_cast<size_t>(frameIdx) * totalCh + chIdx;
    switch (fmt) {
        case SampleFmt::Float32:
            return static_cast<double>(reinterpret_cast<const float*>(data)[idx]);
        case SampleFmt::Int32:
        case SampleFmt::Int24In32:
            return static_cast<double>(reinterpret_cast<const int32_t*>(data)[idx]) / 2147483648.0;
        case SampleFmt::Int24Packed: {
            const uint8_t* p = data + idx * 3;
            int32_t v = static_cast<int32_t>(p[0]) |
                        (static_cast<int32_t>(p[1]) << 8) |
                        (static_cast<int32_t>(p[2]) << 16);
            if (v & 0x800000) v |= 0xFF000000;
            return static_cast<double>(v) / 8388608.0;
        }
        case SampleFmt::Int16:
            return static_cast<double>(reinterpret_cast<const int16_t*>(data)[idx]) / 32768.0;
    }
    return 0.0;
}

inline void WriteSampleFromDouble(BYTE* data, UINT32 frameIdx, UINT32 chIdx, UINT32 totalCh, SampleFmt fmt, double val) {
    size_t idx = static_cast<size_t>(frameIdx) * totalCh + chIdx;
    double clamped = std::clamp(val, -1.0, 1.0);
    switch (fmt) {
        case SampleFmt::Float32:
            reinterpret_cast<float*>(data)[idx] = static_cast<float>(clamped);
            break;
        case SampleFmt::Int32: {
            double scaled = clamped * 2147483647.0;
            int64_t v = std::llround(scaled);
            v = std::clamp<int64_t>(v, -2147483648LL, 2147483647LL);
            reinterpret_cast<int32_t*>(data)[idx] = static_cast<int32_t>(v);
            break;
        }
        case SampleFmt::Int24In32: {
            int32_t v = static_cast<int32_t>(std::llround(clamped * 8388607.0));
            v = std::clamp<int32_t>(v, -8388608, 8388607);
            reinterpret_cast<int32_t*>(data)[idx] = static_cast<int32_t>(static_cast<uint32_t>(v) << 8);
            break;
        }
        case SampleFmt::Int24Packed: {
            int32_t v = static_cast<int32_t>(std::llround(clamped * 8388607.0));
            v = std::clamp<int32_t>(v, -8388608, 8388607);
            uint8_t* p = data + idx * 3;
            p[0] = static_cast<uint8_t>(v & 0xFF);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
            break;
        }
        case SampleFmt::Int16: {
            int32_t v = static_cast<int32_t>(std::llround(clamped * 32767.0));
            v = std::clamp<int32_t>(v, -32768, 32767);
            reinterpret_cast<int16_t*>(data)[idx] = static_cast<int16_t>(v);
            break;
        }
    }
}

// ============================================================================
// Logging Sink (Console in CLI mode, Edit Box in GUI mode)
// ============================================================================

static HWND g_hwndMain = nullptr;
static bool g_cliMode  = false;
static bool g_cliHidden = false;

void LogMsg(const std::wstring& msg) {
    if (g_cliMode) {
        if (!g_cliHidden) {
            std::wcout << msg << L"\n";
            std::wcout.flush();
        }
        return;
    }
    if (g_hwndMain && IsWindow(g_hwndMain)) {
        auto* copy = new std::wstring(msg);
        if (!PostMessageW(g_hwndMain, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(copy))) {
            delete copy;
        }
    }
}

// ============================================================================
// Stream Initialization Helpers
// ============================================================================

HRESULT InitSharedStream(IMMDevice* dev, ComPtr<IAudioClient3>& client,
                         WAVEFORMATEX** outFmt, UINT32& usedPeriod, UINT32& bufFrames,
                         HANDLE hEvent, const wchar_t* label) {
    HRESULT hr = dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client.Put()));
    if (FAILED(hr)) return hr;

    hr = client->GetMixFormat(outFmt);
    if (FAILED(hr)) return hr;

    if (!IsFloat32Format(*outFmt)) {
        LogMsg(std::wstring(L"[") + label + L"] Unexpected non-float32 mix format.");
        return E_FAIL;
    }

    UINT32 defPeriod = 0, fundPeriod = 0, minPeriod = 0, maxPeriod = 0;
    hr = client->GetSharedModeEnginePeriod(*outFmt, &defPeriod, &fundPeriod, &minPeriod, &maxPeriod);
    if (FAILED(hr)) return hr;

    usedPeriod = minPeriod;
    hr = client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, usedPeriod, *outFmt, nullptr);
    if (FAILED(hr)) {
        usedPeriod = defPeriod;
        hr = client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, usedPeriod, *outFmt, nullptr);
        if (FAILED(hr)) return hr;
    }

    hr = client->SetEventHandle(hEvent);
    if (FAILED(hr)) return hr;

    hr = client->GetBufferSize(&bufFrames);
    if (FAILED(hr)) return hr;

    double sr = static_cast<double>((*outFmt)->nSamplesPerSec);
    std::wostringstream oss;
    oss << L"[" << label << L"] " << (*outFmt)->nSamplesPerSec << L" Hz, "
        << (*outFmt)->nChannels << L" ch, float32 | period: " << usedPeriod << L" frames ("
        << std::fixed << std::setprecision(2) << (usedPeriod * 1000.0 / sr)
        << L" ms) | default: " << defPeriod << L" frames ("
        << (defPeriod * 1000.0 / sr) << L" ms) | buf: " << bufFrames << L" frames";
    LogMsg(oss.str());
    return S_OK;
}

HRESULT InitExclusiveStream(IMMDevice* dev, DWORD targetSampleRate, WORD targetChannels,
                            DWORD preferredMask, ComPtr<IAudioClient>& client,
                            UINT32& outChannels, SampleFmt& outSampleFmt,
                            UINT32& outPeriodFrames, UINT32& outBufFrames,
                            HANDLE hEvent, const wchar_t* label) {
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client.Put()));
    if (FAILED(hr)) return hr;

    struct Candidate {
        WORD containerBits;
        WORD validBits;
        GUID subFormat;
        SampleFmt fmt;
        const wchar_t* desc;
    };

    const Candidate candidates[] = {
        { 32, 24, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int24In32,   L"24-in-32 PCM" },
        { 24, 24, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int24Packed, L"24-bit PCM"   },
        { 32, 32, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int32,       L"32-bit PCM"   },
        { 16, 16, KSDATAFORMAT_SUBTYPE_PCM,        SampleFmt::Int16,       L"16-bit PCM"   },
        { 32, 32, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, SampleFmt::Float32,     L"32-bit float" }
    };

    std::vector<DWORD> masks;
    if (preferredMask != 0) masks.push_back(preferredMask);
    if (targetChannels == 6) {
        if (preferredMask != KSAUDIO_SPEAKER_5POINT1_SURROUND) masks.push_back(KSAUDIO_SPEAKER_5POINT1_SURROUND);
        if (preferredMask != KSAUDIO_SPEAKER_5POINT1)          masks.push_back(KSAUDIO_SPEAKER_5POINT1);
    } else if (targetChannels == 2) {
        if (preferredMask != KSAUDIO_SPEAKER_STEREO) masks.push_back(KSAUDIO_SPEAKER_STEREO);
    } else if (targetChannels == 8) {
        if (preferredMask != KSAUDIO_SPEAKER_7POINT1_SURROUND) masks.push_back(KSAUDIO_SPEAKER_7POINT1_SURROUND);
    }
    if (masks.empty()) masks.push_back(0);

    WAVEFORMATEXTENSIBLE chosen{};
    const wchar_t* chosenDesc = nullptr;
    bool found = false;

    for (DWORD mask : masks) {
        for (const auto& c : candidates) {
            WAVEFORMATEXTENSIBLE test = MakeExtensibleFormat(targetSampleRate, targetChannels,
                                                             c.containerBits, c.validBits, mask, c.subFormat);
            if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                          reinterpret_cast<const WAVEFORMATEX*>(&test), nullptr) == S_OK) {
                chosen = test;
                outSampleFmt = c.fmt;
                outChannels = targetChannels;
                chosenDesc = c.desc;
                found = true;
                break;
            }
        }
        if (found) break;
    }

    if (!found) {
        std::wostringstream oss;
        oss << L"[" << label << L"] No supported " << targetChannels
            << L" ch Exclusive format at " << targetSampleRate << L" Hz.";
        LogMsg(oss.str());
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    REFERENCE_TIME defPeriod = 0, minPeriod = 0;
    hr = client->GetDevicePeriod(&defPeriod, &minPeriod);
    if (FAILED(hr)) return hr;

    REFERENCE_TIME hnsPeriod = (minPeriod > 0) ? minPeriod : defPeriod;

    hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            hnsPeriod, hnsPeriod,
                            reinterpret_cast<const WAVEFORMATEX*>(&chosen), nullptr);

    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 alignedFrames = 0;
        hr = client->GetBufferSize(&alignedFrames);
        if (FAILED(hr)) return hr;

        hnsPeriod = static_cast<REFERENCE_TIME>(
            (10000000.0 * static_cast<double>(alignedFrames) / static_cast<double>(targetSampleRate)) + 0.5
        );

        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(client.Put()));
        if (FAILED(hr)) return hr;

        hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                hnsPeriod, hnsPeriod,
                                reinterpret_cast<const WAVEFORMATEX*>(&chosen), nullptr);
    }

    if (FAILED(hr)) {
        std::wostringstream oss;
        oss << L"[" << label << L"] Exclusive Initialize failed (HRESULT 0x"
            << std::hex << std::uppercase << hr << L").";
        LogMsg(oss.str());
        return hr;
    }

    hr = client->SetEventHandle(hEvent);
    if (FAILED(hr)) return hr;

    hr = client->GetBufferSize(&outBufFrames);
    if (FAILED(hr)) return hr;

    outPeriodFrames = outBufFrames;
    double sr = static_cast<double>(targetSampleRate);
    std::wostringstream oss;
    oss << L"[" << label << L"] " << targetSampleRate << L" Hz, " << outChannels << L" ch, "
        << chosenDesc << L" | period: " << outPeriodFrames << L" frames ("
        << std::fixed << std::setprecision(2) << (outPeriodFrames * 1000.0 / sr)
        << L" ms) | driver min: " << (minPeriod / 10000.0)
        << L" ms | buf: " << outBufFrames << L" frames";
    LogMsg(oss.str());
    return S_OK;
}

// ============================================================================
// Passthrough Worker Thread Controller
// ============================================================================

class PassthroughEngine {
public:
    ~PassthroughEngine() { Stop(); }

    bool IsRunning() const { return m_running.load(); }

    void Start(const AppConfig& cfg) {
        Stop();
        {
            std::lock_guard<std::mutex> lk(m_cfgMutex);
            m_cfg = cfg;
        }
        m_stopRequested = false;
        m_dspDirty = false;
        m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_running = true;
        NotifyState(true);
        m_worker = std::thread(&PassthroughEngine::WorkerLoop, this);
    }

    void Stop() {
        m_stopRequested = true;
        if (m_stopEvent) SetEvent(m_stopEvent);
        if (m_worker.joinable()) m_worker.join();
        if (m_stopEvent) {
            CloseHandle(m_stopEvent);
            m_stopEvent = nullptr;
        }
        m_running = false;
        NotifyState(false);
    }

    void UpdateDspLive(const AppConfig& cfg) {
        {
            std::lock_guard<std::mutex> lk(m_cfgMutex);
            m_cfg.dspEnabled   = cfg.dspEnabled;
            m_cfg.crossoverHz  = cfg.crossoverHz;
            m_cfg.subPreampDb  = cfg.subPreampDb;
            m_cfg.masterTrimDb = cfg.masterTrimDb;
            m_cfg.lrDelayMs    = cfg.lrDelayMs;
            m_cfg.subDelayMs   = cfg.subDelayMs;
            m_cfg.lrHsEnabled  = cfg.lrHsEnabled;
            m_cfg.lrHsFreqHz   = cfg.lrHsFreqHz;
            m_cfg.lrHsGainDb   = cfg.lrHsGainDb;
            m_cfg.lrEqFile     = cfg.lrEqFile;
            m_cfg.subEqFile    = cfg.subEqFile;
        }
        m_dspDirty.store(true, std::memory_order_release);
    }

private:
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopRequested{ false };
    std::atomic<bool> m_dspDirty{ false };
    HANDLE m_stopEvent = nullptr;
    std::thread m_worker;
    std::mutex m_cfgMutex;
    AppConfig m_cfg;

    void NotifyState(bool running) {
        if (!g_cliMode && g_hwndMain && IsWindow(g_hwndMain)) {
            PostMessageW(g_hwndMain, WM_APP_STATE, running ? 1 : 0, 0);
        }
    }

    void LogDspStatus(const DspProcessor& dsp, const AppConfig& cfg, UINT32 outCh) {
        if (!dsp.enabled) {
            std::wostringstream oss;
            oss << L"[DSP] Disabled (passthrough stereo -> FL/FR, "
                << (outCh > 2 ? outCh - 2 : 0) << L" channels zeroed for EAPO-XT).";
            LogMsg(oss.str());
            return;
        }
        std::wostringstream oss;
        oss << L"[DSP] Active | LR4 XO: " << std::fixed << std::setprecision(1) << cfg.crossoverHz
            << L" Hz | Sub Preamp: " << std::showpos << cfg.subPreampDb << L" dB" << std::noshowpos
            << L" | Trim: " << cfg.masterTrimDb << L" dB";
        if (cfg.lrHsEnabled) {
            oss << L" | LR HS: " << cfg.lrHsFreqHz << L" Hz (" << cfg.lrHsGainDb << L" dB)";
        }
        oss << L" | Delay LR: " << std::setprecision(2) << cfg.lrDelayMs << L" ms (" << dsp.lrDelaySamples
            << L" smp), Sub: " << cfg.subDelayMs << L" ms (" << dsp.subDelaySamples << L" smp)";
        oss << L" | EQ filters: LR=" << dsp.lrEqCount << L", Sub=" << dsp.subEqCount;
        LogMsg(oss.str());

        if (!cfg.lrEqFile.empty() && !dsp.lrFileLoaded) {
            LogMsg(L"[DSP] WARNING: Could not open LR EQ file: " + cfg.lrEqFile);
        }
        if (!cfg.subEqFile.empty() && !dsp.subFileLoaded) {
            LogMsg(L"[DSP] WARNING: Could not open Sub EQ file: " + cfg.subEqFile);
        }
        if (outCh < 4) {
            LogMsg(L"[DSP] WARNING: Output device only has " + std::to_wstring(outCh) +
                   L" ch; LFE channel (index 3) is unavailable.");
        }
    }

    void WorkerLoop() {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hrCom)) {
            LogMsg(L"COM initialization failed on audio thread.");
            m_running = false;
            NotifyState(false);
            return;
        }

        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))) {
            LogMsg(L"Failed to create IMMDeviceEnumerator.");
            CoUninitialize();
            m_running = false;
            NotifyState(false);
            return;
        }

        while (!m_stopRequested) {
            AppConfig cfgCopy;
            {
                std::lock_guard<std::mutex> lk(m_cfgMutex);
                cfgCopy = m_cfg;
            }
            int rc = RunSession(enumerator.ptr, cfgCopy);
            if (rc == 0 || m_stopRequested) break;
            LogMsg(L"Retrying stream in 1.5 seconds...");
            WaitForSingleObject(m_stopEvent, 1500);
        }

        CoUninitialize();
        m_running = false;
        NotifyState(false);
    }

    int RunSession(IMMDeviceEnumerator* enumerator, const AppConfig& cfg) {
        ComPtr<IMMDevice> capDev, renDev;
        std::wstring capName, renName;

        if (FAILED(FindDevice(enumerator, eCapture, cfg.inDevice, capDev.Put(), capName))) {
            LogMsg(L"Capture device not found: " + cfg.inDevice);
            return 1;
        }
        if (FAILED(FindDevice(enumerator, eRender, cfg.outDevice, renDev.Put(), renName))) {
            LogMsg(L"Render device not found: " + cfg.outDevice);
            return 1;
        }

        LogMsg(L"Capture: " + capName);
        LogMsg(L"Render : " + renName);

        HANDLE hCapEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE hRenEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        ComPtr<IAudioClient3> renClientShared;
        ComPtr<IAudioClient>  renClientExcl;
        IAudioClient* renBase = nullptr;

        ComPtr<IAudioClient3> capClientShared;
        ComPtr<IAudioClient>  capClientExcl;
        IAudioClient* capBase = nullptr;

        WAVEFORMATEX* renMixFmt = nullptr;
        WAVEFORMATEX* capFmtShared = nullptr;

        UINT32 renPeriod = 0, renBuf = 0, outCh = 2;
        UINT32 capPeriod = 0, capBuf = 0, inCh = 2;
        DWORD  sampleRate = 48000;
        SampleFmt renSampleFmt = SampleFmt::Float32;
        SampleFmt capSampleFmt = SampleFmt::Float32;
        bool renIsExclusive = false;

        auto cleanup = [&]() {
            if (capBase) capBase->Stop();
            if (renBase) renBase->Stop();
            if (capFmtShared) CoTaskMemFree(capFmtShared);
            if (renMixFmt) CoTaskMemFree(renMixFmt);
            if (hCapEvent) CloseHandle(hCapEvent);
            if (hRenEvent) CloseHandle(hRenEvent);
        };

        // Probe render device mix format first to discover active Windows sample rate & channel layout
        {
            ComPtr<IAudioClient> probeClient;
            if (FAILED(renDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(probeClient.Put()))) ||
                FAILED(probeClient->GetMixFormat(&renMixFmt))) {
                LogMsg(L"Failed to query render device mix format.");
                cleanup();
                return 2;
            }
            sampleRate = renMixFmt->nSamplesPerSec;
            outCh      = renMixFmt->nChannels;
        }

        // 1. Initialize Render Stream (Exclusive if requested, else Shared IAudioClient3)
        bool renReady = false;
        if (cfg.exclusiveOut) {
            DWORD mask = ExtractChannelMask(renMixFmt);
            if (SUCCEEDED(InitExclusiveStream(renDev.ptr, sampleRate, static_cast<WORD>(outCh), mask,
                                              renClientExcl, outCh, renSampleFmt, renPeriod, renBuf,
                                              hRenEvent, L"OUT-EXCL"))) {
                renBase = renClientExcl.ptr;
                renIsExclusive = true;
                renReady = true;
            } else {
                LogMsg(L"Exclusive output unavailable, falling back to Shared Mode...");
            }
        }

        if (!renReady) {
            CoTaskMemFree(renMixFmt);
            renMixFmt = nullptr;
            if (FAILED(InitSharedStream(renDev.ptr, renClientShared, &renMixFmt,
                                        renPeriod, renBuf, hRenEvent, L"OUT-SHARED"))) {
                cleanup();
                return 2;
            }
            sampleRate     = renMixFmt->nSamplesPerSec;
            outCh          = renMixFmt->nChannels;
            renSampleFmt   = SampleFmt::Float32;
            renBase        = renClientShared.ptr;
            renIsExclusive = false;
        }

        // 2. Initialize Capture Stream (Exclusive if requested, else Shared IAudioClient3)
        bool capReady = false;
        if (cfg.exclusiveIn) {
            if (SUCCEEDED(InitExclusiveStream(capDev.ptr, sampleRate, 2, KSAUDIO_SPEAKER_STEREO,
                                              capClientExcl, inCh, capSampleFmt, capPeriod, capBuf,
                                              hCapEvent, L"IN-EXCL"))) {
                capBase = capClientExcl.ptr;
                capReady = true;
            } else {
                LogMsg(L"Exclusive capture unavailable, falling back to Shared Mode...");
            }
        }

        if (!capReady) {
            if (FAILED(InitSharedStream(capDev.ptr, capClientShared, &capFmtShared,
                                        capPeriod, capBuf, hCapEvent, L"IN-SHARED"))) {
                cleanup();
                return 2;
            }
            if (capFmtShared->nSamplesPerSec != sampleRate) {
                std::wostringstream oss;
                oss << L"Sample rate mismatch (" << capFmtShared->nSamplesPerSec
                    << L" Hz vs " << sampleRate << L" Hz). Match both in mmsys.cpl.";
                LogMsg(oss.str());
                cleanup();
                return 3;
            }
            inCh         = capFmtShared->nChannels;
            capSampleFmt = SampleFmt::Float32;
            capBase      = capClientShared.ptr;
        }

        ComPtr<IAudioCaptureClient> capService;
        ComPtr<IAudioRenderClient>  renService;
        if (FAILED(capBase->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(capService.Put()))) ||
            FAILED(renBase->GetService(__uuidof(IAudioRenderClient),  reinterpret_cast<void**>(renService.Put())))) {
            cleanup();
            return 4;
        }

        // Build DSP chain
        DspProcessor dsp;
        dsp.Build(cfg, static_cast<double>(sampleRate));
        LogDspStatus(dsp, cfg, outCh);

        if (!renIsExclusive && dsp.enabled) {
            LogMsg(L"[NOTE] Built-in DSP is active in Shared Output mode. Disable EAPO-XT on Speakers to avoid double EQ/crossover.");
        }

        const UINT32 maxPeriod = std::max(capPeriod, renPeriod);
        StereoRingBuffer ring;
        ring.Init(std::max<size_t>(sampleRate / 4, maxPeriod * 16));

        // Pre-seed small cushion to avoid an initial underrun on first render tick
        for (UINT32 i = 0; i < capPeriod; ++i) ring.Push(0.0f, 0.0f);

        const size_t maxBacklogFrames    = maxPeriod * 3;
        const size_t targetBacklogFrames = maxPeriod + (maxPeriod / 2);

        // Pre-fill initial buffer with silence before starting Exclusive Render
        if (renIsExclusive) {
            BYTE* initBuf = nullptr;
            if (SUCCEEDED(renService->GetBuffer(renBuf, &initBuf))) {
                renService->ReleaseBuffer(renBuf, AUDCLNT_BUFFERFLAGS_SILENT);
            }
        }

        DWORD taskIndex = 0;
        HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

        if (FAILED(capBase->Start()) || FAILED(renBase->Start())) {
            LogMsg(L"Failed to start WASAPI streams.");
            if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
            cleanup();
            return 5;
        }

        LogMsg(L"Passthrough running.");

        HANDLE waits[3] = { m_stopEvent, hCapEvent, hRenEvent };
        HRESULT streamHr = S_OK;

        while (!m_stopRequested) {
            DWORD w = WaitForMultipleObjects(3, waits, FALSE, 2000);
            if (w == WAIT_OBJECT_0 || m_stopRequested) break;

            // Hot-reload DSP if user clicked Reload DSP in GUI
            if (m_dspDirty.exchange(false, std::memory_order_acq_rel)) {
                AppConfig liveCfg;
                {
                    std::lock_guard<std::mutex> lk(m_cfgMutex);
                    liveCfg = m_cfg;
                }
                dsp.Build(liveCfg, static_cast<double>(sampleRate));
                LogDspStatus(dsp, liveCfg, outCh);
            }

            bool capEvt = (w == WAIT_OBJECT_0 + 1) || (WaitForSingleObject(hCapEvent, 0) == WAIT_OBJECT_0);
            bool renEvt = (w == WAIT_OBJECT_0 + 2) || (WaitForSingleObject(hRenEvent, 0) == WAIT_OBJECT_0);

            // 1. Drain capture packets
            if (capEvt || !renIsExclusive) {
                UINT32 packetLen = 0;
                while (SUCCEEDED(streamHr = capService->GetNextPacketSize(&packetLen)) && packetLen > 0) {
                    BYTE* data = nullptr;
                    UINT32 numFrames = 0;
                    DWORD flags = 0;
                    streamHr = capService->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
                    if (FAILED(streamHr)) break;

                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        for (UINT32 i = 0; i < numFrames; ++i) ring.Push(0.0f, 0.0f);
                    } else {
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            float l = static_cast<float>(ReadSampleAsDouble(data, i, 0, inCh, capSampleFmt));
                            float r = (inCh >= 2) ? static_cast<float>(ReadSampleAsDouble(data, i, 1, inCh, capSampleFmt)) : l;
                            ring.Push(l, r);
                        }
                    }
                    streamHr = capService->ReleaseBuffer(numFrames);
                    if (FAILED(streamHr)) break;
                }
                if (FAILED(streamHr)) break;
            }

            if (ring.count > maxBacklogFrames) {
                ring.TrimTo(targetBacklogFrames);
            }

            // 2. Write to render buffer
            UINT32 framesToWrite = 0;
            if (renIsExclusive) {
                if (renEvt) framesToWrite = renBuf;
            } else {
                UINT32 padding = 0;
                streamHr = renBase->GetCurrentPadding(&padding);
                if (FAILED(streamHr)) break;
                framesToWrite = (renBuf > padding) ? (renBuf - padding) : 0;
            }

            if (framesToWrite > 0) {
                BYTE* outData = nullptr;
                streamHr = renService->GetBuffer(framesToWrite, &outData);
                if (FAILED(streamHr)) break;

                size_t bytesPerSample = (renSampleFmt == SampleFmt::Int16) ? 2 :
                                        (renSampleFmt == SampleFmt::Int24Packed) ? 3 : 4;
                std::memset(outData, 0, static_cast<size_t>(framesToWrite) * outCh * bytesPerSample);

                for (UINT32 i = 0; i < framesToWrite; ++i) {
                    float inLf = 0.0f, inRf = 0.0f;
                    ring.Pop(inLf, inRf);

                    double outL = 0.0, outR = 0.0, outSub = 0.0;
                    dsp.ProcessFrame(static_cast<double>(inLf), static_cast<double>(inRf), outL, outR, outSub);

                    WriteSampleFromDouble(outData, i, 0, outCh, renSampleFmt, outL);
                    if (outCh >= 2) {
                        WriteSampleFromDouble(outData, i, 1, outCh, renSampleFmt, outR);
                    }
                    if (outCh >= 4 && dsp.enabled) {
                        // Standard 5.1 channel order: 0=FL, 1=FR, 2=FC, 3=LFE, 4=BL/SL, 5=BR/SR
                        WriteSampleFromDouble(outData, i, 3, outCh, renSampleFmt, outSub);
                    }
                }

                streamHr = renService->ReleaseBuffer(framesToWrite, 0);
                if (FAILED(streamHr)) break;
            }
        }

        if (hMmcss) AvRevertMmThreadCharacteristics(hMmcss);
        cleanup();

        if (FAILED(streamHr)) {
            std::wostringstream oss;
            oss << L"Stream interrupted (HRESULT 0x" << std::hex << std::uppercase << streamHr << L").";
            LogMsg(oss.str());
            return 10;
        }
        LogMsg(L"Passthrough stopped.");
        return 0;
    }
};

// ============================================================================
// Task Scheduler Auto-Start Helper
// ============================================================================

static int RunHiddenCommand(const std::wstring& cmdLine) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    if (!CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
}

static std::wstring GetCurrentUserSidString() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) return L"";
    DWORD needed = 0;
    GetTokenInformation(hToken, TokenUser, nullptr, 0, &needed);
    std::vector<BYTE> buf(needed);
    std::wstring sidStr;
    if (needed > 0 && GetTokenInformation(hToken, TokenUser, buf.data(), needed, &needed)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(tu->User.Sid, &s) && s) {
            sidStr = s;
            LocalFree(s);
        }
    }
    CloseHandle(hToken);
    return sidStr;
}

bool IsStartupTaskInstalled() {
    return RunHiddenCommand(L"schtasks.exe /Query /TN \"" + std::wstring(kTaskName) + L"\"") == 0;
}

bool InstallStartupTask(std::wstring& errOut) {
    std::wstring exePath = GetExePath();
    std::wstring exeDir  = GetExeDir();
    std::wstring userSid = GetCurrentUserSidString();

    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring xmlPath = std::wstring(tempDir) + L"LineInPassthroughTask.xml";

    std::wostringstream xml;
    xml << L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        << L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        << L"  <RegistrationInfo>\r\n"
        << L"    <Description>Low-latency Line-In to Speakers WASAPI Passthrough &amp; 2.1 DSP</Description>\r\n"
        << L"  </RegistrationInfo>\r\n"
        << L"  <Triggers>\r\n"
        << L"    <LogonTrigger>\r\n"
        << L"      <Enabled>true</Enabled>\r\n";
    if (!userSid.empty()) {
        xml << L"      <UserId>" << XmlEscape(userSid) << L"</UserId>\r\n";
    }
    xml << L"    </LogonTrigger>\r\n"
        << L"  </Triggers>\r\n"
        << L"  <Principals>\r\n"
        << L"    <Principal id=\"Author\">\r\n";
    if (!userSid.empty()) {
        xml << L"      <UserId>" << XmlEscape(userSid) << L"</UserId>\r\n";
    }
    xml << L"      <LogonType>InteractiveToken</LogonType>\r\n"
        << L"      <RunLevel>LeastPrivilege</RunLevel>\r\n"
        << L"    </Principal>\r\n"
        << L"  </Principals>\r\n"
        << L"  <Settings>\r\n"
        << L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
        << L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
        << L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
        << L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
        << L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
        << L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
        << L"    <IdleSettings>\r\n"
        << L"      <StopOnIdleEnd>false</StopOnIdleEnd>\r\n"
        << L"      <RestartOnIdle>false</RestartOnIdle>\r\n"
        << L"    </IdleSettings>\r\n"
        << L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
        << L"    <Enabled>true</Enabled>\r\n"
        << L"    <Hidden>false</Hidden>\r\n"
        << L"    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n"
        << L"    <WakeToRun>false</WakeToRun>\r\n"
        << L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
        << L"    <Priority>4</Priority>\r\n"
        << L"  </Settings>\r\n"
        << L"  <Actions Context=\"Author\">\r\n"
        << L"    <Exec>\r\n"
        << L"      <Command>" << XmlEscape(exePath) << L"</Command>\r\n"
        << L"      <Arguments>--tray</Arguments>\r\n"
        << L"      <WorkingDirectory>" << XmlEscape(exeDir) << L"</WorkingDirectory>\r\n"
        << L"    </Exec>\r\n"
        << L"  </Actions>\r\n"
        << L"</Task>\r\n";

    // Write UTF-16LE with BOM
    HANDLE hFile = CreateFileW(xmlPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        errOut = L"Could not create temporary Task Scheduler XML file.";
        return false;
    }
    std::wstring content = xml.str();
    WORD bom = 0xFEFF;
    DWORD written = 0;
    WriteFile(hFile, &bom, sizeof(bom), &written, nullptr);
    WriteFile(hFile, content.data(), static_cast<DWORD>(content.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(hFile);

    std::wstring cmd = L"schtasks.exe /Create /F /TN \"" + std::wstring(kTaskName) +
                       L"\" /XML \"" + xmlPath + L"\"";
    int rc = RunHiddenCommand(cmd);
    DeleteFileW(xmlPath.c_str());

    if (rc != 0) {
        errOut = L"schtasks /Create failed (exit code " + std::to_wstring(rc) + L"). Try running as Administrator.";
        return false;
    }
    return true;
}

bool RemoveStartupTask(std::wstring& errOut) {
    int rc = RunHiddenCommand(L"schtasks.exe /Delete /F /TN \"" + std::wstring(kTaskName) + L"\"");
    if (rc != 0) {
        errOut = L"schtasks /Delete failed (exit code " + std::to_wstring(rc) + L").";
        return false;
    }
    return true;
}

// ============================================================================
// Win32 GUI Application State & Layout
// ============================================================================

struct GuiApp {
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    HFONT hFont = nullptr;
    HFONT hMonoFont = nullptr;
    int dpi = 96;

    HICON hIconRunSm  = nullptr;
    HICON hIconStopSm = nullptr;

    NOTIFYICONDATAW nid{};
    bool trayAdded = false;
    bool taskInstalled = false;

    AppConfig cfg;
    PassthroughEngine engine;

    int S(int px) const { return MulDiv(px, dpi, 96); }

    HWND Ctrl(int id) const { return GetDlgItem(hwnd, id); }

    std::wstring GetEditText(int id) const {
        HWND h = Ctrl(id);
        int len = GetWindowTextLengthW(h);
        if (len <= 0) return L"";
        std::wstring s(static_cast<size_t>(len), L'\0');
        GetWindowTextW(h, s.data(), len + 1);
        return s;
    }

    bool IsChecked(int id) const {
        return SendMessageW(Ctrl(id), BM_GETCHECK, 0, 0) == BST_CHECKED;
    }

    void SetChecked(int id, bool v) const {
        SendMessageW(Ctrl(id), BM_SETCHECK, v ? BST_CHECKED : BST_UNCHECKED, 0);
    }

    HWND CreateCtrl(const wchar_t* cls, const wchar_t* text, DWORD style,
                    int x, int y, int w, int h, int id = 0, DWORD exStyle = 0, bool mono = false) {
        HWND c = CreateWindowExW(exStyle, cls, text, style | WS_CHILD | WS_VISIBLE,
                                 S(x), S(y), S(w), S(h), hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(mono ? hMonoFont : hFont), TRUE);
        return c;
    }

    void PopulateDevices() {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))) {
            return;
        }

        std::wstring curIn  = GetComboText(IDC_CB_INPUT);
        std::wstring curOut = GetComboText(IDC_CB_OUTPUT);
        if (curIn.empty())  curIn  = cfg.inDevice;
        if (curOut.empty()) curOut = cfg.outDevice;

        HWND cbIn  = Ctrl(IDC_CB_INPUT);
        HWND cbOut = Ctrl(IDC_CB_OUTPUT);
        SendMessageW(cbIn,  CB_RESETCONTENT, 0, 0);
        SendMessageW(cbOut, CB_RESETCONTENT, 0, 0);

        auto capDevs = EnumerateDevices(enumerator.ptr, eCapture);
        int selIn = 0;
        for (size_t i = 0; i < capDevs.size(); ++i) {
            SendMessageW(cbIn, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(capDevs[i].name.c_str()));
            if (!curIn.empty() && ToLower(capDevs[i].name).find(ToLower(curIn)) != std::wstring::npos) {
                selIn = static_cast<int>(i);
            }
        }
        if (!capDevs.empty()) SendMessageW(cbIn, CB_SETCURSEL, selIn, 0);

        auto renDevs = EnumerateDevices(enumerator.ptr, eRender);
        int selOut = 0;
        for (size_t i = 0; i < renDevs.size(); ++i) {
            SendMessageW(cbOut, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(renDevs[i].name.c_str()));
            if (!curOut.empty() && ToLower(renDevs[i].name).find(ToLower(curOut)) != std::wstring::npos) {
                selOut = static_cast<int>(i);
            }
        }
        if (!renDevs.empty()) SendMessageW(cbOut, CB_SETCURSEL, selOut, 0);
    }

    std::wstring GetComboText(int id) const {
        HWND cb = Ctrl(id);
        LRESULT idx = SendMessageW(cb, CB_GETCURSEL, 0, 0);
        if (idx == CB_ERR) return L"";
        LRESULT len = SendMessageW(cb, CB_GETLBTEXTLEN, idx, 0);
        if (len <= 0) return L"";
        std::wstring s(static_cast<size_t>(len), L'\0');
        SendMessageW(cb, CB_GETLBTEXT, idx, reinterpret_cast<LPARAM>(s.data()));
        return s;
    }

    void SyncConfigToUi() {
        SetChecked(IDC_CHK_EXCL_IN,  cfg.exclusiveIn);
        SetChecked(IDC_CHK_EXCL_OUT, cfg.exclusiveOut);
        SetChecked(IDC_CHK_DSP_EN,   cfg.dspEnabled);
        SetWindowTextW(Ctrl(IDC_ED_XO_HZ),       FormatDouble(cfg.crossoverHz, 1).c_str());
        SetWindowTextW(Ctrl(IDC_ED_SUB_PREAMP),  FormatDouble(cfg.subPreampDb, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_MASTER_TRIM), FormatDouble(cfg.masterTrimDb, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_LR_DELAY),    FormatDouble(cfg.lrDelayMs, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_SUB_DELAY),   FormatDouble(cfg.subDelayMs, 2).c_str());
        SetChecked(IDC_CHK_LR_HS, cfg.lrHsEnabled);
        SetWindowTextW(Ctrl(IDC_ED_LR_HS_FREQ),  FormatDouble(cfg.lrHsFreqHz, 0).c_str());
        SetWindowTextW(Ctrl(IDC_ED_LR_HS_GAIN),  FormatDouble(cfg.lrHsGainDb, 2).c_str());
        SetWindowTextW(Ctrl(IDC_ED_LR_EQ),       cfg.lrEqFile.c_str());
        SetWindowTextW(Ctrl(IDC_ED_SUB_EQ),      cfg.subEqFile.c_str());
        SetChecked(IDC_CHK_CLOSE_TRAY, cfg.closeToTray);
        UpdateDspControlStates();
    }

    void SyncUiToConfig() {
        std::wstring inDev  = GetComboText(IDC_CB_INPUT);
        std::wstring outDev = GetComboText(IDC_CB_OUTPUT);
        if (!inDev.empty())  cfg.inDevice  = inDev;
        if (!outDev.empty()) cfg.outDevice = outDev;

        cfg.exclusiveIn  = IsChecked(IDC_CHK_EXCL_IN);
        cfg.exclusiveOut = IsChecked(IDC_CHK_EXCL_OUT);
        cfg.dspEnabled   = IsChecked(IDC_CHK_DSP_EN);
        cfg.crossoverHz  = ParseDoubleSafe(GetEditText(IDC_ED_XO_HZ), 80.0);
        cfg.subPreampDb  = ParseDoubleSafe(GetEditText(IDC_ED_SUB_PREAMP), 1.0);
        cfg.masterTrimDb = ParseDoubleSafe(GetEditText(IDC_ED_MASTER_TRIM), 0.0);
        cfg.lrDelayMs    = ParseDoubleSafe(GetEditText(IDC_ED_LR_DELAY), 3.75);
        cfg.subDelayMs   = ParseDoubleSafe(GetEditText(IDC_ED_SUB_DELAY), 0.0);
        cfg.lrHsEnabled  = IsChecked(IDC_CHK_LR_HS);
        cfg.lrHsFreqHz   = ParseDoubleSafe(GetEditText(IDC_ED_LR_HS_FREQ), 13000.0);
        cfg.lrHsGainDb   = ParseDoubleSafe(GetEditText(IDC_ED_LR_HS_GAIN), -5.0);
        cfg.lrEqFile     = TrimW(GetEditText(IDC_ED_LR_EQ));
        cfg.subEqFile    = TrimW(GetEditText(IDC_ED_SUB_EQ));
        cfg.closeToTray  = IsChecked(IDC_CHK_CLOSE_TRAY);
    }

    void UpdateDspControlStates() {
        BOOL en = IsChecked(IDC_CHK_DSP_EN) ? TRUE : FALSE;
        BOOL hsEn = (en && IsChecked(IDC_CHK_LR_HS)) ? TRUE : FALSE;
        int ids[] = {
            IDC_ED_XO_HZ, IDC_ED_SUB_PREAMP, IDC_ED_MASTER_TRIM,
            IDC_ED_LR_DELAY, IDC_ED_SUB_DELAY, IDC_CHK_LR_HS,
            IDC_ED_LR_EQ, IDC_BTN_BROWSE_LR, IDC_BTN_CLEAR_LR,
            IDC_ED_SUB_EQ, IDC_BTN_BROWSE_SUB, IDC_BTN_CLEAR_SUB
        };
        for (int id : ids) EnableWindow(Ctrl(id), en);
        EnableWindow(Ctrl(IDC_ED_LR_HS_FREQ), hsEn);
        EnableWindow(Ctrl(IDC_ED_LR_HS_GAIN), hsEn);
    }

    void UpdateRunStateUi(bool running) {
        SetWindowTextW(Ctrl(IDC_BTN_START_STOP), running ? L"Stop" : L"Start");
        EnableWindow(Ctrl(IDC_CB_INPUT), !running);
        EnableWindow(Ctrl(IDC_CB_OUTPUT), !running);
        EnableWindow(Ctrl(IDC_BTN_REFRESH), !running);
        EnableWindow(Ctrl(IDC_CHK_EXCL_IN), !running);
        EnableWindow(Ctrl(IDC_CHK_EXCL_OUT), !running);
        EnableWindow(Ctrl(IDC_BTN_RELOAD_DSP), running);

        if (trayAdded) {
            nid.uFlags = NIF_ICON | NIF_TIP;
            nid.hIcon  = running ? hIconRunSm : hIconStopSm;
            wcscpy_s(nid.szTip, running ? L"Line-In Passthrough (Running)" : L"Line-In Passthrough (Stopped)");
            Shell_NotifyIconW(NIM_MODIFY, &nid);
        }
    }

    void RefreshTaskStatus() {
        taskInstalled = IsStartupTaskInstalled();
        SetWindowTextW(Ctrl(IDC_BTN_TASK), taskInstalled ? L"Remove Startup Task" : L"Install Startup Task");
        SetWindowTextW(Ctrl(IDC_ST_TASK_STATUS),
                       taskInstalled ? L"Task Scheduler: Installed (auto-starts in tray at logon)"
                                     : L"Task Scheduler: Not installed");
    }

    void AppendLog(const std::wstring& line) {
        HWND ed = Ctrl(IDC_ED_LOG);
        int len = GetWindowTextLengthW(ed);
        if (len > 30000) {
            SetWindowTextW(ed, L"");
            len = 0;
        }
        std::wstring text = (len > 0 ? L"\r\n" : L"") + line;
        SendMessageW(ed, EM_SETSEL, len, len);
        SendMessageW(ed, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
        SendMessageW(ed, EM_SCROLLCARET, 0, 0);
    }

    void BrowseEqFile(int targetEditId) {
        wchar_t fileBuf[MAX_PATH] = {};
        std::wstring cur = GetEditText(targetEditId);
        if (!cur.empty() && cur.size() < MAX_PATH) {
            wcscpy_s(fileBuf, cur.c_str());
        }
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = hwnd;
        ofn.lpstrFilter = L"EAPO / REW Calibration Files (*.txt)\0*.txt\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
        if (GetOpenFileNameW(&ofn)) {
            SetWindowTextW(Ctrl(targetEditId), fileBuf);
        }
    }

    HICON LoadAppIcon(UINT resId, bool smallIcon) const {
        int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
        int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
        HICON h = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(resId), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
        return h ? h : LoadIconW(nullptr, IDI_APPLICATION);
    }

    void InitTrayIcon() {
        hIconRunSm  = LoadAppIcon(IDI_APP_RUNNING, true);
        hIconStopSm = LoadAppIcon(IDI_APP_STOPPED, true);

        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY;
        nid.hIcon = hIconStopSm;
        wcscpy_s(nid.szTip, L"Line-In Passthrough (Stopped)");
        trayAdded = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
    }

    void RemoveTrayIcon() {
        if (trayAdded) {
            Shell_NotifyIconW(NIM_DELETE, &nid);
            trayAdded = false;
        }
    }

    void ShowTrayMenu() {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, IDM_TRAY_SHOW, L"Show Window");
        AppendMenuW(menu, MF_STRING, IDM_TRAY_TOGGLE, engine.IsRunning() ? L"Stop Passthrough" : L"Start Passthrough");
        if (engine.IsRunning()) {
            AppendMenuW(menu, MF_STRING, IDM_TRAY_RELOAD, L"Reload DSP");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"Exit");

        POINT pt;
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
    }

    void BuildControls() {
        HDC hdc = GetDC(hwnd);
        dpi = GetDeviceCaps(hdc, LOGPIXELSX);
        ReleaseDC(hwnd, hdc);

        hFont = CreateFontW(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        hMonoFont = CreateFontW(-MulDiv(8, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

        // --- Group 1: Audio Devices (y: 10..118) ---
        CreateCtrl(L"BUTTON", L"Audio Devices", BS_GROUPBOX, 12, 10, 636, 108);

        CreateCtrl(L"STATIC", L"Input (Capture):", 0, 24, 34, 96, 20);
        CreateCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 124, 30, 408, 220, IDC_CB_INPUT);
        CreateCtrl(L"BUTTON", L"Refresh", BS_PUSHBUTTON | WS_TABSTOP, 540, 29, 76, 24, IDC_BTN_REFRESH);

        CreateCtrl(L"STATIC", L"Output (Render):", 0, 24, 62, 96, 20);
        CreateCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 124, 58, 408, 220, IDC_CB_OUTPUT);

        CreateCtrl(L"BUTTON", L"Exclusive Capture (Input ~3 ms)", BS_AUTOCHECKBOX | WS_TABSTOP, 124, 88, 210, 20, IDC_CHK_EXCL_IN);
        CreateCtrl(L"BUTTON", L"Exclusive Output (bypasses EAPO-XT)", BS_AUTOCHECKBOX | WS_TABSTOP, 344, 88, 260, 20, IDC_CHK_EXCL_OUT);

        // --- Group 2: Built-in 2.1 DSP & Calibration (y: 126..372) ---
        CreateCtrl(L"BUTTON", L"Built-in 2.1 DSP (64-bit LR4 Crossover, EAPO Calibration, Delay)", BS_GROUPBOX, 12, 126, 636, 246);

        CreateCtrl(L"BUTTON", L"Enable Built-in 2.1 DSP", BS_AUTOCHECKBOX | WS_TABSTOP, 24, 150, 175, 20, IDC_CHK_DSP_EN);
        CreateCtrl(L"STATIC", L"(Maps stereo -> FL/FR HP + mono LFE LP on 5.1 output)", 0, 204, 152, 400, 18);

        CreateCtrl(L"STATIC", L"Crossover (Hz):", 0, 24, 182, 92, 20);
        CreateCtrl(L"EDIT", L"80.0", ES_AUTOHSCROLL | WS_TABSTOP, 120, 179, 64, 22, IDC_ED_XO_HZ, WS_EX_CLIENTEDGE);

        CreateCtrl(L"STATIC", L"Sub Preamp (dB):", 0, 204, 182, 102, 20);
        CreateCtrl(L"EDIT", L"1.00", ES_AUTOHSCROLL | WS_TABSTOP, 310, 179, 64, 22, IDC_ED_SUB_PREAMP, WS_EX_CLIENTEDGE);

        CreateCtrl(L"STATIC", L"Master Trim (dB):", 0, 396, 182, 102, 20);
        CreateCtrl(L"EDIT", L"0.00", ES_AUTOHSCROLL | WS_TABSTOP, 502, 179, 64, 22, IDC_ED_MASTER_TRIM, WS_EX_CLIENTEDGE);

        CreateCtrl(L"STATIC", L"LR Delay (ms):", 0, 24, 214, 92, 20);
        CreateCtrl(L"EDIT", L"3.75", ES_AUTOHSCROLL | WS_TABSTOP, 120, 211, 64, 22, IDC_ED_LR_DELAY, WS_EX_CLIENTEDGE);

        CreateCtrl(L"STATIC", L"Sub Delay (ms):", 0, 204, 214, 102, 20);
        CreateCtrl(L"EDIT", L"0.00", ES_AUTOHSCROLL | WS_TABSTOP, 310, 211, 64, 22, IDC_ED_SUB_DELAY, WS_EX_CLIENTEDGE);

        CreateCtrl(L"BUTTON", L"LR High-Shelf", BS_AUTOCHECKBOX | WS_TABSTOP, 24, 246, 102, 20, IDC_CHK_LR_HS);
        CreateCtrl(L"STATIC", L"Freq (Hz):", 0, 134, 248, 60, 20);
        CreateCtrl(L"EDIT", L"13000", ES_AUTOHSCROLL | WS_TABSTOP, 198, 245, 68, 22, IDC_ED_LR_HS_FREQ, WS_EX_CLIENTEDGE);
        CreateCtrl(L"STATIC", L"Gain (dB):", 0, 286, 248, 62, 20);
        CreateCtrl(L"EDIT", L"-5.00", ES_AUTOHSCROLL | WS_TABSTOP, 352, 245, 64, 22, IDC_ED_LR_HS_GAIN, WS_EX_CLIENTEDGE);

        CreateCtrl(L"STATIC", L"LR EQ File (.txt):", 0, 24, 280, 96, 20);
        CreateCtrl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 124, 277, 356, 22, IDC_ED_LR_EQ, WS_EX_CLIENTEDGE);
        CreateCtrl(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 486, 276, 70, 24, IDC_BTN_BROWSE_LR);
        CreateCtrl(L"BUTTON", L"Clear", BS_PUSHBUTTON | WS_TABSTOP, 560, 276, 56, 24, IDC_BTN_CLEAR_LR);

        CreateCtrl(L"STATIC", L"Sub EQ File (.txt):", 0, 24, 310, 96, 20);
        CreateCtrl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 124, 307, 356, 22, IDC_ED_SUB_EQ, WS_EX_CLIENTEDGE);
        CreateCtrl(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 486, 306, 70, 24, IDC_BTN_BROWSE_SUB);
        CreateCtrl(L"BUTTON", L"Clear", BS_PUSHBUTTON | WS_TABSTOP, 560, 306, 56, 24, IDC_BTN_CLEAR_SUB);

        CreateCtrl(L"BUTTON", L"Apply / Reload DSP Live", BS_PUSHBUTTON | WS_TABSTOP, 446, 338, 170, 26, IDC_BTN_RELOAD_DSP);

        // --- Group 3: Controls & Startup (y: 380..462) ---
        CreateCtrl(L"BUTTON", L"Control & Auto-Start", BS_GROUPBOX, 12, 380, 636, 82);

        CreateCtrl(L"BUTTON", L"Start", BS_PUSHBUTTON | WS_TABSTOP, 24, 402, 108, 28, IDC_BTN_START_STOP);
        CreateCtrl(L"BUTTON", L"Save Settings", BS_PUSHBUTTON | WS_TABSTOP, 140, 402, 108, 28, IDC_BTN_SAVE);
        CreateCtrl(L"BUTTON", L"Hide to Tray", BS_PUSHBUTTON | WS_TABSTOP, 256, 402, 108, 28, IDC_BTN_TRAY);
        CreateCtrl(L"BUTTON", L"Install Startup Task", BS_PUSHBUTTON | WS_TABSTOP, 372, 402, 156, 28, IDC_BTN_TASK);

        CreateCtrl(L"BUTTON", L"Close to tray", BS_AUTOCHECKBOX | WS_TABSTOP, 534, 406, 108, 20, IDC_CHK_CLOSE_TRAY);
        CreateCtrl(L"STATIC", L"Task Scheduler: Checking...", 0, 24, 438, 590, 18, IDC_ST_TASK_STATUS);

        // --- Status Log (y: 470..616) ---
        CreateCtrl(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
                   12, 470, 636, 146, IDC_ED_LOG, WS_EX_CLIENTEDGE, true);
    }
};

static GuiApp* g_app = nullptr;

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            g_app->hwnd = hwnd;
            g_hwndMain  = hwnd;
            g_app->BuildControls();
            g_app->InitTrayIcon();
            g_app->PopulateDevices();
            g_app->SyncConfigToUi();
            g_app->UpdateRunStateUi(false);
            g_app->RefreshTaskStatus();
            return 0;

        case WM_APP_SHOW_WINDOW:
            ShowWindow(hwnd, SW_SHOW);
            ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
            return 0;

        case WM_APP_LOG: {
            auto* text = reinterpret_cast<std::wstring*>(lParam);
            if (text) {
                g_app->AppendLog(*text);
                delete text;
            }
            return 0;
        }

        case WM_APP_STATE:
            g_app->UpdateRunStateUi(wParam != 0);
            return 0;

        case WM_APP_TRAY:
            if (lParam == WM_LBUTTONDBLCLK) {
                SendMessageW(hwnd, WM_APP_SHOW_WINDOW, 0, 0);
            } else if (lParam == WM_RBUTTONUP) {
                g_app->ShowTrayMenu();
            }
            return 0;

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            switch (id) {
                case IDC_BTN_REFRESH:
                    g_app->PopulateDevices();
                    g_app->AppendLog(L"Refreshed active audio endpoints.");
                    break;

                case IDC_CHK_DSP_EN:
                case IDC_CHK_LR_HS:
                    g_app->UpdateDspControlStates();
                    break;

                case IDC_BTN_BROWSE_LR:
                    g_app->BrowseEqFile(IDC_ED_LR_EQ);
                    break;
                case IDC_BTN_CLEAR_LR:
                    SetWindowTextW(g_app->Ctrl(IDC_ED_LR_EQ), L"");
                    break;
                case IDC_BTN_BROWSE_SUB:
                    g_app->BrowseEqFile(IDC_ED_SUB_EQ);
                    break;
                case IDC_BTN_CLEAR_SUB:
                    SetWindowTextW(g_app->Ctrl(IDC_ED_SUB_EQ), L"");
                    break;

                case IDC_BTN_RELOAD_DSP:
                case IDM_TRAY_RELOAD:
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    if (g_app->engine.IsRunning()) {
                        g_app->engine.UpdateDspLive(g_app->cfg);
                    }
                    break;

                case IDC_BTN_SAVE:
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    g_app->AppendLog(L"Settings saved to " + GetIniPath());
                    break;

                case IDC_BTN_START_STOP:
                case IDM_TRAY_TOGGLE:
                    if (g_app->engine.IsRunning()) {
                        g_app->engine.Stop();
                    } else {
                        g_app->SyncUiToConfig();
                        SaveConfigIni(g_app->cfg);
                        g_app->engine.Start(g_app->cfg);
                    }
                    break;

                case IDC_BTN_TRAY:
                    ShowWindow(hwnd, SW_HIDE);
                    break;

                case IDC_BTN_TASK: {
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    std::wstring err;
                    if (g_app->taskInstalled) {
                        if (RemoveStartupTask(err)) {
                            g_app->AppendLog(L"Removed Task Scheduler startup task.");
                        } else {
                            g_app->AppendLog(L"Error: " + err);
                            MessageBoxW(hwnd, err.c_str(), kAppTitle, MB_ICONERROR);
                        }
                    } else {
                        if (InstallStartupTask(err)) {
                            g_app->AppendLog(L"Installed Task Scheduler startup task (runs --tray at logon, no 72h limit).");
                        } else {
                            g_app->AppendLog(L"Error: " + err);
                            MessageBoxW(hwnd, err.c_str(), kAppTitle, MB_ICONERROR);
                        }
                    }
                    g_app->RefreshTaskStatus();
                    break;
                }

                case IDM_TRAY_SHOW:
                    SendMessageW(hwnd, WM_APP_SHOW_WINDOW, 0, 0);
                    break;

                case IDM_TRAY_EXIT:
                    g_app->SyncUiToConfig();
                    SaveConfigIni(g_app->cfg);
                    g_app->engine.Stop();
                    g_app->RemoveTrayIcon();
                    DestroyWindow(hwnd);
                    break;
            }
            return 0;
        }

        case WM_CLOSE:
            if (g_app->IsChecked(IDC_CHK_CLOSE_TRAY) && g_app->engine.IsRunning()) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            g_app->SyncUiToConfig();
            SaveConfigIni(g_app->cfg);
            g_app->engine.Stop();
            g_app->RemoveTrayIcon();
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            if (g_app->hIconRunSm) DestroyIcon(g_app->hIconRunSm);
            if (g_app->hIconStopSm) DestroyIcon(g_app->hIconStopSm);
            if (g_app->hFont) DeleteObject(g_app->hFont);
            if (g_app->hMonoFont) DeleteObject(g_app->hMonoFont);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// CLI Support Helpers
// ============================================================================

static HANDLE g_cliStopEvent = nullptr;

BOOL WINAPI CliCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_BREAK_EVENT) {
        if (g_cliStopEvent) SetEvent(g_cliStopEvent);
        return TRUE;
    }
    return FALSE;
}

void AttachParentConsoleForCli() {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
        std::wcout.clear();
        std::wcerr.clear();
    }
}

void PrintCliUsage() {
    std::wcout << L"\nLine-In Passthrough & 2.1 DSP\n"
               << L"Usage:\n"
               << L"  linein_passthrough.exe                        (Launch GUI)\n"
               << L"  linein_passthrough.exe --tray                 (Start minimized to tray & auto-start)\n"
               << L"  linein_passthrough.exe --list                 (List active audio devices)\n"
               << L"  linein_passthrough.exe --in \"Line\" --out \"Speakers\" [options]\n\n"
               << L"CLI Options:\n"
               << L"  --shared-in             Use Shared Mode capture instead of Exclusive Mode\n"
               << L"  --excl-out              Use WASAPI Exclusive Mode on output (bypasses EAPO-XT)\n"
               << L"  --dsp / --no-dsp        Enable or disable built-in 2.1 DSP\n"
               << L"  --xo <Hz>               LR4 crossover frequency (default: 80)\n"
               << L"  --sub-preamp <dB>       Subwoofer preamp gain in dB (default: 1.0)\n"
               << L"  --trim <dB>             Master headroom trim in dB (default: 0.0)\n"
               << L"  --lr-delay <ms>         LR speaker delay in ms (default: 3.75)\n"
               << L"  --sub-delay <ms>        Subwoofer delay in ms (default: 0.0)\n"
               << L"  --lr-hs <Hz> <dB>       Enable LR high-shelf filter (or --no-lr-hs)\n"
               << L"  --lr-eq <file.txt>      Path to EAPO/REW LR calibration file\n"
               << L"  --sub-eq <file.txt>     Path to EAPO/REW Sub calibration file\n"
               << L"  --hidden                Run CLI mode silently with no console output\n"
               << L"  --gui                   Force GUI open with CLI overrides applied\n";
    std::wcout.flush();
}

// ============================================================================
// Entry Point (Win32 Subsystem: GUI + CLI)
// ============================================================================

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    SetProcessDPIAware();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    AppConfig cfg;
    LoadConfigIni(cfg);

    bool listOnly   = false;
    bool showHelp   = false;
    bool startTray  = false;
    bool forceGui   = false;
    bool hasInFlag  = false;
    bool hasOutFlag = false;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--list") {
            listOnly = true;
        } else if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            showHelp = true;
        } else if (arg == L"--tray") {
            startTray = true;
        } else if (arg == L"--gui") {
            forceGui = true;
        } else if (arg == L"--hidden" || arg == L"--headless") {
            g_cliHidden = true;
        } else if (arg == L"--shared-in") {
            cfg.exclusiveIn = false;
        } else if (arg == L"--excl-in") {
            cfg.exclusiveIn = true;
        } else if (arg == L"--excl-out") {
            cfg.exclusiveOut = true;
        } else if (arg == L"--shared-out") {
            cfg.exclusiveOut = false;
        } else if (arg == L"--dsp") {
            cfg.dspEnabled = true;
        } else if (arg == L"--no-dsp") {
            cfg.dspEnabled = false;
        } else if (arg == L"--no-lr-hs") {
            cfg.lrHsEnabled = false;
        } else if (arg == L"--in" && i + 1 < argc) {
            cfg.inDevice = argv[++i];
            hasInFlag = true;
        } else if (arg == L"--out" && i + 1 < argc) {
            cfg.outDevice = argv[++i];
            hasOutFlag = true;
        } else if (arg == L"--xo" && i + 1 < argc) {
            cfg.crossoverHz = ParseDoubleSafe(argv[++i], cfg.crossoverHz);
        } else if (arg == L"--sub-preamp" && i + 1 < argc) {
            cfg.subPreampDb = ParseDoubleSafe(argv[++i], cfg.subPreampDb);
        } else if (arg == L"--trim" && i + 1 < argc) {
            cfg.masterTrimDb = ParseDoubleSafe(argv[++i], cfg.masterTrimDb);
        } else if (arg == L"--lr-delay" && i + 1 < argc) {
            cfg.lrDelayMs = ParseDoubleSafe(argv[++i], cfg.lrDelayMs);
        } else if (arg == L"--sub-delay" && i + 1 < argc) {
            cfg.subDelayMs = ParseDoubleSafe(argv[++i], cfg.subDelayMs);
        } else if (arg == L"--lr-hs" && i + 2 < argc) {
            cfg.lrHsEnabled = true;
            cfg.lrHsFreqHz  = ParseDoubleSafe(argv[++i], cfg.lrHsFreqHz);
            cfg.lrHsGainDb  = ParseDoubleSafe(argv[++i], cfg.lrHsGainDb);
        } else if (arg == L"--lr-eq" && i + 1 < argc) {
            cfg.lrEqFile = argv[++i];
        } else if (arg == L"--sub-eq" && i + 1 < argc) {
            cfg.subEqFile = argv[++i];
        }
    }
    LocalFree(argv);

    // 1. Handle --help or --list immediately in CLI
    if (showHelp || listOnly) {
        g_cliMode = true;
        AttachParentConsoleForCli();
        if (showHelp) {
            PrintCliUsage();
            return 0;
        }

        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                           __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(enumerator.Put())))) {
                std::wcout << L"\n=== Capture Devices (--in) ===\n";
                for (const auto& d : EnumerateDevices(enumerator.ptr, eCapture)) {
                    std::wcout << L"  " << d.name << L"\n";
                }
                std::wcout << L"\n=== Render Devices (--out) ===\n";
                for (const auto& d : EnumerateDevices(enumerator.ptr, eRender)) {
                    std::wcout << L"  " << d.name << L"\n";
                }
                std::wcout.flush();
            }
            CoUninitialize();
        }
        return 0;
    }

    // 2. CLI Headless Mode when --in and --out are specified without --gui / --tray
    if ((hasInFlag || hasOutFlag) && !forceGui && !startTray) {
        g_cliMode = true;
        if (!g_cliHidden) AttachParentConsoleForCli();

        g_cliStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        SetConsoleCtrlHandler(CliCtrlHandler, TRUE);

        PassthroughEngine engine;
        engine.Start(cfg);
        if (!g_cliHidden) {
            std::wcout << L"Press Ctrl+C to stop.\n";
            std::wcout.flush();
        }
        WaitForSingleObject(g_cliStopEvent, INFINITE);
        engine.Stop();
        CloseHandle(g_cliStopEvent);
        return 0;
    }

    // 3. Single-instance check for GUI / Tray mode
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kAppClass, nullptr);
        if (existing) PostMessageW(existing, WM_APP_SHOW_WINDOW, 0, 0);
        CloseHandle(hMutex);
        return 0;
    }

    // 4. Launch Win32 GUI
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);

    GuiApp app;
    app.hInst = hInstance;
    app.cfg   = cfg;
    g_app     = &app;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInstance;
    wc.hIcon         = app.LoadAppIcon(IDI_APP_RUNNING, false);
    wc.hIconSm       = app.LoadAppIcon(IDI_APP_RUNNING, true);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kAppClass;
    RegisterClassExW(&wc);

    HDC hdc = GetDC(nullptr);
    int dpi = GetDeviceCaps(hdc, LOGPIXELSX);
    ReleaseDC(nullptr, hdc);

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc{ 0, 0, MulDiv(660, dpi, 96), MulDiv(628, dpi, 96) };
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0, kAppClass, kAppTitle, style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInstance, nullptr
    );

    if (!hwnd) {
        CoUninitialize();
        if (hMutex) CloseHandle(hMutex);
        return 1;
    }

    if (startTray) {
        ShowWindow(hwnd, SW_HIDE);
        app.SyncUiToConfig();
        app.engine.Start(app.cfg);
    } else {
        ShowWindow(hwnd, nCmdShow);
        UpdateWindow(hwnd);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return static_cast<int>(msg.wParam);
}
