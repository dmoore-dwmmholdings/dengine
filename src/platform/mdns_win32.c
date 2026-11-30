/* mdns_win32.c: the Windows DNS-SD backend (dnsapi, Windows 10 1809 and later), DENG-1088.
 *
 * DnsServiceRegister, DnsServiceBrowse and DnsServiceResolve call back on system threads. The
 * callbacks only copy what they need into the owning backend's queue, under one process-wide lock;
 * poll() drains the queue on the polling thread and runs the de_mdns callbacks there.
 *
 * Callbacks find their backend through a process-wide table of request keys (the query context is
 * a key, not a pointer), so a callback that arrives after a cancel or after destroy finds no entry
 * and only frees what Windows handed it. A deregistration keeps its table entry, and the service
 * instance it needs, until its completion callback runs, even after destroy.
 *
 * A browse is restarted every DE__MDNS_ROUND_NS. An instance missed by two rounds in a row is LOST
 * (Windows rarely reports a goodbye record, a PTR answer with TTL 0, which is LOST at once). */
#include "platform/mdns_internal.h"

#include <windows.h>
#include <windns.h>

#include <stdio.h>
#include <string.h>

#include "dengine/de_platform.h"

#define DE__MDNS_ADVERTS 8
#define DE__MDNS_BROWSES 8
#define DE__MDNS_INSTANCES 64
#define DE__MDNS_QUEUE 128
#define DE__MDNS_KEYS 256
#define DE__MDNS_PROPS 32
#define DE__MDNS_ROUND_NS 5000000000ull
#define DE__MDNS_WNAME 256

typedef enum de__mdns_key_kind {
    DE__MDNS_KEY_REGISTER = 1,
    DE__MDNS_KEY_DEREGISTER,
    DE__MDNS_KEY_BROWSE,
    DE__MDNS_KEY_RESOLVE
} de__mdns_key_kind;

typedef enum de__mdns_qkind { DE__MDNS_Q_ADD = 1, DE__MDNS_Q_DEL, DE__MDNS_Q_RESOLVED } de__mdns_qkind;

typedef struct de__mdns_qitem {
    de__mdns_qkind kind;
    u64 browse_id;
    char name[DE_MDNS_NAME_MAX + 1];
    char address[DE_MDNS_ADDRESS_MAX];
    u32 txt_len;
    u8 txt[DE_MDNS_TXT_MAX];
} de__mdns_qitem;

struct de__mdns_win;

typedef struct de__mdns_key {
    uintptr_t key; /* 0 = free */
    de__mdns_key_kind kind;
    struct de__mdns_win *owner; /* NULL for a deregistration that outlived its backend */
    u64 browse_id;
    char name[DE_MDNS_NAME_MAX + 1]; /* RESOLVE: the instance */
    PDNS_SERVICE_INSTANCE inst;      /* DEREGISTER: freed by the completion callback */
} de__mdns_key;

static SRWLOCK g_de__mdns_lock = SRWLOCK_INIT;
static de__mdns_key g_de__mdns_keys[DE__MDNS_KEYS];
static uintptr_t g_de__mdns_next_key;

typedef struct de__mdns_advert {
    u64 id;
    uintptr_t key;
    PDNS_SERVICE_INSTANCE inst;
} de__mdns_advert;

typedef struct de__mdns_browse {
    u64 id;
    uintptr_t key; /* the running round's key, 0 when none runs */
    DNS_SERVICE_CANCEL cancel;
    u64 started_ns;
    u32 round;
    WCHAR query[DE__MDNS_WNAME];
    char type[DE_MDNS_TYPE_MAX + 1];
    de_mdns_event_fn fn;
    void *fn_user;
} de__mdns_browse;

typedef struct de__mdns_inst {
    u64 browse_id; /* 0 = free */
    char name[DE_MDNS_NAME_MAX + 1];
    u32 seen_round;
    bool found;
    uintptr_t resolve_key; /* 0 when no resolve runs */
    DNS_SERVICE_CANCEL cancel;
} de__mdns_inst;

