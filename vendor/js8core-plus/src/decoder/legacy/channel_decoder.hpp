#pragma once

// Legacy decoder: the per-speed ChannelDecoder class and the small types it
// uses. Its member functions are defined by job in setup.hpp,
// candidates.hpp, readings.hpp, decoding.hpp, hints.hpp, subtraction.hpp and
// rounds.hpp.

#include "common.hpp"

namespace js8core {
namespace {

// Kahan-compensated accumulator. The Nuttall window is very sensitive to
// summation order; plain float accumulation shifts the coefficients enough to
// matter during correlation.
class Accumulator {
 public:
  explicit Accumulator(float initial = 0.0f)
      : value_(initial), correction_(0.0f) {}

  Accumulator& operator=(float value) {
    value_ = value;
    correction_ = 0.0f;
    return *this;
  }

  Accumulator& operator+=(float term) {
    float const adjusted = term - correction_;
    float const next = value_ + adjusted;
    correction_ = (next - value_) - adjusted;
    value_ = next;
    return *this;
  }

  operator float() const { return value_; }

 private:
  float value_;
  float correction_;
};

// One synchronization candidate: absolute frequency, time offset in seconds,
// and normalized correlation score.
struct Candidate {
  float frequency;
  float offset;
  float score;
};

// A successfully decoded frame, keyed by type and text so that duplicate
// detections can be merged.
struct Frame {
  int type;
  std::string text;

  bool operator==(Frame const&) const noexcept = default;

  struct Hash {
    std::size_t operator()(Frame const& frame) const noexcept {
      std::size_t const a = std::hash<int>{}(frame.type);
      std::size_t const b = std::hash<std::string>{}(frame.text);
      return a ^ (b + 0x9e3779b9u + (a << 6) + (a >> 2));
    }
  };

  using Map = std::unordered_map<Frame, int, Hash>;
};

// Per-submode decoder. All buffers are sized from the ModeProfile so that one
// template instantiation handles each JS8 speed level.
template <typename Mode>
class ChannelDecoder {
 public:
  ChannelDecoder() { initialize(); }

  std::size_t operator()(dec_data const& data, int position, int size,
                         EventEmitter emit);

 private:
  using Spectrum = std::array<std::complex<float>, Mode::fft_span / 2 + 1>;
  using Baseband = std::array<std::complex<float>, Mode::ds_fft_span / 2 + 1>;

  // --- Initialization -------------------------------------------------------

  void initialize();
  void build_window();
  void build_sync_waveforms();
  void build_subtraction_filter(int length,
                                std::array<std::complex<float>, Mode::nmax>& filter);

  // --- Signal conditioning --------------------------------------------------

  void prepare_baseband();
  void extract_channel(float frequency);
  // Power in bins kWideLow to kWideHigh (tones) for every channel symbol,
  // from a cut-out kWideExtraTones wider each side than extract_channel's,
  // with the same time and frequency fine-tuning. Index symbol * kWideBins +
  // bin - kWideLow.
  void extract_wide_energy(float frequency, float delta, int best_time,
                           std::vector<float>& energy) const;
  void compute_baseline(int first, int last);
  float evaluate_baseline(float x) const;

  // --- Synchronization and demodulation ------------------------------------

  // Candidates scoring from min_sync up to (not including) max_sync.
  std::vector<Candidate> find_candidates(int low_hz, int high_hz, float min_sync,
                                         float max_sync);
  // Steps of find_candidates.
  void compute_spectra();
  float costas_score(int bin, int delta) const;
  void score_bins(int first, int last, std::vector<Candidate>& entries,
                  std::vector<Candidate>& seconds) const;
  static bool scale_scores(std::vector<Candidate>& entries, std::vector<Candidate>& seconds);
  static std::vector<Candidate> pick_best_starts(std::vector<Candidate> const& entries,
                                                 float min_sync, float max_sync);
  static void pick_second_starts(std::vector<Candidate>& seconds, float min_sync, float max_sync,
                                 std::vector<Candidate>& selected);
  float alignment_score(int offset, float frequency_delta);
  // The listed frames' codeword bits for the list round (see kListMaxShare),
  // as +1 (a 1 bit) or -1, in reading order.
  std::vector<std::array<float, kCodeLength>> list_frames_;
  // Frames reported so far in this period, with their position, for the
  // re-subtraction round's skip (see kLastTryNearHz).
  struct Reported {
    float frequency;
    float offset;
    std::string text;
  };
  std::vector<Reported> reported_;

