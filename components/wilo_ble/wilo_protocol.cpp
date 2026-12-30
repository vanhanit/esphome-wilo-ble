#include "wilo_protocol.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace esphome::wilo_ble::protocol {

Advertisement parse_advertisement(const std::vector<uint8_t> &data) {
  Advertisement out;
  // Each field: length including the type byte, type, value (little-endian).
  for (size_t pos = 0; pos + 1 < data.size();) {
    const size_t len = data[pos];
    if (len == 0 || pos + 1 + len > data.size())
      break;
    const uint8_t type = data[pos + 1];
    if (len == 5) {
      const uint8_t *v = &data[pos + 2];
      const uint32_t value = v[0] | (static_cast<uint32_t>(v[1]) << 8) | (static_cast<uint32_t>(v[2]) << 16) |
                             (static_cast<uint32_t>(v[3]) << 24);
      if (type == 0x03)
        out.article = value;
      if (type == 0x07)
        out.pump_type = value;
    }
    pos += 1 + len;
  }
  return out;
}

std::vector<uint8_t> encode_frame(uint8_t channel, const std::vector<uint8_t> &payload) {
  std::vector<uint8_t> out;
  out.reserve(TRANSPORT_HEADER_LEN + payload.size());
  out.push_back(channel);
  out.push_back(SEGMENT_COMPLETE);
  out.push_back(static_cast<uint8_t>(payload.size() & 0xFF));
  out.push_back(static_cast<uint8_t>((payload.size() >> 8) & 0xFF));
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

void FrameAssembler::feed(const uint8_t *data, size_t len) {
  if (data == nullptr || len == 0)
    return;
  this->buf_.insert(this->buf_.end(), data, data + len);
  this->extract_();
}

namespace {

bool is_known_channel(uint8_t channel) {
  return channel == CHANNEL_SESSION || channel == CHANNEL_AUTH || channel == CHANNEL_DATA;
}

}  // namespace

void FrameAssembler::extract_() {
  while (this->buf_.size() >= TRANSPORT_HEADER_LEN) {
    size_t len = this->buf_[2] | (static_cast<size_t>(this->buf_[3]) << 8);
    // Resynchronise if the stream got out of step.
    if (!is_known_channel(this->buf_[0]) || this->buf_[1] > SEGMENT_COMPLETE || len > MAX_PAYLOAD_LEN) {
      this->buf_.erase(this->buf_.begin());
      this->discarded_++;
      continue;
    }
    if (this->buf_.size() < TRANSPORT_HEADER_LEN + len)
      return;
    uint8_t segment = this->buf_[1];
    Frame frame;
    frame.channel = this->buf_[0];
    frame.payload.assign(this->buf_.begin() + TRANSPORT_HEADER_LEN,
                         this->buf_.begin() + TRANSPORT_HEADER_LEN + len);
    this->buf_.erase(this->buf_.begin(), this->buf_.begin() + TRANSPORT_HEADER_LEN + len);
    this->handle_segment_(segment, std::move(frame));
  }
}

void FrameAssembler::handle_segment_(uint8_t segment, Frame &&frame) {
  if (segment == SEGMENT_COMPLETE) {
    this->ready_.push_back(std::move(frame));
    return;
  }
  if (segment == SEGMENT_FIRST) {
    this->partial_ = std::move(frame);
    this->partial_active_ = true;
    return;
  }
  if (!this->partial_active_ || this->partial_.channel != frame.channel ||
      this->partial_.payload.size() + frame.payload.size() > MAX_MESSAGE_LEN) {
    // A continuation without its start cannot be used.
    this->partial_active_ = false;
    this->discarded_ += TRANSPORT_HEADER_LEN + frame.payload.size();
    return;
  }
  this->partial_.payload.insert(this->partial_.payload.end(), frame.payload.begin(), frame.payload.end());
  if (segment == SEGMENT_LAST) {
    this->ready_.push_back(std::move(this->partial_));
    this->partial_ = Frame{};
    this->partial_active_ = false;
  }
}

bool FrameAssembler::pop(Frame &out) {
  if (this->ready_.empty())
    return false;
  out = std::move(this->ready_.front());
  this->ready_.erase(this->ready_.begin());
  return true;
}

void FrameAssembler::reset() {
  this->buf_.clear();
  this->ready_.clear();
  this->partial_ = Frame{};
  this->partial_active_ = false;
  this->discarded_ = 0;
}

std::vector<uint8_t> encode_handshake_step(size_t index) {
  if (index >= HANDSHAKE_STEPS)
    return {};
  return encode_frame(HANDSHAKE[index].channel, {HANDSHAKE[index].payload});
}

bool is_valid_pin(uint32_t pin) { return pin <= MAX_PIN; }

std::vector<uint8_t> encode_pin(uint16_t pin) {
  return encode_frame(CHANNEL_AUTH, {0x03, static_cast<uint8_t>(pin & 0xFF), static_cast<uint8_t>(pin >> 8)});
}

AuthState parse_auth_state(const Frame &frame) {
  if (frame.channel != CHANNEL_AUTH || frame.payload.empty())
    return AuthState::UNKNOWN;
  switch (frame.payload[0]) {
    case 0x02:
      return AuthState::PIN_NEEDED;
    case 0x04:
      return AuthState::ACCEPTED;
    case 0x05:
      return AuthState::REJECTED;
    case 0x06:
      return AuthState::BLOCKED;
    default:
      return AuthState::UNKNOWN;
  }
}

namespace {

/// Shortest CBOR encoding of an unsigned integer.
void append_cbor_unsigned(std::vector<uint8_t> &out, uint32_t value) {
  if (value < 24) {
    out.push_back(static_cast<uint8_t>(value));
  } else if (value <= 0xFF) {
    out.insert(out.end(), {0x18, static_cast<uint8_t>(value)});
  } else if (value <= 0xFFFF) {
    out.insert(out.end(), {0x19, static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)});
  } else {
    out.insert(out.end(), {0x1A, static_cast<uint8_t>(value >> 24), static_cast<uint8_t>(value >> 16),
                           static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)});
  }
}

