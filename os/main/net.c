/*
 * Nucleo - rete per la sincronizzazione (vedi net.h)
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "sdkconfig.h"
#if CONFIG_NUCLEO_NET_EMULATOR
#include "esp_eth.h"
#include "esp_eth_mac_openeth.h"
#else
#include "esp_wifi.h"
#endif
#include "runloop.h"
#include "sync.h"
#include "net.h"

static const char *TAG = "net";

#define BIT_IP      BIT0
#define BIT_FAIL    BIT1
#define HOME_WAIT_MS 12000

enum { OP_START, OP_STOP, OP_ACQUIRE, OP_RELEASE };

static struct {
    QueueHandle_t q;
    EventGroupHandle_t ev;
    portMUX_TYPE lock;
    net_info_t info;
    bool base_ready;
    esp_netif_t *netif;
#if CONFIG_NUCLEO_NET_EMULATOR
    esp_eth_handle_t eth;
    esp_eth_mac_t *mac;
    esp_eth_phy_t *phy;
    esp_eth_netif_glue_handle_t glue;
#else
    bool wifi_on;
    int retries;
#endif
} N = { .lock = portMUX_INITIALIZER_UNLOCKED };

static void set_mode(net_mode_t m, const char *err)
{
    portENTER_CRITICAL(&N.lock);
    N.info.mode = m;
    if (err) {
        snprintf(N.info.error, sizeof(N.info.error), "%s", err);
    }
    portEXIT_CRITICAL(&N.lock);
}

static void nvs_ready(void)
{
    static bool done;
    if (done) {
        return;
    }
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    done = e == ESP_OK;
}

bool cfg_get(const char *key, char *out, size_t n)
{
    nvs_ready();
    nvs_handle_t h;
    out[0] = 0;
    if (nvs_open("nucleo", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = n;
    const bool ok = nvs_get_str(h, key, out, &len) == ESP_OK;
    nvs_close(h);
    if (!ok) {
        out[0] = 0;
    }
    return ok;
}

bool cfg_put(const char *key, const char *val)
{
    nvs_ready();
    nvs_handle_t h;
    if (nvs_open("nucleo", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    /* uguale a quello salvato: niente scrittura. Scrivere nella flash spegne la cache di tutti e due i
       core per millisecondi (decine, se si cancella un settore) e la UI salta i frame */
    char cur[96];
    size_t cl = sizeof(cur);
    const esp_err_t ge = nvs_get_str(h, key, cur, &cl);
    if ((val && val[0] && ge == ESP_OK && !strcmp(cur, val)) || ((!val || !val[0]) && ge == ESP_ERR_NVS_NOT_FOUND)) {
        nvs_close(h);
        return true;
    }
    bool ok = (val && val[0] ? nvs_set_str(h, key, val) : nvs_erase_key(h, key)) == ESP_OK;
    if (val && !val[0]) {
        ok = true;              /* cancellare una chiave che non c'e' va bene */
    }
    ok = nvs_commit(h) == ESP_OK && ok;
    nvs_close(h);
    return ok;
}

bool net_set_home(const char *ssid, const char *pass)
{
    if (strlen(ssid) > 32 || strlen(pass) > 64) {
        return false;
    }
    return cfg_put("home_ssid", ssid) && cfg_put("home_pass", ssid[0] ? pass : "");
}

void net_get_home(char ssid[33])
{
    cfg_get("home_ssid", ssid, 33);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void) arg;
    if (base == IP_EVENT && (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP)) {
        const ip_event_got_ip_t *e = data;
        portENTER_CRITICAL(&N.lock);
        snprintf(N.info.ip, sizeof(N.info.ip), IPSTR, IP2STR(&e->ip_info.ip));
        portEXIT_CRITICAL(&N.lock);
        xEventGroupSetBits(N.ev, BIT_IP);
    }
#if !CONFIG_NUCLEO_NET_EMULATOR
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (N.info.mode == NET_STARTING && ++N.retries < 3) {
            esp_wifi_connect();
        } else if (N.info.mode == NET_STARTING) {
            xEventGroupSetBits(N.ev, BIT_FAIL);
        } else if (N.info.mode == NET_STA) {
            esp_wifi_connect();     /* collegati: si riprova da soli */
        }
    }
#endif
}

static void base_init(void)
{
    if (N.base_ready) {
        return;
    }
    nvs_ready();
    esp_netif_init();
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(e));
    }
    esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
