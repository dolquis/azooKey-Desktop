// DEV-2429 (docs/typo-correction-learning-spec.md sections 12.8 and 12.11): what keeping the
// pattern index and the reading pair history costs an aggressive query and a commit, with a typo
// store at its retention limits.
//
//   azookey_typo_store_bench --dict-dir DIR [--model PATH] [--iterations N] [--rows N]
//
// DIR holds the bundled .azdic layers. The stores are synthetic and live in a temporary
// directory. Prints, per store, the time of a query right after the caches were dropped and of
// one that finds them, the time of a query right after a commit recorded an event and right after
// a save, the time of that commit and of that save, then the parts: reading the patterns and
// building their index, reading the pairs and building their history, and saving the store (which
// holds the same lock).
// DEV-2631: that save step by step (see SaveProbe), and, under suggest with stores of reading
// pairs, the time of a query that starts while the store is being saved.
// Runs on Windows only: the stores are saved with DPAPI.
// The first line gives the dictionary layers loaded out of those looked for; the times depend on
// them. --iterations takes a multiple of 8, the number of readings: see MeasureQueries.
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "BenchmarkCommandLine.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/Dispatcher.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/host/TypoCorrectionPolicy.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/learning/DpapiCrypto.h"
#include "azookey/learning/TypoLearningStore.h"

namespace {

using Clock = std::chrono::steady_clock;
namespace host = azookey::host;
namespace learning = azookey::learning;

constexpr uint64_t kNow = 1'800'000'000ULL;

struct Query {
  const char* raw_keys;
  const char* reading;
};
// Mistyped and correctly typed readings within the section 12.16 length limits. An even number:
// see MeasureQueries.
constexpr Query kQueries[] = {
    {"taberi", "たべり"}, {"kaidai", "かいだい"}, {"kakuminn", "かくみん"}, {"sigarai", "しがらい"},
    {"tenki", "てんき"},  {"kaigi", "かいぎ"},    {"sinbun", "しんぶん"},   {"yotei", "よてい"}};
constexpr size_t kQueryCount = std::size(kQueries);

// events: rows of typo_events; pairs and patterns: how many distinct ones they hold.
struct StoreShape {
  const char* name;
  size_t events;
  size_t pairs;
  size_t patterns;
};

double Ms(Clock::time_point start, Clock::time_point end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

double Percentile(std::vector<double> values, double percentile) {
  std::sort(values.begin(), values.end());
  const auto index = static_cast<size_t>((percentile / 100.0) * (values.size() - 1));
  return values[index];
}

void Report(const char* store, const std::string& name, const std::vector<double>& values) {
  std::cout << "store=" << store << ' ' << name << " n=" << values.size()
            << " p50_ms=" << Percentile(values, 50) << " p95_ms=" << Percentile(values, 95)
            << " max_ms=" << *std::max_element(values.begin(), values.end()) << '\n';
}

// The steps of one TypoLearningStore::Save, timed from outside: SQLite reports the retention
// statements, which are its only DELETE statements, and the store calls the crypto for the rest.
//   retention  the DELETE statements, each of which commits by itself
//   commit     the part of them after SQLite began the commit
//   serialize  the rest from the last of them to the encryption: the database's bytes, the file
//              lock, reading the old file and comparing it with what the store last wrote
//   check_old  decrypting the old file, which the save skips when the store wrote it last (0)
//   encrypt    encrypting the new bytes
//   write      from there to the end: the temporary file, its flush, the replacement and the
//              digest that the next save compares
struct SaveProbe {
  static constexpr size_t kDeletes = 6;
  // A save has reached its first DELETE. Another thread may read it.
  std::atomic<bool> saving{false};
  bool recording{false};
  Clock::time_point statement_start, commit_start, last_delete, encrypt_start, encrypt_end;
  size_t deletes{}, bytes{};
  std::array<double, kDeletes> delete_ms{};
  double commit_ms{}, decrypt_ms{};

  void Start() {
    deletes = 0;
    delete_ms = {};
    commit_ms = decrypt_ms = 0;
    recording = true;
  }
};
SaveProbe g_probe;

bool IsDelete(sqlite3_stmt* statement) {
  const char* sql = sqlite3_sql(statement);
  return sql && std::string_view(sql).starts_with("DELETE");
}

int TraceStatement(unsigned type, void*, void* statement, void*) {
  if (!IsDelete(static_cast<sqlite3_stmt*>(statement))) return 0;
  const auto now = Clock::now();
  if (type == SQLITE_TRACE_STMT) {
    g_probe.saving = true;
    g_probe.statement_start = g_probe.commit_start = now;
  } else if (g_probe.recording && g_probe.deletes < SaveProbe::kDeletes) {
    g_probe.delete_ms[g_probe.deletes++] = Ms(g_probe.statement_start, now);
    if (g_probe.commit_start != g_probe.statement_start)
      g_probe.commit_ms += Ms(g_probe.commit_start, now);
    g_probe.last_delete = now;
  }
  return 0;
}

int NoteCommit(void*) {
  g_probe.commit_start = Clock::now();
  return 0;
}

// Registered before the measured stores open their databases, so that each is traced.
int TraceConnection(sqlite3* db, const char**, const sqlite3_api_routines*) {
  sqlite3_commit_hook(db, NoteCommit, nullptr);
  return sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE, TraceStatement, nullptr);
}

class TimedCrypto : public learning::ByteCrypto {
 public:
  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    g_probe.bytes = plain.size();
    g_probe.encrypt_start = Clock::now();
    const bool ok = learning::DpapiCrypto().Encrypt(plain, cipher);
    g_probe.encrypt_end = Clock::now();
    return ok;
  }
  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    const auto start = Clock::now();
    const bool ok = learning::DpapiCrypto().Decrypt(cipher, plain);
    g_probe.decrypt_ms += Ms(start, Clock::now());
    return ok;
  }
  bool IsAvailable() const override { return learning::DpapiCrypto().IsAvailable(); }
};

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    std::random_device random;
    path_ =
        std::filesystem::temp_directory_path() /
        ("azookey-typo-store-bench-" + std::to_string(random()) + "-" + std::to_string(random()));
    if (!std::filesystem::create_directory(path_))
      throw std::runtime_error("cannot create a temporary directory");
  }
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
    if (error) std::cerr << "temporary directory not removed: " << error.message() << '\n';
  }
  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

