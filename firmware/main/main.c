#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "driver/i2c_master.h"

#include "sdkconfig.h"

// WiFi
#define WIFI_SSID                CONFIG_WIFI_SSID
#define WIFI_PASS                CONFIG_WIFI_PASSWORD
#define WIFI_CONNECTED_BIT       BIT0
#define WIFI_FAIL_BIT            BIT1
#define WIFI_AUTH_FAIL_BIT       BIT2
#define WIFI_AUTH_MAX_FAILURES   CONFIG_WIFI_AUTH_MAX_FAILURES
#define WIFI_MAX_RETRIES         CONFIG_WIFI_MAX_RETRIES
#define WIFI_RETRY_INIT_DELAY_MS 1000
#define WIFI_RETRY_MAX_DELAY_MS  CONFIG_WIFI_MAX_RETRY_DELAY_MS
#define WIFI_SEND_TIMEOUT_MS     10000

#if CONFIG_WIFI_WPA3_SAE_PWE_HUNT_AND_PECK
#define WIFI_SAE_MODE WPA3_SAE_PWE_HUNT_AND_PECK
#define WIFI_H2E_IDENTIFIER ""
#elif CONFIG_WIFI_WPA3_SAE_PWE_HASH_TO_ELEMENT
#define WIFI_SAE_MODE WPA3_SAE_PWE_HASH_TO_ELEMENT
#define WIFI_H2E_IDENTIFIER CONFIG_WIFI_PW_ID
#elif CONFIG_WIFI_WPA3_SAE_PWE_BOTH
#define WIFI_SAE_MODE WPA3_SAE_PWE_BOTH
#define WIFI_H2E_IDENTIFIER CONFIG_WIFI_PW_ID
#endif

#if CONFIG_WIFI_AUTH_OPEN
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_OPEN
#elif CONFIG_WIFI_AUTH_WEP
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WEP
#elif CONFIG_WIFI_AUTH_WPA_PSK
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_PSK
#elif CONFIG_WIFI_AUTH_WPA2_PSK
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_PSK
#elif CONFIG_WIFI_AUTH_WPA_WPA2_PSK
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_WPA2_PSK
#elif CONFIG_WIFI_AUTH_WPA3_PSK
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA3_PSK
#elif CONFIG_WIFI_AUTH_WPA2_WPA3_PSK
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_WPA3_PSK
#elif CONFIG_WIFI_AUTH_WAPI_PSK
#define WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WAPI_PSK
#endif

// Application
#define MONITOR_RESTART_DELAY_MS          1000
#define MONITOR_AUTH_RESTART_DELAY_MS     60000
#define MONITOR_MAX_RETRIES               6
#define MONITOR_MEASUREMENT_DELAY_MS      2000
#define MONITOR_READING_MEASUREMENT_COUNT 5
#define MONITOR_READING_MAX_INTERVAL_S    60
#define MONITOR_READING_MIN_INTERVAL_S    1

// API Endpoint
#define SERVER_HOST                       CONFIG_SERVER_HOST
_Static_assert(sizeof(SERVER_HOST) > 1, "SERVER_HOST must not be empty");

#define SERVER_PORT                       CONFIG_SERVER_PORT

#define SERVER_MONITOR_ID                 CONFIG_SERVER_MONITOR_ID
#define SERVER_MONITOR_ID_MAX_LEN         64
_Static_assert(sizeof(SERVER_MONITOR_ID) > 1 &&
               sizeof(SERVER_MONITOR_ID) <= SERVER_MONITOR_ID_MAX_LEN + 1,
               "SERVER_MONITOR_ID must be 1 to 64 characters");
#define SERVER_PATH                       "/monitors/" SERVER_MONITOR_ID "/readings"

// HTTP
#define HTTP_OUTPUT_BUFFER_MAX_BYTES      512
#define HTTP_STATUS_CREATED               201
#define HTTP_STATUS_INTERNAL_SERVER_ERROR 500
#define HTTP_STATUS_REQUEST_TIMEOUT       408
#define HTTP_MAX_FAILURES                 6
#define HTTP_MAX_REJECTIONS               12
#define ESP_ERR_HTTP_SERVER               (ESP_ERR_HTTP_BASE + 0x100) // 5XX, worth retrying
#define ESP_ERR_HTTP_REJECTED             (ESP_ERR_HTTP_BASE + 0x101) // invalid request, do not retry

// SNTP
#define SNTP_SYNC_TIMEOUT_MS              10000
#define SNTP_SYNC_MAX_RETRIES             6

