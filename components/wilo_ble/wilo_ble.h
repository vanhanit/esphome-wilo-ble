#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "esphome/components/ble_client/ble_client.h"
#include "esphome/components/esp32_ble_tracker/esp32_ble_tracker.h"
#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

#include "wilo_session.h"

#include <string>
#include <vector>

namespace esphome::wilo_ble {

namespace espbt = esphome::esp32_ble_tracker;

/// Reads a Wilo pump through the Wilo-Smart Connect module BT.
class WiloBle : public PollingComponent, public ble_client::BLEClientNode {
 public:
  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t *param) override;

  void set_node_id(uint32_t node_id) { this->session_config_.node_id = node_id; }
  void set_handshake_timeout(uint32_t ms) { this->session_config_.handshake_timeout_ms = ms; }
  void set_pin_timeout(uint32_t ms) { this->session_config_.pin_timeout_ms = ms; }
  void set_request_timeout(uint32_t ms) { this->session_config_.request_timeout_ms = ms; }
  void set_max_connection_attempts(uint8_t attempts) { this->max_connection_attempts_ = attempts; }

#ifdef USE_SENSOR
  void register_sensor(uint16_t pid, uint32_t mask, sensor::Sensor *sensor);
#endif
#ifdef USE_TEXT_SENSOR
  void register_text_sensor(uint16_t pid, text_sensor::TextSensor *sensor);
  void set_status_text_sensor(text_sensor::TextSensor *sensor) { this->status_sensor_ = sensor; }
#endif

  /// Send the PIN shown on the pump display. Only accepted while the pump is waiting for it.
  bool send_pin(uint32_t pin);
  /// Allow the BLE client to (re)connect.
  void start();
  /// Disconnect and stay disconnected until start() is called.
  void stop();

  SessionState state() const { return this->session_.state(); }

 protected:
  bool write_frame_(const std::vector<uint8_t> &frame);
  void on_state_(SessionState state);
  void on_value_(uint16_t pid, const protocol::Value &value);
  void on_failure_(const std::string &reason);
  void begin_session_();
  void clear_handles_();
  void publish_status_(const std::string &status);
  void publish_unavailable_();

  Session session_;
  SessionConfig session_config_;
  uint16_t write_handle_{0};
  uint16_t notify_handle_{0};
  esp_gatt_write_type_t write_type_{ESP_GATT_WRITE_TYPE_RSP};
  bool waiting_for_cccd_{false};
  uint32_t notify_registered_at_{0};
  uint8_t max_connection_attempts_{3};
  uint8_t failed_attempts_{0};
  bool stopped_{false};
  std::string stop_reason_;

  std::vector<uint16_t> pids_;
#ifdef USE_SENSOR
  struct SensorEntry {
    uint16_t pid;
    uint32_t mask;
    sensor::Sensor *sensor;
  };
  std::vector<SensorEntry> sensors_;
#endif
#ifdef USE_TEXT_SENSOR
  struct TextSensorEntry {
    uint16_t pid;
    text_sensor::TextSensor *sensor;
  };
  std::vector<TextSensorEntry> text_sensors_;
  text_sensor::TextSensor *status_sensor_{nullptr};
#endif
};

template<typename... Ts> class SendPinAction : public Action<Ts...>, public Parented<WiloBle> {
 public:
  TEMPLATABLE_VALUE(uint32_t, pin)
  void play(const Ts &...x) override { this->parent_->send_pin(this->pin_.value(x...)); }
};

template<typename... Ts> class ConnectAction : public Action<Ts...>, public Parented<WiloBle> {
 public:
  void play(const Ts &...x) override { this->parent_->start(); }
};

template<typename... Ts> class DisconnectAction : public Action<Ts...>, public Parented<WiloBle> {
 public:
  void play(const Ts &...x) override { this->parent_->stop(); }
};

}  // namespace esphome::wilo_ble

#endif  // USE_ESP32
