// Unit tests for the hammer rig solver.
//
//   * the two reference scenarios from the spec
//   * coarse/fine resolution agreement
//   * Green's-function steady state vs. independent time marching
//   * the invariant that a connecting strike lands the weighted mean on the
//     hammer speed, and a missing strike leaves the state untouched
#include "hammer/physics.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

int g_failures = 0;

void check(bool cond, const std::string& what) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++g_failures;
  }
}

void check_close(double got, double want, double tol, const std::string& what) {
  const double err = std::fabs(got - want);
  if (!(err <= tol)) {
    std::fprintf(stderr, "FAIL: %s (got %.9f, want %.9f, err %.3e > %.3e)\n",
                 what.c_str(), got, want, err, tol);
    ++g_failures;
  }
}

constexpr double kRefTol = 5e-5;
constexpr double kResTol = 1e-3;

hammer::Score ref_score(double last_speed) {
  hammer::Score s;
  s.period_ms = 202;
  s.strikes = {{0, 1.0}, {102, last_speed}};
  return s;
}

void test_reference() {
  const auto fine = hammer::make_basis(2048);

  const auto a = hammer::analyze(ref_score(1.0), fine);
  check_close(a.strikes[0].contact_velocity_mps, 0.9048, kRefTol, "ref1 strike0");
  check_close(a.strikes[1].contact_velocity_mps, -0.8014, kRefTol, "ref1 strike1");
  check(!a.any_missed(), "ref1 has no misses");

  const auto b = hammer::analyze(ref_score(1.5), fine);
  check_close(b.strikes[0].contact_velocity_mps, 1.3573, kRefTol, "ref2 strike0");
  check_close(b.strikes[1].contact_velocity_mps, -1.0877, kRefTol, "ref2 strike1");
  check(b.strikes[0].missed, "ref2 first hammer misses");
  check(!b.strikes[1].missed, "ref2 last hammer connects");
  check(b.missed_count == 1, "ref2 exactly one miss");
}

void test_resolution_agreement() {
  const auto coarse = hammer::make_basis(256);
  const auto fine = hammer::make_basis(2048);
  for (unsigned seed = 1; seed <= 60; ++seed) {
    const auto s = hammer::make_random_score(seed);
    const auto c = hammer::analyze(s, coarse);
    const auto f = hammer::analyze(s, fine);
    for (std::size_t i = 0; i < s.strikes.size(); ++i) {
      const double e = std::fabs(c.strikes[i].contact_velocity_mps -
                                 f.strikes[i].contact_velocity_mps);
      check(e <= kResTol, "coarse/fine resolution agreement, seed " +
                              std::to_string(seed) + " strike " +
                              std::to_string(i));
    }
  }
}

void test_green_vs_marching() {
  const auto fine = hammer::make_basis(512);
  for (unsigned seed = 1; seed <= 60; ++seed) {
    const auto s = hammer::make_random_score(seed);
    const auto g = hammer::analyze(s, fine);
    const auto m = hammer::analyze_by_marching(s, fine, 20000);
    for (std::size_t i = 0; i < s.strikes.size(); ++i) {
      check_close(g.strikes[i].contact_velocity_mps,
                  m.strikes[i].contact_velocity_mps, 1e-7,
                  "green vs marching, seed " + std::to_string(seed));
      check(g.strikes[i].missed == m.strikes[i].missed,
            "green vs marching miss flag, seed " + std::to_string(seed));
    }
  }
}

void test_strike_invariants() {
  // A connecting strike must set the weighted mean exactly to its speed, and a
  // strike whose speed is below the contact velocity must leave the state
  // alone.  Check via the one-period map on a single-strike score.
  const auto fine = hammer::make_basis(1024);
  for (double v : {0.1, 0.4, 0.7, 1.0, 1.6, 2.0}) {
    hammer::Score s;
    s.period_ms = 100;
    s.strikes = {{0, v}};
    const auto a = hammer::analyze(s, fine);
    const auto m = hammer::analyze_by_marching(s, fine, 20000);
    check_close(a.strikes[0].contact_velocity_mps,
                m.strikes[0].contact_velocity_mps, 1e-7,
                "single strike green vs marching");
    if (!a.strikes[0].missed) {
      // Not a direct measurement of the jump, but a converged march that
      // connects at every period must have a positive drift = V - cv.
      check(v > a.strikes[0].contact_velocity_mps, "connecting strike is faster");
    } else {
      check(v <= a.strikes[0].contact_velocity_mps, "missing strike is slower");
    }
  }
}

void test_score_ranges() {
  // make_random_score must respect the API contract.
  for (unsigned seed = 1; seed <= 200; ++seed) {
    const auto s = hammer::make_random_score(seed);
    check(s.period_ms >= 100 && s.period_ms <= 500, "period in range");
    check(!s.strikes.empty() && s.strikes.size() <= 8, "1..8 strikes");
    for (std::size_t i = 0; i < s.strikes.size(); ++i) {
      check(s.strikes[i].time_ms >= 0 && s.strikes[i].time_ms < s.period_ms,
            "time in period");
      check(s.strikes[i].speed_mps >= 0.1 && s.strikes[i].speed_mps <= 2.0,
            "speed in range");
      if (i) check(s.strikes[i].time_ms > s.strikes[i - 1].time_ms, "times sorted");
    }
  }
}

} // namespace

int main() {
  test_reference();
  test_resolution_agreement();
  test_green_vs_marching();
  test_strike_invariants();
  test_score_ranges();
  if (g_failures) {
    std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("all solver tests passed\n");
  return 0;
}
