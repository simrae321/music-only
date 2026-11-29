/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
#include "net.h"
#include "config.h"
#include "board.h"
#include "name.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "lwip/sockets.h"
#include "lwip/inet_chksum.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip4.h"
#include <errno.h>
#if BOARD_HAS_ETH
#include "esp_eth.h"
#endif

static const char *TAG = "net";
static EventGroupHandle_t s_events;
#define CONNECTED_BIT BIT0
#define LEFT_BIT      BIT1              /* the link has gone (our own disconnect has finished) */
#define WIRED_BIT     BIT2              /* on the network by cable (has an address there) */
#define WIFI_READY_BIT BIT3             /* the Wi-Fi driver is set up (start: the cable decides if it goes on) */

#define NVS_NS "media"

static SemaphoreHandle_t s_lock;         /* guards the strings below */
static SemaphoreHandle_t s_https;        /* one https connection at a time */
static SemaphoreHandle_t s_switch;       /* one scan / switch / rejoin at a time */
static esp_netif_t *s_netif;
static char s_ssid[33], s_pass[65];
static char s_ip[16];
static bool s_from_settings;
static volatile bool s_failed, s_hold;      /* s_hold: we are driving the radio, no auto-reconnect */
static volatile int s_reason;

/* the web page's requests, done on the link-check task (s_lock guards these) */
typedef enum { REQ_NONE, REQ_TRY, REQ_FORGET } net_req_t;
static TaskHandle_t s_check;
static volatile net_req_t s_req;
static char s_req_ssid[33], s_req_pass[65];
static net_try_t s_try;
#define TRY_MS 30000                         /* how long a web join gets before going back */

/* the setup network (see "the setup network" below) */
#ifdef SETUP_AP_SSID
#define SETUP_SSID_BUILD SETUP_AP_SSID       /* config.h's: until the player has a name of its own */
#else
#define SETUP_SSID_BUILD NAME_DEFAULT " setup"
#endif
#ifndef SETUP_AP_PASS
#define SETUP_AP_PASS "musiconly"          /* config.h can #define its own: 8-63 characters, or "" for none */
#endif
#define SETUP_AFTER_S   120                  /* off the network this long: open the setup network */
#define SETUP_RETRY_S   30                   /* meanwhile try the network again this often, while no one's on it */
#define SETUP_LINGER_S  90                   /* joined, with a phone on it: stay open this long (the page shows how it went) */
#define SETUP_IP        "192.168.4.1"
static esp_netif_t *s_ap_netif;
static volatile bool s_ap_on, s_ap_had_client;
static volatile int s_ap_clients;
static volatile TickType_t s_eager_until;    /* while the setup network is open: retry drops until then (a join) */
static TaskHandle_t s_dns_task;

/* the network cable (see "the network cable" below) */
static volatile bool s_cable;                /* plugged in: the link is up */
static volatile bool s_wifi_off;             /* the Wi-Fi is off because the board is on the cable */
static volatile TickType_t s_cable_since;
static volatile int s_eth_mbps;
static volatile bool s_eth_full;
static volatile bool s_boot_wait;            /* start: the Wi-Fi waits to hear about the cable (POE-ETH) */
#define BOOT_ADDR_WAIT_MS 6000               /* start, cable in: this long for its address before the Wi-Fi goes on */
static char s_eth_ip[16];
#define CABLE_GRACE_S 20                     /* cable in, no address yet: hold the setup network this long */
#if BOARD_HAS_ETH
static esp_netif_t *s_eth_netif;
static esp_eth_handle_t s_eth;
#endif

static bool wired(void) { return s_events && (xEventGroupGetBits(s_events) & WIRED_BIT) != 0; }

/* ------------------------------------------------------------ saved network */
static bool load_saved(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t ls = sizeof(s_ssid), lp = sizeof(s_pass);
    bool ok = nvs_get_str(h, "ssid", s_ssid, &ls) == ESP_OK && s_ssid[0];
    if (ok && nvs_get_str(h, "pass", s_pass, &lp) != ESP_OK) s_pass[0] = 0;
    nvs_close(h);
    if (!ok) s_ssid[0] = 0;
    return ok;
}

static void save_network(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", pass ? pass : "");
        nvs_commit(h);
        nvs_close(h);
    }
}

static void load_fallback(void)
{
    s_ssid[0] = s_pass[0] = 0;
    if (strcmp(WIFI_SSID, "YOUR_NETWORK_NAME") != 0) {       /* config.h still has the placeholder */
        strlcpy(s_ssid, WIFI_SSID, sizeof(s_ssid));
        strlcpy(s_pass, WIFI_PASS, sizeof(s_pass));
    }
}

/* Hand the current s_ssid/s_pass to the Wi-Fi driver. */
static void apply_config(void)
{
    wifi_config_t wc = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy((char *)wc.sta.ssid, s_ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, s_pass, sizeof(wc.sta.password));
    xSemaphoreGive(s_lock);
    wc.sta.threshold.authmode = wc.sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;   /* WPA2 or better */
    wc.sta.pmf_cfg.capable = true;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;              /* WPA3 networks (many phone hotspots) */
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;          /* the strongest of several access points */
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
}

