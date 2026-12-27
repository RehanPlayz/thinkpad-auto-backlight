#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <wtsapi32.h>
#include <tlhelp32.h>
#include <shellapi.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "wtsapi32.lib")
#endif

#define SERVICE_NAMEW L"ThinkPadBacklightSvc"
#define PM_DRIVER_PATH L"\\\\.\\IBMPmDrv"
#define MAX_LOG_BYTES (65536UL)
#define MAX_CONFIG_BYTES (16384UL)

/* Lenovo PM driver IOCTLs: CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, fn, METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) */
#define IOCTL_MLCG 0x00222680u
#define IOCTL_MLCS 0x00222684u
#define IOCTL_KBAG 0x00222660u
#define IOCTL_KBAS 0x00222664u

#ifndef WTS_SESSIONSTATE_LOCK
#define WTS_SESSIONSTATE_LOCK 0
#endif
#ifndef WTS_SESSIONSTATE_UNLOCK
#define WTS_SESSIONSTATE_UNLOCK 1
#endif
#ifndef WTS_SESSIONSTATE_UNKNOWN
#define WTS_SESSIONSTATE_UNKNOWN (-1)
#endif
#ifndef PBT_APMRESUMECRITICAL
#define PBT_APMRESUMECRITICAL 0x0006
#endif
#ifndef SERVICE_ACCEPT_TIMECHANGE
#define SERVICE_ACCEPT_TIMECHANGE 0x00000200
#endif
#ifndef SERVICE_CONTROL_TIMECHANGE
#define SERVICE_CONTROL_TIMECHANGE 0x00000010
#endif

_Static_assert(sizeof(WTSINFOEXW) == 232, "Unexpected WTSINFOEXW layout");

/* GUID_ACDC_POWER_SOURCE = {5d3e9a59-e9d5-4b00-a6bd-ff34ff516548} */
static const GUID kGuidAcdcPowerSource = {
    0x5d3e9a59u, 0xe9d5u, 0x4b00u, {0xa6u, 0xbdu, 0xffu, 0x34u, 0xffu, 0x51u, 0x65u, 0x48u}
};

/* GUID_CONSOLE_DISPLAY_STATE = {6fe69556-704a-47a0-8f24-c28d936fda47} */
static const GUID kGuidConsoleDisplayState = {
    0x6fe69556u, 0x704au, 0x47a0u, {0x8fu, 0x24u, 0xc2u, 0x8du, 0x93u, 0x6fu, 0xdau, 0x47u}
};

/* GUID_LIDSWITCH_STATE_CHANGE = {ba3e0f4d-b817-4094-a2d1-d56379e6a0f3} */
static const GUID kGuidLidSwitchStateChange = {
    0xba3e0f4du, 0xb817u, 0x4094u, {0xa2u, 0xd1u, 0xd5u, 0x63u, 0x79u, 0xe6u, 0xa0u, 0xf3u}
};

typedef struct {
    bool ok;
    bool is_mlcg;
    uint32_t raw;
    uint32_t present;
    uint32_t enabled;
    int current_level;
    int max_level;
    uint32_t thinklight;
    uint32_t cyclemode;
} kbd_hw_state_t;

typedef struct {
    DWORD session_id;
    bool has_console;
    bool is_unlocked;
    int session_state;
    DWORD session_flags;
    LONGLONG logon_time;
    wchar_t user_name[64];
} console_session_t;

typedef struct {
    int ac_level;
    int battery_level;
    bool off_on_lock;
    bool off_on_display_off;
    bool off_on_shutdown;
    bool respect_manual_override;
    bool logging;
    bool schedule_enabled;
    int active_start_min;
    int active_end_min;
    bool file_loaded;
    int invalid_lines;
} service_config_t;

static SERVICE_STATUS_HANDLE g_svcStatusHandle = NULL;
static SERVICE_STATUS g_svcStatus;
static HPOWERNOTIFY g_powerNotifyAcDc = NULL;
static HPOWERNOTIFY g_powerNotifyDisplay = NULL;
static HPOWERNOTIFY g_powerNotifyLid = NULL;

static HANDLE g_stopEvent = NULL;
static HANDLE g_wakeEvent = NULL;
static HANDLE g_workerThread = NULL;

static CRITICAL_SECTION g_stateCs;
static CRITICAL_SECTION g_logCs;
static CRITICAL_SECTION g_hwCs;
static CRITICAL_SECTION g_statusCs;
static bool g_csInitialized = false;
static bool g_reportedStopped = false;

static volatile LONG g_stopping = 0;
static volatile LONG g_turnOffOnExit = 0;
static volatile LONG g_loggingEnabled = 1;
static volatile LONG g_offOnDisplayOff = 1;
static volatile LONG g_offOnShutdown = 1;
static volatile LONG g_inSuspendFlag = 0;

/* Shared state protected by g_stateCs */
static int g_acFromNotification = -1; /* -1 = unset/refresh, 1 = AC, 0 = Battery */
static int g_displayOn = 1;           /* 1 = On/Dim, 0 = Off */
static int g_lidOpen = 1;             /* 1 = Open, 0 = Closed */
static uint64_t g_epochGen = 1;
static int g_checkHotkeyClient = 1;
static int g_pendingLogonUnlock = 0;
static int g_explicitLockSeen = 0;
static int g_reloadConfig = 1;
static int g_refreshPowerSettings = 0;
static ULONGLONG g_lastResumeTick = 0;
static ULONGLONG g_lastEdgeSyncTick = 0;
static uint64_t g_edgeInvalidateGen = 0;
static int g_inSuspend = 0;
static ULONGLONG g_suspendTick = 0;
static ULONGLONG g_suspendUnbiasedMs = 0;

static wchar_t g_logPath[MAX_PATH];
static wchar_t g_oldLogPath[MAX_PATH];
static wchar_t g_configPath[MAX_PATH];

static void init_paths(void) {
    wchar_t exePath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        lstrcpynW(g_logPath, L"ThinkPadBacklightSvc.log", MAX_PATH);
        lstrcpynW(g_oldLogPath, L"ThinkPadBacklightSvc.old.log", MAX_PATH);
        lstrcpynW(g_configPath, L"config.ini", MAX_PATH);
        return;
    }

    wchar_t *slash = wcsrchr(exePath, L'\\');
    if (slash) {
        *(slash + 1) = L'\0';
    } else {
        exePath[0] = L'\0';
    }

    _snwprintf(g_logPath, MAX_PATH, L"%lsThinkPadBacklightSvc.log", exePath);
    g_logPath[MAX_PATH - 1] = L'\0';
    _snwprintf(g_oldLogPath, MAX_PATH, L"%lsThinkPadBacklightSvc.old.log", exePath);
    g_oldLogPath[MAX_PATH - 1] = L'\0';
    _snwprintf(g_configPath, MAX_PATH, L"%lsconfig.ini", exePath);
    g_configPath[MAX_PATH - 1] = L'\0';
}

static char *trim_ascii(char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    return s;
}

static void strip_inline_comment(char *s) {
    bool in_single = false;
    bool in_double = false;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] == '"' && !in_single) {
            in_double = !in_double;
        } else if (s[i] == '\'' && !in_double) {
            in_single = !in_single;
        } else if (!in_single && !in_double && (s[i] == '#' || s[i] == ';')) {
            s[i] = '\0';
            break;
        }
    }
}

static char *strip_quotes(char *s) {
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        s[len - 1] = '\0';
        return s + 1;
    }
    return s;
}

static bool parse_level_value(const char *val, int *out_level) {
    if (_stricmp(val, "0") == 0 || _stricmp(val, "off") == 0) {
        *out_level = 0;
        return true;
    }
    if (_stricmp(val, "1") == 0 || _stricmp(val, "low") == 0) {
        *out_level = 1;
        return true;
    }
    if (_stricmp(val, "2") == 0 || _stricmp(val, "high") == 0) {
        *out_level = 2;
        return true;
    }
    return false;
}

static bool parse_bool_value(const char *val, bool *out_bool) {
    if (_stricmp(val, "true") == 0 || _stricmp(val, "1") == 0 ||
        _stricmp(val, "yes") == 0 || _stricmp(val, "on") == 0) {
        *out_bool = true;
        return true;
    }
    if (_stricmp(val, "false") == 0 || _stricmp(val, "0") == 0 ||
        _stricmp(val, "no") == 0 || _stricmp(val, "off") == 0) {
        *out_bool = false;
        return true;
    }
    return false;
}

static bool parse_hhmm(const char **p, int *out_min) {
    const char *s = *p;
    if (s[0] < '0' || s[0] > '9') {
        return false;
    }
    int h = s[0] - '0';
    s++;
    if (s[0] >= '0' && s[0] <= '9') {
        h = h * 10 + (s[0] - '0');
        s++;
    }
    if (*s != ':') {
        return false;
    }
    s++;
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9') {
        return false;
    }
    int m = (s[0] - '0') * 10 + (s[1] - '0');
    s += 2;

    if (h == 24 && m == 0) {
        *out_min = 0;
        *p = s;
        return true;
    }
    if (h > 23 || m > 59) {
        return false;
    }
    *out_min = h * 60 + m;
    *p = s;
    return true;
}

