/* Rate limits and abuse controls (DENG-940, Disegno DBE-R35).
 *
 * Token buckets per client IP, per account and per tenant, for each route class. Tokens are kept
 * in micro-tokens (1 token = 1000000) so a slow refill rate keeps its fraction between requests.
 *
 * Every bucket belongs to one tenant ("tenant state"). Tenant-scope requests use their tenant's
 * state; account, admin and public requests use a deployment-wide state with the empty name.
 * Tenant buckets are fields of the tenant state, so they are never evicted. IP and account
 * buckets live in one open-addressing table keyed by a 64-bit hash of a random seed, the scope,
 * the class, the tenant state and the key, so a client cannot pick keys that collide on purpose.
 * When the table is full, a sweep drops the buckets that have refilled (they hold no
 * information), then the least recently used ones. */
#include "backend_internal.h"

#include <dengine/de_platform.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MICRO          1000000ull
#define ELAPSED_CAP_NS 3600000000000ull /* one hour: refills a full bucket of any rule */
#define ENTRIES_MIN    64u
#define ENTRIES_MAX    4194304u
#define ENTRIES_DEF    65536u
#define TENANT_MAX     128u /* tenant ids are short; longer names are refused */

typedef struct bucket {
    u64 key; /* 0 = empty slot */
    u64 tokens; /* micro-tokens */
    u64 last_ns;
    u32 per_minute;
    u32 burst;
} bucket;

typedef struct tenant_state {
    char *name; /* "" = outside the tenant scope */
    size_t name_len;
    bool custom;                 /* the tenant set its own rules */
    de_backend_rate_config own;  /* as set (0 = default) */
    de_backend_rate_config eff;  /* resolved */
    u64 tokens[DE_BACKEND_CLASS_COUNT_];
    u64 last_ns[DE_BACKEND_CLASS_COUNT_];
    bool used[DE_BACKEND_CLASS_COUNT_];
} tenant_state;

struct de_backend_ratelimit {
    de_backend_server *srv;
    const de_allocator *alloc;
    u32 tag;
    de_backend_rate_config defaults; /* resolved: every field set */
    de_backend_rate_config ceiling;  /* resolved */
    u8 seed[32];
    de__bs_net *trusted;
    u32 trusted_count;
    bool trust_loopback;
    char *fwd_header;
    de_backend_mono_clock_fn clock;
    void *clock_user;
    bucket *table;
    u32 cap; /* power of two */
    u32 entries;
    u32 max_entries;
    tenant_state **tenants;
    u32 tenant_count;
    u32 tenant_cap;
    de_backend_ratelimit_stats stats;
};

/* ---------- Defaults and names ---------- */

static const char *const class_names[DE_BACKEND_CLASS_COUNT_] = {
    "api", "auth", "upload", "search", "reports", "lobby", "saves"};
static const char *const scope_names[DE_BACKEND_RATE_SCOPE_COUNT_] = {"ip", "account", "tenant"};

/* {ip per_minute, burst}, {account ...}, {tenant ...}. Generic values for any game. */
static const u32 builtin[DE_BACKEND_CLASS_COUNT_][DE_BACKEND_RATE_SCOPE_COUNT_][2] = {
    [DE_BACKEND_CLASS_API] = {{600, 120}, {600, 120}, {60000, 2000}},
    [DE_BACKEND_CLASS_AUTH] = {{30, 10}, {30, 10}, {3000, 300}},
    [DE_BACKEND_CLASS_UPLOAD] = {{60, 20}, {30, 10}, {3000, 300}},
    [DE_BACKEND_CLASS_SEARCH] = {{120, 30}, {120, 30}, {12000, 1000}},
    [DE_BACKEND_CLASS_REPORTS] = {{10, 5}, {10, 5}, {600, 100}},
    [DE_BACKEND_CLASS_LOBBY] = {{120, 30}, {120, 30}, {12000, 1000}},
    [DE_BACKEND_CLASS_SAVES] = {{120, 30}, {60, 20}, {6000, 600}},
};

void de_backend_ratelimit_builtin_defaults(de_backend_rate_config *out) {
    if (!out)
        return;
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c) {
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            out->rules[c][s].per_minute = builtin[c][s][0];
            out->rules[c][s].burst = builtin[c][s][1];
        }
    }
}

const char *de_backend_route_class_name(de_backend_route_class c) {
    return (u32)c < DE_BACKEND_CLASS_COUNT_ ? class_names[c] : "";
}

/* ---------- Config checks and parsing ---------- */

