#include "wilo_ble.h"

#ifdef USE_ESP32

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>

namespace esphome::wilo_ble {

static const char *const TAG = "wilo_ble";

static const char *const SERVICE_UUID = "00000001-0000-1000-8000-0023f5000001";
static const char *const WRITE_CHAR_UUID = "00000002-0000-1000-8000-0023f5000001";
static const char *const NOTIFY_CHAR_UUID = "00000003-0000-1000-8000-0023f5000001";

static const char *const CREDITS_FROM_MODULE_CHAR_UUID = "00000004-0000-1000-8000-0023f5000001";
static const char *const CREDITS_TO_MODULE_CHAR_UUID = "00000005-0000-1000-8000-0023f5000001";

// The module only sends notifications it has credits for, so the component grants as many as the app does.
static const uint8_t CREDITS = 24;
// Written to the credit characteristic before the handshake, in the order the app uses.
static const uint8_t SETUP_CREDITS[] = {CREDITS, 0, CREDITS};

// The longest request is 94 bytes, and a write adds 3 bytes to it.
static const int MIN_MTU = 97;

// Covers subscribing, pairing and the first credits. BLE pairing itself times out after 30 s.
static const uint32_t SETUP_TIMEOUT_MS = 35000;

// With a configured PIN nobody has to be present, so try again after a pause instead of stopping.
static const uint32_t RETRY_PAUSE_MS = 5 * 60 * 1000;

/// "08fd", or "0079/27" with an index, for logs.
static std::string key_name(protocol::Key key) {
  char buf[16];
  if (protocol::key_has_index(key)) {
    snprintf(buf, sizeof(buf), "%04x/%u", protocol::key_pid(key), protocol::key_index(key));
  } else {
    snprintf(buf, sizeof(buf), "%04x", protocol::key_pid(key));
  }
  return buf;
}

static bool needs_encryption(esp_gatt_status_t status) {
  return status == ESP_GATT_INSUF_AUTHENTICATION || status == ESP_GATT_INSUF_ENCRYPTION;
}

void WiloBle::setup() {
  this->session_.set_config(this->session_config_);
  this->session_.set_send([this](const std::vector<uint8_t> &frame) { return this->write_frame_(frame); });
  this->session_.on_state = [this](SessionState state) { this->on_state_(state); };
  this->session_.on_value = [this](protocol::Key key, const protocol::Value &value) { this->on_value_(key, value); };
  this->session_.on_error = [this](protocol::Key key, uint8_t code) { this->on_error_(key, code); };
  this->session_.on_written = [this](protocol::Key key, uint32_t value) { this->on_written_(key, value); };
  this->session_.on_write_failed = [this](protocol::Key key, uint8_t code) { this->on_write_failed_(key, code); };
  this->session_.on_failure = [this](const std::string &reason) {
    this->on_failure_(this->session_.failure_kind(), reason);
  };
  this->session_.on_trace = [](bool tx, uint8_t channel, const std::vector<uint8_t> &payload) {
    if (tx && channel == protocol::CHANNEL_AUTH && payload.size() > 1) {
      ESP_LOGV(TAG, "TX ch %02x: PIN (not logged)", channel);
      return;
    }
    ESP_LOGV(TAG, "%s ch %02x: %s", tx ? "TX" : "RX", channel, protocol::to_hex(payload).c_str());
  };
  {
    // One record per module, so several modules on one board do not share it. It holds the
    // attempts with the configured PIN, or a PIN the user asked to keep.
    uint64_t address = this->parent()->get_address();
    uint32_t key = fnv1_hash("wilo_ble_pin") ^ static_cast<uint32_t>(address) ^ static_cast<uint32_t>(address >> 32);
    this->stored_pin_pref_ = global_preferences->make_preference<StoredPinRecord>(key);
    StoredPinRecord record;
    if (this->stored_pin_pref_.load(&record))
      this->stored_pin_.restore(record);

    this->batch_pref_ = global_preferences->make_preference<BatchRecord>(
        fnv1_hash("wilo_ble_batch") ^ static_cast<uint32_t>(address) ^ static_cast<uint32_t>(address >> 32));
    BatchRecord batch;
    if (this->batch_pref_.load(&batch)) {
      this->saved_batch_ = batch;
      this->session_.set_batch_limits(batch.good, batch.bad);
      ESP_LOGD(TAG, "Stored multi-read size: %u", batch.good);
    }
  }
  this->session_.on_batch_learned = [this](uint8_t good, uint8_t bad) {
    ESP_LOGI(TAG, "The pump answers multi-reads of up to %u parameters", good);
    this->save_batch_limits_();
  };
  this->logged_batch_size_ = this->session_.batch_size();
  this->publish_batch_size_();
  this->publish_status_(session_state_to_string(SessionState::DISCONNECTED));
}

void WiloBle::loop() {
  // Called from both the component loop and the BLE client; both are cheap and idempotent.
  if (this->setup_step_ != SetupStep::NONE && static_cast<int32_t>(millis() - this->setup_deadline_) >= 0) {
    this->setup_step_ = SetupStep::NONE;
    this->on_failure_(FailureKind::LINK, "Module did not complete the connection setup");
  }
  if (this->retry_scheduled_ && static_cast<int32_t>(millis() - this->retry_at_) >= 0)
    this->start_();
  this->session_.tick(millis());
  this->update_scan_();
  // Changing the mode takes two writes; read once, after both.
  if (this->settings_due_ && !this->session_.write_pending(PID_BASIC_MODE) &&
      !this->session_.write_pending(PID_INSTALLATION))
    this->update();
  if (this->session_.batch_size() != this->logged_batch_size_) {
    this->logged_batch_size_ = this->session_.batch_size();
    if (this->logged_batch_size_ == 0) {
      ESP_LOGW(TAG, "The pump does not take multi-reads; reading one parameter at a time");
    } else {
      ESP_LOGD(TAG, "Trying %u parameters per request", static_cast<unsigned>(this->logged_batch_size_));
    }
  }
  if (this->session_.batch_good() != this->published_batch_good_) {
    this->publish_batch_size_();
    this->save_batch_limits_();
  }
}

void WiloBle::save_batch_limits_() {
  const uint8_t good = this->session_.batch_good();
  // Single reads are not kept, so the next boot tries again.
  if (good < 2)
    return;
  // While the search runs, the smallest failed size is not known for sure: keep it open.
  BatchRecord batch{good, this->session_.batch_learned() ? this->session_.batch_bad()
                                                         : static_cast<uint8_t>(protocol::MAX_MULTI_READ + 1)};
  if (batch.good == this->saved_batch_.good && batch.bad == this->saved_batch_.bad)
    return;
  this->saved_batch_ = batch;
  if (!this->batch_pref_.save(&batch) || !global_preferences->sync())
    ESP_LOGW(TAG, "Could not store the multi-read size");
}

void WiloBle::update() {
  if (this->session_.state() != SessionState::READY)
    return;
  const uint32_t now = millis();
  const bool snapshot = this->snapshot_due_;
  const bool settings = snapshot || this->settings_due_ || now - this->settings_read_at_ >= this->settings_interval_ms_;
  std::vector<protocol::Key> keys;
  std::vector<protocol::Key> not_due;
  for (const auto &entry : this->keys_) {
    if (std::find(this->refused_keys_.begin(), this->refused_keys_.end(), entry.key) != this->refused_keys_.end())
      continue;
    const bool due = entry.poll == Poll::LIVE || (entry.poll == Poll::SETTING ? settings : snapshot);
    (due ? keys : not_due).push_back(entry.key);
  }
  if (settings)
    this->settings_read_at_ = now;
  this->snapshot_due_ = false;
  this->settings_due_ = false;
  // In as few multi-reads as the pump takes, so the values are from (nearly) the same moment.
  this->session_.request_many(keys, not_due);
  this->session_.tick(now);
}

void WiloBle::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Wilo BLE:\n"
                "  Handshake timeout: %" PRIu32 " ms\n"
                "  PIN timeout: %" PRIu32 " ms\n"
                "  Request timeout: %" PRIu32 " ms\n"
                "  Connection attempts: %u\n"
                "  Configured PIN: %s\n"
                "  Parameters: %u live, %u settings, %u static\n"
                "  Settings interval: %" PRIu32 " ms\n"
                "  Parameters per request: %u\n"
                "  Pause scan: %s",
                this->session_config_.handshake_timeout_ms,
                this->session_config_.pin_timeout_ms, this->session_config_.request_timeout_ms,
                this->max_connection_attempts_, YESNO(this->stored_pin_.is_configured()),
                this->count_keys_(Poll::LIVE), this->count_keys_(Poll::SETTING), this->count_keys_(Poll::STATIC),
                this->settings_interval_ms_, static_cast<unsigned>(this->session_.batch_size()),
                YESNO(this->pause_scan_));
  LOG_UPDATE_INTERVAL(this);
}

