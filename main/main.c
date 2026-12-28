#include <stdio.h>
#include "iot_button.h"
#include "esp_log.h"
#include "button_gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_netif.h"
// #include "protocol_examples_common.h"
#include "mqtt_client.h"
#include "mdns.h"
#include "cJSON.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "driver/gpio.h"

#include "esp_log.h"
#include "wifi_manager.h"

// espid
static const char *TAG = "ESP1729";
static esp_mqtt_client_handle_t client;

// mqtt host and port
#define BROKER_HOSTNAME "jks-server"
#define MQTT_PORT 1883

// initial active level of led
#define LED_ACTIVE_LEVEL 1 // 0 for active-low, 1 for active-high

// offset in switch id
#define SWITCH_ID_OFFSET 1 // The offset added to switch_id (in the formula)

// deviceId multiplier for switch id
#define DEVICE_ID_MULTIPLIER 100

// No. of button connected
#define BUTTON_COUNT 5

// timeout time and retry limit
#define TIMEOUT_MS 20000 // 20 seconds timeout
#define MAX_RETRIES 5    // Retry limit

// Define GPIO pins for the buttons
const int button_pins[BUTTON_COUNT] = {15, 2, 4, 0, 5};

// Define GPIO pins for the output
const int led_pins[BUTTON_COUNT] = {12, 14, 27, 26, 25};

// variable for mac addr of esp
char mac_str[18];

// array of button_id
int button_id[BUTTON_COUNT] = {0};

// device Index provided by database
static int device_index;

// device name
static char *device_name = "JKS-ESP";

// Global button handles
button_handle_t btn_handles[BUTTON_COUNT];

//  states of buttons (0 or 1 for each button)
int button_states[BUTTON_COUNT] = {0}; // Initially, all buttons are in state 0

// respone flag
static bool response_received = false;

// initial retry count
static int retry_count = 0;

// timer handle
static esp_timer_handle_t timeout_timer;

// flag for switch data
static bool is_switch_data_ready = false;

// function to create topic
char *format_switch_string(const char *btn_id_str)
{
    char *result;
    char device_index_str[16]; // Buffer to hold the integer as a string
    snprintf(device_index_str, sizeof(device_index_str), "%d", device_index);
    if (asprintf(&result, "u/e/%s/%s", device_index_str, btn_id_str) == -1)
    {
        return NULL;
    }
    return result;
}

/**
 * @brief Converts an integer to a string and publishes it via MQTT.
 */
static void publish_counter(const char *btn_id_str, const char *btn_state)
{

    char *formatted_string = format_switch_string(btn_id_str);
    if (formatted_string == NULL)
    {
        ESP_LOGE(TAG, "Skipping MQTT publish due to memory allocation failure");
        return;
    }
    esp_mqtt_client_publish(client, formatted_string, btn_state, 0, 1, 0);

    free(formatted_string);
}

// Callback function for button click - toggles the button state
static void button_single_click_cb(void *arg, void *usr_data)
{
    int btn_id = (int)usr_data; // Get the button index (passed as user data)

    int switch_id = button_id[btn_id];

    // convert btn id to str
    char switch_id_str[16];                                          // Buffer to hold the integer as a string
    snprintf(switch_id_str, sizeof(switch_id_str), "%d", switch_id); // Convert to string
    // Toggle the button state between 0 and 1
    button_states[btn_id] = !button_states[btn_id]; // Toggle (0 becomes 1, 1 becomes 0)

    // Update the corresponding LED based on the button state
    gpio_set_level(led_pins[btn_id], (button_states[btn_id] == LED_ACTIVE_LEVEL) ? 0 : 1);

    char button_states_str[16]; // Buffer to hold the integer as a string
    snprintf(button_states_str, sizeof(button_states_str), "%d", button_states[btn_id]);
    // Publish over mqtt to broker
    publish_counter(switch_id_str, button_states_str);

    ESP_LOGI(TAG, "Button %d STATE TOGGLED to %d", btn_id, button_states[btn_id]);
}

// function to initialize outputs or leds
void init_leds()
{
    for (int i = 0; i < BUTTON_COUNT; i++)
    {
        gpio_reset_pin(led_pins[i]);
        gpio_set_direction(led_pins[i], GPIO_MODE_OUTPUT);
        gpio_set_level(led_pins[i], (LED_ACTIVE_LEVEL == 0) ? 0 : 1); // Start OFF
    }
}