de_result de__rl_check_config(const de_backend_rate_config *cfg,
                              const de_backend_rate_config *ceiling, const char **reason) {
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c) {
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            const de_backend_rate_rule r = cfg->rules[c][s];
            if (r.per_minute > DE_BACKEND_RATE_MAX || r.burst > DE_BACKEND_RATE_MAX) {
                *reason = "a rule is above 1000000";
                return DE_ERR_INVALID_ARGUMENT;
            }
            if (ceiling && (r.per_minute > ceiling->rules[c][s].per_minute ||
                            r.burst > ceiling->rules[c][s].burst)) {
                *reason = "a rule is above the deployment's ceiling";
                return DE_ERR_INVALID_ARGUMENT;
            }
        }
    }
    return DE_OK;
}

static bool str_is(de_str s, const char *lit) {
    const size_t n = strlen(lit);
    return s.len == n && memcmp(s.ptr, lit, n) == 0;
}

static de_result parse_rule(const de_backend_json *v, de_backend_rate_rule *out,
                            const char **reason) {
    if (de_backend_json_type_of(v) != DE_BACKEND_JSON_OBJECT) {
        *reason = "a rule must be an object";
        return DE_ERR_PARSE;
    }
    const u32 n = de_backend_json_count(v);
    for (u32 i = 0; i < n; ++i) {
        const de_str k = de_backend_json_key_at(v, i);
        u32 *field = str_is(k, "per_minute") ? &out->per_minute
                     : str_is(k, "burst")    ? &out->burst
                                             : NULL;
        if (!field) {
            *reason = "unknown key in a rule (expected per_minute or burst)";
            return DE_ERR_PARSE;
        }
        i64 x = 0;
        const de_backend_json *e = de_backend_json_at(v, i);
        if (de_backend_json_type_of(e) != DE_BACKEND_JSON_NUMBER || !de_backend_json_i64(e, &x)) {
            *reason = "per_minute and burst must be integers";
            return DE_ERR_PARSE;
        }
        if (x < 1 || x > (i64)DE_BACKEND_RATE_MAX) {
            *reason = "per_minute and burst must be 1 to 1000000";
            return DE_ERR_INVALID_ARGUMENT;
        }
        *field = (u32)x;
    }
    return DE_OK;
}

de_result de__rl_parse_config(const de_allocator *alloc, de_str json, de_backend_rate_config *out,
                              const char **reason) {
    memset(out, 0, sizeof *out);
    *reason = "";
    de_backend_json_doc *doc = NULL;
    de_backend_json_error jerr;
    memset(&jerr, 0, sizeof jerr);
    if (de_backend_json_parse(alloc, json, 4, &doc, &jerr) != DE_OK) {
        de_error_clear();
        *reason = "the config is not valid JSON";
        return DE_ERR_PARSE;
    }
    de_result r = DE_OK;
    const de_backend_json *root = de_backend_json_doc_root(doc);
    if (de_backend_json_type_of(root) != DE_BACKEND_JSON_OBJECT) {
        *reason = "the config must be an object";
        r = DE_ERR_PARSE;
    }
    const u32 nc = r == DE_OK ? de_backend_json_count(root) : 0;
    for (u32 i = 0; i < nc && r == DE_OK; ++i) {
        const de_str ck = de_backend_json_key_at(root, i);
        u32 c = 0;
        while (c < DE_BACKEND_CLASS_COUNT_ && !str_is(ck, class_names[c]))
            ++c;
        const de_backend_json *cv = de_backend_json_at(root, i);
        if (c == DE_BACKEND_CLASS_COUNT_) {
            *reason = "unknown route class";
            r = DE_ERR_PARSE;
        } else if (de_backend_json_type_of(cv) != DE_BACKEND_JSON_OBJECT) {
            *reason = "a class must be an object";
            r = DE_ERR_PARSE;
        }
        const u32 ns = r == DE_OK ? de_backend_json_count(cv) : 0;
        for (u32 j = 0; j < ns && r == DE_OK; ++j) {
            const de_str sk = de_backend_json_key_at(cv, j);
            u32 s = 0;
            while (s < DE_BACKEND_RATE_SCOPE_COUNT_ && !str_is(sk, scope_names[s]))
                ++s;
            if (s == DE_BACKEND_RATE_SCOPE_COUNT_) {
                *reason = "unknown bucket (expected ip, account or tenant)";
                r = DE_ERR_PARSE;
            } else {
                r = parse_rule(de_backend_json_at(cv, j), &out->rules[c][s], reason);
            }
        }
    }
    de_backend_json_doc_destroy(doc);
    if (r != DE_OK)
        memset(out, 0, sizeof *out);
    return r;
}

