#include "test_harness.h"

#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>

namespace test {
namespace {

struct RegistryState {
  TestNode* head = nullptr;
  TestNode* tail = nullptr;
};

RegistryState& Registry() noexcept {
  static RegistryState state;
  return state;
}

}  // namespace

void RegisterNode(TestNode* node) noexcept {
  RegistryState& state = Registry();
  node->next = nullptr;
  if (state.tail == nullptr) {
    state.head = node;
    state.tail = node;
  } else {
    state.tail->next = node;
    state.tail = node;
  }
}

[[noreturn]] void Fail(std::string_view message) { throw std::runtime_error(std::string(message)); }

void RequireEqual(std::string_view actual, std::string_view expected, std::string_view message) {
  if (actual != expected) {
    throw std::runtime_error(std::string(message) + ": expected [" + std::string(expected) +
                             "], got [" + std::string(actual) + "]");
  }
}

int RunAll() {
  int failed = 0;
  for (const TestNode* node = Registry().head; node != nullptr; node = node->next) {
    try {
      node->fn();
      std::cout << "[PASS] " << node->name << "\n";
    } catch (const std::exception& ex) {
      ++failed;
      std::cerr << "[FAIL] " << node->name << ": " << ex.what() << "\n";
    }
  }
  return failed == 0 ? 0 : 1;
}

}  // namespace test

int main() { return test::RunAll(); }
