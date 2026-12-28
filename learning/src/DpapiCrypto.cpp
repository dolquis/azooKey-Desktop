#include "azookey/learning/DpapiCrypto.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "azookey/learning/AtomicFile.h"
#include "azookey/learning/FileLock.h"
#include "azookey/learning/Sha256.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <dpapi.h>
#endif

namespace azookey::learning {
namespace {

class UserDpapiCrypto final : public ByteCrypto {
 public:
  bool IsAvailable() const override {
#ifdef _WIN32
    return true;
#else
    return false;
#endif
  }

  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
#ifdef _WIN32
    if (plain.size() > (std::numeric_limits<DWORD>::max)()) return false;
    // CryptProtectData rejects a null pbData even when cbData is 0, and an
    // empty vector has no buffer to point at.
    BYTE empty_input = 0;
    DATA_BLOB input{static_cast<DWORD>(plain.size()),
                    plain.empty() ? &empty_input : const_cast<BYTE*>(plain.data())};
    DATA_BLOB output{};
    if (!::CryptProtectData(&input, L"azooKey-learning", nullptr, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &output))
      return detail::ReportPersistenceFailure(
          "dpapi-encrypt", {static_cast<int>(::GetLastError()), std::system_category()});
    cipher.assign(output.pbData, output.pbData + output.cbData);
    ::LocalFree(output.pbData);
    return true;
#else
    (void)plain;
    (void)cipher;
    return false;
#endif
  }

  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
#ifdef _WIN32
    if (cipher.empty() || cipher.size() > (std::numeric_limits<DWORD>::max)()) return false;
    DATA_BLOB input{static_cast<DWORD>(cipher.size()), const_cast<BYTE*>(cipher.data())};
    DATA_BLOB output{};
    if (!::CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                              &output))
      return detail::ReportPersistenceFailure(
          "dpapi-decrypt", {static_cast<int>(::GetLastError()), std::system_category()});
    if (output.cbData)
      plain.assign(output.pbData, output.pbData + output.cbData);
    else
      plain.clear();
    if (output.cbData) ::SecureZeroMemory(output.pbData, output.cbData);
    ::LocalFree(output.pbData);
    return true;
#else
    (void)cipher;
    (void)plain;
    return false;
#endif
  }
};

#ifdef _WIN32
// Runs a read that returns a Win32 error, once or within the caller's
// allowance, and charges the allowance for the time it waited.
template <class Operation>
DWORD RunRead(Operation operation, TransientReadRetry* retry) {
  if (!retry) return operation();
  bool waited = false;
  const auto start = retry->now();
  const DWORD error =
      detail::RetryTransientFileOperation(operation, retry->remaining, true, retry->now,
                                          [&](std::chrono::steady_clock::duration duration) {
                                            waited = true;
                                            retry->sleep(duration);
                                          });
  if (waited) {
    const auto spent = std::chrono::ceil<std::chrono::milliseconds>(retry->now() - start);
    retry->remaining -= (std::min)(spent, retry->remaining);
  }
  return error;
}

// Shares the file as std::ifstream does. Unlike a stream, a read that fails
// after the open is an error and not the end of the file.
DWORD ReadBytesOnce(const std::filesystem::path& path, std::string& bytes, const char*& stage) {
  bytes.clear();
  stage = "read-open";
  const HANDLE handle =
      ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return ::GetLastError();
  const std::unique_ptr<void, decltype(&::CloseHandle)> file(handle, &::CloseHandle);
  stage = "read";
  char buffer[16 * 1024];
  DWORD read = 0;
  DWORD error = ERROR_SUCCESS;
  do {
    if (!::ReadFile(handle, buffer, sizeof(buffer), &read, nullptr)) {
      error = ::GetLastError();
      break;
    }
    bytes.append(buffer, read);
  } while (read > 0);
  ::SecureZeroMemory(buffer, sizeof(buffer));
  return error;
}
#endif

bool ReadBytes(const std::filesystem::path& path, std::string& bytes,
               TransientReadRetry* retry = nullptr) {
#ifdef _WIN32
  const char* stage = nullptr;
  const DWORD error = RunRead([&] { return ReadBytesOnce(path, bytes, stage); }, retry);
  return error == ERROR_SUCCESS ||
         detail::ReportPersistenceFailure(stage, {static_cast<int>(error), std::system_category()});
#else
  (void)retry;
  errno = 0;
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return detail::ReportPersistenceFailure("read-open", {errno, std::generic_category()});
  errno = 0;
  bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  return !input.bad() || detail::ReportPersistenceFailure("read", {errno, std::generic_category()});
#endif
}

