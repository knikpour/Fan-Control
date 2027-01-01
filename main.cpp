#define _WIN32_WINNT 0x0602
#define _WIN32_DCOM
#include <windows.h>
#include <shellapi.h>
#include <wbemidl.h>

#include "fan_logic.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------
static const wchar_t WINDOW_CLASS_NAME[] = L"AorusFanControlWindowClass";
static const wchar_t MUTEX_NAME[] = L"Global\\AorusFanControlMutex";
static const wchar_t CONFIG_FILE_NAME[] = L"fan_config_split.txt";
static const wchar_t LOG_FILE_NAME[] = L"Fan-Control.log";
static const wchar_t STATUS_MAPPING_NAME[] = L"Local\\AorusFanControlStatus";

static constexpr DWORD POLL_INTERVAL_MS = 2000;
static constexpr ULONG TIMER_TOLERANCE_MS = 1000;    // lets Windows batch our wake-up with others
static constexpr DWORD MAX_CONFIG_BYTES = 64 * 1024;
static constexpr DWORD MAX_LOG_BYTES = 256 * 1024;   // log is cleared at startup beyond this
static constexpr int EVENT_SLOTS = 16;               // recent events kept in memory for /status
static constexpr int EVENT_CHARS = 160;
static constexpr int WMI_RECONNECT_AFTER_CYCLES = 15;  // first reconnect after 30 s of failing WMI calls
static constexpr int WMI_RECONNECT_MAX_CYCLES = 150;   // the wait doubles after each attempt, up to 5 minutes
static constexpr int MODE_RETRY_MAX_CYCLES = 150;      // same for retrying the switch to fixed mode

// Process exit codes (also what "/stop" returns for the instance it stopped).
static constexpr int EXIT_OK = 0;
static constexpr int EXIT_FAILED = 1;                  // start-up failed / instance still running
static constexpr int EXIT_FANS_NOT_RETURNED = 2;       // exited, but the fans could not be handed back to the BIOS


static const char DEFAULT_CONFIG_TEXT[] =
    "# Fan-Control curve configuration\r\n"
    "#\r\n"
    "# One point per line:  <temperature in C>:<fan speed in %>\r\n"
    "# Speeds between points are interpolated. Below the first point the first\r\n"
    "# speed is used; above the last point the last speed is used.\r\n"
    "# The file is read once, when Fan-Control starts. After editing it run\r\n"
    "#   Fan-Control.exe /restart\r\n"
    "#\r\n"
    "# Safety rules that apply whatever is written here:\r\n"
    "#   - fan speed never decreases as temperature rises\r\n"
    "#   - at 99 C and above the fans run at 100 %\r\n"
    "#   - a missing or unreadable section falls back to the built-in curve\r\n"
    "#\r\n"
    "# Battery charge limit (optional): remove the '#' in front of the lines you\r\n"
    "# want at the end of this file. Without them Fan-Control does not touch the\r\n"
    "# battery settings. Limits are 0 to 100; 100 means no limit.\r\n"
    "#   enabled         \"no\" switches the limits off: the battery charges normally\r\n"
    "#   limit           stop charging here while the laptop is on\r\n"
    "#   shutdown_limit  stop charging here while it is shut down, asleep or\r\n"
    "#                   hibernating\r\n"
    "\r\n"
    "[CPU]\r\n"
    "40:30\r\n"
    "50:45\r\n"
    "60:65\r\n"
    "70:85\r\n"
    "80:100\r\n"
    "\r\n"
    "[GPU]\r\n"
    "40:30\r\n"
    "50:45\r\n"
    "60:70\r\n"
    "75:90\r\n"
    "85:100\r\n"
    "\r\n"
    "[BATTERY]\r\n"
    "#enabled = yes\r\n"
    "#limit = 60\r\n"
    "#shutdown_limit = 80\r\n";

// ---------------------------------------------------------------------------
// Global state (single-threaded: everything runs on the main thread)
// ---------------------------------------------------------------------------
struct WmiContext {
    IWbemServices* pSvc = nullptr;
    BSTR setInstancePath = nullptr;
    BSTR getInstancePath = nullptr;
    BSTR methodSetSuperQuiet = nullptr;
    BSTR methodSetAutoFanStatus = nullptr;
    BSTR methodSetStepFanStatus = nullptr;
    BSTR methodSetFixedFanStatus = nullptr;
    BSTR methodSetFixedFanSpeed = nullptr;
    BSTR methodSetGPUFanDuty = nullptr;
    BSTR methodGetCpuTemp = nullptr;
    BSTR methodGetGpuTemp = nullptr;
    BSTR methodSetChargePolicy = nullptr;
    BSTR methodSetChargeStop = nullptr;
    BSTR methodGetChargePolicy = nullptr;
    BSTR methodGetChargeStop = nullptr;
    BSTR bstrGetClass = nullptr;
    BSTR bstrSetClass = nullptr;

    IWbemClassObject* pCPUFanInst = nullptr;
    IWbemClassObject* pGPUFanInst = nullptr;
    IWbemClassObject* pModeInst = nullptr;
};

// Live status and the most recent log lines, for "/status". The program keeps
// its own private copy and only ever COPIES it into a small named shared-memory
// block (RAM only, never a file). Nothing is read back from that block, so
// whatever another program does to it cannot affect this process.
struct SharedStatus {
    LONG cpuTemp, cpuPercent;   // -1 = sensor lost (fail-safe) / nothing written yet
    LONG gpuTemp, gpuPercent;   // gpuTemp is the GPU sensor's own value; -1 = sensor lost
    LONG gpuFollowsCpu;         // 1 = GPU sensor lost, GPU fan driven from the CPU temperature
    ULONG eventCount;           // lines logged since start; ring index = count % EVENT_SLOTS
    char events[EVENT_SLOTS][EVENT_CHARS];
};

static WmiContext g_wmi;
static HRESULT g_lastHr = S_OK;          // last failing HRESULT, for the log
static bool g_bRunning = true;
static bool g_fixedModeActive = false;   // true while we have (or may have) taken fan control from the EC
static bool g_fixedModePending = false;  // the last switch to fixed mode failed: it is retried
static int g_modeRetryIn = 0;            // cycles until that retry
static int g_modeRetryInterval = 1;      // doubles after each failed retry
static bool g_reapplyRequested = false;  // set on resume: re-enter fixed mode and rewrite speeds

static fan::ChargeLimits g_chargeLimits; // battery charge limits from the config (0 is a valid limit)
static bool g_chargeAway = false;        // true from "going to sleep / shutting down" until resume
static fan::ChargeSchedule g_charge;     // when to send it

static fan::CurveTables g_tables;
static fan::Controller g_ctl;            // all control state; the logic is in fan_logic.h
static bool g_cpuFailSafe = false, g_gpuFollowsCpu = false; // last logged state, to log changes once
static int g_cpuWriteFails = 0, g_gpuWriteFails = 0;
static int g_wmiFailStreak = 0;
static int g_nextReconnectAt = WMI_RECONNECT_AFTER_CYCLES;
static int g_reconnectInterval = WMI_RECONNECT_AFTER_CYCLES;

