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

void Session::fail_(FailureKind kind, const std::string &reason) {
  this->failure_kind_ = kind;
  this->failure_reason_ = reason;
  this->clear_requests_();
  this->set_state_(SessionState::FAILED);
  if (this->on_failure)
    this->on_failure(reason);
}

void Session::clear_requests_() {
  this->queue_.clear();
  this->suspect_.pids.clear();
  this->in_flight_ = false;
  this->holding_ = false;
}

bool Session::transmit_(const std::vector<uint8_t> &frame) {
  if (this->on_trace && frame.size() >= TRANSPORT_HEADER_LEN)
    this->on_trace(true, frame[0], std::vector<uint8_t>(frame.begin() + TRANSPORT_HEADER_LEN, frame.end()));
  return this->send_ && this->send_(frame);
}

void Session::on_connected(uint32_t now) {
  this->assembler_.reset();
  this->clear_requests_();
  this->consecutive_timeouts_ = 0;
  this->failure_reason_.clear();
  this->failure_kind_ = FailureKind::NONE;
  this->pin_refused_ = false;
  this->heard_ = false;
  this->set_state_(SessionState::HANDSHAKE);
  this->deadline_ = now + this->config_.handshake_timeout_ms;
  // All at once, like the app: only the authentication state matters, and the module may answer
  // the session messages late or not at all.
  for (size_t step = 0; step < HANDSHAKE_STEPS; step++) {
    if (!this->transmit_(encode_handshake_step(step))) {
      this->fail_(FailureKind::LINK, "Could not send handshake");
      return;
    }
  }
}

void Session::on_disconnected() {
  this->module_busy_ = false;
  this->assembler_.reset();
  this->clear_requests_();
  this->set_state_(SessionState::DISCONNECTED);
}

void Session::on_data(const uint8_t *data, size_t len, uint32_t now) {
  this->heard_ = true;
  this->assembler_.feed(data, len);
  Frame frame;
  while (this->assembler_.pop(frame)) {
    if (this->on_trace)
      this->on_trace(false, frame.channel, frame.payload);
    this->handle_frame_(frame, now);
  }
}

void Session::on_module_credits(uint8_t credits, uint32_t now) {
  this->module_busy_ = credits == 0;
  if (!this->module_busy_) {
    this->holding_ = false;
    this->send_next_request_(now);
  }
}

bool Session::handle_auth_(const Frame &frame, uint32_t now) {
  switch (parse_auth_state(frame)) {
    case AuthState::ACCEPTED:
      this->become_ready_(now);
      return true;
    case AuthState::REJECTED:
      this->pin_refused_ = true;
      this->fail_(FailureKind::PIN, "Wrong PIN");
      return true;
    case AuthState::BLOCKED:
      this->pin_refused_ = true;
      this->fail_(FailureKind::PIN, "Pump is blocked after too many wrong PINs");
      return true;
    default:
      return false;
  }
}

void Session::become_ready_(uint32_t now) {
  this->consecutive_timeouts_ = 0;
  this->set_state_(SessionState::READY);
  this->send_next_request_(now);
}

