// Host unit tests for the rules about sending the configured PIN.

#include "test_util.h"
#include "wilo_stored_pin.h"

using esphome::wilo_ble::StoredPin;
using esphome::wilo_ble::StoredPinRecord;
using namespace wilo_test;

namespace {

// What a reboot does: a new object, the same configuration, the saved record.
StoredPin reboot(const StoredPin &before, uint16_t pin) {
  StoredPin after;
  after.configure(pin);
  after.restore(before.record());
  return after;
}

void test_not_configured() {
  StoredPin p;
  CHECK(!p.is_configured() && !p.may_send());
  p.restore(StoredPinRecord{0, 0, 0});
  CHECK(!p.may_send());
}

void test_accepted_pin_works_after_every_reboot() {
  StoredPin p;
  p.configure(6789);
  for (int k = 0; k < 20; k++) {
    CHECK(p.may_send() && p.pin() == 6789);
    p.on_sending();
    p.on_accepted();
    p = reboot(p, 6789);
  }
}

void test_refused_pin_stays_refused_after_reboot() {
  StoredPin p;
  p.configure(1111);
  p.on_sending();
  p.on_refused();
  CHECK(!p.may_send());
  p = reboot(p, 1111);
  CHECK(!p.may_send());
  // A corrected PIN is a new start.
  CHECK(reboot(p, 2222).may_send());
  // So is an explicit request from the user.
  p.allow_again();
  CHECK(p.may_send());
}

void test_unconfirmed_attempts_are_limited_across_reboots() {
  StoredPin p;
  p.configure(1111);
  int sent = 0;
  for (int k = 0; k < 20; k++) {
    if (p.may_send()) {
      p.on_sending();
      sent++;
    }
    p = reboot(p, 1111);
  }
  CHECK(sent == StoredPin::MAX_UNCONFIRMED);
}

// A reboot without a PIN in the configuration.
StoredPin reboot_unconfigured(const StoredPin &before) {
  StoredPin after;
  after.restore(before.record());
  return after;
}

void test_remembered_pin_survives_reboot_with_the_same_rules() {
  StoredPin p;
  p.remember(4321);
  CHECK(p.may_send() && p.pin() == 4321 && p.record().source == StoredPin::REMEMBERED);
  p.on_sending();
  p.on_accepted();
  p = reboot_unconfigured(p);
  CHECK(p.is_configured() && p.may_send() && p.pin() == 4321);
  // Refused stays refused across a reboot, as with a configured PIN.
  p.on_sending();
  p.on_refused();
  p = reboot_unconfigured(p);
  CHECK(p.is_configured() && !p.may_send());
  // Entering a PIN again is the user's decision to try it.
  p.remember(4321);
  CHECK(p.may_send());
}

void test_configured_pin_wins_over_remembered_one() {
  StoredPin p;
  p.remember(4321);
  StoredPin q = reboot(p, 1234);
  CHECK(q.pin() == 1234 && q.may_send() && q.record().source == StoredPin::FROM_CONFIG);
  // A record from before the PIN could be remembered does not configure anything.
  StoredPin old;
  old.restore(StoredPinRecord{1234, 0, 0});
  CHECK(!old.is_configured());
}

}  // namespace

int main() {
  const TestCase tests[] = {
      {"not_configured", test_not_configured},
      {"accepted_pin_works_after_every_reboot", test_accepted_pin_works_after_every_reboot},
      {"refused_pin_stays_refused_after_reboot", test_refused_pin_stays_refused_after_reboot},
      {"unconfirmed_attempts_are_limited_across_reboots", test_unconfirmed_attempts_are_limited_across_reboots},
      {"remembered_pin_survives_reboot_with_the_same_rules", test_remembered_pin_survives_reboot_with_the_same_rules},
      {"configured_pin_wins_over_remembered_one", test_configured_pin_wins_over_remembered_one},
  };
  return run_tests(tests);
}
