// Host unit tests for the Wilo BLE session state machine.

#include "test_util.h"
#include "wilo_session.h"

#include <string>
#include <vector>

using namespace esphome::wilo_ble;
using namespace esphome::wilo_ble::protocol;
using namespace wilo_test;

namespace {

// A session wired to a fake transport that records everything sent.
struct Harness {
  Session session;
  std::vector<Bytes> sent;
  std::vector<SessionState> states;
  std::vector<std::pair<Key, Value>> values;
  std::vector<std::string> failures;
  std::vector<std::pair<Key, uint32_t>> written;
  std::vector<std::pair<Key, uint8_t>> write_failures;
  std::vector<std::pair<Key, uint8_t>> errors;
  bool send_ok{true};
  uint32_t now{1000};

  explicit Harness(SessionConfig config = {}) {
    this->session.set_config(config);
    this->session.set_send([this](const Bytes &frame) {
      this->sent.push_back(frame);
      return this->send_ok;
    });
    this->session.on_state = [this](SessionState s) { this->states.push_back(s); };
    this->session.on_value = [this](Key pid, const Value &v) { this->values.emplace_back(pid, v); };
    this->session.on_failure = [this](const std::string &r) { this->failures.push_back(r); };
    this->session.on_written = [this](Key pid, uint32_t v) { this->written.emplace_back(pid, v); };
    this->session.on_write_failed = [this](Key pid, uint8_t c) { this->write_failures.emplace_back(pid, c); };
    this->session.on_error = [this](Key pid, uint8_t c) { this->errors.emplace_back(pid, c); };
  }

  void receive(const Bytes &bytes) { this->session.on_data(bytes.data(), bytes.size(), this->now); }
  void advance(uint32_t ms) {
    this->now += ms;
    this->session.tick(this->now);
  }

  // Pump replies observed in the forum capture.
  void complete_handshake() {
    this->session.on_connected(this->now);
    this->receive(hex("01 03 03 00 02 b4 00"));
    this->receive(hex("01 03 03 00 04 00 00"));
    this->receive(hex("01 03 02 00 06 13"));
    this->receive(hex("05 03 02 00 02 05"));
  }

  void authenticate(uint16_t pin = 1234) {
    this->complete_handshake();
    this->session.submit_pin(pin, this->now);
    this->receive(hex("05 03 01 00 04"));
  }

  // An answer without value, e.g. 2.04 to a write or 4.04.
  static Bytes answer(uint8_t code, uint16_t seq, uint16_t pid) {
    Bytes payload = concat({Bytes{0x62, code}, Bytes{static_cast<uint8_t>(seq >> 8), static_cast<uint8_t>(seq & 0xFF)},
                            Bytes{static_cast<uint8_t>(pid >> 8), static_cast<uint8_t>(pid & 0xFF)}});
    return encode_frame(CHANNEL_DATA, payload);
  }

  // A multi-read answer: 2.04 with a CBOR map.
  static Bytes multi_answer(uint16_t seq, const Bytes &cbor) {
    Bytes payload = concat({hex("62 44"), Bytes{static_cast<uint8_t>(seq >> 8), static_cast<uint8_t>(seq & 0xFF)},
                            hex("f0 00 c1 3c e1 06 e7 00 21 13 ff"), cbor});
    return encode_frame(CHANNEL_DATA, payload);
  }