// Disk policy: the program's own code touches the disk only during start-up
// (read the config, write the start-up log once). g_startupDone marks the end
// of that phase; after it nothing here opens, reads, writes or stats a file.
static bool g_startupDone = false;
static char g_startupLog[4096];
static DWORD g_startupLogLen = 0;

static SharedStatus g_status = { -1, -1, -1, -1, 0, 0, {} }; // private, authoritative copy
static SharedStatus* g_sharedView = nullptr;                 // published copy; written, never read
static HANDLE g_statusMapping = nullptr;

// ---------------------------------------------------------------------------
// Paths and logging
// ---------------------------------------------------------------------------

// Builds "<exe directory>\<fileName>" without overflowing the buffer.
static bool BuildSiblingPath(wchar_t* out, DWORD capacity, const wchar_t* fileName) {
    out[0] = L'\0';
    const DWORD len = GetModuleFileNameW(nullptr, out, capacity);
    if (len == 0 || len >= capacity) { out[0] = L'\0'; return false; }

    wchar_t* lastSlash = nullptr;
    for (wchar_t* p = out; *p; p++) {
        if (*p == L'\\' || *p == L'/') lastSlash = p;
    }
    if (!lastSlash) { out[0] = L'\0'; return false; }

    const size_t dirLen = static_cast<size_t>(lastSlash - out) + 1;
    const size_t nameLen = static_cast<size_t>(lstrlenW(fileName));
    if (dirLen + nameLen + 1 > capacity) { out[0] = L'\0'; return false; }

    lstrcpyW(lastSlash + 1, fileName);
    return true;
}

// Copies the private status into the shared block that "/status" reads.
static void PublishStatus() {
    if (g_sharedView) CopyMemory(g_sharedView, &g_status, sizeof(g_status));
}

// Records one timestamped line. Every line goes into the in-memory event ring
// shown by "/status". Lines logged during start-up are also collected and
// written to Fan-Control.log in a single write by FinishStartup(); after
// start-up nothing is written to disk.
static void Log(const char* format, ...) {
    char line[1200]; // wvsprintfA writes at most 1024 bytes
    SYSTEMTIME st;
    GetLocalTime(&st);
    int n = wsprintfA(line, "%04d-%02d-%02d %02d:%02d:%02d  ",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    va_list args;
    va_start(args, format);
    n += wvsprintfA(line + n, format, args);
    va_end(args);
    line[n] = '\0';

    const ULONG slot = g_status.eventCount % static_cast<ULONG>(EVENT_SLOTS);
    lstrcpynA(g_status.events[slot], line, EVENT_CHARS);
    g_status.eventCount++;
    PublishStatus();

    if (!g_startupDone && g_startupLogLen + static_cast<DWORD>(n) + 2 <= sizeof(g_startupLog)) {
        CopyMemory(g_startupLog + g_startupLogLen, line, static_cast<size_t>(n));
        g_startupLogLen += static_cast<DWORD>(n);
        g_startupLog[g_startupLogLen++] = '\r';
        g_startupLog[g_startupLogLen++] = '\n';
    }
}

// Ends the start-up phase: writes the collected start-up lines to
// Fan-Control.log (one open, one write) and switches logging to memory only.
// This is the program's last disk access.
static void FinishStartup() {
    if (g_startupDone) return;
    g_startupDone = true;
    if (g_startupLogLen == 0) return;

    wchar_t path[MAX_PATH];
    if (!BuildSiblingPath(path, ARRAYSIZE(path), LOG_FILE_NAME)) return;

    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER size = {}, zero = {};
    const bool tooBig = GetFileSizeEx(hFile, &size) && size.QuadPart > MAX_LOG_BYTES;
    SetFilePointerEx(hFile, zero, nullptr, tooBig ? FILE_BEGIN : FILE_END);
    if (tooBig) SetEndOfFile(hFile);

    DWORD written = 0;
    WriteFile(hFile, g_startupLog, g_startupLogLen, &written, nullptr);
    CloseHandle(hFile);
}

// Creates the shared status block. If that fails the program still runs; only
// "/status" loses its details. The block may already exist (for example a
// "/status" window from an earlier run still has it open): that is fine,
// because this process only writes its own copy into it and never reads it.
static void InitSharedStatus() {
    g_statusMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedStatus), STATUS_MAPPING_NAME);
    if (!g_statusMapping) return;
    g_sharedView = static_cast<SharedStatus*>(MapViewOfFile(g_statusMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedStatus)));
    PublishStatus();
}

// ---------------------------------------------------------------------------
// Elevation
// ---------------------------------------------------------------------------
// The project embeds a requireAdministrator manifest, so the process normally
// starts elevated. The relaunch below is only a fallback for builds made
// without that manifest.

static bool IsElevated() {
    BOOL elevated = FALSE;
    HANDLE hToken = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        TOKEN_ELEVATION elevation = { 0 };
        DWORD cbSize = sizeof(elevation);
        if (GetTokenInformation(hToken, TokenElevation, &elevation, sizeof(elevation), &cbSize)) {
            elevated = elevation.TokenIsElevated;
        }
        CloseHandle(hToken);
    }
    return elevated != FALSE;
}

