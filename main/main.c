/*
 * SPDX-FileCopyrightText: 2023-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
/*  WiFi softAP & station Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include "esp_eap_client.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/dns.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "nvs_flash.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if IP_NAPT
#include "lwip/lwip_napt.h"

#include "log_capture.h"
#endif
#include "lwip/err.h"
#include "lwip/sys.h"

#include "acl.h"
#include "captive_portal.h"
#include "cli.h"
#include "dhcp_reservations.h"
#include "dns_relay.h"
#include "esp_core_dump.h"
#include "esp_eth.h" /* ETH_EVENT for the link-down failover handler */
#include "esp_ota_ops.h"
#include "eth_uplink.h"
#include "lwip_route_hook.h"
#include "mac_deny.h"
#include "netif_hooks.h"
#include "nvs.h"
#include "nvs_params.h"
#include "ota.h"
#include "portmap.h"
#include "reset_history.h"
#include "sdlog.h"
#include "snmp_agent.h"
#include "tailscale_config.h"
#include "tailscale_mtu.h"
#include "telemetry.h"
#include "web_ui.h"
#include "wifi_networks.h"

#include "ddns.h"

/* The examples use WiFi configuration that you can set via project configuration menu.

   If you'd rather not, just change the below entries to strings with
   the config you want - ie #define EXAMPLE_ESP_WIFI_STA_SSID "mywifissid"
*/

/* STA Configuration */
#define EXAMPLE_ESP_WIFI_STA_SSID           CONFIG_ESP_WIFI_REMOTE_AP_SSID
#define EXAMPLE_ESP_WIFI_STA_PASSWD         CONFIG_ESP_WIFI_REMOTE_AP_PASSWORD
#define EXAMPLE_ESP_MAXIMUM_RETRY           CONFIG_ESP_MAXIMUM_STA_RETRY

#if CONFIG_ESP_WIFI_AUTH_OPEN
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_OPEN
#elif CONFIG_ESP_WIFI_AUTH_WEP
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_WEP
#elif CONFIG_ESP_WIFI_AUTH_WPA_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_WPA_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_WPA_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_WPA2_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WAPI_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD   WIFI_AUTH_WAPI_PSK
#endif

/* AP Configuration */
#define EXAMPLE_ESP_WIFI_AP_SSID            CONFIG_ESP_WIFI_AP_SSID
#define EXAMPLE_ESP_WIFI_AP_PASSWD          CONFIG_ESP_WIFI_AP_PASSWORD
#define EXAMPLE_ESP_WIFI_CHANNEL            CONFIG_ESP_WIFI_AP_CHANNEL
#define EXAMPLE_MAX_STA_CONN                CONFIG_ESP_MAX_STA_CONN_AP


/* The event group allows multiple bits for each event, but we only care about two events:
 * - we are connected to the AP with an IP
 * - we failed to connect after the maximum amount of retries */
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

/*DHCP server option*/
#define DHCPS_OFFER_DNS             0x02

static const char *TAG_AP = "WiFi SoftAP";
static const char *TAG_STA = "WiFi Sta";

static int s_retry_num = 0;

/* FreeRTOS event group to signal when we are connected/disconnected */
static EventGroupHandle_t s_wifi_event_group;

/* Cross-module state. ap_connect tracks whether ANY upstream uplink is up
 * — WiFi STA or wired ETH (telemetry waits for it before its first send);
 * connect_count is the live count of AP clients (rendered on the Status
 * page and reported in telemetry). */
/* volatile: telemetry.c's sender task spin-waits on ap_connect and the web
 * UI reads both from the httpd task, while the writers are WiFi event
 * handlers on another task. Without it the compiler is free to hoist the
 * load out of `while (!ap_connect)`; it only happens to work because
 * vTaskDelay() is an opaque call it cannot see through. (gszigethy 3919040) */
volatile int ap_connect   = 0;
volatile int connect_count = 0;

/* Per-uplink IP state. ap_connect is the OR of these two and must never be
 * written directly: each uplink's events used to clear it as if they owned
 * it, so a WiFi STA retry loop would zero the flag while ETH was happily
 * leased (and vice versa), reporting a healthy router as degraded.
 * sta_connect is read by web_ui.c so the WiFi card reflects WiFi only. */
volatile int sta_connect = 0;
/* Non-static: tailscale_compose_routes() advertises the ETH LAN only while
 * the wired uplink actually holds a lease. */
volatile int eth_connect = 0;

static void uplink_state_changed(void)
{
    static int last_sta = -1, last_eth = -1;
    ap_connect = (sta_connect || eth_connect) ? 1 : 0;
    /* Called on every STA retry too: tell DDNS only about a real transition,
     * or a retrying backup SSID would void every check (new uplink epoch). */
    if (sta_connect != last_sta || eth_connect != last_eth) {
        last_sta = sta_connect;
        last_eth = eth_connect;
        ddns_notify_uplink_changed(); /* failover: new uplink epoch, WAN-up check */
    }
}

/* Tell the captive-portal check about the uplink in use: leased Ethernet
 * before leased STA. Only when that uplink changes or gets an address: a
 * standby STA that keeps retrying must not close an open sign-in window. */
static void captive_uplink_changed(bool got_ip) {
    static int last_used = 0;
    int used = eth_connect ? 2 : sta_connect ? 1 : 0;
    if (used == last_used && !got_ip)
        return;
    last_used = used;
    captive_portal_uplink(used != 0);
}

static bool ddns_uplink_up(void) { return ap_connect != 0; }
static const ddns_platform_t s_ddns_platform = {
    .uplink_up = ddns_uplink_up,
    .ota_busy = ota_is_busy,
};

/* Ask for a Tailscale (re)connect. Called whenever the path the tunnel runs
 * over, or the set of advertised routes, changes. tailscale_connect_task
 * coalesces requests (one in flight plus one queued), so a burst of uplink
 * events costs at most one extra reconnect. */
static void tailscale_kick(void)
{
    if (tailscale_enabled) {
        xTaskCreate(tailscale_connect_task, "ts_connect", 4096, NULL, 5, NULL);
    }
}

/* Hand the default route to the WiFi STA, if it holds a lease. ETH claims
 * the default with esp_netif_set_default_netif(), which is a *manual*
 * override: esp_netif will not re-select automatically while that netif
 * still exists, even with its cable out. So every way ETH can go away
 * (lost IP, link down, switched off) must move the default explicitly, or
 * outbound traffic stays on a dead link while WiFi has a working lease. */
static void default_route_to_sta(void)
{
    if (!sta_connect) return;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta) esp_netif_set_default_netif(sta);
}

/* Per-interface subnet routing flags.
 * eth_route_en: auto-advertise ETH LAN CIDR.  Default 1 — zero-touch on ETH hardware.
 * sta_route_en: auto-advertise WiFi STA CIDR. Default 0 — opt-in, preserves original
 *               WiFi-only behavior where routes are set manually via the Tailscale tab.
 * The AP subnet is not here: it is advertised by default and controlled by the
 * Tailscale card's "Advertise the AP subnet" switch (tailscale_advertise_ap,
 * NVS ts_adv_ap) since upstream 0.1.24. */
volatile uint8_t eth_route_en = 1;
volatile uint8_t sta_route_en = 0;

/* WiFi STA uplink master switch. This device is primarily a drop-in wired
 * Tailscale router: Ethernet is the primary uplink, the AP exists for
 * provisioning, and WiFi-as-uplink is an opt-in secondary. Default off, so an
 * unprovisioned board doesn't sit in a permanent association-retry loop
 * against the Kconfig placeholder SSID — that scanning contends for the single
 * shared 2.4 GHz radio the AP is using. Loaded at boot in app_main. */
volatile uint8_t sta_uplink_en = 0;

