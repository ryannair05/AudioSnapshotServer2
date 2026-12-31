#include "ServerInternal.h"

#include <cassert>

namespace MSHFServer {

FeatureAnalyzerState gAnalyzer{};

void ResetDSPState(bool preserveQualifiedActivity) {
    bool keepActivity = preserveQualifiedActivity && gAnalyzer.activityGate.active();
    uint64_t lastFreshAudioNs = keepActivity ? gAnalyzer.lastAudioNs : 0;
    gAnalyzer.rollingWrite = 0;
    gAnalyzer.rollingCount = 0;
    gAnalyzer.freshAudio = false;
    gAnalyzer.lastAudioNs = lastFreshAudioNs;
    gAnalyzer.activityAccumulator.Reset();
    if (keepActivity) {
        // A compatible AudioUnit can be torn down and replaced while seeking
        // or handing off tracks. Preserve only the qualified activity latch;
        // PCM, rolling analysis, smoothing, and incomplete qualification
        // evidence still reset at the stream-epoch boundary.
        gAnalyzer.activityGate.BreakContinuity();
    } else {
        gAnalyzer.activityGate.ResetInactive();
    }
    gAnalyzer.dspDiscontinuity = true;
    gAnalyzer.nonFiniteInputPending = false;
    gAnalyzer.lastAnalysisNs = 0;
    gAnalyzer.smoothedRMS = 0;
    gAnalyzer.smoothedPeak = 0;
    memset(gAnalyzer.rollingSamples, 0, sizeof(gAnalyzer.rollingSamples));
    memset(gAnalyzer.smoothedSpectrum, 0, sizeof(gAnalyzer.smoothedSpectrum));
}

void ResetSpectrumSmoothing() {
    memset(gAnalyzer.smoothedSpectrum, 0,
           sizeof(gAnalyzer.smoothedSpectrum));
    gAnalyzer.dspDiscontinuity = true;
}

/// Feeds contiguous samples, or silence for a null pointer, to the activity
/// gate and the rolling analysis window. Samples that can't be audio become zero,
/// so nothing after this has to check for them.
void AppendAudio(const float *samples, uint32_t count, double sampleRate) {
    float finite[kMaximumQuantum];
    // The tap's blocks can be longer than a render quantum.
    while (count > 0) {
        const uint32_t chunk = std::min(count, kMaximumQuantum);
        const float *chunkSamples = samples;
        if (chunkSamples) {
            // Infinity and NaN both survive a sum of squares, and fail this.
            float sum = 0;
            vDSP_svesq(chunkSamples, 1, &sum, chunk);
            if (!(sum <= chunk * kMaximumSampleMagnitude *
                             kMaximumSampleMagnitude)) {
                for (uint32_t index = 0; index < chunk; ++index) {
                    const float sample = chunkSamples[index];
                    finite[index] =
                        std::fabs(sample) <= kMaximumSampleMagnitude ? sample
                                                                     : 0.0f;
                }
                chunkSamples = finite;
                gAnalyzer.dspDiscontinuity = true;
                gAnalyzer.nonFiniteInputPending = true;
            }
        }
        gAnalyzer.activityAccumulator.Append(
            chunkSamples, chunk, sampleRate,
            [](const MSHFAudioActivity::Observation &observation) {
                gAnalyzer.activityGate.Observe(observation);
            });

        // Only the newest window's worth can still matter.
        const float *copySamples = chunkSamples;
        uint32_t copyCount = chunk;
        if (copyCount > kAnalysisFrames) {
            copySamples =
                copySamples ? copySamples + (copyCount - kAnalysisFrames)
                            : nullptr;
            copyCount = kAnalysisFrames;
        }
        while (copyCount > 0) {
            const uint32_t taken =
                std::min(copyCount, kAnalysisFrames - gAnalyzer.rollingWrite);
            float *destination =
                gAnalyzer.rollingSamples + gAnalyzer.rollingWrite;
            if (copySamples) {
                memcpy(destination, copySamples, taken * sizeof(float));
                copySamples += taken;
            } else {
                memset(destination, 0, taken * sizeof(float));
            }
            gAnalyzer.rollingWrite =
                (gAnalyzer.rollingWrite + taken) % kAnalysisFrames;
            gAnalyzer.rollingCount =
                std::min(gAnalyzer.rollingCount + taken, kAnalysisFrames);
            copyCount -= taken;
        }

        samples = samples ? samples + chunk : nullptr;
        count -= chunk;
    }
}

namespace {

/// Splits 50 Hz to 16 kHz into logarithmic bands. A band's weights are the
/// share of each FFT bin it covers, scaled to sum to one.
void BuildBandWeights(float sampleRate) {
    const float upper = std::min(16000.0f, sampleRate * 0.5f);
    const float ratio = powf(upper / 50.0f, 1.0f / kFeatureCount);
    const float binWidth = sampleRate / kAnalysisFrames;
    uint16_t weightCount = 0;

    float lower = 50.0f;
    for (uint32_t band = 0; band < kFeatureCount; ++band) {
        const float upperBand =
            band + 1 == kFeatureCount ? upper : lower * ratio;
        const uint16_t start = weightCount;
        gAnalyzer.bandWeightOffsets[band] = start;
        gAnalyzer.bandFirstBins[band] = 0;
        float sum = 0;
        for (uint32_t bin = 0; bin < kFFTBinCount; ++bin) {
            const float center = bin * binWidth;
            const float overlap =
                std::min({upperBand, center + binWidth * 0.5f,
                          sampleRate * 0.5f}) -
                std::max({lower, center - binWidth * 0.5f, 0.0f});
            if (overlap <= 0) {
                continue;
            }
            assert(weightCount < kMaximumBandWeights);
            if (weightCount == start) {
                gAnalyzer.bandFirstBins[band] = static_cast<uint16_t>(bin);
            }
            gAnalyzer.bandWeights[weightCount++] = overlap;
            sum += overlap;
        }
        for (uint16_t index = start; index < weightCount; ++index) {
            gAnalyzer.bandWeights[index] /= sum;
        }
        lower = upperBand;
    }
    gAnalyzer.bandWeightOffsets[kFeatureCount] = weightCount;
    gAnalyzer.bandSampleRate = sampleRate;
}

/// Writes `bandDecibels` from the given contiguous window.
void AnalyzeSpectrum(const float *window, float sampleRate) {
    float mean = 0;
    vDSP_meanv(window, 1, &mean, kAnalysisFrames);
    const float negativeMean = -mean;
    vDSP_vsadd(window, 1, &negativeMean, gAnalyzer.fftInput, 1,
               kAnalysisFrames);
    vDSP_vmul(gAnalyzer.fftInput, 1, gAnalyzer.hannWindow, 1,
              gAnalyzer.fftInput, 1, kAnalysisFrames);
    MSHFFeatureDSP::ComputeNormalizedPower(
        gAnalyzer.fftInput, kAnalysisFrames, kFFTLog2, gAnalyzer.fftSetup,
        kHannPowerGain, gAnalyzer.fftSplitReal,
        gAnalyzer.fftSplitImag, gAnalyzer.fftPower);

    if (gAnalyzer.bandSampleRate != sampleRate) {
        BuildBandWeights(sampleRate);
    }
    float bandPower[kFeatureCount]{};
    for (uint32_t band = 0; band < kFeatureCount; ++band) {
        const uint16_t start = gAnalyzer.bandWeightOffsets[band];
        vDSP_dotpr(gAnalyzer.fftPower + gAnalyzer.bandFirstBins[band], 1,
                   gAnalyzer.bandWeights + start, 1, &bandPower[band],
                   gAnalyzer.bandWeightOffsets[band + 1] - start);
    }
    const float floor = 1.0e-8f;
    const float reference = 1.0f;
    vDSP_vthr(bandPower, 1, &floor, bandPower, 1, kFeatureCount);
    vDSP_vdbcon(bandPower, 1, &reference, gAnalyzer.bandDecibels, 1,
                kFeatureCount, 0);
}

} // namespace

/// Turns the rolling window into one frame for the requested features.
/// Returns false while there is nothing new to say.
bool ProduceFeatureFrame(uint64_t now, MSHFFeatureFrame *frame) {
    CaptureSource *source = ActiveSourceOnControlQueue();
    if (!source) {
        if (gCapture.streamEpoch == 0 || gAnalyzer.activityGate.active()) {
            return false;
        }
        *frame = {};
        memset(gAnalyzer.smoothedSpectrum, 0,
               sizeof(gAnalyzer.smoothedSpectrum));
        gAnalyzer.smoothedRMS = 0;
        gAnalyzer.smoothedPeak = 0;
        frame->streamEpoch = gCapture.streamEpoch;
        frame->sampleRate = (float)kProcessTapFormat.mSampleRate;
        if (!gRuntime.usesProcessTap) {
            frame->status |= MSHFFeatureStatusSystemMix;
        }
        frame->status |= MSHFFeatureStatusSilence;
        return true;
    }

    const bool stale =
        gAnalyzer.lastAudioNs == 0 ||
        now - gAnalyzer.lastAudioNs > MSHFAudioActivity::kCaptureStaleNanoseconds;
    if (!stale && (!gAnalyzer.freshAudio ||
                   gAnalyzer.rollingCount < kAnalysisFrames)) {
        return false;
    }
    gAnalyzer.freshAudio = false;

    const double deltaSeconds =
        gAnalyzer.lastAnalysisNs
            ? (double)(now - gAnalyzer.lastAnalysisNs) / NSEC_PER_SEC
            : 1.0 / gServer.tickRate;
    gAnalyzer.lastAnalysisNs = now;

    *frame = {};
    const bool active = gAnalyzer.activityGate.active();
    float peak = 0;
    if (!active) {
        memset(gAnalyzer.smoothedSpectrum, 0,
               sizeof(gAnalyzer.smoothedSpectrum));
        gAnalyzer.smoothedRMS = 0;
        gAnalyzer.smoothedPeak = 0;
    } else {
        const float *window = gAnalyzer.rawWindow;
        if (stale) {
            memset(gAnalyzer.rawWindow, 0, sizeof(gAnalyzer.rawWindow));
        } else if (gAnalyzer.rollingWrite == 0) {
            window = gAnalyzer.rollingSamples;
        } else {
            const uint32_t firstCount =
                kAnalysisFrames - gAnalyzer.rollingWrite;
            memcpy(gAnalyzer.rawWindow,
                   gAnalyzer.rollingSamples + gAnalyzer.rollingWrite,
                   firstCount * sizeof(float));
            memcpy(gAnalyzer.rawWindow + firstCount, gAnalyzer.rollingSamples,
                   gAnalyzer.rollingWrite * sizeof(float));
        }
        const MSHFFeatureDSP::SmoothingCoefficients coefficients =
            MSHFFeatureDSP::MakeSmoothingCoefficients(deltaSeconds);
        float rms = 0;
        vDSP_rmsqv(window, 1, &rms, kAnalysisFrames);
        vDSP_maxmgv(window, 1, &peak, kAnalysisFrames);

        if (gServer.requestedFeatureMask & MSHFFeatureMaskWaveform) {
            MSHFFeatureDSP::SelectCompatibilityWaveform(
                window, kAnalysisFrames, frame->waveform, kFeatureCount);
        }
        if (gServer.requestedFeatureMask & MSHFFeatureMaskSpectrum) {
            AnalyzeSpectrum(window, (float)source->description.format.mSampleRate);
            MSHFFeatureDSP::ShapeSpectrum(gAnalyzer.bandDecibels, kFeatureCount,
                                          rms, gAnalyzer.spectrumTargets);
            for (uint32_t band = 0; band < kFeatureCount; ++band) {
                gAnalyzer.smoothedSpectrum[band] = MSHFFeatureDSP::Smooth(
                    gAnalyzer.smoothedSpectrum[band],
                    gAnalyzer.spectrumTargets[band], coefficients);
            }
            memcpy(frame->spectrum, gAnalyzer.smoothedSpectrum,
                   sizeof(frame->spectrum));
        }
        gAnalyzer.smoothedRMS = MSHFFeatureDSP::Smooth(
            gAnalyzer.smoothedRMS, rms, coefficients);
        gAnalyzer.smoothedPeak = MSHFFeatureDSP::Smooth(
            gAnalyzer.smoothedPeak, peak, coefficients);
    }

    frame->streamEpoch = source->streamEpoch;
    frame->sampleRate = (float)source->description.format.mSampleRate;
    frame->rms = gAnalyzer.smoothedRMS;
    frame->peak = gAnalyzer.smoothedPeak;
    if (!gRuntime.usesProcessTap) {
        frame->status |= MSHFFeatureStatusSystemMix;
    }
    if (gAnalyzer.nonFiniteInputPending) {
        frame->status |= MSHFFeatureStatusNonFiniteInput;
        gAnalyzer.nonFiniteInputPending = false;
    }
    if (peak >= 0.999f) {
        frame->status |= MSHFFeatureStatusClipping;
    }
    if (gAnalyzer.dspDiscontinuity) {
        frame->status |= MSHFFeatureStatusDiscontinuity;
        gAnalyzer.dspDiscontinuity = false;
    }
    if (!active) {
        frame->status |= MSHFFeatureStatusSilence;
    }
    return true;
}

bool ConfigureDSP() {
    gAnalyzer.fftSetup = vDSP_create_fftsetup(kFFTLog2, kFFTRadix2);
    if (!gAnalyzer.fftSetup) {
        return false;
    }
    vDSP_hann_window(gAnalyzer.hannWindow, kAnalysisFrames, vDSP_HANN_DENORM);
    return true;
}

} // namespace MSHFServer