typedef struct de__mdns_win {
    const de_allocator *a;
    u64 next_id;
    de__mdns_advert adverts[DE__MDNS_ADVERTS];
    de__mdns_browse browses[DE__MDNS_BROWSES];
    de__mdns_inst inst[DE__MDNS_INSTANCES];
    /* Guarded by g_de__mdns_lock. */
    u32 qn;
    de__mdns_qitem q[DE__MDNS_QUEUE];
    /* Drained copy, used by poll only. */
    de__mdns_qitem work[DE__MDNS_QUEUE];
} de__mdns_win;

/* ---- key table (call with the lock held) ---- */

static uintptr_t de__mdns_key_add(de__mdns_key_kind kind, de__mdns_win *w, u64 browse_id,
                                  const char *name) {
    for (u32 i = 0; i < DE__MDNS_KEYS; i++) {
        de__mdns_key *k = &g_de__mdns_keys[i];
        if (k->key != 0)
            continue;
        memset(k, 0, sizeof *k);
        if (++g_de__mdns_next_key == 0)
            ++g_de__mdns_next_key;
        k->key = g_de__mdns_next_key;
        k->kind = kind;
        k->owner = w;
        k->browse_id = browse_id;
        if (name != NULL)
            snprintf(k->name, sizeof k->name, "%s", name);
        return k->key;
    }
    return 0;
}

static de__mdns_key *de__mdns_key_find(uintptr_t key) {
    for (u32 i = 0; i < DE__MDNS_KEYS && key != 0; i++)
        if (g_de__mdns_keys[i].key == key)
            return &g_de__mdns_keys[i];
    return NULL;
}

static void de__mdns_key_drop(uintptr_t key) {
    de__mdns_key *k = de__mdns_key_find(key);
    if (k != NULL)
        memset(k, 0, sizeof *k);
}

static de__mdns_qitem *de__mdns_q_push(de__mdns_win *w) {
    if (w->qn >= DE__MDNS_QUEUE)
        return NULL; /* full: the item is dropped; the next browse round brings it back */
    de__mdns_qitem *it = &w->q[w->qn++];
    memset(it, 0, sizeof *it);
    return it;
}

/* ---- string helpers ---- */

static bool de__mdns_to_w(const char *s, WCHAR *out, int cap) {
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, out, cap) > 0;
}

static bool de__mdns_from_w(const WCHAR *s, char *out, int cap) {
    return s != NULL && WideCharToMultiByte(CP_UTF8, 0, s, -1, out, cap, NULL, NULL) > 0;
}

/* The instance label of `<label>.<type>.local` (a label with an escaped '.' is not accepted). */
static bool de__mdns_label(const WCHAR *full, char *out) {
    WCHAR label[DE_MDNS_NAME_MAX + 1];
    int n = 0;
    while (full[n] != 0 && full[n] != L'.' && n < (int)DE_MDNS_NAME_MAX) {
        label[n] = full[n];
        n++;
    }
    if (full[n] != L'.' || n == 0)
        return false;
    label[n] = 0;
    return de__mdns_from_w(label, out, DE_MDNS_NAME_MAX + 1) && de_mdns_name_valid(out);
}

/* ---- callbacks (system threads) ---- */

static VOID WINAPI de__mdns_on_register(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
    (void)status;
    PDNS_SERVICE_INSTANCE ours = NULL;
    AcquireSRWLockExclusive(&g_de__mdns_lock);
    de__mdns_key *k = de__mdns_key_find((uintptr_t)ctx);
    if (k != NULL && k->kind == DE__MDNS_KEY_DEREGISTER) {
        ours = k->inst;
        memset(k, 0, sizeof *k);
    }
    ReleaseSRWLockExclusive(&g_de__mdns_lock);
    if (inst != NULL)
        DnsServiceFreeInstance(inst);
    if (ours != NULL)
        DnsServiceFreeInstance(ours);
}