/* Forward declarations — definitions land further down in this file. */
/* Non-static — also called from web_ui.c when DNS-relay state changes,
 * so the new DHCP-offered DNS takes effect immediately for new leases. */
void softap_set_dns_addr(esp_netif_t *esp_netif_ap, esp_netif_t *esp_netif_sta);
static void ap_refresh_uplink_dns(void);
ESP_EVENT_DEFINE_BASE(AP_DNS_EVENT);

static void ap_dns_refresh_event(void *arg, esp_event_base_t base, int32_t id, void *data) { ap_refresh_uplink_dns(); }

static void ap_dns_poll(void *arg) {
    /* The default event loop serializes DNS refresh with uplink events.
     * Never block the timer/relay task; the next poll retries a full queue. */
    esp_event_post(AP_DNS_EVENT, 0, NULL, 0, 0);
}
/* Used by both wifi_event_handler (STA got-IP) and eth_ip_event_handler. */
static void cidr_from_dhcp_event(const ip_event_got_ip_t *ev, char *out, size_t out_size);

/* Override the weak dns_relay_on_healthy hook so the moment the relay
 * task finishes its boot-delay + bind cycle, the DHCP-offered DNS
 * flips from STA-learned to AP IP without waiting for an extra Save
 * click or STA reconnect. */
static void dns_relay_state_cb(bool healthy)
{
    (void)healthy;
    ap_dns_poll(NULL);
}

static void uplink_resolvers_cb(void *ctx) {
    const esp_netif_dns_info_t *resolvers = ctx;
    for (int i = 0; i < 2; ++i) {
        ip_addr_t addr;
        IP_SET_TYPE_VAL(addr, IPADDR_TYPE_V4);
        ip4_addr_set_u32(ip_2_ip4(&addr), resolvers[i].ip.u_addr.ip4.addr);
        dns_setserver(i, &addr);
    }
}

/* Match the physical uplink policy: leased Ethernet takes precedence over
 * leased STA. Use the application's state, updated before this call, rather
 * than the Ethernet status cache, whose event handler runs separately.
 * A NULL source still applies relay/custom DNS or the public fallback. */
static void ap_refresh_uplink_dns(void) {
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    /* Use the active uplink for the DNS source, not a hardcoded STA lookup.
     * When ETH is the primary uplink and WiFi STA is not connected, looking
     * up WIFI_STA_DEF would yield a netif with no DNS and cause
     * softap_set_dns_addr to fall through to the 1.1.1.1 hardcoded
     * fallback, hiding the router's upstream resolver from AP clients. */
    esp_netif_t *uplink = NULL;
#ifdef CONFIG_ETH_W5500_ENABLED
    if (eth_connect)
        uplink = esp_netif_get_handle_from_ifkey("ETH_DEF");
#endif
    if (!uplink && sta_connect)
        uplink = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    /* DHCP startup can clear lwIP's global resolver slots even for a standby
     * interface. Per-netif storage also changes on DNS-only renewals. Keep
     * firmware resolution aligned without reasserting the default route
     * (which could undo exit-node routing), independently of AP overrides. */
    esp_netif_dns_info_t resolvers[2] = {0};
    if (uplink) {
        esp_netif_get_dns_info(uplink, ESP_NETIF_DNS_MAIN, &resolvers[0]);
        esp_netif_get_dns_info(uplink, ESP_NETIF_DNS_BACKUP, &resolvers[1]);
    }
    if (!resolvers[0].ip.u_addr.ip4.addr) {
        ip4_addr_t fallback;
        ip4addr_aton("1.1.1.1", &fallback);
        resolvers[0].ip.u_addr.ip4.addr = fallback.addr;
    }
    if (tcpip_callback_wait(uplink_resolvers_cb, resolvers) != ERR_OK) {
        ESP_LOGW(TAG_AP, "could not refresh firmware uplink DNS");
    }
    if (ap)
        softap_set_dns_addr(ap, uplink);
}

/* Multi-network rotation state. Index 0 is preferred; on association
 * failure we tick s_net_retries and, after WIFI_RETRIES_PER_NETWORK,
 * roll forward to the next configured network. */
#define WIFI_RETRIES_PER_NETWORK 5
static int s_net_current = 0;
static int s_net_retries = 0;

/* Tracks the last applied enterprise state so we only disable when
 * actually switching away from an EAP slot. Calling enterprise_disable
 * unconditionally on every wifi_apply_network — including PSK-only
 * networks — has been seen to cause a brief WPA-state-machine reset
 * that delays reassociation by hundreds of ms on plain PSK boards. */
static bool s_eap_active = false;

/* Apply WPA2-Enterprise (EAP) settings for the given network. Returns
 * true if enterprise auth was actually enabled — caller must skip the
 * PSK password copy in that case. */
static bool wifi_apply_eap(const wifi_network_t *n)
{
    if (n->eap_method == WIFI_EAP_DISABLED) {
        /* Switching away from an EAP slot (or already on PSK) — clear
         * any prior enterprise state ONLY when there's something to
         * clear, so PSK→PSK rotations stay fast. */
        if (s_eap_active) {
            esp_wifi_sta_enterprise_disable();
            s_eap_active = false;
        }
        return false;
    }
    /* About to install EAP credentials; clear any leftover state from
     * a previous EAP session for a different SSID first. */
    esp_wifi_sta_enterprise_disable();
    if (n->eap_username[0] == '\0') {
        ESP_LOGW("WiFi Sta", "EAP requested for '%s' but no username — falling back to PSK", n->ssid);
        return false;
    }

    /* Outer identity defaults to the username when blank — what eduroam-
     * style setups expect when there's no anonymous-identity policy. */
    const char *outer = n->eap_identity[0] ? n->eap_identity : n->eap_username;
    esp_eap_client_set_identity((const uint8_t *)outer, strlen(outer));
    esp_eap_client_set_username((const uint8_t *)n->eap_username, strlen(n->eap_username));
    esp_eap_client_set_password((const uint8_t *)n->eap_password, strlen(n->eap_password));

    if (n->eap_method == WIFI_EAP_PEAP || n->eap_method == WIFI_EAP_TTLS) {
        switch (n->eap_phase2) {
            case WIFI_EAP_PHASE2_MSCHAPV2:
                esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_MSCHAPV2);
                break;
            case WIFI_EAP_PHASE2_PAP:
                esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_PAP);
                break;
            case WIFI_EAP_PHASE2_CHAP:
                esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_CHAP);
                break;
            case WIFI_EAP_PHASE2_MSCHAP:
                esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_MSCHAP);
                break;
            default: /* AUTO — let IDF pick the per-method default. */
                break;
        }
    }

#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    if (n->eap_use_cert_bundle) {
        esp_eap_client_use_default_cert_bundle(true);
    }
#endif

    esp_wifi_sta_enterprise_enable();
    s_eap_active = true;
    ESP_LOGI("WiFi Sta", "EAP enabled for '%s' (method=%u phase2=%u outer='%s')",
             n->ssid, (unsigned)n->eap_method, (unsigned)n->eap_phase2, outer);
    return true;
}

/* Push a network entry (SSID/password + per-network static IP) into the
 * live esp_wifi + esp_netif config. Called once from wifi_init_sta()
 * with idx=0, then again from the STA_DISCONNECTED handler when the
 * rotation advances. */
