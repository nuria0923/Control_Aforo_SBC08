file(GLOB EI_TFLITE_MODEL_SRCS
    "tflite-model/*.cpp"
    "tflite-model/*.cc"
    "tflite-model/*.c"
)

file(GLOB EI_DSP_SRCS
    "edge-impulse-sdk/dsp/kissfft/*.cpp"
    "edge-impulse-sdk/dsp/dct/*.cpp"
    "edge-impulse-sdk/dsp/memory.cpp"
    "edge-impulse-sdk/dsp/image/*.cpp"
)

file(GLOB EI_PORTING_SRCS
    "edge-impulse-sdk/porting/espressif/*.cpp"
)

file(GLOB EI_TFLM_SRCS
    "edge-impulse-sdk/tensorflow/lite/c/*.c"
    "edge-impulse-sdk/tensorflow/lite/c/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/core/api/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/core/api/*.cc"
    "edge-impulse-sdk/tensorflow/lite/core/c/*.c"
    "edge-impulse-sdk/tensorflow/lite/core/c/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/core/c/*.cc"
    "edge-impulse-sdk/tensorflow/lite/kernels/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/kernels/*.cc"
    "edge-impulse-sdk/tensorflow/lite/kernels/internal/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/kernels/internal/*.cc"
    "edge-impulse-sdk/tensorflow/lite/micro/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/micro/*.cc"
    "edge-impulse-sdk/tensorflow/lite/micro/arena_allocator/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/micro/arena_allocator/*.cc"
    "edge-impulse-sdk/tensorflow/lite/micro/kernels/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/micro/kernels/*.cc"
    "edge-impulse-sdk/tensorflow/lite/micro/memory_planner/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/micro/memory_planner/*.cc"
    "edge-impulse-sdk/tensorflow/lite/micro/tflite_bridge/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/micro/tflite_bridge/*.cc"
    "edge-impulse-sdk/tensorflow/lite/schema/*.cpp"
    "edge-impulse-sdk/tensorflow/lite/schema/*.cc"
)

file(GLOB ESP_DSP_INC_DIRS_1 RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" LIST_DIRECTORIES true
    "edge-impulse-sdk/porting/espressif/esp-dsp/modules/*/include"
)
file(GLOB ESP_DSP_INC_DIRS_2 RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" LIST_DIRECTORIES true
    "edge-impulse-sdk/porting/espressif/esp-dsp/modules/*/*/include"
)

# --- v9: ESP-NN (kernels int8 optimizados en C para el ESP32 clasico; los .S vectoriales son solo para S3) ---
set(ESPNN "edge-impulse-sdk/porting/espressif/ESP-NN")
set(ESPNN_SRCS
    ${ESPNN}/src/activation_functions/esp_nn_relu_ansi.c
    ${ESPNN}/src/basic_math/esp_nn_add_ansi.c
    ${ESPNN}/src/basic_math/esp_nn_mul_ansi.c
    ${ESPNN}/src/convolution/esp_nn_conv_ansi.c
    ${ESPNN}/src/convolution/esp_nn_conv_opt.c
    ${ESPNN}/src/convolution/esp_nn_depthwise_conv_ansi.c
    ${ESPNN}/src/convolution/esp_nn_depthwise_conv_opt.c
    ${ESPNN}/src/fully_connected/esp_nn_fully_connected_ansi.c
    ${ESPNN}/src/softmax/esp_nn_softmax_ansi.c
    ${ESPNN}/src/softmax/esp_nn_softmax_opt.c
    ${ESPNN}/src/pooling/esp_nn_avg_pool_ansi.c
    ${ESPNN}/src/pooling/esp_nn_max_pool_ansi.c
)

idf_component_register(
    SRCS
        "ai_verify.cpp"
        ${ESPNN_SRCS}
        ${EI_TFLITE_MODEL_SRCS}
        ${EI_DSP_SRCS}
        ${EI_PORTING_SRCS}
        ${EI_TFLM_SRCS}
    INCLUDE_DIRS
        "."
        "edge-impulse-sdk"
        "edge-impulse-sdk/classifier"
        "edge-impulse-sdk/dsp"
        "edge-impulse-sdk/porting"
        "edge-impulse-sdk/tensorflow"
        "edge-impulse-sdk/third_party/flatbuffers/include"
        "edge-impulse-sdk/third_party/gemmlowp"
        "edge-impulse-sdk/third_party/ruy"
        "model-parameters"
        "tflite-model"
        ${ESP_DSP_INC_DIRS_1}
        ${ESP_DSP_INC_DIRS_2}
        "${ESPNN}/include"
        "${ESPNN}/src/common"
    REQUIRES
        esp_timer
        freertos
        log
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    EI_CLASSIFIER_TFLITE_ENABLE_ESP_NN=1
    EIDSP_USE_CMSIS_DSP=0
    EIDSP_USE_ESP_DSP=0
    EIDSP_QUANTIZE_FILTERBANK=0
    TF_LITE_STATIC_MEMORY
)

# -Og por defecto evita el ICE de GCC 13.2 + PSRAM en codigo flotante del SDK;
# -fno-strict-aliasing y -Wno-error evitan falsos errores en numpy.hpp
target_compile_options(${COMPONENT_LIB} PRIVATE
    -Og
    -fno-strict-aliasing
    -Wno-error
    -Wno-uninitialized
    -Wno-maybe-uninitialized
    -Wno-deprecated-declarations
    -Wno-ignored-qualifiers
    -Wno-sign-compare
    -Wno-unused-variable
    -Wno-unused-function
    -Wno-strict-aliasing
    -Wno-missing-field-initializers
    -Wno-format
)

# Mantener -O2 en los dos kernels criticos de MobileNetV1 int8 (>95% del tiempo de inferencia)
set_source_files_properties(
    ${ESPNN_SRCS}
    "edge-impulse-sdk/tensorflow/lite/micro/kernels/conv.cc"
    "edge-impulse-sdk/tensorflow/lite/micro/kernels/depthwise_conv.cc"
    PROPERTIES COMPILE_OPTIONS "-O2"
)
