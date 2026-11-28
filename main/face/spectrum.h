#ifndef SPECTRUM_H
#define SPECTRUM_H

#include <cstddef>
#include <cstdint>

// 10-band spectrum of everything the codec is about to play, so the dashboard can draw a live
// visualiser. SpectrumPush is called from the audio output path; SpectrumGet runs on the LVGL
// task and does the FFT.
void SpectrumPush(const int16_t* samples, size_t count, int sample_rate);
void SpectrumGet(float* bands, int band_count);
void SpectrumReset();

#endif  // SPECTRUM_H