static int RelaunchAsAdmin(const char* cmdLine) {
    wchar_t exePath[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    if (len == 0 || len >= ARRAYSIZE(exePath)) return 1;

    wchar_t params[512] = { 0 };
    if (cmdLine && *cmdLine) {
        MultiByteToWideChar(CP_ACP, 0, cmdLine, -1, params, ARRAYSIZE(params) - 1);
    }

    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.lpVerb = L"runas";
    sei.lpFile = exePath;
    sei.lpParameters = params[0] ? params : nullptr;
    sei.nShow = SW_NORMAL;
    return ShellExecuteExW(&sei) ? 0 : 1;
}

// Efficiency mode (EcoQoS): lets Windows run this process on efficient cores at
// a low clock speed. Nothing here is time-critical at a 2-second cadence.
// The structure and class number are declared locally so this builds against
// any SDK; on a Windows version without the feature the call simply fails.
static void EnableEfficiencyMode() {
    struct PowerThrottlingState {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    };
    typedef BOOL(WINAPI* SetProcessInformation_t)(HANDLE, int, LPVOID, DWORD);
    const int processPowerThrottling = 4;   // PROCESS_INFORMATION_CLASS::ProcessPowerThrottling
    const ULONG executionSpeed = 0x1;       // PROCESS_POWER_THROTTLING_EXECUTION_SPEED

    HMODULE hKernel = GetModuleHandleW(L"kernel32.dll"); // already loaded: no disk access
    if (!hKernel) return;
    const SetProcessInformation_t setInformation = reinterpret_cast<SetProcessInformation_t>(
        reinterpret_cast<void*>(GetProcAddress(hKernel, "SetProcessInformation")));
    if (!setInformation) return;

    PowerThrottlingState state = { 1, executionSpeed, executionSpeed };
    if (setInformation(GetCurrentProcess(), processPowerThrottling, &state, sizeof(state))) {
        Log("efficiency mode enabled");
    }
}

// ---------------------------------------------------------------------------
// Config file
// ---------------------------------------------------------------------------

// Reads and parses the config into `out`. Returns false, leaving `out`
// untouched, when the file cannot be used at all (missing, empty, too large,
// unreadable, wrong encoding). *notFound tells "missing" apart from the rest.
static bool LoadConfigFile(const wchar_t* path, fan::CurveTables& out, fan::ChargeLimits& chargeLimits, bool* notFound) {
    if (notFound) *notFound = false;

    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            if (notFound) *notFound = true;
            Log("config: file not found");
        }
        else {
            Log("config: cannot open the file (error %lu)", err);
        }
        return false;
    }

    bool ok = false;
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(hFile, &size)) {
        Log("config: cannot read the file size (error %lu)", GetLastError());
    }
    else if (size.QuadPart == 0) {
        Log("config: file is empty");
    }
    else if (size.QuadPart > MAX_CONFIG_BYTES) {
        Log("config: file is larger than %lu bytes", MAX_CONFIG_BYTES);
    }
    else {
        const DWORD fileSize = static_cast<DWORD>(size.QuadPart);
        char* buffer = static_cast<char*>(HeapAlloc(GetProcessHeap(), 0, fileSize));
        if (!buffer) {
            Log("config: out of memory");
        }
        else {
            DWORD total = 0;
            bool readOk = true;
            while (total < fileSize) {
                DWORD got = 0;
                if (!ReadFile(hFile, buffer + total, fileSize - total, &got, nullptr) || got == 0) {
                    readOk = false;
                    break;
                }
                total += got;
            }

            if (!readOk) {
                Log("config: read failed (error %lu)", GetLastError());
            }
            else {
                fan::CurveTables tables;
                fan::ParseResult parsed;
                const unsigned flags = fan::BuildTablesFromConfig(buffer, static_cast<int>(total), tables, parsed);

                if (flags & fan::CFG_WRONG_ENCODING) {
                    Log("config: not a plain text file (UTF-16?). Save it as UTF-8 or ANSI");
                }
                else {
                    if (flags & fan::CFG_BAD_LINES) {
                        Log("config: %d line(s) not understood and ignored, first at line %d",
                            parsed.badLines, parsed.firstBadLine);
                    }
                    if (flags & fan::CFG_CPU_DEFAULTED) Log("config: no usable [CPU] points; using the built-in CPU curve");
                    if (flags & fan::CFG_GPU_DEFAULTED) Log("config: no usable [GPU] points; using the built-in GPU curve");
                    if (flags & fan::CFG_CPU_ADJUSTED) Log("config: [CPU] curve decreases with temperature; flattened");
                    if (flags & fan::CFG_GPU_ADJUSTED) Log("config: [GPU] curve decreases with temperature; flattened");
                    if (parsed.badChargeLimit) {
                        Log("config: a [BATTERY] line was ignored; use \"limit = N\" or \"shutdown_limit = N\" "
                            "(N from %d to %d), or \"enabled = yes\" / \"enabled = no\"",
                            fan::MIN_CHARGE_LIMIT, fan::MAX_CHARGE_LIMIT);
                    }
                    Log("config: loaded %d CPU and %d GPU point(s)", parsed.cpuCount, parsed.gpuCount);
                    out = tables;
                    chargeLimits = fan::ChargeLimitsFrom(parsed);
                    ok = true;
                }
            }
            HeapFree(GetProcessHeap(), 0, buffer);
        }
    }

    CloseHandle(hFile);
    return ok;
}

// Writes the default config, but never over an existing file.
static void WriteDefaultConfig(const wchar_t* path) {
    HANDLE hFile = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(hFile, DEFAULT_CONFIG_TEXT, sizeof(DEFAULT_CONFIG_TEXT) - 1, &written, nullptr);
    CloseHandle(hFile);
    Log("config: created a default fan_config_split.txt");
}

// The config is read exactly once, here. Editing the file later has no effect
// until the program is restarted (Fan-Control.exe /restart).
static void LoadConfigAtStartup() {
    fan::BuildDefaultTables(g_tables);

    wchar_t configPath[MAX_PATH];
    if (!BuildSiblingPath(configPath, ARRAYSIZE(configPath), CONFIG_FILE_NAME)) {
        Log("config: path too long; using the built-in curves");
        return;
    }

    bool notFound = false;
    if (!LoadConfigFile(configPath, g_tables, g_chargeLimits, &notFound)) {
        if (notFound) WriteDefaultConfig(configPath);
        Log("config: using the built-in curves");
    }
}

// ---------------------------------------------------------------------------
// WMI plumbing
// ---------------------------------------------------------------------------

static void FreeBstr(BSTR& s) {
    if (s) { SysFreeString(s); s = nullptr; }
}

template <typename T>
static void SafeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

static void WmiRelease(WmiContext& ctx) {
    SafeRelease(ctx.pCPUFanInst);
    SafeRelease(ctx.pGPUFanInst);
    SafeRelease(ctx.pModeInst);

    FreeBstr(ctx.setInstancePath);
    FreeBstr(ctx.getInstancePath);
    FreeBstr(ctx.methodSetSuperQuiet);
    FreeBstr(ctx.methodSetAutoFanStatus);
    FreeBstr(ctx.methodSetStepFanStatus);
    FreeBstr(ctx.methodSetFixedFanStatus);
    FreeBstr(ctx.methodSetFixedFanSpeed);
    FreeBstr(ctx.methodSetGPUFanDuty);
    FreeBstr(ctx.methodGetCpuTemp);
    FreeBstr(ctx.methodGetGpuTemp);
    FreeBstr(ctx.methodSetChargePolicy);
    FreeBstr(ctx.methodSetChargeStop);
    FreeBstr(ctx.methodGetChargePolicy);
    FreeBstr(ctx.methodGetChargeStop);
    FreeBstr(ctx.bstrGetClass);
    FreeBstr(ctx.bstrSetClass);

    SafeRelease(ctx.pSvc);
}

static void WmiDisconnect() {
    WmiRelease(g_wmi);
}

