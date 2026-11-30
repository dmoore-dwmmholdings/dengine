/* de_backend secrets: the Windows ACL rules and the OS secret store (DENG-1074, DENG-1054,
 * Disegno DBE-R31).
 *
 * DBE-R31.AC2 acl_*: the Windows secret-file rules (de__secret_acl_check) run here on synthetic
 * ACL facts on every host, so a file another account can read is refused. win_file_*: the same
 * rules on real files and ACLs (Windows only; needs a native Windows run).
 * store_*: the OS secret store reader. The Keychain round trip uses a temporary keychain file and
 * never the login keychain; it runs only with DE_TEST_KEYCHAIN=1, because creating a keychain
 * adds it to the user's keychain search list until the test deletes it again. */
#define _CRT_SECURE_NO_WARNINGS /* fopen, strcpy in the Windows tests */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/backend_internal.h"
#include "de_test.h"

/* ---------- Windows ACL rules on synthetic facts (every host) ---------- */

static de__secret_acl_facts good_facts(const de__secret_ace *aces, u32 n) {
    de__secret_acl_facts f;
    memset(&f, 0, sizeof f);
    f.owner_known = true;
    f.owner = DE__SECRET_SID_SELF;
    f.has_dacl = true;
    f.aces = aces;
    f.ace_count = n;
    return f;
}

static de__secret_ace ace(de__secret_ace_kind kind, de__secret_sid sid) {
    de__secret_ace a;
    memset(&a, 0, sizeof a);
    a.kind = kind;
    a.sid = sid;
    a.mask = 0x001200a9u; /* FILE_GENERIC_READ | FILE_EXECUTE */
    return a;
}

static void expect_refused(const de__secret_acl_facts *f, const char *reason) {
    EXPECT_EQ(de__secret_acl_check("C:\\de\\signing.key", f), DE_ERR_INVALID_ARGUMENT);
    const de_error *e = de_error_last();
    EXPECT_TRUE(e != NULL);
    if (e) {
        EXPECT_TRUE(strstr(e->message, "C:\\de\\signing.key") != NULL);
        EXPECT_TRUE(strstr(e->message, reason) != NULL);
    }
    de_error_clear();
}

TEST(backend_secrets, acl_owner_system_admins_only_passes) {
    const de__secret_ace aces[] = {
        ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_SELF),
        ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_SYSTEM),
        ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_ADMINS),
    };
    const de__secret_acl_facts f = good_facts(aces, 3);
    EXPECT_EQ(de__secret_acl_check("C:\\de\\signing.key", &f), DE_OK);
    const de__secret_acl_facts only_self = good_facts(aces, 1);
    EXPECT_EQ(de__secret_acl_check("C:\\de\\signing.key", &only_self), DE_OK);
}

TEST(backend_secrets, acl_other_account_is_refused) {
    const de__secret_sid others[] = {DE__SECRET_SID_OTHER};
    for (u32 i = 0; i < sizeof others / sizeof others[0]; ++i) {
        const de__secret_ace aces[] = {
            ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_SELF),
            ace(DE__SECRET_ACE_ALLOW, others[i]), /* Everyone, Users, Authenticated Users... */
        };
        const de__secret_acl_facts f = good_facts(aces, 2);
        expect_refused(&f, "readable by other accounts");
    }
}

TEST(backend_secrets, acl_wrong_owner_is_refused) {
    const de__secret_ace aces[] = {ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_SELF)};
    const de__secret_sid owners[] = {DE__SECRET_SID_ADMINS, DE__SECRET_SID_SYSTEM,
                                     DE__SECRET_SID_OTHER};
    for (u32 i = 0; i < 3; ++i) {
        de__secret_acl_facts f = good_facts(aces, 1);
        f.owner = owners[i];
        expect_refused(&f, "not owned by the service account");
    }
    de__secret_acl_facts unknown = good_facts(aces, 1);
    unknown.owner_known = false;
    expect_refused(&unknown, "owner is unknown");
}

TEST(backend_secrets, acl_null_dacl_is_refused) {
    de__secret_acl_facts f = good_facts(NULL, 0);
    f.has_dacl = false;
    expect_refused(&f, "has no DACL");
}

TEST(backend_secrets, acl_reparse_point_and_directory_are_refused) {
    const de__secret_ace aces[] = {ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_SELF)};
    de__secret_acl_facts f = good_facts(aces, 1);
    f.reparse_point = true;
    expect_refused(&f, "reparse point");
    f = good_facts(aces, 1);
    f.directory = true;
    expect_refused(&f, "not a regular file");
}