/* ---------- Client IP ---------- */

static bool is_v4_mapped(const u8 ip[16]) {
    static const u8 prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(ip, prefix, 12) == 0;
}

static bool is_loopback(const u8 ip[16]) {
    static const u8 v6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    return (is_v4_mapped(ip) && ip[12] == 127) || memcmp(ip, v6, 16) == 0;
}

/* ---------- Address blocks (DENG-1021, DBE-R35) ---------- */

bool de__bs_parse_net(de_str text, bool strict, de__bs_net *out) {
    if (!text.ptr || text.len == 0 || memchr(text.ptr, '\0', text.len))
        return false;
    const char *slash = (const char *)memchr(text.ptr, '/', text.len);
    const size_t alen = slash ? (size_t)(slash - text.ptr) : text.len;
    de__bs_net n;
    memset(&n, 0, sizeof n);
    if (!de__bs_parse_ip((de_str){text.ptr, alen}, n.addr))
        return false;
    /* The notation decides the prefix's range: dotted quad = IPv4, anything with ':' = IPv6. */
    const bool v4 = is_v4_mapped(n.addr) && memchr(text.ptr, ':', alen) == NULL;
    const u32 max = v4 ? 32u : 128u;
    u32 bits = max;
    if (slash) {
        const char *p = slash + 1;
        const size_t plen = text.len - alen - 1;
        if (plen == 0 || plen > 3 || (plen > 1 && p[0] == '0'))
            return false;
        bits = 0;
        for (size_t i = 0; i < plen; ++i) {
            if (p[i] < '0' || p[i] > '9')
                return false;
            bits = bits * 10u + (u32)(p[i] - '0');
        }
        if (bits > max)
            return false;
    }
    n.bits = v4 ? bits + 96u : bits;
    /* Clear (or, when strict, refuse) the host bits past the prefix. */
    for (u32 i = 0; i < 16; ++i) {
        const u32 lo = i * 8u;
        const u8 keep = n.bits >= lo + 8u ? 0xFFu
                        : n.bits <= lo    ? 0x00u
                                          : (u8)(0xFFu << (8u - (n.bits - lo)));
        if (strict && (n.addr[i] & (u8)~keep))
            return false;
        n.addr[i] &= keep;
    }
    *out = n;
    return true;
}

bool de__bs_net_contains(const de__bs_net *n, const u8 ip[16]) {
    const u32 full = n->bits / 8u, rest = n->bits % 8u;
    if (memcmp(n->addr, ip, full) != 0)
        return false;
    if (!rest)
        return true;
    const u8 mask = (u8)(0xFFu << (8u - rest));
    return (n->addr[full] & mask) == (ip[full] & mask);
}

static bool is_trusted(const u8 ip[16], const de__bs_net *trusted, u32 count, bool loopback) {
    if (loopback && is_loopback(ip))
        return true;
    for (u32 i = 0; i < count; ++i) {
        if (de__bs_net_contains(&trusted[i], ip))
            return true;
    }
    return false;
}

static bool is_space(char ch) { return ch == ' ' || ch == '\t'; }

void de__rl_client_addr(const u8 peer[16], de_str fwd, const de__bs_net *trusted, u32 count,
                        bool trust_loopback, u8 out[16]) {
    memcpy(out, peer, 16);
    if (fwd.ptr && is_trusted(out, trusted, count, trust_loopback)) {
        /* Walk the forwarded list from the right: each hop that is a trusted proxy passes the
         * question to the address it saw. An entry that is not an address ends the walk. */
        size_t end = fwd.len;
        while (end > 0) {
            size_t start = end;
            while (start > 0 && fwd.ptr[start - 1] != ',')
                --start;
            size_t a = start, b = end;
            while (a < b && is_space(fwd.ptr[a]))
                ++a;
            while (b > a && is_space(fwd.ptr[b - 1]))
                --b;
            u8 ip[16];
            if (!de__bs_parse_ip((de_str){fwd.ptr + a, b - a}, ip))
                break;
            memcpy(out, ip, 16);
            if (!is_trusted(out, trusted, count, trust_loopback))
                break;
            end = start > 0 ? start - 1 : 0;
        }
    }
}

void de__rl_client_ip(const u8 peer[16], de_str fwd, const de__bs_net *trusted, u32 count,
                      bool trust_loopback, u8 out[16]) {
    de__rl_client_addr(peer, fwd, trusted, count, trust_loopback, out);
    if (!is_v4_mapped(out))
        memset(out + 8, 0, 8); /* IPv6: one bucket per /64 */
}

