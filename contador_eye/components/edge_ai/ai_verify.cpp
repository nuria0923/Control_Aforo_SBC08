#include "ai_verify.h"
#include <strings.h>
#include <stdint.h>
#include "esp_log.h"
#include "edge-impulse-sdk/classifier/ei_run_classifier.h"

static const char *TAG = "EDGE_AI";

static const int SRC_W = 160;
static const int SRC_H = 120;
static const uint8_t *s_src_gray = nullptr;

// Callback invocada por Edge Impulse: mapeo Squash 160x120 -> 96x96 + empaquetado 0xRRGGBB
static int get_signal_data(size_t offset, size_t length, float *out_ptr)
{
    const int dst_w = EI_CLASSIFIER_INPUT_WIDTH;
    const int dst_h = EI_CLASSIFIER_INPUT_HEIGHT;

    for (size_t i = 0; i < length; i++) {
        size_t idx = offset + i;
        int dst_y = (int)(idx / dst_w);
        int dst_x = (int)(idx % dst_w);

        int src_x = (dst_x * SRC_W) / dst_w;
        int src_y = (dst_y * SRC_H) / dst_h;
        if (src_x >= SRC_W) src_x = SRC_W - 1;
        if (src_y >= SRC_H) src_y = SRC_H - 1;

        uint8_t v = s_src_gray[src_y * SRC_W + src_x];
        uint32_t packed = ((uint32_t)v << 16) | ((uint32_t)v << 8) | (uint32_t)v;
        out_ptr[i] = (float)packed;
    }
    return 0;
}

extern "C" bool ai_verify_is_persona(const uint8_t *gray_160x120, float threshold, float *out_score)
{
    if (out_score) *out_score = 0.0f;
    if (!gray_160x120) return false;

    s_src_gray = gray_160x120;

    signal_t signal;
    signal.total_length = EI_CLASSIFIER_DSP_INPUT_FRAME_SIZE;
    signal.get_data = &get_signal_data;

    ei_impulse_result_t result = { 0 };
    EI_IMPULSE_ERROR err = run_classifier(&signal, &result, false);
    s_src_gray = nullptr;

    if (err != EI_IMPULSE_OK) {
        ESP_LOGE(TAG, "Error en run_classifier(): %d", (int)err);
        return false;
    }

    float p_persona = 0.0f;
    float p_ruido   = 0.0f;
    for (uint16_t ix = 0; ix < EI_CLASSIFIER_LABEL_COUNT; ix++) {
        if (strcasecmp(result.classification[ix].label, "Persona") == 0) {
            p_persona = result.classification[ix].value;
        } else if (strcasecmp(result.classification[ix].label, "Ruido") == 0) {
            p_ruido = result.classification[ix].value;
        }
    }

    ESP_LOGI(TAG, "Inferencia (%d ms DSP + %d ms NN): Persona=%.2f, Ruido=%.2f",
             result.timing.dsp, result.timing.classification, p_persona, p_ruido);

    if (out_score) *out_score = p_persona;
    return (p_persona >= threshold);
}