// I2C Bus
#define I2C_MASTER_SCL_IO                 CONFIG_AHT20_SCL_GPIO
#define I2C_MASTER_SDA_IO                 CONFIG_AHT20_SDA_GPIO
#define I2C_MASTER_NUM                    I2C_NUM_0
#define I2C_MASTER_FREQ_HZ                CONFIG_AHT20_SCL_FREQ_HZ

// AHT20
#define AHT20_SENSOR_ADDR                 0x38
#define AHT20_SENSOR_CAL_BIT              3     // Calibration Enable Bit
#define AHT20_SENSOR_BUSY_BIT             7     // Busy Indication Bit
#define AHT20_SENSOR_BUSY_MAX_RETRIES     8
#define AHT20_SENSOR_POWERON_DELAY_MS     40
#define AHT20_SENSOR_SOFT_RESET_DELAY_MS  20
#define AHT20_SENSOR_INIT_DELAY_MS        10
#define AHT20_SENSOR_MEAS_DELAY_MS        80
#define AHT20_SENSOR_BUSY_DELAY_MS        10
#define AHT20_SENSOR_XFER_TIMEOUT_MS      100   // Read/Write Wait Timeout

#define AHT20_SENSOR_CMD_SOFT_RESET       0xBA
#define AHT20_SENSOR_CMD_INIT             0xBE
#define AHT20_SENSOR_CMD_INIT_PARAM1      0x08
#define AHT20_SENSOR_CMD_INIT_PARAM2      0x00
#define AHT20_SENSOR_CMD_TRIG_MEAS        0xAC
#define AHT20_SENSOR_CMD_TRIG_MEAS_PARAM1 0x33
#define AHT20_SENSOR_CMD_TRIG_MEAS_PARAM2 0x00

typedef struct aht20_measurement {
    time_t timestamp;
    float  humidity;
    float  temperature;
} aht20_measurement_t;

typedef struct monitor_statistics {
    float min;
    float avg;
    float max;
} monitor_statistics_t;

typedef struct monitor_reading {
    time_t               timestamp;
    uint8_t              interval;
    uint8_t              count;
    monitor_statistics_t humidity;
    monitor_statistics_t temperature;
} monitor_reading_t;

static const char *MONITOR_TAG = "Monitor";

static const char *WIFI_TAG = "WiFi";
static EventGroupHandle_t s_wifi_event_group;
static esp_timer_handle_t s_wifi_retry_timer;

static const char *HTTP_TAG = "HTTP";
static esp_http_client_handle_t s_http_client;

static const char *SNTP_SYNC_TAG = "SNTP Sync";

static const char *AHT20_TAG = "AHT20";

static void wifi_event_handler(
    void *arg,
    esp_event_base_t event_base,
    int32_t event_id,
    void *event_data)
{
    static int retry_num = 0;
    static int auth_failures = 0;
    static uint64_t retry_delay_ms = WIFI_RETRY_INIT_DELAY_MS;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_err_t ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGE(WIFI_TAG, "esp_wifi_connect failed (%s)", esp_err_to_name(ret));
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(WIFI_TAG, "Station successfully connected to AP");
        ESP_LOGD(WIFI_TAG, "SSID:%s", WIFI_SSID);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *data_got_ip = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(WIFI_TAG, "Got ip:" IPSTR, IP2STR(&data_got_ip->ip_info.ip));

        retry_num = 0;
        retry_delay_ms = WIFI_RETRY_INIT_DELAY_MS;
        auth_failures = 0;

        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT | WIFI_AUTH_FAIL_BIT);
        wifi_event_sta_disconnected_t *data_disconnected = (wifi_event_sta_disconnected_t*) event_data;
        ESP_LOGE(WIFI_TAG, "Failed to connect to the AP due to: %d", data_disconnected->reason);

        if (data_disconnected->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
            data_disconnected->reason == WIFI_REASON_AUTH_FAIL) {
            auth_failures++;
            ESP_LOGE(WIFI_TAG, "Possible authentication failure detected (%d/%d)", auth_failures, WIFI_AUTH_MAX_FAILURES);
            if (auth_failures >= WIFI_AUTH_MAX_FAILURES) {
                xEventGroupSetBits(s_wifi_event_group, WIFI_AUTH_FAIL_BIT);
                return;
            }
        }

        if (retry_num < WIFI_MAX_RETRIES) {
            retry_num++;
            ESP_LOGI(
                WIFI_TAG,
                "Retrying establishing connection to AP: %d/%d, Retry delay: %" PRIu64 "ms",
                retry_num,
                WIFI_MAX_RETRIES,
                retry_delay_ms
            );
            esp_timer_stop(s_wifi_retry_timer);
            ESP_ERROR_CHECK(esp_timer_start_once(s_wifi_retry_timer, retry_delay_ms * 1000));

            retry_delay_ms = MIN(retry_delay_ms * 2, WIFI_RETRY_MAX_DELAY_MS);
        } else {
            ESP_LOGE(WIFI_TAG, "Max WiFi connection retry limit reached");
            retry_num = 0;
            retry_delay_ms = WIFI_RETRY_INIT_DELAY_MS;
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    }
}