/* ------------------------------------------------------------ events */
static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_ssid[0]) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(s_events, CONNECTED_BIT);
        xEventGroupSetBits(s_events, LEFT_BIT);
        s_ip[0] = 0;
        if (s_hold) return;                                    /* scan / switch: our own disconnect */
        if (d->reason != WIFI_REASON_ASSOC_LEAVE) {             /* "we left" isn't a failure */
            s_reason = d->reason;
            s_failed = true;
        }
        /* with the setup network open, each attempt makes the radio hop channels and the phone on
         * it loses the board: retry now only during a join, otherwise check_task tries now and then */
        bool now = !s_ap_on || (int32_t)(s_eager_until - xTaskGetTickCount()) > 0;
        ESP_LOGW(TAG, "Wi-Fi disconnected from %s (reason %d)%s", s_ssid, (int)d->reason,
                 now ? " - retrying" : " - trying again later");
        if (s_ssid[0] && now) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        s_ap_clients++;
        s_ap_had_client = true;
        ESP_LOGI(TAG, "a phone or computer joined the setup network (%d on it)", s_ap_clients);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_ap_clients > 0) s_ap_clients--;
        ESP_LOGI(TAG, "one left the setup network (%d on it)", s_ap_clients);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "Got IP address: %s", s_ip);
        s_failed = false;
        s_reason = 0;
        xEventGroupSetBits(s_events, CONNECTED_BIT);
    }
#if BOARD_HAS_ETH
    else if (base == ETH_EVENT && id == ETHERNET_EVENT_CONNECTED) {
        eth_speed_t sp = ETH_SPEED_100M;
        eth_duplex_t dx = ETH_DUPLEX_FULL;
        esp_eth_ioctl(s_eth, ETH_CMD_G_SPEED, &sp);
        esp_eth_ioctl(s_eth, ETH_CMD_G_DUPLEX_MODE, &dx);
        s_eth_mbps = sp == ETH_SPEED_100M ? 100 : 10;
        s_eth_full = dx == ETH_DUPLEX_FULL;
        s_cable_since = xTaskGetTickCount();
        s_cable = true;
        ESP_LOGI(TAG, "network cable plugged in (%d Mbit/s, %s duplex): asking the router for an address",
                 s_eth_mbps, s_eth_full ? "full" : "half");
    } else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED) {
        s_cable = false;
        bool was = wired();
        xEventGroupClearBits(s_events, WIRED_BIT);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_eth_ip[0] = 0;
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "network cable unplugged%s", was ? " - switching the Wi-Fi back on" : "");
        if (s_check) xTaskNotifyGive(s_check);
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        snprintf(s_eth_ip, sizeof(s_eth_ip), IPSTR, IP2STR(&e->ip_info.ip));
        xSemaphoreGive(s_lock);
        xEventGroupSetBits(s_events, WIRED_BIT);
        ESP_LOGI(TAG, "on the network by cable: %s", s_eth_ip);
        if (s_check) xTaskNotifyGive(s_check);          /* the Wi-Fi goes off */
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_LOST_IP) {
        bool was = wired();
        xEventGroupClearBits(s_events, WIRED_BIT);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_eth_ip[0] = 0;
        xSemaphoreGive(s_lock);
        if (was) ESP_LOGW(TAG, "lost the address on the cable - switching the Wi-Fi back on");
        if (s_check) xTaskNotifyGive(s_check);
    }
#endif
}

/* Leave the network and wait until the driver says it has (the event comes later than the call -
 * reconnecting before it arrives used to tangle the old and new connections). Caller sets s_hold. */
static void leave_network(void)
{
    xEventGroupClearBits(s_events, LEFT_BIT);
    if (esp_wifi_disconnect() == ESP_OK)
        xEventGroupWaitBits(s_events, LEFT_BIT, pdTRUE, pdFALSE, pdMS_TO_TICKS(2500));
    vTaskDelay(pdMS_TO_TICKS(150));
}

/* Leave whatever network we're on and join s_ssid (as set by the caller). connect = false: only set
 * it up (with the setup network open, the next try comes from check_task). */
static void switch_to(bool connect)
{
    s_failed = false;
    s_reason = 0;
    xSemaphoreTake(s_switch, portMAX_DELAY);
    if (s_wifi_off) {                                      /* on the cable: just remember it for later */
        apply_config();
        xSemaphoreGive(s_switch);
        return;
    }
    s_hold = true;
    leave_network();
    xEventGroupClearBits(s_events, CONNECTED_BIT);
    apply_config();
    s_failed = false;
    s_reason = 0;
    s_hold = false;
    if (s_ssid[0] && connect) {
        s_eager_until = xTaskGetTickCount() + pdMS_TO_TICKS(TRY_MS);   /* a join: keep at it for a while */
        esp_wifi_connect();
    }
    xSemaphoreGive(s_switch);
}

static void switch_to_current(void) { switch_to(true); }

/* ------------------------------------------------------------ link check
 * Some phone hotspots keep the board associated but stop passing its traffic after a few
 * minutes - nothing reaches it and its own connections time out, with no disconnect event to
 * react to. Every 10 s this pings the phone/router (which also keeps the board "active" in the
 * phone's eyes) and, if that answers, an internet address. If the router stops answering for
 * ~30 s, or the internet for ~60 s, it leaves and rejoins the network (new DHCP lease).
 */
#define CHECK_EVERY_MS   10000
#define GW_FAILS_REJOIN  3
#define NET_FAILS_REJOIN 6
#define NET_PROBE        "1.1.1.1"

