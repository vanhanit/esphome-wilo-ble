#include "wilo_session.h"

#include <algorithm>

namespace esphome::wilo_ble {

using namespace protocol;

const char *session_state_to_string(SessionState state) {
  switch (state) {
    case SessionState::DISCONNECTED:
      return "Disconnected";
    case SessionState::HANDSHAKE:
      return "Handshake";
    case SessionState::WAITING_FOR_PIN:
      return "PIN needed";
    case SessionState::AUTHENTICATING:
      return "Checking PIN";
    case SessionState::READY:
      return "Connected";
    case SessionState::FAILED:
      return "Failed";
  }
  return "Unknown";
}

void Session::set_state_(SessionState state) {
  if (state == this->state_)
    return;
  this->state_ = state;
  if (this->on_state)
    this->on_state(state);
}

void Session::fail_(const std::string &reason) {
  this->failure_reason_ = reason;
  this->queue_.clear();
  this->in_flight_ = false;
  this->set_state_(SessionState::FAILED);
  if (this->on_failure)
    this->on_failure(reason);
}

bool Session::transmit_(const std::vector<uint8_t> &frame) {
  if (this->on_trace && frame.size() >= TRANSPORT_HEADER_LEN)
    this->on_trace(true, frame[0], std::vector<uint8_t>(frame.begin() + TRANSPORT_HEADER_LEN, frame.end()));
  return this->send_ && this->send_(frame);
}

void Session::on_connected(uint32_t now) {
  this->assembler_.reset();
  this->queue_.clear();
  this->in_flight_ = false;
  this->consecutive_timeouts_ = 0;
  this->failure_reason_.clear();
  this->handshake_step_ = 0;
  this->set_state_(SessionState::HANDSHAKE);
  this->send_handshake_step_(now);
}

void Session::on_disconnected() {
  this->assembler_.reset();
  this->queue_.clear();
  this->in_flight_ = false;
  this->set_state_(SessionState::DISCONNECTED);
}

void Session::send_handshake_step_(uint32_t now) {
  this->deadline_ = now + this->config_.handshake_timeout_ms;
  if (!this->transmit_(encode_handshake_step(this->handshake_step_)))
    this->fail_("Could not send handshake");
}

void Session::on_data(const uint8_t *data, size_t len, uint32_t now) {
  this->assembler_.feed(data, len);
  Frame frame;
  while (this->assembler_.pop(frame)) {
    if (this->on_trace)
      this->on_trace(false, frame.channel, frame.payload);
    this->handle_frame_(frame, now);
  }
}

void Session::handle_frame_(const Frame &frame, uint32_t now) {
  switch (this->state_) {
    case SessionState::HANDSHAKE:
      if (frame.channel != HANDSHAKE[this->handshake_step_].channel)
        return;
      this->handshake_step_++;
      if (this->handshake_step_ >= HANDSHAKE_STEPS) {
        this->deadline_ = now + this->config_.pin_timeout_ms;
        this->set_state_(SessionState::WAITING_FOR_PIN);
      } else {
        this->send_handshake_step_(now);
      }
      return;

    case SessionState::AUTHENTICATING:
      if (is_pin_ack(frame)) {
        this->consecutive_timeouts_ = 0;
        this->set_state_(SessionState::READY);
        this->send_next_request_(now);
      }
      return;

    case SessionState::READY: {
      if (frame.channel != CHANNEL_DATA)
        return;
      ReadResponse response;
      if (!parse_read_response(frame.payload, response))
        return;
      if (!this->in_flight_ || response.seq != this->seq_)
        return;  // stale or unexpected answer
      this->in_flight_ = false;
      this->consecutive_timeouts_ = 0;
      if (this->on_value)
        this->on_value(response.pid, response.value);
      this->send_next_request_(now);
      return;
    }

    default:
      return;
  }
}

bool Session::submit_pin(uint32_t pin, uint32_t now) {
  if (this->state_ != SessionState::WAITING_FOR_PIN || !is_valid_pin(pin))
    return false;
  this->deadline_ = now + this->config_.handshake_timeout_ms;
  this->set_state_(SessionState::AUTHENTICATING);
  if (!this->transmit_(encode_pin(static_cast<uint16_t>(pin)))) {
    this->fail_("Could not send PIN");
    return false;
  }
  return true;
}

void Session::request(uint16_t pid) {
  if (this->in_flight_ && this->in_flight_pid_ == pid)
    return;
  if (std::find(this->queue_.begin(), this->queue_.end(), pid) != this->queue_.end())
    return;
  this->queue_.push_back(pid);
}

void Session::send_next_request_(uint32_t now) {
  if (this->state_ != SessionState::READY || this->in_flight_ || this->queue_.empty())
    return;
  uint16_t pid = this->queue_.front();
  this->queue_.pop_front();
  this->seq_++;
  if (this->seq_ == 0)
    this->seq_ = 1;
  this->in_flight_ = true;
  this->in_flight_pid_ = pid;
  this->deadline_ = now + this->config_.request_timeout_ms;
  if (!this->transmit_(encode_read_request(this->seq_, pid, this->config_.node_id)))
    this->fail_("Could not send request");
}

void Session::tick(uint32_t now) {
  switch (this->state_) {
    case SessionState::HANDSHAKE:
      if (expired_(now, this->deadline_))
        this->fail_("No answer to handshake");
      break;
    case SessionState::WAITING_FOR_PIN:
      if (expired_(now, this->deadline_))
        this->fail_("PIN not entered in time");
      break;
    case SessionState::AUTHENTICATING:
      if (expired_(now, this->deadline_))
        this->fail_("PIN not accepted");
      break;
    case SessionState::READY:
      if (this->in_flight_ && expired_(now, this->deadline_)) {
        this->in_flight_ = false;
        this->consecutive_timeouts_++;
        if (this->consecutive_timeouts_ >= this->config_.max_request_timeouts) {
          this->fail_("Pump stopped answering");
          break;
        }
      }
      this->send_next_request_(now);
      break;
    default:
      break;
  }
}

}  // namespace esphome::wilo_ble
