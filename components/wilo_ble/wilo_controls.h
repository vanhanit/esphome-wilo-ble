#pragma once

// Entities that change pump settings: numbers, switches, selects and buttons, plus binary
// sensors for the state of maintenance actions. Each one writes the way Wilo-Assistant does
// and shows the value the pump reads back. Where each data point comes from: docs/PROTOCOL.md.

#include "esphome/core/defines.h"

#ifdef USE_ESP32

#include "wilo_ble.h"
#include "wilo_faults.h"

#ifdef USE_NUMBER
#include "esphome/components/number/number.h"
#endif
#ifdef USE_SWITCH
#include "esphome/components/switch/switch.h"
#endif
#ifdef USE_SELECT
#include "esphome/components/select/select.h"
#include "esphome/core/controller_registry.h"
#endif
#ifdef USE_BUTTON
#include "esphome/components/button/button.h"
#endif
#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif

#include <algorithm>
#include <cmath>
#include <vector>

namespace esphome::wilo_ble {

#ifdef USE_SELECT
/// A select has no value for "unknown": drop the state and tell the clients.
inline void invalidate_select(select::Select *select) {
  select->set_has_state(false);
#if defined(USE_CONTROLLER_REGISTRY)
  ControllerRegistry::notify_select_update(select);
#endif
}
#endif

/// Data points shared by several entities.
static constexpr uint16_t PID_SETPOINT = 0x0079;
static constexpr uint16_t PID_SETPOINT_MIN = 0x06F5;
static constexpr uint16_t PID_SETPOINT_MAX = 0x06F6;
static constexpr uint16_t PID_SETPOINT_SCALE = 0x06F7;
static constexpr uint16_t PID_SPEED_STEPS = 0x06E7;
/// Control function ID of constant speed on a Pico; its setpoint is kept under this index.
static constexpr uint16_t CFID_SPEED = 27;
/// The setpoint is a fraction of the scale, 16384 being the whole scale.
static constexpr double SETPOINT_FULL = 16384.0;

#ifdef USE_NUMBER
/// A number scaled like a sensor. Optionally two more data points give its limits, in the same
/// scaling; the new limits reach Home Assistant when it next connects to the device.
class WiloNumber : public number::Number, public Parented<WiloBle> {
 public:
  void configure(protocol::Key key, const protocol::Scaling &scaling) {
    this->key_ = key;
    this->scaling_ = scaling;
    this->parent_->add_listener(key, [this](const protocol::Value &value) {
      double scaled = protocol::scale_value(value, this->scaling_);
      // A real pump reports 0xFFFF for a setting without a value, such as the multiplier in Dynamic Adapt plus.
      if (value.u == 0xFFFF && scaled > this->traits.get_max_value())
        scaled = NAN;
      this->publish_state(static_cast<float>(scaled));
    });
    this->parent_->add_unavailable_listener([this]() { this->publish_state(NAN); });
  }

  void set_limit_keys(protocol::Key min_key, protocol::Key max_key) {
    this->parent_->add_listener(min_key, [this](const protocol::Value &value) {
      double scaled = protocol::scale_value(value, this->scaling_);
      if (!std::isnan(scaled))
        this->traits.set_min_value(static_cast<float>(scaled));
    }, Poll::STATIC);
    this->parent_->add_listener(max_key, [this](const protocol::Value &value) {
      double scaled = protocol::scale_value(value, this->scaling_);
      if (!std::isnan(scaled))
        this->traits.set_max_value(static_cast<float>(scaled));
    }, Poll::STATIC);
  }

 protected:
  void control(float value) override {
    value = std::clamp(value, this->traits.get_min_value(), this->traits.get_max_value());
    // The state follows from the read-back; if the write is not sent, show the old value again.
    if (!this->parent_->write_parameter(this->key_, protocol::unscale_value(value, this->scaling_)))
      this->publish_state(this->state);
  }

  protocol::Key key_{0};
  protocol::Scaling scaling_;
};

/// The PIN the pump shows. Sent as soon as the pump asks for it (or at once if it is waiting);
/// with remember it is kept and sent on every connection. The state shows the PIN last entered.
class WiloPinNumber : public number::Number, public Component, public Parented<WiloBle> {
 public:
  void set_remember(bool remember) { this->remember_ = remember; }
  void setup() override {
    auto pin = this->parent_->stored_pin();
    if (this->remember_ && pin.has_value())
      this->publish_state(*pin);
  }
  float get_setup_priority() const override { return setup_priority::LATE; }

 protected:
  void control(float value) override {
    if (std::isnan(value))
      return;
    uint32_t pin = static_cast<uint32_t>(std::lround(value));
    if (this->parent_->submit_user_pin(pin, this->remember_))
      this->publish_state(static_cast<float>(pin));
  }