static VOID WINAPI de__mdns_on_browse(DWORD status, PVOID ctx, PDNS_RECORD records) {
    (void)status;
    AcquireSRWLockExclusive(&g_de__mdns_lock);
    de__mdns_key *k = de__mdns_key_find((uintptr_t)ctx);
    if (k != NULL && k->kind == DE__MDNS_KEY_BROWSE && k->owner != NULL) {
        for (const DNS_RECORDW *r = (const DNS_RECORDW *)(const void *)records; r != NULL;
             r = r->pNext) {
            char name[DE_MDNS_NAME_MAX + 1];
            if (r->wType != DNS_TYPE_PTR || r->Data.PTR.pNameHost == NULL ||
                !de__mdns_label(r->Data.PTR.pNameHost, name))
                continue;
            de__mdns_qitem *it = de__mdns_q_push(k->owner);
            if (it == NULL)
                break;
            it->kind = r->dwTtl == 0 ? DE__MDNS_Q_DEL : DE__MDNS_Q_ADD;
            it->browse_id = k->browse_id;
            memcpy(it->name, name, sizeof it->name);
        }
    }
    ReleaseSRWLockExclusive(&g_de__mdns_lock);
    if (records != NULL)
        DnsRecordListFree(records, DnsFreeRecordList);
}

/* Rebuilds an RFC 6763 TXT record from the instance's properties. */
static u32 de__mdns_txt_from(const DNS_SERVICE_INSTANCE *in, u8 *txt) {
    u32 len = 0;
    for (DWORD i = 0; i < in->dwPropertyCount && in->keys != NULL; i++) {
        char key[16], value[256];
        if (!de__mdns_from_w(in->keys[i], key, (int)sizeof key))
            continue;
        const char *v = NULL;
        if (in->values != NULL && in->values[i] != NULL) {
            if (!de__mdns_from_w(in->values[i], value, (int)sizeof value))
                continue;
            v = value;
        }
        if (de_mdns_txt_add(txt, DE_MDNS_TXT_MAX, &len, key, v) != DE_OK)
            de_error_clear();
    }
    return len;
}

static VOID WINAPI de__mdns_on_resolve(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
    AcquireSRWLockExclusive(&g_de__mdns_lock);
    de__mdns_key *k = de__mdns_key_find((uintptr_t)ctx);
    if (k != NULL && k->kind == DE__MDNS_KEY_RESOLVE && k->owner != NULL) {
        de__mdns_qitem *it = de__mdns_q_push(k->owner);
        if (it != NULL) {
            it->kind = DE__MDNS_Q_RESOLVED;
            it->browse_id = k->browse_id;
            memcpy(it->name, k->name, sizeof it->name);
            if (status == ERROR_SUCCESS && inst != NULL &&
                (inst->ip4Address != NULL || inst->ip6Address != NULL)) {
                /* IPv4 is preferred; with none, the IPv6 address (DENG-1111). The system gives
                 * the interface index, which is the scope of a link-local address. */
                de__mdns_ip ip;
                memset(&ip, 0, sizeof ip);
                if (inst->ip4Address != NULL) {
                    ip.family = 4;
                    memcpy(ip.addr, inst->ip4Address, 4);
                } else {
                    ip.family = 6;
                    memcpy(ip.addr, inst->ip6Address->IP6Byte, 16);
                    ip.scope = (u32)inst->dwInterfaceIndex;
                }
                if (!de__mdns_format_address(&ip, (u16)inst->wPort, it->address,
                                             sizeof it->address) ||
                    de__mdns_ip_rank(&ip) == 0)
                    it->address[0] = 0;
                it->txt_len = de__mdns_txt_from(inst, it->txt);
            }
        }
        memset(k, 0, sizeof *k);
    }
    ReleaseSRWLockExclusive(&g_de__mdns_lock);
    if (inst != NULL)
        DnsServiceFreeInstance(inst);
}

/* ---- backend ---- */

