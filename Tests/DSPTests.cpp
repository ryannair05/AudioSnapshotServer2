#include <Accelerate/Accelerate.h>

#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "../FeatureDSP.h"

namespace {

constexpr vDSP_Length kFrames = 2048;
constexpr vDSP_Length kHalfFrames = kFrames / 2;
constexpr vDSP_Length kLog2Frames = 11;

} // namespace

int main(void) {
    float input[kFrames] = {};
    float window[kFrames] = {};
    float packedReal[kHalfFrames] = {};
    float packedImag[kHalfFrames] = {};
    float power[kHalfFrames + 1] = {};

    constexpr float amplitude = 0.5f;
    constexpr vDSP_Length toneBin = 64;
    for (vDSP_Length index = 0; index < kFrames; ++index) {
        input[index] = amplitude *
                       sinf(2.0f * (float)M_PI * toneBin * index / kFrames);
    }

    vDSP_hann_window(window, kFrames, vDSP_HANN_DENORM);
    vDSP_vmul(input, 1, window, 1, input, 1, kFrames);

    DSPSplitComplex split{packedReal, packedImag};
    vDSP_ctoz(reinterpret_cast<const DSPComplex *>(input), 2, &split, 1,
              kHalfFrames);
    FFTSetup setup = vDSP_create_fftsetup(kLog2Frames, kFFTRadix2);
    assert(setup);
    vDSP_fft_zrip(setup, &split, 1, kLog2Frames, FFT_FORWARD);

    power[0] = split.realp[0] * split.realp[0];
    power[kHalfFrames] = split.imagp[0] * split.imagp[0];
    DSPSplitComplex interior{split.realp + 1, split.imagp + 1};
    vDSP_zvmags(&interior, 1, power + 1, 1, kHalfFrames - 1);

    float windowPower = 0;
    vDSP_measqv(window, 1, &windowPower, kFrames);
    float normalization =
        0.5f / (kFrames * kFrames * windowPower);
    vDSP_vsmul(power, 1, &normalization, power, 1, kHalfFrames + 1);
    power[0] *= 0.5f;
    power[kHalfFrames] *= 0.5f;

    float totalPower = 0;
    vDSP_sve(power, 1, &totalPower, kHalfFrames + 1);
    const float expectedRMSPower = amplitude * amplitude * 0.5f;
    assert(fabsf(totalPower - expectedRMSPower) < 0.0005f);
    assert(power[toneBin] > power[toneBin - 1]);
    assert(power[toneBin] > power[toneBin + 1]);

    float ramp[kFrames] = {};
    for (vDSP_Length index = 0; index < kFrames; ++index) {
        ramp[index] = -1.0f + 2.0f * (float)index / (float)(kFrames - 1);
    }
    float waveform[64] = {};
    MSHFFeatureDSP::SelectCompatibilityWaveform(ramp, kFrames, waveform,
                                                64);
    for (size_t index = 0; index < 64; ++index) {
        size_t sourceIndex = 1024 + index * 16;
        assert(fabsf(waveform[index] - ramp[sourceIndex]) < 0.000001f);
    }

    float saved = ramp[1024 + 7];
    ramp[1024 + 7] = 1.0f;
    MSHFFeatureDSP::SelectCompatibilityWaveform(ramp, kFrames, waveform,
                                                64);
    assert(fabsf(waveform[0] - ramp[1024]) < 0.000001f);
    assert(waveform[0] != ramp[1024 + 7]);
    ramp[1024 + 7] = saved;

    float bandDB[4] = {-56.0f, -38.0f, -20.0f, -29.0f};
    float shaped[4] = {};
    MSHFFeatureDSP::ShapeSpectrum(bandDB, 4, powf(10.0f, -15.0f / 20.0f),
                                  shaped);
    assert(fabsf(shaped[0]) < 0.000001f);
    assert(fabsf(shaped[1] - 0.5f) < 0.000001f);
    assert(fabsf(shaped[2] - 1.0f) < 0.000001f);
    assert(fabsf(shaped[3] - 0.75f) < 0.000001f);

    MSHFFeatureDSP::ShapeSpectrum(
        bandDB, 4, powf(10.0f, -37.5f / 20.0f), shaped);
    assert(fabsf(shaped[2] - 0.5f) < 0.000001f);

    float invalidWaveform[64];
    MSHFFeatureDSP::SelectCompatibilityWaveform(nullptr, 0,
                                                invalidWaveform, 64);
    for (float value : invalidWaveform) {
        assert(value == 0.0f);
    }

    vDSP_destroy_fftsetup(setup);
    puts("Accelerate DSP tests passed");
    return 0;
}
