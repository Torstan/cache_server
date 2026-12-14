#pragma once

#include <string_view>

namespace test {

using TestFn = void (*)();

struct TestNode {
  const char* name = nullptr;
  TestFn fn = nullptr;
  TestNode* next = nullptr;
};

void RegisterNode(TestNode* node) noexcept;
int RunAll();
[[noreturn]] void Fail(std::string_view message);
inline void Require(bool condition, std::string_view message) {
  if (!condition) Fail(message);
}
void RequireEqual(std::string_view actual, std::string_view expected, std::string_view message);

}  // namespace test

#define CACHE_TEST(name)                                         \
  static void name();                                            \
  namespace {                                                    \
  struct name##_registrar {                                      \
    ::test::TestNode node{#name, name, nullptr};                 \
    name##_registrar() noexcept { ::test::RegisterNode(&node); } \
  } name##_registrar_instance;                                   \
  }                                                              \
  static void name()
