#pragma once

// Legacy decoder: settings (each with the measurement that set it) and the
// small helpers every part uses. Included once, through legacy_decoder.cpp.

#include "js8core/decoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Eigen/Dense>
#define POCKETFFT_CACHE_SIZE 1000000
#include "pocketfft/pocketfft_hdronly.h"

#include "js8core/compat/numbers.hpp"
#include "js8core/protocol/constants.hpp"
#include "js8core/protocol/costas.hpp"
#include "js8core/protocol/varicode.hpp"

#include "../decoder_tables.hpp"
#include "../ldpc.hpp"

namespace js8core {

using dec_data = DecodeState;
using EventEmitter = std::function<void(events::Variant const&)>;
using namespace decoder::data;

namespace {

using namespace decoder::data;

using shape_t = std::vector<std::size_t>;
using stride_t = std::vector<std::ptrdiff_t>;

constexpr std::ptrdiff_t kComplexStride =
    static_cast<std::ptrdiff_t>(sizeof(std::complex<float>));
constexpr std::ptrdiff_t kFloatStride = static_cast<std::ptrdiff_t>(sizeof(float));
constexpr std::complex<float> kZero{0.0f, 0.0f};

// Value of bits first to first + count - 1, most significant first.
template <std::size_t N>
std::uint64_t field(std::array<std::int8_t, N> const& bits, std::size_t first,
                    std::size_t count) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < count; ++i) {
    value = (value << 1) | static_cast<std::uint64_t>(bits[first + i]);
  }
  return value;
}

// Sets bits first to first + count - 1 to value, most significant first.
template <std::size_t N>
void put_field(std::array<std::int8_t, N>& bits, std::size_t first, std::size_t count,
               std::uint64_t value) {
  for (std::size_t i = 0; i < count; ++i) {
    bits[first + i] = static_cast<std::int8_t>((value >> (count - 1 - i)) & 1u);
  }
}

// Frame type: payload bits 72 to 74.
template <std::size_t N>
int frame_type(std::array<std::int8_t, N> const& payload) {
  return static_cast<int>(field(payload, 72, 3));
}

// A directed frame: the 3-bit frame type at the start of the message is 3.
template <std::size_t N>
bool is_directed(std::array<std::int8_t, N> const& payload) {
  return field(payload, 0, 3) == 3;
}

// True when every bit is 0. Such a result is not taken as a frame.
template <std::size_t N>
bool all_zero(std::array<std::int8_t, N> const& bits) {
  return std::all_of(bits.begin(), bits.end(), [](std::int8_t bit) { return bit == 0; });
}

