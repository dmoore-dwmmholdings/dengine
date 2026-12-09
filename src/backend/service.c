/*
 * service.c: the service loop shared by de_backend, the hook workers and the session host pools
 * (DENG-995, Disegno DBE-R46).
 *
 * de_backend_service_run starts the process's work, ticks it until a stop is asked for, then
 * stops it. POSIX: SIGTERM and SIGINT ask for the stop (systemd sends SIGTERM). Windows: the
 * process first offers itself to the service control manager; when it was not started as a
 * service, it runs as a console program and Ctrl+C, Ctrl+Break, close and shutdown ask for the
 * stop. A failed start or tick is reported to the service control manager as a service-specific
 * error, and the recovery actions set by de_backend_service_install restart the service then too
 * (FailureActionsOnNonCrashFailures), not only after a crash.
 *
 * The stop flag and the running desc are process-wide (signal handlers and ServiceMain take no
 * user pointer), so one run at a time is allowed per process.
 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* sigaction, sigemptyset under -std=c11 */
#endif
#include "backend_internal.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define SERVICE_NAME_MAX 64u

void de_backend_service_default_recovery(de_backend_service_recovery *out) {
    if (!out)
        return;
    for (u32 i = 0; i < 3; ++i)
        out->restart_delay_ms[i] = DE_BACKEND_SERVICE_RESTART_DELAY_MS;
    out->reset_period_s = 86400u;
}

static bool name_ok(const char *name) {
    if (!name || !name[0])
        return false;
    size_t n = 0;
    for (const char *p = name; *p; ++p, ++n) {
        const char c = *p;
        if (n >= SERVICE_NAME_MAX)
            return false;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '.' || c == '-'))
            return false;
    }
    return true;
}

/* ---------- the process-wide stop flag ---------- */

#if defined(_WIN32)
static volatile LONG g_stop;
static volatile LONG g_running;
void de_backend_service_request_stop(void) { InterlockedExchange(&g_stop, 1); }
bool de_backend_service_stop_requested(void) { return InterlockedCompareExchange(&g_stop, 0, 0) != 0; }
static bool claim_run(void) { return InterlockedCompareExchange(&g_running, 1, 0) == 0; }
static void release_run(void) { InterlockedExchange(&g_running, 0); }
static void clear_stop(void) { InterlockedExchange(&g_stop, 0); }
#else
static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_running;
void de_backend_service_request_stop(void) { g_stop = 1; }
bool de_backend_service_stop_requested(void) { return g_stop != 0; }
/* The loop runs on one thread; the flag only guards against a nested or second run. */
static bool claim_run(void) {
    if (g_running)
        return false;
    g_running = 1;
    return true;
}
static void release_run(void) { g_running = 0; }
static void clear_stop(void) { g_stop = 0; }
#endif

/* ---------- the loop ---------- */

static de_result check_desc(const de_backend_service_desc *d) {
    if (!d || !d->start || !d->tick)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_service_run: start and tick are required");
    if (!name_ok(d->name))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_service_run: bad service name");
    return DE_OK;
}

/* Hooks for the service control manager's status reports; no-ops outside it. */
typedef void (*report_fn)(u32 state, de_result r);

static de_result run_loop(const de_backend_service_desc *d, report_fn report) {
    const u32 tick = d->tick_ms == 0 ? 250u : (d->tick_ms > 1000u ? 1000u : d->tick_ms);
    de_result r = d->start(d->user);
    if (r != DE_OK)
        return r;
    if (report)
        report(1, DE_OK); /* running */
    while (!de_backend_service_stop_requested()) {
        r = d->tick(d->user, tick);
        if (r != DE_OK)
            break;
    }
    if (report)
        report(2, r); /* stopping */
    /* Keep the tick's error context through stop. */
    const de_error *last = r != DE_OK ? de_error_last() : NULL;
    de_error saved;
    if (last)
        saved = *last;
    if (d->stop)
        d->stop(d->user);
    if (last)
        (void)de_error_set_(saved.result, saved.file, saved.line, saved.function, "%s",
                            saved.message);
    return r;
}

#if defined(_WIN32)

/* ---------- Windows: service control manager and console ---------- */

static const de_backend_service_desc *g_desc; /* the desc of the run, for ServiceMain */
static de_result g_result;
static SERVICE_STATUS_HANDLE g_status_handle;
static SERVICE_STATUS g_status;

