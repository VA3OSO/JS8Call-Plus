#pragma once

// Finding candidates: every frequency bin and start time is scored against
// the Costas sync pattern, and the best starts become candidates.
// Part of the legacy decoder, included once by legacy_decoder.cpp; see
// channel_decoder.hpp for the class.

#include "channel_decoder.hpp"

namespace js8core {
namespace {

template <typename Mode>
float ChannelDecoder<Mode>::alignment_score(int offset, float frequency_delta) {
  constexpr float down_rate = 12000.0f / Mode::downsample_factor;
  constexpr float phase_step = kTau / down_rate;

  std::array<std::complex<float>, Mode::downsample_sps> rotation;
  if (frequency_delta != 0.0f) {
    float const step = phase_step * frequency_delta;
    float phase = 0.0f;
    for (int i = 0; i < Mode::downsample_sps; ++i) {
      rotation[static_cast<std::size_t>(i)] = std::polar(1.0f, phase);
      phase = std::fmod(phase + step, kTau);
      if (phase < 0.0f) phase += kTau;
    }
  } else {
    rotation.fill(std::complex<float>{1.0f, 0.0f});
  }

  float score = 0.0f;
  for (int block = 0; block < 3; ++block) {
    for (int column = 0; column < 7; ++column) {
      int const start =
          36 * block * Mode::downsample_sps + offset + column * Mode::downsample_sps;
      if (start < 0 || start + Mode::downsample_sps > kReadSamples<Mode>) {
        continue;
      }

      std::complex<float> sum{0.0f, 0.0f};
      for (int i = 0; i < Mode::downsample_sps; ++i) {
        auto const& wave =
            sync_waveforms_[static_cast<std::size_t>(block)]
                           [static_cast<std::size_t>(column)]
                           [static_cast<std::size_t>(i)];
        sum += channel_[static_cast<std::size_t>(start + i)] *
               std::conj(rotation[static_cast<std::size_t>(i)] * wave);
      }
      score += std::norm(sum);
    }
  }
  return score;
}

template <typename Mode>
std::vector<Candidate> ChannelDecoder<Mode>::find_candidates(int low_hz, int high_hz,
                                                             float min_sync, float max_sync) {
  // Invalid or inverted bands must not reach the polynomial baseline fit or
  // be turned into negative/huge vector allocation sizes.
  if (low_hz >= high_hz || high_hz <= 0 || low_hz > 4910) return {};
  compute_spectra();

  int const requested_width = high_hz - low_hz;
  if (low_hz < 100) {
    low_hz = 100;
    if (requested_width < 100) high_hz = low_hz + requested_width;
  }
  if (high_hz > 4910) {
    high_hz = 4910;
    if (requested_width < 100) low_hz = high_hz - requested_width;
  }

  int const first = std::max(0, static_cast<int>(std::round(low_hz / Mode::bin_hz)));
  int const last = static_cast<int>(std::round(high_hz / Mode::bin_hz));
  // Even a positive-width Hz interval can collapse to a single FFT bin
  // after rounding. The baseline fit divides by (last - first).
  if (first >= last || last + kOversample * (kToneRows - 1) >= Mode::nsps)
    return {};

  compute_baseline(first, last);

  std::vector<Candidate> entries;
  std::vector<Candidate> seconds;
  score_bins(first, last, entries, seconds);
  if (entries.empty() || !scale_scores(entries, seconds)) return {};

  std::vector<Candidate> selected = pick_best_starts(entries, min_sync, max_sync);
  // Second start times, best first, after the ordinary candidates.
  if (!seconds.empty() && selected.size() < kMaxCandidates) {
    pick_second_starts(seconds, min_sync, max_sync, selected);
  }
  return selected;
}

// Power spectra of the period, one per time step, and their sum per bin.
template <typename Mode>
void ChannelDecoder<Mode>::compute_spectra() {
  average_spectrum_.fill(0.0f);

  for (int j = 0; j < Mode::spectra; ++j) {
    int const start = j * Mode::time_step;
    int const stop = start + Mode::fft_span;
    if (stop > Mode::nmax) break;

    for (int i = 0; i < Mode::fft_span; ++i) {
      windowed_[static_cast<std::size_t>(i)] =
          samples_[static_cast<std::size_t>(start + i)] * window_[static_cast<std::size_t>(i)];
    }

    pocketfft::r2c<float>(shape_t{static_cast<std::size_t>(Mode::fft_span)},
                          stride_t{kFloatStride}, stride_t{kComplexStride},
                          shape_t{0}, true, windowed_.data(), spectrum_.data(),
                          1.0f, 1);

    for (int i = 0; i < Mode::nsps; ++i) {
      float const power = std::norm(spectrum_[static_cast<std::size_t>(i)]);
      spectra_[static_cast<std::size_t>(i)][static_cast<std::size_t>(j)] = power;
      average_spectrum_[static_cast<std::size_t>(i)] += power;
    }
  }
}

// Sync score of a frame starting in bin at start step delta: the power of the
// Costas tones over the mean power of the other tones, the best of all three
// Costas blocks, the first two and the last two.
template <typename Mode>
float ChannelDecoder<Mode>::costas_score(int bin, int delta) const {
  std::array<std::array<float, 3>, 2> sums{};

  for (int block = 0; block < 3; ++block) {
    for (int column = 0; column < 7; ++column) {
      int const time = delta + Mode::start_step + kStepsPerSymbol * column +
                       block * 36 * kStepsPerSymbol;
      if (time < 0 || time >= Mode::spectra) continue;

      sums[0][static_cast<std::size_t>(block)] +=
          spectra_[static_cast<std::size_t>(bin + kOversample * kCostas[block][column])]
                  [static_cast<std::size_t>(time)];

      for (int tone = 0; tone < 7; ++tone) {
        sums[1][static_cast<std::size_t>(block)] +=
            spectra_[static_cast<std::size_t>(bin + kOversample * tone)]
                    [static_cast<std::size_t>(time)];
      }
    }
  }

  auto const ratio = [&sums](int from, int to) {
    float signal = 0.0f;
    float total = 0.0f;
    for (int i = from; i <= to; ++i) {
      signal += sums[0][static_cast<std::size_t>(i)];
      total += sums[1][static_cast<std::size_t>(i)];
    }
    return signal / ((total - signal) / 6.0f);
  };

  return std::max({ratio(0, 2), ratio(0, 1), ratio(1, 2)});
}

// Every bin from first to last: its best start time (entries) and its second
// start time (seconds, see kSecondStartMinSteps), with their sync scores.
template <typename Mode>
void ChannelDecoder<Mode>::score_bins(int first, int last, std::vector<Candidate>& entries,
                                      std::vector<Candidate>& seconds) const {
  entries.reserve(static_cast<std::size_t>(last - first + 1));
  seconds.reserve(static_cast<std::size_t>(last - first + 1));
  // The score of every start time tried in the current bin.
  std::vector<float> delta_scores(static_cast<std::size_t>(2 * Mode::search_radius + 1));

  for (int bin = first; bin <= last; ++bin) {
    float best = -std::numeric_limits<float>::infinity();
    int best_offset = -Mode::search_radius;

    for (int delta = -Mode::search_radius; delta <= Mode::search_radius; ++delta) {
      float const score = costas_score(bin, delta);
      delta_scores[static_cast<std::size_t>(delta + Mode::search_radius)] =
          std::isfinite(score) ? score : -std::numeric_limits<float>::infinity();
      if (std::isfinite(score) && score > best) {
        best = score;
        best_offset = delta;
      }
    }

    // The spectra fill the whole 2-symbol FFT span with audio under a window
    // that peaks one symbol in, so a tone scores best when the spectrum
    // starts 2 steps (half a symbol) before it. Counting from the true step
    // (start_step plus those 2) keeps the candidate time on the signal's
    // start instead of 1.5 steps early.
    entries.push_back(Candidate{
        Mode::bin_hz * bin,
        (best_offset + Mode::start_step + 2) * Mode::step_seconds - Mode::start_seconds,
        best});

    // The bin's best local peak at least kSecondStartMinSteps from best_offset.
    float second = -std::numeric_limits<float>::infinity();
    int second_offset = 0;
    int const tried = 2 * Mode::search_radius + 1;
    for (int i = 0; i < tried; ++i) {
      int const delta = i - Mode::search_radius;
      if (std::abs(delta - best_offset) < kSecondStartMinSteps) continue;
      float const value = delta_scores[static_cast<std::size_t>(i)];
      if (i > 0 && delta_scores[static_cast<std::size_t>(i - 1)] > value) continue;
      if (i + 1 < tried && delta_scores[static_cast<std::size_t>(i + 1)] > value) continue;
      if (value > second) {
        second = value;
        second_offset = delta;
      }
    }
    if (std::isfinite(second)) {
      seconds.push_back(Candidate{
          Mode::bin_hz * bin,
          (second_offset + Mode::start_step + 2) * Mode::step_seconds - Mode::start_seconds,
          second});
    }
  }
}

// Scores relative to the bins' 40th-percentile score; false when that is not
// a usable positive number.
template <typename Mode>
bool ChannelDecoder<Mode>::scale_scores(std::vector<Candidate>& entries,
                                        std::vector<Candidate>& seconds) {
  std::vector<float> scores;
  scores.reserve(entries.size());
  for (auto const& entry : entries) scores.push_back(entry.score);

  std::size_t const rank = scores.size() * 4 / 10;
  std::nth_element(scores.begin(), scores.begin() + static_cast<std::ptrdiff_t>(rank),
                   scores.end());
  float const reference = scores[rank];
  if (!std::isfinite(reference) || reference <= 1.0e-12f) return false;

  for (auto& entry : entries) entry.score /= reference;
  for (auto& entry : seconds) entry.score /= reference;
  return true;
}

// The bins' best start times, strongest first, at most kMaxCandidates.
template <typename Mode>
std::vector<Candidate> ChannelDecoder<Mode>::pick_best_starts(
    std::vector<Candidate> const& entries, float min_sync, float max_sync) {
  std::vector<std::size_t> order(entries.size());
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&entries](std::size_t a, std::size_t b) {
    return entries[a].score > entries[b].score;
  });