// Ordered statistics decoding limits, set on synthetic Normal-speed signals
// and noise-only audio (2026-11-18): order 2, at least 9 of 21 Costas tones
// matching, and a discrepancy of at most 6.5% of the total |LLR|. The last
// tries also search 3 and 4 flips through the preprocessing rules
// (ldpc.cpp).
constexpr int kOsdOrder = 2;
constexpr int kOsdMinSyncMatches = 9;
// Without deep decoding, the 3-tone last try needs one more Costas
// tone. On 2026-11-19 test sets (fading, fade-free, 60 overlapping signals
// per file) it gave 2 right and 2 wrong messages at exactly 9, while the
// 1-tone last try gave 21 right and none wrong at 9. Four events only.
constexpr int kBlockOsdMinSyncMatches = 10;
constexpr float kOsdMaxDiscrepancy = 0.065f;
// A last-try answer must also beat the runner-up candidate by at least 0.25%
// of the total |LLR| (Forney's test, approximated with the runner-up).
// Measured 2026-11-19 on six test sets (fading, fade-free, 60 overlapping
// signals per file; two seeds each): 0.2% gave about 41% fewer last-try
// results reaching the CRC check (each a 1 in 4,096 chance of a wrong
// message) for 1.6% fewer messages. With the refined search below, 0.25%
// gives more messages and fewer such results than the decoder before it at
// 0.2% (Normal 2,966 against 2,907 messages, 2,867 against 3,159 results;
// Deep 3,108 against 3,061, 4,425 against 5,068).
constexpr float kOsdMinRunnerUpGap = 0.0025f;
// Fewest of the 21 sync tones a candidate must read right to go on. With
// fewer it is dropped, except at Normal and Slow speeds, where the spread
// reading decides (see kWeakSyncMinSpread).
constexpr int kMinSyncMatches = 7;
// Belief propagation limits, JS8Call's own (JS8Call-improved v3.0.3,
// JS8_Mode/JS8.cpp). A result is dropped when it disagrees with the reading
// on kBeliefErrorLimit or more of the 174 bits; on more than
// kLowSyncMaxErrors when the sync score is under kLowSyncScore; on more than
// kLaterStepMaxErrors after the first two steps; and on more than
// kSecondErasureMaxErrors in the second erasure step.
constexpr int kBeliefErrorLimit = 60;
constexpr float kLowSyncScore = 2.0f;
constexpr int kLowSyncMaxErrors = 35;
constexpr int kLaterStepMaxErrors = 39;
constexpr int kSecondErasureMaxErrors = 30;
// The erasure steps set bit readings to zero: the first kErasedBits, then
// the next kErasedBits as well.
constexpr int kErasedBits = 24;
// Rescue step: belief propagation once more on the untouched one-tone
// reading made kRescueBoldness times bolder, for kRescueIterations rounds
// with no early stop, for candidates with at least kRescueMinSyncMatches
// sync tones right, at most kRescueBudget times per period and speed.
constexpr int kRescueMinSyncMatches = 9;
constexpr int kRescueIterations = 150;
constexpr float kRescueBoldness = 1.5f;
constexpr int kRescueBudget = 32;
// Rounds of belief propagation with iterative demapping on the spread
// reading.
constexpr int kDemapIterations = 60;
// Readings are scaled to unit spread, then multiplied by this factor. Deep
// uses 6.0: measured 2026-11-19, it decodes a few more messages on fading
// and crowded sets, loses none and adds no wrong messages, but a crowded
// band takes about 1.4 times as long, so Normal keeps 2.83.
constexpr float kReadingScale = 2.83f;
constexpr float kReadingScaleDeep = 6.0f;
// Passes over the candidates per period before the leftover pass; the first
// kSubtractingPasses of them subtract each frame they decode.
constexpr int kOrdinaryPasses = 3;
constexpr int kSubtractingPasses = 2;
// Candidates within this many Hz of the operator's frequency are decoded
// first.
constexpr float kPreferredHz = 10.0f;
// Two failed candidates within this of each other are one spot for the
// rounds after the passes, tried once.
constexpr float kSameSpotHz = 0.5f;
constexpr float kSameSpotSeconds = 0.01f;
// The re-subtraction round skips a candidate within this many Hz (and
// kResubtractSkipSeconds) of a frame already reported this period.
// Until 2026-12-03 it was also the near-frame rule: a frame from the last try,
// the tone-noise retry, the list round or the answered-station hint round was
// refused when a frame with different text was reported within 3 Hz and
// 0.05 s of it. Made and tuned on real-style test sets only, where two
// stations never share a frequency at the same time. On the live band it
// refused real heartbeat replies sent on top of another reply to the same
// heartbeat, such as "WD4U: KD3CAQ HEARTBEAT SNR -05" 1.5 Hz from
// "KB1MCT: KD3CAQ HEARTBEAT SNR -05". Removed; on recorded band audio
// Normal +0.12%, Deep +0.12%, nothing lost.
constexpr float kLastTryNearHz = 3.0f;
// A frame that passes the CRC check is still refused, at every pass and for
// callsign hints, when no unpacker reads it: fast data when type bit 4 is
// set, else data, heartbeat, compound or directed (JS8Call-improved's order).
// Such a frame would be shown as its 12 raw characters. Measured 2026-11-24
// and 2026-11-25: 0 of 18,500 live frames that
// 2 or more decoders agreed on and 0 of 23,004 right test-set frames are
// unreadable; 33.5% of random frames are. On the 48 real-style sets wrong
// frames 13 to 9 (Deep 25 to 12), no right frame lost, Deep 1 right frame
// gained where a refused wrong frame had stood.
bool frame_readable(std::array<std::int8_t, 87> const& payload) {
  namespace vc = js8core::protocol::varicode;
  std::string const frame = decoder::decode_message(payload);
  int const type = frame_type(payload);
  if (type & 4) return !vc::unpack_fast_data_message(frame).empty();
  if (!vc::unpack_data_message(frame).empty()) return true;
  std::uint8_t kind = 0;
  std::uint8_t bits3 = 0;
  bool alt = false;
  if (vc::unpack_heartbeat_message(frame, &kind, &alt, &bits3).size() >= 2) return true;
  kind = 0;
  bits3 = 0;
  std::uint16_t num = 0;
  if (vc::unpack_compound_message(frame, &kind, &num, &bits3).size() >= 2) return true;
  kind = 0;
  return !vc::unpack_directed_message(frame, &kind).empty();
}
// Second start time per frequency (2026-11-24). The candidate search keeps
// each frequency bin's best-scoring start time; on a fading frame that one can
// be wrong and the right one comes second. Each bin therefore also offers its
// best local peak at least kSecondStartMinSteps steps (1 symbol) from its best
// start time. These are picked after the ordinary candidates, with the same
// sync minimum and candidate limit, and dropped where a picked candidate
// within az Hz already starts within kSecondStartMinSteps steps. On the four
// Fast-speed fading sets of real-style traffic, all 467 frames it gained came
// from a second start time within 0.03 s of the true start, while the best
// start time was 0.3 to 5 s off.
constexpr int kSecondStartMinSteps = kStepsPerSymbol;
// Leftover pass (2026-11-24): after the ordinary passes, one more candidate
// search on the audio left after subtraction, taking only candidates that
// score from kLeftoverSyncShare x kMinSync up to (not including) kMinSync, no
// subtraction, and no last try: on real-style traffic the last try there
// made 24 wrong frames for 792 right ones, the belief propagation steps 0
// wrong for 2,561 right. With the second start time, 48 real-style sets:
// whole messages 138,380 to 140,624 of 268,800 (+1.6%), wrong frames 12 to
// 13; decode time +13% to +129%.
constexpr float kLeftoverSyncShare = 0.8f;
// The last try orders its search by a short, damped re-run of belief
// propagation on the same evidence instead of the evidence alone (Zhang, Yue,
// Li, Vucetic, arXiv 2306.00443, 2023): floor(girth / 4) + 1 = 3 rounds for
// this code's girth of 8. Candidates are still scored against the evidence.
constexpr int kRefineRounds = 3;
constexpr float kRefineFeedback = 0.6f;
// Fast fading (frequency spread near or above the 6.25 Hz tone spacing)
// spreads each tone's power onto its neighbours, and JS8 maps bits straight
// to tone numbers (no Gray code), so a misread neighbour costs up to 3 bits.
// The spread reading scores each tone by its own power and its neighbours',
// weighted t / (1 + t) / noise with t measured on the 21 known sync tones (the
// standard detector for a Rayleigh-faded tone of known spread; WSJT-X's Q65
// fast-fading decoder uses the same form). Bits are summed over all 8 tones.
// The block step tries belief propagation with iterative demapping on it for
// every candidate that failed the 3-tone reading (2026-11-20). The spread
// last try runs on it only when the sync tones show spread (neighbour signal at
// least kSpreadMinShare of the centre's) and kSpreadMinSync sync tones are
// read right by the spread reading. Measured 2026-11-19 and 2026-11-20 on
// 10 Hz fading: at Normal speed nothing decoded before, about half after at
// 0 to -4 dB and 28% at -8 dB; at Fast 139 to 353 of 800 messages.
constexpr float kSpreadMinShare = 0.2f;
constexpr int kSpreadMinSync = 9;
// Deep only: the spread last try's search is ordered with iterative demapping when a
// symbol has at least this many samples (tones 10 Hz apart or closer). On
// 10 Hz fading (2026-11-20) it added 9 of 587 messages at Normal speed and 2
// at Fast, for 5.6% and 1.4% more wrong-message chances there; at Turbo
// (tones 20 Hz apart) it added none.
constexpr int kSpreadDemapMinSymbolSamples = 1200;
// The plain spread reading's tone scores are multiplied by this factor
// (2026-11-22): 1.4 in Normal mode, 2.5 in Deep. Measured against known bits,
// the reading was 1.4 times too timid on fade-free audio (the factor at which
// it carries the most information; Wu, El-Khamy, Lee and Kang, IEEE WCNC
// 2013), and belief propagation with iterative demapping decodes more with a
// bolder reading still. Normal mode at 1.4: 26,402 against 26,049 messages of
// 53,286 sent over all four speeds (+1.4%), crowded-band time +2%. At 2.5:
// +2.1%, wrong messages 3 against 4, crowded-band time +11%, so 2.5 is for
// Deep only (Normal speed +2.0%, Fast, Turbo and Slow +1.0% to +1.1%, the
// same wrong messages, crowded-band time +9%). The wide spread reading is not
// scaled: at 1.4 and above the 10 Hz fading sets lost messages.
constexpr double kSpreadBoldness = 1.4;
constexpr double kSpreadBoldnessDeep = 2.5;

