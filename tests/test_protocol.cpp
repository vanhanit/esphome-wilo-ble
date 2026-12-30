// Host unit tests for the Wilo BLE protocol module.
// Byte sequences marked "forum" are taken from captures published in
// mikrocontroller.net topic 564002 (see docs/PROTOCOL.md).

#include "test_util.h"
#include "wilo_protocol.h"

#include <cmath>

using namespace esphome::wilo_ble::protocol;
using namespace wilo_test;

namespace {

// ---------------------------------------------------------------- framing

void test_advertisement() {
  // Fields as the simulator sends them to the app: ID, status, article, pump type.
  auto ad = parse_advertisement(hex("05 01 67 00 00 00 03 02 00 01 05 03 7b d6 40 00 05 07 02 00 00 00"));
  CHECK(ad.article == 4249211 && ad.pump_type == 2);
  // Truncated and malformed data must not be read past its end.
  ad = parse_advertisement(hex("05 07 01 00"));
  CHECK(ad.pump_type == 0);
  ad = parse_advertisement(hex("00 05 07 01 00 00 00"));
  CHECK(ad.pump_type == 0);
  CHECK(parse_advertisement({}).article == 0);
}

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

}

void test_auth_state() {
  CHECK(parse_auth_state({CHANNEL_AUTH, hex("02 05")}) == AuthState::PIN_NEEDED);  // forum
  CHECK(parse_auth_state({CHANNEL_AUTH, hex("04")}) == AuthState::ACCEPTED);       // forum
  CHECK(parse_auth_state({CHANNEL_AUTH, hex("05")}) == AuthState::REJECTED);
  CHECK(parse_auth_state({CHANNEL_AUTH, hex("06")}) == AuthState::BLOCKED);
  CHECK(parse_auth_state({CHANNEL_AUTH, hex("07")}) == AuthState::UNKNOWN);
  CHECK(parse_auth_state({CHANNEL_AUTH, {}}) == AuthState::UNKNOWN);
  CHECK(parse_auth_state({CHANNEL_SESSION, hex("04")}) == AuthState::UNKNOWN);
}

void test_write_request_layout() {
  // Sent by Wilo-Assistant 4.16.48 to the simulator: night setback on, setpoint 4.4 m of 6 m,
  // control mode 40 and the energy meter reset.
  CHECK_BYTES(encode_write_request(0x02A3, 0x025A, 1),
              hex("1f 03 15 00 42 03 02 a3 02 5a b4 30 32 35 41 11 3c e1 06 e7 13 21 00 ff 01"));
  CHECK_BYTES(encode_write_request(0x02A7, 0x0079, 12015),
              hex("1f 03 17 00 42 03 02 a7 00 79 b4 30 30 37 39 11 3c e1 06 e7 13 21 00 ff 19 2e ef"));
  CHECK_BYTES(encode_write_request(0x02A9, 0x0001, 40),
              hex("1f 03 16 00 42 03 02 a9 00 01 b4 30 30 30 31 11 3c e1 06 e7 13 21 00 ff 18 28"));
  CHECK_BYTES(encode_write_request(0x02AA, 0x0BC6, 0),
              hex("1f 03 15 00 42 03 02 aa 0b c6 b4 30 42 43 36 11 3c e1 06 e7 13 21 00 ff 00"));
  // Values above 16 bits take the four-byte form.
  Bytes big = encode_write_request(1, 0x029A, 0x80000133);
  CHECK_BYTES(Bytes(big.end() - 5, big.end()), hex("1a 80 00 01 33"));
}

void test_multi_read_request_matches_app() {
  // The first multi-read the app sent after the PIN (own capture against the simulator).
  CHECK_BYTES(encode_multi_read_request(6, {0x0B3A, 0x0B45, 0x0B42, 0x0C8B, 0x0B36}),
              hex("1f 03 24 00 42 03 00 06 f0 00 b4 46 30 30 30 11 3c e1 06 e7 13 21 00 ff 85 "
                  "19 0b 3a 19 0b 45 19 0b 42 19 0c 8b 19 0b 36"));
  // The most IDs still fit in one segment of at most 96 bytes, like the app's requests.
  std::vector<uint16_t> many(MAX_MULTI_READ + 5, 0x0B3A);
  Bytes frame = encode_multi_read_request(1, many);
  CHECK(frame.size() <= 96);
  CHECK(frame[1] == SEGMENT_COMPLETE);
  CHECK(frame[TRANSPORT_HEADER_LEN + 20] == (0x80 | MAX_MULTI_READ));
}

