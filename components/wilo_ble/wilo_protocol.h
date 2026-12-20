#pragma once

// Wilo Smart Connect module BT protocol: framing, requests and value decoding.
// Pure C++ without ESPHome or ESP-IDF dependencies so it can be unit-tested on a host.
// See docs/PROTOCOL.md for the frame layouts and where each detail comes from.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace esphome::wilo_ble::protocol {

constexpr uint8_t TRANSPORT_MARKER = 0x03;
constexpr size_t TRANSPORT_HEADER_LEN = 4;
constexpr size_t MAX_PAYLOAD_LEN = 512;

constexpr uint8_t CHANNEL_SESSION = 0x01;
constexpr uint8_t CHANNEL_AUTH = 0x05;
constexpr uint8_t CHANNEL_DATA = 0x1F;

constexpr uint32_t DEFAULT_NODE_ID = 0x3CE106E7;
constexpr uint16_t MAX_PIN = 9999;

struct Frame {
  uint8_t channel{0};
  std::vector<uint8_t> payload;
};

/// Wrap a payload in a transport frame: channel | 0x03 | length LE16 | payload.
std::vector<uint8_t> encode_frame(uint8_t channel, const std::vector<uint8_t> &payload);

/// Reassembles transport frames from notification chunks.
class FrameAssembler {
 public:
  /// Append received bytes. Bytes that cannot start a frame are discarded.
  void feed(const uint8_t *data, size_t len);
  /// Take the oldest complete frame. Returns false when none is available.
  bool pop(Frame &out);
  void reset();
  size_t buffered() const { return this->buf_.size(); }
  size_t discarded() const { return this->discarded_; }

 protected:
  void extract_();

  std::vector<uint8_t> buf_;
  std::vector<Frame> ready_;
  size_t discarded_{0};
};

/// One step of the fixed session handshake: a one-byte payload sent on a channel.
struct HandshakeStep {
  uint8_t channel;
  uint8_t payload;
};

constexpr HandshakeStep HANDSHAKE[] = {
    {CHANNEL_SESSION, 0x01},
    {CHANNEL_SESSION, 0x03},
    {CHANNEL_SESSION, 0x05},
    {CHANNEL_AUTH, 0x01},
};
constexpr size_t HANDSHAKE_STEPS = sizeof(HANDSHAKE) / sizeof(HANDSHAKE[0]);

std::vector<uint8_t> encode_handshake_step(size_t index);

/// True if the PIN fits the 4-digit range shown on the pump display.
bool is_valid_pin(uint32_t pin);
/// Frame carrying the PIN read from the pump display (channel 0x05).
std::vector<uint8_t> encode_pin(uint16_t pin);
/// True if the frame acknowledges the PIN.
bool is_pin_ack(const Frame &frame);

/// Complete transport frame for reading one parameter.
std::vector<uint8_t> encode_read_request(uint16_t seq, uint16_t pid, uint32_t node_id = DEFAULT_NODE_ID);

enum class ValueType : uint8_t { NONE, UNSIGNED, NEGATIVE, FLOAT, TEXT, OTHER };

struct Value {
  ValueType type{ValueType::NONE};
  uint64_t u{0};
  int64_t i{0};
  double f{0.0};
  std::string text;

  bool is_numeric() const;
  /// Numeric value as double; NAN for non-numeric values.
  double as_double() const;
  /// Unsigned value; 0 for anything else.
  uint64_t as_unsigned() const { return this->type == ValueType::UNSIGNED ? this->u : 0; }
};

/// Decode one CBOR data item. Returns the number of bytes consumed, or 0 on error.
/// Supports unsigned/negative integers, text strings and half/single/double floats.
/// Other items are skipped over where their length is known and reported as OTHER.
size_t decode_cbor(const uint8_t *data, size_t len, Value &out);

struct ReadResponse {
  uint16_t seq{0};
  uint16_t pid{0};
  Value value;
};

/// Parse a channel 0x1F read response payload.
bool parse_read_response(const std::vector<uint8_t> &payload, ReadResponse &out);

/// Hex dump helper for logs, e.g. "1f 03 17 00 ...".
std::string to_hex(const uint8_t *data, size_t len);
inline std::string to_hex(const std::vector<uint8_t> &data) { return to_hex(data.data(), data.size()); }

}  // namespace esphome::wilo_ble::protocol
