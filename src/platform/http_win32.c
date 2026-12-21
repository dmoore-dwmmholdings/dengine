/* http_win32.c: the HTTPS backend on Windows (WinHTTP), DENG-943, PFL-R89.
 *
 * One WinHTTP session per client: automatic proxy (WPAD and the user's settings, falling back to the
 * default proxy on old systems), TLS 1.2 and 1.3 (TLS 1.2 alone where 1.3 is not known), no
 * cookies, no automatic logon with the user's credentials. Server certificates are checked by
 * WinHTTP against the system store with host name validation; no SECURITY_FLAG_IGNORE_* option is
 * ever set, so an invalid certificate fails with ERROR_WINHTTP_SECURE_FAILURE and friends, which
 * map to DE_HTTP_ERR_TLS.
 *
 * perform() makes one attempt in WinHTTP's synchronous mode on the worker thread. The request
 * handle is attached to the job; abort() closes it from the cancelling thread, which makes the
 * blocked WinHTTP call return (ERROR_WINHTTP_OPERATION_CANCELLED). perform() then sees the handle
 * detached and does not use or close it again. */
#include "platform/http_internal.h"

#include "dengine/de_platform.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <string.h>

#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3 0x00002000
#endif
#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif
#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#endif
#ifndef WINHTTP_DECOMPRESSION_FLAG_ALL
#define WINHTTP_DECOMPRESSION_FLAG_ALL 0x00000003
#endif
#ifndef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
#define WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL 133
#endif
#ifndef WINHTTP_PROTOCOL_FLAG_HTTP2
#define WINHTTP_PROTOCOL_FLAG_HTTP2 0x1
#endif

#define DE__HTTP_WIN_READ_CHUNK 16384u

typedef struct de__http_win {
    de_allocator alloc;
    HINTERNET session;
} de__http_win;

static de_http_error de__http_win_map(DWORD e) {
    switch (e) {
    case ERROR_WINHTTP_OPERATION_CANCELLED:
        return DE_HTTP_ERR_CANCELLED;
    case ERROR_WINHTTP_TIMEOUT:
        return DE_HTTP_ERR_TIMEOUT;
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        return DE_HTTP_ERR_DNS;
    case ERROR_WINHTTP_CANNOT_CONNECT:
        return DE_HTTP_ERR_CONNECT;
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
    case ERROR_WINHTTP_SECURE_CHANNEL_ERROR:
    case ERROR_WINHTTP_SECURE_INVALID_CERT:
    case ERROR_WINHTTP_SECURE_CERT_REVOKED:
    case ERROR_WINHTTP_SECURE_CERT_WRONG_USAGE:
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:
        return DE_HTTP_ERR_TLS;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return DE_HTTP_ERR_OUT_OF_MEMORY;
    case ERROR_WINHTTP_CONNECTION_ERROR:
    default:
        return DE_HTTP_ERR_NETWORK;
    }
}

/* UTF-8 → UTF-16, NUL-terminated, from the backend's allocator. `*out_bytes` is the block size. */
static WCHAR *de__http_win_wide(de__http_win *w, const char *s, size_t len, size_t *out_bytes) {
    *out_bytes = 0;
    if (len > 0x7fffffffu)
        return NULL;
    int n = len ? MultiByteToWideChar(CP_UTF8, 0, s, (int)len, NULL, 0) : 0;
    if (len && n <= 0)
        return NULL;
    size_t bytes = ((size_t)n + 1u) * sizeof(WCHAR);
    WCHAR *out = DE_ALLOC(&w->alloc, bytes, DE_ALIGNOF(WCHAR), DE_MEM_NET);
    if (out == NULL)
        return NULL;
    if (n)
        MultiByteToWideChar(CP_UTF8, 0, s, (int)len, out, n);
    out[n] = 0;
    *out_bytes = bytes;
    return out;
}

/* UTF-16 → UTF-8, NUL-terminated. */
static char *de__http_win_narrow(de__http_win *w, const WCHAR *s, size_t *out_bytes) {
    *out_bytes = 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
    if (n <= 0)
        return NULL;
    char *out = DE_ALLOC(&w->alloc, (size_t)n, 1, DE_MEM_NET);
    if (out == NULL)
        return NULL;
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out, n, NULL, NULL);
    *out_bytes = (size_t)n;
    return out;
}

