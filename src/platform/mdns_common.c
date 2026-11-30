/* mdns_common.c: name and type checks, TXT record helpers and the system backend entry point,
 * shared by every DNS-SD backend (DENG-1088). */
#include "platform/mdns_internal.h"

#include <string.h>

static bool de__mdns_lower(char c) { return c >= 'a' && c <= 'z'; }
static bool de__mdns_digit(char c) { return c >= '0' && c <= '9'; }
static bool de__mdns_alpha(char c) { return de__mdns_lower((char)(c | 0x20)); }

bool de_mdns_type_valid(const char *type) {
    if (type == NULL || type[0] != '_')
        return false;
    size_t n = 0;
    bool letter = false;
    const char *p = type + 1;
    for (; p[n] != '\0' && p[n] != '.'; n++) {
        char c = p[n];
        if (!(de__mdns_alpha(c) || de__mdns_digit(c) || c == '-'))
            return false;
        letter = letter || de__mdns_alpha(c);
    }
    if (n == 0 || n > 15 || !letter || p[0] == '-' || p[n - 1] == '-')
        return false;
    return strcmp(p + n, "._udp") == 0 || strcmp(p + n, "._tcp") == 0;
}

bool de_mdns_name_valid(const char *name) {
    if (name == NULL)
        return false;
    size_t n = strlen(name);
    if (n == 0 || n > DE_MDNS_NAME_MAX)
        return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || c == '.' || c == '\\')
            return false;
    }
    return true;
}

bool de_mdns_txt_valid(const u8 *txt, u32 len) {
    if (len == 0)
        return true;
    if (txt == NULL || len > DE_MDNS_TXT_MAX)
        return false;
    u32 i = 0;
    while (i < len) {
        u32 n = txt[i];
        if (n > len - i - 1)
            return false;
        i += 1 + n;
    }
    return true;
}

static bool de__mdns_key_ok(const char *key) {
    size_t n = strlen(key);
    if (n == 0 || n > 9)
        return false;
    for (size_t i = 0; i < n; i++)
        if (!(de__mdns_lower(key[i]) || de__mdns_digit(key[i]) || key[i] == '-'))
            return false;
    return true;
}

de_result de_mdns_txt_add(u8 *buf, u32 cap, u32 *len, const char *key, const char *value) {
    if (buf == NULL || len == NULL || key == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_mdns_txt_add: NULL argument");
    if (!de__mdns_key_ok(key))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_mdns_txt_add: bad key");
    size_t kn = strlen(key);
    size_t vn = 0;
    if (value != NULL) {
        vn = strlen(value);
        for (size_t i = 0; i < vn; i++)
            if ((unsigned char)value[i] < 0x20 || (unsigned char)value[i] > 0x7e)
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                               "de_mdns_txt_add: value for '%s' is not printable ASCII", key);
    }
    size_t body = kn + (value != NULL ? 1 + vn : 0);
    if (body > 255 || *len > cap || (size_t)(cap - *len) < 1 + body)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_mdns_txt_add: no room for '%s'", key);
    u8 *o = buf + *len;
    o[0] = (u8)body;
    memcpy(o + 1, key, kn);
    if (value != NULL) {
        o[1 + kn] = '=';
        if (vn > 0)
            memcpy(o + 2 + kn, value, vn);
    }
    *len += (u32)(1 + body);
    return DE_OK;
}

bool de_mdns_txt_find(const u8 *txt, u32 len, const char *key, de_str *out) {
    if (key == NULL || !de_mdns_txt_valid(txt, len) || len == 0)
        return false;
    size_t kn = strlen(key);
    if (kn == 0)
        return false;
    u32 i = 0;
    while (i < len) {
        u32 n = txt[i];
        const u8 *s = txt + i + 1;
        i += 1 + n;
        if (n < kn || (n > kn && s[kn] != '='))
            continue;
        bool same = true;
        for (size_t k = 0; k < kn && same; k++) {
            char a = (char)s[k], b = key[k];
            if (a >= 'A' && a <= 'Z')
                a = (char)(a | 0x20);
            if (b >= 'A' && b <= 'Z')
                b = (char)(b | 0x20);
            same = a == b;
        }
        if (!same)
            continue;
        if (out != NULL) {
            out->ptr = n > kn ? (const char *)s + kn + 1 : "";
            out->len = n > kn ? n - kn - 1 : 0;
        }
        return true;
    }
    return false;
}

de_result de__mdns_service_check(const de_mdns_service *svc) {
    if (svc == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: service is NULL");
    if (!de_mdns_name_valid(svc->name))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: bad instance name");
    if (!de_mdns_type_valid(svc->type))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: bad service type");
    if (svc->port == 0)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: port is 0");
    if ((svc->txt == NULL && svc->txt_len != 0) || !de_mdns_txt_valid(svc->txt, svc->txt_len))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: bad TXT record");
    return DE_OK;
}

de_result de_mdns_system_create(const de_allocator *allocator, de_mdns_backend *out) {
    if (out == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_mdns_system_create: out is NULL");
    memset(out, 0, sizeof *out);
    return de__mdns_system_create(allocator != NULL ? allocator : de_heap_allocator(), out);
}

void de_mdns_backend_destroy(de_mdns_backend *b) {
    if (b == NULL)
        return;
    if (b->destroy != NULL)
        b->destroy(b->user);
    memset(b, 0, sizeof *b);
}
