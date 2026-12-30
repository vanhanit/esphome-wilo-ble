#pragma once

// Wilo Smart Connect module BT protocol: framing, requests and value decoding.
// Pure C++ without ESPHome or ESP-IDF dependencies so it can be unit-tested on a host.
// See docs/PROTOCOL.md for the frame layouts and where each detail comes from.

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace esphome::wilo_ble::protocol {

// Low two bits of the second header byte: position of a segment in its message.
constexpr uint8_t SEGMENT_MIDDLE = 0x00;
constexpr uint8_t SEGMENT_LAST = 0x01;
constexpr uint8_t SEGMENT_FIRST = 0x02;
constexpr uint8_t SEGMENT_COMPLETE = 0x03;
constexpr size_t TRANSPORT_HEADER_LEN = 4;
constexpr size_t MAX_PAYLOAD_LEN = 512;
/// Upper limit for a message joined from several segments.
constexpr size_t MAX_MESSAGE_LEN = 4096;

constexpr uint8_t CHANNEL_SESSION = 0x01;
constexpr uint8_t CHANNEL_AUTH = 0x05;
constexpr uint8_t CHANNEL_DATA = 0x1F;

constexpr uint16_t MAX_PIN = 9999;

/// Bluetooth company ID in the advertisements of Wilo modules.
constexpr uint16_t COMPANY_ID = 0x018C;

/// What a module says about itself while nobody is connected to it. Missing fields are 0.
struct Advertisement {
  uint32_t article{0};
  /// 1 Pico, 2 Pico-Z.
  uint32_t pump_type{0};
};

/// Parse the manufacturer data after the company ID. Stops at the first malformed field.
Advertisement parse_advertisement(const std::vector<uint8_t> &data);

struct Frame {
  uint8_t channel{0};
  std::vector<uint8_t> payload;
};

/// Wrap a payload in a single-segment transport frame: channel | 0x03 | length LE16 | payload.
std::vector<uint8_t> encode_frame(uint8_t channel, const std::vector<uint8_t> &payload);

/// Splits notifications into transport frames and joins segmented messages.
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
  void handle_segment_(uint8_t segment, Frame &&frame);

  std::vector<uint8_t> buf_;
  std::vector<Frame> ready_;
  Frame partial_;
  bool partial_active_{false};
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

/// Authentication state reported by the module on channel 0x05.
enum class AuthState : uint8_t { UNKNOWN = 0x00, PIN_NEEDED = 0x02, ACCEPTED = 0x04, REJECTED = 0x05, BLOCKED = 0x06 };
/// UNKNOWN for frames on other channels and for unknown states.
AuthState parse_auth_state(const Frame &frame);

/// A data point, optionally with an index (the app uses the control function ID as index for
/// some settings). Packed into 32 bits: the ID in the low half, index + 1 in the high half.
using Key = uint32_t;
constexpr uint16_t NO_INDEX = 0xFFFF;
constexpr Key make_key(uint16_t pid, uint16_t index = NO_INDEX) {
  return static_cast<Key>(pid) | (static_cast<Key>(static_cast<uint16_t>(index + 1)) << 16);
}
constexpr uint16_t key_pid(Key key) { return static_cast<uint16_t>(key & 0xFFFF); }
constexpr bool key_has_index(Key key) { return (key >> 16) != 0; }
constexpr uint16_t key_index(Key key) { return static_cast<uint16_t>((key >> 16) - 1); }

/// Complete transport frame for reading one parameter. A key without index gives the same
/// bytes as the app; with an index the token carries it and a second path segment "i<hex>".
std::vector<uint8_t> encode_read_request(uint16_t seq, Key key);
/// Complete transport frame for writing an unsigned integer to one parameter, as the app does.
std::vector<uint8_t> encode_write_request(uint16_t seq, Key key, uint32_t value);

/// ID the app writes a list of IDs to, to read all of them in one request.
constexpr uint16_t PID_MULTI_READ = 0xF000;
/// Most IDs in one multi-read. The request then still fits in one 96-byte segment, and the app
/// only handles answers with fewer than 24 entries, so the pump is not known to send more.
constexpr size_t MAX_MULTI_READ = 23;
/// Complete transport frame for reading up to MAX_MULTI_READ parameters without index at once.
/// The pump answers 2.04 with a map from ID to value.
std::vector<uint8_t> encode_multi_read_request(uint16_t seq, const std::vector<uint16_t> &pids);

enum class ValueType : uint8_t { NONE, UNSIGNED, NEGATIVE, FLOAT, TEXT, ARRAY, MAP, OTHER };

struct Value {
  ValueType type{ValueType::NONE};
  uint64_t u{0};
  int64_t i{0};
  double f{0.0};
  std::string text;
  /// ARRAY: the items as numbers; items that are not numbers are NAN.
  std::vector<double> items;
  /// MAP: entries with integer keys, values as numbers (NAN if not a number). ARRAY: the entries
  /// of the first item, if that is a map.
  std::vector<std::pair<int64_t, double>> entries;

  bool is_numeric() const;
  /// Entry for `key`, or NAN.
  double lookup(int64_t key) const;
  /// Numeric value as double; NAN for non-numeric values.
  double as_double() const;
  /// Unsigned value; 0 for anything else.
  uint64_t as_unsigned() const { return this->type == ValueType::UNSIGNED ? this->u : 0; }
};

/// Decode one CBOR data item. Returns the number of bytes consumed, or 0 on error.
/// Supports unsigned/negative integers, text strings, half/single/double floats, arrays of
/// numbers and maps with integer keys. Other items are skipped over where their length is
/// known and reported as OTHER.
size_t decode_cbor(const uint8_t *data, size_t len, Value &out);

/// The entries of a multi-read answer, each value decoded in full. Returns false unless the body
/// is a map with IDs as keys.
bool decode_multi_read(const std::vector<uint8_t> &body, std::vector<std::pair<uint16_t, Value>> &out);

/// Converts a raw unsigned value: (raw - offset) / divisor.
struct Scaling {
  uint32_t mask{0xFFFFFFFF};
  uint32_t offset{0};
  float divisor{1.0f};
  /// Use only the low 16 bits after the mask, as a signed number. The offset is not applied.
  bool signed_16{false};
};

/// Raw value the pump uses for "not available".
constexpr uint32_t VALUE_NOT_AVAILABLE = 0xFFFFFFFF;

/// Physical value; NAN for text and for values the pump reports as not available.
double scale_value(const Value &value, const Scaling &scaling);
/// Raw value to write for a physical value: round(value * divisor) + offset, limited to 32 bits.
/// Values below the offset become the offset. `mask` and `signed_16` are not used.
uint32_t unscale_value(double value, const Scaling &scaling);

/// For on/off parameters: true when the low byte equals `on_value`. The app writes 1 and 0;
/// a forum capture read ff01 and ff00 from the same parameter, which this accepts as well.
bool is_on(const Value &value, uint8_t on_value);

/// CoAP message types (RFC 7252, section 3).
enum class CoapType : uint8_t { CONFIRMABLE = 0, NON_CONFIRMABLE = 1, ACKNOWLEDGEMENT = 2, RESET = 3 };

constexpr uint8_t COAP_EMPTY = 0x00;
constexpr uint8_t COAP_CHANGED = 0x44;  // 2.04, the answer to a write
constexpr uint8_t COAP_CONTENT = 0x45;  // 2.05

/// Answer to a read request.
struct Response {
  CoapType type{CoapType::ACKNOWLEDGEMENT};
  uint8_t code{0};
  uint16_t seq{0};
  bool has_pid{false};
  uint16_t pid{0};
  /// The token carries an index after the ID.
  bool has_index{false};
  uint16_t index{0};
  /// For 2.05 Content: the payload, decoded.
  Value value;
  /// The payload after the marker, for any code.
  std::vector<uint8_t> body;

  /// The answer carries a value.
  bool is_content() const { return this->code == COAP_CONTENT; }
  /// Any 2.xx code: the request succeeded.
  bool is_success() const { return (this->code >> 5) == 2; }
  /// An acknowledgement without an answer; the answer follows separately.
  bool is_empty_ack() const { return this->code == COAP_EMPTY && this->type == CoapType::ACKNOWLEDGEMENT; }
};

/// Parse a channel 0x1F message from the pump. Returns false for requests and malformed messages.
bool parse_response(const std::vector<uint8_t> &payload, Response &out);

/// Response code in the usual notation, e.g. "4.04".
std::string coap_code_to_string(uint8_t code);

/// Software version as the app shows it: the decimal digits, padded to an even number,
/// with a dot between pairs. 10400 becomes "01.04.00".
std::string format_software_version(uint64_t raw);

/// Hex dump helper for logs, e.g. "1f 03 17 00 ...".
std::string to_hex(const uint8_t *data, size_t len);
inline std::string to_hex(const std::vector<uint8_t> &data) { return to_hex(data.data(), data.size()); }

}  // namespace esphome::wilo_ble::protocol