void test_multi_read_answer() {
  // 2.04 with a map: a number, a text, an array and a nested map.
  Bytes payload = hex("62 44 00 06 f0 00 c1 3c e1 06 e7 00 21 13 ff a4 "
                      "19 0b 3a 19 08 cb "
                      "19 0b 45 63 50 49 43 "
                      "19 06 e7 83 19 07 d0 19 0b b8 19 0f a0 "
                      "19 06 f7 a1 08 19 40 00");
  Response response;
  CHECK(parse_response(payload, response));
  CHECK(response.code == COAP_CHANGED && response.pid == PID_MULTI_READ);
  std::vector<std::pair<uint16_t, Value>> entries;
  CHECK(decode_multi_read(response.body, entries));
  CHECK(entries.size() == 4);
  CHECK(entries[0].first == 0x0B3A && entries[0].second.u == 0x08CB);
  CHECK(entries[1].first == 0x0B45 && entries[1].second.text == "PIC");
  CHECK(entries[2].second.type == ValueType::ARRAY && entries[2].second.items.size() == 3);
  CHECK(entries[3].second.type == ValueType::MAP && entries[3].second.lookup(8) == 16384);

  // Not a map, a map with text keys, a count larger than the data: refused.
  CHECK(!decode_multi_read(hex("83 01 02 03"), entries));
  CHECK(!decode_multi_read(hex("a1 61 61 01"), entries));
  CHECK(!decode_multi_read(hex("b8 ff 01 02"), entries));
  CHECK(!decode_multi_read(hex("a2 19 0b 3a 01"), entries));
  CHECK(decode_multi_read(hex("a0"), entries) && entries.empty());
}

void test_indexed_request_layout() {
  // Static analysis: the index follows the ID in the token and is sent as a second path
  // segment "i" + uppercase hex. Not yet seen from the app or a pump.
  CHECK_BYTES(encode_read_request(1, make_key(0x0079, 27)),
              concat({hex("1f 03 1b 00 43 01 00 01 00 79 1b b4"), ascii("0079"), hex("03"), ascii("i1B"),
                      hex("11 3c e1 06 e7 13 21 00 ff 18 79")}));
  CHECK_BYTES(encode_write_request(2, make_key(0x029A, 25), 0x80000133),
              concat({hex("1f 03 1e 00 43 03 00 02 02 9a 19 b4"), ascii("029A"), hex("03"), ascii("i19"),
                      hex("11 3c e1 06 e7 13 21 00 ff 1a 80 00 01 33")}));
  // Index 0 is still an index; above 255 the token takes two bytes.
  Bytes zero = encode_read_request(3, make_key(0x0B36, 0));
  CHECK(zero[4] == 0x43 && zero[10] == 0x00 && zero[16] == 0x02 && zero[17] == 'i' && zero[18] == '0');
  Bytes wide = encode_read_request(4, make_key(0x0B36, 0x1234));
  CHECK(wide[4] == 0x44 && wide[10] == 0x12 && wide[11] == 0x34 && wide[17] == 0x05);
  // Without index the bytes stay those of the app.
  CHECK_BYTES(encode_read_request(5, make_key(0x0079)), encode_read_request(5, 0x0079));
  CHECK(!key_has_index(0x0079) && key_has_index(make_key(0x0079, 0)) && key_index(make_key(0x0079, 27)) == 27);

  Response r;
  CHECK(parse_response(hex("63 45 00 01 00 79 1b c1 3c ff 19 0b b8"), r));
  CHECK(r.has_pid && r.pid == 0x0079 && r.has_index && r.index == 27 && r.value.u == 3000);
  CHECK(parse_response(hex("62 45 00 01 00 79 c1 3c ff 19 0b b8"), r) && !r.has_index);
}

void test_cbor_arrays_and_maps() {
  // Speed steps of a Pico (06e7) and the setpoint scale map (06f7), as the simulator sends them.
  Bytes steps = hex("83 19 07 d0 19 0b b8 19 0f a0");
  Value v;
  CHECK(decode_cbor(steps.data(), steps.size(), v) == steps.size() && v.type == ValueType::ARRAY);
  CHECK(v.items.size() == 3 && v.items[0] == 2000 && v.items[2] == 4000);
  Bytes scale = hex("a3 08 06 0a 06 18 28 06");
  CHECK(decode_cbor(scale.data(), scale.size(), v) == scale.size() && v.type == ValueType::MAP);
  CHECK(v.lookup(8) == 6 && v.lookup(40) == 6 && std::isnan(v.lookup(1)));
  // Text items in a list are not numbers; a text key is not looked up.
  Bytes mixed = hex("82 61 41 01");
  CHECK(decode_cbor(mixed.data(), mixed.size(), v) == mixed.size() && std::isnan(v.items[0]) && v.items[1] == 1);
  Bytes text_key = hex("a1 61 41 01");
  CHECK(decode_cbor(text_key.data(), text_key.size(), v) == text_key.size() && v.entries.empty());
  // A count larger than the data is refused before anything is stored.
  Bytes huge = hex("9b 00 ff ff ff ff ff ff ff 01");
  CHECK(decode_cbor(huge.data(), huge.size(), v) == 0);
  Bytes short_map = hex("a2 01 02 03");
  CHECK(decode_cbor(short_map.data(), short_map.size(), v) == 0);
}

