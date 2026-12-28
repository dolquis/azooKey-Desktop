#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "azookey/learning/PersistenceRetry.h"
#include "azookey/learning/SaveStageTimings.h"

namespace azookey::learning {

// Byte-oriented boundary so persistence failures can be tested without a
// second Windows account. Production uses user-scoped Windows DPAPI.
class ByteCrypto {
 public:
  virtual ~ByteCrypto() = default;
  virtual bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const = 0;
  virtual bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const = 0;
  virtual bool IsAvailable() const { return true; }
};

const ByteCrypto& DpapiCrypto();
void SecureErase(std::vector<uint8_t>& bytes) noexcept;
void SecureErase(std::string& text) noexcept;

std::filesystem::path EncryptedPathFor(const std::filesystem::path& plain_path);

enum class ProtectedFileSource { Missing, Encrypted, Plaintext, Error };

// Encrypted data always takes precedence when both paths exist. Error never
// falls back to plaintext: doing so could replace another user's ciphertext.
// With `retry`, a read refused by a sharing violation, a lock violation or an
// access denial is tried again within its allowance. Undecipherable data is not,
// and a file that was refused and then disappeared is an Error, never Missing.
ProtectedFileSource ReadProtectedText(const std::filesystem::path& plain_path,
                                      const ByteCrypto& crypto, std::string& text,
                                      TransientReadRetry* retry = nullptr);

// Call only after the caller has accepted the plaintext format. Keeps the
// original bytes in .bak, and removes plaintext only after the encrypted
// atomic write succeeds. A stale or different .bak is never overwritten.
bool MigratePlaintextFile(const std::filesystem::path& plain_path, std::string_view text,
                          const ByteCrypto& crypto);

// Full reset only. The caller serializes this with writes to the store.
// Removes the exact plaintext and .bak paths in the M34 deletion order.
bool RemovePlaintextMigrationLeftovers(const std::filesystem::path& plain_path);

// Refuses to overwrite undecipherable ciphertext or unmigrated plaintext.
// retry_budget bounds the transient-conflict retries of the final atomic write.
// `timings`, when given, is charged from the lock wait to the replacement.
bool WriteProtectedText(const std::filesystem::path& plain_path, std::string_view text,
                        const ByteCrypto& crypto,
                        std::chrono::milliseconds retry_budget = kTransientFileRetryBudget,
                        SaveStageTimings* timings = nullptr);

// What RewriteProtectedText last wrote to one path: the SHA-256 of the
// ciphertext, or nothing when the last call failed under the file lock. A call
// that could not take the lock leaves the record as it was.
struct ProtectedWriteRecord {
  std::optional<std::array<uint8_t, 32>> ciphertext_sha256;
};

// WriteProtectedText for a store that rewrites its file often. Ciphertext that
// `last` still describes was encrypted by this process from the store's earlier
// content, so it is overwritten without being decrypted first. Any other
// ciphertext is checked as in WriteProtectedText. `last` belongs to plain_path
// and crypto, and is used only under the file lock.
bool RewriteProtectedText(const std::filesystem::path& plain_path, std::string_view text,
                          const ByteCrypto& crypto, ProtectedWriteRecord& last);

// Runs WriteProtectedText's checks on plain_path without writing it: fails on
// an orphan .bak, undecipherable ciphertext or unmigrated plaintext, and
// finishes an interrupted migration. For a store moving to a new file, so
// that the old file is never shadowed while it still needs attention.
bool SettleProtectedFile(const std::filesystem::path& plain_path, const ByteCrypto& crypto,
                         SaveStageTimings* timings = nullptr);

enum class SecretStatus { Ok, InvalidEncoding, CryptoUnavailable, CryptoFailure };

struct SecretResult {
  SecretStatus status{SecretStatus::CryptoFailure};
  std::string value;
  bool encrypted{false};
  SecretResult(SecretStatus result_status, std::string result_value, bool is_encrypted)
      : status(result_status), value(std::move(result_value)), encrypted(is_encrypted) {}
  SecretResult(const SecretResult&) = delete;
  SecretResult& operator=(const SecretResult&) = delete;
  SecretResult(SecretResult&& other) noexcept
      : status(other.status), value(std::move(other.value)), encrypted(other.encrypted) {
    SecureErase(other.value);
  }
  SecretResult& operator=(SecretResult&& other) noexcept {
    if (this != &other) {
      SecureErase(value);
      status = other.status;
      value = std::move(other.value);
      encrypted = other.encrypted;
      SecureErase(other.value);
    }
    return *this;
  }
  ~SecretResult() { SecureErase(value); }
  explicit operator bool() const { return status == SecretStatus::Ok; }
};

// A missing prefix denotes the legacy plaintext setting. Empty values remain
// empty. The caller must never persist or use the value when status is not Ok.
SecretResult ProtectSecret(std::string_view plain, const ByteCrypto& crypto = DpapiCrypto());
SecretResult UnprotectSecret(std::string_view stored, const ByteCrypto& crypto = DpapiCrypto());

}  // namespace azookey::learning
