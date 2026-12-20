// Host unit tests for the Wilo BLE protocol module.
// Byte sequences marked "forum" are taken from captures published in
// mikrocontroller.net topic 564002 (see docs/PROTOCOL.md).

#include "wilo_protocol.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

using namespace esphome::wilo_ble::protocol;
using Bytes = std::vector<uint8_t>;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    g_checks++;                                                           \
    if (!(cond)) {                                                        \
      g_failures++;                                                       \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                     \
  } while (0)

#define CHECK_BYTES(actual, expected)                                                                      \
  do {                                                                                                     \
    g_checks++;                                                                                            \
    if ((actual) != (expected)) {                                                                          \
      g_failures++;                                                                                        \
      std::printf("  FAIL %s:%d\n    got:      %s\n    expected: %s\n", __FILE__, __LINE__,              \
                  to_hex(actual).c_str(), to_hex(expected).c_str());                                      \
    }                                                                                                      \
  } while (0)

Bytes hex(const std::string &s) {
  Bytes out;
  std::string digits;
  for (char c : s)
    if (std::isxdigit(static_cast<unsigned char>(c)))
      digits.push_back(c);
  for (size_t k = 0; k + 1 < digits.size(); k += 2)
    out.push_back(static_cast<uint8_t>(std::stoi(digits.substr(k, 2), nullptr, 16)));
  return out;
}

Bytes ascii(const std::string &s) { return Bytes(s.begin(), s.end()); }

Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto &p : parts)
    out.insert(out.end(), p.begin(), p.end());
  return out;
}

struct TestCase {
  const char *name;
  std::function<void()> fn;
};

// ---------------------------------------------------------------- framing

void test_encode_frame() {
  CHECK_BYTES(encode_frame(0x1F, hex("aa bb")), hex("1f 03 02 00 aa bb"));
  CHECK_BYTES(encode_frame(0x01, {}), hex("01 03 00 00"));
  Bytes big(300, 0x55);
  Bytes framed = encode_frame(0x1F, big);
  CHECK(framed.size() == 304);
  CHECK(framed[2] == 0x2C && framed[3] == 0x01);  // 300 = 0x012c little-endian
}

void test_handshake_matches_forum() {
  CHECK(HANDSHAKE_STEPS == 4);
  CHECK_BYTES(encode_handshake_step(0), hex("01 03 01 00 01"));
  CHECK_BYTES(encode_handshake_step(1), hex("01 03 01 00 03"));
  CHECK_BYTES(encode_handshake_step(2), hex("01 03 01 00 05"));
  CHECK_BYTES(encode_handshake_step(3), hex("05 03 01 00 01"));
  CHECK(encode_handshake_step(4).empty());
}

void test_pin() {
  CHECK(is_valid_pin(0));
  CHECK(is_valid_pin(9999));
  CHECK(!is_valid_pin(10000));
  CHECK_BYTES(encode_pin(1234), hex("05 03 03 00 03 d2 04"));
  CHECK_BYTES(encode_pin(7), hex("05 03 03 00 03 07 00"));

  Frame ack{CHANNEL_AUTH, hex("04")};
  CHECK(is_pin_ack(ack));
  Frame other_channel{CHANNEL_SESSION, hex("04")};
  CHECK(!is_pin_ack(other_channel));
  Frame handshake_reply{CHANNEL_AUTH, hex("02 05")};
  CHECK(!is_pin_ack(handshake_reply));
  Frame empty{CHANNEL_AUTH, {}};
  CHECK(!is_pin_ack(empty));
}

void test_read_request_layout() {
  // Documented example in docs/PROTOCOL.md: PID 08fd, seq 1, default node ID.
  CHECK_BYTES(encode_read_request(1, 0x08FD),
              hex("1f 03 17 00 42 01 00 01 08 fd b4 30 38 66 64 11 3c e1 06 e7 13 21 00 ff 19 08 fd"));
  // The PID is repeated as lowercase ASCII hex; the counter is big-endian 16-bit.
  Bytes req = encode_read_request(0x016E, 0x0F02, 0x01020304);
  CHECK(req[6] == 0x01 && req[7] == 0x6E);
  CHECK_BYTES(Bytes(req.begin() + 11, req.begin() + 15), ascii("0f02"));
  CHECK_BYTES(Bytes(req.begin() + 16, req.begin() + 20), hex("01 02 03 04"));
}