  bool remember_{false};
};

/// How often the component reads live values (update_interval) or settings (settings_interval),
/// in seconds, adjustable from Home Assistant. The value is kept in flash; the YAML value is
/// the default.
class WiloIntervalNumber : public number::Number, public Component, public Parented<WiloBle> {
 public:
  void set_settings(bool settings) { this->settings_ = settings; }
  void setup() override {
    float seconds = (this->settings_ ? this->parent_->get_settings_interval() : this->parent_->get_update_interval()) /
                    1000.0f;
    this->pref_ = this->make_entity_preference<float>();
    float stored;
    if (this->pref_.load(&stored) && stored >= this->traits.get_min_value() && stored <= this->traits.get_max_value()) {
      seconds = stored;
      this->apply_(seconds);
    }
    this->publish_state(seconds);
  }
  float get_setup_priority() const override { return setup_priority::LATE; }

 protected:
  void control(float value) override {
    if (std::isnan(value))
      return;
    value = std::min(std::max(value, this->traits.get_min_value()), this->traits.get_max_value());
    this->apply_(value);
    this->pref_.save(&value);
    this->publish_state(value);
  }
  void apply_(float seconds) {
    uint32_t ms = static_cast<uint32_t>(std::lround(seconds * 1000.0f));
    if (this->settings_) {
      this->parent_->set_settings_interval(ms);
    } else {
      this->parent_->set_live_interval(ms);
    }
  }

  bool settings_{false};
  ESPPreferenceObject pref_;
};

/// The setpoint of the pressure control modes, in the unit of the pump's scale (metres on a
/// Pico), as the app shows it. Scale and limits are maps from basic control mode to a value;
/// the entry for the active mode applies. A fixed scale can be configured instead.
class WiloSetpointNumber : public number::Number, public Parented<WiloBle> {
 public:
  void set_fixed_scale(float scale) { this->fixed_scale_ = scale; }

  void configure() {
    this->parent_->add_listener(PID_BASIC_MODE, [this](const protocol::Value &value) {
      if (value.type == protocol::ValueType::UNSIGNED)
        this->mode_ = static_cast<int64_t>(value.u);
      this->update_();
    });
    auto map_listener = [this](protocol::Value *target) {
      return [this, target](const protocol::Value &value) {
        if (value.type == protocol::ValueType::MAP) {
          *target = value;
          this->update_();
        }
      };
    };
    // Limits and scale per control mode: they belong to the pump model.
    this->parent_->add_listener(PID_SETPOINT_SCALE, map_listener(&this->scale_map_), Poll::STATIC);
    this->parent_->add_listener(PID_SETPOINT_MIN, map_listener(&this->min_map_), Poll::STATIC);
    this->parent_->add_listener(PID_SETPOINT_MAX, map_listener(&this->max_map_), Poll::STATIC);
    this->parent_->add_listener(PID_SETPOINT, [this](const protocol::Value &value) {
      if (value.type == protocol::ValueType::UNSIGNED && value.u != protocol::VALUE_NOT_AVAILABLE) {
        this->raw_ = static_cast<double>(value.u);
        this->update_();
      }
    });
    this->parent_->add_unavailable_listener([this]() {
      this->mode_ = -1;
      this->raw_ = NAN;
      this->publish_state(NAN);
    });
  }

 protected:
  /// Dynamic Adapt plus: the pump finds the pressure itself, and the app offers no setpoint. What a
  /// real pump still reports there comes out as 0.
  static constexpr int64_t MODE_DYNAMIC_ADAPT_PLUS = 40;

  /// Scale of the active mode; NAN until known, and in modes without a setpoint, such as constant speed.
  /// The app falls back to 1 there, but a value written with that would be far off.
  double scale_() const {
    if (this->mode_ == MODE_DYNAMIC_ADAPT_PLUS)
      return NAN;
    if (!std::isnan(this->fixed_scale_))
      return this->fixed_scale_;
    if (this->mode_ < 0 || this->scale_map_.type != protocol::ValueType::MAP)
      return NAN;
    return this->scale_map_.lookup(this->mode_);
  }

  void update_() {
    double scale = this->scale_();
    if (this->mode_ < 0)
      return;
    if (std::isnan(scale)) {
      if (this->has_state())
        this->publish_state(NAN);
      return;
    }
    double low = this->min_map_.lookup(this->mode_);
    double high = this->max_map_.lookup(this->mode_);
    if (!std::isnan(low))
      this->traits.set_min_value(static_cast<float>(low / SETPOINT_FULL * scale));
    if (!std::isnan(high))
      this->traits.set_max_value(static_cast<float>(high / SETPOINT_FULL * scale));
    if (!std::isnan(this->raw_))
      this->publish_state(static_cast<float>(this->raw_ / SETPOINT_FULL * scale));
  }