static de__mdns_browse *de__mdns_find_browse(de__mdns_win *w, u64 id) {
    for (u32 i = 0; i < DE__MDNS_BROWSES; i++)
        if (id != 0 && w->browses[i].id == id)
            return &w->browses[i];
    return NULL;
}

static de__mdns_inst *de__mdns_find_inst(de__mdns_win *w, u64 browse_id, const char *name) {
    for (u32 i = 0; i < DE__MDNS_INSTANCES; i++)
        if (w->inst[i].browse_id == browse_id && strcmp(w->inst[i].name, name) == 0)
            return &w->inst[i];
    return NULL;
}

static void de__mdns_inst_free(de__mdns_inst *in) {
    if (in->resolve_key != 0) {
        AcquireSRWLockExclusive(&g_de__mdns_lock);
        de__mdns_key_drop(in->resolve_key);
        ReleaseSRWLockExclusive(&g_de__mdns_lock);
        DnsServiceResolveCancel(&in->cancel);
    }
    memset(in, 0, sizeof *in);
}

static de_result de__mdns_advertise(void *user, const de_mdns_service *svc, u64 *out_id) {
    de__mdns_win *w = user;
    de_result r = de__mdns_service_check(svc);
    if (r != DE_OK)
        return r;
    if (out_id == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: out_id is NULL");
    de__mdns_advert *ad = NULL;
    for (u32 i = 0; i < DE__MDNS_ADVERTS && ad == NULL; i++)
        if (w->adverts[i].id == 0)
            ad = &w->adverts[i];
    if (ad == NULL)
        return DE_FAIL(DE_ERR_BUSY, "mdns advertise: %u adverts already", DE__MDNS_ADVERTS);

    char full[DE__MDNS_WNAME];
    WCHAR wfull[DE__MDNS_WNAME], whost[DE__MDNS_WNAME];
    snprintf(full, sizeof full, "%s.%s.local", svc->name, svc->type);
    DWORD hn = DE__MDNS_WNAME - 8;
    if (!de__mdns_to_w(full, wfull, DE__MDNS_WNAME) ||
        !GetComputerNameExW(ComputerNameDnsHostname, whost, &hn))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns advertise: cannot form the instance name");
    wcscat_s(whost, DE__MDNS_WNAME, L".local");

    /* TXT strings to key and value arrays. */
    static const WCHAR empty[1] = {0};
    WCHAR wk[DE__MDNS_PROPS][16], wv[DE__MDNS_PROPS][256];
    PCWSTR keys[DE__MDNS_PROPS], values[DE__MDNS_PROPS];
    DWORD props = 0;
    for (u32 i = 0; i < svc->txt_len && props < DE__MDNS_PROPS;) {
        u32 n = svc->txt[i];
        const char *s = (const char *)svc->txt + i + 1;
        i += 1 + n;
        char kv[256];
        memcpy(kv, s, n);
        kv[n] = 0;
        char *eq = strchr(kv, '=');
        if (eq != NULL)
            *eq = 0;
        if (kv[0] == 0 || !de__mdns_to_w(kv, wk[props], 16))
            continue;
        if (eq != NULL && !de__mdns_to_w(eq + 1, wv[props], 256))
            continue;
        keys[props] = wk[props];
        values[props] = eq != NULL ? wv[props] : empty;
        props++;
    }
    PDNS_SERVICE_INSTANCE inst = DnsServiceConstructInstance(
        wfull, whost, NULL, NULL, svc->port, 0, 0, props, props > 0 ? keys : NULL,
        props > 0 ? values : NULL);
    if (inst == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "mdns advertise: DnsServiceConstructInstance failed");

    AcquireSRWLockExclusive(&g_de__mdns_lock);
    uintptr_t key = de__mdns_key_add(DE__MDNS_KEY_REGISTER, w, 0, NULL);
    ReleaseSRWLockExclusive(&g_de__mdns_lock);
    if (key == 0) {
        DnsServiceFreeInstance(inst);
        return DE_FAIL(DE_ERR_BUSY, "mdns advertise: too many requests in flight");
    }
    DNS_SERVICE_REGISTER_REQUEST req;
    memset(&req, 0, sizeof req);
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.pServiceInstance = inst;
    req.pRegisterCompletionCallback = de__mdns_on_register;
    req.pQueryContext = (PVOID)key;
    DWORD st = DnsServiceRegister(&req, NULL);
    if (st != DNS_REQUEST_PENDING) {
        AcquireSRWLockExclusive(&g_de__mdns_lock);
        de__mdns_key_drop(key);
        ReleaseSRWLockExclusive(&g_de__mdns_lock);
        DnsServiceFreeInstance(inst);
        return DE_FAIL(DE_ERR_NETWORK, "mdns advertise: DnsServiceRegister failed (%lu)",
                       (unsigned long)st);
    }
    ad->id = ++w->next_id;
    ad->key = key;
    ad->inst = inst;
    *out_id = ad->id;
    return DE_OK;
}

static void de__mdns_withdraw(void *user, u64 id) {
    de__mdns_win *w = user;
    for (u32 i = 0; i < DE__MDNS_ADVERTS; i++) {
        de__mdns_advert *ad = &w->adverts[i];
        if (id == 0 || ad->id != id)
            continue;
        AcquireSRWLockExclusive(&g_de__mdns_lock);
        de__mdns_key_drop(ad->key);
        uintptr_t key = de__mdns_key_add(DE__MDNS_KEY_DEREGISTER, NULL, 0, NULL);
        de__mdns_key *k = de__mdns_key_find(key);
        if (k != NULL)
            k->inst = ad->inst;
        ReleaseSRWLockExclusive(&g_de__mdns_lock);
        DNS_SERVICE_REGISTER_REQUEST req;
        memset(&req, 0, sizeof req);
        req.Version = DNS_QUERY_REQUEST_VERSION1;
        req.pServiceInstance = ad->inst;
        req.pRegisterCompletionCallback = de__mdns_on_register;
        req.pQueryContext = (PVOID)key;
        DWORD st = DnsServiceDeRegister(&req, NULL);
        if (st != DNS_REQUEST_PENDING || key == 0) {
            /* No callback is coming (or no key to find): free the instance here. A key with no
             * callback is dropped too. */
            bool ours = true;
            AcquireSRWLockExclusive(&g_de__mdns_lock);
            de__mdns_key *kk = de__mdns_key_find(key);
            if (kk != NULL)
                memset(kk, 0, sizeof *kk);
            else
                ours = key == 0;
            ReleaseSRWLockExclusive(&g_de__mdns_lock);
            if (ours)
                DnsServiceFreeInstance(ad->inst);
        }
        memset(ad, 0, sizeof *ad);
    }
}

static void de__mdns_round(de__mdns_win *w, de__mdns_browse *br, u64 now) {
    if (br->key != 0) {
        AcquireSRWLockExclusive(&g_de__mdns_lock);
        de__mdns_key_drop(br->key);
        ReleaseSRWLockExclusive(&g_de__mdns_lock);
        DnsServiceBrowseCancel(&br->cancel);
        br->key = 0;
    }
    br->round++;
    br->started_ns = now;
    AcquireSRWLockExclusive(&g_de__mdns_lock);
    uintptr_t key = de__mdns_key_add(DE__MDNS_KEY_BROWSE, w, br->id, NULL);
    ReleaseSRWLockExclusive(&g_de__mdns_lock);
    if (key == 0)
        return;
    DNS_SERVICE_BROWSE_REQUEST req;
    memset(&req, 0, sizeof req);
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.QueryName = br->query;
    req.pBrowseCallback = de__mdns_on_browse;
    req.pQueryContext = (PVOID)key;
    memset(&br->cancel, 0, sizeof br->cancel);
    if (DnsServiceBrowse(&req, &br->cancel) != DNS_REQUEST_PENDING) {
        AcquireSRWLockExclusive(&g_de__mdns_lock);
        de__mdns_key_drop(key);
        ReleaseSRWLockExclusive(&g_de__mdns_lock);
        return;
    }
    br->key = key;
}

static de_result de__mdns_browse_start(void *user, const char *type, de_mdns_event_fn fn,
                                       void *fn_user, u64 *out_id) {
    de__mdns_win *w = user;
    if (!de_mdns_type_valid(type) || fn == NULL || out_id == NULL)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns browse: bad type, NULL fn or NULL out_id");
    de__mdns_browse *br = NULL;
    for (u32 i = 0; i < DE__MDNS_BROWSES && br == NULL; i++)
        if (w->browses[i].id == 0)
            br = &w->browses[i];
    if (br == NULL)
        return DE_FAIL(DE_ERR_BUSY, "mdns browse: %u browses already", DE__MDNS_BROWSES);
    char q[DE__MDNS_WNAME];
    snprintf(q, sizeof q, "%s.local", type);
    memset(br, 0, sizeof *br);
    if (!de__mdns_to_w(q, br->query, DE__MDNS_WNAME))
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "mdns browse: bad type");
    memcpy(br->type, type, strlen(type) + 1);
    br->fn = fn;
    br->fn_user = fn_user;
    br->id = ++w->next_id;
    de__mdns_round(w, br, de_time_now_ns());
    if (br->key == 0) {
        memset(br, 0, sizeof *br);
        return DE_FAIL(DE_ERR_NETWORK, "mdns browse: DnsServiceBrowse failed");
    }
    *out_id = br->id;
    return DE_OK;
}