// Wide spread reading (2026-11-20), tones 6.25 Hz apart or closer (Normal and
// Slow): the signal is cut out again kWideExtraTones wider on each side, and
// each tone is scored from the bins up to kWideReach tones away, weighted
// t / (1 + t) / noise with t measured on the sync tones and the noise from
// bins at least kWideReach + 2 tones away. It replaces the spread reading
// when its own neighbour share is at least kWideMinShare. On 10 Hz fading it
// added 33% to 38% more messages, with fewer wrong-message chances; at Fast
// (tones 10 Hz apart) it lost messages.
//
// The reach is the same in Hz at Normal and Slow, 12.5 Hz each side: 2 tones
// at Normal, 4 at Slow (tones 3.125 Hz apart). WSJT-X's Q65 likewise sizes its
// fast-fading window from spread times symbol time. With reach 2 at Slow, 10 Hz
// fading decoded nothing; reach 4 decoded 51 of 800 on fresh sets with no loss
// elsewhere (2026-11-19). At Normal speed, reach 4 was worse than 2.
constexpr int kWideMinSymbolSamples = 1920;
constexpr int kWideLongSymbolSamples = 3840;
constexpr double kWideMinShare = 0.2;
template <typename Mode>
inline constexpr int kWideReach = Mode::nsps >= kWideLongSymbolSamples ? 4 : 2;
template <typename Mode>
inline constexpr int kWideExtraTones = kWideReach<Mode> + 2;
template <typename Mode>
inline constexpr int kWideLow = -1 - kWideExtraTones<Mode>;          // lowest bin, tones
template <typename Mode>
inline constexpr int kWideHigh = kToneRows + kWideExtraTones<Mode>;  // highest bin, tones
template <typename Mode>
inline constexpr int kWideBins = kWideHigh<Mode> - kWideLow<Mode> + 1;