/* Raw "Status-Line\r\nName: value\r\n…\r\n\r\n" → job headers. False when memory ran out. */
static bool de__http_win_headers(de__http_job *job, const char *raw) {
    const char *line = strstr(raw, "\r\n");
    if (line == NULL)
        return true;
    line += 2;
    while (*line != '\0') {
        const char *end = strstr(line, "\r\n");
        size_t len = end ? (size_t)(end - line) : strlen(line);
        const char *colon = memchr(line, ':', len);
        if (colon != NULL && colon != line) {
            const char *v = colon + 1;
            const char *vend = line + len;
            while (v < vend && (*v == ' ' || *v == '\t'))
                v++;
            while (vend > v && (vend[-1] == ' ' || vend[-1] == '\t'))
                vend--;
            if (!de__http_job_header_add(job, line, (size_t)(colon - line), v, (size_t)(vend - v)))
                return false;
        }
        if (end == NULL)
            break;
        line = end + 2;
    }
    return true;
}

static de_http_error de__http_win_perform(void *user, de__http_job *job) {
    de__http_win *w = user;
    const de__http_job_req *rq = de__http_job_request(job);
    de_http_error result = DE_HTTP_ERR_NETWORK;
    HINTERNET conn = NULL, req = NULL;
    WCHAR *wurl = NULL, *whost = NULL, *wheaders = NULL, *wmethod = NULL;
    size_t wurl_b = 0, whost_b = 0, wheaders_b = 0, wmethod_b = 0;
    char *raw = NULL;
    size_t raw_b = 0;
    WCHAR *wraw = NULL;
    DWORD wraw_b = 0;
    bool attached = false;
    u64 deadline = de_time_now_ns() + (u64)rq->timeout_ms * 1000000ull;

    wurl = de__http_win_wide(w, rq->url, strlen(rq->url), &wurl_b);
    wmethod = de__http_win_wide(w, rq->method_name, strlen(rq->method_name), &wmethod_b);
    if (wurl == NULL || wmethod == NULL) {
        result = DE_HTTP_ERR_OUT_OF_MEMORY;
        goto done;
    }
    URL_COMPONENTS uc;
    memset(&uc, 0, sizeof uc);
    uc.dwStructSize = sizeof uc;
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    uc.dwSchemeLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || uc.lpszHostName == NULL)
        goto done;
    whost_b = ((size_t)uc.dwHostNameLength + 1u) * sizeof(WCHAR);
    whost = DE_ALLOC(&w->alloc, whost_b, DE_ALIGNOF(WCHAR), DE_MEM_NET);
    if (whost == NULL) {
        result = DE_HTTP_ERR_OUT_OF_MEMORY;
        goto done;
    }
    memcpy(whost, uc.lpszHostName, uc.dwHostNameLength * sizeof(WCHAR));
    whost[uc.dwHostNameLength] = 0;
    /* path and query are contiguous in wurl: the object name runs from the path to the end */
    const WCHAR *object = (uc.dwUrlPathLength > 0 && uc.lpszUrlPath) ? uc.lpszUrlPath
                          : (uc.dwExtraInfoLength > 0 && uc.lpszExtraInfo) ? uc.lpszExtraInfo
                                                                           : L"/";
    WCHAR objbuf[2] = {L'/', 0};
    WCHAR *obj_alloc = NULL;
    size_t obj_b = 0;
    if (object == uc.lpszExtraInfo) {
        /* "https://host?q" → "/?q" */
        size_t n = wcslen(object);
        obj_b = (n + 2u) * sizeof(WCHAR);
        obj_alloc = DE_ALLOC(&w->alloc, obj_b, DE_ALIGNOF(WCHAR), DE_MEM_NET);
        if (obj_alloc == NULL) {
            result = DE_HTTP_ERR_OUT_OF_MEMORY;
            goto done;
        }
        obj_alloc[0] = L'/';
        memcpy(obj_alloc + 1, object, (n + 1u) * sizeof(WCHAR));
        object = obj_alloc;
    } else if (object != uc.lpszUrlPath) {
        object = objbuf;
    }

    conn = WinHttpConnect(w->session, whost, uc.nPort, 0);
    if (conn == NULL) {
        result = de__http_win_map(GetLastError());
        if (obj_alloc)
            DE_FREE(&w->alloc, obj_alloc, obj_b);
        goto done;
    }
    req = WinHttpOpenRequest(conn, wmethod, object, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, rq->https ? WINHTTP_FLAG_SECURE : 0);
    if (obj_alloc)
        DE_FREE(&w->alloc, obj_alloc, obj_b);
    if (req == NULL) {
        result = de__http_win_map(GetLastError());
        goto done;
    }
    {
        DWORD v = WINHTTP_DISABLE_COOKIES;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &v, sizeof v);
        v = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
        WinHttpSetOption(req, WINHTTP_OPTION_AUTOLOGON_POLICY, &v, sizeof v);
        v = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(req, WINHTTP_OPTION_DECOMPRESSION, &v, sizeof v); /* Windows 8.1+ */
        /* https never redirects to http (the default policy); a loopback http request does not
         * redirect at all, so it can never leave the machine over plain http. */
        v = rq->https ? WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP
                      : WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &v, sizeof v);
    }
    int connect_ms = (int)rq->connect_timeout_ms;
    int io_ms = (int)rq->timeout_ms;
    WinHttpSetTimeouts(req, connect_ms, connect_ms, io_ms, io_ms);

    if (!de__http_job_attach(job, req)) {
        result = DE_HTTP_ERR_CANCELLED;
        goto done; /* not attached: closed below */
    }
    attached = true;

    /* "Name: value\r\n" for every header */
    size_t hlen = 0;
    for (u32 i = 0; i < rq->header_count; i++)
        hlen += strlen(rq->headers[i].name) + strlen(rq->headers[i].value) + 4;
    size_t hcap = hlen + 1;
    char *hbuf = DE_ALLOC(&w->alloc, hcap, 1, DE_MEM_NET);
    if (hbuf == NULL) {
        result = DE_HTTP_ERR_OUT_OF_MEMORY;
        goto done;
    }
    size_t hp = 0;
    for (u32 i = 0; i < rq->header_count; i++) {
        size_t nl = strlen(rq->headers[i].name), vl = strlen(rq->headers[i].value);
        memcpy(hbuf + hp, rq->headers[i].name, nl);
        hp += nl;
        hbuf[hp++] = ':';
        hbuf[hp++] = ' ';
        memcpy(hbuf + hp, rq->headers[i].value, vl);
        hp += vl;
        hbuf[hp++] = '\r';
        hbuf[hp++] = '\n';
    }
    hbuf[hp] = '\0';
    wheaders = de__http_win_wide(w, hbuf, hp, &wheaders_b);
    DE_FREE(&w->alloc, hbuf, hcap);
    if (wheaders == NULL) {
        result = DE_HTTP_ERR_OUT_OF_MEMORY;
        goto done;
    }

    if (!WinHttpSendRequest(req, hp ? wheaders : WINHTTP_NO_ADDITIONAL_HEADERS,
                            hp ? (DWORD)-1L : 0, rq->body_len ? (LPVOID)rq->body : NULL,
                            rq->body_len, rq->body_len, 0) ||
        !WinHttpReceiveResponse(req, NULL)) {
        result = de__http_win_map(GetLastError());
        goto done;
    }

    DWORD status = 0, ssize = sizeof status;
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssize,
                             WINHTTP_NO_HEADER_INDEX)) {
        result = de__http_win_map(GetLastError());
        goto done;
    }
    de__http_job_set_status(job, status < 1000u ? (u16)status : 0);

    WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, NULL,
                        &wraw_b, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && wraw_b > 0) {
        wraw = DE_ALLOC(&w->alloc, wraw_b + sizeof(WCHAR), DE_ALIGNOF(WCHAR), DE_MEM_NET);
        if (wraw == NULL) {
            result = DE_HTTP_ERR_OUT_OF_MEMORY;
            goto done;
        }
        DWORD got = wraw_b;
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                wraw, &got, WINHTTP_NO_HEADER_INDEX)) {
            wraw[got / sizeof(WCHAR)] = 0;
            raw = de__http_win_narrow(w, wraw, &raw_b);
            if (raw == NULL || !de__http_win_headers(job, raw)) {
                result = DE_HTTP_ERR_OUT_OF_MEMORY;
                goto done;
            }
        }
    }
    {
        u64 clen = 0;
        DWORD csize = sizeof clen;
        WCHAR cbuf[32];
        csize = sizeof cbuf;
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                cbuf, &csize, WINHTTP_NO_HEADER_INDEX)) {
            for (const WCHAR *q = cbuf; *q >= L'0' && *q <= L'9' && clen < (1ull << 40); q++)
                clen = clen * 10u + (u64)(*q - L'0');
            if (clen > 0 && !de__http_job_body_expect(job, clen)) {
                result = DE_HTTP_ERR_TOO_LARGE;
                goto done;
            }
        }
    }

    u8 chunk[DE__HTTP_WIN_READ_CHUNK];
    for (;;) {
        if (de_time_now_ns() >= deadline) {
            result = DE_HTTP_ERR_TIMEOUT;
            goto done;
        }
        DWORD got = 0;
        if (!WinHttpReadData(req, chunk, sizeof chunk, &got)) {
            result = de__http_win_map(GetLastError());
            goto done;
        }
        if (got == 0)
            break;
        bool big = false;
        if (!de__http_job_body_append(job, chunk, got, &big)) {
            result = big ? DE_HTTP_ERR_TOO_LARGE : DE_HTTP_ERR_OUT_OF_MEMORY;
            goto done;
        }
    }
    result = DE_HTTP_OK;