static void scm_report(u32 state, de_result r) {
    if (!g_status_handle)
        return;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwWin32ExitCode = NO_ERROR;
    g_status.dwServiceSpecificExitCode = 0;
    g_status.dwWaitHint = 0;
    g_status.dwControlsAccepted = 0;
    switch (state) {
    case 0: /* start pending */
        g_status.dwCurrentState = SERVICE_START_PENDING;
        g_status.dwWaitHint = 30000;
        break;
    case 1: /* running */
        g_status.dwCurrentState = SERVICE_RUNNING;
        g_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
        break;
    case 2: /* stopping */
        g_status.dwCurrentState = SERVICE_STOP_PENDING;
        g_status.dwWaitHint = 10000;
        break;
    default: /* stopped; an error makes the recovery actions run */
        g_status.dwCurrentState = SERVICE_STOPPED;
        if (r != DE_OK) {
            g_status.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
            g_status.dwServiceSpecificExitCode = (DWORD)r;
        }
        break;
    }
    g_status.dwCheckPoint = (state == 0 || state == 2) ? g_status.dwCheckPoint + 1 : 0;
    (void)SetServiceStatus(g_status_handle, &g_status);
}

static DWORD WINAPI scm_handler(DWORD control, DWORD type, LPVOID data, LPVOID ctx) {
    (void)type;
    (void)data;
    (void)ctx;
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        de_backend_service_request_stop();
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void WINAPI scm_main(DWORD argc, LPWSTR *argv) {
    (void)argc;
    (void)argv;
    wchar_t wname[SERVICE_NAME_MAX + 1];
    size_t i = 0;
    for (; g_desc->name[i] && i < SERVICE_NAME_MAX; ++i)
        wname[i] = (wchar_t)g_desc->name[i]; /* ASCII by name_ok */
    wname[i] = 0;
    g_status_handle = RegisterServiceCtrlHandlerExW(wname, scm_handler, NULL);
    if (!g_status_handle) {
        g_result = DE_FAIL(DE_ERR_INTERNAL, "service: RegisterServiceCtrlHandlerEx failed (%lu)",
                           (unsigned long)GetLastError());
        return;
    }
    memset(&g_status, 0, sizeof g_status);
    scm_report(0, DE_OK);
    g_result = run_loop(g_desc, scm_report);
    scm_report(3, g_result);
}

static BOOL WINAPI console_handler(DWORD type) {
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        de_backend_service_request_stop();
        return TRUE;
    default:
        return FALSE;
    }
}

/* Windows allows one StartServiceCtrlDispatcher call per process: a second call fails with
 * ERROR_SERVICE_ALREADY_RUNNING even when the first one found no service control manager. A
 * process that ran the loop as a console program once (a second run, as in the tests) therefore
 * remembers it and goes straight to the console path. */
static volatile LONG g_console_only;

static de_result run_platform(const de_backend_service_desc *d) {
    g_desc = d;
    g_result = DE_OK;
    g_status_handle = NULL;
    wchar_t empty[1] = {0};
    const SERVICE_TABLE_ENTRYW table[] = {{empty, scm_main}, {NULL, NULL}};
    DWORD e = ERROR_FAILED_SERVICE_CONTROLLER_CONNECT;
    if (InterlockedCompareExchange(&g_console_only, 0, 0) == 0) {
        if (StartServiceCtrlDispatcherW(table)) {
            g_desc = NULL;
            return g_result;
        }
        e = GetLastError();
        if (e == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT)
            InterlockedExchange(&g_console_only, 1);
    }
    g_desc = NULL;
    if (e != ERROR_FAILED_SERVICE_CONTROLLER_CONNECT)
        return DE_FAIL(DE_ERR_INTERNAL, "service: StartServiceCtrlDispatcher failed (%lu)",
                       (unsigned long)e);
    /* Not started by the service control manager: run as a console program. */
    (void)SetConsoleCtrlHandler(console_handler, TRUE);
    const de_result r = run_loop(d, NULL);
    (void)SetConsoleCtrlHandler(console_handler, FALSE);
    return r;
}

/* UTF-8 to UTF-16; NULL for NULL. Free with a->free(a->user, w, *bytes). */
static wchar_t *widen(const de_allocator *a, const char *s, size_t *bytes) {
    *bytes = 0;
    if (!s)
        return NULL;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t *w = (wchar_t *)a->alloc(a->user, (size_t)n * sizeof(wchar_t), _Alignof(wchar_t),
                                     de__backend_tag());
    if (!w)
        return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) {
        a->free(a->user, w, (size_t)n * sizeof(wchar_t));
        return NULL;
    }
    *bytes = (size_t)n * sizeof(wchar_t);
    return w;
}