bool Exists(const std::filesystem::path& path, bool& exists, TransientReadRetry* retry = nullptr) {
  std::error_code ec;
#ifdef _WIN32
  std::error_code refused;
  RunRead(
      [&] {
        exists = std::filesystem::exists(path, ec);
        if (ec) refused = ec;
        return static_cast<DWORD>(ec.value());
      },
      retry);
  // A file that was refused was there. If it is gone now, its data may be lost
  // for good, but it is not a store that was never written.
  if (!ec && !exists) ec = refused;
#else
  (void)retry;
  exists = std::filesystem::exists(path, ec);
#endif
  return !ec || detail::ReportPersistenceFailure("stat", ec);
}

bool RemoveMigrationFile(const std::filesystem::path& path) {
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory) return true;
  if (ec) return detail::ReportPersistenceFailure("stat", ec);
  if (!std::filesystem::exists(status)) return true;
  if (!std::filesystem::is_regular_file(status)) {
    return detail::ReportPersistenceFailure("migration-leftover-type");
  }
  std::filesystem::remove(path, ec);
  return !ec || detail::ReportPersistenceFailure("migration-leftover-remove", ec);
}

// Hold the source open against writers and renames through the final delete.
// The .enc mutex only coordinates new versions; an older process can still
// write the plaintext path without taking it.
class MigrationSource {
 public:
  explicit MigrationSource(const std::filesystem::path& path) : path_(path) {
#ifdef _WIN32
    handle_ = ::CreateFileW(path.wstring().c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
#endif
  }
  MigrationSource(const MigrationSource&) = delete;
  MigrationSource& operator=(const MigrationSource&) = delete;
  ~MigrationSource() {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) ::CloseHandle(handle_);
#endif
  }

