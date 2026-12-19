#pragma once
#include <stdbool.h>

// Arranca WiFi (con portal AP de respaldo), MQTT hacia ThingsBoard.
// Vuelve enseguida: todo corre en tareas propias.
void tb_start(void);

// Pide que se envie la telemetria en cuanto se pueda (no bloquea)
void tb_request_report(void);
// Envia un aviso de texto a ThingsBoard como telemetria {"aviso":"..."} (sin comillas en el texto)
void tb_aviso(const char *msg);
// Devuelve true si el cliente MQTT esta conectado actualmente a ThingsBoard
bool tb_is_connected(void);
