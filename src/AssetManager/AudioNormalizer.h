#pragma once

#include <string>

// Bake-time audio loudness normalizer for assets configured with `meta.normalize = true`.
//
// Implements ITU-R BS.1770-4 integrated loudness measurement: a K-weighting filter chain
// (pre-filter high-shelf + RLB high-pass) feeds 400 ms gated mean-square blocks at 75% overlap;
// the integrated loudness uses both the absolute (-70 LUFS) and relative (-10 LU below ungated
// mean) gates per spec. Gain is applied uniformly to reach the target loudness; samples that
// would clip int16 are hard-clamped.
//
// Supports PCM 16-bit WAV (direct I/O) and any format decoded by SDL3_mixer's MIX_AudioDecoder
// (.ogg, .wav, .mp3, .flac) for non-destructive ReplayGain analysis. Filter coefficients are
// derived per sample rate via bilinear transform of BS.1770 analog prototypes.
class AudioNormalizer {
 public:
  struct ReplayGainResult {
    double measuredLufs = 0.0;
    float linearGain = 1.0F;
    bool valid = false;
  };

  // Read `srcPath`, measure integrated loudness, apply the gain needed to land at
  // `targetLufs`, write the result to `dstPath`. Returns false on unsupported format, I/O error,
  // or a signal too quiet to measure (everything below -70 LUFS absolute gate). On false the
  // caller should fall through to shipping the original.
  static bool NormalizeWav(const std::string& srcPath, const std::string& dstPath, double targetLufs = -16.0);

  // Pure measurement - no file write. Returns the integrated loudness in LUFS, or NaN when the
  // signal is entirely below the -70 LUFS absolute gate. Exposed so tests can verify post-normalize
  // loudness lands at the target without re-implementing the analyzer.
  static double MeasureWavLufs(const std::string& wavPath);

  // Non-destructive measurement via SDL3_mixer MIX_CreateAudioDecoder / MIX_DecodeAudio (supports
  // .ogg, .wav, .flac, .mp3 without re-encoding or modifying source bytes). Returns integrated
  // BS.1770 loudness in LUFS, or NaN when unreadable or below the -70 LUFS absolute gate.
  static double MeasureLufs(const std::string& audioPath);

  // Non-destructive bake-time analysis: decodes `audioPath` to float PCM, measures integrated
  // BS.1770 LUFS, and computes the linear ReplayGain multiplier to reach `targetLufs` without
  // touching the source file on disk.
  static ReplayGainResult ComputeReplayGain(const std::string& audioPath, double targetLufs = -16.0);
};