  // A failed candidate kept for the later rounds: frequency, time offset.
  using Spot = std::pair<float, float>;
  // State of one period, shared by its rounds.
  struct Period {
    Period(dec_data const& period_data, EventEmitter const& period_emit)
        : data(period_data), emit(period_emit) {}
    dec_data const& data;
    EventEmitter const& emit;
    Frame::Map decoded;
    // Candidates that failed with enough sync for a hint, and for the list
    // round.
    std::vector<Spot> hint_spots;
    std::vector<Spot> list_spots;
    int rescue_budget = kRescueBudget;
  };

  // The round a decode attempt belongs to. pass: an ordinary pass. leftover:
  // the leftover pass, with no last try (see kLeftoverSyncShare). The other
  // rounds run
  // after the passes, with no subtraction: resubtract (see kResubtractTones)
  // decodes as the passes do; tone_noise (see kToneNoiseSpread), list (see
  // kListMaxShare) and the two hint rounds run only their own decoder.
  enum class Round { pass, leftover, resubtract, tone_noise, answered_hints, reply_hints, list };
  // In the passes, a candidate that fails is retried: smooth_fit (Deep,
  // see kFitSmoothShare), local_noise (see kLocalNoiseMinSync), dead_start
  // (see kDeadStartNoiseFactor).
  enum class Retry { none, smooth_fit, local_noise, dead_start };
  // The answered-station hint round and the reply hint round.
  static bool hint_round(Round round) {
    return round == Round::answered_hints || round == Round::reply_hints;
  }
  // How one attempt decodes. first_time and first_delta: for the smoothed-fit
  // retry, the plain attempt's fit, which it does not repeat.
  struct Try {
    Round round = Round::pass;
    Retry retry = Retry::none;
    bool subtract = false;
    int first_time = 0;
    float first_delta = 0.0f;
  };

  // Working values of one decode attempt, shared by its steps.
  struct Attempt {
    Attempt(Try const& attempt_how, Period const& p, float at_frequency, float at_offset,
            int& rescues)
        : how(attempt_how),
          sync_stats(p.data.params.syncStats),
          rescue_budget(rescues),
          emit(p.emit),
          frequency(at_frequency),
          offset(at_offset) {}
    Try const& how;
    bool sync_stats;
    int& rescue_budget;
    EventEmitter const& emit;
    // The candidate's place; after the fit, the fitted place.
    float frequency;
    float offset;
    // Result: hard errors (-1 when none decoded) and SNR.
    int hard_errors = -1;
    float snr = 0.0f;
    // The fit ran to the end (see Try).
    bool fitted = false;
    // Symbols under kDeadStartLow and data symbols at or over it (read_bits).
    int dead_low = 0;
    int dead_alive = 0;
    // The tone-noise decoder ran belief propagation.
    bool tone_noise_tried = false;
    // Noise level at the candidate's bin, for the SNR.
    float linear_base = 0.0f;
    // Fit (fit_candidate).
    int origin = 0;
    int best_time = 0;
    float refined_offset = 0.0f;
    float best_delta = 0.0f;
    float sync = 0.0f;
    // Tone reading (read_tones). edge_power: power just below tone 0 and
    // just above tone 7, for the spread reading.
    std::array<std::array<float, kChannelSymbols>, kToneRows> tone_power{};
    std::array<std::array<std::complex<float>, kChannelSymbols>, kToneRows> tone_value{};
    std::array<std::array<float, kChannelSymbols>, 2> edge_power{};
    int sync_matches = 0;
    // Bit readings (read_bits, build_block_llr).
    std::array<std::array<float, kDataSymbols>, kToneRows> data_power{};
    float scale = 0.0f;
    std::array<float, 3 * kDataSymbols> amplitude_llr{};
    std::array<float, 3 * kDataSymbols> logarithmic_llr{};
    std::array<float, 3 * kDataSymbols> pristine_amplitude_llr{};
    std::array<float, 3 * kDataSymbols> block_llr{};
    std::array<float, 3 * kDataSymbols> block2_llr{};
    // Spread reading (build_spread).
    std::array<float, 3 * kDataSymbols> spread_llr{};
    std::array<float, kToneRows * kDataSymbols> spread_scores{};
    bool spread_built = false;
    bool spread_ready = false;
    float spread_share = 0.0f;
    int spread_sync = 0;
    // Decoder output.
    std::array<std::int8_t, kPayloadBits> payload{};
    std::array<std::int8_t, kCodeLength> codeword{};
  };

