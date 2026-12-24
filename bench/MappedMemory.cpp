#include "MappedMemory.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace azookey::bench {

double ResidentMb() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS counters{};
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) return -1;
  return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#else
  std::ifstream statm("/proc/self/statm");
  long pages = 0, resident = 0;
  if (!(statm >> pages >> resident)) return -1;
  return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) /
         (1024.0 * 1024.0);
#endif
}

std::optional<FileRange> SectionRange(const std::filesystem::path& file, const char (&name)[5]) {
  std::ifstream input(file, std::ios::binary);
  unsigned char header[64];
  if (!input.read(reinterpret_cast<char*>(header), sizeof(header))) return std::nullopt;
  const auto load = [](const unsigned char* bytes, int width) {
    uint64_t value = 0;
    for (int i = width - 1; i >= 0; --i) value = (value << 8) | bytes[i];
    return value;
  };
  const auto count = load(header + 28, 4);
  for (uint64_t i = 0; i < count; ++i) {
    unsigned char entry[24];
    if (!input.read(reinterpret_cast<char*>(entry), sizeof(entry))) return std::nullopt;
    if (std::equal(entry, entry + 4, name)) {
      const auto offset = load(entry + 8, 8);
      return FileRange{file, offset, offset + load(entry + 16, 8)};
    }
  }
  return std::nullopt;
}

#ifdef _WIN32
std::vector<uint64_t> ResidentBytes(const std::vector<FileRange>& ranges) {
  SYSTEM_INFO system{};
  GetSystemInfo(&system);
  const uint64_t page = system.dwPageSize;
  std::vector<unsigned char> buffer(sizeof(PSAPI_WORKING_SET_INFORMATION));
  for (;;) {
    if (QueryWorkingSet(GetCurrentProcess(), buffer.data(), static_cast<DWORD>(buffer.size())))
      break;
    if (GetLastError() != ERROR_BAD_LENGTH) return {};
    const auto entries =
        reinterpret_cast<PSAPI_WORKING_SET_INFORMATION*>(buffer.data())->NumberOfEntries;
    buffer.resize(sizeof(PSAPI_WORKING_SET_INFORMATION) +
                  (entries + 4096) * sizeof(PSAPI_WORKING_SET_BLOCK));
  }
  const auto* info = reinterpret_cast<const PSAPI_WORKING_SET_INFORMATION*>(buffer.data());
  std::map<const void*, std::wstring> mapped_files;  // File name by view base.
  std::vector<uint64_t> resident(ranges.size());
  for (ULONG_PTR i = 0; i < info->NumberOfEntries; ++i) {
    const auto address = static_cast<uint64_t>(info->WorkingSetInfo[i].VirtualPage) * page;
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) ||
        region.Type != MEM_MAPPED)
      continue;
    auto name = mapped_files.find(region.AllocationBase);
    if (name == mapped_files.end()) {
      wchar_t device_path[1024];
      const auto length =
          GetMappedFileNameW(GetCurrentProcess(), region.AllocationBase, device_path, 1024);
      std::wstring file(device_path, length);
      name = mapped_files.emplace(region.AllocationBase, file.substr(file.rfind(L'\\') + 1)).first;
    }
    const uint64_t offset = address - reinterpret_cast<uint64_t>(region.AllocationBase);
    for (size_t r = 0; r < ranges.size(); ++r) {
      if (_wcsicmp(name->second.c_str(), ranges[r].file.filename().wstring().c_str()) != 0)
        continue;
      const auto begin = (std::max)(offset, ranges[r].begin);
      const auto end = (std::min)(offset + page, ranges[r].end);
      if (begin < end) resident[r] += end - begin;
    }
  }
  return resident;
}
#endif

}  // namespace azookey::bench