/// CoAP message up to the payload marker. Reads and writes differ only in the method code.
std::vector<uint8_t> coap_request_head(uint8_t method, uint16_t seq, Key key) {
  // Same bytes as Wilo-Assistant 4.16: the ID as token and as the path in uppercase hex.
  // An index follows the ID in the token (one byte up to 255, else two) and is sent as a
  // second path segment "i" + uppercase hex without padding (static analysis).
  static const char HEX[] = "0123456789ABCDEF";
  const uint16_t pid = key_pid(key);
  const uint8_t pid_hi = static_cast<uint8_t>(pid >> 8);
  const uint8_t pid_lo = static_cast<uint8_t>(pid & 0xFF);
  const bool indexed = key_has_index(key);
  const uint16_t index = key_index(key);
  const uint8_t index_len = !indexed ? 0 : (index <= 0xFF ? 1 : 2);
  std::vector<uint8_t> out = {
      static_cast<uint8_t>(0x42 + index_len),  // version 1, confirmable, token length
      method,
      static_cast<uint8_t>(seq >> 8),
      static_cast<uint8_t>(seq & 0xFF),
      pid_hi,
      pid_lo,
  };
  if (index_len == 2)
    out.push_back(static_cast<uint8_t>(index >> 8));
  if (index_len > 0)
    out.push_back(static_cast<uint8_t>(index & 0xFF));
  out.insert(out.end(), {
                            0xB4,  // Uri-Path, 4 characters
                            static_cast<uint8_t>(HEX[pid_hi >> 4]),
                            static_cast<uint8_t>(HEX[pid_hi & 0x0F]),
                            static_cast<uint8_t>(HEX[pid_lo >> 4]),
                            static_cast<uint8_t>(HEX[pid_lo & 0x0F]),
                        });
  if (indexed) {
    std::string segment = "i";
    bool started = false;
    for (int shift = 12; shift >= 0; shift -= 4) {
      uint8_t digit = (index >> shift) & 0x0F;
      if (digit != 0 || started || shift == 0) {
        segment.push_back(HEX[digit]);
        started = true;
      }
    }
    out.push_back(static_cast<uint8_t>(segment.size()));  // Uri-Path again: option delta 0
    out.insert(out.end(), segment.begin(), segment.end());
  }
  out.insert(out.end(), {
                            0x11, 0x3C,              // Content-Format: CBOR
                            0xE1, 0x06, 0xE7, 0x13,  // option 2048, vendor-specific
                            0x21, 0x00,              // option 2050, vendor-specific
                            0xFF,                    // payload marker
                        });
  return out;
}

constexpr uint8_t COAP_GET = 0x01;
constexpr uint8_t COAP_PUT = 0x03;

}  // namespace

