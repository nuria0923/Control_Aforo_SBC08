/*
 * Comunicacion con ThingsBoard (WiFi + MQTT + RPC + atributos).
 * Adaptado de reto6.
 *
 * Telemetria enviada:   aforo, entradas, salidas, aforo_max, ocupacion_pct,
 *                       aforo_excedido, puerta_cerrada
 * Atributo compartido:  aforo_max (se cambia desde ThingsBoard)
 * RPC (servidor->placa): setPuerta (bool, true = cerrar), getPuerta,
 *                        resetAforo
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_http_server.h"
#include "mqtt_client.h"
#include "esp_sntp.h"
#include "cJSON.h"

#include "tb.h"
#include "tb_config.h"
#include "estado.h"

static const char *TAG = "TB";

#define TB_TOPIC_TELEMETRY  "v1/devices/me/telemetry"
#define HEARTBEAT_MS        10000

/* ============================ MQTT ============================ */
static esp_mqtt_client_handle_t mqtt_client = NULL;
static volatile bool mqtt_connected = false;
static volatile bool s_force_report = false;


static void tb_pub(const char *topic, const char *payload)
{
    if (!mqtt_connected) return;
    esp_mqtt_client_publish(mqtt_client, topic, payload, 0, 1, 0);
}

void tb_request_report(void) { s_force_report = true; }

bool tb_is_connected(void) { return mqtt_connected; }

void tb_aviso(const char *msg)
{
    char buf[160];
    snprintf(buf, sizeof(buf), "{\"aviso\":\"%s\"}", msg);
    tb_pub(TB_TOPIC_TELEMETRY, buf);
}

static void publish_telemetry(void)
{
    int a = g_aforo, m = g_aforo_max;
    int pct = (m > 0) ? (a * 100 / m) : 0;
    char buf[420];
    snprintf(buf, sizeof(buf),
             "{\"aforo\":%d,\"entradas\":%d,\"salidas\":%d,\"aforo_max\":%d,"
             "\"ocupacion_pct\":%d,\"aforo_excedido\":%s,\"puerta_cerrada\":%s,"
             "\"luz\":%d,\"led_on\":%s,\"contador_ok\":%s,\"emergencia\":%s,\"led_auto\":%s}",
             a, (int)g_entradas, (int)g_salidas, m, pct,
             (a > m) ? "true" : "false",
             g_puerta_cerrada ? "true" : "false",
             (int)g_luz, g_led_on ? "true" : "false",
             g_contador_ok ? "true" : "false", g_emergencia ? "true" : "false",
             g_led_auto ? "true" : "false");
    tb_pub(TB_TOPIC_TELEMETRY, buf);
    ESP_LOGI(TAG, "TB <- %s", buf);
}

