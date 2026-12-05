#pragma once

// Subtraction: a decoded frame's waveform is rebuilt, fitted to the audio
// and removed, so weaker frames under it can be decoded.
// Part of the legacy decoder, included once by legacy_decoder.cpp; see
// channel_decoder.hpp for the class.

#include "channel_decoder.hpp"

namespace js8core {
namespace {

template <typename Mode>
float ChannelDecoder<Mode>::refine_start(std::vector<std::complex<float>> const& reference,
                                         float offset) const {
  int const base = static_cast<int>(std::lround(offset * 12000.0f));
  auto score = [&](int start) {
    double total = 0.0;
    for (int symbol = 0; symbol < kChannelSymbols; ++symbol) {
      int const r0 = symbol * Mode::nsps;
      std::complex<float> acc{0.0f, 0.0f};
      for (int i = 0; i < Mode::nsps; ++i) {
        int const k = start + r0 + i;
        if (k < 0 || k >= Mode::nmax) continue;
        acc += samples_[static_cast<std::size_t>(k)] *
               std::conj(reference[static_cast<std::size_t>(r0 + i)]);
      }
      total += std::norm(acc);
    }
    return total;
  };
  // A little over half a downsampled sample each way: coarse steps, then
  // every sample around the best coarse step.
  int const half = Mode::nsps / 64 + 6;
  int const coarse = std::max(1, Mode::nsps / 384);
  int best = base;
  double best_score = score(base);
  for (int d = -half; d <= half; d += coarse) {
    double const value = score(base + d);
    if (value > best_score) {
      best_score = value;
      best = base + d;
    }
  }
  int const centre = best;
  for (int d = -coarse + 1; d < coarse; ++d) {
    if (d == 0) continue;
    double const value = score(centre + d);
    if (value > best_score) {
      best_score = value;
      best = centre + d;
    }
  }
  // subtract_reference truncates offset * 12000; keep it on sample `best`.
  return (static_cast<float>(best) + (best >= 0 ? 0.25f : -0.25f)) / 12000.0f;
}

template <typename Mode>
std::vector<std::complex<float>> ChannelDecoder<Mode>::make_reference(
    std::array<int, kChannelSymbols> const& tones, float frequency) {
  float const carrier = kTau * frequency / 12000.0f;
  float phase = 0.0f;

  std::vector<std::complex<float>> reference;
  reference.reserve(kChannelSymbols * Mode::nsps);

  for (int symbol = 0; symbol < kChannelSymbols; ++symbol) {
    float const step = carrier + kTau * static_cast<float>(tones[static_cast<std::size_t>(symbol)]) /
                                      Mode::nsps;
    for (int i = 0; i < Mode::nsps; ++i) {
      reference.push_back(std::polar(1.0f, phase));
      phase = std::fmod(phase + step, kTau);
    }
  }
  return reference;
}

template <typename Mode>
void ChannelDecoder<Mode>::subtract_reference(
    std::vector<std::complex<float>> const& reference, float offset,
    std::array<std::complex<float>, Mode::nmax> const& filter, std::vector<float>* record) {
  int const start = static_cast<int>(offset * 12000.0f);
  std::size_t const reference_start =
      start < 0 ? static_cast<std::size_t>(-start) : 0;
  std::size_t const signal_start = start > 0 ? static_cast<std::size_t>(start) : 0;

  if (reference_start >= reference.size() || signal_start >= samples_.size()) return;

  std::size_t const count =
      std::min(reference.size() - reference_start, samples_.size() - signal_start);

  for (std::size_t i = 0; i < count; ++i) {
    subtract_work_[i] = samples_[signal_start + i] * std::conj(reference[reference_start + i]);
  }
  std::fill(subtract_work_.begin() + static_cast<std::ptrdiff_t>(count),
            subtract_work_.end(), kZero);

  pocketfft::c2c<float>(shape_t{static_cast<std::size_t>(Mode::nmax)},
                        stride_t{kComplexStride}, stride_t{kComplexStride},
                        shape_t{0}, true, subtract_work_.data(),
                        subtract_work_.data(), 1.0f, 1);

  for (std::size_t i = 0; i < subtract_work_.size(); ++i) {
    subtract_work_[i] *= filter[i];
  }

  // The frequency-domain subtraction filter is already normalized by
  // 1/N when it is constructed. As with FFTW_BACKWARD, the inverse here is
  // unscaled; normalizing again would leave only 1/N of the cancellation
  // signal and mask weaker stations during later decode passes.
  pocketfft::c2c<float>(shape_t{static_cast<std::size_t>(Mode::nmax)},
                        stride_t{kComplexStride}, stride_t{kComplexStride},
                        shape_t{0}, false, subtract_work_.data(),
                        subtract_work_.data(), 1.0f, 1);

  if (record) record->resize(count);
  for (std::size_t i = 0; i < count; ++i) {
    float const amount = 2.0f * std::real(subtract_work_[i] * reference[reference_start + i]);
    samples_[signal_start + i] -= amount;
    if (record) (*record)[i] = amount;
  }
}

}  // namespace
}  // namespace js8core