static void wifi_apply_network(int idx)
{
    wifi_network_t n;
    if (!wifi_networks_get(idx, &n)) {
        ESP_LOGW("WiFi Sta", "wifi_apply_network: no network at idx %d", idx);
        return;
    }

    wifi_config_t cfg = {
        .sta = {
            .scan_method        = WIFI_ALL_CHANNEL_SCAN,
            .failure_retry_cnt  = EXAMPLE_ESP_MAXIMUM_RETRY,
            .threshold.authmode = ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD,
            .sae_pwe_h2e        = WPA3_SAE_PWE_BOTH,
        },
    };
    strlcpy((char *)cfg.sta.ssid, n.ssid, sizeof cfg.sta.ssid);
    bool ent = wifi_apply_eap(&n);
    if (!ent) {
        strlcpy((char *)cfg.sta.password, n.passwd, sizeof cfg.sta.password);
    }
    esp_wifi_set_config(WIFI_IF_STA, &cfg);

    /* Apply per-network static IP. All three fields must be non-empty
     * for static mode; otherwise we revert to DHCP for this network. */
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta) {
        esp_netif_dhcpc_stop(sta);
        if (n.static_ip[0] && n.subnet[0] && n.gateway[0]) {
            esp_netif_ip_info_t ip_info = {0};
            ip4_addr_t a;
            if (ip4addr_aton(n.static_ip, &a)) ip_info.ip.addr      = a.addr;
            if (ip4addr_aton(n.subnet,    &a)) ip_info.netmask.addr = a.addr;
            if (ip4addr_aton(n.gateway,   &a)) ip_info.gw.addr      = a.addr;
            esp_netif_set_ip_info(sta, &ip_info);

            /* Static mode disables the DHCP client, so no DNS lands on
             * the netif automatically. When the operator filled in the
             * per-network DNS field, use that; otherwise point DNS at
             * the gateway — most home routers act as a DNS forwarder,
             * which gives the same effective behaviour as DHCP would
             * have ("use whatever the upstream router uses"). */
            const char *dns_src = n.dns[0] ? n.dns : n.gateway;
            ip4_addr_t da;
            if (ip4addr_aton(dns_src, &da) && da.addr) {
                esp_netif_dns_info_t dns = {0};
                dns.ip.type = ESP_IPADDR_TYPE_V4;
                dns.ip.u_addr.ip4.addr = da.addr;
                esp_netif_set_dns_info(sta, ESP_NETIF_DNS_MAIN, &dns);
            }

            ESP_LOGI("WiFi Sta", "wifi[%d] '%s' static %s/%s via %s dns=%s%s",
                     idx, n.ssid, n.static_ip, n.subnet, n.gateway, dns_src,
                     n.dns[0] ? "" : " (gateway)");
        } else {
            esp_netif_dhcpc_start(sta);
            ESP_LOGI("WiFi Sta", "wifi[%d] '%s' DHCP", idx, n.ssid);
        }
    }
}

/* Apply a WiFi-uplink enable/disable at runtime, so the operator doesn't have
 * to reboot after flipping the switch. Lives here rather than in web_ui.c
 * because it needs wifi_apply_network() and the rotation counters, which are
 * private to this file. Persists the choice, then makes the radio match it. */
void sta_uplink_set(uint8_t enable)
{
    uint8_t was = sta_uplink_en;
    sta_uplink_en = enable ? 1 : 0;
    nvs_param_set_u8("sta_uplink_en", sta_uplink_en);
    if (sta_uplink_en == was) return;

    if (sta_uplink_en) {
        /* wifi_init_sta() deliberately installed no credentials while the
         * uplink was off, so push slot 0 in before asking to associate. */
        if (wifi_networks_count() > 0) {
            s_net_current = 0;
            s_net_retries = 0;
            wifi_apply_network(0);
            esp_wifi_connect();
            ESP_LOGI(TAG_STA, "uplink enabled — associating");
        } else {
            ESP_LOGW(TAG_STA, "uplink enabled but no networks configured");
        }
    } else {
        esp_wifi_disconnect();
        ESP_LOGI(TAG_STA, "uplink disabled — disconnecting");
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *) event_data;
        ESP_LOGI(TAG_AP, "Station "MACSTR" joined, AID=%d",
                 MAC2STR(event->mac), event->aid);
        /* MAC denylist enforcement runs at associate time — the Wi-Fi
         * driver has no built-in MAC ACL on ESP-IDF, so the cheapest
         * place to drop a banned client is the next tick, before
         * anything routes through it. */
        if (mac_deny_is_blocked(event->mac)) {
            ESP_LOGW(TAG_AP, "denied MAC " MACSTR " — deauthing",
                     MAC2STR(event->mac));
            esp_wifi_deauth_sta(event->aid);
            /* Skip the connect_count bump — the station never really
             * joined from the application's point of view. */
            return;
        }
        connect_count++;
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *) event_data;
        ESP_LOGI(TAG_AP, "Station "MACSTR" left, AID=%d, reason:%d",
                 MAC2STR(event->mac), event->aid, event->reason);
        if (connect_count > 0) connect_count--;
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (sta_uplink_en) {
            esp_wifi_connect();
            ESP_LOGI(TAG_STA, "Station started");
        } else {
            ESP_LOGI(TAG_STA, "Station started — uplink disabled, not associating");
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        bool sta_was_up = sta_connect;
        sta_connect = 0;
        uplink_state_changed();
        captive_uplink_changed(false);
        if (sta_was_up)
            ap_refresh_uplink_dns();
        /* With ETH carrying the tunnel, a lost STA only matters if its subnet
         * was advertised: reconnect so the stale route is withdrawn. (Fires
         * on every retry, hence only on the up -> down transition.) */
        if (sta_was_up && eth_connect && sta_route_en) tailscale_kick();
        /* Uplink switched off (or never on): stop here. Without this the
         * handler's own esp_wifi_connect() below turns a single disconnect
         * into an endless retry loop that keeps the radio scanning. */
        if (!sta_uplink_en) return;
        /* Multi-network rotation: stay on the current SSID for
         * WIFI_RETRIES_PER_NETWORK association attempts, then roll
         * forward to the next configured slot. Single-network setups
         * see no behaviour change because count<=1 skips the rotation. */
        int total = wifi_networks_count();
        if (total > 1) {
            s_net_retries++;
            if (s_net_retries >= WIFI_RETRIES_PER_NETWORK) {
                s_net_current = (s_net_current + 1) % total;
                s_net_retries = 0;
                ESP_LOGW(TAG_STA, "rotating to network[%d] of %d", s_net_current, total);
                wifi_apply_network(s_net_current);
            }
        }
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *) event_data;
        ESP_LOGI(TAG_STA, "Got IP:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        s_net_retries = 0;   /* successful association — clear the rotation counter */
        bool sta_was_up = sta_connect;
        sta_connect = 1;
        uplink_state_changed();
        /* Without a wired lease the STA is the uplink: take the default route
         * back from a manual ETH override that may still be in place. */
        if (!eth_connect)
            default_route_to_sta();
        captive_uplink_changed(!eth_connect);

        /* Single radio: the softAP always sits on the STA's channel -- the
         * WiFi driver moves it there itself whenever the STA (re)connects,
         * AP clients included. Measured 2026-09-16 with a forced roam from a
         * ch11 to a ch1 uplink: the radio followed at once, the AP client
         * stayed associated with its address, the only gap was ~5 s of
         * uplink DHCP, throughput unchanged. The AP *config* channel is only
         * what the AP boots on before the STA is up, so keep the learned
         * channel current for the next boot and report what the radio is
         * really on (see /api/status ap.channel).
         *
         * Earlier builds rebooted here on any config/STA mismatch
         * ("ch-realign"): behind an uplink AP that hops channels that was a
         * reboot per hop -- 27 in six days on one device -- and every reboot
         * dropped the AP clients and the tunnel for 30-40 s for nothing.
         * Re-applying the AP config live is not an option either: the esp_netif
         * restart behind esp_wifi_set_config(WIFI_IF_AP) clears NAPT
         * (lwIP netif_add zeroes netif->napt) and the ACL/PMTU hooks, so the AP
         * clients lose the internet until the next reboot (measured the same day). */
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK
            && ap_info.primary >= 1 && ap_info.primary <= 13) {
            int32_t saved = 0;
            (void)nvs_param_get_int("ap_chan_learned", &saved);
            if (saved != (int32_t)ap_info.primary) {
                (void)nvs_param_set_int("ap_chan_learned", ap_info.primary);
            }
            wifi_config_t ap_cfg;
            uint8_t prim = 0; wifi_second_chan_t sec = WIFI_SECOND_CHAN_NONE;
            esp_wifi_get_channel(&prim, &sec);
            if (esp_wifi_get_config(WIFI_IF_AP, &ap_cfg) == ESP_OK
                && ap_cfg.ap.channel != ap_info.primary) {
                ESP_LOGW(TAG_AP, "STA on ch%u, AP config ch%u: the radio follows the STA (now ch%u), "
                                 "no reboot; the next boot starts on ch%u",
                         (unsigned)ap_info.primary, (unsigned)ap_cfg.ap.channel,
                         (unsigned)prim, (unsigned)ap_info.primary);
            }
        }
        /* Cache the STA subnet CIDR so tailscale_compose_routes() can include
         * it when sta_route_en=1.  Only on ip_changed to avoid NVS wear on
         * stable same-address renewals.  The manual ts_routes textarea is
         * unaffected — this only updates "sta_route_cidr". */
        if (sta_route_en && event->ip_changed) {
            char new_cidr[20];
            cidr_from_dhcp_event(event, new_cidr, sizeof new_cidr);
            char *old_cidr = nvs_param_get_str("sta_route_cidr");
            if (!old_cidr || !old_cidr[0] || strcmp(old_cidr, new_cidr) != 0) {
                ESP_LOGI(TAG_STA, "STA subnet %s — cached for tailnet route composition", new_cidr);
                nvs_param_set_str("sta_route_cidr", new_cidr);
            }
            free(old_cidr);
        }

        /* (Re)connect Tailscale once STA has an IP. When the STA is the
         * uplink this runs on every got-IP, as upstream does: a drop, roam or
         * address change leaves microlink on a dead path otherwise. When ETH
         * carries the tunnel, leave it alone unless it isn't up yet, or the
         * STA subnet is advertised and has just appeared or changed. */
        if (!eth_connect || !tailscale_connected ||
            (sta_route_en && (!sta_was_up || event->ip_changed))) {
            tailscale_kick();
        }
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

        /* Copy the upstream DNS into the AP-side DHCP options so AP
         * clients can resolve names through us. Runs every time we
         * (re-)acquire an STA IP — DNS may have changed on the new
         * uplink, and DHCP server restart is idempotent. */
        ap_refresh_uplink_dns();

        /* Re-bind the NAPT portmap entries to the freshly-acquired
         * STA IP. portmap_install_all is idempotent — duplicate bindings
         * are cleared before the re-add. */
        portmap_install_all();
    }
}

