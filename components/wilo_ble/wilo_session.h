#pragma once

// Connection state machine for the Wilo Smart Connect module BT.
// Pure C++ (no ESPHome/ESP-IDF) so the session logic can be unit-tested on a host.
//
// Flow: connected -> handshake -> waiting for PIN -> authenticating -> ready.
// If the module accepts the client without a PIN, the two middle steps are skipped.
// In "ready", queued reads and writes are sent strictly one at a time, writes first.
// Several reads can go in one multi-read; the session finds how many the pump takes.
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

enum class FailureKind : uint8_t {
  NONE,
  /// The module did not answer or the link broke; connecting again may help.
  LINK,
  /// The PIN is missing, unconfirmed, wrong or blocked.
  PIN,
};

struct SessionConfig {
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
  /// How many frames the module can take now, from the credit characteristic. Requests wait while
  /// it is zero, as in the app; if it stays zero the session fails.
  void on_module_credits(uint8_t credits, uint32_t now);
  /// PIN read from the pump display. Accepted only while waiting for it.
  bool submit_pin(uint32_t pin, uint32_t now);
  /// Queue a read of a parameter. Duplicates of a queued or running read are ignored.
  void request(protocol::Key key);
  /// Queue reads of several parameters. Those without index go in multi-reads of up to
  /// batch_size() IDs; the rest, and all of them once the pump refused a multi-read, as single
  /// reads. IDs a multi-read answer leaves out are read again one by one.
  /// While the search for the batch size runs, a list too short to test the size being tried is
  /// filled up from `fillers`; they are not read otherwise, or when they are too few for it.
  void request_many(const std::vector<protocol::Key> &keys, const std::vector<protocol::Key> &fillers = {});
  /// IDs per multi-read now; 0 means single reads only. The session searches for the largest
  /// size the pump answers, between batch_good() (the largest answered) and batch_bad() (the
  /// smallest refused or unanswered): it tries the middle until the two are adjacent. Kept across
  /// connections; the owner can store the limits and restore them with set_batch_limits().
  /// Silence only counts against a size when it was unanswered twice and single reads still work.
  size_t batch_size() const { return this->batch_size_; }
  uint8_t batch_good() const { return this->batch_good_; }
  uint8_t batch_bad() const { return this->batch_bad_; }
  /// The search is over: batch_size() is the largest size the pump answers.
  bool batch_learned() const { return this->batch_good_ + 1 >= this->batch_bad_; }
  /// Restore limits found before. Ignored unless 1 <= good < bad <= MAX_MULTI_READ + 1. The
  /// first multi-read then tries `bad` once more, in case that failure was only a lost answer.
  void set_batch_limits(uint8_t good, uint8_t bad);
  /// Called when the search ends, also when it ends again with other limits.
  std::function<void(uint8_t good, uint8_t bad)> on_batch_learned;
  /// Queue a write of an unsigned integer. It goes ahead of queued reads, and replaces a
  /// queued write to the same parameter. Once the pump confirms it, the parameter is read back,
  /// unless `read_back` is false (for triggers such as the energy meter reset).
  /// Returns false unless the session is ready.
  bool write(protocol::Key key, uint32_t value, bool read_back = true);
  /// Drive timeouts and send the next queued request.
  void tick(uint32_t now);

  SessionState state() const { return this->state_; }
  FailureKind failure_kind() const { return this->failure_kind_; }
  /// The module refused the PIN, as opposed to not answering.
  bool pin_refused() const { return this->pin_refused_; }
  /// The module has sent anything since on_connected().
  bool heard() const { return this->heard_; }
  const std::string &failure_reason() const { return this->failure_reason_; }
  size_t queued() const { return this->queue_.size(); }
  /// Writes not yet confirmed, queued or running.
  bool write_pending(protocol::Key key) const;
  bool request_in_flight() const { return this->in_flight_; }

  // Events. All optional.
  std::function<void(SessionState)> on_state;
  std::function<void(protocol::Key key, const protocol::Value &value)> on_value;
  /// The pump refused a read, e.g. because it does not have the parameter.
  std::function<void(protocol::Key key, uint8_t code)> on_error;
  /// The pump confirmed a write.
  std::function<void(protocol::Key key, uint32_t value)> on_written;
  /// The pump refused a write, or it was not answered (code 0).
  std::function<void(protocol::Key key, uint8_t code)> on_write_failed;
  /// The session cannot continue; the owner should disconnect.
  std::function<void(const std::string &reason)> on_failure;
  /// Every frame sent (tx = true) or received, for debug logging.
  std::function<void(bool tx, uint8_t channel, const std::vector<uint8_t> &payload)> on_trace;

 protected:
  void set_state_(SessionState state);
  void fail_(FailureKind kind, const std::string &reason);
  /// Returns false if the authentication state leaves the session unchanged.
  bool handle_auth_(const protocol::Frame &frame, uint32_t now);
  void become_ready_(uint32_t now);
  bool transmit_(const std::vector<uint8_t> &frame);
  void handle_frame_(const protocol::Frame &frame, uint32_t now);
  void send_next_request_(uint32_t now);
  static bool expired_(uint32_t now, uint32_t deadline) { return static_cast<int32_t>(now - deadline) >= 0; }

  SessionConfig config_;
  SendFn send_;
  protocol::FrameAssembler assembler_;
  SessionState state_{SessionState::DISCONNECTED};
  std::string failure_reason_;
  FailureKind failure_kind_{FailureKind::NONE};
  bool pin_refused_{false};
  bool heard_{false};
  uint32_t deadline_{0};

  struct Request {
    protocol::Key key;
    bool write;
    uint32_t value;
    bool read_back;
    /// Multi-read: the IDs; key is then PID_MULTI_READ.
    std::vector<uint16_t> pids{};
    /// Multi-read: how often it went unanswered while the link was fine.
    uint8_t lost{0};
    /// A single read that finds out whether the link is fine after a multi-read went unanswered.
    bool probe{false};
  };
  bool is_queued_read_(protocol::Key key) const;
  void clear_requests_();
  /// The probe was answered: ask the unanswered multi-read again, or give up on its size.
  void resolve_suspect_();
  void queue_after_writes_(std::deque<Request> &&reads);
  void handle_multi_read_(const Request &done, const protocol::Response &response);
  /// A multi-read failed: try the IDs again in smaller batches, or one by one.
  void retry_multi_read_(const Request &done, bool refused);
  void multi_read_answered_(size_t count);
  void update_batch_size_();
  std::deque<Request> queue_;
  /// An unanswered multi-read, kept until the probe tells whether the link is fine.
  Request suspect_{0, false, 0, false};
  bool in_flight_{false};
  Request in_flight_request_{0, false, 0, false};
  protocol::Key in_flight_key_{0};
  uint16_t seq_{0};
  uint8_t consecutive_timeouts_{0};
  bool module_busy_{false};
  /// A request is waiting for the module; it may take until deadline_.
  bool holding_{false};
  size_t batch_size_{protocol::MAX_MULTI_READ};
  uint8_t batch_good_{1};
  uint8_t batch_bad_{protocol::MAX_MULTI_READ + 1};
  uint8_t reported_good_{0};
  uint8_t reported_bad_{0};
};

}  // namespace esphome::wilo_ble