static BSTR GetWMIInstancePath(IWbemServices* pSvc, BSTR className) {
    wchar_t query[256];
    wsprintfW(query, L"SELECT * FROM %s", className);
    BSTR bstrQuery = SysAllocString(query);
    BSTR bstrWQL = SysAllocString(L"WQL");

    IEnumWbemClassObject* pEnum = nullptr;
    HRESULT hres = pSvc->ExecQuery(bstrWQL, bstrQuery, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &pEnum);

    SysFreeString(bstrQuery);
    SysFreeString(bstrWQL);

    BSTR path = nullptr;
    if (SUCCEEDED(hres) && pEnum) {
        IWbemClassObject* pInstance = nullptr;
        ULONG uRet = 0;
        if (pEnum->Next(WBEM_INFINITE, 1, &pInstance, &uRet) == WBEM_S_NO_ERROR && pInstance) {
            VARIANT vtPath;
            VariantInit(&vtPath);
            if (SUCCEEDED(pInstance->Get(L"__PATH", 0, &vtPath, nullptr, nullptr)) && V_VT(&vtPath) == VT_BSTR) {
                path = SysAllocString(vtPath.bstrVal);
            }
            VariantClear(&vtPath);
            pInstance->Release();
        }
        pEnum->Release();
    }
    else {
        g_lastHr = hres;
    }
    return path;
}

// Spawns an input-parameter object for one method of the Set class.
static IWbemClassObject* SpawnInParams(IWbemClassObject* pClass, BSTR methodName) {
    IWbemClassObject* pDef = nullptr;
    IWbemClassObject* pInst = nullptr;
    const HRESULT hr = pClass->GetMethod(methodName, 0, &pDef, nullptr);
    if (SUCCEEDED(hr) && pDef) {
        pDef->SpawnInstance(0, &pInst);
        pDef->Release();
    }
    else {
        g_lastHr = hr;
    }
    return pInst;
}

// Builds a complete connection to ROOT\WMI in `ctx`, with everything needed to
// call the Gigabyte ACPI methods. On failure `ctx` is left empty.
static bool WmiBuild(WmiContext& ctx) {
    IWbemLocator* pLoc = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
        reinterpret_cast<LPVOID*>(&pLoc));
    if (FAILED(hr) || !pLoc) { g_lastHr = hr; return false; }

    BSTR bstrRoot = SysAllocString(L"ROOT\\WMI");
    hr = pLoc->ConnectServer(bstrRoot, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &ctx.pSvc);
    SysFreeString(bstrRoot);
    pLoc->Release();
    if (FAILED(hr) || !ctx.pSvc) { g_lastHr = hr; ctx.pSvc = nullptr; return false; }

    (void)CoSetProxyBlanket(ctx.pSvc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
        RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);

    ctx.bstrGetClass = SysAllocString(L"GB_WMIACPI_Get");
    ctx.bstrSetClass = SysAllocString(L"GB_WMIACPI_Set");
    ctx.methodSetSuperQuiet = SysAllocString(L"SetSuperQuiet");
    ctx.methodSetAutoFanStatus = SysAllocString(L"SetAutoFanStatus");
    ctx.methodSetStepFanStatus = SysAllocString(L"SetStepFanStatus");
    ctx.methodSetFixedFanStatus = SysAllocString(L"SetFixedFanStatus");
    ctx.methodSetFixedFanSpeed = SysAllocString(L"SetFixedFanSpeed");
    ctx.methodSetGPUFanDuty = SysAllocString(L"SetGPUFanDuty");
    ctx.methodGetCpuTemp = SysAllocString(L"getCpuTemp");
    // The EC also offers getGpuTemp2. On the machine this was tuned on it
    // always reads 0, so only the first GPU sensor is used: one EC read fewer.
    ctx.methodGetGpuTemp = SysAllocString(L"getGpuTemp1");
    ctx.methodSetChargePolicy = SysAllocString(L"SetChargePolicy");
    ctx.methodSetChargeStop = SysAllocString(L"SetChargeStop");
    ctx.methodGetChargePolicy = SysAllocString(L"GetChargePolicy");
    ctx.methodGetChargeStop = SysAllocString(L"GetChargeStop");

    IWbemClassObject* pSetClass = nullptr;
    hr = ctx.pSvc->GetObject(ctx.bstrSetClass, 0, nullptr, &pSetClass, nullptr);
    if (FAILED(hr) || !pSetClass) {
        g_lastHr = hr;
        WmiRelease(ctx);
        return false;
    }

    ctx.setInstancePath = GetWMIInstancePath(ctx.pSvc, ctx.bstrSetClass);
    ctx.getInstancePath = GetWMIInstancePath(ctx.pSvc, ctx.bstrGetClass);

    ctx.pCPUFanInst = SpawnInParams(pSetClass, ctx.methodSetFixedFanSpeed);
    ctx.pGPUFanInst = SpawnInParams(pSetClass, ctx.methodSetGPUFanDuty);
    ctx.pModeInst = SpawnInParams(pSetClass, ctx.methodSetFixedFanStatus);
    pSetClass->Release();

    if (!ctx.pCPUFanInst || !ctx.pGPUFanInst || !ctx.pModeInst ||
        !ctx.setInstancePath || !ctx.getInstancePath) {
        WmiRelease(ctx);
        return false;
    }
    return true;
}

// Connects, or reconnects. The connection in use is only replaced once a new
// one has been built completely, so a failed attempt leaves whatever still
// works untouched.
static bool WmiConnect() {
    WmiContext fresh;
    if (!WmiBuild(fresh)) return false;
    WmiDisconnect();
    g_wmi = fresh;
    return true;
}

// Calls a Set method with one integer argument. True only if the call succeeded.
static bool WmiSet(BSTR methodName, IWbemClassObject* pInParams, int dataValue) {
    if (!g_wmi.pSvc || !g_wmi.setInstancePath || !methodName || !pInParams) return false;

    VARIANT var;
    VariantInit(&var);
    V_VT(&var) = VT_I4;
    V_I4(&var) = dataValue;

    HRESULT hr = pInParams->Put(L"Data", 0, &var, 0);
    if (SUCCEEDED(hr)) {
        hr = g_wmi.pSvc->ExecMethod(g_wmi.setInstancePath, methodName, 0, nullptr, pInParams, nullptr, nullptr);
    }
    VariantClear(&var);

    if (FAILED(hr)) { g_lastHr = hr; return false; }
    return true;
}

// Calls a Get method. Returns false if the WMI call itself failed.
// *hasNumber tells whether the result actually contained an integer: a call
// can succeed and still return nothing usable, which must not be mistaken
// for a reading of 0.
static bool WmiGet(BSTR methodName, int* value, bool* hasNumber) {
    *value = 0;
    *hasNumber = false;
    if (!g_wmi.pSvc || !g_wmi.getInstancePath || !methodName) return false;

    IWbemClassObject* pOutParams = nullptr;
    HRESULT hr = g_wmi.pSvc->ExecMethod(g_wmi.getInstancePath, methodName, 0, nullptr, nullptr, &pOutParams, nullptr);
    if (FAILED(hr) || !pOutParams) {
        g_lastHr = hr;
        return false;
    }

    VARIANT var, converted;
    VariantInit(&var);
    VariantInit(&converted);
    hr = pOutParams->Get(L"Data", 0, &var, nullptr, nullptr);
    // The MOF may declare the value as uint8/uint16/uint32; accept any integer
    // type, but not "no value" (VT_NULL / VT_EMPTY) or text.
    const bool isInteger = SUCCEEDED(hr) && V_VT(&var) != VT_NULL && V_VT(&var) != VT_EMPTY && V_VT(&var) != VT_BSTR;
    if (isInteger && SUCCEEDED(VariantChangeType(&converted, &var, 0, VT_I4))) {
        *value = V_I4(&converted);
        *hasNumber = true;
    }
    VariantClear(&converted);
    VariantClear(&var);
    pOutParams->Release();
    return true;
}