static void wifi_retry_timer_callback(void *arg)
{
    esp_err_t ret = esp_wifi_connect();
    if (ret != ESP_OK) {
        ESP_LOGE(WIFI_TAG, "esp_wifi_connect failed (%s)", esp_err_to_name(ret));
    }
}

static void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_timer_create_args_t create_args = {
        .callback = wifi_retry_timer_callback,
        .arg = NULL,
        .name = "wifi_retry_timer"
    };
    ESP_ERROR_CHECK(esp_timer_create(&create_args, &s_wifi_retry_timer));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT,
        WIFI_EVENT_STA_START,
        &wifi_event_handler,
        NULL,
        NULL
    ));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT,
        WIFI_EVENT_STA_CONNECTED,
        &wifi_event_handler,
        NULL,
        NULL
    ));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT,
        WIFI_EVENT_STA_DISCONNECTED,
        &wifi_event_handler,
        NULL,
        NULL
    ));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT,
        IP_EVENT_STA_GOT_IP,
        &wifi_event_handler,
        NULL,
        NULL
    ));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            .threshold.authmode = WIFI_SCAN_AUTH_MODE_THRESHOLD,
            .sae_pwe_h2e = WIFI_SAE_MODE,
            .sae_h2e_identifier = WIFI_H2E_IDENTIFIER,
#ifdef CONFIG_ESP_WIFI_WPA3_COMPATIBLE_SUPPORT
            .disable_wpa3_compatible_mode = 0,
#endif
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static esp_err_t wifi_connected_wait(TickType_t timeout)
{
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT | WIFI_AUTH_FAIL_BIT,
        pdFALSE,
        pdFALSE,
        timeout
    );
    if (!(bits & (WIFI_CONNECTED_BIT | WIFI_FAIL_BIT | WIFI_AUTH_FAIL_BIT))) {
        ESP_LOGE(WIFI_TAG, "WiFi connection timed out");
        return ESP_ERR_TIMEOUT;
    }
    if (bits & WIFI_AUTH_FAIL_BIT) {
        return ESP_ERR_WIFI_PASSWORD;
    }
    if (bits & WIFI_FAIL_BIT) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

static void sntp_sync_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id;
    const esp_netif_sntp_time_sync_t *evt = (const esp_netif_sntp_time_sync_t *)data;
    if (evt) {
        char ts[64];
        time_t t = evt->tv.tv_sec;
        struct tm tm_utc;
        gmtime_r(&t, &tm_utc);
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_utc);
        ESP_LOGI(SNTP_SYNC_TAG, "SNTP event: time synced (UTC): %s", ts);
    } else {
        ESP_LOGI(SNTP_SYNC_TAG, "SNTP event: time synced (no timeval provided)");
    }
}

static esp_err_t sntp_sync_init(void)
{
    esp_err_t ret = wifi_connected_wait(portMAX_DELAY);
    if (ret != ESP_OK) {
        ESP_LOGE(SNTP_SYNC_TAG, "Failed to initialize SNTP sync due to WiFi not connected");
        return ret;
    }

    ESP_LOGD(SNTP_SYNC_TAG, "Connection is up. Syncing SNTP");
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        NETIF_SNTP_EVENT,
        NETIF_SNTP_TIME_SYNC,
        &sntp_sync_event_handler,
        NULL,
        NULL
    ));

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        2,
        ESP_SNTP_SERVER_LIST("pool.ntp.org", "time.cloudflare.com")
    );
    ESP_ERROR_CHECK(esp_netif_sntp_init(&config));

    uint8_t retry_count = 0;
    do {
        ret = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(SNTP_SYNC_TIMEOUT_MS));
        if (ret != ESP_OK) {
            ESP_LOGW(
                SNTP_SYNC_TAG,
                "SNTP sync attempt %d/%d failed (%s)",
                retry_count + 1,
                SNTP_SYNC_MAX_RETRIES,
                esp_err_to_name(ret)
            );
        }
    } while (++retry_count < SNTP_SYNC_MAX_RETRIES && ret != ESP_OK);
    return ret;
}

static void i2c_master_init(
    i2c_master_bus_handle_t *bus_handle,
    i2c_master_dev_handle_t *dev_handle)
{
    /**
     * External pull-ups present on SDA/SCL.
     * flags.enable_internal_pullup left unset
     */
    i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_MASTER_NUM,
        .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,  // ESP-IDF recommended default
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, bus_handle));

    i2c_device_config_t dev_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AHT20_SENSOR_ADDR,
        .scl_speed_hz = I2C_MASTER_FREQ_HZ,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(*bus_handle, &dev_config, dev_handle));
}