/* ---------- Buckets ---------- */

static u64 now_ns(const de_backend_ratelimit *rl) {
    return rl->clock ? rl->clock(rl->clock_user) : de_time_now_ns();
}

/* Tokens after refilling up to `now`, capped at the burst. */
static u64 refilled(u64 tokens, u64 last_ns, u64 now, de_backend_rate_rule r) {
    const u64 cap = (u64)r.burst * MICRO;
    if (now > last_ns) {
        u64 dt = now - last_ns;
        if (dt > ELAPSED_CAP_NS)
            dt = ELAPSED_CAP_NS;
        tokens += dt * r.per_minute / 60000u;
    }
    return tokens > cap ? cap : tokens;
}

/* Whole seconds until one token is back (at least 1). */
static u32 retry_after(u64 tokens, de_backend_rate_rule r) {
    const u64 need = tokens >= MICRO ? 0 : MICRO - tokens;
    const u64 ns = (need * 60000u + r.per_minute - 1) / r.per_minute;
    const u64 s = (ns + 999999999u) / 1000000000u;
    return s < 1 ? 1u : (s > 86400u ? 86400u : (u32)s);
}

static u64 bucket_key(const de_backend_ratelimit *rl, u32 scope, u32 cls, u32 tenant,
                      const void *key, size_t len) {
    de__sha256_ctx h;
    de__sha256_init(&h);
    de__sha256_update(&h, rl->seed, sizeof rl->seed);
    const u8 head[3] = {(u8)scope, (u8)cls, 0};
    de__sha256_update(&h, head, sizeof head);
    const u8 tn[4] = {(u8)tenant, (u8)(tenant >> 8), (u8)(tenant >> 16), (u8)(tenant >> 24)};
    de__sha256_update(&h, tn, sizeof tn);
    de__sha256_update(&h, key, len);
    u8 d[32];
    de__sha256_final(&h, d);
    u64 k = 0;
    for (int i = 0; i < 8; ++i)
        k = (k << 8) | d[i];
    return k ? k : 1u;
}

static bucket *find_slot(bucket *table, u32 cap, u64 key) {
    u32 i = (u32)(key ^ (key >> 32)) & (cap - 1);
    while (table[i].key && table[i].key != key)
        i = (i + 1) & (cap - 1);
    return &table[i];
}

static int by_last_desc(const void *a, const void *b) {
    const u64 x = ((const bucket *)a)->last_ns, y = ((const bucket *)b)->last_ns;
    return x < y ? 1 : (x > y ? -1 : 0);
}

/* Makes room for new buckets: drops refilled buckets, then keeps the newest half. */
static void sweep(de_backend_ratelimit *rl, u64 now) {
    const size_t bytes = sizeof(bucket) * rl->entries;
    bucket *keep = (bucket *)DE_ALLOC(rl->alloc, bytes ? bytes : sizeof(bucket), 8, rl->tag);
    u32 n = 0;
    if (keep) {
        for (u32 i = 0; i < rl->cap; ++i) {
            const bucket *b = &rl->table[i];
            if (!b->key)
                continue;
            const de_backend_rate_rule r = {b->per_minute, b->burst};
            if (refilled(b->tokens, b->last_ns, now, r) < (u64)b->burst * MICRO)
                keep[n++] = *b;
        }
        const u32 half = rl->max_entries / 2;
        if (n > half) {
            qsort(keep, n, sizeof *keep, by_last_desc);
            n = half;
        }
    }
    rl->stats.evictions += rl->entries - n;
    memset(rl->table, 0, sizeof(bucket) * rl->cap);
    for (u32 i = 0; i < n; ++i)
        *find_slot(rl->table, rl->cap, keep[i].key) = keep[i];
    rl->entries = n;
    if (keep)
        DE_FREE(rl->alloc, keep, bytes ? bytes : sizeof(bucket));
}

/* The bucket for `key`, or NULL when it is not in the table (`create` false). */
static bucket *get_bucket(de_backend_ratelimit *rl, u64 key, de_backend_rate_rule r, u64 now,
                          bool create) {
    bucket *b = find_slot(rl->table, rl->cap, key);
    if (b->key) {
        b->tokens = refilled(b->tokens, b->last_ns, now, r);
        b->last_ns = now;
        b->per_minute = r.per_minute;
        b->burst = r.burst;
        return b;
    }
    if (!create)
        return NULL;
    if (rl->entries >= rl->max_entries) {
        sweep(rl, now);
        b = find_slot(rl->table, rl->cap, key);
    }
    b->key = key;
    b->tokens = (u64)r.burst * MICRO;
    b->last_ns = now;
    b->per_minute = r.per_minute;
    b->burst = r.burst;
    rl->entries++;
    return b;
}

