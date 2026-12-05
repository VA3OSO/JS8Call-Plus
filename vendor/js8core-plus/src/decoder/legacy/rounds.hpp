#pragma once

// One period: the passes over all candidates, then the retry rounds after
// them (re-subtraction, tone noise, answered-station hints, heartbeat-reply
// hints, heartbeat list), and the reporting of each frame found.
// Part of the legacy decoder, included once by legacy_decoder.cpp; see
// channel_decoder.hpp for the class.

#include "channel_decoder.hpp"

namespace js8core {
namespace {

template <typename Mode>
std::size_t ChannelDecoder<Mode>::operator()(dec_data const& data, int position,
                                             int size, EventEmitter emit) {
  int const pos = std::max(0, position);
  int const count = std::clamp(size, 0, Mode::nmax);
  if (pos >= kJs8NtMax * kJs8RxSampleRate || count == 0) return 0;

  if (data.params.syncStats) emit(events::SyncStart{pos, count});
  load_samples(data, pos, count);

  reported_.clear();
  subtracted_.clear();
  answered_hints_.clear();
  answered_calls_.clear();
  build_hints(data);
  deep_ = data.params.deep;

  Period p{data, emit};
  run_passes(p);
  resubtract_round(p);
  tone_noise_round(p);
  answered_hint_round(p);
  reply_hint_round(p);
  list_round(p);
  return p.decoded.size();
}

template <typename Mode>
void ChannelDecoder<Mode>::load_samples(dec_data const& data, int pos, int count) {
  samples_.fill(0.0f);

  int const available = kJs8NtMax * kJs8RxSampleRate - pos;
  if (available < count) {
    int const first = available;
    int const second = count - first;

    for (int i = 0; i < first; ++i) {
      samples_[static_cast<std::size_t>(i)] =
          static_cast<float>(data.samples[static_cast<std::size_t>(pos + i)]);
    }
    for (int i = 0; i < second; ++i) {
      samples_[static_cast<std::size_t>(first + i)] =
          static_cast<float>(data.samples[static_cast<std::size_t>(i)]);
    }
  } else {
    for (int i = 0; i < count; ++i) {
      samples_[static_cast<std::size_t>(i)] =
          static_cast<float>(data.samples[static_cast<std::size_t>(pos + i)]);
    }
  }
}

// The ordinary passes, then the leftover pass (see kLeftoverSyncShare). An
// ordinary pass that finds no candidates or decodes nothing new ends the
// ordinary passes; the leftover pass always runs.
template <typename Mode>
void ChannelDecoder<Mode>::run_passes(Period& p) {
  for (int pass = 0; pass < kOrdinaryPasses; ++pass) {
    if (!search_pass(p, Round::pass, pass < kSubtractingPasses)) break;
  }
  search_pass(p, Round::leftover, false);
}

template <typename Mode>
bool ChannelDecoder<Mode>::search_pass(Period& p, Round round, bool subtract) {
  dec_data const& data = p.data;
  auto candidates =
      round == Round::leftover
          ? find_candidates(data.params.nfa, data.params.nfb, kMinSync * kLeftoverSyncShare,
                            kMinSync)
          : find_candidates(data.params.nfa, data.params.nfb, kMinSync,
                            std::numeric_limits<float>::infinity());
  if (candidates.empty()) return false;

  int const preferred = data.params.nfqso;
  std::sort(candidates.begin(), candidates.end(),
            [preferred](Candidate const& a, Candidate const& b) {
              float const da = std::abs(a.frequency - preferred);
              float const db = std::abs(b.frequency - preferred);
              if (da < kPreferredHz && db >= kPreferredHz) return true;
              if (db < kPreferredHz && da >= kPreferredHz) return false;
              return std::tie(da, a.frequency) < std::tie(db, b.frequency);
            });

  prepare_baseband();

  Try const plain{.round = round, .subtract = subtract};
  bool improved = false;
  for (auto const& candidate : candidates) {
    if (decode_candidate(p, candidate, plain)) improved = true;
  }
  return improved;
}

template <typename Mode>
bool ChannelDecoder<Mode>::decode_candidate(Period& p, Candidate const& candidate,
                                            Try const& plain) {
  float const frequency = candidate.frequency;
  float const offset = candidate.offset;
  Result r = attempt_decode(p, plain, frequency, offset, p.rescue_budget);
  // Deep, Normal and Slow speeds: a candidate that fails is decoded once
  // more with the smoothed fit (see kFitSmoothShare).
  if (!r.frame && deep_ && Mode::nsps >= kWideMinSymbolSamples) {
    Try const smooth{.round = plain.round,
                     .retry = Retry::smooth_fit,
                     .subtract = plain.subtract,
                     .first_time = r.best_time,
                     .first_delta = r.best_delta};
    Result second = attempt_decode(p, smooth, frequency, offset, p.rescue_budget);
    if (second.fitted) r = std::move(second);
  }
  // A strong-sync candidate that still fails: once more with local-noise
  // readings (see kLocalNoiseMinSync).
  if (!r.frame && r.sync_matches >= kLocalNoiseMinSync) {
    Try const local{.round = plain.round, .retry = Retry::local_noise, .subtract = plain.subtract};
    int retry_rescues = p.rescue_budget;
    r = attempt_decode(p, local, frequency, offset, retry_rescues);
  }
  // Still failing with a dead stretch: once more on the readings weighted
  // by local signal strength (see kDeadStartNoiseFactor).
  if (!r.frame && r.dead_low >= kDeadStartMinLow && r.dead_low <= kDeadStartMaxLow &&
      r.dead_alive >= kDeadStartMinAlive && r.sync_matches >= kDeadStartMinSync) {
    Try const dead{.round = plain.round, .retry = Retry::dead_start, .subtract = plain.subtract};
    int retry_rescues = p.rescue_budget;
    r = attempt_decode(p, dead, frequency, offset, retry_rescues);
  }
  if (!r.frame) {
    if (r.sync_matches >= kOsdMinSyncMatches) p.hint_spots.emplace_back(frequency, offset);
    if (r.sync_matches >= kListMinSync) p.list_spots.emplace_back(frequency, offset);
    return false;
  }
  learn_answered_station(r.payload);
  return report(p, std::move(*r.frame), r.frequency, r.offset, r.hard_errors, r.snr, true);
}

template <typename Mode>
bool ChannelDecoder<Mode>::report(Period& p, Frame&& frame, float frequency, float offset,
                                  int hard_errors, float snr, bool replace_weaker) {
  int const rounded_snr = static_cast<int>(std::round(snr));
  auto [slot, inserted] = p.decoded.try_emplace(std::move(frame), rounded_snr);
  if (!inserted) {
    if (!replace_weaker || slot->second >= rounded_snr) return false;
    slot->second = rounded_snr;
  }
  p.emit(events::Decoded{p.data.params.utc,
                         rounded_snr,
                         offset - Mode::start_seconds,
                         frequency,
                         slot->first.text,
                         slot->first.type,
                         1.0f - hard_errors / static_cast<float>(kBeliefErrorLimit),
                         Mode::event_mode});
  reported_.push_back({frequency, offset, slot->first.text});
  return true;
}

// Re-subtraction round (see kResubtractTones): every subtraction of a frame
// at kResubtractMinSnr or stronger is put back and done again, in the same
// order, with the shorter window; then the candidates next to such a frame
// are searched for again and decoded, without further subtraction. A
// candidate on a reported frame (within kLastTryNearHz and
// kResubtractSkipSeconds) is skipped. The audio is put back afterwards, so
// the rounds below see what the passes left.
template <typename Mode>
void ChannelDecoder<Mode>::resubtract_round(Period& p) {
  dec_data const& data = p.data;
  Try const how{.round = Round::resubtract};
  auto const strong = [](Subtracted const& done) { return done.snr >= kResubtractMinSnr; };
  if (Mode::filter_length == kFilterLength ||
      !std::any_of(subtracted_.begin(), subtracted_.end(), strong)) {
    return;
  }
  float const reach = kResubtractTones * 12000.0f / Mode::nsps;
  std::vector<float> const passes_left(samples_.begin(), samples_.end());
  for (auto const& done : subtracted_) {
    if (!strong(done)) continue;
    for (std::size_t i = 0; i < done.amount.size(); ++i) {
      samples_[done.start + i] += done.amount[i];
    }
  }
  for (auto const& done : subtracted_) {
    if (!strong(done)) continue;
    subtract_reference(make_reference(done.tones, done.frequency), done.offset, short_filter_,
                       nullptr);
  }

  auto candidates = find_candidates(data.params.nfa, data.params.nfb, kMinSync,
                                    std::numeric_limits<float>::infinity());
  std::sort(candidates.begin(), candidates.end(),
            [](Candidate const& a, Candidate const& b) { return a.score > b.score; });
  prepare_baseband();
  int tries = kResubtractTries;
  for (auto const& candidate : candidates) {
    if (tries <= 0) break;
    bool next_to = false;
    for (auto const& done : subtracted_) {
      if (strong(done) && std::abs(done.frequency - candidate.frequency) < reach) {
        next_to = true;
        break;
      }
    }
    if (!next_to) continue;
    bool on_reported = false;
    for (auto const& frame : reported_) {
      if (std::abs(frame.frequency - candidate.frequency) <= kLastTryNearHz &&
          std::abs(frame.offset - candidate.offset) <= kResubtractSkipSeconds) {
        on_reported = true;
        break;
      }
    }
    if (on_reported) continue;
    --tries;

    int retry_rescues = p.rescue_budget;
    Result r = attempt_decode(p, how, candidate.frequency, candidate.offset, retry_rescues);
    if (!r.frame) continue;
    if (report(p, std::move(*r.frame), r.frequency, r.offset, r.hard_errors, r.snr, false)) {
      learn_answered_station(r.payload);
    }
  }
  std::copy(passes_left.begin(), passes_left.end(), samples_.begin());
}

// Tone-noise round (see kToneNoiseSpread): the failed candidates once more,
// on the audio as the passes left it, each tone scored against its own
// noise. No subtraction. A candidate found again in a later pass is tried
// once. Before the hint round, so a heartbeat reply found here names its
// answered station for that round.
template <typename Mode>
void ChannelDecoder<Mode>::tone_noise_round(Period& p) {
  if (p.hint_spots.empty()) return;
  prepare_baseband();
  retry_spots(p, p.hint_spots, Round::tone_noise);
}

// Hint round (see kHeartbeatSnrCommand): the failed candidates once more,
// on the audio as the passes left it, with the answered-station hints only.
// No subtraction. A candidate found again in a later pass is tried once.
template <typename Mode>
void ChannelDecoder<Mode>::answered_hint_round(Period& p) {
  if (answered_hints_.empty() || p.hint_spots.empty()) return;
  prepare_baseband();
  retry_spots(p, p.hint_spots, Round::answered_hints);
}

// Reply hint round (see kListMinSync): the failed candidates once more, on
// the audio as the passes left it, as heartbeat replies from a heard
// station to an answered station. No subtraction. A candidate found again
// in a later pass is tried once.
template <typename Mode>
void ChannelDecoder<Mode>::reply_hint_round(Period& p) {
  if (answered_calls_.empty() || p.list_spots.empty()) return;
  build_reply_hints();
  if (reply_hints_.empty()) return;
  prepare_baseband();
  retry_spots(p, p.list_spots, Round::reply_hints);
}

// List round (see kListMaxShare): the failed candidates once more, on the
// audio as the passes left it, scored against every heartbeat heard
// recently. No subtraction. A candidate found again in a later pass is
// tried once.
template <typename Mode>
void ChannelDecoder<Mode>::list_round(Period& p) {
  if (p.data.hint_heard_heartbeats.empty() || p.list_spots.empty()) return;
  build_list_frames(p.data);
  if (list_frames_.empty()) return;
  prepare_baseband();
  retry_spots(p, p.list_spots, Round::list);
}

// The failed candidates once more in a round after the passes, on the audio
// as the passes left it, with no subtraction and no rescue allowance. A
// candidate found again in a later pass (see kSameSpotHz) is tried once. In the tone-noise round only, a reported heartbeat reply adds its
// answered station for the hint rounds, and the round stops after
// kToneNoiseTries attempts that reached its decoder.
template <typename Mode>
void ChannelDecoder<Mode>::retry_spots(Period& p, std::vector<Spot> const& spots, Round round) {
  bool const tone_noise = round == Round::tone_noise;
  Try const how{.round = round};
  int tries = kToneNoiseTries;
  std::vector<Spot> tried;
  for (auto const& spot : spots) {
    if (tone_noise && tries <= 0) break;
    bool seen = false;
    for (auto const& earlier : tried) {
      if (std::abs(earlier.first - spot.first) < kSameSpotHz &&
          std::abs(earlier.second - spot.second) < kSameSpotSeconds) {
        seen = true;
        break;
      }
    }
    if (seen) continue;
    tried.push_back(spot);

    int no_rescues = 0;
    Result r = attempt_decode(p, how, spot.first, spot.second, no_rescues);
    if (tone_noise && r.tone_noise_tried) --tries;
    if (!r.frame) continue;
    if (report(p, std::move(*r.frame), r.frequency, r.offset, r.hard_errors, r.snr, false) &&
        tone_noise) {
      learn_answered_station(r.payload);
    }
  }
}

}  // namespace
}  // namespace js8core
