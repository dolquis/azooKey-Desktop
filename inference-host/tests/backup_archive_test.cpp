#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "azookey/host/BackupArchive.h"
#include "azookey/host/StoreOnlyZip.h"
#include "azookey/ipc/Json.h"
#include "azookey/learning/Sha256.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;
namespace json = azookey::ipc::json;
using azookey::host::BackupError;
using azookey::host::BackupErrorCode;
using azookey::host::BackupItem;
using azookey::host::BackupManifest;
using azookey::host::BuildStoreOnlyZip;
using azookey::host::ParseStoreOnlyZip;
using azookey::host::ReadBackupArchive;
using azookey::host::ReadUserDataSourceFile;
using azookey::host::WriteBackupArchive;
using azookey::host::ZipEntry;
#ifdef _WIN32
using azookey::host::detail::ReadUserDataSourceFileWithHooks;
#endif

namespace {

// Stand-in for two different DPAPI user keys. Learning's test::Crypto() is
// real DPAPI on Windows, so it cannot model "another user's key".
class XorTestCrypto final : public azookey::learning::ByteCrypto {
 public:
  XorTestCrypto(uint8_t magic, uint8_t key) : magic_(magic), key_(key) {}

  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    cipher = {magic_};
    for (uint8_t byte : plain) cipher.push_back(static_cast<uint8_t>(byte ^ key_));
    return true;
  }

  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    if (cipher.empty() || cipher.front() != magic_) return false;
    plain.clear();
    for (size_t i = 1; i < cipher.size(); ++i)
      plain.push_back(static_cast<uint8_t>(cipher[i] ^ key_));
    return true;
  }

 private:
  uint8_t magic_;
  uint8_t key_;
};

class FailingEncryptCrypto final : public azookey::learning::ByteCrypto {
 public:
  bool Encrypt(const std::vector<uint8_t>&, std::vector<uint8_t>&) const override { return false; }
  bool Decrypt(const std::vector<uint8_t>&, std::vector<uint8_t>&) const override { return false; }
};

const XorTestCrypto& UserKey() {
  static const XorTestCrypto crypto(0xA5, 0x5A);
  return crypto;
}

const XorTestCrypto& OtherUserKey() {
  static const XorTestCrypto crypto(0xC3, 0x3C);
  return crypto;
}