void test_read_request_matches_uart_capture_prefix() {
  // forum, UART: module -> pump, PID 0f02, counter 016e:
  // 42 01 01 6e 0f 02 b4 "0f02" 11 3c e1 06 e7 ...
  Bytes req = encode_read_request(0x016E, 0x0F02);
  Bytes payload(req.begin() + TRANSPORT_HEADER_LEN, req.end());
  CHECK_BYTES(Bytes(payload.begin(), payload.begin() + 16), hex("42 01 01 6e 0f 02 b4 30 66 30 32 11 3c e1 06 e7"));
}

// ---------------------------------------------------------------- assembler

void test_assembler_whole_frame() {
  FrameAssembler a;
  Bytes in = hex("01 03 03 00 02 b4 00");
  a.feed(in.data(), in.size());
  Frame f;
  CHECK(a.pop(f));
  CHECK(f.channel == 0x01);
  CHECK_BYTES(f.payload, hex("02 b4 00"));
  CHECK(!a.pop(f));
  CHECK(a.buffered() == 0);
}

void test_assembler_split_and_joined() {
  FrameAssembler a;
  Bytes in = concat({hex("01 03 02 00 06 13"), hex("05 03 02 00 02 05"), hex("05 03 01 00 04")});
  // Feed byte by byte to exercise every split point.
  for (uint8_t b : in)
    a.feed(&b, 1);
  Frame f;
  CHECK(a.pop(f) && f.channel == 0x01 && f.payload == hex("06 13"));
  CHECK(a.pop(f) && f.channel == 0x05 && f.payload == hex("02 05"));
  CHECK(a.pop(f) && is_pin_ack(f));
  CHECK(!a.pop(f));

  // Two frames in one chunk.
  a.reset();
  Bytes two = concat({hex("01 03 01 00 01"), hex("01 03 01 00 03")});
  a.feed(two.data(), two.size());
  CHECK(a.pop(f) && f.payload == hex("01"));
  CHECK(a.pop(f) && f.payload == hex("03"));
}

void test_assembler_resynchronises() {
  FrameAssembler a;
  Bytes in = concat({hex("ff ee"), hex("05 03 01 00 04")});
  a.feed(in.data(), in.size());
  Frame f;
  CHECK(a.pop(f) && is_pin_ack(f));
  CHECK(a.discarded() == 2);

  // An absurd length is treated as garbage instead of waiting forever.
  a.reset();
  Bytes bogus = concat({hex("1f 03 ff ff"), hex("05 03 01 00 04")});
  a.feed(bogus.data(), bogus.size());
  CHECK(a.pop(f) && is_pin_ack(f));
  CHECK(a.discarded() > 0);
}

void test_assembler_waits_for_rest() {
  FrameAssembler a;
  Bytes head = hex("1f 03 05 00 aa bb");
  a.feed(head.data(), head.size());
  Frame f;
  CHECK(!a.pop(f));
  Bytes tail = hex("cc dd ee");
  a.feed(tail.data(), tail.size());
  CHECK(a.pop(f) && f.payload == hex("aa bb cc dd ee"));
}

// ---------------------------------------------------------------- CBOR

