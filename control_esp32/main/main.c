/*
 * PLACA 2 - CONTROL (ESP32 con pines)
 *  - Recibe el aforo y entradas pendientes de la ESP-EYE por ESP-NOW.
 *  - Puerta (servo y/o rele), LED con LDR, touchpad de emergencia, zumbador.
 *  - Protocolo de cierre: solo cierra con contador activo, aforo 0 y pendientes 0.
 *  - Protocolo de emergencia (ejecutado en monitor_task, fuera del callback WiFi/ESP-NOW):
 *      1) Sala con ocupantes (aforo > 0): mantiene alerta hasta evacuacion completa (aforo==0 && pendientes==0).
 *      2) Sala vacia / despertar Deep-Sleep: despeje automatico tras EMERGENCIA_TIMEOUT_MS (15 s) al soltar.
 *      3) Administrador remoto: cualquier orden valida setPuerta(false) o setPuerta(true) permitido despeja al instante.
 *  - Habla con ThingsBoard (tb.c): telemetria, RPC y atributos compartidos.
 *
 * Deep sleep: con puerta cerrada, aforo 0 y pendientes 0 duerme; despierta por timer (mira RPC) o por
 *   pulsador de emergencia (EXT0, GPIO14). Los pines de puerta quedan retenidos al dormir.
 * OLED (GME12864-77, SSD1315, 128x64 monocroma, I2C): aforo grande, MAX, barra y estado; se apaga al dormir.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/adc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sleep.h"
#include "oled.h"
#include "driver/rtc_io.h"

#include "pines.h"
#include "estado.h"
#include "tb.h"
#include "link.h"
#include "iqs333.h"

#ifndef EMERGENCIA_TIMEOUT_MS
#define EMERGENCIA_TIMEOUT_MS  15000    // 15 s tras soltar el pad/pulsador si la sala esta vacia
#endif

static const char *TAG = "CONTROL";

volatile int  g_aforo = 0;
volatile int  g_entradas = 0;
volatile int  g_salidas = 0;
volatile int  g_pendientes = 0;
volatile int  g_aforo_max = AFORO_MAX_DEFAULT;
volatile bool g_puerta_cerrada = false;
volatile bool g_led_on = false;
volatile bool g_led_auto = true;
volatile bool g_led_manual = false;
volatile bool g_contador_ok = false;
volatile bool g_emergencia = false;
volatile int  g_luz = 0;
static volatile int64_t s_last_rx_ms = 0;

/* ===================== EMERGENCIA: estado de rearme ===================== */
static volatile int64_t s_emerg_ms          = 0;     // instante de activacion o ultima pulsacion activa
static volatile bool    s_emerg_habia_gente = false; // true si hubo ocupantes confirmados durante la emergencia
static volatile bool    s_emerg_pulsado     = false; // true mientras el touchpad o pulsador siga activado

/* ===================== DEEP SLEEP: estado ===================== */
static RTC_DATA_ATTR bool s_rtc_cerrada = false;     // sobrevive al deep sleep (se borra solo con reset/power-on)
static volatile bool s_modo_ahorro      = false;     // true: venimos de un despertar por timer
static volatile bool s_durmiendo        = false;     // true: ya vamos a dormir (el OLED no debe volver a encenderse)
static bool    s_emerg_wake             = false;     // true: venimos del pulsador de emergencia
static int64_t s_ventana_fin_ms         = 0;         // fin de la ventana despierta (modo ahorro)
static volatile int64_t s_cierre_ms     = 0;         // instante del ultimo cambio de puerta
static const gpio_num_t HOLD_PINS[] = {
#if USE_RELE
    PIN_RELE,
#endif
#if USE_SERVO
    PIN_SERVO,
#endif
    PIN_LED, PIN_ZUMBADOR };
#define N_HOLD (sizeof(HOLD_PINS) / sizeof(HOLD_PINS[0]))

/* ===================== ZUMBADOR ===================== */
typedef enum { BUZ_AVISO, BUZ_EXCEDIDO, BUZ_EMERGENCIA } buz_t;
static QueueHandle_t s_buz_q = NULL;

