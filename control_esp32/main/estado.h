/* Estado compartido entre la logica de control (main.c) y ThingsBoard (tb.c) */
#pragma once
#include <stdbool.h>

extern volatile int  g_aforo;          // llega de la placa contador
extern volatile int  g_entradas;
extern volatile int  g_salidas;
extern volatile int  g_pendientes;     // entradas pendientes de confirmacion IA (solo seguridad cierre/sleep)
extern volatile int  g_aforo_max;      // atributo compartido de ThingsBoard
extern volatile bool g_puerta_cerrada; // true = cerrada/bloqueada
extern volatile bool g_led_on;       // estado real del LED
extern volatile bool g_led_auto;     // true = lo decide el LDR; false = lo decide el administrador
extern volatile bool g_led_manual;   // estado pedido por el administrador (solo vale con g_led_auto = false)
extern volatile bool g_contador_ok;    // false si la placa contador lleva tiempo sin comunicar
extern volatile bool g_emergencia;     // true tras una apertura de emergencia por touchpad
extern volatile int  g_luz;            // media del LDR (0-4095, mas alto = mas luz)

bool app_puerta_set(bool cerrar, const char **motivo);
void app_aforo_reset(void);
void app_led_set(bool encendido);     // modo manual: fuerza el LED
void app_led_auto(bool automatico);   // true: vuelve al control por LDR
