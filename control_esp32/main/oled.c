#include "oled.h"
#include <string.h>
#include <ctype.h>
#include "driver/i2c.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "pines.h"

static const char *TAG = "oled";

#define OLED_I2C_PORT  I2C_NUM_0           // el mismo bus que el IQS333 (lo inicia iqs333_init)
#define OLED_PAGES     (OLED_H / 8)

static SemaphoreHandle_t s_mtx = NULL;
static uint8_t  s_fb[OLED_PAGES][OLED_W];  // bit0 = fila superior de cada pagina de 8 filas
static uint8_t  s_dirty = 0;               // una marca por pagina
static uint8_t  s_addr = OLED_I2C_ADDR;
static bool     s_on = false;
static bool     s_warned = false;
static int64_t  s_next_try_ms = 0;

/* ---------- fuente 5x7 (cada byte = una columna, bit0 arriba) ---------- */
static const char FONT_CHARS[] = " !%-./0123456789:ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static const uint8_t FONT[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5F,0x00,0x00}, {0x23,0x13,0x08,0x64,0x62},
    {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00}, {0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00}, {0x42,0x61,0x51,0x49,0x46},
    {0x21,0x41,0x45,0x4B,0x31}, {0x18,0x14,0x12,0x7F,0x10}, {0x27,0x45,0x45,0x45,0x39},
    {0x3C,0x4A,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03}, {0x36,0x49,0x49,0x49,0x36},
    {0x06,0x49,0x49,0x29,0x1E}, {0x00,0x36,0x36,0x00,0x00},
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36}, {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x41,0x3E}, {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A}, {0x7F,0x08,0x08,0x08,0x7F}, {0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01}, {0x7F,0x08,0x14,0x22,0x41}, {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06}, {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F}, {0x3F,0x40,0x38,0x40,0x3F}, {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43},
};
_Static_assert(sizeof(FONT) / 5 == sizeof(FONT_CHARS) - 1, "FONT y FONT_CHARS no coinciden");

static const uint8_t *glyph(char c)
{
    c = (char)toupper((unsigned char)c);
    const char *p = c ? strchr(FONT_CHARS, c) : NULL;
    return FONT[p ? (p - FONT_CHARS) : 0];
}

/* ---------- I2C ---------- */
static esp_err_t cmd_n(const uint8_t *c, size_t n)         // control byte 0x00 = comandos
{
    uint8_t buf[8];
    if (n > sizeof(buf) - 1) return ESP_ERR_INVALID_SIZE;
    buf[0] = 0x00;
    memcpy(buf + 1, c, n);
    return i2c_master_write_to_device(OLED_I2C_PORT, s_addr, buf, n + 1, pdMS_TO_TICKS(50));
}

static esp_err_t cmd1(uint8_t a)             { return cmd_n(&a, 1); }
static esp_err_t cmd2(uint8_t a, uint8_t b)  { uint8_t c[2] = { a, b }; return cmd_n(c, 2); }

static void flush_dirty(void)                // envia solo las paginas cambiadas (cada una ~12 ms a 100 kHz)
{
    for (int p = 0; p < OLED_PAGES; p++) {
        if (!(s_dirty & (1 << p))) continue;
        uint8_t pre[3] = { (uint8_t)(0xB0 + p), 0x00, 0x10 };      // pagina, columna 0 (baja y alta)
        if (cmd_n(pre, 3) != ESP_OK) return;
        uint8_t buf[OLED_W + 1];
        buf[0] = 0x40;                                             // control byte 0x40 = datos
        memcpy(buf + 1, s_fb[p], OLED_W);
        if (i2c_master_write_to_device(OLED_I2C_PORT, s_addr, buf, sizeof(buf), pdMS_TO_TICKS(100)) != ESP_OK) return;
        s_dirty &= ~(1 << p);
    }
}

static inline void px(int x, int y, bool on)
{
    if (x < 0 || y < 0 || x >= OLED_W || y >= OLED_H) return;
    uint8_t m = 1 << (y & 7);
    if (on) s_fb[y >> 3][x] |= m; else s_fb[y >> 3][x] &= ~m;
    s_dirty |= 1 << (y >> 3);
}

