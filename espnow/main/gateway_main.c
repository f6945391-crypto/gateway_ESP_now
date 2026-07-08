/* ====================================================================
 * gateway_main.c — ESP32 Gateway (ESP-NOW RX -> UART bridge)
 *
 * Rol: receptor EXCLUSIVO de ESP-NOW (WiFi STA sin conectarse a ningun AP)
 * que reenvia los paquetes recibidos por UART a la PC host. La PC corre el
 * script Python que publica a MQTT. Asi se evita la contencion de la antena
 * unica del ESP32 (ESP-NOW vs WiFi/MQTT).
 *
 * Basado en INFORME_GATEWAY_RED_ESPNOW_perplexity.md, con correcciones:
 *   - El callback ESP-NOW corre en contexto de tarea WiFi (NO ISR):
 *     se usa xQueueSend, no xQueueSendFromISR.
 *   - Frame UART de LONGITUD VARIABLE: reenvia el payload crudo + su len,
 *     sin asumir sizeof(NodoPacket_t) -> soporta nodos heterogeneos.
 *   - Log legible por node_id: cada nodo reinterpreta los campos del
 *     paquete unificado con su propia semantica (ver log_packet()).
 *   - Canal WiFi fijado explicitamente para que coincida con los nodos.
 *   - Imprime su propia MAC al arrancar (la que va en GATEWAY_MAC de los nodos).
 *
 * Proyecto P3 — Red IoT ESP-NOW + MQTT
 * ==================================================================== */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "driver/uart.h"

#include "gateway_types.h"

static const char *TAG = "GATEWAY";

/* ---- Configuracion ---- */
#define GW_WIFI_CHANNEL    1                 /* DEBE coincidir con el canal de los nodos */
#define GW_UART_PORT       UART_NUM_1        /* UART dedicado a la PC (no choca con la consola) */
#define GW_UART_TX_PIN     17
#define GW_UART_RX_PIN     16
#define GW_UART_BAUD       115200            /* el script Python debe usar el mismo baudrate */
#define GW_QUEUE_LEN       128               /* ~6 KB; absorbe rafagas */

static QueueHandle_t s_rx_queue = NULL;
static volatile uint32_t s_rx_count = 0;
static volatile uint32_t s_dropped  = 0;

/* ====================================================================
 * Callback de recepcion ESP-NOW.
 * IMPORTANTE: corre en el contexto de la tarea WiFi (no ISR) -> xQueueSend.
 * Solo copia y encola; el trabajo pesado va en task_uart_tx.
 * ==================================================================== */
static void espnow_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (!info || len <= 0 || len > ESPNOW_MAX_PAYLOAD) return;

    gw_rx_item_t item;
    memcpy(item.mac, info->src_addr, 6);
    item.rssi = (info->rx_ctrl) ? (int8_t)info->rx_ctrl->rssi : 0;
    item.len  = (uint8_t)len;
    memcpy(item.data, data, len);

    if (xQueueSend(s_rx_queue, &item, 0) != pdTRUE) {
        s_dropped++;   /* cola llena: se descarta (la PC va mas lenta que la radio) */
    }
}

/* ====================================================================
 * Construye el frame UART de longitud variable:
 *   [0xAA][0x55][LEN][payload...][XOR(LEN+payload)]
 * Devuelve el numero de bytes escritos en out.
 * ==================================================================== */
static size_t build_frame(const gw_rx_item_t *it, uint8_t *out)
{
    size_t i = 0;
    out[i++] = GW_FRAME_SYNC0;
    out[i++] = GW_FRAME_SYNC1;
    out[i++] = it->len;
    uint8_t checksum = it->len;             /* XOR sobre (LEN + payload) */
    for (uint8_t k = 0; k < it->len; k++) {
        out[i++] = it->data[k];
        checksum ^= it->data[k];
    }
    out[i++] = checksum;
    return i;
}

/* ====================================================================
 * NODE_ID_* — identificadores de nodo conocidos por la red.
 * Deben coincidir con NODE_ID de cada proyecto de nodo.
 * ==================================================================== */
#define NODE_ID_OXIMETRO   1   /* Nodo 01: SpO2 / frecuencia cardiaca */
#define NODE_ID_AMBIENTAL  2   /* Nodo 02: CO2 / temperatura / humedad / gas */
#define NODE_ID_ACTUADOR   3   /* Nodo 03: rele on/off */

/* ====================================================================
 * Log legible por tipo de nodo. Cada node_id reinterpreta los campos
 * genericos de NodoPacket_t segun su propia semantica (ver comentario
 * en gateway_types.h).
 * ==================================================================== */