static void de__mdns_browse_stop(void *user, u64 id) {
    de__mdns_win *w = user;
    de__mdns_browse *br = de__mdns_find_browse(w, id);
    if (br == NULL)
        return;
    for (u32 i = 0; i < DE__MDNS_INSTANCES; i++)
        if (w->inst[i].browse_id == id)
            de__mdns_inst_free(&w->inst[i]);
    if (br->key != 0) {
        AcquireSRWLockExclusive(&g_de__mdns_lock);
        de__mdns_key_drop(br->key);
        ReleaseSRWLockExclusive(&g_de__mdns_lock);
        DnsServiceBrowseCancel(&br->cancel);
    }
    memset(br, 0, sizeof *br);
}

static void de__mdns_start_resolve(de__mdns_win *w, de__mdns_browse *br, de__mdns_inst *in) {
    char full[DE__MDNS_WNAME];
    WCHAR wfull[DE__MDNS_WNAME];
    snprintf(full, sizeof full, "%s.%s.local", in->name, br->type);
    if (!de__mdns_to_w(full, wfull, DE__MDNS_WNAME))
        return;
    AcquireSRWLockExclusive(&g_de__mdns_lock);
    uintptr_t key = de__mdns_key_add(DE__MDNS_KEY_RESOLVE, w, br->id, in->name);
    ReleaseSRWLockExclusive(&g_de__mdns_lock);
    if (key == 0)
        return;
    DNS_SERVICE_RESOLVE_REQUEST req;
    memset(&req, 0, sizeof req);
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.QueryName = wfull;
    req.pResolveCompletionCallback = de__mdns_on_resolve;
    req.pQueryContext = (PVOID)key;
    memset(&in->cancel, 0, sizeof in->cancel);
    if (DnsServiceResolve(&req, &in->cancel) != DNS_REQUEST_PENDING) {
        AcquireSRWLockExclusive(&g_de__mdns_lock);
        de__mdns_key_drop(key);
        ReleaseSRWLockExclusive(&g_de__mdns_lock);
        return;
    }
    in->resolve_key = key;
}

