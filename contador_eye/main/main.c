/*
 * CONTADOR DE AFORO ANONIMO - ARQUITECTURA HIBRIDA (Plan B + Edge AI) - IA EN TAREA APARTE
 *
 * Etapa 1 (Plan B, ~13 FPS): sustraccion de fondo adaptativa + zonas A y B
 *   para detectar direccion (A -> B / B -> A) y capturar instantaneas en el pico de cambio.
 *   Esta etapa corre en counter_task y NUNCA espera a la IA.
 * Etapa 2 (Edge AI, Edge Impulse MobileNetV2 96x96 0.35 int8): al completarse un cruce,
 *   las dos instantaneas se meten en una COLA y la tarea ai_task las valida una a una.
 *
 * Visor Web de calibracion (ENABLE_WEB_PREVIEW):
 *   Solo para depuracion/alineacion fisica en laboratorio. En produccion/defensa fijar a 0
 *   para cumplir estrictamente Privacy by Design (cero transmision de video).
 *
 * PLACA 1 (ESP-EYE): cuenta y envia el aforo a la placa de control por ESP-NOW.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_camera.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "link.h"
#include "ai_verify.h"
#include "esp_heap_caps.h"

// 1: activa visor web en la IP del router para calibrar encuadre/banda deslizante
// 0: modo produccion/defensa (sin servidor HTTP, 100% Privacy by Design)
#define ENABLE_WEB_PREVIEW    1

#if ENABLE_WEB_PREVIEW
#include "freertos/semphr.h"
#include "esp_http_server.h"
#include "img_converters.h"
#endif

static const char *TAG = "AFORO";

/* ===================== PARAMETROS (lo que hay que ajustar) ===================== */

// Imagen: QQVGA en escala de grises
#define FRAME_W 160
#define FRAME_H 120

// Zonas, en pixeles (limites incluidos). La gente debe ir de una a otra.
#define ZONE_A_X0   20
#define ZONE_A_X1   60
#define ZONE_B_X0   100
#define ZONE_B_X1   140
#define ROI_Y0      40      // Recorta pared superior vacia para dar mas peso al muneco pequeno
#define ROI_Y1      110     // fila inferior de las zonas

// 1: pasar de A a B es ENTRAR.  0: pasar de A a B es SALIR.
#define SENTIDO_A_B_ES_ENTRADA  1

// Deteccion de cambio (Etapa 1: Plan B) - ajustado para ROI_Y0=40 sin bloqueo en ESPERA
#define PIX_THRESHOLD   30      // diferencia de gris (0-255) para filtrar sombras suaves de la banda
#define ZONE_ON_PCT     12      // % de pixeles cambiados para ACTIVAR la zona
#define ZONE_OFF_PCT    8       // % para desactivarla (histeresis de 4% sobre residuos de banda)
#define ZONE_ON_FRAMES  2       // fotogramas seguidos por encima de ON antes de activar
#define PAIR_TIMEOUT_MS 4000    // tiempo maximo entre la zona 1 y la zona 2
#define CLEAR_FRAMES    3       // ~0.23 s a 13 FPS para rearmar rapido el contador
#define STUCK_MS        3500    // si una zona se queda atascada, se absorbe en el fondo a los 3.5 s

// Validacion Edge AI (Etapa 2: Edge Impulse MobileNetV2 96x96 0.35 int8)
#define AI_ENABLE       1       // 1: activar filtro Edge AI; 0: solo Plan B (todo se cuenta al instante)
#define AI_THRESHOLD    0.60f   // umbral unificado para confirmar "Persona" en ENTRADA y SALIDA
#define AI_QUEUE_SLOTS  8       // cruces que pueden esperar a la IA (cada uno guarda 2 imagenes: ~38 KB en PSRAM)

// Modelo de fondo: se adapta lentamente a los cambios de luz
#define BG_FP     4             // bits fraccionarios del fondo
#define BG_SHIFT  4             // velocidad de adaptacion: 1/16 por fotograma

// Camara (identico al capturador de dataset)
#define LOCK_EXPOSURE  1        // 1: congela exposicion y ganancia tras el arranque
#define CAM_VFLIP      1
#define CAM_HMIRROR    1

// Vista ASCII (0 en pruebas con Edge AI para no saturar los logs del monitor serie)
#define DEBUG_ASCII           0
#define DEBUG_ASCII_PERIOD_S  5

/* ===================== PINES DE LA CAMARA ESP-EYE ===================== */
#define CAM_PIN_PWDN   -1
#define CAM_PIN_RESET  -1
#define CAM_PIN_XCLK    4
#define CAM_PIN_SIOD   18
#define CAM_PIN_SIOC   23
#define CAM_PIN_D7     36   // Y9
#define CAM_PIN_D6     37   // Y8
#define CAM_PIN_D5     38   // Y7
#define CAM_PIN_D4     39   // Y6
#define CAM_PIN_D3     35   // Y5
#define CAM_PIN_D2     14   // Y4
#define CAM_PIN_D1     13   // Y3
#define CAM_PIN_D0     34   // Y2
#define CAM_PIN_VSYNC   5
#define CAM_PIN_HREF   27
#define CAM_PIN_PCLK   25