void WiloBle::gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                  esp_ble_gattc_cb_param_t *param) {
  switch (event) {
    case ESP_GATTC_OPEN_EVT:
      if (param->open.status == ESP_GATT_OK)
        ESP_LOGI(TAG, "Connected to %s", this->parent()->address_str());
      break;

    case ESP_GATTC_DISCONNECT_EVT:
    case ESP_GATTC_CLOSE_EVT:
      this->clear_handles_();
      this->node_state = espbt::ClientState::IDLE;
      if (this->session_.state() != SessionState::DISCONNECTED)
        ESP_LOGW(TAG, "Disconnected");
      this->session_.on_disconnected();
      break;

    case ESP_GATTC_CFG_MTU_EVT:
      if (param->cfg_mtu.conn_id == this->parent()->get_conn_id() && param->cfg_mtu.status == ESP_GATT_OK &&
          param->cfg_mtu.mtu < MIN_MTU)
        ESP_LOGW(TAG, "The module only allows an MTU of %d; requests may not reach it", param->cfg_mtu.mtu);
      break;

    case ESP_GATTC_SEARCH_CMPL_EVT: {
      auto service = espbt::ESPBTUUID::from_raw(SERVICE_UUID);
      auto *write_chr = this->parent()->get_characteristic(service, espbt::ESPBTUUID::from_raw(WRITE_CHAR_UUID));
      auto *notify_chr = this->parent()->get_characteristic(service, espbt::ESPBTUUID::from_raw(NOTIFY_CHAR_UUID));
      if (write_chr == nullptr || notify_chr == nullptr) {
        ESP_LOGE(TAG, "Wilo service/characteristics not found. Is this the Wilo-Smart Connect module BT?");
        this->status_set_warning();
        this->stop_reason_ = "Wilo service not found";
        this->stop();
        break;
      }
      this->write_handle_ = write_chr->handle;
      this->notify_handle_ = notify_chr->handle;
      this->write_type_ = (write_chr->properties & ESP_GATT_CHAR_PROP_BIT_WRITE_NR) ? ESP_GATT_WRITE_TYPE_NO_RSP
                                                                                     : ESP_GATT_WRITE_TYPE_RSP;
      auto *credit_chr =
          this->parent()->get_characteristic(service, espbt::ESPBTUUID::from_raw(CREDITS_TO_MODULE_CHAR_UUID));
      if (credit_chr != nullptr) {
        this->credit_handle_ = credit_chr->handle;
      } else {
        ESP_LOGW(TAG, "No credit characteristic; continuing without flow control");
      }

      auto *module_credit_chr =
          this->parent()->get_characteristic(service, espbt::ESPBTUUID::from_raw(CREDITS_FROM_MODULE_CHAR_UUID));
      this->module_credit_handle_ = module_credit_chr != nullptr ? module_credit_chr->handle : 0;

      // The app subscribes to all four; keep its order.
      this->subscriptions_.clear();
      for (auto *chr : {notify_chr, write_chr, credit_chr, module_credit_chr}) {
        if (chr == nullptr)
          continue;
        if (chr->properties & ESP_GATT_CHAR_PROP_BIT_NOTIFY) {
          this->subscriptions_.push_back({chr->handle, 1, 0});
        } else if (chr->properties & ESP_GATT_CHAR_PROP_BIT_INDICATE) {
          this->subscriptions_.push_back({chr->handle, 2, 0});
        }
      }
      if (this->subscriptions_.empty() || this->subscriptions_[0].handle != this->notify_handle_) {
        this->stop_reason_ = "Data characteristic cannot notify";
        this->stop();
        break;
      }
      if (this->encrypt_next_) {
        ESP_LOGI(TAG, "The module did not answer on an open link; trying an encrypted one");
        this->auth_req_ = ESP_GATT_AUTH_REQ_NO_MITM;
        this->encrypt_next_ = false;
      }
      this->setup_step_ = SetupStep::SUBSCRIBE;
      this->setup_index_ = 0;
      this->setup_deadline_ = millis() + SETUP_TIMEOUT_MS;
      this->subscribe_next_();
      break;
    }

    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
      if (this->setup_step_ != SetupStep::SUBSCRIBE || this->setup_index_ >= this->subscriptions_.size() ||
          param->reg_for_notify.handle != this->subscriptions_[this->setup_index_].handle)
        break;
      // The BLE client has just written the notification descriptor; ESP_GATTC_WRITE_DESCR_EVT follows.
      if (param->reg_for_notify.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "Enabling notifications failed, status=%d", param->reg_for_notify.status);
        this->parent()->disconnect();
        break;
      }
      // Handles are kept by value, so the parent may release its GATT cache after the last one.
      if (this->setup_index_ + 1 == this->subscriptions_.size())
        this->node_state = espbt::ClientState::ESTABLISHED;
      break;

    case ESP_GATTC_WRITE_DESCR_EVT:
      if (param->write.conn_id != this->parent()->get_conn_id() || this->setup_step_ != SetupStep::SUBSCRIBE)
        break;
      this->subscriptions_[this->setup_index_].cccd_handle = param->write.handle;
      this->on_subscription_written_(param->write.status);
      break;

    case ESP_GATTC_WRITE_CHAR_EVT:
      if (param->write.conn_id != this->parent()->get_conn_id())
        break;
      if (param->write.handle == this->credit_handle_ && this->credit_handle_ != 0) {
        this->on_credit_written_(param->write.status);
      } else if (param->write.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "Write to handle 0x%02x failed, status=%d", param->write.handle, param->write.status);
      }
      break;

    case ESP_GATTC_NOTIFY_EVT:
      if (param->notify.conn_id != this->parent()->get_conn_id())
        break;
      if (param->notify.handle != this->notify_handle_) {
        ESP_LOGV(TAG, "Handle 0x%02x: %s", param->notify.handle,
                 protocol::to_hex(param->notify.value, param->notify.value_len).c_str());
        if (param->notify.handle == this->module_credit_handle_ && param->notify.value_len > 0)
          this->session_.on_module_credits(param->notify.value[0], millis());
        break;
      }
      // Grant credits first, so they are on their way before the next request is.
      if (this->setup_step_ == SetupStep::NONE && this->credit_handle_ != 0)
        this->write_credit_(CREDITS);
      this->session_.on_data(param->notify.value, param->notify.value_len, millis());
      break;

    default:
      break;
  }
}