// ---------------------------------------------------------------------------
// Fan mode: fixed (ours) vs automatic (EC/BIOS)
// ---------------------------------------------------------------------------

// Takes fan control away from the embedded controller. The flag is set before
// the calls so that an exit after a partial switch still restores auto mode.
// Returns true if the two calls that matter (auto off, fixed on) succeeded.
static bool EnterFixedMode() {
    g_fixedModeActive = true;

    const bool quiet = WmiSet(g_wmi.methodSetSuperQuiet, g_wmi.pModeInst, 0);
    const bool autoOff = WmiSet(g_wmi.methodSetAutoFanStatus, g_wmi.pModeInst, 0);
    const bool step = WmiSet(g_wmi.methodSetStepFanStatus, g_wmi.pModeInst, 0);
    const bool fixedOn = WmiSet(g_wmi.methodSetFixedFanStatus, g_wmi.pModeInst, 1);

    if (!(quiet && autoOff && step && fixedOn)) {
        Log("wmi: switching to fixed mode reported errors (SuperQuiet=%d Auto=%d Step=%d Fixed=%d, hr=0x%08lX)",
            quiet, autoOff, step, fixedOn, static_cast<unsigned long>(g_lastHr));
    }
    return autoOff && fixedOn;
}

// Switches to fixed mode and remembers whether it worked. If it did not, the
// control cycle retries it (after 1, 2, 4 ... cycles, at most 5 minutes apart)
// until it does. `when` names the occasion for the log.
static bool TakeFanControl(const char* when) {
    if (EnterFixedMode()) {
        g_fixedModePending = false;
        g_modeRetryInterval = 1;
        Log("%s: fan control taken (fixed mode)", when);
        return true;
    }

    g_fixedModePending = true;
    g_modeRetryIn = g_modeRetryInterval;
    Log("%s: could not switch to fixed mode; retrying in %d cycle(s)", when, g_modeRetryInterval);
    g_modeRetryInterval *= 2;
    if (g_modeRetryInterval > MODE_RETRY_MAX_CYCLES) g_modeRetryInterval = MODE_RETRY_MAX_CYCLES;
    return false;
}

// Hardware protection: hands the fans back to the EC. Safe to call repeatedly;
// it only stops trying once the hand-back has actually succeeded.
static void RestoreAutoFans() {
    if (!g_fixedModeActive) return;

    const bool fixedOff = WmiSet(g_wmi.methodSetFixedFanStatus, g_wmi.pModeInst, 0);
    const bool autoOn = WmiSet(g_wmi.methodSetAutoFanStatus, g_wmi.pModeInst, 1);

    if (fixedOff && autoOn) {
        g_fixedModeActive = false;
        g_fixedModePending = false;
        Log("fans returned to automatic (BIOS) control");
    }
    else {
        Log("wmi: returning fans to automatic control FAILED (Fixed=%d Auto=%d, hr=0x%08lX)",
            fixedOff, autoOn, static_cast<unsigned long>(g_lastHr));
    }
}

// Hand-back for the exit paths: if it fails over the current connection, try
// once more over a freshly built one before giving up.
static void HandBackFans() {
    RestoreAutoFans();
    if (g_fixedModeActive && WmiConnect()) RestoreAutoFans();
}

// ---------------------------------------------------------------------------
// Battery charge limit
// ---------------------------------------------------------------------------

// Asks for the limit that applies now to be sent on the next control cycle. Does
// nothing if the config has no limit: the battery settings are then never touched.
static void RequestChargeLimit() {
    fan::RequestCharge(g_charge, fan::ChargeLimitFor(g_chargeLimits, g_chargeAway));
}

// Logs the limit the laptop holds before we set ours. After a shutdown this
// shows whether shutdown_limit arrived; nothing is logged to disk at shutdown.
static void LogStoredChargeLimit() {
    if (g_chargeLimits.running == fan::NO_CHARGE_LIMIT && g_chargeLimits.away == fan::NO_CHARGE_LIMIT) return;

    int policy = 0, stop = 0;
    bool policyOk = false, stopOk = false;
    if (!WmiGet(g_wmi.methodGetChargePolicy, &policy, &policyOk) || !policyOk) return;
    if (fan::ChargeLimitMatches(fan::MAX_CHARGE_LIMIT, policy, 0)) {
        Log("battery: no charge limit was set before start-up");
    }
    else if (WmiGet(g_wmi.methodGetChargeStop, &stop, &stopOk) && stopOk) {
        Log("battery: the charge limit before start-up was %d %%", stop);
    }
}

// Sends the limit if it is due and reads it back. The policy goes first: the
// stop level only counts while the policy is "custom". A failure is retried
// (see ChargeSchedule); it does not count towards a WMI reconnect.
static void ApplyChargeLimitIfDue() {
    if (!fan::ChargeAttemptDue(g_charge)) return;

    const int limit = fan::ChargeLimitFor(g_chargeLimits, g_chargeAway);
    const int policy = fan::ChargePolicyFor(limit);
    bool sent = WmiSet(g_wmi.methodSetChargePolicy, g_wmi.pModeInst, policy);
    if (sent && policy == fan::CHARGE_POLICY_CUSTOM) {
        sent = WmiSet(g_wmi.methodSetChargeStop, g_wmi.pModeInst, limit);
    }

    int readPolicy = -1, readStop = -1;
    bool policyOk = false, stopOk = false;
    if (sent) {
        policyOk = WmiGet(g_wmi.methodGetChargePolicy, &readPolicy, &policyOk) && policyOk;
        stopOk = WmiGet(g_wmi.methodGetChargeStop, &readStop, &stopOk) && stopOk;
        const bool stopNeeded = (policy == fan::CHARGE_POLICY_CUSTOM);
        if (policyOk && (stopOk || !stopNeeded) && fan::ChargeLimitMatches(limit, readPolicy, readStop)) {
            fan::ChargeAttemptDone(g_charge, true);
            if (stopNeeded) Log("battery: laptop accepted a charge limit of %d %%", limit);
            else Log("battery: standard charging (no limit)");
            return;
        }
    }

    // Logged twice at most: the first failure and the switch to slow retries.
    const int failuresBefore = g_charge.failures;
    fan::ChargeAttemptDone(g_charge, false);
    const bool slowNow = (g_charge.failures == fan::CHARGE_FAST_ATTEMPTS);
    if (failuresBefore == 0 || (slowNow && failuresBefore < g_charge.failures)) {
        const char* const next = slowNow ? "retrying every 5 minutes" : "retrying";
        if (!sent) {
            Log("battery: setting the charge limit to %d %% failed (hr=0x%08lX); %s",
                limit, static_cast<unsigned long>(g_lastHr), next);
        }
        else {
            Log("battery: charge limit %d %% not confirmed (read back policy %d, stop %d; -1 = unreadable); %s",
                limit, policyOk ? readPolicy : -1, stopOk ? readStop : -1, next);
        }
    }
}

