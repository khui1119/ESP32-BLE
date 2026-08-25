#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_att.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "led_strip.h"
#include "led_strip_rmt.h"
#include "mbedtls/aes.h"
#include "nimble/hci_common.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"

#define BIT_SCAN_FOUND      BIT0
#define BIT_CONNECTED       BIT1
#define BIT_SERVICE_DONE    BIT2
#define BIT_CHR_DONE        BIT3
#define BIT_DSC_DONE        BIT4
#define BIT_WRITE_DONE      BIT5
#define BIT_NOTIFY_RX       BIT6
#define BIT_DISCONNECTED    BIT7
#define BIT_HOST_READY      BIT8
#define BIT_MTU_DONE        BIT9
#define BIT_SCAN_COMPLETE   BIT10
#define BIT_STOP_REQUESTED  BIT11

#define COMPANY_ID 0x0FAA
#define RX_BUFFER_SIZE 512
#define COMMAND_LINE_SIZE 1024
#define STATUS_LED_GPIO 48
#define FIRMWARE_VERSION "ESP32_BLE_1.0.9"
#define DEFAULT_TX_POWER_DBM 9

static const char *TAG = "ble_perf";
static EventGroupHandle_t g_events;
static SemaphoreHandle_t g_output_mutex;
static volatile bool g_stop_requested;
static volatile bool g_test_running;
static volatile bool g_connected;
static char g_session_id[40];
static char g_target[33];
static uint8_t g_auth_key[16];
static uint32_t g_scan_timeout_ms = 10000;
static uint32_t g_stage_timeout_ms = 10000;
static ble_addr_t g_peer_addr;
static uint16_t g_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static int g_last_status;
static int g_disconnect_reason;
static bool g_expected_disconnect;
static int8_t g_last_scan_rssi;
static uint16_t g_service_start;
static uint16_t g_service_end;
static uint16_t g_write_handle;
static uint16_t g_notify_handle;
static uint16_t g_cccd_handle;
static uint8_t g_write_properties;
static uint8_t g_notify_properties;
static uint8_t g_rx_buffer[RX_BUFFER_SIZE];
static size_t g_rx_length;
static led_strip_handle_t g_status_led;

static void status_led_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (g_status_led == NULL) return;
    led_strip_set_pixel(g_status_led, 0, r, g, b);
    led_strip_refresh(g_status_led);
}

static void status_led_init(void)
{
    led_strip_config_t strip_config = {
        .strip_gpio_num = STATUS_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags.invert_out = false,
    };
    led_strip_rmt_config_t rmt_config = {
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &g_status_led));
    status_led_set(0, 0, 0);
}

static const ble_uuid128_t g_service_uuid = BLE_UUID128_INIT(
    0xA6, 0xBC, 0xE5, 0x9A, 0xA4, 0xE5, 0x86, 0xB1,
    0xE8, 0xB7, 0x85, 0xE9, 0x00, 0x00, 0x01, 0x00);
static const ble_uuid128_t g_char1_uuid = BLE_UUID128_INIT(
    0xA6, 0xBC, 0xE5, 0x9A, 0xA4, 0xE5, 0x86, 0xB1,
    0xE8, 0xB7, 0x85, 0xE9, 0x01, 0x00, 0x01, 0x00);
static const ble_uuid128_t g_char2_uuid = BLE_UUID128_INIT(
    0xA6, 0xBC, 0xE5, 0x9A, 0xA4, 0xE5, 0x86, 0xB1,
    0xE8, 0xB7, 0x85, 0xE9, 0x02, 0x00, 0x01, 0x00);

typedef enum {
    TEST_TIMING,
    TEST_STABILITY,
    TEST_CYCLE,
    TEST_STRESS,
    TEST_PARAMETER_SWEEP,
} test_type_t;

typedef struct {
    test_type_t type;
    uint32_t samples;
    uint32_t duration_seconds;
    uint32_t query_interval_ms;
    uint32_t rssi_interval_ms;
    uint32_t business_min_interval_ms;
    uint32_t business_max_interval_ms;
    bool business_traffic_enabled;
    bool auto_reconnect;
    uint32_t cycles;
    uint32_t cooldown_ms;
    uint32_t retries;
    uint32_t preferred_mtu;
    uint32_t connection_interval_ms;
    int8_t requested_tx_power_dbm;
    int8_t tx_power_dbm;
} test_command_t;

typedef struct {
    double scan_ms;
    double connect_ms;
    double service_ms;
    double notify_ms;
    double auth_ms;
    double total_ms;
} timing_metrics_t;

static test_command_t g_command;

static bool apply_tx_power(int8_t dbm)
{
    struct ble_hci_vs_set_tx_pwr_cp cmd = { .tx_power = dbm };
    struct ble_hci_vs_set_tx_pwr_rp rsp = { 0 };
    int rc = ble_hs_hci_send_vs_cmd(BLE_HCI_OCF_VS_SET_TX_PWR,
                                     &cmd, sizeof(cmd), &rsp, sizeof(rsp));
    if (rc != 0) {
        ESP_LOGE(TAG, "设置发射功率失败: requested=%d dBm, rc=%d", dbm, rc);
        return false;
    }
    ESP_LOGI(TAG, "设置发射功率成功: requested=%d dBm, actual=%d dBm", dbm, rsp.tx_power);
    return true;
}

static void apply_connection_tx_power(void)
{
    if (!g_connected) return;
    apply_tx_power(g_command.tx_power_dbm);
}

static void emit_json(cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    if (text != NULL) {
        if (g_output_mutex != NULL) {
            xSemaphoreTake(g_output_mutex, portMAX_DELAY);
        }
        printf("%s\n", text);
        fflush(stdout);
        if (g_output_mutex != NULL) {
            xSemaphoreGive(g_output_mutex);
        }
        cJSON_free(text);
    }
    cJSON_Delete(root);
}

static void console_input_init(void)
{
    /* Without an explicit UART driver the ESP-IDF console VFS cannot deliver
       stdin on this target: fgets() hits EOF immediately and the command
       task would exit, leaving every command unanswered.  Installing the
       driver and routing the console VFS through it makes fgets() work; the
       driver's RX ring buffer also keeps back-to-back command bytes (e.g.
       stop + led flushed in one write) until fgets() asks for them. */
    setvbuf(stdin, NULL, _IONBF, 0);
    if (!uart_is_driver_installed(UART_NUM_0)) {
        ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0));
    }
    uart_vfs_dev_use_driver(UART_NUM_0);
    uart_vfs_dev_port_set_rx_line_endings(UART_NUM_0, ESP_LINE_ENDINGS_LF);
}

static cJSON *event_root(const char *type)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", type);
    if (g_session_id[0] != '\0') {
        cJSON_AddStringToObject(root, "id", g_session_id);
    }
    return root;
}

static void emit_progress(const char *stage, const char *message)
{
    cJSON *root = event_root("progress");
    cJSON_AddStringToObject(root, "stage", stage);
    cJSON_AddStringToObject(root, "message", message);
    emit_json(root);
}

static void emit_error(const char *message, int code)
{
    status_led_set(255, 0, 0);
    cJSON *root = event_root("error");
    cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "code", code);
    emit_json(root);
}

static void emit_disconnect(int reason)
{
    if (g_expected_disconnect || !g_test_running) return;
    cJSON *root = event_root("disconnect");
    cJSON_AddNumberToObject(root, "reason", reason);
    cJSON_AddStringToObject(root, "category", reason == BLE_ERR_REM_USER_CONN_TERM ? "local" : "remote-or-link");
    emit_json(root);
}

static void emit_query_result(uint32_t sequence, const char *operation, size_t request_bytes, int rc, double rtt_ms, int64_t elapsed_us)
{
    cJSON *root = event_root("query-result");
    cJSON_AddNumberToObject(root, "sequence", sequence);
    cJSON_AddStringToObject(root, "operation", operation);
    cJSON_AddNumberToObject(root, "rttMs", rtt_ms);
    cJSON_AddNumberToObject(root, "elapsedMs", elapsed_us / 1000.0);
    cJSON_AddBoolToObject(root, "success", rc == 0);
    cJSON_AddNumberToObject(root, "requestBytes", request_bytes);
    cJSON_AddNumberToObject(root, "responseBytes", rc == 0 ? g_rx_length : 0);
    if (rc != 0) cJSON_AddNumberToObject(root, "errorCode", rc);
    emit_json(root);
}

/* Reject a new run while another test owns the board.  The error must carry
   the *incoming* session id: the host filters events by session id, so tagging
   the rejection with the currently running (old) id leaves the new host
   session stuck in "starting" until its watchdog fires.  The running test
   keeps the status LED blue, so this variant does not touch the LED. */
