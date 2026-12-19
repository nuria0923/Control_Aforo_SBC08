/*
 * PLACA 2 (ESP32 con pines): reparto de pines.
 * Se evitan los pines de arranque (0, 2, 12, 15) y los solo-entrada (34-39) para salidas.
 * Si cambiais un pin, cambiadlo aqui y en el cableado.
 */
#pragma once
#include "driver/adc.h"

#define PIN_LDR_CH         ADC1_CHANNEL_4   // GPIO32. Divisor: 3V3 - LDR - GPIO32 - R fija 10k - GND
#define PIN_LED            26               // LED blanco + resistencia 100-220 ohm a GND
#define PIN_I2C_SDA        21               // IQS333 (touchpad) - SDA
#define PIN_I2C_SCL        22               // IQS333 (touchpad) - SCL
#define PIN_RDY            27               // IQS333 - RDY (ventana de comunicacion, activo a nivel bajo)
#define PIN_RELE           25               // senal del rele shield
#define PIN_SERVO          13               // senal del servo SG90 (alimentar a 5 V)
#define PIN_ZUMBADOR       33               // zumbador (mejor con transistor)
#define PIN_BTN_EMERG      14               // pulsador de emergencia entre GPIO14 y GND (pull-up interno). GPIO RTC: despierta del deep sleep

// OLED monocromo 128x64 (GME12864-77, SSD1315) por I2C: VDD a 3V3, GND, SCK -> GPIO22, SDA -> GPIO21.
// Comparte el bus con el IQS333 (direcciones distintas: OLED 0x3C/0x3D, IQS333 0x64..0x67).
#define USE_OLED           1
#define OLED_I2C_ADDR      0x3C             // si no responde, el driver prueba tambien 0x3D
#define OLED_GIRAR         1                // 1: imagen girada 180 grados. Si sale al reves, poned 0
#define OLED_CONTRASTE     0xCF             // 0x00..0xFF. Bajadlo (p. ej. 0x7F) si deslumbra o se quema

#define IQS333_ADDR        0x64             // direccion I2C por defecto (0x65..0x67 segun OTP)
#define IQS333_USAR_RDY    1
// El chip arranca en modo autocapacitivo; los clicks de MikroE con IQS333 llevan electrodos de tipo proyectado.
// 1 = al arrancar se escribe el modo proyectado + recalibracion. Si no detecta toques, probad con 0.
#define IQS333_FORZAR_PROYECTADO  1
#define IQS333_MASK0       0xFE             // canales CH1..CH7 (CH0 es proximidad y se ignora)
#define IQS333_MASK1       0x03             // canales CH8..CH9
#define RELE_NIVEL_ACTIVO      1    // nivel que activa el rele. Comprobad el shield
#define ZUMBADOR_NIVEL_ACTIVO  1

#define USE_SERVO   1               // cerrojo de demostracion
#define USE_RELE    0               // cerradura electrica a traves del rele
#define RELE_ACTIVADO_ES_CERRADA 1  // 1: rele activado = puerta cerrada. 0: al reves

#define SERVO_US_ABIERTA   2000     // anchura de pulso (us). Calibrad con el montaje real
#define SERVO_US_CERRADA  1000

// LDR: mas luz => valor ADC mas alto con el divisor de arriba. Histeresis para no parpadear
#define LDR_ENCENDER_POR_DEBAJO   2000
#define LDR_APAGAR_POR_ENCIMA     3000
#define LDR_VENTANA               10    // muestras (cada 500 ms) para la media

#define AFORO_MAX_DEFAULT   5
#define LINK_TIMEOUT_MS     15000       // sin mensajes del contador durante este tiempo => contador_ok = false

// ---- DEEP SLEEP ----
#define SLEEP_ESPERA_S      15      // s con puerta cerrada y aforo 0 antes de dormir
#define SLEEP_PERIODO_S     30      // despierta cada X s a mirar si hay RPC pendiente (latencia maxima del mando remoto)
#define SLEEP_VENTANA_MS    12000   // tiempo despierta tras despertar por timer (WiFi + MQTT + recibir RPC)
