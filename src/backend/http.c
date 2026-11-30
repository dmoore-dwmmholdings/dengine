/* http.c: strict HTTP/1.1 request-head parser (DENG-938, DBE-R1). Pure functions over a byte
 * buffer, so they are tested without sockets. The rules are RFC 9112 with the lenient parts
 * refused: every line ends in CRLF, no obs-fold, no whitespace before the colon, one Host, a
 * Content-Length of digits only, and no Transfer-Encoding (a proxy forwards fixed-length bodies;
 * chunked bodies are 501). */
#include "backend/backend_internal.h"

#include <string.h>

static bool is_tchar(unsigned char c) {
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
        return true;
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+': case '-':
    case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
    default:
        return false;
    }
}

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ieq(de_str a, const char *b) {
    const size_t n = strlen(b);
    if (a.len != n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (lower(a.ptr[i]) != lower(b[i]))
            return false;
    }
    return true;
}

/* True when the comma-separated header value holds the token `tok` (case-insensitive). */
static bool has_token(de_str v, const char *tok) {
    size_t i = 0;
    while (i < v.len) {
        while (i < v.len && (v.ptr[i] == ' ' || v.ptr[i] == '\t' || v.ptr[i] == ','))
            i++;
        const size_t s = i;
        while (i < v.len && v.ptr[i] != ',')
            i++;
        size_t e = i;
        while (e > s && (v.ptr[e - 1] == ' ' || v.ptr[e - 1] == '\t'))
            e--;
        if (e > s && ieq((de_str){v.ptr + s, e - s}, tok))
            return true;
    }
    return false;
}

static int method_of(de_str m) {
    static const char *const names[DE_BACKEND_METHOD_COUNT_] = {"GET", "POST", "PUT", "PATCH",
                                                                "DELETE"};
    for (int i = 0; i < DE_BACKEND_METHOD_COUNT_; ++i) {
        if (de_str_eq(m, de_str_from_cstr(names[i])))
            return i;
    }
    return -1;
}

static i64 fail(const char **code, const char *c, int status) {
    if (code)
        *code = c;
    return -(i64)status;
}