// The `index`th of 26 * 25 * 26 two-substitution patterns, all distinct.
void SetPattern(size_t index, learning::TypoPatternEvent& event) {
  const auto letter = [](size_t value) { return static_cast<char>('a' + value % 26); };
  const char a = letter(index);
  const char b = letter(index % 26 + 1 + index / 26 % 25);
  const char c = letter(index / 650);
  const char d = letter(index / 650 + 1);
  const auto sub = [](char from, char to) { return std::string(1, from) + "_sub_" + to; };
  event.observed_pattern = sub(a, b) + "+" + sub(c, d);
  event.intended_pattern = sub(b, a) + "+" + sub(d, c);
}

// A distinct four-kana reading per index, ended by `last`.
std::string Reading(size_t index, const char* last) {
  static constexpr const char* kKana[] = {"あ", "い", "う", "え", "お", "か", "き", "く",
                                          "け", "こ", "さ", "し", "す", "せ", "そ", "た",
                                          "ち", "つ", "て", "と", "な", "に", "ぬ", "ね"};
  std::string reading;
  for (int i = 0; i < 3; ++i) {
    reading += kKana[index % std::size(kKana)];
    index /= std::size(kKana);
  }
  return reading + last;
}

learning::TypoPatternEvent Event(const StoreShape& shape, size_t index, uint64_t now) {
  learning::TypoPatternEvent event;
  SetPattern(index % shape.patterns, event);
  event.typo_type = "adjacent_key";
  event.observed_reading = Reading(index % shape.pairs, "ま");
  event.corrected_reading = Reading(index % shape.pairs, "み");
  event.selected_surface = "合成";
  event.outcome =
      index % 5 == 4 ? learning::TypoPatternOutcome::Reject : learning::TypoPatternOutcome::Accept;
  event.now_epoch_sec = now;
  return event;
}

void Fill(learning::TypoLearningStore& store, const StoreShape& shape) {
  if (store.Load(kNow).mode != learning::TypoLearningMode::V2)
    throw std::runtime_error("cannot start an empty typo store");
  for (size_t i = 0; i < shape.events; ++i)
    if (!store.RecordPatternEvent(Event(shape, i, kNow - (shape.events - i))))
      throw std::runtime_error("the typo store refused a synthetic event");
  // The shape must survive the retention limits, or the run measures another store.
  if (!store.Save(kNow)) throw std::runtime_error("cannot save the typo store");
  if (store.EventCount() != shape.events || store.Patterns().size() != shape.patterns ||
      store.EventReadingPairs().size() != shape.pairs)
    throw std::runtime_error("the typo store does not have the requested shape");
}

