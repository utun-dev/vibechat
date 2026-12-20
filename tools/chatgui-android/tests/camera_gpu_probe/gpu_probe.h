/* Диагностика публичных GPU API. Вызывается один раз для реального AHardwareBuffer.
 * buffer принадлежит AImage; функция не меняет его владельца и не хранит ссылки. */
#pragma once
#include <android/hardware_buffer.h>
void inspect_gpu_apis(AHardwareBuffer *buffer);