/* Compute the network CIDR from a DHCP got-IP event.
 * Works for any interface (ETH or STA) — the ip_event_got_ip_t struct is
 * identical for IP_EVENT_ETH_GOT_IP and IP_EVENT_STA_GOT_IP.
 * The netmask is in network byte order; __builtin_popcount derives the prefix
 * length correctly regardless of byte order for contiguous masks. */
static void cidr_from_dhcp_event(const ip_event_got_ip_t *ev,
                                 char *out, size_t out_size)
{
    uint32_t net = ev->ip_info.ip.addr & ev->ip_info.netmask.addr;
    int pfx = __builtin_popcount(ev->ip_info.netmask.addr);
    ip4_addr_t n = { .addr = net };
    snprintf(out, out_size, IPSTR "/%d", IP2STR(&n), pfx);
}

/* Ethernet uplink got-IP event handler.
 *
 * Mirrors IP_EVENT_STA_GOT_IP: marks the uplink as up, spawns the Tailscale
 * connect task (if not already running), copies the DHCP-learned DNS into the
 * AP-side DHCP server, and re-binds portmap rules to the new IP.
 *
 * No channel-realign logic here — that single-radio constraint is WiFi-only.
 */
/* ETH is no longer usable (lost IP, link down or switched off). Once per
 * up -> down transition: clear its state, move the default route to the STA
 * if that has a lease, and reconnect Tailscale so the tunnel follows and the
 * ETH LAN is withdrawn from the advertised routes. */
static void eth_uplink_went_down(const char *why)
{
    if (!eth_connect) return;
    ESP_LOGI("ETH", "uplink down (%s)", why);
    eth_connect = 0;
    uplink_state_changed();
    default_route_to_sta();
    captive_uplink_changed(false);
    ap_refresh_uplink_dns();
    tailscale_kick();
    portmap_install_all(); /* re-bind forwards to the remaining uplink */
}

static void eth_ip_event_handler(void *arg, esp_event_base_t event_base,
                                  int32_t event_id, void *event_data)
{
    if (event_base != IP_EVENT) return;

    if (event_id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI("ETH", "Got IP:" IPSTR, IP2STR(&event->ip_info.ip));
        bool eth_was_up = eth_connect;
        eth_connect = 1;
        uplink_state_changed();

        /* Promote ETH to the default route now that it has a valid DHCP
         * lease.  Doing this here (not at eth_uplink_init() time) guarantees
         * lwIP's routing table already has an ETH entry when the preference
         * is set, and avoids pointing the default route at an interface with
         * no IP during the boot window when the cable may not be connected. */
        esp_netif_t *eth = esp_netif_get_handle_from_ifkey("ETH_DEF");
        if (eth)
            esp_netif_set_default_netif(eth);
        captive_uplink_changed(!eth_was_up || event->ip_changed);

        /* Cache ETH LAN CIDR for tailscale_compose_routes().
         * Only on ip_changed (first lease or address change) so stable
         * same-IP renewals never interrupt a live Tailscale session.
         * NVS "eth_route_cidr" is read by tailscale_compose_routes() at
         * connect time when eth_route_en=1; ts_routes (user manual) is
         * never modified automatically. */
        if (eth_route_en && event->ip_changed) {
            char new_cidr[20];   /* "255.255.255.255/32\0" fits in 19 chars */
            cidr_from_dhcp_event(event, new_cidr, sizeof new_cidr);
            char *old_cidr = nvs_param_get_str("eth_route_cidr");
            bool subnet_changed = !old_cidr || !old_cidr[0]
                                  || strcmp(old_cidr, new_cidr) != 0;
            free(old_cidr);
            if (subnet_changed) {
                ESP_LOGI("ETH", "ETH LAN subnet %s — cached for tailnet route composition", new_cidr);
                nvs_param_set_str("eth_route_cidr", new_cidr);
            }
        }

        /* Restart Tailscale when ETH has just come up (first lease, cable
         * back, switched back on) or its address changed: the tunnel moves
         * onto the wired path and the ETH LAN is advertised again. Stable
         * same-address renewals leave a live session alone. ip_changed is
         * false when the link returns with the same lease, hence eth_was_up. */
        if (!eth_was_up || event->ip_changed) {
            tailscale_connected = false;
            tailscale_kick();
        } else if (!tailscale_connected) {
            tailscale_kick();
        }

        /* Copy the upstream (Ethernet) DNS into the AP-side DHCP options. */
        ap_refresh_uplink_dns();

        /* Re-bind any portmap entries to the freshly-acquired Ethernet IP. */
        portmap_install_all();

    } else if (event_id == IP_EVENT_ETH_LOST_IP) {
        eth_uplink_went_down("lost IP");
    }
}

/* Link down and driver stop arrive long before IP_EVENT_ETH_LOST_IP (which
 * waits out CONFIG_NETIF_IP_LOST_TIMER_INTERVAL), so fail over on those. */