static void buzzer(buz_t p)
{
    if (s_buz_q) xQueueSend(s_buz_q, &p, 0);
}

static void buzzer_task(void *arg)
{
    buz_t p;
    while (1) {
        if (xQueueReceive(s_buz_q, &p, portMAX_DELAY) != pdTRUE) continue;
        int n, on, off;
        switch (p) {
        case BUZ_AVISO:      n = 3; on = 150;  off = 150; break;
        case BUZ_EXCEDIDO:   n = 2; on = 400;  off = 200; break;
        default:             n = 1; on = 1200; off = 0;   break;
        }
        for (int i = 0; i < n; i++) {
            gpio_set_level(PIN_ZUMBADOR, ZUMBADOR_NIVEL_ACTIVO);
            vTaskDelay(pdMS_TO_TICKS(on));
            gpio_set_level(PIN_ZUMBADOR, !ZUMBADOR_NIVEL_ACTIVO);
            if (off) vTaskDelay(pdMS_TO_TICKS(off));
        }
    }
}

/* ===================== PUERTA ===================== */
static void door_apply(bool cerrada)
{
#if USE_SERVO
    uint32_t us = cerrada ? SERVO_US_CERRADA : SERVO_US_ABIERTA;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, us * 16384 / 20000);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
#endif
#if USE_RELE
    bool activar = RELE_ACTIVADO_ES_CERRADA ? cerrada : !cerrada;
    gpio_set_level(PIN_RELE, activar ? RELE_NIVEL_ACTIVO : !RELE_NIVEL_ACTIVO);
#endif
}

// Protocolo de cierre: solo se cierra si el contador funciona, aforo == 0 y pendientes == 0.
// Cualquier orden valida del administrador (setPuerta false o true permitido) reconoce y despeja la emergencia.
bool app_puerta_set(bool cerrar, const char **motivo)
{
    if (cerrar) {
        if (!g_contador_ok) {
            if (motivo) *motivo = "Sin datos del contador: no se cierra por seguridad";
            buzzer(BUZ_AVISO);
            ESP_LOGW(TAG, "Cierre rechazado: contador sin comunicacion");
            return false;
        }
        if (g_aforo > 0) {
            if (motivo) *motivo = "No se puede cerrar: hay ocupantes (aforo mayor que 0)";
            buzzer(BUZ_AVISO);
            ESP_LOGW(TAG, "Cierre rechazado: hay %d ocupantes dentro", (int)g_aforo);
            return false;
        }
        if (g_pendientes > 0) {
            if (motivo) *motivo = "Cierre retenido: validacion de acceso en curso, reintente en unos segundos";
            buzzer(BUZ_AVISO);
            ESP_LOGW(TAG, "Cierre rechazado: %d entrada(s) pendiente(s) de validacion IA", (int)g_pendientes);
            return false;
        }
    }

    bool emerg_antes = g_emergencia;
    g_emergencia = false;
    s_emerg_habia_gente = false;

    door_apply(cerrar);
    g_puerta_cerrada = cerrar;
    s_modo_ahorro = false;                      // alguien actua: ya no estamos en modo ahorro
    s_cierre_ms = esp_timer_get_time() / 1000;
    ESP_LOGW(TAG, "Puerta %s%s", cerrar ? "CERRADA" : "ABIERTA",
             emerg_antes ? " (emergencia reconocida por administrador)" : "");
    if (emerg_antes) {
        tb_aviso("Emergencia despejada manualmente por el administrador");
    }
    tb_request_report();
    return true;
}

void app_led_set(bool encendido)
{
    g_led_manual = encendido;
    g_led_auto = false;                         // el administrador toma el control
    ESP_LOGW(TAG, "LED en MANUAL: %s", encendido ? "encendido" : "apagado");
    tb_request_report();
}

void app_led_auto(bool automatico)
{
    g_led_auto = automatico;
    ESP_LOGW(TAG, "LED en modo %s", automatico ? "AUTOMATICO (LDR)" : "MANUAL");
    tb_request_report();
}