static bool parse_active_hours_value(const char *val, bool *out_enabled, int *out_start_min, int *out_end_min) {
    if (val[0] == '\0' ||
        _stricmp(val, "always") == 0 ||
        _stricmp(val, "all") == 0 ||
        _stricmp(val, "24h") == 0 ||
        _stricmp(val, "none") == 0 ||
        _stricmp(val, "disabled") == 0) {
        *out_enabled = false;
        *out_start_min = 0;
        *out_end_min = 0;
        return true;
    }

    const char *p = val;
    int start_min = 0;
    int end_min = 0;
    if (!parse_hhmm(&p, &start_min)) {
        return false;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != '-') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (!parse_hhmm(&p, &end_min)) {
        return false;
    }
    if (*p != '\0') {
        return false;
    }

    if (start_min == end_min) {
        *out_enabled = false;
        *out_start_min = 0;
        *out_end_min = 0;
    } else {
        *out_enabled = true;
        *out_start_min = start_min;
        *out_end_min = end_min;
    }
    return true;
}

static void format_active_hours(const service_config_t *cfg, char *buf, size_t buf_size) {
    if (!cfg->schedule_enabled) {
        snprintf(buf, buf_size, "always");
    } else {
        snprintf(buf, buf_size, "%02d:%02d-%02d:%02d",
                 cfg->active_start_min / 60, cfg->active_start_min % 60,
                 cfg->active_end_min / 60, cfg->active_end_min % 60);
    }
    if (buf_size > 0) {
        buf[buf_size - 1] = '\0';
    }
}

static const char *level_label(int level) {
    switch (level) {
        case 0: return "0 (Off)";
        case 1: return "1 (Low)";
        case 2: return "2 (High)";
        default: return "Unknown";
    }
}

static void init_default_config(service_config_t *cfg) {
    cfg->ac_level = 2;
    cfg->battery_level = 0;
    cfg->off_on_lock = false;
    cfg->off_on_display_off = true;
    cfg->off_on_shutdown = true;
    cfg->respect_manual_override = true;
    cfg->logging = true;
    cfg->schedule_enabled = false;
    cfg->active_start_min = 0;
    cfg->active_end_min = 0;
    cfg->file_loaded = false;
    cfg->invalid_lines = 0;
}

static void load_config(service_config_t *cfg) {
    init_default_config(cfg);

    HANDLE hFile = CreateFileW(g_configPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        return;
    }

    BYTE raw[MAX_CONFIG_BYTES + 2];
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, raw, MAX_CONFIG_BYTES, &bytesRead, NULL);
    CloseHandle(hFile);
    if (!ok) {
        return;
    }
    raw[bytesRead] = 0;
    raw[bytesRead + 1] = 0;

    cfg->file_loaded = true;

    char utf8[MAX_CONFIG_BYTES * 2 + 1];
    const char *text = NULL;
    if (bytesRead >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        int wcharCount = (int)((bytesRead - 2) / 2);
        const wchar_t *wptr = (const wchar_t *)(raw + 2);
        int conv = WideCharToMultiByte(CP_UTF8, 0, wptr, wcharCount, utf8, sizeof(utf8) - 1, NULL, NULL);
        utf8[(conv > 0) ? conv : 0] = '\0';
        text = utf8;
    } else if (bytesRead >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        text = (const char *)(raw + 3);
    } else {
        text = (const char *)raw;
    }

    char copy[MAX_CONFIG_BYTES * 2 + 1];
    strncpy(copy, text, sizeof(copy) - 1);
    copy[sizeof(copy) - 1] = '\0';

    char *cursor = copy;
    while (*cursor != '\0') {
        char *eol = strchr(cursor, '\n');
        if (eol) {
            *eol = '\0';
        }

        strip_inline_comment(cursor);
        char *line = trim_ascii(cursor);

        if (line[0] != '\0' && line[0] != '[') {
            char *eq = strchr(line, '=');
            if (!eq) {
                cfg->invalid_lines++;
            } else {
                *eq = '\0';
                char *key = trim_ascii(line);
                char *val = strip_quotes(trim_ascii(eq + 1));

                if (_stricmp(key, "ac_level") == 0) {
                    int lvl = cfg->ac_level;
                    if (parse_level_value(val, &lvl)) cfg->ac_level = lvl;
                    else cfg->invalid_lines++;
                } else if (_stricmp(key, "battery_level") == 0) {
                    int lvl = cfg->battery_level;
                    if (parse_level_value(val, &lvl)) cfg->battery_level = lvl;
                    else cfg->invalid_lines++;
                } else if (_stricmp(key, "off_on_lock") == 0) {
                    bool b = cfg->off_on_lock;
                    if (parse_bool_value(val, &b)) cfg->off_on_lock = b;
                    else cfg->invalid_lines++;
                } else if (_stricmp(key, "off_on_display_off") == 0) {
                    bool b = cfg->off_on_display_off;
                    if (parse_bool_value(val, &b)) cfg->off_on_display_off = b;
                    else cfg->invalid_lines++;
                } else if (_stricmp(key, "off_on_shutdown") == 0) {
                    bool b = cfg->off_on_shutdown;
                    if (parse_bool_value(val, &b)) cfg->off_on_shutdown = b;
                    else cfg->invalid_lines++;
                } else if (_stricmp(key, "respect_manual_override") == 0) {
                    bool b = cfg->respect_manual_override;
                    if (parse_bool_value(val, &b)) cfg->respect_manual_override = b;
                    else cfg->invalid_lines++;
                } else if (_stricmp(key, "logging") == 0) {
                    bool b = cfg->logging;
                    if (parse_bool_value(val, &b)) cfg->logging = b;
                    else cfg->invalid_lines++;
                } else if (_stricmp(key, "active_hours") == 0) {
                    bool en = cfg->schedule_enabled;
                    int s_min = cfg->active_start_min;
                    int e_min = cfg->active_end_min;
                    if (parse_active_hours_value(val, &en, &s_min, &e_min)) {
                        cfg->schedule_enabled = en;
                        cfg->active_start_min = s_min;
                        cfg->active_end_min = e_min;
                    } else {
                        cfg->invalid_lines++;
                    }
                } else {
                    cfg->invalid_lines++;
                }
            }
        }

        if (!eol) {
            break;
        }
        cursor = eol + 1;
    }
}

static void write_log(const char *level, const char *fmt, ...) {
    if (!g_csInitialized || InterlockedCompareExchange(&g_loggingEnabled, 1, 1) == 0) {
        return;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);

    char msg[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    msg[sizeof(msg) - 1] = '\0';

    char line[896];
    int n = snprintf(line, sizeof(line),
                     "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s] %s\r\n",
                     st.wYear, st.wMonth, st.wDay,
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                     level, msg);
    if (n <= 0) {
        return;
    }
    if ((size_t)n >= sizeof(line)) {
        n = (int)(sizeof(line) - 1);
        line[n] = '\0';
    }

    EnterCriticalSection(&g_logCs);

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(g_logPath, GetFileExInfoStandard, &fad)) {
        ULARGE_INTEGER sz;
        sz.LowPart = fad.nFileSizeLow;
        sz.HighPart = fad.nFileSizeHigh;
        if (sz.QuadPart >= MAX_LOG_BYTES) {
            MoveFileExW(g_logPath, g_oldLogPath, MOVEFILE_REPLACE_EXISTING);
        }
    }

    HANDLE hFile = CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE,
                               NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hFile, line, (DWORD)n, &written, NULL);
        CloseHandle(hFile);
    }

    LeaveCriticalSection(&g_logCs);
}

static bool sleep_interruptible_ms(DWORD ms) {
    if (g_stopEvent == NULL) {
        Sleep(ms);
        return true;
    }
    return WaitForSingleObject(g_stopEvent, ms) == WAIT_TIMEOUT;
}