typedef struct wtext {
    wchar_t *name, *display, *description, *cmdline, *account;
    size_t name_b, display_b, description_b, cmdline_b, account_b;
} wtext;

static void wtext_free(const de_allocator *a, wtext *t) {
    if (t->name) a->free(a->user, t->name, t->name_b);
    if (t->display) a->free(a->user, t->display, t->display_b);
    if (t->description) a->free(a->user, t->description, t->description_b);
    if (t->cmdline) a->free(a->user, t->cmdline, t->cmdline_b);
    if (t->account) a->free(a->user, t->account, t->account_b);
    memset(t, 0, sizeof *t);
}

static de_result wtext_make(const de_allocator *a, const de_backend_service_install_desc *d,
                            wtext *t) {
    memset(t, 0, sizeof *t);
    if (!d || !name_ok(d->name))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "service install: bad service name");
    if (!d->exe_path || !d->exe_path[0] || strchr(d->exe_path, '"'))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "service install: bad executable path");
    char cmd[2048];
    const int n = snprintf(cmd, sizeof cmd, "\"%s\"%s%s", d->exe_path, d->arguments ? " " : "",
                           d->arguments ? d->arguments : "");
    if (n < 0 || (size_t)n >= sizeof cmd)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "service install: command line too long");
    char account[128];
    if (!d->account) {
        (void)snprintf(account, sizeof account, "NT SERVICE\\%s", d->name);
    } else if (snprintf(account, sizeof account, "%s", d->account) >= (int)sizeof account) {
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "service install: account name too long");
    }
    t->name = widen(a, d->name, &t->name_b);
    t->display = widen(a, d->display_name ? d->display_name : d->name, &t->display_b);
    t->description = widen(a, d->description, &t->description_b);
    t->cmdline = widen(a, cmd, &t->cmdline_b);
    t->account = widen(a, account, &t->account_b);
    if (!t->name || !t->display || !t->cmdline || !t->account ||
        (d->description && !t->description)) {
        wtext_free(a, t);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "service install: text is not valid UTF-8");
    }
    return DE_OK;
}

static de_result scm_fail(const char *what) {
    const DWORD e = GetLastError();
    if (e == ERROR_ACCESS_DENIED)
        return DE_FAIL(DE_ERR_UNSUPPORTED, "service: %s needs an administrator", what);
    if (e == ERROR_SERVICE_EXISTS || e == ERROR_DUPLICATE_SERVICE_NAME)
        return DE_FAIL(DE_ERR_ALREADY_EXISTS, "service: %s: the service exists", what);
    if (e == ERROR_SERVICE_DOES_NOT_EXIST)
        return DE_FAIL(DE_ERR_NOT_FOUND, "service: %s: no such service", what);
    if (e == ERROR_SERVICE_MARKED_FOR_DELETE)
        return DE_FAIL(DE_ERR_BUSY, "service: %s: the service is being removed", what);
    return DE_FAIL(DE_ERR_INTERNAL, "service: %s failed (%lu)", what, (unsigned long)e);
}

/* Description, delayed automatic start, recovery actions, and recovery on non-crash failures. */
static de_result apply_config2(SC_HANDLE svc, const de_backend_service_install_desc *d,
                               const wtext *t) {
    if (t->description) {
        SERVICE_DESCRIPTIONW sd = {t->description};
        if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &sd))
            return scm_fail("set the description");
    }
    SERVICE_DELAYED_AUTO_START_INFO da = {TRUE};
    if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &da))
        return scm_fail("set delayed automatic start");
    de_backend_service_recovery rec;
    if (d->recovery)
        rec = *d->recovery;
    else
        de_backend_service_default_recovery(&rec);
    SC_ACTION actions[3];
    for (u32 i = 0; i < 3; ++i) {
        actions[i].Type = rec.restart_delay_ms[i] ? SC_ACTION_RESTART : SC_ACTION_NONE;
        actions[i].Delay = rec.restart_delay_ms[i];
    }
    SERVICE_FAILURE_ACTIONSW fa;
    memset(&fa, 0, sizeof fa);
    fa.dwResetPeriod = rec.reset_period_s;
    fa.cActions = 3;
    fa.lpsaActions = actions;
    if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa))
        return scm_fail("set the recovery actions");
    SERVICE_FAILURE_ACTIONS_FLAG flag = {TRUE};
    if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag))
        return scm_fail("set recovery on non-crash failures");
    return DE_OK;
}