void WiloBle::subscribe_next_() {
  if (this->setup_index_ < this->subscriptions_.size()) {
    auto status = this->parent()->register_for_notify(this->subscriptions_[this->setup_index_].handle);
    if (status != ESP_OK) {
      ESP_LOGW(TAG, "register_for_notify failed, status=%d", status);
      this->parent()->disconnect();
    }
    return;
  }
  if (this->credit_handle_ == 0) {
    this->begin_session_();
    return;
  }
  this->setup_step_ = SetupStep::CREDITS;
  this->setup_index_ = 0;
  this->write_next_setup_credit_();
}

void WiloBle::write_subscription_() {
  auto &subscription = this->subscriptions_[this->setup_index_];
  uint8_t value[] = {static_cast<uint8_t>(subscription.cccd_value), 0};
  auto status = esp_ble_gattc_write_char_descr(this->parent()->get_gattc_if(), this->parent()->get_conn_id(),
                                               subscription.cccd_handle, sizeof(value), value,
                                               ESP_GATT_WRITE_TYPE_RSP, this->auth_req_);
  if (status != ESP_OK)
    ESP_LOGW(TAG, "Writing notification descriptor failed, status=%d", status);
}

void WiloBle::on_subscription_written_(esp_gatt_status_t status) {
  if (needs_encryption(status) && this->require_encryption_()) {
    this->write_subscription_();
    return;
  }
  if (status != ESP_GATT_OK) {
    ESP_LOGW(TAG, "Subscribing to handle 0x%02x failed, status=%d", this->subscriptions_[this->setup_index_].handle,
             status);
    // Only the data notifications are essential.
    if (this->setup_index_ == 0) {
      this->setup_step_ = SetupStep::NONE;
      this->pairing_failed_ = this->auth_req_ != ESP_GATT_AUTH_REQ_NONE;
      this->on_failure_(FailureKind::LINK, this->auth_req_ == ESP_GATT_AUTH_REQ_NONE
                                             ? "Could not enable notifications"
                                             : "Could not pair with the module");
      return;
    }
  }
  this->setup_index_++;
  this->subscribe_next_();
}