// Envia cuando cambia algo y, como latido, cada HEARTBEAT_MS
static void report_task(void *arg)
{
    int last_a = -1, last_m = -1;
    int last_p = -1;
    TickType_t last_tx = 0;
    while (1) {
        if (mqtt_connected) {
            int a = g_aforo, m = g_aforo_max;
            int p = (g_puerta_cerrada ? 1 : 0) | (g_led_on ? 2 : 0) | (g_contador_ok ? 4 : 0) | (g_emergencia ? 8 : 0) | (g_led_auto ? 16 : 0);
            bool changed = (a != last_a) || (m != last_m) || (p != last_p) || s_force_report;
            bool beat = (xTaskGetTickCount() - last_tx) >= pdMS_TO_TICKS(HEARTBEAT_MS);
            if (changed || beat) {
                s_force_report = false;
                publish_telemetry();
                last_a = a; last_m = m; last_p = p;
                last_tx = xTaskGetTickCount();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

// Atributos: respuesta {"shared":{...}} o notificacion {...}
static void handle_attributes_json(cJSON *root)
{
    cJSON *obj = cJSON_GetObjectItem(root, "shared");
    if (!obj) obj = root;

    cJSON *mx = cJSON_GetObjectItem(obj, "aforo_max");
    int v = -1;
    if (cJSON_IsNumber(mx))      v = mx->valueint;
    else if (cJSON_IsString(mx)) v = atoi(mx->valuestring);
    if (v >= 1 && v <= 1000) {
        g_aforo_max = v;
        s_force_report = true;
        ESP_LOGW(TAG, ">>> Nuevo aforo maximo desde ThingsBoard: %d", v);
    }

}

static bool rpc_param_to_bool(cJSON *p, bool *out)
{
    if (cJSON_IsBool(p))   { *out = cJSON_IsTrue(p); return true; }
    if (cJSON_IsNumber(p)) { *out = (p->valueint != 0); return true; }
    if (cJSON_IsString(p)) {
        *out = (strcmp(p->valuestring, "true") == 0 || strcmp(p->valuestring, "1") == 0);
        return true;
    }
    return false;
}

static void handle_rpc(const char *req_id, cJSON *root)
{
    char resp_topic[64];
    snprintf(resp_topic, sizeof(resp_topic), "v1/devices/me/rpc/response/%s", req_id);

    cJSON *m = cJSON_GetObjectItem(root, "method");
    cJSON *p = cJSON_GetObjectItem(root, "params");
    if (!cJSON_IsString(m)) return;
    const char *method = m->valuestring;
    ESP_LOGW(TAG, ">>> RPC: %s", method);

    if (strcmp(method, "setPuerta") == 0) {
        bool cerrar;
        const char *motivo = NULL;
        if (rpc_param_to_bool(p, &cerrar)) {
            if (!app_puerta_set(cerrar, &motivo)) {
                // Rechazado (p. ej. cerrar con gente dentro): avisamos y respondemos con el estado real
                tb_aviso(motivo ? motivo : "rechazado");
            }
        }
        s_force_report = true;
        tb_pub(resp_topic, g_puerta_cerrada ? "true" : "false");
    } else if (strcmp(method, "getPuerta") == 0) {
        tb_pub(resp_topic, g_puerta_cerrada ? "true" : "false");
    } else if (strcmp(method, "setLed") == 0) {
        bool on;
        if (rpc_param_to_bool(p, &on)) app_led_set(on);
        s_force_report = true;
        tb_pub(resp_topic, g_led_manual ? "true" : "false");
    } else if (strcmp(method, "getLed") == 0) {
        tb_pub(resp_topic, g_led_on ? "true" : "false");
    } else if (strcmp(method, "setLedAuto") == 0) {
        bool a;
        if (rpc_param_to_bool(p, &a)) app_led_auto(a);
        s_force_report = true;
        tb_pub(resp_topic, g_led_auto ? "true" : "false");
    } else if (strcmp(method, "getLedAuto") == 0) {
        tb_pub(resp_topic, g_led_auto ? "true" : "false");
    } else if (strcmp(method, "resetAforo") == 0) {
        app_aforo_reset();
        s_force_report = true;
        tb_pub(resp_topic, "{\"ok\":true}");
    } else {
        tb_pub(resp_topic, "{\"ok\":false,\"error\":\"metodo desconocido\"}");
    }
}

static void mqtt_event_handler(void *args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        mqtt_connected = true;
        s_force_report = true;
        ESP_LOGI(TAG, "MQTT conectado");
        esp_mqtt_client_subscribe(mqtt_client, "v1/devices/me/attributes", 1);
        esp_mqtt_client_subscribe(mqtt_client, "v1/devices/me/attributes/response/+", 1);
        esp_mqtt_client_subscribe(mqtt_client, "v1/devices/me/rpc/request/+", 1);
        // Pedir al arrancar los atributos compartidos (aforo_max)
        esp_mqtt_client_publish(mqtt_client, "v1/devices/me/attributes/request/2",
                                "{\"sharedKeys\":\"aforo_max\"}", 0, 1, 0);
        break;

    case MQTT_EVENT_DISCONNECTED:
        mqtt_connected = false;
        ESP_LOGW(TAG, "MQTT desconectado");
        break;

    case MQTT_EVENT_DATA: {
        if (event->data_len != event->total_data_len) break;   // fragmentado: se ignora
        char topic[96] = {0};
        char data[512] = {0};
        snprintf(topic, sizeof(topic), "%.*s", event->topic_len, event->topic);
        snprintf(data, sizeof(data), "%.*s", event->data_len, event->data);
        ESP_LOGI(TAG, "MQTT recibido: %s -> %s", topic, data);

        cJSON *root = cJSON_Parse(data);
        if (!root) break;
        const char *rpc_prefix = "v1/devices/me/rpc/request/";
        if (strncmp(topic, rpc_prefix, strlen(rpc_prefix)) == 0) {
            handle_rpc(topic + strlen(rpc_prefix), root);
        } else {
            handle_attributes_json(root);
        }
        cJSON_Delete(root);
        break;
    }
    default:
        break;
    }
}

static void mqtt_start(void)
{
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = TB_MQTT_URI,
        .credentials.username = TB_TOKEN,
    };
    mqtt_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
}


/* ============================ WiFi + portal AP de respaldo ============================ */
static httpd_handle_t server = NULL;

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Valor de un campo de un formulario x-www-form-urlencoded, ya decodificado
static bool form_get(const char *body, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            p += kl + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < n) {
                if (*p == '+') { out[o++] = ' '; p++; }
                else if (*p == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
                    out[o++] = (char)(hexval(p[1]) * 16 + hexval(p[2]));
                    p += 3;
                } else out[o++] = *p++;
            }
            out[o] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static esp_err_t get_handler(httpd_req_t *req)
{
    const char *html =
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width, initial-scale=1'>"
        "<title>Aforo - WiFi</title></head><body>"
        "<h2>Configuracion WiFi - Control de aforo</h2>"
        "<form action='/config' method='post'>"
        "<label>SSID:</label><br><input type='text' name='ssid'><br><br>"
        "<label>Contrasena:</label><br><input type='password' name='pwd'><br><br>"
        "<input type='submit' value='Enviar'></form></body></html>";
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t post_handler(httpd_req_t *req)
{
    char buf[160];
    int remaining = req->content_len;
    if (remaining <= 0 || remaining >= (int)sizeof(buf)) { httpd_resp_send_500(req); return ESP_FAIL; }
    int ret = httpd_req_recv(req, buf, remaining);
    if (ret <= 0) return ESP_FAIL;
    buf[ret] = '\0';

    char ssid[32] = {0}, pwd[64] = {0};
    if (form_get(buf, "ssid", ssid, sizeof(ssid)) && form_get(buf, "pwd", pwd, sizeof(pwd))) {
        ESP_LOGI(TAG, "Nuevas credenciales -> SSID: %s", ssid);
        wifi_config_t sta = {0};
        strlcpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid));
        strlcpy((char *)sta.sta.password, pwd, sizeof(sta.sta.password));
        esp_wifi_disconnect();
        esp_wifi_set_config(WIFI_IF_STA, &sta);
        esp_wifi_connect();
    }
    httpd_resp_send(req, "<h3>Credenciales recibidas. Conectando...</h3>", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    httpd_uri_t get_uri  = { .uri = "/",       .method = HTTP_GET,  .handler = get_handler };
    httpd_uri_t post_uri = { .uri = "/config", .method = HTTP_POST, .handler = post_handler };
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_register_uri_handler(server, &get_uri);
        httpd_register_uri_handler(server, &post_uri);
        ESP_LOGI(TAG, "Servidor web iniciado en puerto 80");
    }
}

static void softap_task(void *arg)
{
    ESP_LOGW(TAG, "No se pudo conectar al WiFi. Modo AP: %s (192.168.4.1)", AP_SSID);
    wifi_config_t ap = {
        .ap = {
            .ssid = AP_SSID, .ssid_len = strlen(AP_SSID), .channel = 1,
            .password = AP_PASS, .max_connection = 4, .authmode = WIFI_AUTH_WPA_WPA2_PSK,
        },
    };
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (!server) start_webserver();
    vTaskDelete(NULL);
}

// Se lanza una sola vez, cuando hay IP (tambien si llega tras el portal AP)
static void services_task(void *arg)
{
    mqtt_start();
    xTaskCreate(report_task, "tb_report", 4096, NULL, 4, NULL);
    vTaskDelete(NULL);
}

static int  s_retry = 0;
static bool s_got_ip_once = false;

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "WiFi desconectado, motivo=%d", d->reason);
        if (s_got_ip_once || s_retry < 10) {          // ya conectado alguna vez: reintenta siempre
            s_retry++;
            esp_wifi_connect();
        } else if (s_retry == 10) {
            s_retry++;
            xTaskCreate(softap_task, "softap", 4096, NULL, 4, NULL);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_retry = 0;
        ESP_LOGI(TAG, "WiFi conectado");
        if (!s_got_ip_once) {
            s_got_ip_once = true;
            xTaskCreate(services_task, "tb_services", 4096, NULL, 5, NULL);
        }
    }
}

void tb_start(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {
        .sta = { .ssid = WIFI_SSID_DEFAULT, .password = WIFI_PASS_DEFAULT },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);    // ESP-NOW recibe mal con el ahorro de energia del modem
}