static void de__mdns_lost(de__mdns_browse *br, de__mdns_inst *in) {
    bool found = in->found;
    char name[DE_MDNS_NAME_MAX + 1];
    memcpy(name, in->name, sizeof name);
    de__mdns_inst_free(in);
    if (found) {
        de_mdns_event ev = {DE_MDNS_LOST, name, NULL, NULL, 0};
        br->fn(br->fn_user, &ev);
    }
}

static void de__mdns_poll(void *user) {
    de__mdns_win *w = user;
    u64 now = de_time_now_ns();
    for (u32 b = 0; b < DE__MDNS_BROWSES; b++) {
        de__mdns_browse *br = &w->browses[b];
        if (br->id == 0 || now - br->started_ns < DE__MDNS_ROUND_NS)
            continue;
        de__mdns_round(w, br, now);
        for (u32 i = 0; i < DE__MDNS_INSTANCES; i++) {
            de__mdns_inst *in = &w->inst[i];
            if (in->browse_id == br->id && br->round - in->seen_round > 2)
                de__mdns_lost(br, in);
            if (de__mdns_find_browse(w, br->id) == NULL)
                break; /* the callback stopped this browse */
        }
    }

    AcquireSRWLockExclusive(&g_de__mdns_lock);
    u32 n = w->qn;
    memcpy(w->work, w->q, (size_t)n * sizeof w->q[0]);
    w->qn = 0;
    ReleaseSRWLockExclusive(&g_de__mdns_lock);

    for (u32 i = 0; i < n; i++) {
        const de__mdns_qitem *it = &w->work[i];
        de__mdns_browse *br = de__mdns_find_browse(w, it->browse_id);
        if (br == NULL)
            continue;
        de__mdns_inst *in = de__mdns_find_inst(w, br->id, it->name);
        if (it->kind == DE__MDNS_Q_DEL) {
            if (in != NULL)
                de__mdns_lost(br, in);
        } else if (it->kind == DE__MDNS_Q_ADD) {
            if (in == NULL) {
                for (u32 k = 0; k < DE__MDNS_INSTANCES && in == NULL; k++)
                    if (w->inst[k].browse_id == 0)
                        in = &w->inst[k];
                if (in == NULL)
                    continue;
                in->browse_id = br->id;
                memcpy(in->name, it->name, sizeof in->name);
            }
            in->seen_round = br->round;
            if (!in->found && in->resolve_key == 0)
                de__mdns_start_resolve(w, br, in);
        } else if (in != NULL) { /* RESOLVED */
            in->resolve_key = 0;
            if (it->address[0] == 0)
                continue; /* no usable address: tried again on the next round */
            in->found = true;
            de_mdns_event ev = {DE_MDNS_FOUND, in->name, it->address, it->txt, it->txt_len};
            br->fn(br->fn_user, &ev);
        }
    }
}