void Session::handle_frame_(const Frame &frame, uint32_t now) {
  switch (this->state_) {
    case SessionState::HANDSHAKE:
      if (parse_auth_state(frame) == AuthState::PIN_NEEDED) {
        this->deadline_ = now + this->config_.pin_timeout_ms;
        this->set_state_(SessionState::WAITING_FOR_PIN);
      } else {
        this->handle_auth_(frame, now);
      }
      return;

    case SessionState::WAITING_FOR_PIN:
    case SessionState::AUTHENTICATING:
      this->handle_auth_(frame, now);
      return;

    case SessionState::READY: {
      if (frame.channel != CHANNEL_DATA)
        return;
      Response response;
      if (!this->in_flight_ || !parse_response(frame.payload, response) || response.is_empty_ack())
        return;
      // Acknowledgements and resets repeat the message ID; a separate answer only repeats the token.
      bool separate = response.type == CoapType::CONFIRMABLE || response.type == CoapType::NON_CONFIRMABLE;
      if (separate ? !response.has_pid : response.seq != this->seq_)
        return;
      if (response.has_pid && (response.pid != key_pid(this->in_flight_key_) ||
                               response.has_index != key_has_index(this->in_flight_key_) ||
                               (response.has_index && response.index != key_index(this->in_flight_key_))))
        return;
      this->in_flight_ = false;
      this->consecutive_timeouts_ = 0;
      const Request done = this->in_flight_request_;
      if (done.probe)
        this->resolve_suspect_();
      if (done.write) {
        if (response.is_success()) {
          // Read it back, so entities show what the pump now has.
          if (done.read_back)
            this->queue_.push_front({done.key, false, 0, false});
          if (this->on_written)
            this->on_written(done.key, done.value);
        } else if (this->on_write_failed) {
          this->on_write_failed(done.key, response.code);
        }
      } else if (!done.pids.empty()) {
        this->handle_multi_read_(done, response);
      } else if (response.is_content()) {
        if (this->on_value)
          this->on_value(done.key, response.value);
      } else if (this->on_error) {
        this->on_error(done.key, response.code);
      }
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
    this->fail_(FailureKind::LINK, "Could not send PIN");
    return false;
  }
  return true;
}

bool Session::is_queued_read_(Key key) const {
  auto has = [key](const Request &r) {
    if (r.write)
      return false;
    if (r.pids.empty())
      return r.key == key;
    return !key_has_index(key) && std::find(r.pids.begin(), r.pids.end(), key_pid(key)) != r.pids.end();
  };
  return (this->in_flight_ && has(this->in_flight_request_)) ||
         (!this->suspect_.pids.empty() && has(this->suspect_)) || std::any_of(this->queue_.begin(), this->queue_.end(), has);
}

void Session::request(Key key) {
  if (!this->is_queued_read_(key))
    this->queue_.push_back({key, false, 0, false});
}

void Session::request_many(const std::vector<Key> &requested, const std::vector<Key> &fillers) {
  std::vector<Key> keys = requested;
  if (!this->batch_learned() && !fillers.empty()) {
    std::vector<Key> batchable;
    auto add = [&](Key key) {
      if (!key_has_index(key) && !this->is_queued_read_(key) &&
          std::find(batchable.begin(), batchable.end(), key) == batchable.end()) {
        batchable.push_back(key);
        return true;
      }
      return false;
    };
    for (Key key : requested)
      add(key);
    std::vector<Key> extra;
    for (Key key : fillers) {
      if (batchable.size() >= this->batch_size_)
        break;
      if (add(key))
        extra.push_back(key);
    }
    if (batchable.size() >= this->batch_size_)
      keys.insert(keys.end(), extra.begin(), extra.end());
  }
  Request batch{make_key(PID_MULTI_READ), false, 0, false};
  auto flush = [&]() {
    if (batch.pids.size() == 1) {
      this->queue_.push_back({make_key(batch.pids[0]), false, 0, false});
    } else if (!batch.pids.empty()) {
      this->queue_.push_back(batch);
    }
    batch.pids.clear();
  };
  for (Key key : keys) {
    if (this->is_queued_read_(key) ||
        (!key_has_index(key) && std::find(batch.pids.begin(), batch.pids.end(), key_pid(key)) != batch.pids.end()))
      continue;
    if (key_has_index(key) || this->batch_size_ < 2) {
      this->queue_.push_back({key, false, 0, false});
      continue;
    }
    batch.pids.push_back(key_pid(key));
    if (batch.pids.size() >= this->batch_size_)
      flush();
  }
  flush();
}

void Session::handle_multi_read_(const Request &done, const Response &response) {
  std::vector<std::pair<uint16_t, Value>> entries;
  if (!response.is_success() || !decode_multi_read(response.body, entries)) {
    // 4.04 and 4.05: the module has no multi-read at all. Other answers may mean "too many".
    bool refused = response.code == 0x84 || response.code == 0x85 || response.is_success();
    this->retry_multi_read_(done, refused);
    return;
  }
  this->multi_read_answered_(done.pids.size());
  std::vector<Key> missing;
  for (uint16_t pid : done.pids) {
    auto it = std::find_if(entries.begin(), entries.end(), [pid](const auto &e) { return e.first == pid; });
    if (it == entries.end())
      missing.push_back(make_key(pid));
  }
  // Values are reported in the order requested, as single reads would be.
  for (uint16_t pid : done.pids) {
    for (const auto &entry : entries) {
      if (entry.first == pid && this->on_value)
        this->on_value(make_key(pid), entry.second);
    }
  }
  // A single read tells whether the pump lacks the parameter or only left it out.
  std::deque<Request> reads;
  for (Key key : missing)
    reads.push_back({key, false, 0, false});
  this->queue_after_writes_(std::move(reads));
}

void Session::queue_after_writes_(std::deque<Request> &&reads) {
  auto it = std::find_if(this->queue_.begin(), this->queue_.end(), [](const Request &r) { return !r.write; });
  this->queue_.insert(it, std::make_move_iterator(reads.begin()), std::make_move_iterator(reads.end()));
}

void Session::set_batch_limits(uint8_t good, uint8_t bad) {
  if (good < 1 || good >= bad || bad > MAX_MULTI_READ + 1)
    return;
  this->batch_good_ = good;
  this->reported_good_ = good;
  this->reported_bad_ = bad;
  if (bad > MAX_MULTI_READ) {
    this->batch_bad_ = bad;
    this->update_batch_size_();
    return;
  }
  // Try the size that failed once more: if that failure was a lost answer, the search goes on
  // upwards. If it fails again, the limits are the same and nothing needs storing.
  this->batch_bad_ = MAX_MULTI_READ + 1;
  this->batch_size_ = bad;
}

void Session::update_batch_size_() {
  if (this->batch_learned()) {
    this->batch_size_ = this->batch_good_ >= 2 ? this->batch_good_ : 0;
    if (this->on_batch_learned && (this->batch_good_ != this->reported_good_ || this->batch_bad_ != this->reported_bad_)) {
      this->reported_good_ = this->batch_good_;
      this->reported_bad_ = this->batch_bad_;
      this->on_batch_learned(this->batch_good_, this->batch_bad_);
    }
  } else {
    // Halfway between what worked and what did not: down after a failure, up after a success.
    this->batch_size_ = (this->batch_good_ + this->batch_bad_) / 2;
  }
}

void Session::multi_read_answered_(size_t count) {
  if (count > this->batch_good_)
    this->batch_good_ = static_cast<uint8_t>(count);
  // A size that failed before now worked: that failure was a lost answer, not a limit.
  if (this->batch_good_ >= this->batch_bad_)
    this->batch_bad_ = static_cast<uint8_t>(std::min<size_t>(this->batch_good_ + 1, MAX_MULTI_READ + 1));
  // Only an answer at the size being tried moves the search on; a shorter list proves less.
  if (count >= this->batch_size_ || this->batch_learned())
    this->update_batch_size_();
}

void Session::retry_multi_read_(const Request &done, bool refused) {
  const size_t count = done.pids.size();
  if (refused) {
    this->batch_good_ = 1;
    this->batch_bad_ = 2;
  } else {
    // A size that worked before failing now: search again below it.
    if (count <= this->batch_good_)
      this->batch_good_ = static_cast<uint8_t>(std::max<size_t>(1, count / 2));
    this->batch_bad_ = static_cast<uint8_t>(std::min<size_t>(this->batch_bad_, count));
  }
  this->update_batch_size_();
  // Queue the IDs again ahead of other reads, so the values still arrive in this poll.
  std::deque<Request> rest;
  rest.swap(this->queue_);
  std::vector<Key> keys;
  for (uint16_t pid : done.pids)
    keys.push_back(make_key(pid));
  this->request_many(keys);
  std::deque<Request> retried;
  retried.swap(this->queue_);
  this->queue_ = std::move(rest);
  this->queue_after_writes_(std::move(retried));
}

void Session::resolve_suspect_() {
  if (this->suspect_.pids.empty())
    return;
  Request suspect = std::move(this->suspect_);
  this->suspect_.pids.clear();
  if (++suspect.lost < 2) {
    this->queue_after_writes_({std::move(suspect)});
  } else {
    this->retry_multi_read_(suspect, false);
  }
}

bool Session::write(Key key, uint32_t value, bool read_back) {
  if (this->state_ != SessionState::READY)
    return false;
  auto it = this->queue_.begin();
  for (; it != this->queue_.end() && it->write; ++it) {
    if (it->key == key) {
      it->value = value;
      it->read_back = read_back;
      return true;
    }
  }
  this->queue_.insert(it, {key, true, value, read_back});
  return true;
}

bool Session::write_pending(Key key) const {
  if (this->in_flight_ && this->in_flight_request_.write && this->in_flight_key_ == key)
    return true;
  return std::any_of(this->queue_.begin(), this->queue_.end(),
                     [key](const Request &r) { return r.write && r.key == key; });
}

void Session::send_next_request_(uint32_t now) {
  if (this->state_ != SessionState::READY || this->in_flight_ || this->queue_.empty())
    return;
  if (this->module_busy_) {
    if (!this->holding_) {
      this->holding_ = true;
      this->deadline_ = now + this->config_.request_timeout_ms * this->config_.max_request_timeouts;
    }
    return;
  }
  // A multi-read queued before the batch size went down is split up again first.
  while (!this->queue_.empty() && !this->queue_.front().pids.empty() &&
         this->queue_.front().pids.size() > this->batch_size_) {
    Request big = std::move(this->queue_.front());
    this->queue_.pop_front();
    std::deque<Request> rest;
    rest.swap(this->queue_);
    std::vector<Key> keys;
    for (uint16_t pid : big.pids)
      keys.push_back(make_key(pid));
    this->request_many(keys);
    for (auto &r : rest)
      this->queue_.push_back(std::move(r));
  }
  if (this->queue_.empty())
    return;
  const Request request = this->queue_.front();
  this->queue_.pop_front();
  this->seq_++;
  if (this->seq_ == 0)
    this->seq_ = 1;
  this->in_flight_ = true;
  this->in_flight_request_ = request;
  this->in_flight_key_ = request.key;
  this->deadline_ = now + this->config_.request_timeout_ms;
  auto frame = request.write          ? encode_write_request(this->seq_, request.key, request.value)
               : request.pids.empty() ? encode_read_request(this->seq_, request.key)
                                      : encode_multi_read_request(this->seq_, request.pids);
  if (!this->transmit_(frame))
    this->fail_(FailureKind::LINK, "Could not send request");
}

void Session::tick(uint32_t now) {
  switch (this->state_) {
    case SessionState::HANDSHAKE:
      if (expired_(now, this->deadline_))
        this->fail_(FailureKind::LINK, "No answer to handshake");
      break;
    case SessionState::WAITING_FOR_PIN:
      if (expired_(now, this->deadline_))
        this->fail_(FailureKind::PIN, "PIN not entered in time");
      break;
    case SessionState::AUTHENTICATING:
      if (expired_(now, this->deadline_))
        this->fail_(FailureKind::PIN, "PIN not accepted");
      break;
    case SessionState::READY:
      if (this->holding_ && expired_(now, this->deadline_)) {
        this->fail_(FailureKind::LINK, "Module takes no requests");
        break;
      }
      if (this->in_flight_ && expired_(now, this->deadline_)) {
        this->in_flight_ = false;
        this->consecutive_timeouts_++;
        // A write is not repeated: the pump may have applied it and only the answer got lost.
        if (this->in_flight_request_.write && this->on_write_failed)
          this->on_write_failed(this->in_flight_key_, 0);
        if (this->consecutive_timeouts_ >= this->config_.max_request_timeouts) {
          this->fail_(FailureKind::LINK, "Pump stopped answering");
          break;
        }
        // Either the request was too long for the module, or an answer got lost, or the link is
        // gone. A single read tells the last case apart, so silence does not shrink the batches.
        if (!this->in_flight_request_.pids.empty())
          this->suspect_ = this->in_flight_request_;
        if (!this->suspect_.pids.empty() && !this->in_flight_request_.write)
          this->queue_after_writes_({Request{make_key(this->suspect_.pids[0]), false, 0, false, {}, 0, true}});
      }
      this->send_next_request_(now);
      break;
    default:
      break;
  }
}

}  // namespace esphome::wilo_ble