std::vector<uint8_t> encode_read_request(uint16_t seq, Key key) {
  // The payload of a read is the ID again, as the shortest CBOR integer.
  std::vector<uint8_t> payload = coap_request_head(COAP_GET, seq, key);
  append_cbor_unsigned(payload, key_pid(key));
  return encode_frame(CHANNEL_DATA, payload);
}

std::vector<uint8_t> encode_write_request(uint16_t seq, Key key, uint32_t value) {
  std::vector<uint8_t> payload = coap_request_head(COAP_PUT, seq, key);
  append_cbor_unsigned(payload, value);
  return encode_frame(CHANNEL_DATA, payload);
}

std::vector<uint8_t> encode_multi_read_request(uint16_t seq, const std::vector<uint16_t> &pids) {
  std::vector<uint8_t> payload = coap_request_head(COAP_PUT, seq, make_key(PID_MULTI_READ));
  size_t count = std::min(pids.size(), MAX_MULTI_READ);
  payload.push_back(static_cast<uint8_t>(0x80 | count));  // array; MAX_MULTI_READ < 24
  for (size_t k = 0; k < count; k++)
    append_cbor_unsigned(payload, pids[k]);
  return encode_frame(CHANNEL_DATA, payload);
}

double Value::lookup(int64_t key) const {
  for (const auto &entry : this->entries) {
    if (entry.first == key)
      return entry.second;
  }
  return std::numeric_limits<double>::quiet_NaN();
}

bool Value::is_numeric() const {
  return this->type == ValueType::UNSIGNED || this->type == ValueType::NEGATIVE || this->type == ValueType::FLOAT;
}

double Value::as_double() const {
  switch (this->type) {
    case ValueType::UNSIGNED:
      return static_cast<double>(this->u);
    case ValueType::NEGATIVE:
      return static_cast<double>(this->i);
    case ValueType::FLOAT:
      return this->f;
    default:
      return std::numeric_limits<double>::quiet_NaN();
  }
}