double TimeQuery(host::InferenceEngine& engine, const Query& query, bool hypothesis_nll) {
  host::MixedConversionOptions options;
  options.raw_keys = query.raw_keys;
  options.typo_hypothesis_nll = hypothesis_nll;
  const auto start = Clock::now();
  const auto result = engine.QueryCandidatesEx(query.reading, "", kNow, nullptr, 0, false, nullptr,
                                               nullptr, &options);
  const auto end = Clock::now();
  if (result.candidates.empty()) throw std::runtime_error("a query returned no candidate");
  return Ms(start, end);
}

// Each reading is queried equally often in both states, because main() accepts only a multiple of
// kQueryCount for iterations, and never right after itself. The reading before it differs between
// the states, which the model's prompt reuse can show; the small store's difference bounds that.
void MeasureQueries(host::InferenceEngine& engine, learning::TypoLearningStore& store,
                    const StoreShape& shape, size_t iterations, bool hypothesis_nll) {
  std::vector<double> dropped, cached;
  for (size_t i = 0; i < iterations; ++i) {
    // Setting the store drops both caches.
    engine.SetTypoStore(&store);
    dropped.push_back(TimeQuery(engine, kQueries[i % kQueryCount], hypothesis_nll));
    cached.push_back(
        TimeQuery(engine, kQueries[(i + kQueryCount / 2) % kQueryCount], hypothesis_nll));
  }
  Report(shape.name, "query_after_drop", dropped);
  Report(shape.name, "query_cached", cached);
  std::cout << "store=" << shape.name
            << " p95_difference_ms=" << Percentile(dropped, 95) - Percentile(cached, 95) << '\n';
}

// Commits the correction of Event(shape, index, kNow) as the user's choice.
double TimeCommit(host::InferenceEngine& engine, const host::Dispatcher& connection,
                  const StoreShape& shape, size_t index) {
  const auto event = Event(shape, index, kNow);
  const auto generation = engine.BeginTypoCapture(&connection);
  if (!generation) throw std::runtime_error("the engine captures no typo words");
  host::InferenceEngine::CandidatesResult::TypoWord word;
  word.surface = event.selected_surface;
  word.reading = event.corrected_reading;
  word.observed_pattern = event.observed_pattern;
  word.intended_pattern = event.intended_pattern;
  word.typo_type = event.typo_type;
  engine.PublishTypoWords(&connection, *generation, event.observed_reading, {word});
  azookey::ipc::CommitObservationRequest observation;
  observation.reading = event.observed_reading;
  observation.chosen.surface = word.surface;
  observation.chosen.reading = word.reading;
  // Unique in the run, or the engine takes the commit for one sent again.
  const auto id = std::string(shape.name) + "-" + std::to_string(index);
  const auto start = Clock::now();
  const bool applied =
      engine.CommitObservation(event.observed_reading, event.selected_surface, kNow, id, {}, {},
                               nullptr, nullptr, {}, &connection, &observation);
  const auto end = Clock::now();
  if (!applied) throw std::runtime_error("the engine refused a commit");
  return Ms(start, end);
}