  // What one attempt found: the frame, if any, where, and its payload; and the
  // fit and readings the retries in the passes go by. When fitted is false
  // (the smoothed-fit retry stopped, see Try), the values after it say nothing.
  struct Result {
    std::optional<Frame> frame;
    float frequency;
    float offset;
    int hard_errors;
    float snr;
    std::array<std::int8_t, kPayloadBits> payload;
    bool fitted;
    int best_time;
    float best_delta;
    int sync_matches;
    int dead_low;
    int dead_alive;
    bool tone_noise_tried;
  };

  // One decode attempt at frequency and offset. rescue_budget: the rescue
  // step's allowance (see kRescueBudget), shared or a copy.
  Result attempt_decode(Period const& p, Try const& how, float frequency, float offset,
                        int& rescue_budget);
  std::optional<Frame> run_steps(Attempt& a);

  // Steps of run_steps, in the order it runs them.
  // Time and frequency fit; false when Deep's second attempt would repeat the
  // first.
  bool fit_candidate(Attempt& a);
  // Tone power of every symbol, and the sync count.
  void read_tones(Attempt& a);
  // Bit metrics from the tone power.
  void read_bits(Attempt& a);
  void weigh_dead_start(Attempt& a) const;
  void divide_by_local_noise(Attempt& a) const;
  void emit_candidate(Attempt const& a) const;
  // Block-detection bit metrics over blocks of block_symbols tones.
  void build_block_llr(Attempt& a, int block_symbols,
                       std::array<float, 3 * kDataSymbols>& out) const;
  // Spread reading (see kSpreadMinShare), built once when first needed.
  void build_spread(Attempt& a);
  bool wide_reading(Attempt const& a, std::vector<float>& wide_energy,
                    std::array<double, kWideReach<Mode> + 1>& wide_weight) const;
  // Decode routes: the list round, the tone-noise retry, the decode steps
  // and the callsign hints.
  std::optional<Frame> decode_list(Attempt& a);
  std::optional<Frame> decode_tone_noise(Attempt& a);
  bool tone_noise_reading(Attempt const& a, std::array<float, 3 * kDataSymbols>& tone_llr) const;
  bool tone_noise_levels(Attempt const& a, std::array<double, kToneRows>& variance,
                         double& signal) const;
  bool burst_factors(Attempt const& a, std::array<double, kToneRows> const& variance,
                     std::array<double, kChannelSymbols>& burst, bool& burst_hit) const;
  // Power of a tone at a symbol, in double precision.
  static double tone_energy(Attempt const& a, int symbol, int tone) {
    return std::norm(std::complex<double>(
        a.tone_value[static_cast<std::size_t>(tone)][static_cast<std::size_t>(symbol)]));
  }
  // The Costas tone sent at a symbol, or -1 at a data symbol.
  static int pilot_tone(int symbol) {
    int const column = symbol % 36;
    return column < 7 ? kCostas[static_cast<std::size_t>(symbol / 36)]
                               [static_cast<std::size_t>(column)]
                      : -1;
  }
  // The belief propagation steps of decode_passes, in the order they run:
  // on the amplitude reading; on the logarithmic reading; on the amplitude
  // reading with its first kErasedBits bits erased, then with the next
  // kErasedBits erased as well; the rescue step (see kRescueBudget); and the
  // block step, on the 3-tone reading and then the spread reading.
  enum class Belief { amplitude, logarithmic, erased_first, erased_second, rescue, block };
  // The last tries of decode_passes, in the order they run: ordered
  // statistics decoding on the one-tone, 2-tone, 3-tone and spread readings.
  enum class LastTry { one_tone, two_tone, three_tone, spread };
  std::optional<Frame> decode_passes(Attempt& a);
  bool belief_step(Attempt& a, Belief step);
  bool last_try(Attempt& a, LastTry reading);
  // Whether a belief propagation result is within the limits every step
  // shares (see kBeliefErrorLimit).
  static bool belief_plausible(Attempt const& a) {
    return a.hard_errors >= 0 && a.hard_errors < kBeliefErrorLimit &&
           !(a.sync < kLowSyncScore && a.hard_errors > kLowSyncMaxErrors);
  }
  std::optional<Frame> decode_hints(Attempt& a);
  // Reports a CRC-valid payload: sync event, frame text, subtraction and SNR.
  std::optional<Frame> finish(Attempt& a);

