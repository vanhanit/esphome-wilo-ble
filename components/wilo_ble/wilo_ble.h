#pragma once

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "esphome/components/ble_client/ble_client.h"
#include "esphome/components/esp32_ble_tracker/esp32_ble_tracker.h"
#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/preferences.h"

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

#include "wilo_session.h"
#include "wilo_stored_pin.h"

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

namespace esphome::wilo_ble {

namespace espbt = esphome::esp32_ble_tracker;

/// The control mode is this pair; other settings, such as the setpoint, belong to a mode.
static constexpr uint16_t PID_BASIC_MODE = 0x0001;
static constexpr uint16_t PID_INSTALLATION = 0x0BC6;

/// How often a parameter is read. All of them are read once right after connecting.
enum class Poll : uint8_t {
  /// Measurements and states: every update_interval.
  LIVE = 0,
  /// Settings that change only when someone changes them: every settings_interval.
  SETTING = 1,
  /// Identity and limits: only right after connecting.
  STATIC = 2,
};

/// Reads and adjusts a Wilo pump through the Wilo-Smart Connect module BT.
class WiloBle : public PollingComponent, public ble_client::BLEClientNode {
 public:
  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                           esp_ble_gattc_cb_param_t *param) override;

  void set_handshake_timeout(uint32_t ms) { this->session_config_.handshake_timeout_ms = ms; }
  void set_pin_timeout(uint32_t ms) { this->session_config_.pin_timeout_ms = ms; }
  void set_request_timeout(uint32_t ms) { this->session_config_.request_timeout_ms = ms; }
  /// PIN to send whenever the module asks for one; for modules with "Dynamic PIN" turned off.
  void set_pin(uint16_t pin) { this->stored_pin_.configure(pin); }
  void set_max_connection_attempts(uint8_t attempts) { this->max_connection_attempts_ = attempts; }
  void set_settings_interval(uint32_t ms) { this->settings_interval_ms_ = ms; }
  /// Scan for Bluetooth devices only while looking for the module; scanning keeps the radio on.
  void set_pause_scan(bool pause) { this->pause_scan_ = pause; }
  uint32_t get_settings_interval() const { return this->settings_interval_ms_; }
  /// Change how often live values are read, also while running.
  void set_live_interval(uint32_t ms) {
    this->set_update_interval(ms);
    this->stop_poller();
    this->start_poller();
  }
  /// Poll `key` this often, whatever the entities that show it registered it with.
  void set_poll(protocol::Key key, Poll poll);

#ifdef USE_SENSOR
  void register_sensor(protocol::Key key, const protocol::Scaling &scaling, sensor::Sensor *sensor,
                       Poll poll = Poll::LIVE);
#endif
#ifdef USE_TEXT_SENSOR
  void register_text_sensor(protocol::Key key, text_sensor::TextSensor *sensor, bool version_format = false,
                            Poll poll = Poll::STATIC);
  void set_status_text_sensor(text_sensor::TextSensor *sensor) { this->status_sensor_ = sensor; }
#endif
#ifdef USE_SENSOR
  /// Publishes the most parameters the pump has answered in one request.
  void set_batch_size_sensor(sensor::Sensor *sensor) { this->batch_size_sensor_ = sensor; }
#endif

  using Listener = std::function<void(const protocol::Value &value)>;
  /// Call `listener` with every value read from `key`, and poll `key` at least as often as `poll`.
  void add_listener(protocol::Key key, Listener listener, Poll poll = Poll::SETTING);
  /// Call `listener` with every value read from `pid` with an index.
  using IndexListener = std::function<void(uint16_t index, const protocol::Value &value)>;
  void add_index_listener(uint16_t pid, IndexListener listener) {
    this->index_listeners_.push_back({pid, std::move(listener)});
  }
  /// Read `key` once, outside the polling. Returns false unless connected, or if the pump refused
  /// the parameter before on this connection.
  bool read_parameter(protocol::Key key);
  /// Call `listener` when the connection is lost, so an entity does not go on showing old values.
  void add_unavailable_listener(std::function<void()> listener) {
    this->unavailable_listeners_.push_back(std::move(listener));
  }
  /// Write an unsigned integer to a parameter, the way the app does. The parameter is read
  /// back once the pump confirms it, which updates every entity that shows it.
  /// Returns false unless connected.
  bool write_parameter(protocol::Key key, uint32_t value, bool read_back = true);

  /// Send the PIN shown on the pump display. Only accepted while the pump is waiting for it.
  bool send_pin(uint32_t pin);
  /// A PIN the user entered: sent now if the pump is waiting for one, otherwise when it next
  /// asks, once. With remember it is kept in flash and sent whenever the pump asks, like `pin`
  /// (for modules with "Dynamic PIN" off). A refused PIN is never sent again by itself.
  bool submit_user_pin(uint32_t pin, bool remember);
  /// The PIN kept in flash or configured, if any.
  optional<uint16_t> stored_pin() const {
    return this->stored_pin_.is_configured() ? optional<uint16_t>(this->stored_pin_.pin()) : nullopt;
  }
  /// Whether the component is allowed to connect: false after stop() until start().
  bool is_enabled() const { return !this->stopped_; }
  /// Called with true on start() and false on stop(), also when the component stops by itself.
  void add_enabled_listener(std::function<void(bool)> listener) {
    this->enabled_listeners_.push_back(std::move(listener));
  }
  /// Allow the BLE client to (re)connect.
  void start();
  /// Disconnect and stay disconnected until start() is called.
  void stop();