void WiloBle::write_credit_(uint8_t value) {
  auto status = esp_ble_gattc_write_char(this->parent()->get_gattc_if(), this->parent()->get_conn_id(),
                                         this->credit_handle_, 1, &value, ESP_GATT_WRITE_TYPE_RSP, this->auth_req_);
  if (status != ESP_OK)
    ESP_LOGW(TAG, "Writing credits failed, status=%d", status);
}

void WiloBle::write_next_setup_credit_() {
  if (this->setup_index_ < sizeof(SETUP_CREDITS)) {
    this->write_credit_(SETUP_CREDITS[this->setup_index_]);
  } else {
    this->begin_session_();
  }
}

void WiloBle::on_credit_written_(esp_gatt_status_t status) {
  bool in_setup = this->setup_step_ == SetupStep::CREDITS;
  if (needs_encryption(status) && this->require_encryption_()) {
    if (in_setup) {
      this->write_next_setup_credit_();  // the same step again
    } else {
      this->write_credit_(CREDITS);
    }
    return;
  }
  if (status != ESP_GATT_OK) {
    ESP_LOGW(TAG, "Granting credits failed, status=%d", status);
    if (in_setup) {
      this->setup_step_ = SetupStep::NONE;
      this->pairing_failed_ = this->auth_req_ != ESP_GATT_AUTH_REQ_NONE;
      this->on_failure_(FailureKind::LINK, this->auth_req_ == ESP_GATT_AUTH_REQ_NONE
                                             ? "Module refused flow control"
                                             : "Could not pair with the module");
    }
    return;
  }
  if (in_setup) {
    this->setup_index_++;
    this->write_next_setup_credit_();
  }
}

