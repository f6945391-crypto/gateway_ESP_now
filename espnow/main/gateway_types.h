/* ====================================================================
 * gateway_types.h — Tipos compartidos del ESP32 Gateway
 *
 * Gateway dedicado: recibe ESP-NOW de los nodos y reenvia por UART a la PC.
 * Proyecto P3 — Red IoT ESP-NOW + MQTT
 * ==================================================================== */
#pragma once

#include <stdint.h>

/* ====================================================================
 * Nodo2Packet_t — ESPEJO EXACTO de la estructura del Nodo 02.
 * Debe coincidir byte a byte (orden, tipos y __attribute__((packed)))
 * con components/nodo2_common/nodo2_types.h del proyecto del nodo.
 * Tamanio = 42 bytes.
 * ==================================================================== */
typedef struct {
    uint8_t  node_id;          /* 2 para el Nodo 02                 */
    uint16_t co2_ppm;          /* SCD41                            */
    float    temperature_c;    /* SCD41 / BME680                   */
    float    humidity_rh;      /* SCD41 / BME680                   */
    float    bus_voltage_v;    /* INA219 [V]                       */
    float    current_ma;       /* INA219 [mA]                      */
    float    power_mw;         /* INA219 [mW]                      */
    int8_t   rssi_dbm;         /* el gateway lo sobreescribe con el RSSI medido */
    uint32_t timestamp_s;      /* epoch                            */
    uint32_t tx_latency_us;    /* latencia TX [us]                 */
    uint8_t  alert_flag;       /* 0=OK 1=WARN 2=CRIT 3=ERR         */
    uint8_t  diag_i2c_errors;  /* contador de errores I2C          */
    float    pressure_hpa;     /* BME680 [hPa]                     */
    uint32_t gas_resistance;   /* BME680 [Ohm]                     */
} __attribute__((packed)) Nodo2Packet_t;

/* Limite de payload de ESP-NOW */
#define ESPNOW_MAX_PAYLOAD   250

/* ====================================================================
 * Item de la cola RX -> UART. Se guarda el payload CRUDO + metadatos,
 * sin asumir un tamanio fijo: asi el gateway reenvia paquetes de
 * cualquier nodo (Nodo 01/03 podrian tener otra estructura/longitud).
 * ==================================================================== */
typedef struct {
    uint8_t  mac[6];                    /* MAC de origen (nodo)      */
    int8_t   rssi;                      /* RSSI medido en el gateway */
    uint8_t  len;                       /* longitud del payload      */
    uint8_t  data[ESPNOW_MAX_PAYLOAD];  /* payload tal cual llego    */
} gw_rx_item_t;

/* ====================================================================
 * Frame UART hacia la PC (longitud variable):
 *   [0xAA][0x55][LEN][payload...LEN bytes...][XOR]
 *   XOR = checksum sobre (LEN + payload)
 * El parser de la PC sincroniza con 0xAA 0x55 y valida el XOR.
 * ==================================================================== */
#define GW_FRAME_SYNC0   0xAA
#define GW_FRAME_SYNC1   0x55