// Fit smoothing and weak-sync rescue (2026-11-20), Normal and Slow speeds
// (kWideMinSymbolSamples). Under fast fading a sync tone's power spreads onto
// its neighbours, so the time and frequency fit, which scores each sync tone
// in one bin, goes wrong, and the 6-sync-tone check drops signals whose fit
// is right. Smoothing: the fit's score is summed over the whole sync pattern
// shifted by -2 to +2 tones, weighted 1, 4, 6, 4, 1 (2 passes of WSJT-X's
// 1-2-1 filter, smo121, as its Q65 decoder smooths before sync). Normal mode
// redoes the fit smoothed when the sync score 1 tone either side is at least
// kFitSmoothShare of the score at the fitted point. Deep instead decodes each
// candidate with the plain fit first and, if that fails, once more with the
// smoothed fit, as WSJT-X's Q65 decoder retries fits and keeps the first
// decode that passes the CRC. Rescue: a candidate with 6 or fewer sync tones
// read right goes on if the spread reading reads at least kWeakSyncMinSpread
// right. Measured on 10 Hz fading: Normal mode +11% at Normal speed and
// 49 -> 68 of 800 at Slow, with no losses; Deep also +5.9% on ordinary sets,
// at 1.9 times the wrong-message chances and 1.6 times the crowded-band time.
constexpr int kFitSmoothReach = 2;
constexpr std::array<double, 2 * kFitSmoothReach + 1> kFitSmoothWeights{
    0.0625, 0.25, 0.375, 0.25, 0.0625};