static void eth_link_event_handler(void *arg, esp_event_base_t event_base,
                                   int32_t event_id, void *event_data)
{
    if (event_base != ETH_EVENT) return;
    if (event_id == ETHERNET_EVENT_DISCONNECTED) {
        eth_uplink_went_down("link down");
    } else if (event_id == ETHERNET_EVENT_STOP) {
        eth_uplink_went_down("stopped");
    }
}

/* Initialize soft AP. NVS-prefer: 'ap_ssid' / 'ap_passwd' from the
 * project namespace, falling back to Kconfig only on first boot before
 * the operator runs the setup wizard. The channel is auto-selected to
 * match the uplink (see below) — it is not operator-settable. */
esp_netif_t *wifi_init_softap(void)
{
    esp_netif_t *esp_netif_ap = esp_netif_create_default_wifi_ap();
    /* Configure the offer once, before AP startup. Runtime DNS updates use
     * esp_netif_set_dns_info and preserve DHCP's lease table. */
    uint8_t offer_dns = DHCPS_OFFER_DNS;
    ESP_ERROR_CHECK(esp_netif_dhcps_option(esp_netif_ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns,
                                           sizeof offer_dns));

    /* Optional AP-side IP override. Empty NVS keys → keep the default
     * 192.168.4.1/24. When both are set and parse cleanly we stop the
     * DHCP server, re-install the IP/mask/gateway (gw == AP IP), then
     * restart DHCP so the new pool range is computed from the new IP. */
    char *nvs_ap_ip   = nvs_param_get_str("ap_ip");
    char *nvs_ap_mask = nvs_param_get_str("ap_mask");
    if (nvs_ap_ip && nvs_ap_ip[0] && nvs_ap_mask && nvs_ap_mask[0]) {
        ip4_addr_t ip_a, mask_a;
        if (ip4addr_aton(nvs_ap_ip,   &ip_a)
            && ip4addr_aton(nvs_ap_mask, &mask_a)
            && ip_a.addr != 0 && mask_a.addr != 0) {
            esp_netif_ip_info_t ip_info = {
                .ip      = { .addr = ip_a.addr },
                .netmask = { .addr = mask_a.addr },
                .gw      = { .addr = ip_a.addr },  /* AP is its own gw */
            };
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_stop(esp_netif_ap));
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_ip_info(esp_netif_ap, &ip_info));
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_dhcps_start(esp_netif_ap));
            ESP_LOGI(TAG_AP, "wifi_init_softap: custom AP %s/%s",
                     nvs_ap_ip, nvs_ap_mask);
        } else {
            ESP_LOGW(TAG_AP, "wifi_init_softap: bad ap_ip/ap_mask in NVS, using default");
        }
    }
    free(nvs_ap_ip);
    free(nvs_ap_mask);

    char *nvs_ssid = nvs_param_get_str("ap_ssid");
    char *nvs_pw   = nvs_param_get_str("ap_passwd");
    const char *use_ssid = (nvs_ssid && nvs_ssid[0]) ? nvs_ssid : EXAMPLE_ESP_WIFI_AP_SSID;
    const char *use_pw   = (nvs_pw   && nvs_pw[0])   ? nvs_pw   : EXAMPLE_ESP_WIFI_AP_PASSWD;
    /* Throughput-regression fix (2026-05-24): the ESP32-S3 has a single
     * 2.4 GHz radio shared by AP and STA. If the two interfaces sit on
     * different channels the radio has to time-share between them, which
     * collapses throughput by ~5-10x (measured ~1200x in the worst case
     * during this hunt). The AP channel is therefore NOT operator-settable;
     * it is auto-selected to match the uplink. Selection priority:
     *
     *   1. `ap_chan_learned` NVS — last STA channel we saw on
     *      assoc, saved by the IP_EVENT_STA_GOT_IP handler. After
     *      one successful STA assoc + reboot, AP comes up on the
     *      home WiFi channel automatically.
     *   2. Kconfig default — fresh device, no NVS state yet
     *
     * Note: in-place AP retune via esp_wifi_set_config(WIFI_IF_AP) from
     * the IP_EVENT_STA_GOT_IP handler tears the AP netif and drops the
     * byte-counter / NAT hooks, so we deliberately do NOT retune at
     * runtime — only save the learned channel for the next boot. */
    /* Selection: learned STA channel from NVS if we have one, otherwise
     * the Kconfig default. The legacy operator-pinned `ap_channel` NVS knob
     * is gone — re-honouring it would just pin us back into the 5-10x
     * throughput hole on the single radio. The Web UI now shows the channel
     * read-only (it follows the uplink). */
    int32_t channel = EXAMPLE_ESP_WIFI_CHANNEL;
    int32_t learned = 0;
    if (nvs_param_get_int("ap_chan_learned", &learned) == ESP_OK
        && learned >= 1 && learned <= 13) {
        channel = learned;
    }

    /* Hidden SSID — when set, the AP doesn't broadcast its name in
     * beacons. Clients still need the SSID to connect; this just stops
     * casual scanners from listing it. */
    uint8_t hidden = 0;
    nvs_param_get_u8("ap_hidden", &hidden);

    wifi_config_t wifi_ap_config = {
        .ap = {
            .ssid_len = strlen(use_ssid),
            .channel = (uint8_t)channel,
            .max_connection = EXAMPLE_MAX_STA_CONN,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = { .required = false },
            .ssid_hidden = hidden ? 1 : 0,
        },
    };
    strlcpy((char*)wifi_ap_config.ap.ssid,     use_ssid, sizeof wifi_ap_config.ap.ssid);
    strlcpy((char*)wifi_ap_config.ap.password, use_pw,   sizeof wifi_ap_config.ap.password);
    if (use_pw[0] == '\0') wifi_ap_config.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_ap_config));
    ESP_LOGI(TAG_AP, "wifi_init_softap: SSID '%s' channel %d (from %s)",
             use_ssid, (int)channel,
             (nvs_ssid && nvs_ssid[0]) ? "NVS" : "Kconfig");

    /* WARN level on purpose: the runtime default log level is WARN, so
     * this is the one line a first-time flasher actually sees on serial
     * telling them which network to join (issue #9). */
    esp_netif_ip_info_t ap_ip_info;
    if (esp_netif_get_ip_info(esp_netif_ap, &ap_ip_info) == ESP_OK) {
        ESP_LOGW(TAG_AP, "AP '%s' starting - connect to it and open http://" IPSTR "/",
                 use_ssid, IP2STR(&ap_ip_info.ip));
    }

    free(nvs_ssid);
    free(nvs_pw);
    return esp_netif_ap;
}

/* Initialize wifi station. Reads the network list (wifi_networks_init
 * migrated the legacy single-network keys into slot 0 on first boot),
 * applies slot 0, and falls back to the Kconfig defaults only when the
 * list is completely empty (genuinely fresh device). */