  // A read response in the documented BLE layout.
  static Bytes response(uint16_t seq, uint16_t pid, const Bytes &cbor) {
    Bytes payload = concat({hex("62 45"), Bytes{static_cast<uint8_t>(seq >> 8), static_cast<uint8_t>(seq & 0xFF)},
                            Bytes{static_cast<uint8_t>(pid >> 8), static_cast<uint8_t>(pid & 0xFF)},
                            hex("c1 3c e1 06 e7 00 21 13 ff"), cbor});
    return encode_frame(CHANNEL_DATA, payload);
  }
};

void test_multi_read_batches_and_reads_missing_ids_singly() {
  Harness h;
  h.authenticate();
  const Key speed = make_key(0x0079, 27);
  h.session.request_many({0x08FD, 0x03A2, speed, 0x0C8B, 0x08FD});
  h.advance(10);
  // Parameters with an index cannot go in a multi-read; they are read on their own.
  CHECK_BYTES(h.sent.back(), encode_read_request(1, speed));
  h.receive(encode_frame(CHANNEL_DATA, hex("63 45 00 01 00 79 1b c1 3c ff 19 0b b8")));
  CHECK_BYTES(h.sent.back(), encode_multi_read_request(2, {0x08FD, 0x03A2, 0x0C8B}));
  // Asking again for a parameter in the running multi-read adds nothing.
  h.session.request(0x03A2);
  CHECK(h.session.queued() == 0);
  // The answer leaves out 0c8b: values in the order asked, then a single read of 0c8b.
  h.receive(Harness::multi_answer(2, hex("a2 19 03 a2 19 47 00 19 08 fd 19 08 cb")));
  CHECK(h.values.size() == 3);
  CHECK(h.values[1].first == 0x08FD && h.values[1].second.u == 0x08CB);
  CHECK(h.values[2].first == 0x03A2 && h.values[2].second.u == 0x4700);
  CHECK_BYTES(h.sent.back(), encode_read_request(3, 0x0C8B));
  h.receive(Harness::answer(0x84, 3, 0x0C8B));
  CHECK(h.errors.size() == 1 && h.errors[0].first == 0x0C8B);
  CHECK(h.session.batch_size() == MAX_MULTI_READ);
}

void test_multi_read_splits_long_lists() {
  Harness h;
  h.authenticate();
  std::vector<Key> keys;
  for (uint16_t pid = 0x0A00; pid < 0x0A00 + 30; pid++)
    keys.push_back(pid);
  h.session.request_many(keys);
  CHECK(h.session.queued() == 2);
  h.advance(10);
  std::vector<uint16_t> first(30);
  for (size_t k = 0; k < 30; k++)
    first[k] = static_cast<uint16_t>(0x0A00 + k);
  CHECK_BYTES(h.sent.back(), encode_multi_read_request(1, std::vector<uint16_t>(first.begin(), first.begin() + 23)));
  h.receive(Harness::multi_answer(1, hex("a0")));  // all left out: 23 single reads come first
  CHECK(h.session.queued() == 23);
}

void test_refused_multi_read_falls_back_to_single_reads() {
  Harness h;
  h.authenticate();
  h.session.request_many({0x08FD, 0x03A2});
  h.advance(10);
  h.receive(Harness::answer(0x85, 1, PID_MULTI_READ));  // 4.05: no multi-read on this module
  CHECK(h.session.batch_size() == 0);
  CHECK(h.errors.empty());
  CHECK_BYTES(h.sent.back(), encode_read_request(2, 0x08FD));
  h.receive(Harness::response(2, 0x08FD, hex("19 08 cb")));
  CHECK_BYTES(h.sent.back(), encode_read_request(3, 0x03A2));
  h.receive(Harness::response(3, 0x03A2, hex("19 47 00")));
  CHECK(h.values.size() == 2);
  // From now on, single reads only, also after reconnecting.
  h.session.on_disconnected();
  h.authenticate();
  h.session.request_many({0x08FD, 0x03A2});
  CHECK(h.session.queued() == 2);
}

void test_unanswered_multi_read_halves_the_batch() {
  Harness h;
  h.authenticate();
  std::vector<Key> keys;
  for (uint16_t pid = 0x0A00; pid < 0x0A00 + 23; pid++)
    keys.push_back(pid);
  h.session.request_many(keys);
  h.advance(10);
  auto count = [&h]() { return static_cast<size_t>(h.sent.back()[TRANSPORT_HEADER_LEN + 20] & 0x1F); };
  // Times out, then answers the single read that checks the link.
  auto lose = [&h]() {
    h.advance(h.session.config().request_timeout_ms);
    const Bytes &probe = h.sent.back();
    uint16_t seq = static_cast<uint16_t>((probe[TRANSPORT_HEADER_LEN + 2] << 8) | probe[TRANSPORT_HEADER_LEN + 3]);
    CHECK_BYTES(probe, encode_read_request(seq, 0x0A00));
    h.receive(Harness::response(seq, 0x0A00, hex("01")));
  };
  const size_t sizes[] = {23, 12, 6, 3, 2};
  for (size_t size : sizes) {
    // Asked twice before the size is given up on.
    CHECK(h.session.batch_size() == size && count() == size);
    lose();
    CHECK(h.session.batch_size() == size && count() == size);
    lose();
    CHECK(h.failures.empty() && h.session.state() == SessionState::READY);
  }
  // Still no answer with two IDs, although single reads work: single reads only.
  CHECK(h.session.batch_size() == 0);
  for (uint8_t k = 0; k < h.session.config().max_request_timeouts; k++)
    h.advance(h.session.config().request_timeout_ms);
  CHECK(h.session.state() == SessionState::FAILED);
}

void test_silence_does_not_shrink_the_batch() {
  Harness h;
  std::vector<Key> keys;
  for (uint16_t pid = 0x0A00; pid < 0x0A00 + 23; pid++)
    keys.push_back(pid);
  // The link dies: the session ends, and the next connection starts with the same size.
  for (int connection = 0; connection < 2; connection++) {
    h.authenticate();
    h.session.request_many(keys);
    h.advance(1);
    CHECK((h.sent.back()[TRANSPORT_HEADER_LEN + 20] & 0x1F) == 23);
    for (uint8_t k = 0; k < h.session.config().max_request_timeouts; k++)
      h.advance(h.session.config().request_timeout_ms);
    CHECK(h.session.state() == SessionState::FAILED);
    CHECK(h.session.batch_size() == 23 && h.session.batch_bad() == MAX_MULTI_READ + 1);
    h.session.on_disconnected();
  }
  // One lost answer: the values still arrive, and the limit found stays 23.
  h.authenticate();
  h.values.clear();
  h.session.request_many(keys);
  h.advance(1);
  h.advance(h.session.config().request_timeout_ms);
  h.session.request_many(keys);  // the next poll adds nothing while the list waits
  CHECK(h.session.queued() == 0);
  auto seq = [&h]() {
    return static_cast<uint16_t>((h.sent.back()[TRANSPORT_HEADER_LEN + 2] << 8) | h.sent.back()[TRANSPORT_HEADER_LEN + 3]);
  };
  h.session.write(0x0669, 1);  // a write may come in between
  h.receive(Harness::response(seq(), 0x0A00, hex("01")));
  CHECK_BYTES(h.sent.back(), encode_write_request(seq(), 0x0669, 1));
  h.receive(Harness::answer(0x44, seq(), 0x0669));
  h.receive(Harness::response(seq(), 0x0669, hex("01")));
  Bytes cbor = hex("b7");
  for (Key key : keys)
    cbor = concat({cbor, Bytes{0x19, static_cast<uint8_t>(key_pid(key) >> 8), static_cast<uint8_t>(key_pid(key)), 0x02}});
  h.receive(Harness::multi_answer(seq(), cbor));
  CHECK(h.session.batch_size() == 23 && h.session.batch_learned());
  CHECK(h.values.back().first == 0x0A16 && h.session.queued() == 0);
}

void test_requests_wait_for_module_credits() {
  Harness h;
  h.authenticate();
  size_t before = h.sent.size();
  h.session.on_module_credits(0, h.now);
  h.advance(60000);  // nothing to send: no reason to give up
  CHECK(h.session.state() == SessionState::READY);
  h.session.request(0x08FD);
  h.advance(10);
  CHECK(h.sent.size() == before);
  h.session.on_module_credits(24, h.now);
  CHECK(h.sent.size() == before + 1);
  h.receive(Harness::response(1, 0x08FD, hex("01")));
  // It never recovers: the session ends instead of standing still.
  h.session.on_module_credits(0, h.now);
  h.session.request(0x08FD);
  h.advance(1);
  h.advance(h.session.config().request_timeout_ms * h.session.config().max_request_timeouts);
  CHECK(h.failures.size() == 1 && h.failures[0] == "Module takes no requests");
  // The next connection does not start blocked.
  h.session.on_disconnected();
  h.authenticate();
  before = h.sent.size();
  h.session.request(0x08FD);
  h.advance(1);
  CHECK(h.sent.size() == before + 1);
}

// Answers every multi-read with up to `limit` IDs and ignores longer ones, like a module with a
// small buffer would. Returns the sizes that were sent.
std::vector<size_t> run_against_limit(Harness &h, size_t limit, int polls) {
  std::vector<size_t> sizes;
  std::vector<Key> keys;
  for (uint16_t pid = 0x0A00; pid < 0x0A00 + 40; pid++)
    keys.push_back(pid);
  for (int poll = 0; poll < polls; poll++) {
    h.session.request_many(keys);
    for (int guard = 0; guard < 200 && (h.session.queued() > 0 || h.session.request_in_flight()); guard++) {
      h.advance(1);
      if (!h.session.request_in_flight())
        continue;
      const Bytes &last = h.sent.back();
      if (last[TRANSPORT_HEADER_LEN + 4] != 0xF0) {  // a single read
        Bytes payload(last.begin() + TRANSPORT_HEADER_LEN, last.end());
        uint16_t seq = static_cast<uint16_t>((payload[2] << 8) | payload[3]);
        h.receive(Harness::response(seq, static_cast<uint16_t>((payload[4] << 8) | payload[5]), hex("01")));
        continue;
      }
      size_t count = last[TRANSPORT_HEADER_LEN + 20] & 0x1F;
      sizes.push_back(count);
      uint16_t seq = static_cast<uint16_t>((last[TRANSPORT_HEADER_LEN + 2] << 8) | last[TRANSPORT_HEADER_LEN + 3]);
      if (count > limit) {
        h.advance(h.session.config().request_timeout_ms);
      } else {
        h.receive(Harness::multi_answer(seq, hex("a0")));  // nothing known: single reads follow
      }
    }
  }
  return sizes;
}

void test_batch_size_search_finds_the_limit() {
  Harness h;
  h.authenticate();
  std::vector<std::pair<uint8_t, uint8_t>> learned;
  h.session.on_batch_learned = [&](uint8_t good, uint8_t bad) { learned.emplace_back(good, bad); };
  auto sizes = run_against_limit(h, 19, 6);
  // Down by halving the gap after two failures, back up after successes: 23, 12, 17, 20, 18, 19.
  CHECK(h.session.batch_learned());
  CHECK(h.session.batch_size() == 19);
  CHECK(h.session.batch_good() == 19 && h.session.batch_bad() == 20);
  CHECK(learned.size() == 1 && learned[0].first == 19 && learned[0].second == 20);
  CHECK(sizes.size() >= 6 && sizes[0] == 23 && sizes[1] == 23 && sizes[2] == 12);
  CHECK(h.failures.empty());
}

void test_batch_limits_are_restored_and_relearned() {
  Harness h;
  h.session.set_batch_limits(0, 10);  // invalid: ignored
  h.session.set_batch_limits(5, 5);
  h.session.set_batch_limits(5, 30);
  CHECK(h.session.batch_size() == MAX_MULTI_READ && !h.session.batch_learned());
  // Restored limits: the size that failed is tried once; failing again changes nothing.
  h.session.set_batch_limits(9, 10);
  CHECK(h.session.batch_size() == 10);
  h.authenticate();
  std::vector<std::pair<uint8_t, uint8_t>> learned;
  h.session.on_batch_learned = [&](uint8_t good, uint8_t bad) { learned.emplace_back(good, bad); };
  auto first = run_against_limit(h, 9, 1);
  CHECK(first.size() >= 3 && first[0] == 10 && first[1] == 10 && first[2] == 9);
  CHECK(h.session.batch_size() == 9 && h.session.batch_learned() && learned.empty());
  // A larger limit now: the recheck succeeds and the search continues upwards.
  Harness up;
  up.session.set_batch_limits(9, 10);
  up.authenticate();
  run_against_limit(up, 15, 8);
  CHECK(up.session.batch_size() == 15 && up.session.batch_bad() == 16);
  // The pump now takes only 6 (say, after a firmware update): the search runs again below 9.
  run_against_limit(h, 6, 6);
  CHECK(h.session.batch_size() == 6);
  CHECK(!learned.empty() && learned.back().first == 6 && learned.back().second == 7);
  // Refused outright: single reads, and that is reported as learned too.
  Harness r;
  r.authenticate();
  r.session.on_batch_learned = [&](uint8_t good, uint8_t bad) { learned.emplace_back(good, bad); };
  r.session.request_many({0x08FD, 0x03A2});
  r.advance(1);
  r.receive(Harness::answer(0x84, 1, PID_MULTI_READ));
  CHECK(r.session.batch_size() == 0 && learned.back().first == 1 && learned.back().second == 2);
}

void test_short_poll_is_filled_up_while_searching() {
  std::vector<Key> live, rest;
  for (uint16_t pid = 0x0A00; pid < 0x0A00 + 10; pid++)
    live.push_back(pid);
  for (uint16_t pid = 0x0B00; pid < 0x0B00 + 20; pid++)
    rest.push_back(pid);
  auto count = [](const Harness &h) { return h.sent.back()[TRANSPORT_HEADER_LEN + 20] & 0x1F; };

  Harness h;
  h.session.set_batch_limits(21, 24);  // the search stopped here for a night: 22 was never tried
  h.authenticate();
  CHECK(h.session.batch_size() == 22);
  h.session.request_many(live, rest);
  h.advance(1);
  CHECK(count(h) == 22 && h.session.queued() == 0);
  // Finished searching: only what is due is read.
  Harness done;
  done.session.set_batch_limits(23, 24);
  done.authenticate();
  done.session.request_many(live, rest);
  done.advance(1);
  CHECK(count(done) == 10);
  // Too few parameters to reach the size: nothing extra is read.
  Harness few;
  few.authenticate();
  few.session.request_many(live, {0x0B00, 0x0B01, make_key(0x0079, 27)});
  few.advance(1);
  CHECK(count(few) == 10 && few.session.queued() == 0);
}

void test_write_stays_ahead_of_retried_reads() {
  Harness h;
  h.authenticate();
  h.session.request_many({0x08FD, 0x03A2, 0x0C8B});
  h.advance(10);
  h.session.write(0x0669, 1);
  h.receive(Harness::multi_answer(1, hex("a1 19 08 fd 01")));
  CHECK_BYTES(h.sent.back(), encode_write_request(2, 0x0669, 1));
}

void test_handshake_sends_all_steps_at_once() {
  Harness h;
  h.session.on_connected(h.now);
  CHECK(h.session.state() == SessionState::HANDSHAKE);
  CHECK(h.sent.size() == HANDSHAKE_STEPS);
  CHECK_BYTES(h.sent[0], hex("01 03 01 00 01"));
  CHECK_BYTES(h.sent[1], hex("01 03 01 00 03"));
  CHECK_BYTES(h.sent[2], hex("01 03 01 00 05"));
  CHECK_BYTES(h.sent[3], hex("05 03 01 00 01"));
  // Session answers and unknown authentication states do not finish the handshake.
  h.receive(hex("01 03 03 00 02 b4 00"));
  h.receive(hex("05 03 01 00 03"));
  CHECK(h.session.state() == SessionState::HANDSHAKE);
  h.receive(hex("05 03 02 00 02 05"));
  CHECK(h.session.state() == SessionState::WAITING_FOR_PIN);
  // Late session answers change nothing.
  h.receive(hex("01 03 02 00 06 13"));
  CHECK(h.session.state() == SessionState::WAITING_FOR_PIN && h.sent.size() == HANDSHAKE_STEPS);
}

void test_pin_flow() {
  Harness h;
  h.complete_handshake();
  CHECK(!h.session.submit_pin(10000, h.now));  // out of range, nothing sent
  CHECK(h.sent.size() == 4);
  CHECK(h.session.submit_pin(1234, h.now));
  CHECK(h.session.state() == SessionState::AUTHENTICATING);
  CHECK_BYTES(h.sent.back(), hex("05 03 03 00 03 d2 04"));
  CHECK(!h.session.submit_pin(1234, h.now));  // no second PIN while one is being checked
  h.receive(hex("05 03 01 00 04"));
  CHECK(h.session.state() == SessionState::READY);
  CHECK(h.failures.empty());
}

void test_pin_only_accepted_while_waiting() {
  Harness h;
  CHECK(!h.session.submit_pin(1234, h.now));  // not connected
  h.session.on_connected(h.now);
  CHECK(!h.session.submit_pin(1234, h.now));  // handshake not finished
  CHECK(h.sent.size() == HANDSHAKE_STEPS);
}

void test_reads_one_at_a_time() {
  Harness h;
  h.authenticate();
  size_t before = h.sent.size();
  h.session.request(0x08FD);
  h.session.request(0x03A2);
  h.session.request(0x08FD);  // duplicate of a queued read
  h.advance(10);
  CHECK(h.sent.size() == before + 1);
  CHECK_BYTES(h.sent.back(), encode_read_request(1, 0x08FD));
  CHECK(h.session.request_in_flight());

  h.advance(10);  // still waiting for the answer: nothing new is sent
  CHECK(h.sent.size() == before + 1);
  h.session.request(0x08FD);  // duplicate of the running read
  CHECK(h.session.queued() == 1);

  h.receive(Harness::response(1, 0x08FD, hex("19 08 cb")));
  CHECK(h.values.size() == 1);
  CHECK(h.values[0].first == 0x08FD && h.values[0].second.u == 2251);
  // The next read goes out as soon as the previous one is answered.
  CHECK(h.sent.size() == before + 2);
  CHECK_BYTES(h.sent.back(), encode_read_request(2, 0x03A2));

  h.receive(Harness::response(2, 0x03A2, hex("19 5b 20")));
  CHECK(h.values.size() == 2 && h.values[1].second.u == 0x5B20);
  CHECK(!h.session.request_in_flight());
}

void test_write_goes_first_and_is_read_back() {
  Harness h;
  CHECK(!h.session.write(0x025A, 1));  // not connected yet
  h.authenticate();
  h.session.request(0x08FD);
  h.session.request(0x03A2);
  h.advance(10);  // 08FD is now running
  CHECK(h.session.write(0x025A, 1));
  CHECK(h.session.write(0x0191, 1));
  CHECK(h.session.write(0x025A, 0));  // replaces the queued write
  CHECK(h.session.write_pending(0x025A));
  CHECK(h.session.queued() == 3);

  h.receive(Harness::response(1, 0x08FD, hex("19 08 cb")));
  CHECK_BYTES(h.sent.back(), encode_write_request(2, 0x025A, 0));
  h.receive(Harness::answer(COAP_CHANGED, 2, 0x025A));
  CHECK(h.written.size() == 1 && h.written[0].first == 0x025A && h.written[0].second == 0);
  CHECK(!h.session.write_pending(0x025A));
  // The confirmed write is read back before anything else.
  CHECK_BYTES(h.sent.back(), encode_read_request(3, 0x025A));
  h.receive(Harness::response(3, 0x025A, hex("00")));
  CHECK_BYTES(h.sent.back(), encode_write_request(4, 0x0191, 1));
  h.receive(Harness::answer(COAP_CHANGED, 4, 0x0191));
  CHECK_BYTES(h.sent.back(), encode_read_request(5, 0x0191));
  h.receive(Harness::response(5, 0x0191, hex("01")));
  CHECK_BYTES(h.sent.back(), encode_read_request(6, 0x03A2));
  CHECK(h.errors.empty() && h.write_failures.empty());

  // A trigger is not read back.
  CHECK(h.session.write(0x0A22, 0, false));
  h.receive(Harness::response(6, 0x03A2, hex("19 5b 20")));
  CHECK_BYTES(h.sent.back(), encode_write_request(7, 0x0A22, 0));
  h.receive(Harness::answer(COAP_CHANGED, 7, 0x0A22));
  CHECK(h.written.size() == 3);
  CHECK(!h.session.request_in_flight() && h.session.queued() == 0);
}

void test_indexed_write_matches_indexed_answer() {
  // The speed step of constant speed: the setpoint under index 27 (static analysis).
  Harness h;
  h.authenticate();
  const Key speed = make_key(0x0079, 27);
  CHECK(h.session.write(speed, 3000));
  h.advance(10);
  CHECK_BYTES(h.sent.back(), encode_write_request(1, speed, 3000));
  // An answer for the setpoint without index belongs to another request and is ignored.
  h.receive(Harness::answer(COAP_CHANGED, 1, 0x0079));
  CHECK(h.written.empty() && h.session.request_in_flight());
  h.receive(encode_frame(CHANNEL_DATA, hex("63 44 00 01 00 79 1b")));
  CHECK(h.written.size() == 1 && h.written[0].first == speed && h.written[0].second == 3000);
  CHECK_BYTES(h.sent.back(), encode_read_request(2, speed));
  h.receive(encode_frame(CHANNEL_DATA, hex("63 45 00 02 00 79 1b c1 3c ff 19 0b b8")));
  CHECK(h.values.size() == 1 && h.values[0].first == speed && h.values[0].second.u == 3000);
}

void test_refused_or_lost_write_is_reported() {
  Harness h;
  h.authenticate();
  h.session.write(0x0669, 1);
  h.advance(10);
  h.receive(Harness::answer(0x85, 1, 0x0669));  // 4.05
  CHECK(h.write_failures.size() == 1 && h.write_failures[0].second == 0x85);
  CHECK(h.errors.empty() && h.written.empty());
  CHECK(!h.session.request_in_flight());  // not read back, not repeated

  h.session.write(0x0669, 0);
  h.advance(10);
  h.advance(h.session.config().request_timeout_ms);
  CHECK(h.write_failures.size() == 2 && h.write_failures[1].second == 0);
  CHECK(h.session.queued() == 0);
}

void test_refused_read_does_not_stall() {
  Harness h;
  h.authenticate();
  std::vector<std::pair<Key, uint8_t>> errors;
  h.session.on_error = [&](uint16_t pid, uint8_t code) { errors.emplace_back(pid, code); };
  // More refusals than allowed timeouts: they are answers, so the session stays up.
  for (uint16_t k = 1; k <= 5; k++) {
    h.session.request(0x09EE);
    h.advance(1);
    h.receive(encode_frame(CHANNEL_DATA, {0x62, 0x84, 0x00, static_cast<uint8_t>(k), 0x09, 0xEE}));
    CHECK(!h.session.request_in_flight());
  }
  CHECK(errors.size() == 5 && errors[0].first == 0x09EE && errors[0].second == 0x84);
  CHECK(h.values.empty() && h.session.state() == SessionState::READY);
}

void test_separate_response() {
  Harness h;
  h.authenticate();
  h.session.request(0x08FD);
  h.advance(1);
  h.receive(hex("1f 03 04 00 60 00 00 01"));  // empty acknowledgement: keep waiting
  CHECK(h.session.request_in_flight());
  // The answer then has its own message ID and the same token.
  h.receive(hex("1f 03 0b 00 52 45 77 01 08 fd c1 3c ff 18 2a"));
  CHECK(h.values.size() == 1 && h.values[0].second.u == 42);
}

void test_stale_or_foreign_responses_are_ignored() {
  Harness h;
  h.authenticate();
  h.session.request(0x08FD);
  h.advance(1);
  h.receive(Harness::response(7, 0x08FD, hex("19 08 cb")));  // wrong counter
  CHECK(h.values.empty() && h.session.request_in_flight());
  h.receive(hex("01 03 01 00 07"));  // session channel chatter
  CHECK(h.values.empty());
  h.receive(Harness::response(1, 0x08FD, hex("19 08 cb")));
  CHECK(h.values.size() == 1);
}

void test_request_timeouts() {
  SessionConfig config;
  config.request_timeout_ms = 1000;
  config.max_request_timeouts = 3;
  Harness h(config);
  h.authenticate();
  h.session.request(0x0001);
  h.session.request(0x0002);
  h.advance(1);
  size_t before = h.sent.size();
  // One timeout moves on to the next read instead of stalling.
  h.advance(1000);
  CHECK(h.sent.size() == before + 1);
  CHECK(h.session.state() == SessionState::READY);
  // An answer resets the timeout counter.
  h.receive(Harness::response(2, 0x0002, hex("01")));
  CHECK(h.values.size() == 1);
  // Three consecutive timeouts end the session.
  for (int k = 0; k < 3; k++) {
    h.session.request(0x0003);
    h.advance(1);
    h.advance(1000);
  }
  CHECK(h.session.state() == SessionState::FAILED);
  CHECK(h.failures.size() == 1 && h.failures[0] == "Pump stopped answering");
}

void test_handshake_timeout() {
  SessionConfig config;
  config.handshake_timeout_ms = 500;
  Harness h(config);
  h.session.on_connected(h.now);
  h.advance(499);
  CHECK(h.session.state() == SessionState::HANDSHAKE);
  h.advance(1);
  CHECK(h.session.state() == SessionState::FAILED);
  CHECK(h.session.failure_reason() == "No answer to handshake");
  CHECK(!h.session.heard());
  CHECK(h.session.failure_kind() == FailureKind::LINK);
}

void test_pin_timeout_and_no_retry() {
  SessionConfig config;
  config.pin_timeout_ms = 60000;
  Harness h(config);
  h.complete_handshake();
  h.advance(59999);
  CHECK(h.session.state() == SessionState::WAITING_FOR_PIN);
  h.advance(1);
  CHECK(h.session.state() == SessionState::FAILED);
  CHECK(h.session.failure_reason() == "PIN not entered in time");
  CHECK(!h.session.submit_pin(1234, h.now));  // a failed session never sends a PIN
}

void test_pin_not_acknowledged() {
  SessionConfig config;
  config.handshake_timeout_ms = 500;
  Harness h(config);
  h.complete_handshake();
  h.session.submit_pin(1111, h.now);
  size_t before = h.sent.size();
  h.advance(500);
  CHECK(h.session.state() == SessionState::FAILED);
  CHECK(h.session.failure_reason() == "PIN not accepted");
  CHECK(h.session.failure_kind() == FailureKind::PIN && !h.session.pin_refused());
  CHECK(h.sent.size() == before);  // the PIN is not retried
}

void test_refused_pin_is_not_retried() {
  Harness h;
  h.complete_handshake();
  h.session.submit_pin(1111, h.now);
  size_t before = h.sent.size();
  h.receive(hex("05 03 01 00 05"));
  CHECK(h.session.state() == SessionState::FAILED);
  CHECK(h.session.failure_reason() == "Wrong PIN");
  CHECK(h.session.failure_kind() == FailureKind::PIN && h.session.pin_refused());
  CHECK(!h.session.submit_pin(1111, h.now));
  CHECK(h.sent.size() == before);
  // A new connection starts clean.
  h.session.on_disconnected();
  h.session.on_connected(h.now);
  CHECK(h.session.failure_kind() == FailureKind::NONE && !h.session.pin_refused());
}

void test_blocked_pump_stops_before_a_pin_is_sent() {
  Harness h;
  h.session.on_connected(h.now);
  h.receive(hex("01 03 03 00 02 b4 00"));
  h.receive(hex("01 03 03 00 04 00 00"));
  h.receive(hex("01 03 02 00 06 13"));
  h.receive(hex("05 03 01 00 06"));
  CHECK(h.session.state() == SessionState::FAILED && h.session.pin_refused());
  CHECK(h.sent.size() == HANDSHAKE_STEPS);
}

void test_accepted_without_pin() {
  Harness h;
  h.session.on_connected(h.now);
  h.receive(hex("01 03 03 00 02 b4 00"));
  h.receive(hex("01 03 03 00 04 00 00"));
  h.receive(hex("01 03 02 00 06 13"));
  h.receive(hex("05 03 01 00 04"));
  CHECK(h.session.state() == SessionState::READY);
  CHECK(h.sent.size() == HANDSHAKE_STEPS);
}

void test_deadline_survives_millis_wraparound() {
  SessionConfig config;
  config.handshake_timeout_ms = 1000;
  Harness h(config);
  h.now = 0xFFFFFF00u;
  h.session.on_connected(h.now);
  h.advance(0x80);  // the deadline has wrapped past zero, the clock has not yet
  CHECK(h.session.state() == SessionState::HANDSHAKE);
  h.advance(1000);
  CHECK(h.session.state() == SessionState::FAILED);
}

void test_send_failure_fails_session() {
  Harness h;
  h.send_ok = false;
  h.session.on_connected(h.now);
  CHECK(h.session.state() == SessionState::FAILED);
  CHECK(h.session.failure_reason() == "Could not send handshake");
}

void test_disconnect_clears_work() {
  Harness h;
  h.authenticate();
  h.session.request(0x08FD);
  h.session.request(0x03A2);
  h.advance(1);
  h.session.on_disconnected();
  CHECK(h.session.state() == SessionState::DISCONNECTED);
  CHECK(h.session.queued() == 0 && !h.session.request_in_flight());
  // A late answer after the disconnect is ignored.
  h.receive(Harness::response(1, 0x08FD, hex("19 08 cb")));
  CHECK(h.values.empty());
  // Reconnecting starts over with a handshake and needs a new PIN.
  h.session.on_connected(h.now);
  CHECK(h.session.state() == SessionState::HANDSHAKE);
}

void test_state_events() {
  Harness h;
  h.authenticate();
  std::vector<SessionState> expected = {SessionState::HANDSHAKE, SessionState::WAITING_FOR_PIN,
                                        SessionState::AUTHENTICATING, SessionState::READY};
  CHECK(h.states == expected);
  CHECK(std::string(session_state_to_string(SessionState::WAITING_FOR_PIN)) == "PIN needed");
}

void test_trace_reports_both_directions() {
  Harness h;
  std::vector<std::pair<bool, uint8_t>> trace;
  h.session.on_trace = [&](bool tx, uint8_t channel, const Bytes &) { trace.emplace_back(tx, channel); };
  h.session.on_connected(h.now);
  h.receive(hex("01 03 03 00 02 b4 00"));
  CHECK(trace.size() == HANDSHAKE_STEPS + 1);
  CHECK(trace[0].first && trace[0].second == CHANNEL_SESSION);
  CHECK(trace[3].first && trace[3].second == CHANNEL_AUTH);
  CHECK(!trace[4].first && trace[4].second == CHANNEL_SESSION);
}

}  // namespace

