#pragma once

// Hints from the engine's heard list: callsign hints, heartbeat-reply hints
// for heard stations, and the heartbeat frames for the list round.
// Part of the legacy decoder, included once by legacy_decoder.cpp; see
// channel_decoder.hpp for the class.

#include "channel_decoder.hpp"

namespace js8core {
namespace {

template <typename Mode>
void ChannelDecoder<Mode>::build_hints(dec_data const& data) {
  hints_.clear();
  heard_times_.clear();
  // Callsigns keep their "/P" flag (kHintPortable) here.
  std::uint32_t const own = data.hint_own_call & (0x0FFFFFFFu | kHintPortable);

  // Heard stations, own call and repeats left out. Only those heard at this
  // speed are guessed (speed rule, heard_at_speed); every one keeps its time
  // for the hint time check.
  auto& heard = heard_calls_;
  heard.clear();
  std::vector<std::uint32_t> seen;
  for (std::size_t index = 0; index < data.hint_heard_calls.size(); ++index) {
    std::uint32_t const call = data.hint_heard_calls[index] & (0x0FFFFFFFu | kHintPortable);
    std::uint32_t const base = call & 0x0FFFFFFFu;
    if (base == 0 || base == (own & 0x0FFFFFFFu)) continue;
    if (std::find(seen.begin(), seen.end(), base) != seen.end()) continue;
    seen.push_back(base);
    bool const guessed = heard_at_speed(data.hint_heard_speeds, index, Mode::event_mode);
    if (guessed && heard.size() == kHintMaxHeard) continue;
    if (guessed) heard.push_back(call);
    if (index < data.hint_heard_dt.size() && std::isfinite(data.hint_heard_dt[index])) {
      heard_times_.emplace_back(base, data.hint_heard_dt[index]);
    }
  }

  // Most specific first: heard station to me, anyone to me, heard station to
  // anyone.
  if (own != 0) {
    for (std::uint32_t call : heard) hints_.push_back(directed_hint(call, own));
    hints_.push_back(directed_hint(0, own));
  }
  for (std::uint32_t call : heard) hints_.push_back(directed_hint(call, 0));

  // Heard stroked callsigns (DecodeState::hint_heard_texts). Such a station
  // opens each transmission with its callsign as 50-bit text: a heartbeat or
  // CQ frame (type 0) or an identity frame (type 1). The hint fixes type bits
  // 0 and 1 (bit 2 free: either kind), the text exactly as heard (payload
  // 3-52), data flag clear (72) and first-frame flag set (74). Only those heard
  // at this speed are guessed; every one keeps its time.
  heard_text_times_.clear();
  std::vector<std::uint64_t> texts;
  std::size_t text_hints = 0;
  for (std::size_t index = 0; index < data.hint_heard_texts.size(); ++index) {
    std::uint64_t const text = data.hint_heard_texts[index] & ((std::uint64_t{1} << 50) - 1);
    if (text == 0 || std::find(texts.begin(), texts.end(), text) != texts.end()) continue;
    texts.push_back(text);
    bool const guessed = heard_at_speed(data.hint_heard_text_speeds, index, Mode::event_mode);
    if (guessed && text_hints == kHintMaxHeard) continue;
    if (index < data.hint_heard_text_dt.size() && std::isfinite(data.hint_heard_text_dt[index])) {
      heard_text_times_.emplace_back(text, data.hint_heard_text_dt[index]);
    }
    if (!guessed) continue;
    std::array<std::int8_t, kPayloadBits> hint;
    hint.fill(-1);
    hint[0] = 0;
    hint[1] = 0;
    put_field(hint, 3, 50, text);
    hint[72] = 0;
    hint[74] = 1;
    hints_.push_back(hint);
    ++text_hints;
  }
}

// One hint per heard station and answered station, for the reply hint round.
template <typename Mode>
void ChannelDecoder<Mode>::build_reply_hints() {
  reply_hints_.clear();
  for (std::uint32_t const heard_call : heard_calls_) {
    for (std::uint32_t to : answered_calls_) {
      if (to == (heard_call & 0x0FFFFFFFu)) continue;
      reply_hints_.push_back(heartbeat_reply_hint(heard_call, to));
    }
  }
}

// Heartbeat matching for the list round: each heartbeat heard at this speed
// (speed rule, heard_at_speed; at most kListMaxHeartbeats), as a one-frame
// message.
template <typename Mode>
void ChannelDecoder<Mode>::build_list_frames(dec_data const& data) {
  list_frames_.clear();
  std::size_t heartbeats = 0;
  for (std::size_t index = 0; index < data.hint_heard_heartbeats.size(); ++index) {
    std::string const& text = data.hint_heard_heartbeats[index];
    if (heartbeats == kListMaxHeartbeats) break;
    if (text.size() != 12) continue;
    if (!heard_at_speed(data.hint_heard_heartbeat_speeds, index, Mode::event_mode)) continue;
    ++heartbeats;
    std::array<int, kChannelSymbols> tones{};
    legacy_encode(3, kCostas, text.c_str(), tones.data());
    std::array<float, kCodeLength> sign{};
    for (std::size_t k = 0; k < 29; ++k) {
      for (std::size_t b = 0; b < 3; ++b) {
        sign[3 * k + b] = ((tones[7 + k] >> (2 - b)) & 1) ? 1.0f : -1.0f;
        sign[87 + 3 * k + b] = ((tones[43 + k] >> (2 - b)) & 1) ? 1.0f : -1.0f;
      }
    }
    list_frames_.push_back(sign);
  }
}

}  // namespace
}  // namespace js8core