bool WiloBle::require_encryption_() {
  if (this->auth_req_ != ESP_GATT_AUTH_REQ_NONE)
    return false;
  // The BLE stack now pairs, or encrypts with the stored bond, before it performs a write.
  ESP_LOGI(TAG, "Module asks for an encrypted link");
  this->auth_req_ = ESP_GATT_AUTH_REQ_NO_MITM;
  return true;
}

void WiloBle::begin_session_() {
  this->setup_step_ = SetupStep::NONE;
  ESP_LOGD(TAG, "Connection set up, %s",
           this->auth_req_ == ESP_GATT_AUTH_REQ_NONE ? "not encrypted" : "encrypted");
  this->pairing_failed_ = false;
  this->setup_done_ = true;
  this->session_.on_connected(millis());
}

void WiloBle::clear_handles_() {
  this->write_handle_ = 0;
  this->notify_handle_ = 0;
  this->credit_handle_ = 0;
  this->module_credit_handle_ = 0;
  this->subscriptions_.clear();
  this->setup_step_ = SetupStep::NONE;
  this->setup_done_ = false;
  this->auth_req_ = ESP_GATT_AUTH_REQ_NONE;
  this->stored_pin_sent_ = false;
}

bool WiloBle::write_frame_(const std::vector<uint8_t> &frame) {
  if (this->write_handle_ == 0 || !this->parent()->connected())
    return false;
  std::vector<uint8_t> data(frame);  // the ESP-IDF API takes a non-const pointer
  auto status = esp_ble_gattc_write_char(this->parent()->get_gattc_if(), this->parent()->get_conn_id(),
                                         this->write_handle_, data.size(), data.data(), this->write_type_,
                                         this->auth_req_);
  if (status != ESP_OK) {
    ESP_LOGW(TAG, "Write failed, status=%d", status);
    return false;
  }
  return true;
}

