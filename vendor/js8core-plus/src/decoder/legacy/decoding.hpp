#pragma once

// Decoding one candidate: the steps of an attempt, the passes (belief
// propagation and the last try), the tone-noise and list readings, the
// callsign-hint tries, and the checks every result must pass.
// Part of the legacy decoder, included once by legacy_decoder.cpp; see
// channel_decoder.hpp for the class.

#include "channel_decoder.hpp"

namespace js8core {
namespace {

template <typename Mode>
typename ChannelDecoder<Mode>::Result ChannelDecoder<Mode>::attempt_decode(
    Period const& p, Try const& how, float frequency, float offset, int& rescue_budget) {
  Attempt a(how, p, frequency, offset, rescue_budget);
  std::optional<Frame> frame = run_steps(a);
  return Result{std::move(frame), a.frequency,    a.offset,       a.hard_errors,
                a.snr,            a.payload,      a.fitted,       a.best_time,
                a.best_delta,     a.sync_matches, a.dead_low,     a.dead_alive,
                a.tone_noise_tried};
}

template <typename Mode>
std::optional<Frame> ChannelDecoder<Mode>::run_steps(Attempt& a) {
  constexpr float frequency_resolution = 12000.0f / Mode::fft_span;
  constexpr bool smooth_speed = Mode::nsps >= kWideMinSymbolSamples;

  int const bin = static_cast<int>(std::round(a.frequency / frequency_resolution));
  a.linear_base =
      std::pow(10.0f, 0.1f * (average_spectrum_[static_cast<std::size_t>(bin)] -
                              Mode::baseline_offset));

  extract_channel(a.frequency);
  if (!fit_candidate(a)) return std::nullopt;
  a.fitted = true;
  read_tones(a);

  // Dropped, except at Normal and Slow speeds, where the spread reading
  // decides just before the decode steps (see kWeakSyncMinSpread).
  bool const weak_sync = a.sync_matches < kMinSyncMatches;
  if (weak_sync && !smooth_speed) return std::nullopt;
  if (a.sync_stats && !weak_sync) emit_candidate(a);

  read_bits(a);

  if (weak_sync) {
    build_spread(a);
    if (!a.spread_ready || a.spread_sync < kWeakSyncMinSpread) return std::nullopt;
    if (a.sync_stats) emit_candidate(a);
  }

  Round const round = a.how.round;
  if (round == Round::list) return decode_list(a);
  if (round == Round::tone_noise) return decode_tone_noise(a);
  // The hint rounds run their hints only.
  if (!hint_round(round)) {
    if (auto frame = decode_passes(a)) return frame;
  }
  return decode_hints(a);
}

template <typename Mode>
void ChannelDecoder<Mode>::emit_candidate(Attempt const& a) const {
  events::SyncState event;
  event.kind = events::SyncState::Kind::Candidate;
  event.mode = Mode::event_mode;
  event.frequency = a.frequency;
  event.dt = a.offset;
  event.sync.candidate = a.sync_matches;
  a.emit(event);
}

template <typename Mode>
std::optional<Frame> ChannelDecoder<Mode>::finish(Attempt& a) {
  if (a.sync_stats) {
    events::SyncState event;
    event.kind = events::SyncState::Kind::Decoded;
    event.mode = Mode::event_mode;
    event.frequency = a.frequency;
    event.dt = a.refined_offset;
    event.sync.decoded = a.sync;
    a.emit(event);
  }

  std::string const text = decoder::decode_message(a.payload);
  int const type = frame_type(a.payload);

  std::array<int, kChannelSymbols> tones{};
  legacy_encode(type, kCostas, text.data(), tones.data());

  if (a.how.subtract) {
    auto const reference = make_reference(tones, a.frequency);
    float const sub_offset = refine_start(reference, a.refined_offset);
    Subtracted done{a.frequency, sub_offset, tones, 0, {}};
    subtract_reference(reference, sub_offset, subtract_filter_,
                       &done.amount);
    int const start = static_cast<int>(sub_offset * 12000.0f);
    done.start = start > 0 ? static_cast<std::size_t>(start) : 0;
    subtracted_.push_back(std::move(done));
  }

  float signal_power = 0.0f;
  for (std::size_t i = 0; i < tones.size(); ++i) {
    float const value =
        a.tone_power[static_cast<std::size_t>(tones[i])][i];
    signal_power += value * value;
  }

  a.snr = std::max(10.0f * std::log10(std::max(signal_power / a.linear_base - 1.0f,
                                             1.259e-10f)) - 32.0f,
                 -60.0f);
  if (a.how.subtract) {
    // Only a frame strong enough for the re-subtraction keeps its amounts.
    subtracted_.back().snr = a.snr;
    if (a.snr < kResubtractMinSnr) subtracted_.back().amount = {};
  }

  return Frame{type, text};
}

// The decode steps of one candidate, in the order they run: six belief
// propagation steps (see Belief), then up to four last tries (ordered
// statistics decoding, see LastTry), as a last resort. The first result that
// passes its limits, the CRC check and the readable check is the frame.
//
// Belief propagation on the 2-tone reading used to run before the block
// step. Retired 2026-11-20: it added 4 of 3,132 messages once the block
// step's iterative demapping was in. The 2-tone reading is still built for
// the 2-tone last try.
//
// The 2-tone last try runs only with deep decoding: on 400 noise-only files
// (2026-11-19) it added 32 results reaching the CRC check to the 66 of the
// one-tone and 3-tone last tries, about 1.5 times the chance of a wrong
// message. Belief propagation brought no noise result to the CRC check.
template <typename Mode>
std::optional<Frame> ChannelDecoder<Mode>::decode_passes(Attempt& a) {
  bool const dead_start = a.how.retry == Retry::dead_start;

  for (Belief step : {Belief::amplitude, Belief::logarithmic, Belief::erased_first,
                      Belief::erased_second, Belief::rescue, Belief::block}) {
    // The dead-start retry runs the one-tone steps only.
    if (dead_start && step == Belief::block) continue;
    if (!belief_step(a, step)) continue;
    a.snr = -99.0f;
    if (all_zero(a.codeword)) continue;

    bool const early = step == Belief::amplitude || step == Belief::logarithmic;
    bool const acceptable =
        belief_plausible(a) &&
        !(!early && a.hard_errors > kLaterStepMaxErrors) &&
        !(step == Belief::erased_second && a.hard_errors > kSecondErasureMaxErrors);
    if (!acceptable) {
      a.hard_errors = -1;
      continue;
    }

    if (!decoder::crc_ok(a.payload)) continue;
    if (!frame_readable(a.payload)) continue;
    return finish(a);
  }

  // No last try in the leftover pass (see kLeftoverSyncShare).
  if (a.how.round == Round::leftover) return std::nullopt;

  for (LastTry reading :
       {LastTry::one_tone, LastTry::two_tone, LastTry::three_tone, LastTry::spread}) {
    if (reading == LastTry::two_tone && !deep_) continue;
    // The dead-start retry runs the one-tone last try only.
    if (dead_start && reading != LastTry::one_tone) continue;
    // A result that last_try accepts has passed its own limits.
    if (!last_try(a, reading)) continue;
    a.snr = -99.0f;
    if (all_zero(a.codeword)) continue;

    if (!decoder::crc_ok(a.payload)) continue;
    if (!frame_readable(a.payload)) continue;
    return finish(a);
  }
  return std::nullopt;
}

// One belief propagation step (see Belief). False when the step does not
// run.
template <typename Mode>
bool ChannelDecoder<Mode>::belief_step(Attempt& a, Belief step) {
  if (step == Belief::block) {
    build_block_llr(a, 3, a.block_llr);
    a.hard_errors = decoder::belief_propagation(a.block_llr, a.payload, a.codeword);
    if (a.hard_errors < 0) {
      // Iterative demapping on the spread reading, for every candidate:
      // with no spread its neighbour weight is near zero and it reads each
      // tone on its own.
      build_spread(a);
      if (a.spread_ready) {
        a.hard_errors = decoder::belief_propagation(a.spread_llr, a.payload, a.codeword,
                                                    kDemapIterations, true, &a.spread_scores);
      }
    }
    return true;
  }
  if (step == Belief::rescue) {
    // Rare weak candidates may need more iterations after the early-stall
    // heuristic fires. Bound that work per receive frame and require solid
    // fine Costas synchronization rather than lowering sync thresholds.
    if (a.sync_matches < kRescueMinSyncMatches || a.rescue_budget <= 0) return false;
    --a.rescue_budget;
    std::array<float, 3 * kDataSymbols> rescue_llr = a.pristine_amplitude_llr;
    for (auto& value : rescue_llr) value *= kRescueBoldness;
    a.hard_errors = decoder::belief_propagation(rescue_llr, a.payload, a.codeword,
                                                kRescueIterations, false);
    return true;
  }
  // The erasures stay in place for the steps after them.
  if (step == Belief::erased_first) {
    std::fill(a.amplitude_llr.begin(), a.amplitude_llr.begin() + kErasedBits, 0.0f);
  }
  if (step == Belief::erased_second) {
    std::fill(a.amplitude_llr.begin() + kErasedBits, a.amplitude_llr.begin() + 2 * kErasedBits,
              0.0f);
  }
  a.hard_errors = decoder::belief_propagation(
      step == Belief::logarithmic ? a.logarithmic_llr : a.amplitude_llr, a.payload, a.codeword);
  return true;
}

// One last try (see LastTry): ordered statistics decoding on one reading.
// Ordered statistics decoding always returns its closest codeword, so accept
// it only with good Costas sync and a small discrepancy relative to the
// total evidence; the CRC check still applies. On noise-only audio these two
// limits pass about 3% of attempts before the CRC. The spread last try uses
// the spread reading's own sync count. False when the last try does not run
// or its result fails these limits.
template <typename Mode>
bool ChannelDecoder<Mode>::last_try(Attempt& a, LastTry reading) {
  bool const spread = reading == LastTry::spread;
  if (!spread && a.sync_matches < kOsdMinSyncMatches) return false;
  if (reading == LastTry::three_tone && !deep_ && a.sync_matches < kBlockOsdMinSyncMatches) {
    return false;
  }
  if (spread) {
    build_spread(a);
    if (a.spread_share < kSpreadMinShare || a.spread_sync < kSpreadMinSync) return false;
  }
  if (reading == LastTry::two_tone) build_block_llr(a, 2, a.block2_llr);
  auto const& evidence_llr = reading == LastTry::one_tone     ? a.pristine_amplitude_llr
                             : reading == LastTry::two_tone   ? a.block2_llr
                             : reading == LastTry::three_tone ? a.block_llr
                                                              : a.spread_llr;
  float discrepancy = 0.0f;
  float runner_up = 0.0f;
  float evidence = 0.0f;
  for (float value : evidence_llr) evidence += std::abs(value);
  // Deep, the spread last try, tones 10 Hz apart or closer (not Turbo): the
  // ordering rounds also redo the tone reading (iterative demapping).
  // Candidates are still scored against the plain spread reading.
  bool const demap = deep_ && spread && Mode::nsps >= kSpreadDemapMinSymbolSamples;
  std::array<float, 3 * kDataSymbols> refined{};
  decoder::refine_reliabilities(evidence_llr, kRefineRounds, kRefineFeedback, refined,
                                demap ? &a.spread_scores : nullptr);
  a.hard_errors = decoder::ordered_statistics_decode(
      evidence_llr, a.payload, a.codeword, kOsdOrder, &discrepancy, true, &runner_up, &refined);
  if (a.hard_errors < 0 || evidence <= 0.0f || discrepancy > kOsdMaxDiscrepancy * evidence) {
    return false;
  }
  return runner_up - discrepancy >= kOsdMinRunnerUpGap * evidence;
}

// Tone-noise retry (see kToneNoiseSpread): this reading and belief
// propagation only.
template <typename Mode>
std::optional<Frame> ChannelDecoder<Mode>::decode_tone_noise(Attempt& a) {
  std::array<float, 3 * kDataSymbols> tone_llr{};
  if (!tone_noise_reading(a, tone_llr)) return std::nullopt;

  a.tone_noise_tried = true;
  a.hard_errors = decoder::belief_propagation(tone_llr, a.payload, a.codeword);
  a.snr = -99.0f;
  bool const acceptable = belief_plausible(a) && !all_zero(a.codeword) &&
                          decoder::crc_ok(a.payload) && frame_readable(a.payload);
  if (!acceptable) {
    a.hard_errors = -1;
    return std::nullopt;
  }
  return finish(a);
}

// List round (see kListMaxShare): score against every listed frame.
template <typename Mode>
std::optional<Frame> ChannelDecoder<Mode>::decode_list(Attempt& a) {
  if (a.sync_matches < kListMinSync || list_frames_.empty()) return std::nullopt;
  if (a.frequency > kGuessMaxHz) return std::nullopt;
  build_block_llr(a, 3, a.block_llr);
  float evidence_one = 0.0f;
  float evidence_three = 0.0f;
  for (float value : a.pristine_amplitude_llr) evidence_one += std::abs(value);
  for (float value : a.block_llr) evidence_three += std::abs(value);
  if (!(evidence_one > 0.0f) || !(evidence_three > 0.0f)) return std::nullopt;
  float best = 3.0f;
  float runner_up = 3.0f;
  std::size_t which = 0;
  for (std::size_t entry = 0; entry < list_frames_.size(); ++entry) {
    auto const& sign = list_frames_[entry];
    float dot_one = 0.0f;
    float dot_three = 0.0f;
    for (std::size_t i = 0; i < static_cast<std::size_t>(kCodeLength); ++i) {
      dot_one += a.pristine_amplitude_llr[i] * sign[i];
      dot_three += a.block_llr[i] * sign[i];
    }
    float const share = std::min(0.5f * (evidence_one - dot_one) / evidence_one,
                                 0.5f * (evidence_three - dot_three) / evidence_three);
    if (share < best) {
      runner_up = best;
      best = share;
      which = entry;
    } else if (share < runner_up) {
      runner_up = share;
    }
  }
  if (best > kListMaxShare || runner_up < kListMinRunnerUp * best) return std::nullopt;
  auto const& sign = list_frames_[which];
  a.hard_errors = 0;
  for (std::size_t i = 0; i < static_cast<std::size_t>(kCodeLength); ++i) {
    a.codeword[i] = sign[i] > 0.0f ? 1 : 0;
    if ((a.pristine_amplitude_llr[i] > 0.0f) != (a.codeword[i] != 0)) ++a.hard_errors;
  }
  for (std::size_t i = 0; i < kPayloadBits; ++i) a.payload[i] = a.codeword[kPayloadBits + i];
  a.snr = -99.0f;
  if (!decoder::crc_ok(a.payload) || !frame_readable(a.payload) ||
      !sender_time_ok(a.payload, a.offset)) {
    a.hard_errors = -1;
    return std::nullopt;
  }
  return finish(a);
}

// Callsign hints: retry a weak signal that failed every pass above as a
// directed frame whose callsigns are known (see DecodeState). Each hint
// fixes its bits as certain, then belief propagation and ordered
// statistics decoding solve the remaining bits. A result must keep the
// hinted bits, pass the CRC and stay within the discrepancy limit measured
// against the received evidence.
//
// In the hint rounds the hints are the answered-station hints or the reply
// hints instead; see kHeartbeatSnrCommand for what runs in each mode.
template <typename Mode>
std::optional<Frame> ChannelDecoder<Mode>::decode_hints(Attempt& a) {
  // No callsign hints in the dead-start retry: on its weighted reading too
  // little is left to check a hint's guess. Tested with hints on 1,420 saved
  // live periods: 2 of the 25 frames gained named a callsign heard in no
  // other live frame, and a made-up heard list gave 1 wrong frame.
  if (a.how.retry == Retry::dead_start) return std::nullopt;
  // No guess above kGuessMaxHz.
  if (a.frequency > kGuessMaxHz) return std::nullopt;
  Round const round = a.how.round;
  auto const& active_hints = round == Round::answered_hints ? answered_hints_
                           : round == Round::reply_hints    ? reply_hints_
                                                            : hints_;
  if (active_hints.empty() || a.sync_matches < kOsdMinSyncMatches) return std::nullopt;
  // The passes above built the 3-tone reading; the hint rounds skipped them.
  if (hint_round(round)) build_block_llr(a, 3, a.block_llr);

  using Evidence = std::array<float, 3 * kDataSymbols>;
  for (Evidence const* evidence_llr :
       {static_cast<Evidence const*>(&a.pristine_amplitude_llr),
        static_cast<Evidence const*>(&a.block_llr)}) {
    float evidence = 0.0f;
    float strongest = 0.0f;
    for (float value : *evidence_llr) {
      evidence += std::abs(value);
      strongest = std::max(strongest, std::abs(value));
    }
    if (evidence <= 0.0f) continue;
    float const certain = kHintCertainFactor * strongest + kHintCertainExtra;

    for (auto const& hint : active_hints) {
      auto hinted_llr = *evidence_llr;
      for (std::size_t bit = 0; bit < kPayloadBits; ++bit) {
        if (hint[bit] < 0) continue;
        hinted_llr[kPayloadBits + bit] = hint[bit] ? certain : -certain;
      }

      // The hinted bits must survive, and a directed frame must be well
      // formed: its 6-bit number field (payload 66-71) is 0 unless the 5-bit
      // command (payload 59-63) is SNR or HEARTBEAT SNR.
      auto keeps_hint = [&] {
        for (std::size_t bit = 0; bit < kPayloadBits; ++bit) {
          if (hint[bit] >= 0 && a.payload[bit] != hint[bit]) return false;
        }
        if (!is_directed(a.payload)) return true;
        auto const command = field(a.payload, 59, 5);
        return field(a.payload, 66, 6) == 0 || command == kSnrCommand ||
               command == kHeartbeatSnrCommand;
      };
      auto within_limit = [&] {
        float discrepancy = 0.0f;
        a.hard_errors = 0;
        for (std::size_t i = 0; i < kCodeLength; ++i) {
          if (((*evidence_llr)[i] > 0.0f) != (a.codeword[i] != 0)) {
            discrepancy += std::abs((*evidence_llr)[i]);
            ++a.hard_errors;
          }
        }
        return discrepancy <= kHintMaxDiscrepancy * evidence;
      };

      // Belief propagation is tried on the standard metrics only; on the
      // block-detection metrics it found nothing that ordered statistics
      // decoding missed.
      // Hint round, Normal mode: belief propagation on both readings and no
      // ordered statistics decoding. Hint round, Deep: as the callsign hints.
      bool const block = evidence_llr == &a.block_llr;
      bool const safe_round = hint_round(round) && !deep_;
      for (bool ordered : {false, true}) {
        if (ordered ? safe_round : (block && !safe_round)) continue;
        float unused = 0.0f;
        int const result = ordered
            ? decoder::ordered_statistics_decode(hinted_llr, a.payload, a.codeword,
                                                 kOsdOrder, &unused)
            : decoder::belief_propagation(hinted_llr, a.payload, a.codeword);
        if (result < 0 || !keeps_hint() || !decoder::crc_ok(a.payload) ||
            !frame_readable(a.payload) || !within_limit() ||
            !sender_time_ok(a.payload, a.offset)) {
          continue;
        }
        return finish(a);
      }
    }
  }

  a.hard_errors = -1;
  return std::nullopt;
}

}  // namespace
}  // namespace js8core