  void control(float value) override {
    double scale = this->scale_();
    if (std::isnan(scale) || scale <= 0) {
      ESP_LOGW("wilo_ble", "Setpoint not written: the pump gave no setpoint scale for the active control mode");
      this->publish_state(this->state);
      return;
    }
    value = std::clamp(value, this->traits.get_min_value(), this->traits.get_max_value());
    uint32_t raw = static_cast<uint32_t>(std::lround(std::clamp(value / scale * SETPOINT_FULL, 0.0, SETPOINT_FULL)));
    if (!this->parent_->write_parameter(PID_SETPOINT, raw))
      this->publish_state(this->state);
  }

  float fixed_scale_{NAN};
  int64_t mode_{-1};
  double raw_{NAN};
  protocol::Value scale_map_;
  protocol::Value min_map_;
  protocol::Value max_map_;
};
#endif

#ifdef USE_SWITCH
class WiloSwitch : public switch_::Switch, public Parented<WiloBle> {
 public:
  void configure(protocol::Key key, uint8_t on_value, uint8_t off_value) {
    this->key_ = key;
    this->on_value_ = on_value;
    this->off_value_ = off_value;
    this->parent_->add_listener(key, [this](const protocol::Value &value) {
      if (value.type == protocol::ValueType::UNSIGNED)
        this->publish_state(protocol::is_on(value, this->on_value_));
    });
  }

 protected:
  void write_state(bool state) override {
    if (!this->parent_->write_parameter(this->key_, state ? this->on_value_ : this->off_value_))
      this->publish_state(this->state);
  }

  protocol::Key key_{0};
  uint8_t on_value_{1};
  uint8_t off_value_{0};
};
#endif

#ifdef USE_SWITCH
/// Connects to the pump while on and disconnects while off. The component also turns it off
/// when it stops by itself, e.g. after a refused PIN; turning it on again tries once more.
class WiloConnectionSwitch : public switch_::Switch, public Component, public Parented<WiloBle> {
 public:
  void setup() override {
    this->parent_->add_enabled_listener([this](bool enabled) { this->publish_state(enabled); });
    bool on = this->get_initial_state_with_restore_mode().value_or(true);
    if (on) {
      this->publish_state(this->parent_->is_enabled());
    } else {
      this->parent_->stop();
    }
  }
  // Before the BLE client gets to connect in loop().
  float get_setup_priority() const override { return setup_priority::DATA - 1.0f; }

 protected:
  void write_state(bool state) override {
    if (state) {
      this->parent_->start();
    } else {
      this->parent_->stop();
    }
  }
};
#endif

#ifdef USE_SELECT
/// Control mode of a Stratos PICO: a pair of basic control mode (0001) and installation (0bc6).
/// The app writes the basic control mode first, then the installation.
class WiloControlModeSelect : public select::Select, public Parented<WiloBle> {
 public:
  /// Same order as the options given to the select.
  void add_mode(uint32_t basic_mode, uint32_t installation) { this->modes_.push_back({basic_mode, installation}); }

  void configure() {
    this->parent_->add_listener(PID_BASIC_MODE, [this](const protocol::Value &value) {
      this->basic_mode_ = value.type == protocol::ValueType::UNSIGNED ? static_cast<int64_t>(value.u) : -1;
      this->publish_mode_();
    });
    this->parent_->add_listener(PID_INSTALLATION, [this](const protocol::Value &value) {
      this->installation_ = value.type == protocol::ValueType::UNSIGNED ? static_cast<int64_t>(value.u) : -1;
      this->publish_mode_();
    });
    this->parent_->add_unavailable_listener([this]() {
      this->basic_mode_ = this->installation_ = -1;
      invalidate_select(this);
    });
  }

 protected:
  struct Mode {
    uint32_t basic_mode;
    uint32_t installation;
  };

  void control(size_t index) override {
    if (index >= this->modes_.size())
      return;
    const Mode &mode = this->modes_[index];
    if (!this->parent_->write_parameter(PID_BASIC_MODE, mode.basic_mode) ||
        !this->parent_->write_parameter(PID_INSTALLATION, mode.installation))
      this->publish_mode_();
  }

  void publish_mode_() {
    for (size_t i = 0; i < this->modes_.size(); i++) {
      if (this->modes_[i].basic_mode == this->basic_mode_ && this->modes_[i].installation == this->installation_) {
        this->publish_state(i);
        return;
      }
    }
  }