static HANDLE open_pm_driver(void) {
    static const DWORD accessModes[3] = {
        GENERIC_READ | GENERIC_WRITE,
        FILE_READ_DATA,
        FILE_READ_DATA
    };
    static const DWORD shareModes[3] = {
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_SHARE_READ
    };

    for (int i = 0; i < 3; i++) {
        HANDLE h = CreateFileW(PM_DRIVER_PATH, accessModes[i], shareModes[i],
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
    }
    return INVALID_HANDLE_VALUE;
}

static bool send_pm_ioctl(HANDLE hDev, DWORD code, uint32_t in_val, uint32_t *out_val) {
    DWORD bytes = 0;
    uint32_t out_buf = 0;
    if (!DeviceIoControl(hDev, code, &in_val, sizeof(in_val), &out_buf, sizeof(out_buf), &bytes, NULL)) {
        return false;
    }
    if (out_val) {
        *out_val = out_buf;
    }
    return true;
}

static bool kbd_read_hw_on_handle(HANDLE hDev, kbd_hw_state_t *out) {
    memset(out, 0, sizeof(*out));
    out->current_level = -1;

    uint32_t raw = 0;
    if (send_pm_ioctl(hDev, IOCTL_MLCG, 0u, &raw)) {
        uint32_t present = ((raw & 0x000C0000u) >> 18) & 1u;
        uint32_t enabled = ((raw & 0x00030000u) >> 16) & 1u;
        if (present == 1u && enabled == 1u) {
            out->ok = true;
            out->is_mlcg = true;
            out->raw = raw;
            out->present = present;
            out->enabled = enabled;
            out->current_level = (int)(raw & 0x0Fu);
            out->thinklight = (raw & 0xF0u) >> 4;
            out->max_level = (int)((raw & 0xF00u) >> 8);
            out->cyclemode = (raw & 0x01000000u) >> 21;
            return true;
        }
    }

    uint32_t kbag = 0;
    if (send_pm_ioctl(hDev, IOCTL_KBAG, 0u, &kbag)) {
        uint32_t exist = (kbag >> 16) & 1u;
        uint32_t sw_ctrl = (kbag >> 17) & 1u;
        if (exist == 1u && sw_ctrl == 1u) {
            out->ok = true;
            out->is_mlcg = false;
            out->raw = kbag;
            out->present = exist;
            out->enabled = sw_ctrl;
            out->current_level = (int)(kbag & 0xFFu);
            out->max_level = (int)((kbag >> 8) & 0xFFu);
            return true;
        }
    }

    return false;
}

static bool kbd_read_hw(kbd_hw_state_t *out) {
    memset(out, 0, sizeof(*out));
    out->current_level = -1;

    HANDLE hDev = open_pm_driver();
    if (hDev == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool ok = kbd_read_hw_on_handle(hDev, out);
    CloseHandle(hDev);
    return ok;
}

static bool kbd_write_hw(int target_level) {
    if (target_level < 0 || target_level > 2) {
        return false;
    }

    if (g_csInitialized) {
        EnterCriticalSection(&g_hwCs);
    }

    if (target_level > 0 && g_csInitialized &&
        (InterlockedCompareExchange(&g_stopping, 0, 0) != 0 ||
         InterlockedCompareExchange(&g_inSuspendFlag, 0, 0) != 0)) {
        LeaveCriticalSection(&g_hwCs);
        return false;
    }

    HANDLE hDev = open_pm_driver();
    if (hDev == INVALID_HANDLE_VALUE) {
        if (g_csInitialized) {
            LeaveCriticalSection(&g_hwCs);
        }
        return false;
    }

    bool ok = false;
    kbd_hw_state_t st;
    if (kbd_read_hw_on_handle(hDev, &st)) {
        if (st.max_level >= 1 && target_level > st.max_level) {
            target_level = st.max_level;
        }
        uint32_t out_buf = 0;
        if (st.is_mlcg) {
            uint32_t arg = ((uint32_t)target_level & 0x0Fu)
                         | ((st.thinklight & 0x1Fu) << 4)
                         | ((st.cyclemode & 0x1Fu) << 10);
            if (send_pm_ioctl(hDev, IOCTL_MLCS, arg, &out_buf)) {
                ok = (((out_buf & 0x80000000u) >> 31) == 0u);
            }
        } else {
            uint32_t arg = (uint32_t)target_level & 0xFFu;
            ok = send_pm_ioctl(hDev, IOCTL_KBAS, arg, &out_buf);
        }
    }

    CloseHandle(hDev);
    if (g_csInitialized) {
        LeaveCriticalSection(&g_hwCs);
    }
    return ok;
}

static bool is_optional_service_ready(const wchar_t *svc_name) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        return true;
    }

    SC_HANDLE svc = OpenServiceW(scm, svc_name, SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return true;
    }

    SERVICE_STATUS st;
    if (QueryServiceStatus(svc, &st)) {
        if (st.dwCurrentState == SERVICE_RUNNING) {
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return true;
        }
        if (st.dwCurrentState == SERVICE_START_PENDING) {
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return false;
        }
    }

    bool ready = true;
    union {
        QUERY_SERVICE_CONFIGW cfg;
        BYTE raw[4096];
    } cfgBuf;
    DWORD needed = 0;
    if (QueryServiceConfigW(svc, &cfgBuf.cfg, sizeof(cfgBuf), &needed)) {
        if (cfgBuf.cfg.dwStartType != SERVICE_AUTO_START) {
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return true;
        }
        SERVICE_DELAYED_AUTO_START_INFO delayed;
        memset(&delayed, 0, sizeof(delayed));
        DWORD delayed_needed = 0;
        if (QueryServiceConfig2W(svc, SERVICE_CONFIG_DELAYED_AUTO_START_INFO,
                                 (LPBYTE)&delayed, sizeof(delayed), &delayed_needed) &&
            delayed.fDelayedAutostart) {
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return true;
        }
        ready = false;
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ready;
}

static ULONGLONG filetime_to_u64(FILETIME ft) {
    ULARGE_INTEGER ui;
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return ui.QuadPart;
}

static ULONGLONG now_filetime_u64(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return filetime_to_u64(ft);
}

static ULONGLONG now_unbiased_ms(void) {
    ULONGLONG unbiased = 0;
    if (QueryUnbiasedInterruptTime(&unbiased)) {
        return unbiased / 10000ULL;
    }
    return GetTickCount64();
}

static void wide_to_utf8(const wchar_t *src, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src || src[0] == L'\0') {
        return;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, (int)dst_cap, NULL, NULL) <= 0) {
        dst[0] = '\0';
    }
}

static bool check_process_in_session(const wchar_t *exe_name, DWORD session_id, ULONGLONG *out_age_ms) {
    if (out_age_ms) {
        *out_age_ms = 0;
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }

    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    bool found = false;

    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) == 0) {
                DWORD pid_sid = 0xFFFFFFFFu;
                if (ProcessIdToSessionId(pe.th32ProcessID, &pid_sid) && pid_sid == session_id) {
                    found = true;
                    if (out_age_ms) {
                        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                        if (hp) {
                            FILETIME ftCreate, ftExit, ftKernel, ftUser, ftNow;
                            if (GetProcessTimes(hp, &ftCreate, &ftExit, &ftKernel, &ftUser)) {
                                GetSystemTimeAsFileTime(&ftNow);
                                ULONGLONG c = filetime_to_u64(ftCreate);
                                ULONGLONG n = filetime_to_u64(ftNow);
                                *out_age_ms = (n > c) ? ((n - c) / 10000ULL) : 0ULL;
                            } else {
                                *out_age_ms = 5000ULL;
                            }
                            CloseHandle(hp);
                        } else {
                            *out_age_ms = 5000ULL;
                        }
                    }
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }

    CloseHandle(snap);
    return found;
}

static bool query_wts_string(DWORD sid, WTS_INFO_CLASS info_class, wchar_t *dst, size_t dst_chars) {
    LPWSTR buf = NULL;
    DWORD bytes = 0;
    dst[0] = L'\0';
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, info_class, &buf, &bytes) || !buf) {
        return false;
    }
    lstrcpynW(dst, buf, (int)dst_chars);
    WTSFreeMemory(buf);
    return true;
}

static bool query_wts_int32(DWORD sid, WTS_INFO_CLASS info_class, int *out_val) {
    LPWSTR buf = NULL;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sid, info_class, &buf, &bytes) || !buf) {
        return false;
    }
    bool ok = false;
    if (bytes >= sizeof(int)) {
        *out_val = *(const int *)buf;
        ok = true;
    }
    WTSFreeMemory(buf);
    return ok;
}

static console_session_t get_console_session_state(bool allow_wait) {
    console_session_t cs;
    memset(&cs, 0, sizeof(cs));
    cs.session_id = WTSGetActiveConsoleSessionId();
    cs.has_console = (cs.session_id != 0xFFFFFFFFu);
    cs.session_state = -1;
    cs.session_flags = WTS_SESSIONSTATE_UNKNOWN;

    if (!cs.has_console) {
        return cs;
    }

    ULONGLONG start = GetTickCount64();
    for (;;) {
        LPWSTR buf = NULL;
        DWORD bytes = 0;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, cs.session_id,
                                        WTSSessionInfoEx, &buf, &bytes) && buf) {
            LONGLONG cur_time = 0;
            if (bytes >= sizeof(WTSINFOEXW)) {
                const WTSINFOEXW *ex = (const WTSINFOEXW *)buf;
                if (ex->Level == 1u) {
                    cs.session_state = (int)ex->Data.WTSInfoExLevel1.SessionState;
                    cs.session_flags = ex->Data.WTSInfoExLevel1.SessionFlags;
                    cs.logon_time = ex->Data.WTSInfoExLevel1.LogonTime.QuadPart;
                    cur_time = ex->Data.WTSInfoExLevel1.CurrentTime.QuadPart;
                    lstrcpynW(cs.user_name, ex->Data.WTSInfoExLevel1.UserName,
                              (int)(sizeof(cs.user_name) / sizeof(cs.user_name[0])));
                }
            }
            WTSFreeMemory(buf);

            if (allow_wait && cs.session_state == WTSActive && cs.user_name[0] != L'\0') {
                bool pending_logon = false;
                bool explicit_lock = false;
                if (g_csInitialized) {
                    EnterCriticalSection(&g_stateCs);
                    pending_logon = (g_pendingLogonUnlock != 0);
                    explicit_lock = (g_explicitLockSeen != 0);
                    LeaveCriticalSection(&g_stateCs);
                }

                bool recent_logon = (!explicit_lock) && (cs.logon_time > 0) &&
                                    (cur_time >= cs.logon_time) &&
                                    ((cur_time - cs.logon_time) < 120000000LL);
                bool fresh_logon = pending_logon || recent_logon;

                ULONGLONG elapsed = GetTickCount64() - start;
                bool wait_unknown = (cs.session_flags == (DWORD)WTS_SESSIONSTATE_UNKNOWN) && (elapsed < 600ULL);
                bool wait_logon_unlock = (cs.session_flags == (DWORD)WTS_SESSIONSTATE_LOCK) &&
                                         fresh_logon && !explicit_lock && (elapsed < 10000ULL);

                if (wait_unknown || wait_logon_unlock) {
                    if (!sleep_interruptible_ms(150)) {
                        break;
                    }
                    continue;
                }
            }

            if (allow_wait && g_csInitialized && cs.user_name[0] != L'\0') {
                EnterCriticalSection(&g_stateCs);
                g_pendingLogonUnlock = 0;
                LeaveCriticalSection(&g_stateCs);
            }

            cs.is_unlocked =
                (cs.session_state == WTSActive) &&
                (cs.user_name[0] != L'\0') &&
                (cs.session_flags == (DWORD)WTS_SESSIONSTATE_UNLOCK ||
                 (cs.session_flags == (DWORD)WTS_SESSIONSTATE_UNKNOWN &&
                  !check_process_in_session(L"LogonUI.exe", cs.session_id, NULL)));
            return cs;
        }

        /* Fallback for non-SYSTEM callers without WTSSessionInfoEx privilege */
        (void)query_wts_int32(cs.session_id, WTSConnectState, &cs.session_state);
        (void)query_wts_string(cs.session_id, WTSUserName, cs.user_name,
                               sizeof(cs.user_name) / sizeof(cs.user_name[0]));
        cs.is_unlocked =
            (cs.session_state == WTSActive) &&
            (cs.user_name[0] != L'\0') &&
            !check_process_in_session(L"LogonUI.exe", cs.session_id, NULL);
        return cs;
    }

    return cs;
}

