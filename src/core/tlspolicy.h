#pragma once

#include <string>

namespace Core {

/* Per-site TLS policy overrides. When useglobal is true the global SSLManager
 * policy applies. Otherwise explicit minversion (TLSMinVersion numeric value,
 * -1 = leave global value) and non-empty groups/sigalgs override the global
 * policy on the individual SSL object. */
struct TLSPolicy {
  bool useglobal;
  int minversion;
  std::string groups;
  std::string sigalgs;

  TLSPolicy() : useglobal(true), minversion(-1) {}
};

} // namespace Core