static void emit_busy_error(const char *incoming_id)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "error");
    if (incoming_id != NULL && incoming_id[0] != '\0') {
        cJSON_AddStringToObject(root, "id", incoming_id);
    } else if (g_session_id[0] != '\0') {
        cJSON_AddStringToObject(root, "id", g_session_id);
    }
    cJSON_AddStringToObject(root, "message", "已有蓝牙性能测试正在运行");
    cJSON_AddNumberToObject(root, "code", -3);
    emit_json(root);
}

static void emit_hello(void)
{
    cJSON *root = event_root("hello");
    cJSON_AddStringToObject(root, "firmware", "esp32-ble-performance");
    cJSON_AddStringToObject(root, "version", FIRMWARE_VERSION);
    cJSON_AddStringToObject(root, "transport", "right-usb-uart0");
    cJSON_AddNumberToObject(root, "defaultTxPowerDbm", DEFAULT_TX_POWER_DBM);
    emit_json(root);
}

static cJSON *metrics_json(const timing_metrics_t *metrics)
{
    cJSON *json = cJSON_CreateObject();
    cJSON_AddNumberToObject(json, "scanMs", metrics->scan_ms);
    cJSON_AddNumberToObject(json, "connectMs", metrics->connect_ms);
    cJSON_AddNumberToObject(json, "serviceMs", metrics->service_ms);
    cJSON_AddNumberToObject(json, "notifyMs", metrics->notify_ms);
    cJSON_AddNumberToObject(json, "authMs", metrics->auth_ms);
    cJSON_AddNumberToObject(json, "totalMs", metrics->total_ms);
    return json;
}

static void emit_metric_sample(uint32_t sample, const timing_metrics_t *metrics)
{
    cJSON *root = event_root("sample");
    cJSON_AddNumberToObject(root, "sample", sample);
    cJSON_AddNumberToObject(root, "scanRssi", g_last_scan_rssi);
    cJSON_AddNumberToObject(root, "txPowerDbm", g_command.tx_power_dbm);
    cJSON_AddItemToObject(root, "metrics", metrics_json(metrics));
    emit_json(root);
}

static uint8_t bcc(const uint8_t *data, size_t length)
{
    uint8_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        value ^= data[i];
    }
    return value;
}

static bool valid_response(const uint8_t *frame, size_t length, uint8_t expected_command)
{
    if (length < 7 || frame[0] != 0x55 || frame[1] != 0xAA || frame[2] != expected_command) {
        return false;
    }
    uint16_t data_length = (uint16_t)frame[4] | ((uint16_t)frame[5] << 8);
    return length == (size_t)(7 + data_length) && frame[3] == 0 && bcc(frame, length - 1) == frame[length - 1];
}

static size_t expected_response_length(void)
{
    if (g_rx_length < 6 || g_rx_buffer[0] != 0x55 || g_rx_buffer[1] != 0xAA) {
        return 0;
    }
    return (size_t)7 + g_rx_buffer[4] + ((size_t)g_rx_buffer[5] << 8);
}

static bool uuid_is_smartlock_char(const ble_uuid_t *uuid)
{
    return ble_uuid_cmp(uuid, &g_char1_uuid.u) == 0 || ble_uuid_cmp(uuid, &g_char2_uuid.u) == 0;
}

static bool advertisement_matches(const struct ble_gap_disc_desc *disc)
{
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data) != 0) {
        return false;
    }
    size_t target_len = strlen(g_target);
    if (fields.mfg_data != NULL && fields.mfg_data_len >= 10) {
        uint16_t company = (uint16_t)fields.mfg_data[0] | ((uint16_t)fields.mfg_data[1] << 8);
        if (company == COMPANY_ID && target_len == 6 && memcmp(&fields.mfg_data[4], g_target, 6) == 0) {
            return true;
        }
    }
    return fields.name != NULL && fields.name_len == target_len && memcmp(fields.name, g_target, target_len) == 0;
}

static int service_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                           const struct ble_gatt_svc *service, void *arg)
{
    if (error->status == 0 && service != NULL) {
        g_service_start = service->start_handle;
        g_service_end = service->end_handle;
        return 0;
    }
    g_last_status = error->status == BLE_HS_EDONE ? 0 : error->status;
    xEventGroupSetBits(g_events, BIT_SERVICE_DONE);
    return 0;
}

static int chr_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg)
{
    if (error->status == 0 && chr != NULL && uuid_is_smartlock_char(&chr->uuid.u)) {
        uint8_t properties = chr->properties;
        if (g_write_handle == 0 && (properties & (BLE_GATT_CHR_PROP_WRITE | BLE_GATT_CHR_PROP_WRITE_NO_RSP))) {
            g_write_handle = chr->val_handle;
            g_write_properties = properties;
        }
        if (g_notify_handle == 0 && (properties & (BLE_GATT_CHR_PROP_NOTIFY | BLE_GATT_CHR_PROP_INDICATE))) {
            g_notify_handle = chr->val_handle;
            g_notify_properties = properties;
        }
        return 0;
    }
    if (error->status != 0) {
        g_last_status = error->status == BLE_HS_EDONE ? 0 : error->status;
        xEventGroupSetBits(g_events, BIT_CHR_DONE);
    }
    return 0;
}

static int dsc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    if (error->status == 0 && dsc != NULL && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16) {
        g_cccd_handle = dsc->handle;
        return 0;
    }
    if (error->status != 0) {
        g_last_status = error->status == BLE_HS_EDONE ? 0 : error->status;
        xEventGroupSetBits(g_events, BIT_DSC_DONE);
    }
    return 0;
}

static int write_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                    struct ble_gatt_attr *attr, void *arg)
{
    g_last_status = error->status;
    xEventGroupSetBits(g_events, BIT_WRITE_DONE);
    return 0;
}

static int mtu_cb(uint16_t conn_handle, const struct ble_gatt_error *error, uint16_t mtu, void *arg)
{
    g_last_status = error->status;
    xEventGroupSetBits(g_events, BIT_MTU_DONE);
    return 0;
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        if (!g_stop_requested && advertisement_matches(&event->disc)) {
            g_peer_addr = event->disc.addr;
            g_last_scan_rssi = event->disc.rssi;
            ble_gap_disc_cancel();
            xEventGroupSetBits(g_events, BIT_SCAN_FOUND);
        }
        return 0;
    case BLE_GAP_EVENT_DISC_COMPLETE:
        xEventGroupSetBits(g_events, BIT_SCAN_COMPLETE);
        return 0;
    case BLE_GAP_EVENT_CONNECT:
        g_last_status = event->connect.status;
        if (event->connect.status == 0) {
            g_conn_handle = event->connect.conn_handle;
            g_connected = true;
            apply_connection_tx_power();
        }
        xEventGroupSetBits(g_events, BIT_CONNECTED);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        g_disconnect_reason = event->disconnect.reason;
        emit_disconnect(g_disconnect_reason);
        g_connected = false;
        g_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        xEventGroupSetBits(g_events, BIT_DISCONNECTED);
        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint16_t packet_len = OS_MBUF_PKTLEN(event->notify_rx.om);
        size_t available = RX_BUFFER_SIZE - g_rx_length;
        size_t copy_len = packet_len < available ? packet_len : available;
        if (copy_len > 0) {
            os_mbuf_copydata(event->notify_rx.om, 0, copy_len, g_rx_buffer + g_rx_length);
            g_rx_length += copy_len;
            size_t expected = expected_response_length();
            if (expected > 0 && g_rx_length >= expected) {
                xEventGroupSetBits(g_events, BIT_NOTIFY_RX);
            }
        }
        return 0;
    }
    case BLE_GAP_EVENT_MTU:
        xEventGroupSetBits(g_events, BIT_MTU_DONE);
        return 0;
    default:
        return 0;
    }
}

static bool wait_for_bit(EventBits_t wanted, uint32_t timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(g_events, wanted | BIT_DISCONNECTED | BIT_STOP_REQUESTED, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(timeout_ms));
    if (bits & BIT_STOP_REQUESTED) {
        return false;
    }
    if (bits & BIT_DISCONNECTED) {
        xEventGroupClearBits(g_events, BIT_DISCONNECTED);
        return false;
    }
    if (!(bits & wanted) || g_stop_requested) {
        return false;
    }
    xEventGroupClearBits(g_events, wanted);
    return true;
}

static void interruptible_delay_ms(uint32_t ms)
{
    const uint32_t slice_ms = 50;
    while (ms > 0 && !g_stop_requested) {
        uint32_t delay = ms > slice_ms ? slice_ms : ms;
        vTaskDelay(pdMS_TO_TICKS(delay));
        ms -= delay;
    }
}