  SessionState state() const { return this->session_.state(); }

 protected:
  bool write_frame_(const std::vector<uint8_t> &frame);
  void on_state_(SessionState state);
  void on_value_(protocol::Key key, const protocol::Value &value);
  void on_error_(protocol::Key key, uint8_t code);
  void on_failure_(FailureKind kind, const std::string &reason);
  void on_written_(protocol::Key key, uint32_t value);
  void on_write_failed_(protocol::Key key, uint8_t code);
  void add_key_(protocol::Key key, Poll poll);
  unsigned count_keys_(Poll poll) const {
    return static_cast<unsigned>(std::count_if(this->keys_.begin(), this->keys_.end(),
                                               [poll](const KeyEntry &e) { return e.poll == poll; }));
  }
  /// Subscribe to the next characteristic, or grant the first credits when all are done.
  void subscribe_next_();
  void write_subscription_();
  void on_subscription_written_(esp_gatt_status_t status);
  void write_credit_(uint8_t value);
  void write_next_setup_credit_();
  void on_credit_written_(esp_gatt_status_t status);
  /// Switch to encrypted writes after the module asked for it. Returns false if that was already tried.
  bool require_encryption_();
  void begin_session_();
  void clear_handles_();
  void start_();
  void disable_(const std::string &status);
  /// With pause_scan, stop the scan when there is nothing to look for and start it when there is.
  void update_scan_();
  /// Send the configured PIN if the rules in StoredPin allow it.
  bool send_stored_pin_();
  void save_stored_pin_();
  void publish_status_(const std::string &status);
  void publish_unavailable_();

  Session session_;
  SessionConfig session_config_;
  enum class SetupStep : uint8_t { NONE, SUBSCRIBE, CREDITS };
  struct Subscription {
    uint16_t handle;
    uint16_t cccd_value;
    uint16_t cccd_handle;
  };

  SetupStep setup_step_{SetupStep::NONE};
  /// Subscribed and credited: the session has started on this connection.
  bool setup_done_{false};
  uint32_t setup_deadline_{0};
  std::vector<Subscription> subscriptions_;
  size_t setup_index_{0};
  uint16_t write_handle_{0};
  uint16_t notify_handle_{0};
  uint16_t credit_handle_{0};
  uint16_t module_credit_handle_{0};
  esp_gatt_write_type_t write_type_{ESP_GATT_WRITE_TYPE_RSP};
  esp_gatt_auth_req_t auth_req_{ESP_GATT_AUTH_REQ_NONE};
  uint8_t max_connection_attempts_{3};
  uint8_t failed_attempts_{0};
  bool stopped_{false};
  bool pairing_failed_{false};
  /// The module stayed silent on an unencrypted link: pair on the next connection.
  bool encrypt_next_{false};
  bool retry_scheduled_{false};
  bool pause_scan_{false};
  bool scanning_{true};
  uint32_t retry_at_{0};
  StoredPin stored_pin_;
  bool stored_pin_sent_{false};
  /// A PIN entered for the next prompt only.
  optional<uint16_t> pending_pin_;
  std::vector<std::function<void(bool)>> enabled_listeners_;
  ESPPreferenceObject stored_pin_pref_;
  /// The multi-read size found for this module, so it is not searched for after every boot.
  struct BatchRecord {
    uint8_t good;
    uint8_t bad;
  };
  ESPPreferenceObject batch_pref_;
  BatchRecord saved_batch_{0, 0};
  void publish_batch_size_();
  /// Store the search's limits whenever the largest answered size changed, so a reboot
  /// continues from there instead of from the last finished search.
  void save_batch_limits_();
  std::string stop_reason_;

  struct KeyEntry {
    protocol::Key key;
    Poll poll;
    /// Set by set_poll: registrations no longer change it.
    bool fixed;
  };
  std::vector<KeyEntry> keys_;
  uint32_t settings_interval_ms_{60000};
  uint32_t settings_read_at_{0};
  /// Read every parameter at the next update: set on connecting.
  bool snapshot_due_{false};
  /// Read the settings again without waiting for the interval: set after a control mode change.
  bool settings_due_{false};
  size_t logged_batch_size_{protocol::MAX_MULTI_READ};
  uint8_t published_batch_good_{0};
  std::vector<protocol::Key> refused_keys_;
  struct ListenerEntry {
    protocol::Key key;
    Listener listener;
  };
  std::vector<ListenerEntry> listeners_;
  struct IndexListenerEntry {
    uint16_t pid;
    IndexListener listener;
  };
  std::vector<IndexListenerEntry> index_listeners_;
  std::vector<std::function<void()>> unavailable_listeners_;
#ifdef USE_SENSOR
  struct SensorEntry {
    protocol::Key key;
    protocol::Scaling scaling;
    sensor::Sensor *sensor;
  };
  std::vector<SensorEntry> sensors_;
  sensor::Sensor *batch_size_sensor_{nullptr};
#endif
#ifdef USE_TEXT_SENSOR
  struct TextSensorEntry {
    protocol::Key key;
    text_sensor::TextSensor *sensor;
    bool version_format;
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