// A commit that records one event, a query, the save of that event, a query, and one more query
// that follows neither. Each reading is queried equally often in the three states, as in
// MeasureQueries.
void MeasureCommits(host::InferenceEngine& engine, learning::TypoLearningStore& store,
                    const StoreShape& shape, size_t iterations, bool hypothesis_nll) {
  const host::Dispatcher connection(&engine, nullptr, nullptr);
  const auto query = [&](size_t index) {
    return TimeQuery(engine, kQueries[index % kQueryCount], hypothesis_nll);
  };
  // The first commit to a store is saved at once. With the flush settings of main(), a later one
  // stays in memory until the flush below.
  (void)TimeCommit(engine, connection, shape, 0);
  // That commit also wakes the flush worker, which would save the next one if it came before the
  // worker has found nothing to do.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto events = store.EventCount();
  (void)TimeCommit(engine, connection, shape, 1);
  if (store.EventCount() != events + 1)
    throw std::runtime_error("a commit did not record its event, or was saved at once");
  if (!engine.FlushLearningStore()) throw std::runtime_error("cannot save the typo store");

  std::vector<double> committed, after_commit, saved, after_save, cached, commit_and_save;
  for (size_t i = 0; i < iterations; ++i) {
    committed.push_back(TimeCommit(engine, connection, shape, i + 2));
    after_commit.push_back(query(i));
    const auto start = Clock::now();
    if (!engine.FlushLearningStore()) throw std::runtime_error("cannot save the typo store");
    saved.push_back(Ms(start, Clock::now()));
    commit_and_save.push_back(committed.back() + saved.back());
    after_save.push_back(query(i + 3));
    cached.push_back(query(i + 6));
  }
  Report(shape.name, "commit", committed);
  Report(shape.name, "commit_save", saved);
  Report(shape.name, "commit_and_save", commit_and_save);
  Report(shape.name, "query_after_commit", after_commit);
  Report(shape.name, "query_after_save", after_save);
  Report(shape.name, "query_between_commits", cached);
  std::cout << "store=" << shape.name << " after_commit_p95_difference_ms="
            << Percentile(after_commit, 95) - Percentile(cached, 95)
            << " after_save_p95_difference_ms="
            << Percentile(after_save, 95) - Percentile(cached, 95) << '\n';
}

// Saves the store `iterations` times, each after `change` has given it something to write.
template <class Change>
void MeasureSaveSteps(learning::TypoLearningStore& store, const char* name, size_t iterations,
                      const Change& change) {
  constexpr const char* kSteps[] = {"retention", "commit",  "serialize",
                                    "check_old", "encrypt", "write"};
  std::vector<double> total;
  std::array<std::vector<double>, std::size(kSteps)> steps;
  std::array<std::vector<double>, SaveProbe::kDeletes> deletes;
  for (size_t i = 0; i < iterations; ++i) {
    change(i);
    g_probe.Start();
    const auto start = Clock::now();
    const bool saved = store.Save(kNow);
    const auto end = Clock::now();
    g_probe.recording = false;
    if (!saved) throw std::runtime_error("cannot save the typo store");
    if (g_probe.deletes != SaveProbe::kDeletes)
      throw std::runtime_error("the retention limits are not the expected statements");
    total.push_back(Ms(start, end));
    double retention = 0;
    for (size_t d = 0; d < SaveProbe::kDeletes; ++d) {
      deletes[d].push_back(g_probe.delete_ms[d]);
      retention += g_probe.delete_ms[d];
    }
    const double values[] = {retention,
                             g_probe.commit_ms,
                             Ms(g_probe.last_delete, g_probe.encrypt_start) - g_probe.decrypt_ms,
                             g_probe.decrypt_ms,
                             Ms(g_probe.encrypt_start, g_probe.encrypt_end),
                             Ms(g_probe.encrypt_end, end)};
    for (size_t step = 0; step < std::size(kSteps); ++step) steps[step].push_back(values[step]);
  }
  std::cout << "store=" << name << " save_bytes=" << g_probe.bytes << '\n';
  Report(name, "save_total", total);
  for (size_t step = 0; step < std::size(kSteps); ++step)
    Report(name, std::string("save_") + kSteps[step], steps[step]);
  for (size_t d = 0; d < SaveProbe::kDeletes; ++d)
    Report(name, "save_retention_delete_" + std::to_string(d + 1), deletes[d]);
}

// Under suggest: a query that starts while another thread saves the store, at points spread over
// the save, and the same query with no save. A query whose save ended before it started is not
// counted.
void MeasureOverlap(host::InferenceEngine& engine, const char* name, size_t pairs,
                    size_t iterations) {
  const auto observe = [&](size_t index) {
    if (!engine.ObserveTypo(Reading(index % pairs, "ま"), Reading(index % pairs, "み"), kNow))
      throw std::runtime_error("the engine refused a reading pair");
  };
  const auto flush = [&] {
    if (!engine.FlushLearningStore()) throw std::runtime_error("cannot save the typo store");
  };
  // The first observation is saved at once; the later ones wait for a flush.
  observe(0);
  std::vector<double> saved;
  for (size_t i = 0; i < 10; ++i) {
    observe(i);
    const auto start = Clock::now();
    flush();
    saved.push_back(Ms(start, Clock::now()));
  }
  const double save_ms = Percentile(saved, 50);
  std::vector<double> alone, during;
  for (size_t i = 0; i < iterations; ++i) {
    const auto& query = kQueries[i % kQueryCount];
    alone.push_back(TimeQuery(engine, query, false));
    observe(i);
    const double offset_ms = save_ms * static_cast<double>(i) / static_cast<double>(iterations);
    std::atomic<bool> done{false};
    bool ok = false;
    g_probe.saving = false;
    std::thread saver([&] {
      ok = engine.FlushLearningStore();
      done = true;
    });
    while (!g_probe.saving && !done) std::this_thread::yield();
    const auto save_start = Clock::now();
    while (Ms(save_start, Clock::now()) < offset_ms) std::this_thread::yield();
    const bool overlaps = !done;
    const double query_ms = TimeQuery(engine, query, false);
    saver.join();
    if (!ok) throw std::runtime_error("cannot save the typo store");
    if (overlaps) during.push_back(query_ms);
  }
  Report(name, "suggest_save", saved);
  Report(name, "suggest_query_alone", alone);
  if (!during.empty()) Report(name, "suggest_query_during_save", during);
}