esp_netif_t *wifi_init_sta(void)
{
    esp_netif_t *esp_netif_sta = esp_netif_create_default_wifi_sta();

    /* Propagate the device-wide hostname into the STA netif so it lands
     * in DHCP Option 12 — upstream routers / DNS servers use this to
     * label the lease (e.g. "esp32-tailscale-dev" in the home router's
     * client table instead of an opaque MAC). Set before esp_wifi_start
     * so the first DISCOVER carries it. */
    char *nvs_hostname = nvs_param_get_str("hostname");
    if (nvs_hostname && nvs_hostname[0]) {
        esp_netif_set_hostname(esp_netif_sta, nvs_hostname);
        ESP_LOGI(TAG_STA, "STA hostname → '%s'", nvs_hostname);
    }
    free(nvs_hostname);

    /* Uplink disabled: leave the STA netif created (the AP DNS copy, ACL
     * hooks and route composition all reference it) but install no
     * credentials and never associate. Returning early also avoids writing
     * the Kconfig placeholder SSID into the driver, which is what used to
     * leave an unprovisioned board scanning forever. */
    if (!sta_uplink_en) {
        ESP_LOGI(TAG_STA, "wifi_init_sta: WiFi uplink disabled — AP-only, not associating");
        return esp_netif_sta;
    }

    if (wifi_networks_count() > 0) {
        ESP_LOGI(TAG_STA, "wifi_init_sta: %d network(s) configured, starting with slot 0",
                 wifi_networks_count());
        s_net_current = 0;
        s_net_retries = 0;
        wifi_apply_network(0);
    } else {
        /* Our list is empty — but esp_wifi keeps its own NVS-backed
         * config under partition phy/nvs.net80211. Read it back and, if
         * a real SSID is already cached there, migrate it into our list
         * so we own it going forward. Otherwise fall through to the
         * Kconfig default. Never blindly overwrite a working config. */
        wifi_config_t cur;
        if (esp_wifi_get_config(WIFI_IF_STA, &cur) == ESP_OK && cur.sta.ssid[0]) {
            wifi_network_t n = {0};
            strlcpy(n.ssid,   (const char *)cur.sta.ssid,     sizeof n.ssid);
            strlcpy(n.passwd, (const char *)cur.sta.password, sizeof n.passwd);
            n.valid = 1;
            wifi_networks_set_all(&n, 1);
            ESP_LOGI(TAG_STA, "wifi_init_sta: migrated esp_wifi cached SSID '%s' into slot 0",
                     n.ssid);
        } else {
            wifi_config_t cfg = {
                .sta = {
                    .scan_method        = WIFI_ALL_CHANNEL_SCAN,
                    .failure_retry_cnt  = EXAMPLE_ESP_MAXIMUM_RETRY,
                    .threshold.authmode = ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD,
                    .sae_pwe_h2e        = WPA3_SAE_PWE_BOTH,
                },
            };
            strlcpy((char *)cfg.sta.ssid,     EXAMPLE_ESP_WIFI_STA_SSID,     sizeof cfg.sta.ssid);
            strlcpy((char *)cfg.sta.password, EXAMPLE_ESP_WIFI_STA_PASSWD, sizeof cfg.sta.password);
            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
            ESP_LOGI(TAG_STA, "wifi_init_sta: no networks saved, using Kconfig default");
        }
    }

    return esp_netif_sta;
}

void softap_set_dns_addr(esp_netif_t *esp_netif_ap,esp_netif_t *esp_netif_sta)
{
    /* Choose the DNS we hand out to AP clients via DHCP Option 6:
     *   0. DNS relay ON → we are the resolver — hand out our own AP IP.
     *   1. NVS "ap_dns" if the operator set a custom one (e.g. 1.1.1.1
     *      to bypass the upstream router's resolver).
     *   2. Otherwise mirror whatever the STA learned upstream, which is
     *      what the AP DHCP server traditionally did. Not with an exit node.
     *   3. Final fallback 1.1.1.1 so clients never cache the AP IP as a
     *      "DNS server" by accident when neither STA nor override is set
     *      (boot-time window — the old repo had this constant, the new
     *      one regressed without it). */
    esp_netif_dns_info_t dns = {0};
    bool used_override = false;
    if (dns_relay_is_enabled() && dns_relay_is_healthy()) {
        esp_netif_ip_info_t ap_ip = {0};
        if (esp_netif_get_ip_info(esp_netif_ap, &ap_ip) == ESP_OK && ap_ip.ip.addr) {
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            dns.ip.u_addr.ip4.addr = ap_ip.ip.addr;
            used_override = true;
        }
    }
    if (!used_override) {
        char *ap_dns_str = nvs_param_get_str("ap_dns");
        if (ap_dns_str && ap_dns_str[0]) {
            ip4_addr_t a;
            if (ip4addr_aton(ap_dns_str, &a) && a.addr) {
                dns.ip.type = ESP_IPADDR_TYPE_V4;
                dns.ip.u_addr.ip4.addr = a.addr;
                used_override = true;
            }
        }
        free(ap_dns_str);
    }
    /* With an exit node the uplink's resolver is not handed out: queries to
     * it would leave through the uplink. 1.1.1.1 goes through the tunnel. */
    if (!used_override && esp_netif_sta && !lwip_route_hook_exit_node_in_use()) {
        esp_netif_get_dns_info(esp_netif_sta, ESP_NETIF_DNS_MAIN, &dns);
    }
    if (dns.ip.u_addr.ip4.addr == 0) {
        ip4_addr_t a;
        ip4addr_aton("1.1.1.1", &a);
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        dns.ip.u_addr.ip4.addr = a.addr;
    }

    esp_netif_dns_info_t current = {0};
    if (esp_netif_get_dns_info(esp_netif_ap, ESP_NETIF_DNS_MAIN, &current) == ESP_OK &&
        current.ip.type == dns.ip.type && current.ip.u_addr.ip4.addr == dns.ip.u_addr.ip4.addr)
        return;
    /* ESP-IDF updates the server DNS in TCP/IP context without stopping it.
     * A stop/start clears leases and can reissue an address still in use. */
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_dns_info(esp_netif_ap, ESP_NETIF_DNS_MAIN, &dns));

    if (used_override) {
        ESP_LOGI(TAG_AP, "AP DHCP-offered DNS = %u.%u.%u.%u (operator override)",
                 (unsigned)(dns.ip.u_addr.ip4.addr        & 0xff),
                 (unsigned)((dns.ip.u_addr.ip4.addr >> 8) & 0xff),
                 (unsigned)((dns.ip.u_addr.ip4.addr >> 16)& 0xff),
                 (unsigned)((dns.ip.u_addr.ip4.addr >> 24)& 0xff));
    }
}

/* Why the last reboot happened, beyond esp_reset_reason()'s coarse code.
 * Set in NVS ("reboot_why") just before a deliberate esp_restart(), then read
 * + cleared once at boot into here so the web status and SD log can report it
 * (e.g. "ch-realign 11->1"). Empty when the reset wasn't one we tagged. */
char g_reboot_why[32] = {0};