TEST(backend_secrets, acl_unexpected_ace_type_is_refused) {
    const de__secret_ace aces[] = {
        ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_SELF),
        ace(DE__SECRET_ACE_OTHER, DE__SECRET_SID_SELF), /* object or callback ACE */
    };
    const de__secret_acl_facts f = good_facts(aces, 2);
    expect_refused(&f, "unexpected type");
    const de__secret_acl_facts bad = good_facts(NULL, 2); /* count without entries */
    expect_refused(&bad, "bad ACL");
}

TEST(backend_secrets, acl_deny_and_inherit_only_entries_pass) {
    de__secret_ace inherit = ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_OTHER);
    inherit.inherit_only = true; /* applies to children, never to the file */
    const de__secret_ace aces[] = {
        ace(DE__SECRET_ACE_DENY, DE__SECRET_SID_OTHER),
        ace(DE__SECRET_ACE_ALLOW, DE__SECRET_SID_SELF),
        inherit,
    };
    const de__secret_acl_facts f = good_facts(aces, 3);
    EXPECT_EQ(de__secret_acl_check("C:\\de\\signing.key", &f), DE_OK);
}

TEST(backend_secrets, acl_bad_arguments_are_refused) {
    const de__secret_acl_facts f = good_facts(NULL, 0);
    EXPECT_EQ(de__secret_acl_check(NULL, &f), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de__secret_acl_check("x", NULL), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

TEST(backend_secrets, trim_strips_only_trailing_newlines) {
    const u8 a[] = {'k', '\r', '\n', 'x', '\n', '\r', '\n'};
    EXPECT_EQ(de__secret_trim(a, sizeof a), 4u);
    EXPECT_EQ(de__secret_trim(a, 0), 0u);
    const u8 b[] = {'\n', '\n'};
    EXPECT_EQ(de__secret_trim(b, 2), 0u);
}

/* ---------- OS secret store ---------- */

TEST(backend_secrets, store_bad_arguments_are_refused) {
    u8 buf[64];
    u32 len = 9;
    EXPECT_EQ(de_backend_secret_store_read(NULL, buf, sizeof buf, &len), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(len, 0u);
    EXPECT_EQ(de_backend_secret_store_read("x", NULL, sizeof buf, &len), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(de_backend_secret_store_read("x", buf, sizeof buf, NULL), DE_ERR_INVALID_ARGUMENT);
    de_error_clear();
}

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_OSX

#include <unistd.h>

#include <Security/Security.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

TEST(backend_secrets, store_keychain_round_trip_in_temporary_keychain) {
    const char *opt = getenv("DE_TEST_KEYCHAIN");
    if (!opt || strcmp(opt, "1") != 0) {
        SKIP("set DE_TEST_KEYCHAIN=1 to run (creates and deletes a temporary keychain file)");
        return;
    }
    const char *dir = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof path, "%s/de_secret_%ld.keychain-db", dir && dir[0] ? dir : "/tmp",
             (long)getpid());
    remove(path);
    static const char pw[] = "de-test-keychain-password";
    SecKeychainRef kc = NULL;
    /* promptUser false with a password: no dialog. */
    ASSERT_EQ((int)SecKeychainCreate(path, (UInt32)strlen(pw), pw, false, NULL, &kc), 0);
    ASSERT_TRUE(kc != NULL);
    static const char svc[] = "com.dwmm.dengine.test.signing";
    static const char acct[] = "de_backend";
    static const char key[] = "0123456789abcdef0123456789abcdef-test\n";
    const OSStatus add =
        SecKeychainAddGenericPassword(kc, (UInt32)strlen(svc), svc, (UInt32)strlen(acct), acct,
                                      (UInt32)strlen(key), key, NULL);
    EXPECT_EQ((int)add, 0);

    u8 buf[64];
    u32 len = 0;
    EXPECT_EQ(de__secret_keychain_read(path, svc, buf, sizeof buf, &len), DE_OK);
    EXPECT_EQ(len, (u32)strlen(key) - 1u); /* trailing newline stripped */
    EXPECT_TRUE(memcmp(buf, key, len) == 0);

    EXPECT_EQ(de__secret_keychain_read(path, svc, buf, 8, &len), DE_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(len, 0u);
    const de_error *e = de_error_last();
    EXPECT_TRUE(e && strstr(e->message, "0123456789") == NULL); /* never the content */
    EXPECT_EQ(de__secret_keychain_read(path, "com.dwmm.dengine.test.absent", buf, sizeof buf,
                                       &len),
              DE_ERR_NOT_FOUND);
    de_error_clear();

    EXPECT_EQ((int)SecKeychainDelete(kc), 0);
    CFRelease(kc);
    remove(path);
}

#pragma clang diagnostic pop

#endif

#if defined(_WIN32)

/* ---------- Windows: real files and ACLs (needs a native Windows run) ---------- */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

static bool win_temp_path(char *out, DWORD cap, const char *name) {
    char dir[MAX_PATH];
    const DWORD n = GetTempPathA((DWORD)sizeof dir, dir);
    if (n == 0 || n >= sizeof dir) return false;
    return snprintf(out, cap, "%sde_secret_%lu_%s", dir, (unsigned long)GetCurrentProcessId(),
                    name) < (int)cap;
}

/* Writes `text` to `path` and gives it a protected DACL from SDDL (no inherited entries). */
static bool win_write_with_sddl(const char *path, const char *text, const char *sddl) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fputs(text, f);
    fclose(f);
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL))
        return false;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = NULL;
    const bool ok = GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present &&
                    SetNamedSecurityInfoA((LPSTR)path, SE_FILE_OBJECT,
                                          DACL_SECURITY_INFORMATION |
                                              PROTECTED_DACL_SECURITY_INFORMATION,
                                          NULL, NULL, dacl, NULL) == ERROR_SUCCESS;
    LocalFree(sd);
    return ok;
}

/* SDDL for the current user: "D:P(A;;FA;;;<user SID>)..." needs the SID string. */
static bool win_self_sid(char *out, size_t cap) {
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    union {
        TOKEN_USER tu;
        u8 b[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } u;
    DWORD n = 0;
    const BOOL ok = GetTokenInformation(tok, TokenUser, &u, (DWORD)sizeof u, &n);
    CloseHandle(tok);
    LPSTR s = NULL;
    if (!ok || !ConvertSidToStringSidA(u.tu.User.Sid, &s)) return false;
    const bool fits = strlen(s) < cap;
    if (fits)
        strcpy(out, s);
    LocalFree(s);
    return fits;
}

TEST(backend_secrets, win_file_owner_system_admins_only_is_read) {
    char sid[256], sddl[512], path[MAX_PATH + 64];
    ASSERT_TRUE(win_self_sid(sid, sizeof sid));
    ASSERT_TRUE(win_temp_path(path, sizeof path, "ok.key"));
    snprintf(sddl, sizeof sddl, "D:P(A;;FA;;;%s)(A;;FA;;;SY)(A;;FA;;;BA)", sid);
    ASSERT_TRUE(win_write_with_sddl(path, "s3cr3t-signing-key\r\n", sddl));
    u8 buf[64];
    u32 len = 0;
    /* The creator owns the file, unless it is an administrator whose default owner is BA. */
    const de_result r = de_backend_secret_file_read(path, buf, sizeof buf, &len);
    if (r == DE_OK) {
        EXPECT_EQ(len, 18u);
        EXPECT_TRUE(memcmp(buf, "s3cr3t-signing-key", 18) == 0);
    } else {
        const de_error *e = de_error_last();
        EXPECT_TRUE(e && strstr(e->message, "not owned by the service account") != NULL);
    }
    de_error_clear();
    DeleteFileA(path);
}

TEST(backend_secrets, win_file_readable_by_users_is_refused) {
    char sid[256], sddl[512], path[MAX_PATH + 64];
    ASSERT_TRUE(win_self_sid(sid, sizeof sid));
    ASSERT_TRUE(win_temp_path(path, sizeof path, "leaky.key"));
    const char *others[] = {"WD", "BU", "AU"}; /* Everyone, Users, Authenticated Users */
    for (u32 i = 0; i < 3; ++i) {
        snprintf(sddl, sizeof sddl, "D:P(A;;FA;;;%s)(A;;FR;;;%s)", sid, others[i]);
        ASSERT_TRUE(win_write_with_sddl(path, "s3cr3t-signing-key", sddl));
        u8 buf[64];
        u32 len = 5;
        EXPECT_EQ(de_backend_secret_file_read(path, buf, sizeof buf, &len),
                  DE_ERR_INVALID_ARGUMENT);
        EXPECT_EQ(len, 0u);
        const de_error *e = de_error_last();
        EXPECT_TRUE(e && strstr(e->message, "s3cr3t") == NULL);
        de_error_clear();
    }
    DeleteFileA(path);
}

TEST(backend_secrets, win_file_missing_is_not_found) {
    u8 buf[64];
    u32 len = 7;
    EXPECT_EQ(de_backend_secret_file_read("C:\\de_backend_no_such_dir\\nope.key", buf, sizeof buf,
                                          &len),
              DE_ERR_NOT_FOUND);
    EXPECT_EQ(len, 0u);
    de_error_clear();
}

TEST(backend_secrets, win_store_missing_item_is_not_found) {
    u8 buf[64];
    u32 len = 7;
    EXPECT_EQ(de_backend_secret_store_read("com.dwmm.dengine.test.absent", buf, sizeof buf, &len),
              DE_ERR_NOT_FOUND);
    EXPECT_EQ(len, 0u);
    de_error_clear();
}

#endif
