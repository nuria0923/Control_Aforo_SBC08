# Sistema de Control de Aforo con Dos Placas (ESP-EYE + ESP32)

**Sistemas Basados en Computador (SBC) · Grado en Ingeniería de Computadores**  
ETSI Sistemas Informáticos · Universidad Politécnica de Madrid

## 1. Grupo: SBC08 
**Espacio de trabajo:** [Espacio de trabajo SharePoint](https://upm365.sharepoint.com/:f:/s/SBC26M08/IgAucDQ8h8UKTLcB6jGrmz9zAZ7rb3AqLWkzjNVDPx4K1bs?e=ifIlLX)

| Miembro | Nombre y apellidos |
| --- | --- |
| 1 | ZESHENG CAI |
| 2 | JIAYI LIU |
| 3 | STEVEN WEI ZHANG XIA |
| 4 | YI ZHOU |

## 2. Objetivo del proyecto

Desarrollar un sistema de control de aforo para una sala con una puerta utilizando **dos placas ESP32** comunicadas por **ESP-NOW**:

- **Placa 1 — Contador (`ESP-EYE`):** cámara en escala de grises (`160×120`, ~13 FPS) que detecta cruces bidireccionales entre dos zonas (`A` y `B`) mediante sustracción de fondo y los valida con una red neuronal **MobileNetV2** cuantizada a `int8` entrenada en **Edge Impulse** (`SBC_Aforo_M08_Lab`) para distinguir **«Persona»** frente a **«Ruido»**.
- **Placa 2 — Control (`ESP32`):** recibe el aforo y gestiona el cerrojo/puerta (servo SG90), iluminación automática (LED + LDR con histéresis), pantalla OLED (`SSD1315`), zumbador, touchpad capacitivo (`IQS333`), pulsador de emergencia y conexión **MQTT** con **ThingsBoard Cloud** (telemetría, atributo `aforo_max` y comandos RPC).

**Prioridades de diseño:** seguridad (nunca encerrar a nadie, apertura inmediata en emergencia), privacidad ( sin vídeo en la nube y borrado de imágenes en RAM/PSRAM tras usarse) y bajo consumo (*deep sleep* con sala vacía y cerrada).

## 3. Prototipo final

![Montaje real del prototipo](docs/img/prototipo1.jpg)
![Montaje real del prototipo 2](docs/img/prototipo2.jpg)
![Montaje real del prototipo 3](docs/img/prototipo3.jpg)

*[Incluir la fotografía que mejor ilustre el montaje con la ESP-EYE y la placa de control ESP32.]*

## 4. Lista de componentes (Bill of Materials, BOM)

| Componente / modelo | Fabricante | Ref. fabricante | Cantidad | Función | Proveedor |
| --- | --- | --- | ---: | --- | --- |
| ESP-EYE | Espressif | — | 1 | Placa 1: captura de cámara, visión clásica e inferencia Edge AI | [Inventario SBC] |
| ESP32 (placa de desarrollo con pines) | Espressif / Genérico | — | 1 | Placa 2: control de puerta, periféricos, MQTT y ThingsBoard | [Inventario SBC] |
| Servo SG90 | TowerPro* | — | 1 | Actuador de puerta / cerrojo de demostración (5 V) | [Inventario SBC] |
| Pantalla OLED 128×64 (`SSD1315`, GME12864-77) | Genérico | — | 1 | Visualización de aforo, barra y estado (I²C) | [Inventario SBC] |
| Touchpad capacitivo `IQS333` | Azoteq | IQS333 | 1 | Activación manual de emergencia (I²C + RDY) | [Inventario SBC] |
| Fotorresistencia (LDR) + resistencia 10 kΩ | Genérico | — | 1 | Detección de luz ambiente (ADC) | [Inventario SBC] |
| LED blanco + resistencia 100–220 Ω | Genérico | — | 1 | Iluminación automática / manual | [Inventario SBC] |
| Zumbador | Genérico | — | 1 | Alertas acústicas (aviso, exceso de aforo, emergencia) | [Inventario SBC] |
| Pulsador de emergencia | Genérico | — | 1 | Apertura de emergencia y despertar de *deep sleep* (EXT0) | [Inventario SBC] |

## 5. Arquitectura del sistema

### 5.1. Arquitectura de despliegue y componentes

![Arquitectura del sistema de aforo](docs/diagrama_bloques.svg)

Distribución física y lógica en dos nodos ESP32 conectados a la red local y a la nube:

- **ESP-EYE (`contador_eye`):** cámara OV2640 en escala de grises (`160×120`), detección de movimiento con fondo adaptativo y zonas `A`/`B`, validación con **Edge AI** (`MobileNetV2 96×96 int8`) y enlace **ESP-NOW** (`link.c`).
- **ESP32 (`control_esp32`):** enlace **ESP-NOW** (`link.c`), lógica de control (aforo, puerta y cierre seguro), cliente **ThingsBoard** (Wi-Fi + MQTT) y periféricos: sensores (`Touchpad IQS333`, pulsador de emergencia, `LDR`), actuadores (`Servo SG90`, LED blanco, zumbador) y pantalla (`OLED SSD1315`).
- **Red y nube:** router Wi-Fi (`SSID SBC`) enlazando por `WiFi` al control y por `MQTT 1883` a **ThingsBoard Cloud** (dashboard, RPC y atributos), con acceso del **Administrador**.

### 5.2. Diagrama de actividad del sistema

![Diagrama de actividad del sistema](docs/diagrama_actividad.png)

Flujo coordinado entre los tres carriles:

- **ESP-EYE · contador:** arranca cámara, Wi-Fi y ESP-NOW, aprende el fondo, captura fotogramas (`~13 FPS`), evalúa las zonas `A` y `B` (`|frame - fondo| > 30`), encola cruces (`pendientes +1` en entradas), valida con **Edge AI** (`MobileNetV2 96×96 int8`, umbral `≥ 0,60`), actualiza `aforo ±1` o descarta como ruido, borra las imágenes con `memset` y envía estado por **ESP-NOW** (cada 1 s).
- **ESP32 · control:** arranca con puerta abierta y verifica el RPC `setPuerta(true)` (`contador_ok`, `aforo = 0` y `pendientes = 0`) antes de cerrar o rechazar. Si está cerrada, vacía y sin emergencia durante `15 s`, entra en **deep sleep** con despertar por temporizador (`30 s`, ventana `12 s`) o pulsador `EXT0`. Al recibir ESP-NOW, alerta si `aforo > máximo` (2 pitidos, OLED parpadeando y aviso) y publica telemetría.
- **ThingsBoard · administrador:** envía el RPC `setPuerta(true)` y recibe en el dashboard el estado de la puerta, avisos y telemetría.

### 5.3. Máquinas de estados del firmware

| Contador (`ESP-EYE`) | Control (`ESP32`) |
| --- | --- |
| ![Máquina de estados del cruce A/B](docs/estado_contador.svg) | ![Estados de la placa de control ESP32](docs/estado_control.svg) |

- **Cruce `A/B` (`contador_eye`):** transiciones entre `LIBRE` (`ST_IDLE`), `A_PRIMERO`, `B_PRIMERO` (actualizando el *snapshot* del pico y descartando tras `> 4 s`) y `ESPERA` (`ST_WAIT_CLEAR`, rearme tras 3 fotogramas inactivos, `≈ 0,23 s`).
- **Control (`ESP32`):** transiciones entre `ARRANQUE`, `OPERACIÓN NORMAL` (`PUERTA ABIERTA` / `PUERTA CERRADA` con reapertura si hay ocupante `> 2 s`), `EMERGENCIA` (apertura inmediata, pitido de `1,2 s`), `MODO AHORRO` (ventana `12 s`) y `DEEP SLEEP` (servo sin pulsos y pines retenidos), con la condición transversal de `contador_ok = false` tras `15 s` sin ESP-NOW.

### 5.4. Parámetros técnicos del firmware

| Parámetro | Valor configurado | Referencia |
| --- | --- | --- |
| ESP-IDF | `5.3.1` | SDK / entorno Windows |
| Identificador de grupo / proyecto | `0x0008` (`dos_placas_v14`) | `link.h` |
| Cámara (ESP-EYE) | `160×120` QQVGA, escala de grises, ~13 FPS, XCLK 20 MHz | `contador_eye/main/main.c` |
| Zonas de conteo y ROI | `A`: x 20–60, `B`: x 100–140, filas 40–110 (`PIX_THRESHOLD = 30`) | `contador_eye/main/main.c` |
| Histéresis zonas A/B | `ON ≥ 12%` (2 frames), `OFF ≤ 8%`, `STUCK_MS = 3500`, `PAIR_TIMEOUT_MS = 4000` | `contador_eye/main/main.c` |
| Modelo IA (Edge Impulse) | MobileNetV2 (`α=0,35`), `96×96` gris `int8`, EON + ESP-NN, `AI_THRESHOLD = 0,60` | `contador_eye/components/edge_ai/` |
| Cola de IA | 8 huecos × 2 imágenes (`≈307 KB` en PSRAM) | `contador_eye/main/main.c` |
| Arena del modelo | hasta `256 326 B` (PSRAM) | `edge_ai` |
| Enlace ESP-NOW | `LINK_MAGIC = 0xAF`, `LINK_GRUPO = 0x0008`, 14 bytes, `LINK_TIMEOUT_MS = 15000` | `link.c` / `link.h` |
| Aforo máximo por defecto | `5` (rango remoto `1–1000`, alarma estricta `aforo > max`) | `control_esp32/main/pines.h` |
| Servo SG90 | PWM 50 Hz, 14 bits: `1000 µs` cerrada / `2000 µs` abierta | `control_esp32/main/pines.h` |
| Histéresis LDR / LED | Media de 10 muestras (5 s); enciende `< 2000`, apaga `> 3000` | `control_esp32/main/pines.h` |
| Deep sleep | Espera `15 s`, timer `30 s`, ventana despierta `12 s` | `control_esp32/main/pines.h` |
| Particiones `contador_eye` | Flash 4 MB, `factory` 3 MB (binario ≈1,4 MB), sin OTA | `contador_eye/partitions.csv` |
| Particiones `control_esp32` | `nvs` 24 KB, `otadata` 8 KB, `ota_0`/`ota_1` de 1,69 MB (`0x180000`) | `control_esp32/partitions.csv` |

## 6. Diseño electrónico y conexiones

### 6.1. Circuito esquemático

![Esquema de conexiones ESP32 y periféricos](docs/circuito_esquematico.jpeg)

### 6.2. Pinout de conexiones

**Placa 1 — ESP-EYE (`contador_eye`)**

| Señal cámara | GPIO | Señal cámara | GPIO |
| --- | :---: | --- | :---: |
| `XCLK` | 4 | `D0` | 34 |
| `SIOD` | 18 | `D1` | 13 |
| `SIOC` | 23 | `D2` | 14 |
| `VSYNC` | 5 | `D3` | 35 |
| `HREF` | 27 | `D4` | 39 |
| `PCLK` | 25 | `D5`–`D7` | 38, 37, 36 |

**Placa 2 — ESP32 (`control_esp32`)**

| Pin ESP32 | Componente | Señal / función | Notas |
| --- | --- | --- | --- |
| `GPIO32` | LDR (`ADC1_CH4`) | Entrada analógica | Divisor 3V3 – LDR – GPIO32 – 10 kΩ – GND (12 bits, 11 dB) |
| `GPIO26` | LED blanco | Salida digital | Con resistencia 100–220 Ω a GND |
| `GPIO21` / `GPIO22` | OLED + IQS333 | I²C `SDA` / `SCL` | Bus único `I2C_NUM_0` a 100 kHz (OLED `0x3C`/`0x3D`, IQS333 `0x64`–`0x67`) |
| `GPIO27` | IQS333 | `RDY` | Activo a nivel bajo (ventana de ~20 ms) |
| `GPIO13` | Servo SG90 | PWM LEDC | `USE_SERVO = 1` (alimentar a 5 V) |
| `GPIO25` | Relé (opcional) | Salida digital | `USE_RELE = 0` |
| `GPIO33` | Zumbador | Salida digital | Activo a nivel alto |
| `GPIO14` | Pulsador emergencia | Entrada RTC | A GND con pull-up interno; despierta de *deep sleep* (EXT0, nivel 0) |

## 7. Casos de uso y vídeos demostrativos ?

**🎬 [Vídeo general del proyecto](https://upm365.sharepoint.com/:v:/s/SBC26M08/IQC6ixCVFKDvQrywLNouXGDVAU9O-y82jJA4nZQCQzPVyYU?e=fsk0bI)**

| ID | Caso de uso | Acción del usuario o evento | Resultado esperado | Vídeo (MM:SS) | Evidencia visual |
| --- | --- | --- | --- | :---: | --- |
| CU-01 | Conteo validado con Edge AI | Pasar una persona `A→B` (o `B→A`) | Se encola, la IA confirma `PERSONA`, actualiza `aforo`, OLED y ThingsBoard | [00:20]-[00:50] | [Sí] |
| CU-02 | Entrada y salida seguidas |Pasar 2 personas seguidas `A→B` (o `B→A`)| Se encola dos personas, la IA confirma `PERSONA`, actualiza `aforo`, OLED y ThingsBoard | [00:52]-[1:07] | [Sí] |
| CU-03 | Filtrado de ruido | Mover un objeto por las zonas | La IA clasifica `RUIDO`; no altera el aforo y suma a `filtrados` | [1:08]-[1:35] | [Sí] |
| CU-04 | Cierre con aforo=0 | Enviar RPC `setPuerta: true` con aforo=0 | Cierra la puerta con éxito | [2:01]-[2:04] | [Sí] |
| CU-05 | Alerta de aforo máximo | Superar `aforo_max` (por defecto 5) | 2 pitidos, OLED parpadea `AFORO EXCEDIDO` y ThingsBoard recibe aviso | [2:04]-[2:34] | [Sí] |
| CU-06 | Cierre seguro | Enviar RPC `setPuerta: true` con gente o pendientes | Se rechaza, suena `BUZ_AVISO` y se envía motivo; con sala vacía se cierra | [2:35]-[2:40] | [Sí] |
| CU-07 | Limpiae emergencia | Tocar IQS333 y dejar la sala vacía después | Desaparece el mensaje `EMERGENCIA` en la OLED | [2:46]-[3:10] | [Sí] |
| CU-08 | *Deep sleep* y despertar | Esperar 15 s con puerta cerrada y aforo 0 | Apaga OLED y duerme; despierta cada 30 s (ventana 12 s) o por pulsador EXT0 | [3:12]-[3:21] | [Sí] |
| CU-09 | despertar del *Deep sleep* | Tocar el pulsador | despierta por pulsador EXT0 | [3:23]-[3:34] | [Sí] |
| CU-10 | LED manual | Enviar RPC `setLed: true` | Enciende el LED | [3:55]-[4:00] | [Sí] |
| CU-11 | LED automático | Enviar RPC `setLedAuto: true` | Enciende LED si hay oscuridad;si no, lo apaga | [4:01]-[4:17] | [Sí] |
| CU-12 | Conflicto LED manual/automático | Enviar RPC `setLed: true` y Enviar RPC `setLedAuto: true`| Obedece al RPC del comando LED manual | [4:18]-[4:25] | [Sí] |
## 8. EVIDENCIAS sobre implementación de los retos de la asignatura

**Sí** significa que la funcionalidad se describe como implementada; **No*** indica que no consta su implementación; **Parcial*** indica que solo está preparada la base.

| Funcionalidad | ¿Implementado? | Descripción / evidencia |
| --- | :---: | --- |
| Sensores | Sí | Cámara `ESP-EYE` (`160×120` gris), LDR (`ADC1_CH4`), touchpad `IQS333` (I²C) y pulsador de emergencia (`GPIO14`) |
| Actuadores | Sí | Servo SG90 (puerta), LED blanco, zumbador y pantalla OLED `SSD1315` (`128×64`)  |
| Plataforma IoT | Sí | ThingsBoard Cloud (`eu.thingsboard.cloud:1883`) mediante MQTT QoS 1 (CU-01, |
| ↳ Paneles de monitorización de datos | Sí | 12 claves de telemetría + avisos de texto (sin imágenes) |
| ↳ Alarmas y reglas | Sí | `aforo_excedido`, `emergencia`, `contador_ok` y avisos de cierre rechazado |
| Punto de acceso para configurar Wi-Fi y/u otros parámetros | Sí | Portal AP de respaldo `AFORO_CONTROL_8` (`192.168.4.1`) tras 10 reintentos fallidos (no persistente en NVS) |
| Telegram unidireccional | No* | No consta en el firmware analizado |
| Telegram bidireccional | No* | No consta en el firmware analizado |
| Bluetooth | No* | No se utiliza; el enlace entre placas es **ESP-NOW** |
| Actualización remota de firmware (OTA) | No* | `control_esp32` reserva particiones `ota_0`/`ota_1`, sin lógica OTA activa |
| Estrategias de ahorro de consumo | Sí | *Deep sleep* (timer `30 s`, ventana despierta `12 s`, despertar `EXT0` en `GPIO14`), retención de pines y OLED apagada |

### 8.0. Trazabilidad de los retos en el código fuente  

| Funcionalidad | Implementación documentada | Evidencia |
| --- | --- | --- |
| Sensores, visión clásica y cola IA | [`contador_eye/main/main.c`](contador_eye/main/main.c) | CU-01, CU-02, CU-03 |
| Inferencia Edge AI (`MobileNetV2` int8) | [`contador_eye/components/edge_ai/ai_verify.cpp`](contador_eye/components/edge_ai/ai_verify.cpp) | CU-01, CU-02, CU-03 |
| Enlace entre placas ESP-NOW | `link.c` / `link.h` (idénticos en ambas placas) | CU-01, CU-02, CU-04, CU-05 |
| Control de puerta, emergencia, LDR y *deep sleep* | [`control_esp32/main/main.c`](control_esp32/main/main.c), [`control_esp32/main/pines.h`](control_esp32/main/pines.h) | CU-04, CU-05, CU-06, CU-07, CU-08, CU-09, CU-10, CU-11, CU-12|
| Touchpad capacitivo IQS333 | [`control_esp32/main/iqs333.c`](control_esp32/main/iqs333.c) | CU-07 |
| Pantalla OLED SSD1315 (páginas sucias) | [`control_esp32/main/oled.c`](control_esp32/main/oled.c) | CU-01, CU-02, CU-04, CU-05, CU-07, CU-08|
| Access Point, Wi-Fi, MQTT y RPC ThingsBoard | [`control_esp32/main/tb.c`](control_esp32/main/tb.c) | CU-04, CU-05, CU-06, CU-10, CU-11, CU-12 |


### 8.1. Plataforma IoT: paneles, telemetría y RPC

![Panel de ThingsBoard](docs/tb.jpg)

- **Broker:** `eu.thingsboard.cloud:1883` (MQTT sin TLS, QoS 1, latido cada `10 s` + envío por cambio).
- **Telemetría (12 claves + avisos):** `aforo`, `entradas`, `salidas`, `aforo_max`, `ocupacion_pct`, `aforo_excedido`, `puerta_cerrada`, `led_on`, `led_auto`, `luz`, `contador_ok`, `emergencia` y `aviso`.
- **Atributo compartido:** `aforo_max` (`1–1000`).
- **RPC:** `setPuerta`, `getPuerta`, `setLed`, `getLed`, `setLedAuto`, `getLedAuto` y `resetAforo`.

### 8.2. Visor web de calibración (`ENABLE_WEB_PREVIEW`)
![Visor web de calibración](docs/img/visor.jpg)

`contador_eye/main/main.c` incluye un visor local (`/`, `/capture`, `/status`, `/reset_bg`) para alinear las zonas `A` y `B` en la LAN (`160×120` en escala de grises, sin almacenamiento). 


### 8.3. Política de ahorro energético

Con la puerta cerrada, `aforo == 0`, `pendientes == 0` y sin emergencia (pasados **15 s** desde el cierre y con `contador_ok`), `control_esp32` apaga la OLED, detiene los pulsos del servo, retiene los pines de salida (`gpio_hold_en`) y entra en **deep sleep**. Despierta cada **30 s** por temporizador (ventana de **12 s** para Wi-Fi, MQTT y RPC pendientes) o al instante mediante el pulsador de emergencia (`EXT0`, `GPIO14`, nivel 0).

## 9. Limitaciones y aspectos de mejora

| Limitación / mejora | Impacto | Mejora propuesta |
| --- | --- | --- |
| Credenciales en código y MQTT sin TLS (`:1883`) | Exposición del token si se publica el repo o se intercepta el tráfico | Usar `mqtts://8883` con certificado raíz y NVS cifrada |
| ESP-NOW en *broadcast* sin cifrar | Solo filtra por `grupo`, no autentica al emisor | Activar PMK/LMK y envío *unicast* por MAC |
| Una persona por cruce simultáneo | Si las zonas `A` y `B` se activan a la vez, se descarta como ambiguo | Seguimiento por *blobs* o mayor resolución / doble cámara |
| Portal AP no persistente | Al reiniciar vuelve a las credenciales de `tb_config.h` | Guardar SSID y clave en NVS |
| Aforo solo en RAM del contador | Si la ESP-EYE se reinicia, el aforo vuelve a `0` | Persistir en NVS o sincronizar con la placa de control |
| Métricas del modelo y latencia sin documentar | Faltan precisión, matriz de confusión y ms de inferencia en el README | Añadir resultados de Edge Impulse y logs reales |

## 10. Coste y dedicación reales

### 10.1. Coste en materiales

| Componente | Cantidad | Origen | Coste unitario real (€) | Importe pagado (€) | Reposición estimada (€) |
| --- | ---: | --- | ---: | ---: | ---: |
| ESP-EYE | 1 | [SBC] | ND | ND | ND |
| ESP32 (placa de desarrollo) | 1 | [SBC] | ND | ND | ND |
| Servo SG90 + OLED + IQS333 + LDR/LED/Zumbador/Pulsador | 1 | [SBC] | ND | ND | ND |
| **Total** | | | | **ND** | **ND** |

*ND = no disponible.*

### 10.2. Horas de trabajo reales (horas-persona)

| Actividad | Alumno 1 | Alumno 2 | Alumno 3 | Alumno 4 | Total (h) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Hardware y montaje | ND | ND | ND | ND | ND |
| Visión clásica y Edge Impulse (`contador_eye`) | ND | ND | ND | ND | ND |
| Firmware de control y periféricos (`control_esp32`) | ND | ND | ND | ND | ND |
| Enlace ESP-NOW y ThingsBoard | ND | ND | ND | ND | ND |
| Pruebas, documentación y defensa | ND | ND | ND | ND | ND |
| **Total** | **ND** | **ND** | **ND** | **ND** | **ND** |
