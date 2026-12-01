/* Secret files and the OS secret store (DENG-956, DENG-1074, DENG-1054, Disegno DBE-R31).
 *
 * A host keeps signing keys and admin tokens either in the OS secret store or in a file that only
 * the service account can read. de_backend_secret_file_read() is the file path: it refuses a file
 * that another account could read, so a bad deployment fails at start instead of leaking keys.
 * POSIX checks the owner and mode bits; Windows checks the owner and the DACL. The Windows rules
 * (de__secret_acl_check) are portable C over facts read from the file handle, so tests run them on
 * every host. de_backend_secret_store_read() is the store path: Keychain on macOS, Credential
 * Manager on Windows and libsecret on Linux (when built with it). Nothing here ever prompts.
 * Error messages name the path or item and the reason, never the content. */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* O_NOFOLLOW, O_CLOEXEC under -std=c11 */
#endif
#include "backend/backend_internal.h"

#include <string.h>

u32 de__secret_trim(const u8 *buf, u32 len) {
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) len--;
    return len;
}

/* ---------- Windows ACL rules (portable) ---------- */

static const char *sid_name(de__secret_sid s) {
    switch (s) {
    case DE__SECRET_SID_SELF: return "the service account";
    case DE__SECRET_SID_SYSTEM: return "SYSTEM";
    case DE__SECRET_SID_ADMINS: return "Administrators";
    default: return "another account";
    }
}

de_result de__secret_acl_check(const char *path, const de__secret_acl_facts *f) {
    if (!path || !f) return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file: bad argument");
    if (f->reparse_point)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "secret file %s: is a reparse point (link or junction)", path);
    if (f->directory)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: not a regular file", path);
    if (!f->owner_known || f->owner != DE__SECRET_SID_SELF)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "secret file %s: not owned by the service account (owner is %s)", path,
                       f->owner_known ? sid_name(f->owner) : "unknown");
    if (!f->has_dacl)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "secret file %s: has no DACL, so every account can read it", path);
    if (f->ace_count > 0 && !f->aces)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: bad ACL", path);
    for (u32 i = 0; i < f->ace_count; ++i) {
        const de__secret_ace *a = &f->aces[i];
        if (a->kind == DE__SECRET_ACE_DENY) continue; /* only takes access away */
        if (a->kind != DE__SECRET_ACE_ALLOW)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "secret file %s: ACE %u has an unexpected type", path, (unsigned)i);
        if (a->inherit_only) continue; /* applies to children only, never to this file */
        if (a->sid != DE__SECRET_SID_SELF && a->sid != DE__SECRET_SID_SYSTEM &&
            a->sid != DE__SECRET_SID_ADMINS)
            return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                           "secret file %s: readable by other accounts (ACE %u); grant only the "
                           "service account, SYSTEM and Administrators",
                           path, (unsigned)i);
    }
    return DE_OK;
}

static de_result secret_args(const void *a, const u8 *out, u32 *len, const char *what) {
    if (len)
        *len = 0;
    if (!a || !out || !len) return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: bad argument", what);
    return DE_OK;
}

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <wincred.h>

#define SECRET_ACE_MAX 64u

/* UTF-8 to UTF-16; false when it does not fit or is not valid UTF-8. */
static bool to_wide(const char *s, WCHAR *w, int cap) {
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, cap) > 0;
}

typedef union sid_buf {
    SID sid;
    u8 bytes[SECURITY_MAX_SID_SIZE];
} sid_buf;

typedef struct known_sids {
    sid_buf self, system, admins;
} known_sids;

static bool load_known_sids(known_sids *k) {
    union {
        TOKEN_USER tu;
        u8 bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } user;
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    DWORD n = 0;
    const BOOL ok = GetTokenInformation(tok, TokenUser, &user, (DWORD)sizeof user, &n);
    CloseHandle(tok);
    if (!ok || !IsValidSid(user.tu.User.Sid)) return false;
    if (!CopySid((DWORD)sizeof k->self, &k->self, user.tu.User.Sid)) return false;
    DWORD sz = (DWORD)sizeof k->system;
    if (!CreateWellKnownSid(WinLocalSystemSid, NULL, &k->system, &sz)) return false;
    sz = (DWORD)sizeof k->admins;
    if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, &k->admins, &sz)) return false;
    return true;
}

static de__secret_sid classify(const known_sids *k, PSID sid) {
    if (!sid || !IsValidSid(sid)) return DE__SECRET_SID_OTHER;
    /* SELF first: a service running as LocalSystem owns its file as SYSTEM, which is SELF. */
    if (EqualSid(sid, (PSID)&k->self)) return DE__SECRET_SID_SELF;
    if (EqualSid(sid, (PSID)&k->system)) return DE__SECRET_SID_SYSTEM;
    if (EqualSid(sid, (PSID)&k->admins)) return DE__SECRET_SID_ADMINS;
    return DE__SECRET_SID_OTHER;
}