// Function to initialize buttons
void init_buttons(void)
{
    button_config_t btn_cfg = {0};

    for (int i = 0; i < BUTTON_COUNT; i++)
    {
        // Prevent duplicate initialization
        if (btn_handles[i] != NULL)
            continue;

        button_gpio_config_t gpio_cfg = {
            .gpio_num = button_pins[i],
            .active_level = 0,       // Active LOW
            .disable_pull = false,  // Enable internal pull-up
        };

        esp_err_t ret = iot_button_new_gpio_device(
            &btn_cfg,
            &gpio_cfg,
            &btn_handles[i]
        );

        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Button %d initialization failed: %s",
                     i, esp_err_to_name(ret));
            continue;
        }

        ret = iot_button_register_cb(
            btn_handles[i],
            BUTTON_SINGLE_CLICK,
            NULL,
            button_single_click_cb,
            (void *)(intptr_t)i
        );

        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Button %d callback registration failed", i);

            iot_button_delete(btn_handles[i]);
            btn_handles[i] = NULL;
            continue;
        }

        ESP_LOGI(TAG, "Button %d initialized on GPIO %d",
                 i, button_pins[i]);
    }
}

// function to process mqtt recieved data
void process_received_mqtt_data(const char *topic, int topic_len, const char *data, int data_len)
{
    char topic_buf[32];
    char data_buf[16];

    // Copy topic and data to buffers
    snprintf(topic_buf, sizeof(topic_buf), "%.*s", topic_len, topic);
    snprintf(data_buf, sizeof(data_buf), "%.*s", data_len, data);

    // Extract switch ID from topic
    int switchId, deviceIndex;
    if (sscanf(topic_buf, "u/d/%d/%d", &deviceIndex, &switchId) != 2 || deviceIndex != device_index)
    {
        ESP_LOGW(TAG, "Invalid Device id or switch ID: %s", topic_buf);
        return; // Early exit if topic parsing fails
    }

    // Calculate switch index based on device_index
    int switch_index = switchId - (device_index * DEVICE_ID_MULTIPLIER + SWITCH_ID_OFFSET);
    if (switch_index < 0 || switch_index >= BUTTON_COUNT)
    {
        ESP_LOGW(TAG, "Switch  %d not found", switch_index);
        return; // Early exit if switch index is invalid
    }

    // Convert data to integer safely
    char *endptr;
    long new_state = strtol(data_buf, &endptr, 10);

    // Ensure conversion was successful and the value is either 0 or 1
    if (*endptr != '\0' || (new_state != 0 && new_state != 1))
    {
        ESP_LOGW(TAG, "Invalid state received for switch %d: %s", switchId, data_buf);
        return; // Early exit if state is invalid
    }
    int switch_id = button_id[switch_index];

    // convert btn id to str
    char switch_id_str[16];                                          // Buffer to hold the integer as a string
    snprintf(switch_id_str, sizeof(switch_id_str), "%d", switch_id); // Convert to string

    // Update switch state
    button_states[switch_index] = new_state;

    char button_states_str[16];
    snprintf(button_states_str, sizeof(button_states_str), "%d", button_states[switch_index]);

    // Update switch state
    button_states[switch_index] = new_state;


    // Publish over mqtt to broker
    publish_counter(switch_id_str, button_states_str);


    ESP_LOGI(TAG, "Switch %d with switch index %d is updated to %ld", switchId, switch_index, new_state);
    gpio_set_level(led_pins[switch_index], (button_states[switch_index] == LED_ACTIVE_LEVEL) ? 0 : 1);
}

// Function to publish device info (fetch request)
void publish_device_info()
{
    if (retry_count >= MAX_RETRIES)
    {
        ESP_LOGE(TAG, "Max retries reached! Stopping fetch requests.");
        return;
    }

    retry_count++;
    response_received = false;

    char topic[50];
    sprintf(topic, "f/%s", mac_str);

    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "device_name", device_name);
    cJSON_AddNumberToObject(json, "BUTTON_COUNT", BUTTON_COUNT);

    char *payload = cJSON_PrintUnformatted(json);
    ESP_LOGI(TAG, "Publishing fetch request (%d/%d) to %s: %s", retry_count, MAX_RETRIES, topic, payload);

    esp_mqtt_client_publish(client, topic, payload, 0, 1, 0);

    cJSON_Delete(json);
    free(payload);

    // Start the timeout timer
    esp_timer_start_once(timeout_timer, TIMEOUT_MS * 1000);
}

