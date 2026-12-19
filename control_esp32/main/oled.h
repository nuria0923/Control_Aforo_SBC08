/* Driver minimo para OLED monocromo 128x64 con SSD1306/SSD1315 (p. ej. GME12864-77) por I2C.
 * Comparte el bus I2C_NUM_0 con el IQS333: iqs333_init() debe haberse llamado antes (instala el driver).
 * Framebuffer de 1 KB en RAM; cada llamada de dibujo envia solo las paginas modificadas.
 * Color: 0 = pixel apagado (OLED_NEGRO), distinto de 0 = pixel encendido (OLED_BLANCO).
 * Texto con fuente 5x7 (solo MAYUSCULAS, cifras y  ! % - . / : ). */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define OLED_W 128
#define OLED_H 64

#define OLED_NEGRO    0
#define OLED_BLANCO   1

void oled_pins_init(void);                 // prepara el mutex (no hay pines de alimentacion que gobernar)
void oled_power_on(void);                  // detecta el panel, lo inicializa y lo enciende
void oled_power_off(void);                 // display off (consumo minimo); la RAM se pierde al reiniciar
bool oled_is_on(void);
void oled_fill_rect(int x, int y, int w, int h, uint16_t color);
void oled_clear(uint16_t color);
void oled_text(int x, int y, const char *s, int scale, uint16_t fg, uint16_t bg);   // scale 1..5
int  oled_text_width(const char *s, int scale);