static void interruptible_progress_delay_ms(uint32_t ms, const char *stage, const char *message)
{
    const uint32_t heartbeat_ms = 5000;
    while (ms > 0 && !g_stop_requested) {
        uint32_t delay = ms > heartbeat_ms ? heartbeat_ms : ms;
        interruptible_delay_ms(delay);
        ms -= delay;
        if (ms > 0 && !g_stop_requested) emit_progress(stage, message);
    }
}

static int write_frame(const uint8_t *frame, size_t length)
{
    xEventGroupClearBits(g_events, BIT_WRITE_DONE | BIT_NOTIFY_RX);
    g_rx_length = 0;
    g_last_status = 0;
    int rc;
    uint16_t mtu = ble_att_mtu(g_conn_handle);
    if (length > (size_t)(mtu > 3 ? mtu - 3 : 20)) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(frame, (uint16_t)length);
        if (om == NULL) {
            return BLE_HS_ENOMEM;
        }
        rc = ble_gattc_write_long(g_conn_handle, g_write_handle, 0, om, write_cb, NULL);
    } else if (g_write_properties & BLE_GATT_CHR_PROP_WRITE) {
        rc = ble_gattc_write_flat(g_conn_handle, g_write_handle, frame, length, write_cb, NULL);
    } else {
        rc = ble_gattc_write_no_rsp_flat(g_conn_handle, g_write_handle, frame, length);
        if (rc == 0) {
            xEventGroupSetBits(g_events, BIT_WRITE_DONE);
        }
    }
    if (rc != 0 || !wait_for_bit(BIT_WRITE_DONE, g_stage_timeout_ms) || g_last_status != 0) {
        return rc != 0 ? rc : (g_last_status != 0 ? g_last_status : BLE_HS_ETIMEOUT);
    }
    if (!wait_for_bit(BIT_NOTIFY_RX, g_stage_timeout_ms)) {
        return BLE_HS_ETIMEOUT;
    }
    return 0;
}

static int subscribe_notify(void)
{
    uint8_t cccd[2] = {0};
    cccd[0] = (g_notify_properties & BLE_GATT_CHR_PROP_NOTIFY) ? 1 : 2;
    xEventGroupClearBits(g_events, BIT_WRITE_DONE);
    g_last_status = 0;
    int rc = ble_gattc_write_flat(g_conn_handle, g_cccd_handle, cccd, sizeof(cccd), write_cb, NULL);
    if (rc != 0 || !wait_for_bit(BIT_WRITE_DONE, g_stage_timeout_ms)) {
        return rc != 0 ? rc : BLE_HS_ETIMEOUT;
    }
    return g_last_status;
}

static int authenticate(void)
{
    uint8_t random_request[] = {0x55, 0xAA, 0x07, 0x00, 0x00, 0xF8};
    int rc = write_frame(random_request, sizeof(random_request));
    if (rc != 0 || !valid_response(g_rx_buffer, g_rx_length, 0x07) || g_rx_buffer[4] != 16 || g_rx_buffer[5] != 0) {
        return rc != 0 ? rc : BLE_HS_EBADDATA;
    }
    uint8_t encrypted[16];
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    rc = mbedtls_aes_setkey_enc(&aes, g_auth_key, 128);
    if (rc == 0) {
        rc = mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, g_rx_buffer + 6, encrypted);
    }
    mbedtls_aes_free(&aes);
    if (rc != 0) {
        return rc;
    }
    uint8_t auth_request[23] = {0x55, 0xAA, 0x08, 0x11, 0x00, 0x00};
    memcpy(auth_request + 6, encrypted, 16);
    auth_request[22] = bcc(auth_request, 22);
    rc = write_frame(auth_request, sizeof(auth_request));
    if (rc != 0 || !valid_response(g_rx_buffer, g_rx_length, 0x08)) {
        return rc != 0 ? rc : BLE_HS_EBADDATA;
    }
    return 0;
}

/* config.queryAllSettings：内层 0x07 配置查询，TLV 依次查询 SN、锁声音、
   自动开锁、自动落锁、键盘、设备时间、时区、广播间隔、告警开关、开门超时。
   只读，压测用它代替单一项门状态查询。 */
static int query_all_configs(double *rtt_ms)
{
    static const uint8_t tags[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x14, 0x15};
    uint8_t inner[24];
    inner[0] = 0x07;
    inner[1] = 2 * sizeof(tags);
    inner[2] = 0x00;
    for (size_t i = 0; i < sizeof(tags); ++i) {
        inner[3 + i * 2] = tags[i];
        inner[4 + i * 2] = 0x00;
    }
    inner[23] = bcc(inner, 23);
    uint8_t outer[33] = {0x55, 0xAA, 0x0F, (uint8_t)(3 + sizeof(inner)), 0x00, 0x00, 0x00, 0x30};
    memcpy(outer + 8, inner, sizeof(inner));
    outer[32] = bcc(outer, 32);
    int64_t started = esp_timer_get_time();
    int rc = write_frame(outer, sizeof(outer));
    *rtt_ms = (esp_timer_get_time() - started) / 1000.0;
    if (rc != 0 || !valid_response(g_rx_buffer, g_rx_length, 0x0F)) {
        return rc != 0 ? rc : BLE_HS_EBADDATA;
    }
    return 0;
}

static int query_device_information(double *rtt_ms)
{
    static const uint8_t inner[] = {0x01, 0x10, 0x00, 0x01, 0x00, 0x02, 0x00, 0x05, 0x00, 0x06, 0x00, 0x07, 0x00, 0x08, 0x00, 0x0B, 0x00, 0x0D, 0x00, 0x00};
    uint8_t wrapped[sizeof(inner)]; memcpy(wrapped, inner, sizeof(inner)); wrapped[sizeof(wrapped) - 1] = bcc(wrapped, sizeof(wrapped) - 1);
    uint8_t outer[8 + sizeof(wrapped) + 1] = {0x55, 0xAA, 0x0F, (uint8_t)(3 + sizeof(wrapped)), 0x00, 0x00, 0x00, 0x30};
    memcpy(outer + 8, wrapped, sizeof(wrapped)); outer[sizeof(outer) - 1] = bcc(outer, sizeof(outer) - 1);
    int64_t started = esp_timer_get_time(); int rc = write_frame(outer, sizeof(outer)); *rtt_ms = (esp_timer_get_time() - started) / 1000.0;
    return (rc == 0 && valid_response(g_rx_buffer, g_rx_length, 0x0F)) ? 0 : (rc != 0 ? rc : BLE_HS_EBADDATA);
}

static int whitelist_request(uint8_t command, const uint8_t *data, size_t data_length, double *rtt_ms)
{
    uint8_t inner[64] = {command, (uint8_t)data_length, 0x00};
    memcpy(inner + 3, data, data_length); size_t inner_length = 3 + data_length; inner[inner_length] = bcc(inner, inner_length); ++inner_length;
    uint8_t outer[8 + 64 + 1] = {0x55, 0xAA, 0x0F, (uint8_t)(3 + inner_length), 0x00, 0x00, 0x00, 0x30};
    memcpy(outer + 8, inner, inner_length); size_t outer_length = 8 + inner_length; outer[outer_length] = bcc(outer, outer_length); ++outer_length;
    int64_t started = esp_timer_get_time(); int rc = write_frame(outer, outer_length); *rtt_ms = (esp_timer_get_time() - started) / 1000.0;
    return (rc == 0 && valid_response(g_rx_buffer, g_rx_length, 0x0F)) ? 0 : (rc != 0 ? rc : BLE_HS_EBADDATA);
}

/* 与 PC 端 BLE 会话相同的 15 秒心跳帧：外层 0x0F 透传内层空载 0xFF。
   设备会以 0x0F 透传回复内层 0xFF，作为链路存活依据。 */
static int heartbeat(double *rtt_ms)
{
    uint8_t outer[13] = {0x55, 0xAA, 0x0F, 0x07, 0x00, 0x00, 0x00, 0x30, 0xFF, 0x00, 0x00, 0xFF, 0x00};
    outer[12] = bcc(outer, 12);
    int64_t started = esp_timer_get_time();
    int rc = write_frame(outer, sizeof(outer));
    *rtt_ms = (esp_timer_get_time() - started) / 1000.0;
    if (rc != 0 || !valid_response(g_rx_buffer, g_rx_length, 0x0F)) {
        return rc != 0 ? rc : BLE_HS_EBADDATA;
    }
    return 0;
}