done:
    if (attached) {
        if (de__http_job_detach(job) == NULL) {
            req = NULL; /* abort() closed it */
            if (result != DE_HTTP_OK)
                result = DE_HTTP_ERR_CANCELLED;
        }
    }
    if (req)
        WinHttpCloseHandle(req);
    if (conn)
        WinHttpCloseHandle(conn);
    if (wraw)
        DE_FREE(&w->alloc, wraw, wraw_b + sizeof(WCHAR));
    if (raw)
        DE_FREE(&w->alloc, raw, raw_b);
    if (wheaders)
        DE_FREE(&w->alloc, wheaders, wheaders_b);
    if (whost)
        DE_FREE(&w->alloc, whost, whost_b);
    if (wmethod)
        DE_FREE(&w->alloc, wmethod, wmethod_b);
    if (wurl)
        DE_FREE(&w->alloc, wurl, wurl_b);
    return result;
}

static void de__http_win_abort(void *user, de__http_job *job, void *native) {
    (void)user;
    (void)job;
    WinHttpCloseHandle((HINTERNET)native);
}

static void de__http_win_destroy(void *user) {
    de__http_win *w = user;
    if (w->session)
        WinHttpCloseHandle(w->session);
    de_allocator a = w->alloc;
    DE_FREE(&a, w, sizeof *w);
}

