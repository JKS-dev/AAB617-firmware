#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>

#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "nvs.h"

#define BUTTON_PIN      GPIO_NUM_5      /* button between GPIO5 and GND */
#define LED_PIN         GPIO_NUM_16
#define BUTTON_HOLD_MS  3000
#define BUTTON_POLL_MS  50

#define AP_SSID         "ESP32_Setup"
#define AP_PASS         "12345678"
#define NVS_NS          "wifimgr"

#define MAX_FAILURES    4
#define MAX_APS         12
#define SETUP_TIMEOUT_US (5LL * 60 * 1000000)

#define CONNECTED_BIT   BIT0
#define FAILED_BIT      BIT1

static const char *TAG = "WIFI_MANAGER";
static EventGroupHandle_t s_events;
static volatile bool s_setup_mode;
static bool s_was_connected;
static int s_retry_num;
static uint8_t s_reason;
static char s_ip[16];
static char s_ssid[33];
static wifi_ap_record_t s_aps[MAX_APS];
static uint16_t s_ap_count;

/* ---------- storage ---------- */

static bool load_credentials(char ssid[33], char pass[65])
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    size_t ssid_len = 33, pass_len = 65;
    bool ok = nvs_get_str(nvs, "ssid", ssid, &ssid_len) == ESP_OK &&
              nvs_get_str(nvs, "pass", pass, &pass_len) == ESP_OK &&
              ssid[0] != '\0';
    nvs_close(nvs);
    return ok;
}

static esp_err_t save_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, "ssid", ssid);
    if (err == ESP_OK) err = nvs_set_str(nvs, "pass", pass);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static void set_setup_flag(uint8_t value)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(NVS_NS, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_u8(nvs, "setup", value));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);
}

static bool take_setup_flag(void)
{
    nvs_handle_t nvs;
    uint8_t value = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "setup", &value);
        nvs_close(nvs);
    }
    if (value) {
        set_setup_flag(0);      /* so that a reset leaves setup mode */
    }
    return value != 0;
}

/* ---------- events ---------- */

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_setup_mode) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = data;
        s_reason = event->reason;
        xEventGroupClearBits(s_events, CONNECTED_BIT);
        /* Once it has worked, keep retrying for ever (router reboot etc). */
        if (!s_setup_mode && (s_was_connected || s_retry_num < MAX_FAILURES)) {
            s_retry_num++;
            ESP_LOGI(TAG, "Reconnecting (attempt %d)", s_retry_num);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_events, FAILED_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = data;
        esp_ip4addr_ntoa(&event->ip_info.ip, s_ip, sizeof(s_ip));
        ESP_LOGI(TAG, "Connected! IP: %s", s_ip);
        s_retry_num = 0;
        if (!s_setup_mode) {
            s_was_connected = true;
        }
        xEventGroupSetBits(s_events, CONNECTED_BIT);
    }
}

/* ---------- web helpers ---------- */

#define PAGE_HEAD \
    "<!DOCTYPE html><html><head><meta charset='utf-8'>" \
    "<meta name='viewport' content='width=device-width,initial-scale=1'>" \
    "<title>Wi-Fi</title><style>body{font-family:sans-serif;max-width:20em;" \
    "margin:2em auto;padding:0 1em}select,input{width:100%;box-sizing:border-box;" \
    "padding:10px;margin:5px 0}</style></head><body>"

static void send_escaped(httpd_req_t *req, const char *text)
{
    for (; *text; text++) {
        switch (*text) {
        case '&':  httpd_resp_sendstr_chunk(req, "&amp;");  break;
        case '<':  httpd_resp_sendstr_chunk(req, "&lt;");   break;
        case '>':  httpd_resp_sendstr_chunk(req, "&gt;");   break;
        case '\'': httpd_resp_sendstr_chunk(req, "&#39;");  break;
        default:   httpd_resp_send_chunk(req, text, 1);     break;
        }
    }
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool url_decode(const char *src, char *dst, size_t dst_size)
{
    size_t n = 0;
    while (*src) {
        char c = *src++;
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            int hi = hex_value(src[0]);
            int lo = hi >= 0 ? hex_value(src[1]) : -1;
            if (lo < 0) return false;
            c = (char)((hi << 4) | lo);
            src += 2;
        }
        if (n + 1 >= dst_size) return false;
        dst[n++] = c;
    }
    dst[n] = '\0';
    return true;
}

