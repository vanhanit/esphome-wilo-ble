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

// If the notification descriptor write is never confirmed, start the handshake anyway.
static const uint32_t CCCD_FALLBACK_MS = 1000;

void WiloBle::setup() {
  this->session_.set_config(this->session_config_);
  this->session_.set_send([this](const std::vector<uint8_t> &frame) { return this->write_frame_(frame); });
  this->session_.on_state = [this](SessionState state) { this->on_state_(state); };
  this->session_.on_value = [this](uint16_t pid, const protocol::Value &value) { this->on_value_(pid, value); };
  this->session_.on_failure = [this](const std::string &reason) { this->on_failure_(reason); };
  this->session_.on_trace = [](bool tx, uint8_t channel, const std::vector<uint8_t> &payload) {
    ESP_LOGV(TAG, "%s ch %02x: %s", tx ? "TX" : "RX", channel, protocol::to_hex(payload).c_str());
  };
  this->publish_status_(session_state_to_string(SessionState::DISCONNECTED));
}

void WiloBle::loop() {
  // Called from both the component loop and the BLE client; both are cheap and idempotent.
  if (this->waiting_for_cccd_ && millis() - this->notify_registered_at_ >= CCCD_FALLBACK_MS) {
    ESP_LOGD(TAG, "Notification descriptor write not confirmed, starting handshake anyway");
    this->begin_session_();
  }
  this->session_.tick(millis());
}

void WiloBle::update() {
  if (this->session_.state() != SessionState::READY)
    return;
  for (uint16_t pid : this->pids_)
    this->session_.request(pid);
  this->session_.tick(millis());
}

void WiloBle::dump_config() {
  ESP_LOGCONFIG(TAG,
                "Wilo BLE:\n"
                "  Node ID: 0x%08" PRIX32 "\n"
                "  Handshake timeout: %" PRIu32 " ms\n"
                "  PIN timeout: %" PRIu32 " ms\n"
                "  Request timeout: %" PRIu32 " ms\n"
                "  Connection attempts: %u\n"
                "  Parameters: %u",
                this->session_config_.node_id, this->session_config_.handshake_timeout_ms,
                this->session_config_.pin_timeout_ms, this->session_config_.request_timeout_ms,
                this->max_connection_attempts_, static_cast<unsigned>(this->pids_.size()));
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
      if (this->session_.state() != SessionState::DISCONNECTED) {
        ESP_LOGW(TAG, "Disconnected");
        this->session_.on_disconnected();
      }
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
      this->write_type_ = (write_chr->properties & ESP_GATT_CHAR_PROP_BIT_WRITE) ? ESP_GATT_WRITE_TYPE_RSP
                                                                                  : ESP_GATT_WRITE_TYPE_NO_RSP;
      auto status = this->parent()->register_for_notify(this->notify_handle_);
      if (status != ESP_OK) {
        ESP_LOGW(TAG, "register_for_notify failed, status=%d", status);
        this->parent()->disconnect();
      }
      break;
    }

    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
      if (param->reg_for_notify.handle != this->notify_handle_)
        break;
      if (param->reg_for_notify.status != ESP_GATT_OK) {
        ESP_LOGW(TAG, "Enabling notifications failed, status=%d", param->reg_for_notify.status);
        this->parent()->disconnect();
        break;
      }
      // Handles are kept by value, so the parent may release its GATT cache now.
      this->node_state = espbt::ClientState::ESTABLISHED;
      this->waiting_for_cccd_ = true;
      this->notify_registered_at_ = millis();
      break;

    case ESP_GATTC_WRITE_DESCR_EVT:
      if (this->waiting_for_cccd_ && param->write.conn_id == this->parent()->get_conn_id())
        this->begin_session_();
      break;

    case ESP_GATTC_NOTIFY_EVT:
      if (param->notify.conn_id != this->parent()->get_conn_id() || param->notify.handle != this->notify_handle_)
        break;
      this->session_.on_data(param->notify.value, param->notify.value_len, millis());
      break;

    default:
      break;
  }
}

void WiloBle::begin_session_() {
  this->waiting_for_cccd_ = false;
  this->session_.on_connected(millis());
}

void WiloBle::clear_handles_() {
  this->write_handle_ = 0;
  this->notify_handle_ = 0;
  this->waiting_for_cccd_ = false;
}