/* Verified control presets control.unlock/lock (inner 0x06, TLV 0x01=0x01/0x02). */
static int actuator_control(uint8_t action, double *rtt_ms)
{
    uint8_t inner[7] = {0x06, 0x03, 0x00, 0x01, 0x01, action, 0x00};
    inner[6] = bcc(inner, 6);
    uint8_t outer[16] = {0x55, 0xAA, 0x0F, 0x0A, 0x00, 0x00, 0x00, 0x30};
    memcpy(outer + 8, inner, sizeof(inner));
    outer[15] = bcc(outer, 15);
    int64_t started = esp_timer_get_time();
    int rc = write_frame(outer, sizeof(outer));
    *rtt_ms = (esp_timer_get_time() - started) / 1000.0;
    return (rc == 0 && valid_response(g_rx_buffer, g_rx_length, 0x0F)) ? 0 : (rc != 0 ? rc : BLE_HS_EBADDATA);
}

static void emit_actuator_result(uint32_t sequence, const char *action, int rc, double rtt_ms)
{
    cJSON *event = event_root("actuator-result");
    cJSON_AddNumberToObject(event, "sequence", sequence);
    cJSON_AddStringToObject(event, "action", action);
    cJSON_AddBoolToObject(event, "success", rc == 0);
    cJSON_AddNumberToObject(event, "rttMs", rtt_ms);
    emit_json(event);
}

static void disconnect_peer(void)
{
    if (g_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    xEventGroupClearBits(g_events, BIT_DISCONNECTED);
    g_expected_disconnect = true;
    ble_gap_terminate(g_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    /* Poll in small slices so a user-issued stop can interrupt the wait
       instead of blocking the whole stage_timeout_ms. */
    uint32_t waited_ms = 0;
    while (waited_ms < g_stage_timeout_ms) {
        EventBits_t bits = xEventGroupWaitBits(g_events, BIT_DISCONNECTED | BIT_STOP_REQUESTED, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(200));
        if (bits & (BIT_DISCONNECTED | BIT_STOP_REQUESTED)) {
            break;
        }
        waited_ms += 200;
    }
    g_connected = false;
    g_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    g_expected_disconnect = false;
    /* Give the controller and the peer a short window to fully settle before
       the next scan/connect; this prevents EALREADY/ETIMEOUT in cycle/timing
       tests that start a new connection immediately after disconnect. */
    vTaskDelay(pdMS_TO_TICKS(150));
}

static int connect_and_prepare(timing_metrics_t *metrics)
{
    memset(metrics, 0, sizeof(*metrics));
    g_service_start = g_service_end = 0;
    g_write_handle = g_notify_handle = g_cccd_handle = 0;
    g_write_properties = g_notify_properties = 0;
    xEventGroupClearBits(g_events, BIT_SCAN_FOUND | BIT_SCAN_COMPLETE | BIT_CONNECTED | BIT_SERVICE_DONE |
                                  BIT_CHR_DONE | BIT_DSC_DONE | BIT_DISCONNECTED | BIT_MTU_DONE | BIT_STOP_REQUESTED);
    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        return rc;
    }

    emit_progress("scan", "开始扫描目标锁");
    int64_t total_started = esp_timer_get_time();
    int64_t stage_started = total_started;
    struct ble_gap_disc_params params = {0};
    params.passive = 0;
    params.filter_duplicates = 0;
    rc = ble_gap_disc(own_addr_type, g_scan_timeout_ms, &params, gap_event_cb, NULL);
    if (rc != 0) {
        return rc;
    }
    /* Wait in 2 s slices and emit a keepalive progress between slices.  A
       re-advertising lock can legitimately take most of scanTimeoutMs (this
       is the common second-cycle case); the host progress watchdog must only
       fire when the firmware is truly silent, not while a scan is running. */
    uint32_t scan_budget_ms = g_scan_timeout_ms + 500;
    uint32_t scan_waited_ms = 0;
    while (!wait_for_bit(BIT_SCAN_FOUND, 2000)) {
        if (g_stop_requested) {
            ble_gap_disc_cancel();
            return BLE_HS_EAPP;
        }
        scan_waited_ms += 2000;
        if (scan_waited_ms >= scan_budget_ms) {
            ble_gap_disc_cancel();
            return BLE_HS_ETIMEOUT;
        }
        emit_progress("scan", "扫描中，尚未匹配到目标锁");
    }
    metrics->scan_ms = (esp_timer_get_time() - stage_started) / 1000.0;

    /* The discovery callback already cancelled scanning when it matched the
       target.  Cancel again defensively to ensure the controller has fully
       stopped before we start a connection; this is especially important for
       cycle/timing tests where a new scan/connect follows immediately after a
       disconnect.  DISC_COMPLETE only fires on natural scan timeout, never
       after a cancel, so do not wait for it here. */
    ble_gap_disc_cancel();
    vTaskDelay(pdMS_TO_TICKS(50));

    if (g_command.preferred_mtu >= 23 && g_command.preferred_mtu <= 512) {
        ble_att_set_preferred_mtu((uint16_t)g_command.preferred_mtu);
    }
    emit_progress("connect", "已发现目标，发起连接");
    stage_started = esp_timer_get_time();
    rc = ble_gap_connect(own_addr_type, &g_peer_addr, g_stage_timeout_ms, NULL, gap_event_cb, NULL);
    if (rc != 0 || !wait_for_bit(BIT_CONNECTED, g_stage_timeout_ms + 500) || g_last_status != 0) {
        return rc != 0 ? rc : (g_last_status != 0 ? g_last_status : BLE_HS_ETIMEOUT);
    }
    metrics->connect_ms = (esp_timer_get_time() - stage_started) / 1000.0;
    if (g_command.connection_interval_ms >= 20 && g_command.connection_interval_ms <= 200) {
        struct ble_gap_upd_params update = {0};
        uint16_t interval = (uint16_t)((g_command.connection_interval_ms * 1000U) / 1250U);
        update.itvl_min = interval;
        update.itvl_max = interval;
        update.latency = 0;
        update.supervision_timeout = 400;
        ble_gap_update_params(g_conn_handle, &update);
    }
    ble_gattc_exchange_mtu(g_conn_handle, mtu_cb, NULL);
    xEventGroupWaitBits(g_events, BIT_MTU_DONE, pdTRUE, pdFALSE, pdMS_TO_TICKS(1500));

    emit_progress("service", "发现SmartLock服务与特征");
    stage_started = esp_timer_get_time();
    g_last_status = 0;
    rc = ble_gattc_disc_svc_by_uuid(g_conn_handle, &g_service_uuid.u, service_disc_cb, NULL);
    if (rc != 0 || !wait_for_bit(BIT_SERVICE_DONE, g_stage_timeout_ms) || g_last_status != 0 || g_service_start == 0) {
        return rc != 0 ? rc : BLE_HS_ENOENT;
    }
    rc = ble_gattc_disc_all_chrs(g_conn_handle, g_service_start, g_service_end, chr_disc_cb, NULL);
    if (rc != 0 || !wait_for_bit(BIT_CHR_DONE, g_stage_timeout_ms) || g_last_status != 0 || g_write_handle == 0 || g_notify_handle == 0) {
        return rc != 0 ? rc : BLE_HS_ENOENT;
    }
    rc = ble_gattc_disc_all_dscs(g_conn_handle, g_notify_handle, g_service_end, dsc_disc_cb, NULL);
    if (rc != 0 || !wait_for_bit(BIT_DSC_DONE, g_stage_timeout_ms) || g_last_status != 0 || g_cccd_handle == 0) {
        return rc != 0 ? rc : BLE_HS_ENOENT;
    }
    metrics->service_ms = (esp_timer_get_time() - stage_started) / 1000.0;

    emit_progress("notify", "订阅Notify/Indicate");
    stage_started = esp_timer_get_time();
    rc = subscribe_notify();
    if (rc != 0) {
        return rc;
    }
    metrics->notify_ms = (esp_timer_get_time() - stage_started) / 1000.0;

    emit_progress("auth", "执行随机数认证");
    stage_started = esp_timer_get_time();
    rc = authenticate();
    if (rc != 0) {
        return rc;
    }
    metrics->auth_ms = (esp_timer_get_time() - stage_started) / 1000.0;

    metrics->total_ms = (esp_timer_get_time() - total_started) / 1000.0;
    return 0;
}

static void add_metrics(timing_metrics_t *sum, const timing_metrics_t *value)
{
    sum->scan_ms += value->scan_ms;
    sum->connect_ms += value->connect_ms;
    sum->service_ms += value->service_ms;
    sum->notify_ms += value->notify_ms;
    sum->auth_ms += value->auth_ms;
    sum->total_ms += value->total_ms;
}

static void divide_metrics(timing_metrics_t *value, uint32_t divisor)
{
    if (divisor == 0) return;
    value->scan_ms /= divisor;
    value->connect_ms /= divisor;
    value->service_ms /= divisor;
    value->notify_ms /= divisor;
    value->auth_ms /= divisor;
    value->total_ms /= divisor;
}

static void emit_result(cJSON *summary, const char *status)
{
    if (strcmp(status, "completed") == 0) status_led_set(0, 255, 0);
    else if (strcmp(status, "failed") == 0 || strcmp(status, "stopped") == 0) status_led_set(255, 0, 0);
    cJSON *root = event_root("result");
    cJSON_AddStringToObject(root, "status", status);
    cJSON_AddItemToObject(root, "summary", summary);
    emit_json(root);
}

typedef struct {
    uint32_t samples;
    int32_t sum;
    int8_t min;
    int8_t max;
} rssi_stats_t;

static void rssi_stats_add(rssi_stats_t *stats, int8_t rssi)
{
    if (stats->samples == 0) {
        stats->min = rssi;
        stats->max = rssi;
    } else {
        if (rssi < stats->min) stats->min = rssi;
        if (rssi > stats->max) stats->max = rssi;
    }
    ++stats->samples;
    stats->sum += rssi;
}

static void rssi_stats_add_scan(rssi_stats_t *stats)
{
    /* Advertising RSSI is captured for every successful target scan and is
       available even when the connection is disconnected immediately after
       a timing/cycle sample. */
    rssi_stats_add(stats, g_last_scan_rssi);
}

static void rssi_stats_add_connection(rssi_stats_t *stats)
{
    if (!g_connected) return;
    int8_t rssi;
    if (ble_gap_conn_rssi(g_conn_handle, &rssi) == 0) {
        rssi_stats_add(stats, rssi);
        cJSON *event = event_root("rssi");
        cJSON_AddNumberToObject(event, "value", rssi);
        emit_json(event);
    }
}

static void rssi_stats_to_json(cJSON *summary, const rssi_stats_t *stats)
{
    cJSON_AddNumberToObject(summary, "rssiSamples", stats->samples);
    if (stats->samples == 0) return;
    cJSON_AddNumberToObject(summary, "rssiSum", stats->sum);
    cJSON_AddNumberToObject(summary, "rssiMin", stats->min);
    cJSON_AddNumberToObject(summary, "rssiAverage", (double)stats->sum / stats->samples);
    cJSON_AddNumberToObject(summary, "rssiMax", stats->max);
}

static void rssi_stats_merge(rssi_stats_t *target, const rssi_stats_t *source)
{
    if (source->samples == 0) return;
    if (target->samples == 0) {
        target->min = source->min;
        target->max = source->max;
    } else {
        if (source->min < target->min) target->min = source->min;
        if (source->max > target->max) target->max = source->max;
    }
    target->samples += source->samples;
    target->sum += source->sum;
}

static void run_timing(void)
{
    /* 先执行一次不计入结果的预热连接，清空前一次遗留的扫描/连接/服务数据，
       避免第一笔样本被缓存、重连或控制器状态影响。 */
    emit_progress("warmup", "执行预热连接，数据不计入结果");
    timing_metrics_t warmup;
    int rc = connect_and_prepare(&warmup);
    disconnect_peer();
    if (rc != 0) {
        emit_error("预热连接失败，终止连接时长测试", rc);
        cJSON *summary = cJSON_CreateObject();
        cJSON_AddNumberToObject(summary, "warmupError", rc);
        emit_result(summary, "failed");
        return;
    }
    emit_progress("warmup", "预热完成，开始正式计时采样");

    timing_metrics_t sum = {0};
    uint32_t succeeded = 0;
    uint32_t failed = 0;
    uint32_t consecutive_failed = 0;
    rssi_stats_t rssi_stats = {0};
    for (uint32_t i = 1; i <= g_command.samples && !g_stop_requested; ++i) {
        timing_metrics_t metrics;
        int rc = connect_and_prepare(&metrics);
        if (rc == 0) {
            ++succeeded;
            consecutive_failed = 0;
            add_metrics(&sum, &metrics);
            emit_metric_sample(i, &metrics);
            rssi_stats_add_scan(&rssi_stats);
            rssi_stats_add_connection(&rssi_stats);
        } else {
            ++failed;
            ++consecutive_failed;
            emit_error("连接计时样本失败", rc);
            if (consecutive_failed >= 5) {
                emit_error("连续 5 次样本失败，自动终止测试", rc);
                break;
            }
        }
        disconnect_peer();
        if (i < g_command.samples) interruptible_delay_ms(500);
    }
    divide_metrics(&sum, succeeded);
    cJSON *summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "requested", g_command.samples);
    cJSON_AddNumberToObject(summary, "succeeded", succeeded);
    cJSON_AddNumberToObject(summary, "failed", failed);
    cJSON_AddItemToObject(summary, "metrics", metrics_json(&sum));
    rssi_stats_to_json(summary, &rssi_stats);
    emit_result(summary, g_stop_requested ? "stopped" : (succeeded > 0 ? "completed" : "failed"));
}