// Function to handle incoming payload from "db/{device_mac}"
void handle_db_response(const char *data)
{
    ESP_LOGI(TAG, "Processing DB Response: %s", data);
    cJSON *json = cJSON_Parse(data);
    // initialize led pins
    init_leds();

    if (!json)
    {
        ESP_LOGE(TAG, "Failed to parse JSON");
        return;
    }

    // Extract device_index
    cJSON *device_index_json = cJSON_GetObjectItem(json, "device_index");
    if (device_index_json)
    {
        device_index = device_index_json->valueint;
        ESP_LOGI(TAG, "Device Index: %d", device_index);
    }

    // Extract switch IDs
    cJSON *switch_ids_json = cJSON_GetObjectItem(json, "switch_id");
    if (switch_ids_json && cJSON_IsArray(switch_ids_json))
    {

        ESP_LOGI(TAG, "Total Switches: %d", BUTTON_COUNT);

        for (int i = 0; i < BUTTON_COUNT; i++)
        {
            cJSON *sw_id = cJSON_GetArrayItem(switch_ids_json, i);
            button_id[i] = sw_id->valueint;
            ESP_LOGI(TAG, "Button ID[%d]: %d", i, button_id[i]);

            // initialization of subscription
            char topic[32];
            snprintf(topic, sizeof(topic), "u/d/%d/%d", device_index, button_id[i]);
            int msg_id = esp_mqtt_client_subscribe(client, topic, 1);
            if (msg_id < 0)
            {
                ESP_LOGE(TAG, "Failed to subscribe to topic: %s (msg_id: %d)", topic, msg_id);
            }
            else
            {
                ESP_LOGI(TAG, "Successfully subscribed to topic: %s (msg_id: %d)", topic, msg_id);
            }
        }
    }

    // Extract switch state
    cJSON *switch_states_json = cJSON_GetObjectItem(json, "switch_states");
    if (switch_states_json && cJSON_IsArray(switch_states_json))
    {

        for (int i = 0; i < BUTTON_COUNT; i++)
        {
            cJSON *sw_state = cJSON_GetArrayItem(switch_states_json, i);
            button_states[i] = sw_state->valueint;
            ESP_LOGI(TAG, "Button state[%d]: %d", i, button_states[i]);

            // initialization of output or led
            gpio_set_level(led_pins[i], (button_states[i] == LED_ACTIVE_LEVEL) ? 0 : 1);
            ESP_LOGI(TAG, "LED %d initialized to state %d", i, button_states[i]);
        }
    }

    cJSON_Delete(json);

    // Mark switch data as ready
    is_switch_data_ready = true;

    // Stop timeout timer
    response_received = true;

    esp_timer_stop(timeout_timer);

    // Now call init_button since we have switch data
    init_buttons();

    if (response_received)
    {
        ESP_LOGI(TAG, "device is fetched successfully");
    }
}

// Timeout callback function (if no response is received)
void fetch_timeout_callback(void *arg)
{
    if (!response_received)
    {
        ESP_LOGW(TAG, "Timeout! No response received from DB. Retrying...");
        publish_device_info();
    }
}

// Function to subscribe to `db/{device_mac}`
void subscribe_to_db_topic()
{
    char topic[64];
    snprintf(topic, sizeof(topic), "db/%s", mac_str);

    int msg_id = esp_mqtt_client_subscribe(client, topic, 0);
    ESP_LOGI(TAG, "Subscribed to topic: %s with msg_id=%d", topic, msg_id);
}