#define IMG_BYTES (FRAME_W * FRAME_H)

/* ===================== RESULTADO (para usarlo desde otros modulos) ===================== */
volatile int  g_aforo = 0;                // personas confirmadas dentro ahora mismo
volatile int  g_entradas = 0;
volatile int  g_salidas = 0;
volatile int  g_pend_entradas = 0;        // entradas pendientes de confirmacion IA (bloquea cierre/sleep)
volatile int  g_ruido_descartado = 0;     // falsos positivos filtrados por Edge AI
volatile bool g_reset_background = false; // true si cambia mucho la luz (p. ej. LED)

/* Los contadores los tocan varias tareas (camara, IA y WiFi/ESP-NOW): se protegen con una seccion critica.
 * s_epoch sube con cada resetAforo y deja sin efecto las verificaciones que estaban pendientes. */
static portMUX_TYPE s_cnt_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_epoch = 0;

/* ===================== ZONAS Y SNAPSHOT PRIVADO ===================== */
typedef struct {
    const char *name;
    int x0, x1, y0, y1;
    int n;
    int pct;
    int on_cnt;
    bool active;
    int64_t active_since_ms;
} zone_t;

static zone_t zA = { .name = "A", .x0 = ZONE_A_X0, .x1 = ZONE_A_X1, .y0 = ROI_Y0, .y1 = ROI_Y1 };
static zone_t zB = { .name = "B", .x0 = ZONE_B_X0, .x1 = ZONE_B_X1, .y0 = ROI_Y0, .y1 = ROI_Y1 };

static uint16_t *bg = NULL;           // fondo: pixel << BG_FP
static uint8_t  *snapshot_buf = NULL; // instantanea de la primera zona (19.2 KB) mientras se espera la segunda
static bool      has_snapshot = false;

#if ENABLE_WEB_PREVIEW
static uint8_t          *s_preview_buf = NULL; // copia no bloqueante en PSRAM para el visor web
static SemaphoreHandle_t s_preview_mtx = NULL;
#endif

static void clear_snapshot(void)
{
    if (snapshot_buf && has_snapshot) {
        memset(snapshot_buf, 0, IMG_BYTES); // Privacy by Design: borrado inmediato
    }
    has_snapshot = false;
}

static uint8_t *alloc_img(size_t bytes)
{
#if CONFIG_SPIRAM
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(bytes);
#endif
}

static void zone_init(zone_t *z)
{
    if (z->x0 < 0) z->x0 = 0;
    if (z->y0 < 0) z->y0 = 0;
    if (z->x1 > FRAME_W - 1) z->x1 = FRAME_W - 1;
    if (z->y1 > FRAME_H - 1) z->y1 = FRAME_H - 1;
    z->n = (z->x1 - z->x0 + 1) * (z->y1 - z->y0 + 1);
    z->pct = 0;
    z->on_cnt = 0;
    z->active = false;
    z->active_since_ms = 0;
}

static void zone_eval(zone_t *z, const uint8_t *img, int64_t now_ms)
{
    const int thr = PIX_THRESHOLD << BG_FP;
    int changed = 0;
    for (int y = z->y0; y <= z->y1; y++) {
        const uint8_t *row = img + y * FRAME_W;
        const uint16_t *brow = bg + y * FRAME_W;
        for (int x = z->x0; x <= z->x1; x++) {
            int d = ((int)row[x] << BG_FP) - (int)brow[x];
            if (d > thr || d < -thr) changed++;
        }
    }
    z->pct = changed * 100 / z->n;

    if (!z->active) {
        if (z->pct >= ZONE_ON_PCT) z->on_cnt++; else z->on_cnt = 0;
        if (z->on_cnt >= ZONE_ON_FRAMES) {
            z->active = true;
            z->active_since_ms = now_ms;
        }
    } else if (z->pct <= ZONE_OFF_PCT) {
        z->active = false;
        z->on_cnt = 0;
    }
}

static void zone_update_bg(const zone_t *z, const uint8_t *img, int64_t now_ms)
{
    bool stuck = z->active && (now_ms - z->active_since_ms) > STUCK_MS;
    if (z->active && !stuck) return;
    for (int y = z->y0; y <= z->y1; y++) {
        const uint8_t *row = img + y * FRAME_W;
        uint16_t *brow = bg + y * FRAME_W;
        for (int x = z->x0; x <= z->x1; x++) {
            int d = ((int)row[x] << BG_FP) - (int)brow[x];
            brow[x] = (uint16_t)((int)brow[x] + d / (1 << BG_SHIFT));
        }
    }
}

static void bg_load(const uint8_t *img)
{
    for (int i = 0; i < FRAME_W * FRAME_H; i++) bg[i] = (uint16_t)img[i] << BG_FP;
}