static int query_ac_from_os(bool allow_wait) {
    SYSTEM_POWER_STATUS sps;
    int attempts = allow_wait ? 5 : 1;
    for (int i = 0; i < attempts; i++) {
        if (GetSystemPowerStatus(&sps)) {
            if (sps.ACLineStatus == 1) return 1;
            if (sps.ACLineStatus == 0) return 0;
        }
        if (allow_wait && i + 1 < attempts) {
            if (!sleep_interruptible_ms(50)) {
                break;
            }
        }
    }
    return -1;
}

static void refresh_power_setting_notifications(void) {
    if (!g_svcStatusHandle) {
        return;
    }
    HPOWERNOTIFY next_disp = RegisterPowerSettingNotification(
        g_svcStatusHandle, &kGuidConsoleDisplayState, DEVICE_NOTIFY_SERVICE_HANDLE);
    if (next_disp) {
        if (g_powerNotifyDisplay) {
            UnregisterPowerSettingNotification(g_powerNotifyDisplay);
        }
        g_powerNotifyDisplay = next_disp;
    }
    HPOWERNOTIFY next_lid = RegisterPowerSettingNotification(
        g_svcStatusHandle, &kGuidLidSwitchStateChange, DEVICE_NOTIFY_SERVICE_HANDLE);
    if (next_lid) {
        if (g_powerNotifyLid) {
            UnregisterPowerSettingNotification(g_powerNotifyLid);
        }
        g_powerNotifyLid = next_lid;
    }
}

static bool wait_lenovo_subsystem_ready(DWORD timeout_ms, bool *out_suspended) {
    static bool s_bootSettled = false;
    ULONGLONG start = GetTickCount64();
    kbd_hw_state_t st;
    bool waited_for_spinup = false;

    if (out_suspended) {
        *out_suspended = false;
    }

    if (g_csInitialized) {
        EnterCriticalSection(&g_stateCs);
        int in_suspend = g_inSuspend;
        ULONGLONG susp_tick = g_suspendTick;
        ULONGLONG susp_unbiased = g_suspendUnbiasedMs;
        LeaveCriticalSection(&g_stateCs);

        if (in_suspend != 0) {
            /* Measure actual S3/S4 sleep bias via monotonic GetTickCount64 vs unbiased interrupt time.
             * Immune to NTP/clock jumps and slow (>30 s) hibernate flushes, and works for short sleeps. */
            ULONGLONG tick_now = GetTickCount64();
            ULONGLONG unbiased_now = now_unbiased_ms();
            ULONGLONG wall_delta = (tick_now >= susp_tick) ? (tick_now - susp_tick) : 0ULL;
            ULONGLONG active_delta = (unbiased_now >= susp_unbiased) ? (unbiased_now - susp_unbiased) : 0ULL;
            ULONGLONG sleep_bias = (wall_delta > active_delta) ? (wall_delta - active_delta) : 0ULL;

            if (sleep_bias < 500ULL) {
                /* Still shutting down / entering suspend; avoid polling SCM or hardware. */
                if (out_suspended) {
                    *out_suspended = true;
                }
                return false;
            }

            /* Thawed from S3/S4 before SCM delivered PBT_APMRESUMEAUTOMATIC: wait briefly with fallback. */
            for (int w = 0; w < 15; w++) {
                if (!sleep_interruptible_ms(100)) {
                    return false;
                }
                EnterCriticalSection(&g_stateCs);
                in_suspend = g_inSuspend;
                LeaveCriticalSection(&g_stateCs);
                if (in_suspend == 0) {
                    break;
                }
            }
            if (in_suspend != 0) {
                EnterCriticalSection(&g_stateCs);
                if (g_inSuspend != 0 && g_suspendTick == susp_tick) {
                    g_inSuspend = 0;
                    InterlockedExchange(&g_inSuspendFlag, 0);
                    g_refreshPowerSettings = 1;
                }
                LeaveCriticalSection(&g_stateCs);
            }
        }

        EnterCriticalSection(&g_stateCs);
        bool do_refresh = (g_refreshPowerSettings != 0);
        g_refreshPowerSettings = 0;
        ULONGLONG resume_tick = g_lastResumeTick;
        LeaveCriticalSection(&g_stateCs);

        if (do_refresh) {
            refresh_power_setting_notifications();
        }

        if (resume_tick != 0) {
            ULONGLONG now = GetTickCount64();
            if (now >= resume_tick && (now - resume_tick) < 350ULL) {
                if (!sleep_interruptible_ms((DWORD)(350ULL - (now - resume_tick)))) {
                    return false;
                }
            }
        }
    }

    while (InterlockedCompareExchange(&g_stopping, 0, 0) == 0) {
        bool pm_ready = is_optional_service_ready(L"IBMPMSVC");
        bool hk_ready = is_optional_service_ready(L"TPHKLOAD");
        bool hw_ready = (kbd_read_hw(&st) && st.max_level >= 1);
        if (pm_ready && hk_ready && hw_ready) {
            bool early_boot = (!s_bootSettled && GetTickCount64() < 30000ULL);
            s_bootSettled = true;
            if (waited_for_spinup || early_boot) {
                /* Services/driver just spun up during early boot; allow brief init settle */
                if (!sleep_interruptible_ms(350)) {
                    return false;
                }
            }
            ULONGLONG elapsed = GetTickCount64() - start;
            if (elapsed >= 50ULL) {
                write_log("INFO", "Lenovo subsystem ready in %llu ms (MaxLevel=%d).", elapsed, st.max_level);
            }
            return true;
        }

        if (GetTickCount64() - start >= (ULONGLONG)timeout_ms) {
            if (hw_ready) {
                s_bootSettled = true;
                write_log("WARN", "Timed out after %lu ms waiting for optional services (IBMPMSVC=%d, TPHKLOAD=%d); hardware is ready (MaxLevel=%d), proceeding.",
                          timeout_ms, pm_ready ? 1 : 0, hk_ready ? 1 : 0, st.max_level);
                return true;
            }
            write_log("WARN", "Timed out after %lu ms waiting for Lenovo subsystem (IBMPMSVC=%d, TPHKLOAD=%d).",
                      timeout_ms, pm_ready ? 1 : 0, hk_ready ? 1 : 0);
            return false;
        }

        waited_for_spinup = true;
        if (!sleep_interruptible_ms(200)) {
            return false;
        }
    }
    return false;
}

static void wait_session_hotkey_client(DWORD session_id, DWORD timeout_ms) {
    ULONGLONG start = GetTickCount64();
    while (InterlockedCompareExchange(&g_stopping, 0, 0) == 0) {
        ULONGLONG age_ms = 0;
        if (check_process_in_session(L"shtctky.exe", session_id, &age_ms)) {
            if (age_ms < 1000ULL) {
                DWORD rem = (DWORD)(1000ULL - age_ms);
                if (rem > 1000u) rem = 1000u;
                (void)sleep_interruptible_ms(rem);
            }
            write_log("INFO", "Hotkey client shtctky.exe active in session %lu (age=%llu ms).", session_id, age_ms);
            return;
        }

        if (GetTickCount64() - start >= (ULONGLONG)timeout_ms) {
            write_log("INFO", "Hotkey client shtctky.exe not observed in session %lu within %lu ms; proceeding.",
                      session_id, timeout_ms);
            return;
        }

        if (!sleep_interruptible_ms(150)) {
            return;
        }
    }
}

static bool apply_level_verified(int target_level, bool use_edge_reset) {
    for (int attempt = 1; attempt <= 3; attempt++) {
        if (InterlockedCompareExchange(&g_stopping, 0, 0) != 0) {
            return false;
        }

        bool edge = (target_level > 0) && (use_edge_reset || attempt > 1);
        bool write_ok = false;

        if (edge) {
            bool off_ok = kbd_write_hw(0);
            if (!sleep_interruptible_ms(150)) {
                return false;
            }
            bool on_ok = kbd_write_hw(target_level);
            write_ok = (off_ok && on_ok);
        } else {
            write_ok = kbd_write_hw(target_level);
        }

        if (!sleep_interruptible_ms(60)) {
            return false;
        }

        kbd_hw_state_t verify;
        bool read_ok = kbd_read_hw(&verify);
        if (write_ok && read_ok && verify.current_level == target_level) {
            write_log("INFO", "Applied backlight level %d (EdgeReset=%d, Attempt=%d).",
                      target_level, edge ? 1 : 0, attempt);
            return true;
        }

        write_log("WARN", "Verification mismatch on attempt %d: write_ok=%d, read_ok=%d, read_level=%d, target=%d.",
                  attempt, write_ok ? 1 : 0, read_ok ? 1 : 0, verify.current_level, target_level);

        if (attempt < 3 && !sleep_interruptible_ms(200)) {
            return false;
        }
    }

    return false;
}

