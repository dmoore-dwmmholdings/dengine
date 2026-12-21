/*
 * de-lan-probe: the by-hand check of LAN discovery and join (DENG-1088, Disegno DBE-R16).
 *
 *   de-lan-probe host   [--name <instance name>] [--seats 2..8] [--seconds N] [--no-auth]
 *   de-lan-probe browse [--seconds N]
 *   de-lan-probe join   --code <6 digits> [--address <ip:port>] [--player <name>] [--seconds N]
 *   de-lan-probe join   --no-auth [--address <ip:port>] [--player <name>] [--seconds N]
 *
 * host: makes a count21 session (seat 0 is the host's own player), advertises it as
 * `_dengine-lan._udp` through the system DNS-SD backend and issues tickets. It prints one line
 * per change: tickets issued and seats connected. It prints the join code (`CODE=123456`, host
 * authentication of DENG-1112) and a line when a wrong code is refused. --no-auth also accepts
 * joins without a code (the explicit opt-out).
 * browse: lists the hosts it sees (FOUND / LOST lines).
 * join: browses for the first count21 host (or uses --address), asks it for a ticket over the
 * encrypted ticket connection, proves the host knows --code, joins with the ticket and waits for
 * WELCOME. Prints "JOINED seat=<n> authenticated=<0|1>". --no-auth skips the code (the old
 * unauthenticated request; a default host refuses it).
 *
 * It sends real multicast (port 5353), so ctest never runs it. Exit codes: 0 success, 1 the
 * check failed (nothing found, refused, timed out), 2 usage error, 3 DNS-SD not available here.
 * Steps for two devices: docs/testing/lan-discovery.md.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dengine/de_mdns.h>
#include <dengine/de_memory.h>
#include <dengine/de_platform.h>
#include <dengine/de_session.h>
#include <dengine/de_session_lan.h>
#include <dengine/de_session_net.h>

const de_session_plugin_api *count21_plugin_entry(void);

typedef struct probe_args {
    const char *mode, *name, *address, *player, *code;
    u32 seats, seconds;
    bool no_auth;
} probe_args;

static void usage(void) {
    fputs("usage: de-lan-probe host   [--name <instance name>] [--seats 2..8] [--seconds N]"
          " [--no-auth]\n"
          "       de-lan-probe browse [--seconds N]\n"
          "       de-lan-probe join   (--code <6 digits> | --no-auth) [--address <ip:port>]"
          " [--player <name>] [--seconds N]\n",
          stderr);
}

static bool parse_u32(const char *s, u32 lo, u32 hi, u32 *out) {
    char *end = NULL;
    const unsigned long v = strtoul(s, &end, 10);
    if (!*s || *end || v < lo || v > hi)
        return false;
    *out = (u32)v;
    return true;
}

static bool parse_args(int argc, char **argv, probe_args *a) {
    memset(a, 0, sizeof *a);
    a->seats = 2;
    if (argc < 2)
        return false;
    a->mode = argv[1];
    for (int i = 2; i < argc; i++) {
        const char *k = argv[i];
        if (strcmp(k, "--no-auth") == 0) {
            a->no_auth = true;
            continue;
        }
        if (i + 1 >= argc)
            return false;
        const char *v = argv[++i];
        if (strcmp(k, "--name") == 0)
            a->name = v;
        else if (strcmp(k, "--address") == 0)
            a->address = v;
        else if (strcmp(k, "--player") == 0)
            a->player = v;
        else if (strcmp(k, "--code") == 0)
            a->code = v;
        else if (strcmp(k, "--seats") == 0) {
            if (!parse_u32(v, 2, 8, &a->seats))
                return false;
        } else if (strcmp(k, "--seconds") == 0) {
            if (!parse_u32(v, 1, 86400, &a->seconds))
                return false;
        } else
            return false;
    }
    return strcmp(a->mode, "host") == 0 || strcmp(a->mode, "browse") == 0 ||
           strcmp(a->mode, "join") == 0;
}

static u64 deadline(u32 seconds, u32 fallback) {
    return de_time_now_ns() + (u64)(seconds ? seconds : fallback) * 1000000000ull;
}

static int run_host(const probe_args *a, de_mdns_backend mdns) {
    de_session_lan_host_desc ld = {.mdns = mdns,
                                   .name = a->name ? a->name : "DEngine probe",
                                   .first_remote_seat = 1,
                                   .allow_unauthenticated = a->no_auth};
    memcpy(ld.advert.game, "count21", 8);
    ld.advert.game_version = 1;
    ld.advert.seats_total = a->seats;
    ld.advert.seats_open = a->seats - 1u;
    de_session_lan_host *lan = NULL;
    de_session_transport t;
    de_result r = de_session_lan_host_create(&ld, &lan, &t);
    if (r != DE_OK) {
        fprintf(stderr, "de-lan-probe: LAN host: %s\n", de_result_str(r));
        return 1;
    }
    de_session_host *host = NULL;
    de_session_plugin *plugin = NULL;
    u32 sid = 0;
    const de_session_host_desc hd = {.mode = DE_SESSION_MODE_LAN, .transport = t};
    r = de_session_host_create(&hd, &host);
    if (r == DE_OK)
        r = de_session_plugin_from_entry(count21_plugin_entry, NULL, &plugin);
    if (r == DE_OK) {
        const de_session_desc sd = {.plugin = plugin, .seats = a->seats};
        r = de_session_create(host, &sd, &sid);
    }
    int rc = 0;
    if (r != DE_OK) {
        fprintf(stderr, "de-lan-probe: session host: %s\n", de_result_str(r));
        rc = 1;
    } else {
        de_session_lan_host_bind(lan, host, sid);
        char code[DE_SESSION_LAN_CODE_DIGITS + 1];
        (void)de_session_lan_host_code(lan, code);
        printf("HOSTING name=\"%s\" port=%u game=count21 seats=%u\nCODE=%s\n", ld.name,
               (unsigned)de_session_lan_host_port(lan), (unsigned)a->seats, code);
        fflush(stdout);
        u32 last_tickets = 0, last_connected = 0, last_failed = 0;
        const u64 end = deadline(a->seconds, 300);
        while (de_time_now_ns() < end) {
            de_session_lan_host_poll(lan);
            de_session_host_update(host, 5);
            de_session_info info;
            const u32 tickets = de_session_lan_host_tickets_issued(lan);
            const u32 connected =
                de_session_get_info(host, sid, &info) == DE_OK ? info.connected : 0;
            const u32 failed = de_session_lan_host_failed_attempts(lan);
            if (failed != last_failed) {
                printf("wrong_codes=%u\n", (unsigned)failed);
                fflush(stdout);
                last_failed = failed;
            }
            if (tickets != last_tickets || connected != last_connected) {
                printf("tickets=%u connected=%u\n", (unsigned)tickets, (unsigned)connected);
                fflush(stdout);
                last_tickets = tickets;
                last_connected = connected;
            }
            de_sleep_ns(5000000ull);
        }
    }
    de_session_lan_host_destroy(lan);
    de_session_host_destroy(host);
    de_session_plugin_unload(plugin);
    return rc;
}

static void print_hosts(de_session_lan_browser *b) {
    const u32 n = de_session_lan_browser_count(b);
    printf("hosts=%u\n", (unsigned)n);
    for (u32 i = 0; i < n; i++) {
        de_session_lan_host_info hi;
        if (de_session_lan_browser_get(b, i, &hi))
            printf("FOUND name=\"%s\" address=%s game=%s seats=%u/%u found_after_ms=%u\n",
                   hi.name, hi.address, hi.advert.game, (unsigned)hi.advert.seats_open,
                   (unsigned)hi.advert.seats_total, (unsigned)hi.found_after_ms);
    }
    fflush(stdout);
}

static int run_browse(const probe_args *a, de_mdns_backend mdns) {
    de_session_lan_browser *b = NULL;
    const de_session_lan_browser_desc bd = {.mdns = mdns};
    const de_result r = de_session_lan_browser_create(&bd, &b);
    if (r != DE_OK) {
        fprintf(stderr, "de-lan-probe: browse: %s\n", de_result_str(r));
        return 1;
    }
    u32 gen = 0;
    bool seen = false;
    const u64 end = deadline(a->seconds, 10);
    while (de_time_now_ns() < end) {
        de_session_lan_browser_poll(b);
        if (de_session_lan_browser_generation(b) != gen) {
            gen = de_session_lan_browser_generation(b);
            print_hosts(b);
            seen = seen || de_session_lan_browser_count(b) > 0;
        }
        de_sleep_ns(20000000ull);
    }
    de_session_lan_browser_destroy(b);
    return seen ? 0 : 1;
}

/* Finds the first count21 host; writes its address. */
static bool find_host(de_mdns_backend mdns, u64 end, char *address, u32 cap) {
    de_session_lan_browser *b = NULL;
    const de_session_lan_browser_desc bd = {.mdns = mdns, .game = "count21"};
    if (de_session_lan_browser_create(&bd, &b) != DE_OK)
        return false;
    bool found = false;
    while (!found && de_time_now_ns() < end) {
        de_session_lan_browser_poll(b);
        de_session_lan_host_info hi;
        if (de_session_lan_browser_get(b, 0, &hi)) {
            printf("FOUND name=\"%s\" address=%s seats=%u/%u\n", hi.name, hi.address,
                   (unsigned)hi.advert.seats_open, (unsigned)hi.advert.seats_total);
            snprintf(address, cap, "%s", hi.address);
            found = true;
        } else {
            de_sleep_ns(20000000ull);
        }
    }
    de_session_lan_browser_destroy(b);
    return found;
}