void app_aforo_reset(void)
{
    // La orden la ejecuta la ESP-EYE; se repite por si se pierde algun mensaje
    for (int i = 0; i < 3; i++) {
        link_send(LINK_CMD_RESET_AFORO, 0, 0, 0, 0);
        vTaskDelay(pdMS_TO_TICKS(80));
    }
}

/* ===================== ENLACE CON EL CONTADOR (callback WiFi/ESP-NOW) ===================== */
// Se mantiene ligero y no bloqueante: no publica en MQTT aqui (el despeje de emergencia corre en monitor_task)
static void on_link(const link_msg_t *m)
{
    if (m->type != LINK_AFORO) return;
    int antes = g_aforo;
    int pend_antes = g_pendientes;
    g_aforo = m->aforo;
    g_entradas = m->entradas;
    g_salidas = m->salidas;
    g_pendientes = (m->pendientes > 0) ? m->pendientes : 0;
    s_last_rx_ms = esp_timer_get_time() / 1000;
    if (antes != g_aforo || pend_antes != g_pendientes) {
        ESP_LOGI(TAG, "Aforo: %d (entradas=%d, salidas=%d, pendientes=%d)",
                 g_aforo, g_entradas, g_salidas, g_pendientes);
    }
    if (antes != g_aforo) {
        tb_request_report();
    }
}