static bool evaluate_schedule(const service_config_t *cfg, DWORD *out_wait_ms) {
    if (!cfg->schedule_enabled) {
        if (out_wait_ms) *out_wait_ms = INFINITE;
        return true;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);
    int now_min = (int)st.wHour * 60 + (int)st.wMinute;
    bool active;
    if (cfg->active_start_min < cfg->active_end_min) {
        active = (now_min >= cfg->active_start_min && now_min < cfg->active_end_min);
    } else {
        active = (now_min >= cfg->active_start_min || now_min < cfg->active_end_min);
    }

    if (out_wait_ms) {
        int target_min = active ? cfg->active_end_min : cfg->active_start_min;
        bool computed_utc = false;
        DWORD utc_delta_ms = 0;

        /* Compute exact UTC delta across DST transitions using local calendar date */
        SYSTEMTIME target_local = st;
        if (target_min <= now_min || target_min >= 1440) {
            SYSTEMTIME noon = { st.wYear, st.wMonth, 0, st.wDay, 12, 0, 0, 0 };
            FILETIME ft_noon;
            if (SystemTimeToFileTime(&noon, &ft_noon)) {
                ULONGLONG t = filetime_to_u64(ft_noon) + 86400ULL * 10000000ULL;
                ULARGE_INTEGER ui;
                ui.QuadPart = t;
                FILETIME ft_next = { ui.LowPart, ui.HighPart };
                FileTimeToSystemTime(&ft_next, &target_local);
            }
        }
        int wrapped_min = target_min % 1440;
        target_local.wHour = (WORD)(wrapped_min / 60);
        target_local.wMinute = (WORD)(wrapped_min % 60);
        target_local.wSecond = 0;
        target_local.wMilliseconds = 0;

        SYSTEMTIME target_utc;
        FILETIME ft_target;
        if (TzSpecificLocalTimeToSystemTime(NULL, &target_local, &target_utc) &&
            SystemTimeToFileTime(&target_utc, &ft_target)) {
            ULONGLONG now_ft = now_filetime_u64();
            ULONGLONG target_ft = filetime_to_u64(ft_target);
            if (target_ft > now_ft) {
                ULONGLONG diff_ms = (target_ft - now_ft) / 10000ULL;
                if (diff_ms <= 172800000ULL) {
                    utc_delta_ms = (DWORD)diff_ms;
                    computed_utc = true;
                }
            }
        }

        if (computed_utc) {
            *out_wait_ms = utc_delta_ms + 250u;
        } else {
            uint32_t sec = (st.wSecond < 60u) ? (uint32_t)st.wSecond : 59u;
            uint32_t now_ms =
                ((uint32_t)st.wHour * 3600u + (uint32_t)st.wMinute * 60u + sec) * 1000u +
                (uint32_t)st.wMilliseconds;
            uint32_t target_ms = (uint32_t)target_min * 60000u;
            uint32_t delta_ms = (target_ms > now_ms)
                              ? (target_ms - now_ms)
                              : ((86400000u - now_ms) + target_ms);
            /* +250 ms cushion so wakeup lands cleanly past HH:MM:00.000 */
            *out_wait_ms = (DWORD)(delta_ms + 250u);
        }
    }
    return active;
}

static int compute_live_target(const service_config_t *cfg,
                               console_session_t *out_session,
                               int *out_ac,
                               int *out_disp,
                               int *out_lid,
                               bool *out_in_sched,
                               DWORD *out_sched_wait_ms) {
    int ac_notif = -1;
    int disp_on = 1;
    int lid_open = 1;
    int in_suspend = 0;

    EnterCriticalSection(&g_stateCs);
    ac_notif = g_acFromNotification;
    disp_on = g_displayOn;
    lid_open = g_lidOpen;
    in_suspend = g_inSuspend;
    LeaveCriticalSection(&g_stateCs);

    int ac_os = query_ac_from_os(true);
    int ac_online = (ac_os >= 0) ? ac_os : ((ac_notif >= 0) ? ac_notif : 0);

    console_session_t sess = get_console_session_state(cfg->off_on_lock);

    if (out_session) *out_session = sess;
    if (out_ac) *out_ac = ac_online;
    if (out_disp) *out_disp = disp_on;
    if (out_lid) *out_lid = lid_open;

    bool blocked_by_suspend = (in_suspend != 0);
    bool blocked_by_lid = (lid_open == 0);
    bool blocked_by_display = (cfg->off_on_display_off && disp_on == 0);
    bool blocked_by_lock = (cfg->off_on_lock && !sess.is_unlocked);
    bool blocked_non_sched = (blocked_by_suspend || blocked_by_lid || blocked_by_display || blocked_by_lock);

    DWORD sched_wait = INFINITE;
    bool in_sched = evaluate_schedule(cfg, blocked_non_sched ? NULL : &sched_wait);
    if (out_in_sched) *out_in_sched = in_sched;
    if (out_sched_wait_ms) *out_sched_wait_ms = sched_wait;

    if (blocked_non_sched || !in_sched) {
        return 0;
    }
    return (ac_online == 1) ? cfg->ac_level : cfg->battery_level;
}

static DWORD sync_backlight_once(void) {
    static service_config_t s_cfg;
    static bool s_cfgInitialized = false;
    static bool s_hasLastPolicy = false;
    static int s_lastAc = -1;
    static int s_lastDisp = -1;
    static int s_lastLid = -1;
    static bool s_lastUnlocked = false;
    static bool s_lastInSchedule = true;
    static DWORD s_lastSid = 0xFFFFFFFFu;
    static LONGLONG s_lastLogonTime = 0;
    static uint64_t s_syncedOnGen = 0;

    EnterCriticalSection(&g_stateCs);
    bool reload = (!s_cfgInitialized) || (g_reloadConfig != 0);
    g_reloadConfig = 0;
    LeaveCriticalSection(&g_stateCs);

    if (reload) {
        load_config(&s_cfg);
        s_cfgInitialized = true;
        s_hasLastPolicy = false;
        InterlockedExchange(&g_loggingEnabled, s_cfg.logging ? 1 : 0);
        InterlockedExchange(&g_offOnDisplayOff, s_cfg.off_on_display_off ? 1 : 0);
        InterlockedExchange(&g_offOnShutdown, s_cfg.off_on_shutdown ? 1 : 0);
        char sched_str[24];
        format_active_hours(&s_cfg, sched_str, sizeof(sched_str));
        write_log("INFO",
                  "Config %s (ac=%d, batt=%d, hours=%s, off_lock=%d, off_disp=%d, off_shut=%d, manual=%d, log=%d, invalid=%d).",
                  s_cfg.file_loaded ? "loaded" : "defaults",
                  s_cfg.ac_level, s_cfg.battery_level, sched_str,
                  s_cfg.off_on_lock ? 1 : 0, s_cfg.off_on_display_off ? 1 : 0,
                  s_cfg.off_on_shutdown ? 1 : 0, s_cfg.respect_manual_override ? 1 : 0,
                  s_cfg.logging ? 1 : 0, s_cfg.invalid_lines);
        if (s_cfg.invalid_lines > 0) {
            write_log("WARN", "Ignored %d unrecognized or invalid line(s) in config.ini.", s_cfg.invalid_lines);
        }
    }

    bool still_suspended = false;
    if (!wait_lenovo_subsystem_ready(15000, &still_suspended)) {
        if (still_suspended) {
            return INFINITE;
        }
        DWORD fallback_wait = INFINITE;
        (void)evaluate_schedule(&s_cfg, &fallback_wait);
        return fallback_wait;
    }

    console_session_t sess;
    int ac_online = 0;
    int disp_on = 1;
    int lid_open = 1;
    bool in_sched = true;
    DWORD sched_wait_ms = INFINITE;
    int target = compute_live_target(&s_cfg, &sess, &ac_online, &disp_on, &lid_open, &in_sched, &sched_wait_ms);

    EnterCriticalSection(&g_stateCs);
    if (sess.session_id != s_lastSid || sess.logon_time != s_lastLogonTime) {
        if (sess.user_name[0] != L'\0') {
            g_checkHotkeyClient = 1;
        }
        s_hasLastPolicy = false;
    }
    uint64_t cur_gen = g_epochGen;
    bool check_hk = (g_checkHotkeyClient != 0);
    LeaveCriticalSection(&g_stateCs);

    bool need_on_edge = (s_syncedOnGen != cur_gen);

    /* Preserve manual Fn+Space overrides across non-policy wakeups (e.g., 1% battery ticks) */
    int disp_input = s_cfg.off_on_display_off ? disp_on : 1;
    bool lock_input = s_cfg.off_on_lock ? sess.is_unlocked : true;
    bool sched_input = s_cfg.schedule_enabled ? in_sched : true;
    if (s_cfg.respect_manual_override &&
        s_hasLastPolicy &&
        ac_online == s_lastAc &&
        disp_input == s_lastDisp &&
        lid_open == s_lastLid &&
        lock_input == s_lastUnlocked &&
        sched_input == s_lastInSchedule &&
        sess.session_id == s_lastSid &&
        (target == 0 || !need_on_edge)) {
        return sched_wait_ms;
    }

    if (target > 0 && check_hk && sess.has_console && sess.user_name[0] != L'\0') {
        wait_session_hotkey_client(sess.session_id, 2500);
        EnterCriticalSection(&g_stateCs);
        g_checkHotkeyClient = 0;
        cur_gen = g_epochGen;
        LeaveCriticalSection(&g_stateCs);
        target = compute_live_target(&s_cfg, &sess, &ac_online, &disp_on, &lid_open, &in_sched, &sched_wait_ms);
        disp_input = s_cfg.off_on_display_off ? disp_on : 1;
        lock_input = s_cfg.off_on_lock ? sess.is_unlocked : true;
        sched_input = s_cfg.schedule_enabled ? in_sched : true;
        need_on_edge = (s_syncedOnGen != cur_gen);
    }

    kbd_hw_state_t hw;
    if (!kbd_read_hw(&hw)) {
        write_log("ERROR", "Failed to read current backlight state from %ls.", PM_DRIVER_PATH);
        return sched_wait_ms;
    }
    if (hw.max_level >= 1 && target > hw.max_level) {
        target = hw.max_level;
    }

    /* Avoid a redundant 2->0->2 blink when a staggered wake callback (e.g. PBT_APMRESUMEAUTOMATIC
     * arriving ~0.8 s after GUID_CONSOLE_DISPLAY_STATE=1 on Fast Startup) bumps g_epochGen right
     * after we already completed a verified 0->target edge in this same awake window. */
    bool recent_edge_ok = false;
    if (target > 0 && need_on_edge) {
        EnterCriticalSection(&g_stateCs);
        ULONGLONG edge_tick = g_lastEdgeSyncTick;
        LeaveCriticalSection(&g_stateCs);
        ULONGLONG now_tick = GetTickCount64();
        if (edge_tick != 0 && now_tick >= edge_tick && (now_tick - edge_tick) < 5000ULL) {
            recent_edge_ok = true;
        }
    }

    if (hw.current_level == target && (target == 0 || !need_on_edge || recent_edge_ok)) {
        if (target == 0) {
            EnterCriticalSection(&g_stateCs);
            g_lastEdgeSyncTick = 0;
            LeaveCriticalSection(&g_stateCs);
        } else if (recent_edge_ok) {
            s_syncedOnGen = cur_gen;
        }
        s_hasLastPolicy = true;
        s_lastAc = ac_online;
        s_lastDisp = disp_input;
        s_lastLid = lid_open;
        s_lastUnlocked = lock_input;
        s_lastInSchedule = sched_input;
        s_lastSid = sess.session_id;
        s_lastLogonTime = sess.logon_time;
        return sched_wait_ms;
    }

    char user_utf8[256];
    wide_to_utf8(sess.user_name, user_utf8, sizeof(user_utf8));
    write_log("INFO", "Transitioning %d -> %d (AC=%d, Disp=%d, Lid=%d, Sched=%d, Sid=%lu, Unlocked=%d, User='%s', NeedEdge=%d).",
              hw.current_level, target, ac_online, disp_on, lid_open, in_sched ? 1 : 0, sess.session_id,
              sess.is_unlocked ? 1 : 0, user_utf8, need_on_edge ? 1 : 0);

    bool use_edge = (target > 0) && (need_on_edge || hw.current_level == target);
    uint64_t inv_before = 0;
    if (use_edge) {
        EnterCriticalSection(&g_stateCs);
        inv_before = g_edgeInvalidateGen;
        LeaveCriticalSection(&g_stateCs);
    }
    if (apply_level_verified(target, use_edge)) {
        s_hasLastPolicy = true;
        s_lastAc = ac_online;
        s_lastDisp = disp_input;
        s_lastLid = lid_open;
        s_lastUnlocked = lock_input;
        s_lastInSchedule = sched_input;
        s_lastSid = sess.session_id;
        s_lastLogonTime = sess.logon_time;
        EnterCriticalSection(&g_stateCs);
        if (target > 0) {
            s_syncedOnGen = cur_gen;
            if (use_edge && g_edgeInvalidateGen == inv_before) {
                g_lastEdgeSyncTick = GetTickCount64();
            }
        } else {
            g_lastEdgeSyncTick = 0;
        }
        LeaveCriticalSection(&g_stateCs);
    } else if (InterlockedCompareExchange(&g_stopping, 0, 0) == 0 &&
               InterlockedCompareExchange(&g_inSuspendFlag, 0, 0) == 0) {
        write_log("ERROR", "Failed to apply backlight target %d.", target);
    }

    /* Re-check live state in case an event or epoch invalidation landed mid-edge transition */
    DWORD post_wait_ms = INFINITE;
    int latest_target = compute_live_target(&s_cfg, NULL, NULL, NULL, NULL, NULL, &post_wait_ms);
    if (hw.max_level >= 1 && latest_target > hw.max_level) {
        latest_target = hw.max_level;
    }
    EnterCriticalSection(&g_stateCs);
    uint64_t latest_gen = g_epochGen;
    HANDLE wake_evt = g_wakeEvent;
    LeaveCriticalSection(&g_stateCs);

    if ((latest_target != target || latest_gen != cur_gen) &&
        InterlockedCompareExchange(&g_stopping, 0, 0) == 0) {
        write_log("INFO", "State changed mid-sync (target %d->%d, gen %llu->%llu); re-queuing.",
                  target, latest_target, (unsigned long long)cur_gen, (unsigned long long)latest_gen);
        if (wake_evt) SetEvent(wake_evt);
    }
    return post_wait_ms;
}

