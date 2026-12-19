#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Ejecuta la inferencia Edge Impulse (quantized int8) sobre una imagen
 * en escala de grises de 160x120 (QQVGA), aplicando reescalado Squash a 96x96.
 *
 * @param gray_160x120  Puntero al fotograma en escala de grises (19200 bytes)
 * @param threshold     Umbral minimo de confianza para aceptar "Persona" (ej. 0.60f)
 * @param out_score     [opcional] Devuelve la probabilidad de "Persona" (0.0 .. 1.0)
 * @return true si el modelo confirma "Persona" con score >= threshold; false en caso contrario
 */
bool ai_verify_is_persona(const uint8_t *gray_160x120, float threshold, float *out_score);

#ifdef __cplusplus
}
#endif