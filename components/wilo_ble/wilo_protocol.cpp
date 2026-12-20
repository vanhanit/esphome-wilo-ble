#include "wilo_protocol.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace esphome::wilo_ble::protocol {

std::vector<uint8_t> encode_frame(uint8_t channel, const std::vector<uint8_t> &payload) {
  std::vector<uint8_t> out;
  out.reserve(TRANSPORT_HEADER_LEN + payload.size());
  out.push_back(channel);
  out.push_back(TRANSPORT_MARKER);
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

void FrameAssembler::extract_() {
  while (this->buf_.size() >= 2) {
    // Resynchronise on the transport marker if the stream got out of step.
    if (this->buf_[1] != TRANSPORT_MARKER) {
      this->buf_.erase(this->buf_.begin());
      this->discarded_++;
      continue;
    }
    if (this->buf_.size() < TRANSPORT_HEADER_LEN)
      return;
    size_t len = this->buf_[2] | (static_cast<size_t>(this->buf_[3]) << 8);
    if (len > MAX_PAYLOAD_LEN) {
      this->buf_.erase(this->buf_.begin());
      this->discarded_++;
      continue;
    }
    if (this->buf_.size() < TRANSPORT_HEADER_LEN + len)
      return;
    Frame frame;
    frame.channel = this->buf_[0];
    frame.payload.assign(this->buf_.begin() + TRANSPORT_HEADER_LEN,
                         this->buf_.begin() + TRANSPORT_HEADER_LEN + len);
    this->ready_.push_back(std::move(frame));
    this->buf_.erase(this->buf_.begin(), this->buf_.begin() + TRANSPORT_HEADER_LEN + len);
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

bool is_pin_ack(const Frame &frame) {
  return frame.channel == CHANNEL_AUTH && !frame.payload.empty() && frame.payload[0] == 0x04;
}

std::vector<uint8_t> encode_read_request(uint16_t seq, uint16_t pid, uint32_t node_id) {
  static const char HEX[] = "0123456789abcdef";
  std::vector<uint8_t> p;
  p.reserve(23);
  p.push_back(0x42);
  p.push_back(0x01);
  p.push_back(static_cast<uint8_t>(seq >> 8));
  p.push_back(static_cast<uint8_t>(seq & 0xFF));
  p.push_back(static_cast<uint8_t>(pid >> 8));
  p.push_back(static_cast<uint8_t>(pid & 0xFF));
  p.push_back(0xB4);
  for (int shift = 12; shift >= 0; shift -= 4)
    p.push_back(static_cast<uint8_t>(HEX[(pid >> shift) & 0x0F]));
  p.push_back(0x11);
  for (int shift = 24; shift >= 0; shift -= 8)
    p.push_back(static_cast<uint8_t>((node_id >> shift) & 0xFF));
  p.push_back(0x13);
  p.push_back(0x21);
  p.push_back(0x00);
  p.push_back(0xFF);
  p.push_back(0x19);  // CBOR unsigned integer, 16-bit argument
  p.push_back(static_cast<uint8_t>(pid >> 8));
  p.push_back(static_cast<uint8_t>(pid & 0xFF));
  return encode_frame(CHANNEL_DATA, p);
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
      uint64_t items = major == 5 ? arg * 2 : arg;
      for (uint64_t k = 0; k < items; k++) {
        Value skipped;
        size_t n = decode_item(data + pos, len - pos, skipped, depth + 1);
        if (n == 0)
          return 0;
        pos += n;
      }
      out = Value{};
      out.type = ValueType::OTHER;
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

bool parse_read_response(const std::vector<uint8_t> &payload, ReadResponse &out) {
  // 62 45 <seq BE16> <pid BE16> c1 <node id x4> <x> 21 <y> ff <CBOR value>
  constexpr size_t FIXED_HEADER = 11;
  if (payload.size() < FIXED_HEADER + 5)
    return false;
  if (payload[0] != 0x62 || payload[1] != 0x45)
    return false;
  out.seq = static_cast<uint16_t>((payload[2] << 8) | payload[3]);
  out.pid = static_cast<uint16_t>((payload[4] << 8) | payload[5]);
  for (size_t i = FIXED_HEADER; i + 4 < payload.size(); i++) {
    if (payload[i + 1] == 0x21 && payload[i + 3] == 0xFF) {
      size_t start = i + 4;
      return decode_cbor(payload.data() + start, payload.size() - start, out.value) > 0;
    }
  }
  return false;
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