static void de__mdns_destroy(void *user) {
    de__mdns_win *w = user;
    for (u32 i = 0; i < DE__MDNS_BROWSES; i++)
        de__mdns_browse_stop(w, w->browses[i].id);
    for (u32 i = 0; i < DE__MDNS_ADVERTS; i++)
        de__mdns_withdraw(w, w->adverts[i].id);
    AcquireSRWLockExclusive(&g_de__mdns_lock);
    for (u32 i = 0; i < DE__MDNS_KEYS; i++)
        if (g_de__mdns_keys[i].owner == w)
            memset(&g_de__mdns_keys[i], 0, sizeof g_de__mdns_keys[i]);
    ReleaseSRWLockExclusive(&g_de__mdns_lock);
    const de_allocator *a = w->a;
    DE_FREE(a, w, sizeof *w);
}

de_result de__mdns_system_create(const de_allocator *a, de_mdns_backend *out) {
    de__mdns_win *w = DE_ALLOC(a, sizeof *w, DE_ALIGNOF(de__mdns_win), DE_MEM_NET);
    if (w == NULL)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_mdns_system_create: no memory");
    memset(w, 0, sizeof *w);
    w->a = a;
    out->user = w;
    out->advertise = de__mdns_advertise;
    out->withdraw = de__mdns_withdraw;
    out->browse = de__mdns_browse_start;
    out->browse_stop = de__mdns_browse_stop;
    out->poll = de__mdns_poll;
    out->destroy = de__mdns_destroy;
    return DE_OK;
}