/* ===================== CONTADORES (seguros entre tareas) ===================== */
#if !AI_ENABLE
static void count_entrada_direct(void)
{
    portENTER_CRITICAL(&s_cnt_mux);
    g_aforo++;
    g_entradas++;
    int a = g_aforo, e = g_entradas, s = g_salidas, p = g_pend_entradas;
    portEXIT_CRITICAL(&s_cnt_mux);
    ESP_LOGW(TAG, ">>> ENTRADA | aforo=%d (entradas=%d, salidas=%d)", a, e, s);
    link_send(LINK_AFORO, a, e, s, p);
}

static void count_salida_direct(void)
{
    bool ok = false;
    portENTER_CRITICAL(&s_cnt_mux);
    if (g_aforo > 0) {
        g_aforo--;
        g_salidas++;
        ok = true;
    }
    int a = g_aforo, e = g_entradas, s = g_salidas, p = g_pend_entradas;
    portEXIT_CRITICAL(&s_cnt_mux);
    if (!ok) {
        ESP_LOGW(TAG, "Salida ignorada: aforo 0 (entradas=%d, salidas=%d)", e, s);
        return;
    }
    ESP_LOGW(TAG, ">>> SALIDA  | aforo=%d (entradas=%d, salidas=%d)", a, e, s);
    link_send(LINK_AFORO, a, e, s, p);
}
#endif

/* ===================== ENLACE CON LA PLACA DE CONTROL ===================== */
static void on_link(const link_msg_t *m)
{
    if (m->type == LINK_CMD_RESET_AFORO) {
        portENTER_CRITICAL(&s_cnt_mux);
        g_aforo = 0; g_entradas = 0; g_salidas = 0;
        g_pend_entradas = 0; g_ruido_descartado = 0;
        s_epoch++;              // invalida verificaciones pendientes anteriores al reset (evita subdesbordamiento)
        portEXIT_CRITICAL(&s_cnt_mux);
        ESP_LOGW(TAG, "Aforo reiniciado a 0 por orden de la placa de control");
        link_send(LINK_AFORO, 0, 0, 0, 0);
    } else if (m->type == LINK_CMD_RESET_BG) {
        g_reset_background = true;
    }
}

/* ===================== VALIDACION EDGE AI (TAREA APARTE + COLA) ===================== */
#if AI_ENABLE
typedef struct {
    uint8_t *img1;      // instantanea en el pico de la primera zona (puede faltar)
    uint8_t *img2;      // fotograma en el momento de llegar a la segunda zona
    bool     has_img1;
    bool     entrada;   // sentido del cruce ya interpretado
    uint32_t epoch;     // para descartar verificaciones anteriores a un reset
} ai_job_t;

static ai_job_t      s_jobs[AI_QUEUE_SLOTS];
static QueueHandle_t s_free_q = NULL;   // indices de huecos libres
static QueueHandle_t s_work_q = NULL;   // indices de cruces pendientes de verificar (orden de llegada)

// Transicion atomica: decrementa g_pend_entradas y (si se confirma) suma g_aforo en la misma seccion critica
static void finish_entrada(uint32_t job_epoch, bool ok, float s1, float s2)
{
    bool stale = false;
    int a, e, s, p, filt;
    portENTER_CRITICAL(&s_cnt_mux);
    if (job_epoch != s_epoch) {
        stale = true;
    } else {
        if (g_pend_entradas > 0) g_pend_entradas--;
        if (ok) {
            g_aforo++;
            g_entradas++;
        } else {
            g_ruido_descartado++;
        }
    }
    a = g_aforo; e = g_entradas; s = g_salidas; p = g_pend_entradas; filt = g_ruido_descartado;
    portEXIT_CRITICAL(&s_cnt_mux);

    if (stale) {
        ESP_LOGW(TAG, "[Edge AI] resultado descartado: resetAforo recibido durante el analisis");
        return;
    }
    if (ok) {
        ESP_LOGW(TAG, "[Edge AI] PERSONA confirmada (s1=%.2f, s2=%.2f) | >>> ENTRADA | aforo=%d (e=%d, s=%d, pend=%d)",
                 s1, s2, a, e, s, p);
    } else {
        ESP_LOGW(TAG, "[Edge AI] RUIDO descartado (s1=%.2f, s2=%.2f) | total filtrados=%d (pend=%d)",
                 s1, s2, filt, p);
    }
    link_send(LINK_AFORO, a, e, s, p);
}