class TempDir {
 public:
  TempDir() {
    static std::atomic<uint64_t> sequence{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto temp = fs::temp_directory_path();
#ifdef _WIN32
    const auto process_id = _getpid();
#else
    const auto process_id = getpid();
#endif
    do {
      path_ = temp / ("azb_" + std::to_string(process_id) + "_" + std::to_string(stamp) + "_" +
                      std::to_string(sequence.fetch_add(1)));
    } while (!fs::create_directory(path_));
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

std::vector<BackupItem> SampleItems() {
  return {
      {"learning", "learning.tsv.enc", 2, "かな\t仮名\t3\nへんかん\t変換\t1\n"},
      {"user_dictionary", "user_dict.json.enc", 1, "{\"entries\":[]}"},
  };
}

BackupManifest SampleMeta() {
  BackupManifest meta;
  meta.created_at = "2026-05-27T00:00:00+09:00";
  meta.app_version = "0.1.0";
  meta.host_version = "0.1.0";
  return meta;
}

std::string ReadBytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteBytes(const fs::path& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << bytes;
}

BackupError WriteError(const fs::path& destination, const std::vector<BackupItem>& items,
                       bool encrypt = true,
                       const azookey::learning::ByteCrypto& crypto = UserKey()) {
  BackupError error = BackupError::None;
  EXPECT_FALSE(WriteBackupArchive(destination, items, encrypt, crypto, SampleMeta(), nullptr,
                                  nullptr, &error));
  return error;
}

BackupError ReadError(const fs::path& source,
                      const azookey::learning::ByteCrypto& crypto = UserKey()) {
  BackupError error = BackupError::None;
  EXPECT_FALSE(ReadBackupArchive(source, crypto, nullptr, &error).has_value());
  return error;
}

fs::path WriteSample(const TempDir& dir, bool encrypt = true) {
  const auto path = dir.path() / "backup.zip";
  BackupError error = BackupError::Io;
  EXPECT_TRUE(WriteBackupArchive(path, SampleItems(), encrypt, UserKey(), SampleMeta(), nullptr,
                                 nullptr, &error));
  EXPECT_EQ(error, BackupError::None);
  return path;
}

// Rebuilds a valid ZIP after mutating its entries, so the ZIP layer accepts
// it and only the backup-level checks can reject it.
fs::path Repack(const TempDir& dir, const fs::path& source,
                const std::function<void(std::vector<ZipEntry>&)>& mutate) {
  auto entries = ParseStoreOnlyZip(ReadBytes(source), {}, nullptr);
  EXPECT_TRUE(entries.has_value());
  if (!entries) return source;
  mutate(*entries);
  const auto path = dir.path() / "repacked.zip";
  WriteBytes(path, BuildStoreOnlyZip(*entries));
  return path;
}

ZipEntry* FindEntry(std::vector<ZipEntry>& entries, const std::string& name) {
  for (auto& entry : entries) {
    if (entry.name == name) return &entry;
  }
  return nullptr;
}

void MutateManifest(std::vector<ZipEntry>& entries,
                    const std::function<void(json::Object&)>& mutate) {
  auto* manifest = FindEntry(entries, "manifest.json");
  ASSERT_NE(manifest, nullptr);
  const auto parsed = json::Parse(manifest->data);
  ASSERT_TRUE(parsed && parsed->IsObject());
  json::Object root = parsed->AsObject();
  mutate(root);
  manifest->data = json::Stringify(json::Value(root));
}

#ifdef _WIN32
// A junction (mount point) needs no privilege, unlike a directory symbolic
// link.
bool MakeJunction(const fs::path& link, const fs::path& target) {
  const std::wstring command =
      L"cmd.exe /c mklink /J \"" + link.native() + L"\" \"" + target.native() + L"\" >nul 2>&1";
  return _wsystem(command.c_str()) == 0 && fs::is_directory(link);
}

// Makes an existing empty directory a junction to `target`, as another process
// could while the export holds it open. The Win32 error, or ERROR_SUCCESS.
DWORD SetJunction(const fs::path& directory, const fs::path& target) {
  struct MountPointBuffer {
    DWORD ReparseTag;
    WORD ReparseDataLength;
    WORD Reserved;
    WORD SubstituteNameOffset;
    WORD SubstituteNameLength;
    WORD PrintNameOffset;
    WORD PrintNameLength;
    WCHAR PathBuffer[1];
  };
  const HANDLE handle = CreateFileW(
      directory.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return GetLastError();
  const std::wstring substitute = L"\\??\\" + target.native();
  const auto substitute_bytes = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
  // The substitute name and an empty print name, each followed by a null.
  const auto data_bytes = static_cast<WORD>(8 + substitute_bytes + 2 * sizeof(wchar_t));
  std::vector<unsigned char> buffer(8 + data_bytes, 0);
  auto* mount_point = reinterpret_cast<MountPointBuffer*>(buffer.data());
  mount_point->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
  mount_point->ReparseDataLength = data_bytes;
  mount_point->SubstituteNameLength = substitute_bytes;
  mount_point->PrintNameOffset = static_cast<WORD>(substitute_bytes + sizeof(wchar_t));
  std::copy(substitute.begin(), substitute.end(), mount_point->PathBuffer);
  DWORD returned = 0;
  const bool set =
      DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(),
                      static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr);
  const DWORD result = set ? ERROR_SUCCESS : GetLastError();
  CloseHandle(handle);
  return result;
}

// Makes an existing empty file a WSL symbolic link, which needs no privilege,
// unlike a Win32 one. The Win32 error, or ERROR_SUCCESS.
DWORD SetWslSymlink(const fs::path& file, const std::string& target) {
  constexpr DWORD kTagLxSymlink = 0xA000001D;  // IO_REPARSE_TAG_LX_SYMLINK
  const HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return GetLastError();
  // The tag, the data length and a reserved word, then the data: the layout
  // version (2) and the target in UTF-8.
  const DWORD version = 2;
  const auto data_bytes = static_cast<WORD>(sizeof(version) + target.size());
  std::vector<unsigned char> buffer(8 + data_bytes, 0);
  std::memcpy(buffer.data(), &kTagLxSymlink, sizeof(kTagLxSymlink));
  std::memcpy(buffer.data() + 4, &data_bytes, sizeof(data_bytes));
  std::memcpy(buffer.data() + 8, &version, sizeof(version));
  std::memcpy(buffer.data() + 12, target.data(), target.size());
  DWORD returned = 0;
  const bool set =
      DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(),
                      static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr);
  const DWORD result = set ? ERROR_SUCCESS : GetLastError();
  CloseHandle(handle);
  return result;
}

// The hooks of a file system that does not have the reparse tag query.
azookey::host::detail::ImportHooks WithoutTheTagQuery() {
  azookey::host::detail::ImportHooks hooks;
  hooks.attribute_tag_error = [] { return static_cast<unsigned long>(ERROR_INVALID_PARAMETER); };
  return hooks;
}

bool WriteWithHooks(const fs::path& destination, const azookey::host::detail::ExportHooks& hooks,
                    BackupError* error) {
  return azookey::host::detail::WriteBackupArchiveWithHooks(
      destination, SampleItems(), true, UserKey(), SampleMeta(), nullptr, nullptr, error, hooks);
}

size_t CountEntries(const fs::path& directory) {
  return static_cast<size_t>(
      std::distance(fs::directory_iterator(directory), fs::directory_iterator()));
}
#endif

}  // namespace

TEST(BackupArchiveTest, EncryptedRoundTripRestoresPlaintextAndManifest) {
  TempDir dir;
  const auto path = dir.path() / "backup.zip";
  BackupManifest written;
  uint64_t size = 0;
  BackupError error = BackupError::Io;
  ASSERT_TRUE(WriteBackupArchive(path, SampleItems(), true, UserKey(), SampleMeta(), &written,
                                 &size, &error));
  EXPECT_EQ(error, BackupError::None);
  EXPECT_EQ(size, fs::file_size(path));
  EXPECT_TRUE(written.encrypted);
  EXPECT_EQ(written.encryption_method, "dpapi-user-scope");

  BackupManifest manifest;
  error = BackupError::Io;
  const auto items = ReadBackupArchive(path, UserKey(), &manifest, &error);
  ASSERT_TRUE(items.has_value());
  EXPECT_EQ(error, BackupError::None);
  const auto expected = SampleItems();
  ASSERT_EQ(items->size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ((*items)[i].name, expected[i].name);
    EXPECT_EQ((*items)[i].file, expected[i].file);
    EXPECT_EQ((*items)[i].count, expected[i].count);
    EXPECT_EQ((*items)[i].plaintext, expected[i].plaintext);
  }
  EXPECT_EQ(manifest.version, 1);
  EXPECT_EQ(manifest.created_at, "2026-05-27T00:00:00+09:00");
  EXPECT_EQ(manifest.app_version, "0.1.0");
  EXPECT_EQ(manifest.host_version, "0.1.0");
  EXPECT_TRUE(manifest.encrypted);
  EXPECT_EQ(manifest.encryption_method, "dpapi-user-scope");
  ASSERT_EQ(manifest.items.size(), written.items.size());
  for (size_t i = 0; i < manifest.items.size(); ++i) {
    EXPECT_EQ(manifest.items[i].sha256, written.items[i].sha256);
  }
}

TEST(BackupArchiveTest, StoresCiphertextAndChecksumsTheStoredBytes) {
  TempDir dir;
  const auto path = WriteSample(dir);
  const auto entries = ParseStoreOnlyZip(ReadBytes(path), {}, nullptr);
  ASSERT_TRUE(entries.has_value());
  ASSERT_EQ(entries->size(), 3u);
  EXPECT_EQ((*entries)[0].name, "manifest.json");
  const auto manifest = json::Parse((*entries)[0].data);
  ASSERT_TRUE(manifest.has_value());
  EXPECT_EQ(manifest->GetString("encryption_method"), "dpapi-user-scope");

  const auto items = SampleItems();
  const auto* listed = manifest->GetArray("items");
  ASSERT_NE(listed, nullptr);
  ASSERT_EQ(listed->size(), items.size());
  for (size_t i = 0; i < items.size(); ++i) {
    const auto& stored = (*entries)[i + 1];
    EXPECT_EQ(stored.name, items[i].file);
    EXPECT_EQ(static_cast<uint8_t>(stored.data.front()), 0xA5);
    EXPECT_EQ(stored.data.find(items[i].plaintext), std::string::npos);
    EXPECT_EQ((*listed)[i].GetString("sha256"), azookey::learning::Sha256Hex(stored.data));
  }
}

TEST(BackupArchiveTest, PlaintextExportRecordsMethodNoneAndStoresPlaintext) {
  TempDir dir;
  const auto path = WriteSample(dir, false);
  const auto entries = ParseStoreOnlyZip(ReadBytes(path), {}, nullptr);
  ASSERT_TRUE(entries.has_value());
  EXPECT_EQ((*entries)[1].data, SampleItems()[0].plaintext);

  BackupManifest manifest;
  const auto items = ReadBackupArchive(path, OtherUserKey(), &manifest, nullptr);
  ASSERT_TRUE(items.has_value());
  EXPECT_FALSE(manifest.encrypted);
  EXPECT_EQ(manifest.encryption_method, "none");
  EXPECT_EQ((*items)[1].plaintext, SampleItems()[1].plaintext);
}

TEST(BackupArchiveTest, DifferentKeyPassesChecksumButFailsToDecrypt) {
  TempDir dir;
  EXPECT_EQ(ReadError(WriteSample(dir), OtherUserKey()), BackupError::DecryptFailed);
}

TEST(BackupArchiveTest, SameInputsProduceIdenticalFiles) {
  TempDir dir;
  const auto first = dir.path() / "first.zip";
  const auto second = dir.path() / "second.zip";
  ASSERT_TRUE(WriteBackupArchive(first, SampleItems(), true, UserKey(), SampleMeta(), nullptr,
                                 nullptr, nullptr));
  ASSERT_TRUE(WriteBackupArchive(second, SampleItems(), true, UserKey(), SampleMeta(), nullptr,
                                 nullptr, nullptr));
  EXPECT_EQ(ReadBytes(first), ReadBytes(second));
}

TEST(BackupArchiveTest, EmptyItemListRoundTrips) {
  TempDir dir;
  const auto path = dir.path() / "empty.zip";
  ASSERT_TRUE(
      WriteBackupArchive(path, {}, true, UserKey(), SampleMeta(), nullptr, nullptr, nullptr));
  const auto items = ReadBackupArchive(path, UserKey(), nullptr, nullptr);
  ASSERT_TRUE(items.has_value());
  EXPECT_TRUE(items->empty());
}

TEST(BackupArchiveTest, RefusesToOverwriteExistingDestination) {
  TempDir dir;
  const auto path = dir.path() / "backup.zip";
  WriteBytes(path, "keep");
  EXPECT_EQ(WriteError(path, SampleItems()), BackupError::DestinationExists);
  EXPECT_EQ(ReadBytes(path), "keep");
}

// An empty file is still a file: the empty placeholder a save dialog leaves is refused and kept
// as it was, so the settings app must not let a dialog create one (DEV-2359).
TEST(BackupArchiveTest, RefusesAnEmptyFileAtTheDestinationAndKeepsIt) {
  TempDir dir;
  const auto path = dir.path() / "backup.zip";
  WriteBytes(path, "");
  EXPECT_EQ(WriteError(path, SampleItems()), BackupError::DestinationExists);
  ASSERT_TRUE(fs::is_regular_file(path));
  EXPECT_EQ(fs::file_size(path), 0u);
}

TEST(BackupArchiveTest, RejectsUnsafeDestinationPaths) {
  TempDir dir;
  EXPECT_EQ(WriteError("relative.zip", SampleItems()), BackupError::InvalidPath);
  EXPECT_EQ(WriteError(dir.path() / "backup.txt", SampleItems()), BackupError::InvalidPath);
  EXPECT_EQ(WriteError(dir.path() / "sub" / ".." / "backup.zip", SampleItems()),
            BackupError::InvalidPath);
  EXPECT_EQ(WriteError(dir.path() / "missing" / "backup.zip", SampleItems()),
            BackupError::InvalidPath);
  EXPECT_FALSE(fs::exists(dir.path() / "missing"));
  EXPECT_FALSE(fs::exists(dir.path() / "backup.txt"));
}

TEST(BackupArchiveTest, AcceptsUppercaseZipExtension) {
  TempDir dir;
  EXPECT_TRUE(WriteBackupArchive(dir.path() / "BACKUP.ZIP", SampleItems(), true, UserKey(),
                                 SampleMeta(), nullptr, nullptr, nullptr));
}

TEST(BackupArchiveTest, RejectsInvalidOrDuplicateItemNames) {
  TempDir dir;
  const auto path = dir.path() / "backup.zip";
  const std::vector<std::vector<BackupItem>> invalid = {
      {{"Learning", "learning.tsv.enc", 0, ""}},
      {{"learning", "dir/learning.tsv.enc", 0, ""}},
      {{"learning", "..", 0, ""}},
      {{"learning", "", 0, ""}},
      {{"learning", "manifest.json", 0, ""}},
      {{"learning", "a.enc", 0, ""}, {"learning", "b.enc", 0, ""}},
      {{"a", "same.enc", 0, ""}, {"b", "same.enc", 0, ""}},
  };
  for (const auto& items : invalid) {
    EXPECT_EQ(WriteError(path, items), BackupError::InvalidPath);
  }
  EXPECT_FALSE(fs::exists(path));
}

TEST(BackupArchiveTest, RejectsMoreItemsThanTheArchiveCanHold) {
  TempDir dir;
  std::vector<BackupItem> items;
  for (int i = 0; i < 16; ++i) {
    items.push_back({"item" + std::to_string(i), "item" + std::to_string(i) + ".enc", 0, "x"});
  }
  EXPECT_EQ(WriteError(dir.path() / "backup.zip", items), BackupError::TooLarge);
}

TEST(BackupArchiveTest, RejectsItemLargerThanEntryLimit) {
  TempDir dir;
  const std::vector<BackupItem> items = {
      {"learning", "learning.tsv", 0, std::string(32u * 1024 * 1024 + 1, 'x')}};
  EXPECT_EQ(WriteError(dir.path() / "backup.zip", items, false), BackupError::TooLarge);
}

TEST(BackupArchiveTest, EncryptionFailureReportsIoAndWritesNothing) {
  TempDir dir;
  const auto path = dir.path() / "backup.zip";
  const FailingEncryptCrypto failing;
  EXPECT_EQ(WriteError(path, SampleItems(), true, failing), BackupError::Io);
  EXPECT_FALSE(fs::exists(path));
}

TEST(BackupArchiveTest, ReadRejectsMissingSourceAndUnsafePaths) {
  TempDir dir;
  EXPECT_EQ(ReadError(dir.path() / "absent.zip"), BackupError::SourceMissing);
  EXPECT_EQ(ReadError("relative.zip"), BackupError::InvalidPath);
  EXPECT_EQ(ReadError(dir.path() / "sub" / ".." / "absent.zip"), BackupError::InvalidPath);
  const auto text = dir.path() / "backup.txt";
  WriteBytes(text, "x");
  EXPECT_EQ(ReadError(text), BackupError::InvalidPath);
}

TEST(BackupArchiveTest, ReadRejectsDirectoryWithZipName) {
  TempDir dir;
  const auto directory = dir.path() / "folder.zip";
  fs::create_directories(directory);
  EXPECT_EQ(ReadError(directory), BackupError::InvalidPath);
}

TEST(BackupArchiveTest, ReadRejectsFileOverSizeLimitBeforeReading) {
  TempDir dir;
  const auto path = dir.path() / "huge.zip";
  WriteBytes(path, "");
  fs::resize_file(path, 64u * 1024 * 1024 + 1);
  EXPECT_EQ(ReadError(path), BackupError::TooLarge);
}

// learning-data-management-spec section 5: the rules hold for every
// component, not only the file name.
TEST(BackupArchiveTest, RejectsAColonOrAReservedNameInAnyComponent) {
  TempDir dir;
  for (const char* directory : {"a:b", "CON", "nul.d", "LPT1"}) {
    SCOPED_TRACE(directory);
    // Joined as text: on Windows, operator/ would take "a:b" for a path with
    // the root name "a:" and drop the left side.
    auto parent = dir.path();
    parent += "/";
    parent += directory;
    const auto path = parent / "backup.zip";
    ASSERT_TRUE(path.is_absolute());
    EXPECT_EQ(WriteError(path, SampleItems()), BackupError::InvalidPath);
    EXPECT_EQ(ReadError(path), BackupError::InvalidPath);
    EXPECT_FALSE(azookey::host::IsAcceptableUserDataSourcePath(parent / "d.txt"));
  }
  // COM and LPT with a superscript digit (U+00B9, U+00B2, U+00B3), built from
  // their UTF-8 bytes; the file name too, as the temporary file would share it.
  for (const char8_t digit : {char8_t{0xB9}, char8_t{0xB2}, char8_t{0xB3}}) {
    for (const std::u8string device : {u8"COM", u8"lpt"}) {
      auto name = device;
      name += char8_t{0xC2};
      name += digit;
      const fs::path reserved(name);
      // Not path::string(): the code page may have no such character.
      SCOPED_TRACE(std::string(name.begin(), name.end()));
      EXPECT_EQ(WriteError(dir.path() / reserved / "backup.zip", SampleItems()),
                BackupError::InvalidPath);
      EXPECT_EQ(WriteError(dir.path() / fs::path(name + u8".zip"), SampleItems()),
                BackupError::InvalidPath);
      EXPECT_EQ(ReadError(dir.path() / reserved / "backup.zip"), BackupError::InvalidPath);
      EXPECT_FALSE(azookey::host::IsAcceptableUserDataSourcePath(dir.path() / reserved / "d.txt"));
      EXPECT_FALSE(
          azookey::host::IsAcceptableUserDataSourcePath(dir.path() / fs::path(name + u8" .txt")));
    }
  }
  // A superscript digit elsewhere, or after another name, is no device.
  for (const std::u8string name : {u8"COM1x", u8"CON", u8"COMx"}) {
    auto other = name;
    other += char8_t{0xC2};
    other += char8_t{0xB9};
    SCOPED_TRACE(std::string(other.begin(), other.end()));
    EXPECT_TRUE(azookey::host::IsAcceptableUserDataSourcePath(dir.path() / fs::path(other)));
  }
}

TEST(BackupArchiveTest, ReadUserDataSourceFileReadsARegularFileUpToTheLimit) {
  TempDir dir;
  const auto path = dir.path() / "dictionary.txt";
  WriteBytes(path, "abcd");
  std::string out;
  EXPECT_EQ(ReadUserDataSourceFile(path, 4, out), BackupError::None);
  EXPECT_EQ(out, "abcd");
  EXPECT_EQ(ReadUserDataSourceFile(path, 3, out), BackupError::TooLarge);
  EXPECT_TRUE(out.empty());
  WriteBytes(path, "");
  EXPECT_EQ(ReadUserDataSourceFile(path, 4, out), BackupError::None);
  EXPECT_TRUE(out.empty());
  EXPECT_EQ(ReadUserDataSourceFile(dir.path() / "absent.txt", 4, out), BackupError::SourceMissing);
  EXPECT_EQ(ReadUserDataSourceFile(dir.path() / "absent" / "d.txt", 4, out),
            BackupError::SourceMissing);
  EXPECT_EQ(ReadUserDataSourceFile(dir.path(), 4, out), BackupError::InvalidPath);
  EXPECT_EQ(ReadUserDataSourceFile("dictionary.txt", 4, out), BackupError::InvalidPath);
}

// A link or junction as the last component is refused, not followed.
TEST(BackupArchiveTest, ReadRefusesALinkAsTheLastComponent) {
  TempDir dir;
  const auto archive = WriteSample(dir);
  std::string out;
  std::string not_run;
#ifdef _WIN32
  const auto real = dir.path() / "real";
  fs::create_directories(real);
  const auto junction = dir.path() / "junction.zip";
  if (MakeJunction(junction, real)) {
    EXPECT_EQ(ReadError(junction), BackupError::InvalidPath);
    EXPECT_EQ(ReadUserDataSourceFile(junction, 1024, out), BackupError::InvalidPath);
    fs::remove(junction);  // The junction, not its target.
  } else {
    not_run = "could not create a junction here; ";
  }
#endif
  const auto link = dir.path() / "link.zip";
  std::error_code ec;
  fs::create_symlink(archive, link, ec);
  if (ec) GTEST_SKIP() << not_run << "symbolic links are not available: " << ec.message();
  EXPECT_EQ(ReadError(link), BackupError::InvalidPath);
  EXPECT_EQ(ReadUserDataSourceFile(link, 1024 * 1024, out), BackupError::InvalidPath);
  EXPECT_TRUE(out.empty());
  if (!not_run.empty()) GTEST_SKIP() << not_run;
}

#ifdef _WIN32
// FAT32 and exFAT fail the reparse tag query and have no reparse points: a
// file there is read, and a directory is still refused.
TEST(BackupArchiveTest, AFileIsReadWhereTheReparseTagQueryIsNotSupported) {
  TempDir dir;
  const auto archive = WriteSample(dir);
  std::string out;
  EXPECT_EQ(ReadUserDataSourceFileWithHooks(archive, 1024 * 1024, out, WithoutTheTagQuery()),
            BackupError::None);
  EXPECT_EQ(out, ReadBytes(archive));
  EXPECT_EQ(ReadUserDataSourceFileWithHooks(dir.path(), 1024, out, WithoutTheTagQuery()),
            BackupError::InvalidPath);
}

// A reparse point is judged by its tag, and is not read when the tag cannot be
// asked for.
TEST(BackupArchiveTest, AReparsePointWhoseTagCannotBeReadIsNotRead) {
  TempDir dir;
  const auto real = dir.path() / "real.txt";
  WriteBytes(real, "abcd");
  std::string out;
  std::string not_run;
  auto hooks = WithoutTheTagQuery();
  bool opened_to_read = false;
  hooks.before_read_open = [&] { opened_to_read = true; };
  const auto wsl_link = dir.path() / "wsl.txt";
  WriteBytes(wsl_link, "");
  const DWORD wsl_error = SetWslSymlink(wsl_link, "real.txt");
  if (wsl_error == ERROR_SUCCESS) {
    EXPECT_EQ(ReadUserDataSourceFile(wsl_link, 1024, out), BackupError::InvalidPath);
    EXPECT_EQ(ReadUserDataSourceFileWithHooks(wsl_link, 1024, out, hooks), BackupError::Io);
    EXPECT_FALSE(opened_to_read);
    DeleteFileW(wsl_link.c_str());  // The link, not its target.
  } else {
    not_run = "could not make a WSL symbolic link here: error " + std::to_string(wsl_error) + "; ";
  }
  const auto link = dir.path() / "link.txt";
  std::error_code ec;
  fs::create_symlink(real, link, ec);
  if (ec) GTEST_SKIP() << not_run << "symbolic links are not available: " << ec.message();
  EXPECT_EQ(ReadUserDataSourceFileWithHooks(link, 1024, out, hooks), BackupError::Io);
  EXPECT_FALSE(opened_to_read);
  EXPECT_TRUE(out.empty());
  if (!not_run.empty()) GTEST_SKIP() << not_run;
}

// Another file put in the place of the one looked at is not read.
TEST(BackupArchiveTest, AFileReplacedAfterItIsLookedAtIsRefused) {
  TempDir dir;
  const auto path = dir.path() / "dictionary.txt";
  const auto other = dir.path() / "other.txt";
  WriteBytes(path, "abcd");
  WriteBytes(other, "efgh");
  auto hooks = WithoutTheTagQuery();
  std::error_code ec;
  hooks.before_read_open = [&] {
    fs::rename(path, dir.path() / "moved.txt", ec);
    if (!ec) fs::rename(other, path, ec);
  };
  std::string out;
  EXPECT_EQ(ReadUserDataSourceFileWithHooks(path, 1024, out, hooks), BackupError::InvalidPath);
  EXPECT_FALSE(ec) << ec.message();
  EXPECT_TRUE(out.empty());
}

TEST(BackupArchiveTest, LocalDriveFinalPathHasADriveLetter) {
  EXPECT_TRUE(azookey::host::IsLocalDriveFinalPath(L"\\\\?\\C:\\a\\b.zip"));
  EXPECT_TRUE(azookey::host::IsLocalDriveFinalPath(L"\\\\?\\d:\\b.zip"));
  EXPECT_TRUE(azookey::host::IsLocalDriveFinalPath(L"\\\\?\\Z:\\"));
  for (const wchar_t* path :
       {L"", L"C:\\a\\b.zip", L"\\\\?\\UNC\\server\\share\\b.zip",
        L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\b.zip", L"\\\\?\\C:",
        L"\\\\?\\C:/b.zip", L"\\\\?\\1:\\b.zip", L"\\??\\C:\\b.zip", L"\\\\.\\C:\\b.zip"}) {
    EXPECT_FALSE(azookey::host::IsLocalDriveFinalPath(path)) << fs::path(path).string();
  }
}

// The export refuses a parent directory whose final path names another place
// without "\\?\" (learning-data-management-spec section 5).
TEST(BackupArchiveTest, AFinalPathLosesItsPrefixOnlyWhereItStillNamesTheSamePlace) {
  const auto written = [](const wchar_t* final_path) -> std::wstring {
    const auto path = azookey::host::detail::DrivePathOfFinalPath(final_path);
    return path ? path->native() : L"(refused)";
  };
  EXPECT_EQ(written(L"\\\\?\\C:\\a\\b.zip"), L"C:\\a\\b.zip");
  EXPECT_EQ(written(L"\\\\?\\d:\\a.b\\c d"), L"d:\\a.b\\c d");
  EXPECT_EQ(written(L"\\\\?\\C:\\CONSOLE\\COM10"), L"C:\\CONSOLE\\COM10");
  EXPECT_EQ(written(L"\\\\?\\Z:\\"), L"Z:\\");
  for (const wchar_t* final_path : {
           // Win32 drops a trailing '.' or ' ' of a component,
           L"\\\\?\\C:\\a.\\b",
           L"\\\\?\\C:\\a\\b.",
           L"\\\\?\\C:\\a \\b",
           // takes a ':' for a stream, and maps a reserved name, also with an
           // extension.
           L"\\\\?\\C:\\a\\b:c",
           L"\\\\?\\C:\\CON\\b",
           L"\\\\?\\C:\\a\\nul.txt",
           L"\\\\?\\C:\\a\\COM1",
           // Not a local drive, and not a final path.
           L"\\\\?\\UNC\\server\\share\\a",
           L"C:\\a\\b",
       }) {
    EXPECT_EQ(written(final_path), L"(refused)") << fs::path(final_path).string();
  }
  // COM and LPT with a superscript digit (U+00B9, U+00B2, U+00B3) are devices too.
  for (const wchar_t digit : {wchar_t{0xB9}, wchar_t{0xB2}, wchar_t{0xB3}}) {
    for (const wchar_t* device : {L"\\\\?\\C:\\a\\COM", L"\\\\?\\C:\\LPT"}) {
      const std::wstring final_path = device + std::wstring(1, digit) + L"\\b";
      EXPECT_EQ(written(final_path.c_str()), L"(refused)") << static_cast<int>(digit);
    }
  }
}

// learning-data-management-spec section 5: a network location whose name or
// share is not found, or whose connection was lost, is refused like any other
// place that is not a local drive; a missing file stays a missing file.
TEST(BackupArchiveTest, AFailureToOpenIsReportedByItsCause) {
  const struct {
    unsigned long win32_error;
    BackupError expected;
  } cases[] = {
      {ERROR_BAD_NETPATH, BackupError::InvalidPath},
      {ERROR_BAD_NET_NAME, BackupError::InvalidPath},
      {ERROR_NETNAME_DELETED, BackupError::InvalidPath},
      {ERROR_FILE_NOT_FOUND, BackupError::SourceMissing},
      {ERROR_PATH_NOT_FOUND, BackupError::SourceMissing},
      {ERROR_INVALID_NAME, BackupError::SourceMissing},
      {ERROR_BAD_PATHNAME, BackupError::SourceMissing},
      {ERROR_DIRECTORY, BackupError::SourceMissing},
      {ERROR_ACCESS_DENIED, BackupError::Io},
      {ERROR_SHARING_VIOLATION, BackupError::Io},
      {ERROR_LOGON_FAILURE, BackupError::Io},
  };
  for (const auto& c : cases) {
    EXPECT_EQ(azookey::host::detail::SourceOpenFailure(c.win32_error), c.expected) << c.win32_error;
  }
}

// A junction among the directories is followed (learning-data-management-spec
// section 5): the import reads the file it leads to, and the export writes
// into the directory it leads to.
TEST(BackupArchiveTest, AJunctionAmongTheDirectoriesIsFollowedToALocalDrive) {
  TempDir dir;
  const auto real = dir.path() / "real";
  fs::create_directories(real);
  const auto junction = dir.path() / "junction";
  if (!MakeJunction(junction, real)) GTEST_SKIP() << "could not create a junction here";
  const auto through = junction / "backup.zip";
  BackupError error = BackupError::Io;
  uint64_t size = 0;
  ASSERT_TRUE(WriteBackupArchive(through, SampleItems(), true, UserKey(), SampleMeta(), nullptr,
                                 &size, &error))
      << BackupErrorCode(error);
  ASSERT_TRUE(fs::is_regular_file(fs::symlink_status(real / "backup.zip")));
  EXPECT_EQ(fs::file_size(real / "backup.zip"), size);
  // No temporary file is left beside it.
  EXPECT_EQ(std::distance(fs::directory_iterator(real), fs::directory_iterator()), 1);
  const auto items = ReadBackupArchive(through, UserKey(), nullptr, &error);
  ASSERT_TRUE(items.has_value()) << BackupErrorCode(error);
  EXPECT_EQ(items->size(), SampleItems().size());
  EXPECT_EQ(WriteError(through, SampleItems()), BackupError::DestinationExists);

  WriteBytes(real / "dictionary.txt", "abc");
  std::string out;
  EXPECT_EQ(ReadUserDataSourceFile(junction / "dictionary.txt", 16, out), BackupError::None);
  EXPECT_EQ(out, "abc");
  fs::remove(junction);  // The junction, not its target.
}

// A directory link leading to a network share is refused, for the import and
// the export (learning-data-management-spec section 5). The share is this
// machine's administrative share, so the test runs only where a directory
// symbolic link can be made and the share can be reached.
TEST(BackupArchiveTest, ANetworkShareReachedThroughADirectoryLinkIsRefused) {
  TempDir dir;
  const auto real = dir.path() / "real";
  fs::create_directories(real);
  const auto archive = WriteSample(dir);
  fs::copy_file(archive, real / "backup.zip");
  WriteBytes(real / "dictionary.txt", "abc");
  const auto local = fs::absolute(real).native();
  if (local.size() < 3 || local[1] != L':') GTEST_SKIP() << "no drive letter";
  const fs::path share =
      L"\\\\localhost\\" + local.substr(0, 1) + L"$" + local.substr(2);  // \\localhost\C$\...
  std::error_code ec;
  if (!fs::is_regular_file(share / "backup.zip", ec)) {
    GTEST_SKIP() << "the administrative share is not reachable";
  }
  const auto remote = dir.path() / "remote";
  fs::create_directory_symlink(share, remote, ec);
  if (ec) GTEST_SKIP() << "directory symbolic links are not available: " << ec.message();
  if (!fs::is_regular_file(remote / "backup.zip", ec)) {
    GTEST_SKIP() << "a link to a remote directory is not evaluated here";
  }

  EXPECT_EQ(ReadError(remote / "backup.zip"), BackupError::InvalidPath);
  std::string out;
  EXPECT_EQ(ReadUserDataSourceFile(remote / "dictionary.txt", 16, out), BackupError::InvalidPath);
  EXPECT_TRUE(out.empty());
  EXPECT_EQ(WriteError(remote / "written.zip", SampleItems()), BackupError::InvalidPath);
  EXPECT_FALSE(fs::exists(real / "written.zip"));
  fs::remove(remote, ec);  // The link, not its target.
}

// A directory link leading to a share that does not exist is refused as a
// network location, not reported as a missing file, for the import, the
// export and the read the user dictionary import makes
// (learning-data-management-spec section 5).
TEST(BackupArchiveTest, AShareThatCannotBeReachedIsRefusedAsANetworkLocation) {
  TempDir dir;
  const auto remote = dir.path() / "remote";
  std::error_code ec;
  fs::create_directory_symlink(L"\\\\localhost\\azookey-test-no-such-share", remote, ec);
  if (ec) GTEST_SKIP() << "directory symbolic links are not available: " << ec.message();
  // Only where the link is evaluated and this machine answers that it has no
  // such share.
  const HANDLE probe = CreateFileW((remote / "backup.zip").c_str(), FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  const DWORD probe_error = probe == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (probe != INVALID_HANDLE_VALUE) CloseHandle(probe);
  if (probe_error != ERROR_BAD_NET_NAME && probe_error != ERROR_BAD_NETPATH) {
    fs::remove(remote, ec);
    GTEST_SKIP() << "the share is not reported missing here: error " << probe_error;
  }

  EXPECT_EQ(ReadError(remote / "backup.zip"), BackupError::InvalidPath);
  std::string out;
  EXPECT_EQ(ReadUserDataSourceFile(remote / "dictionary.txt", 16, out), BackupError::InvalidPath);
  EXPECT_TRUE(out.empty());
  EXPECT_EQ(WriteError(remote / "written.zip", SampleItems()), BackupError::InvalidPath);
  fs::remove(remote, ec);  // The link.
}

TEST(BackupArchiveTest, AFinalPathJoinsANameWithOneSeparator) {
  const struct {
    const wchar_t* directory;
    const wchar_t* joined;
  } cases[] = {
      {L"\\\\?\\C:\\a", L"\\\\?\\C:\\a\\b.zip"},
      {L"\\\\?\\C:\\a\\b c", L"\\\\?\\C:\\a\\b c\\b.zip"},
      // The root of a drive ends in a separator already.
      {L"\\\\?\\C:\\", L"\\\\?\\C:\\b.zip"},
      {L"\\\\?\\z:\\", L"\\\\?\\z:\\b.zip"},
  };
  for (const auto& c : cases) {
    EXPECT_EQ(azookey::host::detail::JoinFinalPath(c.directory, L"b.zip"), c.joined)
        << fs::path(c.directory).string();
  }
}

// An empty parent directory made a junction after it is checked is found
// before anything is written, and nothing is left where the junction leads
// (learning-data-management-spec section 5).
TEST(BackupArchiveTest, AJunctionPutOnTheParentAfterItIsCheckedIsRefused) {
  TempDir dir;
  const auto parent = dir.path() / "parent";
  const auto elsewhere = dir.path() / "elsewhere";
  fs::create_directories(parent);
  fs::create_directories(elsewhere);
  DWORD junction_error = ERROR_SUCCESS;
  azookey::host::detail::ExportHooks hooks;
  hooks.before_temporary_file = [&] { junction_error = SetJunction(parent, elsewhere); };
  bool reached_the_write = false;
  hooks.after_temporary_file_check = [&] { reached_the_write = true; };
  BackupError error = BackupError::None;
  const bool written = WriteWithHooks(parent / "backup.zip", hooks, &error);
  if (junction_error != ERROR_SUCCESS) {
    GTEST_SKIP() << "could not make the parent a junction here: error " << junction_error;
  }
  EXPECT_FALSE(written);
  EXPECT_EQ(error, BackupError::InvalidPath) << BackupErrorCode(error);
  EXPECT_FALSE(reached_the_write);  // Refused before the archive is written.
  EXPECT_EQ(CountEntries(elsewhere), 0u);
  fs::remove(parent);  // The junction, not its target.
}

// A parent made a junction to a directory that does not exist is refused as
// a junction too, not reported as a failure to write.
TEST(BackupArchiveTest, AJunctionPutOnTheParentToNowhereIsRefused) {
  TempDir dir;
  const auto parent = dir.path() / "parent";
  fs::create_directories(parent);
  DWORD junction_error = ERROR_SUCCESS;
  azookey::host::detail::ExportHooks hooks;
  hooks.before_temporary_file = [&] {
    junction_error = SetJunction(parent, dir.path() / "missing");
  };
  BackupError error = BackupError::None;
  const bool written = WriteWithHooks(parent / "backup.zip", hooks, &error);
  if (junction_error != ERROR_SUCCESS) {
    GTEST_SKIP() << "could not make the parent a junction here: error " << junction_error;
  }
  EXPECT_FALSE(written);
  EXPECT_EQ(error, BackupError::InvalidPath) << BackupErrorCode(error);
  EXPECT_FALSE(fs::exists(dir.path() / "missing"));
  fs::remove(parent);  // The junction.
}

// learning-data-management-spec sections 4.5 and 5: Windows refusing to create
// the temporary file (Controlled Folder Access, for one) is access_denied, so
// the settings app can say so; nothing is left in the parent.
TEST(BackupArchiveTest, ARefusedTemporaryFileIsReportedAsAccessDenied) {
  TempDir dir;
  const auto parent = dir.path() / "parent";
  fs::create_directories(parent);
  azookey::host::detail::ExportHooks hooks;
  hooks.temporary_file_error = [] { return static_cast<unsigned long>(ERROR_ACCESS_DENIED); };
  bool reached_the_write = false;
  hooks.after_temporary_file_check = [&] { reached_the_write = true; };
  BackupError error = BackupError::None;
  EXPECT_FALSE(WriteWithHooks(parent / "backup.zip", hooks, &error));
  EXPECT_EQ(error, BackupError::AccessDenied) << BackupErrorCode(error);
  EXPECT_EQ(BackupErrorCode(error), "access_denied");
  EXPECT_FALSE(reached_the_write);
  EXPECT_EQ(CountEntries(parent), 0u);
}

// Any other failure to create the temporary file stays io.
TEST(BackupArchiveTest, OtherFailuresToCreateTheTemporaryFileStayIo) {
  for (const DWORD injected :
       {static_cast<DWORD>(ERROR_DISK_FULL), static_cast<DWORD>(ERROR_SHARING_VIOLATION),
        static_cast<DWORD>(ERROR_WRITE_PROTECT)}) {
    SCOPED_TRACE(injected);
    TempDir dir;
    const auto parent = dir.path() / "parent";
    fs::create_directories(parent);
    azookey::host::detail::ExportHooks hooks;
    hooks.temporary_file_error = [injected] { return static_cast<unsigned long>(injected); };
    BackupError error = BackupError::None;
    EXPECT_FALSE(WriteWithHooks(parent / "backup.zip", hooks, &error));
    EXPECT_EQ(error, BackupError::Io) << BackupErrorCode(error);
    EXPECT_EQ(CountEntries(parent), 0u);
  }
}

// A parent made a junction is refused as one even when the creation under it
// is refused with ERROR_ACCESS_DENIED: the link is the cause that is reported.
TEST(BackupArchiveTest, AJunctionOnTheParentWinsOverAnAccessDeniedCreation) {
  TempDir dir;
  const auto parent = dir.path() / "parent";
  fs::create_directories(parent);
  DWORD junction_error = ERROR_SUCCESS;
  azookey::host::detail::ExportHooks hooks;
  hooks.before_temporary_file = [&] {
    junction_error = SetJunction(parent, dir.path() / "missing");
  };
  hooks.temporary_file_error = [] { return static_cast<unsigned long>(ERROR_ACCESS_DENIED); };
  BackupError error = BackupError::None;
  const bool written = WriteWithHooks(parent / "backup.zip", hooks, &error);
  if (junction_error != ERROR_SUCCESS) {
    GTEST_SKIP() << "could not make the parent a junction here: error " << junction_error;
  }
  EXPECT_FALSE(written);
  EXPECT_EQ(error, BackupError::InvalidPath) << BackupErrorCode(error);
  fs::remove(parent);  // The junction.
}

// A destination created by another process after the check is not replaced
// by the commit, and the temporary file is removed
// (learning-data-management-spec section 5).
TEST(BackupArchiveTest, ADestinationCreatedAfterTheCheckIsNotReplaced) {
  TempDir dir;
  const auto destination = dir.path() / "backup.zip";
  azookey::host::detail::ExportHooks hooks;
  hooks.after_temporary_file_check = [&] { WriteBytes(destination, "theirs"); };
  BackupError error = BackupError::None;
  EXPECT_FALSE(WriteWithHooks(destination, hooks, &error));
  EXPECT_EQ(error, BackupError::DestinationExists) << BackupErrorCode(error);
  EXPECT_EQ(ReadBytes(destination), "theirs");
  EXPECT_EQ(CountEntries(dir.path()), 1u);  // No temporary file is left.
}

// A parent named by its 8.3 short name is checked by its long final path, and
// the archive is committed there.
TEST(BackupArchiveTest, AParentNamedByItsShortNameIsWrittenUnderItsLongName) {
  TempDir dir;
  const auto parent = dir.path() / "a long directory name";
  fs::create_directories(parent);
  std::wstring short_parent(MAX_PATH, L'\0');
  const DWORD length = GetShortPathNameW(parent.c_str(), short_parent.data(),
                                         static_cast<DWORD>(short_parent.size()));
  if (length == 0 || length >= short_parent.size()) {
    GTEST_SKIP() << "no short path here: error " << GetLastError();
  }
  short_parent.resize(length);
  if (fs::path(short_parent).filename() == parent.filename()) {
    GTEST_SKIP() << "8.3 names are not generated on this volume";
  }
  BackupError error = BackupError::Io;
  EXPECT_TRUE(WriteBackupArchive(fs::path(short_parent) / "backup.zip", SampleItems(), true,
                                 UserKey(), SampleMeta(), nullptr, nullptr, &error))
      << BackupErrorCode(error);
  EXPECT_TRUE(fs::is_regular_file(parent / "backup.zip"));
  EXPECT_EQ(CountEntries(parent), 1u);
}

// A name written again in other letter case soon after it was deleted keeps
// the letter case it is given: the check after the commit does not refuse it.
TEST(BackupArchiveTest, ANameReusedInOtherLetterCaseIsCommitted) {
  TempDir dir;
  WriteBytes(dir.path() / "Backup.zip", "old");
  fs::remove(dir.path() / "Backup.zip");
  BackupError error = BackupError::Io;
  EXPECT_TRUE(WriteBackupArchive(dir.path() / "backup.zip", SampleItems(), true, UserKey(),
                                 SampleMeta(), nullptr, nullptr, &error))
      << BackupErrorCode(error);
  EXPECT_EQ(CountEntries(dir.path()), 1u);
}

// Once the temporary file is in the parent directory, the parent can neither
// be made a junction nor be renamed, and the archive is committed there
// (learning-data-management-spec section 5).
TEST(BackupArchiveTest, AParentHoldingTheTemporaryFileCannotBeRedirected) {
  TempDir dir;
  const auto parent = dir.path() / "parent";
  const auto elsewhere = dir.path() / "elsewhere";
  fs::create_directories(parent);
  fs::create_directories(elsewhere);
  DWORD junction_error = ERROR_SUCCESS;
  bool renamed = true;
  azookey::host::detail::ExportHooks hooks;
  hooks.after_temporary_file_check = [&] {
    junction_error = SetJunction(parent, elsewhere);
    renamed = MoveFileExW(parent.c_str(), (dir.path() / "moved").c_str(), 0) != 0;
  };
  BackupError error = BackupError::Io;
  ASSERT_TRUE(WriteWithHooks(parent / "backup.zip", hooks, &error)) << BackupErrorCode(error);
  EXPECT_EQ(junction_error, static_cast<DWORD>(ERROR_DIR_NOT_EMPTY));
  EXPECT_FALSE(renamed);
  EXPECT_TRUE(fs::is_regular_file(fs::symlink_status(parent / "backup.zip")));
  EXPECT_EQ(CountEntries(parent), 1u);  // No temporary file is left beside it.
  EXPECT_EQ(CountEntries(elsewhere), 0u);
}

// A parent directory whose final path is longer than MAX_PATH is written
// under its "\\?\" form (learning-data-management-spec section 5).
TEST(BackupArchiveTest, AParentBeyondMaxPathIsWrittenUnderItsFinalPath) {
  TempDir dir;
  const fs::path root = L"\\\\?\\" + fs::absolute(dir.path()).native();
  const fs::path top = root / std::wstring(40, L'd');
  fs::path deep = top;
  while (deep.native().size() < MAX_PATH + 40) deep /= std::wstring(40, L'd');
  std::error_code ec;
  fs::create_directories(deep, ec);
  ASSERT_FALSE(ec) << ec.message();
  const auto junction = dir.path() / "short";
  fs::create_directory(junction);
  const DWORD junction_error = SetJunction(junction, deep.native().substr(4));
  if (junction_error != ERROR_SUCCESS) {
    fs::remove_all(top, ec);
    GTEST_SKIP() << "could not make a junction here: error " << junction_error;
  }

  BackupError error = BackupError::Io;
  uint64_t size = 0;
  EXPECT_TRUE(WriteBackupArchive(junction / "backup.zip", SampleItems(), true, UserKey(),
                                 SampleMeta(), nullptr, &size, &error))
      << BackupErrorCode(error);
  EXPECT_EQ(fs::file_size(deep / "backup.zip", ec), size);
  EXPECT_EQ(CountEntries(deep), 1u);
  const auto items = ReadBackupArchive(junction / "backup.zip", UserKey(), nullptr, &error);
  EXPECT_TRUE(items.has_value()) << BackupErrorCode(error);
  EXPECT_EQ(WriteError(junction / "backup.zip", SampleItems()), BackupError::DestinationExists);
  fs::remove(junction);  // The junction, not its target.
  fs::remove_all(top, ec);
}
#else
// A FIFO is refused without blocking on the open.
TEST(BackupArchiveTest, ReadRefusesAFifoWithoutBlocking) {
  TempDir dir;
  const auto fifo = dir.path() / "pipe.zip";
  if (mkfifo(fifo.c_str(), 0600) != 0) GTEST_SKIP() << "mkfifo is not available";
  EXPECT_EQ(ReadError(fifo), BackupError::InvalidPath);
  std::string out;
  EXPECT_EQ(ReadUserDataSourceFile(fifo, 1024, out), BackupError::InvalidPath);
}
#endif

TEST(BackupArchiveTest, ReadRejectsNonZipAndCorruptedZip) {
  TempDir dir;
  const auto garbage = dir.path() / "garbage.zip";
  WriteBytes(garbage, "this is not a zip archive");
  EXPECT_EQ(ReadError(garbage), BackupError::NotArchive);

  // A flipped byte inside stored data is caught by the ZIP CRC first. The
  // manifest.json data starts after the 30-byte local header and its name.
  const auto path = WriteSample(dir);
  std::string bytes = ReadBytes(path);
  const size_t manifest_data = 30 + std::string("manifest.json").size();
  bytes[manifest_data + 2] = static_cast<char>(bytes[manifest_data + 2] ^ 0x01);
  const auto corrupted = dir.path() / "corrupted.zip";
  WriteBytes(corrupted, bytes);
  EXPECT_EQ(ReadError(corrupted), BackupError::NotArchive);
}

TEST(BackupArchiveTest, ReadRejectsArchiveWithoutManifest) {
  TempDir dir;
  const auto path = Repack(dir, WriteSample(dir),
                           [](std::vector<ZipEntry>& entries) { entries.erase(entries.begin()); });
  EXPECT_EQ(ReadError(path), BackupError::BadManifest);
}

TEST(BackupArchiveTest, ReadRejectsUnparsableManifest) {
  TempDir dir;
  const auto path = Repack(dir, WriteSample(dir), [](std::vector<ZipEntry>& entries) {
    FindEntry(entries, "manifest.json")->data = "{";
  });
  EXPECT_EQ(ReadError(path), BackupError::BadManifest);
}

TEST(BackupArchiveTest, ReadRejectsUnknownManifestVersion) {
  TempDir dir;
  const auto path = Repack(dir, WriteSample(dir), [](std::vector<ZipEntry>& entries) {
    MutateManifest(entries, [](json::Object& root) {
      root["version"] = json::Value(2);
      root.erase("items");  // a future schema need not match this one
    });
  });
  EXPECT_EQ(ReadError(path), BackupError::UnsupportedVersion);
}

TEST(BackupArchiveTest, ReadRejectsInconsistentEncryptionMethod) {
  TempDir dir;
  const auto path = Repack(dir, WriteSample(dir), [](std::vector<ZipEntry>& entries) {
    MutateManifest(entries,
                   [](json::Object& root) { root["encryption_method"] = json::Value("none"); });
  });
  EXPECT_EQ(ReadError(path), BackupError::BadManifest);
}

TEST(BackupArchiveTest, ReadRejectsMalformedManifestItem) {
  TempDir dir;
  const auto path = Repack(dir, WriteSample(dir), [](std::vector<ZipEntry>& entries) {
    MutateManifest(entries, [](json::Object& root) {
      json::Array items = root["items"].AsArray();
      json::Object first = items[0].AsObject();
      first["file"] = json::Value("../learning.tsv.enc");
      items[0] = json::Value(first);
      root["items"] = json::Value(items);
    });
  });
  EXPECT_EQ(ReadError(path), BackupError::BadManifest);
}

TEST(BackupArchiveTest, ReadRejectsListedItemMissingFromArchive) {
  TempDir dir;
  const auto path =
      Repack(dir, WriteSample(dir), [](std::vector<ZipEntry>& entries) { entries.pop_back(); });
  EXPECT_EQ(ReadError(path), BackupError::MissingItem);
}

TEST(BackupArchiveTest, ReadRejectsStoredBytesThatDoNotMatchManifestChecksum) {
  TempDir dir;
  const auto path = Repack(dir, WriteSample(dir), [](std::vector<ZipEntry>& entries) {
    auto* item = FindEntry(entries, "learning.tsv.enc");
    ASSERT_NE(item, nullptr);
    item->data.back() = static_cast<char>(item->data.back() ^ 0x01);
  });
  EXPECT_EQ(ReadError(path), BackupError::ChecksumMismatch);
}

TEST(BackupArchiveTest, ReadIgnoresEntriesNotListedInManifest) {
  TempDir dir;
  const auto path = Repack(dir, WriteSample(dir), [](std::vector<ZipEntry>& entries) {
    entries.push_back({"settings.redacted.json", "{}"});
  });
  const auto items = ReadBackupArchive(path, UserKey(), nullptr, nullptr);
  ASSERT_TRUE(items.has_value());
  EXPECT_EQ(items->size(), SampleItems().size());
}

TEST(BackupArchiveTest, ErrorCodesAreDistinctSnakeCase) {
  EXPECT_EQ(BackupErrorCode(BackupError::InvalidPath), "invalid_path");
  EXPECT_EQ(BackupErrorCode(BackupError::DestinationExists), "destination_exists");
  EXPECT_EQ(BackupErrorCode(BackupError::ChecksumMismatch), "checksum_mismatch");
  EXPECT_EQ(BackupErrorCode(BackupError::DecryptFailed), "decrypt_failed");
  EXPECT_EQ(BackupErrorCode(BackupError::UnsupportedVersion), "unsupported_version");
  EXPECT_EQ(BackupErrorCode(BackupError::AccessDenied), "access_denied");
}