void WiloBle::on_state_(SessionState state) {
  ESP_LOGI(TAG, "State: %s", session_state_to_string(state));
  switch (state) {
    case SessionState::WAITING_FOR_PIN:
      if (this->pending_pin_.has_value()) {
        uint16_t pin = *this->pending_pin_;
        this->pending_pin_.reset();
        ESP_LOGI(TAG, "Sending the PIN entered before the pump asked");
        this->session_.submit_pin(pin, millis());
        break;
      }
      if (this->send_stored_pin_())
        break;
      ESP_LOGW(TAG, "Enter the PIN shown on the pump display within %" PRIu32 " s",
               this->session_config_.pin_timeout_ms / 1000);
      this->publish_status_(session_state_to_string(state));
      break;
    case SessionState::READY:
      if (this->stored_pin_sent_) {
        this->stored_pin_.on_accepted();
        this->save_stored_pin_();
      }
      this->failed_attempts_ = 0;
      this->refused_keys_.clear();
      this->snapshot_due_ = true;
      this->settings_due_ = false;
      this->status_clear_warning();
      this->publish_status_(session_state_to_string(state));
      this->update();
      break;
    case SessionState::DISCONNECTED:
      this->publish_unavailable_();
      if (!this->stopped_ && !this->retry_scheduled_)
        this->publish_status_(session_state_to_string(state));
      break;
    case SessionState::FAILED:
      // Reported in on_failure_ with the reason.
      break;
    default:
      this->publish_status_(session_state_to_string(state));
      break;
  }
}

void WiloBle::on_failure_(FailureKind kind, const std::string &reason) {
  ESP_LOGW(TAG, "Session failed: %s", reason.c_str());
  this->status_set_warning();
  this->publish_unavailable_();
  if (this->stored_pin_sent_ && this->session_.pin_refused()) {
    this->stored_pin_.on_refused();
    this->save_stored_pin_();
  }
  // A write without response is dropped silently when it needs encryption, so silence is the only sign.
  this->encrypt_next_ = this->setup_done_ && !this->session_.heard() && this->auth_req_ == ESP_GATT_AUTH_REQ_NONE;
  // A missed or wrong PIN needs the user; never loop on new PIN prompts.
  bool needs_user = kind == FailureKind::PIN && !this->stored_pin_.may_send();
  this->failed_attempts_++;
  if (needs_user) {
    this->stop_reason_ = reason;
    this->stop();
    return;
  }
  if (this->failed_attempts_ < this->max_connection_attempts_) {
    this->publish_status_("Failed: " + reason + ", reconnecting");
    this->parent()->disconnect();
    return;
  }
  if (this->pairing_failed_) {
    // The module may have lost its side of the bond. Pair from scratch next time.
    ESP_LOGW(TAG, "Removing the BLE bond");
    esp_ble_remove_bond_device(this->parent()->get_remote_bda());
    this->pairing_failed_ = false;
  }
  if (this->stored_pin_.may_send()) {
    this->retry_scheduled_ = true;
    this->retry_at_ = millis() + RETRY_PAUSE_MS;
    this->disable_("Failed: " + reason + ", trying again in 5 min");
    return;
  }
  this->stop_reason_ = reason;
  this->stop();
}

bool WiloBle::send_stored_pin_() {
  if (!this->stored_pin_.is_configured())
    return false;
  if (!this->stored_pin_.may_send()) {
    ESP_LOGW(TAG, "Not sending the saved PIN, because the pump did not accept it before. Enter the PIN, or turn the "
                  "connection on again to try it once more");
    return false;
  }
  ESP_LOGI(TAG, "Sending the configured PIN");
  // Save first: if the board restarts now, this attempt still counts.
  this->stored_pin_.on_sending();
  this->save_stored_pin_();
  this->stored_pin_sent_ = true;
  // On failure the session has reported it, so there is nothing left to ask the user.
  this->session_.submit_pin(this->stored_pin_.pin(), millis());
  return true;
}

void WiloBle::save_stored_pin_() {
  if (!this->stored_pin_pref_.save(&this->stored_pin_.record()) || !global_preferences->sync())
    ESP_LOGW(TAG, "Could not save the PIN state");
}

void WiloBle::on_error_(protocol::Key key, uint8_t code) {
  ESP_LOGW(TAG, "%s refused by the pump: %s", key_name(key).c_str(), protocol::coap_code_to_string(code).c_str());
  // A client error (4.xx) will not go away by asking again; skip the parameter until the next connection.
  if ((code >> 5) == 4)
    this->refused_keys_.push_back(key);
}

bool WiloBle::write_parameter(protocol::Key key, uint32_t value, bool read_back) {
  if (!this->session_.write(key, value, read_back)) {
    ESP_LOGW(TAG, "Not writing %s: not connected (state: %s)", key_name(key).c_str(),
             session_state_to_string(this->session_.state()));
    return false;
  }
  ESP_LOGI(TAG, "Writing %s = %" PRIu32, key_name(key).c_str(), value);
  this->session_.tick(millis());
  return true;
}

