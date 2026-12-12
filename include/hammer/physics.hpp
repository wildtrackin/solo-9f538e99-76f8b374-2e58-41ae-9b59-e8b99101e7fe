// Modal solver for the damped 1-D string of the automatic hammer rig.
//
// String model
//   u_tt + damping * u_t = c^2 u_xx        (damping = 2 -> acceleration -2*v)
//   u(0,t) = u(1,t) = 0, length = 1 m, c = 200 m/s
//   downward positive
//
// Contact readout
//   symmetric triangular weight w(x) on [window_lo, window_hi], peak 1 at
//   window_peak; the reported "contact string velocity" is the w-weighted mean
//   of u_t over that segment.
//
// Hammer impact
//   If hammer speed V is strictly greater than the w-weighted mean of u_t, the
//   string velocity over the segment is instantaneously increased with the
//   same triangular profile so that the weighted mean becomes V.  Otherwise the
//   hammer misses ("漏音") and the string state is unchanged.
//
// Periodic steady state
//   The score repeats with period T.  The contact velocity just before every
//   strike is the fixed point of the resulting linear complementarity problem;
//   it is solved with a Green's-function active-set method.  Time marching is
//   provided as an independent reference/fallback.
#pragma once

#include <string>
#include <vector>

namespace hammer {

struct PhysicsParams {
  double length = 1.0;       // m
  double wave_speed = 200.0; // m/s
  double damping = 2.0;      // 1/s, u_tt + damping*u_t = c^2 u_xx
  double window_lo = 0.15;   // m
  double window_hi = 0.25;   // m
  double window_peak = 0.20; // m
};

// One hammer strike of the repeating score.
struct Strike {
  int time_ms = 0;        // integer millisecond instant inside the period
  double speed_mps = 1.0; // hammer speed, downward positive
};

struct Score {
  int period_ms = 202;
  std::vector<Strike> strikes; // normalised: sorted by time_ms
};

struct StrikeResult {
  int index = 0;
  int time_ms = 0;
  double speed_mps = 0.0;
  double contact_velocity_mps = 0.0; // weighted mean string velocity just before the strike
  bool missed = false;               // true == 漏音
};

struct Analysis {
  int resolution_modes = 0;
  std::vector<StrikeResult> strikes;
  int missed_count = 0;
  bool any_missed() const { return missed_count > 0; }
};

// Truncated modal basis (the "resolution" knob used by the bench).
struct ModeBasis {
  int n_modes = 0;
  double gamma = 1.0;             // decay rate, damping/2
  std::vector<double> readout;    // C_n: modal weight of the weighted contact mean
  std::vector<double> impulse;    // B_n: modal velocity added by a unit-mean impact
  std::vector<double> omega0sq;   // (n*pi*c/L)^2
  std::vector<double> omega;      // sqrt(omega0sq - gamma^2), damped frequency
};

ModeBasis make_basis(int n_modes, const PhysicsParams& params = PhysicsParams{});

// Response of the weighted contact velocity at time tau (>0) after an impact
// whose weighted-mean velocity jump is 1.
double contact_response(const ModeBasis& basis, double tau);

// G[i][j]: steady contribution of a unit-mean impact at strike j (in every
// period) to the contact velocity just before strike i, summed over all past
// periods.
std::vector<std::vector<double>> green_matrix(const Score& score, const ModeBasis& basis);

// Periodic steady state via Green's-function active-set solve.
Analysis analyze(const Score& score, const ModeBasis& basis);

// Independent reference: march the modal state period by period from rest.
Analysis analyze_by_marching(const Score& score, const ModeBasis& basis,
                             int max_cycles = 4000);

// Deterministic pseudo-random valid score (used by bench/tests).
Score make_random_score(unsigned seed);

} // namespace hammer