void test_unscale_and_on_off() {
  Scaling setpoint{0xFFFFFFFF, 0, 16384.0f / 6, false};
  CHECK(unscale_value(4.4, setpoint) == 12015);  // the app wrote 12015 for 4.4 m
  Scaling flow{0xFFFFFFFF, 0x80000000, 1024, false};
  CHECK(unscale_value(0.3, flow) == 0x80000133);
  CHECK(unscale_value(-1, flow) == 0x80000000);
  CHECK(unscale_value(NAN, flow) == 0x80000000);
  CHECK(unscale_value(1e12, Scaling{}) == 0xFFFFFFFF);

  Value v;
  v.type = ValueType::UNSIGNED;
  v.u = 1;
  CHECK(is_on(v, 1));
  v.u = 0xFF01;
  CHECK(is_on(v, 1));
  v.u = 0xFF00;
  CHECK(!is_on(v, 1));
  v.type = ValueType::TEXT;
  v.u = 1;
  CHECK(!is_on(v, 1));
}

void test_read_request_layout() {
  // Sent by Wilo-Assistant 4.16.48 to the simulator: uppercase ID, shortest CBOR integer.
  CHECK_BYTES(encode_read_request(1, 0x0B44),
              hex("1f 03 17 00 42 01 00 01 0b 44 b4 30 42 34 34 11 3c e1 06 e7 13 21 00 ff 19 0b 44"));
  CHECK_BYTES(encode_read_request(3, 0x0001),
              hex("1f 03 15 00 42 01 00 03 00 01 b4 30 30 30 31 11 3c e1 06 e7 13 21 00 ff 01"));
  CHECK_BYTES(encode_read_request(0x10, 0x0079),
              hex("1f 03 16 00 42 01 00 10 00 79 b4 30 30 37 39 11 3c e1 06 e7 13 21 00 ff 18 79"));
  CHECK_BYTES(encode_read_request(0x0b, 0xDF04),
              hex("1f 03 17 00 42 01 00 0b df 04 b4 44 46 30 34 11 3c e1 06 e7 13 21 00 ff 19 df 04"));
  // The counter is big-endian 16-bit.
  Bytes req = encode_read_request(0x016E, 0x0F02);
  CHECK(req[6] == 0x01 && req[7] == 0x6E);
  CHECK_BYTES(Bytes(req.begin() + 11, req.begin() + 15), ascii("0F02"));
}