static void finish_salida(uint32_t job_epoch, bool ok, float s1, float s2)
{
    bool stale = false, counted = false;
    int a, e, s, p, filt;
    portENTER_CRITICAL(&s_cnt_mux);
    if (job_epoch != s_epoch) {
        stale = true;
    } else if (ok) {
        if (g_aforo > 0) {
            g_aforo--;
            g_salidas++;
            counted = true;
        }
    } else {
        g_ruido_descartado++;
    }
    a = g_aforo; e = g_entradas; s = g_salidas; p = g_pend_entradas; filt = g_ruido_descartado;
    portEXIT_CRITICAL(&s_cnt_mux);

    if (stale) {
        ESP_LOGW(TAG, "[Edge AI] resultado descartado: resetAforo recibido durante el analisis");
        return;
    }
    if (ok) {
        if (counted) {
            ESP_LOGW(TAG, "[Edge AI] PERSONA confirmada (s1=%.2f, s2=%.2f) | >>> SALIDA  | aforo=%d (e=%d, s=%d, pend=%d)",
                     s1, s2, a, e, s, p);
            link_send(LINK_AFORO, a, e, s, p);
        } else {
            ESP_LOGW(TAG, "[Edge AI] PERSONA en salida ignorada: aforo ya era 0 (e=%d, s=%d)", e, s);
        }
    } else {
        ESP_LOGW(TAG, "[Edge AI] RUIDO descartado en salida (s1=%.2f, s2=%.2f) | total filtrados=%d",
                 s1, s2, filt);
    }
}