// Switches to shutdown_limit (if there is one) right now: Windows gives us only
// a couple of seconds before it sleeps or ends the process, so there is no next
// control cycle to rely on. The laptop keeps the value while it is off. The last
// try goes over a new WMI connection, in case the current one has died.
static void ApplyAwayChargeLimit() {
    if (g_chargeLimits.away == fan::NO_CHARGE_LIMIT) return;

    g_chargeAway = true;
    RequestChargeLimit();
    for (int attempt = 0; attempt < 3 && g_charge.pending; attempt++) {
        if (attempt == 1) Sleep(100);
        if (attempt == 2 && !WmiConnect()) break;
        g_charge.waitCycles = 0;
        ApplyChargeLimitIfDue();
    }
    if (g_charge.pending) Log("battery: shutdown_limit could NOT be set (%d %%)", g_chargeLimits.away);
}

// ---------------------------------------------------------------------------
// Control cycle
// ---------------------------------------------------------------------------

// Sends one fan's new speed. The applied value is only recorded when the write
// succeeded, so a failed write is asked for again on the next cycle.
// Returns 0 if there was nothing to write, 1 if written, -1 if the write failed.
static int WriteFan(fan::FanState& state, int percent, BSTR methodName, IWbemClassObject* pInParams,
    int& failCount, const char* name) {
    if (percent < 0) return 0;

    if (WmiSet(methodName, pInParams, fan::PercentToSpeed(percent))) {
        fan::CommitFanPercent(state, percent);
        if (failCount > 0) Log("%s fan: speed writes working again after %d failure(s)", name, failCount);
        failCount = 0;
        return 1;
    }

    if (failCount == 0) {
        Log("%s fan: speed write failed (hr=0x%08lX); retrying every cycle", name, static_cast<unsigned long>(g_lastHr));
    }
    if (failCount < 1000000) failCount++;
    return -1;
}

// Reads one temperature sensor for the controller.
static fan::SensorInput ReadSensor(BSTR methodName, bool* callFailed) {
    int raw = 0;
    bool hasNumber = false;
    const bool callOk = WmiGet(methodName, &raw, &hasNumber);
    if (!callOk) *callFailed = true;
    return fan::MakeSensorInput(callOk, hasNumber, raw);
}

static void TryWmiReconnect() {
    Log("wmi: calls have been failing (hr=0x%08lX); reconnecting", static_cast<unsigned long>(g_lastHr));
    if (WmiConnect()) {
        Log("wmi: reconnected");
        TakeFanControl("reconnect");
        fan::RequestRefresh(g_ctl);
        RequestChargeLimit();
    }
    else {
        Log("wmi: reconnect failed (hr=0x%08lX); keeping the existing connection and retrying later",
            static_cast<unsigned long>(g_lastHr));
    }
}

static void ControlCycle() {
    if (g_reapplyRequested) {
        // Resume from sleep: the EC may have dropped our mode and speeds, and
        // what we knew about the temperatures is stale.
        g_reapplyRequested = false;
        TakeFanControl("resume");
        fan::RequestRefresh(g_ctl);
        RequestChargeLimit();
    }
    else if (g_fixedModePending && --g_modeRetryIn <= 0) {
        if (TakeFanControl("retry")) fan::RequestRefresh(g_ctl);
    }

    // One sensor per cycle (CPU on even cycles, GPU on odd ones), except where
    // the controller asks for more; see fan_logic.h.
    const fan::ReadPlan plan = fan::PlanCycle(g_ctl);
    bool wmiError = false;      // a CPU read or a fan write failed at the WMI level
    bool gpuCallFailed = false; // deliberately not counted, see below

    fan::SensorInput cpu = { false, 0 }, gpu = { false, 0 };
    if (plan.readCpu) cpu = ReadSensor(g_wmi.methodGetCpuTemp, &wmiError);
    // GPU: the EC's own sensor (getGpuTemp1); the graphics driver is never
    // queried. Its failures do not count towards a reconnect: on a machine
    // without that method a reconnect would not help.
    if (plan.readGpu) gpu = ReadSensor(g_wmi.methodGetGpuTemp, &gpuCallFailed);
    (void)gpuCallFailed;

    const fan::FanOrders orders = fan::RunCycle(g_ctl, g_tables, plan, cpu, gpu);

    // --- Log sensor state changes once
    const bool cpuFailSafe = (g_ctl.cpuTemp < 0);
    if (cpuFailSafe != g_cpuFailSafe) {
        g_cpuFailSafe = cpuFailSafe;
        if (cpuFailSafe) Log("CPU temperature unreadable; fail-safe: ramping to 100 %%");
        else Log("CPU temperature readable again (%d C)", g_ctl.cpuTemp);
    }
    if (g_ctl.gpuFollowsCpu != g_gpuFollowsCpu) {
        g_gpuFollowsCpu = g_ctl.gpuFollowsCpu;
        if (g_gpuFollowsCpu) Log("GPU temperature unreadable (or 0); GPU fan follows the CPU temperature");
        else Log("GPU temperature readable again (%d C)", g_ctl.gpuSensorTemp);
    }

    // --- Fans
    const int cpuWrite = WriteFan(g_ctl.cpuFan, orders.cpuPercent, g_wmi.methodSetFixedFanSpeed,
        g_wmi.pCPUFanInst, g_cpuWriteFails, "CPU");
    const int gpuWrite = WriteFan(g_ctl.gpuFan, orders.gpuPercent, g_wmi.methodSetGPUFanDuty,
        g_wmi.pGPUFanInst, g_gpuWriteFails, "GPU");
    if (cpuWrite < 0 || gpuWrite < 0) wmiError = true;

    // --- Persistent WMI trouble: try a fresh connection. The first attempt is
    // after 30 s; the wait then doubles, up to 5 minutes.
    if (!wmiError) {
        g_wmiFailStreak = 0;
        g_nextReconnectAt = WMI_RECONNECT_AFTER_CYCLES;
        g_reconnectInterval = WMI_RECONNECT_AFTER_CYCLES;
    }
    else {
        if (g_wmiFailStreak < 1000000) g_wmiFailStreak++;
        if (g_wmiFailStreak >= g_nextReconnectAt) {
            TryWmiReconnect();
            g_reconnectInterval *= 2;
            if (g_reconnectInterval > WMI_RECONNECT_MAX_CYCLES) g_reconnectInterval = WMI_RECONNECT_MAX_CYCLES;
            g_nextReconnectAt = g_wmiFailStreak + g_reconnectInterval;
        }
    }

    ApplyChargeLimitIfDue(); // after the fans, which always come first

    g_status.cpuTemp = g_ctl.cpuTemp;
    g_status.cpuPercent = g_ctl.cpuFan.appliedPercent;
    g_status.gpuTemp = g_ctl.gpuSensorTemp;
    g_status.gpuPercent = g_ctl.gpuFan.appliedPercent;
    g_status.gpuFollowsCpu = g_ctl.gpuFollowsCpu ? 1 : 0;
    PublishStatus();
}

