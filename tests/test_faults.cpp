// Host tests for the active faults and their display codes.

#include "test_util.h"
#include "wilo_faults.h"

using namespace esphome::wilo_ble;
using namespace esphome::wilo_ble::protocol;
using namespace wilo_test;

namespace {

Value cbor(const std::string &text) {
  Bytes data = hex(text);
  Value value;
  CHECK(decode_cbor(data.data(), data.size(), value) == data.size());
  return value;
}

void test_no_faults() {
  FaultList faults;
  CHECK(faults.update(cbor("80")));
  CHECK(!faults.active() && faults.without_code().empty());
  CHECK(faults.describe() == "OK");
}

void test_code_from_details() {
  FaultList faults;
  CHECK(faults.update(cbor("82 03 18 21")));  // 3 and 33
  CHECK(faults.active());
  CHECK(faults.without_code() == (std::vector<uint16_t>{3, 33}));
  // An array with one map: 2 is the code, 6 an array with the fault number.
  faults.set_details(3, cbor("81 a2 02 0a 06 81 03"));
  CHECK(faults.without_code() == std::vector<uint16_t>{33});
  CHECK(faults.describe() == "E010 rotor blocked (error), fault number 33 (warning)");
  faults.set_details(33, cbor("81 a1 02 18 63"));  // a code the manual does not list
  CHECK(faults.describe() == "E010 rotor blocked (error), E099 (warning)");
}

void test_details_follow_the_list() {
  FaultList faults;
  faults.update(cbor("81 03"));
  faults.set_details(3, cbor("81 a1 02 0a"));
  faults.update(cbor("82 04 03"));
  CHECK(faults.without_code() == std::vector<uint16_t>{4});  // 3 keeps its code
  faults.update(cbor("80"));
  CHECK(faults.describe() == "OK");
  faults.update(cbor("81 03"));
  CHECK(faults.without_code() == std::vector<uint16_t>{3});  // a new fault is read again
}

void test_unusable_values() {
  FaultList faults;
  faults.update(cbor("81 03"));
  CHECK(!faults.update(cbor("00")));  // not a list: the last one stays
  CHECK(faults.active());
  faults.set_details(3, cbor("80"));
  faults.set_details(3, cbor("81 a1 05 0a"));
  faults.set_details(3, cbor("81 a1 02 61 41"));
  faults.set_details(9, cbor("81 a1 02 0a"));  // not in the list
  CHECK(faults.without_code() == std::vector<uint16_t>{3});
  // A fault that is not a number still counts, but there is nothing to ask the pump for.
  CHECK(faults.update(cbor("82 61 41 19 ff ff")));
  CHECK(faults.active() && faults.without_code().empty());
  CHECK(faults.describe() == "unknown fault, unknown fault");
}

}  // namespace

int main() {
  return run_tests({
      {"no_faults", test_no_faults},
      {"code_from_details", test_code_from_details},
      {"details_follow_the_list", test_details_follow_the_list},
      {"unusable_values", test_unusable_values},
  });
}