static bool reconnect_if_needed(uint32_t *reconnects)
{
    if (g_connected) return true;
    if (!g_command.auto_reconnect || g_stop_requested) return false;
    timing_metrics_t metrics;
    int rc = connect_and_prepare(&metrics);
    if (rc == 0) {
        ++(*reconnects);
        return true;
    }
    return false;
}

static void run_stability(void)
{
    timing_metrics_t initial;
    int rc = connect_and_prepare(&initial);
    if (rc != 0) {
        emit_error("稳定性测试初始连接失败", rc);
        cJSON *summary = cJSON_CreateObject();
        cJSON_AddNumberToObject(summary, "connectError", rc);
        emit_result(summary, "failed");
        disconnect_peer();
        return;
    }
    emit_metric_sample(1, &initial);
    uint32_t query_ok = 0;
    uint32_t query_failed = 0;
    uint32_t business_ok[3] = {0};
    uint32_t business_failed[3] = {0};
    double business_rtt_sum[3] = {0};
    double business_rtt_max[3] = {0};
    uint32_t business_sequence = 0;
    uint32_t config_queries_since_actuator = 2;
    uint32_t reconnects = 0;
    uint32_t disconnects = 0;
    uint32_t rssi_samples = 0;
    int32_t rssi_sum = 0;
    int8_t rssi_min = 127;
    int8_t rssi_max = -127;
    int64_t started = esp_timer_get_time();
    int64_t next_query = started + (int64_t)g_command.query_interval_ms * 1000;
    int64_t next_rssi = started;
    uint32_t business_span = g_command.business_max_interval_ms - g_command.business_min_interval_ms;
    int64_t next_business = started + (int64_t)(g_command.business_min_interval_ms + (business_span ? esp_random() % (business_span + 1) : 0)) * 1000;
    int64_t deadline = started + (int64_t)g_command.duration_seconds * 1000000;
    int64_t next_progress = started + 5000000;
    while (!g_stop_requested && esp_timer_get_time() < deadline) {
        if (!g_connected) {
            ++disconnects;
            if (!reconnect_if_needed(&reconnects)) break;
            next_query = esp_timer_get_time() + (int64_t)g_command.query_interval_ms * 1000;
            next_business = esp_timer_get_time() + (int64_t)g_command.business_min_interval_ms * 1000;
        }
        int64_t now = esp_timer_get_time();
        if (now >= next_query) {
            double rtt;
            /* 保活动作使用与页面 BLE 会话一致的心跳帧，而不是门状态查询。 */
            if (heartbeat(&rtt) == 0) ++query_ok; else ++query_failed;
            next_query = now + (int64_t)g_command.query_interval_ms * 1000;
        }
        if (g_command.business_traffic_enabled && now >= next_business && g_connected) {
            uint32_t operation_index = esp_random() % 3;
            /* Never execute mechanical actions back-to-back. Require two
             * configuration queries between unlock/lock operations. */
            if (operation_index > 0 && config_queries_since_actuator < 2) operation_index = 0;
            double rtt = 0;
            int operation_rc;
            const char *operation;
            if (operation_index == 0) {
                operation = "all-config";
                operation_rc = query_all_configs(&rtt);
            } else if (operation_index == 1) {
                operation = "unlock";
                operation_rc = actuator_control(0x01, &rtt);
            } else {
                operation = "lock";
                operation_rc = actuator_control(0x02, &rtt);
            }
            ++business_sequence;
            if (operation_rc == 0) {
                ++business_ok[operation_index];
                business_rtt_sum[operation_index] += rtt;
                if (rtt > business_rtt_max[operation_index]) business_rtt_max[operation_index] = rtt;
            } else {
                ++business_failed[operation_index];
            }
            if (operation_index == 0) {
                if (config_queries_since_actuator < 2) ++config_queries_since_actuator;
            } else {
                config_queries_since_actuator = 0;
            }
            cJSON *event = event_root("stability-business");
            cJSON_AddNumberToObject(event, "sequence", business_sequence);
            cJSON_AddStringToObject(event, "operation", operation);
            cJSON_AddBoolToObject(event, "success", operation_rc == 0);
            cJSON_AddNumberToObject(event, "rttMs", rtt);
            cJSON_AddNumberToObject(event, "code", operation_rc);
            emit_json(event);
            if (operation_index > 0) emit_actuator_result(business_sequence, operation, operation_rc, rtt);
            business_span = g_command.business_max_interval_ms - g_command.business_min_interval_ms;
            next_business = esp_timer_get_time() + (int64_t)(g_command.business_min_interval_ms + (business_span ? esp_random() % (business_span + 1) : 0)) * 1000;
        }
        if (now >= next_rssi && g_connected) {
            int8_t rssi;
            if (ble_gap_conn_rssi(g_conn_handle, &rssi) == 0) {
                ++rssi_samples;
                rssi_sum += rssi;
                if (rssi < rssi_min) rssi_min = rssi;
                if (rssi > rssi_max) rssi_max = rssi;
                cJSON *event = event_root("rssi");
                cJSON_AddNumberToObject(event, "value", rssi);
                emit_json(event);
            }
            next_rssi = now + (int64_t)g_command.rssi_interval_ms * 1000;
        }
        if (now >= next_progress) {
            emit_progress("stability", "长连接稳定性测试运行中");
            next_progress = now + 5000000;
        }
        interruptible_delay_ms(20);
    }
    disconnect_peer();
    cJSON *summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "querySucceeded", query_ok);
    cJSON_AddNumberToObject(summary, "queryFailed", query_failed);
    cJSON_AddNumberToObject(summary, "failureRate", (query_ok + query_failed) ? (100.0 * query_failed / (query_ok + query_failed)) : 100.0);
    cJSON_AddNumberToObject(summary, "disconnects", disconnects);
    cJSON_AddNumberToObject(summary, "reconnects", reconnects);
    static const char *business_names[] = {"config", "unlock", "lock"};
    cJSON *business = cJSON_AddObjectToObject(summary, "business");
    for (size_t i = 0; i < 3; ++i) {
        cJSON *item = cJSON_AddObjectToObject(business, business_names[i]);
        cJSON_AddNumberToObject(item, "succeeded", business_ok[i]);
        cJSON_AddNumberToObject(item, "failed", business_failed[i]);
        cJSON_AddNumberToObject(item, "averageRttMs", business_ok[i] ? business_rtt_sum[i] / business_ok[i] : 0);
        cJSON_AddNumberToObject(item, "maxRttMs", business_rtt_max[i]);
    }
    cJSON_AddNumberToObject(summary, "rssiSamples", rssi_samples);
    if (rssi_samples > 0) {
        cJSON_AddNumberToObject(summary, "rssiSum", rssi_sum);
        cJSON_AddNumberToObject(summary, "rssiMin", rssi_min);
        cJSON_AddNumberToObject(summary, "rssiAverage", (double)rssi_sum / rssi_samples);
        cJSON_AddNumberToObject(summary, "rssiMax", rssi_max);
    }
    emit_result(summary, g_stop_requested ? "stopped" : "completed");
}