static void ai_task(void *arg)
{
    ESP_LOGI(TAG, "Tarea IA lista (umbral=%.2f) | RAM interna libre=%u B, bloque mayor=%u B",
             AI_THRESHOLD,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    uint8_t idx;
    while (1) {
        if (xQueueReceive(s_work_q, &idx, portMAX_DELAY) != pdTRUE) continue;
        ai_job_t *j = &s_jobs[idx];

        portENTER_CRITICAL(&s_cnt_mux);
        bool stale = (j->epoch != s_epoch);
        portEXIT_CRITICAL(&s_cnt_mux);

        if (stale) {
            memset(j->img1, 0, IMG_BYTES);
            memset(j->img2, 0, IMG_BYTES);
            j->has_img1 = false;
            ESP_LOGW(TAG, "[Edge AI] trabajo descartado antes de inferir: resetAforo recibido");
            xQueueSend(s_free_q, &idx, 0);
            continue;
        }

        float s1 = 0.0f, s2 = 0.0f;
        bool ok = false;
        if (j->has_img1) ok = ai_verify_is_persona(j->img1, AI_THRESHOLD, &s1);
        if (!ok) ok = ai_verify_is_persona(j->img2, AI_THRESHOLD, &s2);

        memset(j->img1, 0, IMG_BYTES);
        memset(j->img2, 0, IMG_BYTES);
        j->has_img1 = false;

        if (j->entrada) finish_entrada(j->epoch, ok, s1, s2);
        else            finish_salida(j->epoch, ok, s1, s2);

        xQueueSend(s_free_q, &idx, 0);
        vTaskDelay(1);
    }
}

static bool ai_queue_init(void)
{
    s_free_q = xQueueCreate(AI_QUEUE_SLOTS, sizeof(uint8_t));
    s_work_q = xQueueCreate(AI_QUEUE_SLOTS, sizeof(uint8_t));
    if (!s_free_q || !s_work_q) return false;
    for (int i = 0; i < AI_QUEUE_SLOTS; i++) {
        s_jobs[i].img1 = alloc_img(IMG_BYTES);
        s_jobs[i].img2 = alloc_img(IMG_BYTES);
        if (!s_jobs[i].img1 || !s_jobs[i].img2) return false;
        memset(s_jobs[i].img1, 0, IMG_BYTES);
        memset(s_jobs[i].img2, 0, IMG_BYTES);
        uint8_t idx = (uint8_t)i;
        xQueueSend(s_free_q, &idx, 0);
    }
    return true;
}
#endif

/* Un cruce completo A->B o B->A. Siempre se valida por Edge AI en segundo plano; nunca bloquea la camara. */
static void handle_crossing(bool a_to_b, const uint8_t *img)
{
    bool entrada = SENTIDO_A_B_ES_ENTRADA ? a_to_b : !a_to_b;

#if !AI_ENABLE
    clear_snapshot();
    if (entrada) count_entrada_direct(); else count_salida_direct();
    (void)img;
#else
    portENTER_CRITICAL(&s_cnt_mux);
    int aforo_now = g_aforo;
    int pend_now  = g_pend_entradas;
    int ent_now   = g_entradas;
    int sal_now   = g_salidas;
    portEXIT_CRITICAL(&s_cnt_mux);

    if (!entrada && aforo_now <= 0 && pend_now <= 0) {
        clear_snapshot();
        ESP_LOGW(TAG, "Salida ignorada: aforo 0 y sin entradas pendientes (e=%d, s=%d)", ent_now, sal_now);
        return;
    }

    uint8_t idx;
    if (xQueueReceive(s_free_q, &idx, 0) != pdTRUE) {
        clear_snapshot();
        ESP_LOGW(TAG, "Cola de IA llena (%d slots): cruce %s descartado",
                 AI_QUEUE_SLOTS, entrada ? "ENTRADA" : "SALIDA");
        return;
    }

    ai_job_t *j = &s_jobs[idx];
    j->has_img1 = has_snapshot && (snapshot_buf != NULL);
    if (j->has_img1) memcpy(j->img1, snapshot_buf, IMG_BYTES);
    memcpy(j->img2, img, IMG_BYTES);
    clear_snapshot();

    int a, e, s, p;
    portENTER_CRITICAL(&s_cnt_mux);
    j->entrada = entrada;
    j->epoch   = s_epoch;
    if (entrada) g_pend_entradas++;
    a = g_aforo; e = g_entradas; s = g_salidas; p = g_pend_entradas;
    portEXIT_CRITICAL(&s_cnt_mux);

    xQueueSend(s_work_q, &idx, 0);

    if (entrada) {
        link_send(LINK_AFORO, a, e, s, p);
        ESP_LOGI(TAG, "ENTRADA encolada para Edge AI (pend_entradas=%d)", p);
    } else {
        ESP_LOGI(TAG, "SALIDA encolada para Edge AI (pend_entradas=%d)", p);
    }
#endif
}

/* ===================== MAQUINA DE ESTADOS (sentido) ===================== */
typedef enum { ST_IDLE, ST_A_FIRST, ST_B_FIRST, ST_WAIT_CLEAR } st_t;
static const char *st_name[] = { "LIBRE", "A_PRIMERO", "B_PRIMERO", "ESPERA" };
static st_t st = ST_IDLE;
static int64_t t_first = 0;
static int clear_cnt = 0;
static int best_pct = 0;

static void fsm_step(bool a, bool b, const uint8_t *img, int64_t now_ms)
{
    switch (st) {
    case ST_IDLE:
        if (a && b) {
            st = ST_WAIT_CLEAR; clear_cnt = 0;
            clear_snapshot();
            ESP_LOGW(TAG, "A y B activas a la vez: ambiguo, se ignora");
        } else if (a) {
            st = ST_A_FIRST; t_first = now_ms;
            if (snapshot_buf) { memcpy(snapshot_buf, img, IMG_BYTES); has_snapshot = true; best_pct = zA.pct; }
        } else if (b) {
            st = ST_B_FIRST; t_first = now_ms;
            if (snapshot_buf) { memcpy(snapshot_buf, img, IMG_BYTES); has_snapshot = true; best_pct = zB.pct; }
        }
        break;

    case ST_A_FIRST:
        if (b) {
            handle_crossing(true, img);         // A -> B
            st = ST_WAIT_CLEAR; clear_cnt = 0;
        } else if (now_ms - t_first > PAIR_TIMEOUT_MS) {
            clear_snapshot();
            st = ST_WAIT_CLEAR; clear_cnt = 0;
            ESP_LOGI(TAG, "Actividad en A sin llegar a B: descartada");
        } else if (snapshot_buf && has_snapshot && zA.pct > best_pct) {
            memcpy(snapshot_buf, img, IMG_BYTES);
            best_pct = zA.pct;
        }
        break;

    case ST_B_FIRST:
        if (a) {
            handle_crossing(false, img);        // B -> A
            st = ST_WAIT_CLEAR; clear_cnt = 0;
        } else if (now_ms - t_first > PAIR_TIMEOUT_MS) {
            clear_snapshot();
            st = ST_WAIT_CLEAR; clear_cnt = 0;
            ESP_LOGI(TAG, "Actividad en B sin llegar a A: descartada");
        } else if (snapshot_buf && has_snapshot && zB.pct > best_pct) {
            memcpy(snapshot_buf, img, IMG_BYTES);
            best_pct = zB.pct;
        }
        break;

    case ST_WAIT_CLEAR:
        if (!a && !b) clear_cnt++; else clear_cnt = 0;
        if (clear_cnt >= CLEAR_FRAMES) st = ST_IDLE;
        break;
    }
}

/* ===================== CAMARA ===================== */
static esp_err_t camera_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << 13) | (1ULL << 14),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);

    camera_config_t cfg = {
        .pin_pwdn = CAM_PIN_PWDN,
        .pin_reset = CAM_PIN_RESET,
        .pin_xclk = CAM_PIN_XCLK,
        .pin_sccb_sda = CAM_PIN_SIOD,
        .pin_sccb_scl = CAM_PIN_SIOC,
        .pin_d7 = CAM_PIN_D7, .pin_d6 = CAM_PIN_D6, .pin_d5 = CAM_PIN_D5, .pin_d4 = CAM_PIN_D4,
        .pin_d3 = CAM_PIN_D3, .pin_d2 = CAM_PIN_D2, .pin_d1 = CAM_PIN_D1, .pin_d0 = CAM_PIN_D0,
        .pin_vsync = CAM_PIN_VSYNC,
        .pin_href = CAM_PIN_HREF,
        .pin_pclk = CAM_PIN_PCLK,
        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_GRAYSCALE,
        .frame_size = FRAMESIZE_QQVGA,          // 160x120
        .jpeg_quality = 12,
        .fb_count = 2,
#if CONFIG_SPIRAM
        .fb_location = CAMERA_FB_IN_PSRAM,
#else
        .fb_location = CAMERA_FB_IN_DRAM,
#endif
        .grab_mode = CAMERA_GRAB_LATEST,
    };

    esp_err_t err = esp_camera_init(&cfg);
    if (err != ESP_OK) return err;

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        s->set_vflip(s, CAM_VFLIP);
        s->set_hmirror(s, CAM_HMIRROR);
    }
    return ESP_OK;
}