  bool Read(std::string& bytes) const {
#ifdef _WIN32
    if (handle_ == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(handle_, &size) || size.QuadPart < 0 ||
        static_cast<unsigned long long>(size.QuadPart) > (std::numeric_limits<size_t>::max)())
      return false;
    LARGE_INTEGER start{};
    if (!::SetFilePointerEx(handle_, start, nullptr, FILE_BEGIN)) return false;
    bytes.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < bytes.size()) {
      const DWORD chunk = static_cast<DWORD>((std::min)(
          bytes.size() - offset, static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
      DWORD read = 0;
      if (!::ReadFile(handle_, bytes.data() + offset, chunk, &read, nullptr) || read == 0)
        return false;
      offset += read;
    }
    return true;
#else
    return ReadBytes(path_, bytes);
#endif
  }

  bool Remove() const {
#ifdef _WIN32
    if (handle_ == INVALID_HANDLE_VALUE) return false;
    FILE_DISPOSITION_INFO disposition{TRUE};
    return ::SetFileInformationByHandle(handle_, FileDispositionInfo, &disposition,
                                        sizeof(disposition)) != 0;
#else
    std::error_code ec;
    return std::filesystem::remove(path_, ec) && !ec;
#endif
  }

 private:
  std::filesystem::path path_;
#ifdef _WIN32
  HANDLE handle_{INVALID_HANDLE_VALUE};
#endif
};

// `written`, when given, gets the SHA-256 of the ciphertext once it is in place.
bool EncryptAndWrite(const std::filesystem::path& encrypted_path, std::string_view text,
                     const ByteCrypto& crypto,
                     std::chrono::milliseconds retry_budget = kTransientFileRetryBudget,
                     std::optional<std::array<uint8_t, 32>>* written = nullptr,
                     SaveStageTimings* timings = nullptr) {
  BeginStage(timings, SaveStage::Encrypt);
  std::vector<uint8_t> plain(text.begin(), text.end());
  std::vector<uint8_t> cipher;
  const bool encrypted = crypto.Encrypt(plain, cipher);
  SecureErase(plain);
  if (!encrypted || cipher.empty()) return detail::ReportPersistenceFailure("encrypt");
  const std::string bytes(reinterpret_cast<const char*>(cipher.data()), cipher.size());
  if (WriteTextFileAtomically(
          encrypted_path, bytes, retry_budget, [] { return true; }, timings) !=
      AtomicWriteResult::Written)
    return false;
  if (written) *written = Sha256(bytes);
  return true;
}

// Lock failures are persistence errors here, unlike callers that probe a lock.
std::optional<ScopedFileLock> LockProtectedFile(const std::filesystem::path& encrypted_path,
                                                SaveStageTimings* timings = nullptr) {
  BeginStage(timings, SaveStage::LockWait);
  FileLockFailure failure;
  auto lock = AcquireExclusiveFileLockForPath(encrypted_path, failure);
  if (!lock) detail::ReportPersistenceFailure(failure.stage, failure.error);
  return lock;
}

bool DecryptFile(const std::filesystem::path& encrypted_path, const ByteCrypto& crypto,
                 std::string& text, TransientReadRetry* retry = nullptr) {
  std::string bytes;
  if (!ReadBytes(encrypted_path, bytes, retry)) return false;
  const std::vector<uint8_t> cipher(bytes.begin(), bytes.end());
  std::vector<uint8_t> plain;
  if (!crypto.Decrypt(cipher, plain)) {
    SecureErase(plain);
    return detail::ReportPersistenceFailure("decrypt");
  }
  text.assign(plain.begin(), plain.end());
  SecureErase(plain);
  return true;
}

constexpr std::string_view kSecretPrefix = "dpapi:";
constexpr std::string_view kBase64Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string EncodeBase64(const std::vector<uint8_t>& bytes) {
  std::string encoded;
  encoded.reserve(((bytes.size() + 2) / 3) * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const uint32_t block = (static_cast<uint32_t>(bytes[i]) << 16) |
                           (i + 1 < bytes.size() ? static_cast<uint32_t>(bytes[i + 1]) << 8 : 0) |
                           (i + 2 < bytes.size() ? static_cast<uint32_t>(bytes[i + 2]) : 0);
    encoded.push_back(kBase64Alphabet[(block >> 18) & 63]);
    encoded.push_back(kBase64Alphabet[(block >> 12) & 63]);
    encoded.push_back(i + 1 < bytes.size() ? kBase64Alphabet[(block >> 6) & 63] : '=');
    encoded.push_back(i + 2 < bytes.size() ? kBase64Alphabet[block & 63] : '=');
  }
  return encoded;
}

int Base64Digit(char ch) {
  const auto index = kBase64Alphabet.find(ch);
  return index == std::string_view::npos ? -1 : static_cast<int>(index);
}

bool DecodeBase64(std::string_view encoded, std::vector<uint8_t>& bytes) {
  bytes.clear();
  if (encoded.empty() || encoded.size() % 4 != 0) return false;
  for (size_t i = 0; i < encoded.size(); i += 4) {
    const int a = Base64Digit(encoded[i]);
    const int b = Base64Digit(encoded[i + 1]);
    const bool pad2 = encoded[i + 2] == '=';
    const bool pad3 = encoded[i + 3] == '=';
    const int c = pad2 ? 0 : Base64Digit(encoded[i + 2]);
    const int d = pad3 ? 0 : Base64Digit(encoded[i + 3]);
    if (a < 0 || b < 0 || c < 0 || d < 0 || (pad2 && !pad3) ||
        ((pad2 || pad3) && i + 4 != encoded.size()) || (pad2 && (b & 15) != 0) ||
        (pad3 && !pad2 && (c & 3) != 0))
      return false;
    const uint32_t block = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                           (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
    bytes.push_back(static_cast<uint8_t>(block >> 16));
    if (!pad2) bytes.push_back(static_cast<uint8_t>(block >> 8));
    if (!pad3) bytes.push_back(static_cast<uint8_t>(block));
  }
  return true;
}

}  // namespace

void SecureErase(std::vector<uint8_t>& bytes) noexcept {
  volatile uint8_t* data = bytes.data();
  for (size_t i = 0; i < bytes.size(); ++i) data[i] = 0;
  bytes.clear();
}

void SecureErase(std::string& text) noexcept {
  volatile char* data = text.data();
  for (size_t i = 0; i < text.size(); ++i) data[i] = 0;
  text.clear();
}

const ByteCrypto& DpapiCrypto() {
  static const UserDpapiCrypto crypto;
  return crypto;
}

std::filesystem::path EncryptedPathFor(const std::filesystem::path& plain_path) {
  auto path = plain_path;
  path += ".enc";
  return path;
}

bool RemovePlaintextMigrationLeftovers(const std::filesystem::path& plain_path) {
  if (plain_path.filename().empty()) return false;
  bool encrypted = false;
  if (!Exists(EncryptedPathFor(plain_path), encrypted)) return false;
  auto backup = plain_path;
  backup += ".bak";
  // Without ciphertext, a surviving plaintext can be migrated again. With
  // ciphertext, a surviving plaintext still needs its matching backup to save.
  if (encrypted) return RemoveMigrationFile(plain_path) && RemoveMigrationFile(backup);
  return RemoveMigrationFile(backup) && RemoveMigrationFile(plain_path);
}

ProtectedFileSource ReadProtectedText(const std::filesystem::path& plain_path,
                                      const ByteCrypto& crypto, std::string& text,
                                      TransientReadRetry* retry) {
  SecureErase(text);
  bool encrypted_exists = false;
  if (!Exists(EncryptedPathFor(plain_path), encrypted_exists, retry))
    return ProtectedFileSource::Error;
  if (encrypted_exists) {
    return DecryptFile(EncryptedPathFor(plain_path), crypto, text, retry)
               ? ProtectedFileSource::Encrypted
               : ProtectedFileSource::Error;
  }
  bool plain_exists = false;
  if (!Exists(plain_path, plain_exists, retry)) return ProtectedFileSource::Error;
  if (!plain_exists) {
    auto backup = plain_path;
    backup += ".bak";
    bool backup_exists = false;
    if (!Exists(backup, backup_exists, retry)) return ProtectedFileSource::Error;
    return backup_exists ? ProtectedFileSource::Error : ProtectedFileSource::Missing;
  }
  if (!ReadBytes(plain_path, text, retry)) {
    SecureErase(text);
    return ProtectedFileSource::Error;
  }
  return ProtectedFileSource::Plaintext;
}

bool MigratePlaintextFile(const std::filesystem::path& plain_path, std::string_view text,
                          const ByteCrypto& crypto) {
  const auto encrypted_path = EncryptedPathFor(plain_path);
  auto lock = LockProtectedFile(encrypted_path);
  if (!lock) return false;
  bool encrypted_exists = false;
  if (!Exists(encrypted_path, encrypted_exists) || encrypted_exists) return false;
  std::string current;
  if (!ReadBytes(plain_path, current) || current != text) return false;

  auto backup = plain_path;
  backup += ".bak";
  bool backup_exists = false;
  if (!Exists(backup, backup_exists)) return false;
  if (backup_exists) {
    std::string previous;
    if (!ReadBytes(backup, previous) || previous != current) return false;
  } else {
    std::error_code ec;
    if (!std::filesystem::copy_file(plain_path, backup, std::filesystem::copy_options::none, ec) ||
        ec || !FlushFileToDisk(backup))
      return false;
    std::string copied;
    if (!ReadBytes(backup, copied) || copied != current) return false;
  }
  MigrationSource source(plain_path);
  if (!source.Read(current) || current != text) return false;
  if (!EncryptAndWrite(encrypted_path, text, crypto)) return false;
  if (!source.Read(current) || current != text) return false;
  return source.Remove();
}

namespace {
// The checks a write must pass, run under the caller's lock. Finishes an
// interrupted migration by removing plaintext that matches its .bak.
// Ciphertext whose SHA-256 is `own_ciphertext` needs no decryption.
bool PrepareProtectedWrite(
    const std::filesystem::path& plain_path, const std::filesystem::path& encrypted_path,
    const ByteCrypto& crypto,
    const std::optional<std::array<uint8_t, 32>>& own_ciphertext = std::nullopt) {
  bool plain_exists = false;
  bool encrypted_exists = false;
  auto backup = plain_path;
  backup += ".bak";
  bool backup_exists = false;
  if (!Exists(plain_path, plain_exists) || !Exists(encrypted_path, encrypted_exists) ||
      !Exists(backup, backup_exists))
    return false;
  if (backup_exists && !encrypted_exists) return detail::ReportPersistenceFailure("orphan-backup");
  if (encrypted_exists) {
    std::string previous;
    const bool own = own_ciphertext && ReadBytes(encrypted_path, previous) &&
                     Sha256(previous) == *own_ciphertext;
    const bool can_overwrite = own || DecryptFile(encrypted_path, crypto, previous);
    SecureErase(previous);
    if (!can_overwrite) return false;
  }
  if (plain_exists) {
    if (!encrypted_exists || !backup_exists)
      return detail::ReportPersistenceFailure("unmigrated-plaintext");
    std::string backed_up;
    MigrationSource source(plain_path);
    std::string current;
    const bool matches_backup = ReadBytes(backup, backed_up) && source.Read(current) &&
                                current == backed_up && source.Remove();
    SecureErase(current);
    SecureErase(backed_up);
    if (!matches_backup) return detail::ReportPersistenceFailure("migration-source");
  }
  return true;
}
}  // namespace

bool WriteProtectedText(const std::filesystem::path& plain_path, std::string_view text,
                        const ByteCrypto& crypto, std::chrono::milliseconds retry_budget,
                        SaveStageTimings* timings) {
  const auto encrypted_path = EncryptedPathFor(plain_path);
  auto lock = LockProtectedFile(encrypted_path, timings);
  if (!lock) return false;
  BeginStage(timings, SaveStage::Verify);
  if (!PrepareProtectedWrite(plain_path, encrypted_path, crypto)) return false;
  return EncryptAndWrite(encrypted_path, text, crypto, retry_budget, nullptr, timings);
}

bool RewriteProtectedText(const std::filesystem::path& plain_path, std::string_view text,
                          const ByteCrypto& crypto, ProtectedWriteRecord& last) {
  const auto encrypted_path = EncryptedPathFor(plain_path);
  auto lock = LockProtectedFile(encrypted_path);
  if (!lock) return false;
  // Forgotten until the write succeeds, so that a failed one is followed by the full check.
  const auto own_ciphertext = std::exchange(last.ciphertext_sha256, std::nullopt);
  return PrepareProtectedWrite(plain_path, encrypted_path, crypto, own_ciphertext) &&
         EncryptAndWrite(encrypted_path, text, crypto, kTransientFileRetryBudget,
                         &last.ciphertext_sha256);
}

bool SettleProtectedFile(const std::filesystem::path& plain_path, const ByteCrypto& crypto,
                         SaveStageTimings* timings) {
  const auto encrypted_path = EncryptedPathFor(plain_path);
  auto lock = LockProtectedFile(encrypted_path, timings);
  if (!lock) return false;
  BeginStage(timings, SaveStage::Verify);
  return PrepareProtectedWrite(plain_path, encrypted_path, crypto);
}

SecretResult ProtectSecret(std::string_view plain, const ByteCrypto& crypto) {
  if (plain.empty()) return {SecretStatus::Ok, {}, false};
  if (!crypto.IsAvailable()) return {SecretStatus::CryptoUnavailable, {}, false};
  std::vector<uint8_t> input(plain.begin(), plain.end());
  std::vector<uint8_t> cipher;
  const bool encrypted = crypto.Encrypt(input, cipher);
  SecureErase(input);
  if (!encrypted || cipher.empty()) return {SecretStatus::CryptoFailure, {}, false};
  return {SecretStatus::Ok, std::string(kSecretPrefix) + EncodeBase64(cipher), true};
}

SecretResult UnprotectSecret(std::string_view stored, const ByteCrypto& crypto) {
  if (!stored.starts_with(kSecretPrefix)) return {SecretStatus::Ok, std::string(stored), false};
  stored.remove_prefix(kSecretPrefix.size());
  std::vector<uint8_t> cipher;
  if (!DecodeBase64(stored, cipher)) return {SecretStatus::InvalidEncoding, {}, true};
  if (!crypto.IsAvailable()) return {SecretStatus::CryptoUnavailable, {}, true};
  std::vector<uint8_t> plain;
  if (!crypto.Decrypt(cipher, plain)) {
    SecureErase(plain);
    return {SecretStatus::CryptoFailure, {}, true};
  }
  std::string value(plain.begin(), plain.end());
  SecureErase(plain);
  return {SecretStatus::Ok, std::move(value), true};
}

}  // namespace azookey::learning
