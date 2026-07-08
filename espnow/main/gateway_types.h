/* ====================================================================
 * gateway_types.h — Tipos compartidos del ESP32 Gateway
 *
 * Gateway dedicado: recibe ESP-NOW de los nodos y reenvia por UART a la PC.
 * Proyecto P3 — Red IoT ESP-NOW + MQTT
 * ==================================================================== */
#pragma once

#include <stdint.h>

/* ====================================================================
 * NodoPacket_t — ESPEJO EXACTO del paquete unificado que usan TODOS los
 * nodos (Nodo 01 OXIMETRO, Nodo 02 AMBIENTAL, Nodo 03 ACTUADOR).
 * Debe coincidir byte a byte (orden, tipos y __attribute__((packed)))
 * con components/nodo3_common/include/nodo3_types.h del proyecto del
 * Nodo 01 (mismo layout copiado en los demas nodos).
 * Tamanio = 42 bytes. El campo node_id identifica el origen y determina
 * como se reinterpretan semanticamente los demas campos (ver
 * log_packet() en gateway_main.c):
 *
 *   Nodo 1 (OXIMETRO, node_id=1):
 *     co2_ppm       -> frecuencia cardiaca (bpm)
 *     pressure_hpa  -> saturacion SpO2 (%)
 *     temperature_c, humidity_rh, gas_resistance -> sin uso (0)
 *
 *   Nodo 2 (AMBIENTAL, node_id=2):
 *     co2_ppm, temperature_c, humidity_rh, pressure_hpa, gas_resistance
 *     -> lectura directa de SCD41/BME680
 *
 *   Nodo 3 (ACTUADOR, node_id=3):
 *     alert_flag -> estado del actuador (0=OFF, 1=ON)
 *     demas campos -> sin uso (0)
 * ==================================================================== */
typedef struct {
    uint8_t  node_id;          /* 1/2/3 segun el nodo origen        */
    uint16_t co2_ppm;          /* N1: heart_rate_bpm | N2: CO2 ppm  */
    float    temperature_c;    /* N2: temperatura (C)               */
    float    humidity_rh;      /* N2: humedad relativa (%)          */
    float    bus_voltage_v;    /* INA219 [V]                       */
    float    current_ma;       /* INA219 [mA]                      */
    float    power_mw;         /* INA219 [mW]                      */
    int8_t   rssi_dbm;         /* el gateway lo sobreescribe con el RSSI medido */
    uint32_t timestamp_s;      /* epoch                            */
    uint32_t tx_latency_us;    /* latencia TX [us]                 */
    uint8_t  alert_flag;       /* N1/N2: 0=OK 1=WARN 2=CRIT 3=ERR | N3: estado actuador */
    uint8_t  diag_i2c_errors;  /* contador de errores I2C          */
    float    pressure_hpa;     /* N1: SpO2 (%) | N2: presion (hPa) */
    uint32_t gas_resistance;   /* N2: resistencia gas (Ohm)         */
} __attribute__((packed)) NodoPacket_t;

_Static_assert(sizeof(NodoPacket_t) == 42, "NodoPacket_t debe medir 42 bytes (debe coincidir con el layout de los nodos)");

/* Limite de payload de ESP-NOW */
#define ESPNOW_MAX_PAYLOAD   250

/* ====================================================================
 * Item de la cola RX -> UART. Se guarda el payload CRUDO + metadatos,
 * sin asumir un tamanio fijo: hoy los 3 nodos usan NodoPacket_t (42 B),
 * pero esto deja al gateway listo para reenviar cualquier longitud si
 * en el futuro algun nodo cambia de formato.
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