static DWORD WINAPI worker_thread_proc(LPVOID lpParam) {
    (void)lpParam;
    HANDLE waits[2] = { g_stopEvent, g_wakeEvent };
    DWORD wait_ms = INFINITE;

    for (;;) {
        DWORD wr = WaitForMultipleObjects(2, waits, FALSE, wait_ms);
        if (wr == WAIT_OBJECT_0 || InterlockedCompareExchange(&g_stopping, 0, 0) != 0) {
            break;
        }
        if (wr == WAIT_OBJECT_0 + 1 || wr == WAIT_TIMEOUT) {
            wait_ms = sync_backlight_once();
        } else {
            break;
        }
    }
    return 0;
}

static void report_service_status(DWORD current_state, DWORD win32_exit_code, DWORD wait_hint_ms) {
    static DWORD checkpoint = 1;

    if (g_csInitialized) {
        EnterCriticalSection(&g_statusCs);
    }
    if (g_reportedStopped) {
        if (g_csInitialized) {
            LeaveCriticalSection(&g_statusCs);
        }
        return;
    }

    g_svcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svcStatus.dwCurrentState = current_state;
    g_svcStatus.dwWin32ExitCode = win32_exit_code;
    g_svcStatus.dwWaitHint = wait_hint_ms;

    if (current_state == SERVICE_START_PENDING ||
        current_state == SERVICE_STOP_PENDING ||
        current_state == SERVICE_STOPPED) {
        g_svcStatus.dwControlsAccepted = 0;
    } else {
        g_svcStatus.dwControlsAccepted =
            SERVICE_ACCEPT_STOP |
            SERVICE_ACCEPT_PRESHUTDOWN |
            SERVICE_ACCEPT_SHUTDOWN |
            SERVICE_ACCEPT_POWEREVENT |
            SERVICE_ACCEPT_SESSIONCHANGE |
            SERVICE_ACCEPT_PARAMCHANGE |
            SERVICE_ACCEPT_TIMECHANGE;
    }

    if (current_state == SERVICE_RUNNING || current_state == SERVICE_STOPPED) {
        g_svcStatus.dwCheckPoint = 0;
    } else {
        g_svcStatus.dwCheckPoint = checkpoint++;
    }

    if (current_state == SERVICE_STOPPED) {
        g_reportedStopped = true;
    }

    if (g_svcStatusHandle) {
        SetServiceStatus(g_svcStatusHandle, &g_svcStatus);
    }
    if (g_csInitialized) {
        LeaveCriticalSection(&g_statusCs);
    }
}