/* One ICMP echo to addr (network byte order); true if the reply came within timeout_ms. */
static bool ping_once(uint32_t addr, int timeout_ms)
{
    static uint16_t seq;
    int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (s < 0) return false;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 200 * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct { struct icmp_echo_hdr h; uint8_t data[24]; } pkt;
    memset(&pkt, 0, sizeof(pkt));
    memcpy(pkt.data, "music only link check", 21);
    ICMPH_TYPE_SET(&pkt.h, ICMP_ECHO);
    ICMPH_CODE_SET(&pkt.h, 0);
    pkt.h.id = htons(0x4d53);
    pkt.h.seqno = htons(++seq);
    pkt.h.chksum = inet_chksum(&pkt, sizeof(pkt));

    struct sockaddr_in to = { .sin_family = AF_INET };
    to.sin_addr.s_addr = addr;
    bool ok = false;
    if (sendto(s, &pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to)) > 0) {
        TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
        uint8_t buf[96];
        while (!ok && (int32_t)(end - xTaskGetTickCount()) > 0) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
            if (n < (int)sizeof(struct ip_hdr)) continue;
            int hl = IPH_HL((struct ip_hdr *)buf) * 4;
            if (n < hl + (int)sizeof(struct icmp_echo_hdr)) continue;
            struct icmp_echo_hdr *r = (struct icmp_echo_hdr *)(buf + hl);
            ok = from.sin_addr.s_addr == addr && ICMPH_TYPE(r) == ICMP_ER &&
                 r->id == pkt.h.id && r->seqno == pkt.h.seqno;
        }
    }
    close(s);
    return ok;
}

static bool reachable(uint32_t addr, int tries)
{
    for (int i = 0; i < tries; i++)
        if (ping_once(addr, 1000)) return true;
    return false;
}

/* Before esp_wifi_start: Wi-Fi 4 (b/g/n) only. A test against a Pixel hotspot, where after a minute
 * or few the phone stopped hearing the board at all - Wi-Fi 6 uplink trouble is a suspect. Wi-Fi 4
 * is plenty for audio. */
static esp_err_t set_protocol(void)
{
    return esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
}

/* After esp_wifi_start: stay awake. With power saving the radio sleeps between beacons and relies
 * on the access point holding traffic for it, which phone hotspots don't always do. */
static esp_err_t set_awake(void)
{
    return esp_wifi_set_ps(WIFI_PS_NONE);
}

/* Rejoin with a full restart of the Wi-Fi chip's radio, in case it is the board's side that has
 * got stuck (the phone stopped answering even fresh join attempts after a plain rejoin). */
static void rejoin(void)
{
    if (xSemaphoreTake(s_switch, 0) != pdTRUE) return;     /* a scan or switch is under way */
    s_hold = true;
    leave_network();
    esp_err_t e = esp_wifi_stop();
    vTaskDelay(pdMS_TO_TICKS(500));
    s_hold = false;                                        /* from here a drop is retried as usual */
    if (e == ESP_OK) {
        set_protocol();
        e = esp_wifi_start();                              /* STA_START joins again */
    }
    if (e == ESP_OK) set_awake();
    else if (s_ssid[0]) esp_wifi_connect();
    ESP_LOGI(TAG, "Wi-Fi restarted (%s)", esp_err_to_name(e));
    xSemaphoreGive(s_switch);
}

static const char *reason_text(int r);

/* A join from the web page: the page can't see the board while it's away, so a network
 * that doesn't work (wrong password, out of range) mustn't strand it - go back to the old one. */
static void try_network(const char *ssid, const char *pass)
{
    static char old_ssid[33], old_pass[65];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(old_ssid, s_ssid, sizeof(old_ssid));
    strlcpy(old_pass, s_pass, sizeof(old_pass));
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_pass, pass, sizeof(s_pass));
    s_try.state = NET_TRY_TRYING;
    strlcpy(s_try.ssid, ssid, sizeof(s_try.ssid));
    strlcpy(s_try.back_to, old_ssid, sizeof(s_try.back_to));
    s_try.problem = NULL;
    xSemaphoreGive(s_lock);
    bool old_from = s_from_settings;

    ESP_LOGI(TAG, "web page: trying network %s (password %d characters), back to %s if it doesn't join",
             ssid, (int)strlen(pass), old_ssid[0] ? old_ssid : "nothing");
    switch_to_current();
    EventBits_t b = xEventGroupWaitBits(s_events, CONNECTED_BIT, pdFALSE, pdFALSE, pdMS_TO_TICKS(TRY_MS));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool overtaken = s_try.state != NET_TRY_TRYING || strcmp(s_ssid, ssid) != 0;
    xSemaphoreGive(s_lock);
    if (overtaken) {                                      /* a network was chosen on the screen meanwhile */
        ESP_LOGI(TAG, "web page: try of %s overtaken by the screen", ssid);
    } else if ((b & CONNECTED_BIT) || (!old_ssid[0] && !s_ap_on)) {
        /* joined - or nothing to go back to and no setup network to fall back on: keep trying it.
         * (With the setup network open, a failed join goes back to nothing, so the page can say so.) */
        bool joined = (b & CONNECTED_BIT) != 0;
        save_network(ssid, pass);
        s_from_settings = true;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_try.state = joined ? NET_TRY_JOINED : NET_TRY_NONE;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "web page: %s %s - saved", joined ? "joined" : "nothing to go back to, so keeping", ssid);
    } else {
        const char *why = reason_text(s_reason);
        if (!why) why = "Couldn't connect in time";
        ESP_LOGW(TAG, "web page: couldn't join %s (%s) - going back to %s", ssid, why,
                 old_ssid[0] ? old_ssid : "the setup network only");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_ssid, old_ssid, sizeof(s_ssid));
        strlcpy(s_pass, old_pass, sizeof(s_pass));
        s_try.state = NET_TRY_WENT_BACK;
        s_try.problem = why;
        xSemaphoreGive(s_lock);
        s_from_settings = old_from;
        switch_to(!s_ap_on);                            /* setup network open: the old one is tried later */
    }
    memset(old_pass, 0, sizeof(old_pass));
}

