/* editor_host_info.c: session.hostInfo (DENG-1226; DIDE protocol 1.40, DIDE-150).
 *
 * `session.hostInfo {}` names the machine and process the engine runs as: os, arch, pid, hostname
 * and the absolute paths of the executable and the working directory. DIDE shows it for a remote
 * session (a Steam Deck over an ssh tunnel). It reads no world state, so it answers in every
 * world mode and is never refused while busy. A value the platform cannot give is an empty string.
 * The capability is always offered. */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
/* Legacy windows.h macros; the protocol structs have fields called near and far (C2208). */
#undef near
#undef far
#else
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif
#include "host/editor/editor_internal.h"

#include <stdio.h>
#include <string.h>

#define HI_CAP "session.hostInfo"

#if defined(_WIN32)
static void hi_utf8(const wchar_t *w, char *out, size_t cap) {
    out[0] = '\0';
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) == 0)
        out[0] = '\0';
}
#endif

void de__ed_host_info_fill(de__ed_host_info *h) {
    memset(h, 0, sizeof *h);
#if defined(_WIN32)
    h->os = "windows";
#elif defined(__APPLE__)
    h->os = "macos";
#else
    h->os = "linux";
#endif
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
    h->arch = "aarch64";
#else
    h->arch = "x86_64";
#endif
#if defined(_WIN32)
    h->pid = (u32)GetCurrentProcessId();
    wchar_t wbuf[DE__ED_HOST_PATH_MAX];
    DWORD n = DE__ED_HOST_PATH_MAX;
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD name_n = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(name, &name_n))
        hi_utf8(name, h->hostname, sizeof h->hostname);
    n = GetModuleFileNameW(NULL, wbuf, DE__ED_HOST_PATH_MAX);
    if (n > 0 && n < DE__ED_HOST_PATH_MAX)
        hi_utf8(wbuf, h->executable, sizeof h->executable);
    n = GetCurrentDirectoryW(DE__ED_HOST_PATH_MAX, wbuf);
    if (n > 0 && n < DE__ED_HOST_PATH_MAX)
        hi_utf8(wbuf, h->working_dir, sizeof h->working_dir);
#else
    h->pid = (u32)getpid();
    if (gethostname(h->hostname, sizeof h->hostname - 1) != 0)
        h->hostname[0] = '\0';
#if defined(__APPLE__)
    char raw[DE__ED_HOST_PATH_MAX];
    uint32_t raw_n = (uint32_t)sizeof raw;
    if (_NSGetExecutablePath(raw, &raw_n) == 0) {
        if (realpath(raw, h->executable) == NULL)
            snprintf(h->executable, sizeof h->executable, "%s", raw);
    }
#else
    const ssize_t n = readlink("/proc/self/exe", h->executable, sizeof h->executable - 1);
    if (n > 0)
        h->executable[n] = '\0';
    else
        h->executable[0] = '\0';
#endif
    if (getcwd(h->working_dir, sizeof h->working_dir) == NULL)
        h->working_dir[0] = '\0';
#endif
}

static void on_host_info(de__editor *ed, const de_ep_request *req, de_ep_arena *a,
                         mpack_writer_t *w) {
    (void)ed;
    (void)a;
    static de__ed_host_info h; /* the response is written before this returns */
    de__ed_host_info_fill(&h);
    const de_ep_session_host_info out = {
        .os = de_ep_cstr(h.os),
        .arch = de_ep_cstr(h.arch),
        .pid = h.pid,
        .hostname = de_ep_cstr(h.hostname),
        .executable = de_ep_cstr(h.executable),
        .working_dir = de_ep_cstr(h.working_dir),
    };
    de_ep_write_response_session_host_info(w, req->id, &out);
}

void de__ed_host_info_register(de__editor *ed) {
    de__ed_add_capability(ed, HI_CAP);
    de__ed_on(ed, DE_EP_METHOD_SESSION_HOST_INFO, on_host_info);
}