/* ---------- setup portal ---------- */

static esp_err_t setup_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD
        "<h2>Select network</h2><form method='POST' action='/save'>"
        "<select name='ssid' required>");

    for (int i = 0; i < s_ap_count; i++) {
        const char *name = (const char *)s_aps[i].ssid;
        bool repeat = name[0] == '\0';
        for (int j = 0; j < i && !repeat; j++) {
            repeat = strcmp(name, (const char *)s_aps[j].ssid) == 0;
        }
        if (repeat) continue;

        char rssi[32];
        snprintf(rssi, sizeof(rssi), " (RSSI: %d)</option>", s_aps[i].rssi);
        httpd_resp_sendstr_chunk(req, "<option value='");
        send_escaped(req, name);
        httpd_resp_sendstr_chunk(req, "'>");
        send_escaped(req, name);
        httpd_resp_sendstr_chunk(req, rssi);
    }

    httpd_resp_sendstr_chunk(req,
        "</select><input type='password' name='password' maxlength='64' "
        "placeholder='password'><input type='submit' value='Connect'>"
        "</form></body></html>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static bool try_connect(const char *ssid, const char *pass, uint8_t *reason)
{
    wifi_config_t cfg = { 0 };
    memcpy(cfg.sta.ssid, ssid, strlen(ssid));
    memcpy(cfg.sta.password, pass, strlen(pass));
    *reason = 0;
    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK) {
        return false;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        xEventGroupClearBits(s_events, CONNECTED_BIT | FAILED_BIT);
        if (esp_wifi_connect() != ESP_OK) {
            return false;
        }
        EventBits_t bits = xEventGroupWaitBits(s_events, CONNECTED_BIT | FAILED_BIT,
                                               pdFALSE, pdFALSE, pdMS_TO_TICKS(10000));
        if (bits & CONNECTED_BIT) {
            return true;
        }
        if (bits & FAILED_BIT) {
            *reason = s_reason;
        }
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    return false;
}

static const char *reason_text(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "Wrong password";
    case WIFI_REASON_NO_AP_FOUND:
        return "Network not found";
    default:
        return "Could not connect";
    }
}

static esp_err_t save_post(httpd_req_t *req)
{
    char body[512];
    char ssid_enc[97], pass_enc[193];
    char ssid[33], pass[65];

    if (req->content_len >= sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Request too long");
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) return ESP_FAIL;
        got += r;
    }
    body[got] = '\0';

    if (httpd_query_key_value(body, "ssid", ssid_enc, sizeof(ssid_enc)) != ESP_OK ||
        httpd_query_key_value(body, "password", pass_enc, sizeof(pass_enc)) != ESP_OK ||
        !url_decode(ssid_enc, ssid, sizeof(ssid)) ||
        !url_decode(pass_enc, pass, sizeof(pass)) ||
        ssid[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid SSID or password");
    }

    ESP_LOGI(TAG, "Testing connection to \"%s\"", ssid);
    httpd_resp_set_type(req, "text/html");

    uint8_t reason;
    if (!try_connect(ssid, pass, &reason)) {
        ESP_LOGW(TAG, "Failed (reason %d), old credentials kept", reason);
        httpd_resp_sendstr_chunk(req, PAGE_HEAD "<h2>");
        httpd_resp_sendstr_chunk(req, reason_text(reason));
        httpd_resp_sendstr_chunk(req, "</h2><a href='/'>Try again</a></body></html>");
        return httpd_resp_sendstr_chunk(req, NULL);
    }
    if (save_credentials(ssid, pass) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Save failed");
    }

    char msg[200];
    snprintf(msg, sizeof(msg),
             "<meta http-equiv='refresh' content='10;url=http://%s/'>"
             "<h1>Success!</h1><p>IP: <b>%s</b></p>", s_ip, s_ip);
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    httpd_resp_sendstr_chunk(req, msg);
    httpd_resp_sendstr_chunk(req, "</body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    vTaskDelay(pdMS_TO_TICKS(2000));
    esp_restart();
    return ESP_OK;
}

/* ---------- status page (normal mode) ---------- */

/* index.html is built into the firmware, see CMakeLists.txt. */
extern const char index_html_start[] asm("_binary_index_html_start");

static esp_err_t status_get(httpd_req_t *req)
{
    /* The page is sent in two parts, with the network name in place of "%s". */
    const char *mark = strstr(index_html_start, "%s");

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    if (mark == NULL) {
        return httpd_resp_sendstr(req, index_html_start);
    }
    httpd_resp_send_chunk(req, index_html_start, mark - index_html_start);
    send_escaped(req, s_ssid);
    httpd_resp_sendstr_chunk(req, mark + 2);
    return httpd_resp_sendstr_chunk(req, NULL);
}

static httpd_handle_t start_server(esp_err_t (*get_handler)(httpd_req_t *))
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    const httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = get_handler };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));
    return server;
}