/* ------------------------------------------------------------ the network cable
 * POE-ETH board only. Once the cable has an address from the router, the board is on the network
 * by cable and the Wi-Fi is switched off (no radio inside the box, next to the DAC). Unplugged, or
 * the address lost, the Wi-Fi comes back on and joins its network as usual - and with no network
 * to be on, the setup network opens as usual. Done on check_task, woken by the cable's events. */

static void wifi_unpark(void);

#if BOARD_HAS_ETH
/* the driver and its netif; true if it's ready to start */
static bool eth_install(void)
{
    /* preferred over the Wi-Fi for the moment both have an address (the Wi-Fi then goes off) */
    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.route_prio = 120;
    esp_netif_config_t ncfg = { .base = &base, .driver = NULL, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH };
    s_eth_netif = esp_netif_new(&ncfg);
    if (!s_eth_netif) { ESP_LOGE(TAG, "Ethernet: no memory"); return false; }
    char host[NAME_HOST_LEN + 1];
    name_host(host, sizeof(host));
    esp_netif_set_hostname(s_eth_netif, host);             /* the name the router lists */

    /* Waveshare ESP32-P4-WIFI6-POE-ETH: IP101GRI PHY at address 1, RMII, the 50 MHz clock from the PHY */
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac.smi_gpio.mdc_num = 31;
    emac.smi_gpio.mdio_num = 52;
    emac.interface = EMAC_DATA_INTERFACE_RMII;
    emac.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    emac.clock_config.rmii.clock_gpio = (emac_rmii_clock_gpio_t)50;
    emac.emac_dataif_gpio.rmii.tx_en_num = 49;
    emac.emac_dataif_gpio.rmii.txd0_num = 34;
    emac.emac_dataif_gpio.rmii.txd1_num = 35;
    emac.emac_dataif_gpio.rmii.crs_dv_num = 28;
    emac.emac_dataif_gpio.rmii.rxd0_num = 29;
    emac.emac_dataif_gpio.rmii.rxd1_num = 30;
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = 1;
    phy_cfg.reset_gpio_num = 51;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac, &mac_cfg);
    esp_eth_phy_t *phy = mac ? esp_eth_phy_new_ip101(&phy_cfg) : NULL;
    esp_eth_config_t cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_err_t e = mac && phy ? esp_eth_driver_install(&cfg, &s_eth) : ESP_ERR_NO_MEM;
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "Ethernet didn't start (%s): Wi-Fi only", esp_err_to_name(e));
        if (phy) phy->del(phy);
        if (mac) mac->del(mac);
        s_eth = NULL;
        return false;
    }
    esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(s_eth));
    esp_event_handler_instance_register(ETH_EVENT, ESP_EVENT_ANY_ID, &on_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &on_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &on_event, NULL, NULL);
    return true;
}

/* Starting takes a while - up to 4 s while the PHY works out the link (esp_eth_start waits for it) -
 * so it has a task of its own and the Wi-Fi gets going meanwhile. Then it decides: with the cable
 * in and an address from it, the Wi-Fi never goes on at all; otherwise it goes on now. */
static void eth_boot_task(void *arg)
{
    (void)arg;
    esp_err_t e = esp_eth_start(s_eth);
    ESP_LOGI(TAG, "Ethernet ready (%s): plug in a cable any time, and the Wi-Fi goes off while it's in",
             esp_err_to_name(e));
    xEventGroupWaitBits(s_events, WIFI_READY_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(200));                        /* the cable's "plugged in" event */
    if (s_cable) xEventGroupWaitBits(s_events, WIRED_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(BOOT_ADDR_WAIT_MS));
    s_boot_wait = false;
    if (wired()) ESP_LOGI(TAG, "on the network by cable from the start: the Wi-Fi stays off");
    else {
        if (s_cable) ESP_LOGW(TAG, "the cable has no address yet: Wi-Fi on meanwhile");
        wifi_unpark();
    }
    if (s_check) xTaskNotifyGive(s_check);
    vTaskDelete(NULL);
}
#endif

static void ap_close(const char *why);

/* Wi-Fi off: the board is on the cable */
static void wifi_park(void)
{
    if (s_ap_on) ap_close("the board is on its network by cable");
    xSemaphoreTake(s_switch, portMAX_DELAY);
    s_hold = true;                                         /* nothing reconnects from here */
    if (s_ssid[0]) leave_network();                       /* on it, or trying it */
    xEventGroupClearBits(s_events, CONNECTED_BIT);
    s_ip[0] = 0;
    esp_err_t e = esp_wifi_stop();
    s_wifi_off = true;
    xSemaphoreGive(s_switch);
    ESP_LOGI(TAG, "Wi-Fi off while the cable is in (%s)", esp_err_to_name(e));
}

