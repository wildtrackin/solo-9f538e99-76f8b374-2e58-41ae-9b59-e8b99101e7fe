// Bench: compare two modal resolutions against a well-converged reference.
//
// The bench links the C++ solver library directly.  For every case it solves
// the same repeating score at the coarse tier, the fine tier, and the reference
// tier.  It reports, per case and per tier, the maximum absolute difference of
// the contact velocities from the reference tier (m/s).  The spec requires the
// fine tier to stay within 0.001 m/s.
//
// It also reports peak resident memory and exits non-zero if the fine-tier
// error exceeds 0.001 m/s or the peak RSS exceeds 16 MiB, so the bench doubles
// as a gate.
//
// Usage: hammer-bench [--coarse N] [--fine M] [--reference R] [--cases K]
//                     [--json] [--out FILE]
#include "hammer/physics.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct Options {
  int coarse = 256;
  int fine = 2048;
  int reference = 8192;
  int cases = 41;
  bool json = false;
  std::string out;
};

void usage() {
  std::fprintf(stderr,
               "usage: hammer-bench [--coarse N] [--fine M] [--reference R] "
               "[--cases K] [--json] [--out FILE]\n");
}

std::size_t peak_rss_kib() {
  std::ifstream f("/proc/self/status");
  std::string line;
  while (std::getline(f, line)) {
    if (line.rfind("VmHWM:", 0) == 0) {
      std::size_t kb = 0;
      std::sscanf(line.c_str() + 6, "%zu", &kb);
      return kb;
    }
  }
  return 0;
}

struct TierResult {
  double max_abs_err = 0.0;
  int missed = 0;
  bool missed_agree = true;
};

struct CaseResult {
  hammer::Score score;
  TierResult coarse;
  TierResult fine;
};

TierResult compare(const hammer::Analysis& a, const hammer::Analysis& ref) {
  TierResult t;
  t.missed = a.missed_count;
  for (std::size_t i = 0; i < a.strikes.size(); ++i) {
    t.max_abs_err = std::max(
        t.max_abs_err, std::fabs(a.strikes[i].contact_velocity_mps -
                                 ref.strikes[i].contact_velocity_mps));
    if (a.strikes[i].missed != ref.strikes[i].missed) t.missed_agree = false;
  }
  return t;
}

CaseResult run_case(const hammer::Score& s, const hammer::ModeBasis& coarse,
                    const hammer::ModeBasis& fine,
                    const hammer::ModeBasis& ref) {
  CaseResult r;
  r.score = s;
  const hammer::Analysis ar = hammer::analyze(s, ref);
  r.coarse = compare(hammer::analyze(s, coarse), ar);
  r.fine = compare(hammer::analyze(s, fine), ar);
  return r;
}

} // namespace