  std::vector<char> removed(entries.size(), 0);
  std::vector<Candidate> selected;

  for (std::size_t index : order) {
    if (removed[index]) continue;

    Candidate const& candidate = entries[index];
    if (!std::isfinite(candidate.score) || candidate.score < min_sync) break;

    // A candidate scoring max_sync or more is not taken (the leftover pass),
    // but still clears its neighbours, as it would in an ordinary pass.
    if (candidate.score < max_sync) selected.push_back(candidate);
    if (selected.size() >= kMaxCandidates) break;

    // A neighbour is cleared only when its best start time is within one
    // symbol of this candidate's. A neighbour whose best start is elsewhere
    // is another frame, or a frame this candidate's wrong-time score would
    // otherwise hide.
    float const same_start = kSecondStartMinSteps * Mode::step_seconds;
    for (std::size_t other = 0; other < entries.size(); ++other) {
      if (!removed[other] &&
          std::abs(entries[other].frequency - candidate.frequency) <= Mode::az &&
          std::abs(entries[other].offset - candidate.offset) < same_start) {
        removed[other] = 1;
      }
    }
  }
  return selected;
}

// Second start times, best first, added to selected up to kMaxCandidates;
// one per az Hz, and none where a selected best start time is within
// kSecondStartMinSteps.
template <typename Mode>
void ChannelDecoder<Mode>::pick_second_starts(std::vector<Candidate>& seconds, float min_sync,
                                              float max_sync,
                                              std::vector<Candidate>& selected) {
  float const min_apart = kSecondStartMinSteps * Mode::step_seconds;
  std::stable_sort(seconds.begin(), seconds.end(),
                   [](Candidate const& a, Candidate const& b) { return a.score > b.score; });
  std::vector<char> gone(seconds.size(), 0);
  std::size_t const ordinary = selected.size();
  for (std::size_t i = 0; i < seconds.size(); ++i) {
    if (gone[i]) continue;
    Candidate const& candidate = seconds[i];
    if (!std::isfinite(candidate.score) || candidate.score < min_sync) break;
    for (std::size_t j = i + 1; j < seconds.size(); ++j) {
      if (std::abs(seconds[j].frequency - candidate.frequency) <= Mode::az) gone[j] = 1;
    }
    if (candidate.score >= max_sync) continue;
    bool same_start = false;
    for (std::size_t k = 0; k < ordinary; ++k) {
      if (std::abs(selected[k].frequency - candidate.frequency) <= Mode::az &&
          std::abs(selected[k].offset - candidate.offset) < min_apart) {
        same_start = true;
        break;
      }
    }
    if (same_start) continue;
    selected.push_back(candidate);
    if (selected.size() >= kMaxCandidates) break;
  }
}

}  // namespace
}  // namespace js8core