/* Wi-Fi on: the cable is out (or has no address) - or, at the start, there's no cable */
static void wifi_unpark(void)
{
    xSemaphoreTake(s_switch, portMAX_DELAY);
    s_wifi_off = false;
    s_failed = false;
    s_reason = 0;
    s_hold = false;                                        /* before start: its first drop is retried */
    set_protocol();
    esp_err_t e = esp_wifi_start();                        /* STA_START joins s_ssid */
    if (e == ESP_OK) set_awake();
    xSemaphoreGive(s_switch);
    ESP_LOGI(TAG, "Wi-Fi on (%s)%s%s", esp_err_to_name(e), s_ssid[0] ? ": joining " : ", no network set up", s_ssid);
}

/* every pass of check_task (and when the cable's events wake it) */
static void cable_tick(void)
{
    if (s_boot_wait) return;                               /* eth_boot_task decides */
    bool w = wired();
    if (w && !s_wifi_off) wifi_park();
    else if (!w && s_wifi_off) wifi_unpark();
}

/* ------------------------------------------------------------ the setup network
 * With no network to be on - none set up, or the one set up hasn't answered for 2 minutes - the
 * board opens its own Wi-Fi network, "<its name> setup" ("Music Only setup" until it has a name,
 * or config.h's SETUP_AP_SSID) - WPA2, password "musiconly" unless config.h says otherwise. Join
 * it from a phone and the page opens by itself (the phone's "am I online?" check gets the page
 * instead): its Settings choose the real network. Once the board is
 * on one, the setup network closes. The board keeps trying its network meanwhile, but only while
 * no one is on the setup network (each try makes the radio hop channels). */

/* DNS: every name is this board, so whatever a phone looks up leads to the page */
static int dns_answer(uint8_t *q, int n, int cap)
{
    if (n < 12 || (q[2] & 0xF8) != 0) return 0;          /* a reply, or not a plain query */
    if (q[4] != 0 || q[5] != 1) return 0;                 /* one question */
    int p = 12;
    while (p < n && q[p]) {
        if (q[p] & 0xC0) return 0;                        /* no pointers in a question */
        p += q[p] + 1;
    }
    if (p + 5 > n) return 0;
    int qtype = (q[p + 1] << 8) | q[p + 2];
    p += 5;                                               /* the name's end, type, class */
    q[2] = 0x84 | (q[2] & 0x01);                          /* a reply, authoritative; keep "recursion desired" */
    q[3] = 0x80;                                          /* recursion available, no error */
    q[6] = q[7] = q[8] = q[9] = q[10] = q[11] = 0;        /* no answers (yet), nothing else */
    if (qtype != 1 && qtype != 255) return p;             /* AAAA and the like: none, but no error */
    if (p + 16 > cap) return 0;
    static const uint8_t a[16] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1 };
    memcpy(q + p, a, sizeof(a));                          /* the name asked, A, IN, 30 s, 192.168.4.1 */
    q[7] = 1;
    return p + 16;
}

static void dns_task(void *arg)
{
    (void)arg;
    static uint8_t buf[512];
    for (;;) {
        while (!s_ap_on) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(53) };
        me.sin_addr.s_addr = inet_addr(SETUP_IP);
        if (s < 0 || bind(s, (struct sockaddr *)&me, sizeof(me)) < 0) {
            ESP_LOGW(TAG, "setup network: no DNS (%d)", errno);
            if (s >= 0) close(s);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        struct timeval tv = { .tv_sec = 1 };
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (s_ap_on) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
            if (n <= 0) continue;
            int len = dns_answer(buf, n, (int)sizeof(buf));
            if (len > 0) sendto(s, buf, len, 0, (struct sockaddr *)&from, fl);
        }
        close(s);
    }
}

/* the setup network's name: "<the player's name> setup" once it has one, else config.h's or the default */
static char s_setup_ssid[33];
static const char *setup_ssid(void)
{
    char t[33];
    if (name_chosen()) {
        char n[NAME_MAX_LEN + 1];
        name_get(n, sizeof(n));
        size_t k = strlen(n);
        if (k > 32 - 6) {                                  /* SSIDs have 32 bytes: cut at a whole letter */
            k = 32 - 6;
            while (k && ((uint8_t)n[k] & 0xC0) == 0x80) k--;
        }
        memcpy(t, n, k);
        memcpy(t + k, " setup", 7);
    } else {
        strlcpy(t, SETUP_SSID_BUILD, sizeof(t));
    }
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_setup_ssid, t, sizeof(s_setup_ssid));
    if (s_lock) xSemaphoreGive(s_lock);
    return s_setup_ssid;
}