/* Reads the owner and DACL of the open file into `f` (aces has SECRET_ACE_MAX entries). */
static de_result gather_facts(const char *path, HANDLE h, de__secret_acl_facts *f,
                              de__secret_ace *aces) {
    known_sids k;
    if (!load_known_sids(&k))
        return DE_FAIL(DE_ERR_IO, "secret file %s: cannot read the process token", path);
    PSID owner = NULL;
    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    const DWORD err = GetSecurityInfo(h, SE_FILE_OBJECT,
                                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                      &owner, NULL, &dacl, NULL, &sd);
    if (err != ERROR_SUCCESS)
        return DE_FAIL(DE_ERR_IO, "secret file %s: cannot read the security descriptor (%lu)",
                       path, (unsigned long)err);
    de_result r = DE_OK;
    f->owner_known = owner != NULL && IsValidSid(owner);
    f->owner = classify(&k, owner);
    f->has_dacl = dacl != NULL;
    f->aces = aces;
    f->ace_count = 0;
    if (dacl) {
        ACL_SIZE_INFORMATION info;
        if (!GetAclInformation(dacl, &info, (DWORD)sizeof info, AclSizeInformation)) {
            r = DE_FAIL(DE_ERR_IO, "secret file %s: cannot read the DACL", path);
        } else if (info.AceCount > SECRET_ACE_MAX) {
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: DACL has %lu entries", path,
                        (unsigned long)info.AceCount);
        } else {
            for (DWORD i = 0; i < info.AceCount && r == DE_OK; ++i) {
                void *p = NULL;
                if (!GetAce(dacl, i, &p) || !p) {
                    r = DE_FAIL(DE_ERR_IO, "secret file %s: cannot read ACE %lu", path,
                                (unsigned long)i);
                    break;
                }
                const ACE_HEADER *hd = (const ACE_HEADER *)p;
                de__secret_ace *a = &aces[f->ace_count++];
                memset(a, 0, sizeof *a);
                a->inherit_only = (hd->AceFlags & INHERIT_ONLY_ACE) != 0;
                if (hd->AceType == ACCESS_ALLOWED_ACE_TYPE) {
                    const ACCESS_ALLOWED_ACE *aa = (const ACCESS_ALLOWED_ACE *)p;
                    a->kind = DE__SECRET_ACE_ALLOW;
                    a->mask = (u32)aa->Mask;
                    a->sid = classify(&k, (PSID)&aa->SidStart);
                } else if (hd->AceType == ACCESS_DENIED_ACE_TYPE) {
                    const ACCESS_DENIED_ACE *da = (const ACCESS_DENIED_ACE *)p;
                    a->kind = DE__SECRET_ACE_DENY;
                    a->mask = (u32)da->Mask;
                    a->sid = classify(&k, (PSID)&da->SidStart);
                } else {
                    a->kind = DE__SECRET_ACE_OTHER;
                }
            }
        }
    }
    LocalFree(sd);
    return r;
}

de_result de_backend_secret_file_read(const char *path, u8 *out, u32 cap, u32 *len) {
    DE_TRY(secret_args(path, out, len, "secret file"));
    WCHAR wpath[1024];
    if (!to_wide(path, wpath, (int)(sizeof wpath / sizeof wpath[0])))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: bad path", path);
    /* FILE_FLAG_OPEN_REPARSE_POINT opens a link itself instead of its target, so the check below
     * sees it. Every check and the read use this one handle, so the file cannot be swapped. */
    HANDLE h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        return DE_FAIL(e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? DE_ERR_NOT_FOUND
                                                                              : DE_ERR_IO,
                       "secret file %s: cannot open (error %lu)", path, (unsigned long)e);
    }
    BY_HANDLE_FILE_INFORMATION fi;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &fi)) {
        CloseHandle(h);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: not a regular file", path);
    }
    de__secret_ace aces[SECRET_ACE_MAX];
    de__secret_acl_facts f;
    memset(&f, 0, sizeof f);
    f.reparse_point = (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    f.directory = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    de_result r = gather_facts(path, h, &f, aces);
    if (r == DE_OK)
        r = de__secret_acl_check(path, &f);
    if (r != DE_OK) {
        CloseHandle(h);
        return r;
    }
    if (fi.nFileSizeHigh != 0 || fi.nFileSizeLow > cap) {
        CloseHandle(h);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: larger than %u bytes", path,
                       (unsigned)cap);
    }
    const u32 size = (u32)fi.nFileSizeLow;
    u32 got = 0;
    while (got < size) {
        DWORD r1 = 0;
        if (!ReadFile(h, out + got, size - got, &r1, NULL) || r1 == 0) break;
        got += (u32)r1;
    }
    CloseHandle(h);
    if (got != size) {
        SecureZeroMemory(out, cap);
        return DE_FAIL(DE_ERR_IO, "secret file %s: short read", path);
    }
    *len = de__secret_trim(out, got);
    return DE_OK;
}

