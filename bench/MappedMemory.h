#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace azookey::bench {

// The bytes [begin, end) of a file.
struct FileRange {
  std::filesystem::path file;
  uint64_t begin{};
  uint64_t end{};
};

// Resident memory of this process in MB, or a negative value when it cannot be read.
double ResidentMb();

// [offset, offset + size) of section `name`, read from the .azdic section table
// (docs/azdic-physical-layer-spec.md section 15.5); nullopt without that section.
std::optional<FileRange> SectionRange(const std::filesystem::path& file, const char (&name)[5]);

#ifdef _WIN32
// Bytes of each range resident in this process: the working set pages of a view mapped from the
// range's file at a file offset inside the range. DoubleArrayTrie maps a whole file at offset 0.
// Empty when the working set cannot be read.
std::vector<uint64_t> ResidentBytes(const std::vector<FileRange>& ranges);
#endif

inline double Mb(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

}  // namespace azookey::bench