static DWORD WINAPI service_ctrl_handler(DWORD dwControl, DWORD dwEventType, LPVOID lpEventData, LPVOID lpContext) {
    (void)lpContext;

    switch (dwControl) {
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;

        case SERVICE_CONTROL_TIMECHANGE:
            EnterCriticalSection(&g_stateCs);
            if (g_wakeEvent) SetEvent(g_wakeEvent);
            LeaveCriticalSection(&g_stateCs);
            return NO_ERROR;

        case SERVICE_CONTROL_PARAMCHANGE:
            EnterCriticalSection(&g_stateCs);
            g_reloadConfig = 1;
            g_epochGen++;
            g_edgeInvalidateGen++;
            g_lastEdgeSyncTick = 0;
            if (g_wakeEvent) SetEvent(g_wakeEvent);
            LeaveCriticalSection(&g_stateCs);
            return NO_ERROR;

        case SERVICE_CONTROL_STOP:
            InterlockedExchange(&g_stopping, 1);
            report_service_status(SERVICE_STOP_PENDING, NO_ERROR, 5000);
            EnterCriticalSection(&g_stateCs);
            if (g_stopEvent) SetEvent(g_stopEvent);
            LeaveCriticalSection(&g_stateCs);
            return NO_ERROR;

        case SERVICE_CONTROL_PRESHUTDOWN:
        case SERVICE_CONTROL_SHUTDOWN:
            InterlockedExchange(&g_turnOffOnExit, 1);
            InterlockedExchange(&g_stopping, 1);
            report_service_status(SERVICE_STOP_PENDING, NO_ERROR, 5000);
            EnterCriticalSection(&g_stateCs);
            if (g_stopEvent) SetEvent(g_stopEvent);
            LeaveCriticalSection(&g_stateCs);
            return NO_ERROR;

        case SERVICE_CONTROL_SESSIONCHANGE:
            if (dwEventType != WTS_CONSOLE_CONNECT && lpEventData != NULL) {
                const WTSSESSION_NOTIFICATION *sn = (const WTSSESSION_NOTIFICATION *)lpEventData;
                DWORD active_sid = WTSGetActiveConsoleSessionId();
                if (active_sid != 0xFFFFFFFFu && sn->dwSessionId != active_sid) {
                    return NO_ERROR;
                }
            }
            EnterCriticalSection(&g_stateCs);
            if (dwEventType == WTS_SESSION_LOGON) {
                g_checkHotkeyClient = 1;
                g_pendingLogonUnlock = 1;
                g_explicitLockSeen = 0;
            } else if (dwEventType == WTS_SESSION_LOCK) {
                g_pendingLogonUnlock = 0;
                g_explicitLockSeen = 1;
            } else if (dwEventType == WTS_SESSION_UNLOCK) {
                g_pendingLogonUnlock = 0;
                g_explicitLockSeen = 0;
            } else if (dwEventType == WTS_SESSION_LOGOFF || dwEventType == WTS_CONSOLE_DISCONNECT) {
                g_pendingLogonUnlock = 0;
            }
            if (dwEventType == WTS_SESSION_LOCK ||
                dwEventType == WTS_SESSION_UNLOCK ||
                dwEventType == WTS_SESSION_LOGON ||
                dwEventType == WTS_SESSION_LOGOFF ||
                dwEventType == WTS_CONSOLE_CONNECT ||
                dwEventType == WTS_CONSOLE_DISCONNECT) {
                if (g_wakeEvent) SetEvent(g_wakeEvent);
            }
            LeaveCriticalSection(&g_stateCs);
            return NO_ERROR;

        case SERVICE_CONTROL_POWEREVENT:
            if (dwEventType == PBT_APMSUSPEND) {
                EnterCriticalSection(&g_stateCs);
                g_inSuspend = 1;
                InterlockedExchange(&g_inSuspendFlag, 1);
                g_suspendTick = GetTickCount64();
                g_suspendUnbiasedMs = now_unbiased_ms();
                g_epochGen++;
                g_edgeInvalidateGen++;
                g_lastEdgeSyncTick = 0;
                LeaveCriticalSection(&g_stateCs);
                if (InterlockedCompareExchange(&g_offOnShutdown, 1, 1) != 0 ||
                    InterlockedCompareExchange(&g_offOnDisplayOff, 1, 1) != 0) {
                    if (kbd_write_hw(0)) {
                        write_log("INFO", "Turned backlight Off (0) on system suspend/shutdown.");
                    }
                }
            } else if (dwEventType == PBT_APMRESUMEAUTOMATIC ||
                       dwEventType == PBT_APMRESUMESUSPEND ||
                       dwEventType == PBT_APMRESUMECRITICAL) {
                EnterCriticalSection(&g_stateCs);
                g_inSuspend = 0;
                InterlockedExchange(&g_inSuspendFlag, 0);
                g_refreshPowerSettings = 1;
                if (dwEventType == PBT_APMRESUMEAUTOMATIC || dwEventType == PBT_APMRESUMECRITICAL) {
                    g_lastResumeTick = GetTickCount64();
                    g_epochGen++;
                }
                if (g_wakeEvent) SetEvent(g_wakeEvent);
                LeaveCriticalSection(&g_stateCs);
            } else if (dwEventType == PBT_APMPOWERSTATUSCHANGE) {
                SYSTEM_POWER_STATUS sps;
                int live_ac = -1;
                if (GetSystemPowerStatus(&sps)) {
                    if (sps.ACLineStatus == 1) live_ac = 1;
                    else if (sps.ACLineStatus == 0) live_ac = 0;
                }
                EnterCriticalSection(&g_stateCs);
                bool need_wake = (g_powerNotifyAcDc == NULL) ||
                                 (live_ac == -1) ||
                                 (g_acFromNotification != live_ac);
                if (need_wake) {
                    g_acFromNotification = live_ac;
                    if (g_wakeEvent) SetEvent(g_wakeEvent);
                }
                LeaveCriticalSection(&g_stateCs);
            } else if (dwEventType == PBT_POWERSETTINGCHANGE && lpEventData != NULL) {
                const POWERBROADCAST_SETTING *pbs = (const POWERBROADCAST_SETTING *)lpEventData;
                if (pbs->DataLength >= sizeof(DWORD)) {
                    DWORD val = *(const DWORD *)pbs->Data;
                    if (memcmp(&pbs->PowerSetting, &kGuidAcdcPowerSource, sizeof(GUID)) == 0) {
                        /* SYSTEM_POWER_CONDITION: 0 = PoAc (AC), 1 = PoDc (Battery), 2 = PoHot */
                        EnterCriticalSection(&g_stateCs);
                        g_acFromNotification = (val == 0u) ? 1 : 0;
                        if (g_wakeEvent) SetEvent(g_wakeEvent);
                        LeaveCriticalSection(&g_stateCs);
                    } else if (memcmp(&pbs->PowerSetting, &kGuidConsoleDisplayState, sizeof(GUID)) == 0) {
                        /* 0 = PowerMonitorOff, 1 = PowerMonitorOn, 2 = PowerMonitorDim */
                        bool track_disp = (InterlockedCompareExchange(&g_offOnDisplayOff, 1, 1) != 0);
                        EnterCriticalSection(&g_stateCs);
                        int prev_disp = g_displayOn;
                        if (val == 0u) {
                            g_displayOn = 0;
                            g_edgeInvalidateGen++;
                            g_lastEdgeSyncTick = 0;
                            if (track_disp) {
                                g_epochGen++;
                            }
                        } else {
                            g_displayOn = 1;
                        }
                        bool disp_changed = (g_displayOn != prev_disp);
                        if (track_disp && disp_changed && g_wakeEvent) SetEvent(g_wakeEvent);
                        LeaveCriticalSection(&g_stateCs);
                    } else if (memcmp(&pbs->PowerSetting, &kGuidLidSwitchStateChange, sizeof(GUID)) == 0) {
                        /* 0 = Lid Closed, 1 = Lid Open */
                        EnterCriticalSection(&g_stateCs);
                        int prev_lid = g_lidOpen;
                        if (val == 0u) {
                            g_lidOpen = 0;
                            g_edgeInvalidateGen++;
                            g_lastEdgeSyncTick = 0;
                            g_epochGen++;
                        } else {
                            g_lidOpen = 1;
                            if (prev_lid == 0) {
                                g_epochGen++;
                            }
                        }
                        bool lid_changed = (g_lidOpen != prev_lid);
                        if (lid_changed && g_wakeEvent) SetEvent(g_wakeEvent);
                        LeaveCriticalSection(&g_stateCs);
                    }
                }
            }
            return NO_ERROR;

        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void WINAPI service_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;

    init_paths();
    service_config_t startupCfg;
    load_config(&startupCfg);
    InterlockedExchange(&g_loggingEnabled, startupCfg.logging ? 1 : 0);
    InterlockedExchange(&g_offOnDisplayOff, startupCfg.off_on_display_off ? 1 : 0);
    InterlockedExchange(&g_offOnShutdown, startupCfg.off_on_shutdown ? 1 : 0);

    InitializeCriticalSection(&g_stateCs);
    InitializeCriticalSection(&g_logCs);
    InitializeCriticalSection(&g_hwCs);
    InitializeCriticalSection(&g_statusCs);
    g_reportedStopped = false;
    g_csInitialized = true;

    g_svcStatusHandle = RegisterServiceCtrlHandlerExW(SERVICE_NAMEW, service_ctrl_handler, NULL);
    if (!g_svcStatusHandle) {
        return;
    }

    memset(&g_svcStatus, 0, sizeof(g_svcStatus));
    report_service_status(SERVICE_START_PENDING, NO_ERROR, 5000);

    g_stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_wakeEvent = CreateEventW(NULL, FALSE, TRUE, NULL); /* auto-reset, initially signaled for initial sync */
    if (!g_stopEvent || !g_wakeEvent) {
        write_log("ERROR", "Failed to create synchronization events (%lu).", GetLastError());
        report_service_status(SERVICE_STOPPED, GetLastError(), 0);
        return;
    }

    g_powerNotifyAcDc = RegisterPowerSettingNotification(
        g_svcStatusHandle, &kGuidAcdcPowerSource, DEVICE_NOTIFY_SERVICE_HANDLE);
    g_powerNotifyDisplay = RegisterPowerSettingNotification(
        g_svcStatusHandle, &kGuidConsoleDisplayState, DEVICE_NOTIFY_SERVICE_HANDLE);
    g_powerNotifyLid = RegisterPowerSettingNotification(
        g_svcStatusHandle, &kGuidLidSwitchStateChange, DEVICE_NOTIFY_SERVICE_HANDLE);

    write_log("INFO", "Service starting (PowerNotify AC/DC=%p, Display=%p, Lid=%p).",
              (void *)g_powerNotifyAcDc, (void *)g_powerNotifyDisplay, (void *)g_powerNotifyLid);

    g_workerThread = CreateThread(NULL, 0, worker_thread_proc, NULL, 0, NULL);
    if (!g_workerThread) {
        DWORD err = GetLastError();
        write_log("ERROR", "Failed to create worker thread (%lu).", err);
        report_service_status(SERVICE_STOPPED, err, 0);
        return;
    }

    report_service_status(SERVICE_RUNNING, NO_ERROR, 0);

    WaitForSingleObject(g_workerThread, INFINITE);

    if (InterlockedCompareExchange(&g_turnOffOnExit, 0, 0) != 0 &&
        InterlockedCompareExchange(&g_offOnShutdown, 1, 1) != 0) {
        if (kbd_write_hw(0)) {
            write_log("INFO", "Turned backlight Off (0) on system shutdown.");
        }
    }

    if (g_powerNotifyAcDc) UnregisterPowerSettingNotification(g_powerNotifyAcDc);
    if (g_powerNotifyDisplay) UnregisterPowerSettingNotification(g_powerNotifyDisplay);
    if (g_powerNotifyLid) UnregisterPowerSettingNotification(g_powerNotifyLid);

    EnterCriticalSection(&g_stateCs);
    HANDLE wake_evt = g_wakeEvent;
    HANDLE stop_evt = g_stopEvent;
    g_wakeEvent = NULL;
    g_stopEvent = NULL;
    LeaveCriticalSection(&g_stateCs);

    if (g_workerThread) {
        CloseHandle(g_workerThread);
        g_workerThread = NULL;
    }
    if (wake_evt) CloseHandle(wake_evt);
    if (stop_evt) CloseHandle(stop_evt);

    write_log("INFO", "Service stopped.");
    report_service_status(SERVICE_STOPPED, NO_ERROR, 0);
}

static const char *svc_state_name(DWORD state) {
    switch (state) {
        case SERVICE_STOPPED: return "Stopped";
        case SERVICE_START_PENDING: return "StartPending";
        case SERVICE_STOP_PENDING: return "StopPending";
        case SERVICE_RUNNING: return "Running";
        case SERVICE_CONTINUE_PENDING: return "ContinuePending";
        case SERVICE_PAUSE_PENDING: return "PausePending";
        case SERVICE_PAUSED: return "Paused";
        default: return "Unknown";
    }
}

static void print_config_summary(const service_config_t *cfg) {
    char cfg_path_utf8[MAX_PATH * 3];
    wide_to_utf8(g_configPath, cfg_path_utf8, sizeof(cfg_path_utf8));
    printf("Config (%s): %s",
           cfg_path_utf8,
           cfg->file_loaded ? "Loaded" : "Defaults (config.ini not found)");
    if (cfg->invalid_lines > 0) {
        printf(" [%d invalid line(s) ignored]", cfg->invalid_lines);
    }
    printf("\n");
    char sched_str[24];
    format_active_hours(cfg, sched_str, sizeof(sched_str));
    if (cfg->schedule_enabled) {
        bool active_now = evaluate_schedule(cfg, NULL);
        printf("  ac_level=%s, battery_level=%s, active_hours=%s (%s)\n",
               level_label(cfg->ac_level), level_label(cfg->battery_level),
               sched_str, active_now ? "currently active" : "currently outside window -> off");
    } else {
        printf("  ac_level=%s, battery_level=%s, active_hours=%s\n",
               level_label(cfg->ac_level), level_label(cfg->battery_level), sched_str);
    }
    printf("  off_on_lock=%s, off_on_display_off=%s, off_on_shutdown=%s\n",
           cfg->off_on_lock ? "true" : "false",
           cfg->off_on_display_off ? "true" : "false",
           cfg->off_on_shutdown ? "true" : "false");
    printf("  respect_manual_override=%s, logging=%s\n",
           cfg->respect_manual_override ? "true" : "false",
           cfg->logging ? "true" : "false");
}

static int cmd_status(void) {
    kbd_hw_state_t hw;
    bool hw_ok = kbd_read_hw(&hw);
    if (hw_ok) {
        printf("Hardware (%ls): Interface=%s Raw=0x%08X Present=%u Enabled=%u Level=%d MaxLevel=%d\n",
               PM_DRIVER_PATH, hw.is_mlcg ? "MLCG" : "KBAG", hw.raw,
               hw.present, hw.enabled, hw.current_level, hw.max_level);
    } else {
        printf("Hardware (%ls): Unavailable (requires Administrator/SYSTEM or Lenovo PM Device driver)\n",
               PM_DRIVER_PATH);
    }

    int ac = query_ac_from_os(false);
    printf("Power: AC=%s\n", (ac == 1) ? "Online" : (ac == 0 ? "Battery" : "Unknown"));

    console_session_t sess = get_console_session_state(false);
    char user_utf8[256];
    wide_to_utf8(sess.user_name, user_utf8, sizeof(user_utf8));
    printf("Console Session: HasConsole=%s SessionId=%lu State=%d Flags=0x%lX Unlocked=%s User='%s'\n",
           sess.has_console ? "Yes" : "No",
           sess.session_id,
           sess.session_state,
           sess.session_flags,
           sess.is_unlocked ? "Yes" : "No",
           user_utf8);

    const char *svc_status_str = "NotInstalled/Inaccessible";
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm) {
        SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAMEW, SERVICE_QUERY_STATUS);
        if (svc) {
            SERVICE_STATUS st;
            if (QueryServiceStatus(svc, &st)) {
                svc_status_str = svc_state_name(st.dwCurrentState);
            }
            CloseServiceHandle(svc);
        } else {
            DWORD err = GetLastError();
            if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
                svc_status_str = "NotInstalled";
            } else if (err == ERROR_ACCESS_DENIED) {
                svc_status_str = "AccessDenied (run as Administrator)";
            } else {
                svc_status_str = "Unavailable";
            }
        }
        CloseServiceHandle(scm);
    }
    printf("Service (%ls): %s\n", SERVICE_NAMEW, svc_status_str);

    service_config_t cfg;
    load_config(&cfg);
    print_config_summary(&cfg);
    return 0;
}

