#include "wilo_nearby.h"

#if defined(USE_ESP32) && defined(USE_TEXT_SENSOR)

#include "wilo_protocol.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>

namespace esphome::wilo_ble {

static const char *const TAG = "wilo_ble.nearby";

static const uint32_t FORGET_AFTER_MS = 5 * 60 * 1000;
/// Home Assistant does not accept longer states.
static const size_t MAX_STATE_LEN = 255;

void WiloNearbySensor::setup() {
  this->publish_();
  this->set_interval(30000, [this]() {
    const uint32_t now = millis();
    const size_t before = this->modules_.size();
    this->modules_.erase(std::remove_if(this->modules_.begin(), this->modules_.end(),
                                        [now](const Module &m) { return now - m.seen_at > FORGET_AFTER_MS; }),
                         this->modules_.end());
    if (this->modules_.size() != before)
      this->publish_();
  });
}

bool WiloNearbySensor::parse_device(const esp32_ble_tracker::ESPBTDevice &device) {
  const uint64_t address = device.address_uint64();
  auto it = std::find_if(this->modules_.begin(), this->modules_.end(),
                         [address](const Module &m) { return m.address == address; });
  // The module pads its name with zero bytes.
  std::string name(device.get_name().c_str(), device.get_name().size());
  name.resize(std::min(name.find('\0'), name.size()));
  const auto company = esp32_ble_tracker::ESPBTUUID::from_uint16(protocol::COMPANY_ID);
  for (const auto &data : device.get_manufacturer_datas()) {
    if (it != this->modules_.end() || !(data.uuid == company))
      continue;
    char address_str[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
    const auto ad = protocol::parse_advertisement({data.data.begin(), data.data.end()});
    this->modules_.push_back(
        {address, device.address_str_to(address_str), name, ad.pump_type, device.get_rssi(), millis()});
    ESP_LOGI(TAG, "Found %s \"%s\", signal %d dBm, article %" PRIu32 ", pump type %" PRIu32, address_str,
             name.c_str(), device.get_rssi(), ad.article, ad.pump_type);
    this->publish_();
    return true;
  }
  if (it == this->modules_.end())
    return false;
  it->seen_at = millis();
  it->rssi = device.get_rssi();
  // The name can come in a separate packet.
  if (!name.empty() && name != it->name) {
    it->name = name;
    this->publish_();
  }
  return true;
}

void WiloNearbySensor::publish_() {
  // Nearest first. The signal is from the last change of the list; updating it all the time would
  // only fill the history.
  std::sort(this->modules_.begin(), this->modules_.end(), [](const Module &a, const Module &b) { return a.rssi > b.rssi; });
  std::string state;
  for (const auto &m : this->modules_) {
    std::string entry = m.address_str;
    if (!m.name.empty())
      entry += " " + m.name;
    char details[32];
    snprintf(details, sizeof(details), " (%s%d dBm)",
             m.pump_type == 1 ? "Pico, " : (m.pump_type == 2 ? "Pico-Z, " : ""), m.rssi);
    entry += details;
    if (state.size() + entry.size() + 2 > MAX_STATE_LEN)
      break;
    if (!state.empty())
      state += "; ";
    state += entry;
  }
  this->publish_state(state.empty() ? "None found" : state);
}

}  // namespace esphome::wilo_ble

#endif