  // Readings are scaled to unit spread, then multiplied by scale.
  template <typename Values>
  static void normalize(Values& values, float scale) {
    float sum = 0.0f;
    float squares = 0.0f;
    for (float value : values) {
      sum += value;
      squares += value * value;
    }
    float const mean = sum / values.size();
    float const mean_square = squares / values.size();
    float const variance = mean_square - mean * mean;
    float const sigma = std::sqrt(variance > 0.0f ? variance : mean_square);

    if (!std::isfinite(sigma) || sigma <= 1.0e-12f) {
      values.fill(0.0f);
      return;
    }
    for (float& value : values) value = (value / sigma) * scale;
  }

  // --- Rounds of one period (operator()) ------------------------------------

  void load_samples(dec_data const& data, int pos, int count);
  void run_passes(Period& p);
  // One search for candidates and a decode of each; false when it finds no
  // candidates or decodes nothing new.
  bool search_pass(Period& p, Round round, bool subtract);
  // One candidate of a pass with its retries; true when it reports a
  // new frame or a stronger copy of one.
  bool decode_candidate(Period& p, Candidate const& candidate, Try const& plain);
  void resubtract_round(Period& p);
  void tone_noise_round(Period& p);
  void answered_hint_round(Period& p);
  void build_reply_hints();
  void reply_hint_round(Period& p);
  void build_list_frames(dec_data const& data);
  void list_round(Period& p);
  // Reports a decoded frame unless the period already has it; with
  // replace_weaker (the passes) a stronger copy is reported again with its
  // new SNR. True when the frame was reported.
  bool report(Period& p, Frame&& frame, float frequency, float offset, int hard_errors,
              float snr, bool replace_weaker);
  void retry_spots(Period& p, std::vector<Spot> const& spots, Round round);

  // --- Signal reconstruction -----------------------------------------------

  std::vector<std::complex<float>> make_reference(std::array<int, kChannelSymbols> const& tones,
                                                  float frequency);
  // Start of the reference in the audio to the nearest sample (seconds). The
  // fit finds the start on the downsampled grid only (5 ms at Normal and
  // Fast); subtracting a strong frame up to half a grid step off leaves part
  // of it behind over weaker frames. Searched around offset by the sum over
  // symbols of |audio x conj(reference)|^2.
  float refine_start(std::vector<std::complex<float>> const& reference, float offset) const;
  // Subtracts the reference, its strength and phase smoothed by filter; when
  // record is set, it receives the amount subtracted from each sample.
  void subtract_reference(std::vector<std::complex<float>> const& reference,
                          float offset,
                          std::array<std::complex<float>, Mode::nmax> const& filter,
                          std::vector<float>* record);

  // Frames subtracted in this period, for the neighbour re-subtraction (see
  // kResubtractTones): where, the tones, and the amount taken from each sample
  // from start on, and its level (dB, as reported).
  struct Subtracted {
    float frequency;
    float offset;
    std::array<int, kChannelSymbols> tones;
    std::size_t start;
    std::vector<float> amount;
    float snr = -99.0f;
  };
  std::vector<Subtracted> subtracted_;

  // --- Callsign hints -------------------------------------------------------

  void build_hints(dec_data const& data);

  // Payload bits each hint fixes: 0 or 1, or -1 where the hint says nothing.
  std::vector<std::array<std::int8_t, kPayloadBits>> hints_;
  // Heard stations (28-bit packed callsign with the kHintPortable flag), at
  // most kHintMaxHeard, own call and repeats left out.
  std::vector<std::uint32_t> heard_calls_;
  // Heard stations (28-bit packed callsign) with a known expected time offset.
  std::vector<std::pair<std::uint32_t, float>> heard_times_;
  // Heard stroked callsigns (50-bit text) with a known expected time offset.
  std::vector<std::pair<std::uint64_t, float>> heard_text_times_;

  // Hint time check (see kHintMaxTimeMove): false when the payload is a
  // directed frame from a heard station, or a heartbeat, CQ or identity frame
  // from a heard stroked callsign, whose time is known, and the frame sits
  // more than kHintMaxTimeMove from it.
  bool sender_time_ok(std::array<std::int8_t, kPayloadBits> const& payload,
                      float offset) const {
    auto const off_time = [&](float dt) {
      return std::abs(offset - Mode::start_seconds - dt) > kHintMaxTimeMove;
    };
    if (payload[0] == 0 && payload[1] == 0) {
      std::uint64_t const text = field(payload, 3, 50);
      for (auto const& [heard, dt] : heard_text_times_) {
        if (heard == text) return !off_time(dt);
      }
      return true;
    }
    if (!is_directed(payload)) return true;
    auto const from = static_cast<std::uint32_t>(field(payload, 3, 28));
    for (auto const& [call, dt] : heard_times_) {
      if (call == from) return !off_time(dt);
    }
    return true;
  }