/* ---------- Tenants ---------- */

static void resolve(const de_backend_ratelimit *rl, const de_backend_rate_config *own,
                    de_backend_rate_config *eff) {
    *eff = rl->defaults;
    if (!own)
        return;
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c) {
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            if (own->rules[c][s].per_minute)
                eff->rules[c][s].per_minute = own->rules[c][s].per_minute;
            if (own->rules[c][s].burst)
                eff->rules[c][s].burst = own->rules[c][s].burst;
        }
    }
}

static i64 tenant_find(const de_backend_ratelimit *rl, const char *name, size_t len) {
    for (u32 i = 0; i < rl->tenant_count; ++i) {
        const tenant_state *t = rl->tenants[i];
        if (t->name_len == len && memcmp(t->name, name, len) == 0)
            return (i64)i;
    }
    return -1;
}

static tenant_state *tenant_get(de_backend_ratelimit *rl, const char *name, size_t len,
                                u32 *index) {
    const i64 found = tenant_find(rl, name, len);
    if (found >= 0) {
        *index = (u32)found;
        return rl->tenants[found];
    }
    if (len > TENANT_MAX)
        return NULL;
    if (rl->tenant_count == rl->tenant_cap) {
        const u32 ncap = rl->tenant_cap ? rl->tenant_cap * 2 : 8;
        tenant_state **nt = (tenant_state **)DE_REALLOC(
            rl->alloc, rl->tenants, sizeof(tenant_state *) * rl->tenant_cap,
            sizeof(tenant_state *) * ncap, DE_ALIGNOF(tenant_state *), rl->tag);
        if (!nt)
            return NULL;
        rl->tenants = nt;
        rl->tenant_cap = ncap;
    }
    tenant_state *t = DE_NEW(rl->alloc, tenant_state, rl->tag);
    char *nm = (char *)DE_ALLOC(rl->alloc, len + 1, 1, rl->tag);
    if (!t || !nm) {
        if (t)
            DE_FREE(rl->alloc, t, sizeof *t);
        if (nm)
            DE_FREE(rl->alloc, nm, len + 1);
        return NULL;
    }
    memset(t, 0, sizeof *t);
    memcpy(nm, name, len);
    nm[len] = '\0';
    t->name = nm;
    t->name_len = len;
    resolve(rl, NULL, &t->eff);
    *index = rl->tenant_count;
    rl->tenants[rl->tenant_count++] = t;
    return t;
}

/* ---------- The limiter hook ---------- */

static void refuse(de_backend_ratelimit *rl, de_backend_response *resp, u32 scope, u32 cls,
                   u32 seconds) {
    rl->stats.limited[scope]++;
    char details[128];
    (void)snprintf(details, sizeof details,
                   "{\"limit\":\"%s\",\"class\":\"%s\",\"retry_after\":%u}", scope_names[scope],
                   class_names[cls], (unsigned)seconds);
    de_backend_respond_error(resp, 429, "rate_limited", "too many requests; retry later",
                             de_str_from_cstr(details));
    char ra[16];
    (void)snprintf(ra, sizeof ra, "%u", (unsigned)seconds);
    (void)de_backend_response_header(resp, "Retry-After", ra);
}