bool WiloBle::write_frame_(const std::vector<uint8_t> &frame) {
  if (this->write_handle_ == 0 || !this->parent()->connected())
    return false;
  std::vector<uint8_t> data(frame);  // the ESP-IDF API takes a non-const pointer
  auto status = esp_ble_gattc_write_char(this->parent()->get_gattc_if(), this->parent()->get_conn_id(),
                                         this->write_handle_, data.size(), data.data(), this->write_type_,
                                         ESP_GATT_AUTH_REQ_NONE);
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
      ESP_LOGW(TAG, "Enter the PIN shown on the pump display within %" PRIu32 " s",
               this->session_config_.pin_timeout_ms / 1000);
      this->publish_status_(session_state_to_string(state));
      break;
    case SessionState::READY:
      this->failed_attempts_ = 0;
      this->status_clear_warning();
      this->publish_status_(session_state_to_string(state));
      this->update();
      break;
    case SessionState::DISCONNECTED:
      this->publish_unavailable_();
      this->publish_status_(this->stopped_ ? "Stopped: " + this->stop_reason_ : session_state_to_string(state));
      break;
    case SessionState::FAILED:
      // Reported in on_failure_ with the reason.
      break;
    default:
      this->publish_status_(session_state_to_string(state));
      break;
  }
}

void WiloBle::on_failure_(const std::string &reason) {
  ESP_LOGW(TAG, "Session failed: %s", reason.c_str());
  this->status_set_warning();
  this->publish_unavailable_();
  // A missed or rejected PIN needs the user; never loop on new PIN prompts.
  bool needs_user = this->session_.state() == SessionState::FAILED &&
                    (reason == "PIN not entered in time" || reason == "PIN not accepted");
  this->failed_attempts_++;
  if (needs_user || this->failed_attempts_ >= this->max_connection_attempts_) {
    this->stop_reason_ = reason;
    this->stop();
    return;
  }
  this->publish_status_("Failed: " + reason + ", reconnecting");
  this->parent()->disconnect();
}

void WiloBle::on_value_(uint16_t pid, const protocol::Value &value) {
  ESP_LOGD(TAG, "PID %04x = %s", pid,
           value.type == protocol::ValueType::TEXT ? value.text.c_str() : std::to_string(value.as_double()).c_str());
#ifdef USE_SENSOR
  for (auto &entry : this->sensors_) {
    if (entry.pid != pid)
      continue;
    if (value.type == protocol::ValueType::UNSIGNED) {
      entry.sensor->publish_state(static_cast<float>(value.u & entry.mask));
    } else {
      entry.sensor->publish_state(static_cast<float>(value.as_double()));
    }
  }
#endif
#ifdef USE_TEXT_SENSOR
  for (auto &entry : this->text_sensors_) {
    if (entry.pid != pid)
      continue;
    if (value.type == protocol::ValueType::TEXT) {
      entry.sensor->publish_state(value.text);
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

void WiloBle::start() {
  ESP_LOGI(TAG, "Connection enabled");
  this->stopped_ = false;
  this->stop_reason_.clear();
  this->failed_attempts_ = 0;
  this->publish_status_("Connecting");
  this->parent()->set_enabled(true);
}

void WiloBle::stop() {
  if (this->stop_reason_.empty())
    this->stop_reason_ = "by request";
  ESP_LOGI(TAG, "Connection stopped: %s", this->stop_reason_.c_str());
  this->stopped_ = true;
  this->parent()->set_enabled(false);
  this->publish_status_("Stopped: " + this->stop_reason_);
}

#ifdef USE_SENSOR
void WiloBle::register_sensor(uint16_t pid, uint32_t mask, sensor::Sensor *sensor) {
  this->sensors_.push_back({pid, mask, sensor});
  if (std::find(this->pids_.begin(), this->pids_.end(), pid) == this->pids_.end())
    this->pids_.push_back(pid);
}
#endif

#ifdef USE_TEXT_SENSOR
void WiloBle::register_text_sensor(uint16_t pid, text_sensor::TextSensor *sensor) {
  this->text_sensors_.push_back({pid, sensor});
  if (std::find(this->pids_.begin(), this->pids_.end(), pid) == this->pids_.end())
    this->pids_.push_back(pid);
}
#endif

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
}

}  // namespace esphome::wilo_ble

#endif  // USE_ESP32