static esp_err_t aht20_soft_reset(i2c_master_dev_handle_t dev_handle)
{
    ESP_LOGI(AHT20_TAG, "Sending soft reset command");
    const uint8_t soft_reset_cmd = AHT20_SENSOR_CMD_SOFT_RESET;
    esp_err_t ret = i2c_master_transmit(
        dev_handle,
        &soft_reset_cmd,
        sizeof(soft_reset_cmd),
        AHT20_SENSOR_XFER_TIMEOUT_MS
    );
    if (ret != ESP_OK) {
        ESP_LOGE(AHT20_TAG, "Failed to send soft reset command (%s)", esp_err_to_name(ret));
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(AHT20_SENSOR_SOFT_RESET_DELAY_MS));

    return ESP_OK;
}

static esp_err_t aht20_init(i2c_master_dev_handle_t dev_handle)
{
    uint8_t status;
    ESP_ERROR_CHECK(i2c_master_receive(dev_handle, &status, 1, AHT20_SENSOR_XFER_TIMEOUT_MS));
    ESP_LOGI(
        AHT20_TAG,
        "Initial status: 0x%02X, CAL bit: %d",
        status,
        (status >> AHT20_SENSOR_CAL_BIT) & 1
    );

    if (!(status & (1 << AHT20_SENSOR_CAL_BIT))) {
        ESP_LOGI(AHT20_TAG, "Calibration bit not set. Sending initialization command");
        const uint8_t init_cmd[3] = {
            AHT20_SENSOR_CMD_INIT,
            AHT20_SENSOR_CMD_INIT_PARAM1,
            AHT20_SENSOR_CMD_INIT_PARAM2,
        };
        ESP_ERROR_CHECK(i2c_master_transmit(
            dev_handle,
            init_cmd,
            sizeof(init_cmd),
            AHT20_SENSOR_XFER_TIMEOUT_MS
        ));
        vTaskDelay(pdMS_TO_TICKS(AHT20_SENSOR_INIT_DELAY_MS));

        ESP_ERROR_CHECK(i2c_master_receive(dev_handle, &status, 1, AHT20_SENSOR_XFER_TIMEOUT_MS));
        if (!(status & (1 << AHT20_SENSOR_CAL_BIT))) {
            ESP_LOGE(AHT20_TAG, "Invalid status during initialization: 0x%02X", status);
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGI(
            AHT20_TAG,
            "Post-initialization status: 0x%02X, CAL bit: %d",
            status,
            (status >> AHT20_SENSOR_CAL_BIT) & 1
        );
    }

    return ESP_OK;
}

/**
 * CRC-8/NRSC-5
 *   width = 8
 *   poly = 0x31
 *   init = 0xFF
 *   refin = false
 *   refout = false
 *   xorout = 0x00
 *
 * AHT20 datasheet only specifies that the generator polynomial is:
 *   CRC[7:0] = 1 + x^4 + x^5 + x^8 --> 0x131. 
 * and that the CRC initial value is 0xFF.
 * refin/refout/xorout are not documented. These were inferred from Aosong's reference
 * implementation.
 */
static bool aht20_crc8_check(const uint8_t *data, size_t data_size)
{
    const uint8_t key = 0x31;

    uint8_t crc = 0xFF;
    for (size_t i = 0; i < data_size; i++) {
        crc ^= data[i];
        for (uint8_t j = 0; j < 8; j++) {
            if (crc & 0x80) {
                crc <<= 1;
                crc ^= key;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc == 0;
}

static esp_err_t aht20_measure(i2c_master_dev_handle_t dev_handle, aht20_measurement_t *measurement)
{
    ESP_LOGI(AHT20_TAG, "Sending trigger measurement command");
    const uint8_t trigger_measurement_cmd[3] = {
        AHT20_SENSOR_CMD_TRIG_MEAS,
        AHT20_SENSOR_CMD_TRIG_MEAS_PARAM1,
        AHT20_SENSOR_CMD_TRIG_MEAS_PARAM2,
    };
    esp_err_t ret = i2c_master_transmit(
        dev_handle,
        trigger_measurement_cmd,
        sizeof(trigger_measurement_cmd),
        AHT20_SENSOR_XFER_TIMEOUT_MS
    );
    if (ret != ESP_OK) {
        ESP_LOGE(AHT20_TAG, "Failed to send trigger measurement command (%s)", esp_err_to_name(ret));
        return ret;
    }
    time(&(measurement->timestamp));
    vTaskDelay(pdMS_TO_TICKS(AHT20_SENSOR_MEAS_DELAY_MS));

    bool sensor_busy = true;
    uint8_t retry_count = 0;
    uint8_t measurement_data[7];
    do {
        ret = i2c_master_receive(
            dev_handle,
            measurement_data,
            sizeof(measurement_data),
            AHT20_SENSOR_XFER_TIMEOUT_MS
        );
        if (ret != ESP_OK) {
            ESP_LOGE(AHT20_TAG, "Failed to read measurement data (%s)", esp_err_to_name(ret));
            return ret;
        }

        ESP_LOGD(AHT20_TAG, "Raw measurement data:");
        ESP_LOG_BUFFER_HEX_LEVEL(AHT20_TAG, measurement_data, sizeof(measurement_data), ESP_LOG_DEBUG);

        sensor_busy = measurement_data[0] & (1 << AHT20_SENSOR_BUSY_BIT);
        if (sensor_busy) {
            vTaskDelay(pdMS_TO_TICKS(AHT20_SENSOR_BUSY_DELAY_MS));
        }
    } while (++retry_count < AHT20_SENSOR_BUSY_MAX_RETRIES && sensor_busy);
    if (sensor_busy) {
        ESP_LOGE(AHT20_TAG, "Max retry limit reached waiting for busy sensor");
        return ESP_ERR_TIMEOUT;
    }

    if (!aht20_crc8_check(measurement_data, sizeof(measurement_data))) {
        ESP_LOGE(AHT20_TAG, "CRC check failed! Raw measurement data:");
        ESP_LOG_BUFFER_HEX_LEVEL(AHT20_TAG, measurement_data, sizeof(measurement_data), ESP_LOG_ERROR);
        return ESP_ERR_INVALID_CRC;
    }
    ESP_LOGI(AHT20_TAG, "CRC check passed");

    uint32_t signal_humidity = measurement_data[1];
    signal_humidity = signal_humidity << 8 | measurement_data[2];
    signal_humidity = signal_humidity << 4 | measurement_data[3] >> 4;
    measurement->humidity = signal_humidity * 100.0f / (float)(1 << 20);

    uint32_t signal_temperature = measurement_data[3] & 0x0F;
    signal_temperature = signal_temperature << 8 | measurement_data[4];
    signal_temperature = signal_temperature << 8 | measurement_data[5];
    measurement->temperature = signal_temperature * 200.0f / (float)(1 << 20) - 50.0f;

    return ESP_OK;
}

/**
 * The AHT20 datasheet recommends measuring data every 2 seconds (MONITOR_MEASUREMENT_DELAY_MS).
 * In addition to the 2 second delay, additional tasks and delays should provide a sufficient
 * buffer to prevent the temperature of the sensor from being affected.
 */
static esp_err_t monitor_reading_take(i2c_master_dev_handle_t dev_handle, monitor_reading_t *reading)
{
    time_t start_time = 0;
    time_t end_time = 0;
    uint8_t count = 0;
    double humidity_total = 0.0;
    double temperature_total = 0.0;
    for (int i = 0; i < MONITOR_READING_MEASUREMENT_COUNT; i++) {
        if (count == 0) {
            start_time = time(NULL);
        }
        vTaskDelay(pdMS_TO_TICKS(MONITOR_MEASUREMENT_DELAY_MS));
        aht20_measurement_t measurement;
        esp_err_t ret = aht20_measure(dev_handle, &measurement);

        if (ret != ESP_OK) {
            ESP_LOGW(MONITOR_TAG, "Failed to take measurement %d/%d", i + 1, MONITOR_READING_MEASUREMENT_COUNT);
            continue;
        }

        ESP_LOGD(MONITOR_TAG, "Timestamp: %lld", (long long)measurement.timestamp);
        ESP_LOGD(MONITOR_TAG, "Relative Humidity(%): %f", measurement.humidity);
        ESP_LOGD(MONITOR_TAG, "Temperature(C):       %f", measurement.temperature);

        end_time = measurement.timestamp;
        if (count == 0) {
            reading->humidity.min = measurement.humidity;
            reading->humidity.max = measurement.humidity;
            humidity_total = measurement.humidity;

            reading->temperature.min = measurement.temperature;
            reading->temperature.max = measurement.temperature;
            temperature_total = measurement.temperature;
        } else {
            reading->humidity.min = MIN(reading->humidity.min, measurement.humidity);
            reading->humidity.max = MAX(reading->humidity.max, measurement.humidity);
            humidity_total += measurement.humidity;

            reading->temperature.min = MIN(reading->temperature.min, measurement.temperature);
            reading->temperature.max = MAX(reading->temperature.max, measurement.temperature);
            temperature_total += measurement.temperature;
        }
        count++;
    }

    if (count == 0) {
        ESP_LOGW(MONITOR_TAG, "Failed to take reading. No measurements");
        return ESP_FAIL;
    }
    double interval = difftime(end_time, start_time);
    if (interval < MONITOR_READING_MIN_INTERVAL_S || interval > MONITOR_READING_MAX_INTERVAL_S) {
        ESP_LOGE(MONITOR_TAG, "Failed to take reading. Invalid reading interval detected: %f", interval);
        return ESP_FAIL;
    }

    reading->timestamp = end_time;
    reading->interval = (uint8_t)interval;
    reading->count = count;
    reading->humidity.avg = humidity_total / count;
    reading->temperature.avg = temperature_total / count;
    return ESP_OK;
}

static cJSON *add_rounded_number(cJSON *object, const char *name, float value)
{
    if (!isfinite(value)) {
        return NULL;
    }
    return cJSON_AddNumberToObject(object, name, round((double)value * 100.0) / 100.0);
}

static bool add_statistics(cJSON *parent, const char *name, const monitor_statistics_t *stats)
{
    cJSON *object = cJSON_AddObjectToObject(parent, name);
    if (object == NULL ||
        add_rounded_number(object, "min", stats->min) == NULL ||
        add_rounded_number(object, "avg", stats->avg) == NULL ||
        add_rounded_number(object, "max", stats->max) == NULL) {
        ESP_LOGE(MONITOR_TAG, "Failed to add %s statistics to cJSON", name);
        return false;
    }
    return true;
}

static cJSON *monitor_reading_to_cJSON(const monitor_reading_t *reading)
{
    cJSON *reading_cJSON = cJSON_CreateObject();
    if (reading_cJSON == NULL) {
        ESP_LOGE(MONITOR_TAG, "Failed to construct cJSON");
        return NULL;
    }
    if (cJSON_AddNumberToObject(reading_cJSON, "measured_at", (double)reading->timestamp) == NULL) {
        ESP_LOGE(MONITOR_TAG, "Failed to add measured_at to cJSON");
        goto fail;
    }
    if (cJSON_AddNumberToObject(reading_cJSON, "interval", (double)reading->interval) == NULL) {
        ESP_LOGE(MONITOR_TAG, "Failed to add interval to cJSON");
        goto fail;
    }
    if (cJSON_AddNumberToObject(reading_cJSON, "count", (double)reading->count) == NULL) {
        ESP_LOGE(MONITOR_TAG, "Failed to add count to cJSON");
        goto fail;
    }

    if (!add_statistics(reading_cJSON, "humidity", &reading->humidity) ||
        !add_statistics(reading_cJSON, "temperature", &reading->temperature)) {
        goto fail;
    }

    return reading_cJSON;

fail:
    cJSON_Delete(reading_cJSON);
    return NULL;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    static int output_len;
    switch(evt->event_id) {
        case HTTP_EVENT_ERROR:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_ERROR");
            break;
        case HTTP_EVENT_ON_CONNECTED:
            output_len = 0;
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_ON_CONNECTED");
            break;
        case HTTP_EVENT_HEADERS_SENT:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_HEADERS_SENT");
            break;
        case HTTP_EVENT_ON_HEADER:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_ON_HEADER, key=%s, value=%s", evt->header_key, evt->header_value);
            break;
        case HTTP_EVENT_ON_HEADERS_COMPLETE:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_ON_HEADERS_COMPLETE");
            break;
        case HTTP_EVENT_ON_STATUS_CODE:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_ON_STATUS_CODE");
            break;
        case HTTP_EVENT_ON_DATA:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_ON_DATA, len=%d", evt->data_len);
            int copy_len = MIN(evt->data_len, (HTTP_OUTPUT_BUFFER_MAX_BYTES - output_len));
            if (evt->data_len > 0 && copy_len < evt->data_len) {
                ESP_LOGW(HTTP_TAG, "Insufficient output buffer available for server response body");
            }
            if (copy_len) {
                memcpy(evt->user_data + output_len, evt->data, copy_len);
                output_len += copy_len;
            }
            break;
        case HTTP_EVENT_ON_FINISH:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_ON_FINISH");
            output_len = 0;
            break;
        case HTTP_EVENT_DISCONNECTED:
            ESP_LOGD(HTTP_TAG, "HTTP_EVENT_DISCONNECTED");
            output_len = 0;
            break;
        default:
            ESP_LOGW(HTTP_TAG, "Handling unexpected event: %d", evt->event_id);
            break;
    }
    return ESP_OK;
}

static esp_err_t http_client_init(void)
{
    esp_http_client_config_t config = {
        .host = SERVER_HOST,
        .port = SERVER_PORT,
        .path = SERVER_PATH,
        .method = HTTP_METHOD_POST,
        .event_handler = http_event_handler,
        .keep_alive_enable = false,
    };
    s_http_client = esp_http_client_init(&config);
    if (s_http_client == NULL) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t monitor_reading_send(const monitor_reading_t *reading)
{
    cJSON *reading_cJSON = monitor_reading_to_cJSON(reading);
    if (reading_cJSON == NULL) {
        ESP_LOGE(MONITOR_TAG, "Failed to serialize reading to cJSON");
        return ESP_FAIL;
    }

    char *reading_string = cJSON_PrintUnformatted(reading_cJSON);
    cJSON_Delete(reading_cJSON);
    if (reading_string == NULL) {
        ESP_LOGE(MONITOR_TAG, "Failed to print cJSON");
        return ESP_FAIL;
    }
    ESP_LOGD(MONITOR_TAG, "Reading as JSON string: %s", reading_string);

    esp_err_t ret = wifi_connected_wait(pdMS_TO_TICKS(WIFI_SEND_TIMEOUT_MS));
    if (ret != ESP_OK) {
        ESP_LOGE(MONITOR_TAG, "Failed to send reading while waiting for wifi connection");
        goto cleanup;
    }
    ESP_LOGD(MONITOR_TAG, "Connection is up. Sending reading");

    char response_buffer[HTTP_OUTPUT_BUFFER_MAX_BYTES + 1] = {0};
    esp_http_client_set_user_data(s_http_client, response_buffer);
    esp_http_client_set_header(s_http_client, "Content-Type", "application/json");
    esp_http_client_set_post_field(s_http_client, reading_string, strlen(reading_string));

    ret = esp_http_client_perform(s_http_client);
    if (ret != ESP_OK) {
        ESP_LOGE(HTTP_TAG, "HTTP POST request failed: %s", esp_err_to_name(ret));
        goto cleanup;
    }

    int status = esp_http_client_get_status_code(s_http_client);
    if (status != HTTP_STATUS_CREATED) {
        ESP_LOGE(HTTP_TAG, "HTTP POST returned invalid status code: %d", status);
        ESP_LOGE(HTTP_TAG, "Server response body: %s", response_buffer);
        ret = (status == HTTP_STATUS_REQUEST_TIMEOUT || status >= HTTP_STATUS_INTERNAL_SERVER_ERROR)
            ? ESP_ERR_HTTP_SERVER
            : ESP_ERR_HTTP_REJECTED;
        goto cleanup;
    }
    ESP_LOGD(MONITOR_TAG, "Reading successfully sent");

cleanup:
    cJSON_free(reading_string);
    esp_http_client_set_user_data(s_http_client, NULL);
    esp_http_client_set_post_field(s_http_client, NULL, 0);
    return ret;
}

static bool monitor_reading_send_err_is_transient(esp_err_t err)
{
    switch (err) {
        case ESP_ERR_HTTP_CONNECT:
        case ESP_ERR_HTTP_FETCH_HEADER:
        case ESP_ERR_HTTP_CONNECTING:
        case ESP_ERR_HTTP_WRITE_DATA:
        case ESP_ERR_HTTP_EAGAIN:
        case ESP_ERR_HTTP_READ_TIMEOUT:
        case ESP_ERR_HTTP_INCOMPLETE_DATA:
        case ESP_ERR_HTTP_CONNECTION_CLOSED:
        case ESP_ERR_HTTP_SERVER:
            return true;
        default:
            return false;
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_LOGI(MONITOR_TAG, "NVS initialized successfully");

    ESP_ERROR_CHECK(http_client_init());
    ESP_LOGI(MONITOR_TAG, "HTTP client initialized successfully");

    wifi_init_sta();
    ESP_LOGI(MONITOR_TAG, "WiFi initialized successfully");

    ret = sntp_sync_init();
    if (ret == ESP_ERR_WIFI_PASSWORD) {
        ESP_LOGE(
            MONITOR_TAG,
            "SNTP sync init failed due to WiFi authentication — check credentials. Restarting in %ds",
            MONITOR_AUTH_RESTART_DELAY_MS / 1000
        );
        vTaskDelay(pdMS_TO_TICKS(MONITOR_AUTH_RESTART_DELAY_MS));
        esp_restart();
    } else if (ret != ESP_OK) {
        ESP_LOGE(MONITOR_TAG, "SNTP sync failed (%s). Restarting", esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(MONITOR_RESTART_DELAY_MS));
        esp_restart();
    }
    ESP_LOGI(SNTP_SYNC_TAG, "SNTP initialized successfully");

    i2c_master_bus_handle_t bus_handle;
    i2c_master_dev_handle_t dev_handle;
    i2c_master_init(&bus_handle, &dev_handle);
    ESP_LOGI(MONITOR_TAG, "I2C initialized successfully");

    vTaskDelay(pdMS_TO_TICKS(AHT20_SENSOR_POWERON_DELAY_MS));
    ESP_ERROR_CHECK(aht20_soft_reset(dev_handle));
    ESP_ERROR_CHECK(aht20_init(dev_handle));
    ESP_LOGI(MONITOR_TAG, "AHT20 initialized successfully");

    uint8_t retry_count = 0;
    uint8_t http_failure_count = 0;
    uint8_t http_rejection_count = 0;
    while (1) {
        monitor_reading_t reading;
        ret = monitor_reading_take(dev_handle, &reading);
        if (ret != ESP_OK) {
            retry_count++;
            ESP_LOGW(MONITOR_TAG, "Measurement cycle %d/%d", retry_count, MONITOR_MAX_RETRIES);
            if (retry_count >= MONITOR_MAX_RETRIES) {
                ESP_LOGE(MONITOR_TAG, "Max retry limit reached. Restarting");
                vTaskDelay(pdMS_TO_TICKS(MONITOR_RESTART_DELAY_MS));
                esp_restart();
            }
            continue;
        }
        retry_count = 0;

        ESP_LOGD(MONITOR_TAG, "Timestamp: %lld", (long long)reading.timestamp);
        ESP_LOGD(MONITOR_TAG, "Interval: %u", reading.interval);
        ESP_LOGD(MONITOR_TAG, "Count: %u", reading.count);
        ESP_LOGD(MONITOR_TAG, "Relative Humidity(%) min: %f", reading.humidity.min);
        ESP_LOGD(MONITOR_TAG, "Relative Humidity(%) avg: %f", reading.humidity.avg);
        ESP_LOGD(MONITOR_TAG, "Relative Humidity(%) max: %f", reading.humidity.max);
        ESP_LOGD(MONITOR_TAG, "Temperature(C) min:       %f", reading.temperature.min);
        ESP_LOGD(MONITOR_TAG, "Temperature(C) avg:       %f", reading.temperature.avg);
        ESP_LOGD(MONITOR_TAG, "Temperature(C) max:       %f", reading.temperature.max);

        /**
         * TODO: replace with a queue-based approach to buffer measurements during outages
         * instead of skipping monitor_reading_send() and losing measured data.
         */
        ret = monitor_reading_send(&reading);

        if (ret == ESP_ERR_TIMEOUT) {
            ESP_LOGW(MONITOR_TAG, "WiFi not available, skipping send");
            continue;
        } else if (ret == ESP_ERR_WIFI_PASSWORD) {
            ESP_LOGE(
                MONITOR_TAG,
                "Send measurement failed due to WiFi authentication — check credentials. Restarting in %ds",
                MONITOR_AUTH_RESTART_DELAY_MS / 1000
            );
            vTaskDelay(pdMS_TO_TICKS(MONITOR_AUTH_RESTART_DELAY_MS));
            esp_restart();
        } else if (monitor_reading_send_err_is_transient(ret)) {
            http_failure_count++;
            ESP_LOGW(MONITOR_TAG, "HTTP send failed, reading dropped (%d/%d)", http_failure_count, HTTP_MAX_FAILURES);
            if (http_failure_count >= HTTP_MAX_FAILURES) {
                ESP_LOGE(MONITOR_TAG, "Max consecutive HTTP failures reached. Restarting");
                vTaskDelay(pdMS_TO_TICKS(MONITOR_RESTART_DELAY_MS));
                esp_restart();
            }
            continue;
        } else if (ret == ESP_ERR_HTTP_REJECTED) {
            http_rejection_count++;
            ESP_LOGE(MONITOR_TAG, "HTTP send rejected, reading dropped (%d/%d)", http_rejection_count, HTTP_MAX_REJECTIONS);
            if (http_rejection_count >= HTTP_MAX_REJECTIONS) {
                ESP_LOGE(MONITOR_TAG, "Max consecutive HTTP rejections reached. Restarting");
                vTaskDelay(pdMS_TO_TICKS(MONITOR_RESTART_DELAY_MS));
                esp_restart();
            }
            continue;
        } else if (ret != ESP_OK) {
            ESP_LOGE(MONITOR_TAG, "Send measurement failed (%s). Restarting", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(MONITOR_RESTART_DELAY_MS));
            esp_restart();
        }
        http_failure_count = 0;
        http_rejection_count = 0;
    }
}