static bool limit_hook(de_backend_request *req, de_backend_response *resp, de__limit_phase phase,
                       void *user) {
    de_backend_ratelimit *rl = (de_backend_ratelimit *)user;
    const u64 now = now_ns(rl);
    const de_str tname = de_backend_request_tenant(req);
    u32 ti = 0;
    tenant_state *t = tenant_get(rl, tname.ptr ? tname.ptr : "", tname.ptr ? tname.len : 0, &ti);
    if (!t)
        return true; /* out of memory: fail open rather than refuse every request */
    const u32 cls = (u32)de__backend_request_class(req);

    if (phase == DE__LIMIT_AFTER_AUTH) {
        de_backend_principal p;
        if (!de_backend_auth_principal(req, &p) || p.account_id == 0) {
            rl->stats.allowed++;
            return true;
        }
        const de_backend_rate_rule r = t->eff.rules[cls][DE_BACKEND_RATE_ACCOUNT];
        const u64 key = bucket_key(rl, DE_BACKEND_RATE_ACCOUNT, cls, ti, &p.account_id,
                                   sizeof p.account_id);
        bucket *b = get_bucket(rl, key, r, now, true);
        if (b->tokens < MICRO) {
            refuse(rl, resp, DE_BACKEND_RATE_ACCOUNT, cls, retry_after(b->tokens, r));
            return false;
        }
        b->tokens -= MICRO;
        rl->stats.allowed++;
        return true;
    }

    u8 ip[16];
    const de_str fwd = de__backend_request_last_header(req, rl->fwd_header);
    de__rl_client_ip(de__backend_request_peer(req), fwd, rl->trusted,
                     rl->trusted_count, rl->trust_loopback, ip);

    if (phase == DE__LIMIT_AUTH_FAILED) {
        const de_backend_rate_rule r = t->eff.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP];
        const u64 key = bucket_key(rl, DE_BACKEND_RATE_IP, DE_BACKEND_CLASS_AUTH, ti, ip, 16);
        bucket *b = get_bucket(rl, key, r, now, true);
        b->tokens = b->tokens >= MICRO ? b->tokens - MICRO : 0;
        rl->stats.auth_failures_charged++;
        return false;
    }

    /* DE__LIMIT_BEFORE_AUTH: the IP bucket of the class, the auth-class IP bucket for routes that
     * need auth (looked at, not taken), and the tenant bucket. Tokens are taken only when every
     * bucket has one, so a refused request costs nothing. */
    const de_backend_rate_rule rip = t->eff.rules[cls][DE_BACKEND_RATE_IP];
    bucket *bip = get_bucket(rl, bucket_key(rl, DE_BACKEND_RATE_IP, cls, ti, ip, 16), rip, now,
                             true);
    if (bip->tokens < MICRO) {
        refuse(rl, resp, DE_BACKEND_RATE_IP, cls, retry_after(bip->tokens, rip));
        return false;
    }
    if (cls != DE_BACKEND_CLASS_AUTH && de__backend_request_needs_auth(req)) {
        const de_backend_rate_rule ra = t->eff.rules[DE_BACKEND_CLASS_AUTH][DE_BACKEND_RATE_IP];
        const bucket *ba = get_bucket(
            rl, bucket_key(rl, DE_BACKEND_RATE_IP, DE_BACKEND_CLASS_AUTH, ti, ip, 16), ra, now,
            false);
        if (ba && ba->tokens < MICRO) {
            refuse(rl, resp, DE_BACKEND_RATE_IP, DE_BACKEND_CLASS_AUTH,
                   retry_after(ba->tokens, ra));
            return false;
        }
    }
    const de_backend_rate_rule rt = t->eff.rules[cls][DE_BACKEND_RATE_TENANT];
    if (!t->used[cls]) {
        t->used[cls] = true;
        t->tokens[cls] = (u64)rt.burst * MICRO;
    } else {
        t->tokens[cls] = refilled(t->tokens[cls], t->last_ns[cls], now, rt);
    }
    t->last_ns[cls] = now;
    if (t->tokens[cls] < MICRO) {
        refuse(rl, resp, DE_BACKEND_RATE_TENANT, cls, retry_after(t->tokens[cls], rt));
        return false;
    }
    t->tokens[cls] -= MICRO;
    bip->tokens -= MICRO;
    return true;
}

/* ---------- Public API ---------- */

static de_result resolve_desc(const de_backend_ratelimit_desc *d, de_backend_rate_config *defaults,
                              de_backend_rate_config *ceiling) {
    de_backend_ratelimit_builtin_defaults(defaults);
    for (u32 c = 0; c < DE_BACKEND_CLASS_COUNT_; ++c) {
        for (u32 s = 0; s < DE_BACKEND_RATE_SCOPE_COUNT_; ++s) {
            const de_backend_rate_rule dr = d->defaults.rules[c][s];
            const de_backend_rate_rule cr = d->ceiling.rules[c][s];
            if (dr.per_minute > DE_BACKEND_RATE_MAX || dr.burst > DE_BACKEND_RATE_MAX ||
                cr.per_minute > DE_BACKEND_RATE_MAX || cr.burst > DE_BACKEND_RATE_MAX)
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                               "de_backend_ratelimit_create: %s.%s is above 1000000",
                               class_names[c], scope_names[s]);
            if (dr.per_minute)
                defaults->rules[c][s].per_minute = dr.per_minute;
            if (dr.burst)
                defaults->rules[c][s].burst = dr.burst;
            ceiling->rules[c][s].per_minute =
                cr.per_minute ? cr.per_minute : defaults->rules[c][s].per_minute;
            ceiling->rules[c][s].burst = cr.burst ? cr.burst : defaults->rules[c][s].burst;
            if (ceiling->rules[c][s].per_minute < defaults->rules[c][s].per_minute ||
                ceiling->rules[c][s].burst < defaults->rules[c][s].burst)
                return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                               "de_backend_ratelimit_create: the ceiling of %s.%s is below the "
                               "default",
                               class_names[c], scope_names[s]);
        }
    }
    return DE_OK;
}