  std::vector<Mode> modes_;
  int64_t basic_mode_{-1};
  int64_t installation_{-1};
};

/// Speed I, II or III in constant speed mode. The pump lists the three speeds in 06e7; the
/// setpoint of constant speed is kept under index 27 and holds one of them. Like the app, a
/// value up to the first speed counts as I and up to the second as II.
class WiloSpeedStepSelect : public select::Select, public Parented<WiloBle> {
 public:
  void configure() {
    this->parent_->add_listener(PID_SPEED_STEPS, [this](const protocol::Value &value) {
      if (value.type != protocol::ValueType::ARRAY || value.items.size() < 3)
        return;
      this->steps_ = value.items;
      this->publish_step_();
    }, Poll::STATIC);
    this->parent_->add_listener(protocol::make_key(PID_SETPOINT, CFID_SPEED), [this](const protocol::Value &value) {
      if (value.type == protocol::ValueType::UNSIGNED) {
        this->setpoint_ = static_cast<double>(value.u);
        this->publish_step_();
      }
    });
    this->parent_->add_unavailable_listener([this]() {
      this->setpoint_ = NAN;
      invalidate_select(this);
    });
  }

 protected:
  void control(size_t index) override {
    if (index >= 3 || this->steps_.size() < 3 || std::isnan(this->steps_[index]) || this->steps_[index] < 0) {
      ESP_LOGW("wilo_ble", "Speed step not written: the pump's speed steps are not known yet");
      this->publish_step_();
      return;
    }
    uint32_t raw = static_cast<uint32_t>(std::lround(this->steps_[index]));
    if (!this->parent_->write_parameter(protocol::make_key(PID_SETPOINT, CFID_SPEED), raw))
      this->publish_step_();
  }

  void publish_step_() {
    if (this->steps_.size() < 3 || std::isnan(this->setpoint_))
      return;
    size_t step = this->setpoint_ <= this->steps_[0] ? 0 : (this->setpoint_ <= this->steps_[1] ? 1 : 2);
    this->publish_state(step);
  }

  std::vector<double> steps_;
  double setpoint_{NAN};
};
#endif

#ifdef USE_BUTTON
class WiloButton : public button::Button, public Parented<WiloBle> {
 public:
  void configure(protocol::Key key, uint32_t value) {
    this->key_ = key;
    this->value_ = value;
  }

 protected:
  void press_action() override { this->parent_->write_parameter(this->key_, this->value_, false); }

  protocol::Key key_{0};
  uint32_t value_{0};
};
#endif

#ifdef USE_BINARY_SENSOR
class WiloBinarySensor : public binary_sensor::BinarySensor, public Parented<WiloBle> {
 public:
  void configure(protocol::Key key, uint8_t on_value) {
    this->on_value_ = on_value;
    this->parent_->add_listener(key, [this](const protocol::Value &value) {
      if (value.type == protocol::ValueType::UNSIGNED)
        this->publish_state(protocol::is_on(value, this->on_value_));
    }, Poll::LIVE);
    this->parent_->add_unavailable_listener([this]() { this->invalidate_state(); });
  }

 protected:
  uint8_t on_value_{1};
};

/// On while the pump reports a warning or an error.
class WiloFaultBinarySensor : public binary_sensor::BinarySensor, public Parented<WiloBle> {
 public:
  void configure() {
    this->parent_->add_listener(PID_FAULT_LIST, [this](const protocol::Value &value) {
      if (value.type == protocol::ValueType::ARRAY)
        this->publish_state(!value.items.empty());
    }, Poll::LIVE);
    this->parent_->add_unavailable_listener([this]() { this->invalidate_state(); });
  }
};
#endif

#ifdef USE_TEXT_SENSOR
/// The active warnings and errors with the codes the pump shows on its display.
class WiloFaultTextSensor : public text_sensor::TextSensor, public Parented<WiloBle> {
 public:
  void configure() {
    this->parent_->add_listener(PID_FAULT_LIST, [this](const protocol::Value &value) {
      if (!this->faults_.update(value))
        return;
      bool reading = false;
      for (uint16_t number : this->faults_.without_code())
        reading |= this->parent_->read_parameter(protocol::make_key(PID_FAULT_DETAILS, number));
      // With details on their way, the text is published when they are here.
      if (!reading)
        this->publish_();
    }, Poll::LIVE);
    this->parent_->add_index_listener(PID_FAULT_DETAILS, [this](uint16_t number, const protocol::Value &value) {
      this->faults_.set_details(number, value);
      this->publish_();
    });
    // Home Assistant reads this text as "no value", so an old fault does not stay visible.
    this->parent_->add_unavailable_listener([this]() { this->publish_state("unknown"); });
  }

 protected:
  void publish_() {
    std::string text = this->faults_.describe();
    if (!this->has_state() || this->state != text)
      this->publish_state(text);
  }

  FaultList faults_;
};
#endif

}  // namespace esphome::wilo_ble

#endif  // USE_ESP32