constexpr double kFitSmoothShare = 0.5;
constexpr int kWeakSyncMinSpread = 7;

// Local-noise retry (2026-11-26). A candidate that fails every pass, with at
// least kLocalNoiseMinSync of its 21 sync tones matching, is decoded once more
// with each data symbol's readings divided by the local noise: per symbol the
// median power of the 7 tones other than the strongest, averaged over that
// symbol and the kLocalNoiseReach symbols each side within its data half. The
// retry uses its own copy of the pass-5 rescue allowance. Measured on 1,045
// live Normal periods: +30 frames (23 that no decoder got), 0 lost; on the 48
// real-traffic sets +313 right frames, wrong 9 -> 10, 2 right frames lost;
// in Deep +224 right frames, wrong 12 -> 12, 8 right frames lost.
constexpr int kLocalNoiseMinSync = 14;
constexpr int kLocalNoiseReach = 1;

// Dead-start retry (2026-12-01). A JS8Call station that starts transmitting
// late cuts the first symbols of its frame, and fading or a burst can leave
// another stretch of a frame dead; the plain reading scores dead symbols at
// full weight. A candidate that fails every try above (local-noise retry
// included) is decoded once more with each data symbol's one-tone readings
// multiplied by a weight for the signal strength around it: per symbol the
// power of the strongest tone less kDeadStartNoiseFactor times the mean power
// of the other 7 (about zero on noise), averaged over kDeadStartWindow
// symbols, square root taken, divided by the frame's own level (the value
// kDeadStartLevelShare of its 79 symbols stay under) and capped at 1. It runs
// only with at least kDeadStartMinSync sync matches, kDeadStartMinLow to
// kDeadStartMaxLow symbols under weight kDeadStartLow and at least
// kDeadStartMinAlive of the 58 data symbols at or over it. The retry runs
// belief propagation on the one-tone readings and the one-tone last try, no
// callsign hints. Measured on all 1,420 saved live periods: Normal +0.26%,
// Deep +0.14%, nothing lost, no wrong frame on a made-up heard list or on
// noise; processor time +2.8% to +3.2% Normal, +1.7% Deep; 48 lab sets
// +0.11% right frames, wrong frames 0.0025% to 0.0030% of frames shown.
constexpr float kDeadStartNoiseFactor = 5.0f;
constexpr int kDeadStartWindow = 7;
constexpr float kDeadStartLevelShare = 0.75f;
constexpr float kDeadStartLow = 0.5f;
constexpr int kDeadStartMinLow = 6;
constexpr int kDeadStartMaxLow = 60;
constexpr int kDeadStartMinSync = 9;
constexpr int kDeadStartMinAlive = 24;

// Tone-noise retry (2026-11-28). The readings above score every tone of a
// symbol against one noise level. With interference on one or a few of the 8
// tones, or a noise burst on some symbols, the hit tones give a few large,
// wrong bit scores that stall belief propagation.
// A candidate with at least kOsdMinSyncMatches of its 21 sync tones matching
// that fails every pass (local-noise retry included) is decoded once more
// after the passes, on the audio they leave, with no subtraction: belief
// propagation only, with each tone scored against its own noise level, the
// median power of that tone over the frame (the known sync tone left out),
// and every symbol's level raised when a burst hits it. It runs only when
// one tone's noise is at least kToneNoiseSpread times another's or a burst
// hits a data symbol, at most kToneNoiseTries times per period and speed.
// Run inside the passes instead, a weak frame found this way was subtracted
// while stronger frames still overlapped it, and two of those were lost.
// Idea from JS8Core's adaptive whitening (bcea46c, MIT).
constexpr double kToneNoiseSpread = 2.5;
constexpr int kToneNoiseTries = 4;