#if !CONFIG_NUCLEO_NET_EMULATOR
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
#endif
    N.base_ready = true;
}

#if CONFIG_NUCLEO_NET_EMULATOR

static bool up(void)
{
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    N.netif = esp_netif_new(&cfg);
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;
    N.mac = esp_eth_mac_new_openeth(&mac_cfg);
    N.phy = esp_eth_phy_new_dp83848(&phy_cfg);
    esp_eth_config_t ec = ETH_DEFAULT_CONFIG(N.mac, N.phy);
    if (!N.netif || !N.mac || !N.phy || esp_eth_driver_install(&ec, &N.eth) != ESP_OK) {
        set_mode(NET_FAILED, "NO NETWORK DEVICE");
        return false;
    }
    N.glue = esp_eth_new_netif_glue(N.eth);
    esp_netif_attach(N.netif, N.glue);
    xEventGroupClearBits(N.ev, BIT_IP | BIT_FAIL);
    esp_eth_start(N.eth);
    const EventBits_t b = xEventGroupWaitBits(N.ev, BIT_IP, pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
    if (!(b & BIT_IP)) {
        set_mode(NET_FAILED, "NO ADDRESS (DHCP)");
        return false;
    }
    portENTER_CRITICAL(&N.lock);
    snprintf(N.info.ssid, sizeof(N.info.ssid), "EMULATOR");
    portEXIT_CRITICAL(&N.lock);
    set_mode(NET_ETH, NULL);
    return true;
}

static void down(void)
{
    if (N.eth) {
        esp_eth_stop(N.eth);
        esp_eth_del_netif_glue(N.glue);
        esp_eth_driver_uninstall(N.eth);
        N.eth = NULL;
        N.glue = NULL;
    }
    if (N.phy) {
        N.phy->del(N.phy);
        N.phy = NULL;
    }
    if (N.mac) {
        N.mac->del(N.mac);
        N.mac = NULL;
    }
    if (N.netif) {
        esp_netif_destroy(N.netif);
        N.netif = NULL;
    }
}

#else

/* password della rete propria: otto cifre, scelte una volta e ricordate */
static void ap_password(char out[17])
{
    if (cfg_get("ap_pass", out, 17) && strlen(out) >= 8) {
        return;
    }
    snprintf(out, 17, "%08lu", (unsigned long) (esp_random() % 100000000UL));
    cfg_put("ap_pass", out);
}

static bool start_sta(const char *ssid, const char *pass)
{
    N.netif = esp_netif_create_default_wifi_sta();
    wifi_config_t wc = { 0 };
    /* campi di ESP-IDF a lunghezza fissa: il terminatore non serve se il nome li riempie */
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, pass, strnlen(pass, sizeof(wc.sta.password)));
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    N.retries = 0;
    xEventGroupClearBits(N.ev, BIT_IP | BIT_FAIL);
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK || esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK ||
        esp_wifi_start() != ESP_OK) {
        return false;
    }
    N.wifi_on = true;
    esp_wifi_connect();
    const EventBits_t b = xEventGroupWaitBits(N.ev, BIT_IP | BIT_FAIL, pdTRUE, pdFALSE, pdMS_TO_TICKS(HOME_WAIT_MS));
    if (b & BIT_IP) {
        portENTER_CRITICAL(&N.lock);
        snprintf(N.info.ssid, sizeof(N.info.ssid), "%s", ssid);
        portEXIT_CRITICAL(&N.lock);
        set_mode(NET_STA, NULL);
        return true;
    }
    esp_wifi_disconnect();
    esp_wifi_stop();
    N.wifi_on = false;
    esp_netif_destroy_default_wifi(N.netif);
    N.netif = NULL;
    return false;
}

