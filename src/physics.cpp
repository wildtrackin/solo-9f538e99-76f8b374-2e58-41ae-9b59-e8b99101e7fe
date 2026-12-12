#include "hammer/physics.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace hammer {
namespace {

constexpr double kPi = 3.141592653589793238462643383279502884;
constexpr double kContactEps = 1e-12;

// Integral of x^k... rather: integral of the triangular profile times sin(k x)
// over the window, computed in piecewise-linear closed form.
//   w(x) = (x-a)/(m-a) on [a,m], (b-x)/(b-m) on [m,b]
double window_sine_integral(double n, const PhysicsParams& p) {
  const double k = n * kPi / p.length;
  const double a = p.window_lo, b = p.window_hi, m = p.window_peak;
  const double a1 = m - a, a2 = b - m;
  if (a1 <= 0.0 || a2 <= 0.0) throw std::invalid_argument("invalid triangle window");
  const double km = k * m;
  const double ka = k * a, kb = k * b;
  // I1 = int_a^m (x-a)/a1 sin(kx) dx
  const double i1 =
      ((a - m) * std::cos(km) / k + (std::sin(km) - std::sin(ka)) / (k * k)) / a1;
  // I2 = int_m^b (b-x)/a2 sin(kx) dx
  const double i2 =
      ((b - m) * std::cos(km) / k - (std::sin(kb) - std::sin(km)) / (k * k)) / a2;
  return i1 + i2;
}

double gauss_solve(std::vector<double>& A, std::vector<double>& rhs, int n,
                   std::vector<double>& x) {
  x.assign(n, 0.0);
  for (int col = 0; col < n; ++col) {
    int piv = col;
    double best = std::fabs(A[col * n + col]);
    for (int r = col + 1; r < n; ++r) {
      const double v = std::fabs(A[r * n + col]);
      if (v > best) { best = v; piv = r; }
    }
    if (best < 1e-300) return false;
    if (piv != col) {
      for (int c = 0; c < n; ++c) std::swap(A[col * n + c], A[piv * n + c]);
      std::swap(rhs[col], rhs[piv]);
    }
    const double d = A[col * n + col];
    for (int r = col + 1; r < n; ++r) {
      const double f = A[r * n + col] / d;
      if (f == 0.0) continue;
      for (int c = col; c < n; ++c) A[r * n + c] -= f * A[col * n + c];
      rhs[r] -= f * rhs[col];
    }
  }
  for (int r = n - 1; r >= 0; --r) {
    double s = rhs[r];
    for (int c = r + 1; c < n; ++c) s -= A[r * n + c] * x[c];
    x[r] = s / A[r * n + r];
  }
  return true;
}

} // namespace

ModeBasis make_basis(int n_modes, const PhysicsParams& p) {
  if (n_modes < 1) throw std::invalid_argument("n_modes must be >= 1");
  if (!(p.window_lo < p.window_peak && p.window_peak < p.window_hi))
    throw std::invalid_argument("window must satisfy lo < peak < hi");

  ModeBasis b;
  b.n_modes = n_modes;
  b.gamma = p.damping / 2.0;
  b.readout.resize(n_modes);
  b.impulse.resize(n_modes);
  b.omega0sq.resize(n_modes);
  b.omega.resize(n_modes);

  const double a1 = p.window_peak - p.window_lo;
  const double a2 = p.window_hi - p.window_peak;
  const double area = (a1 + a2) / 2.0;    // integral of the unit-height triangle
  const double sq_area = (a1 + a2) / 3.0; // integral of its square
  const double profile_scale = area / sq_area; // unit weighted-mean velocity step

  for (int i = 0; i < n_modes; ++i) {
    const double n = i + 1.0;
    const double j = window_sine_integral(n, p); // int w sin
    b.readout[i] = std::sqrt(2.0) * j / area;
    b.impulse[i] = std::sqrt(2.0) * j * profile_scale;
    const double w0 = n * kPi * p.wave_speed / p.length;
    b.omega0sq[i] = w0 * w0;
    const double w2 = w0 * w0 - b.gamma * b.gamma;
    b.omega[i] = std::sqrt(w2 > 0.0 ? w2 : 0.0);
  }

  // Enforce the contact rule exactly at the truncated resolution: adding
  // d*impulse must raise the weighted contact mean by exactly d.  In exact
  // arithmetic the factor below is 1 (Parseval); renormalising removes the
  // truncation deficit so every modelled strike that connects really reaches
  // the hammer speed, as the spec requires.
  double gain = 0.0;
  for (int i = 0; i < n_modes; ++i) gain += b.readout[i] * b.impulse[i];
  if (gain > 0.0)
    for (int i = 0; i < n_modes; ++i) b.impulse[i] /= gain;

  return b;
}