void WiloBle::on_written_(protocol::Key key, uint32_t value) {
  ESP_LOGI(TAG, "%s = %" PRIu32 " confirmed by the pump", key_name(key).c_str(), value);
  if (key == PID_BASIC_MODE || key == PID_INSTALLATION)
    this->settings_due_ = true;
}

void WiloBle::on_write_failed_(protocol::Key key, uint8_t code) {
  if (code == 0) {
    ESP_LOGW(TAG, "Writing %s not answered; it may or may not have been applied", key_name(key).c_str());
  } else {
    ESP_LOGW(TAG, "Writing %s refused by the pump: %s", key_name(key).c_str(), protocol::coap_code_to_string(code).c_str());
  }
  // Show what the pump has, instead of the value that was asked for.
  if (std::any_of(this->keys_.begin(), this->keys_.end(), [key](const KeyEntry &e) { return e.key == key; }))
    this->session_.request(key);
}

void WiloBle::add_listener(protocol::Key key, Listener listener, Poll poll) {
  this->listeners_.push_back({key, std::move(listener)});
  this->add_key_(key, poll);
}

bool WiloBle::read_parameter(protocol::Key key) {
  if (this->session_.state() != SessionState::READY ||
      std::find(this->refused_keys_.begin(), this->refused_keys_.end(), key) != this->refused_keys_.end())
    return false;
  this->session_.request(key);
  return true;
}

void WiloBle::add_key_(protocol::Key key, Poll poll) {
  for (auto &entry : this->keys_) {
    if (entry.key == key) {
      // The entity that needs it most often wins.
      if (!entry.fixed && poll < entry.poll)
        entry.poll = poll;
      return;
    }
  }
  this->keys_.push_back({key, poll, false});
}

void WiloBle::set_poll(protocol::Key key, Poll poll) {
  this->add_key_(key, poll);
  for (auto &entry : this->keys_) {
    if (entry.key == key) {
      entry.poll = poll;
      entry.fixed = true;
    }
  }
}

void WiloBle::on_value_(protocol::Key key, const protocol::Value &value) {
  if (value.type == protocol::ValueType::ARRAY) {
    ESP_LOGD(TAG, "%s = list of %u", key_name(key).c_str(), static_cast<unsigned>(value.items.size()));
  } else {
    ESP_LOGD(TAG, "%s = %s", key_name(key).c_str(),
             value.type == protocol::ValueType::TEXT ? value.text.c_str() : std::to_string(value.as_double()).c_str());
  }
  for (auto &entry : this->listeners_) {
    if (entry.key == key)
      entry.listener(value);
  }
  for (auto &entry : this->index_listeners_) {
    if (protocol::key_has_index(key) && protocol::key_pid(key) == entry.pid)
      entry.listener(protocol::key_index(key), value);
  }
#ifdef USE_SENSOR
  for (auto &entry : this->sensors_) {
    if (entry.key != key)
      continue;
    entry.sensor->publish_state(static_cast<float>(protocol::scale_value(value, entry.scaling)));
  }
#endif
#ifdef USE_TEXT_SENSOR
  for (auto &entry : this->text_sensors_) {
    if (entry.key != key)
      continue;
    if (value.type == protocol::ValueType::TEXT) {
      entry.sensor->publish_state(value.text);
    } else if (entry.version_format && value.type == protocol::ValueType::UNSIGNED) {
      entry.sensor->publish_state(protocol::format_software_version(value.u));
    } else if (value.is_numeric()) {
      char buf[32];
      snprintf(buf, sizeof(buf), "%g", value.as_double());
      entry.sensor->publish_state(buf);
    }
  }
#endif
}

bool WiloBle::send_pin(uint32_t pin) {
  if (!protocol::is_valid_pin(pin)) {
    ESP_LOGW(TAG, "PIN must be 0-9999");
    return false;
  }
  if (this->session_.state() != SessionState::WAITING_FOR_PIN) {
    ESP_LOGW(TAG, "Not waiting for a PIN (state: %s)", session_state_to_string(this->session_.state()));
    return false;
  }
  ESP_LOGI(TAG, "Sending PIN");
  return this->session_.submit_pin(pin, millis());
}