static camera_fb_t *grab_valid_frame(void)
{
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) return NULL;
    if (fb->format != PIXFORMAT_GRAYSCALE || fb->width != FRAME_W || fb->height != FRAME_H) {
        ESP_LOGE(TAG, "Formato inesperado: %dx%d formato=%d", (int)fb->width, (int)fb->height, (int)fb->format);
        esp_camera_fb_return(fb);
        return NULL;
    }
    return fb;
}

/* ===================== DEPURACION: VISTA ASCII ===================== */
#if DEBUG_ASCII
static void print_ascii(const uint8_t *img)
{
    static const char ramp[] = " .:-=+*#%@";
    const int cw = 4, ch = 6;
    char line[FRAME_W / 4 + 1];

    printf("\n--- vista de la camara (A / B = zonas de conteo) ---\n");
    for (int cy = 0; cy < FRAME_H / ch; cy++) {
        for (int cx = 0; cx < FRAME_W / cw; cx++) {
            int v = img[(cy * ch + ch / 2) * FRAME_W + (cx * cw + cw / 2)];
            line[cx] = ramp[v * 9 / 255];
        }
        line[FRAME_W / cw] = '\0';
        printf("%s\n", line);
    }
    for (int cx = 0; cx < FRAME_W / cw; cx++) {
        int px = cx * cw + cw / 2;
        if (px >= zA.x0 && px <= zA.x1) line[cx] = 'A';
        else if (px >= zB.x0 && px <= zB.x1) line[cx] = 'B';
        else line[cx] = '.';
    }
    line[FRAME_W / cw] = '\0';
    printf("%s\n\n", line);
}
#endif

/* ===================== TAREA PRINCIPAL (camara + zonas; NO ejecuta la IA) ===================== */
static void counter_task(void *arg)
{
    esp_err_t err = camera_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Fallo al iniciar la camara: %s (0x%x)", esp_err_to_name(err), err);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Camara iniciada (160x120, escala de grises) | Edge AI=%s (umbral=%.2f)",
             AI_ENABLE ? "ON" : "OFF", AI_THRESHOLD);

#if CONFIG_SPIRAM
    bg = heap_caps_malloc(FRAME_W * FRAME_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    bg = malloc(FRAME_W * FRAME_H * sizeof(uint16_t));
#endif
    snapshot_buf = alloc_img(IMG_BYTES);

    if (!bg || !snapshot_buf) {
        ESP_LOGE(TAG, "Sin memoria para fondo o snapshot");
        vTaskDelete(NULL);
        return;
    }
#if ENABLE_WEB_PREVIEW
    s_preview_buf = alloc_img(IMG_BYTES);
    s_preview_mtx = xSemaphoreCreateMutex();
    if (!s_preview_buf || !s_preview_mtx) {
        ESP_LOGW(TAG, "Visor web sin memoria; continua solo el conteo");
    } else {
        memset(s_preview_buf, 0, IMG_BYTES);
    }
#endif
#if AI_ENABLE
    if (!ai_queue_init()) {
        ESP_LOGE(TAG, "Sin memoria para la cola de la IA");
        vTaskDelete(NULL);
        return;
    }
    xTaskCreatePinnedToCore(ai_task, "ai", 20480, NULL, 4, NULL, 1);
#endif
    zone_init(&zA);
    zone_init(&zB);

    for (int i = 0; i < 20; i++) {
        camera_fb_t *fb = grab_valid_frame();
        if (fb) esp_camera_fb_return(fb);
    }
    if (LOCK_EXPOSURE) {
        sensor_t *s = esp_camera_sensor_get();
        if (s) {
            s->set_exposure_ctrl(s, 0);
            s->set_gain_ctrl(s, 0);
        }
        for (int i = 0; i < 5; i++) {
            camera_fb_t *fb = grab_valid_frame();
            if (fb) esp_camera_fb_return(fb);
        }
    }

    ESP_LOGW(TAG, "Aprendiendo el fondo (deja la escena vacia)...");
    camera_fb_t *fb0;
    while ((fb0 = grab_valid_frame()) == NULL) vTaskDelay(pdMS_TO_TICKS(50));
    bg_load(fb0->buf);
    esp_camera_fb_return(fb0);
    ESP_LOGW(TAG, "Listo. Contando con Edge AI estricto + pendientes...");

    int64_t last_status_ms = 0;
#if DEBUG_ASCII
    int64_t last_ascii_ms = 0;
#endif
    int frames = 0, fps = 0;

    while (1) {
        camera_fb_t *fb = grab_valid_frame();
        if (!fb) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }

        int64_t now = esp_timer_get_time() / 1000;

        if (g_reset_background) {
            bg_load(fb->buf);
            zone_init(&zA); zone_init(&zB);
            clear_snapshot();
            st = ST_IDLE; clear_cnt = 0;
            g_reset_background = false;
            ESP_LOGW(TAG, "Fondo reiniciado");
        }

        zone_eval(&zA, fb->buf, now);
        zone_eval(&zB, fb->buf, now);
        fsm_step(zA.active, zB.active, fb->buf, now);
        zone_update_bg(&zA, fb->buf, now);
        zone_update_bg(&zB, fb->buf, now);

#if ENABLE_WEB_PREVIEW
        // Copia sin espera (timeout=0): si HTTP esta codificando JPEG, la camara salta esta copia y mantiene 13 FPS
        if (s_preview_buf && s_preview_mtx && xSemaphoreTake(s_preview_mtx, 0) == pdTRUE) {
            memcpy(s_preview_buf, fb->buf, IMG_BYTES);
            xSemaphoreGive(s_preview_mtx);
        }
#endif

        frames++;
        if (now - last_status_ms >= 1000) {
            fps = frames; frames = 0; last_status_ms = now;

            portENTER_CRITICAL(&s_cnt_mux);
            int a = g_aforo, e = g_entradas, s = g_salidas;
            int pend_ent = g_pend_entradas, filt = g_ruido_descartado;
            portEXIT_CRITICAL(&s_cnt_mux);

            link_send(LINK_AFORO, a, e, s, pend_ent);
#if AI_ENABLE
            int ia_cola = AI_QUEUE_SLOTS - (int)uxQueueMessagesWaiting(s_free_q);
#else
            int ia_cola = 0;
#endif
            ESP_LOGI(TAG, "A=%2d%%%s B=%2d%%%s | estado=%s | aforo=%d | pend_ent=%d | ia_cola=%d | filtrados=%d | %d fps",
                     zA.pct, zA.active ? "*" : " ", zB.pct, zB.active ? "*" : " ",
                     st_name[st], a, pend_ent, ia_cola, filt, fps);
        }
#if DEBUG_ASCII
        if (now - last_ascii_ms >= DEBUG_ASCII_PERIOD_S * 1000) {
            last_ascii_ms = now;
            print_ascii(fb->buf);
        }
#endif
        esp_camera_fb_return(fb);
    }
}