// Neighbour re-subtraction (2026-11-29). The passes subtract each decoded
// frame with a smoothing window of kFilterSymbols symbols, which averages out
// noise but follows a fading signal slowly; what a strong fading signal leaves
// behind can hide a weak frame next to it. In every sort of the live misses
// the largest group decoded with a window of kFilterLength samples instead.
// Most of those frames show too few sync tones next to the strong frame's
// leftover to be a candidate at all. So after
// the passes every subtraction of a frame at kResubtractMinSnr or stronger is
// put back and done again, in the same order, with the kFilterLength window
// (a weaker frame leaves too little behind; on the live clips of 2026-11-29,
// 123 of the round's 129 frames sat next to a frame at -10 dB or stronger,
// and 1,632 of 4,054 subtracted frames were that strong). Candidates are
// searched for again, and those within kResubtractTones tone steps of such a
// frame (their tones overlap) are decoded, strongest first, at most
// kResubtractTries per period and speed, with no further subtraction. The
// audio is restored afterwards. Not at Turbo, whose window is kFilterLength
// already.
constexpr int kResubtractTones = 8;
constexpr int kResubtractTries = 50;
constexpr float kResubtractSkipSeconds = 0.1f;
constexpr float kResubtractMinSnr = -10.0f;

// Heartbeat replies from heard stations (2026-12-03). Replaces the
// whole-message matching of 2026-11-28, which took the SNR from a list of
// whole frames. After the hint round, each candidate that failed with at
// least kListMinSync of its 21 sync tones matching is tried once more, on the
// audio as the passes left it, when its new fit has at least
// kOsdMinSyncMatches (as every hint try), with one hint per heard station (the engine's
// DecodeState::hint_heard_calls, at most kHintMaxHeard) and station answered
// by a heartbeat reply decoded this period: the frame type, both callsigns,
// the command HEARTBEAT SNR and the flags are fixed (69 of 87 bits); the SNR
// number and the CRC bits are decoded from the audio, with the rules and
// checks of the answered-station hint (see kHeartbeatSnrCommand). The SNR is
// never taken from a list.
//
// Heartbeat matching (2026-12-02): the list round scores the same candidates
// against every heartbeat frame heard recently (DecodeState::
// hint_heard_heartbeats, at most kListMaxHeartbeats, newest first), each a
// one-frame message (type 3) as heard. A station sends the same heartbeat
// frame every time. A frame's score is the share of the reading's total
// strength that disagrees with it, the smaller of the 1-tone and the 3-tone
// reading's. The best frame is kept when its score is at most kListMaxShare
// and the runner-up's is at least kListMinRunnerUp times larger. No LDPC
// decode, and the CRC gives no protection: every listed frame is a valid
// frame. Limits from the list-matching test of 2026-11-22.
// Tested on 1,420 saved live periods with the heartbeats js8core-plus decoded
// in the 24 hours before each (median 103 frames, largest 139): Normal +0.20%
// frames for +1.1% processor, Deep +0.16% for +0.2%, none lost; no frame with
// a made-up list (the callsigns changed) and none on 1,600 noise-only files.
constexpr int kListMinSync = 7;
constexpr float kListMaxShare = 0.16f;
constexpr float kListMinRunnerUp = 1.5f;
constexpr std::size_t kListMaxHeartbeats = 150;

// Answered-station hint (2026-11-27). A heartbeat reply reads
// "<sender>: <answered station> HEARTBEAT SNR nn", so every directed frame
// with the HEARTBEAT SNR command decoded in a period names a station being
// answered. After the ordinary passes, each candidate that failed with at
// least kOsdMinSyncMatches of its 21 sync tones matching is tried once more
// on the audio left after subtraction, with one hint per answered station and
// nothing else: the frame type, the answered station, the command and the
// flags are fixed (41 of 87 bits); the sender, the SNR and the CRC bits are
// decoded from the audio. A result must keep the hint, pass the CRC, be
// readable and stay within kHintMaxDiscrepancy. Normal mode uses belief propagation only, on
// the 1-tone and the 3-tone reading; Deep uses belief propagation on the
// 1-tone reading and the last try on both. Measured on 1,441 live Normal
// periods: Normal mode +110 frames on 3,664 (+3.0%), none lost, no hint
// result failed the CRC check; Deep +184 on 3,728 (+4.9%), none lost, 698
// hint results failed the CRC check (each a 1 in 4,096 chance of a wrong
// frame).
constexpr int kHeartbeatSnrCommand = 29;
// The SNR command. It and HEARTBEAT SNR are the only directed commands that
// carry a number (payload 66-71).
constexpr int kSnrCommand = 25;