/* cmdkey and PowerShell store a password as UTF-16LE. When the blob is ASCII text in UTF-16LE,
 * narrow it, so `cmdkey /pass:<text>` gives the same bytes as the text in a file. A random binary
 * key of 32 or more bytes never has every odd byte zero. */
static u32 narrow_utf16_ascii(u8 *b, u32 n) {
    if (n == 0 || (n & 1u)) return n;
    for (u32 i = 0; i < n; i += 2)
        if (b[i + 1] != 0 || b[i] == 0 || b[i] > 0x7e) return n;
    for (u32 i = 0; i < n / 2; ++i) b[i] = b[2 * i];
    SecureZeroMemory(b + n / 2, n / 2);
    return n / 2;
}

de_result de_backend_secret_store_read(const char *name, u8 *out, u32 cap, u32 *len) {
    DE_TRY(secret_args(name, out, len, "secret store"));
    WCHAR wname[512];
    if (!name[0] || !to_wide(name, wname, (int)(sizeof wname / sizeof wname[0])))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: bad item name");
    PCREDENTIALW c = NULL;
    if (!CredReadW(wname, CRED_TYPE_GENERIC, 0, &c)) {
        const DWORD e = GetLastError();
        return DE_FAIL(e == ERROR_NOT_FOUND ? DE_ERR_NOT_FOUND : DE_ERR_IO,
                       "secret store: Credential Manager has no readable item %s (error %lu)",
                       name, (unsigned long)e);
    }
    de_result r = DE_OK;
    if (!c->CredentialBlob || c->CredentialBlobSize == 0) {
        r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: item %s is empty", name);
    } else if (c->CredentialBlobSize > 2u * cap) {
        r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: item %s is larger than %u bytes",
                    name, (unsigned)cap);
    } else {
        u8 tmp[1024];
        const u32 n = (u32)c->CredentialBlobSize;
        if (n > sizeof tmp) {
            r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: item %s is too large", name);
        } else {
            memcpy(tmp, c->CredentialBlob, n);
            const u32 m = de__secret_trim(tmp, narrow_utf16_ascii(tmp, n));
            if (m > cap)
                r = DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                            "secret store: item %s is larger than %u bytes", name, (unsigned)cap);
            else {
                memcpy(out, tmp, m);
                *len = m;
            }
            SecureZeroMemory(tmp, sizeof tmp);
        }
    }
    SecureZeroMemory(c->CredentialBlob, c->CredentialBlobSize);
    CredFree(c);
    return r;
}

#else /* POSIX */

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

de_result de_backend_secret_file_read(const char *path, u8 *out, u32 cap, u32 *len) {
    DE_TRY(secret_args(path, out, len, "secret file"));
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return DE_FAIL(errno == ENOENT ? DE_ERR_NOT_FOUND : DE_ERR_IO,
                       "secret file %s: cannot open (errno %d)", path, errno);
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return DE_FAIL(DE_ERR_IO, "secret file %s: cannot stat", path);
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: not a regular file", path);
    }
    if ((st.st_mode & 077) != 0) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "secret file %s: readable by other accounts (mode %03o); use mode 600",
                       path, (unsigned)(st.st_mode & 0777));
    }
    if (st.st_uid != geteuid()) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "secret file %s: not owned by the service account", path);
    }
    if (st.st_size < 0 || (u64)st.st_size > cap) {
        close(fd);
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret file %s: larger than %u bytes", path,
                       (unsigned)cap);
    }
    u32 got = 0;
    while (got < (u32)st.st_size) {
        ssize_t r = read(fd, out + got, (size_t)st.st_size - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (u32)r;
    }
    close(fd);
    if (got != (u32)st.st_size) {
        memset(out, 0, cap);
        return DE_FAIL(DE_ERR_IO, "secret file %s: short read", path);
    }
    *len = de__secret_trim(out, got);
    return DE_OK;
}

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_OSX

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

