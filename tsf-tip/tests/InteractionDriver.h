#pragma once

// The operation test of docs/conversion-quality-benchmark-spec.md section 16.5:
// a real TextService on an in-memory document, connected over a named pipe to
// an in-process Host engine, types the sentences by InteractionPolicy.h.
//
// Everything the Host and the TIP would keep in the user's profile is kept in a
// temporary directory; the learning stores are emptied after every sentence.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "InteractionPolicy.h"
#include "azookey/ipc/Json.h"
#include "azookey/ipc/Messages.h"
#include "azookey/ipc/Payloads.h"

namespace azookey::tsf::test {

// The product's deadline of a window query. Answers over it are counted, not cut.
inline constexpr double kProductWindowDeadlineMs = 750.0;

// The deadlines the run gives the TIP, in milliseconds; 0 waits for every
// answer, so without a model a slow machine does not change which candidates a
// sentence sees. The engine's own budget for a model conversion stays, and
// InteractionQuery::model_deadline counts it. The report records the deadlines.
struct InteractionDeadlines {
  uint32_t window_ms{0};
  uint32_t per_key_ms{0};
};

struct InteractionHostOptions {
  // A TSV for core::SimpleConverter, for the smoke; empty in a real run.
  std::filesystem::path converter_tsv;
  // The bundled *.azdic layers; empty leaves them out.
  std::filesystem::path dictionary_directory;
  // A GGUF loaded on the CPU backend; empty converts without a model.
  std::filesystem::path model;
  // Tests only: changes the Host's answer to a candidate window query, or drops
  // it with nullopt. Called on the pipe's thread.
  std::function<void(const ipc::QueryCandidatesRequest&, std::optional<ipc::Envelope>&)>
      change_window_answer;
};

// One candidate window query, as the Host received and answered it.
struct InteractionQuery {
  std::string reading;
  std::string remaining_reading;
  std::string left_context;
  bool mixed_english{false};
  bool learning_allowed{false};
  uint32_t max_candidates{0};
  // False when the Host sent no answer (a cancelled query).
  bool answered{false};
  std::string error;
  size_t candidates{0};
  double elapsed_ms{0.0};
  // The last model conversion of the query was cut at the engine's budget, or
  // failed. The Host still answers ok, with the beam so far or its fallback.
  bool model_deadline{false};
  bool model_error{false};
};

// The Host engine with its stores in a temporary directory, and the pipe
// server in front of it. Throws std::runtime_error when it cannot be built.
class InteractionHost {
 public:
  explicit InteractionHost(const InteractionHostOptions& options);
  ~InteractionHost();
  InteractionHost(const InteractionHost&) = delete;
  InteractionHost& operator=(const InteractionHost&) = delete;

  void Start();
  // No request is handled after it returns.
  void Stop();
  const std::string& pipe_name() const;

  std::vector<InteractionQuery> queries() const;
  void ClearQueries();

  // The rows in the learning, user dictionary, typo and auto word stores.
  size_t LearnedEntries();
  // Empties those stores; false when one could not be emptied. Call it stopped.
  bool ResetLearning();

  // The settings the run differs in from the defaults, and the engine's part of
  // the compatibility keys of section 14.1.
  ipc::json::Object SettingsOverrides() const;
  ipc::json::Object EngineKeys() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct InteractionResult {
  InteractionCase item;
  // Set when the sentence could not be measured; the rest is then partial.
  std::string failure_kind;
  std::string failure_detail;
  InteractionOutcome outcome;
  // From just before the first key to the return of the key that commits last.
  double sentence_ms{0.0};
  // For each key of step 1, until the TIP wrote the preedit; and the keys that
  // wrote nothing.
  std::vector<double> preedit_ms;
  size_t keys_without_write{0};
  InteractionTextLoss loss;
  size_t late_answers{0};
  size_t model_deadline_answers{0};
  size_t model_error_answers{0};
  std::vector<InteractionQuery> queries;

  bool failed() const { return !failure_kind.empty(); }
};

struct InteractionRunOptions {
  InteractionDeadlines deadlines;
  // How long a lost answer or connection may take to become a failure.
  std::chrono::milliseconds wait_limit{std::chrono::seconds(120)};
  // Tests only: runs after the conversion, with the TIP still connected.
  std::function<void()> before_disconnect;
};

// The converted run and the unconverted one (missing and duplicated text) of a
// sentence, each from empty learning stores, which it leaves empty.
InteractionResult RunInteractionCase(InteractionHost& host, const InteractionCase& item,
                                     const InteractionRunOptions& options = {});

// Reads the operation data; throws std::runtime_error naming the bad line.
std::vector<InteractionCase> LoadInteractionCases(const std::filesystem::path& path);

// The subgroups of section 16.3.
std::vector<std::string> InteractionSubgroups(const std::string& surface,
                                              const std::string& reading);

// The value scripts and bench/ call a percentile: the lower of the two ranks.
double InteractionPercentile(std::vector<double> values, double fraction);

// The whole report: `config` as given, the run's deadlines, one row per
// sentence, the groups, the failures, and whether the key state guard reported
// a failure during the run.
ipc::json::Object BuildInteractionReport(const std::vector<InteractionResult>& results,
                                         const InteractionDeadlines& deadlines,
                                         ipc::json::Object config, bool key_state_guard_failed);

}  // namespace azookey::tsf::test
