#include <string.h>
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "link.h"

static const char *TAG = "LINK";
static const uint8_t BCAST[ESP_NOW_ETH_ALEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static link_rx_cb_t s_cb = NULL;
static uint16_t s_seq = 0;

static void on_recv(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (len != (int)sizeof(link_msg_t)) return;
    const link_msg_t *m = (const link_msg_t *)data;
    if (m->magic != LINK_MAGIC || m->grupo != LINK_GRUPO) return;   // no es de nuestro sistema
    if (s_cb) s_cb(m);
}

bool link_start(link_rx_cb_t cb)
{
    s_cb = cb;
    if (esp_now_init() != ESP_OK) { ESP_LOGE(TAG, "esp_now_init fallo"); return false; }
    esp_now_register_recv_cb(on_recv);

    esp_now_peer_info_t peer = {0};
    memcpy(peer.peer_addr, BCAST, ESP_NOW_ETH_ALEN);
    peer.channel = 0;                 // el canal actual (el del router)
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    if (esp_now_add_peer(&peer) != ESP_OK) { ESP_LOGE(TAG, "add_peer fallo"); return false; }
    ESP_LOGI(TAG, "Enlace ESP-NOW listo");
    return true;
}

void link_send(link_type_t type, int aforo, int entradas, int salidas, int pendientes)
{
    link_msg_t m = {
        .magic = LINK_MAGIC, .type = (uint8_t)type, .grupo = LINK_GRUPO, .seq = s_seq++,
        .aforo = (int16_t)aforo, .entradas = (int16_t)entradas, .salidas = (int16_t)salidas,
        .pendientes = (int16_t)pendientes,
    };
    esp_now_send(BCAST, (const uint8_t *)&m, sizeof(m));
}