/* ---------- modes ---------- */

static void setup_timeout(void *arg)
{
    ESP_LOGW(TAG, "Setup timed out, retrying the saved network");
    esp_restart();
}

static void start_setup_mode(bool have_creds)
{
    s_setup_mode = true;
    esp_wifi_stop();

    wifi_config_t ap = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = sizeof(AP_SSID) - 1,
            .password = AP_PASS,
            .channel = 1,
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    wifi_scan_config_t scan = { 0 };
    s_ap_count = MAX_APS;
    if (esp_wifi_scan_start(&scan, true) != ESP_OK ||
        esp_wifi_scan_get_ap_records(&s_ap_count, s_aps) != ESP_OK) {
        s_ap_count = 0;
        ESP_LOGW(TAG, "Scan failed");
    }

    httpd_handle_t server = start_server(setup_get);
    const httpd_uri_t save = { .uri = "/save", .method = HTTP_POST, .handler = save_post };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &save));

    if (have_creds) {
        /* Don't stay here for ever if the router was only off for a while. */
        const esp_timer_create_args_t args = { .callback = setup_timeout, .name = "setup" };
        esp_timer_handle_t timer;
        ESP_ERROR_CHECK(esp_timer_create(&args, &timer));
        ESP_ERROR_CHECK(esp_timer_start_once(timer, SETUP_TIMEOUT_US));
    }
    ESP_LOGI(TAG, "Setup mode: join \"%s\" and open http://192.168.4.1", AP_SSID);
}

/* ---------- button and LED ---------- */

static void button_task(void *arg)
{
    int held_ms = 0;
    bool armed = false;     /* the button must be released once after boot */

    while (true) {
        bool pressed = gpio_get_level(BUTTON_PIN) == 0;
        if (!pressed) {
            armed = true;
            held_ms = 0;
        } else if (armed) {
            held_ms += BUTTON_POLL_MS;
        }
        gpio_set_level(LED_PIN, pressed && armed);

        if (held_ms >= BUTTON_HOLD_MS) {
            ESP_LOGW(TAG, "Entering setup mode");
            for (int i = 0; i < 10; i++) {
                gpio_set_level(LED_PIN, i % 2);
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            set_setup_flag(1);
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
    }
}

static void button_init(void)
{
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << BUTTON_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    const gpio_config_t led = {
        .pin_bit_mask = 1ULL << LED_PIN,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&button));
    ESP_ERROR_CHECK(gpio_config(&led));
    BaseType_t ok = xTaskCreate(button_task, "wifi_button", 3072, NULL, 5, NULL);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

/* ---------- public ---------- */

void wifi_manager_start(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_events = xEventGroupCreate();
    ESP_ERROR_CHECK(s_events ? ESP_OK : ESP_ERR_NO_MEM);
    button_init();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL));

    char pass[65] = { 0 };
    bool forced = take_setup_flag();
    bool have_creds = load_credentials(s_ssid, pass);

    if (forced || !have_creds) {
        start_setup_mode(have_creds);
        return;
    }

    wifi_config_t sta = { 0 };
    memcpy(sta.sta.ssid, s_ssid, strlen(s_ssid));
    memcpy(sta.sta.password, pass, strlen(pass));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Connecting to \"%s\"", s_ssid);

    EventBits_t bits = xEventGroupWaitBits(s_events, CONNECTED_BIT | FAILED_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(30000));
    if (bits & CONNECTED_BIT) {
        start_server(status_get);
    } else {
        ESP_LOGE(TAG, "Connection failed, starting setup mode");
        start_setup_mode(true);
    }
}

bool wifi_manager_wait_connected(TickType_t timeout)
{
    if (s_setup_mode) {
        vTaskDelay(timeout);
        return false;
    }
    EventBits_t bits = xEventGroupWaitBits(s_events, CONNECTED_BIT, pdFALSE, pdTRUE, timeout);
    return (bits & CONNECTED_BIT) != 0;
}