void test_read_request_matches_uart_capture_prefix() {
  // forum, UART: module -> pump, PID 0f02, counter 016e:
  // 42 01 01 6e 0f 02 b4 "0f02" 11 3c e1 06 e7 ...
  // That capture has the ID in lowercase; the current app sends uppercase. Everything else is the same.
  Bytes req = encode_read_request(0x016E, 0x0F02);
  Bytes payload(req.begin() + TRANSPORT_HEADER_LEN, req.end());
  CHECK_BYTES(Bytes(payload.begin(), payload.begin() + 16), hex("42 01 01 6e 0f 02 b4 30 46 30 32 11 3c e1 06 e7"));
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
  CHECK(a.pop(f) && parse_auth_state(f) == AuthState::ACCEPTED);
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
  CHECK(a.pop(f) && parse_auth_state(f) == AuthState::ACCEPTED);
  CHECK(a.discarded() == 2);

  // An absurd length is treated as garbage instead of waiting forever.
  a.reset();
  Bytes bogus = concat({hex("1f 03 ff ff"), hex("05 03 01 00 04")});
  a.feed(bogus.data(), bogus.size());
  CHECK(a.pop(f) && parse_auth_state(f) == AuthState::ACCEPTED);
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

void test_assembler_joins_segments() {
  FrameAssembler a;
  Frame f;
  Bytes first = hex("1f 02 02 00 aa bb");
  Bytes middle = hex("1f 00 01 00 cc");
  Bytes last = hex("1f 01 02 00 dd ee");
  a.feed(first.data(), first.size());
  a.feed(middle.data(), middle.size());
  CHECK(!a.pop(f));
  a.feed(last.data(), last.size());
  CHECK(a.pop(f) && f.channel == CHANNEL_DATA);
  CHECK_BYTES(f.payload, hex("aa bb cc dd ee"));
  CHECK(!a.pop(f));

  // A continuation without a start is dropped and does not disturb the next message.
  a.feed(last.data(), last.size());
  Bytes complete = hex("05 03 01 00 04");
  a.feed(complete.data(), complete.size());
  CHECK(a.pop(f) && parse_auth_state(f) == AuthState::ACCEPTED);
  CHECK(!a.pop(f));

  // A segment on another channel does not continue the message.
  Bytes other = hex("05 01 01 00 04");
  a.feed(first.data(), first.size());
  a.feed(other.data(), other.size());
  CHECK(!a.pop(f));
}

// ---------------------------------------------------------------- CBOR

void test_cbor_unsigned() {
  Value v;
  Bytes b = hex("02");
  CHECK(decode_cbor(b.data(), b.size(), v) == 1 && v.type == ValueType::UNSIGNED && v.u == 2);
  b = hex("18 fc");  // forum: u8 tag
  CHECK(decode_cbor(b.data(), b.size(), v) == 2 && v.u == 252);
  b = hex("19 08 cb");  // forum: 08fd answer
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
  CHECK(decode_cbor(list.data(), list.size(), v) == list.size() && v.type == ValueType::ARRAY);
  // forum, UART: multi-read answer, a map of 10 PID -> value pairs (checksum bytes removed)
  Bytes map = hex(
      "aa 19 08 c5 01 19 08 fd 19 08 cb 19 08 fe 1a 80 1c 02 a6 19 09 d9 19 93 5a 18 79 19 17 77 "
      "19 03 a2 19 5b 20 19 06 7f 18 fc 19 06 81 09 01 08 19 06 7d 02");
  CHECK(decode_cbor(map.data(), map.size(), v) == map.size() && v.type == ValueType::MAP);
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
  Response r;
  CHECK(parse_response(payload, r));
  CHECK(r.seq == 1 && r.pid == 0x08FD);
  CHECK(r.value.type == ValueType::UNSIGNED && r.value.u == 2251);
}

void test_parse_uart_response_capture() {
  // forum, UART: pump answer to the 0f02 request (checksum e0 0d removed)
  Bytes payload = concat({hex("62 45 01 6e 0f 02 c1 3c e1 06 e7 18 21 11 ff 71"), ascii("Stratos PICO 0067")});
  Response r;
  CHECK(parse_response(payload, r));
  CHECK(r.seq == 0x016E && r.pid == 0x0F02);
  CHECK(r.value.type == ValueType::TEXT && r.value.text == "Stratos PICO 0067");
}

void test_parse_rejects_other_messages() {
  Response r;
  CHECK(!parse_response(hex("42 01 00 01 08 fd b4 30 38 66 64 11 3c e1 06 e7 13 21 00 ff 19 08 fd"), r));
  CHECK(!parse_response(hex("62 45 00 01"), r));
  CHECK(!parse_response(hex("62 45 00 01 08 fd c1 3c e1 06 e7 00 22 13 fe 19 08 cb"), r));
  CHECK(!parse_response(hex("62 45 00 01 08 fd c1 3c e1 06 e7 00 21 13 ff 19 08"), r));
}

void test_parse_error_and_empty_responses() {
  Response r;
  CHECK(parse_response(hex("62 84 00 05 08 fd"), r));  // 4.04 without options or payload
  CHECK(r.seq == 5 && r.has_pid && r.pid == 0x08FD && !r.is_content());
  CHECK(coap_code_to_string(r.code) == "4.04");
  CHECK(coap_code_to_string(0xA0) == "5.00");
  CHECK(parse_response(hex("60 00 00 05"), r) && r.is_empty_ack() && !r.has_pid);
  CHECK(parse_response(hex("70 00 00 05"), r) && r.type == CoapType::RESET && !r.is_empty_ack());
}

void test_parse_walks_options() {
  Response r;
  // Option values that look like a payload marker, and a longer token.
  CHECK(parse_response(hex("63 45 00 01 08 fd 07 c1 3c e1 06 e7 ff 21 ff ff 18 2a"), r));
  CHECK(r.pid == 0x08FD && r.value.u == 42);
  CHECK(!parse_response(hex("62 45 00 01 08 fd c9 3c"), r));        // option longer than the message
  CHECK(!parse_response(hex("62 45 00 01 08 fd f1 3c ff 01"), r));  // reserved delta
  CHECK(!parse_response(hex("62 45 00 01 08 fd e1 06"), r));        // truncated extended delta
  CHECK(!parse_response(hex("62 45 00 01 08 fd c1 3c"), r));        // content without a payload
  CHECK(!parse_response(hex("69 45 00 01 08 fd 00 00 00 00 00 00 00"), r));  // invalid token length
}

void test_scaling_matches_capture() {
  // Raw values from one UART capture (forum), scales from docs/PROTOCOL.md.
  auto scaled = [](const char *cbor, const Scaling &scaling) {
    Bytes b = hex(cbor);
    Value v;
    CHECK(decode_cbor(b.data(), b.size(), v) == b.size());
    return scale_value(v, scaling);
  };
  auto near = [](double a, double b) { return std::fabs(a - b) < 0.01; };
  CHECK(near(scaled("19 08 cb", {0xFFFFFFFF, 0, 1024.0f, false}), 2.198));
  CHECK(near(scaled("1a 80 1c 02 a6", {0xFFFFFFFF, 0, 1024.0f, true}), 0.662));
  CHECK(near(scaled("19 93 5a", {0xFFFFFFFF, 0x8000, 2.0f, false}), 2477.0));
  CHECK(near(scaled("19 5b 20", {0xFFFFFFFF, 14335, 256.0f, false}), 35.13));
  // Below the offset: temperatures under zero and reverse flow.
  CHECK(near(scaled("19 37 00", {0xFFFFFFFF, 14335, 256.0f, false}), -0.996));
  CHECK(near(scaled("1a 7f ff fe 00", {0xFFFFFFFF, 0, 1024.0f, true}), -0.5));
  CHECK(scaled("19 12 34", {0xFF, 0, 1.0f, false}) == 0x34);
  // Not available, and text.
  CHECK(std::isnan(scaled("1a ff ff ff ff", {0xFFFFFFFF, 0, 1024.0f, true})));
  CHECK(std::isnan(scaled("61 41", {})));
}

void test_software_version() {
  // The simulator sent 66560 (CBOR 1a 00 01 04 00); Wilo-Assistant 4.16.48 showed "06.65.60".
  CHECK(format_software_version(66560) == "06.65.60");
  CHECK(format_software_version(10400) == "01.04.00");
  CHECK(format_software_version(103) == "01.03");
  CHECK(format_software_version(0) == "00");
}

void test_to_hex() {
  CHECK(to_hex(hex("1f 03 0a")) == "1f 03 0a");
  CHECK(to_hex(Bytes{}).empty());
}

}  // namespace