de_result de__http_backend_create(const de_allocator *a, const de_http_client_desc *desc,
                                  de__http_backend *out) {
    const char *ua = (desc && desc->user_agent) ? desc->user_agent : "DEngine";
    de__http_win *w = DE_NEW(a, de__http_win, DE_MEM_NET);
    if (w == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_http_client_create: WinHTTP backend");
    memset(w, 0, sizeof *w);
    w->alloc = *a;
    size_t wua_b = 0;
    WCHAR *wua = de__http_win_wide(w, ua, strlen(ua), &wua_b);
    if (wua == NULL) {
        DE_FREE(a, w, sizeof *w);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_http_client_create: user agent");
    }
    w->session = WinHttpOpen(wua, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                             WINHTTP_NO_PROXY_BYPASS, 0);
    if (w->session == NULL) /* before Windows 8.1 */
        w->session = WinHttpOpen(wua, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                 WINHTTP_NO_PROXY_BYPASS, 0);
    DE_FREE(a, wua, wua_b);
    if (w->session == NULL) {
        DWORD e = GetLastError();
        DE_FREE(a, w, sizeof *w);
        return DE_FAIL(DE_ERR_INTERNAL, "de_http_client_create: WinHttpOpen failed (%lu)",
                       (unsigned long)e);
    }
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(w->session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols,
                          sizeof protocols)) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        if (!WinHttpSetOption(w->session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols,
                              sizeof protocols)) {
            WinHttpCloseHandle(w->session);
            DE_FREE(a, w, sizeof *w);
            return DE_FAIL(DE_ERR_UNSUPPORTED, "de_http_client_create: TLS 1.2 not available");
        }
    }
    DWORD h2 = WINHTTP_PROTOCOL_FLAG_HTTP2;
    WinHttpSetOption(w->session, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &h2, sizeof h2);
    *out = (de__http_backend){
        .user = w,
        .perform = de__http_win_perform,
        .abort = de__http_win_abort,
        .destroy = de__http_win_destroy,
    };
    return DE_OK;
}