// Frame read length (2026-11-22). The channel holds ds_fft_out samples, but
// the decoder read only payload_samples (79 symbols) counted from the start of
// the period. A frame starts start_seconds plus its time offset into the
// period, so its last symbols read as silence: at Normal speed and a 0.3 s
// offset, 5 of the 21 sync tones; above about 0.62 s, data tones too. WSJT-X
// FT8 (ft8b, sync8d) and JS8Call-improved v3.0.3 read to 2,812 samples (its
// file-level NP2, used at every speed), capped here at the channel length.
// Normal, Fast and Turbo only. Measured on the test sets: messages +4.5%
// (Normal speed), +5.1% (Fast), +17.2% (Turbo), real-style traffic +1.1%;
// wrong-message chances 4% to 43% fewer. Slow gained 0.7% for 15% to 20% more
// wrong-message chances, so Slow, and mode I (not tested), keep the old
// length.
constexpr int kFrameReadSamples = 2812;
template <typename Mode>
inline constexpr int kReadSamples =
    (Mode::event_mode == 0 || Mode::event_mode == 1 || Mode::event_mode == 2)
        ? (kFrameReadSamples < Mode::ds_fft_out ? kFrameReadSamples : Mode::ds_fft_out)
        : Mode::payload_samples;

// Callsign hints (a priori decoding): limits on the hinted retry of a weak
// signal. Same Costas limit as ordered statistics decoding. Discrepancy limit
// set on 528 synthetic Normal-speed files of directed frames plus 96
// noise-only files, 16 heard stations (2026-11-18): all 158 right CRC-valid
// hint results scored at most 0.2, the one wrong result 0.246. At 0.12, 148
// of the 158 right results pass and no wrong one.
constexpr float kHintMaxDiscrepancy = 0.12f;
// A hinted bit's reading is set to kHintCertainFactor times the strongest
// reading plus kHintCertainExtra, so the decoder takes it as known.
constexpr float kHintCertainFactor = 4.0f;
constexpr float kHintCertainExtra = 10.0f;
constexpr std::size_t kHintMaxHeard = 32;

// Hint time check (2026-11-29). A hint result (callsign hints, answered-
// station hints, list round) whose sender is a heard station with a known
// time (DecodeState::hint_heard_dt) must sit within kHintMaxTimeMove seconds
// of that time. Plain decodes are never checked. A JS8Call Plus 1.0.1 user
// saw "VA3OSO/P" at -60 dB and -3.47 s from the heard-station hint; the
// station's own frames were at +0.22 s. On 1,223 live periods, a station's
// time moved more than 1 s between frames in 37 of 19,356 cases (0.19%);
// at 0.5 s, 99 (0.51%), and 3 real hint frames were lost (moves of 0.50 to
// 0.57 s). The known wrong hint frames were 2.2 s to 3.7 s off.
// The hints also carry each station's "/P" flag (payload 64 from, 65 to),
// which they had left free.
constexpr float kHintMaxTimeMove = 1.0f;

// Guess limit (2026-12-08). The guess steps (callsign hints, answered-station
// hints, heartbeat-reply hints, heartbeat list) run only on a spot at or below
// kGuessMaxHz. Plain decoding still searches the whole range it is given.
// The live test searches 0 to 2,500 Hz, so the guessing was only ever
// measured there; JS8Call Plus searches 0 to 5,000 Hz. A JS8Call Plus 1.0.4
// user (issue #3) saw K8DDV decoded at 951 Hz, then shown at -60 dB at
// 3,937 Hz in the call list; 8 of the 9 stations at -60 dB in that list sat
// at 2,783 to 4,907 Hz.
constexpr float kGuessMaxHz = 2500.0f;

// Speed rule (2026-12-09). A station's callsign is guessed as the sender of a
// frame (heard-station hints, stroked-callsign hints, heartbeat-reply hints,
// heartbeat list) only at a speed that station was heard at in the hint
// window (DecodeState::hint_heard_speeds and the like; bit 1 << the speed's
// events mode). The answered-station hint and the own-callsign hint guess no
// sender and are not limited. A heard station left out by this rule keeps its
// hint time check. Live test, 21:26 UTC 3 Dec to 19:34 UTC 9 Dec (33,765
// frames): of 22,717 frames from a station heard in the hour before, 79
// (0.35%) came at a speed it had not been heard at; of the 12 guessed frames
// at -60 dB that no other decoder got, 10 were heartbeats at Fast or Turbo
// from stations heard only at Normal.
inline bool heard_at_speed(std::vector<std::uint32_t> const& speeds, std::size_t index,
                           int event_mode) {
  return index >= speeds.size() || (speeds[index] & (1u << event_mode)) != 0;
}