int main(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--coarse" && i + 1 < argc) opt.coarse = std::atoi(argv[++i]);
    else if (a == "--fine" && i + 1 < argc) opt.fine = std::atoi(argv[++i]);
    else if (a == "--reference" && i + 1 < argc) opt.reference = std::atoi(argv[++i]);
    else if (a == "--cases" && i + 1 < argc) opt.cases = std::atoi(argv[++i]);
    else if (a == "--json") opt.json = true;
    else if (a == "--out" && i + 1 < argc) opt.out = argv[++i];
    else { usage(); return 2; }
  }
  if (opt.coarse < 1 || opt.fine < opt.coarse || opt.reference < opt.fine ||
      opt.cases < 2) {
    usage();
    return 2;
  }

  const auto coarse = hammer::make_basis(opt.coarse);
  const auto fine = hammer::make_basis(opt.fine);
  const auto ref = hammer::make_basis(opt.reference);

  std::vector<CaseResult> results;
  results.reserve(static_cast<std::size_t>(opt.cases));

  // The two reference scores from the spec come first.
  {
    hammer::Score s;
    s.period_ms = 202;
    s.strikes = {{0, 1.0}, {102, 1.0}};
    results.push_back(run_case(s, coarse, fine, ref));
  }
  {
    hammer::Score s;
    s.period_ms = 202;
    s.strikes = {{0, 1.0}, {102, 1.5}};
    results.push_back(run_case(s, coarse, fine, ref));
  }
  for (int k = 0; results.size() < static_cast<std::size_t>(opt.cases); ++k)
    results.push_back(run_case(hammer::make_random_score(1000u + k), coarse,
                               fine, ref));

  double worst_coarse = 0.0, worst_fine = 0.0;
  bool all_agree = true;
  for (const auto& r : results) {
    worst_coarse = std::max(worst_coarse, r.coarse.max_abs_err);
    worst_fine = std::max(worst_fine, r.fine.max_abs_err);
    all_agree = all_agree && r.coarse.missed_agree && r.fine.missed_agree;
  }
  const std::size_t rss = peak_rss_kib();
  const bool fine_ok = worst_fine <= 0.001;
  const bool mem_ok = rss <= 16 * 1024;

  char buf[768];
  std::string text;
  std::snprintf(buf, sizeof(buf),
                "bench: coarse=%d fine=%d reference=%d cases=%zu\n"
                "  worst_coarse_abs_err=%.3e  worst_fine_abs_err=%.3e  "
                "fine_within_1e-3=%s  peak_rss_kib=%zu  mem_within_16MiB=%s  "
                "miss_flags_agree=%s\n",
                opt.coarse, opt.fine, opt.reference, results.size(),
                worst_coarse, worst_fine, fine_ok ? "yes" : "NO", rss,
                mem_ok ? "yes" : "NO", all_agree ? "yes" : "NO");
  text += buf;

  if (!opt.json) {
    for (std::size_t i = 0; i < results.size(); ++i) {
      const auto& r = results[i];
      std::snprintf(buf, sizeof(buf),
                    "  case %-3zu P=%3d strikes=%zu coarse_err=%.3e "
                    "fine_err=%.3e fine_missed=%d missed_agree=%s\n",
                    i, r.score.period_ms, r.score.strikes.size(),
                    r.coarse.max_abs_err, r.fine.max_abs_err, r.fine.missed,
                    (r.coarse.missed_agree && r.fine.missed_agree) ? "yes" : "NO");
      text += buf;
    }
    std::printf("%s", text.c_str());
  } else {
    std::snprintf(buf, sizeof(buf),
                  "{\"coarse\":%d,\"fine\":%d,\"reference\":%d,\"cases\":%zu,"
                  "\"worst_coarse_abs_err\":%.17g,\"worst_fine_abs_err\":%.17g,"
                  "\"fine_within_1e-3\":%s,\"peak_rss_kib\":%zu,"
                  "\"mem_within_16MiB\":%s,\"miss_flags_agree\":%s,\"results\":[",
                  opt.coarse, opt.fine, opt.reference, results.size(),
                  worst_coarse, worst_fine, fine_ok ? "true" : "false", rss,
                  mem_ok ? "true" : "false", all_agree ? "true" : "false");
    text = buf;
    for (std::size_t i = 0; i < results.size(); ++i) {
      const auto& r = results[i];
      std::snprintf(buf, sizeof(buf),
                    "%s{\"case\":%zu,\"period_ms\":%d,\"strikes\":%zu,"
                    "\"coarse_abs_err\":%.17g,\"fine_abs_err\":%.17g,"
                    "\"fine_missed\":%d,\"missed_agree\":%s}",
                    i ? "," : "", i, r.score.period_ms, r.score.strikes.size(),
                    r.coarse.max_abs_err, r.fine.max_abs_err, r.fine.missed,
                    (r.coarse.missed_agree && r.fine.missed_agree) ? "true"
                                                                  : "false");
      text += buf;
    }
    text += "]}";
    std::printf("%s\n", text.c_str());
  }

  if (!opt.out.empty()) {
    std::ofstream f(opt.out);
    if (!f) {
      std::fprintf(stderr, "cannot open %s\n", opt.out.c_str());
      return 1;
    }
    f << text << "\n";
  }
  return (fine_ok && mem_ok) ? 0 : 1;
}