namespace {

constexpr int MAX_CBOR_DEPTH = 8;

// Reads the argument of a CBOR initial byte. Returns bytes used after the initial byte, or -1.
int read_argument(const uint8_t *data, size_t len, uint8_t info, uint64_t &arg) {
  if (info < 24) {
    arg = info;
    return 0;
  }
  size_t n;
  switch (info) {
    case 24:
      n = 1;
      break;
    case 25:
      n = 2;
      break;
    case 26:
      n = 4;
      break;
    case 27:
      n = 8;
      break;
    default:
      return -1;  // indefinite lengths and reserved values are not supported
  }
  if (len < n)
    return -1;
  arg = 0;
  for (size_t k = 0; k < n; k++)
    arg = (arg << 8) | data[k];
  return static_cast<int>(n);
}

double half_to_double(uint16_t h) {
  int exp = (h >> 10) & 0x1F;
  int mant = h & 0x3FF;
  double val;
  if (exp == 0) {
    val = std::ldexp(mant, -24);
  } else if (exp != 31) {
    val = std::ldexp(mant + 1024, exp - 25);
  } else {
    val = mant == 0 ? std::numeric_limits<double>::infinity() : std::numeric_limits<double>::quiet_NaN();
  }
  return (h & 0x8000) ? -val : val;
}

size_t decode_item(const uint8_t *data, size_t len, Value &out, int depth) {
  if (data == nullptr || len == 0 || depth > MAX_CBOR_DEPTH)
    return 0;
  uint8_t major = data[0] >> 5;
  uint8_t info = data[0] & 0x1F;
  uint64_t arg = 0;

  if (major == 7) {
    out = Value{};
    switch (info) {
      case 20:  // false
      case 21:  // true
        out.type = ValueType::UNSIGNED;
        out.u = info == 21 ? 1 : 0;
        return 1;
      case 22:  // null
      case 23:  // undefined
        out.type = ValueType::NONE;
        return 1;
      case 25: {
        if (len < 3)
          return 0;
        out.type = ValueType::FLOAT;
        out.f = half_to_double(static_cast<uint16_t>((data[1] << 8) | data[2]));
        return 3;
      }
      case 26: {
        if (len < 5)
          return 0;
        uint32_t bits = (static_cast<uint32_t>(data[1]) << 24) | (static_cast<uint32_t>(data[2]) << 16) |
                        (static_cast<uint32_t>(data[3]) << 8) | data[4];
        float fv;
        std::memcpy(&fv, &bits, sizeof(fv));
        out.type = ValueType::FLOAT;
        out.f = fv;
        return 5;
      }
      case 27: {
        if (len < 9)
          return 0;
        uint64_t bits = 0;
        for (int k = 1; k <= 8; k++)
          bits = (bits << 8) | data[k];
        double dv;
        std::memcpy(&dv, &bits, sizeof(dv));
        out.type = ValueType::FLOAT;
        out.f = dv;
        return 9;
      }
      default:
        if (info < 24) {
          out.type = ValueType::OTHER;
          return 1;
        }
        if (info == 24 && len >= 2) {
          out.type = ValueType::OTHER;
          return 2;
        }
        return 0;
    }
  }

  int used = read_argument(data + 1, len - 1, info, arg);
  if (used < 0)
    return 0;
  size_t pos = 1 + static_cast<size_t>(used);

  switch (major) {
    case 0:
      out = Value{};
      out.type = ValueType::UNSIGNED;
      out.u = arg;
      return pos;
    case 1:
      if (arg > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return 0;
      out = Value{};
      out.type = ValueType::NEGATIVE;
      out.i = -1 - static_cast<int64_t>(arg);
      return pos;
    case 2:
    case 3:
      if (arg > len - pos)
        return 0;
      out = Value{};
      if (major == 3) {
        out.type = ValueType::TEXT;
        out.text.assign(reinterpret_cast<const char *>(data + pos), static_cast<size_t>(arg));
      } else {
        out.type = ValueType::OTHER;
      }
      return pos + static_cast<size_t>(arg);
    case 4:
    case 5: {
      // Each item takes at least one byte, which bounds the count before anything is stored.
      uint64_t items = major == 5 ? arg * 2 : arg;
      if (items > len - pos)
        return 0;
      Value result;
      result.type = major == 5 ? ValueType::MAP : ValueType::ARRAY;
      int64_t map_key = 0;
      bool key_usable = false;
      for (uint64_t k = 0; k < items; k++) {
        Value item;
        size_t n = decode_item(data + pos, len - pos, item, depth + 1);
        if (n == 0)
          return 0;
        pos += n;
        double number = item.is_numeric() ? item.as_double() : std::numeric_limits<double>::quiet_NaN();
        if (major == 4) {
          result.items.push_back(number);
          if (k == 0)
            result.entries = std::move(item.entries);
        } else if (k % 2 == 0) {
          key_usable = item.type == ValueType::UNSIGNED || item.type == ValueType::NEGATIVE;
          map_key = item.type == ValueType::UNSIGNED ? static_cast<int64_t>(item.u) : item.i;
        } else if (key_usable) {
          result.entries.emplace_back(map_key, number);
        }
      }
      out = std::move(result);
      return pos;
    }
    case 6: {  // semantic tag: the tagged item is the value
      size_t n = decode_item(data + pos, len - pos, out, depth + 1);
      return n == 0 ? 0 : pos + n;
    }
    default:
      return 0;
  }
}

}  // namespace

size_t decode_cbor(const uint8_t *data, size_t len, Value &out) { return decode_item(data, len, out, 0); }

bool decode_multi_read(const std::vector<uint8_t> &body, std::vector<std::pair<uint16_t, Value>> &out) {
  out.clear();
  if (body.empty() || (body[0] >> 5) != 5)
    return false;
  uint64_t count;
  int used = read_argument(body.data() + 1, body.size() - 1, body[0] & 0x1F, count);
  if (used < 0)
    return false;
  size_t pos = 1 + static_cast<size_t>(used);
  // Each entry takes at least two bytes, which bounds the count before anything is stored.
  if (count > (body.size() - pos) / 2)
    return false;
  for (uint64_t k = 0; k < count; k++) {
    Value key, value;
    size_t n = decode_item(body.data() + pos, body.size() - pos, key, 1);
    if (n == 0)
      return false;
    pos += n;
    n = decode_item(body.data() + pos, body.size() - pos, value, 1);
    if (n == 0 || key.type != ValueType::UNSIGNED || key.u > 0xFFFF)
      return false;
    pos += n;
    out.emplace_back(static_cast<uint16_t>(key.u), std::move(value));
  }
  return true;
}

double scale_value(const Value &value, const Scaling &scaling) {
  if (value.type != ValueType::UNSIGNED)
    return value.as_double() / scaling.divisor;
  if (value.u == VALUE_NOT_AVAILABLE)
    return std::numeric_limits<double>::quiet_NaN();
  uint64_t raw = value.u & scaling.mask;
  double number = scaling.signed_16 ? static_cast<double>(static_cast<int16_t>(raw & 0xFFFF))
                                    : static_cast<double>(raw) - static_cast<double>(scaling.offset);
  return number / scaling.divisor;
}

namespace {

// Reads an option delta or length nibble and its extension bytes (RFC 7252, section 3.1).
bool read_option_field(const std::vector<uint8_t> &data, size_t &pos, uint8_t nibble, size_t &out) {
  if (nibble < 13) {
    out = nibble;
    return true;
  }
  size_t extra = nibble == 13 ? 1 : 2;
  if (nibble == 15 || data.size() - pos < extra)
    return false;
  out = nibble == 13 ? data[pos] + 13u : ((static_cast<size_t>(data[pos]) << 8) | data[pos + 1]) + 269u;
  pos += extra;
  return true;
}

// Advances past the options. Returns false if they are malformed.
bool skip_options(const std::vector<uint8_t> &data, size_t &pos) {
  while (pos < data.size() && data[pos] != 0xFF) {
    uint8_t head = data[pos++];
    size_t delta, length;
    if (!read_option_field(data, pos, head >> 4, delta) || !read_option_field(data, pos, head & 0x0F, length))
      return false;
    if (length > data.size() - pos)
      return false;
    pos += length;
  }
  return true;
}

}  // namespace

bool parse_response(const std::vector<uint8_t> &payload, Response &out) {
  constexpr size_t COAP_HEADER_LEN = 4;
  if (payload.size() < COAP_HEADER_LEN || (payload[0] >> 6) != 1)
    return false;
  size_t token_len = payload[0] & 0x0F;
  if (token_len > 8 || payload.size() < COAP_HEADER_LEN + token_len)
    return false;
  uint8_t code = payload[1];
  if (code != COAP_EMPTY && (code >> 5) < 2)
    return false;  // a request

  out = Response{};
  out.type = static_cast<CoapType>((payload[0] >> 4) & 0x03);
  out.code = code;
  out.seq = static_cast<uint16_t>((payload[2] << 8) | payload[3]);
  if (token_len >= 2) {
    out.has_pid = true;
    out.pid = static_cast<uint16_t>((payload[4] << 8) | payload[5]);
  }
  if (token_len == 3 || token_len == 4) {
    out.has_index = true;
    out.index = token_len == 3 ? payload[6] : static_cast<uint16_t>((payload[6] << 8) | payload[7]);
  }

  size_t pos = COAP_HEADER_LEN + token_len;
  if (!skip_options(payload, pos))
    return false;
  if (pos < payload.size())
    out.body.assign(payload.begin() + pos + 1, payload.end());  // after the payload marker
  if (!out.is_content())
    return true;
  return !out.body.empty() && decode_cbor(out.body.data(), out.body.size(), out.value) > 0;
}

uint32_t unscale_value(double value, const Scaling &scaling) {
  double raw = std::round(value * scaling.divisor) + scaling.offset;
  if (!(raw >= scaling.offset))  // also catches NAN
    return scaling.offset;
  if (raw >= 4294967295.0)
    return 0xFFFFFFFF;
  return static_cast<uint32_t>(raw);
}

bool is_on(const Value &value, uint8_t on_value) {
  return value.type == ValueType::UNSIGNED && (value.u & 0xFF) == on_value;
}

std::string coap_code_to_string(uint8_t code) {
  std::string s = std::to_string(code >> 5) + ".";
  uint8_t detail = code & 0x1F;
  if (detail < 10)
    s += "0";
  return s + std::to_string(detail);
}

std::string format_software_version(uint64_t raw) {
  std::string digits = std::to_string(raw);
  if (digits.size() % 2 != 0)
    digits.insert(digits.begin(), '0');
  // A dot after every pair of digits except the last.
  std::string out;
  for (size_t k = 0; k < digits.size(); k += 2) {
    if (k)
      out.push_back('.');
    out.append(digits, k, 2);
  }
  return out;
}

std::string to_hex(const uint8_t *data, size_t len) {
  static const char HEX[] = "0123456789abcdef";
  std::string s;
  s.reserve(len * 3);
  for (size_t k = 0; k < len; k++) {
    if (k)
      s.push_back(' ');
    s.push_back(HEX[data[k] >> 4]);
    s.push_back(HEX[data[k] & 0x0F]);
  }
  return s;
}

}  // namespace esphome::wilo_ble::protocol