static void ap_open(const char *why)
{
    static TickType_t last_try;
    if (s_ap_on || (last_try && xTaskGetTickCount() - last_try < pdMS_TO_TICKS(60000))) return;
    last_try = xTaskGetTickCount();
    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();          /* 192.168.4.1, with a DHCP server */
        /* the addresses it hands out name the board as their DNS server, and as the captive portal */
        static char portal[] = "http://" SETUP_IP "/captive-portal";   /* RFC 8908 API, answered by webui.c */
        esp_netif_dns_info_t dns = { 0 };
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        dns.ip.u_addr.ip4.addr = inet_addr(SETUP_IP);
        uint8_t offer = 1;
        esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns);
        esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
        esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, portal, strlen(portal));
    }
    if (!s_dns_task && xTaskCreateWithCaps(dns_task, "setupdns", 3072, NULL, 2, &s_dns_task, MALLOC_CAP_SPIRAM) != pdPASS)
        s_dns_task = NULL;

    const char *ssid = setup_ssid();
    wifi_config_t ac = { 0 };
    memcpy(ac.ap.ssid, ssid, strlen(ssid));                /* (32 bytes, no terminator needed) */
    ac.ap.ssid_len = (uint8_t)strlen(ssid);
    strlcpy((char *)ac.ap.password, SETUP_AP_PASS, sizeof(ac.ap.password));
    ac.ap.authmode = strlen(SETUP_AP_PASS) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ac.ap.channel = 6;                                     /* until the board joins a network: then its channel */
    ac.ap.max_connection = 4;
    ac.ap.pmf_cfg.required = false;

    xSemaphoreTake(s_switch, portMAX_DELAY);
    esp_err_t e = esp_wifi_set_config(WIFI_IF_AP, &ac);    /* first if allowed: never on air with the defaults */
    bool early = e == ESP_OK;
    e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (e == ESP_OK && !early) e = esp_wifi_set_config(WIFI_IF_AP, &ac);
    if (e != ESP_OK) esp_wifi_set_mode(WIFI_MODE_STA);
    xSemaphoreGive(s_switch);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "couldn't open the setup network (%s)", esp_err_to_name(e));
        return;
    }
    s_ap_clients = 0;
    s_ap_had_client = false;
    s_ap_on = true;
    if (s_dns_task) xTaskNotifyGive(s_dns_task);
    ESP_LOGW(TAG, "setup network \"%s\" open (%s): join it, then open http://" SETUP_IP "/", ssid, why);
}

static void ap_close(const char *why)
{
    if (!s_ap_on) return;
    s_ap_on = false;                                       /* the DNS task stops within a second */
    xSemaphoreTake(s_switch, portMAX_DELAY);
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
    xSemaphoreGive(s_switch);
    s_ap_clients = 0;
    ESP_LOGI(TAG, "setup network closed: %s (%s)", why, esp_err_to_name(e));
}

/* every pass of check_task: open, close, or try the network again */
static void setup_tick(void)
{
    static TickType_t down_since, up_since, last_retry;
    TickType_t now = xTaskGetTickCount();
    if (!down_since) down_since = now;
    if (net_is_up()) {
        down_since = now;
        if (!s_ap_on) { up_since = 0; return; }
        if (!up_since) up_since = now;
        int linger_s = s_ap_had_client ? SETUP_LINGER_S : 5;
        if (now - up_since >= pdMS_TO_TICKS(linger_s * 1000)) ap_close("the board is on its network now");
        return;
    }
    up_since = 0;
    if (s_hold) return;
    if (!s_ap_on && s_cable && now - s_cable_since < pdMS_TO_TICKS(CABLE_GRACE_S * 1000)) return;
    if (!s_ap_on) {
        if (!s_ssid[0]) ap_open("no network set up");
        else if (now - down_since >= pdMS_TO_TICKS(SETUP_AFTER_S * 1000)) ap_open("the network hasn't answered for 2 minutes");
        if (s_ap_on) last_retry = now;
        return;
    }
    if (s_ssid[0] && s_ap_clients == 0 && (int32_t)(s_eager_until - now) <= 0 &&
        now - last_retry >= pdMS_TO_TICKS(SETUP_RETRY_S * 1000)) {
        last_retry = now;
        ESP_LOGI(TAG, "setup network open, no one on it: trying %s again", s_ssid);
        esp_wifi_connect();
    }
}

/* The web page's request, if there is one. True if it did something. */
static bool do_request(void)
{
    static char ssid[33], pass[65];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    net_req_t q = s_req;
    s_req = REQ_NONE;
    strlcpy(ssid, s_req_ssid, sizeof(ssid));
    strlcpy(pass, s_req_pass, sizeof(pass));
    memset(s_req_pass, 0, sizeof(s_req_pass));
    xSemaphoreGive(s_lock);
    if (q == REQ_NONE) return false;
    vTaskDelay(pdMS_TO_TICKS(1000));                      /* the page's answer goes out first */
    if (q == REQ_TRY) try_network(ssid, pass);
    else net_forget();
    memset(pass, 0, sizeof(pass));
    return true;
}