// ---------------------------------------------------------------------------
// Hidden window: session, power and close events
// ---------------------------------------------------------------------------
static LRESULT CALLBACK WindowProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_POWERBROADCAST:
        if (wParam == PBT_APMSUSPEND) {
            // Going to sleep or hibernating; we are frozen soon after this returns.
            Log("going to sleep");
            ApplyAwayChargeLimit();
        }
        else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
            // The EC may have dropped our settings while asleep. The main loop
            // re-enters fixed mode, rewrites both speeds and sets the normal
            // charge limit again.
            g_chargeAway = false;
            g_reapplyRequested = true;
        }
        return TRUE;

    case WM_QUERYENDSESSION:
        // Only a question: the shutdown may still be cancelled, so keep control.
        return TRUE;

    case WM_ENDSESSION:
        if (wParam) {
            // The session really is ending; we may be killed right after this returns.
            Log("session ending");
            HandBackFans(); // first: the fans matter more than the battery
            // Not when only this program is being closed (by an installer):
            // the laptop stays on then.
            if (!(lParam & ENDSESSION_CLOSEAPP) || GetSystemMetrics(SM_SHUTTINGDOWN)) ApplyAwayChargeLimit();
            g_bRunning = false;
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY:
        HandBackFans();
        g_bRunning = false;
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hWnd, uMsg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Command line: /stop and /status talk to the running instance
// ---------------------------------------------------------------------------
static bool IsCommand(const char* cmdLine, const char* name) {
    if (!cmdLine) return false;
    while (*cmdLine == ' ' || *cmdLine == '\t' || *cmdLine == '"') cmdLine++;
    if (*cmdLine != '/' && *cmdLine != '-') return false;
    while (*cmdLine == '/' || *cmdLine == '-') cmdLine++;

    char word[16];
    int n = 0;
    while (cmdLine[n] && cmdLine[n] != ' ' && cmdLine[n] != '\t' && cmdLine[n] != '"' && n < 15) {
        word[n] = cmdLine[n];
        n++;
    }
    word[n] = '\0';
    return lstrcmpiA(word, name) == 0;
}

// Asks the running instance to exit cleanly (which returns the fans to
// automatic control) and waits for it. Returns
//   EXIT_OK                 stopped, or nothing was running
//   EXIT_FAILED             it is still running
//   EXIT_FANS_NOT_RETURNED  it stopped, but reported that it could not hand
//                           the fans back, so they are still locked
static int StopRunningInstance() {
    HWND hWnd = FindWindowW(WINDOW_CLASS_NAME, nullptr);
    if (!hWnd) return EXIT_OK;

    DWORD pid = 0;
    GetWindowThreadProcessId(hWnd, &pid);
    HANDLE hProcess = pid ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;

    PostMessageW(hWnd, WM_CLOSE, 0, 0);

    if (hProcess) {
        const DWORD wait = WaitForSingleObject(hProcess, 15000);
        DWORD code = 0;
        const bool haveCode = (wait == WAIT_OBJECT_0) && GetExitCodeProcess(hProcess, &code);
        CloseHandle(hProcess);
        if (wait != WAIT_OBJECT_0) return EXIT_FAILED;
        return (haveCode && code == static_cast<DWORD>(EXIT_FANS_NOT_RETURNED)) ? EXIT_FANS_NOT_RETURNED : EXIT_OK;
    }

    for (int i = 0; i < 30; i++) {
        Sleep(500);
        if (!FindWindowW(WINDOW_CLASS_NAME, nullptr)) return EXIT_OK;
    }
    return EXIT_FAILED;
}

// Appends src to dst without overflowing it (the text is cut if it does not fit).
static void AppendText(wchar_t* dst, size_t capacity, const wchar_t* src) {
    const size_t len = static_cast<size_t>(lstrlenW(dst));
    size_t add = static_cast<size_t>(lstrlenW(src));
    if (len + 1 >= capacity) return;
    if (len + add + 1 > capacity) add = capacity - len - 1;
    CopyMemory(dst + len, src, add * sizeof(wchar_t));
    dst[len + add] = L'\0';
}

// Shows what the running instance is doing: temperatures, fan percentages and
// the most recent log lines, read from its shared status block.
static int ShowStatus() {
    wchar_t text[4096];
    text[0] = L'\0';
    const size_t cap = ARRAYSIZE(text);

    HWND hWnd = FindWindowW(WINDOW_CLASS_NAME, nullptr);

    SharedStatus snap = {};
    bool haveStatus = false;
    HANDLE hMapping = OpenFileMappingW(FILE_MAP_READ, FALSE, STATUS_MAPPING_NAME);
    if (hMapping) {
        void* view = MapViewOfFile(hMapping, FILE_MAP_READ, 0, 0, sizeof(SharedStatus));
        if (view) {
            CopyMemory(&snap, view, sizeof(snap));
            haveStatus = true;
            UnmapViewOfFile(view);
        }
        CloseHandle(hMapping);
    }

    if (!hWnd) {
        AppendText(text, cap, L"Fan-Control is not running.\n\nStart-up problems are recorded in Fan-Control.log next to the program.");
    }
    else if (!haveStatus) {
        AppendText(text, cap, L"Fan-Control is running, but its status details are not available.");
    }
    else {
        wchar_t part[128];
        AppendText(text, cap, L"Fan-Control is running.\n\nCPU:  ");
        if (snap.cpuTemp < 0) lstrcpyW(part, L"sensor unreadable (fail-safe)"); else wsprintfW(part, L"%d \x00B0" L"C", static_cast<int>(snap.cpuTemp));
        AppendText(text, cap, part);
        if (snap.cpuPercent < 0) lstrcpyW(part, L"   \x2192   fan not set yet"); else wsprintfW(part, L"   \x2192   fan %d %%", static_cast<int>(snap.cpuPercent));
        AppendText(text, cap, part);
        AppendText(text, cap, L"\nGPU:  ");
        if (snap.gpuFollowsCpu || snap.gpuTemp < 0) lstrcpyW(part, L"sensor unreadable, following the CPU temperature");
        else wsprintfW(part, L"%d \x00B0" L"C", static_cast<int>(snap.gpuTemp));
        AppendText(text, cap, part);
        if (snap.gpuPercent < 0) lstrcpyW(part, L"   \x2192   fan not set yet"); else wsprintfW(part, L"   \x2192   fan %d %%", static_cast<int>(snap.gpuPercent));
        AppendText(text, cap, part);

        // The last few log lines, oldest first. The count comes from shared
        // memory, so it is only ever used modulo the ring size.
        const ULONG total = snap.eventCount;
        const ULONG shown = total < 8 ? total : 8;
        if (shown > 0) AppendText(text, cap, L"\n\nRecent events:");
        for (ULONG k = total - shown; k != total; k++) {
            char* line = snap.events[k % static_cast<ULONG>(EVENT_SLOTS)];
            line[EVENT_CHARS - 1] = '\0';
            wchar_t wide[EVENT_CHARS + 1] = { 0 };
            MultiByteToWideChar(CP_ACP, 0, line, -1, wide, EVENT_CHARS);
            AppendText(text, cap, L"\n");
            AppendText(text, cap, wide);
        }
    }

    MessageBoxW(nullptr, text, L"Fan-Control", MB_OK | MB_ICONINFORMATION);
    return hWnd ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
int WINAPI WinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance, _In_ LPSTR lpCmdLine, _In_ int nShowCmd) {
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(nShowCmd);

    // Talking to the elevated instance's window also needs elevation.
    if (!IsElevated()) return RelaunchAsAdmin(lpCmdLine);

    if (IsCommand(lpCmdLine, "stop")) return StopRunningInstance();
    if (IsCommand(lpCmdLine, "status")) return ShowStatus();
    // /restart: stop the running instance, then carry on and become the new one
    // (this is how an edited fan curve is applied).
    if (IsCommand(lpCmdLine, "restart") && StopRunningInstance() == EXIT_FAILED) return EXIT_FAILED;

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, MUTEX_NAME);
    if (!hMutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(hMutex); return 0; }

    InitSharedStatus();
    Log("---- Fan-Control starting ----");

    LoadConfigAtStartup();

    int exitCode = EXIT_FAILED;
    bool comInitialized = false;
    HANDLE hTimer = nullptr;
    HWND hWnd = nullptr;

    do {
        // Hidden top-level window (no tray icon, no taskbar item). Without it we
        // could not hand the fans back at shutdown, so failing here is fatal.
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc = WindowProc;
        wc.hInstance = hInstance;
        wc.lpszClassName = WINDOW_CLASS_NAME;
        if (!RegisterClassExW(&wc)) {
            Log("fatal: RegisterClassEx failed (error %lu)", GetLastError());
            break;
        }
        hWnd = CreateWindowExW(0, WINDOW_CLASS_NAME, L"Aorus Fan Control", 0, 0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
        if (!hWnd) {
            Log("fatal: CreateWindowEx failed (error %lu)", GetLastError());
            break;
        }

        // Be asked last at shutdown (the default level is 0x280, higher goes
        // first). If another program makes the user cancel it, we have then not
        // yet given up the fans, switched to shutdown_limit and been closed.
        SetProcessShutdownParameters(0x100, 0);

        hTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!hTimer) {
            Log("fatal: CreateWaitableTimerEx failed (error %lu)", GetLastError());
            break;
        }

        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) {
            Log("fatal: CoInitializeEx failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
            break;
        }
        comInitialized = true;
        (void)CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT,
            RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE, nullptr);

        if (!WmiConnect()) {
            Log("fatal: the Gigabyte WMI classes (GB_WMIACPI_Get/Set) are not available (hr=0x%08lX). "
                "Either this machine is not supported, or acpimof.dll was just installed and Windows "
                "needs a restart.", static_cast<unsigned long>(g_lastHr));
            break;
        }

        // Right after logon the EC can take a moment to answer. Give it up to
        // 3 seconds for a first believable CPU reading, so start-up does not
        // trip the sensor fail-safe (100 %) for no reason.
        for (int attempt = 0; attempt < 10; attempt++) {
            int probe = 0;
            bool hasNumber = false;
            if (WmiGet(g_wmi.methodGetCpuTemp, &probe, &hasNumber) && hasNumber && probe > 0) break;
            Sleep(300);
        }

        // Take control (retried by the control cycle if it does not work at
        // once). The first cycle starts both fans at the low end of their
        // curves; later cycles ramp them to where the temperatures say.
        TakeFanControl("start-up");
        LogStoredChargeLimit();
        RequestChargeLimit();
        ControlCycle();

        LARGE_INTEGER dueTime = {};
        dueTime.QuadPart = -static_cast<LONGLONG>(POLL_INTERVAL_MS) * 10000LL;
        if (!SetWaitableTimerEx(hTimer, &dueTime, POLL_INTERVAL_MS, nullptr, nullptr, nullptr, TIMER_TOLERANCE_MS)) {
            Log("fatal: SetWaitableTimerEx failed (error %lu)", GetLastError());
            break;
        }

        Log("running: CPU %d C -> %d %%, GPU %d C -> %d %%",
            g_ctl.cpuTemp, g_ctl.cpuFan.appliedPercent, g_ctl.gpuTemp, g_ctl.gpuFan.appliedPercent);

        // Start-up is complete: write the log once. From here on the program
        // does not read from or write to the disk.
        FinishStartup();
        EnableEfficiencyMode();

        // Event-driven loop: wakes on the 2-second timer or on window messages.
        exitCode = EXIT_OK;
        while (g_bRunning) {
            const DWORD waitResult = MsgWaitForMultipleObjectsEx(1, &hTimer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

            if (waitResult == WAIT_OBJECT_0) {
                ControlCycle();
            }
            else if (waitResult == WAIT_OBJECT_0 + 1) {
                MSG msg;
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) {
                        g_bRunning = false;
                        break;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                // After a resume, don't wait for the next tick.
                if (g_bRunning && g_reapplyRequested) ControlCycle();
            }
            else {
                Log("fatal: wait failed (result %lu, error %lu)", waitResult, GetLastError());
                exitCode = EXIT_FAILED;
                break;
            }
        }
    } while (false);

    // Orderly exit: give the fans back before releasing anything. If that is
    // not possible, say so through the exit code: "/stop" and the install and
    // uninstall scripts use it to warn that the fans are still locked.
    HandBackFans();
    if (hWnd && IsWindow(hWnd)) DestroyWindow(hWnd);
    if (g_fixedModeActive) exitCode = EXIT_FANS_NOT_RETURNED;
    WmiDisconnect();
    if (comInitialized) CoUninitialize();
    if (hTimer) CloseHandle(hTimer);
    Log("---- Fan-Control exiting (code %d) ----", exitCode);
    FinishStartup(); // only writes if start-up itself failed; otherwise already done
    CloseHandle(hMutex);

    return exitCode;
}