  // Deep decoding (DecodeParams::deep) for the current decode.
  bool deep_ = false;

  // --- Answered-station hint (see kHeartbeatSnrCommand) ----------------------

  // One hint per station answered by a heartbeat reply decoded this period.
  std::vector<std::array<std::int8_t, kPayloadBits>> answered_hints_;
  std::vector<std::uint32_t> answered_calls_;
  // Reply hint round (see kListMinSync): one hint per heard station and
  // answered station.
  std::vector<std::array<std::int8_t, kPayloadBits>> reply_hints_;

  // Adds a hint for the station a reported frame answers, if that frame is a
  // directed frame with the HEARTBEAT SNR command.
  void learn_answered_station(std::array<std::int8_t, kPayloadBits> const& payload) {
    if (!is_directed(payload) || field(payload, 59, 5) != kHeartbeatSnrCommand) return;
    auto const to = static_cast<std::uint32_t>(field(payload, 31, 28));
    if (to == 0) return;
    if (std::find(answered_calls_.begin(), answered_calls_.end(), to) != answered_calls_.end()) {
      return;
    }
    answered_calls_.push_back(to);
    // The sender is left free.
    answered_hints_.push_back(heartbeat_reply_hint(0, to));
  }

  // --- Buffers --------------------------------------------------------------

  std::array<float, Mode::fft_span> window_{};
  std::array<std::array<std::array<std::complex<float>, Mode::downsample_sps>, 7>, 3>
      sync_waveforms_{};
  alignas(64) std::array<std::complex<float>, Mode::downsample_sps> symbol_fft_{};
  alignas(64) std::array<std::complex<float>, Mode::nmax> subtract_filter_{};
  // kFilterLength window, for the neighbour re-subtraction.
  alignas(64) std::array<std::complex<float>, Mode::nmax> short_filter_{};
  alignas(64) std::array<std::complex<float>, Mode::nmax> subtract_work_{};
  alignas(64) std::array<std::complex<float>, Mode::ds_fft_span / 2 + 1> baseband_spectrum_{};
  alignas(64) std::array<std::complex<float>, Mode::fft_span / 2 + 1> spectrum_{};
  alignas(64) std::array<std::complex<float>, kComplexCapacity> channel_{};
  std::array<float, Mode::nmax> samples_{};
  std::vector<float> baseband_input_;

  std::array<std::array<float, Mode::spectra>, Mode::nsps> spectra_{};
  std::array<float, Mode::nsps> average_spectrum_{};
  std::array<float, Mode::fft_span> windowed_{};

  // Baseline fit.
  using Points = Eigen::Matrix<double, 6, 2>;
  using Vandermonde = Eigen::Matrix<double, 6, 6>;
  using Coefficients = Eigen::Vector<double, 6>;

  Points points_{};
  Vandermonde vandermonde_{};
  Coefficients coefficients_{};

  inline static const auto& kCostas = protocol::costas(Mode::costas_type);

  inline static const auto kTaper = [] {
    std::array<std::array<float, Mode::taper_span + 1>, 2> taper{};
    constexpr float pi = js8core::compat::numbers::pi_v<float>;
    for (int i = 0; i <= Mode::taper_span; ++i) {
      float const c = std::cos(i * pi / Mode::taper_span);
      taper[0][static_cast<std::size_t>(i)] = 0.5f * (1.0f - c);  // head
      taper[1][static_cast<std::size_t>(i)] = 0.5f * (1.0f + c);  // tail
    }
    return taper;
  }();

  inline static const auto kBaselineNodes = [] {
    std::array<double, 6> nodes{};
    constexpr double slice = js8core::compat::numbers::pi / (2.0 * 6);
    for (std::size_t i = 0; i < nodes.size(); ++i) {
      nodes[i] = 0.5 * (1.0 - std::cos(slice * (2.0 * i + 1.0)));
    }
    return nodes;
  }();
};

}  // namespace
}  // namespace js8core