de_result de_backend_service_install(const de_backend_service_install_desc *desc) {
    const de_allocator *a = de_heap_allocator();
    wtext t;
    DE_TRY(wtext_make(a, desc, &t));
    de_result r = DE_OK;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    SC_HANDLE svc = NULL;
    if (!scm)
        r = scm_fail("open the service control manager");
    if (r == DE_OK) {
        svc = CreateServiceW(scm, t.name, t.display, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, t.cmdline, NULL, NULL,
                             L"Tcpip\0\0", t.account, NULL);
        if (!svc)
            r = scm_fail("create the service");
    }
    if (r == DE_OK) {
        r = apply_config2(svc, desc, &t);
        if (r != DE_OK) /* leave nothing half-installed */
            (void)DeleteService(svc);
    }
    if (svc)
        CloseServiceHandle(svc);
    if (scm)
        CloseServiceHandle(scm);
    wtext_free(a, &t);
    return r;
}

de_result de_backend_service_reconfigure(const de_backend_service_install_desc *desc) {
    const de_allocator *a = de_heap_allocator();
    wtext t;
    DE_TRY(wtext_make(a, desc, &t));
    de_result r = DE_OK;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc = NULL;
    if (!scm)
        r = scm_fail("open the service control manager");
    if (r == DE_OK) {
        svc = OpenServiceW(scm, t.name, SERVICE_CHANGE_CONFIG | SERVICE_QUERY_CONFIG);
        if (!svc)
            r = scm_fail("open the service");
    }
    /* Only the command line, account and display name change here; the start type stays. */
    if (r == DE_OK && !ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE,
                                            SERVICE_NO_CHANGE, t.cmdline, NULL, NULL, NULL,
                                            desc->account ? t.account : NULL, NULL, t.display))
        r = scm_fail("change the service");
    if (r == DE_OK)
        r = apply_config2(svc, desc, &t);
    if (svc)
        CloseServiceHandle(svc);
    if (scm)
        CloseServiceHandle(scm);
    wtext_free(a, &t);
    return r;
}

de_result de_backend_service_uninstall(const char *name) {
    if (!name_ok(name))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "service uninstall: bad service name");
    const de_allocator *a = de_heap_allocator();
    size_t nb = 0;
    wchar_t *wname = widen(a, name, &nb);
    if (!wname)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "service uninstall: no memory");
    de_result r = DE_OK;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc = NULL;
    if (!scm)
        r = scm_fail("open the service control manager");
    if (r == DE_OK) {
        svc = OpenServiceW(scm, wname, DELETE | SERVICE_QUERY_STATUS);
        if (!svc)
            r = scm_fail("open the service");
    }
    if (r == DE_OK) {
        SERVICE_STATUS st;
        if (QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED)
            r = DE_FAIL(DE_ERR_BUSY, "service uninstall: stop %s first", name);
    }
    if (r == DE_OK && !DeleteService(svc))
        r = scm_fail("delete the service");
    if (svc)
        CloseServiceHandle(svc);
    if (scm)
        CloseServiceHandle(scm);
    a->free(a->user, wname, nb);
    return r;
}

#else

/* ---------- POSIX: signals ---------- */

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static de_result run_platform(const de_backend_service_desc *d) {
    struct sigaction sa, old_term, old_int;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, &old_term);
    (void)sigaction(SIGINT, &sa, &old_int);
    const de_result r = run_loop(d, NULL);
    (void)sigaction(SIGTERM, &old_term, NULL);
    (void)sigaction(SIGINT, &old_int, NULL);
    return r;
}

de_result de_backend_service_install(const de_backend_service_install_desc *desc) {
    (void)desc;
    return DE_FAIL(DE_ERR_UNSUPPORTED,
                   "service install: Windows only; use a systemd unit with Restart=on-failure");
}

de_result de_backend_service_reconfigure(const de_backend_service_install_desc *desc) {
    (void)desc;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "service reconfigure: Windows only");
}

de_result de_backend_service_uninstall(const char *name) {
    (void)name;
    return DE_FAIL(DE_ERR_UNSUPPORTED, "service uninstall: Windows only");
}

#endif

de_result de_backend_service_run(const de_backend_service_desc *desc) {
    DE_TRY(check_desc(desc));
    if (!claim_run())
        return DE_FAIL(DE_ERR_BUSY, "de_backend_service_run: a service loop is already running");
    clear_stop();
    const de_result r = run_platform(desc);
    release_run();
    return r;
}
