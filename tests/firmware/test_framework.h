// Tiny dependency-free test harness (no network needed to build host tests).
#pragma once
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

struct TestCase { const char *name; std::function<void()> fn; };
inline std::vector<TestCase> &registry() { static std::vector<TestCase> r; return r; }
inline int &failures() { static int f = 0; return f; }
inline int &checks() { static int c = 0; return c; }
struct Registrar { Registrar(const char *n, std::function<void()> f) { registry().push_back({n, f}); } };

#define TEST(name) static void name(); static Registrar reg_##name(#name, name); static void name()
#define CHECK(cond) do { checks()++; if (!(cond)) { failures()++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { checks()++; auto _a = (a); auto _b = (b); if (!(_a == _b)) { failures()++; printf("  FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b); } } while (0)
#define CHECK_NEAR(a, b, eps) do { checks()++; double _a = (a), _b = (b); if (!(std::fabs(_a - _b) <= (eps))) { failures()++; printf("  FAIL %s:%d: %s ~= %s (%g vs %g)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

inline int run_all() {
  int bad_tests = 0;
  for (auto &t : registry()) {
    int before = failures();
    t.fn();
    printf("[%s] %s\n", failures() == before ? " ok " : "FAIL", t.name);
    if (failures() != before) bad_tests++;
  }
  printf("\n%zu tests, %d checks, %d failed checks\n", registry().size(), checks(), failures());
  return bad_tests == 0 ? 0 : 1;
}