static void check_task(void *arg)
{
    (void)arg;
    int gw_fails = 0, net_fails = 0, rejoins = 0, quiet = 0;
    bool was_ok = true;
    uint32_t probe = inet_addr(NET_PROBE);
    vTaskDelay(pdMS_TO_TICKS(3000));
    cable_tick();
    setup_tick();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_ap_on ? 5000 : CHECK_EVERY_MS));   /* woken early for the web page */
        cable_tick();
        if (do_request()) { gw_fails = net_fails = 0; was_ok = true; continue; }
        setup_tick();
        if (!net_is_up() || s_hold || s_wifi_off) { gw_fails = net_fails = 0; was_ok = true; continue; }
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(s_netif, &ip) != ESP_OK || ip.gw.addr == 0) continue;

        bool gw = reachable(ip.gw.addr, 3);
        bool inet = gw && reachable(probe, 2);
        int rssi = 0;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;

        gw_fails = gw ? 0 : gw_fails + 1;
        net_fails = inet ? 0 : net_fails + 1;
        bool ok = gw && inet;
        if (ok != was_ok || !ok)
            ESP_LOGW(TAG, "link check: router " IPSTR " %s, internet %s, signal %d dBm, internal RAM %u",
                     IP2STR(&ip.gw), gw ? "answers" : "SILENT", inet ? "ok" : (gw ? "SILENT" : "-"),
                     rssi, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        else if (++quiet >= 30) {                                /* a line every 5 minutes */
            quiet = 0;
            ESP_LOGI(TAG, "link check ok (signal %d dBm, %d rejoins)", rssi, rejoins);
        }
        was_ok = ok;
        if (gw_fails >= GW_FAILS_REJOIN || net_fails >= NET_FAILS_REJOIN) {
            ESP_LOGW(TAG, "network has stopped passing traffic - rejoining %s", s_ssid);
            rejoins++;
            gw_fails = net_fails = 0;
            was_ok = true;
            rejoin();
            vTaskDelay(pdMS_TO_TICKS(20000));                   /* give DHCP and the radio time */
        }
    }
}

/* ------------------------------------------------------------ public */
void net_start(void)
{
    s_events = xEventGroupCreate();
    s_lock = xSemaphoreCreateMutex();
    s_https = xSemaphoreCreateMutex();
    s_switch = xSemaphoreCreateMutex();
    s_from_settings = load_saved();
    if (!s_from_settings) load_fallback();
    ESP_LOGI(TAG, "network: %s (%s)", s_ssid[0] ? s_ssid : "none",
             s_from_settings ? "from Settings" : "from config.h");

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();
    char host[NAME_HOST_LEN + 1];
    name_host(host, sizeof(host));
    esp_netif_set_hostname(s_netif, host);                 /* the name the router lists */
#if BOARD_HAS_ETH
    bool eth = eth_install();
    s_boot_wait = eth && xTaskCreate(eth_boot_task, "ethstart", 4096, NULL, 3, NULL) == pdPASS;
#elif CONFIG_MEDIA_BOARD_POE_ETH
    ESP_LOGW(TAG, "Ethernet is turned off in menuconfig (Component config > Ethernet > Support ESP32 internal EMAC controller)");
#endif

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    apply_config();
    esp_err_t pr = set_protocol();
    if (s_boot_wait) {                                     /* eth_boot_task switches it on - or not */
        s_hold = true;
        s_wifi_off = true;
        ESP_LOGI(TAG, "Wi-Fi ready: it goes on unless the network cable is in");
    } else {
        ESP_ERROR_CHECK(esp_wifi_start());
        esp_err_t ps = set_awake();
        ESP_LOGI(TAG, "Wi-Fi power saving off (%s), Wi-Fi 6 off (%s)", esp_err_to_name(ps), esp_err_to_name(pr));
#if BOARD_HAS_ETH
        if (eth) {                                         /* no task for it: start it here */
            esp_err_t e = esp_eth_start(s_eth);
            ESP_LOGI(TAG, "Ethernet ready (%s)", esp_err_to_name(e));
        }
#endif
    }
    xEventGroupSetBits(s_events, WIFI_READY_BIT);
    if (xTaskCreateWithCaps(check_task, "netcheck", 6144, NULL, 2, &s_check, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGW(TAG, "no memory for the link check");
}

bool net_is_up(void)
{
    return s_events && (xEventGroupGetBits(s_events) & (CONNECTED_BIT | WIRED_BIT)) != 0;
}

static const char *reason_text(int r)
{
    switch (r) {
    case 0:                                    return NULL;
    case WIFI_REASON_NO_AP_FOUND:              return "Network not found";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:        return "Wrong password?";
    case WIFI_REASON_BEACON_TIMEOUT:           return "Signal lost";
    default:                                   return "Can't connect";
    }
}

void net_get_info(net_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(out->ssid, s_ssid, sizeof(out->ssid));
    xSemaphoreGive(s_lock);
    out->from_settings = s_from_settings;
    out->setup_on = s_ap_on;
    out->setup_clients = s_ap_on ? s_ap_clients : 0;
    out->has_eth = BOARD_HAS_ETH;
    out->cable = s_cable;
    if (s_cable) {
        out->eth_mbps = s_eth_mbps;
        out->eth_full = s_eth_full;
    }
    if (wired()) {
        out->state = NET_UP;
        out->wired = true;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(out->ip, s_eth_ip, sizeof(out->ip));
        xSemaphoreGive(s_lock);
        return;
    }
    if (!out->ssid[0]) { out->state = NET_NO_NETWORK; return; }
    if (net_is_up()) {
        out->state = NET_UP;
        strlcpy(out->ip, s_ip, sizeof(out->ip));
        wifi_ap_record_t ap;
        if (!s_hold && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) out->rssi = ap.rssi;
        return;
    }
    out->state = s_failed ? NET_FAILED : NET_CONNECTING;
    out->problem = s_failed ? reason_text(s_reason) : NULL;
}

static int ap_cmp(const void *a, const void *b)
{
    return ((const net_ap_t *)b)->rssi - ((const net_ap_t *)a)->rssi;
}

int net_scan(net_ap_t *out, int cap)
{
    xSemaphoreTake(s_switch, portMAX_DELAY);
    if (s_wifi_off) {                                      /* on the cable: the radio is off */
        xSemaphoreGive(s_switch);
        return -1;
    }
    s_hold = true;
    bool was_up = net_is_up();
    if (!was_up) leave_network();                      /* stop the retry loop so the radio is free */
    wifi_scan_config_t sc = {0};
    esp_err_t e = ESP_FAIL;
    for (int i = 0; i < 3 && e != ESP_OK; i++) {
        e = esp_wifi_scan_start(&sc, true);            /* blocks until done */
        if (e != ESP_OK) vTaskDelay(pdMS_TO_TICKS(700));
    }
    int n = -1;
    if (e == ESP_OK) {
        uint16_t num = 0;
        esp_wifi_scan_get_ap_num(&num);
        if (num > 40) num = 40;
        wifi_ap_record_t *recs = heap_caps_calloc(num ? num : 1, sizeof(*recs), MALLOC_CAP_SPIRAM);
        uint16_t got = num;
        n = 0;
        if (recs && esp_wifi_scan_get_ap_records(&got, recs) == ESP_OK) {
            for (int i = 0; i < got; i++) {
                const char *name = (const char *)recs[i].ssid;
                if (!name[0]) continue;                /* hidden network */
                int k;
                for (k = 0; k < n; k++) if (strcmp(out[k].ssid, name) == 0) break;
                if (k < n) {                           /* same name again (mesh / band): keep the strongest */
                    if (recs[i].rssi > out[k].rssi) out[k].rssi = recs[i].rssi;
                    continue;
                }
                if (n >= cap) continue;
                strlcpy(out[n].ssid, name, sizeof(out[n].ssid));
                out[n].rssi = recs[i].rssi;
                out[n].secure = recs[i].authmode != WIFI_AUTH_OPEN;
                n++;
            }
            qsort(out, n, sizeof(net_ap_t), ap_cmp);
        } else {
            esp_wifi_clear_ap_list();
        }
        heap_caps_free(recs);
    } else {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(e));
    }
    s_hold = false;
    if (!net_is_up() && s_ssid[0] && !s_ap_on) esp_wifi_connect();   /* setup network open: check_task tries */
    xSemaphoreGive(s_switch);
    return n;
}

void net_set_network(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) return;
    save_network(ssid, pass);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_pass, pass ? pass : "", sizeof(s_pass));
    s_try.state = NET_TRY_NONE;                          /* chosen on the screen: the web's try is history */
    xSemaphoreGive(s_lock);
    s_from_settings = true;
    ESP_LOGI(TAG, "switching to network %s (password %d characters)", ssid, (int)strlen(s_pass));
    switch_to_current();
}

