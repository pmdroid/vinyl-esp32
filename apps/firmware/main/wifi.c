#include "wifi.h"

#include <string.h>

#include "config.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *TAG = "wifi";

static EventGroupHandle_t s_events;
#define GOT_IP_BIT BIT0

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id,
                          void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "disconnected, reconnecting...");
        xEventGroupClearBits(s_events, GOT_IP_BIT);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = data;
        ESP_LOGI(TAG, "got IP " IPSTR, IP2STR(&ev->ip_info.ip));
        xEventGroupSetBits(s_events, GOT_IP_BIT);
    }
}

esp_err_t wifi_connect(void)
{
    s_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta_netif, "vinyl-bridge");

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               on_wifi_event, NULL));

    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, WIFI_SSID, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, WIFI_PASSWORD,
            sizeof(cfg.sta.password));

#if CONFIG_SOC_WIFI_SUPPORT_5G
    /* Prefer 5 GHz: a full both-band scan sorted by signal, with a 5 GHz RSSI
     * bias so the driver picks a 5 GHz AP unless it is far weaker than 2.4 GHz
     * (then it falls back). Fast scan would just grab the first SSID match and
     * defeat the preference. See WIFI_PREFER_5GHZ_RSSI_DB in config.h. */
    cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    cfg.sta.threshold.rssi_5g_adjustment = WIFI_PREFER_5GHZ_RSSI_DB;
#endif

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

#if CONFIG_SOC_WIFI_SUPPORT_5G
    /* Enable both bands (default on the C5, set explicitly for clarity). Must
     * follow esp_wifi_start(); the 5 GHz preference above does the steering. */
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
    ESP_LOGI(TAG, "dual-band: preferring 5 GHz (within %d dB of 2.4 GHz)",
             WIFI_PREFER_5GHZ_RSSI_DB);
#endif

    /* Power save adds tens of ms of latency spikes — poison for PTP offsets
     * and steady audio TCP. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    xEventGroupWaitBits(s_events, GOT_IP_BIT, pdFALSE, pdTRUE,
                        portMAX_DELAY);
    return ESP_OK;
}