double contact_response(const ModeBasis& b, double tau) {
  if (tau < 0.0) return 0.0;
  const double e = std::exp(-b.gamma * tau);
  double s = 0.0;
  for (int i = 0; i < b.n_modes; ++i) {
    const double w = b.omega[i];
    const double wt = w * tau;
    s += b.readout[i] * b.impulse[i] * e *
         (std::cos(wt) - (b.gamma / w) * std::sin(wt));
  }
  return s;
}

std::vector<std::vector<double>> green_matrix(const Score& score,
                                              const ModeBasis& b) {
  const int m = static_cast<int>(score.strikes.size());
  const double T = score.period_ms / 1000.0;
  std::vector<std::vector<double>> G(m, std::vector<double>(m, 0.0));
  const double eT = std::exp(-b.gamma * T);

  // Sum over periods k >= 0 of the per-mode damped response, in closed form:
  //   sum_k e^{-g(t+kT)} [cos(w(t+kT)) - (g/w) sin(w(t+kT))]
  //   = Re(E/(1-z)) - (g/w) Im(E/(1-z)),
  //   z = e^{-(g+iw)T}, E = e^{-(g+iw)t}.
  for (int i = 0; i < m; ++i) {
    for (int j = 0; j < m; ++j) {
      const double ti = score.strikes[i].time_ms / 1000.0;
      const double tj = score.strikes[j].time_ms / 1000.0;
      double tau0 = ti - tj;
      if (tau0 <= 0.0) tau0 += T; // strike j is at/after i in the same period
      double acc = 0.0;
      for (int k = 0; k < b.n_modes; ++k) {
        const double w = b.omega[k];
        const double wT = w * T;
        const double qr = eT * std::cos(wT);
        const double qi = eT * std::sin(wT);
        const double den = (1.0 - qr) * (1.0 - qr) + qi * qi;
        const double et = std::exp(-b.gamma * tau0);
        const double er = et * std::cos(w * tau0);
        const double ei = et * std::sin(w * tau0);
        const double re = (er * (1.0 - qr) - ei * qi) / den;
        const double im = (er * qi + ei * (1.0 - qr)) / den;
        acc += b.readout[k] * b.impulse[k] * (re - (b.gamma / w) * im);
      }
      G[i][j] = acc;
    }
  }
  return G;
}

namespace {

// Solve the linear complementarity problem
//   cv_i = sum_j G[i][j] d_j,  d_j = max(0, V_j - cv_j)
// by enumerating active sets (m <= 12 in practice; the API caps at 8).
// Returns cv, d and the active mask; falls back to all-strike if no feasible
// subset is found.
struct LcpSolution {
  std::vector<double> cv;
  std::vector<double> d;
  int active_mask = 0;
  bool feasible = false;
};

LcpSolution solve_lcp(const std::vector<std::vector<double>>& G,
                      const std::vector<double>& V) {
  const int m = static_cast<int>(V.size());
  LcpSolution best;
  best.cv.assign(m, 0.0);
  best.d.assign(m, 0.0);
  best.feasible = false;

  // The API caps a score at 8 strikes; allow a little headroom for library
  // callers, but keep exhaustive enumeration tractable (2^12 subsets).
  if (m > 12) throw std::runtime_error("too many strikes for LCP enumeration");
  const unsigned long long total = 1ull << m;
  int best_popcount = -1;

  for (unsigned long long mask = 1; mask < total; ++mask) {
    std::vector<int> act;
    for (int i = 0; i < m; ++i)
      if (mask & (1ull << i)) act.push_back(i);
    const int na = static_cast<int>(act.size());
    std::vector<double> A(na * na), rhs(na);
    for (int r = 0; r < na; ++r) {
      for (int c = 0; c < na; ++c)
        A[r * na + c] = (r == c ? 1.0 : 0.0) + G[act[r]][act[c]];
      rhs[r] = V[act[r]];
    }
    std::vector<double> dA;
    if (!gauss_solve(A, rhs, na, dA)) continue;
    bool ok = true;
    for (int r = 0; r < na; ++r)
      if (!(dA[r] > 0.0)) { ok = false; break; }
    if (!ok) continue;

    std::vector<double> d(m, 0.0), cv(m, 0.0);
    for (int r = 0; r < na; ++r) d[act[r]] = dA[r];
    for (int i = 0; i < m; ++i) {
      double s = 0.0;
      for (int r = 0; r < na; ++r) s += G[i][act[r]] * dA[r];
      cv[i] = s;
    }
    for (int i = 0; i < m; ++i) {
      if (d[i] == 0.0 && V[i] - cv[i] > kContactEps) { ok = false; break; }
    }
    if (!ok) continue;

    // Prefer the feasible set with the most active strikes (ties broken by
    // the lowest mask, which is deterministic).
    if (na > best_popcount) {
      best_popcount = na;
      best.cv = cv;
      best.d = d;
      best.active_mask = static_cast<int>(mask);
      best.feasible = true;
    }
  }
  return best;
}

} // namespace