// Largest number of data symbols per block for noncoherent block detection
// (8^3 = 512 tone sequences). Blocks of 2 and 3 are read.
constexpr int kBlockSymbols = 3;

// Directed frame hint (frame type 3): the from and to callsigns (28 bits each,
// payload 3-30 and 31-58) with their "/P" flags (payload 64 and 65); a zero
// callsign and its flag stay free. Data flag clear (payload 72), first-frame
// flag set (payload 74): a directed frame always opens a transmission.
std::array<std::int8_t, kPayloadBits> directed_hint(std::uint32_t from, std::uint32_t to) {
  std::array<std::int8_t, kPayloadBits> hint;
  hint.fill(-1);
  put_field(hint, 0, 3, 3);
  hint[72] = 0;
  hint[74] = 1;
  if (from != 0) {
    put_field(hint, 3, 28, from);
    hint[64] = (from & kHintPortable) != 0 ? 1 : 0;
  }
  if (to != 0) {
    put_field(hint, 31, 28, to);
    hint[65] = (to & kHintPortable) != 0 ? 1 : 0;
  }
  return hint;
}

// Heartbeat reply hint: a directed frame to the answered station with the
// command HEARTBEAT SNR (payload 59-63), the sender's "/P" flag as given
// (clear when the sender is left free) and the last-frame flag set (payload
// 73). The SNR number (payload 66-71) and the CRC stay free.
std::array<std::int8_t, kPayloadBits> heartbeat_reply_hint(std::uint32_t from, std::uint32_t to) {
  auto hint = directed_hint(from, to);
  put_field(hint, 59, 5, kHeartbeatSnrCommand);
  hint[64] = (from & kHintPortable) != 0 ? 1 : 0;
  hint[73] = 1;
  return hint;
}

// One data symbol's 3 bit metrics from its 8 tone values: for each bit, the
// largest value among the tones with that bit set less the largest among the
// tones with it clear. Written to llr[first] to llr[first + 2].
void max_bit_metrics(std::array<float, kToneRows> const& value,
                     std::array<float, 3 * kDataSymbols>& llr, std::size_t first) {
  llr[first] = std::max({value[4], value[5], value[6], value[7]}) -
               std::max({value[0], value[1], value[2], value[3]});
  llr[first + 1] = std::max({value[2], value[3], value[6], value[7]}) -
                   std::max({value[0], value[1], value[4], value[5]});
  llr[first + 2] = std::max({value[1], value[3], value[5], value[7]}) -
                   std::max({value[0], value[2], value[4], value[6]});
}

// One data symbol's 3 bit metrics from its 8 tone scores (log-likelihoods,
// top the largest): for each bit, the log of the summed likelihoods of the
// tones with that bit set over those with it clear, kept within -20 to 20.
// Written to llr[3 * data] to llr[3 * data + 2].
void soft_bit_metrics(std::array<double, kToneRows> const& score, double top,
                      std::array<float, 3 * kDataSymbols>& llr, int data) {
  for (int bit = 0; bit < 3; ++bit) {
    double one = 0.0, zero = 0.0;
    for (int tone = 0; tone < kToneRows; ++tone) {
      double const weight = std::exp(score[static_cast<std::size_t>(tone)] - top);
      ((tone >> (2 - bit)) & 1 ? one : zero) += weight;
    }
    llr[static_cast<std::size_t>(3 * data + bit)] = static_cast<float>(
        std::clamp(std::log((one + 1e-300) / (zero + 1e-300)), -20.0, 20.0));
  }
}

// Median of values (the upper middle value for an even count).
double median_of(std::vector<double> values) {
  auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
  std::nth_element(values.begin(), middle, values.end());
  return *middle;
}

}  // namespace
}  // namespace js8core