static void log_packet(const NodoPacket_t *p, int8_t rssi)
{
    switch (p->node_id) {
    case NODE_ID_OXIMETRO:
        ESP_LOGI(TAG,
            "RX nodo%u [OXIMETRO] | rssi=%ddBm | HR=%ubpm SpO2=%.1f%% | "
            "V=%.2fV I=%.2fmA Pot=%.1fmW | ts=%us latTX=%uus | alert=%u i2cErr=%u",
            p->node_id, rssi, p->co2_ppm, p->pressure_hpa,
            p->bus_voltage_v, p->current_ma, p->power_mw,
            (unsigned)p->timestamp_s, (unsigned)p->tx_latency_us,
            p->alert_flag, p->diag_i2c_errors);
        break;
    case NODE_ID_AMBIENTAL:
        ESP_LOGI(TAG,
            "RX nodo%u [AMBIENTAL] | rssi=%ddBm | CO2=%uppm T=%.1fC H=%.1f%% | "
            "V=%.2fV I=%.2fmA Pot=%.1fmW | Pres=%.1fhPa Gas=%uOhm | "
            "ts=%us latTX=%uus | alert=%u i2cErr=%u",
            p->node_id, rssi, p->co2_ppm, p->temperature_c, p->humidity_rh,
            p->bus_voltage_v, p->current_ma, p->power_mw,
            p->pressure_hpa, (unsigned)p->gas_resistance,
            (unsigned)p->timestamp_s, (unsigned)p->tx_latency_us,
            p->alert_flag, p->diag_i2c_errors);
        break;
    case NODE_ID_ACTUADOR:
        ESP_LOGI(TAG,
            "RX nodo%u [ACTUADOR] | rssi=%ddBm | rele=%s | ts=%us latTX=%uus",
            p->node_id, rssi, p->alert_flag ? "ON" : "OFF",
            (unsigned)p->timestamp_s, (unsigned)p->tx_latency_us);
        break;
    default:
        ESP_LOGW(TAG, "RX nodo%u [DESCONOCIDO] | rssi=%ddBm | dump crudo de 42 bytes reenviado por UART",
            p->node_id, rssi);
        break;
    }
}

/* ====================================================================
 * Tarea de reenvio por UART (consume la cola).
 * Si el paquete tiene el tamanio de NodoPacket_t, inyecta el RSSI real
 * medido por el gateway en el campo rssi_dbm y registra un log legible
 * segun el node_id (ver log_packet()).
 * ==================================================================== */
static void task_uart_tx(void *arg)
{
    gw_rx_item_t it;
    uint8_t frame[3 + ESPNOW_MAX_PAYLOAD + 1];

    for (;;) {
        if (xQueueReceive(s_rx_queue, &it, pdMS_TO_TICKS(1000)) != pdTRUE) {
            continue;
        }
        s_rx_count++;

        if (it.len == sizeof(NodoPacket_t)) {
            NodoPacket_t *p = (NodoPacket_t *)it.data;
            p->rssi_dbm = it.rssi;   /* RSSI real del enlace, medido en el gateway */
            log_packet(p, it.rssi);
        } else {
            ESP_LOGW(TAG, "RX %u bytes (formato desconocido, no-NodoPacket_t) de %02X:%02X:%02X:%02X:%02X:%02X rssi=%d",
                it.len, it.mac[0], it.mac[1], it.mac[2], it.mac[3], it.mac[4], it.mac[5], it.rssi);
        }

        size_t n = build_frame(&it, frame);
        uart_write_bytes(GW_UART_PORT, (const char *)frame, n);
    }
}

/* ====================================================================
 * Tarea de housekeeping: heartbeat y estadisticas cada 10 s.
 * ==================================================================== */
static void task_housekeeping(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        UBaseType_t waiting = uxQueueMessagesWaiting(s_rx_queue);
        ESP_LOGI(TAG, "[hk] recibidos=%u descartados=%u cola=%u/%d",
                 (unsigned)s_rx_count, (unsigned)s_dropped,
                 (unsigned)waiting, GW_QUEUE_LEN);
    }
}

/* ---- Init WiFi en modo STA, sin conectarse a ningun AP ---- */
static void wifi_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* Canal fijo: los nodos deben enviar en este mismo canal */
    ESP_ERROR_CHECK(esp_wifi_set_channel(GW_WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));
}

/* ---- Init UART dedicado a la PC ---- */
static void uart_init(void)
{
    uart_config_t cfg = {
        .baud_rate  = GW_UART_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(GW_UART_PORT, 4096, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(GW_UART_PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(GW_UART_PORT, GW_UART_TX_PIN, GW_UART_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
}

void app_main(void)
{
    ESP_LOGI(TAG, "================================================");
    ESP_LOGI(TAG, "  ESP32 GATEWAY — ESP-NOW RX -> UART bridge     ");
    ESP_LOGI(TAG, "  Proyecto P3 — Red IoT ESP-NOW + MQTT          ");
    ESP_LOGI(TAG, "================================================");

    /* 1. NVS (requerido por el stack WiFi) */
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    /* 2. WiFi STA + canal fijo */
    wifi_init();

    /* 3. Imprime la MAC del gateway: este valor va en GATEWAY_MAC de los nodos */
    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    ESP_LOGW(TAG, ">>> MAC del Gateway (poner en GATEWAY_MAC de cada nodo):");
    ESP_LOGW(TAG, ">>> { 0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X }",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_LOGW(TAG, ">>> Canal ESP-NOW: %d (los nodos deben usar el mismo)", GW_WIFI_CHANNEL);

    /* 4. Cola RX -> UART */
    s_rx_queue = xQueueCreate(GW_QUEUE_LEN, sizeof(gw_rx_item_t));
    configASSERT(s_rx_queue != NULL);

    /* 5. UART hacia la PC */
    uart_init();

    /* 6. ESP-NOW: init + callback de recepcion */
    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_register_recv_cb(espnow_recv_cb));

    /* 7. Tareas */
    xTaskCreatePinnedToCore(task_uart_tx,      "uart_tx", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(task_housekeeping, "hk",      3072, NULL, 1, NULL, 0);

    ESP_LOGI(TAG, "Gateway en operacion — esperando paquetes ESP-NOW...");
}