/* ===================== TOUCHPAD DE EMERGENCIA (IQS333 por I2C) ===================== */
// Cada fuente (touchpad y pulsador) se "arma" solo cuando se la ve SUELTA al menos una vez.
//  - Touchpad: ademas, solo tras terminar la calibracion del IQS333 y con ~300 ms seguidos sin toque.
//    Asi un canal que arranca activo (electrodo flotante, calibracion a medias) no dispara la emergencia.
//  - Pulsador: se arma al verlo suelto (p. ej. tras despertar del deep sleep con el boton aun pulsado).
static void touch_task(void *arg)
{
    bool pad_ok = false, btn_ok = false, ya = false, iqs_touch = false, avisado = false;
    int cnt = 0, pad_libre = 0, pad_bloq = 0;
    while (1) {
        bool t;
        if (iqs333_read_touch(&t)) iqs_touch = t;   // sin trama valida: se conserva el estado anterior
        bool pad = iqs_touch;
        bool btn = (gpio_get_level(PIN_BTN_EMERG) == 0);

        if (!btn) btn_ok = true;
        if (iqs333_calibrando() || pad) pad_libre = 0;
        else if (pad_libre < 10) pad_libre++;
        if (pad_libre >= 10) pad_ok = true;

        if (pad && !pad_ok && !iqs333_calibrando()) {              // activo desde el arranque y sin soltarse
            if (++pad_bloq == 150 && !avisado) {                    // ~4,5 s
                avisado = true;
                ESP_LOGW(TAG, "Touchpad activo desde el arranque (canales 0x%04X): se ignora hasta que se suelte. "
                              "Revisa electrodos flotantes o la mascara IQS333_MASK0/1", iqs333_ultima_mascara());
            }
        }

        bool por_pad = pad && pad_ok, por_btn = btn && btn_ok;
        bool tocado = por_pad || por_btn;

        // Mantener pausado el despeje mientras el pulsador fisico o el touchpad armado sigan pulsados
        bool mant_pulsado = por_pad || btn;
        s_emerg_pulsado = mant_pulsado;
        if (g_emergencia && mant_pulsado) {
            s_emerg_ms = esp_timer_get_time() / 1000;
        }

        if (tocado) { if (cnt < 3) cnt++; } else { cnt = 0; ya = false; }
        if (cnt == 3 && !ya) {                      // 3 lecturas seguidas: antirrebote
            ya = true;
            const char *fuente = por_pad ? "touchpad" : "pulsador";
            door_apply(false);
            g_puerta_cerrada = false;
            s_modo_ahorro = false;
            // Fijar timestamp y estado de ocupacion ANTES de levantar g_emergencia
            s_emerg_ms = esp_timer_get_time() / 1000;
            s_emerg_habia_gente = (g_aforo > 0);
            g_emergencia = true;
            ESP_LOGE(TAG, "!!! EMERGENCIA: puerta abierta por %s (canales touchpad=0x%04X, aforo=%d)",
                     fuente, iqs333_ultima_mascara(), (int)g_aforo);
            buzzer(BUZ_EMERGENCIA);
            tb_aviso(por_pad ? "EMERGENCIA: apertura manual por touchpad" : "EMERGENCIA: apertura manual por pulsador");
            tb_request_report();
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

/* ===================== LDR -> LED ===================== */
static void ldr_task(void *arg)
{
    int win[LDR_VENTANA] = {0};
    int idx = 0, count = 0, iter = 0;
    long sum = 0;
    while (1) {
        int raw = adc1_get_raw(PIN_LDR_CH);
        sum -= win[idx]; win[idx] = raw; sum += raw;
        idx = (idx + 1) % LDR_VENTANA;
        if (count < LDR_VENTANA) count++;
        g_luz = (int)(sum / count);

        bool nuevo = g_led_on;
        if (!g_led_auto) {
            nuevo = g_led_manual;                         // manda el administrador
        } else if (count == LDR_VENTANA && !s_modo_ahorro) {   // espera a tener la ventana llena
            if (!g_led_on && g_luz < LDR_ENCENDER_POR_DEBAJO) nuevo = true;
            else if (g_led_on && g_luz > LDR_APAGAR_POR_ENCIMA) nuevo = false;
        }
        if (nuevo != g_led_on) {
            g_led_on = nuevo;
            gpio_set_level(PIN_LED, g_led_on);
            ESP_LOGW(TAG, "LED %s (luz media=%d)", g_led_on ? "ENCENDIDO" : "APAGADO", g_luz);
            tb_request_report();
            // La escena cambia de brillo: la ESP-EYE debe reaprender el fondo
            vTaskDelay(pdMS_TO_TICKS(500));
            link_send(LINK_CMD_RESET_BG, 0, 0, 0, 0);
            vTaskDelay(pdMS_TO_TICKS(300));
            link_send(LINK_CMD_RESET_BG, 0, 0, 0, 0);
        }
        if (++iter >= 10) { iter = 0; ESP_LOGI(TAG, "LDR raw=%d media=%d led=%d", raw, g_luz, g_led_on); }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* ===================== VIGILANCIA Y DESPEJE DE EMERGENCIA ===================== */
static void monitor_task(void *arg)
{
    bool exc_prev = false;
    int ocup_cnt = 0;
    while (1) {
        int64_t now = esp_timer_get_time() / 1000;
        bool ok = (s_last_rx_ms > 0) && (now - s_last_rx_ms) < LINK_TIMEOUT_MS;
        if (ok != g_contador_ok) {
            g_contador_ok = ok;
            ESP_LOGW(TAG, "Contador %s", ok ? "conectado" : "SIN COMUNICACION");
            tb_request_report();
        }

        // Gestion centralizada del despeje automatico de emergencia (fuera del callback WiFi/ESP-NOW)
        if (g_emergencia) {
            if (g_aforo > 0) {
                s_emerg_habia_gente = true;               // si entra alguien durante la alerta, pasa a modo evacuacion
            }
            if (!s_emerg_pulsado) {
                if (s_emerg_habia_gente) {
                    // 1) Evacuacion completada: sala vacia y sin entradas pendientes de validar por IA
                    if (ok && g_aforo == 0 && g_pendientes == 0) {
                        g_emergencia = false;
                        s_emerg_habia_gente = false;
                        ESP_LOGW(TAG, "Emergencia finalizada: sala evacuada (aforo 0)");
                        tb_aviso("Emergencia finalizada: sala evacuada (aforo 0)");
                        tb_request_report();
                    }
                } else {
                    // 2) Sala vacia / despertar de Deep-Sleep: timeout automatico de 15 s sin entradas en curso
                    if (g_pendientes == 0 && (now - s_emerg_ms) >= EMERGENCIA_TIMEOUT_MS) {
                        g_emergencia = false;
                        ESP_LOGW(TAG, "Emergencia despejada automaticamente tras %d s (sala vacia)",
                                 EMERGENCIA_TIMEOUT_MS / 1000);
                        tb_aviso("Emergencia finalizada automaticamente (sala vacia)");
                        tb_request_report();
                    }
                }
            }
        } else {
            s_emerg_habia_gente = false;
        }

        bool exc = ok && (g_aforo > g_aforo_max);
        if (exc && !exc_prev) {
            buzzer(BUZ_EXCEDIDO);
            tb_aviso("Aforo maximo superado");
        }
        exc_prev = exc;

        // Seguridad: si hay alguien dentro con la puerta cerrada, se reabre para no dejarlo atrapado
        if (g_puerta_cerrada && ok && g_aforo > 0) {
            if (++ocup_cnt >= 10) {                       // ~2 s seguidos
                ocup_cnt = 0;
                door_apply(false);
                g_puerta_cerrada = false;
                s_modo_ahorro = false;
                buzzer(BUZ_AVISO);
                ESP_LOGW(TAG, "Ocupante con la puerta cerrada: se abre");
                tb_aviso("Ocupante detectado con la puerta cerrada: puerta abierta");
                tb_request_report();
            }
        } else {
            ocup_cnt = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* ===================== PANTALLA OLED ===================== */
#if USE_OLED
// Monocroma 128x64. Distribucion:  y0 "AFORO" + "MAX n" | y10 numero grande | y44 barra | y54 estado
// Sin color: el estado se distingue con texto, video inverso (PUERTA CERRADA) y parpadeo (EXCEDIDO / EMERGENCIA).
static void oled_task(void *arg)
{
    int  l_aforo = -1, l_max = -1, l_est = -1;
    bool l_ok = true, l_blink = false, force = true;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (s_durmiendo) continue;
        if (s_modo_ahorro) {                                 // despertar por timer: pantalla apagada para ahorrar
            if (oled_is_on()) oled_power_off();
            continue;
        }
        if (!oled_is_on()) {
            oled_power_on();
            if (!oled_is_on()) continue;
            force = true;
        }
        if (force) {
            oled_text(0, 0, "AFORO", 1, OLED_BLANCO, OLED_NEGRO);
            l_aforo = l_max = l_est = -1;
            force = false;
        }

        int  a = g_aforo, m = g_aforo_max;
        bool ok = g_contador_ok;
        if (m < 1) m = 1;
        if (a < 0) a = 0;
        int est;
        if (g_emergencia)         est = 4;
        else if (ok && a > m)     est = 2;
        else if (!ok)             est = 3;
        else                      est = g_puerta_cerrada ? 1 : 0;
        bool blink = (esp_timer_get_time() / 500000) & 1;

        if (m != l_max) {
            char s[16];
            snprintf(s, sizeof s, "MAX %d", m > 999 ? 999 : m);
            oled_fill_rect(30, 0, OLED_W - 30, 8, OLED_NEGRO);
            oled_text(OLED_W - oled_text_width(s, 1), 0, s, 1, OLED_BLANCO, OLED_NEGRO);
        }
        if (a != l_aforo || m != l_max || ok != l_ok) {
            char s[8];
            if (ok) snprintf(s, sizeof s, "%d", a > 999 ? 999 : a);
            else    snprintf(s, sizeof s, "--");             // sin contador: no hay dato fiable
            oled_fill_rect(0, 10, OLED_W, 32, OLED_NEGRO);
            oled_text((OLED_W - oled_text_width(s, 4)) / 2, 10, s, 4, OLED_BLANCO, OLED_NEGRO);
            // barra con marco: 1 px de borde y relleno proporcional al aforo
            int inner = OLED_W - 2;
            int fill = !ok ? 0 : (a >= m ? inner : a * inner / m);
            oled_fill_rect(0, 44, OLED_W, 8, OLED_NEGRO);
            oled_fill_rect(0, 44, OLED_W, 1, OLED_BLANCO);
            oled_fill_rect(0, 51, OLED_W, 1, OLED_BLANCO);
            oled_fill_rect(0, 44, 1, 8, OLED_BLANCO);
            oled_fill_rect(OLED_W - 1, 44, 1, 8, OLED_BLANCO);
            oled_fill_rect(1, 45, fill, 6, OLED_BLANCO);
        }
        bool parpadea = (est == 2 || est == 4);
        if (est != l_est || (parpadea && blink != l_blink)) {
            const char *txt;
            bool inv = false;                                // true = texto negro sobre fondo blanco
            switch (est) {
                case 0:  txt = "PUERTA ABIERTA"; break;
                case 1:  txt = "PUERTA CERRADA"; inv = true; break;
                case 2:  txt = "AFORO EXCEDIDO"; inv = blink; break;
                case 3:  txt = "SIN CONTADOR";   break;
                default: txt = "EMERGENCIA";     inv = blink; break;
            }
            uint16_t fg = inv ? OLED_NEGRO : OLED_BLANCO, bg = inv ? OLED_BLANCO : OLED_NEGRO;
            oled_fill_rect(0, 54, OLED_W, 10, bg);
            oled_text((OLED_W - oled_text_width(txt, 1)) / 2, 55, txt, 1, fg, bg);
        }
        l_aforo = a; l_max = m; l_est = est; l_blink = blink; l_ok = ok;
    }
}
#endif

/* ===================== DEEP SLEEP ===================== */
static void dormir(void)
{
    ESP_LOGW(TAG, "Deep-Sleep: puerta cerrada y aforo 0. Despierta en %d s o con el pulsador", SLEEP_PERIODO_S);
    s_durmiendo = true;
    s_rtc_cerrada = true;
#if USE_OLED
    oled_power_off();                          // display off y bomba de carga fuera antes de dormir
#endif
    gpio_set_level(PIN_LED, 0);
    gpio_set_level(PIN_ZUMBADOR, !ZUMBADOR_NIVEL_ACTIVO);
#if USE_SERVO
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 0);   // sin pulsos: el SG90 se queda por friccion
#endif
    for (size_t i = 0; i < N_HOLD; i++) gpio_hold_en(HOLD_PINS[i]);   // el rele no se suelta
    gpio_deep_sleep_hold_en();

    rtc_gpio_init(PIN_BTN_EMERG);
    rtc_gpio_set_direction(PIN_BTN_EMERG, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en(PIN_BTN_EMERG);
    rtc_gpio_pulldown_dis(PIN_BTN_EMERG);
    esp_sleep_enable_ext0_wakeup(PIN_BTN_EMERG, 0);      // pulsador a GND => nivel 0
    esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_PERIODO_S * 1000000ULL);
    esp_deep_sleep_start();
}

static void sleep_task(void *arg)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(500));
        int64_t now = esp_timer_get_time() / 1000;
        if (!g_puerta_cerrada || g_aforo != 0 || g_pendientes != 0 || g_emergencia) continue;
        if (s_modo_ahorro) {
            if (now < s_ventana_fin_ms) continue;               // ventana para recibir RPC pendientes
        } else {
            if (!g_contador_ok) continue;                        // 1a vez: hacen falta datos reales del contador
            if (now - s_cierre_ms < SLEEP_ESPERA_S * 1000LL) continue;   // margen para confirmar que no hay nadie
        }
        dormir();
    }
}

static void emerg_wake_task(void *arg)
{
    // Espera a que conecte MQTT (comprueba cada 200 ms, maximo 25 s)
    for (int i = 0; i < 125 && !tb_is_connected(); i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (tb_is_connected()) {
        tb_aviso("EMERGENCIA: apertura por pulsador (placa despertada de Deep-Sleep)");
        tb_request_report();
    }
    vTaskDelete(NULL);
}

/* ===================== INICIO ===================== */
static void perifericos_init(void)
{
    esp_sleep_wakeup_cause_t causa = esp_sleep_get_wakeup_cause();
    rtc_gpio_deinit(PIN_BTN_EMERG);              // vuelve a ser GPIO digital si venimos de deep sleep
    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << PIN_BTN_EMERG, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&btn);

    gpio_config_t out = {
        .pin_bit_mask = (1ULL << PIN_LED) | (1ULL << PIN_ZUMBADOR)
#if USE_RELE
                      | (1ULL << PIN_RELE)
#endif
        ,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out);
    gpio_set_level(PIN_LED, 0);
    gpio_set_level(PIN_ZUMBADOR, !ZUMBADOR_NIVEL_ACTIVO);

#if USE_SERVO
    ledc_timer_config_t t = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_14_BIT,
        .timer_num = LEDC_TIMER_1, .freq_hz = 50, .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&t);
    ledc_channel_config_t c = {
        .gpio_num = PIN_SERVO, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_1,
        .timer_sel = LEDC_TIMER_1, .duty = 0, .hpoint = 0,
    };
    ledc_channel_config(&c);
#endif

    adc1_config_width(ADC_WIDTH_BIT_12);
    adc1_config_channel_atten(PIN_LDR_CH, ADC_ATTEN_DB_11);

    int64_t now = esp_timer_get_time() / 1000;
    if (causa == ESP_SLEEP_WAKEUP_TIMER && s_rtc_cerrada) {
        door_apply(true);                        // mismo nivel que tenia: sin glitch en el rele
        g_puerta_cerrada = true;
        s_modo_ahorro = true;
        s_ventana_fin_ms = now + SLEEP_VENTANA_MS;
        s_cierre_ms = now;
        ESP_LOGW(TAG, "Despierta por timer: puerta sigue CERRADA, ventana de %d ms", SLEEP_VENTANA_MS);
    } else if (causa == ESP_SLEEP_WAKEUP_EXT0) {
        door_apply(false);                       // EMERGENCIA: abrir ya, antes de conectar nada
        g_puerta_cerrada = false;
        s_emerg_ms = now;                        // inicia cuenta atras de 15 s (sala vacia)
        s_emerg_habia_gente = false;
        g_emergencia = true;
        s_emerg_wake = true;
        ESP_LOGE(TAG, "!!! Despierta por PULSADOR: puerta ABIERTA");
    } else {
        door_apply(false);                       // arranque normal: puerta abierta
    }
#if USE_OLED
    oled_pins_init();                            // prepara el mutex del OLED (se enciende luego desde oled_task)
#endif
    // Con los niveles ya puestos se sueltan los pines retenidos
    for (size_t i = 0; i < N_HOLD; i++) gpio_hold_dis(HOLD_PINS[i]);
    gpio_deep_sleep_hold_dis();
    s_rtc_cerrada = false;
}

void app_main(void)
{
    perifericos_init();
    iqs333_init();              // touchpad IQS333 (I2C)
    s_buz_q = xQueueCreate(4, sizeof(buz_t));
    xTaskCreate(buzzer_task,  "buzzer",  2048, NULL, 3, NULL);
    if (s_emerg_wake) {
        buzzer(BUZ_EMERGENCIA);
        xTaskCreate(emerg_wake_task, "emerg_wake", 3072, NULL, 3, NULL);
    }

    tb_start();                 // WiFi + MQTT (arranca el WiFi y vuelve)
    link_start(on_link);        // ESP-NOW: necesita el WiFi ya iniciado

    xTaskCreate(touch_task,   "touch",   2048, NULL, 5, NULL);
    xTaskCreate(ldr_task,     "ldr",     3072, NULL, 4, NULL);
    xTaskCreate(monitor_task, "monitor", 3072, NULL, 4, NULL);
    xTaskCreate(sleep_task,   "sleep",   3072, NULL, 2, NULL);
#if USE_OLED
    xTaskCreate(oled_task,    "oled",    4096, NULL, 2, NULL);
#endif
}