Analysis analyze(const Score& score, const ModeBasis& b) {
  Analysis out;
  out.resolution_modes = b.n_modes;
  const int m = static_cast<int>(score.strikes.size());
  out.strikes.resize(m);

  std::vector<double> V(m);
  for (int i = 0; i < m; ++i) V[i] = score.strikes[i].speed_mps;

  const auto G = green_matrix(score, b);
  const LcpSolution sol = solve_lcp(G, V);

  for (int i = 0; i < m; ++i) {
    out.strikes[i].index = i;
    out.strikes[i].time_ms = score.strikes[i].time_ms;
    out.strikes[i].speed_mps = score.strikes[i].speed_mps;
    out.strikes[i].contact_velocity_mps = sol.cv[i];
    // A hammer strikes only if its speed exceeds the contact velocity.
    out.strikes[i].missed = !(score.strikes[i].speed_mps > sol.cv[i]);
    if (out.strikes[i].missed) ++out.missed_count;
  }
  return out;
}

Analysis analyze_by_marching(const Score& score, const ModeBasis& b,
                             int max_cycles) {
  const int n = b.n_modes;
  std::vector<double> q(n, 0.0), p(n, 0.0);
  const double T = score.period_ms / 1000.0;
  const int m = static_cast<int>(score.strikes.size());
  std::vector<double> cv(m, 0.0), prev(m, std::numeric_limits<double>::infinity());

  auto evolve = [&](double dt) {
    if (dt <= 0.0) return;
    const double e = std::exp(-b.gamma * dt);
    for (int i = 0; i < n; ++i) {
      const double w = b.omega[i];
      const double wt = w * dt;
      const double c = std::cos(wt), s = std::sin(wt);
      const double A = q[i];
      const double B = (p[i] + b.gamma * A) / w;
      q[i] = e * (A * c + B * s);
      p[i] = e * ((B * w - b.gamma * A) * c - (A * w + b.gamma * B) * s);
    }
  };

  int cycle = 0;
  for (; cycle < max_cycles; ++cycle) {
    double t = 0.0;
    bool converged = true;
    for (int i = 0; i < m; ++i) {
      const double tt = score.strikes[i].time_ms / 1000.0;
      evolve(tt - t);
      t = tt;
      double c = 0.0;
      for (int k = 0; k < n; ++k) c += b.readout[k] * p[k];
      cv[i] = c;
      if (std::fabs(c - prev[i]) > 1e-13) converged = false;
      const double V = score.strikes[i].speed_mps;
      if (V > c) {
        const double d = V - c;
        for (int k = 0; k < n; ++k) p[k] += d * b.impulse[k];
      }
      prev[i] = c;
    }
    evolve(T - t);
    if (converged) { ++cycle; break; }
  }

  Analysis out;
  out.resolution_modes = b.n_modes;
  out.strikes.resize(m);
  for (int i = 0; i < m; ++i) {
    out.strikes[i].index = i;
    out.strikes[i].time_ms = score.strikes[i].time_ms;
    out.strikes[i].speed_mps = score.strikes[i].speed_mps;
    out.strikes[i].contact_velocity_mps = cv[i];
    out.strikes[i].missed = !(score.strikes[i].speed_mps > cv[i]);
    if (out.strikes[i].missed) ++out.missed_count;
  }
  return out;
}

Score make_random_score(unsigned seed) {
  // Small deterministic xorshift so the bench/tests do not depend on <random>
  // implementation details.
  unsigned long long s = (seed * 6364136223846793005ull + 1442695040888963407ull);
  auto next = [&]() -> unsigned long long {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 2685821657736338717ull;
  };

  Score sc;
  sc.period_ms = 100 + static_cast<int>(next() % 401);
  int m = 1 + static_cast<int>(next() % 8);
  std::vector<int> pool(sc.period_ms);
  for (int i = 0; i < sc.period_ms; ++i) pool[i] = i;
  for (int i = 0; i < m; ++i) {
    const int k = i + static_cast<int>(next() % (sc.period_ms - i));
    std::swap(pool[i], pool[k]);
  }
  pool.resize(m);
  std::sort(pool.begin(), pool.end());
  for (int i = 0; i < m; ++i) {
    Strike st;
    st.time_ms = pool[i];
    st.speed_mps = 0.1 + 1.9 * ((next() % 1000001) / 1000000.0);
    sc.strikes.push_back(st);
  }
  return sc;
}

} // namespace hammer