static void run_cycle(void)
{
    uint32_t succeeded = 0;
    uint32_t failed = 0;
    uint32_t consecutive_failed = 0;
    timing_metrics_t sum = {0};
    rssi_stats_t rssi_stats = {0};
    for (uint32_t cycle = 1; cycle <= g_command.cycles && !g_stop_requested; ++cycle) {
        char cycle_msg[64];
        snprintf(cycle_msg, sizeof(cycle_msg), "开始第 %" PRIu32 " 轮循环连接测试", cycle);
        emit_progress("cycle", cycle_msg);
        int rc = -1;
        timing_metrics_t metrics = {0};
        for (uint32_t attempt = 0; attempt <= g_command.retries && !g_stop_requested; ++attempt) {
            rc = connect_and_prepare(&metrics);
            if (rc == 0) break;
            disconnect_peer();
        }
        if (rc == 0) {
            ++succeeded;
            consecutive_failed = 0;
            add_metrics(&sum, &metrics);
            emit_metric_sample(cycle, &metrics);
            rssi_stats_add_scan(&rssi_stats);
            rssi_stats_add_connection(&rssi_stats);
        } else {
            ++failed;
            ++consecutive_failed;
            emit_error("循环连接失败", rc);
            if (consecutive_failed >= 5) {
                emit_error("连续 5 轮连接失败，自动终止测试", rc);
                break;
            }
        }
        disconnect_peer();
        if (g_command.cooldown_ms > 0) {
            interruptible_progress_delay_ms(
                g_command.cooldown_ms,
                "cycle-cooldown",
                "循环连接冷却等待中"
            );
        }
    }
    divide_metrics(&sum, succeeded);
    cJSON *summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "requested", g_command.cycles);
    cJSON_AddNumberToObject(summary, "succeeded", succeeded);
    cJSON_AddNumberToObject(summary, "failed", failed);
    cJSON_AddItemToObject(summary, "averageMetrics", metrics_json(&sum));
    rssi_stats_to_json(summary, &rssi_stats);
    emit_result(summary, g_stop_requested ? "stopped" : (succeeded > 0 ? "completed" : "failed"));
}

