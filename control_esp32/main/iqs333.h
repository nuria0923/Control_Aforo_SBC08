/* Driver minimo del IQS333 (Azoteq, controlador tactil capacitivo por I2C) */
#pragma once
#include <stdbool.h>

// Inicia I2C y busca el chip (0x64..0x67). false si no responde (se puede seguir llamando a read_touch).
bool iqs333_init(void);
// Lee una trama de toques. true = trama valida (rellena *tocado). false = sin datos: conserva el estado anterior.
bool iqs333_read_touch(bool *tocado);
// true mientras el chip se recalibra tras el arranque (los toques se ignoran).
bool iqs333_calibrando(void);
// Ultima mascara de canales tocados (byte0 << 8 | byte1, ya filtrada con IQS333_MASK0/1). Sirve para el log.
int iqs333_ultima_mascara(void);