/* ===================== VISOR WEB DE DEPURACION (CORE 0, SOBRE IP STA) ===================== */
#if ENABLE_WEB_PREVIEW
static httpd_handle_t s_httpd = NULL;

// GET /capture -> Codifica en JPEG la ultima copia de s_preview_buf sin tocar el driver de camara
static esp_err_t capture_handler(httpd_req_t *req)
{
    if (!s_preview_buf || !s_preview_mtx) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    uint8_t *jpg_buf = NULL;
    size_t jpg_len = 0;
    bool ok = false;

    if (xSemaphoreTake(s_preview_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        ok = fmt2jpg(s_preview_buf, IMG_BYTES, FRAME_W, FRAME_H, PIXFORMAT_GRAYSCALE, 80, &jpg_buf, &jpg_len);
        xSemaphoreGive(s_preview_mtx);
    }

    if (!ok || !jpg_buf) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    esp_err_t res = httpd_resp_send(req, (const char *)jpg_buf, jpg_len);
    free(jpg_buf);
    return res;
}

// GET /status -> Estado instantaneo de zonas A/B y contadores para calibracion
static esp_err_t status_handler(httpd_req_t *req)
{
    portENTER_CRITICAL(&s_cnt_mux);
    int a = g_aforo, pend = g_pend_entradas, filt = g_ruido_descartado;
    portEXIT_CRITICAL(&s_cnt_mux);

    int pA = zA.pct, pB = zB.pct;
    bool aA = zA.active, aB = zB.active;
    st_t cur_st = st;
    const char *st_s = (cur_st >= ST_IDLE && cur_st <= ST_WAIT_CLEAR) ? st_name[cur_st] : "?";

    char json[192];
    snprintf(json, sizeof(json),
             "{\"a\":%d,\"a_act\":%s,\"b\":%d,\"b_act\":%s,\"st\":\"%s\",\"aforo\":%d,\"pend\":%d,\"filt\":%d}",
             pA, aA ? "true" : "false", pB, aB ? "true" : "false", st_s, a, pend, filt);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

// GET /reset_bg -> Fuerza reaprendizaje del fondo tras mover la banda deslizante
static esp_err_t reset_bg_handler(httpd_req_t *req)
{
    g_reset_background = true;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "OK: Fondo reiniciado");
}

// GET / -> Visor 3x (480x360) con guias Zona A / Zona B sincronizadas con ROI_Y0..ROI_Y1
static esp_err_t index_handler(httpd_req_t *req)
{
    static char html[2048];
    snprintf(html, sizeof(html),
        "<!DOCTYPE html><html><head><meta charset='utf-8'><title>ESP-EYE Debug</title><style>"
        "body{font-family:sans-serif;text-align:center;background:#1e1e1e;color:#eee;}"
        ".box{position:relative;display:inline-block;width:480px;height:360px;border:2px solid #888;}"
        "#cam{width:480px;height:360px;image-rendering:pixelated;display:block;}"
        ".z{position:absolute;box-sizing:border-box;pointer-events:none;font-weight:bold;font-size:13px;}"
        "#zA{left:%dpx;top:%dpx;width:%dpx;height:%dpx;border:2px dashed #00e676;color:#00e676;}"
        "#zB{left:%dpx;top:%dpx;width:%dpx;height:%dpx;border:2px dashed #ff9100;color:#ff9100;}"
        ".on{border-style:solid!important;border-width:3px!important;background:rgba(255,255,255,0.14);}"
        "#info{font-family:monospace;font-size:15px;margin:10px;}"
        "button{padding:7px 14px;margin:6px;font-size:14px;cursor:pointer;}"
        "</style></head><body>"
        "<h3>ESP-EYE Visor Live (160x120) — ROI Y=[%d..%d]</h3>"
        "<div class='box'><img id='cam'><div id='zA' class='z'>ZONA A</div><div id='zB' class='z'>ZONA B</div></div>"
        "<div id='info'>Conectando...</div>"
        "<button onclick='live=!live;this.innerText=live?\"Pausar\":\"Reanudar\";if(live)next();'>Pausar</button>"
        "<button onclick='fetch(\"/reset_bg\").then(r=>r.text()).then(t=>document.getElementById(\"msg\").innerText=t)'>Reiniciar fondo</button>"
        "<p id='msg' style='font-size:12px;color:#aaa;'>Solo depuracion: poner ENABLE_WEB_PREVIEW=0 para la defensa final.</p>"
        "<script>"
        "let live=true;const img=document.getElementById('cam');"
        "function next(){if(live)img.src='/capture?t='+Date.now();}"
        "img.onload=()=>setTimeout(next,300);img.onerror=()=>setTimeout(next,800);next();"
        "setInterval(()=>{if(!live)return;fetch('/status').then(r=>r.json()).then(d=>{"
        "document.getElementById('zA').className='z'+(d.a_act?' on':'');"
        "document.getElementById('zB').className='z'+(d.b_act?' on':'');"
        "document.getElementById('info').innerText=`A=${d.a}%%${d.a_act?'*':''} | B=${d.b}%%${d.b_act?'*':''} | ${d.st} | aforo=${d.aforo} | pend=${d.pend} | filt=${d.filt}`;"
        "}).catch(()=>{});},350);"
        "</script></body></html>",
        ZONE_A_X0 * 3, ROI_Y0 * 3, (ZONE_A_X1 - ZONE_A_X0 + 1) * 3, (ROI_Y1 - ROI_Y0 + 1) * 3,
        ZONE_B_X0 * 3, ROI_Y0 * 3, (ZONE_B_X1 - ZONE_B_X0 + 1) * 3, (ROI_Y1 - ROI_Y0 + 1) * 3,
        ROI_Y0, ROI_Y1);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static void start_web_preview(void)
{
    if (s_httpd) return;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size       = 8192; // Ampliado para evitar stack overflow en fmt2jpg()
    config.core_id          = 0;    // Core 0 (con Wi-Fi): no compite con camara/IA en Core 1
    config.lru_purge_enable = true; // Libera sockets inactivos automaticamente

    if (httpd_start(&s_httpd, &config) == ESP_OK) {
        httpd_uri_t u_idx = { .uri = "/",         .method = HTTP_GET, .handler = index_handler };
        httpd_uri_t u_cap = { .uri = "/capture",  .method = HTTP_GET, .handler = capture_handler };
        httpd_uri_t u_st  = { .uri = "/status",   .method = HTTP_GET, .handler = status_handler };
        httpd_uri_t u_bg  = { .uri = "/reset_bg", .method = HTTP_GET, .handler = reset_bg_handler };
        httpd_register_uri_handler(s_httpd, &u_idx);
        httpd_register_uri_handler(s_httpd, &u_cap);
        httpd_register_uri_handler(s_httpd, &u_st);
        httpd_register_uri_handler(s_httpd, &u_bg);
    }
}
#endif

/* ===================== WIFI (canal del router para ESP-NOW + visor opcional) ===================== */
#define WIFI_SSID "SBC"
#define WIFI_PASS "SBCwifi$"

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        esp_wifi_connect();
    }
#if ENABLE_WEB_PREVIEW
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        start_web_preview();
        ESP_LOGW(TAG, ">>> Visor web activo en: http://" IPSTR "/", IP2STR(&ev->ip_info.ip));
    }
#endif
}

static void wifi_sta_start(void)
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
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
#if ENABLE_WEB_PREVIEW
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));
#endif
    wifi_config_t wc = { .sta = { .ssid = WIFI_SSID, .password = WIFI_PASS } };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
}

void app_main(void)
{
    wifi_sta_start();
    link_start(on_link);
    // Core 1: camara + IA; Core 0: Wi-Fi + ESP-NOW + visor HTTP (si ENABLE_WEB_PREVIEW=1)
    xTaskCreatePinnedToCore(counter_task, "aforo", 6144, NULL, 5, NULL, 1);
}