void test_cbor_unsigned() {
  Value v;
  Bytes b = hex("02");
  CHECK(decode_cbor(b.data(), b.size(), v) == 1 && v.type == ValueType::UNSIGNED && v.u == 2);
  b = hex("18 fc");  // forum: u8 tag
  CHECK(decode_cbor(b.data(), b.size(), v) == 2 && v.u == 252);
  b = hex("19 08 cb");  // forum: speed answer, 2251 rpm
  CHECK(decode_cbor(b.data(), b.size(), v) == 3 && v.u == 2251);
  b = hex("1a 80 1c 02 a6");  // forum: flow answer with flag bits
  CHECK(decode_cbor(b.data(), b.size(), v) == 5 && v.u == 0x801C02A6ull);
  b = hex("1b 00 00 00 01 00 00 00 00");
  CHECK(decode_cbor(b.data(), b.size(), v) == 9 && v.u == 0x100000000ull);
  CHECK(v.as_double() == 4294967296.0);
}

void test_cbor_other_scalars() {
  Value v;
  Bytes b = hex("20");
  CHECK(decode_cbor(b.data(), b.size(), v) == 1 && v.type == ValueType::NEGATIVE && v.i == -1);
  b = hex("38 63");
  CHECK(decode_cbor(b.data(), b.size(), v) == 2 && v.i == -100);
  b = hex("f9 3c 00");
  CHECK(decode_cbor(b.data(), b.size(), v) == 3 && v.type == ValueType::FLOAT && v.f == 1.0);
  b = hex("f9 c4 00");
  CHECK(decode_cbor(b.data(), b.size(), v) == 3 && v.f == -4.0);
  b = hex("fa 3f c0 00 00");
  CHECK(decode_cbor(b.data(), b.size(), v) == 5 && v.f == 1.5);
  b = hex("fb 40 09 21 fb 54 44 2d 18");
  CHECK(decode_cbor(b.data(), b.size(), v) == 9 && std::fabs(v.f - 3.141592653589793) < 1e-15);
  b = hex("f5");
  CHECK(decode_cbor(b.data(), b.size(), v) == 1 && v.type == ValueType::UNSIGNED && v.u == 1);
  b = hex("f6");
  CHECK(decode_cbor(b.data(), b.size(), v) == 1 && v.type == ValueType::NONE && std::isnan(v.as_double()));
}

void test_cbor_text_from_uart_capture() {
  // forum, UART: 71 "Stratos PICO 0067"
  Bytes b = concat({hex("71"), ascii("Stratos PICO 0067")});
  Value v;
  CHECK(decode_cbor(b.data(), b.size(), v) == b.size());
  CHECK(v.type == ValueType::TEXT && v.text == "Stratos PICO 0067");
  CHECK(!v.is_numeric() && std::isnan(v.as_double()));
}

void test_cbor_containers_from_uart_capture() {
  // forum, UART: multi-read list of 10 PIDs
  Bytes list = hex("8a 19 08 c5 19 08 fd 19 08 fe 19 09 d9 18 79 19 03 a2 19 06 7f 19 06 81 01 19 06 7d");
  Value v;
  CHECK(decode_cbor(list.data(), list.size(), v) == list.size() && v.type == ValueType::OTHER);
  // forum, UART: multi-read answer, a map of 10 PID -> value pairs (checksum bytes removed)
  Bytes map = hex(
      "aa 19 08 c5 01 19 08 fd 19 08 cb 19 08 fe 1a 80 1c 02 a6 19 09 d9 19 93 5a 18 79 19 17 77 "
      "19 03 a2 19 5b 20 19 06 7f 18 fc 19 06 81 09 01 08 19 06 7d 02");
  CHECK(decode_cbor(map.data(), map.size(), v) == map.size() && v.type == ValueType::OTHER);
  // A tagged item yields the inner value.
  Bytes tagged = hex("c1 1a 00 00 00 2a");
  CHECK(decode_cbor(tagged.data(), tagged.size(), v) == tagged.size() && v.type == ValueType::UNSIGNED && v.u == 42);
}