/* SecKeychainOpen and the user-interaction switch are deprecated but are the only way to search
 * one keychain file and to make sure a legacy keychain ACL never shows a dialog. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

de_result de__secret_keychain_read(const char *keychain_path, const char *name, u8 *out, u32 cap,
                                   u32 *len) {
    DE_TRY(secret_args(name, out, len, "secret store"));
    if (!name[0]) return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: bad item name");
    CFStringRef svc = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    if (!svc) return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: bad item name");
    CFMutableDictionaryRef q = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    SecKeychainRef kc = NULL;
    CFArrayRef list = NULL;
    de_result r = DE_OK;
    if (!q) {
        CFRelease(svc);
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "secret store: out of memory");
    }
    CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(q, kSecAttrService, svc);
    CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
    CFDictionarySetValue(q, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
    if (keychain_path) {
        if (SecKeychainOpen(keychain_path, &kc) != errSecSuccess || !kc) {
            r = DE_FAIL(DE_ERR_NOT_FOUND, "secret store: cannot open keychain %s", keychain_path);
        } else {
            const void *one[1] = {kc};
            list = CFArrayCreate(NULL, one, 1, &kCFTypeArrayCallBacks);
            if (list)
                CFDictionarySetValue(q, kSecMatchSearchList, list);
            else
                r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "secret store: out of memory");
        }
    }
    CFTypeRef data = NULL;
    if (r == DE_OK) {
        Boolean prev = true;
        const bool have_prev = SecKeychainGetUserInteractionAllowed(&prev) == errSecSuccess;
        SecKeychainSetUserInteractionAllowed(false);
        const OSStatus st = SecItemCopyMatching(q, &data);
        if (have_prev)
            SecKeychainSetUserInteractionAllowed(prev);
        if (st == errSecItemNotFound) {
            r = DE_FAIL(DE_ERR_NOT_FOUND, "secret store: Keychain has no item %s", name);
        } else if (st != errSecSuccess || !data || CFGetTypeID(data) != CFDataGetTypeID()) {
            /* errSecInteractionNotAllowed lands here: a locked keychain or an ACL that would ask. */
            r = DE_FAIL(DE_ERR_IO, "secret store: cannot read Keychain item %s (status %d)", name,
                        (int)st);
        } else {
            const CFIndex n = CFDataGetLength((CFDataRef)data);
            if (n <= 0) {
                r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: item %s is empty", name);
            } else if ((u64)n > cap) {
                r = DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                            "secret store: item %s is larger than %u bytes", name, (unsigned)cap);
            } else {
                memcpy(out, CFDataGetBytePtr((CFDataRef)data), (size_t)n);
                *len = de__secret_trim(out, (u32)n);
            }
        }
    }
    if (data)
        CFRelease(data);
    if (list)
        CFRelease(list);
    if (kc)
        CFRelease(kc);
    CFRelease(q);
    CFRelease(svc);
    return r;
}

#pragma clang diagnostic pop

de_result de_backend_secret_store_read(const char *name, u8 *out, u32 cap, u32 *len) {
    return de__secret_keychain_read(NULL, name, out, cap, len);
}

#elif defined(DE_BACKEND_HAVE_LIBSECRET)

#include <libsecret/secret.h>

/* Matches any item with the attribute service=<name>, whatever schema stored it, so
 * `secret-tool store --label=... service <name>` works. */
static const SecretSchema k_schema = {
    .name = "com.dwmm.dengine.Secret",
    .flags = SECRET_SCHEMA_DONT_MATCH_NAME,
    .attributes = {{"service", SECRET_SCHEMA_ATTRIBUTE_STRING}, {NULL, 0}},
};

de_result de_backend_secret_store_read(const char *name, u8 *out, u32 cap, u32 *len) {
    DE_TRY(secret_args(name, out, len, "secret store"));
    if (!name[0]) return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: bad item name");
    GError *err = NULL;
    /* The sync call never prompts: a locked collection returns NULL instead. */
    gchar *pw = secret_password_lookup_sync(&k_schema, NULL, &err, "service", name, NULL);
    if (err) {
        const int code = err->code;
        g_error_free(err);
        if (pw)
            secret_password_free(pw);
        return DE_FAIL(DE_ERR_IO, "secret store: libsecret cannot read item %s (code %d)", name,
                       code);
    }
    if (!pw) return DE_FAIL(DE_ERR_NOT_FOUND, "secret store: libsecret has no item %s", name);
    const size_t n = strlen(pw);
    de_result r = DE_OK;
    if (n == 0) {
        r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: item %s is empty", name);
    } else if (n > cap) {
        r = DE_FAIL(DE_ERR_INVALID_ARGUMENT, "secret store: item %s is larger than %u bytes", name,
                    (unsigned)cap);
    } else {
        memcpy(out, pw, n);
        *len = de__secret_trim(out, (u32)n);
    }
    secret_password_free(pw); /* clears the memory */
    return r;
}

#else

de_result de_backend_secret_store_read(const char *name, u8 *out, u32 cap, u32 *len) {
    (void)cap;
    DE_TRY(secret_args(name, out, len, "secret store"));
    return DE_FAIL(DE_ERR_UNSUPPORTED,
                   "secret store: not available in this build (Linux needs libsecret-1 at build "
                   "time); use a secret file");
}

#endif

#endif /* POSIX */
