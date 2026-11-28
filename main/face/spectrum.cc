#include "spectrum.h"

#include <cmath>
#include <cstring>
#include <mutex>

#include <esp_log.h>
#include <esp_timer.h>

#define TAG "Spectrum"

namespace {

constexpr int kFftSize = 1024;
constexpr int kBandCount = 10;
constexpr int kRingSize = 4096;
constexpr float kPi = 3.14159265358979323846f;

// Log-spaced band edges in Hz; the board plays at 24 kHz so the top band stops below Nyquist.
constexpr float kEdges[kBandCount + 1] = {60.0f,  120.0f, 250.0f, 500.0f,  1000.0f, 2000.0f,
                                          3500.0f, 5500.0f, 8000.0f, 11000.0f, 16000.0f};

int16_t g_ring[kRingSize];
int g_write = 0;
int g_rate = 24000;
std::mutex g_mutex;

// only the LVGL task touches the FFT scratch space
int16_t g_snapshot[kFftSize];
float g_re[kFftSize];
float g_im[kFftSize];
float g_window[kFftSize];
float g_cos[kFftSize / 2];
float g_sin[kFftSize / 2];
float g_smoothed[kBandCount];
bool g_tables_ready = false;

int64_t g_last_push_us = 0;

void PrepareTables() {
    if (g_tables_ready) {
        return;
    }
    for (int i = 0; i < kFftSize; ++i) {
        // Hann window keeps neighbouring bins from smearing into each other
        g_window[i] = 0.5f - 0.5f * cosf(2.0f * kPi * i / kFftSize);
    }
    for (int i = 0; i < kFftSize / 2; ++i) {
        g_cos[i] = cosf(2.0f * kPi * i / kFftSize);
        g_sin[i] = sinf(2.0f * kPi * i / kFftSize);
    }
    g_tables_ready = true;
}

void Fft(float* re, float* im) {
    for (int i = 1, j = 0; i < kFftSize; ++i) {
        int bit = kFftSize >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float t = re[i];
            re[i] = re[j];
            re[j] = t;
            t = im[i];
            im[i] = im[j];
            im[j] = t;
        }
    }

    for (int len = 2; len <= kFftSize; len <<= 1) {
        int step = kFftSize / len;
        for (int i = 0; i < kFftSize; i += len) {
            for (int k = 0; k < len / 2; ++k) {
                float wr = g_cos[k * step];
                float wi = -g_sin[k * step];
                int a = i + k;
                int b = i + k + len / 2;
                float tr = re[b] * wr - im[b] * wi;
                float ti = re[b] * wi + im[b] * wr;
                re[b] = re[a] - tr;
                im[b] = im[a] - ti;
                re[a] += tr;
                im[a] += ti;
            }
        }
    }
}

}  // namespace

void SpectrumPush(const int16_t* samples, size_t count, int sample_rate) {
    if (samples == nullptr || count == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (sample_rate > 0) {
        g_rate = sample_rate;
    }
    int at = g_write;
    for (size_t i = 0; i < count; ++i) {
        g_ring[(at + static_cast<int>(i)) % kRingSize] = samples[i];
    }
    g_write = static_cast<int>((at + count) % kRingSize);
    g_last_push_us = esp_timer_get_time();
}

void SpectrumReset() {
    std::lock_guard<std::mutex> lock(g_mutex);
    memset(g_ring, 0, sizeof(g_ring));
    g_write = 0;
    for (int i = 0; i < kBandCount; ++i) {
        g_smoothed[i] = 0.0f;
    }
}

void SpectrumGet(float* bands, int band_count) {
    if (bands == nullptr || band_count <= 0) {
        return;
    }
    PrepareTables();

    int rate = 24000;
    bool silent = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rate = g_rate;
        int start = (g_write - kFftSize + kRingSize) % kRingSize;
        for (int i = 0; i < kFftSize; ++i) {
            g_snapshot[i] = g_ring[(start + i) % kRingSize];
        }
        silent = (esp_timer_get_time() - g_last_push_us) > 300000;
    }

    for (int i = 0; i < kFftSize; ++i) {
        g_re[i] = g_snapshot[i] * g_window[i];
        g_im[i] = 0.0f;
    }
    Fft(g_re, g_im);

    float bin_hz = static_cast<float>(rate) / kFftSize;
    for (int b = 0; b < kBandCount; ++b) {
        int lo = static_cast<int>(kEdges[b] / bin_hz);
        int hi = static_cast<int>(kEdges[b + 1] / bin_hz);
        if (lo < 1) {
            lo = 1;
        }
        if (hi <= lo) {
            hi = lo + 1;
        }
        if (hi > kFftSize / 2) {
            hi = kFftSize / 2;
        }

        float peak = 0.0f;
        for (int i = lo; i < hi; ++i) {
            float mag = sqrtf(g_re[i] * g_re[i] + g_im[i] * g_im[i]) / (kFftSize / 4);
            if (mag > peak) {
                peak = mag;
            }
        }

        float db = 20.0f * log10f(peak + 1e-6f);
        // tilt so the high bands are not permanently flat next to the bass
        float centre = 0.5f * (kEdges[b] + kEdges[b + 1]);
        db += 3.0f * log2f(centre / 1000.0f);

        float level = (db + 62.0f) / 62.0f;
        if (level < 0.0f) {
            level = 0.0f;
        } else if (level > 1.0f) {
            level = 1.0f;
        }

        float target = silent ? 0.0f : level;
        float prev = g_smoothed[b];
        // fast attack, slower release, like a real analyser
        g_smoothed[b] = target > prev ? prev + (target - prev) * 0.65f
                                      : prev * 0.78f + target * 0.22f;
    }

    for (int b = 0; b < band_count; ++b) {
        bands[b] = g_smoothed[b < kBandCount ? b : kBandCount - 1];
    }
}