de_result de_backend_ratelimit_create(de_backend_server *srv, const de_backend_ratelimit_desc *desc,
                                      de_backend_ratelimit **out) {
    if (!out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_ratelimit_create: NULL out");
    *out = NULL;
    if (!srv)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_ratelimit_create: NULL server");
    de_backend_ratelimit_desc zero;
    memset(&zero, 0, sizeof zero);
    const de_backend_ratelimit_desc *d = desc ? desc : &zero;
    const u32 max_entries = d->max_entries ? d->max_entries : ENTRIES_DEF;
    if (max_entries < ENTRIES_MIN || max_entries > ENTRIES_MAX)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_ratelimit_create: max_entries must be 64 to 4194304");
    if (d->trusted_proxy_count && !d->trusted_proxies)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_ratelimit_create: trusted_proxy_count without addresses");
    if (d->trusted_proxy_count > 256)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_ratelimit_create: at most 256 trusted proxies");
    const char *fwd = d->forwarded_header ? d->forwarded_header : "X-Forwarded-For";
    const size_t fwd_len = strlen(fwd);
    if (fwd_len == 0 || fwd_len > 64)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                       "de_backend_ratelimit_create: the forwarded header name is empty or long");
    de_backend_rate_config defaults, ceiling;
    const de_result rr = resolve_desc(d, &defaults, &ceiling);
    if (rr != DE_OK)
        return rr;

    const de_allocator *alloc = de__backend_server_alloc(srv);
    const u32 tag = de__backend_tag();
    de_backend_ratelimit *rl = DE_NEW(alloc, de_backend_ratelimit, tag);
    if (!rl)
        return DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_ratelimit_create: no memory");
    memset(rl, 0, sizeof *rl);
    rl->srv = srv;
    rl->alloc = alloc;
    rl->tag = tag;
    rl->defaults = defaults;
    rl->ceiling = ceiling;
    rl->max_entries = max_entries;
    rl->clock = d->clock;
    rl->clock_user = d->clock_user;
    rl->trust_loopback = d->trusted_proxy_count == 0;
    de_result r = DE_OK;
    u32 cap = 1;
    while (cap < max_entries * 2u)
        cap <<= 1;
    rl->cap = cap;
    rl->table = (bucket *)DE_ALLOC(alloc, sizeof(bucket) * cap, 8, tag);
    rl->fwd_header = (char *)DE_ALLOC(alloc, fwd_len + 1, 1, tag);
    if (d->trusted_proxy_count)
        rl->trusted = (de__bs_net *)DE_ALLOC(alloc, sizeof(de__bs_net) * d->trusted_proxy_count,
                                             DE_ALIGNOF(de__bs_net), tag);
    if (rl->trusted)
        rl->trusted_count = d->trusted_proxy_count; /* the size destroy frees */
    if (!rl->table || !rl->fwd_header || (d->trusted_proxy_count && !rl->trusted)) {
        r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_ratelimit_create: no memory");
    } else {
        memset(rl->table, 0, sizeof(bucket) * cap);
        memcpy(rl->fwd_header, fwd, fwd_len + 1);
        for (u32 i = 0; i < d->trusted_proxy_count && r == DE_OK; ++i) {
            const char *p = d->trusted_proxies[i];
            if (!p || !de__bs_parse_net(de_str_from_cstr(p), true, &rl->trusted[i]))
                r = DE_FAIL(DE_ERR_INVALID_ARGUMENT,
                            "de_backend_ratelimit_create: trusted proxy %u is not a numeric "
                            "address or CIDR range",
                            (unsigned)i);
        }
    }
    if (r == DE_OK && de__backend_random(rl->seed, sizeof rl->seed) != DE_OK)
        r = DE_FAIL(DE_ERR_IO, "de_backend_ratelimit_create: no random seed");
    u32 ti = 0;
    if (r == DE_OK && !tenant_get(rl, "", 0, &ti))
        r = DE_FAIL(DE_ERR_OUT_OF_MEMORY, "de_backend_ratelimit_create: no memory");
    if (r == DE_OK)
        r = de__backend_server_set_limiter(srv, limit_hook, rl);
    if (r != DE_OK) {
        rl->srv = NULL; /* not registered: destroy must not clear another limiter */
        de_backend_ratelimit_destroy(rl);
        return r;
    }
    *out = rl;
    return DE_OK;
}

