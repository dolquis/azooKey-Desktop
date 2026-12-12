#pragma once

#include <cstddef>

namespace azookey::host {

inline constexpr std::size_t kLatticeMaxPaths = 8;
// Section 3.5 (DEV-2365): of a stage 1 search of the whole reading with N = kLatticeMaxPaths,
// the last paths that are the best paths through another word of a span of the first path.
inline constexpr std::size_t kLatticeAlternativePaths = 2;

}  // namespace azookey::host
