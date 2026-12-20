#pragma once

// Connection state machine for the Wilo Smart Connect module BT.
// Pure C++ (no ESPHome/ESP-IDF) so the session logic can be unit-tested on a host.
//
// Flow: connected -> handshake -> waiting for PIN -> authenticating -> ready.
// In "ready", queued parameter reads are sent strictly one at a time.
// The PIN is only ever the one entered by the user; it is never guessed or retried.

#include "wilo_protocol.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace esphome::wilo_ble {

enum class SessionState : uint8_t {
  DISCONNECTED,
  HANDSHAKE,
  WAITING_FOR_PIN,
  AUTHENTICATING,
  READY,
  FAILED,
};

const char *session_state_to_string(SessionState state);

struct SessionConfig {
  uint32_t node_id{protocol::DEFAULT_NODE_ID};
  uint32_t handshake_timeout_ms{5000};
  uint32_t pin_timeout_ms{300000};
  uint32_t request_timeout_ms{3000};
  /// Consecutive unanswered requests before the session is considered dead.
  uint8_t max_request_timeouts{3};
};

class Session {
 public:
  using SendFn = std::function<bool(const std::vector<uint8_t> &)>;

  Session() = default;
  void set_config(const SessionConfig &config) { this->config_ = config; }
  const SessionConfig &config() const { return this->config_; }
  void set_send(SendFn send) { this->send_ = std::move(send); }

  /// Called once notifications are enabled; starts the handshake.
  void on_connected(uint32_t now);
  void on_disconnected();
  /// Raw bytes from the notify characteristic.
  void on_data(const uint8_t *data, size_t len, uint32_t now);
  /// PIN read from the pump display. Accepted only while waiting for it.
  bool submit_pin(uint32_t pin, uint32_t now);
  /// Queue a read of a parameter. Duplicates of a queued or running read are ignored.
  void request(uint16_t pid);
  /// Drive timeouts and send the next queued request.
  void tick(uint32_t now);

  SessionState state() const { return this->state_; }
  const std::string &failure_reason() const { return this->failure_reason_; }
  size_t queued() const { return this->queue_.size(); }
  bool request_in_flight() const { return this->in_flight_; }

  // Events. All optional.
  std::function<void(SessionState)> on_state;
  std::function<void(uint16_t pid, const protocol::Value &value)> on_value;
  /// The session cannot continue; the owner should disconnect.
  std::function<void(const std::string &reason)> on_failure;
  /// Every frame sent (tx = true) or received, for debug logging.
  std::function<void(bool tx, uint8_t channel, const std::vector<uint8_t> &payload)> on_trace;

 protected:
  void set_state_(SessionState state);
  void fail_(const std::string &reason);
  bool transmit_(const std::vector<uint8_t> &frame);
  void send_handshake_step_(uint32_t now);
  void handle_frame_(const protocol::Frame &frame, uint32_t now);
  void send_next_request_(uint32_t now);
  static bool expired_(uint32_t now, uint32_t deadline) { return static_cast<int32_t>(now - deadline) >= 0; }

  SessionConfig config_;
  SendFn send_;
  protocol::FrameAssembler assembler_;
  SessionState state_{SessionState::DISCONNECTED};
  std::string failure_reason_;
  size_t handshake_step_{0};
  uint32_t deadline_{0};

  std::deque<uint16_t> queue_;
  bool in_flight_{false};
  uint16_t in_flight_pid_{0};
  uint16_t seq_{0};
  uint8_t consecutive_timeouts_{0};
};

}  // namespace esphome::wilo_ble