void test_cbor_rejects_malformed() {
  Value v;
  Bytes b = hex("19 08");  // truncated u16
  CHECK(decode_cbor(b.data(), b.size(), v) == 0);
  b = hex("75 41 42");  // text claims 21 bytes
  CHECK(decode_cbor(b.data(), b.size(), v) == 0);
  b = hex("9f 01 ff");  // indefinite length is unsupported
  CHECK(decode_cbor(b.data(), b.size(), v) == 0);
  b = hex("1c");  // reserved additional info
  CHECK(decode_cbor(b.data(), b.size(), v) == 0);
  CHECK(decode_cbor(nullptr, 0, v) == 0);
  // Nesting deeper than the limit is refused instead of recursing without bound.
  Bytes deep(20, 0x81);
  deep.push_back(0x01);
  CHECK(decode_cbor(deep.data(), deep.size(), v) == 0);
}

// ---------------------------------------------------------------- responses

void test_parse_ble_response_forum_layout() {
  // forum, BLE: 62 45 00 <seq> <pid> c1 3c e1 06 e7 00 21 13 ff <tag><value>
  Bytes payload = hex("62 45 00 01 08 fd c1 3c e1 06 e7 00 21 13 ff 19 08 cb");
  ReadResponse r;
  CHECK(parse_read_response(payload, r));
  CHECK(r.seq == 1 && r.pid == 0x08FD);
  CHECK(r.value.type == ValueType::UNSIGNED && r.value.u == 2251);
}

void test_parse_uart_response_capture() {
  // forum, UART: pump answer to the 0f02 request (checksum e0 0d removed)
  Bytes payload = concat({hex("62 45 01 6e 0f 02 c1 3c e1 06 e7 18 21 11 ff 71"), ascii("Stratos PICO 0067")});
  ReadResponse r;
  CHECK(parse_read_response(payload, r));
  CHECK(r.seq == 0x016E && r.pid == 0x0F02);
  CHECK(r.value.type == ValueType::TEXT && r.value.text == "Stratos PICO 0067");
}

void test_parse_rejects_other_messages() {
  ReadResponse r;
  CHECK(!parse_read_response(hex("42 01 00 01 08 fd b4 30 38 66 64 11 3c e1 06 e7 13 21 00 ff 19 08 fd"), r));
  CHECK(!parse_read_response(hex("62 45 00 01"), r));
  CHECK(!parse_read_response(hex("62 45 00 01 08 fd c1 3c e1 06 e7 00 22 13 fe 19 08 cb"), r));
  CHECK(!parse_read_response(hex("62 45 00 01 08 fd c1 3c e1 06 e7 00 21 13 ff 19 08"), r));
}

void test_to_hex() {
  CHECK(to_hex(hex("1f 03 0a")) == "1f 03 0a");
  CHECK(to_hex(Bytes{}).empty());
}

}  // namespace

int main() {
  const TestCase tests[] = {
      {"encode_frame", test_encode_frame},
      {"handshake_matches_forum", test_handshake_matches_forum},
      {"pin", test_pin},
      {"read_request_layout", test_read_request_layout},
      {"read_request_matches_uart_capture_prefix", test_read_request_matches_uart_capture_prefix},
      {"assembler_whole_frame", test_assembler_whole_frame},
      {"assembler_split_and_joined", test_assembler_split_and_joined},
      {"assembler_resynchronises", test_assembler_resynchronises},
      {"assembler_waits_for_rest", test_assembler_waits_for_rest},
      {"cbor_unsigned", test_cbor_unsigned},
      {"cbor_other_scalars", test_cbor_other_scalars},
      {"cbor_text_from_uart_capture", test_cbor_text_from_uart_capture},
      {"cbor_containers_from_uart_capture", test_cbor_containers_from_uart_capture},
      {"cbor_rejects_malformed", test_cbor_rejects_malformed},
      {"parse_ble_response_forum_layout", test_parse_ble_response_forum_layout},
      {"parse_uart_response_capture", test_parse_uart_response_capture},
      {"parse_rejects_other_messages", test_parse_rejects_other_messages},
      {"to_hex", test_to_hex},
  };
  for (const auto &t : tests) {
    int before = g_failures;
    t.fn();
    std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.name);
  }
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
