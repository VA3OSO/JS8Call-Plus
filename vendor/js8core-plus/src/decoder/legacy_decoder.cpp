#include "js8core/decoder.hpp"

// The legacy decoder, split by job into src/decoder/legacy/: common.hpp
// (settings and helpers), channel_decoder.hpp (the class) and one file per
// job for its member functions. One translation unit, as before.

#include "legacy/common.hpp"
#include "legacy/channel_decoder.hpp"
#include "legacy/setup.hpp"
#include "legacy/candidates.hpp"
#include "legacy/readings.hpp"
#include "legacy/decoding.hpp"
#include "legacy/hints.hpp"
#include "legacy/subtraction.hpp"
#include "legacy/rounds.hpp"

namespace js8core {

std::size_t legacy_decode(DecodeState const& state,
                          std::function<void(events::Variant const&)> emit_fn) {
  static thread_local std::unique_ptr<ChannelDecoder<ProfileA>> decoder_a;
  static thread_local std::unique_ptr<ChannelDecoder<ProfileB>> decoder_b;
  static thread_local std::unique_ptr<ChannelDecoder<ProfileC>> decoder_c;
  static thread_local std::unique_ptr<ChannelDecoder<ProfileE>> decoder_e;
  static thread_local std::unique_ptr<ChannelDecoder<ProfileI>> decoder_i;

  auto emit = [&](events::Variant const& event) {
    if (emit_fn) emit_fn(event);
  };

  auto run = [&](auto& decoder, int position, int size) {
    using Decoder =
        typename std::remove_reference_t<decltype(decoder)>::element_type;
    if (!decoder) decoder = std::make_unique<Decoder>();
    return (*decoder)(state, position, size, emit);
  };

  int const submodes = state.params.nsubmodes;
  std::size_t total = 0;

  emit(events::DecodeStarted{submodes});

  if ((submodes & (1 << ProfileI::bit_index)) != 0) {
    total += run(decoder_i, state.params.kposI, state.params.kszI);
  }
  if ((submodes & (1 << ProfileE::bit_index)) != 0) {
    total += run(decoder_e, state.params.kposE, state.params.kszE);
  }
  if ((submodes & (1 << ProfileC::bit_index)) != 0) {
    total += run(decoder_c, state.params.kposC, state.params.kszC);
  }
  if ((submodes & (1 << ProfileB::bit_index)) != 0) {
    total += run(decoder_b, state.params.kposB, state.params.kszB);
  }
  if ((submodes & (1 << ProfileA::bit_index)) != 0) {
    total += run(decoder_a, state.params.kposA, state.params.kszA);
  }

  emit(events::DecodeFinished{total});
  return total;
}

void legacy_encode(int const type, protocol::CostasArray const& costas,
                   char const* const message, int* const tones) {
  std::array<std::uint8_t, 11> bytes{};

  for (int i = 0, j = 0; i < kFrameCharacters; i += 4, j += 3) {
    std::uint32_t const word = (static_cast<std::uint32_t>(decoder::word_for(message[i])) << 18) |
                               (static_cast<std::uint32_t>(decoder::word_for(message[i + 1])) << 12) |
                               (static_cast<std::uint32_t>(decoder::word_for(message[i + 2])) << 6) |
                               static_cast<std::uint32_t>(decoder::word_for(message[i + 3]));

    bytes[static_cast<std::size_t>(j)] = static_cast<std::uint8_t>(word >> 16);
    bytes[static_cast<std::size_t>(j + 1)] = static_cast<std::uint8_t>(word >> 8);
    bytes[static_cast<std::size_t>(j + 2)] = static_cast<std::uint8_t>(word);
  }

  for (int i = 0; i < kFrameCharacters; ++i) {
    if (decoder::word_for(message[i]) == 0xFF) {
      throw std::runtime_error("Invalid character in message");
    }
  }

  bytes[9] = static_cast<std::uint8_t>((type & 0x7) << 5);
  std::uint16_t const crc = decoder::crc12(bytes.data(), bytes.size());
  bytes[9] |= static_cast<std::uint8_t>((crc >> 7) & 0x1F);
  bytes[10] = static_cast<std::uint8_t>((crc & 0x7F) << 1);

  int* costas_out = tones;
  int* parity_out = tones + 7;
  int* data_out = tones + 43;

  for (auto const& array : costas) {
    std::copy(array.begin(), array.end(), costas_out);
    costas_out += 36;
  }

  std::size_t bit_count = 0;
  std::size_t byte_index = 0;
  std::uint8_t byte_mask = 0x80;
  std::uint8_t parity_word = 0;
  std::uint8_t data_word = 0;

  for (std::size_t i = 0; i < kPayloadBits; ++i) {
    bool parity = false;
    for (std::size_t j = 0; j < kPayloadBits; ++j) {
      bool const message_bit =
          (bytes[j / 8] & (1u << (7 - (j % 8)))) != 0;
      parity ^= decoder::parity_bit(i, j) && message_bit;
    }

    parity_word = static_cast<std::uint8_t>((parity_word << 1) | (parity ? 1u : 0u));
    data_word = static_cast<std::uint8_t>(
        (data_word << 1) | ((bytes[byte_index] & byte_mask) != 0 ? 1u : 0u));
    byte_mask = byte_mask == 1 ? (++byte_index, 0x80) : static_cast<std::uint8_t>(byte_mask >> 1);

    if (++bit_count == 3) {
      *parity_out++ = parity_word;
      *data_out++ = data_word;
      parity_word = 0;
      data_word = 0;
      bit_count = 0;
    }
  }
}

}  // namespace js8core
