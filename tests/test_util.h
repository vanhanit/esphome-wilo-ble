#pragma once

// Minimal assertion helpers shared by the host unit tests.

#include "wilo_protocol.h"

#include <cctype>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

namespace wilo_test {

using Bytes = std::vector<uint8_t>;
using esphome::wilo_ble::protocol::to_hex;

inline int g_failures = 0;
inline int g_checks = 0;

#define CHECK(cond)                                                 \
  do {                                                              \
    wilo_test::g_checks++;                                          \
    if (!(cond)) {                                                  \
      wilo_test::g_failures++;                                      \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                               \
  } while (0)

#define CHECK_BYTES(actual, expected)                                                                     \
  do {                                                                                                    \
    wilo_test::g_checks++;                                                                                \
    if ((actual) != (expected)) {                                                                         \
      wilo_test::g_failures++;                                                                            \
      std::printf("  FAIL %s:%d\n    got:      %s\n    expected: %s\n", __FILE__, __LINE__,             \
                  wilo_test::to_hex(actual).c_str(), wilo_test::to_hex(expected).c_str());               \
    }                                                                                                     \
  } while (0)

inline Bytes hex(const std::string &s) {
  Bytes out;
  std::string digits;
  for (char c : s)
    if (std::isxdigit(static_cast<unsigned char>(c)))
      digits.push_back(c);
  for (size_t k = 0; k + 1 < digits.size(); k += 2)
    out.push_back(static_cast<uint8_t>(std::stoi(digits.substr(k, 2), nullptr, 16)));
  return out;
}

inline Bytes ascii(const std::string &s) { return Bytes(s.begin(), s.end()); }

inline Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const auto &p : parts)
    out.insert(out.end(), p.begin(), p.end());
  return out;
}

struct TestCase {
  const char *name;
  std::function<void()> fn;
};

template<size_t N> int run_tests(const TestCase (&tests)[N]) {
  for (const auto &t : tests) {
    int before = g_failures;
    t.fn();
    std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.name);
  }
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

}  // namespace wilo_test