static int run_join(const probe_args *a, de_mdns_backend mdns) {
    const u64 end = deadline(a->seconds, 20);
    char address[DE_MDNS_ADDRESS_MAX];
    if (a->address) {
        snprintf(address, sizeof address, "%s", a->address);
    } else if (!find_host(mdns, end, address, sizeof address)) {
        fputs("de-lan-probe: no count21 host found\n", stderr);
        return 1;
    }
    de_session_lan_join *j = NULL;
    const de_session_lan_join_desc jd = {.host_address = address,
                                         .player_name = a->player ? a->player : "probe",
                                         .code = a->code,
                                         .skip_host_auth = a->no_auth};
    const de_result r = de_session_lan_join_create(&jd, &j);
    if (r != DE_OK) {
        fprintf(stderr, "de-lan-probe: join %s: %s\n", address, de_result_str(r));
        return 1;
    }
    de_session_lan_join_state s = DE_SESSION_LAN_JOIN_PENDING;
    while ((s = de_session_lan_join_poll(j)) == DE_SESSION_LAN_JOIN_PENDING &&
           de_time_now_ns() < end)
        de_sleep_ns(5000000ull);
    if (s != DE_SESSION_LAN_JOIN_READY) {
        fprintf(stderr, "de-lan-probe: no ticket from %s (state %d, refusal %d)\n", address,
                (int)s, (int)de_session_lan_join_refusal(j));
        de_session_lan_join_destroy(j);
        return 1;
    }
    const bool authenticated = de_session_lan_join_authenticated(j);
    printf("TICKET from %s authenticated=%d\n", address, authenticated ? 1 : 0);
    fflush(stdout);
    de_session_udp_client *c = de_session_lan_join_take_client(j);
    de_session_lan_join_destroy(j);
    int rc = 1;
    u8 m[256];
    while (c && de_time_now_ns() < end) {
        de_session_udp_client_poll(c);
        const u32 n = de_session_udp_client_recv(c, m, sizeof m);
        if (n >= 4 && m[0] == 0x81) { /* WELCOME: type, version, u16 LE seat */
            printf("JOINED seat=%u authenticated=%d\n", (unsigned)(m[2] | (m[3] << 8)),
                   authenticated ? 1 : 0);
            rc = 0;
            break;
        }
        if (n == 0)
            de_sleep_ns(5000000ull);
    }
    if (rc != 0)
        fputs("de-lan-probe: no WELCOME before the time limit\n", stderr);
    de_session_udp_client_destroy(c);
    return rc;
}

int main(int argc, char **argv) {
    probe_args a;
    if (!parse_args(argc, argv, &a)) {
        usage();
        return 2;
    }
    de_mdns_backend mdns;
    const de_result r = de_mdns_system_create(de_heap_allocator(), &mdns);
    if (r != DE_OK) {
        fprintf(stderr, "de-lan-probe: DNS-SD: %s\n", de_result_str(r));
        return 3;
    }
    int rc;
    if (strcmp(a.mode, "host") == 0)
        rc = run_host(&a, mdns);
    else if (strcmp(a.mode, "browse") == 0)
        rc = run_browse(&a, mdns);
    else
        rc = run_join(&a, mdns);
    de_mdns_backend_destroy(&mdns);
    return rc;
}