int main() {
  const TestCase tests[] = {
      {"handshake_sends_all_steps_at_once", test_handshake_sends_all_steps_at_once},
      {"pin_flow", test_pin_flow},
      {"pin_only_accepted_while_waiting", test_pin_only_accepted_while_waiting},
      {"reads_one_at_a_time", test_reads_one_at_a_time},
      {"multi_read_batches_and_reads_missing_ids_singly", test_multi_read_batches_and_reads_missing_ids_singly},
      {"multi_read_splits_long_lists", test_multi_read_splits_long_lists},
      {"refused_multi_read_falls_back_to_single_reads", test_refused_multi_read_falls_back_to_single_reads},
      {"unanswered_multi_read_halves_the_batch", test_unanswered_multi_read_halves_the_batch},
      {"requests_wait_for_module_credits", test_requests_wait_for_module_credits},
      {"silence_does_not_shrink_the_batch", test_silence_does_not_shrink_the_batch},
      {"write_stays_ahead_of_retried_reads", test_write_stays_ahead_of_retried_reads},
      {"short_poll_is_filled_up_while_searching", test_short_poll_is_filled_up_while_searching},
      {"batch_size_search_finds_the_limit", test_batch_size_search_finds_the_limit},
      {"batch_limits_are_restored_and_relearned", test_batch_limits_are_restored_and_relearned},
      {"write_goes_first_and_is_read_back", test_write_goes_first_and_is_read_back},
      {"indexed_write_matches_indexed_answer", test_indexed_write_matches_indexed_answer},
      {"refused_or_lost_write_is_reported", test_refused_or_lost_write_is_reported},
      {"refused_read_does_not_stall", test_refused_read_does_not_stall},
      {"separate_response", test_separate_response},
      {"stale_or_foreign_responses_are_ignored", test_stale_or_foreign_responses_are_ignored},
      {"request_timeouts", test_request_timeouts},
      {"handshake_timeout", test_handshake_timeout},
      {"pin_timeout_and_no_retry", test_pin_timeout_and_no_retry},
      {"pin_not_acknowledged", test_pin_not_acknowledged},
      {"refused_pin_is_not_retried", test_refused_pin_is_not_retried},
      {"blocked_pump_stops_before_a_pin_is_sent", test_blocked_pump_stops_before_a_pin_is_sent},
      {"accepted_without_pin", test_accepted_without_pin},
      {"deadline_survives_millis_wraparound", test_deadline_survives_millis_wraparound},
      {"send_failure_fails_session", test_send_failure_fails_session},
      {"disconnect_clears_work", test_disconnect_clears_work},
      {"state_events", test_state_events},
      {"trace_reports_both_directions", test_trace_reports_both_directions},
  };
  return run_tests(tests);
}