static int cmd_set(int level) {
    if (level < 0 || level > 2) {
        fprintf(stderr, "Invalid level '%d'. Expected 0, 1, or 2.\n", level);
        return 2;
    }

    kbd_hw_state_t hw;
    if (kbd_read_hw(&hw) && hw.max_level >= 1 && level > hw.max_level) {
        printf("Clamping requested level %d to hardware max level %d.\n", level, hw.max_level);
        level = hw.max_level;
    }

    if (!apply_level_verified(level, level > 0)) {
        fprintf(stderr, "Failed to set backlight level %d (ensure Administrator privileges).\n", level);
        return 1;
    }

    printf("Backlight set and verified at level %d.\n", level);
    return 0;
}

static int cmd_reload(void) {
    service_config_t cfg;
    load_config(&cfg);
    if (cfg.invalid_lines > 0) {
        char cfg_path_utf8[MAX_PATH * 3];
        wide_to_utf8(g_configPath, cfg_path_utf8, sizeof(cfg_path_utf8));
        fprintf(stderr, "Warning: %d unrecognized or invalid line(s) in %s will use defaults.\n",
                cfg.invalid_lines, cfg_path_utf8);
    }

    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        DWORD err = GetLastError();
        fprintf(stderr, "Failed to open Service Control Manager (error %lu).\n", err);
        return 1;
    }

    SC_HANDLE svc = OpenServiceW(scm, SERVICE_NAMEW, SERVICE_PAUSE_CONTINUE | SERVICE_QUERY_STATUS);
    if (!svc) {
        DWORD err = GetLastError();
        CloseServiceHandle(scm);
        fprintf(stderr, "Failed to open service '%ls' (error %lu; ensure service is installed and prompt is elevated).\n",
                SERVICE_NAMEW, err);
        return 1;
    }

    SERVICE_STATUS st;
    BOOL ok = ControlService(svc, SERVICE_CONTROL_PARAMCHANGE, &st);
    DWORD err = ok ? 0 : GetLastError();
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);

    if (!ok) {
        fprintf(stderr, "Failed to reload service configuration (error %lu; is the service running?).\n", err);
        return 1;
    }

    printf("Signaled '%ls' to reload configuration.\n", SERVICE_NAMEW);
    print_config_summary(&cfg);
    return 0;
}

static void print_usage(void) {
    printf("ThinkPadBacklightSvc - Event-Driven ThinkPad Auto Keyboard Backlight Service\n"
           "Usage:\n"
           "  thinkpad_backlight_svc.exe --status        Query hardware, power, session, service, and config state\n"
           "  thinkpad_backlight_svc.exe --set <0|1|2>   Manually set and verify backlight level\n"
           "  thinkpad_backlight_svc.exe --reload        Reload config.ini in the running service\n"
           "  thinkpad_backlight_svc.exe --help          Show this help\n"
           "\n"
           "When started without arguments by Windows SCM, runs as service '%ls'.\n",
           SERVICE_NAMEW);
}

int main(void) {
    init_paths();

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return 1;
    }

    int rc = 0;
    if (argc >= 2) {
        if (wcscmp(argv[1], L"--status") == 0) {
            rc = cmd_status();
        } else if (wcscmp(argv[1], L"--reload") == 0) {
            rc = cmd_reload();
        } else if (wcscmp(argv[1], L"--set") == 0) {
            if (argc < 3) {
                fprintf(stderr, "Missing level after --set (expected 0, 1, or 2).\n");
                rc = 2;
            } else {
                wchar_t *end = NULL;
                long val = wcstol(argv[2], &end, 10);
                if (end == argv[2] || *end != L'\0' || val < 0 || val > 2) {
                    char arg_utf8[128];
                    wide_to_utf8(argv[2], arg_utf8, sizeof(arg_utf8));
                    fprintf(stderr, "Invalid level '%s'. Expected 0, 1, or 2.\n", arg_utf8);
                    rc = 2;
                } else {
                    rc = cmd_set((int)val);
                }
            }
        } else if (wcscmp(argv[1], L"--help") == 0 || wcscmp(argv[1], L"-h") == 0 || wcscmp(argv[1], L"/?") == 0) {
            print_usage();
            rc = 0;
        } else {
            char arg_utf8[128];
            wide_to_utf8(argv[1], arg_utf8, sizeof(arg_utf8));
            fprintf(stderr, "Unknown argument: %s\n\n", arg_utf8);
            print_usage();
            rc = 2;
        }
        LocalFree(argv);
        return rc;
    }

    LocalFree(argv);

    SERVICE_TABLE_ENTRYW dispatchTable[2];
    dispatchTable[0].lpServiceName = (LPWSTR)SERVICE_NAMEW;
    dispatchTable[0].lpServiceProc = service_main;
    dispatchTable[1].lpServiceName = NULL;
    dispatchTable[1].lpServiceProc = NULL;

    if (!StartServiceCtrlDispatcherW(dispatchTable)) {
        DWORD err = GetLastError();
        if (err == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            print_usage();
            return 0;
        }
        return (int)err;
    }

    return 0;
}
