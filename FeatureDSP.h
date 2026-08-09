#ifndef MSHF_FEATURE_DSP_H
#define MSHF_FEATURE_DSP_H

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace MSHFFeatureDSP {

constexpr size_t kCompatibilityWaveformFrames = 1024;
constexpr float kSpectrumShapeRangeDB = 36.0f;
constexpr float kSpectrumLevelFloorDB = -60.0f;
constexpr float kSpectrumLevelRangeDB = 45.0f;

inline float Clamp(float value, float lower, float upper) {
    return std::min(std::max(value, lower), upper);
}

inline void SelectCompatibilityWaveform(const float *samples,
                                        size_t sampleCount, float *output,
                                        size_t outputCount) {
    if (!output || outputCount == 0) {
        return;
    }
    if (!samples || sampleCount < kCompatibilityWaveformFrames) {
        std::fill(output, output + outputCount, 0.0f);
        return;
    }

    const size_t windowStart = sampleCount - kCompatibilityWaveformFrames;
    for (size_t index = 0; index < outputCount; ++index) {
        const size_t sourceIndex =
            windowStart + index * kCompatibilityWaveformFrames / outputCount;
        const float sample = samples[sourceIndex];
        output[index] =
            std::isfinite(sample) ? Clamp(sample, -1.0f, 1.0f) : 0.0f;
    }
}

inline void ShapeSpectrum(const float *bandDecibels, size_t bandCount,
                          float rms, float *output) {
    if (!output || bandCount == 0) {
        return;
    }
    if (!bandDecibels) {
        std::fill(output, output + bandCount, 0.0f);
        return;
    }

    float referenceDB = -80.0f;
    for (size_t index = 0; index < bandCount; ++index) {
        if (std::isfinite(bandDecibels[index])) {
            referenceDB = std::max(referenceDB, bandDecibels[index]);
        }
    }

    const float safeRMS = std::isfinite(rms) ? std::max(rms, 1.0e-8f)
                                              : 1.0e-8f;
    const float rmsDB = 20.0f * std::log10(safeRMS);
    const float level =
        Clamp((rmsDB - kSpectrumLevelFloorDB) / kSpectrumLevelRangeDB,
              0.0f, 1.0f);
    const float floorDB = referenceDB - kSpectrumShapeRangeDB;

    for (size_t index = 0; index < bandCount; ++index) {
        const float db = std::isfinite(bandDecibels[index])
                             ? bandDecibels[index]
                             : floorDB;
        const float shape =
            Clamp((db - floorDB) / kSpectrumShapeRangeDB, 0.0f, 1.0f);
        output[index] = shape * level;
    }
}

} // namespace MSHFFeatureDSP

#endif