static void run_stress(bool sweep_group, uint32_t group_number, rssi_stats_t *sweep_rssi_stats)
{
    timing_metrics_t initial;
    int rc = connect_and_prepare(&initial);
    if (rc != 0) {
        emit_error("蓝牙压测初始连接失败", rc);
        cJSON *summary = cJSON_CreateObject();
        cJSON_AddNumberToObject(summary, "connectError", rc);
        emit_result(summary, "failed");
        disconnect_peer();
        return;
    }
    emit_metric_sample(1, &initial);
    uint32_t succeeded = 0;
    uint32_t failed = 0;
    uint32_t sequence = 0;
    uint32_t disconnects = 0;
    uint32_t reconnects = 0;
    uint32_t reconnect_failures = 0;
    uint32_t consecutive_reconnect_failures = 0;
    uint32_t max_consecutive_reconnect_failures = 0;
    double rtt_sum = 0;
    double rtt_max = 0;
    rssi_stats_t rssi_stats = {0};
    rssi_stats_add_scan(&rssi_stats);
    rssi_stats_add_connection(&rssi_stats);
    int64_t deadline = esp_timer_get_time() + (int64_t)g_command.duration_seconds * 1000000;
    int64_t next_rssi = esp_timer_get_time();
    int64_t started = esp_timer_get_time();
    while (!g_stop_requested && esp_timer_get_time() < deadline) {
        if (!g_connected) {
            ++disconnects;
            if (!g_command.auto_reconnect) break;
            int64_t reconnect_started = esp_timer_get_time();
            timing_metrics_t reconnect_metrics;
            int reconnect_rc = connect_and_prepare(&reconnect_metrics);
            cJSON *event = event_root("reconnect");
            cJSON_AddNumberToObject(event, "elapsedMs", (esp_timer_get_time() - reconnect_started) / 1000.0);
            cJSON_AddBoolToObject(event, "success", reconnect_rc == 0);
            if (reconnect_rc == 0) {
                ++reconnects;
                consecutive_reconnect_failures = 0;
            } else {
                ++reconnect_failures;
                ++consecutive_reconnect_failures;
                if (consecutive_reconnect_failures > max_consecutive_reconnect_failures) max_consecutive_reconnect_failures = consecutive_reconnect_failures;
            }
            cJSON_AddNumberToObject(event, "consecutiveFailures", consecutive_reconnect_failures);
            cJSON_AddNumberToObject(event, "code", reconnect_rc);
            emit_json(event);
            if (reconnect_rc != 0) break;
        }
        double rtt; const char *operation; size_t request_bytes; uint8_t action = 0;
        static const uint8_t whitelist_add[] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x06,0x38,0x37,0x39,0x35,0x33,0x31,0x06,0x53,0x74,0x72,0x65,0x73,0x73};
        static const uint8_t whitelist_delete[] = {0x00,0x06,0x38,0x37,0x39,0x35,0x33,0x31};
        static const uint8_t whitelist_query[] = {0x00,0x00,0xFF,0x00};
        switch (sequence % 8) {
        case 0: operation = "all-config"; request_bytes = 33; rc = query_all_configs(&rtt); break;
        case 1: operation = "device-info"; request_bytes = 29; rc = query_device_information(&rtt); break;
        case 2: operation = "whitelist-add"; request_bytes = 58; rc = whitelist_request(0x10, whitelist_add, sizeof(whitelist_add), &rtt); break;
        case 3: operation = "whitelist-query"; request_bytes = 14; rc = whitelist_request(0x13, whitelist_query, sizeof(whitelist_query), &rtt); break;
        case 4: operation = "unlock"; request_bytes = 16; action = 0x01; rc = actuator_control(action, &rtt); break;
        case 5: operation = "device-info"; request_bytes = 29; rc = query_device_information(&rtt); break;
        case 6: operation = "whitelist-delete"; request_bytes = 18; rc = whitelist_request(0x11, whitelist_delete, sizeof(whitelist_delete), &rtt); break;
        default: operation = "lock"; request_bytes = 16; action = 0x02; rc = actuator_control(action, &rtt); break;
        }
        ++sequence;
        if (rc == 0) { ++succeeded; rtt_sum += rtt; if (rtt > rtt_max) rtt_max = rtt; } else ++failed;
        emit_query_result(sequence, operation, request_bytes, rc, rtt, esp_timer_get_time() - started);
        if (action) emit_actuator_result(sequence, action == 0x01 ? "unlock" : "lock", rc, rtt);
        int64_t now = esp_timer_get_time();
        if (now >= next_rssi && g_connected) {
            rssi_stats_add_connection(&rssi_stats);
            next_rssi = now + (int64_t)g_command.rssi_interval_ms * 1000;
        }
        /* write_frame waits for complete Notify.  No extra delay: response-limited continuous pressure. */
    }
    bool connection_lost = !g_connected && !g_stop_requested;
    uint16_t actual_mtu = g_connected ? ble_att_mtu(g_conn_handle) : 0;
    uint32_t actual_connection_interval_ms = 0;
    if (g_connected) {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(g_conn_handle, &desc) == 0) {
            actual_connection_interval_ms = (uint32_t)desc.conn_itvl * 1250U / 1000U;
        }
    }
    disconnect_peer();
    cJSON *summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "querySucceeded", succeeded);
    cJSON_AddNumberToObject(summary, "queryFailed", failed);
    cJSON_AddNumberToObject(summary, "lossPercent", (succeeded + failed) ? (100.0 * failed / (succeeded + failed)) : 0);
    cJSON_AddNumberToObject(summary, "averageRttMs", succeeded ? rtt_sum / succeeded : 0);
    cJSON_AddNumberToObject(summary, "maxRttMs", rtt_max);
    cJSON_AddStringToObject(summary, "rateMode", "notify-response-limited");
    cJSON_AddBoolToObject(summary, "connectionLost", connection_lost);
    cJSON_AddNumberToObject(summary, "disconnects", disconnects);
    cJSON_AddNumberToObject(summary, "reconnects", reconnects);
    cJSON_AddNumberToObject(summary, "reconnectFailures", reconnect_failures);
    cJSON_AddNumberToObject(summary, "maxConsecutiveReconnectFailures", max_consecutive_reconnect_failures);
    rssi_stats_to_json(summary, &rssi_stats);
    if (sweep_rssi_stats != NULL) rssi_stats_merge(sweep_rssi_stats, &rssi_stats);
    if (sweep_group) {
        cJSON *event = event_root("sweep-result");
        cJSON_AddNumberToObject(event, "group", group_number);
        cJSON_AddNumberToObject(event, "requestedMtu", g_command.preferred_mtu);
        cJSON_AddNumberToObject(event, "requestedConnectionIntervalMs", g_command.connection_interval_ms);
        cJSON_AddNumberToObject(event, "actualMtu", actual_mtu);
        cJSON_AddNumberToObject(event, "actualConnectionIntervalMs", actual_connection_interval_ms);
        cJSON_AddItemToObject(event, "summary", summary);
        emit_json(event);
    } else {
        emit_result(summary, g_stop_requested ? "stopped" : (connection_lost ? "failed" : "completed"));
    }
}

static void run_parameter_sweep(void)
{
    static const uint16_t mtus[] = {23, 64, 128, 256, 512};
    static const uint16_t intervals[] = {20, 50, 100, 200};
    uint32_t group = 0;
    rssi_stats_t rssi_stats = {0};
    for (size_t mtu = 0; mtu < sizeof(mtus) / sizeof(mtus[0]) && !g_stop_requested; ++mtu) {
        for (size_t interval = 0; interval < sizeof(intervals) / sizeof(intervals[0]) && !g_stop_requested; ++interval) {
            ++group;
            g_command.preferred_mtu = mtus[mtu];
            g_command.connection_interval_ms = intervals[interval];
            char message[96];
            snprintf(message, sizeof(message), "参数组 %" PRIu32 "/20：MTU %u，连接间隔 %u ms", group, mtus[mtu], intervals[interval]);
            emit_progress("parameter-sweep", message);
            run_stress(true, group, &rssi_stats);
            disconnect_peer();
        }
    }
    cJSON *summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "groupsRequested", 20);
    cJSON_AddNumberToObject(summary, "groupsCompleted", group);
    rssi_stats_to_json(summary, &rssi_stats);
    emit_result(summary, g_stop_requested ? "stopped" : "completed");
}

static void test_task(void *arg)
{
    switch (g_command.type) {
    case TEST_TIMING: run_timing(); break;
    case TEST_STABILITY: run_stability(); break;
    case TEST_CYCLE: run_cycle(); break;
    case TEST_STRESS: run_stress(false, 0, NULL); break;
    case TEST_PARAMETER_SWEEP: run_parameter_sweep(); break;
    }
    disconnect_peer();
    memset(g_auth_key, 0, sizeof(g_auth_key));
    g_test_running = false;
    g_stop_requested = false;
    vTaskDelete(NULL);
}

static void console_task(void *arg);

static bool parse_hex_key(const char *text, uint8_t output[16]);
static uint32_t json_u32(cJSON *root, const char *name, uint32_t fallback);
static bool parse_run_command(cJSON *root);

/* Read one JSON command from UART0.  Frame-sync on '{' so ROM boot-log noise
   and floating-RX garbage are silently skipped instead of triggering JSON
   parse errors.  A frame ends at the matching '}'.  Back-to-back commands in
   one UART chunk are preserved because leftover bytes stay in the buffer. */
static bool uart_read_command(char *line, size_t capacity)
{
    static char buffer[COMMAND_LINE_SIZE];
    static size_t length;
    static bool in_frame;
    uint8_t chunk[128];
    while (true) {
        size_t i = 0;
        while (i < length) {
            char ch = buffer[i];
            if (!in_frame) {
                if (ch == '{') {
                    /* Found frame start; shift it to buffer[0] and begin. */
                    memmove(buffer, buffer + i, length - i);
                    length -= i;
                    in_frame = true;
                    i = 0;
                    continue;
                }
                ++i;  /* discard noise byte */
                continue;
            }
            if (ch == '}') {
                if (i + 1 >= capacity) {
                    length = 0;
                    in_frame = false;
                    emit_error("串口命令超出长度", -6);
                    break;
                }
                memcpy(line, buffer, i + 1);
                line[i + 1] = '\0';
                memmove(buffer, buffer + i + 1, length - i - 1);
                length -= i + 1;
                in_frame = false;
                return true;
            }
            ++i;
        }
        /* Reached end of buffered data without finding a frame boundary. */
        if (!in_frame) {
            length = 0;  /* all noise, discard */
        }
        if (length >= sizeof(buffer)) {
            length = 0;
            in_frame = false;
            emit_error("串口命令超出长度", -6);
        }
        int count = uart_read_bytes(UART_NUM_0, chunk, sizeof(chunk), pdMS_TO_TICKS(100));
        if (count <= 0) continue;
        size_t room = sizeof(buffer) - length;
        size_t copy = (size_t)count < room ? (size_t)count : room;
        memcpy(buffer + length, chunk, copy);
        length += copy;
    }
}

