#pragma once

// Reading a candidate: its time and frequency fit, the tone powers of every
// symbol, and the bit scores built from them (1-tone, 2- and 3-tone blocks,
// spread and wide spread readings, the dead-start weights, local-noise and
// per-tone noise readings).
// Part of the legacy decoder, included once by legacy_decoder.cpp; see
// channel_decoder.hpp for the class.

#include "channel_decoder.hpp"

namespace js8core {
namespace {

template <typename Mode>
bool ChannelDecoder<Mode>::fit_candidate(Attempt& a) {
  constexpr float down_rate = 12000.0f / Mode::downsample_factor;
  constexpr float down_period = 1.0f / down_rate;
  constexpr float tone_hz = 12000.0f / Mode::nsps;

  int const start_origin =
      static_cast<int>(std::round((a.offset + Mode::start_seconds) * down_rate));
  a.origin = start_origin;
  float best_score = 0.0f;

  // Sync score for the fit, optionally smoothed across frequency (see
  // kFitSmoothShare).
  auto fit_score = [&](int at, float delta, bool smooth) -> float {
    if (!smooth) return alignment_score(at, delta);
    double total = 0.0;
    for (int k = -kFitSmoothReach; k <= kFitSmoothReach; ++k) {
      total += kFitSmoothWeights[static_cast<std::size_t>(k + kFitSmoothReach)] *
               alignment_score(at, delta + k * tone_hz);
    }
    return static_cast<float>(total);
  };

  // Time, then frequency, then time again at the corrected frequency over
  // half the first window (as WSJT-X does in ft8b).
  auto fit = [&](bool smooth) {
    a.origin = start_origin;
    best_score = 0.0f;
    a.best_time = 0;
    for (int candidate = a.origin - Mode::quarter_symbol;
         candidate <= a.origin + Mode::quarter_symbol; ++candidate) {
      float const score = fit_score(candidate, 0.0f, smooth);
      if (score > best_score) {
        best_score = score;
        a.best_time = candidate;
      }
    }

    a.refined_offset = a.best_time * down_period;
    a.origin = static_cast<int>(std::round(a.refined_offset * down_rate));
    best_score = 0.0f;
    a.best_delta = 0.0f;

    for (int step = -kFreqSearchSteps; step <= kFreqSearchSteps; ++step) {
      float const delta = step * 0.5f;
      float const score = fit_score(a.origin, delta, smooth);
      if (score > best_score) {
        best_score = score;
        a.best_delta = delta;
      }
    }

    float best_retime = 0.0f;
    int retime = a.origin;
    for (int candidate = a.origin - Mode::quarter_symbol / 2;
         candidate <= a.origin + Mode::quarter_symbol / 2; ++candidate) {
      float const score = fit_score(candidate, a.best_delta, smooth);
      if (score > best_retime) {
        best_retime = score;
        retime = candidate;
      }
    }
    a.best_time = retime;
    a.refined_offset = a.best_time * down_period;
    a.origin = static_cast<int>(std::round(a.refined_offset * down_rate));
  };

  constexpr bool smooth_speed = Mode::nsps >= kWideMinSymbolSamples;
  bool const smooth_retry = a.how.retry == Retry::smooth_fit;
  fit(smooth_speed && smooth_retry);
  if (smooth_speed && !deep_ && !smooth_retry) {
    float const centre = alignment_score(a.origin, a.best_delta);
    float const side = 0.5f * (alignment_score(a.origin, a.best_delta + tone_hz) +
                               alignment_score(a.origin, a.best_delta - tone_hz));
    double const share = centre > 0.0f ? side / centre : 0.0;
    if (share >= kFitSmoothShare) fit(true);
  }
  // Deep's second attempt: a smoothed fit that lands on the first attempt's
  // time and frequency would repeat that failed attempt exactly, so stop.
  if (smooth_retry && a.best_time == a.how.first_time && a.best_delta == a.how.first_delta) {
    return false;
  }

  float const phase_step = -a.best_delta * (kTau / down_rate);
  std::complex<float> const rotation_step = std::polar(1.0f, phase_step);
  std::complex<float> rotation{1.0f, 0.0f};
  for (int i = 0; i < kReadSamples<Mode>; ++i) {
    rotation *= rotation_step;
    channel_[static_cast<std::size_t>(i)] *= rotation;
  }

  a.offset = a.refined_offset;
  a.frequency += a.best_delta;
  a.sync = alignment_score(a.origin, 0.0f);
  return true;
}

template <typename Mode>
void ChannelDecoder<Mode>::read_tones(Attempt& a) {
  for (int symbol = 0; symbol < kChannelSymbols; ++symbol) {
    int const start = a.best_time + symbol * Mode::downsample_sps;
    symbol_fft_.fill(kZero);
    if (start >= 0 && start + Mode::downsample_sps <= kReadSamples<Mode>) {
      std::copy(channel_.begin() + start,
                channel_.begin() + start + Mode::downsample_sps,
                symbol_fft_.begin());
    }

    pocketfft::c2c<float>(shape_t{static_cast<std::size_t>(Mode::downsample_sps)},
                          stride_t{kComplexStride}, stride_t{kComplexStride},
                          shape_t{0}, true, symbol_fft_.data(),
                          symbol_fft_.data(), 1.0f, 1);

    for (int row = 0; row < kToneRows; ++row) {
      a.tone_power[static_cast<std::size_t>(row)][static_cast<std::size_t>(symbol)] =
          std::abs(symbol_fft_[static_cast<std::size_t>(row)]) / 1000.0f;
      a.tone_value[static_cast<std::size_t>(row)][static_cast<std::size_t>(symbol)] =
          symbol_fft_[static_cast<std::size_t>(row)] / 1000.0f;
    }
    a.edge_power[0][static_cast<std::size_t>(symbol)] =
        std::norm(symbol_fft_[Mode::downsample_sps - 1] / 1000.0f);
    a.edge_power[1][static_cast<std::size_t>(symbol)] =
        std::norm(symbol_fft_[kToneRows] / 1000.0f);
  }

  int sync_matches = 0;
  for (std::size_t block = 0; block < kCostas.size(); ++block) {
    std::size_t const base = block * 36;
    for (std::size_t column = 0; column < 7; ++column) {
      std::size_t const position = base + column;
      int best_row = 0;
      for (int row = 1; row < kToneRows; ++row) {
        if (a.tone_power[static_cast<std::size_t>(row)][position] >
            a.tone_power[static_cast<std::size_t>(best_row)][position]) {
          best_row = row;
        }
      }
      if (kCostas[block][column] == best_row) ++sync_matches;
    }
  }

  a.sync_matches = sync_matches;
}

template <typename Mode>
void ChannelDecoder<Mode>::read_bits(Attempt& a) {
  for (int row = 0; row < kToneRows; ++row) {
    std::copy(a.tone_power[static_cast<std::size_t>(row)].begin() + 7,
              a.tone_power[static_cast<std::size_t>(row)].begin() + 36,
              a.data_power[static_cast<std::size_t>(row)].begin());
    std::copy(a.tone_power[static_cast<std::size_t>(row)].begin() + 43,
              a.tone_power[static_cast<std::size_t>(row)].begin() + 72,
              a.data_power[static_cast<std::size_t>(row)].begin() + 29);
  }

  for (int symbol = 0; symbol < kDataSymbols; ++symbol) {
    std::array<float, kToneRows> power{};
    for (int row = 0; row < kToneRows; ++row) {
      power[static_cast<std::size_t>(row)] =
          a.data_power[static_cast<std::size_t>(row)][static_cast<std::size_t>(symbol)];
    }

    std::size_t const first = static_cast<std::size_t>(3 * symbol);
    max_bit_metrics(power, a.amplitude_llr, first);
    for (float& value : power) value = std::log(value + 1e-32f);
    max_bit_metrics(power, a.logarithmic_llr, first);
  }

  weigh_dead_start(a);

  a.scale = deep_ ? kReadingScaleDeep : kReadingScale;

  if (a.how.retry == Retry::local_noise) divide_by_local_noise(a);

  normalize(a.amplitude_llr, a.scale);
  normalize(a.logarithmic_llr, a.scale);
  // Later erasure passes modify amplitude_llr. Preserve the full evidence
  // for one optional stronger BP run after the standard decode sequence.
  a.pristine_amplitude_llr = a.amplitude_llr;
}

// Dead-start weights (see kDeadStartNoiseFactor): every attempt counts its
// frame's symbols under kDeadStartLow and data symbols at or over it; the
// dead-start retry also multiplies the one-tone readings by the weights.
template <typename Mode>
void ChannelDecoder<Mode>::weigh_dead_start(Attempt& a) const {
  std::array<float, kChannelSymbols> excess{};
  for (std::size_t pos = 0; pos < kChannelSymbols; ++pos) {
    float peak = 0.0f;
    float sum = 0.0f;
    for (int row = 0; row < kToneRows; ++row) {
      float const amplitude = a.tone_power[static_cast<std::size_t>(row)][pos];
      float const power = amplitude * amplitude;
      sum += power;
      peak = std::max(peak, power);
    }
    excess[pos] = peak - kDeadStartNoiseFactor * (sum - peak) / 7.0f;
  }
  std::array<float, kChannelSymbols> weight{};
  int const half = kDeadStartWindow / 2;
  for (int pos = 0; pos < kChannelSymbols; ++pos) {
    double total = 0.0;
    int count = 0;
    for (int near = std::max(0, pos - half);
         near <= std::min(kChannelSymbols - 1, pos + half); ++near) {
      total += excess[static_cast<std::size_t>(near)];
      ++count;
    }
    double const mean = total / count;
    weight[static_cast<std::size_t>(pos)] =
        mean > 0.0 ? static_cast<float>(std::sqrt(mean)) : 0.0f;
  }
  auto sorted = weight;
  std::size_t const at =
      static_cast<std::size_t>(kDeadStartLevelShare * (kChannelSymbols - 1));
  std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(at),
                   sorted.end());
  float const level = sorted[at];
  int low = 0;
  for (auto& value : weight) {
    value = level > 0.0f ? std::min(1.0f, value / level) : 1.0f;
    if (value < kDeadStartLow) ++low;
  }
  a.dead_low = low;
  auto data_weight = [&](int data) {
    return weight[static_cast<std::size_t>(data < 29 ? 7 + data : 43 + (data - 29))];
  };
  int alive = 0;
  for (int data = 0; data < kDataSymbols; ++data) {
    if (data_weight(data) >= kDeadStartLow) ++alive;
  }
  a.dead_alive = alive;
  if (a.how.retry == Retry::dead_start) {
    for (int data = 0; data < kDataSymbols; ++data) {
      float const w = data_weight(data);
      for (int bit = 0; bit < 3; ++bit) {
        a.amplitude_llr[static_cast<std::size_t>(3 * data + bit)] *= w;
        a.logarithmic_llr[static_cast<std::size_t>(3 * data + bit)] *= w;
      }
    }
  }
}

// Local-noise retry (see kLocalNoiseMinSync): each data symbol's readings
// divided by the noise around it.
template <typename Mode>
void ChannelDecoder<Mode>::divide_by_local_noise(Attempt& a) const {
  // Per symbol: the median of the 7 tones other than the strongest.
  std::array<float, kDataSymbols> symbol_noise{};
  for (int symbol = 0; symbol < kDataSymbols; ++symbol) {
    auto const at = static_cast<std::size_t>(symbol);
    int strongest = 0;
    for (int row = 1; row < kToneRows; ++row) {
      if (a.data_power[static_cast<std::size_t>(row)][at] >
          a.data_power[static_cast<std::size_t>(strongest)][at]) {
        strongest = row;
      }
    }
    std::array<float, kToneRows - 1> others{};
    std::size_t count = 0;
    for (int row = 0; row < kToneRows; ++row) {
      if (row != strongest) others[count++] = a.data_power[static_cast<std::size_t>(row)][at];
    }
    std::nth_element(others.begin(), others.begin() + 3, others.end());
    symbol_noise[at] = others[3];
  }
  for (int symbol = 0; symbol < kDataSymbols; ++symbol) {
    // The two data halves are separate stretches of the frame.
    int const low = symbol < 29 ? 0 : 29;
    int const high = symbol < 29 ? 29 : kDataSymbols;
    double sum = 0.0;
    int count = 0;
    for (int near = std::max(low, symbol - kLocalNoiseReach);
         near < std::min(high, symbol + kLocalNoiseReach + 1); ++near) {
      sum += symbol_noise[static_cast<std::size_t>(near)];
      ++count;
    }
    float const local = static_cast<float>(sum / count);
    if (!(local > 0.0f) || !std::isfinite(local)) continue;
    for (int bit = 0; bit < 3; ++bit) {
      auto const at = static_cast<std::size_t>(3 * symbol + bit);
      a.amplitude_llr[at] /= local;
      a.logarithmic_llr[at] /= local;
    }
  }
}

// Noncoherent block detection over groups of consecutive data symbols
// (Franke, Somerville and Taylor, QEX July/August 2020). JS8 tones are
// phase-continuous, so within a block the complex tone values of
// neighbouring symbols add in phase for the transmitted tone sequence;
// only the magnitude of each sum is used, so blocks need no common phase.
// Each bit's metric is the best |sum| over tone sequences with that bit set
// minus the best with it clear. Built only when needed, for blocks of 3
// tones (block_llr) and of 2 tones (block2_llr). The paper reads blocks of
// 1, 2 and 3 tones and notes that shorter blocks hold up better on fading.
template <typename Mode>
void ChannelDecoder<Mode>::build_block_llr(Attempt& a, int block_symbols,
                                           std::array<float, 3 * kDataSymbols>& out) const {
  for (int block = 0; block < 2; ++block) {
    int const first_symbol = block == 0 ? 7 : 43;
    int const first_data = block * 29;
    for (int group = 0; group < 29; group += block_symbols) {
      int const n = std::min(block_symbols, 29 - group);
      int const bits = 3 * n;
      std::array<float, 3 * kBlockSymbols> best_one{};
      std::array<float, 3 * kBlockSymbols> best_zero{};
      best_one.fill(-1.0f);
      best_zero.fill(-1.0f);
      for (int sequence = 0; sequence < (1 << bits); ++sequence) {
        std::complex<float> sum{0.0f, 0.0f};
        for (int k = 0; k < n; ++k) {
          int const tone = (sequence >> (3 * (n - 1 - k))) & 7;
          sum += a.tone_value[static_cast<std::size_t>(tone)]
                           [static_cast<std::size_t>(first_symbol + group + k)];
        }
        float const metric = std::abs(sum);
        for (int bit = 0; bit < bits; ++bit) {
          auto& best = ((sequence >> (bits - 1 - bit)) & 1) ? best_one : best_zero;
          best[static_cast<std::size_t>(bit)] =
              std::max(best[static_cast<std::size_t>(bit)], metric);
        }
      }
      for (int bit = 0; bit < bits; ++bit) {
        out[static_cast<std::size_t>(3 * (first_data + group) + bit)] =
            best_one[static_cast<std::size_t>(bit)] - best_zero[static_cast<std::size_t>(bit)];
      }
    }
  }
  normalize(out, a.scale);
}

template <typename Mode>
void ChannelDecoder<Mode>::build_spread(Attempt& a) {
  if (a.spread_built) return;
  a.spread_built = true;

  auto energy = [&](int symbol, int tone) -> float {
    auto const s = static_cast<std::size_t>(symbol);
    if (tone < 0) return a.edge_power[0][s];
    if (tone >= kToneRows) return a.edge_power[1][s];
    return std::norm(a.tone_value[static_cast<std::size_t>(tone)][s]);
  };
  double centre = 0.0, side = 0.0, rest = 0.0;
  int rest_count = 0;
  for (std::size_t block = 0; block < kCostas.size(); ++block) {
    for (int column = 0; column < 7; ++column) {
      int const symbol = static_cast<int>(block) * 36 + column;
      int const tone = kCostas[block][static_cast<std::size_t>(column)];
      centre += energy(symbol, tone);
      side += 0.5 * (energy(symbol, tone - 1) + energy(symbol, tone + 1));
      for (int other = 0; other < kToneRows; ++other) {
        if (std::abs(other - tone) > 1) {
          rest += energy(symbol, other);
          ++rest_count;
        }
      }
    }
  }
  double const noise = rest_count ? rest / rest_count : 0.0;
  if (noise <= 0.0) return;
  double const t0 = std::max(0.0, centre / 21.0 - noise) / noise;
  double const t1 = std::max(0.0, side / 21.0 - noise) / noise;
  a.spread_share = t0 > 0.0 ? static_cast<float>(t1 / t0) : 0.0f;
  double const bold = deep_ ? kSpreadBoldnessDeep : kSpreadBoldness;
  double const w0 = bold * t0 / (1.0 + t0) / noise;
  double const w1 = bold * t1 / (1.0 + t1) / noise;

  std::vector<float> wide_energy;
  std::array<double, kWideReach<Mode> + 1> wide_weight{};
  bool const wide = wide_reading(a, wide_energy, wide_weight);

  auto scores = [&](int symbol, std::array<double, kToneRows>& score) {
    for (int tone = 0; tone < kToneRows; ++tone) {
      if (wide) {
        auto bin = [&](int offset) -> double {
          return wide_energy[static_cast<std::size_t>(symbol * kWideBins<Mode> + tone + offset - kWideLow<Mode>)];
        };
        double value = wide_weight[0] * bin(0);
        for (int k = 1; k <= kWideReach<Mode>; ++k) {
          value += wide_weight[static_cast<std::size_t>(k)] * (bin(-k) + bin(k));
        }
        score[static_cast<std::size_t>(tone)] = value;
        continue;
      }
      score[static_cast<std::size_t>(tone)] =
          w0 * energy(symbol, tone) +
          w1 * (energy(symbol, tone - 1) + energy(symbol, tone + 1));
    }
  };
  std::array<double, kToneRows> score{};
  for (std::size_t block = 0; block < kCostas.size(); ++block) {
    for (int column = 0; column < 7; ++column) {
      scores(static_cast<int>(block) * 36 + column, score);
      auto const best = std::max_element(score.begin(), score.end()) - score.begin();
      if (best == kCostas[block][static_cast<std::size_t>(column)]) ++a.spread_sync;
    }
  }
  for (int data = 0; data < kDataSymbols; ++data) {
    scores(data < 29 ? 7 + data : 43 + (data - 29), score);
    double const top = *std::max_element(score.begin(), score.end());
    for (int tone = 0; tone < kToneRows; ++tone) {
      a.spread_scores[static_cast<std::size_t>(kToneRows * data + tone)] =
          static_cast<float>(score[static_cast<std::size_t>(tone)] - top);
    }
    soft_bit_metrics(score, top, a.spread_llr, data);
  }
  a.spread_ready = true;
}

// Wide spread reading (see kWideMinSymbolSamples), Normal and Slow speeds:
// the power of every symbol over the wider cut-out, and each reach's weight.
// True when its neighbour share calls for it.
template <typename Mode>
bool ChannelDecoder<Mode>::wide_reading(
    [[maybe_unused]] Attempt const& a, [[maybe_unused]] std::vector<float>& wide_energy,
    [[maybe_unused]] std::array<double, kWideReach<Mode> + 1>& wide_weight) const {
  if constexpr (Mode::nsps >= kWideMinSymbolSamples) {
    extract_wide_energy(a.frequency - a.best_delta, a.best_delta, a.best_time, wide_energy);
    auto at = [&](int symbol, int bin) -> double {
      return wide_energy[static_cast<std::size_t>(symbol * kWideBins<Mode> + bin - kWideLow<Mode>)];
    };
    std::array<double, kWideReach<Mode> + 1> sums{};
    double far = 0.0;
    int far_count = 0;
    for (std::size_t block = 0; block < kCostas.size(); ++block) {
      for (int column = 0; column < 7; ++column) {
        int const symbol = static_cast<int>(block) * 36 + column;
        int const tone = kCostas[block][static_cast<std::size_t>(column)];
        sums[0] += at(symbol, tone);
        for (int k = 1; k <= kWideReach<Mode>; ++k) {
          sums[static_cast<std::size_t>(k)] +=
              0.5 * (at(symbol, tone - k) + at(symbol, tone + k));
        }
        for (int bin = kWideLow<Mode>; bin <= kWideHigh<Mode>; ++bin) {
          if (std::abs(bin - tone) >= kWideReach<Mode> + 2) {
            far += at(symbol, bin);
            ++far_count;
          }
        }
      }
    }
    double const wide_noise = far_count ? far / far_count : 0.0;
    if (wide_noise > 0.0) {
      std::array<double, kWideReach<Mode> + 1> t{};
      for (int k = 0; k <= kWideReach<Mode>; ++k) {
        t[static_cast<std::size_t>(k)] =
            std::max(0.0, sums[static_cast<std::size_t>(k)] / 21.0 - wide_noise) / wide_noise;
        wide_weight[static_cast<std::size_t>(k)] =
            t[static_cast<std::size_t>(k)] / (1.0 + t[static_cast<std::size_t>(k)]) / wide_noise;
      }
      return t[0] > 0.0 && t[1] / t[0] >= kWideMinShare;
    }
  }
  return false;
}

template <typename Mode>
void ChannelDecoder<Mode>::extract_wide_energy(float frequency, float delta,
                                               int best_time,
                                               std::vector<float>& energy) const {
  constexpr float resolution = 12000.0f / Mode::ds_fft_span;
  constexpr float baud = 12000.0f / Mode::nsps;
  constexpr float down_rate = 12000.0f / Mode::downsample_factor;

  // Cut-out and tapers as in extract_channel, wider on both sides.
  int const center = static_cast<int>(std::round(frequency / resolution));
  int const top = std::min(
      static_cast<int>(std::round((frequency + (8.5f + kWideExtraTones<Mode>) * baud) / resolution)),
      Mode::ds_fft_span / 2);
  int const bottom = std::max(
      0, static_cast<int>(std::round((frequency - (1.5f + kWideExtraTones<Mode>) * baud) / resolution)));
  std::size_t const taper_count = Mode::taper_span + 1;
  std::size_t const width = static_cast<std::size_t>(top - bottom + 1);

  std::vector<std::complex<float>> wide(static_cast<std::size_t>(Mode::ds_fft_out), kZero);
  std::copy(baseband_spectrum_.begin() + bottom,
            baseband_spectrum_.begin() + bottom + static_cast<std::ptrdiff_t>(width),
            wide.begin());
  for (std::size_t i = 0; i < taper_count; ++i) {
    wide[i] *= kTaper[0][i];
    wide[width - taper_count + i] *= kTaper[1][i];
  }
  std::rotate(wide.begin(), wide.begin() + (center - bottom),
              wide.begin() + Mode::ds_fft_out);
  pocketfft::c2c<float>(shape_t{static_cast<std::size_t>(Mode::ds_fft_out)},
                        stride_t{kComplexStride}, stride_t{kComplexStride},
                        shape_t{0}, false, wide.data(), wide.data(), 1.0f, 1);

  // Same scale as extract_channel, then the same frequency correction as
  // attempt_decode applies to channel_.
  float const scale =
      1.0f / std::sqrt(static_cast<float>(Mode::ds_fft_span) * Mode::ds_fft_out);
  std::complex<float> const rotation_step = std::polar(1.0f, -delta * (kTau / down_rate));
  std::complex<float> rotation{1.0f, 0.0f};
  for (int i = 0; i < Mode::ds_fft_out; ++i) {
    wide[static_cast<std::size_t>(i)] *= scale;
    if (i < kReadSamples<Mode>) {
      rotation *= rotation_step;
      wide[static_cast<std::size_t>(i)] *= rotation;
    }
  }

  energy.assign(static_cast<std::size_t>(kChannelSymbols * kWideBins<Mode>), 0.0f);
  std::vector<std::complex<float>> symbol(static_cast<std::size_t>(Mode::downsample_sps));
  for (int index = 0; index < kChannelSymbols; ++index) {
    int const start = best_time + index * Mode::downsample_sps;
    std::fill(symbol.begin(), symbol.end(), kZero);
    if (start >= 0 && start + Mode::downsample_sps <= kReadSamples<Mode>) {
      std::copy(wide.begin() + start, wide.begin() + start + Mode::downsample_sps,
                symbol.begin());
    }
    pocketfft::c2c<float>(shape_t{static_cast<std::size_t>(Mode::downsample_sps)},
                          stride_t{kComplexStride}, stride_t{kComplexStride},
                          shape_t{0}, true, symbol.data(), symbol.data(), 1.0f, 1);
    for (int bin = kWideLow<Mode>; bin <= kWideHigh<Mode>; ++bin) {
      energy[static_cast<std::size_t>(index * kWideBins<Mode> + bin - kWideLow<Mode>)] = std::norm(
          symbol[static_cast<std::size_t>((bin + Mode::downsample_sps) % Mode::downsample_sps)] /
          1000.0f);
    }
  }
}

// The tone-noise reading: each tone scored as "the signal is here" against
// its own noise. False when the candidate has too few sync tones, a tone
// value is not finite, the levels cannot be measured, or neither a burst nor
// a spread of tone noise calls for this reading.
template <typename Mode>
bool ChannelDecoder<Mode>::tone_noise_reading(
    Attempt const& a, std::array<float, 3 * kDataSymbols>& tone_llr) const {
  if (a.sync_matches < kOsdMinSyncMatches) return false;
  for (int symbol = 0; symbol < kChannelSymbols; ++symbol) {
    for (int tone = 0; tone < kToneRows; ++tone) {
      if (!std::isfinite(tone_energy(a, symbol, tone))) return false;
    }
  }
  std::array<double, kToneRows> variance{};
  double signal = 0.0;
  if (!tone_noise_levels(a, variance, signal)) return false;
  std::array<double, kChannelSymbols> burst{};
  bool burst_hit = false;
  if (!burst_factors(a, variance, burst, burst_hit)) return false;
  auto const [quietest, loudest] = std::minmax_element(variance.begin(), variance.end());
  if (!burst_hit && *loudest < kToneNoiseSpread * *quietest) return false;

  int data = 0;
  for (int symbol = 0; symbol < 72; ++symbol) {
    if (symbol % 36 < 7) continue;
    std::array<double, kToneRows> score{};
    for (int tone = 0; tone < kToneRows; ++tone) {
      double const noise =
          variance[static_cast<std::size_t>(tone)] * burst[static_cast<std::size_t>(symbol)];
      score[static_cast<std::size_t>(tone)] =
          tone_energy(a, symbol, tone) / noise * (signal / (signal + noise)) -
          std::log1p(signal / noise);
    }
    double const top = *std::max_element(score.begin(), score.end());
    soft_bit_metrics(score, top, tone_llr, data);
    ++data;
  }
  return true;
}

// Noise per tone: median power over the frame, the known sync tone left
// out, as a mean (median / ln 2 for exponential power); drawn 15% toward
// the median tone and kept within 0.25 to 64 times it. Signal power: median
// over the 21 sync tones of power above its noise. False when either is not
// a usable positive number.
template <typename Mode>
bool ChannelDecoder<Mode>::tone_noise_levels(Attempt const& a,
                                             std::array<double, kToneRows>& variance,
                                             double& signal) const {
  std::vector<double> values;
  values.reserve(kChannelSymbols);
  for (int tone = 0; tone < kToneRows; ++tone) {
    values.clear();
    for (int symbol = 0; symbol < kChannelSymbols; ++symbol) {
      if (pilot_tone(symbol) != tone) values.push_back(tone_energy(a, symbol, tone));
    }
    variance[static_cast<std::size_t>(tone)] = median_of(values) / std::log(2.0);
  }
  double const pooled = median_of(std::vector<double>(variance.begin(), variance.end()));
  if (!(pooled > std::numeric_limits<double>::min()) || !std::isfinite(pooled)) {
    return false;
  }
  for (auto& value : variance) {
    value = std::clamp(0.85 * value + 0.15 * pooled, 0.25 * pooled, 64.0 * pooled);
  }
  values.clear();
  for (std::size_t block = 0; block < kCostas.size(); ++block) {
    for (int column = 0; column < 7; ++column) {
      int const symbol = static_cast<int>(block) * 36 + column;
      int const tone = kCostas[block][static_cast<std::size_t>(column)];
      values.push_back(std::max(0.0, tone_energy(a, symbol, tone) -
                                         variance[static_cast<std::size_t>(tone)]));
    }
  }
  signal = median_of(values);
  return signal > 0.0 && std::isfinite(signal);
}

// Bursts: per symbol, the 4th weakest of the tones (the known sync tone
// left out) against its tone noise, over its expected value for unit
// exponential power; a symbol over twice the frame's median gets its
// noise raised by 0.75 per unit above that, at most 32 times. burst_hit:
// a data symbol's noise at least doubled. False when the median is not a
// usable positive number.
template <typename Mode>
bool ChannelDecoder<Mode>::burst_factors(Attempt const& a,
                                         std::array<double, kToneRows> const& variance,
                                         std::array<double, kChannelSymbols>& burst,
                                         bool& burst_hit) const {
  for (int symbol = 0; symbol < kChannelSymbols; ++symbol) {
    int const pilot = pilot_tone(symbol);
    std::array<double, kToneRows> ratios{};
    std::size_t used = 0;
    for (int tone = 0; tone < kToneRows; ++tone) {
      if (tone == pilot) continue;
      ratios[used++] = tone_energy(a, symbol, tone) / variance[static_cast<std::size_t>(tone)];
    }
    std::nth_element(ratios.begin(), ratios.begin() + 3, ratios.begin() + used);
    double const expected = pilot >= 0 ? 1.0 / 7 + 1.0 / 6 + 1.0 / 5 + 1.0 / 4
                                       : 1.0 / 8 + 1.0 / 7 + 1.0 / 6 + 1.0 / 5;
    burst[static_cast<std::size_t>(symbol)] = ratios[3] / expected;
  }
  double const reference = median_of(std::vector<double>(burst.begin(), burst.end()));
  if (!(reference > 0.0) || !std::isfinite(reference)) return false;
  for (int symbol = 0; symbol < kChannelSymbols; ++symbol) {
    auto& factor = burst[static_cast<std::size_t>(symbol)];
    factor = 1.0 + std::min(31.0, 0.75 * std::max(0.0, factor / reference - 2.0));
    burst_hit |= pilot_tone(symbol) < 0 && symbol < 72 && factor >= 2.0;
  }
  return true;
}

}  // namespace
}  // namespace js8core