i64 de__http_parse_head(const char *buf, size_t len, const de__http_limits *limits,
                        de__http_header *headers, de__http_head *out, const char **code) {
    const size_t max_bytes = limits->max_header_bytes;
    memset(out, 0, sizeof *out);
    out->content_length = -1;
    out->headers = headers;
    if (code)
        *code = NULL;

    /* Find the blank line ending the head, within the byte limit. */
    size_t end = 0;
    bool found = false;
    for (size_t i = 0; i + 3 < len; ++i) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            end = i + 4;
            found = true;
            break;
        }
    }
    if (!found || end > max_bytes) {
        if (len >= max_bytes)
            return fail(code, "headers_too_large", 431);
        /* A bare LF anywhere means the client does not use CRLF: refuse early. */
        for (size_t i = 0; i < len; ++i) {
            if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r'))
                return fail(code, "malformed_request", 400);
        }
        return 0;
    }

    /* Request line: method SP target SP HTTP/1.x CRLF */
    size_t p = 0;
    while (p < end && is_tchar((unsigned char)buf[p]))
        p++;
    if (p == 0 || p >= end || buf[p] != ' ')
        return fail(code, "malformed_request", 400);
    out->method_text = (de_str){buf, p};
    p++;
    const size_t ts = p;
    while (p < end && buf[p] != ' ' && buf[p] != '\r') {
        const unsigned char c = (unsigned char)buf[p];
        if (c <= 0x20 || c >= 0x7F)
            return fail(code, "malformed_request", 400);
        p++;
    }
    if (p == ts || p >= end || buf[p] != ' ')
        return fail(code, "malformed_request", 400);
    out->target = (de_str){buf + ts, p - ts};
    p++;
    if (end - p < 10 || memcmp(buf + p, "HTTP/", 5) != 0)
        return fail(code, "malformed_request", 400);
    if (buf[p + 5] < '0' || buf[p + 5] > '9' || buf[p + 6] != '.' || buf[p + 7] < '0' ||
        buf[p + 7] > '9' || buf[p + 8] != '\r' || buf[p + 9] != '\n')
        return fail(code, "malformed_request", 400);
    if (buf[p + 5] != '1')
        return fail(code, "http_version_not_supported", 505);
    out->minor = buf[p + 7] - '0';
    if (out->minor > 1)
        return fail(code, "http_version_not_supported", 505);
    p += 10;

    out->method = method_of(out->method_text);

    /* Target: origin-form only. */
    if (out->target.ptr[0] != '/')
        return fail(code, "malformed_request", 400);
    const char *q = memchr(out->target.ptr, '?', out->target.len);
    if (q) {
        out->path = (de_str){out->target.ptr, (size_t)(q - out->target.ptr)};
        out->query = (de_str){q + 1, out->target.len - out->path.len - 1};
    } else {
        out->path = out->target;
        out->query = (de_str){out->target.ptr + out->target.len, 0};
    }
    if (memchr(out->target.ptr, '#', out->target.len))
        return fail(code, "malformed_request", 400);

    /* Header fields. */
    u32 count = 0;
    u32 host_count = 0;
    bool has_te = false;
    bool conn_close = false, conn_keep = false;
    de_str expect = {NULL, 0};
    while (p < end) {
        if (buf[p] == '\r' && buf[p + 1] == '\n') {
            p += 2;
            break;
        }
        if (buf[p] == ' ' || buf[p] == '\t')
            return fail(code, "malformed_request", 400); /* obs-fold */
        const size_t ns = p;
        while (p < end && is_tchar((unsigned char)buf[p]))
            p++;
        if (p == ns || buf[p] != ':')
            return fail(code, "malformed_request", 400);
        const de_str name = {buf + ns, p - ns};
        p++;
        while (p < end && (buf[p] == ' ' || buf[p] == '\t'))
            p++;
        const size_t vs = p;
        while (p < end && buf[p] != '\r') {
            const unsigned char c = (unsigned char)buf[p];
            if ((c < 0x20 && c != '\t') || c == 0x7F)
                return fail(code, "malformed_request", 400);
            p++;
        }
        if (p + 1 >= end || buf[p + 1] != '\n')
            return fail(code, "malformed_request", 400);
        size_t ve = p;
        while (ve > vs && (buf[ve - 1] == ' ' || buf[ve - 1] == '\t'))
            ve--;
        const de_str value = {buf + vs, ve - vs};
        p += 2;
        if (count >= limits->max_headers)
            return fail(code, "headers_too_large", 431);
        headers[count].name = name;
        headers[count].value = value;
        count++;

        if (ieq(name, "host")) {
            host_count++;
        } else if (ieq(name, "content-length")) {
            if (out->content_length >= 0 || value.len == 0 || value.len > 18)
                return fail(code, "malformed_request", 400);
            i64 v = 0;
            for (size_t i = 0; i < value.len; ++i) {
                if (value.ptr[i] < '0' || value.ptr[i] > '9')
                    return fail(code, "malformed_request", 400);
                v = v * 10 + (value.ptr[i] - '0');
            }
            out->content_length = v;
        } else if (ieq(name, "transfer-encoding")) {
            has_te = true;
        } else if (ieq(name, "connection")) {
            if (has_token(value, "close"))
                conn_close = true;
            if (has_token(value, "keep-alive"))
                conn_keep = true;
        } else if (ieq(name, "expect")) {
            expect = value;
        }
    }
    out->header_count = count;
    if (host_count != 1)
        return fail(code, "malformed_request", 400);
    if (has_te)
        return fail(code, "transfer_encoding_not_supported", 501);
    if (out->method < 0)
        return fail(code, "method_not_implemented", 501);
    if (expect.ptr) {
        if (!ieq(expect, "100-continue"))
            return fail(code, "expectation_failed", 417);
        out->expect_continue = true;
    }
    if (out->minor == 1)
        out->keep_alive = !conn_close;
    else
        out->keep_alive = conn_keep && !conn_close;
    return (i64)end;
}

de_str de__http_find_header(const de__http_head *h, const char *name) {
    for (u32 i = 0; i < h->header_count; ++i) {
        if (ieq(h->headers[i].name, name))
            return h->headers[i].value;
    }
    return (de_str){NULL, 0};
}

static int hexv(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool de__http_pct_decode(de_str in, char *out, size_t *out_len, bool plus_space) {
    size_t o = 0;
    for (size_t i = 0; i < in.len; ++i) {
        const char c = in.ptr[i];
        if (c == '%') {
            if (in.len - i < 3)
                return false;
            const int h = hexv(in.ptr[i + 1]), l = hexv(in.ptr[i + 2]);
            if (h < 0 || l < 0)
                return false;
            const char d = (char)((h << 4) | l);
            if (d == 0)
                return false;
            out[o++] = d;
            i += 2;
        } else if (c == '+' && plus_space) {
            out[o++] = ' ';
        } else {
            out[o++] = c;
        }
    }
    *out_len = o;
    return true;
}

const char *de__http_reason(u16 status) {
    switch (status) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 410: return "Gone";
    case 411: return "Length Required";
    case 412: return "Precondition Failed";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 417: return "Expectation Failed";
    case 422: return "Unprocessable Content";
    case 428: return "Precondition Required";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported";
    default: return "Status";
    }
}