bool WiloBle::submit_user_pin(uint32_t pin, bool remember) {
  if (!protocol::is_valid_pin(pin)) {
    ESP_LOGW(TAG, "PIN must be 0-9999");
    return false;
  }
  bool waiting = this->session_.state() == SessionState::WAITING_FOR_PIN;
  if (remember) {
    // A PIN the user enters counts as their decision to try it, also after a refusal.
    this->stored_pin_.remember(static_cast<uint16_t>(pin));
    this->save_stored_pin_();
    this->pending_pin_.reset();
    ESP_LOGI(TAG, "PIN saved; it is sent whenever the pump asks");
    return waiting ? this->send_stored_pin_() : true;
  }
  if (waiting)
    return this->send_pin(pin);
  ESP_LOGI(TAG, "PIN kept for the next time the pump asks");
  this->pending_pin_ = static_cast<uint16_t>(pin);
  return true;
}

void WiloBle::start() {
  if (this->stored_pin_.is_configured() && !this->stored_pin_.may_send()) {
    this->stored_pin_.allow_again();
    this->save_stored_pin_();
  }
  this->start_();
}

void WiloBle::start_() {
  ESP_LOGI(TAG, "Connection enabled");
  this->stopped_ = false;
  this->retry_scheduled_ = false;
  this->stop_reason_.clear();
  this->failed_attempts_ = 0;
  if (this->session_.state() == SessionState::DISCONNECTED || this->session_.state() == SessionState::FAILED)
    this->publish_status_("Connecting");
  this->parent()->set_enabled(true);
  for (auto &listener : this->enabled_listeners_)
    listener(true);
}

void WiloBle::stop() {
  if (this->stop_reason_.empty())
    this->stop_reason_ = "by request";
  ESP_LOGI(TAG, "Connection stopped: %s", this->stop_reason_.c_str());
  this->stopped_ = true;
  this->retry_scheduled_ = false;
  this->pending_pin_.reset();
  this->disable_("Stopped: " + this->stop_reason_);
  for (auto &listener : this->enabled_listeners_)
    listener(false);
}

void WiloBle::disable_(const std::string &status) {
  this->parent()->set_enabled(false);
  this->publish_status_(status);
}

void WiloBle::update_scan_() {
  if (!this->pause_scan_)
    return;
  const bool scan = this->parent()->enabled && !this->setup_done_;
  if (scan == this->scanning_)
    return;
  auto *tracker = espbt::global_esp32_ble_tracker;
  if (tracker == nullptr)
    return;
  if (scan) {
    // The stack may hang when a scan starts while a connection is still closing.
    if (this->parent()->state() != espbt::ClientState::IDLE)
      return;
    tracker->set_scan_continuous(true);
    tracker->start_scan_if_idle();
  } else {
    // A scan that is still starting cannot be stopped yet.
    if (tracker->get_scanner_state() == espbt::ScannerState::STARTING)
      return;
    tracker->stop_scan();
  }
  ESP_LOGD(TAG, "Bluetooth scan %s", scan ? "resumed" : "paused");
  this->scanning_ = scan;
}

#ifdef USE_SENSOR
void WiloBle::register_sensor(protocol::Key key, const protocol::Scaling &scaling, sensor::Sensor *sensor,
                              Poll poll) {
  this->sensors_.push_back({key, scaling, sensor});
  this->add_key_(key, poll);
}
#endif

#ifdef USE_TEXT_SENSOR
void WiloBle::register_text_sensor(protocol::Key key, text_sensor::TextSensor *sensor, bool version_format,
                                   Poll poll) {
  this->text_sensors_.push_back({key, sensor, version_format});
  this->add_key_(key, poll);
}
#endif

void WiloBle::publish_batch_size_() {
  this->published_batch_good_ = this->session_.batch_good();
#ifdef USE_SENSOR
  if (this->batch_size_sensor_ != nullptr)
    this->batch_size_sensor_->publish_state(this->session_.batch_good());
#endif
}

void WiloBle::publish_status_(const std::string &status) {
#ifdef USE_TEXT_SENSOR
  if (this->status_sensor_ != nullptr && this->status_sensor_->get_state() != status)
    this->status_sensor_->publish_state(status);
#endif
}

void WiloBle::publish_unavailable_() {
#ifdef USE_SENSOR
  for (auto &entry : this->sensors_)
    entry.sensor->publish_state(NAN);
#endif
  for (auto &listener : this->unavailable_listeners_)
    listener();
}

}  // namespace esphome::wilo_ble

#endif  // USE_ESP32