static void fill_fb(int x, int y, int w, int h, uint16_t c)
{
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++) px(i, j, c != 0);
}

static inline void lock(void)   { if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY); }
static inline void unlock(void) { if (s_mtx) xSemaphoreGive(s_mtx); }

/* ---------- API ---------- */
void oled_pins_init(void)
{
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
}

void oled_power_on(void)
{
    lock();
    int64_t now = esp_timer_get_time() / 1000;
    if (s_on || now < s_next_try_ms) { unlock(); return; }

    // Direccion tipica 0x3C (algunos modulos 0x3D). Se prueba con un "display off"
    static const uint8_t cand[] = { OLED_I2C_ADDR, 0x3C, 0x3D };
    bool found = false;
    for (size_t i = 0; i < sizeof(cand); i++) {
        s_addr = cand[i];
        if (cmd1(0xAE) == ESP_OK) { found = true; break; }
    }
    if (!found) {
        s_next_try_ms = now + 3000;                       // reintenta cada 3 s sin saturar el log
        if (!s_warned) {
            s_warned = true;
            ESP_LOGE(TAG, "La OLED no responde. Revisa: 3V3, GND, SDA=GPIO%d, SCL=GPIO%d, direccion 0x3C/0x3D",
                     PIN_I2C_SDA, PIN_I2C_SCL);
        }
        unlock();
        return;
    }
    s_warned = false;

    cmd2(0xD5, 0x80);                 // reloj
    cmd2(0xA8, 0x3F);                 // multiplex 64
    cmd2(0xD3, 0x00);                 // offset vertical 0
    cmd1(0x40);                       // linea inicial 0
    cmd2(0x8D, 0x14);                 // bomba de carga interna ON (genera la alta tension del panel)
    cmd2(0x20, 0x02);                 // direccionamiento por paginas
#if OLED_GIRAR
    cmd1(0xA1); cmd1(0xC8);           // imagen girada 180 grados
#else
    cmd1(0xA0); cmd1(0xC0);
#endif
    cmd2(0xDA, 0x12);                 // pines COM
    cmd2(0x81, OLED_CONTRASTE);       // contraste
    cmd2(0xD9, 0xF1);                 // precarga
    cmd2(0xDB, 0x40);                 // Vcomh
    cmd1(0xA4);                       // muestra la RAM
    cmd1(0xA6);                       // no invertido

    memset(s_fb, 0, sizeof(s_fb));
    s_dirty = 0xFF;
    flush_dirty();                    // pantalla en negro antes de encender
    cmd1(0xAF);                       // display on
    s_on = true;
    ESP_LOGI(TAG, "OLED encendido (SSD1306/SSD1315, 0x%02X)", s_addr);
    unlock();
}

void oled_power_off(void)
{
    lock();
    if (!s_on) { unlock(); return; }
    s_on = false;
    cmd1(0xAE);                       // display off
    cmd2(0x8D, 0x10);                 // bomba de carga OFF
    ESP_LOGI(TAG, "OLED apagado");
    unlock();
}

bool oled_is_on(void) { return s_on; }

void oled_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    lock();
    if (s_on) { fill_fb(x, y, w, h, color); flush_dirty(); }
    unlock();
}

void oled_clear(uint16_t color) { oled_fill_rect(0, 0, OLED_W, OLED_H, color); }

int oled_text_width(const char *s, int scale) { return (int)strlen(s) * 6 * scale; }

void oled_text(int x, int y, const char *s, int sc, uint16_t fg, uint16_t bg)
{
    if (sc < 1) sc = 1;
    if (sc > 5) sc = 5;
    lock();
    if (!s_on) { unlock(); return; }
    int cw = 6 * sc, ch = 8 * sc;
    for (; *s; s++, x += cw) {
        if (x < 0 || x + cw > OLED_W || y < 0 || y + ch > OLED_H) break;
        const uint8_t *g = glyph(*s);
        fill_fb(x, y, cw, ch, bg);                              // celda de fondo
        for (int gx = 0; gx < 5; gx++)
            for (int gy = 0; gy < 7; gy++)
                if ((g[gx] >> gy) & 1) fill_fb(x + gx * sc, y + gy * sc, sc, sc, fg);
    }
    flush_dirty();
    unlock();
}
