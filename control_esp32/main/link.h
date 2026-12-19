/* Enlace ESP-NOW entre las dos placas (este fichero y link.c son IDENTICOS en ambos proyectos) */
#pragma once
#include <stdint.h>
#include <stdbool.h>

// Cambiad este numero por uno propio de vuestro grupo: en el laboratorio hay mas placas
// usando ESP-NOW y los mensajes se emiten en difusion.
#define LINK_GRUPO   0x0008
#define LINK_MAGIC   0xAF

typedef enum {
    LINK_AFORO           = 1,   // contador -> control : estado del aforo + entradas pendientes de IA
    LINK_CMD_RESET_AFORO = 2,   // control -> contador : poner aforo a 0
    LINK_CMD_RESET_BG    = 3,   // control -> contador : reaprender el fondo (cambio de luz)
} link_type_t;

typedef struct __attribute__((packed)) {
    uint8_t  magic;
    uint8_t  type;
    uint16_t grupo;
    uint16_t seq;
    int16_t  aforo;             // aforo confirmado por Edge AI
    int16_t  entradas;
    int16_t  salidas;
    int16_t  pendientes;        // entradas en cola/inferencia IA aun sin confirmar (bloquea cierre/sleep)
} link_msg_t;

typedef void (*link_rx_cb_t)(const link_msg_t *msg);

// El WiFi ya debe estar iniciado (esp_wifi_start) y las dos placas conectadas al mismo router.
bool link_start(link_rx_cb_t cb);
void link_send(link_type_t type, int aforo, int entradas, int salidas, int pendientes);