void net_forget(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "ssid");
        nvs_erase_key(h, "pass");
        nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    load_fallback();
    s_try.state = NET_TRY_NONE;
    xSemaphoreGive(s_lock);
    s_from_settings = false;
    ESP_LOGI(TAG, "saved network forgotten - now %s", s_ssid[0] ? s_ssid : "no network");
    switch_to_current();
}

static bool request(net_req_t q, const char *ssid, const char *pass)
{
    if (!s_lock || !s_check) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_req != REQ_NONE || s_try.state == NET_TRY_TRYING;
    if (!busy) {
        s_req = q;
        strlcpy(s_req_ssid, ssid ? ssid : "", sizeof(s_req_ssid));
        strlcpy(s_req_pass, pass ? pass : "", sizeof(s_req_pass));
        if (q == REQ_TRY) {                              /* the page sees "trying" straight away */
            s_try.state = NET_TRY_TRYING;
            strlcpy(s_try.ssid, s_req_ssid, sizeof(s_try.ssid));
            strlcpy(s_try.back_to, s_ssid, sizeof(s_try.back_to));
            s_try.problem = NULL;
        }
    }
    xSemaphoreGive(s_lock);
    if (!busy) xTaskNotifyGive(s_check);
    return !busy;
}

bool net_try_network(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0] || s_wifi_off) return false;
    return request(REQ_TRY, ssid, pass);
}

void net_forget_later(void)
{
    request(REQ_FORGET, NULL, NULL);
}

void net_last_try(net_try_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_try;
    xSemaphoreGive(s_lock);
}

const char *net_fallback_ssid(void)
{
    return strcmp(WIFI_SSID, "YOUR_NETWORK_NAME") != 0 ? WIFI_SSID : "";
}

void net_https_begin(void)
{
    if (s_https) xSemaphoreTake(s_https, portMAX_DELAY);
}

void net_https_end(void)
{
    if (s_https) xSemaphoreGive(s_https);
}

bool net_setup_on(void) { return s_ap_on; }
const char *net_setup_ssid(void) { return setup_ssid(); }

void net_name_changed(void)
{
    char host[NAME_HOST_LEN + 1];
    name_host(host, sizeof(host));
    if (s_netif) esp_netif_set_hostname(s_netif, host);   /* the router sees it at the next address */
#if BOARD_HAS_ETH
    if (s_eth_netif) esp_netif_set_hostname(s_eth_netif, host);
#endif
}
const char *net_setup_pass(void) { return SETUP_AP_PASS; }
const char *net_setup_address(void) { return SETUP_IP; }
