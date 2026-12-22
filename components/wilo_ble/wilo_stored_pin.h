#pragma once

// Decides when the PIN from the configuration may be sent without the user.
// Pure C++ (no ESPHome/ESP-IDF) so it can be unit-tested on a host.
//
// The pump blocks itself after several wrong PINs. The outcome of each attempt is therefore
// kept in a record that survives a reboot: a wrong PIN is sent once, not once per reboot.

#include <cstdint>

namespace esphome::wilo_ble {

/// Saved to flash.
struct StoredPinRecord {
  uint16_t pin;
  /// Attempts since the pump last accepted the PIN, or REFUSED.
  uint8_t unconfirmed;
  /// REMEMBERED: the PIN was entered by the user and is kept instead of one from the configuration.
  uint8_t source;
};

class StoredPin {
 public:
  static constexpr uint8_t REFUSED = 0xFF;
  static constexpr uint8_t FROM_CONFIG = 0;
  static constexpr uint8_t REMEMBERED = 1;
  /// The link can drop before the pump answers. Allow few of these, as each may have been a wrong PIN.
  static constexpr uint8_t MAX_UNCONFIRMED = 2;

  void configure(uint16_t pin) {
    this->configured_ = true;
    this->record_ = {pin, 0, 0};
  }
  /// A PIN the user entered to keep: replaces the configured one and starts with no attempts.
  void remember(uint16_t pin) {
    this->configured_ = true;
    this->record_ = {pin, 0, REMEMBERED};
  }
  /// Continue from a saved record. A record of another PIN is ignored, unless no PIN is
  /// configured and the record holds one the user asked to keep.
  void restore(const StoredPinRecord &record) {
    if (!this->configured_ && record.source == REMEMBERED && record.pin <= 9999) {
      this->configured_ = true;
      this->record_ = record;
      return;
    }
    if (this->configured_ && record.pin == this->record_.pin)
      this->record_.unconfirmed = record.unconfirmed;
  }

  bool is_configured() const { return this->configured_; }
  bool may_send() const { return this->configured_ && this->record_.unconfirmed < MAX_UNCONFIRMED; }
  uint16_t pin() const { return this->record_.pin; }
  const StoredPinRecord &record() const { return this->record_; }

  /// Call and save the record before the PIN is sent.
  void on_sending() {
    if (this->record_.unconfirmed < MAX_UNCONFIRMED)
      this->record_.unconfirmed++;
  }
  void on_accepted() { this->record_.unconfirmed = 0; }
  void on_refused() { this->record_.unconfirmed = REFUSED; }
  /// The user asked to connect again.
  void allow_again() { this->record_.unconfirmed = 0; }

 protected:
  bool configured_{false};
  StoredPinRecord record_{};
};

}  // namespace esphome::wilo_ble
