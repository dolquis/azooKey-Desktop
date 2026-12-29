#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "azookey/learning/DpapiCrypto.h"

namespace azookey::host {

// Learning-data backup container (learning-data-management-spec section 5):
// a STORE-only ZIP holding a plaintext manifest.json plus one entry per item.
struct BackupItem {
  std::string name;  // e.g. "learning"
  std::string file;  // ZIP entry name, e.g. "learning.tsv.enc"
  uint64_t count{};
  std::string plaintext;
};

struct BackupManifestItem {
  std::string name;
  std::string file;
  uint64_t count{};
  // Lowercase hex SHA-256 of the stored entry bytes (after encryption).
  std::string sha256;
};

struct BackupManifest {
  int version{1};
  std::string created_at;
  std::string app_version;
  std::string host_version;
  bool encrypted{true};
  std::string encryption_method;  // "dpapi-user-scope" when encrypted, else "none".
  std::vector<BackupManifestItem> items;
};

enum class BackupError {
  None,
  InvalidPath,
  DestinationExists,
  SourceMissing,
  Io,
  TooLarge,
  NotArchive,
  BadManifest,
  UnsupportedVersion,
  MissingItem,
  ChecksumMismatch,
  DecryptFailed,
  // Raised by the caller of ReadBackupArchive: a decrypted item does not
  // parse as its store's format.
  BadItem,
  // Raised by the caller: a selected store failed to load and refuses to
  // save, so exporting or importing it would report a false success.
  StoreUnavailable,
  // The export could not create its file in the destination directory because
  // Windows denied it (ERROR_ACCESS_DENIED).
  AccessDenied,
};

// snake_case identifier for IPC responses and logs ("invalid_path", ...).
std::string_view BackupErrorCode(BackupError error);

// The string rules of a path the settings app names for an import or export
// (learning-data-management-spec section 5), without the extension: absolute,
// no "." or ".." component, no UNC or device namespace, and no component with
// a ':' or a reserved device name. Where the path leads is checked when the
// file is opened (ReadUserDataSourceFile).
bool IsAcceptableUserDataSourcePath(const std::filesystem::path& path);

// Reads a file the settings app names for an import
// (learning-data-management-spec section 5; user-dictionary-pos-spec section
// 6.8 uses it): IsAcceptableUserDataSourcePath, then the file is read from
// the handle its checks were made on. A link as the last component (a
// symbolic link, a junction, a WSL symbolic link) is refused, not followed.
// On Windows the file it leads to must be on a local drive: a mapped network
// drive, or a directory link or junction leading to a network share, is
// refused. Errors: InvalidPath (path rules, a link, not a regular file, not
// on a local drive, or a network location whose name or share is not found or
// whose connection was lost), SourceMissing, TooLarge
// (over max_bytes, refused before reading), Io (cannot be opened or read, or
// changed while read). On failure `out` is erased; the caller erases it with
// SecureErase after use.
BackupError ReadUserDataSourceFile(const std::filesystem::path& path, size_t max_bytes,
                                   std::string& out);

#ifdef _WIN32
// Whether a GetFinalPathNameByHandleW(VOLUME_NAME_DOS) result names a local
// drive ("\\?\X:\..."), not a network share ("\\?\UNC\...") or a volume
// without a drive letter.
bool IsLocalDriveFinalPath(std::wstring_view final_path);

namespace detail {
// Exposed for tests; not an IPC API.
// The error a Win32 error from opening a named file or directory reports.
BackupError SourceOpenFailure(unsigned long win32_error);
// The "X:\..." path a local final path names without "\\?\", or nullopt when
// dropping "\\?\" would change what it names. The export refuses a parent
// directory whose final path gives nullopt.
std::optional<std::filesystem::path> DrivePathOfFinalPath(std::wstring_view final_path);
// A final path of a directory ("\\?\X:\a", or "\\?\X:\" for the root of a
// drive) joined with a name in it, in the form GetFinalPathNameByHandleW gives.
std::wstring JoinFinalPath(std::wstring_view directory, std::wstring_view name);

// Hooks into ReadUserDataSourceFileWithHooks for tests.
struct ImportHooks {
  // When set and nonzero, asking for the reparse tag of the file fails with
  // this Win32 error, as it does on FAT32 and exFAT.
  std::function<unsigned long()> attribute_tag_error;
  // After the file is looked at, before it is opened again to be read.
  std::function<void()> before_read_open;
};
// ReadUserDataSourceFile with hooks.
BackupError ReadUserDataSourceFileWithHooks(const std::filesystem::path& path, size_t max_bytes,
                                            std::string& out, const ImportHooks& hooks);

// Hooks into WriteBackupArchiveWithHooks for tests.
struct ExportHooks {
  // After the destination is checked, before the temporary file is created.
  std::function<void()> before_temporary_file;
  // After the final path of the temporary file is checked, before it is
  // written.
  std::function<void()> after_temporary_file_check;
  // When set and nonzero, the temporary file is not created and its creation
  // fails with this Win32 error instead.
  std::function<unsigned long()> temporary_file_error;
};
// WriteBackupArchive with hooks.
bool WriteBackupArchiveWithHooks(const std::filesystem::path& destination,
                                 const std::vector<BackupItem>& items, bool encrypt,
                                 const learning::ByteCrypto& crypto, const BackupManifest& meta,
                                 BackupManifest* written, uint64_t* file_size, BackupError* error,
                                 const ExportHooks& hooks);
}  // namespace detail
#endif

// destination must be an absolute, lexically normal path ending in ".zip"
// whose parent directory exists and which does not exist yet. On Windows the
// archive is written under the final path of the parent directory, which must
// be on a local drive (as for ReadUserDataSourceFile). Item names and
// files must match [a-z0-9_.]+, be unique, and file must not be
// "manifest.json". With encrypt, every plaintext is encrypted with crypto.
// Only created_at, app_version and host_version are taken from meta.
// Failures: InvalidPath, DestinationExists, TooLarge, AccessDenied (on
// Windows, the file could not be created in the parent directory with
// ERROR_ACCESS_DENIED), Io (any other failure to write, including an
// encryption failure). Outputs are written only on success; error always.
bool WriteBackupArchive(const std::filesystem::path& destination,
                        const std::vector<BackupItem>& items, bool encrypt,
                        const learning::ByteCrypto& crypto, const BackupManifest& meta,
                        BackupManifest* written, uint64_t* file_size, BackupError* error);

// Checks run in this order, reporting the first failure:
// InvalidPath (".zip" and the rules of ReadUserDataSourceFile) /
// SourceMissing / Io, TooLarge (file over 64 MiB, or ZIP limits), NotArchive (any other ZIP
// defect), BadManifest (manifest.json absent, unparsable, or without an
// integer version), UnsupportedVersion, BadManifest (any other field),
// MissingItem, ChecksumMismatch (all items are verified before any is
// decrypted), DecryptFailed.
// ZIP entries not listed in the manifest are ignored. Items are returned in
// manifest order with plaintext filled in.
std::optional<std::vector<BackupItem>> ReadBackupArchive(const std::filesystem::path& source,
                                                         const learning::ByteCrypto& crypto,
                                                         BackupManifest* manifest,
                                                         BackupError* error);

}  // namespace azookey::host
