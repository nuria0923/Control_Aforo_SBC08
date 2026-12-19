/*
 * IQS333 por I2C. Segun la ficha (rev 1.10):
 *  - Direccion I2C 0x64 por defecto (0x65..0x67 segun OTP).
 *  - Solo responde durante la "ventana de comunicacion", que avisa el pin RDY poniendose a nivel BAJO.
 *    Si no se atiende en ~20 ms se pierde la trama (no pasa nada, llega otra).
 *  - Arranca en modo streaming, sensado autocapacitivo y canales CH0..CH3 activos.
 *  - Registro 0x00: producto (54) y version. Registro 0x03: bytes de toque.
 *      byte 0: bit0 = CH0 (PROXIMIDAD, se ignora), bits1..7 = CH1..CH7
 *      byte 1: bits0..1 = CH8..CH9
 *  - Alimentacion 1.8-3.6 V: SOLO 3V3.
 */
#include "driver/i2c.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "pines.h"
#include "iqs333.h"

static const char *TAG = "IQS333";
#define I2C_PORT  I2C_NUM_0

static uint8_t s_addr = IQS333_ADDR;
static int64_t s_ready_ms = 0;      // hasta este instante se ignoran los toques (calibracion ATI)
static int     s_mask = 0;          // ultima mascara de canales tocados (para el log)

static bool wait_rdy(int timeout_ms)
{
#if IQS333_USAR_RDY
    for (int i = 0; i < timeout_ms; i++) {
        if (gpio_get_level(PIN_RDY) == 0) return true;
        vTaskDelay(1);                                  // 1 ms (FreeRTOS a 1000 Hz)
    }
    return false;
#else
    return true;
#endif
}

static esp_err_t read_reg(uint8_t reg, uint8_t *buf, size_t n)
{
    // escritura de la direccion + inicio repetido + lectura + STOP (cierra la ventana)
    return i2c_master_write_read_device(I2C_PORT, s_addr, &reg, 1, buf, n, pdMS_TO_TICKS(50));
}

static void config_proyectado(void)
{
#if IQS333_FORZAR_PROYECTADO
    if (!wait_rdy(300)) { ESP_LOGW(TAG, "Sin ventana de comunicacion para configurar"); return; }
    // Registro 0x08 (ProxSettings): byte0 = 0x16 (valor por defecto 0x06 + REDO_ATI), byte1 = 0x08 (Proj Mode)
    uint8_t cmd[3] = { 0x08, 0x16, 0x08 };
    esp_err_t e = i2c_master_write_to_device(I2C_PORT, s_addr, cmd, sizeof(cmd), pdMS_TO_TICKS(50));
    ESP_LOGW(TAG, "Modo proyectado + recalibracion: %s", e == ESP_OK ? "enviado" : esp_err_to_name(e));
#endif
    s_ready_ms = esp_timer_get_time() / 1000 + 2500;     // el chip se recalibra: ignorar toques unos segundos
}

bool iqs333_init(void)
{
    gpio_config_t rdy = {
        .pin_bit_mask = 1ULL << PIN_RDY, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&rdy);

    i2c_config_t cfg = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = PIN_I2C_SDA, .scl_io_num = PIN_I2C_SCL,
        .sda_pullup_en = GPIO_PULLUP_ENABLE, .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000,
    };
    i2c_param_config(I2C_PORT, &cfg);
    i2c_driver_install(I2C_PORT, cfg.mode, 0, 0, 0);

    for (uint8_t a = 0x64; a <= 0x67; a++) {
        s_addr = a;
        if (!wait_rdy(300)) continue;
        uint8_t id[2] = {0};
        if (read_reg(0x00, id, 2) == ESP_OK) {
            ESP_LOGW(TAG, "IQS333 detectado en 0x%02X (producto=%d, version=%d; lo normal es 54 y 2)",
                     a, id[0], id[1]);
            config_proyectado();
            return true;
        }
    }
    s_addr = IQS333_ADDR;
    ESP_LOGE(TAG, "El IQS333 no responde. Revisa: 3V3, GND, SDA=GPIO%d, SCL=GPIO%d, RDY=GPIO%d",
             PIN_I2C_SDA, PIN_I2C_SCL, PIN_RDY);
    return false;
}

bool iqs333_read_touch(bool *tocado)
{
    static int last = -1;
    if (!wait_rdy(60)) return false;
    uint8_t b[2];
    if (read_reg(0x03, b, 2) != ESP_OK) return false;

    uint8_t t0 = b[0] & IQS333_MASK0;       // ignora CH0 (proximidad)
    uint8_t t1 = b[1] & IQS333_MASK1;
    int now = (t0 << 8) | t1;
    s_mask = now;
    static bool fin_calib = false;
    if (!fin_calib && (esp_timer_get_time() / 1000) >= s_ready_ms) {
        fin_calib = true;
        ESP_LOGW(TAG, "Calibracion terminada. Canales ya activos al terminar: byte0=0x%02X byte1=0x%02X%s",
                 t0, t1, now ? "  <-- con el pad SIN tocar deberia ser 0x00 0x00 (electrodos flotantes? ajusta IQS333_MASK0/1)" : "");
    }
    if (now != last) {
        last = now;
        ESP_LOGI(TAG, "toques: byte0=0x%02X byte1=0x%02X (prox=%d)", t0, t1, b[0] & 1);
    }
    *tocado = (t0 || t1);
    if ((esp_timer_get_time() / 1000) < s_ready_ms) *tocado = false;   // calibrando
    return true;
}

bool iqs333_calibrando(void) { return (esp_timer_get_time() / 1000) < s_ready_ms; }

int iqs333_ultima_mascara(void) { return s_mask; }
