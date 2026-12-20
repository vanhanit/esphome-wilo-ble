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
  std::vector<std::pair<uint16_t, Value>> values;
  std::vector<std::string> failures;
  bool send_ok{true};
  uint32_t now{1000};

  explicit Harness(SessionConfig config = {}) {
    this->session.set_config(config);
    this->session.set_send([this](const Bytes &frame) {
      this->sent.push_back(frame);
      return this->send_ok;
    });
    this->session.on_state = [this](SessionState s) { this->states.push_back(s); };
    this->session.on_value = [this](uint16_t pid, const Value &v) { this->values.emplace_back(pid, v); };
    this->session.on_failure = [this](const std::string &r) { this->failures.push_back(r); };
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

  // A read response in the documented BLE layout.
  static Bytes response(uint16_t seq, uint16_t pid, const Bytes &cbor) {
    Bytes payload = concat({hex("62 45"), Bytes{static_cast<uint8_t>(seq >> 8), static_cast<uint8_t>(seq & 0xFF)},
                            Bytes{static_cast<uint8_t>(pid >> 8), static_cast<uint8_t>(pid & 0xFF)},
                            hex("c1 3c e1 06 e7 00 21 13 ff"), cbor});
    return encode_frame(CHANNEL_DATA, payload);
  }
};

void test_handshake_sends_steps_in_order() {
  Harness h;
  h.session.on_connected(h.now);
  CHECK(h.session.state() == SessionState::HANDSHAKE);
  CHECK(h.sent.size() == 1);
  CHECK_BYTES(h.sent[0], hex("01 03 01 00 01"));

  // A frame on another channel does not advance the handshake.
  h.receive(hex("05 03 02 00 02 05"));
  CHECK(h.sent.size() == 1);

  h.receive(hex("01 03 03 00 02 b4 00"));
  CHECK_BYTES(h.sent.back(), hex("01 03 01 00 03"));
  h.receive(hex("01 03 03 00 04 00 00"));
  CHECK_BYTES(h.sent.back(), hex("01 03 01 00 05"));
  h.receive(hex("01 03 02 00 06 13"));
  CHECK_BYTES(h.sent.back(), hex("05 03 01 00 01"));
  h.receive(hex("05 03 02 00 02 05"));
  CHECK(h.sent.size() == 4);
  CHECK(h.session.state() == SessionState::WAITING_FOR_PIN);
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
  CHECK(h.sent.size() == 1);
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

void test_custom_node_id_is_used() {
  SessionConfig config;
  config.node_id = 0x11223344;
  Harness h(config);
  h.authenticate();
  h.session.request(0x09EE);
  h.advance(1);
  CHECK_BYTES(h.sent.back(), encode_read_request(1, 0x09EE, 0x11223344));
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
  CHECK(h.sent.size() == before);  // the PIN is not retried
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
  CHECK(trace.size() == 3);
  CHECK(trace[0].first && trace[0].second == CHANNEL_SESSION);
  CHECK(!trace[1].first && trace[1].second == CHANNEL_SESSION);
  CHECK(trace[2].first);
}

}  // namespace

int main() {
  const TestCase tests[] = {
      {"handshake_sends_steps_in_order", test_handshake_sends_steps_in_order},
      {"pin_flow", test_pin_flow},
      {"pin_only_accepted_while_waiting", test_pin_only_accepted_while_waiting},
      {"reads_one_at_a_time", test_reads_one_at_a_time},
      {"custom_node_id_is_used", test_custom_node_id_is_used},
      {"stale_or_foreign_responses_are_ignored", test_stale_or_foreign_responses_are_ignored},
      {"request_timeouts", test_request_timeouts},
      {"handshake_timeout", test_handshake_timeout},
      {"pin_timeout_and_no_retry", test_pin_timeout_and_no_retry},
      {"pin_not_acknowledged", test_pin_not_acknowledged},
      {"deadline_survives_millis_wraparound", test_deadline_survives_millis_wraparound},
      {"send_failure_fails_session", test_send_failure_fails_session},
      {"disconnect_clears_work", test_disconnect_clears_work},
      {"state_events", test_state_events},
      {"trace_reports_both_directions", test_trace_reports_both_directions},
  };
  return run_tests(tests);
}
