/* The sum of products every filter is made of: the ESP32-S3 has a fast routine for it (part of the ESP32 core) */
#ifndef HS_DSP_H
#define HS_DSP_H

#ifdef ESP_PLATFORM
#include <dsps_dotprod.h>

static inline float hsDot(const float* a, const float* b, int n)
{
    float y = 0.0F;

    dsps_dotprod_f32_ae32(a, b, &y, n);
    return y;
}
#else
static inline float hsDot(const float* a, const float* b, int n)
{
    float y = 0.0F;

    for (int i = 0; i < n; i++)
    {
        y += a[i] * b[i];
    }
    return y;
}
#endif

#endif
