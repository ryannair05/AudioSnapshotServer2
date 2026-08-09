#include "ServerInternal.h"

namespace MSHFServer {

FeatureAnalyzerState gAnalyzer{};

void ResetDSPState(bool preserveQualifiedActivity) {
    bool keepActivity = preserveQualifiedActivity && gActivityGate.active();
    uint64_t lastFreshAudioNs = keepActivity ? gLastAudioNs : 0;
    gRollingWrite = 0;
    gRollingCount = 0;
    gLastAudioNs = lastFreshAudioNs;
    gActivityAccumulator.Reset();
    if (keepActivity) {
        // A compatible AudioUnit can be torn down and replaced while seeking
        // or handing off tracks. Preserve only the qualified activity latch;
        // PCM, rolling analysis, smoothing, and incomplete qualification
        // evidence still reset at the stream-epoch boundary.
        gActivityGate.BreakContinuity();
    } else {
        gActivityGate.ResetInactive();
    }
    gDSPDiscontinuity = true;
    gNonFiniteInputPending = false;
    gLastAnalysisNs = 0;
    gSmoothedRMS = 0;
    gSmoothedPeak = 0;
    memset(gRollingSamples, 0, sizeof(gRollingSamples));
    memset(gSmoothedSpectrum, 0, sizeof(gSmoothedSpectrum));
}

float AppendRollingSample(float sample) {
    if (!std::isfinite(sample)) {
        sample = 0;
        gDSPDiscontinuity = true;
        gNonFiniteInputPending = true;
    }
    gRollingSamples[gRollingWrite] = sample;
    gRollingWrite = (gRollingWrite + 1) % kAnalysisFrames;
    gRollingCount = std::min(gRollingCount + 1, kAnalysisFrames);
    return sample;
}

namespace {

float Smooth(float current, float target, double deltaSeconds) {
    float timeConstant = target > current ? 0.035f : 0.180f;
    float coefficient =
        1.0f - expf(-(float)deltaSeconds / timeConstant);
    return current + coefficient * (target - current);
}

void BuildBandWeights(float sampleRate) {
    memset(gBandWeights, 0, sizeof(gBandWeights));
    memset(gBandWeightOffsets, 0, sizeof(gBandWeightOffsets));
    memset(gBandWeightSums, 0, sizeof(gBandWeightSums));
    float upper = std::min(16000.0f, sampleRate * 0.5f);
    float ratio = powf(upper / 50.0f, 1.0f / kFeatureCount);
    float binWidth = sampleRate / kAnalysisFrames;
    uint16_t weightCount = 0;

    float lower = 50.0f;
    for (uint32_t band = 0; band < kFeatureCount; ++band) {
        gBandWeightOffsets[band] = weightCount;
        float upperBand = band + 1 == kFeatureCount ? upper : lower * ratio;
        for (uint32_t bin = 0; bin < kFFTBinCount; ++bin) {
            float center = bin * binWidth;
            float binLower = std::max(0.0f, center - binWidth * 0.5f);
            float binUpper = std::min(sampleRate * 0.5f,
                                      center + binWidth * 0.5f);
            float overlap = std::max(
                0.0f, std::min(upperBand, binUpper) -
                          std::max(lower, binLower));
            if (overlap > 0) {
                float weight = overlap / std::max(binWidth, 1.0f);
                if (weightCount < kMaximumBandWeights) {
                    gBandWeights[weightCount++] = {
                        static_cast<uint16_t>(bin), weight};
                    gBandWeightSums[band] += weight;
                }
            }
        }
        lower = upperBand;
    }
    gBandWeightOffsets[kFeatureCount] = weightCount;
    gBandSampleRate = sampleRate;
}

} // namespace

bool ProduceFeatureFrame(uint64_t now, FeatureFrame *frame) {
    CaptureSource *source = ActiveSourceOnControlQueue();
    if (!source || !frame) {
        return false;
    }

    bool stale =
        gLastAudioNs == 0 ||
        now - gLastAudioNs > MSHFAudioActivity::kCaptureStaleNanoseconds;
    if (gRollingCount < kAnalysisFrames && !stale) {
        return false;
    }

    if (stale) {
        memset(gRawWindow, 0, sizeof(gRawWindow));
    } else {
        uint32_t firstCount = kAnalysisFrames - gRollingWrite;
        memcpy(gRawWindow, gRollingSamples + gRollingWrite,
               firstCount * sizeof(float));
        memcpy(gRawWindow + firstCount, gRollingSamples,
               gRollingWrite * sizeof(float));
    }

    double deltaSeconds = gLastAnalysisNs
                              ? (double)(now - gLastAnalysisNs) / NSEC_PER_SEC
                              : 1.0 / std::max<uint16_t>(gProductionRate, 1);
    gLastAnalysisNs = now;

    bool active = gActivityGate.active();
    float rms = 0;
    float peak = 0;
    if (active) {
        vDSP_rmsqv(gRawWindow, 1, &rms, kAnalysisFrames);
        vDSP_maxmgv(gRawWindow, 1, &peak, kAnalysisFrames);
    }

    if ((gRequestedFeatureMask & MSHFFeatureMaskWaveform) && active) {
        MSHFFeatureDSP::SelectCompatibilityWaveform(
            gRawWindow, kAnalysisFrames, frame->waveform, kFeatureCount);
    } else {
        memset(frame->waveform, 0, sizeof(frame->waveform));
    }

    if ((gRequestedFeatureMask & MSHFFeatureMaskSpectrum) && active) {
        float mean = 0;
        vDSP_meanv(gRawWindow, 1, &mean, kAnalysisFrames);
        float negativeMean = -mean;
        vDSP_vsadd(gRawWindow, 1, &negativeMean, gFFTInput, 1,
                   kAnalysisFrames);
        vDSP_vmul(gFFTInput, 1, gHannWindow, 1, gFFTInput, 1,
                  kAnalysisFrames);
        DSPSplitComplex split{gFFTSplitReal, gFFTSplitImag};
        vDSP_ctoz(reinterpret_cast<const DSPComplex *>(gFFTInput), 2,
                  &split, 1, kFFTComplexCount);
        vDSP_fft_zrip(gFFTSetup, &split, 1, 11, FFT_FORWARD);

        gFFTPower[0] = split.realp[0] * split.realp[0];
        gFFTPower[kAnalysisFrames / 2] =
            split.imagp[0] * split.imagp[0];
        DSPSplitComplex interior{split.realp + 1, split.imagp + 1};
        vDSP_zvmags(&interior, 1, gFFTPower + 1, 1,
                    kFFTComplexCount - 1);
        float normalization =
            0.5f /
            (kAnalysisFrames * kAnalysisFrames * gWindowPowerGain);
        vDSP_vsmul(gFFTPower, 1, &normalization, gFFTPower, 1,
                   kFFTBinCount);
        gFFTPower[0] *= 0.5f;
        gFFTPower[kAnalysisFrames / 2] *= 0.5f;

        if (gBandSampleRate != (float)source->format.mSampleRate) {
            BuildBandWeights((float)source->format.mSampleRate);
        }
        for (uint32_t band = 0; band < kFeatureCount; ++band) {
            float weightedPower = 0;
            for (uint16_t index = gBandWeightOffsets[band];
                 index < gBandWeightOffsets[band + 1]; ++index) {
                const BandWeight &entry = gBandWeights[index];
                weightedPower += gFFTPower[entry.bin] * entry.weight;
            }
            float power = weightedPower /
                          std::max(gBandWeightSums[band], 0.000001f);
            gBandDecibels[band] =
                10.0f * log10f(std::max(power, 1.0e-8f));
        }
        MSHFFeatureDSP::ShapeSpectrum(gBandDecibels, kFeatureCount, rms,
                                      gSpectrumTargets);
        for (uint32_t band = 0; band < kFeatureCount; ++band) {
            gSmoothedSpectrum[band] =
                Smooth(gSmoothedSpectrum[band], gSpectrumTargets[band],
                       deltaSeconds);
            frame->spectrum[band] = gSmoothedSpectrum[band];
        }
    } else if (gRequestedFeatureMask & MSHFFeatureMaskSpectrum) {
        for (uint32_t band = 0; band < kFeatureCount; ++band) {
            gSmoothedSpectrum[band] =
                Smooth(gSmoothedSpectrum[band], 0.0f, deltaSeconds);
            frame->spectrum[band] = gSmoothedSpectrum[band];
        }
    } else {
        memset(frame->spectrum, 0, sizeof(frame->spectrum));
    }

    gSmoothedRMS = Smooth(gSmoothedRMS, active ? rms : 0.0f,
                          deltaSeconds);
    gSmoothedPeak = Smooth(gSmoothedPeak, active ? peak : 0.0f,
                           deltaSeconds);

    frame->streamEpoch = source->streamEpoch;
    frame->sampleRate = (float)source->format.mSampleRate;
    frame->rms = active ? gSmoothedRMS : 0.0f;
    frame->peak = active ? gSmoothedPeak : 0.0f;
    frame->status |= MSHFFeatureStatusSystemMix;
    if (gNonFiniteInputPending) {
        frame->status |= MSHFFeatureStatusNonFiniteInput;
        gNonFiniteInputPending = false;
    }
    if (peak >= 0.999f) {
        frame->status |= MSHFFeatureStatusClipping;
    }
    if (gDSPDiscontinuity) {
        frame->status |= MSHFFeatureStatusDiscontinuity;
        gDSPDiscontinuity = false;
    }
    if (!active) {
        frame->status |= MSHFFeatureStatusSilence;
    }
    return true;
}

bool ConfigureDSP() {
    gFFTSetup = vDSP_create_fftsetup(11, kFFTRadix2);
    if (!gFFTSetup) {
        return false;
    }
    vDSP_hann_window(gHannWindow, kAnalysisFrames, vDSP_HANN_DENORM);
    float power = 0;
    vDSP_measqv(gHannWindow, 1, &power, kAnalysisFrames);
    gWindowPowerGain = std::max(power, 0.000001f);
    return true;
}

} // namespace MSHFServer