void de_backend_ratelimit_destroy(de_backend_ratelimit *rl) {
    if (!rl)
        return;
    if (rl->srv)
        (void)de__backend_server_set_limiter(rl->srv, NULL, NULL);
    const de_allocator *a = rl->alloc;
    for (u32 i = 0; i < rl->tenant_count; ++i) {
        DE_FREE(a, rl->tenants[i]->name, rl->tenants[i]->name_len + 1);
        DE_FREE(a, rl->tenants[i], sizeof(tenant_state));
    }
    if (rl->tenants)
        DE_FREE(a, rl->tenants, sizeof(tenant_state *) * rl->tenant_cap);
    if (rl->table)
        DE_FREE(a, rl->table, sizeof(bucket) * rl->cap);
    if (rl->fwd_header)
        DE_FREE(a, rl->fwd_header, strlen(rl->fwd_header) + 1);
    if (rl->trusted)
        DE_FREE(a, rl->trusted, sizeof(de__bs_net) * rl->trusted_count);
    DE_FREE(a, rl, sizeof *rl);
}

static de_result apply_tenant(de_backend_ratelimit *rl, const char *tenant,
                              const de_backend_rate_config *cfg, const char *fn) {
    if (!rl || !tenant || !tenant[0])
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: a rate limit and a tenant are required", fn);
    const char *reason = "";
    if (cfg && de__rl_check_config(cfg, &rl->ceiling, &reason) != DE_OK)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "%s: tenant %s: %s", fn, tenant, reason);
    u32 ti = 0;
    tenant_state *t = tenant_get(rl, tenant, strlen(tenant), &ti);
    if (!t)
        return DE_FAIL(strlen(tenant) > TENANT_MAX ? DE_ERR_INVALID_ARGUMENT : DE_ERR_OUT_OF_MEMORY,
                       "%s: tenant %s could not be added", fn, tenant);
    t->custom = cfg != NULL;
    if (cfg)
        t->own = *cfg;
    else
        memset(&t->own, 0, sizeof t->own);
    resolve(rl, cfg, &t->eff);
    return DE_OK; /* buckets keep their tokens; refilled() caps them at the new burst */
}

de_result de_backend_ratelimit_set_tenant(de_backend_ratelimit *rl, const char *tenant,
                                          const de_backend_rate_config *cfg) {
    return apply_tenant(rl, tenant, cfg, "de_backend_ratelimit_set_tenant");
}

de_result de_backend_ratelimit_set_tenant_json(de_backend_ratelimit *rl, const char *tenant,
                                               de_str json) {
    if (!rl)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_ratelimit_set_tenant_json: NULL");
    de_backend_rate_config cfg;
    const char *reason = "";
    const de_result r = de__rl_parse_config(rl->alloc, json, &cfg, &reason);
    if (r != DE_OK)
        return DE_FAIL(r, "de_backend_ratelimit_set_tenant_json: tenant %s: %s",
                       tenant ? tenant : "(null)", reason);
    return apply_tenant(rl, tenant, &cfg, "de_backend_ratelimit_set_tenant_json");
}

de_result de__rl_validate_tenant_json(const de_backend_ratelimit *rl, de_str json,
                                      const char **reason) {
    de_backend_rate_config cfg;
    *reason = "";
    const de_result r = de__rl_parse_config(rl->alloc, json, &cfg, reason);
    if (r != DE_OK)
        return r;
    return de__rl_check_config(&cfg, &rl->ceiling, reason);
}

de_result de_backend_ratelimit_effective(const de_backend_ratelimit *rl, const char *tenant,
                                         de_backend_rate_config *out) {
    if (!rl || !out)
        return DE_FAIL(DE_ERR_INVALID_ARGUMENT, "de_backend_ratelimit_effective: NULL");
    const char *name = tenant ? tenant : "";
    const i64 i = tenant_find(rl, name, strlen(name));
    *out = i >= 0 ? rl->tenants[i]->eff : rl->defaults;
    return DE_OK;
}

void de_backend_ratelimit_get_stats(const de_backend_ratelimit *rl,
                                    de_backend_ratelimit_stats *out) {
    if (!out)
        return;
    memset(out, 0, sizeof *out);
    if (!rl)
        return;
    *out = rl->stats;
    out->entries = rl->entries;
}
