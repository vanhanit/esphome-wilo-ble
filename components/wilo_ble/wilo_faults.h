#pragma once

#include "wilo_protocol.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace esphome::wilo_ble {

/// Active warnings and errors: an array of fault numbers, empty when all is well.
static constexpr uint16_t PID_FAULT_LIST = 0x0C8B;
/// Details of one fault, read with its number from the list as index.
static constexpr uint16_t PID_FAULT_DETAILS = 0x0C8C;

/// What the manual of the Stratos PICO plus calls a code on the display; nullptr if it is not listed.
inline const char *fault_name(uint32_t code) {
  switch (code) {
    case 4:
      return "undervoltage";
    case 5:
      return "overvoltage";
    case 7:
      return "generator operation";
    case 9:
      return "turbine operation";
    case 10:
      return "rotor blocked";
    case 11:
      return "dry run";
    case 20:
      return "winding too hot";
    case 21:
      return "overload";
    case 23:
      return "short circuit";
    case 25:
      return "winding or contact fault";
    case 30:
      return "module too hot";
    case 36:
      return "module defective";
    case 38:
      return "emergency operation, temperature sensor defective";
    default:
      return nullptr;
  }
}

/// The active faults with their display codes. The list only has the pump's own fault numbers;
/// the code for each is read separately.
class FaultList {
 public:
  /// Take over the list the pump sent. Details of faults that are still active are kept.
  /// Returns false if the value is not a list.
  bool update(const protocol::Value &list) {
    if (list.type != protocol::ValueType::ARRAY)
      return false;
    std::vector<Fault> faults;
    for (double item : list.items) {
      Fault fault{};
      if (item >= 0 && item < protocol::NO_INDEX) {
        fault.number = static_cast<uint16_t>(item);
        for (const auto &old : this->faults_) {
          if (old.number == fault.number)
            fault.code = old.code;
        }
      }
      faults.push_back(fault);
    }
    this->faults_ = std::move(faults);
    return true;
  }

  /// Take over the details of one fault. Ignored if they have no code.
  void set_details(uint16_t number, const protocol::Value &details) {
    const double code = details.lookup(DETAIL_CODE);
    if (!(code >= 0 && code <= 0xFFFF))
      return;
    for (auto &fault : this->faults_) {
      if (fault.number == number)
        fault.code = static_cast<uint16_t>(code);
    }
  }

  bool active() const { return !this->faults_.empty(); }

  /// Fault numbers whose code is not known yet.
  std::vector<uint16_t> without_code() const {
    std::vector<uint16_t> numbers;
    for (const auto &fault : this->faults_) {
      if (fault.number && !fault.code)
        numbers.push_back(*fault.number);
    }
    return numbers;
  }

  /// For example "E010 rotor blocked (error)", separated by commas; "OK" without faults.
  std::string describe() const {
    if (this->faults_.empty())
      return "OK";
    std::string text;
    for (const auto &fault : this->faults_) {
      if (!text.empty())
        text += ", ";
      char buf[24];
      if (fault.code) {
        snprintf(buf, sizeof(buf), "E%03u", static_cast<unsigned>(*fault.code));
        text += buf;
        if (const char *name = fault_name(*fault.code)) {
          text += " ";
          text += name;
        }
      } else if (fault.number) {
        snprintf(buf, sizeof(buf), "fault number %u", static_cast<unsigned>(*fault.number));
        text += buf;
      } else {
        text += "unknown fault";
      }
      if (fault.number)
        text += *fault.number < FIRST_WARNING ? " (error)" : " (warning)";
    }
    return text;
  }

 protected:
  /// Key of the display code in the details map.
  static constexpr int64_t DETAIL_CODE = 2;
  /// The app shows a fault of a Pico as an error below this number and as a warning from it on.
  static constexpr uint16_t FIRST_WARNING = 16;

  struct Fault {
    /// Empty if the list has something else than a number here.
    std::optional<uint16_t> number;
    std::optional<uint16_t> code;
  };
  std::vector<Fault> faults_;
};

}  // namespace esphome::wilo_ble
