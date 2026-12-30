#pragma once

// Lists the Wilo modules in range, to find the address that ble_client needs.

#include "esphome/core/defines.h"

#if defined(USE_ESP32) && defined(USE_TEXT_SENSOR)

#include "esphome/components/esp32_ble_tracker/esp32_ble_tracker.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/component.h"

#include <string>
#include <vector>

namespace esphome::wilo_ble {

/// The state is one entry per module: "address name (type, signal)". A module that has not been
/// heard for a while is dropped; that includes one that is connected, as it stops advertising.
class WiloNearbySensor : public text_sensor::TextSensor,
                         public Component,
                         public esp32_ble_tracker::ESPBTDeviceListener {
 public:
  void setup() override;
  bool parse_device(const esp32_ble_tracker::ESPBTDevice &device) override;

 protected:
  struct Module {
    uint64_t address;
    std::string address_str;
    std::string name;
    uint32_t pump_type;
    int rssi;
    uint32_t seen_at;
  };
  void publish_();

  std::vector<Module> modules_;
};

}  // namespace esphome::wilo_ble

#endif
