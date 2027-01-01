#!/usr/bin/env python3
"""Host regressions for W5500 integration with upstream exit-node hosting.

Compile the production helpers with small ESP/NVS stubs; no device changes.
Run with: python3 tools/test_w5500_rebase.py
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(source: str, signature: str) -> str:
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def compile_run(name: str, source: str) -> None:
    with tempfile.TemporaryDirectory(prefix="w5500-test-") as directory:
        path = Path(directory) / f"{name}.c"
        path.write_text(source)
        binary = path.with_suffix("")
        subprocess.run(
            ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", str(path), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


def test_routes() -> None:
    source = (ROOT / "main/tailscale_manager.c").read_text()
    helpers = "\n".join(function(source, signature) for signature in [
        "static bool manual_routes_offer_exit(void)",
        "bool tailscale_exit_server_active(void)",
        "static size_t routes_append_unique(",
        "const char *tailscale_advertise_routes_effective(void)",
        "static bool fork_routes_append_unique(",
        "static bool routes_append_cached(",
        "const char *tailscale_compose_routes(void)",
    ])
    compile_run("routes", r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGW(...) ((void)0)
int tailscale_enabled = 1, tailscale_advertise_exit_node = 0;
uint32_t tailscale_exit_node_ip = 0;
int tailscale_advertise_ap = 1;
char *tailscale_advertise_routes = NULL;
volatile uint8_t eth_route_en = 1, sta_route_en = 0;
volatile int eth_connect = 1, sta_connect = 0;
static bool ap_cidr_from_nvs(char *out, size_t capacity) {
    snprintf(out, capacity, "192.168.4.0/24"); return true;
}
static char *nvs_param_get_str(const char *key) {
    return strdup(strcmp(key, "eth_route_cidr") == 0 ? "192.168.1.0/24" : "192.168.2.0/24");
}
''' + helpers + r'''
static int occurrences(const char *list, const char *route) {
    int count = 0;
    while (list && *list) {
        const char *end = strchr(list, '\n');
        size_t length = end ? (size_t)(end-list) : strlen(list);
        if (length == strlen(route) && strncmp(list, route, length) == 0) count++;
        list = end ? end + 1 : NULL;
    }
    return count;
}
int main(void) {
    const char *routes = tailscale_compose_routes();
    assert(occurrences(routes, "192.168.1.0/24") == 1);
    assert(occurrences(routes, "192.168.4.0/24") == 1);
    assert(occurrences(routes, "0.0.0.0/0") == 0);
    tailscale_advertise_exit_node = 1;
    tailscale_advertise_routes = "192.168.1.0/24\n0.0.0.0/0\n::/0";
    routes = tailscale_compose_routes();
    assert(occurrences(routes, "192.168.1.0/24") == 1);
    assert(occurrences(routes, "0.0.0.0/0") == 1);
    assert(occurrences(routes, "::/0") == 1);
    char many[600] = "";
    for (int i = 0; i < 35; i++) {
        char route[32]; snprintf(route, sizeof route, "10.%d.0.0/16\n", i);
        strcat(many, route);
    }
    tailscale_advertise_routes = many;
    routes = tailscale_compose_routes();
    assert(strlen(routes) <= 255);
    assert(occurrences(routes, "0.0.0.0/0") == 1);
    assert(occurrences(routes, "::/0") == 1);
    assert(occurrences(routes, "192.168.1.0/24") == 1);
    tailscale_advertise_routes = NULL;
    tailscale_exit_node_ip = 123;
    assert(!tailscale_exit_server_active());
    assert(occurrences(tailscale_compose_routes(), "0.0.0.0/0") == 0);
    tailscale_exit_node_ip = 0;
    tailscale_advertise_exit_node = 0;
    eth_connect = 0; sta_connect = 1; sta_route_en = 1;
    routes = tailscale_compose_routes();
    assert(occurrences(routes, "192.168.1.0/24") == 0);
    assert(occurrences(routes, "192.168.2.0/24") == 1);
    sta_connect = 0; tailscale_advertise_ap = 0;
    assert(tailscale_compose_routes() == NULL);
    puts("PASS: route composition, defaults under overflow, deduplication, failover");
}
''')


def test_dns() -> None:
    source = (ROOT / "main/peer_dns.c").read_text()
    helper = function(source, "static uint32_t select_resolver(void)")
    stubs = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define ESP_OK 0
#define ESP_NETIF_DNS_MAIN 0
#define ESP_IPADDR_TYPE_V4 0
typedef struct { uint32_t dns; } esp_netif_t;
typedef struct { struct { int type; union { struct { uint32_t addr; } ip4; } u_addr; } ip; } esp_netif_dns_info_t;
volatile int eth_connect = 0, sta_connect = 0;
static esp_netif_t eth = {11}, sta = {22};
static uint32_t custom = 0;
static uint32_t dns_relay_get_upstream(void) { return custom; }
static esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) {
    return strcmp(key, "ETH_DEF") == 0 ? &eth : &sta;
}
static int esp_netif_get_dns_info(esp_netif_t *netif, int kind, esp_netif_dns_info_t *info) {
    (void)kind; info->ip.u_addr.ip4.addr = netif->dns; return ESP_OK;
}
static bool resolver_is_usable(uint32_t ip) { return ip != 0 && ip != 99; }
'''
    compile_run("dns_wired", "#define CONFIG_ETH_W5500_ENABLED 1\n" + stubs + helper + r'''
int main(void) {
    assert(select_resolver() == 0);
    sta_connect = 1; assert(select_resolver() == 22);
    eth_connect = 1; assert(select_resolver() == 11);
    eth_connect = 0; assert(select_resolver() == 22);
    custom = 33; assert(select_resolver() == 33);
    custom = 99; assert(select_resolver() == 0);
    custom = 0; eth_connect = 1; eth.dns = 0;
    assert(select_resolver() == 0);
    puts("PASS: exit-node DNS uses leased Ethernet, WiFi failover, explicit resolver");
}
''')
    compile_run("dns_wifi", stubs + helper + r'''
int main(void) {
    eth_connect = 1; assert(select_resolver() == 0);
    sta_connect = 1; assert(select_resolver() == 22);
    puts("PASS: exit-node DNS in WiFi-only build");
}
''')


def test_fail_closed() -> None:
    """An exit node, tailnet addresses and accepted routes never leave by an
    uplink while the tunnel is down, wired or WiFi (GHSA-gr8g-6947-48rm)."""
    source = (ROOT / "main/lwip_route_hook.c").read_text()
    helpers = "\n".join(function(source, signature) for signature in [
        "static inline bool ip_in_cgnat(",
        "static inline bool ip_is_rfc1918(",
        "static inline bool netif_is_wg(",
        "static struct netif *find_wg_netif(void)",
        "static inline bool netif_is_ap(",
        "static inline bool netif_is_outside_tunnel(",
        "static inline bool netif_is_uplink(",
        "static struct netif *find_uplink_netif(void)",
        "static struct netif *find_onlink_netif(",
        "static bool is_tailnet_peer(",
        "static const tailscale_accepted_route_t *find_accepted_route(",
        "static struct netif *cgnat_local_exception(",
        "static bool is_ap_client(",
        "static struct netif *portal_uplink(",
        "static struct netif *portal_netif(",
        "static bool uplink_forbidden(",
        "static bool portal_packet(",
        "err_t __wrap_ip_napt_forward(",
    ])
    compile_run("fail_closed", r'''
#include <arpa/inet.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint8_t u8_t;
typedef uint16_t u16_t;
typedef int err_t;
#define ERR_OK 0
#define ERR_RTE (-4)
#define lwip_htonl htonl
#define lwip_ntohl ntohl
#define TAILSCALE_CGNAT_NET 0x64400000UL
#define TAILSCALE_CGNAT_MASK 0xFFC00000UL
#define DNS_MAX_SERVERS 1
typedef struct { uint32_t addr; } ip4_addr_t;
typedef ip4_addr_t ip_addr_t;
struct dhcp { ip_addr_t server_ip_addr; };
struct netif { struct netif *next; char name[2]; ip4_addr_t ip, mask; bool up, link; u8_t napt; struct dhcp *dhcp; };
struct pbuf { u16_t len; };
struct ip_hdr { ip4_addr_t src, dest; u8_t proto; u16_t offset; };
#define IPH_HL_BYTES(h) ((u16_t)sizeof *(h))
#define IPH_OFFSET(h) ((h)->offset)
#define IP_OFFMASK 0x1fffU
#define PP_HTONS(x) htons(x)
typedef struct { struct netif *impl; } esp_netif_t;
static esp_netif_t esp_default;
static esp_netif_t *esp_netif_get_default_netif(void) { return &esp_default; }
static void *esp_netif_get_netif_impl(esp_netif_t *e) { return e->impl; }
static uint32_t portal_ip;   /* 0 = no sign-in window */
static bool captive_portal_allows(uint32_t dst) { return portal_ip && dst == portal_ip; }
static bool captive_portal_allows_port(uint16_t port) { return port == 80 || port == 443 || port == 2050; }
#define IPH_PROTO(h) ((h)->proto)
#define netif_ip4_addr(n) (&(n)->ip)
#define netif_ip4_netmask(n) (&(n)->mask)
#define netif_is_up(n) ((n)->up)
#define netif_is_link_up(n) ((n)->link)
#define netif_dhcp_data(n) ((n)->dhcp)
#define ip4_addr_isany_val(a) ((a).addr == 0)
#define ip_addr_isany_val(a) ((a).addr == 0)
#define ip_addr_isany(a) ((a)->addr == 0)
#define ip4_addr_get_u32(a) ((a)->addr)
#define ip_2_ip4(a) (a)
#define IP_IS_V4(a) ((a) != NULL)
typedef struct { uint32_t network; uint8_t prefix_len; } tailscale_accepted_route_t;
static tailscale_accepted_route_t tailscale_accepted_routes[4];
static int tailscale_accepted_routes_count, tailscale_accept_routes;
static int tailscale_enabled = 1, tailscale_lan_bypass = 1, tailscale_snat_subnet_routes;
static uint32_t tailscale_exit_node_ip, s_peer_ips[4];
static int s_peer_ip_count, forwarded;
struct netif *netif_list, *netif_default;
static ip_addr_t resolver;
static const ip_addr_t *dns_getserver(u8_t i) { (void)i; return &resolver; }
static bool microlink_wg_has_peer_ip(struct netif *wg, uint32_t ip) { (void)wg; (void)ip; return false; }
static bool tailscale_exit_server_active(void) { return false; }
static err_t __real_ip_napt_forward(struct pbuf *p, struct ip_hdr *h, struct netif *i, struct netif *o) {
    (void)p; (void)h; (void)i; (void)o; forwarded++; return ERR_OK;
}
''' + helpers + r'''
static ip4_addr_t ip(const char *s) { ip4_addr_t a = { inet_addr(s) }; return a; }
static struct netif ap = { .name = {'a', 'p'}, .up = true, .link = true };
static struct netif eth = { .name = {'e', 'n'}, .up = true, .link = true };
static struct netif sta = { .name = {'s', 't'}, .up = true, .link = true };
static bool drops(struct netif *in, struct netif *out, const char *dst) {
    struct ip_hdr h = { .src = ip("192.168.4.2"), .dest = ip(dst), .proto = 17 };
    return __wrap_ip_napt_forward(NULL, &h, in, out) == ERR_RTE;
}
static void check(struct netif *up) {
    tailscale_exit_node_ip = 0; tailscale_accept_routes = 0; s_peer_ip_count = 0;
    assert(!drops(&ap, up, "8.8.8.8"));           /* no exit node: plain NAT router */
    assert(drops(&ap, up, "100.100.1.1"));        /* tailnet address */
    resolver = ip("100.100.1.1");
    assert(!drops(&ap, up, "100.100.1.1"));       /* the uplink's own resolver */
    s_peer_ips[0] = resolver.addr; s_peer_ip_count = 1;
    assert(drops(&ap, up, "100.100.1.1"));        /* a known peer wins */
    resolver.addr = 0;
    tailscale_accept_routes = 1; tailscale_accepted_routes_count = 1;
    tailscale_accepted_routes[0].network = 0x0A090000UL; tailscale_accepted_routes[0].prefix_len = 16;
    assert(drops(&ap, up, "10.9.1.1"));
    assert(!drops(&ap, up, "10.8.1.1"));
    tailscale_exit_node_ip = 0x64400001UL;
    assert(drops(&ap, up, "8.8.8.8"));
    assert(!drops(&ap, up, "192.168.1.20"));      /* LAN bypass */
    tailscale_lan_bypass = 0;
    assert(!drops(&ap, up, "192.168.1.20"));      /* the uplink's own subnet */
    assert(drops(&ap, up, "172.16.0.1"));
    tailscale_lan_bypass = 1;
    up->link = false;
    assert(drops(&ap, up, "8.8.8.8"));            /* whatever the link state */
    up->link = true;
    tailscale_enabled = 0;
    assert(!drops(&ap, up, "8.8.8.8"));
    tailscale_enabled = 1;
}
static bool web_drops(struct netif *out, const char *dst, u8_t proto, u16_t port, u16_t offset) {
    struct { struct ip_hdr h; uint8_t l4[4]; } k = {
        .h = { .src = ip("192.168.4.2"), .dest = ip(dst), .proto = proto, .offset = htons(offset) },
        .l4 = { 0xC0, 0, (uint8_t)(port >> 8), (uint8_t)port } };
    struct pbuf p = { sizeof k };
    return __wrap_ip_napt_forward(&p, &k.h, &ap, out) == ERR_RTE;
}
/* The sign-in page is open to web traffic on the uplink in use only. */
static void check_portal(struct netif *used, struct netif *standby) {
    esp_default.impl = used;
    tailscale_exit_node_ip = 0x64400001UL; tailscale_lan_bypass = 0; tailscale_accept_routes = 0;
    portal_ip = 0;
    assert(web_drops(used, "203.0.113.5", 6, 443, 0));     /* no window */
    portal_ip = ip("203.0.113.5").addr;
    assert(!web_drops(used, "203.0.113.5", 6, 443, 0));
    assert(!web_drops(used, "203.0.113.5", 6, 2050, 0));
    assert(web_drops(used, "203.0.113.5", 6, 22, 0));      /* not a web port */
    assert(web_drops(used, "203.0.113.5", 17, 443, 0));    /* not TCP */
    assert(web_drops(used, "203.0.113.5", 6, 443, 1));     /* later fragment */
    assert(web_drops(used, "203.0.113.6", 6, 443, 0));     /* another address */
    assert(web_drops(standby, "203.0.113.5", 6, 443, 0));
    esp_default.impl = NULL;
    assert(web_drops(used, "203.0.113.5", 6, 443, 0));     /* no uplink in use */
    portal_ip = 0; tailscale_lan_bypass = 1;
}
int main(void) {
    ap.ip = ip("192.168.4.1"); ap.mask = ip("255.255.255.0");
    eth.ip = sta.ip = ip("192.168.1.10"); eth.mask = sta.mask = ip("255.255.255.0");
    ap.next = &eth; netif_list = &ap; netif_default = &eth; check(&eth);
    ap.next = &sta; netif_default = &sta; check(&sta);
    ap.next = &eth; eth.next = &sta; netif_default = &eth; check(&eth); check(&sta);
    struct netif wg = { .name = {'w', 'g'}, .ip = ip("100.64.0.9"), .up = true, .link = true };
    assert(!drops(&ap, &wg, "8.8.8.8"));          /* the tunnel itself is allowed */
    sta.ip = ip("192.168.2.10"); wg.next = &ap; netif_list = &wg; netif_default = &wg;
    check_portal(&eth, &sta);
    check_portal(&sta, &eth);                     /* after an Ethernet -> WiFi failover */
    assert(forwarded > 0);
    puts("PASS: fail closed on Ethernet and WiFi uplinks while the tunnel is down");
    puts("PASS: sign-in page reachable on the uplink in use only");
    return 0;
}
''')


def test_captive_uplink() -> None:
    """A standby WiFi that keeps retrying does not restart the sign-in check."""
    source = (ROOT / "main/main.c").read_text()
    compile_run("captive_uplink", r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
static int eth_connect, sta_connect, calls;
static bool last_up;
static void captive_portal_uplink(bool up) { calls++; last_up = up; }
''' + function(source, "static void captive_uplink_changed(bool got_ip)") + r'''
int main(void) {
    captive_uplink_changed(false); assert(calls == 0);                         /* WiFi retry, no uplink */
    sta_connect = 1; captive_uplink_changed(true); assert(calls == 1 && last_up);
    eth_connect = 1; captive_uplink_changed(true); assert(calls == 2 && last_up);
    captive_uplink_changed(false); assert(calls == 2);                         /* same-address renewal */
    sta_connect = 0; captive_uplink_changed(false); assert(calls == 2);        /* standby WiFi lost */
    captive_uplink_changed(false); assert(calls == 2);                         /* and retrying */
    sta_connect = 1; captive_uplink_changed(false); assert(calls == 2);        /* standby WiFi back */
    eth_connect = 0; captive_uplink_changed(false); assert(calls == 3 && last_up);   /* failover */
    sta_connect = 0; captive_uplink_changed(false); assert(calls == 4 && !last_up);
    puts("PASS: sign-in check follows the uplink in use");
    return 0;
}
''')


if __name__ == "__main__":
    test_routes()
    test_dns()
    test_fail_closed()
    test_captive_uplink()