void app_main(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(AP_DNS_EVENT, ESP_EVENT_ANY_ID, ap_dns_refresh_event, NULL));

    //Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* Install the ESP_LOG ring buffer + RTC-NOINIT pre-crash buffer as
     * early as possible so the boot-time output is recoverable from
     * the /log page (live ring) and from /diag after a PANIC/WDT
     * (the pre-crash slice in slow RTC RAM survives reboot). */
    log_capture_init(0);

    /* Record the current boot in the rst_hist ring buffer NOW — before
     * any other subsystem can crash, so the row is on disk even if init
     * goes wrong further down. Classifies the reset reason (with FLASH
     * / ROLLBACK detection via the app-SHA8 fingerprint trick), shifts
     * the prior 10 boots down a slot, and stamps hist[0]. */
    reset_history_record_boot();

    /* AP-side DNS forwarder. Spawn early so the task is up by the time
     * wifi_init_softap publishes the AP IP — set_bind_addr triggers the
     * (re-)bind. Loads enable + upstream-override from NVS itself. */
    static const dns_relay_tunnel_t dns_tunnel = {
        .in_use = lwip_route_hook_exit_node_in_use,
        .query = lwip_route_hook_dns_query,
    };
    dns_relay_set_tunnel(&dns_tunnel);
    captive_portal_init(); /* off unless enabled in the web UI */
    dns_relay_init();
    dns_relay_set_state_cb(dns_relay_state_cb);

    /* If a core dump was saved on the previous boot, extract a one-line
     * summary (task name + PC + first backtrace frames) and persist it
     * to NVS so the telemetry "CRASH" column has something to send.
     * Erase the coredump after reading so the next panic gets a fresh
     * slot — the partition only ever holds the latest dump. */
    if (esp_core_dump_image_check() == ESP_OK) {
        esp_core_dump_summary_t *sum = malloc(sizeof(*sum));
        if (sum && esp_core_dump_get_summary(sum) == ESP_OK) {
            /* Capture enough frames to see PAST the abort() machinery. An
             * abort-based panic (assert, "task should not return", heap
             * check) ALWAYS starts panic_abort -> esp_system_abort -> abort,
             * so the first 3 frames are identical for every such crash — the
             * real culprit is deeper. Record up to 10 frames in a loop so the
             * signature is actually debuggable from Diagnostics + telemetry. */
            char crash_info[256];
            const uint32_t *bt = sum->exc_bt_info.bt;
            int bt_n = sum->exc_bt_info.depth;
            if (bt_n > 10) bt_n = 10;
            int off = snprintf(crash_info, sizeof(crash_info),
                               "task=%s pc=0x%08lx bt=",
                               sum->exc_task, (unsigned long)sum->exc_pc);
            for (int i = 0; i < bt_n && off > 0 && off < (int)sizeof(crash_info); i++) {
                off += snprintf(crash_info + off, sizeof(crash_info) - off,
                                "%s0x%08lx", i ? "," : "", (unsigned long)bt[i]);
            }
            ESP_LOGE("crashlog", "*** LAST PANIC: %s ***", crash_info);
            nvs_handle_t ch;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &ch) == ESP_OK) {
                nvs_set_str(ch, "last_crash", crash_info);
                /* Best-effort wallclock — SNTP usually hasn't synced this
                 * early in boot, store whatever we have (0 → "unknown"). */
                time_t crash_t = 0;
                time(&crash_t);
                uint32_t crash_at = (crash_t > 1700000000)
                                    ? (uint32_t)crash_t : 0;
                nvs_set_u32(ch, "last_crash_at", crash_at);
                nvs_commit(ch);
                nvs_close(ch);
            }
            /* Attach the one-liner to the matching reset_history row.
             * hist[0] is the current (recovery) boot for the panic we
             * just decoded — the core-dump partition only ever holds
             * the latest panic, so this is exactly the right slot. */
            reset_history_set_current_crash(crash_info);
        }
        free(sum);
        esp_core_dump_image_erase();
    } else {
        /* No coredump this boot -> whatever "last_crash" holds belongs to an
         * OLDER panic that was already reported. Telemetry gates the
         * signature on last_rst being a crash code, and BROWNOUT / WDT
         * resets produce no coredump, so without this erase they re-sent the
         * previous panic's signature and the fleet view showed a phantom
         * repeat crash. The signature now lives for exactly the one boot
         * that follows the panic. */
        nvs_handle_t ch;
        if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &ch) == ESP_OK) {
            nvs_erase_key(ch, "last_crash");
            nvs_erase_key(ch, "last_crash_at");
            nvs_commit(ch);
            nvs_close(ch);
        }
    }

    /* Tailscale (microlink) settings — separate NVS keys (ts_*); loader
     * lives in tailscale_manager.c. Microlink lifecycle wires in later
     * once WiFi STA has an IP. */
    tailscale_init();

    /* Per-interface subnet routing flags — loaded once at boot.
     * eth_route_en defaults 1 (zero-touch on ETH hardware).
     * sta_route_en defaults 0 (opt-in for WiFi-only compat). */
    {
        uint8_t v = 1;
        nvs_param_get_u8("eth_route_en", &v);
        eth_route_en = v;
    }
    {
        uint8_t v = 0;
        nvs_param_get_u8("sta_route_en", &v);
        sta_route_en = v;
    }

    /* WiFi STA uplink switch. Absent key = never configured, so derive the
     * default instead of forcing one: a board that already has saved WiFi
     * networks was provisioned as a WiFi router and must keep working across
     * an update, while a fresh board gets the wired-first default. Any
     * explicit operator choice is stored and wins from then on. */
    {
        uint8_t v = 0;
        if (nvs_param_get_u8("sta_uplink_en", &v) == ESP_OK) {
            sta_uplink_en = v ? 1 : 0;
        } else {
            sta_uplink_en = (wifi_networks_count() > 0) ? 1 : 0;
            ESP_LOGI("main", "sta_uplink_en unset — defaulting to %s (%d saved network(s))",
                     sta_uplink_en ? "on" : "off", wifi_networks_count());
        }
    }

    /* MTU / MSS clamp / PMTU manager. Owns the wg netif MTU plus the AP
     * hook clamp values. Loads NVS now; the 30 s poll timer takes over
     * once microlink + the wg netif exist. */
    tailscale_mtu_init();

    /* Anonymous telemetry — privacy-respecting flash/boot/heartbeat
     * reporter. Spawns a low-priority task that waits for ap_connect
     * before its first send. */
    telemetry_init();

    /* Exit-node default-route supervisor. Background task flips
     * netif_default between STA and the WireGuard netif depending on
     * tailscale_exit_node_ip. Self-paces until netifs exist. */
    lwip_route_hook_init();

    /* ACL firewall — initialise the in-memory rule tables, then load any
     * persisted rules from NVS. The actual packet-filter hook lands in
     * the netif_hooks slice; this just makes the rules queryable. */
    load_acl_rules();

    /* SD flight-recorder. Mounts the microSD and (if previously enabled
     * in NVS) starts the writer task. Installs a vprintf hook (chain:
     * sdlog -> UART). Stays dark with no crash when no card is present. */
    sdlog_init();

    /* Report why the previous boot rebooted (set in NVS before our deliberate
     * esp_restart paths — e.g. channel realign). Read AFTER sdlog_init so the
     * line lands in the SD flight recorder; cache for the web status; clear so
     * it's one-shot (a later untagged SW reset then shows a plain reason). */
    {
        char *why = nvs_param_get_str("reboot_why");
        if (why && why[0]) {
            strlcpy(g_reboot_why, why, sizeof g_reboot_why);
            ESP_LOGW("boot", "previous reboot cause: %s", g_reboot_why);
            (void)nvs_param_set_str("reboot_why", "");
        }
        free(why);
    }

    /* Initialize event group */
    s_wifi_event_group = xEventGroupCreate();

    /* Register Event handler */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                    ESP_EVENT_ANY_ID,
                    &wifi_event_handler,
                    NULL,
                    NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                    IP_EVENT_STA_GOT_IP,
                    &wifi_event_handler,
                    NULL,
                    NULL));

    /*Initialize WiFi */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

    /* Initialize AP */
    ESP_LOGI(TAG_AP, "ESP_WIFI_MODE_AP");
    esp_netif_t *esp_netif_ap = wifi_init_softap();
    /* Apply custom/fallback DNS even when neither uplink ever acquires IP. */
    ap_refresh_uplink_dns();

    /* Tell the DNS relay which IP to bind on (the freshly-configured
     * AP IP). The relay task watches this and (re-)binds on change. */
    {
        esp_netif_ip_info_t ap_ip = {0};
        if (esp_netif_get_ip_info(esp_netif_ap, &ap_ip) == ESP_OK && ap_ip.ip.addr) {
            dns_relay_set_bind_addr(ap_ip.ip.addr);
        }
    }

    /* Initialize STA */
    ESP_LOGI(TAG_STA, "ESP_WIFI_MODE_STA");
    esp_netif_t *esp_netif_sta = wifi_init_sta();

    /* Start WiFi */
    ESP_ERROR_CHECK(esp_wifi_start() );

    /* DNS-only DHCP renewals do not emit got-IP. Refresh periodically so
     * changes to a leased interface's resolver still reach AP DHCP. */
    const esp_timer_create_args_t dns_poll_args = {
        .callback = ap_dns_poll,
        .name = "ap_dns_poll",
    };
    esp_timer_handle_t dns_poll_timer;
    ESP_ERROR_CHECK(esp_timer_create(&dns_poll_args, &dns_poll_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(dns_poll_timer, 5000000));

    /* WiFi power save. The IDF default (modem sleep, WIFI_PS_MIN_MODEM)
     * stays unless NVS "wifi_ps" is 0: with modem sleep the station only
     * listens at DTIM beacons, so anything sent TO the router waits for
     * the next one -- measured on the reference router: LAN ping 1-135 ms
     * (average ~50) against 1-35 ms (average ~8) with power save off, and
     * the same shift on the tunnel RTT. Throughput does not change. Off
     * costs more current, which is why it is a choice and not the default. */
    {
        uint8_t ps = 1;
        nvs_param_get_u8("wifi_ps", &ps);
        if (ps == 0) {
            esp_wifi_set_ps(WIFI_PS_NONE);
            ESP_LOGI("main", "WiFi power save off (NVS wifi_ps=0)");
        }
    }

    /* Optional TX-power override. NVS "tx_pwr" is a u8 in 0.25 dBm
     * steps (matches esp_wifi_set_max_tx_power): valid range is 8..84
     * (≈ 2..21 dBm). 0/unset means leave the IDF default in place. */
    {
        uint8_t tx_pwr = 0;
        nvs_param_get_u8("tx_pwr", &tx_pwr);
        if (tx_pwr >= 8 && tx_pwr <= 84) {
            esp_wifi_set_max_tx_power((int8_t)tx_pwr);
            ESP_LOGI("main", "TX power → %u (%.2f dBm)", tx_pwr, tx_pwr * 0.25f);
        }
    }

    /* Bring the rest of the router up immediately. Earlier this code
     * blocked on xEventGroupWaitBits until the STA either connected or
     * gave up — but the AP-side services (web UI, NAPT, ACL hooks)
     * shouldn't depend on the uplink being up. The operator may need
     * the web UI precisely to configure the STA. The DNS-to-AP copy
     * has moved into the IP_EVENT_STA_GOT_IP handler so it still
     * runs whenever the uplink (re-)acquires an address. */

    /* STA is the initial default route; eth_ip_event_handler promotes ETH
     * to default once it acquires a DHCP lease, ensuring lwIP's routing
     * table has a valid ETH route before the preference is changed. */
    esp_netif_set_default_netif(esp_netif_sta);

#ifdef CONFIG_ETH_W5500_ENABLED
    /* W5500 Ethernet uplink — preferred over WiFi STA when present.
     * eth_uplink_init() returns NULL gracefully if the hardware is absent,
     * leaving WiFi-only operation unchanged.  Default-netif promotion is
     * deferred to IP_EVENT_ETH_GOT_IP (see eth_ip_event_handler). */
    esp_netif_t *eth_netif = eth_uplink_init();
    if (eth_netif) {
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                        IP_EVENT_ETH_GOT_IP,
                        &eth_ip_event_handler,
                        NULL, NULL));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                        IP_EVENT_ETH_LOST_IP,
                        &eth_ip_event_handler,
                        NULL, NULL));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(ETH_EVENT,
                        ETHERNET_EVENT_DISCONNECTED,
                        &eth_link_event_handler,
                        NULL, NULL));
        ESP_ERROR_CHECK(esp_event_handler_instance_register(ETH_EVENT,
                        ETHERNET_EVENT_STOP,
                        &eth_link_event_handler,
                        NULL, NULL));
    }