void MeasureParts(learning::TypoLearningStore& store, const StoreShape& shape, size_t iterations) {
  std::vector<double> patterns_read, index_built, pairs_read, history_built, saved;
  for (size_t i = 0; i < iterations; ++i) {
    auto start = Clock::now();
    const auto patterns = store.Patterns();
    patterns_read.push_back(Ms(start, Clock::now()));
    start = Clock::now();
    const host::TypoPatternIndex index(patterns);
    index_built.push_back(Ms(start, Clock::now()));
    start = Clock::now();
    const auto pairs = store.EventReadingPairs();
    pairs_read.push_back(Ms(start, Clock::now()));
    start = Clock::now();
    const host::TypoReadingPairHistory history(pairs);
    history_built.push_back(Ms(start, Clock::now()));
  }
  // Last, because the events it records change the store. Each save has one event to write and,
  // at the row limit, one to drop.
  for (size_t i = 0; i < iterations; ++i) {
    if (!store.RecordPatternEvent(Event(shape, i, kNow)))
      throw std::runtime_error("the typo store refused a synthetic event");
    const auto start = Clock::now();
    if (!store.Save(kNow)) throw std::runtime_error("cannot save the typo store");
    saved.push_back(Ms(start, Clock::now()));
  }
  Report(shape.name, "patterns_read", patterns_read);
  Report(shape.name, "pattern_index_built", index_built);
  Report(shape.name, "reading_pairs_read", pairs_read);
  Report(shape.name, "pair_history_built", history_built);
  Report(shape.name, "store_saved", saved);
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path dict_dir;
  std::filesystem::path model;
  size_t iterations = 1000;
  size_t rows = 10000;
  try {
    const auto args = azookey::bench::Utf8CommandLineArguments(argc, argv);
    for (size_t i = 1; i < args.size(); i += 2) {
      if (i + 1 >= args.size()) throw std::invalid_argument(args[i] + " requires a value");
      const auto& value = args[i + 1];
      if (args[i] == "--dict-dir")
        dict_dir = azookey::bench::Utf8Path(value);
      else if (args[i] == "--model")
        model = azookey::bench::Utf8Path(value);
      else if (args[i] == "--iterations")
        iterations = std::stoul(value);
      else if (args[i] == "--rows")
        rows = std::stoul(value);
      else
        throw std::invalid_argument("unknown option: " + args[i]);
    }
    const learning::TypoLearningLimits limits;
    if (dict_dir.empty() || iterations < 1 || iterations % kQueryCount != 0 || rows < 1000 ||
        rows > (std::min)(limits.max_rows, limits.max_patterns))
      throw std::invalid_argument(
          "usage: azookey_typo_store_bench --dict-dir DIR [--model PATH]"
          " [--iterations N (a multiple of 8)] [--rows 1000..10000]");

    // Declared first, so the engine and the stores are gone before the files are.
    TemporaryDirectory directory;
    const TimedCrypto crypto;
    // The first store to open a database sets SQLite's allocator, which must come before the call
    // below: that initializes SQLite.
    if (learning::TypoLearningStore(directory.path() / "typo.tsv").Load(kNow).mode !=
        learning::TypoLearningMode::V2)
      throw std::runtime_error("cannot start an empty typo store");
    if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(TraceConnection)) != SQLITE_OK)
      throw std::runtime_error("cannot trace the typo stores");
    std::vector<std::unique_ptr<learning::TypoLearningStore>> stores;
    host::EngineConfig config;
    config.typo_correction_mode = "aggressive";
    // No save by the flush worker or by the number of commits during the run.
    config.learning_flush_interval_sec = 3600;
    config.learning_flush_every_n = 0;
    host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                 config);
    const auto layers = engine.LoadBundledDictionaryLayers(dict_dir);
    size_t loaded_layers = 0;
    for (const auto& layer : layers) {
      if (layer.loaded) ++loaded_layers;
      if (!layer.loaded) std::cerr << "dictionary layer not loaded: " << layer.error << '\n';
    }
    if (loaded_layers == 0) throw std::runtime_error("--dict-dir holds no dictionary layer");
    if (!model.empty()) {
      host::ModelLoadOptions options;
      options.path = model.string();
      if (!engine.LoadModelWithResult(options).ok)
        throw std::runtime_error("cannot load the model");
    }

    std::cout << "build=" << AZOOKEY_BENCH_CONFIG << " model=" << (model.empty() ? "no" : "yes")
              << " iterations=" << iterations << " dictionary_layers=" << loaded_layers << '/'
              << layers.size() << '\n';
    // The size of the DEV-2406 measurement, then the limits with hardly any and with many
    // repeated reading pairs. MeasureQueries runs at these sizes. MeasureCommits then records
    // events of its own, so the store that MeasureParts reads is no longer exactly of them.
    const StoreShape shapes[] = {{"small", 312, 39, 39},
                                 {"distinct_pairs", rows, rows, rows},
                                 {"repeated_pairs", rows, rows / 25, rows}};
    for (const auto& shape : shapes) {
      // The v2 store has a fixed name in the folder of the v1 path, so each needs its own folder.
      const auto folder = directory.path() / shape.name;
      if (!std::filesystem::create_directory(folder))
        throw std::runtime_error("cannot create a store folder");
      auto& store = *stores.emplace_back(
          std::make_unique<learning::TypoLearningStore>(folder / "typo.tsv", &crypto));
      Fill(store, shape);
      engine.SetTypoStore(&store);
      for (const auto& query : kQueries) (void)TimeQuery(engine, query, !model.empty());
      MeasureQueries(engine, store, shape, iterations, !model.empty());
      // Both save the store in each round, so they take fewer rounds.
      const auto rounds = (std::min)(iterations, size_t{200});
      static_assert(200 % kQueryCount == 0);
      MeasureCommits(engine, store, shape, rounds, !model.empty());
      engine.SetTypoStore(nullptr);
      MeasureParts(store, shape, rounds);
      MeasureSaveSteps(store, shape.name, rounds, [&](size_t i) {
        if (!store.RecordPatternEvent(Event(shape, i, kNow)))
          throw std::runtime_error("the typo store refused a synthetic event");
      });
    }

    // suggest keeps reading pairs and no events.
    config.typo_correction_mode = "suggest";
    host::InferenceEngine suggest(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                  config);
    (void)suggest.LoadBundledDictionaryLayers(dict_dir);
    for (const auto& [name, pairs] :
         {std::pair{"suggest_small", size_t{39}}, std::pair{"suggest_limit", rows}}) {
      const auto folder = directory.path() / name;
      if (!std::filesystem::create_directory(folder))
        throw std::runtime_error("cannot create a store folder");
      auto& store = *stores.emplace_back(
          std::make_unique<learning::TypoLearningStore>(folder / "typo.tsv", &crypto));
      if (store.Load(kNow).mode != learning::TypoLearningMode::V2)
        throw std::runtime_error("cannot start an empty typo store");
      const auto observe = [&](size_t index, uint64_t now) {
        if (!store.ObserveReadingPair(Reading(index % pairs, "ま"), Reading(index % pairs, "み"),
                                      now))
          throw std::runtime_error("the typo store refused a reading pair");
      };
      for (size_t i = 0; i < pairs; ++i) observe(i, kNow - (pairs - i));
      if (!store.Save(kNow)) throw std::runtime_error("cannot save the typo store");
      const auto rounds = (std::min)(iterations, size_t{200});
      MeasureSaveSteps(store, name, rounds, [&](size_t i) { observe(i, kNow); });
      suggest.SetTypoStore(&store);
      for (const auto& query : kQueries) (void)TimeQuery(suggest, query, false);
      MeasureOverlap(suggest, name, pairs, rounds);
      suggest.SetTypoStore(nullptr);
    }
  } catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 2;
  }
  return 0;
}