int main() {
  const TestCase tests[] = {
      {"advertisement", test_advertisement},
      {"encode_frame", test_encode_frame},
      {"handshake_matches_forum", test_handshake_matches_forum},
      {"pin", test_pin},
      {"auth_state", test_auth_state},
      {"read_request_layout", test_read_request_layout},
      {"multi_read_request_matches_app", test_multi_read_request_matches_app},
      {"multi_read_answer", test_multi_read_answer},
      {"write_request_layout", test_write_request_layout},
      {"indexed_request_layout", test_indexed_request_layout},
      {"cbor_arrays_and_maps", test_cbor_arrays_and_maps},
      {"unscale_and_on_off", test_unscale_and_on_off},
      {"read_request_matches_uart_capture_prefix", test_read_request_matches_uart_capture_prefix},
      {"assembler_whole_frame", test_assembler_whole_frame},
      {"assembler_split_and_joined", test_assembler_split_and_joined},
      {"assembler_resynchronises", test_assembler_resynchronises},
      {"assembler_waits_for_rest", test_assembler_waits_for_rest},
      {"assembler_joins_segments", test_assembler_joins_segments},
      {"cbor_unsigned", test_cbor_unsigned},
      {"cbor_other_scalars", test_cbor_other_scalars},
      {"cbor_text_from_uart_capture", test_cbor_text_from_uart_capture},
      {"cbor_containers_from_uart_capture", test_cbor_containers_from_uart_capture},
      {"cbor_rejects_malformed", test_cbor_rejects_malformed},
      {"parse_ble_response_forum_layout", test_parse_ble_response_forum_layout},
      {"parse_uart_response_capture", test_parse_uart_response_capture},
      {"parse_rejects_other_messages", test_parse_rejects_other_messages},
      {"parse_error_and_empty_responses", test_parse_error_and_empty_responses},
      {"parse_walks_options", test_parse_walks_options},
      {"scaling_matches_capture", test_scaling_matches_capture},
      {"software_version", test_software_version},
      {"to_hex", test_to_hex},
  };
  return run_tests(tests);
}