#endif

    /* Enable napt on the AP netif */
    if (esp_netif_napt_enable(esp_netif_ap) != ESP_OK) {
        ESP_LOGE(TAG_STA, "NAPT not enabled on the netif: %p", esp_netif_ap);
    }

    /* ACL packet filter — install netif input/linkoutput hooks so the
     * four ACL chains (to_esp / from_esp / to_ap / from_ap) actually
     * drop denied traffic. Must run AFTER esp_wifi_start so the netifs
     * exist and have their default input/linkoutput function pointers. */
    netif_hooks_init();

    /* Install the router's ACL hooks before SNMP wraps the same netif
     * pointers. Reversing that order can make the two wrappers call each
     * other after SNMP's next scan. SNMP still starts before the web UI so
     * its temperature-sensor owner is ready for status requests. */
    snmp_agent_init();
    ddns_init(&s_ddns_platform);

    /* STA TTL hop-limit override — 0 = passthrough, else every outgoing
     * IPv4 frame's TTL is rewritten to this value. Operator config from
     * the Network tab, persisted under NVS "sta_ttl" (u8). */
    {
        uint8_t ttl = 0;
        nvs_param_get_u8("sta_ttl", &ttl);
        netif_hooks_set_sta_ttl(ttl);
        if (ttl) ESP_LOGI("main", "STA TTL override → %u", (unsigned)ttl);
    }

    /* Load the multi-network table BEFORE wifi_init_sta runs — that
     * function reads it to set up the initial association. The init
     * also migrates the legacy single-network NVS keys into slot 0
     * on first boot. */
    wifi_networks_init();

    /* DHCP reservation table — read now so the cached lookups are
     * ready before the AP netif starts handing out leases. The
     * matching DHCP-server hook lives in components/dhcpserver/. */
    dhcp_reservations_init();

    /* Apply POSIX timezone before SNTP runs — so the first time-of-day
     * print after the first sync renders in local time. Empty NVS value
     * falls through to UTC, which is what libc would have used anyway. */
    {
        char *tz = nvs_param_get_str("tz");
        setenv("TZ", (tz && tz[0]) ? tz : "UTC0", 1);
        tzset();
        if (tz && tz[0]) {
            ESP_LOGI("main", "timezone → %s", tz);
        }
        free(tz);
    }

    /* Port-forwarding (NAPT portmap) table — load from NVS now; the
     * actual lwIP bindings are installed from the IP_GOT_IP handler
     * once we know the STA's bind IP. */
    portmap_init();

    /* MAC denylist — the AP_STACONNECTED handler consults this cache
     * (lock-free) to decide whether to deauth the freshly-associated
     * station before it gets anywhere. */
    mac_deny_init();

    /* OTA — manual web upload handler + (optionally) the GitHub poller.
     * Init must precede web_ui so the handler is ready when the server
     * starts; the poller task self-paces with a 20 s settle delay so
     * it doesn't fight the boot-time WiFi bring-up. */
    ota_init();

    /* HTTP server with the embedded SPA at / + the JSON API endpoints. */
    web_ui_init();

    /* Serial REPL on UART0 (115200 8N1). Starts last so every other
     * subsystem the commands can poke is ready by the time the prompt
     * appears. Type `help` over `pio device monitor` / `idf.py monitor`. */
    cli_init();

    /* Confirm this image is healthy so the bootloader rollback (enabled via
     * CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE) doesn't revert a fresh OTA on the
     * next reboot. Reaching the end of app_main means every subsystem came up
     * without an ESP_ERROR_CHECK abort or early panic, and the web server + AP
     * are live — a strong "boot succeeded" signal. We validate EARLY on
     * purpose: a tagged reboot can fire within seconds of the STA
     * acquiring an IP, and must not be allowed to roll back a good image. */
    {
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t ota_state;
        if (running
            && esp_ota_get_state_partition(running, &ota_state) == ESP_OK
            && ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
                ESP_LOGI("ota", "OTA image confirmed valid — rollback cancelled");
            } else {
                ESP_LOGW("ota", "failed to mark OTA image valid");
            }
        }
    }
}