static bool start_ap(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    net_info_t i;
    snprintf(i.ssid, sizeof(i.ssid), "NUCLEO-%02X%02X", mac[4], mac[5]);
    ap_password(i.pass);
    N.netif = esp_netif_create_default_wifi_ap();
    wifi_config_t wc = { 0 };
    memcpy(wc.ap.ssid, i.ssid, strnlen(i.ssid, sizeof(wc.ap.ssid)));
    wc.ap.ssid_len = (uint8_t) strnlen(i.ssid, sizeof(wc.ap.ssid));
    memcpy(wc.ap.password, i.pass, strnlen(i.pass, sizeof(i.pass)));
    wc.ap.channel = 6;
    wc.ap.max_connection = 3;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    if (esp_wifi_set_mode(WIFI_MODE_AP) != ESP_OK || esp_wifi_set_config(WIFI_IF_AP, &wc) != ESP_OK ||
        esp_wifi_start() != ESP_OK) {
        set_mode(NET_FAILED, "WI-FI ERROR");
        return false;
    }
    N.wifi_on = true;
    esp_netif_ip_info_t ip;
    esp_netif_get_ip_info(N.netif, &ip);
    portENTER_CRITICAL(&N.lock);
    snprintf(N.info.ssid, sizeof(N.info.ssid), "%s", i.ssid);
    snprintf(N.info.pass, sizeof(N.info.pass), "%s", i.pass);
    snprintf(N.info.ip, sizeof(N.info.ip), IPSTR, IP2STR(&ip.ip));
    portEXIT_CRITICAL(&N.lock);
    set_mode(NET_AP, NULL);
    return true;
}

static bool up(void)
{
    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&ic) != ESP_OK) {
        set_mode(NET_FAILED, "WI-FI ERROR");
        return false;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    char ssid[33], pass[65];
    cfg_get("home_ssid", ssid, sizeof(ssid));
    cfg_get("home_pass", pass, sizeof(pass));
    if (ssid[0]) {
        if (start_sta(ssid, pass)) {
            return true;
        }
        portENTER_CRITICAL(&N.lock);
        N.info.tried_home = true;
        portEXIT_CRITICAL(&N.lock);
    }
    return start_ap();
}

static void down(void)
{
    if (N.wifi_on) {
        esp_wifi_stop();
        N.wifi_on = false;
    }
    esp_wifi_deinit();
    if (N.netif) {
        esp_netif_destroy_default_wifi(N.netif);
        N.netif = NULL;
    }
}

#endif

/*
 * Chi usa la rete: la pagina Sync (rete + server) e le app che vanno su internet (solo rete).
 * La rete sale con il primo utente e scende con l'ultimo; il server segue la pagina Sync.
 */
static void net_task(void *arg)
{
    (void) arg;
    int op;
    bool on = false, server = false;
    int users = 0, servers = 0;
    for (;;) {
        xQueueReceive(N.q, &op, portMAX_DELAY);
        switch (op) {
        case OP_START: users++; servers++; break;
        case OP_STOP: users--; servers--; break;
        case OP_ACQUIRE: users++; break;
        case OP_RELEASE: users--; break;
        }
        users = users < 0 ? 0 : users;
        servers = servers < 0 ? 0 : servers;
        if (users > 0 && !on) {
            portENTER_CRITICAL(&N.lock);
            memset(&N.info, 0, sizeof(N.info));
            N.info.mode = NET_STARTING;
            portEXIT_CRITICAL(&N.lock);
            base_init();
            if (up()) {
                on = true;
                ESP_LOGI(TAG, "pronta: %s %s", N.info.ssid, N.info.ip);
            } else {
                down();
            }
        }
        if (on && servers > 0 && !server) {
            server = sync_server_start();
            if (!server) {
                set_mode(NET_FAILED, "SERVER ERROR");
            }
        } else if (server && servers == 0) {
            sync_server_stop();
            server = false;
        }
        if (users == 0 && on) {
            set_mode(NET_STOPPING, NULL);
            down();
            on = false;
            portENTER_CRITICAL(&N.lock);
            memset(&N.info, 0, sizeof(N.info));
            portEXIT_CRITICAL(&N.lock);
            set_mode(NET_OFF, NULL);
        } else if (users == 0) {
            set_mode(NET_OFF, NULL);
        }
    }
}

static void post(int op)
{
    if (!N.q) {
        N.q = xQueueCreate(8, sizeof(int));
        N.ev = xEventGroupCreate();
        xTaskCreatePinnedToCore(net_task, "net", 4096, NULL, RL_PRIO_UTILITY, NULL, 0);
    }
    xQueueSend(N.q, &op, 0);
}

void net_start(void)
{
    post(OP_START);
}

void net_stop(void)
{
    post(OP_STOP);
}

void net_acquire(void)
{
    post(OP_ACQUIRE);
}

void net_release(void)
{
    post(OP_RELEASE);
}

bool net_online(void)
{
    const net_mode_t m = N.info.mode;
    return m == NET_STA || m == NET_ETH;       /* la rete propria (AP) non porta a internet */
}

void net_info(net_info_t *out)
{
    portENTER_CRITICAL(&N.lock);
    *out = N.info;
    portEXIT_CRITICAL(&N.lock);
}