static void console_task(void *arg)
{
    char line[COMMAND_LINE_SIZE];
    while (uart_read_command(line, sizeof(line))) {
        cJSON *root = cJSON_Parse(line);
        if (root == NULL) {
            emit_error("串口命令不是有效JSON", -1);
            continue;
        }
        cJSON *command = cJSON_GetObjectItemCaseSensitive(root, "command");
        if (cJSON_IsString(command) && strcmp(command->valuestring, "hello") == 0) {
            emit_hello();
            cJSON_Delete(root);
            continue;
        }
        if (cJSON_IsString(command) && strcmp(command->valuestring, "stop") == 0) {
            g_stop_requested = true;
            xEventGroupSetBits(g_events, BIT_STOP_REQUESTED);
            /* Only show red when an actual test is interrupted.  The host also
               sends stop before a new run to quiesce leftovers; that must not
               flash red on an idle board. */
            if (g_test_running) status_led_set(255, 0, 0);
            ble_gap_disc_cancel();
            if (g_conn_handle != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(g_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            cJSON *ack = event_root("ack");
            cJSON_AddStringToObject(ack, "command", "stop");
            emit_json(ack);
            cJSON_Delete(root);
            continue;
        }
        if (cJSON_IsString(command) && strcmp(command->valuestring, "led") == 0) {
            cJSON *color = cJSON_GetObjectItemCaseSensitive(root, "color");
            if (cJSON_IsString(color) && strcmp(color->valuestring, "yellow") == 0) status_led_set(255, 180, 0);
            else if (cJSON_IsString(color) && strcmp(color->valuestring, "green") == 0) status_led_set(0, 255, 0);
            else if (cJSON_IsString(color) && strcmp(color->valuestring, "red") == 0) status_led_set(255, 0, 0);
            else if (cJSON_IsString(color) && strcmp(color->valuestring, "blue") == 0) status_led_set(0, 0, 255);
            else if (cJSON_IsString(color) && strcmp(color->valuestring, "off") == 0) status_led_set(0, 0, 0);
            else {
                emit_error("LED颜色不支持", -7);
                cJSON_Delete(root);
                continue;
            }
            cJSON *ack = event_root("led");
            cJSON_AddStringToObject(ack, "color", color->valuestring);
            cJSON_AddStringToObject(ack, "status", "ok");
            emit_json(ack);
            cJSON_Delete(root);
            continue;
        }
        if (!cJSON_IsString(command) || strcmp(command->valuestring, "run") != 0) {
            emit_error("不支持的串口命令", -2);
            cJSON_Delete(root);
            continue;
        }
        if (g_test_running) {
            cJSON *incoming_id = cJSON_GetObjectItemCaseSensitive(root, "id");
            emit_busy_error(cJSON_IsString(incoming_id) ? incoming_id->valuestring : NULL);
            cJSON_Delete(root);
            continue;
        }
        if (!parse_run_command(root)) {
            emit_error("run命令参数错误", -4);
            cJSON_Delete(root);
            continue;
        }
        cJSON_Delete(root);
        g_stop_requested = false;
        g_test_running = true;
        status_led_set(0, 0, 255);
        if (xTaskCreate(test_task, "ble_test", 12288, NULL, 5, NULL) != pdPASS) {
            g_test_running = false;
            emit_error("创建测试任务失败", -5);
        }
    }
    vTaskDelete(NULL);
}

static bool parse_hex_key(const char *text, uint8_t output[16])
{
    if (text == NULL || strlen(text) != 32) return false;
    for (int i = 0; i < 16; ++i) {
        char byte_text[3] = {text[i * 2], text[i * 2 + 1], '\0'};
        char *end = NULL;
        long value = strtol(byte_text, &end, 16);
        if (end == NULL || *end != '\0' || value < 0 || value > 255) return false;
        output[i] = (uint8_t)value;
    }
    return true;
}

static uint32_t json_u32(cJSON *root, const char *name, uint32_t fallback)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, name);
    return cJSON_IsNumber(item) && item->valuedouble >= 0 ? (uint32_t)item->valuedouble : fallback;
}

static bool parse_run_command(cJSON *root)
{
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "testType");
    cJSON *target = cJSON_GetObjectItemCaseSensitive(root, "target");
    cJSON *key = cJSON_GetObjectItemCaseSensitive(root, "authKeyHex");
    if (!cJSON_IsString(id) || !cJSON_IsString(type) || !cJSON_IsString(target) || !cJSON_IsString(key)) return false;
    if (strlen(id->valuestring) >= sizeof(g_session_id) || strlen(target->valuestring) >= sizeof(g_target)) return false;
    if (!parse_hex_key(key->valuestring, g_auth_key)) return false;
    strncpy(g_session_id, id->valuestring, sizeof(g_session_id) - 1);
    strncpy(g_target, target->valuestring, sizeof(g_target) - 1);
    g_scan_timeout_ms = json_u32(root, "scanTimeoutMs", 10000);
    g_stage_timeout_ms = json_u32(root, "stageTimeoutMs", 10000);
    memset(&g_command, 0, sizeof(g_command));
    if (strcmp(type->valuestring, "timing") == 0) g_command.type = TEST_TIMING;
    else if (strcmp(type->valuestring, "stability") == 0) g_command.type = TEST_STABILITY;
    else if (strcmp(type->valuestring, "cycle") == 0) g_command.type = TEST_CYCLE;
    else if (strcmp(type->valuestring, "stress") == 0) g_command.type = TEST_STRESS;
    else if (strcmp(type->valuestring, "parameterSweep") == 0) g_command.type = TEST_PARAMETER_SWEEP;
    else return false;
    g_command.samples = json_u32(root, "samples", 1);
    g_command.duration_seconds = json_u32(root, "durationSeconds", 3600);
    g_command.query_interval_ms = json_u32(root, "queryIntervalMs", 5000);
    g_command.rssi_interval_ms = json_u32(root, "rssiIntervalMs", 5000);
    g_command.business_min_interval_ms = json_u32(root, "businessMinIntervalMs", 1800000);
    g_command.business_max_interval_ms = json_u32(root, "businessMaxIntervalMs", 5400000);
    if (g_command.business_min_interval_ms < 60000 || g_command.business_max_interval_ms < g_command.business_min_interval_ms) return false;
    cJSON *business_enabled = cJSON_GetObjectItemCaseSensitive(root, "businessTrafficEnabled");
    g_command.business_traffic_enabled = !cJSON_IsFalse(business_enabled);
    cJSON *auto_reconnect = cJSON_GetObjectItemCaseSensitive(root, "autoReconnect");
    g_command.auto_reconnect = !cJSON_IsFalse(auto_reconnect);
    g_command.cycles = json_u32(root, "cycles", 100);
    g_command.cooldown_ms = json_u32(root, "cooldownMs", 1000);
    g_command.retries = json_u32(root, "retries", 0);
    g_command.preferred_mtu = json_u32(root, "mtu", 0);
    g_command.connection_interval_ms = json_u32(root, "connectionIntervalMs", 0);
    cJSON *tx_power = cJSON_GetObjectItemCaseSensitive(root, "txPowerDbm");
    g_command.requested_tx_power_dbm = cJSON_IsNumber(tx_power) ? (int8_t)tx_power->valueint : DEFAULT_TX_POWER_DBM;
    if (g_command.requested_tx_power_dbm < -24) g_command.requested_tx_power_dbm = -24;
    if (g_command.requested_tx_power_dbm > 20) g_command.requested_tx_power_dbm = 20;
    g_command.tx_power_dbm = g_command.requested_tx_power_dbm;
    return true;
}

static void host_reset_cb(int reason)
{
    ESP_LOGE(TAG, "NimBLE reset: %d", reason);
}

static void host_sync_cb(void)
{
    if (ble_hs_util_ensure_addr(0) == 0) {
        apply_tx_power(g_command.tx_power_dbm);
        xEventGroupSetBits(g_events, BIT_HOST_READY);
        emit_hello();
    }
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void app_main(void)
{
    esp_err_t rc = nvs_flash_init();
    if (rc == ESP_ERR_NVS_NO_FREE_PAGES || rc == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        rc = nvs_flash_init();
    }
    ESP_ERROR_CHECK(rc);
    status_led_init();
    g_events = xEventGroupCreate();
    g_output_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(g_output_mutex != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(nimble_port_init());
    g_command.tx_power_dbm = DEFAULT_TX_POWER_DBM;
    ble_hs_cfg.reset_cb = host_reset_cb;
    ble_hs_cfg.sync_cb = host_sync_cb;
    ble_svc_gap_device_name_set("ESP32-BLE-Performance");
    nimble_port_freertos_init(host_task);
    xEventGroupWaitBits(g_events, BIT_HOST_READY, pdFALSE, pdFALSE, portMAX_DELAY);
    console_input_init();
    xTaskCreate(console_task, "console", 6144, NULL, 5, NULL);
}