/**
 * @brief Event handler for MQTT events.
 */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGD(TAG, "Event dispatched from event loop base=%s, event_id=%" PRIi32 "", base, event_id);
    esp_mqtt_event_handle_t event = event_data;

    // Remove or rename the local variable. 
    // If you need to ensure the global client is updated:
    client = event->client; 
    switch ((esp_mqtt_event_id_t)event_id)
    {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");

        subscribe_to_db_topic();
        publish_device_info(); // Send fetch request on connection

        // if (response_received)
        // {
        //     // Subscribe to all switch topics
        //     for (int i = 0; i < BUTTON_COUNT; i++)
        //     {
        //         char topic[32];
        //         snprintf(topic, sizeof(topic), "u/%d/%d", device_index, button_id[i]);
        //         int msg_id = esp_mqtt_client_subscribe(client, topic, 1);
        //         if (msg_id < 0)
        //         {
        //             ESP_LOGE(TAG, "Failed to subscribe to topic: %s (msg_id: %d)", topic, msg_id);
        //         }
        //         else
        //         {
        //             ESP_LOGI(TAG, "Successfully subscribed to topic: %s (msg_id: %d)", topic, msg_id);
        //         }
        //     }
        // }

        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
        break;
    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_UNSUBSCRIBED:
        ESP_LOGI(TAG, "MQTT_EVENT_UNSUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_PUBLISHED:
        ESP_LOGI(TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_DATA:
        ESP_LOGI(TAG, "Received MQTT message on topic: %.*s", event->topic_len, event->topic);
        char *topic = strndup(event->topic, event->topic_len);
        char *data = strndup(event->data, event->data_len);

        // Handle database response
        if (strncmp(topic, "db/", 3) == 0)
        {
            handle_db_response(data);
        }
        else if (strncmp(topic, "u/d/", 4) == 0)
        {
            // Process received data
            ESP_LOGI(TAG, "Request of switch state update. processing ...");
            process_received_mqtt_data(event->topic, event->topic_len, event->data, event->data_len);
        }

        free(topic);
        free(data);
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
        break;
    default:
        ESP_LOGI(TAG, "Other event id:%d", event->event_id);
        break;
    }
}

/**
 * @brief Starts the MQTT client using the resolved broker IP.
 */
static void mqtt_app_start(const char *broker_ip)
{
    if (broker_ip == NULL)
    {
        ESP_LOGE(TAG, "Broker IP is NULL. MQTT client cannot start.");
        return;
    }

    // 1. FIXED: Allocate a large enough character array buffer (e.g., 64 bytes)
    char mqtt_uri[64];
    snprintf(mqtt_uri, sizeof(mqtt_uri), "mqtt://%s", broker_ip);

    // 2. Completely zero out the structure memory to remove any default stack trash
    esp_mqtt_client_config_t mqtt_cfg;
    memset(&mqtt_cfg, 0, sizeof(esp_mqtt_client_config_t));

    // 3. Assign your parameters safely
    mqtt_cfg.broker.address.uri = mqtt_uri;
    mqtt_cfg.broker.address.port = MQTT_PORT; // 1883

    // 4. Initialize and start
    client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(client);
}



/**
 * @brief Initialize mDNS for resolving the MQTT broker hostname.
 */
static void mdns_init_config(void)
{
    ESP_ERROR_CHECK(mdns_init());
    mdns_hostname_set("esp32");
    mdns_instance_name_set("ESP32-MQTT-Client");
    ESP_LOGI(TAG, "mDNS initialized and set up.");
}

/**
 * @brief Resolve mDNS hostname to IP address.
 */
static char *resolve_mdns_host(const char *hostname)
{
    esp_ip4_addr_t addr;
    esp_err_t err = mdns_query_a(hostname, 2000, &addr);
    if (err == ESP_OK)
    {
        char ip_str[16];
        ESP_LOGI(TAG, "Resolved hostname %s to IP: %s", hostname, esp_ip4addr_ntoa(&addr, ip_str, sizeof(ip_str)));
        return strdup(ip_str); // Return resolved IP address
    }
    else
    {
        ESP_LOGE(TAG, "Failed to resolve hostname %s", hostname);
        return NULL;
    }
}

/**
 * @brief Application entry point.
 */
void app_main(void)
{
    ESP_LOGI(TAG, "[APP] Startup..");
    ESP_LOGI(TAG, "[APP] Free memory: %" PRIu32 " bytes", esp_get_free_heap_size());
    ESP_LOGI(TAG, "[APP] IDF version: %s", esp_get_idf_version());

    ESP_LOGI(TAG, "[APP] Free heap size: %" PRIu32 " bytes", esp_get_free_heap_size());
    ESP_LOGI(TAG, "[APP] Minimum free heap size: %" PRIu32 " bytes", esp_get_minimum_free_heap_size());

    // ESP_ERROR_CHECK(nvs_flash_init());
    // ESP_ERROR_CHECK(esp_netif_init());
    // ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_manager_start();

    /* Blocks here while in setup mode. */
    while (!wifi_manager_wait_connected(pdMS_TO_TICKS(1000))) {
    }

    ESP_LOGI(TAG, "Wi-Fi ready, start your application here");

    // Get the ESP32's default MAC address (burned into eFuse)
    uint8_t mac_addr[6];
    esp_err_t err = esp_efuse_mac_get_default(mac_addr);

    if (err == ESP_OK)
    {
        snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);

        ESP_LOGI("MAC Address", "ESP32 MAC Address: %s", mac_str);
    }
    else
    {
        ESP_LOGE("MAC Address", "Failed to get MAC address! Error: %d", err);
    }

    // Initialize mDNS
    mdns_init_config();

    // Establish Wi-Fi connection
    // ESP_ERROR_CHECK(example_connect());

    // Resolve the broker's IP address using mDNS
    char *broker_ip = resolve_mdns_host(BROKER_HOSTNAME);

    if (broker_ip == NULL)
    {
        ESP_LOGE(TAG, "Broker IP resolution failed, cannot start MQTT");
        return;
    }
    // Start MQTT with the resolved IP
    mqtt_app_start(broker_ip);

    // Create a timer for handling timeouts
    const esp_timer_create_args_t timer_args = {
        .callback = &fetch_timeout_callback,
        .name = "fetch_timeout"};
    esp_timer_create(&timer_args, &timeout_timer);

    // Main loop or other tasks
    while (1)
    {
        vTaskDelay(pdMS_TO_TICKS(100)); // Add delay or task scheduling here
    }
}
