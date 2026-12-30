#include "azookey/host/Dispatcher.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include "../../learning/tests/HeldSaveCrypto.h"
#include "../../learning/tests/TestByteCrypto.h"
#include "../../reranker/tests/MockTinyRerankerRuntime.h"
#include "../../third_party/sqlite/sqlite3.h"
#include "IpcTestData.h"
#include "ScopedTempDirectory.h"
#include "azookey/core/BatchConversionChunker.h"
#include "azookey/core/CustomRomajiLoader.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/core/SimpleConverter.h"
#include "azookey/host/BackendSelector.h"
#include "azookey/host/BackupArchive.h"
#include "azookey/host/CatalogFetchService.h"
#include "azookey/host/CatalogModelMatcher.h"
#include "azookey/host/InferenceEngine.h"
#include "azookey/host/ModelBenchmark.h"
#include "azookey/host/PunctuationInserter.h"
#include "azookey/host/RequestScheduler.h"
#include "azookey/host/SettingsStore.h"
#include "azookey/host/TypoCorrectionPolicy.h"
#include "azookey/host/UpdateFetchService.h"
#include "azookey/ipc/HandshakeToken.h"
#include "azookey/ipc/Json.h"
#include "azookey/ipc/Limits.h"
#include "azookey/ipc/Messages.h"
#include "azookey/ipc/Payloads.h"
#include "azookey/learning/AutoWordStore.h"
#include "azookey/learning/ContextHash.h"
#include "azookey/learning/LearningStore.h"
#include "azookey/learning/TypoLearningStore.h"
#include "azookey/learning/UserDictionary.h"
#include "azookey/logging/RuntimeLogger.h"

namespace ipc = azookey::ipc;

TEST(BatchConversionChunkerTest, PreservesSentenceBoundariesAndEveryByte) {
  const std::string input = "にほんご。つぎのぶん！さいご";
  const auto chunks = azookey::core::SplitBatchConversion(input);
  ASSERT_EQ(chunks.size(), 3u);
  EXPECT_EQ(chunks[0], "にほんご。");
  EXPECT_EQ(chunks[1], "つぎのぶん！");
  EXPECT_EQ(chunks[0] + chunks[1] + chunks[2], input);
}

TEST(BatchConversionChunkerTest, HardSplitPreservesUtf8WithoutSentenceBoundaries) {
  const std::string input = "あいうえおかきくけこ";
  const auto chunks = azookey::core::SplitBatchConversion(input, 7);
  std::string joined;
  for (const auto& chunk : chunks) {
    EXPECT_LE(chunk.size(), 7u);
    size_t offset = 0;
    char32_t codepoint{};
    while (offset < chunk.size()) {
      EXPECT_TRUE(azookey::core::DecodeNextUtf8(chunk, offset, codepoint));
    }
    joined += chunk;
  }
  EXPECT_EQ(joined, input);
}

TEST(BatchConversionChunkerTest, RawSplitDoesNotFlushPendingRomaji) {
  for (const auto& input : {std::string("kananakanaka"), std::string(2000, 'n')}) {
    const auto chunks = azookey::core::SplitBatchRomaji(input, 4);
    std::string raw;
    std::string reading;
    for (const auto& chunk : chunks) {
      EXPECT_LE(chunk.raw_romaji.size(), 8u);
      raw += chunk.raw_romaji;
      reading += chunk.reading;
    }
    EXPECT_EQ(raw, input);
    EXPECT_EQ(reading, azookey::core::RomajiKanaConverter::ConvertForCommit(input));
  }
}

TEST(BatchConversionChunkerTest, CustomTableReadingMatchesCommitReadingAcrossChunks) {
  const auto table = azookey::core::CustomRomajiLoader::Parse("nn\t\xE3\x82\x93\t2\n").table;
  ASSERT_TRUE(table);
  const std::string input = "genninn";
  const auto expected = azookey::core::RomajiKanaConverter::ConvertForCommit(input, table);
  ASSERT_NE(expected, azookey::core::RomajiKanaConverter::ConvertForCommit(input));
  for (const size_t max_bytes : {size_t{4}, azookey::core::kIpcChunkBytes}) {
    std::string raw;
    std::string reading;
    for (const auto& chunk : azookey::core::SplitBatchRomaji(input, max_bytes, table)) {
      raw += chunk.raw_romaji;
      reading += chunk.reading;
    }
    EXPECT_EQ(raw, input);
    EXPECT_EQ(reading, expected);
  }
}

TEST(BatchConversionChunkerTest, InputAboveFrameLimitProducesBoundedEnvelopes) {
  const std::string raw(ipc::kMaxJsonInputBytes + 123, 'a');
  size_t raw_size = 0;
  size_t reading_size = 0;
  for (const auto& chunk : azookey::core::SplitBatchRomaji(raw)) {
    ipc::QueryBatchConversionRequest request;
    request.reading = chunk.reading;
    request.raw_romaji = chunk.raw_romaji;
    ipc::Envelope envelope;
    envelope.type = ipc::MessageType::QueryBatchConversion;
    envelope.trace_id = "batch-boundary-test";
    envelope.payload_json = ipc::BuildQueryBatchConversionRequest(request);
    const auto serialized = ipc::Serialize(envelope);
    ASSERT_TRUE(serialized);
    ASSERT_LT(serialized->size(), ipc::kMaxFrameSize);
    raw_size += chunk.raw_romaji.size();
    reading_size += chunk.reading.size();
  }
  EXPECT_EQ(raw_size, raw.size());
  EXPECT_EQ(reading_size, raw.size() * 3);
}

namespace {

constexpr int kProtocolVersion = 1;

using azookey::host::test::ScopedTempDirectory;

void RemovePathNoThrow(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::remove_all(path, ec);
}

void WriteMinimalGguf(const std::string& path, uint32_t version = 3) {
  std::ofstream out(path, std::ios::binary);
  out.write("GGUF", 4);
  const unsigned char bytes[4] = {
      static_cast<unsigned char>(version & 0xFF),
      static_cast<unsigned char>((version >> 8) & 0xFF),
      static_cast<unsigned char>((version >> 16) & 0xFF),
      static_cast<unsigned char>((version >> 24) & 0xFF),
  };
  out.write(reinterpret_cast<const char*>(bytes), 4);
}

void EnableMockZenzaiCandidatesForTests(azookey::host::ModelLoadOptions& options) {
  options.mock_zenzai_candidates_for_tests = true;
}

azookey::host::DispatcherConfig DefaultDispatcherConfig() {
  azookey::host::DispatcherConfig config;
  config.host_version = "0.1.0";
  config.protocol_version = kProtocolVersion;
  config.host_generation_id = "dispatcher-test-generation";
  return config;
}

bool ProbeOnlyGgufUnsupportedWithRealLlama() {
#if AZOOKEY_WITH_LLAMA_CPP
  return true;
#else
  return false;
#endif
}

class ThrowingConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string&,
                                                const azookey::core::ConversionContext&) override {
    throw std::runtime_error("convert failed");
  }

  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  std::vector<azookey::core::Candidate> Correct(
      const std::string& kana, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}
};
}  // namespace

class DispatcherTest : public ::testing::Test {
 protected:
  DispatcherTest()
      : learning_path(temp_directory.File("learning.tsv")),
        user_dict_path(temp_directory.File("user.json")),
        store(learning_path, &azookey::learning::test::Crypto()),
        user_dict(user_dict_path, &azookey::learning::test::Crypto()),
        engine(std::make_unique<azookey::core::SimpleConverter>(), &store, {}),
        dispatcher(&engine, &scheduler, &user_dict, DefaultDispatcherConfig()) {
    engine.SetUserDictionary(&user_dict);
  }

  ~DispatcherTest() override { engine.FlushLearningStore(); }

  ipc::Envelope MakeReq(uint64_t id, ipc::MessageType type, const std::string& payload_json) {
    ipc::Envelope env;
    env.version = 1;
    env.request_id = id;
    env.trace_id = "trace-" + std::to_string(id);
    env.type = type;
    env.payload_json = payload_json;
    return env;
  }

  void EnableEventPrivacy(azookey::host::Dispatcher& target) {
    ipc::HandshakeRequest request;
    request.tip_version = "test";
    request.client_id = "privacy-test";
    request.capabilities = {"secure_flag"};
    target.Dispatch(
        MakeReq(9000, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(request)));
  }

  // Destroy stores and the engine before removing all derived persistence files.
  ScopedTempDirectory temp_directory;
  std::string learning_path;
  std::string user_dict_path;
  azookey::learning::LearningStore store;
  azookey::learning::UserDictionary user_dict;
  azookey::host::InferenceEngine engine;
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher;
};

// learning-data-management-spec section 11.1 (DEV-2734): while a commit writes the learning store,
// every other request is answered, those that read the privacy policy too. Only the commit that
// started the save is answered after it (section 11.2).
TEST_F(DispatcherTest, OnlyTheCommitThatStartedALearningSaveWaitsForIt) {
  using namespace std::chrono_literals;
  using ipc::MessageType;
  const auto settings_path = temp_directory.File("save_settings.json");
  std::ofstream(settings_path) << R"({"privacy":{"mode":"normal"}})";
  azookey::host::SettingsStore settings(settings_path);
  ASSERT_EQ(settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::EngineConfig engine_config;
  engine_config.learning_flush_every_n = 1000;
  engine_config.learning_flush_interval_sec = 1000;

  ipc::CommitObservationRequest observation;
  observation.observation_id = "first";
  observation.reading = "かな";
  observation.chosen.surface = "仮名";
  observation.secure = false;
  observation.learning_allowed = true;
  ipc::CommitSegmentsObservationRequest segments;
  segments.observation_id = "first";
  segments.segments.resize(1);
  segments.segments.front().reading = "かな";
  segments.segments.front().chosen.surface = "仮名";
  segments.secure = false;
  segments.learning_allowed = true;
  ipc::CommitCorrectionRequest correction;
  correction.kind = std::string(ipc::kCorrectionKindReconvert);
  correction.observation_id = "first";
  correction.reading = "かな";
  correction.rejected_surface = "カナ";
  correction.selected_surface = "仮名";
  correction.secure = false;
  correction.learning_allowed = true;
  const std::vector<std::pair<MessageType, std::string>> commits = {
      {MessageType::CommitObservation, ipc::BuildCommitObservationRequest(observation)},
      {MessageType::CommitSegmentsObservation,
       ipc::BuildCommitSegmentsObservationRequest(segments)},
      {MessageType::CommitCorrection, ipc::BuildCommitCorrectionRequest(correction)},
  };
  const auto resend = commits.front().second;
  observation.observation_id = "second";
  observation.reading = "かんじ";
  observation.chosen.surface = "漢字";
  const auto another = ipc::BuildCommitObservationRequest(observation);
  ipc::QueryCandidatesRequest query;
  query.reading = "かな";

  for (const auto& [type, payload] : commits) {
    SCOPED_TRACE(static_cast<int>(type));
    const auto path =
        temp_directory.File(("save" + std::to_string(static_cast<int>(type))).c_str());
    azookey::learning::LearningStore local_store(path, &azookey::learning::test::Crypto());
    azookey::host::InferenceEngine local_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                                &local_store, engine_config);
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future().share();
    std::atomic<bool> armed{true};
    local_engine.SetBeforeLearningSaveForTests([&](std::chrono::milliseconds) {
      if (!armed.exchange(false)) return;
      entered.set_value();
      released.wait();
    });
    const auto connect = [&](const std::string& client) {
      auto target = std::make_unique<azookey::host::Dispatcher>(
          &local_engine, &scheduler, nullptr, DefaultDispatcherConfig(), &settings);
      ipc::HandshakeRequest hello;
      hello.tip_version = "test";
      hello.client_id = client;
      hello.capabilities = {"secure_flag"};
      EXPECT_TRUE(target->Dispatch(
          MakeReq(9500, MessageType::Handshake, ipc::BuildHandshakeRequest(hello))));
      return target;
    };
    const auto committer = connect("committer");
    auto commit = std::async(std::launch::async, [&, type = type, payload = payload] {
      return committer->Dispatch(MakeReq(9501, type, payload));
    });
    if (entered.get_future().wait_for(10s) != std::future_status::ready) {
      release.set_value();
      FAIL() << "the commit did not reach its save";
    }

    const std::vector<std::pair<const char*, ipc::Envelope>> probes = {
        {"Health", MakeReq(9502, MessageType::Health, "{}")},
        {"QueryCandidates",
         MakeReq(9503, MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query))},
        {"another commit", MakeReq(9504, MessageType::CommitObservation, another)},
        {"the same observation again", MakeReq(9505, MessageType::CommitObservation, resend)},
    };
    std::vector<std::future<std::optional<ipc::Envelope>>> replies;
    for (size_t i = 0; i < probes.size(); ++i) {
      // A new connection each, so its Handshake is measured as well.
      replies.push_back(std::async(std::launch::async, [&, i] {
        return connect("probe" + std::to_string(i))->Dispatch(probes[i].second);
      }));
    }
    for (size_t i = 0; i < probes.size(); ++i)
      EXPECT_EQ(replies[i].wait_for(10s), std::future_status::ready) << probes[i].first;
    EXPECT_EQ(commit.wait_for(50ms), std::future_status::timeout) << "answered before its save";
    release.set_value();
    const auto committed = commit.get();
    ASSERT_TRUE(committed);
    const auto accepted = ipc::ParseCommitObservationResponse(committed->payload_json);
    EXPECT_TRUE(accepted && accepted->ok);
    for (size_t i = 0; i < probes.size(); ++i) {
      const auto reply = replies[i].get();
      ASSERT_TRUE(reply) << probes[i].first;
      if (reply->type != MessageType::CommitObservation) continue;
      const auto parsed = ipc::ParseCommitObservationResponse(reply->payload_json);
      EXPECT_TRUE(parsed && parsed->ok) << probes[i].first;
    }
    local_engine.SetBeforeLearningSaveForTests(nullptr);

    // The save held what was learned before it, and the rest is still to be saved.
    azookey::learning::LearningStore saved(path, &azookey::learning::test::Crypto());
    ASSERT_TRUE(saved.LoadReadOnly());
    EXPECT_NE(saved.Rows("かな", "仮名"), nullptr);
    EXPECT_EQ(saved.Rows("かんじ", "漢字"), nullptr);
    EXPECT_TRUE(local_store.dirty());
    // The id is known only to the commit that carried it: resent, it was not learned twice.
    if (type == MessageType::CommitObservation) {
      ASSERT_NE(local_store.Rows("かな", "仮名"), nullptr);
      EXPECT_EQ(local_store.Rows("かな", "仮名")->begin()->second.commit_count, 1u);
    }
  }
}

// learning-data-management-spec section 11.1 (DEV-2888): the saves of the English learning and of
// the new words hold no lock of the Host either, whatever started them.
TEST_F(DispatcherTest, EnglishAndNewWordSavesHoldUpNoOtherConnection) {
  using namespace std::chrono_literals;
  using azookey::host::LearningDataStore;
  using azookey::learning::ImportConflictPolicy;
  using ipc::MessageType;
  enum class Save {
    EnglishCommit,
    EnglishSegment,
    RejectedEnglish,
    EnglishFlush,
    EnglishImport,
    NewWordCommit,
    NewWordImport,
    Trending,
    Resolve,
  };
  // The Dispatcher records with the real clock, and an old row would be pruned by it.
  const auto now = static_cast<uint64_t>(std::time(nullptr));
  constexpr auto kEnglish = static_cast<uint8_t>(azookey::core::CandidateTag::English);
  const auto settings_path = temp_directory.File("save_settings.json");
  const auto words_path = temp_directory.File("english_words.tsv");
  std::ofstream(words_path, std::ios::binary) << "github\t100\n";
  azookey::host::EngineConfig engine_config;
  engine_config.learning_flush_every_n = 1000;
  engine_config.learning_flush_interval_sec = 1000;
  engine_config.english.dictionary_enabled = true;
  engine_config.english.dictionary_path = words_path;

  const auto commit_payload = [&](const std::string& id, const std::string& reading,
                                  const std::string& surface, uint8_t tag = 0,
                                  std::vector<ipc::CandidateField> shown = {}) {
    ipc::CommitObservationRequest request;
    request.observation_id = id;
    request.reading = reading;
    request.chosen.surface = surface;
    request.chosen.tag = tag;
    request.shown = std::move(shown);
    request.secure = false;
    request.learning_allowed = true;
    return ipc::BuildCommitObservationRequest(request);
  };
  ipc::CommitSegmentsObservationRequest segments;
  segments.observation_id = "saving";
  segments.segments.resize(1);
  segments.segments.front().reading = "apple";
  segments.segments.front().chosen.surface = "apple";
  segments.segments.front().chosen.tag = kEnglish;
  segments.secure = false;
  segments.learning_allowed = true;
  ipc::CandidateField passed_over;
  passed_over.surface = "github";
  passed_over.reading = "github";
  passed_over.tag = kEnglish;
  passed_over.segments.resize(1);
  passed_over.segments.front().end_char = 6;
  ipc::ResolveNewWordRequest resolve;
  resolve.surface = "新語";
  resolve.reading = "しんご";
  resolve.action = "confirm";
  ipc::QueryCandidatesRequest query;
  query.reading = "かな";

  for (const auto save : {Save::EnglishCommit, Save::EnglishSegment, Save::RejectedEnglish,
                          Save::EnglishFlush, Save::EnglishImport, Save::NewWordCommit,
                          Save::NewWordImport, Save::Trending, Save::Resolve}) {
    const auto number = std::to_string(static_cast<int>(save));
    SCOPED_TRACE("save " + number);
    const bool english = save <= Save::EnglishImport;
    std::ofstream(settings_path) << R"({"privacy":{"mode":"normal"}})";
    azookey::host::SettingsStore settings(settings_path);
    ASSERT_EQ(settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
    azookey::learning::test::HeldSaveCrypto held;
    const azookey::learning::test::TestByteCrypto plain;
    azookey::learning::LearningStore kana(temp_directory.File(("kana" + number).c_str()), &plain);
    azookey::learning::LearningStore english_store(
        temp_directory.File(("english" + number).c_str()),
        english ? static_cast<const azookey::learning::ByteCrypto*>(&held) : &plain);
    azookey::learning::AutoWordStore auto_words(
        temp_directory.File(("words" + number).c_str()),
        english ? static_cast<const azookey::learning::ByteCrypto*>(&plain) : &held);
    if (english) english_store.Observe("apple", "apple", 1.0, now);
    auto_words.Observe("新語", "しんご", now, 3, false);
    azookey::host::InferenceEngine local_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                                &kana, engine_config);
    local_engine.SetEnglishLearningStore(&english_store);
    local_engine.SetAutoWordStore(&auto_words);
    local_engine.SetBackupCrypto(&plain);
    // The first commit of a burst saves the kana learning; the ones below only record.
    ASSERT_TRUE(local_engine.CommitObservation("き", "木", now));
    const std::filesystem::path archive = temp_directory.File(("backup" + number + ".zip").c_str());
    const auto exported = english ? LearningDataStore::Learning : LearningDataStore::AutoWord;
    ASSERT_EQ(local_engine.ExportLearningData({exported}, archive, true, {}).error,
              azookey::host::BackupError::None);

    const auto connect = [&](const std::string& client) {
      auto target = std::make_unique<azookey::host::Dispatcher>(
          &local_engine, &scheduler, nullptr, DefaultDispatcherConfig(), &settings, &auto_words);
      ipc::HandshakeRequest hello;
      hello.tip_version = "test";
      hello.client_id = client;
      hello.capabilities = {"secure_flag"};
      EXPECT_TRUE(target->Dispatch(
          MakeReq(9500, MessageType::Handshake, ipc::BuildHandshakeRequest(hello))));
      return target;
    };
    const auto send = [&](const std::string& client, MessageType type, const std::string& payload) {
      const auto reply = connect(client)->Dispatch(MakeReq(9501, type, payload));
      if (!reply || type != MessageType::CommitObservation) return reply.has_value();
      const auto parsed = ipc::ParseCommitObservationResponse(reply->payload_json);
      return parsed && parsed->ok;
    };
    const auto start = [&] {
      switch (save) {
        case Save::EnglishCommit:
          return send("saving", MessageType::CommitObservation,
                      commit_payload("saving", "apple", "apple", kEnglish));
        case Save::EnglishSegment:
          return send("saving", MessageType::CommitSegmentsObservation,
                      ipc::BuildCommitSegmentsObservationRequest(segments));
        case Save::RejectedEnglish:
          return send("saving", MessageType::CommitObservation,
                      commit_payload("saving", "み", "実", 0, {passed_over}));
        case Save::EnglishFlush:
          return local_engine.FlushLearningStore();
        case Save::EnglishImport:
        case Save::NewWordImport:
          return local_engine.ImportLearningData({exported}, archive, ImportConflictPolicy::Merge)
                     .error == azookey::host::BackupError::None;
        case Save::NewWordCommit:
          return send("saving", MessageType::CommitObservation,
                      commit_payload("saving", "しんご", "新語"));
        case Save::Trending:
          return local_engine.IngestTrendingWords({{"流行語", "りゅうこうご"}}, now + 1, true);
        case Save::Resolve:
          return send("saving", MessageType::ResolveNewWord,
                      ipc::BuildResolveNewWordRequest(resolve));
      }
      return false;
    };

    held.HoldNext();
    std::future<bool> saving;
    std::vector<std::future<bool>> others;
    const azookey::learning::test::ReleaseOnExit release{held};
    saving = std::async(std::launch::async, start);
    ASSERT_TRUE(held.WaitUntilHeld()) << "nothing was saved";
    if (save == Save::Resolve) {
      // A commit that observes a new word saves too, so it may wait, but not with a lock of the
      // Host. Once its pair is listed, it holds what it is going to hold.
      others.push_back(std::async(std::launch::async, [&] {
        return send("observer", MessageType::CommitObservation,
                    commit_payload("observer", "べつご", "別語"));
      }));
      const auto deadline = std::chrono::steady_clock::now() + 10s;
      while (local_engine.ListLearningEntries(LearningDataStore::Learning, "べつご", 0, 1)
                 .entries.empty()) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the new word was not observed";
        std::this_thread::sleep_for(1ms);
      }
    }
    // One after another: a commit that waits keeps the privacy policy from the query after it.
    std::ofstream(settings_path) << R"({"privacy":{"mode":"custom","custom":{"learning":false}},)"
                                 << R"("dictionary":{"autoWordsEnabled":true}})";
    std::vector<std::tuple<const char*, MessageType, std::string>> probes = {
        {"a commit that saves nothing", MessageType::CommitObservation,
         commit_payload("probe", "き", "木")},
        {"QueryCandidates", MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query)},
        {"Health", MessageType::Health, "{}"},
        // What was allowed before learning went off is written all the same (section 5.1 of
        // privacy-and-secure-input-spec).
        {"turning learning off", MessageType::UpdateConfig, "{}"},
    };
    if (save == Save::EnglishCommit) {
      probes.insert(probes.begin(), {"the same observation again", MessageType::CommitObservation,
                                     commit_payload("saving", "apple", "apple", kEnglish)});
    }
    for (const auto& [name, type, payload] : probes) {
      others.push_back(std::async(std::launch::async, [&, type = type, payload = payload] {
        return send("probe", type, payload);
      }));
      EXPECT_EQ(others.back().wait_for(10s), std::future_status::ready) << name;
    }
    EXPECT_EQ(saving.wait_for(0ms), std::future_status::timeout) << "answered before its save";
    held.Release();
    EXPECT_TRUE(saving.get());
    for (auto& other : others) EXPECT_TRUE(other.get());

    if (english) {
      EXPECT_FALSE(english_store.dirty());
      azookey::learning::LearningStore saved(english_store.legacy_path(), &plain);
      ASSERT_TRUE(saved.LoadReadOnly());
      EXPECT_EQ(saved.size(), english_store.size());
      ASSERT_NE(english_store.Rows("apple", "apple"), nullptr);
      // Once before the save, and once by the commits that chose it, resent or not.
      const bool chosen = save == Save::EnglishCommit || save == Save::EnglishSegment;
      if (save != Save::EnglishImport) {
        EXPECT_EQ(saved.Rows("apple", "apple")->begin()->second.commit_count, chosen ? 2u : 1u);
      }
    } else {
      EXPECT_FALSE(auto_words.dirty());
      azookey::learning::AutoWordStore saved(auto_words.path(), &plain);
      ASSERT_TRUE(saved.Load());
      EXPECT_EQ(saved.SerializeText(), auto_words.SerializeText());
    }
  }
}

// auto-word-registration-spec section 7-1: ok means that the file holds the state, also for a word
// that a commit promoted and has not saved yet, as it writes the kana learning first (DEV-2888).
TEST_F(DispatcherTest, ConfirmingAWordThatACommitHasNotSavedYetSavesIt) {
  using ipc::MessageType;
  azookey::learning::test::HeldSaveCrypto held;
  const azookey::learning::test::TestByteCrypto plain;
  azookey::learning::LearningStore kana(temp_directory.File("promoted_kana.tsv"), &held);
  azookey::learning::AutoWordStore words(temp_directory.File("promoted_words.tsv"), &plain);
  azookey::host::EngineConfig config;
  config.auto_word_auto_register = true;
  config.auto_word_min_count = 1;
  azookey::host::InferenceEngine local_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                              &kana, config);
  local_engine.SetAutoWordStore(&words);
  azookey::host::Dispatcher other(&local_engine, &scheduler, nullptr, DefaultDispatcherConfig(),
                                  nullptr, &words);
  ipc::HandshakeRequest hello;
  hello.tip_version = "test";
  hello.client_id = "settings";
  ASSERT_TRUE(
      other.Dispatch(MakeReq(9510, MessageType::Handshake, ipc::BuildHandshakeRequest(hello))));

  held.HoldNext();
  std::future<bool> commit;
  const azookey::learning::test::ReleaseOnExit release{held};
  commit = std::async(std::launch::async, [&] {
    return local_engine.CommitObservation("しんご", "新語", 1'700'000'000);
  });
  ASSERT_TRUE(held.WaitUntilHeld());
  ASSERT_TRUE(words.dirty());

  ipc::ResolveNewWordRequest resolve;
  resolve.surface = "新語";
  resolve.reading = "しんご";
  resolve.action = "confirm";
  const auto reply = other.Dispatch(
      MakeReq(9511, MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(reply);
  const auto parsed = ipc::ParseResolveNewWordResponse(reply->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_TRUE(parsed->ok);
  EXPECT_FALSE(parsed->changed);
  azookey::learning::AutoWordStore saved(words.path(), &plain);
  ASSERT_TRUE(saved.Load());
  EXPECT_EQ(saved.ListByState(azookey::learning::AutoWordState::Confirmed).size(), 1u);
  held.Release();
  EXPECT_TRUE(commit.get());
}

// learning-data-management-spec section 11.1: any request that arrives while a save is stalled
// logs it before the save ends, once for its part without the locks. The engine test covers the
// stage and threshold.
TEST_F(DispatcherTest, ARequestLogsAStalledLearningSaveOncePerSave) {
  using namespace std::chrono_literals;
  const auto log_path = temp_directory.File("stalled.log");
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(options);
  const auto stalled_lines = [&] {
    std::ifstream input(log_path);
    size_t count = 0;
    for (std::string line; std::getline(input, line);)
      count += line.find("learning_save_stalled") != std::string::npos;
    return count;
  };
  azookey::learning::LearningStore local_store(temp_directory.File("stalled.tsv"),
                                               &azookey::learning::test::Crypto());
  azookey::host::EngineConfig engine_config;
  engine_config.learning_flush_every_n = 1;
  engine_config.learning_flush_interval_sec = 1000;
  azookey::host::InferenceEngine local_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                              &local_store, engine_config, &logger);
  local_engine.SetStalledLearningSaveThresholdForTests(0ms);
  azookey::host::Dispatcher target(&local_engine, &scheduler, nullptr, DefaultDispatcherConfig(),
                                   nullptr, nullptr, &logger);
  const auto ping = [&](uint64_t id) {
    return target.Dispatch(MakeReq(id, ipc::MessageType::Ping, ipc::BuildPing({}))).has_value();
  };

  for (size_t save = 1; save <= 2; ++save) {
    SCOPED_TRACE(save);
    std::promise<void> entered;
    std::promise<void> release;
    local_engine.SetBeforeLearningSaveForTests([&](std::chrono::milliseconds) {
      entered.set_value();
      release.get_future().wait();
    });
    auto commit = std::async(std::launch::async, [&] {
      local_engine.CommitObservation("かな", "仮名", 2'000'000'000 + save);
    });
    const bool held = entered.get_future().wait_for(10s) == std::future_status::ready;
    if (held) {
      EXPECT_TRUE(ping(9600));
      EXPECT_EQ(stalled_lines(), save) << "logged before the save ends";
      EXPECT_TRUE(ping(9601));
      EXPECT_EQ(stalled_lines(), save) << "the second request adds nothing";
    }
    release.set_value();
    commit.get();
    local_engine.SetBeforeLearningSaveForTests(nullptr);
    ASSERT_TRUE(held);
    EXPECT_TRUE(ping(9602));
    EXPECT_EQ(stalled_lines(), save) << "no save is running";
  }
}

TEST_F(DispatcherTest, QueryLatencyUsesConfiguredLogDirectory) {
  const auto directory = std::filesystem::path(temp_directory.File("query_logs"));
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { RemovePathNoThrow(path); }
  } cleanup{directory};
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = directory;
  azookey::logging::RuntimeLogger logger(options);
  auto config = DefaultDispatcherConfig();
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, config, nullptr, nullptr,
                                   &logger);

  auto request = MakeReq(101, ipc::MessageType::QueryCandidates, "{");
  request.trace_id = "018fd2c2-2a3e-7c9a-b8e1-7f3a92d4c5e2";
  const auto response = target.Dispatch(request);
  ASSERT_TRUE(response.has_value());
  request.request_id = 102;
  request.trace_id = "private-prompt-text";
  ASSERT_TRUE(target.Dispatch(request).has_value());
  std::string log_text;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path());
    log_text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(log_text.find("\"event\":\"query_latency\""), std::string::npos);
  EXPECT_NE(log_text.find("\"trace_id\":\"018fd2c2-2a3e-7c9a-b8e1-7f3a92d4c5e2\""),
            std::string::npos);
  EXPECT_NE(log_text.find("\"trace_id\":\"***redacted***\""), std::string::npos);
  EXPECT_EQ(log_text.find("private-prompt-text"), std::string::npos);
  EXPECT_NE(log_text.find("\"request_id\":101"), std::string::npos);
}

TEST_F(DispatcherTest, HandshakeTokenValuesNeverReachRuntimeLogOrResponses) {
  const auto directory = std::filesystem::path(temp_directory.File("token_logs"));
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { RemovePathNoThrow(path); }
  } cleanup{directory};
  const auto host_token = ipc::GenerateHandshakeToken();
  const auto wrong_token = ipc::GenerateHandshakeToken();
  ASSERT_TRUE(host_token);
  ASSERT_TRUE(wrong_token);
  ASSERT_NE(*host_token, *wrong_token);

  std::string responses;
  {
    azookey::logging::RuntimeLoggerOptions options;
    options.enabled = true;
    options.component = "host";
    options.logs_directory = directory;
    azookey::logging::RuntimeLogger logger(options);
    auto config = DefaultDispatcherConfig();
    config.handshake_token = *host_token;
    azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, config, nullptr, nullptr,
                                     &logger);

    uint64_t next_id = 200;
    // Every handshake is followed by a query so query_latency is written and the
    // scan below is not vacuously true on an empty log.
    const auto handshake_then_query = [&](const std::string& handshake_payload) {
      const auto handshake =
          target.Dispatch(MakeReq(next_id++, ipc::MessageType::Handshake, handshake_payload));
      ASSERT_TRUE(handshake.has_value());
      responses += handshake->payload_json;
      const auto query =
          target.Dispatch(MakeReq(next_id++, ipc::MessageType::QueryCandidates, "{"));
      ASSERT_TRUE(query.has_value());
      responses += query->payload_json;
    };
    const auto handshake_with = [&](const std::string& token) {
      ipc::HandshakeRequest request;
      request.tip_version = "test";
      request.protocol_version = kProtocolVersion;
      request.handshake_token = token;
      return ipc::BuildHandshakeRequest(request);
    };

    handshake_then_query(handshake_with(*wrong_token));
    handshake_then_query(handshake_with(""));
    handshake_then_query("{\"handshake_token\":\"" + *wrong_token + "\",");
    handshake_then_query("{\"handshake_token\":\"" + *host_token + "\",");
    handshake_then_query(handshake_with(*host_token));
  }

  std::string log_text;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path());
    log_text.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(log_text.find("\"event\":\"query_latency\""), std::string::npos);
  for (const auto& secret : {*host_token, *wrong_token}) {
    EXPECT_EQ(log_text.find(secret), std::string::npos);
    EXPECT_EQ(responses.find(secret), std::string::npos);
  }
}

TEST_F(DispatcherTest, PendingLimitRejectsQueriesWithoutCompletingExistingRequests) {
  constexpr auto limit = azookey::host::RequestScheduler::kMaxPendingRequestsPerClient;
  for (uint64_t id = 1; id <= limit; ++id) {
    ASSERT_NE(scheduler.TrackCancellation(id), nullptr);
  }
  scheduler.MarkLatest(1);
  ipc::QueryCandidatesRequest query;
  query.reading = "test";
  auto response = dispatcher.Dispatch(
      MakeReq(1, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query)));
  ASSERT_TRUE(response.has_value());
  auto parsed = ipc::ParseQueryCandidatesResponse(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->candidates.empty());
  EXPECT_EQ(scheduler.TrackCancellation(limit + 1), nullptr);

  ipc::QueryBatchConversionRequest batch;
  batch.reading = "test";
  response = dispatcher.Dispatch(MakeReq(limit + 1, ipc::MessageType::QueryBatchConversion,
                                         ipc::BuildQueryBatchConversionRequest(batch)));
  ASSERT_TRUE(response.has_value());
  auto parsed_batch = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(parsed_batch.has_value());
  EXPECT_TRUE(parsed_batch->canceled);
  EXPECT_TRUE(scheduler.IsLatest(1));
  EXPECT_EQ(scheduler.TrackCancellation(limit + 1), nullptr);
  const auto predictions = dispatcher.Dispatch(
      MakeReq(limit + 2, ipc::MessageType::QueryPredictions,
              ipc::BuildQueryPredictionsRequest({"にほん", "", "word", std::nullopt, false})));
  ASSERT_TRUE(predictions);
  const auto parsed_predictions = ipc::ParseQueryPredictionsResponse(predictions->payload_json);
  ASSERT_TRUE(parsed_predictions);
  EXPECT_FALSE(parsed_predictions->ok);
  EXPECT_EQ(parsed_predictions->error, "too_many_pending_requests");
  EXPECT_TRUE(scheduler.IsLatest(1));
  scheduler.CompleteRequest(1);
  EXPECT_NE(scheduler.TrackCancellation(limit + 1), nullptr);
}

TEST_F(DispatcherTest, ReverseConvertReturnsKnownReadingAndUnknownSignal) {
  user_dict.Add({"明日", "あした"});
  auto request =
      MakeReq(100, ipc::MessageType::ReverseConvert, ipc::BuildReverseConvertRequest({"明日"}));
  const auto response = dispatcher.Dispatch(request);
  ASSERT_TRUE(response);
  EXPECT_EQ(response->type, ipc::MessageType::ReverseConvert);
  EXPECT_EQ(response->request_id, request.request_id);
  EXPECT_EQ(response->trace_id, request.trace_id);
  const auto parsed = ipc::ParseReverseConvertResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->reading, "あした");
  EXPECT_DOUBLE_EQ(parsed->confidence, 1.0);

  const auto unknown =
      dispatcher.Dispatch(MakeReq(101, ipc::MessageType::ReverseConvert,
                                  ipc::BuildReverseConvertRequest({"存在しない表層形"})));
  ASSERT_TRUE(unknown);
  const auto parsed_unknown = ipc::ParseReverseConvertResponse(unknown->payload_json);
  ASSERT_TRUE(parsed_unknown);
  EXPECT_TRUE(parsed_unknown->reading.empty());
  EXPECT_DOUBLE_EQ(parsed_unknown->confidence, 0.0);
}

// DEV-1486: releases bundle no static layers, so a model-produced surface is
// reverse-converted from the commit that learned it, and kana is its own reading.
TEST_F(DispatcherTest, ReverseConvertFallsBackToLearnedCommitAndKanaSurface) {
  EnableEventPrivacy(dispatcher);
  const auto reverse = [&](uint64_t id, const std::string& surface) {
    const auto response = dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::ReverseConvert, ipc::BuildReverseConvertRequest({surface})));
    EXPECT_TRUE(response);
    return response ? ipc::ParseReverseConvertResponse(response->payload_json) : std::nullopt;
  };
  const auto before = reverse(110, "明日");
  ASSERT_TRUE(before);
  EXPECT_TRUE(before->reading.empty());

  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = "あした";
  commit.chosen = {"明日", "あした", 1.0, "model"};
  commit.timestamp_ms = 1700000000000ULL;
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(111, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(commit))));
  const auto learned = reverse(112, "明日");
  ASSERT_TRUE(learned);
  EXPECT_EQ(learned->reading, "あした");
  EXPECT_DOUBLE_EQ(learned->confidence, 1.0);

  const auto katakana = reverse(113, "アシター");
  ASSERT_TRUE(katakana);
  EXPECT_EQ(katakana->reading, "あしたー");
  const auto hiragana = reverse(114, "あした");
  ASSERT_TRUE(hiragana);
  EXPECT_EQ(hiragana->reading, "あした");
  const auto mixed = reverse(115, "Ashita");
  ASSERT_TRUE(mixed);
  EXPECT_TRUE(mixed->reading.empty());
  EXPECT_DOUBLE_EQ(mixed->confidence, 0.0);
}

// DEV-1974 (sideload-packaging-spec section 6.3): the update download's requests reach the shared
// service, which the Handshake advertises; without one, or before the Handshake, they are refused.
TEST_F(DispatcherTest, UpdateFetchRequestsReachTheServiceTheHandshakeAdvertises) {
  ipc::HandshakeRequest hello;
  hello.tip_version = "0.1.0";
  hello.protocol_version = kProtocolVersion;
  const auto capabilities_of = [&](azookey::host::Dispatcher& d) {
    const auto handshake =
        d.Dispatch(MakeReq(170, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(hello)));
    return ipc::ParseHandshakeResponse(handshake->payload_json)->capabilities;
  };
  const auto parse = [](const std::optional<ipc::Envelope>& response) {
    return ipc::ParseUpdateFetchResponse(response->payload_json);
  };

  const auto without_caps = capabilities_of(dispatcher);
  EXPECT_EQ(std::find(without_caps.begin(), without_caps.end(), "update_fetch"),
            without_caps.end());
  const auto without =
      parse(dispatcher.Dispatch(MakeReq(171, ipc::MessageType::QueryUpdateFetch, "{}")));
  ASSERT_TRUE(without);
  EXPECT_FALSE(without->ok);
  EXPECT_EQ(without->error, "update_unavailable");

  azookey::host::test::ScopedTempDirectory temp;
  azookey::host::UpdateFetchOptions options;
  options.current_version = "1.0.0";
  options.status_path = temp.path() / "update-status.json";
  options.updates_dir = temp.path() / "updates";
  azookey::host::UpdateFetchDependencies dependencies;
  std::atomic<int> network_calls{0};
  dependencies.fetch_text = [&](const azookey::host::HttpTextRequest&) {
    ++network_calls;
    return azookey::host::HttpTextResult{};
  };
  dependencies.download = [&](const azookey::host::HttpDownloadRequest&) {
    ++network_calls;
    return azookey::host::HttpDownloadResult{};
  };
  auto config = DefaultDispatcherConfig();
  config.update_fetch = std::make_shared<azookey::host::UpdateFetchService>(
      std::move(options), std::move(dependencies));
  azookey::host::Dispatcher with_service(&engine, &scheduler, &user_dict, config);
  const auto caps = capabilities_of(with_service);
  EXPECT_NE(std::find(caps.begin(), caps.end(), "update_fetch"), caps.end());

  const auto invalid =
      parse(with_service.Dispatch(MakeReq(172, ipc::MessageType::FetchUpdate, "{}")));
  ASSERT_TRUE(invalid);
  EXPECT_FALSE(invalid->ok);
  EXPECT_EQ(invalid->error, "invalid_request");
  EXPECT_EQ(invalid->state, "idle");
  // No update-status.json records 1.2.3, so nothing reaches the network.
  const auto not_recorded = parse(with_service.Dispatch(
      MakeReq(173, ipc::MessageType::FetchUpdate, ipc::BuildFetchUpdateRequest({"1.2.3"}))));
  ASSERT_TRUE(not_recorded);
  EXPECT_EQ(not_recorded->error, "not_available");
  const auto cancel = parse(with_service.Dispatch(MakeReq(
      174, ipc::MessageType::CancelUpdateFetch, ipc::BuildCancelUpdateFetchRequest({"1.2.3"}))));
  ASSERT_TRUE(cancel);
  EXPECT_EQ(cancel->error, "not_running");
  const auto query =
      parse(with_service.Dispatch(MakeReq(175, ipc::MessageType::QueryUpdateFetch, "{}")));
  ASSERT_TRUE(query);
  EXPECT_TRUE(query->ok);
  EXPECT_EQ(query->state, "idle");
  EXPECT_EQ(network_calls.load(), 0);

  auto token_config = config;
  token_config.handshake_token = std::string(32, 'a');
  azookey::host::Dispatcher token_dispatcher(&engine, &scheduler, &user_dict, token_config);
  for (const auto type : {ipc::MessageType::FetchUpdate, ipc::MessageType::QueryUpdateFetch,
                          ipc::MessageType::CancelUpdateFetch}) {
    const auto before = parse(
        token_dispatcher.Dispatch(MakeReq(176, type, ipc::BuildFetchUpdateRequest({"1.2.3"}))));
    ASSERT_TRUE(before);
    EXPECT_FALSE(before->ok);
    EXPECT_EQ(before->error, "not authenticated");
  }
  config.update_fetch->Shutdown();
}

TEST_F(DispatcherTest, Handshake) {
  ipc::HandshakeRequest req;
  req.tip_version = "0.1.0";
  req.protocol_version = kProtocolVersion;
  req.capabilities = {"cancel"};
  auto env = MakeReq(1, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  EXPECT_EQ(resp->request_id, 1u);
  EXPECT_EQ(resp->type, ipc::MessageType::Handshake);
  auto parsed = ipc::ParseHandshakeResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->accepted);
  EXPECT_EQ(parsed->host_generation_id, "dispatcher-test-generation");
  EXPECT_NE(
      std::find(parsed->capabilities.begin(), parsed->capabilities.end(), "query_live_conversion"),
      parsed->capabilities.end());
  EXPECT_NE(
      std::find(parsed->capabilities.begin(), parsed->capabilities.end(), "query_predictions"),
      parsed->capabilities.end());
  for (const char* capability :
       {"app_profile", "candidate_tag", "list_models", "benchmark_model", "english_candidates",
        "learning_data_management", "commit_correction", "learning_reset", "persona",
        "detect_anomalies", "mixed_english", "raw_keys", "transform_selected_text", "user_dict_pos",
        "user_dict_text_import"}) {
    EXPECT_NE(std::find(parsed->capabilities.begin(), parsed->capabilities.end(), capability),
              parsed->capabilities.end())
        << capability;
  }

  ipc::HandshakeRequest bad = req;
  bad.protocol_version = 999;
  auto env2 = MakeReq(2, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(bad));
  auto resp2 = dispatcher.Dispatch(env2);
  ASSERT_TRUE(resp2.has_value());
  auto parsed2 = ipc::ParseHandshakeResponse(resp2->payload_json);
  ASSERT_TRUE(parsed2.has_value());
  EXPECT_FALSE(parsed2->accepted);
}

TEST_F(DispatcherTest, HandshakeIncludesTipRuntimeSettings) {
  const std::string settings_path = temp_directory.File("azookey_dispatcher_batch_settings.json");
  std::remove(settings_path.c_str());
  {
    std::ofstream out(settings_path);
    ASSERT_TRUE(out.is_open());
    out << "{" << "\"batchRomajiConversion\":true," << "\"batchRomajiPreviewStyle\":\"romaji\","
        << "\"batchConversionMode\":\"neural\"," << "\"batchAutoPunctuation\":true,"
        << "\"numberRewriter\":true," << "\"katakanaRewriter\":true,"
        << "\"dateTimeRewriter\":true," << "\"calculatorRewriter\":true," << "\"maxCandidates\":17"
        << "}";
  }
  azookey::host::SettingsStore settings_store(settings_path);
  settings_store.Load();
  azookey::host::Dispatcher settings_dispatcher(&engine, &scheduler, &user_dict,
                                                DefaultDispatcherConfig(), &settings_store);

  ipc::HandshakeRequest req;
  req.tip_version = "0.1.0";
  req.protocol_version = kProtocolVersion;
  auto resp = settings_dispatcher.Dispatch(
      MakeReq(3, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseHandshakeResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->accepted);
  EXPECT_TRUE(parsed->batch_romaji_conversion);
  EXPECT_EQ(parsed->batch_romaji_preview_style, "romaji");
  EXPECT_EQ(parsed->batch_conversion_mode, "neural");
  EXPECT_TRUE(parsed->batch_auto_punctuation);
  EXPECT_TRUE(parsed->number_rewriter);
  EXPECT_TRUE(parsed->katakana_rewriter);
  EXPECT_TRUE(parsed->date_time_rewriter);
  EXPECT_TRUE(parsed->calculator_rewriter);
  EXPECT_EQ(parsed->max_candidates, 17u);

  std::remove(settings_path.c_str());
}

// DEV-1143: the settings app writes settings.json and only then sends
// UpdateConfig, so a TIP that re-handshakes on the file change must not be
// answered with the values the store loaded before that write. The reply reads
// the file without adopting it, so UpdateConfig still owns the reload.
TEST_F(DispatcherTest, HandshakeAnswersFromSettingsWrittenBeforeUpdateConfig) {
  const std::string settings_path = temp_directory.File("azookey_dispatcher_reread_settings.json");
  std::remove(settings_path.c_str());
  const auto write = [&](const std::string& contents) {
    std::ofstream out(settings_path);
    ASSERT_TRUE(out.is_open());
    out << contents;
  };
  write(R"({"batchConversionMode":"neural","batchAutoPunctuation":false,"maxCandidates":17})");
  azookey::host::SettingsStore settings_store(settings_path);
  settings_store.Load();
  azookey::host::Dispatcher settings_dispatcher(&engine, &scheduler, &user_dict,
                                                DefaultDispatcherConfig(), &settings_store);

  ipc::HandshakeRequest req;
  req.tip_version = "0.1.0";
  req.protocol_version = kProtocolVersion;
  const auto handshake = [&](uint64_t id) {
    auto resp = settings_dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
    return resp ? ipc::ParseHandshakeResponse(resp->payload_json) : std::nullopt;
  };

  auto before = handshake(3);
  ASSERT_TRUE(before.has_value());
  EXPECT_EQ(before->batch_conversion_mode, "neural");
  EXPECT_FALSE(before->batch_auto_punctuation);

  const auto loaded_stamp = std::filesystem::last_write_time(settings_path);
  write(R"({"batchConversionMode":"ai-cleanup","batchAutoPunctuation":true,"maxCandidates":21})");
  // Stamped explicitly so the assertion tests the freshness check rather than
  // how finely the filesystem happens to resolve two writes in a row.
  std::filesystem::last_write_time(settings_path, loaded_stamp + std::chrono::seconds(1));
  auto after = handshake(4);
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->batch_conversion_mode, "ai-cleanup");
  EXPECT_TRUE(after->batch_auto_punctuation);
  EXPECT_EQ(after->max_candidates, 21u);
  EXPECT_EQ(settings_store.settings().batch_conversion_mode, "neural");
  EXPECT_EQ(settings_store.settings().max_candidates, 17);

  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, HandshakeRequiresConfiguredToken) {
  azookey::host::DispatcherConfig config;
  config.host_version = "0.1.0";
  config.protocol_version = kProtocolVersion;
  config.handshake_token = "expected-token";
  azookey::host::Dispatcher token_dispatcher(&engine, &scheduler, &user_dict, config);

  ipc::HandshakeRequest req;
  req.tip_version = "0.1.0";
  req.protocol_version = kProtocolVersion;

  auto missing = token_dispatcher.Dispatch(
      MakeReq(3, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
  ASSERT_TRUE(missing.has_value());
  auto missing_payload = ipc::ParseHandshakeResponse(missing->payload_json);
  ASSERT_TRUE(missing_payload.has_value());
  EXPECT_FALSE(missing_payload->accepted);

  req.handshake_token = "wrong-token";
  auto wrong = token_dispatcher.Dispatch(
      MakeReq(4, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
  ASSERT_TRUE(wrong.has_value());
  auto wrong_payload = ipc::ParseHandshakeResponse(wrong->payload_json);
  ASSERT_TRUE(wrong_payload.has_value());
  EXPECT_FALSE(wrong_payload->accepted);

  req.handshake_token = "expected-token";
  auto matched = token_dispatcher.Dispatch(
      MakeReq(5, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
  ASSERT_TRUE(matched.has_value());
  auto matched_payload = ipc::ParseHandshakeResponse(matched->payload_json);
  ASSERT_TRUE(matched_payload.has_value());
  EXPECT_TRUE(matched_payload->accepted);
}

TEST_F(DispatcherTest, GeneratedTokenFileAuthenticatesHandshake) {
  const auto path =
      std::filesystem::path(temp_directory.File("azookey_dispatcher_generated_token"));
  RemovePathNoThrow(path);
  const auto generated = ipc::GenerateHandshakeToken();
  ASSERT_TRUE(generated);
  ASSERT_TRUE(ipc::PublishHandshakeToken(path, *generated));
  const auto read = ipc::ReadHandshakeTokenFile(path);
  ASSERT_TRUE(read);

  auto config = DefaultDispatcherConfig();
  config.handshake_token = *generated;
  azookey::host::Dispatcher token_dispatcher(&engine, &scheduler, &user_dict, config);
  ipc::HandshakeRequest request;
  request.tip_version = "test";
  request.protocol_version = kProtocolVersion;
  request.handshake_token = *read;
  const auto response = token_dispatcher.Dispatch(
      MakeReq(6, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(request)));
  ASSERT_TRUE(response);
  const auto parsed = ipc::ParseHandshakeResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_TRUE(parsed->accepted);
  RemovePathNoThrow(path);
}

TEST_F(DispatcherTest, TokenConfiguredDispatcherRejectsMessagesBeforeAcceptedHandshake) {
  azookey::host::DispatcherConfig config;
  config.host_version = "0.1.0";
  config.protocol_version = kProtocolVersion;
  config.handshake_token = "expected-token";
  azookey::host::Dispatcher token_dispatcher(&engine, &scheduler, &user_dict, config);

  ipc::AddUserWordRequest add;
  add.word = "azooKey";
  add.ruby = "あずきい";
  // Unauthenticated requests receive a type-appropriate error response (ok=false)
  // rather than nullopt, so blocking clients do not hang on receive.
  auto add_before_handshake = token_dispatcher.Dispatch(
      MakeReq(6, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(add_before_handshake.has_value());
  auto add_before_payload = ipc::ParseAddUserWordResponse(add_before_handshake->payload_json);
  ASSERT_TRUE(add_before_payload.has_value());
  EXPECT_FALSE(add_before_payload->ok);
  EXPECT_TRUE(user_dict.Lookup("あずきい").empty());

  ipc::CommitCorrectionRequest correction;
  correction.kind = std::string(ipc::kCorrectionKindUndo);
  correction.reading = "かんじ";
  correction.rejected_surface = "幹事";
  correction.secure = false;
  correction.learning_allowed = true;
  const auto correction_before_handshake = token_dispatcher.Dispatch(MakeReq(
      7, ipc::MessageType::CommitCorrection, ipc::BuildCommitCorrectionRequest(correction)));
  ASSERT_TRUE(correction_before_handshake.has_value());
  const auto correction_before_payload =
      ipc::ParseCommitObservationResponse(correction_before_handshake->payload_json);
  ASSERT_TRUE(correction_before_payload.has_value());
  EXPECT_FALSE(correction_before_payload->ok);
  EXPECT_EQ(store.size(), 0u);

  // The approval messages say why they refused instead of looking like an
  // empty store.
  auto list_before_handshake =
      token_dispatcher.Dispatch(MakeReq(82, ipc::MessageType::ListNewWordCandidates, "{}"));
  ASSERT_TRUE(list_before_handshake.has_value());
  auto list_before_payload =
      ipc::ParseListNewWordCandidatesResponse(list_before_handshake->payload_json);
  ASSERT_TRUE(list_before_payload.has_value());
  EXPECT_FALSE(list_before_payload->ok);
  EXPECT_EQ(list_before_payload->error, "not_authenticated");
  EXPECT_TRUE(list_before_payload->items.empty());
  ipc::ResolveNewWordRequest resolve;
  resolve.surface = "azooKey";
  resolve.reading = "あずきー";
  resolve.action = "confirm";
  auto resolve_before_handshake = token_dispatcher.Dispatch(
      MakeReq(83, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(resolve_before_handshake.has_value());
  auto resolve_before_payload =
      ipc::ParseResolveNewWordResponse(resolve_before_handshake->payload_json);
  ASSERT_TRUE(resolve_before_payload.has_value());
  EXPECT_FALSE(resolve_before_payload->ok);
  EXPECT_EQ(resolve_before_payload->error, "not_authenticated");

  ipc::HandshakeRequest req;
  req.tip_version = "0.1.0";
  req.protocol_version = kProtocolVersion;
  req.handshake_token = "wrong-token";
  auto wrong = token_dispatcher.Dispatch(
      MakeReq(7, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
  ASSERT_TRUE(wrong.has_value());
  auto wrong_payload = ipc::ParseHandshakeResponse(wrong->payload_json);
  ASSERT_TRUE(wrong_payload.has_value());
  EXPECT_FALSE(wrong_payload->accepted);
  auto add_after_wrong = token_dispatcher.Dispatch(
      MakeReq(8, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(add_after_wrong.has_value());
  EXPECT_FALSE(ipc::ParseAddUserWordResponse(add_after_wrong->payload_json)->ok);
  EXPECT_EQ(ipc::ParseAddUserWordResponse(add_after_wrong->payload_json)->error,
            "not_authenticated");
  ipc::RemoveUserWordRequest remove;
  remove.word = add.word;
  remove.ruby = add.ruby;
  auto remove_after_wrong = token_dispatcher.Dispatch(
      MakeReq(87, ipc::MessageType::RemoveUserWord, ipc::BuildRemoveUserWordRequest(remove)));
  ASSERT_TRUE(remove_after_wrong.has_value());
  auto remove_after_wrong_payload =
      ipc::ParseRemoveUserWordResponse(remove_after_wrong->payload_json);
  ASSERT_TRUE(remove_after_wrong_payload.has_value());
  EXPECT_FALSE(remove_after_wrong_payload->ok);
  EXPECT_EQ(remove_after_wrong_payload->error, "not_authenticated");
  ipc::QueryBatchConversionRequest batch;
  batch.reading = "にほん";
  batch.raw_romaji = "nihon";
  auto batch_after_wrong = token_dispatcher.Dispatch(MakeReq(
      81, ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(batch)));
  ASSERT_TRUE(batch_after_wrong.has_value());
  auto batch_payload = ipc::ParseQueryBatchConversionResponse(batch_after_wrong->payload_json);
  ASSERT_TRUE(batch_payload.has_value());
  EXPECT_EQ(batch_payload->full_surface, "にほん");
  EXPECT_FALSE(batch_payload->partial);
  EXPECT_FALSE(batch_payload->canceled);

  const auto predictions_request =
      MakeReq(85, ipc::MessageType::QueryPredictions,
              ipc::BuildQueryPredictionsRequest({"にほん", "", "word", std::nullopt, false}));
  const auto predictions_before = token_dispatcher.Dispatch(predictions_request);
  ASSERT_TRUE(predictions_before);
  EXPECT_EQ(predictions_before->request_id, predictions_request.request_id);
  const auto predictions_before_payload =
      ipc::ParseQueryPredictionsResponse(predictions_before->payload_json);
  ASSERT_TRUE(predictions_before_payload);
  EXPECT_FALSE(predictions_before_payload->ok);
  EXPECT_EQ(predictions_before_payload->error, "not authenticated");
  EXPECT_TRUE(predictions_before_payload->predictions.empty());
  const auto diagnostics_before =
      token_dispatcher.Dispatch(MakeReq(86, ipc::MessageType::QueryDiagnostics, "{}"));
  ASSERT_TRUE(diagnostics_before.has_value());
  const auto diagnostics_before_payload =
      ipc::ParseQueryDiagnostics(diagnostics_before->payload_json);
  ASSERT_TRUE(diagnostics_before_payload.has_value());
  EXPECT_EQ(diagnostics_before_payload->fallback_state, "healthy");
  EXPECT_EQ(diagnostics_before_payload->last_error, "not authenticated");

  user_dict.Add({"明日", "あした"});
  const auto reverse_request =
      MakeReq(84, ipc::MessageType::ReverseConvert, ipc::BuildReverseConvertRequest({"明日"}));
  const auto reverse_after_wrong = token_dispatcher.Dispatch(reverse_request);
  ASSERT_TRUE(reverse_after_wrong);
  EXPECT_EQ(reverse_after_wrong->type, reverse_request.type);
  EXPECT_EQ(reverse_after_wrong->request_id, reverse_request.request_id);
  EXPECT_EQ(reverse_after_wrong->trace_id, reverse_request.trace_id);
  const auto reverse_before_payload =
      ipc::ParseReverseConvertResponse(reverse_after_wrong->payload_json);
  ASSERT_TRUE(reverse_before_payload);
  EXPECT_TRUE(reverse_before_payload->reading.empty());
  EXPECT_DOUBLE_EQ(reverse_before_payload->confidence, 0.0);

  req.handshake_token = "expected-token";
  auto matched = token_dispatcher.Dispatch(
      MakeReq(9, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
  ASSERT_TRUE(matched.has_value());
  auto matched_payload = ipc::ParseHandshakeResponse(matched->payload_json);
  ASSERT_TRUE(matched_payload.has_value());
  EXPECT_TRUE(matched_payload->accepted);

  const auto predictions_after = token_dispatcher.Dispatch(predictions_request);
  ASSERT_TRUE(predictions_after);
  const auto predictions_after_payload =
      ipc::ParseQueryPredictionsResponse(predictions_after->payload_json);
  ASSERT_TRUE(predictions_after_payload);
  EXPECT_TRUE(predictions_after_payload->ok);
  EXPECT_FALSE(predictions_after_payload->predictions.empty());

  auto add_after_handshake = token_dispatcher.Dispatch(
      MakeReq(10, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(add_after_handshake.has_value());
  auto add_payload = ipc::ParseAddUserWordResponse(add_after_handshake->payload_json);
  ASSERT_TRUE(add_payload.has_value());
  EXPECT_TRUE(add_payload->ok);
  EXPECT_EQ(user_dict.Lookup("あずきい").size(), 1u);

  // AddUserWord reloads the persisted dictionary and drops the in-memory word
  // inserted before the handshake; restore it for the authenticated check.
  user_dict.Add({"明日", "あした"});
  const auto reverse_after_handshake = token_dispatcher.Dispatch(reverse_request);
  ASSERT_TRUE(reverse_after_handshake);
  const auto reverse_after_payload =
      ipc::ParseReverseConvertResponse(reverse_after_handshake->payload_json);
  ASSERT_TRUE(reverse_after_payload);
  EXPECT_EQ(reverse_after_payload->reading, "あした");
  EXPECT_DOUBLE_EQ(reverse_after_payload->confidence, 1.0);
}

TEST_F(DispatcherTest, Ping) {
  ipc::PingPayload p;
  p.nonce = 0xCAFEBABE;
  auto env = MakeReq(10, ipc::MessageType::Ping, ipc::BuildPing(p));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParsePing(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->nonce, 0xCAFEBABEu);
  EXPECT_GT(parsed->t_ms, 0u);
}

TEST_F(DispatcherTest, SharedEnvelopeFixtureDecodesOnHostSide) {
  const auto fixture = azookey::ipc::test::ReadTextFixture("ping-envelope.json");
  const auto request = ipc::Deserialize(fixture);
  ASSERT_TRUE(request.has_value());

  const auto response = dispatcher.Dispatch(*request);
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->request_id, 42u);
  EXPECT_EQ(response->trace_id, "shared-fixture");
  EXPECT_EQ(response->type, ipc::MessageType::Ping);

  const auto payload = ipc::ParsePing(response->payload_json);
  ASSERT_TRUE(payload.has_value());
  EXPECT_EQ(payload->nonce, 4242u);
  EXPECT_GT(payload->t_ms, 0u);
}

TEST_F(DispatcherTest, QueryCandidates) {
  ipc::QueryCandidatesRequest q;
  q.reading = "にほん";
  q.left_context = "";
  q.max_candidates = 10;
  q.live = false;
  auto env = MakeReq(20, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseQueryCandidatesResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_FALSE(parsed->candidates.empty());
  EXPECT_EQ(parsed->candidates.front().surface, "日本");
}

namespace {

// Fixed, score-ordered output so the M48 tests see only the tag boost move it.
class FixedCandidatesConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string& kana,
                                                const azookey::core::ConversionContext&) override {
    if (kana == "てんそるあーるてぃー") return {{"テンソルRT", kana, 1.8}, {"TensorRT", kana, 1.5}};
    if (kana == "おねがい")
      return {
          {"お願いだ", kana, 8.0}, {"お願いします。　", kana, 6.0}, {"お願いだよ！", kana, 5.0}};
    // U+EE01 and U+EE08 are the Private Use characters a broken Zenzai generation leaves behind.
    if (kana == "ぷらいべーと")
      return {{"京\xEE\xB8\x81京", kana, 9.0},
              {"正常", kana, 8.0},
              {"狂\xEE\xB8\x88狂", kana, 7.0},
              {"次点", kana, 6.0}};
    if (kana == "にゅうりょく") {
      azookey::core::Candidate repeated{"New!!!!!!", kana, 9.0};
      azookey::core::Candidate normal{"入力", kana, 8.0};
      azookey::core::Candidate emoji{"入力🏥🏥🏥", kana, 7.0};
      for (auto* candidate : {&repeated, &normal, &emoji})
        candidate->source = azookey::core::CandidateSource::Model;
      return {repeated, normal, emoji};
    }
    azookey::core::Candidate technical{"技術", kana, 5.0};
    technical.tag = azookey::core::CandidateTag::Technical;
    return {{"日本", kana, 10.0}, {"二本", kana, 8.0}, {"Nihon", kana, 6.0}, technical};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }
  std::vector<azookey::core::Candidate> Correct(
      const std::string& kana, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}
};

class AppProfileDispatchTest : public ::testing::Test {
 protected:
  AppProfileDispatchTest()
      : settings_path(temp_directory.File("app_profile.json")),
        engine(std::make_unique<FixedCandidatesConverter>(), nullptr, {}) {}
  ~AppProfileDispatchTest() override { std::remove(settings_path.c_str()); }

  // Writes settings.json and publishes it through UpdateConfig, as the
  // settings app does.
  void ApplySettings(const std::string& json) {
    {
      std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
      ASSERT_TRUE(out.is_open());
      out << json;
    }
    settings_store.emplace(settings_path);
    settings_store->Load();
    dispatcher.emplace(&engine, &scheduler, nullptr, DefaultDispatcherConfig(), &*settings_store);
    ipc::Envelope update;
    update.version = 1;
    update.request_id = 1;
    update.type = ipc::MessageType::UpdateConfig;
    update.payload_json = "{}";
    const auto response = dispatcher->Dispatch(update);
    ASSERT_TRUE(response.has_value());
    const auto parsed = ipc::ParseUpdateConfigResponse(response->payload_json);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_TRUE(parsed->ok);
  }

  std::vector<ipc::CandidateField> Query(std::optional<ipc::AppIdentity> app,
                                         const std::string& reading = "にほん", bool secure = false,
                                         bool learning_allowed = true) {
    ipc::QueryCandidatesRequest q;
    q.reading = reading;
    q.secure = secure;
    q.learning_allowed = learning_allowed;
    q.app = std::move(app);
    ipc::Envelope env;
    env.version = 1;
    env.request_id = ++next_id;
    env.type = ipc::MessageType::QueryCandidates;
    env.payload_json = ipc::BuildQueryCandidatesRequest(q);
    const auto response = dispatcher->Dispatch(env);
    EXPECT_TRUE(response.has_value());
    const auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  }

  // Position of surface, or candidates.size() when absent.
  static size_t IndexOf(const std::vector<ipc::CandidateField>& candidates,
                        const std::string& surface) {
    return static_cast<size_t>(
        std::find_if(candidates.begin(), candidates.end(),
                     [&](const ipc::CandidateField& c) { return c.surface == surface; }) -
        candidates.begin());
  }

  static void ExpectGlobalOrder(const std::vector<ipc::CandidateField>& candidates) {
    ASSERT_LT(IndexOf(candidates, "Nihon"), candidates.size());
    EXPECT_LT(IndexOf(candidates, "日本"), IndexOf(candidates, "二本"));
    EXPECT_LT(IndexOf(candidates, "二本"), IndexOf(candidates, "Nihon"));
  }

  ScopedTempDirectory temp_directory;
  std::string settings_path;
  azookey::host::InferenceEngine engine;
  azookey::host::RequestScheduler scheduler;
  std::optional<azookey::host::SettingsStore> settings_store;
  std::optional<azookey::host::Dispatcher> dispatcher;
  uint64_t next_id = 100;
};

constexpr const char* kCodeProfileSettings =
    R"({"profilesByApp":{"code.exe":{"candidateTagBoosts":{"English":3.0}}}})";

}  // namespace

TEST_F(AppProfileDispatchTest, PrivateUseCandidatesNeverReachQueryCandidatesOrBatchConversion) {
  ApplySettings("{}");
  const auto surfaces_of = [](const auto& candidates) {
    std::vector<std::string> surfaces;
    for (const auto& candidate : candidates) surfaces.push_back(candidate.surface);
    return surfaces;
  };
  const std::vector<std::string> expected{"正常", "次点"};

  EXPECT_EQ(surfaces_of(Query(std::nullopt, "ぷらいべーと")), expected);

  ipc::QueryBatchConversionRequest batch;
  batch.reading = "ぷらいべーと";
  batch.mode = "neural";
  batch.max_candidates = 10;
  ipc::Envelope env;
  env.version = 1;
  env.request_id = ++next_id;
  env.type = ipc::MessageType::QueryBatchConversion;
  env.payload_json = ipc::BuildQueryBatchConversionRequest(batch);
  const auto response = dispatcher->Dispatch(env);
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed->segments.size(), 1u);
  EXPECT_EQ(surfaces_of(parsed->segments.front().candidates), expected);
  EXPECT_EQ(parsed->full_surface, "正常");
}

TEST_F(AppProfileDispatchTest,
       RepeatedUnitModelCandidatesNeverReachQueryCandidatesOrBatchConversion) {
  ApplySettings("{}");
  const auto surfaces_of = [](const auto& candidates) {
    std::vector<std::string> surfaces;
    for (const auto& candidate : candidates) surfaces.push_back(candidate.surface);
    return surfaces;
  };
  const std::vector<std::string> expected{"入力"};

  EXPECT_EQ(surfaces_of(Query(std::nullopt, "にゅうりょく")), expected);

  ipc::QueryBatchConversionRequest batch;
  batch.reading = "にゅうりょく";
  batch.mode = "neural";
  batch.max_candidates = 10;
  ipc::Envelope env;
  env.version = 1;
  env.request_id = ++next_id;
  env.type = ipc::MessageType::QueryBatchConversion;
  env.payload_json = ipc::BuildQueryBatchConversionRequest(batch);
  const auto response = dispatcher->Dispatch(env);
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed->segments.size(), 1u);
  EXPECT_EQ(surfaces_of(parsed->segments.front().candidates), expected);
}

TEST_F(AppProfileDispatchTest, CandidateTagBoostsReorderCandidatesForTheMatchingApp) {
  ApplySettings(kCodeProfileSettings);
  const auto boosted = Query(ipc::AppIdentity{"Code.exe", "Chrome_WidgetWin_1"});
  ASSERT_LT(IndexOf(boosted, "Nihon"), boosted.size());
  // 6.0 x 3.0 overtakes 10.0; the untagged candidates keep their order.
  EXPECT_LT(IndexOf(boosted, "Nihon"), IndexOf(boosted, "日本"));
  EXPECT_LT(IndexOf(boosted, "日本"), IndexOf(boosted, "二本"));
  EXPECT_EQ(boosted[IndexOf(boosted, "Nihon")].tag,
            static_cast<uint8_t>(azookey::core::CandidateTag::English));
}

// DEV-2635, app-profile-spec section 3.1: the Host answers a secure or learning-denied request as
// one that names no app, even when a client sends the name.
TEST_F(AppProfileDispatchTest, SecureAndLearningDeniedQueriesGetNoProfileNotEvenTheDefaultOne) {
  ApplySettings(R"({"profilesByApp":{"code.exe":{"candidateTagBoosts":{"English":3.0}},)"
                R"("default":{"candidateTagBoosts":{"English":2.0}}}})");
  for (const char* process : {"Code.exe", "notepad.exe"}) {
    SCOPED_TRACE(process);
    const ipc::AppIdentity app{process, ""};
    const auto boosted = Query(app);
    ASSERT_LT(IndexOf(boosted, "Nihon"), boosted.size());
    EXPECT_LT(IndexOf(boosted, "Nihon"), IndexOf(boosted, "日本"));
    ExpectGlobalOrder(Query(app, "にほん", true, true));
    ExpectGlobalOrder(Query(app, "にほん", false, false));
    ExpectGlobalOrder(Query(app, "にほん", true, false));
  }
}

TEST_F(AppProfileDispatchTest, CodeProfileBoostsDictionaryTechnicalInsteadOfEnglish) {
  ASSERT_TRUE(engine.LoadDictionaryLayer(
      azookey::learning::LayerId::TechnicalTerms,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "profile" / "technical_terms.azdic", true));
  ApplySettings(R"({"profilesByApp":{"code.exe":{"style":"technical",)"
                R"("candidateTagBoosts":{"English":3.0}}}})");
  const auto global = Query(std::nullopt, "てんそるあーるてぃー");
  ASSERT_LT(IndexOf(global, "TensorRT"), global.size());
  EXPECT_LT(IndexOf(global, "テンソルRT"), IndexOf(global, "TensorRT"));
  // The converter's higher dictionary duplicate score survives the merge,
  // but its absent tag is filled from the real .azdic category.
  EXPECT_EQ(global[IndexOf(global, "TensorRT")].tag,
            static_cast<uint8_t>(azookey::core::CandidateTag::Technical));
  EXPECT_DOUBLE_EQ(global[IndexOf(global, "TensorRT")].score, 1.5);

  const auto code = Query(ipc::AppIdentity{"Code.exe", ""}, "てんそるあーるてぃー");
  ASSERT_LT(IndexOf(code, "TensorRT"), code.size());
  EXPECT_LT(IndexOf(code, "TensorRT"), IndexOf(code, "テンソルRT"));
  EXPECT_DOUBLE_EQ(code[IndexOf(code, "TensorRT")].score, 1.5 * 1.5);
  const auto other = Query(ipc::AppIdentity{"notepad.exe", ""}, "てんそるあーるてぃー");
  EXPECT_LT(IndexOf(other, "テンソルRT"), IndexOf(other, "TensorRT"));
}

TEST_F(AppProfileDispatchTest, OutlookProfileBoostsSuffixTaggedPoliteCandidatesOnce) {
  ApplySettings(R"({"profilesByApp":{"outlook.exe":{"style":"polite",)"
                R"("candidateTagBoosts":{"Polite":1.4}}}})");
  for (const auto app :
       {std::optional<ipc::AppIdentity>{}, std::optional<ipc::AppIdentity>{{"notepad.exe", ""}}}) {
    const auto global = Query(app, "おねがい");
    ASSERT_EQ(global.size(), 3U);
    EXPECT_EQ(global[0].surface, "お願いだ");
    EXPECT_EQ(global[1].surface, "お願いします。　");
    EXPECT_EQ(global[2].surface, "お願いだよ！");
    EXPECT_EQ(global[1].tag, static_cast<uint8_t>(azookey::core::CandidateTag::Polite));
    EXPECT_EQ(global[2].tag, static_cast<uint8_t>(azookey::core::CandidateTag::Casual));
    EXPECT_DOUBLE_EQ(global[1].score, 6.0);
    EXPECT_DOUBLE_EQ(global[2].score, 5.0);
  }
  const auto outlook = Query(ipc::AppIdentity{"OUTLOOK.EXE", ""}, "おねがい");
  ASSERT_EQ(outlook.size(), 3U);
  EXPECT_EQ(outlook[0].surface, "お願いします。　");
  EXPECT_EQ(outlook[0].tag, static_cast<uint8_t>(azookey::core::CandidateTag::Polite));
  EXPECT_DOUBLE_EQ(outlook[0].score, 6.0 * 1.5);  // max(implicit 1.5, explicit 1.4), once.
  EXPECT_EQ(outlook[1].surface, "お願いだ");
  EXPECT_EQ(outlook[2].surface, "お願いだよ！");
  EXPECT_DOUBLE_EQ(outlook[2].score, 5.0);
}

TEST_F(AppProfileDispatchTest, RequestsWithoutAppKeepTheGlobalOrder) {
  ApplySettings(kCodeProfileSettings);
  ExpectGlobalOrder(Query(std::nullopt));
  ExpectGlobalOrder(Query(ipc::AppIdentity{"notepad.exe", "Notepad"}));
}

TEST_F(AppProfileDispatchTest, TheDefaultProfileDoesNotApplyWithoutAResolvedApp) {
  ApplySettings(R"({"profilesByApp":{"default":{"candidateTagBoosts":{"English":3.0}}}})");
  ExpectGlobalOrder(Query(std::nullopt));
  ExpectGlobalOrder(Query(ipc::AppIdentity{"", "Chrome_WidgetWin_1"}));
  // A resolved app with no profile of its own does get the default profile.
  const auto resolved = Query(ipc::AppIdentity{"notepad.exe", ""});
  EXPECT_LT(IndexOf(resolved, "Nihon"), IndexOf(resolved, "日本"));
}

TEST_F(AppProfileDispatchTest, InvalidProfileValuesFallBackWithoutFailingTheQuery) {
  ApplySettings(
      R"({"profilesByApp":{"code.exe":{"candidateTagBoosts":{"English":"high","Unknown":2.0},)"
      R"("style":"shouting"},"bad.exe":7}})");
  ExpectGlobalOrder(Query(ipc::AppIdentity{"code.exe", ""}));
  ExpectGlobalOrder(Query(ipc::AppIdentity{"bad.exe", ""}));
}

TEST_F(DispatcherTest, QueryCandidatesAddsEnglishCandidatesOnlyWhenAsked) {
  const auto query = [&](uint64_t id, bool english) {
    ipc::QueryCandidatesRequest q;
    q.reading = "にほん";
    q.raw_romaji = "nihon";
    q.english_candidates = english;
    q.secure = false;
    const auto resp = dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q)));
    EXPECT_TRUE(resp.has_value());
    const auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  };
  constexpr auto kEnglish = static_cast<uint8_t>(azookey::core::CandidateTag::English);
  const auto has_english = [&](const std::vector<ipc::CandidateField>& candidates) {
    return std::any_of(candidates.begin(), candidates.end(),
                       [&](const auto& c) { return c.tag == kEnglish; });
  };
  // Older TIPs (no english_candidates) see exactly what they saw before.
  EXPECT_FALSE(has_english(query(901, false)));

  const auto with = query(902, true);
  ASSERT_FALSE(with.empty());
  EXPECT_EQ(with.front().surface, "日本");  // English never takes the first slot.
  std::vector<std::string> english;
  for (const auto& c : with) {
    if (c.tag != kEnglish) continue;
    english.push_back(c.surface);
    EXPECT_EQ(c.reading, "nihon");
    EXPECT_EQ(c.source, "heuristic");
  }
  EXPECT_EQ(english, (std::vector<std::string>{"nihon", "Nihon", "NIHON"}));

  // inlineEnglishDictionary on but no file: the baseline forms still come.
  auto config = engine.config();
  config.english.dictionary_enabled = true;
  config.english.dictionary_path =
      temp_directory.File("azookey_dispatcher_missing_english_words.tsv");
  std::remove(config.english.dictionary_path.c_str());
  engine.ApplyConfig(config);
  std::vector<std::string> without_dictionary;
  for (const auto& c : query(903, true)) {
    if (c.tag == kEnglish) without_dictionary.push_back(c.surface);
  }
  EXPECT_EQ(without_dictionary, english);
}

TEST_F(DispatcherTest, SecureCandidateLiveAndBatchRequestsNeverCallTinyReranker) {
  using namespace std::chrono_literals;
  EnableEventPrivacy(dispatcher);
  auto config = engine.config();
  config.tiny_reranker.enabled = true;
  const auto path = temp_directory.path() / "tiny.onnx";
  std::ofstream(path).put('x');
  config.tiny_reranker.model_path = azookey::core::PathToUtf8(path);
  engine.ApplyConfig(config);
  auto forwards = std::make_shared<std::atomic<int>>(0);
  auto mock = std::make_shared<azookey::reranker::test::MockTinyRerankerRuntime>(
      [forwards](auto rows, const auto&) {
        ++*forwards;
        return std::vector<float>(rows.size(), 1.0f);
      });
  int loads = 0;
  engine.SetTinyRerankerRuntimeFactoryForTests(
      [&](const auto&) {
        ++loads;
        return mock;
      },
      2s);

  ipc::QueryCandidatesRequest candidates;
  candidates.reading = "にほん";
  ipc::QueryLiveConversionRequest live{"にほん", ""};
  ipc::QueryBatchConversionRequest batch;
  batch.reading = "にほん";
  candidates.secure = true;
  live.secure = true;
  batch.secure = true;
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(9010, ipc::MessageType::QueryCandidates,
                                          ipc::BuildQueryCandidatesRequest(candidates))));
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(9011, ipc::MessageType::QueryLiveConversion,
                                          ipc::BuildQueryLiveConversionRequest(live))));
  const auto query_batch = [&](uint64_t id) {
    const auto response = dispatcher.Dispatch(MakeReq(
        id, ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(batch)));
    ASSERT_TRUE(response.has_value());
    const auto parsed = ipc::ParseQueryBatchConversionResponse(response->payload_json);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->segments.size(), 1u);
    EXPECT_FALSE(parsed->segments.front().candidates.empty());
  };
  query_batch(9012);
  EXPECT_EQ(loads, 0);
  EXPECT_EQ(forwards->load(), 0);
  ASSERT_TRUE(engine.WaitForTinyRerankerLoad(10s));
  candidates.secure = false;
  live.secure = false;
  batch.secure = false;
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(9013, ipc::MessageType::QueryCandidates,
                                          ipc::BuildQueryCandidatesRequest(candidates))));
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(9014, ipc::MessageType::QueryLiveConversion,
                                          ipc::BuildQueryLiveConversionRequest(live))));
  EXPECT_EQ(loads, 1);
  EXPECT_EQ(forwards->load(), 2);
  query_batch(9015);
  EXPECT_EQ(forwards->load(), 3);
  engine.SetTinyRerankerPrivacyMode(true);
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(9016, ipc::MessageType::QueryCandidates,
                                          ipc::BuildQueryCandidatesRequest(candidates))));
  EXPECT_EQ(forwards->load(), 3);
}

TEST_F(DispatcherTest, SecureCandidateAndBatchRequestsSkipNll) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The mock Zenzai converter requires the probe-only build.";
  }
  const auto settings_path = temp_directory.File("nll_privacy_settings.json");
  const auto log_path = temp_directory.File("nll_privacy.jsonl");
  azookey::host::SettingsStore nll_settings(settings_path);
  const auto load_privacy = [&](const char* settings_json) {
    std::ofstream(settings_path, std::ios::binary | std::ios::trunc) << settings_json;
    ASSERT_EQ(nll_settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  };
  load_privacy(R"({"privacy":{"mode":"normal"}})");

  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::host::EngineConfig engine_config;
  engine_config.nll.enabled = true;
  azookey::host::InferenceEngine nll_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                            nullptr, engine_config, &logger);
  azookey::host::Dispatcher target(&nll_engine, &scheduler, nullptr, DefaultDispatcherConfig(),
                                   &nll_settings);
  azookey::host::ModelLoadOptions model_options;
  model_options.path = temp_directory.File("nll_privacy.gguf");
  WriteMinimalGguf(model_options.path);
  EnableMockZenzaiCandidatesForTests(model_options);
  ASSERT_TRUE(nll_engine.LoadModelWithResult(model_options).ok);

  int calls = 0;
  nll_engine.SetNllRerankForTests([&](std::vector<azookey::core::Candidate>&) {
    ++calls;
    return azookey::host::NllOutcome{"no_target"};
  });
  uint64_t request_id = 0;
  const auto query = [&](bool secure) {
    ipc::QueryCandidatesRequest candidates;
    candidates.reading = "にほんご";
    candidates.secure = secure;
    const auto response = target.Dispatch(MakeReq(++request_id, ipc::MessageType::QueryCandidates,
                                                  ipc::BuildQueryCandidatesRequest(candidates)));
    ASSERT_TRUE(response);
    const auto parsed = ipc::ParseQueryCandidatesResponse(response->payload_json);
    ASSERT_TRUE(parsed);
    EXPECT_FALSE(parsed->candidates.empty());
  };
  const auto batch = [&](bool secure) {
    ipc::QueryBatchConversionRequest request;
    request.reading = "にほんご";
    request.secure = secure;
    const auto response =
        target.Dispatch(MakeReq(++request_id, ipc::MessageType::QueryBatchConversion,
                                ipc::BuildQueryBatchConversionRequest(request)));
    ASSERT_TRUE(response);
    const auto parsed = ipc::ParseQueryBatchConversionResponse(response->payload_json);
    ASSERT_TRUE(parsed);
    ASSERT_EQ(parsed->segments.size(), 1u);
    EXPECT_FALSE(parsed->segments.front().candidates.empty());
  };

  query(false);
  batch(false);
  EXPECT_EQ(calls, 2);
  query(true);
  batch(true);
  EXPECT_EQ(calls, 2);
  load_privacy(R"({"privacy":{"mode":"secure"}})");
  query(false);
  batch(false);
  EXPECT_EQ(calls, 2);
  load_privacy(R"({"privacy":{"mode":"normal"}})");
  query(false);
  EXPECT_EQ(calls, 3);

  std::ifstream log(log_path);
  ASSERT_TRUE(log.is_open());
  int skips = 0;
  for (std::string line; std::getline(log, line);) {
    if (line.find("\"event\":\"nll_rerank\"") == std::string::npos ||
        line.find("\"reason\":\"secure_mode\"") == std::string::npos)
      continue;
    ++skips;
    EXPECT_NE(line.find("\"nll_targets\":0"), std::string::npos);
    EXPECT_NE(line.find("\"nll_applied\":0"), std::string::npos);
    EXPECT_EQ(line.find("\"reading\""), std::string::npos);
    EXPECT_EQ(line.find("\"surface\""), std::string::npos);
    EXPECT_EQ(line.find("にほんご"), std::string::npos);
  }
  EXPECT_EQ(skips, 4);
}

// DEV-1689 (M60 spec sections 4.1 and 6.2): the romaji is the user's input, so
// a secure request never turns it into English candidates, even when the TIP
// sends it.
TEST_F(DispatcherTest, SecureQueryCandidatesIgnoresRawRomaji) {
  const auto query = [&](uint64_t id, std::optional<bool> secure) {
    std::string payload;
    if (secure) {
      ipc::QueryCandidatesRequest q;
      q.reading = "にほん";
      q.raw_romaji = "nihon";
      q.english_candidates = true;
      q.secure = *secure;
      payload = ipc::BuildQueryCandidatesRequest(q);
    } else {
      // An absent flag parses as secure (Payloads.h).
      payload = R"({"reading":"にほん","raw_romaji":"nihon","english_candidates":true})";
    }
    const auto resp = dispatcher.Dispatch(MakeReq(id, ipc::MessageType::QueryCandidates, payload));
    EXPECT_TRUE(resp.has_value());
    const auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  };
  constexpr auto kEnglish = static_cast<uint8_t>(azookey::core::CandidateTag::English);
  const auto english_count = [&](const std::vector<ipc::CandidateField>& candidates) {
    return std::count_if(candidates.begin(), candidates.end(),
                         [&](const auto& c) { return c.tag == kEnglish; });
  };
  const auto insecure = query(911, false);
  EXPECT_EQ(english_count(insecure), 3);
  for (const auto& [id, secure] :
       {std::pair{912ull, std::optional<bool>{true}}, std::pair{913ull, std::optional<bool>{}}}) {
    const auto candidates = query(id, secure);
    ASSERT_FALSE(candidates.empty()) << id;
    EXPECT_EQ(candidates.front().surface, "日本") << id;
    EXPECT_EQ(english_count(candidates), 0) << id;
    // The kana candidates are what the insecure request got without English.
    std::vector<std::string> kana;
    for (const auto& c : insecure)
      if (c.tag != kEnglish) kana.push_back(c.surface);
    std::vector<std::string> surfaces;
    for (const auto& c : candidates) surfaces.push_back(c.surface);
    EXPECT_EQ(surfaces, kana) << id;
  }
}

// M63-A (docs/mixed-english-auto-conversion-spec.md sections 8.2, 9 and 10).
class MixedEnglishDispatchTest : public DispatcherTest {
 protected:
  void SetUp() override {
    const auto path = temp_directory.File("azookey_dispatcher_mixed_english_words.tsv");
    {
      std::ofstream out(path, std::ios::binary);
      out << "GitHub\t900\ngithub\t100\nkite\t500\nTensorRT\t300\npush\t400\n";
    }
    auto config = engine.config();
    config.english.dictionary_enabled = true;
    config.english.dictionary_path = path;
    engine.ApplyConfig(config);
  }

  ipc::QueryCandidatesRequest Request(const std::string& reading, const std::string& raw,
                                      bool mixed) {
    ipc::QueryCandidatesRequest q;
    q.reading = reading;
    q.raw_romaji = raw;
    q.english_candidates = true;
    q.mixed_english = mixed;
    q.secure = false;
    return q;
  }

  std::vector<ipc::CandidateField> Query(uint64_t id, const ipc::QueryCandidatesRequest& q) {
    const auto resp = dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q)));
    EXPECT_TRUE(resp.has_value());
    const auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  }

  std::optional<ipc::QueryLiveConversionResponse> Live(uint64_t id,
                                                       const ipc::QueryLiveConversionRequest& q) {
    const auto resp = dispatcher.Dispatch(MakeReq(id, ipc::MessageType::QueryLiveConversion,
                                                  ipc::BuildQueryLiveConversionRequest(q)));
    EXPECT_TRUE(resp.has_value());
    return resp ? ipc::ParseQueryLiveConversionResponse(resp->payload_json) : std::nullopt;
  }

  static std::vector<std::string> Surfaces(const std::vector<ipc::CandidateField>& candidates) {
    std::vector<std::string> surfaces;
    for (const auto& c : candidates) surfaces.push_back(c.surface);
    return surfaces;
  }

  static constexpr auto kEnglish = static_cast<uint8_t>(azookey::core::CandidateTag::English);
};

TEST_F(MixedEnglishDispatchTest, SureWordTakesTheFirstCandidateWithItsSegment) {
  const auto candidates = Query(1301, Request("ぎてゅb", "github", true));
  ASSERT_GE(candidates.size(), 2u);
  EXPECT_EQ(candidates[0].surface, "GitHub");
  EXPECT_EQ(candidates[0].tag, kEnglish);
  EXPECT_EQ(candidates[0].reading, "github");
  ASSERT_EQ(candidates[0].segments.size(), 1u);
  const auto& segment = candidates[0].segments.front();
  EXPECT_EQ(segment.start_char, 0u);
  EXPECT_EQ(segment.end_char, 6u);
  EXPECT_EQ(segment.surface, "GitHub");
  EXPECT_EQ(segment.reading, "github");
  EXPECT_EQ(segment.tag, kEnglish);
  // The Japanese conversion follows, and GitHub appears once.
  EXPECT_NE(candidates[1].tag, kEnglish);
  const auto surfaces = Surfaces(candidates);
  EXPECT_EQ(std::count(surfaces.begin(), surfaces.end(), "GitHub"), 1);
  // Section 9.2: no other candidate carries segments.
  for (size_t i = 1; i < candidates.size(); ++i)
    EXPECT_TRUE(candidates[i].segments.empty()) << candidates[i].surface;

  // A candidate of another tag with the same surface (a technical term) is not
  // the M60 form and keeps its place.
  ASSERT_TRUE(engine.LoadDictionaryLayer(
      azookey::learning::LayerId::TechnicalTerms,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "profile" / "technical_terms.azdic", true));
  const auto technical = Query(1303, Request("てんそるあーるてぃー", "tensorrt", true));
  ASSERT_FALSE(technical.empty());
  EXPECT_EQ(technical[0].surface, "TensorRT");
  EXPECT_EQ(technical[0].tag, kEnglish);
  size_t english_tensorrt = 0;
  size_t other_tensorrt = 0;
  for (const auto& c : technical) {
    if (c.surface != "TensorRT") continue;
    ++(c.tag == kEnglish ? english_tensorrt : other_tensorrt);
  }
  EXPECT_EQ(english_tensorrt, 1u);
  EXPECT_EQ(other_tensorrt, 1u);

  // A Shift capital first is sure too, and keeps the keystrokes.
  const auto shifted = Query(1302, Request("きて", "Kite", true));
  ASSERT_FALSE(shifted.empty());
  EXPECT_EQ(shifted[0].surface, "Kite");
  EXPECT_EQ(shifted[0].segments.size(), 1u);
}

TEST_F(MixedEnglishDispatchTest, RomajiReadableWordIsTheSecondCandidate) {
  const auto candidates = Query(1311, Request("きて", "kite", true));
  ASSERT_GE(candidates.size(), 2u);
  EXPECT_NE(candidates[0].tag, kEnglish);
  EXPECT_EQ(candidates[1].surface, "kite");
  EXPECT_EQ(candidates[1].tag, kEnglish);
  for (const auto& c : candidates) EXPECT_TRUE(c.segments.empty()) << c.surface;
  const auto surfaces = Surfaces(candidates);
  EXPECT_EQ(std::count(surfaces.begin(), surfaces.end(), "kite"), 1);
}

// Off, secure, without the M60 flag or out of bounds: exactly the M60 result.
TEST_F(MixedEnglishDispatchTest, OffSecureAndOutOfBoundsKeepTheM60Order) {
  const auto off = Query(1321, Request("ぎてゅb", "github", false));
  ASSERT_FALSE(off.empty());
  EXPECT_NE(off[0].surface, "GitHub");
  for (const auto& c : off) EXPECT_TRUE(c.segments.empty()) << c.surface;

  auto secure = Request("ぎてゅb", "github", true);
  secure.secure = true;
  const auto secure_result = Query(1322, secure);
  for (const auto& c : secure_result) EXPECT_NE(c.tag, kEnglish) << c.surface;

  auto without_m60 = Request("ぎてゅb", "github", true);
  without_m60.english_candidates = false;
  for (const auto& c : Query(1323, without_m60)) EXPECT_NE(c.tag, kEnglish) << c.surface;

  // Section 10: over 64 characters is handled as M63 off, even for a Shift
  // capital first that would otherwise be a sure word.
  const std::string long_raw = "G" + std::string(64, 'q');
  EXPECT_EQ(Surfaces(Query(1324, Request("q", long_raw, true))),
            Surfaces(Query(1325, Request("q", long_raw, false))));

  // The live (per-key) query never carries M63.
  auto live = Request("ぎてゅb", "github", true);
  live.live = true;
  auto live_off = live;
  live_off.mixed_english = false;
  EXPECT_EQ(Surfaces(Query(1326, live)), Surfaces(Query(1327, live_off)));
}

// M35 auto_replace converts the Japanese candidates from the corrected reading,
// so the response keeps reporting it with the English first candidate; the
// TIP pairs those candidates with that reading (M35 contract). The English
// candidate keeps the raw romaji as its reading (M60 section 6.4).
TEST_F(MixedEnglishDispatchTest, CorrectedReadingStaysWithTheJapaneseCandidates) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_mixed_english_typo.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  auto config = engine.config();
  config.typo_correction_mode = "auto_replace";
  config.typo_min_count = 2;
  engine.ApplyConfig(config);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);

  const auto response = [&](uint64_t id, bool mixed) {
    const auto resp = dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates,
                ipc::BuildQueryCandidatesRequest(Request("こんちには", "Konchiniha", mixed))));
    EXPECT_TRUE(resp.has_value());
    auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed.value_or(ipc::QueryCandidatesResponse{});
  };
  const auto off = response(1341, false);
  const auto on = response(1342, true);
  ASSERT_EQ(off.corrected_reading, "こんにちは");
  EXPECT_EQ(on.corrected_reading, off.corrected_reading);
  ASSERT_FALSE(on.candidates.empty());
  EXPECT_EQ(on.candidates[0].surface, "Konchiniha");
  EXPECT_EQ(on.candidates[0].reading, "Konchiniha");
  // The Japanese candidates are the ones M63 off returns for that reading.
  std::vector<std::string> japanese_on;
  for (const auto& c : on.candidates)
    if (c.tag != kEnglish) japanese_on.push_back(c.surface);
  std::vector<std::string> japanese_off;
  for (const auto& c : off.candidates)
    if (c.tag != kEnglish) japanese_off.push_back(c.surface);
  EXPECT_EQ(japanese_on, japanese_off);

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

// M63-B (mixed-english-auto-conversion-spec sections 8.1 and 11): turning the
// sure word down records a negative observation of its key, which lowers the
// word until English typed without capitals lifts it.
class MixedEnglishLearningTest : public MixedEnglishDispatchTest {
 protected:
  void SetUp() override {
    MixedEnglishDispatchTest::SetUp();
    engine.SetEnglishLearningStore(&english_store);
    EnableEventPrivacy(dispatcher);
  }
  void TearDown() override { engine.SetEnglishLearningStore(nullptr); }

  bool Commit(uint64_t id, const std::string& reading, const ipc::CandidateField& chosen,
              const std::vector<ipc::CandidateField>& shown, bool secure = false,
              bool learning_allowed = true) {
    ipc::CommitObservationRequest commit;
    commit.secure = secure;
    commit.learning_allowed = learning_allowed;
    commit.reading = reading;
    commit.chosen = chosen;
    commit.shown = shown;
    commit.observation_id = "mixed-learning-" + std::to_string(id);
    const auto response = dispatcher.Dispatch(MakeReq(id, ipc::MessageType::CommitObservation,
                                                      ipc::BuildCommitObservationRequest(commit)));
    const auto parsed =
        response ? ipc::ParseCommitObservationResponse(response->payload_json) : std::nullopt;
    return parsed && parsed->ok;
  }

  // Forget zeroes the row; Save drops it.
  bool Negative(const std::string& key) { return engine.IsEnglishSuppressed(key); }

  static ipc::CandidateField English(const std::string& surface, const std::string& reading,
                                     bool with_segment) {
    ipc::CandidateField field;
    field.surface = surface;
    field.reading = reading;
    field.source = "heuristic";
    field.tag = kEnglish;
    if (with_segment) {
      ipc::LiveSegment segment;
      segment.end_char = static_cast<uint32_t>(surface.size());
      segment.surface = surface;
      segment.reading = reading;
      segment.tag = kEnglish;
      field.segments = {segment};
    }
    return field;
  }

  azookey::learning::LearningStore english_store{temp_directory.File("english_learning.tsv"),
                                                 &azookey::learning::test::Crypto()};
};

TEST_F(MixedEnglishLearningTest, TurningTheSureWordDownLowersItUntilEnglishLiftsIt) {
  const auto before = Query(1501, Request("ぎてゅb", "github", true));
  ASSERT_GE(before.size(), 2u);
  ASSERT_EQ(before[0].surface, "GitHub");
  ASSERT_FALSE(before[0].segments.empty());
  ASSERT_TRUE(Commit(1502, "ぎてゅb", before[1], before));
  EXPECT_TRUE(Negative("github"));
  // One row however often it is turned down.
  ASSERT_TRUE(Commit(1503, "ぎてゅb", before[1], before));
  EXPECT_EQ(english_store.size(), 1u);

  // Section 8.1: low confidence now, so the Japanese conversion leads and the
  // word is the second candidate; the live conversion stays Japanese.
  const auto lowered = Query(1504, Request("ぎてゅb", "github", true));
  ASSERT_GE(lowered.size(), 2u);
  EXPECT_NE(lowered[0].tag, kEnglish);
  EXPECT_EQ(lowered[1].surface, "GitHub");
  ipc::QueryLiveConversionRequest live{"ぎてゅb", ""};
  live.raw_romaji = "github";
  live.mixed_english = true;
  live.secure = false;
  const auto live_lowered = Live(1505, live);
  ASSERT_TRUE(live_lowered);
  EXPECT_NE(live_lowered->surface, "GitHub");
  // A Shift capital is the user's own casing: still sure.
  EXPECT_EQ(Query(1506, Request("ぎてゅb", "Github", true))[0].surface, "Github");

  // English committed with a capital leaves the observation; without one, it
  // lifts it.
  ASSERT_TRUE(Commit(1507, "Github", English("Github", "Github", false), {}));
  EXPECT_TRUE(Negative("github"));
  ASSERT_TRUE(Commit(1508, "github", English("GitHub", "github", false), {}));
  EXPECT_FALSE(Negative("github"));
  EXPECT_EQ(Query(1509, Request("ぎてゅb", "github", true))[0].surface, "GitHub");

  // The whole store's reset erases it too.
  ASSERT_TRUE(Commit(1510, "ぎてゅb", before[1], before));
  ASSERT_TRUE(Negative("github"));
  ASSERT_EQ(engine.ResetLearningStore(azookey::host::LearningDataStore::Learning),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  EXPECT_FALSE(engine.IsEnglishSuppressed("github"));
}

// The per-key suppression lookup never waits while a commit holds the English
// channel lock: it answers as the last lookup or record did, and a forget from
// the learning data management drops that answer.
TEST_F(MixedEnglishLearningTest, SuppressionUnderContentionFollowsTheLastAnswerAndForget) {
  const auto contended = [&] {
    bool suppressed = false;
    engine.HoldEnglishLockForTests([&] {
      std::thread lookup([&] { suppressed = engine.IsEnglishSuppressed("github"); });
      lookup.join();
    });
    return suppressed;
  };
  const auto before = Query(1541, Request("ぎてゅb", "github", true));
  ASSERT_GE(before.size(), 2u);
  ASSERT_TRUE(Commit(1542, "ぎてゅb", before[1], before));
  EXPECT_TRUE(contended());

  const auto page =
      engine.ListLearningEntries(azookey::host::LearningDataStore::Learning, "github", 0, 10);
  const auto entry = std::find_if(page.entries.begin(), page.entries.end(), [](const auto& e) {
    return e.reading == azookey::host::EnglishNegativeObservationReading("github");
  });
  ASSERT_NE(entry, page.entries.end());
  ASSERT_EQ(engine.ForgetLearningEntry(azookey::host::LearningDataStore::Learning, entry->id),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  EXPECT_FALSE(contended());
  EXPECT_FALSE(Negative("github"));
}

TEST_F(MixedEnglishLearningTest, OnlyTheSureM63WordTurnedDownIsRecorded) {
  ipc::CandidateField japanese;
  japanese.surface = "擬態";
  japanese.reading = "ぎてゅb";
  japanese.source = "model";
  // An M60 candidate (no segments), a Shift-typed word, a word that reads as
  // kana, a word outside the dictionary, and an English choice.
  ASSERT_TRUE(Commit(1521, "ぎてゅb", japanese, {English("GitHub", "github", false)}));
  ASSERT_TRUE(Commit(1522, "ぎてゅb", japanese, {English("Github", "Github", true)}));
  ASSERT_TRUE(Commit(1523, "きて", japanese, {English("kite", "kite", true)}));
  ASSERT_TRUE(Commit(1524, "ぎtらb", japanese, {English("gitlab", "gitlab", true)}));
  ASSERT_TRUE(Commit(1525, "github", English("GitHub", "github", true),
                     {English("GitHub", "github", true)}));
  EXPECT_FALSE(Negative("github"));
  EXPECT_FALSE(Negative("kite"));
  EXPECT_FALSE(Negative("gitlab"));
  // Neither a secure commit nor one with learning off records anything.
  EXPECT_FALSE(Commit(1526, "ぎてゅb", japanese, {English("GitHub", "github", true)}, true, true));
  EXPECT_FALSE(
      Commit(1527, "ぎてゅb", japanese, {English("GitHub", "github", true)}, false, false));
  EXPECT_FALSE(Negative("github"));
  // The same word from another source (a technical term) is English all the
  // same: no negative observation.
  ipc::CandidateField technical;
  technical.surface = "GitHub";
  technical.reading = "ぎてゅb";
  technical.source = "system";
  ASSERT_TRUE(Commit(1528, "ぎてゅb", technical, {English("GitHub", "github", true)}));
  EXPECT_FALSE(Negative("github"));
  EXPECT_EQ(english_store.Rows("github", "GitHub")->size(), 1u);
}

TEST_F(MixedEnglishLearningTest, SegmentsRecordAndLiftPerSegment) {
  const auto commit = [&](uint64_t id, const ipc::ObservedSegment& segment, bool secure = false,
                          bool learning_allowed = true) {
    ipc::CommitSegmentsObservationRequest request;
    request.secure = secure;
    request.learning_allowed = learning_allowed;
    request.observation_id = "mixed-segments-" + std::to_string(id);
    ipc::ObservedSegment kana;
    kana.reading = "きょう";
    kana.chosen = {"今日", "きょう", 0.0, "system"};
    request.segments = {kana, segment};
    dispatcher.Dispatch(MakeReq(id, ipc::MessageType::CommitSegmentsObservation,
                                ipc::BuildCommitSegmentsObservationRequest(request)));
  };
  ipc::ObservedSegment rejected;
  rejected.reading = "ぎてゅb";
  rejected.chosen = {"擬態", "ぎてゅb", 0.0, "model"};
  rejected.shown = {English("GitHub", "github", true)};
  commit(1531, rejected, true, true);
  commit(1534, rejected, false, false);
  EXPECT_FALSE(Negative("github"));
  // An M60 candidate (no segments) and a Shift-typed one are no negative
  // observation here either.
  ipc::ObservedSegment m60 = rejected;
  m60.shown = {English("GitHub", "github", false)};
  commit(1535, m60);
  ipc::ObservedSegment shifted = rejected;
  shifted.shown = {English("Github", "Github", true)};
  commit(1536, shifted);
  EXPECT_FALSE(Negative("github"));
  commit(1532, rejected);
  EXPECT_TRUE(Negative("github"));

  ipc::ObservedSegment chosen;
  chosen.reading = "github";
  chosen.chosen = English("GitHub", "github", true);
  commit(1533, chosen);
  EXPECT_FALSE(Negative("github"));
  // A resend of an applied observation id changes nothing.
  commit(1532, rejected);
  EXPECT_FALSE(Negative("github"));
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  EXPECT_GT(english_store.Score("github", "GitHub", now), 0.0);
}

TEST_F(MixedEnglishDispatchTest, LiveConversionOfASureWordIsTheWordItself) {
  ipc::QueryLiveConversionRequest request{"ぎてゅb", ""};
  const auto off = Live(1331, request);
  ASSERT_TRUE(off);
  EXPECT_NE(off->surface, "GitHub");
  EXPECT_TRUE(off->segments.empty());

  request.raw_romaji = "github";
  request.mixed_english = true;
  request.secure = false;
  const auto sure = Live(1332, request);
  ASSERT_TRUE(sure);
  EXPECT_EQ(sure->surface, "GitHub");
  ASSERT_EQ(sure->segments.size(), 1u);
  EXPECT_EQ(sure->segments[0].tag, kEnglish);
  EXPECT_EQ(sure->segments[0].reading, "github");
  EXPECT_EQ(sure->segments[0].end_char, 6u);

  // Secure (also when absent): as with M63 off.
  auto secure = request;
  secure.secure = true;
  const auto secure_result = Live(1333, secure);
  ASSERT_TRUE(secure_result);
  EXPECT_EQ(secure_result->surface, off->surface);
  EXPECT_TRUE(secure_result->segments.empty());

  // A word that reads as romaji stays Japanese in the live conversion.
  ipc::QueryLiveConversionRequest kite{"きて", ""};
  const auto kite_off = Live(1334, kite);
  kite.raw_romaji = "kite";
  kite.mixed_english = true;
  kite.secure = false;
  const auto kite_on = Live(1335, kite);
  ASSERT_TRUE(kite_off && kite_on);
  EXPECT_EQ(kite_on->surface, kite_off->surface);
  EXPECT_TRUE(kite_on->segments.empty());
}

// M63-B (mixed-english-auto-conversion-spec sections 7, 8.3, 9.2, 10 and 12),
// with the mock Zenzai fixtures for these keystrokes.
class MixedInlineDispatchTest : public MixedEnglishDispatchTest {
 protected:
  void SetUp() override {
    if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
      GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                      "loads require a full model fixture.";
    }
    MixedEnglishDispatchTest::SetUp();
    const std::string model_path = temp_directory.File("azookey_dispatcher_mixed_inline.gguf");
    WriteMinimalGguf(model_path);
    azookey::host::ModelLoadOptions options;
    options.path = model_path;
    EnableMockZenzaiCandidatesForTests(options);
    ASSERT_TRUE(engine.LoadModelWithResult(options).ok);
  }

  // Section 10's deadline is wall-clock time: an hour keeps a slow run (coverage)
  // from leaving out the conversions these tests look at.
  static azookey::host::DispatcherConfig PatientConfig() {
    auto config = DefaultDispatcherConfig();
    config.mixed_english_conversion_deadline = std::chrono::hours(1);
    return config;
  }

  std::vector<ipc::CandidateField> Query(uint64_t id, const ipc::QueryCandidatesRequest& q) {
    const auto resp = patient.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q)));
    EXPECT_TRUE(resp.has_value());
    const auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  }

  static ipc::LiveSegment Segment(uint32_t start, uint32_t end, const std::string& surface,
                                  const std::string& reading, uint8_t tag) {
    ipc::LiveSegment segment;
    segment.start_char = start;
    segment.end_char = end;
    segment.surface = surface;
    segment.reading = reading;
    segment.tag = tag;
    return segment;
  }

  static void ExpectSegments(const std::vector<ipc::LiveSegment>& actual,
                             const std::vector<ipc::LiveSegment>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < actual.size(); ++i) {
      EXPECT_EQ(actual[i].start_char, expected[i].start_char) << i;
      EXPECT_EQ(actual[i].end_char, expected[i].end_char) << i;
      EXPECT_EQ(actual[i].surface, expected[i].surface) << i;
      EXPECT_EQ(actual[i].reading, expected[i].reading) << i;
      EXPECT_EQ(actual[i].tag, expected[i].tag) << i;
      EXPECT_FALSE(actual[i].auto_punctuation) << i;
    }
  }

  static size_t Count(const std::vector<ipc::CandidateField>& candidates,
                      const std::string& surface) {
    return static_cast<size_t>(std::count_if(candidates.begin(), candidates.end(),
                                             [&](const auto& c) { return c.surface == surface; }));
  }

  static constexpr const char* kSentenceRaw = "kyouhagithubnipushsita";
  static constexpr const char* kSentenceKana = "きょうはぎてゅbにぷshした";

  azookey::host::Dispatcher patient{&engine, &scheduler, &user_dict, PatientConfig()};
};

TEST_F(MixedInlineDispatchTest, MixedConversionLeadsTheCandidatesWithItsSegments) {
  const auto on = Query(1401, Request(kSentenceKana, kSentenceRaw, true));
  ASSERT_GE(on.size(), 2u);
  // Item 1: the reading きょうはGitHubにpushした, converted by Zenzai.
  EXPECT_EQ(on[0].surface, "今日はGitHubにpushした");
  EXPECT_EQ(on[0].tag, 0);
  EXPECT_EQ(on[0].reading, kSentenceKana);
  ExpectSegments(on[0].segments,
                 {Segment(0, 3, "今日は", "きょうは", 0),
                  Segment(3, 9, "GitHub", "github", kEnglish), Segment(9, 10, "に", "に", 0),
                  Segment(10, 14, "push", "push", kEnglish), Segment(14, 16, "した", "した", 0)});
  // Item 2: everything Japanese, as one J segment.
  EXPECT_EQ(on[1].surface, "今日は擬態にプッシュした");
  EXPECT_EQ(on[1].tag, 0);
  EXPECT_EQ(on[1].reading, kSentenceKana);
  ExpectSegments(on[1].segments, {Segment(0, 12, "今日は擬態にプッシュした", kSentenceKana, 0)});
  EXPECT_EQ(Count(on, on[1].surface), 1u);
  // A generation that changed an English segment cannot carry segments.
  EXPECT_EQ(Count(on, "今日はGithubにpushした"), 0u);
  for (size_t i = 2; i < on.size(); ++i) EXPECT_TRUE(on[i].segments.empty()) << on[i].surface;

  const auto off = Query(1402, Request(kSentenceKana, kSentenceRaw, false));
  ASSERT_FALSE(off.empty());
  EXPECT_EQ(off[0].surface, "今日は擬態にプッシュした");
  for (const auto& c : off) EXPECT_TRUE(c.segments.empty()) << c.surface;
}

TEST_F(MixedInlineDispatchTest, GenerationThatLosesTheEnglishSegmentIsSkipped) {
  const auto on = Query(1411, Request("ぎてゅbをみる", "githubwomiru", true));
  ASSERT_GE(on.size(), 2u);
  EXPECT_EQ(on[0].surface, "GitHubを見る");
  ExpectSegments(on[0].segments, {Segment(0, 6, "GitHub", "github", kEnglish),
                                  Segment(6, 9, "を見る", "をみる", 0)});
  EXPECT_EQ(on[1].surface, "擬態を見る");
  EXPECT_EQ(Count(on, "Githubを見る"), 0u);
}

// Section 15.2: with the in-sentence high confidence off, the first candidate
// stays Japanese and each low confidence segment turns English on its own.
TEST_F(MixedInlineDispatchTest, LowConfidenceSegmentsTurnEnglishOneAtATime) {
  auto config = PatientConfig();
  config.mixed_english_inline_high_confidence = false;
  azookey::host::Dispatcher low(&engine, &scheduler, &user_dict, config);
  const auto query = [&](uint64_t id, const ipc::QueryCandidatesRequest& q) {
    const auto resp = low.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q)));
    EXPECT_TRUE(resp.has_value());
    const auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  };
  const auto on = query(1421, Request("ぎてゅbをみる", "githubwomiru", true));
  ASSERT_GE(on.size(), 2u);
  EXPECT_EQ(on[0].surface, "擬態を見る");
  ExpectSegments(on[0].segments, {Segment(0, 5, "擬態を見る", "ぎてゅbをみる", 0)});
  EXPECT_EQ(on[1].surface, "GitHubを見る");
  EXPECT_EQ(on[1].segments.size(), 2u);

  // At most three of the four segments are tried, in order: the last push
  // never turns English. (No fixture: the mock falls back to the kana as is.)
  const auto many =
      query(1422, Request("ぎてゅbとぷshとぎてゅbとぷsh", "githubtopushtogithubtopush", true));
  size_t with_english = 0;
  for (const auto& c : many) {
    with_english += std::any_of(c.segments.begin(), c.segments.end(),
                                [](const auto& segment) { return segment.tag == kEnglish; });
  }
  EXPECT_EQ(with_english, 3u);
  EXPECT_EQ(Count(many, "ぎてゅbとぷshとぎてゅbとpush"), 0u);
}

// Section 10: a conversion the Zenzai budget cut short is left out too, so
// only item 2 would remain and the list is the one M63 off returns.
TEST_F(MixedInlineDispatchTest, ConversionCutByTheZenzaiBudgetIsLeftOut) {
  const auto on = Query(1425, Request("ぎてゅbをよむ", "githubwoyomu", true));
  ASSERT_FALSE(on.empty());
  EXPECT_EQ(on[0].surface, "擬態を読む");
  EXPECT_EQ(Count(on, "GitHubを読む"), 0u);
  for (const auto& c : on) EXPECT_TRUE(c.segments.empty()) << c.surface;
  EXPECT_EQ(Surfaces(on), Surfaces(Query(1426, Request("ぎてゅbをよむ", "githubwoyomu", false))));
}

// Section 8.1: a key the user turned down (section 11) is low confidence in a
// sentence too, so the first candidate keeps it Japanese and item 3 offers it.
TEST_F(MixedInlineDispatchTest, TurnedDownKeyStaysJapaneseInASentence) {
  azookey::learning::LearningStore english{temp_directory.File("mixed_inline_english.tsv"),
                                           &azookey::learning::test::Crypto()};
  engine.SetEnglishLearningStore(&english);
  azookey::learning::LearningRecord negative;
  negative.reject_count = 1;
  english.Set(azookey::host::EnglishNegativeObservationReading("github"), "github", negative);
  const auto on = Query(1428, Request(kSentenceKana, kSentenceRaw, true));
  engine.SetEnglishLearningStore(nullptr);
  ASSERT_GE(on.size(), 3u);
  EXPECT_EQ(on[0].surface, "今日は擬態にpushした");
  ExpectSegments(on[0].segments,
                 {Segment(0, 6, "今日は擬態に", "きょうはぎてゅbに", 0),
                  Segment(6, 10, "push", "push", kEnglish), Segment(10, 12, "した", "した", 0)});
  EXPECT_EQ(on[1].surface, "今日は擬態にプッシュした");
  EXPECT_EQ(on[2].surface, "今日はGitHubにpushした");
  EXPECT_EQ(on[2].segments.size(), 5u);
}

TEST_F(MixedInlineDispatchTest, PassedDeadlineLeavesTheListAsWithM63Off) {
  auto config = DefaultDispatcherConfig();
  config.mixed_english_conversion_deadline = std::chrono::milliseconds(0);
  azookey::host::Dispatcher late(&engine, &scheduler, &user_dict, config);
  const auto query = [&](uint64_t id, bool mixed) {
    const auto resp = late.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates,
                ipc::BuildQueryCandidatesRequest(Request(kSentenceKana, kSentenceRaw, mixed))));
    EXPECT_TRUE(resp.has_value());
    const auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  };
  const auto on = query(1431, true);
  EXPECT_EQ(Surfaces(on), Surfaces(query(1432, false)));
  for (const auto& c : on) EXPECT_TRUE(c.segments.empty()) << c.surface;
}

// Section 12: the composition is converted as typed, so no corrected reading
// comes back with the mixed candidates.
TEST_F(MixedInlineDispatchTest, TypoCorrectionStaysOffForAMixedComposition) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_mixed_inline_typo.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  auto config = engine.config();
  config.typo_correction_mode = "auto_replace";
  config.typo_min_count = 2;
  engine.ApplyConfig(config);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  const std::string corrected = "きょうはぎてゅbにぷsした";
  ASSERT_TRUE(typo.ObserveReadingPair(kSentenceKana, corrected, now_epoch_sec));
  ASSERT_TRUE(typo.ObserveReadingPair(kSentenceKana, corrected, now_epoch_sec));
  const auto response = [&](uint64_t id, bool mixed) {
    const auto resp = patient.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates,
                ipc::BuildQueryCandidatesRequest(Request(kSentenceKana, kSentenceRaw, mixed))));
    EXPECT_TRUE(resp.has_value());
    auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    return parsed.value_or(ipc::QueryCandidatesResponse{});
  };
  EXPECT_EQ(response(1441, false).corrected_reading, corrected);
  const auto on = response(1442, true);
  EXPECT_TRUE(on.corrected_reading.empty());
  ASSERT_FALSE(on.candidates.empty());
  EXPECT_EQ(on.candidates[0].surface, "今日はGitHubにpushした");

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

// M66 (segment-editing-spec section 5.3): the TIP sends no raw_romaji with a
// first segment's request (section 5.1), but the Host accepts one that is also
// an M63 split. It is converted as typed, as the split alone is; the remaining
// reading reaches only the lattice, which this engine (no lattice_core) lacks.
TEST_F(MixedInlineDispatchTest, AFirstSegmentThatIsAlsoASplitConvertsAsTheSplit) {
  const auto describe = [](const std::vector<ipc::CandidateField>& candidates) {
    std::vector<std::string> described;
    for (const auto& c : candidates)
      described.push_back(c.surface + "|" + c.reading + "|" + std::to_string(c.segments.size()));
    return described;
  };
  const auto split = Query(1451, Request(kSentenceKana, kSentenceRaw, true));
  ASSERT_FALSE(split.empty());
  EXPECT_EQ(split[0].surface, "今日はGitHubにpushした");
  auto first_segment = Request(kSentenceKana, kSentenceRaw, true);
  first_segment.remaining_reading = "です";
  EXPECT_EQ(describe(Query(1452, first_segment)), describe(split));
}

// Section 8.3 item 3 for a split of one J segment (DEV-1820): the list of M63
// off with the readable word turned English right after its first candidate.
// (No fixture: the mock falls back to the kana as is.)
TEST_F(MixedInlineDispatchTest, ReadableWordInAJapaneseSentenceFollowsTheFirstCandidate) {
  const std::string kana = "あしたきてください";
  const auto off = Query(1461, Request(kana, "asitakitekudasai", false));
  const auto on = Query(1462, Request(kana, "asitakitekudasai", true));
  ASSERT_FALSE(off.empty());
  ASSERT_GE(on.size(), 2u);
  // The first candidate is the one of M63 off, without segments.
  EXPECT_EQ(on[0].surface, off[0].surface);
  EXPECT_EQ(on[0].reading, off[0].reading);
  EXPECT_TRUE(on[0].segments.empty());
  EXPECT_EQ(on[1].surface, "あしたkiteください");
  EXPECT_EQ(on[1].tag, 0);
  EXPECT_EQ(on[1].reading, kana);
  EXPECT_LE(on[1].score, on[0].score);
  ExpectSegments(on[1].segments,
                 {Segment(0, 3, "あした", "あした", 0), Segment(3, 7, "kite", "kite", kEnglish),
                  Segment(7, 11, "ください", "ください", 0)});
  EXPECT_EQ(Count(on, on[1].surface), 1u);
  for (size_t i = 2; i < on.size(); ++i) EXPECT_TRUE(on[i].segments.empty()) << on[i].surface;
  // The rest is the list of M63 off.
  std::vector<std::string> rest;
  for (size_t i = 2; i < on.size(); ++i) rest.push_back(on[i].surface);
  std::vector<std::string> off_rest;
  for (size_t i = 1; i < off.size(); ++i)
    if (off[i].surface != on[1].surface) off_rest.push_back(off[i].surface);
  EXPECT_EQ(rest, off_rest);

  // The live conversion stays as with M63 off.
  ipc::QueryLiveConversionRequest live{kana, ""};
  const auto live_off = Live(1463, live);
  live.raw_romaji = "asitakitekudasai";
  live.mixed_english = true;
  live.secure = false;
  const auto live_on = Live(1464, live);
  ASSERT_TRUE(live_off && live_on);
  EXPECT_EQ(live_on->surface, live_off->surface);
  EXPECT_TRUE(live_on->segments.empty());

  // A passed deadline leaves the list of M63 off.
  auto config = DefaultDispatcherConfig();
  config.mixed_english_conversion_deadline = std::chrono::milliseconds(0);
  azookey::host::Dispatcher late(&engine, &scheduler, &user_dict, config);
  const auto resp = late.Dispatch(
      MakeReq(1465, ipc::MessageType::QueryCandidates,
              ipc::BuildQueryCandidatesRequest(Request(kana, "asitakitekudasai", true))));
  ASSERT_TRUE(resp);
  const auto parsed = ipc::ParseQueryCandidatesResponse(resp->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(Surfaces(parsed->candidates), Surfaces(off));
}

// Section 8.3 item 3 in a sentence with E segments: the low-confidence segments
// come first and the readable words share the three conversions with them.
TEST_F(MixedInlineDispatchTest, ReadableWordsShareTheThreeConversionsWithLowSegments) {
  auto config = PatientConfig();
  config.mixed_english_inline_high_confidence = false;
  azookey::host::Dispatcher low(&engine, &scheduler, &user_dict, config);
  const auto query = [&](uint64_t id, const ipc::QueryCandidatesRequest& q) {
    const auto resp = low.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q)));
    EXPECT_TRUE(resp.has_value());
    const auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  };
  const auto english_readings = [](const std::vector<ipc::CandidateField>& candidates) {
    std::vector<std::string> out;
    for (const auto& c : candidates)
      for (const auto& segment : c.segments)
        if (segment.tag == kEnglish) out.push_back(segment.reading);
    return out;
  };
  // One low segment and one readable word: both, the segment first.
  const auto one = query(1481, Request("ぎてゅbきてください", "githubkitekudasai", true));
  EXPECT_EQ(english_readings(one), (std::vector<std::string>{"github", "kite"}));
  // Three low segments use all three: the readable word is not tried.
  const auto three = query(
      1482, Request("ぎてゅbとぷshとぎてゅbきてください", "githubtopushtogithubkitekudasai", true));
  EXPECT_EQ(english_readings(three), (std::vector<std::string>{"github", "push", "github"}));
}

// Section 12 for a split of one J segment: typo correction stays on, and a
// corrected reading is not the typed one the readable words come from.
TEST_F(MixedInlineDispatchTest, CorrectedReadingHasNoReadableWordCandidate) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_mixed_readable_typo.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  auto config = engine.config();
  config.typo_correction_mode = "auto_replace";
  config.typo_min_count = 2;
  engine.ApplyConfig(config);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  const std::string kana = "あしたきてくだしあ";
  const std::string corrected = "あしたきてください";
  ASSERT_TRUE(typo.ObserveReadingPair(kana, corrected, now_epoch_sec));
  ASSERT_TRUE(typo.ObserveReadingPair(kana, corrected, now_epoch_sec));
  const auto response = [&](uint64_t id, bool mixed) {
    const auto resp = patient.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates,
                ipc::BuildQueryCandidatesRequest(Request(kana, "asitakitekudasia", mixed))));
    EXPECT_TRUE(resp.has_value());
    auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    return parsed.value_or(ipc::QueryCandidatesResponse{});
  };
  const auto off = response(1471, false);
  ASSERT_EQ(off.corrected_reading, corrected);
  const auto on = response(1472, true);
  EXPECT_EQ(on.corrected_reading, corrected);
  EXPECT_EQ(Surfaces(on.candidates), Surfaces(off.candidates));
  for (const auto& c : on.candidates) EXPECT_TRUE(c.segments.empty()) << c.surface;

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

TEST_F(MixedInlineDispatchTest, LiveConversionOfAMixedSentence) {
  ipc::QueryLiveConversionRequest request{kSentenceKana, ""};
  const auto off = Live(1451, request);
  ASSERT_TRUE(off);
  EXPECT_EQ(off->surface, "今日は擬態にプッシュした");
  EXPECT_TRUE(off->segments.empty());

  request.raw_romaji = kSentenceRaw;
  request.mixed_english = true;
  request.secure = false;
  const auto on = Live(1452, request);
  ASSERT_TRUE(on);
  EXPECT_EQ(on->surface, "今日はGitHubにpushした");
  ExpectSegments(on->segments,
                 {Segment(0, 3, "今日は", "きょうは", 0),
                  Segment(3, 9, "GitHub", "github", kEnglish), Segment(9, 10, "に", "に", 0),
                  Segment(10, 14, "push", "push", kEnglish), Segment(14, 16, "した", "した", 0)});

  // A generation that loses the English segment: the kana reading is converted
  // again, as with M63 off.
  ipc::QueryLiveConversionRequest lost{"ぎてゅbをみる", ""};
  lost.raw_romaji = "githubwomiru";
  lost.mixed_english = true;
  lost.secure = false;
  const auto fallback = Live(1453, lost);
  ASSERT_TRUE(fallback);
  EXPECT_EQ(fallback->surface, "擬態を見る");
  EXPECT_TRUE(fallback->segments.empty());

  auto secure = request;
  secure.secure = true;
  const auto secure_result = Live(1454, secure);
  ASSERT_TRUE(secure_result);
  EXPECT_EQ(secure_result->surface, off->surface);
  EXPECT_TRUE(secure_result->segments.empty());
}

TEST_F(DispatcherTest, EnglishCommitsNeverReachTheKanaLearningStore) {
  azookey::learning::LearningStore english_store(learning_path + ".english",
                                                 &azookey::learning::test::Crypto());
  engine.SetEnglishLearningStore(&english_store);
  EnableEventPrivacy(dispatcher);
  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = "Nihon";
  commit.chosen = {"Nihon", "Nihon", 0.0, "heuristic", "", 4};
  commit.timestamp_ms = 1700000000000ULL;
  const auto response = dispatcher.Dispatch(MakeReq(911, ipc::MessageType::CommitObservation,
                                                    ipc::BuildCommitObservationRequest(commit)));
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
  ASSERT_TRUE(parsed && parsed->ok);
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  EXPECT_GT(english_store.Score("nihon", "Nihon", now), 0.0);
  EXPECT_DOUBLE_EQ(store.Score("Nihon", "Nihon", now), 0.0);
  EXPECT_DOUBLE_EQ(store.Score("nihon", "Nihon", now), 0.0);

  // The English tag on a kana reading (a dictionary iPhone) stays kana learning.
  commit.reading = "あいふぉん";
  commit.chosen = {"iPhone", "あいふぉん", 0.0, "system", "", 4};
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(912, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(commit))));
  EXPECT_GT(store.Score("あいふぉん", "iPhone", now), 0.0);
  EXPECT_DOUBLE_EQ(english_store.Score("あいふぉん", "iPhone", now), 0.0);
  engine.SetEnglishLearningStore(nullptr);
  std::remove((learning_path + ".english").c_str());
}

TEST_F(DispatcherTest, EnglishLearningHonorsPrivacyAndRoutesSegments) {
  azookey::learning::LearningStore english_store(learning_path + ".english2",
                                                 &azookey::learning::test::Crypto());
  engine.SetEnglishLearningStore(&english_store);
  EnableEventPrivacy(dispatcher);
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  // A secure field, or learning not allowed, records nothing in either channel.
  for (const auto& [secure, allowed] : {std::pair{true, true}, std::pair{false, false}}) {
    ipc::CommitObservationRequest commit;
    commit.secure = secure;
    commit.learning_allowed = allowed;
    commit.reading = "secret";
    commit.chosen = {"Secret", "secret", 0.0, "heuristic", "", 4};
    ASSERT_TRUE(dispatcher.Dispatch(MakeReq(921, ipc::MessageType::CommitObservation,
                                            ipc::BuildCommitObservationRequest(commit))));
  }
  EXPECT_EQ(english_store.size(), 0u);

  ipc::CommitSegmentsObservationRequest segments;
  segments.secure = false;
  segments.learning_allowed = true;
  ipc::ObservedSegment kana;
  kana.reading = "きょう";
  kana.chosen = {"今日", "きょう", 0.0, "system"};
  ipc::ObservedSegment english;
  english.reading = "github";
  english.chosen = {"GitHub", "github", 0.0, "heuristic", "", 4};
  segments.segments = {kana, english};
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(922, ipc::MessageType::CommitSegmentsObservation,
                                          ipc::BuildCommitSegmentsObservationRequest(segments))));
  EXPECT_GT(english_store.Score("github", "GitHub", now), 0.0);
  EXPECT_DOUBLE_EQ(store.Score("github", "GitHub", now), 0.0);
  EXPECT_GT(store.Score("きょう", "今日", now), 0.0);
  engine.SetEnglishLearningStore(nullptr);
  std::remove((learning_path + ".english2").c_str());
}

TEST_F(AppProfileDispatchTest, StyleImpliesABoostForItsTag) {
  ApplySettings(R"({"profilesByApp":{"code.exe":{"style":"technical"}}})");
  const auto plain = Query(ipc::AppIdentity{"notepad.exe", ""});
  EXPECT_LT(IndexOf(plain, "Nihon"), IndexOf(plain, "技術"));
  // 5.0 x 1.5 = 7.5 passes Nihon (6.0) but not 二本 (8.0); English stays put.
  const auto technical = Query(ipc::AppIdentity{"code.exe", ""});
  ASSERT_LT(IndexOf(technical, "技術"), technical.size());
  EXPECT_LT(IndexOf(technical, "技術"), IndexOf(technical, "Nihon"));
  EXPECT_LT(IndexOf(technical, "二本"), IndexOf(technical, "技術"));
  EXPECT_EQ(technical[IndexOf(technical, "技術")].tag,
            static_cast<uint8_t>(azookey::core::CandidateTag::Technical));
}

TEST_F(DispatcherTest, ListModelsScansOnlyTheModelsDirectory) {
  const auto root = std::filesystem::path(temp_directory.File("azookey_dispatcher_list_models"));
  RemovePathNoThrow(root);
  std::filesystem::create_directories(root / "models");
  {
    std::ofstream out(root / "models" / "broken.gguf", std::ios::binary);
    out << "NOPE";
  }
  auto config = DefaultDispatcherConfig();
  config.models_dir = root / "models";
  azookey::host::Dispatcher models_dispatcher(&engine, &scheduler, &user_dict, config);

  const auto list = [&](uint64_t id, const ipc::ListModelsRequest& request) {
    const auto response = models_dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::ListModels, ipc::BuildListModelsRequest(request)));
    EXPECT_TRUE(response.has_value());
    if (response) EXPECT_EQ(response->type, ipc::MessageType::ListModels);
    return response ? ipc::ParseListModelsResponse(response->payload_json) : std::nullopt;
  };
  const auto listed = list(801, {});
  ASSERT_TRUE(listed && listed->ok);
  ASSERT_EQ(listed->models.size(), 1u);
  EXPECT_EQ(listed->models[0].file_name, "broken.gguf");
  EXPECT_FALSE(listed->models[0].valid);
  EXPECT_EQ(listed->models[0].last_error, "magic_mismatch");
  EXPECT_EQ(listed->models[0].last_load_status, "not_loaded");

  ipc::ListModelsRequest outside;
  outside.directory = azookey::core::PathToUtf8(root);
  const auto rejected = list(802, outside);
  ASSERT_TRUE(rejected);
  EXPECT_FALSE(rejected->ok);
  EXPECT_EQ(rejected->error, "directory_outside_models_root");

  // Without a configured models directory the Host refuses rather than guessing.
  const auto unconfigured = dispatcher.Dispatch(MakeReq(803, ipc::MessageType::ListModels, "{}"));
  ASSERT_TRUE(unconfigured.has_value());
  const auto unconfigured_parsed = ipc::ParseListModelsResponse(unconfigured->payload_json);
  ASSERT_TRUE(unconfigured_parsed);
  EXPECT_FALSE(unconfigured_parsed->ok);
  EXPECT_EQ(unconfigured_parsed->error, "models_dir_unavailable");
  RemovePathNoThrow(root);
}

namespace {

// A valid GGUF v3 header with general.architecture = "gpt2".
std::string CatalogTestGgufBytes() {
  std::string bytes = "GGUF";
  const auto le = [&](uint64_t v, int n) {
    for (int i = 0; i < n; ++i) bytes.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
  };
  le(3, 4);
  le(1, 8);
  le(1, 8);
  const std::string key = "general.architecture";
  le(key.size(), 8);
  bytes += key;
  le(8, 4);
  le(4, 8);
  bytes += "gpt2";
  return bytes;
}

ipc::HandshakeRequest CatalogTestHandshake() {
  ipc::HandshakeRequest request;
  request.tip_version = "0.1.0";
  request.protocol_version = kProtocolVersion;
  return request;
}

constexpr std::string_view kCatalogTestSha =
    "1111111111111111111111111111111111111111111111111111111111111111";

azookey::host::ModelCatalog CatalogTestCatalog() {
  azookey::host::ModelCatalogEntry entry;
  entry.id = "zenz";
  entry.display_name = "zenz";
  entry.file_name = "zenz.gguf";
  entry.sha256 = std::string(kCatalogTestSha);
  entry.size_bytes = 4096;
  entry.source =
      azookey::host::ModelCatalogSource{"owner/repo", "0123456789abcdef0123456789abcdef01234567"};
  azookey::host::ModelCatalog catalog;
  catalog.schema_version = 2;
  catalog.default_model_id = "zenz";
  catalog.models = {entry};
  return catalog;
}

// zenz.gguf hashes to the catalog's SHA-256, anything else to nothing.
std::shared_ptr<azookey::host::CatalogModelMatcher> CatalogTestMatcher(
    const std::filesystem::path& models_dir) {
  return std::make_shared<azookey::host::CatalogModelMatcher>(
      CatalogTestCatalog(), azookey::host::DefaultZenzaiModelDirectory(models_dir),
      [](const std::filesystem::path& path) -> std::optional<std::string> {
        if (path.filename() == "zenz.gguf") return std::string(kCatalogTestSha);
        return std::nullopt;
      });
}

// Serves the GGUF at once, so a fetch finishes without a network.
class ImmediateDownloader final : public azookey::host::IPackDownloader {
 public:
  azookey::host::HttpDownloadResult Download(
      const azookey::host::HttpDownloadRequest& request) override {
    azookey::host::HttpDownloadResult result;
    if (request.network_allowed && !request.network_allowed()) {
      result.error = "network disabled";
      return result;
    }
    if (request.progress) request.progress(4096, 4096);
    std::ofstream out(request.destination, std::ios::binary);
    out << CatalogTestGgufBytes();
    result.bytes_received = 4096;
    result.status = azookey::host::HttpDownloadStatus::Downloaded;
    return result;
  }
};

// Runs until the fetch is cancelled, polling like HttpDownloader does between reads.
class UntilCancelledDownloader final : public azookey::host::IPackDownloader {
 public:
  azookey::host::HttpDownloadResult Download(
      const azookey::host::HttpDownloadRequest& request) override {
    azookey::host::HttpDownloadResult result;
    if (request.progress) request.progress(1024, 4096);
    for (int i = 0; i < 2000 && !(request.cancelled && request.cancelled()); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    result.error = "HTTP request cancelled";
    return result;
  }
};

}  // namespace

// DEV-1821 (model-management-spec section 4.1): the catalog comes only on request.
TEST_F(DispatcherTest, ListModelsReturnsTheCatalogOnRequest) {
  const auto root = std::filesystem::path(temp_directory.File("azookey_dispatcher_catalog"));
  RemovePathNoThrow(root);
  const auto models = root / "models";
  std::filesystem::create_directories(models / "zenzai");
  {
    std::ofstream out(models / "zenzai" / "zenz.gguf", std::ios::binary);
    out << CatalogTestGgufBytes();
  }
  auto config = DefaultDispatcherConfig();
  config.models_dir = models;
  config.catalog_matcher = CatalogTestMatcher(models);
  azookey::host::Dispatcher models_dispatcher(&engine, &scheduler, &user_dict, config);
  const auto list = [&](uint64_t id, const ipc::ListModelsRequest& request) {
    const auto response = models_dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::ListModels, ipc::BuildListModelsRequest(request)));
    return response ? ipc::ParseListModelsResponse(response->payload_json) : std::nullopt;
  };

  const auto plain = list(811, {});
  ASSERT_TRUE(plain && plain->ok);
  EXPECT_FALSE(plain->catalog.has_value());
  ASSERT_EQ(plain->models.size(), 1u);
  EXPECT_TRUE(plain->models[0].catalog_id.empty());

  ipc::ListModelsRequest with_catalog;
  with_catalog.include_catalog = true;
  const auto listed = list(812, with_catalog);
  ASSERT_TRUE(listed && listed->ok);
  ASSERT_TRUE(listed->catalog.has_value());
  ASSERT_EQ(listed->catalog->size(), 1u);
  EXPECT_EQ(listed->catalog->front().id, "zenz");
  EXPECT_EQ(listed->catalog->front().state, "verified");
  EXPECT_TRUE(listed->catalog->front().is_default);
  ASSERT_EQ(listed->models.size(), 1u);
  EXPECT_EQ(listed->models[0].catalog_id, "zenz");

  // A Host without the catalog sends none even when asked.
  auto no_catalog_config = DefaultDispatcherConfig();
  no_catalog_config.models_dir = models;
  azookey::host::Dispatcher no_catalog(&engine, &scheduler, &user_dict, no_catalog_config);
  const auto response = no_catalog.Dispatch(
      MakeReq(813, ipc::MessageType::ListModels, ipc::BuildListModelsRequest(with_catalog)));
  ASSERT_TRUE(response);
  const auto parsed = ipc::ParseListModelsResponse(response->payload_json);
  ASSERT_TRUE(parsed && parsed->ok);
  EXPECT_FALSE(parsed->catalog.has_value());
  RemovePathNoThrow(root);
}

// DEV-1821 (model-management-spec section 4.4): FetchCatalogModel starts the fetch and
// QueryCatalogFetch follows it to its result.
TEST_F(DispatcherTest, FetchCatalogModelStartsAFetchThatQueryCatalogFetchFollows) {
  const auto root = std::filesystem::path(temp_directory.File("azookey_dispatcher_fetch"));
  RemovePathNoThrow(root);
  const auto models = root / "models";
  std::filesystem::create_directories(models);
  const auto matcher = CatalogTestMatcher(models);
  auto config = DefaultDispatcherConfig();
  config.models_dir = models;
  config.catalog_matcher = matcher;
  config.catalog_fetch = std::make_shared<azookey::host::CatalogFetchService>(
      matcher, [] { return std::make_unique<ImmediateDownloader>(); }, [] { return true; });
  azookey::host::Dispatcher fetch_dispatcher(&engine, &scheduler, &user_dict, config);

  const auto handshake = fetch_dispatcher.Dispatch(MakeReq(
      820, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(CatalogTestHandshake())));
  ASSERT_TRUE(handshake);
  const auto parsed_handshake = ipc::ParseHandshakeResponse(handshake->payload_json);
  ASSERT_TRUE(parsed_handshake);
  EXPECT_NE(std::find(parsed_handshake->capabilities.begin(), parsed_handshake->capabilities.end(),
                      "fetch_catalog_model"),
            parsed_handshake->capabilities.end());

  const auto fetch = [&](uint64_t id, ipc::MessageType type, const std::string& payload) {
    const auto response = fetch_dispatcher.Dispatch(MakeReq(id, type, payload));
    EXPECT_TRUE(response.has_value());
    if (response) EXPECT_EQ(response->type, type);
    return response ? ipc::ParseCatalogFetchResponse(response->payload_json) : std::nullopt;
  };
  const auto unknown =
      fetch(821, ipc::MessageType::FetchCatalogModel, ipc::BuildFetchCatalogModelRequest({"nope"}));
  ASSERT_TRUE(unknown);
  EXPECT_FALSE(unknown->ok);
  EXPECT_EQ(unknown->error, "unknown_model_id");
  EXPECT_EQ(unknown->state, "idle");
  const auto invalid = fetch(822, ipc::MessageType::FetchCatalogModel, R"({"model_id":1})");
  ASSERT_TRUE(invalid);
  EXPECT_EQ(invalid->error, "invalid_request");

  const auto started =
      fetch(823, ipc::MessageType::FetchCatalogModel, ipc::BuildFetchCatalogModelRequest({}));
  ASSERT_TRUE(started);
  EXPECT_TRUE(started->ok) << started->error.value_or("");
  EXPECT_EQ(started->model_id, "zenz");
  std::optional<ipc::CatalogFetchResponse> done;
  for (int i = 0; i < 1000; ++i) {
    done = fetch(824, ipc::MessageType::QueryCatalogFetch, "{}");
    if (!done || done->state == "done") break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_TRUE(done);
  ASSERT_EQ(done->state, "done");
  EXPECT_EQ(done->status, "downloaded") << done->result_error;
  EXPECT_EQ(done->received_bytes, 4096u);
  EXPECT_EQ(done->total_bytes, 4096u);
  EXPECT_EQ(azookey::core::Utf8Path(done->path),
            azookey::host::DefaultZenzaiModelDirectory(models) / "zenz.gguf");
  config.catalog_fetch->Shutdown();
  RemovePathNoThrow(root);
}

// DEV-1840 (model-management-spec section 4.4): CancelCatalogFetch stops the running fetch of
// the id it names, which QueryCatalogFetch then reports as failed / "cancelled".
TEST_F(DispatcherTest, CancelCatalogFetchStopsTheRunningFetchOfThatId) {
  const auto root = std::filesystem::path(temp_directory.File("azookey_dispatcher_cancel"));
  RemovePathNoThrow(root);
  const auto models = root / "models";
  std::filesystem::create_directories(models);
  const auto matcher = CatalogTestMatcher(models);
  auto config = DefaultDispatcherConfig();
  config.models_dir = models;
  config.catalog_matcher = matcher;
  config.catalog_fetch = std::make_shared<azookey::host::CatalogFetchService>(
      matcher, [] { return std::make_unique<UntilCancelledDownloader>(); }, [] { return true; });
  azookey::host::Dispatcher fetch_dispatcher(&engine, &scheduler, &user_dict, config);

  const auto handshake = fetch_dispatcher.Dispatch(MakeReq(
      840, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(CatalogTestHandshake())));
  ASSERT_TRUE(handshake);
  const auto capabilities = ipc::ParseHandshakeResponse(handshake->payload_json)->capabilities;
  EXPECT_NE(std::find(capabilities.begin(), capabilities.end(), "cancel_catalog_fetch"),
            capabilities.end());

  const auto send = [&](uint64_t id, ipc::MessageType type, const std::string& payload) {
    const auto response = fetch_dispatcher.Dispatch(MakeReq(id, type, payload));
    EXPECT_TRUE(response.has_value());
    if (response) EXPECT_EQ(response->type, type);
    return response ? ipc::ParseCatalogFetchResponse(response->payload_json) : std::nullopt;
  };
  const auto idle = send(841, ipc::MessageType::CancelCatalogFetch,
                         ipc::BuildCancelCatalogFetchRequest({"zenz"}));
  ASSERT_TRUE(idle);
  EXPECT_FALSE(idle->ok);
  EXPECT_EQ(idle->error, "not_running");
  EXPECT_EQ(idle->state, "idle");
  const auto invalid = send(842, ipc::MessageType::CancelCatalogFetch, "{}");
  ASSERT_TRUE(invalid);
  EXPECT_EQ(invalid->error, "invalid_request");

  const auto started =
      send(843, ipc::MessageType::FetchCatalogModel, ipc::BuildFetchCatalogModelRequest({}));
  ASSERT_TRUE(started);
  ASSERT_TRUE(started->ok) << started->error.value_or("");
  const auto cancelled = send(844, ipc::MessageType::CancelCatalogFetch,
                              ipc::BuildCancelCatalogFetchRequest({"zenz"}));
  ASSERT_TRUE(cancelled);
  EXPECT_TRUE(cancelled->ok) << cancelled->error.value_or("");
  EXPECT_EQ(cancelled->model_id, "zenz");
  std::optional<ipc::CatalogFetchResponse> done;
  for (int i = 0; i < 1000; ++i) {
    done = send(845, ipc::MessageType::QueryCatalogFetch, "{}");
    if (!done || done->state == "done") break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_TRUE(done);
  ASSERT_EQ(done->state, "done");
  EXPECT_EQ(done->status, "failed");
  EXPECT_EQ(done->result_error, "cancelled");
  EXPECT_TRUE(done->path.empty());
  config.catalog_fetch->Shutdown();
  RemovePathNoThrow(root);
}

TEST_F(DispatcherTest, CatalogFetchWithoutAServiceOrBeforeTheHandshakeIsRefused) {
  auto without = dispatcher.Dispatch(MakeReq(830, ipc::MessageType::QueryCatalogFetch, "{}"));
  ASSERT_TRUE(without);
  auto parsed = ipc::ParseCatalogFetchResponse(without->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_FALSE(parsed->ok);
  EXPECT_EQ(parsed->error, "catalog_unavailable");
  const auto handshake = dispatcher.Dispatch(MakeReq(
      831, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(CatalogTestHandshake())));
  ASSERT_TRUE(handshake);
  const auto capabilities = ipc::ParseHandshakeResponse(handshake->payload_json)->capabilities;
  EXPECT_EQ(std::find(capabilities.begin(), capabilities.end(), "fetch_catalog_model"),
            capabilities.end());
  EXPECT_EQ(std::find(capabilities.begin(), capabilities.end(), "cancel_catalog_fetch"),
            capabilities.end());
  const auto cancel_without = dispatcher.Dispatch(MakeReq(
      833, ipc::MessageType::CancelCatalogFetch, ipc::BuildCancelCatalogFetchRequest({"zenz"})));
  ASSERT_TRUE(cancel_without);
  parsed = ipc::ParseCatalogFetchResponse(cancel_without->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->error, "catalog_unavailable");

  auto config = DefaultDispatcherConfig();
  config.handshake_token = "expected-token";
  azookey::host::Dispatcher token_dispatcher(&engine, &scheduler, &user_dict, config);
  const auto before = token_dispatcher.Dispatch(
      MakeReq(832, ipc::MessageType::FetchCatalogModel, ipc::BuildFetchCatalogModelRequest({})));
  ASSERT_TRUE(before);
  parsed = ipc::ParseCatalogFetchResponse(before->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_FALSE(parsed->ok);
  EXPECT_EQ(parsed->error, "not authenticated");
  const auto cancel_before = token_dispatcher.Dispatch(MakeReq(
      834, ipc::MessageType::CancelCatalogFetch, ipc::BuildCancelCatalogFetchRequest({"zenz"})));
  ASSERT_TRUE(cancel_before);
  parsed = ipc::ParseCatalogFetchResponse(cancel_before->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->error, "not authenticated");
}

#if !AZOOKEY_WITH_LLAMA_CPP
// The header-only GGUF loads only in the probe-only (no llama.cpp) build.
TEST_F(DispatcherTest, ListModelsReportsTheModelTheLiveEngineLoaded) {
  const auto root = std::filesystem::path(temp_directory.File("azookey_dispatcher_list_loaded"));
  RemovePathNoThrow(root);
  std::filesystem::create_directories(root);
  const auto model = root / "live.gguf";
  {
    // magic, v3, one tensor, one key: general.architecture = "gpt2".
    std::string bytes = "GGUF";
    const auto u32 = [&](uint32_t v) {
      for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    const auto u64 = [&](uint64_t v) {
      for (int i = 0; i < 8; ++i) bytes.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    u32(3);
    u64(1);
    u64(1);
    const std::string key = "general.architecture";
    u64(key.size());
    bytes += key;
    u32(8);
    u64(4);
    bytes += "gpt2";
    std::ofstream out(model, std::ios::binary);
    out << bytes;
  }
  azookey::host::ModelLoadOptions load;
  load.path = azookey::core::PathToUtf8(model);
  ASSERT_TRUE(engine.LoadModelWithResult(load).ok);
  auto config = DefaultDispatcherConfig();
  config.models_dir = root;
  azookey::host::Dispatcher models_dispatcher(&engine, &scheduler, &user_dict, config);
  const auto response =
      models_dispatcher.Dispatch(MakeReq(804, ipc::MessageType::ListModels, "{}"));
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseListModelsResponse(response->payload_json);
  ASSERT_TRUE(parsed && parsed->models.size() == 1u);
  EXPECT_TRUE(parsed->models[0].valid) << parsed->models[0].last_error;
  EXPECT_EQ(parsed->models[0].last_load_status, "success");
  EXPECT_EQ(parsed->models[0].metadata.model_family, "gpt2");
  RemovePathNoThrow(root);
}
#endif

TEST_F(DispatcherTest, BenchmarkModelRejectsInvalidRequestsWithoutTouchingTheLiveEngine) {
  const bool loaded_before = engine.model_loaded();
  const auto bench = [&](uint64_t id, const std::string& payload) {
    const auto response =
        dispatcher.Dispatch(MakeReq(id, ipc::MessageType::BenchmarkModel, payload));
    EXPECT_TRUE(response.has_value());
    return response ? ipc::ParseBenchmarkModelResponse(response->payload_json) : std::nullopt;
  };
  const auto malformed = bench(811, "{}");
  ASSERT_TRUE(malformed);
  EXPECT_EQ(malformed->status, "error");
  EXPECT_EQ(malformed->error, "invalid_request");
  const auto unconfigured = bench(812, R"({"path":"definitely-missing.gguf"})");
  ASSERT_TRUE(unconfigured);
  EXPECT_EQ(unconfigured->status, "error");
  EXPECT_EQ(unconfigured->error, "models_dir_unavailable");

  const auto root = std::filesystem::path(temp_directory.File("azookey_dispatcher_benchmark"));
  RemovePathNoThrow(root);
  std::filesystem::create_directories(root / "models");
  {
    std::ofstream out(root / "models" / "broken.gguf", std::ios::binary);
    out << "NOPE";
    std::ofstream outside(root / "outside.gguf", std::ios::binary);
    outside << "NOPE";
  }
  auto config = DefaultDispatcherConfig();
  config.models_dir = root / "models";
  const auto settings_path = root / "settings.json";
  azookey::host::SettingsStore settings_store(settings_path);
  azookey::host::Dispatcher models_dispatcher(&engine, &scheduler, &user_dict, config,
                                              &settings_store);
  const auto bench_in = [&](uint64_t id, const std::filesystem::path& path) {
    ipc::BenchmarkModelRequest request;
    request.path = azookey::core::PathToUtf8(path);
    const auto response = models_dispatcher.Dispatch(
        MakeReq(id, ipc::MessageType::BenchmarkModel, ipc::BuildBenchmarkModelRequest(request)));
    EXPECT_TRUE(response.has_value());
    return response ? ipc::ParseBenchmarkModelResponse(response->payload_json) : std::nullopt;
  };
  // Like ListModels, only paths under the models directory are accepted.
  const auto outside = bench_in(813, root / "outside.gguf");
  ASSERT_TRUE(outside);
  EXPECT_EQ(outside->error, "path_outside_models_root");
  const auto broken = bench_in(814, root / "models" / "broken.gguf");
  ASSERT_TRUE(broken);
  EXPECT_EQ(broken->error, "invalid_model");
  {
    // A second benchmark while one runs is refused rather than queued.
    const auto running = azookey::host::TryAcquireBenchmarkSlot();
    ASSERT_TRUE(running.owns_lock());
    const auto busy = bench_in(815, root / "models" / "broken.gguf");
    ASSERT_TRUE(busy);
    EXPECT_EQ(busy->status, "error");
    EXPECT_EQ(busy->error, "busy");
  }
  EXPECT_EQ(engine.model_loaded(), loaded_before);
  EXPECT_FALSE(std::filesystem::exists(settings_path));  // Rejections are not history.

  // Scanner-valid GGUF header without tensors: exercises the load attempt,
  // using the mock runtime or returning load_failed with a real loader.
  std::string gguf = "GGUF";
  const auto integer = [&gguf](uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) gguf.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  };
  const auto text = [&gguf, &integer](const char* value) {
    const std::string s(value);
    integer(s.size(), 8);
    gguf += s;
  };
  integer(3, 4);
  integer(1, 8);
  integer(3, 8);
  text("general.name");
  integer(8, 4);
  text("fixture");
  text("general.architecture");
  integer(8, 4);
  text("gpt2");
  text("general.file_type");
  integer(4, 4);
  integer(15, 4);
  {
    std::ofstream out(root / "models" / "attempt.gguf", std::ios::binary);
    out << gguf;
  }
  const auto attempted = bench_in(816, root / "models" / "attempt.gguf");
  ASSERT_TRUE(attempted);
  ASSERT_NE(attempted->error, "invalid_model");
  std::ifstream settings_file(settings_path, std::ios::binary);
  const std::string settings_text((std::istreambuf_iterator<char>(settings_file)),
                                  std::istreambuf_iterator<char>());
  settings_file.close();
  const auto saved = ipc::json::Parse(settings_text);
  ASSERT_TRUE(saved && saved->Find("model"));
  const auto* history = saved->Find("model")->GetArray("benchmarkHistory");
  ASSERT_TRUE(history);
  ASSERT_EQ(history->size(), 1u);
  EXPECT_EQ(history->front().GetString("path"),
            azookey::core::PathToUtf8(
                std::filesystem::weakly_canonical(root / "models" / "attempt.gguf")));
  EXPECT_EQ(history->front().GetString("status"), attempted->status);
  EXPECT_EQ(history->front().GetString("backend"), attempted->backend);
  EXPECT_EQ(attempted->backend, "cpu");
  EXPECT_EQ(history->front().GetNumber("load_ms"), attempted->load_ms);
  EXPECT_EQ(history->front().GetNumber("rss_mb"), attempted->rss_mb);
  EXPECT_EQ(history->front().GetUInt("iterations_completed"), attempted->iterations_completed);
  EXPECT_TRUE(history->front().GetString("completedAt"));
  // Persistence failure leaves the same benchmark outcome available to the client.
  {
    std::ofstream invalid(settings_path, std::ios::binary);
    invalid << "{ not json";
  }
  const auto unpersisted = bench_in(817, root / "models" / "attempt.gguf");
  ASSERT_TRUE(unpersisted);
  EXPECT_EQ(unpersisted->status, attempted->status);
  EXPECT_EQ(unpersisted->error, attempted->error);
  std::ifstream original(settings_path, std::ios::binary);
  EXPECT_EQ(
      std::string((std::istreambuf_iterator<char>(original)), std::istreambuf_iterator<char>()),
      "{ not json");
  original.close();
  EXPECT_EQ(engine.model_loaded(), loaded_before);
  RemovePathNoThrow(root);
}

TEST(DispatcherTraceTest, CorrelatesHostPhasesWithoutLoggingInput) {
  ScopedTempDirectory temp_directory;
  const auto log_dir = std::filesystem::path(temp_directory.File("azookey_host_trace_phase_test"));
  RemovePathNoThrow(log_dir);
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = log_dir;
  azookey::logging::RuntimeLogger logger(options);
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                        {}, &logger);
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig(),
                                       nullptr, nullptr, &logger);

  ipc::Envelope request;
  request.version = 1;
  request.request_id = 42;
  request.trace_id = "018fd2c2-2a3e-7c9a-b8e1-7f3a92d4c5e2";
  request.type = ipc::MessageType::QueryCandidates;
  ipc::QueryCandidatesRequest query;
  query.reading = "にほん";
  query.max_candidates = 10;
  request.payload_json = ipc::BuildQueryCandidatesRequest(query);
  const auto response = dispatcher.Dispatch(request);
  ASSERT_TRUE(response);
  EXPECT_EQ(response->trace_id, request.trace_id);

  std::vector<std::string> phases;
  ASSERT_TRUE(std::filesystem::exists(log_dir));
  for (const auto& file : std::filesystem::directory_iterator(log_dir)) {
    if (file.path().extension() != ".jsonl") continue;
    std::ifstream stream(file.path());
    for (std::string line; std::getline(stream, line);) {
      const auto record = ipc::json::Parse(line);
      ASSERT_TRUE(record);
      if (record->GetString("event") != "trace_phase") continue;
      EXPECT_EQ(record->GetString("trace_id"), request.trace_id);
      EXPECT_EQ(record->GetUInt("request_id"), request.request_id);
      ASSERT_TRUE(record->GetNumber("latency_ms"));
      EXPECT_GE(*record->GetNumber("latency_ms"), 0.0);
      EXPECT_EQ(record->GetString("result"), "ok");
      EXPECT_EQ(line.find(query.reading), std::string::npos);
      ASSERT_TRUE(record->GetString("phase"));
      if (record->GetString("phase") == "model_inference")
        EXPECT_EQ(record->GetString("backend"), "cpu");
      phases.push_back(*record->GetString("phase"));
    }
  }
  EXPECT_NE(std::find(phases.begin(), phases.end(), "host_queue_wait"), phases.end());
  EXPECT_NE(std::find(phases.begin(), phases.end(), "model_inference"), phases.end());
  EXPECT_NE(std::find(phases.begin(), phases.end(), "rerank"), phases.end());
  RemovePathNoThrow(log_dir);
}

TEST(DispatcherTraceTest, InvalidClientTraceIdNeverEntersHostPhaseLog) {
  ScopedTempDirectory temp_directory;
  const auto log_dir =
      std::filesystem::path(temp_directory.File("azookey_host_invalid_trace_test"));
  RemovePathNoThrow(log_dir);
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = log_dir;
  azookey::logging::RuntimeLogger logger(options);
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                        {}, &logger);
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig(),
                                       nullptr, nullptr, &logger);

  ipc::QueryCandidatesRequest query;
  query.reading = "にほん";
  query.max_candidates = 10;
  for (const auto& invalid : {std::string("private input\nsecond line"), std::string(1024, 'x'),
                              std::string("018fd2c2-2a3e-4c9a-b8e1-7f3a92d4c5e2")}) {
    ipc::Envelope request;
    request.version = 1;
    request.request_id = 42;
    request.trace_id = invalid;
    request.type = ipc::MessageType::QueryCandidates;
    request.payload_json = ipc::BuildQueryCandidatesRequest(query);
    const auto response = dispatcher.Dispatch(request);
    ASSERT_TRUE(response);
    EXPECT_EQ(response->trace_id, invalid);
  }

  if (std::filesystem::exists(log_dir)) {
    for (const auto& file : std::filesystem::directory_iterator(log_dir)) {
      if (file.path().extension() != ".jsonl") continue;
      std::ifstream stream(file.path());
      for (std::string line; std::getline(stream, line);) {
        EXPECT_EQ(line.find("private input"), std::string::npos);
        EXPECT_EQ(line.find(std::string(1024, 'x')), std::string::npos);
        EXPECT_EQ(line.find("018fd2c2-2a3e-4c9a-b8e1-7f3a92d4c5e2"), std::string::npos);
        const auto record = ipc::json::Parse(line);
        ASSERT_TRUE(record);
        EXPECT_NE(record->GetString("event"), "trace_phase");
      }
    }
  }
  RemovePathNoThrow(log_dir);
}

TEST_F(DispatcherTest, QueryLiveConversionReturnsBestSurface) {
  ipc::QueryLiveConversionRequest query{"にほん", ""};
  const auto request = MakeReq(21, ipc::MessageType::QueryLiveConversion,
                               ipc::BuildQueryLiveConversionRequest(query));
  const auto response = dispatcher.Dispatch(request);
  ASSERT_TRUE(response);
  EXPECT_EQ(response->type, ipc::MessageType::QueryLiveConversion);
  EXPECT_EQ(response->request_id, request.request_id);
  EXPECT_EQ(response->trace_id, request.trace_id);
  const auto parsed = ipc::ParseQueryLiveConversionResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->surface, "日本");
  EXPECT_GE(parsed->confidence, 0.0);
  EXPECT_LE(parsed->confidence, 1.0);
}

// DEV-1442 / dynamic-punctuation-spec section 7: the Host inserts punctuation
// into the live conversion surface only when the request asks for it and both
// liveConversion and dynamicPunctuation are on, and flags the inserted mark as
// a segment without a reading. The legacy QueryCandidates live=true carrier
// follows the same rule.
TEST_F(DispatcherTest, QueryLiveConversionInsertsPunctuationOnlyWhenAskedAndEnabled) {
  // Long enough, and ending in "です", for the sentence-final rule.
  const std::string kana = "きょうはいいてんきです";
  const auto live = [&](uint64_t id, bool auto_punctuation) {
    ipc::QueryLiveConversionRequest request{kana, ""};
    request.auto_punctuation = auto_punctuation;
    const auto response = dispatcher.Dispatch(MakeReq(
        id, ipc::MessageType::QueryLiveConversion, ipc::BuildQueryLiveConversionRequest(request)));
    EXPECT_TRUE(response.has_value());
    return response ? ipc::ParseQueryLiveConversionResponse(response->payload_json) : std::nullopt;
  };
  const auto ends_with_period = [](const std::string& text) {
    const std::string period = "。";
    return text.size() > period.size() &&
           text.compare(text.size() - period.size(), period.size(), period) == 0;
  };

  // The setting is off by default: the request flag alone changes nothing.
  const auto off = live(1401, true);
  ASSERT_TRUE(off);
  const auto plain = off->surface;
  EXPECT_FALSE(ends_with_period(plain));
  EXPECT_TRUE(off->segments.empty());

  auto config = engine.config();
  config.dynamic_punctuation = true;
  config.punctuation_rules_path = "";
  engine.ApplyConfig(config);

  const auto on = live(1402, true);
  ASSERT_TRUE(on);
  EXPECT_EQ(on->surface, plain + "。");
  ASSERT_GE(on->segments.size(), 2u);
  EXPECT_FALSE(on->segments.front().auto_punctuation);
  EXPECT_EQ(on->segments.front().reading, kana);
  EXPECT_TRUE(on->segments.back().auto_punctuation);
  EXPECT_EQ(on->segments.back().surface, "。");
  EXPECT_TRUE(on->segments.back().reading.empty());
  std::string joined;
  for (const auto& segment : on->segments) joined += segment.surface;
  EXPECT_EQ(joined, on->surface);

  // onPause typing sends false (section 7.1.1): no punctuation, no segments.
  const auto typing = live(1403, false);
  ASSERT_TRUE(typing);
  EXPECT_EQ(typing->surface, plain);
  EXPECT_TRUE(typing->segments.empty());

  // The legacy carrier, for a Host that does not advertise query_live_conversion.
  ipc::QueryCandidatesRequest legacy;
  legacy.reading = kana;
  legacy.live = true;
  legacy.auto_punctuation = true;
  const auto legacy_response = dispatcher.Dispatch(
      MakeReq(1404, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(legacy)));
  ASSERT_TRUE(legacy_response);
  const auto legacy_parsed = ipc::ParseQueryCandidatesResponse(legacy_response->payload_json);
  ASSERT_TRUE(legacy_parsed && !legacy_parsed->candidates.empty());
  EXPECT_EQ(legacy_parsed->candidates.front().surface, plain + "。");
  ASSERT_FALSE(legacy_parsed->segments.empty());
  EXPECT_TRUE(legacy_parsed->segments.back().auto_punctuation);

  // liveConversion off disables the feature even with dynamicPunctuation on.
  config.enable_live_conversion = false;
  engine.ApplyConfig(config);
  const auto disabled = live(1405, true);
  ASSERT_TRUE(disabled);
  EXPECT_EQ(disabled->surface, plain);
  EXPECT_TRUE(disabled->segments.empty());
}

// DEV-2178: invalid lines of the rules file are reported to the Dispatcher's
// logger, which writes under the Host's logs directory (`--data-root` moves it).
TEST_F(DispatcherTest, PunctuationRulesWarningGoesToTheDispatcherLogger) {
  const auto root = std::filesystem::path(temp_directory.File("punctuation_root"));
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { RemovePathNoThrow(path); }
  } cleanup{root};
  std::filesystem::create_directories(root);
  const auto rules_path = root / "punctuation.tsv";
  {
    std::ofstream out(rules_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out);
    out << "not a rule\n";
  }
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = root / "logs";
  azookey::logging::RuntimeLogger logger(options);
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   nullptr, nullptr, &logger);
  auto config = engine.config();
  config.dynamic_punctuation = true;
  config.punctuation_rules_path = azookey::core::PathToUtf8(rules_path);
  engine.ApplyConfig(config);

  ipc::QueryLiveConversionRequest request{"きょうはいいてんきです", ""};
  request.auto_punctuation = true;
  ASSERT_TRUE(target
                  .Dispatch(MakeReq(1406, ipc::MessageType::QueryLiveConversion,
                                    ipc::BuildQueryLiveConversionRequest(request)))
                  .has_value());

  std::string log_text;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(root / "logs", ec)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path());
    log_text.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(log_text.find("\"event\":\"punctuation_rules_invalid_lines\""), std::string::npos)
      << log_text;
}

TEST_F(DispatcherTest, QueryLiveConversionDoesNotSaturateUserWordScore) {
  azookey::learning::UserWord word;
  word.word = "独自語";
  word.ruby = "どくじご";
  word.value = 1.5;
  ASSERT_TRUE(user_dict.Add(word));
  const auto response =
      dispatcher.Dispatch(MakeReq(23, ipc::MessageType::QueryLiveConversion,
                                  ipc::BuildQueryLiveConversionRequest({word.ruby, ""})));
  ASSERT_TRUE(response);
  const auto parsed = ipc::ParseQueryLiveConversionResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  ASSERT_EQ(parsed->surface, word.word);
  EXPECT_GT(parsed->confidence, 0.5);
  EXPECT_LT(parsed->confidence, 1.0);
}

TEST_F(DispatcherTest, QueryLiveConversionSuppressesPreCanceledReply) {
  scheduler.Cancel(22);
  ipc::QueryLiveConversionRequest query{"わたし", ""};
  const auto response = dispatcher.Dispatch(MakeReq(22, ipc::MessageType::QueryLiveConversion,
                                                    ipc::BuildQueryLiveConversionRequest(query)));
  EXPECT_FALSE(response);
  EXPECT_FALSE(scheduler.IsCanceled(22));
}

TEST_F(DispatcherTest, QueryPredictionsReturnsWordCandidatesAndCorrelatesEnvelope) {
  const ipc::QueryPredictionsRequest query{"にほん", "私は", "word", std::nullopt, false};
  const auto request =
      MakeReq(24, ipc::MessageType::QueryPredictions, ipc::BuildQueryPredictionsRequest(query));
  const auto response = dispatcher.Dispatch(request);
  ASSERT_TRUE(response);
  EXPECT_EQ(response->type, request.type);
  EXPECT_EQ(response->request_id, request.request_id);
  EXPECT_EQ(response->trace_id, request.trace_id);
  const auto parsed = ipc::ParseQueryPredictionsResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_TRUE(parsed->ok);
  ASSERT_FALSE(parsed->predictions.empty());
  EXPECT_EQ(parsed->predictions.front().surface, "日本");
  EXPECT_EQ(parsed->predictions.front().reading, "にほん");
}

TEST_F(DispatcherTest, QueryPredictionsRejectsUnsupportedModeAndMalformedRequest) {
  ipc::QueryPredictionsRequest query{"にほん", "", "phrase", std::nullopt, false};
  const auto unsupported = dispatcher.Dispatch(
      MakeReq(25, ipc::MessageType::QueryPredictions, ipc::BuildQueryPredictionsRequest(query)));
  ASSERT_TRUE(unsupported);
  const auto parsed_unsupported = ipc::ParseQueryPredictionsResponse(unsupported->payload_json);
  ASSERT_TRUE(parsed_unsupported);
  EXPECT_FALSE(parsed_unsupported->ok);
  EXPECT_EQ(parsed_unsupported->error, "unsupported_prediction_mode");
  EXPECT_TRUE(parsed_unsupported->predictions.empty());
  query.mode = "sentence";
  const auto sentence = dispatcher.Dispatch(
      MakeReq(28, ipc::MessageType::QueryPredictions, ipc::BuildQueryPredictionsRequest(query)));
  ASSERT_TRUE(sentence);
  const auto parsed_sentence = ipc::ParseQueryPredictionsResponse(sentence->payload_json);
  ASSERT_TRUE(parsed_sentence);
  EXPECT_FALSE(parsed_sentence->ok);
  EXPECT_EQ(parsed_sentence->error, "unsupported_prediction_mode");

  const auto malformed =
      dispatcher.Dispatch(MakeReq(26, ipc::MessageType::QueryPredictions, R"({"kana":"にほん"})"));
  ASSERT_TRUE(malformed);
  const auto parsed_malformed = ipc::ParseQueryPredictionsResponse(malformed->payload_json);
  ASSERT_TRUE(parsed_malformed);
  EXPECT_FALSE(parsed_malformed->ok);
  EXPECT_EQ(parsed_malformed->error, "invalid_request");
}

TEST_F(DispatcherTest, QueryPredictionsSuppressesPreCanceledReply) {
  scheduler.Cancel(27);
  const auto response = dispatcher.Dispatch(
      MakeReq(27, ipc::MessageType::QueryPredictions,
              ipc::BuildQueryPredictionsRequest({"にほん", "", "word", std::nullopt, false})));
  EXPECT_FALSE(response);
  EXPECT_FALSE(scheduler.IsCanceled(27));
}

TEST_F(DispatcherTest, QueryBatchConversionReturnsSingleSegment) {
  ipc::QueryBatchConversionRequest q;
  q.reading = "にほん";
  q.raw_romaji = "nihon";
  q.mode = "neural";
  q.max_candidates = 10;
  auto env =
      MakeReq(22, ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(q));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseQueryBatchConversionResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->partial);
  EXPECT_FALSE(parsed->canceled);
  ASSERT_EQ(parsed->segments.size(), 1u);
  EXPECT_EQ(parsed->segments.front().reading, "にほん");
  ASSERT_FALSE(parsed->segments.front().candidates.empty());
  EXPECT_EQ(parsed->segments.front().candidates.front().surface, "日本");
  EXPECT_EQ(parsed->full_surface, "日本");
}

TEST_F(DispatcherTest, QueryBatchConversionAddsEnglishOnlyToASingleNeuralSegment) {
  constexpr auto kEnglish = static_cast<uint8_t>(azookey::core::CandidateTag::English);
  const auto query = [&](uint64_t id, const std::string& reading, const std::string& mode,
                         bool english, const std::string& raw_romaji = "nihon",
                         bool secure = false) {
    ipc::QueryBatchConversionRequest q;
    q.reading = reading;
    q.raw_romaji = raw_romaji;
    q.mode = mode;
    q.ai_allowed = true;
    q.max_candidates = 1;
    q.english_candidates = english;
    q.secure = secure;
    const auto resp = dispatcher.Dispatch(MakeReq(id, ipc::MessageType::QueryBatchConversion,
                                                  ipc::BuildQueryBatchConversionRequest(q)));
    EXPECT_TRUE(resp.has_value());
    auto parsed = resp ? ipc::ParseQueryBatchConversionResponse(resp->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? std::move(parsed->segments) : std::vector<ipc::BatchConversionSegment>{};
  };
  const auto english_of = [&](const ipc::BatchConversionSegment& segment) {
    std::vector<std::string> surfaces;
    for (const auto& c : segment.candidates) {
      if (c.tag != kEnglish) continue;
      surfaces.push_back(c.surface);
      EXPECT_EQ(c.reading, "nihon");
    }
    return surfaces;
  };

  // English is placed after max_candidates truncates the kana candidates.
  const auto single = query(1101, "にほん", "neural", true);
  ASSERT_EQ(single.size(), 1u);
  ASSERT_FALSE(single.front().candidates.empty());
  EXPECT_EQ(single.front().candidates.front().surface, "日本");
  EXPECT_EQ(english_of(single.front()), (std::vector<std::string>{"nihon", "Nihon", "NIHON"}));
  EXPECT_EQ(single.front().candidates.size(), 4u);

  // Older TIPs (flag absent) see what they saw before.
  const auto without = query(1102, "にほん", "neural", false);
  ASSERT_EQ(without.size(), 1u);
  EXPECT_TRUE(english_of(without.front()).empty());

  // A split reading has no per-segment romaji, so no segment gets English.
  const auto split = query(1103, "にほん。にほん", "neural", true);
  ASSERT_EQ(split.size(), 2u);
  for (const auto& segment : split) EXPECT_TRUE(english_of(segment).empty());

  // ai-cleanup is out of scope, even when it falls back to neural.
  const auto cleanup = query(1104, "にほん", "ai-cleanup", true);
  ASSERT_EQ(cleanup.size(), 1u);
  EXPECT_TRUE(english_of(cleanup.front()).empty());

  // Without the romaji there is nothing to build English from.
  const auto no_romaji = query(1105, "にほん", "neural", true, "");
  ASSERT_EQ(no_romaji.size(), 1u);
  EXPECT_TRUE(english_of(no_romaji.front()).empty());

  // M63 section 9.4: a secure batch, or one from a TIP that does not say it
  // is not secure, never turns the romaji into English candidates.
  const auto secure = query(1106, "にほん", "neural", true, "nihon", true);
  ASSERT_EQ(secure.size(), 1u);
  EXPECT_TRUE(english_of(secure.front()).empty());
  const auto unmarked = dispatcher.Dispatch(
      MakeReq(1108, ipc::MessageType::QueryBatchConversion,
              R"({"reading":"にほん","raw_romaji":"nihon","mode":"neural","max_candidates":1,)"
              R"("english_candidates":true})"));
  ASSERT_TRUE(unmarked.has_value());
  const auto parsed_unmarked = ipc::ParseQueryBatchConversionResponse(unmarked->payload_json);
  ASSERT_TRUE(parsed_unmarked.has_value());
  ASSERT_EQ(parsed_unmarked->segments.size(), 1u);
  EXPECT_TRUE(english_of(parsed_unmarked->segments.front()).empty());
  EXPECT_EQ(parsed_unmarked->segments.front().candidates.front().surface, "日本");
}

namespace {
class EmptyConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string&, const azookey::core::ConversionContext&) override {
    return {};
  }
  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}
};
}  // namespace

// A segment with no kana candidate keeps its kana fallback first; English must
// not take that slot (spec §4.1.1).
TEST(DispatcherBatchEnglishTest, NoKanaCandidatesMeansNoEnglish) {
  azookey::host::InferenceEngine engine(std::make_unique<EmptyConverter>(), nullptr, {});
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());
  ipc::QueryBatchConversionRequest q;
  q.reading = "にほん";
  q.raw_romaji = "nihon";
  q.mode = "neural";
  q.english_candidates = true;
  q.secure = false;
  ipc::Envelope env;
  env.version = 1;
  env.request_id = 1107;
  env.type = ipc::MessageType::QueryBatchConversion;
  env.payload_json = ipc::BuildQueryBatchConversionRequest(q);
  const auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  const auto parsed = ipc::ParseQueryBatchConversionResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed->segments.size(), 1u);
  const auto& candidates = parsed->segments.front().candidates;
  ASSERT_EQ(candidates.size(), 1u);
  EXPECT_EQ(candidates.front().source, "fallback");
  for (const auto& c : candidates)
    EXPECT_NE(c.tag, static_cast<uint8_t>(azookey::core::CandidateTag::English)) << c.surface;
}

TEST_F(DispatcherTest, CleanupWithNoBackendFallsBackToNeural) {
  ipc::QueryBatchConversionRequest request;
  request.mode = "ai-cleanup";
  request.ai_allowed = true;
  request.reading = "にほん";
  request.secure = false;
  const auto response = dispatcher.Dispatch(MakeReq(
      825, ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(request)));
  ASSERT_TRUE(response);
  const auto parsed = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->full_surface, "日本");
}

TEST_F(DispatcherTest, CleanupUsesSharedBackendAndPreservesInputOnFailureOrSecureGate) {
  const auto path = temp_directory.File("azookey_cleanup_settings.json");
  {
    std::ofstream file(path);
    file
        << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})";
  }
  azookey::host::SettingsStore settings(path);
  settings.Load();
  unsigned calls = 0;
  unsigned status = 200;
  auto transport_error = azookey::host::AiErrorClass::None;
  std::string sent;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string& body, const auto*, auto) {
        ++calls;
        sent = body;
        return azookey::host::AiHttpResponse{
            status, R"({"choices":[{"message":{"content":"日本。"}}]})", transport_error};
      });
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config, &settings);
  ipc::QueryBatchConversionRequest request;
  request.mode = "ai-cleanup";
  request.reading = "にほん";
  request.raw_romaji = "nihno";
  request.ai_allowed = request.external_ai_allowed = true;
  request.secure = false;
  const auto query = [&](uint64_t id) {
    const auto response = handler.Dispatch(MakeReq(id, ipc::MessageType::QueryBatchConversion,
                                                   ipc::BuildQueryBatchConversionRequest(request)));
    return response ? ipc::ParseQueryBatchConversionResponse(response->payload_json) : std::nullopt;
  };
  auto result = query(826);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本");
  EXPECT_NE(sent.find("nihno"), std::string::npos);
  EXPECT_EQ(result->segments.front().candidates.front().source, "llm");
  request.auto_punctuation = true;
  result = query(827);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本。");
  request.ai_backend = "none";
  const auto before_override = calls;
  result = query(831);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本");
  EXPECT_EQ(calls, before_override);
  {
    std::ofstream file(path);
    file
        << R"({"aiBackend":"none","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})";
  }
  settings.Reload();
  request.ai_backend = "openai";
  result = query(832);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本。");
  EXPECT_EQ(calls, before_override + 1);
  status = 401;
  result = query(828);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本");
  ASSERT_TRUE(result->error_class);
  EXPECT_EQ(*result->error_class, "Auth");
  status = 429;
  result = query(833);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本");
  ASSERT_TRUE(result->error_class);
  EXPECT_EQ(*result->error_class, "RateLimit");
  status = 0;
  transport_error = azookey::host::AiErrorClass::Timeout;
  result = query(834);
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->error_class);
  EXPECT_EQ(*result->error_class, "Timeout");
  transport_error = azookey::host::AiErrorClass::KeyReentry;
  result = query(835);
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->error_class);
  EXPECT_EQ(*result->error_class, "KeyReentry");
  transport_error = azookey::host::AiErrorClass::None;
  const auto before = calls;
  request.ai_allowed = false;
  result = query(829);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本");
  EXPECT_EQ(calls, before);
  request.ai_allowed = true;
  {
    std::ofstream file(path);
    file
        << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"mode":"secure"}})";
  }
  settings.Reload();
  result = query(830);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->full_surface, "日本");
  EXPECT_EQ(result->segments.front().candidates.front().source, "privacy-fallback");
  EXPECT_EQ(result->error_class, std::optional<std::string>("BlockedBySecure"));
  EXPECT_EQ(calls, before);
  RemovePathNoThrow(path);
}

// DEV-2079 / DEV-2082: a secure request, an unreadable settings file
// (privacy-and-secure-input-spec section 5.1) and SafeMode by the engine's
// state (host-availability-spec section 8.5.3) each stop ai-cleanup before any
// backend, whatever backend the request names. The reply is the one a secure
// Host setting gets: neural, not learned.
TEST_F(DispatcherTest, CleanupStopsBeforeAnyBackendWhenSecureOrInSafeMode) {
  const auto path = temp_directory.File("azookey_cleanup_stop_settings.json");
  const auto write_settings = [&](const char* json) {
    std::ofstream file(path, std::ios::trunc);
    file << json;
  };
  constexpr const char* kOpenAi =
      R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})";
  write_settings(kOpenAi);
  azookey::host::SettingsStore settings(path);
  settings.Load();
  unsigned calls = 0;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string&, const auto*, auto) {
        ++calls;
        return azookey::host::AiHttpResponse{200,
                                             R"({"choices":[{"message":{"content":"日本。"}}]})"};
      });
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config, &settings);
  ipc::QueryBatchConversionRequest request;
  request.mode = "ai-cleanup";
  request.reading = "にほん";
  request.raw_romaji = "nihno";
  request.ai_allowed = request.external_ai_allowed = true;
  request.ai_backend = "openai";
  request.secure = false;
  const auto query = [&](uint64_t id, const ipc::QueryBatchConversionRequest& batch) {
    const auto response = handler.Dispatch(MakeReq(id, ipc::MessageType::QueryBatchConversion,
                                                   ipc::BuildQueryBatchConversionRequest(batch)));
    return response ? ipc::ParseQueryBatchConversionResponse(response->payload_json) : std::nullopt;
  };
  const auto sent = query(836, request);
  ASSERT_TRUE(sent);
  ASSERT_FALSE(sent->segments.empty());
  EXPECT_EQ(sent->segments.front().candidates.front().source, "llm");
  ASSERT_EQ(calls, 1u);

  const auto expect_stopped = [&](uint64_t id, const ipc::QueryBatchConversionRequest& batch,
                                  const char* label) {
    const auto stopped = query(id, batch);
    ASSERT_TRUE(stopped) << label;
    EXPECT_EQ(stopped->full_surface, "日本") << label;
    ASSERT_FALSE(stopped->segments.empty()) << label;
    EXPECT_EQ(stopped->segments.front().candidates.front().source, "privacy-fallback") << label;
    EXPECT_EQ(stopped->error_class, std::optional<std::string>("BlockedBySecure")) << label;
    EXPECT_EQ(calls, 1u) << label;
  };
  auto secure = request;
  secure.secure = true;
  expect_stopped(837, secure, "secure request");
  // An unreadable file keeps the last good AI settings but resolves privacy to secure.
  write_settings("{not json");
  settings.Reload();
  expect_stopped(838, request, "unreadable settings");
  // The SafeMode overrides in the settings give the same reply.
  write_settings(R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder",)"
                 R"("safeMode":{"enabled":true}})");
  settings.Reload();
  ASSERT_NE(engine.health_state(), azookey::host::HealthState::SafeMode);
  expect_stopped(839, request, "safe mode overrides");
  write_settings(kOpenAi);
  settings.Reload();
  // Settings without the SafeMode overrides, as after a save that raced the startup reload.
  engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
  ASSERT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);
  expect_stopped(840, request, "safe mode");
  auto local = request;
  local.ai_backend = "local-zenzai";
  expect_stopped(841, local, "safe mode, local backend");
  RemovePathNoThrow(path);
}

// DEV-2093: UpdateConfig reloads settings under the config lock, and a reload
// of an unreadable file keeps the last good AI settings and marks only privacy
// secure. A request that passed its privacy check before such a reload reads
// privacy again with the AI settings under that lock, so it reaches no backend.
// The test hook runs the reload at that point: after the check, before the lock.
TEST_F(DispatcherTest, AiRequestsReadPrivacyAgainUnderTheConfigLock) {
  const auto path = temp_directory.File("azookey_ai_config_lock_settings.json");
  const auto write_settings = [&](const char* json) {
    std::ofstream file(path, std::ios::trunc);
    file << json;
  };
  constexpr const char* kOpenAi =
      R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})";
  write_settings(kOpenAi);
  azookey::host::SettingsStore settings(path);
  settings.Load();
  unsigned calls = 0;
  bool reload_before_read = false;
  auto config = DefaultDispatcherConfig();
  ASSERT_TRUE(config.update_config_mutex);
  const auto config_mutex = config.update_config_mutex;
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string&, const auto*, auto) {
        ++calls;
        return azookey::host::AiHttpResponse{
            200, R"({"choices":[{"message":{"content":"{\"result\":\"[]\"}"}}]})"};
      });
  config.before_ai_settings_read_for_tests = [&] {
    if (!reload_before_read) return;
    reload_before_read = false;
    // As UpdateConfig does, under the lock the request takes next.
    write_settings("{not json");
    std::lock_guard lock(*config_mutex);
    settings.Reload();
  };
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config, &settings);

  ipc::QueryBatchConversionRequest batch;
  batch.mode = "ai-cleanup";
  batch.reading = "にほん";
  batch.raw_romaji = "nihno";
  batch.ai_allowed = batch.external_ai_allowed = true;
  batch.ai_backend = "openai";
  batch.secure = false;
  ipc::TransformSelectedTextRequest selection;
  selection.mode = "free";
  selection.prompt = "日本語に翻訳";
  selection.selection = "Good morning.";
  selection.secure = false;
  selection.ai_allowed = selection.external_ai_allowed = true;
  ipc::DetectAnomaliesRequest anomalies;
  anomalies.text = "今日は晴れでした。";
  anomalies.secure = false;
  anomalies.learning_allowed = true;
  const auto cleanup_request = [&](uint64_t id) {
    return MakeReq(id, ipc::MessageType::QueryBatchConversion,
                   ipc::BuildQueryBatchConversionRequest(batch));
  };
  const auto transform_request = [&](uint64_t id) {
    return MakeReq(id, ipc::MessageType::TransformSelectedText,
                   ipc::BuildTransformSelectedTextRequest(selection));
  };
  const auto anomalies_request = [&](uint64_t id) {
    return MakeReq(id, ipc::MessageType::DetectAnomalies,
                   ipc::BuildDetectAnomaliesRequest(anomalies));
  };

  // Without the reload each request reaches the backend.
  ASSERT_TRUE(handler.Dispatch(cleanup_request(845)));
  ASSERT_TRUE(handler.Dispatch(transform_request(846)));
  ASSERT_TRUE(handler.Dispatch(anomalies_request(847)));
  ASSERT_EQ(calls, 3u);

  const auto dispatch_across_reload = [&](const ipc::Envelope& request) {
    write_settings(kOpenAi);
    settings.Reload();
    reload_before_read = true;
    auto response = handler.Dispatch(request);
    EXPECT_FALSE(reload_before_read) << "the hook did not run";
    return response;
  };

  const auto cleanup = dispatch_across_reload(cleanup_request(842));
  ASSERT_TRUE(cleanup);
  const auto cleaned = ipc::ParseQueryBatchConversionResponse(cleanup->payload_json);
  ASSERT_TRUE(cleaned);
  ASSERT_FALSE(cleaned->segments.empty());
  EXPECT_EQ(cleaned->segments.front().candidates.front().source, "privacy-fallback")
      << "ai-cleanup";
  EXPECT_EQ(cleaned->error_class, std::optional<std::string>("BlockedBySecure")) << "ai-cleanup";

  const auto transformed = dispatch_across_reload(transform_request(843));
  ASSERT_TRUE(transformed);
  EXPECT_EQ(ipc::ParseTransformSelectedTextResponse(transformed->payload_json)->error_class,
            std::optional<std::string>("BlockedBySecure"))
      << "TransformSelectedText";

  const auto detected = dispatch_across_reload(anomalies_request(844));
  ASSERT_TRUE(detected);
  EXPECT_EQ(ipc::ParseDetectAnomaliesResponse(detected->payload_json)->error,
            std::optional<std::string>("blocked"))
      << "DetectAnomalies";
  EXPECT_EQ(calls, 3u);
  RemovePathNoThrow(path);
}

TEST_F(DispatcherTest, BatchConversionPreservesAllReadingsAcrossHardSplits) {
  ipc::QueryBatchConversionRequest request;
  for (int i = 0; i < 100; ++i) request.reading += "あ";
  auto response = dispatcher.Dispatch(MakeReq(23, ipc::MessageType::QueryBatchConversion,
                                              ipc::BuildQueryBatchConversionRequest(request)));
  ASSERT_TRUE(response);
  auto parsed = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  ASSERT_GT(parsed->segments.size(), 1u);
  EXPECT_FALSE(parsed->partial);
  EXPECT_FALSE(parsed->canceled);
  std::string joined_reading;
  std::string joined_surface;
  for (const auto& segment : parsed->segments) {
    EXPECT_LE(segment.reading.size(), 96u);
    ASSERT_FALSE(segment.candidates.empty());
    joined_reading += segment.reading;
    joined_surface += segment.candidates.front().surface;
  }
  EXPECT_EQ(joined_reading, request.reading);
  EXPECT_EQ(joined_surface, parsed->full_surface);
}

TEST_F(DispatcherTest, QueryCandidatesSerializesTsvDictionarySource) {
  const std::string dict_path = temp_directory.File("azookey_dispatcher_tsv_source_fixture.tsv");
  const std::string tsv_learning_path =
      temp_directory.File("azookey_dispatcher_tsv_source_learning.tsv");
  std::remove(dict_path.c_str());
  std::remove(tsv_learning_path.c_str());
  {
    std::ofstream out(dict_path);
    ASSERT_TRUE(out.is_open());
    out << "かすたむ\tカスタム\t1.0\tgeneral\n";
  }

  auto converter = std::make_unique<azookey::core::SimpleConverter>();
  ASSERT_TRUE(converter->LoadFromTsv(dict_path));
  azookey::learning::LearningStore local_store(tsv_learning_path,
                                               &azookey::learning::test::Crypto());
  azookey::host::InferenceEngine local_engine(std::move(converter), &local_store, {});
  azookey::host::RequestScheduler local_scheduler;
  azookey::host::Dispatcher local_dispatcher(&local_engine, &local_scheduler, nullptr,
                                             DefaultDispatcherConfig());

  ipc::QueryCandidatesRequest q;
  q.reading = "かすたむ";
  q.max_candidates = 10;
  auto env = MakeReq(21, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q));
  auto resp = local_dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseQueryCandidatesResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_FALSE(parsed->candidates.empty());
  EXPECT_EQ(parsed->candidates.front().surface, "カスタム");
  EXPECT_EQ(parsed->candidates.front().source, "system");

  std::remove(dict_path.c_str());
  std::remove(tsv_learning_path.c_str());
}

TEST_F(DispatcherTest, QueryCancelBeforeReply) {
  // Pre-cancel the request id. Dispatcher must return nullopt
  // (no reply for canceled requests).
  scheduler.Cancel(30);

  ipc::QueryCandidatesRequest q;
  q.reading = "わたし";
  auto env = MakeReq(30, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q));
  auto resp = dispatcher.Dispatch(env);
  EXPECT_FALSE(resp.has_value());
  EXPECT_FALSE(scheduler.IsCanceled(30));
}

TEST_F(DispatcherTest, QueryExceptionCompletesCancellationState) {
  const auto throwing_path = temp_directory.File("azookey_dispatcher_throwing_learning.tsv");
  std::remove(throwing_path.c_str());
  azookey::learning::LearningStore throwing_store(throwing_path,
                                                  &azookey::learning::test::Crypto());
  azookey::host::InferenceEngine throwing_engine(std::make_unique<ThrowingConverter>(),
                                                 &throwing_store, {});
  azookey::host::RequestScheduler throwing_scheduler;
  azookey::host::Dispatcher throwing_dispatcher(&throwing_engine, &throwing_scheduler, nullptr,
                                                DefaultDispatcherConfig());

  ipc::QueryCandidatesRequest q;
  q.reading = "わたし";
  auto env = MakeReq(31, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q));
  EXPECT_THROW((void)throwing_dispatcher.Dispatch(env), std::runtime_error);

  throwing_scheduler.Cancel(31);
  throwing_scheduler.MarkLatest(32);
  EXPECT_FALSE(throwing_scheduler.IsCanceled(31));

  std::remove(throwing_path.c_str());
}

TEST_F(DispatcherTest, AuthenticatedUnsupportedMessagesReturnExplicitTypedErrors) {
  for (const auto type : {ipc::MessageType::QueryCorrections, ipc::MessageType::UpdateUserWord,
                          ipc::MessageType::Unknown}) {
    const auto response = dispatcher.Dispatch(MakeReq(32, type, "{}"));
    ASSERT_TRUE(response.has_value()) << ipc::TypeToString(type);
    EXPECT_EQ(response->type, type);
    EXPECT_EQ(response->request_id, 32u);

    const auto payload = ipc::json::Parse(response->payload_json);
    ASSERT_TRUE(payload.has_value());
    EXPECT_EQ(payload->GetBool("ok"), false);
    EXPECT_EQ(payload->GetString("error"), "unsupported_message_type");
  }
}

TEST_F(DispatcherTest, CancelMessageNoReply) {
  ipc::CancelPayload c;
  c.target_request_id = 999;
  auto env = MakeReq(40, ipc::MessageType::Cancel, ipc::BuildCancel(c));
  auto resp = dispatcher.Dispatch(env);
  EXPECT_FALSE(resp.has_value());
  scheduler.MarkLatest(1000);
  EXPECT_FALSE(scheduler.IsCanceled(999));
}

TEST_F(DispatcherTest, CommitObservation) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitObservationRequest c;
  c.secure = false;
  c.learning_allowed = true;
  c.reading = "にほん";
  c.chosen = {"二本", "にほん", 0.4, "fallback"};
  c.shown = {{"日本", "にほん", 1.0, "static"}, c.chosen};
  c.timestamp_ms = 1700000000000ULL;
  auto env =
      MakeReq(50, ipc::MessageType::CommitObservation, ipc::BuildCommitObservationRequest(c));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseCommitObservationResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->ok);
}

// DEV-554: a resend after a pipe drop repeats the observation_id. The Dispatcher
// must answer ok=true (so the TIP stops retrying) without counting the commit
// twice in the learning store.
TEST_F(DispatcherTest, CommitObservationResendIsAcknowledgedWithoutDoubleCounting) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitObservationRequest c;
  c.secure = false;
  c.learning_allowed = true;
  c.reading = "にほん";
  c.chosen = {"二本", "にほん", 0.4, "fallback"};
  c.timestamp_ms = 1700000000000ULL;
  c.observation_id = "tip-1:9";
  const auto payload = ipc::BuildCommitObservationRequest(c);

  auto first = dispatcher.Dispatch(MakeReq(51, ipc::MessageType::CommitObservation, payload));
  ASSERT_TRUE(first.has_value());
  const auto first_parsed = ipc::ParseCommitObservationResponse(first->payload_json);
  ASSERT_TRUE(first_parsed.has_value());
  EXPECT_TRUE(first_parsed->ok);
  const size_t entries_after_first = store.size();
  const double score_after_first = store.Score("にほん", "二本", 1700000000ULL);

  // The envelope request_id differs because the TIP restarts its per-connection
  // numbering after a reconnect; only observation_id identifies the commit.
  auto resend = dispatcher.Dispatch(MakeReq(2, ipc::MessageType::CommitObservation, payload));
  ASSERT_TRUE(resend.has_value());
  const auto resend_parsed = ipc::ParseCommitObservationResponse(resend->payload_json);
  ASSERT_TRUE(resend_parsed.has_value());
  EXPECT_TRUE(resend_parsed->ok);
  EXPECT_EQ(store.size(), entries_after_first);
  EXPECT_DOUBLE_EQ(store.Score("にほん", "二本", 1700000000ULL), score_after_first);
}

// DEV-1529: an immediate Backspace penalizes only the rejected surface, with
// the context hash, and teaches the converter nothing. The row names no app
// (DEV-2635), so the penalty reaches the word in every app.
TEST_F(DispatcherTest, CommitCorrectionUndoRecordsOnlyTheReject) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitCorrectionRequest request;
  request.kind = std::string(ipc::kCorrectionKindUndo);
  request.reading = "かんじ";
  request.rejected_surface = "幹事";
  request.left_context = "今日の";
  request.secure = false;
  request.learning_allowed = true;
  request.app = ipc::AppIdentity{"Notepad.exe", "Notepad"};

  const auto response = dispatcher.Dispatch(
      MakeReq(52, ipc::MessageType::CommitCorrection, ipc::BuildCommitCorrectionRequest(request)));
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->type, ipc::MessageType::CommitCorrection);
  const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->ok);

  EXPECT_EQ(store.size(), 1u);
  const auto* rows = store.Rows("かんじ", "幹事");
  ASSERT_NE(rows, nullptr);
  ASSERT_EQ(rows->size(), 1u);
  const auto row = rows->find("");
  ASSERT_NE(row, rows->end());
  EXPECT_EQ(row->second.reject_count, 1u);
  EXPECT_EQ(row->second.accept_count, 0u);
  EXPECT_EQ(row->second.last_event, azookey::learning::LearningEventType::CorrectionReject);
  EXPECT_EQ(row->second.context_hash, azookey::learning::ContextHash("今日の"));
}

TEST_F(DispatcherTest, CommitCorrectionReconvertRecordsBothAndDeduplicatesResends) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitCorrectionRequest request;
  request.kind = std::string(ipc::kCorrectionKindReconvert);
  request.reading = "かんじ";
  request.rejected_surface = "幹事";
  request.selected_surface = "漢字";
  request.observation_id = "tip-1:12";
  request.secure = false;
  request.learning_allowed = true;
  const auto payload = ipc::BuildCommitCorrectionRequest(request);

  for (const uint64_t id : {53u, 3u}) {
    const auto response =
        dispatcher.Dispatch(MakeReq(id, ipc::MessageType::CommitCorrection, payload));
    ASSERT_TRUE(response.has_value());
    const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->ok);
  }

  const auto* accepted = store.Rows("かんじ", "漢字");
  const auto* rejected = store.Rows("かんじ", "幹事");
  ASSERT_NE(accepted, nullptr);
  ASSERT_NE(rejected, nullptr);
  ASSERT_EQ(accepted->count(""), 1u);
  ASSERT_EQ(rejected->count(""), 1u);
  EXPECT_EQ(accepted->at("").accept_count, 1u);
  EXPECT_EQ(rejected->at("").reject_count, 1u);
}

TEST_F(DispatcherTest, ExposureMetadataPreservesCommitAndCorrectionLearning) {
  EnableEventPrivacy(dispatcher);
  // Exercise the wire contract directly so the same payloads can be read by an older Host.
  const auto acknowledged = [&](uint64_t request_id, ipc::MessageType type,
                                const std::string& payload) {
    const auto response = dispatcher.Dispatch(MakeReq(request_id, type, payload));
    EXPECT_TRUE(response.has_value());
    if (!response) return false;
    const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
    EXPECT_TRUE(parsed.has_value());
    return parsed && parsed->ok;
  };
  const std::string commit = R"({
    "reading":"かんじ","chosen":{"reading":"かんじ","surface":"幹事"},
    "shown":[{"reading":"かんじ","surface":"幹事"},{"reading":"かんじ","surface":"漢字"}],
    "observation_id":"tip-1:9","timestamp_ms":1700000000500,
    "secure":false,"learning_allowed":true,
    "exposure_id":"response-42","shown_at_ms":1700000000000,"shown_candidate_indices":[0,1]
  })";
  EXPECT_TRUE(acknowledged(51, ipc::MessageType::CommitObservation, commit));
  EXPECT_TRUE(acknowledged(52, ipc::MessageType::CommitObservation, commit));
  const auto* committed = store.Rows("かんじ", "幹事");
  ASSERT_NE(committed, nullptr);
  ASSERT_EQ(committed->count(""), 1u);
  EXPECT_EQ(committed->at("").commit_count, 1u);

  const std::string correction = R"({
    "kind":"reconvert","reading":"かんじ","rejected_surface":"幹事","selected_surface":"漢字",
    "observation_id":"tip-1:10","target_observation_id":"tip-1:9",
    "secure":false,"learning_allowed":true
  })";
  EXPECT_TRUE(acknowledged(53, ipc::MessageType::CommitCorrection, correction));
  EXPECT_TRUE(acknowledged(54, ipc::MessageType::CommitCorrection, correction));
  const auto* rejected = store.Rows("かんじ", "幹事");
  const auto* accepted = store.Rows("かんじ", "漢字");
  ASSERT_NE(rejected, nullptr);
  ASSERT_NE(accepted, nullptr);
  ASSERT_EQ(rejected->count(""), 1u);
  ASSERT_EQ(accepted->count(""), 1u);
  EXPECT_EQ(rejected->at("").reject_count, 1u);
  EXPECT_EQ(accepted->at("").accept_count, 1u);

  EXPECT_FALSE(acknowledged(55, ipc::MessageType::CommitObservation, R"({
    "reading":"にほん","chosen":{"reading":"にほん","surface":"日本"},
    "shown":[{"reading":"にほん","surface":"日本"}],
    "observation_id":"tip-1:11","timestamp_ms":1700000000500,
    "secure":true,"learning_allowed":true,
    "exposure_id":"response-43","shown_at_ms":1700000000000,"shown_candidate_indices":[0]
  })"));
  EXPECT_EQ(store.Rows("にほん", "日本"), nullptr);
}

namespace {

class ExposureTestConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string& reading,
                                                const azookey::core::ConversionContext&) override {
    std::vector<azookey::core::Candidate> candidates;
    const int count = reading == "こうほ" ? 32 : 2;
    for (int i = 0; i < count; ++i) {
      candidates.push_back(
          {"候補" + std::to_string(i), reading, 100.0 - i, azookey::core::CandidateSource::Model});
    }
    return candidates;
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& reading, const azookey::core::ConversionContext& context) override {
    return Convert(reading, context);
  }
  std::vector<azookey::core::Candidate> Correct(
      const std::string& reading, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(reading, context);
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}
};

class ExposureTestCrypto final : public azookey::learning::ByteCrypto {
 public:
  explicit ExposureTestCrypto(std::function<void()> before_decrypt = {})
      : before_decrypt_(std::move(before_decrypt)) {}

  bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
    return !reject_encryption.load() && crypto_.Encrypt(plain, cipher);
  }

  bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
    if (before_decrypt_) before_decrypt_();
    return crypto_.Decrypt(cipher, plain);
  }

  std::atomic<bool> reject_encryption{false};

 private:
  std::function<void()> before_decrypt_;
  azookey::learning::test::TestByteCrypto crypto_;
};

class DispatcherExposureTest : public DispatcherTest {
 protected:
  static constexpr uint64_t kCommitMs = 1'800'000'000'000;
  static constexpr std::string_view kContext = "private-context-marker";

  static azookey::learning::RerankerTraceOptions TraceOptions() {
    azookey::learning::RerankerTraceOptions options;
    options.wall_clock_ms = [] { return kCommitMs + 1000; };
    options.flush_interval = std::chrono::hours(1);
    options.sweep_interval = std::chrono::hours(1);
    return options;
  }

  static azookey::host::EngineConfig EngineSettings() {
    azookey::host::EngineConfig config;
    config.max_candidates = 40;
    return config;
  }

  azookey::logging::RuntimeLoggerOptions LogOptions() const {
    azookey::logging::RuntimeLoggerOptions options;
    options.enabled = true;
    options.component = "host";
    options.logs_directory = temp_directory.path() / "exposure-logs";
    return options;
  }

  void SetUp() override {
    trace_engine.SetRerankerTraceStore(&trace);
    trace_engine.SetExposureClockForTests([this] { return capture_time; });
    EnableEventPrivacy(target);
  }

  ipc::QueryCandidatesResponse Query(bool secure = false, bool allowed = true,
                                     std::string_view reading = "こうほ",
                                     azookey::host::Dispatcher* receiver = nullptr) {
    ipc::QueryCandidatesRequest request;
    request.reading = reading;
    request.left_context = kContext;
    request.max_candidates = 40;
    request.secure = secure;
    request.learning_allowed = allowed;
    auto& selected_dispatcher = receiver ? *receiver : target;
    const auto response =
        selected_dispatcher.Dispatch(MakeReq(++request_id, ipc::MessageType::QueryCandidates,
                                             ipc::BuildQueryCandidatesRequest(request)));
    EXPECT_TRUE(response);
    return response ? ipc::ParseQueryCandidatesResponse(response->payload_json)
                          .value_or(ipc::QueryCandidatesResponse{})
                    : ipc::QueryCandidatesResponse{};
  }

  static uint32_t Position(const ipc::QueryCandidatesResponse& response, std::string_view surface) {
    const auto& candidates = response.candidates;
    return static_cast<uint32_t>(std::find_if(candidates.begin(), candidates.end(),
                                              [&](const auto& c) { return c.surface == surface; }) -
                                 candidates.begin());
  }

  ipc::CommitObservationRequest CommitRequest(const ipc::QueryCandidatesResponse& query,
                                              uint32_t chosen, std::string id,
                                              std::vector<uint32_t> shown) {
    ipc::CommitObservationRequest request;
    request.chosen = query.candidates.at(chosen);
    request.reading = request.chosen.reading;
    request.observation_id = std::move(id);
    request.timestamp_ms = kCommitMs;
    request.shown_at_ms = kCommitMs - 300;
    request.exposure_id = query.exposure_id;
    request.shown_candidate_indices = std::move(shown);
    request.secure = false;
    request.learning_allowed = true;
    return request;
  }

  bool SendCommit(const ipc::CommitObservationRequest& commit,
                  azookey::host::Dispatcher* receiver = nullptr) {
    return Observe(ipc::MessageType::CommitObservation, ipc::BuildCommitObservationRequest(commit),
                   receiver);
  }

  bool Observe(ipc::MessageType type, std::string payload,
               azookey::host::Dispatcher* receiver = nullptr) {
    auto& selected_dispatcher = receiver ? *receiver : target;
    const auto response = selected_dispatcher.Dispatch(MakeReq(++request_id, type, payload));
    const auto parsed =
        response ? ipc::ParseCommitObservationResponse(response->payload_json) : std::nullopt;
    return parsed && parsed->ok;
  }

  std::vector<ipc::json::Value> ReadTrace() const {
    std::ifstream input(trace_path, std::ios::binary);
    std::vector<uint8_t> cipher{std::istreambuf_iterator<char>(input),
                                std::istreambuf_iterator<char>()};
    std::vector<uint8_t> plain;
    if (!crypto.Decrypt(cipher, plain)) return {};
    const std::string text(plain.begin(), plain.end());
    EXPECT_EQ(text.find(kContext), std::string::npos);
    std::istringstream lines(text);
    std::vector<ipc::json::Value> records;
    for (std::string line; std::getline(lines, line);) {
      auto record = ipc::json::Parse(line);
      EXPECT_TRUE(record);
      if (record) records.push_back(std::move(*record));
    }
    return records;
  }

  std::filesystem::path trace_path{temp_directory.path() / "reranker_trace.jsonl.enc"};
  azookey::learning::test::TestByteCrypto crypto;
  azookey::learning::LearningStore trace_learning{temp_directory.path() / "trace-learning.tsv",
                                                  &crypto};
  ExposureTestCrypto trace_crypto;
  azookey::learning::RerankerTraceStore trace{trace_path, trace_crypto, TraceOptions()};
  azookey::logging::RuntimeLogger trace_logger{LogOptions()};
  azookey::host::InferenceEngine trace_engine{std::make_unique<ExposureTestConverter>(),
                                              &trace_learning, EngineSettings(), &trace_logger};
  azookey::host::Dispatcher target{&trace_engine, &scheduler, &user_dict,
                                   DefaultDispatcherConfig()};
  std::chrono::steady_clock::time_point capture_time{};
  uint64_t request_id = 10000;
};

class DispatcherExposurePolicyTest : public DispatcherExposureTest {
 protected:
  static constexpr std::string_view kEnabled =
      R"({"privacy":{"mode":"normal"},"reranker":{"exposureTraceEnabled":true}})";
  static constexpr std::string_view kDisabled =
      R"({"privacy":{"mode":"normal"},"reranker":{"exposureTraceEnabled":false}})";

  void SetUp() override {
    DispatcherExposureTest::SetUp();
    ASSERT_TRUE(WriteSettings(kEnabled));
    ASSERT_EQ(settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
    EnableEventPrivacy(configured_dispatcher);
  }

  bool WriteSettings(std::string_view json) {
    std::ofstream file(settings_path, std::ios::binary | std::ios::trunc);
    file << json;
    file.close();
    return file.good();
  }

  std::optional<ipc::UpdateConfigResponse> UpdateConfig(std::string_view json) {
    EXPECT_TRUE(WriteSettings(json));
    const auto response =
        configured_dispatcher.Dispatch(MakeReq(++request_id, ipc::MessageType::UpdateConfig, "{}"));
    return response ? ipc::ParseUpdateConfigResponse(response->payload_json) : std::nullopt;
  }

  ipc::QueryCandidatesResponse QueryWithSettings() {
    return Query(false, true, "こうほ", &configured_dispatcher);
  }

  std::filesystem::path settings_path{temp_directory.path() / "exposure-settings.json"};
  azookey::host::SettingsStore settings{settings_path};
  azookey::host::Dispatcher configured_dispatcher{&trace_engine, &scheduler, &user_dict,
                                                  DefaultDispatcherConfig(), &settings};
};

TEST_F(DispatcherExposurePolicyTest, PublishedOptInGatesQueryAndCommitBeforeEngineUpdate) {
  trace_engine.SetExposureTracePolicy(true, true);
  const auto issued = QueryWithSettings();
  ASSERT_TRUE(issued.exposure_id);
  ASSERT_FALSE(issued.candidates.empty());

  // Reload publishes settings privacy before UpdateConfig applies the engine's copy.
  ASSERT_TRUE(WriteSettings(kDisabled));
  ASSERT_EQ(settings.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  ASSERT_TRUE(trace_engine.config().exposure_trace_enabled);
  EXPECT_FALSE(QueryWithSettings().exposure_id);
  auto commit = CommitRequest(issued, 0, "stale-engine-opt-in", {0});
  ASSERT_TRUE(SendCommit(commit, &configured_dispatcher));
  ASSERT_TRUE(trace.Flush());
  EXPECT_EQ(trace.Stats().records, 0u);
  const auto* rows = trace_learning.Rows(commit.reading, commit.chosen.surface);
  ASSERT_NE(rows, nullptr);
  EXPECT_EQ(rows->at("").commit_count, 1u);
}

TEST_F(DispatcherExposurePolicyTest, InvalidUpdateConfigPausesTraceWithoutDroppingOptInOrQueue) {
  const auto enabled = UpdateConfig(kEnabled);
  ASSERT_TRUE(enabled && enabled->ok);
  const auto issued = QueryWithSettings();
  ASSERT_TRUE(issued.exposure_id);
  ASSERT_FALSE(issued.candidates.empty());
  ASSERT_TRUE(
      SendCommit(CommitRequest(issued, 0, "pending-before-invalid", {0}), &configured_dispatcher));

  const auto invalid = UpdateConfig("{ invalid json");
  ASSERT_TRUE(invalid);
  EXPECT_FALSE(invalid->ok);
  EXPECT_TRUE(invalid->error);
  EXPECT_TRUE(trace_engine.config().exposure_trace_enabled);
  EXPECT_FALSE(QueryWithSettings().exposure_id);
  ASSERT_TRUE(trace.Flush());
  EXPECT_EQ(trace.Stats().records, 0u);

  const auto recovered = UpdateConfig(kEnabled);
  ASSERT_TRUE(recovered && recovered->ok);
  ASSERT_TRUE(
      SendCommit(CommitRequest(issued, 0, "invalidated-response", {0}), &configured_dispatcher));
  EXPECT_TRUE(QueryWithSettings().exposure_id);
  ASSERT_TRUE(trace.Flush());
  const auto records = ReadTrace();
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().GetString("observation_id"), "pending-before-invalid");
}

TEST_F(DispatcherExposurePolicyTest, UpdateConfigPausesTraceForSecureOrLearningDenied) {
  const auto enabled = UpdateConfig(kEnabled);
  ASSERT_TRUE(enabled && enabled->ok);
  size_t saved = 0;
  for (
      std::string_view blocked : {
          R"({"privacy":{"mode":"secure"},"reranker":{"exposureTraceEnabled":true}})",
          R"({"privacy":{"mode":"custom","custom":{"learning":false}},"reranker":{"exposureTraceEnabled":true}})",
      }) {
    SCOPED_TRACE(blocked);
    const auto issued = QueryWithSettings();
    ASSERT_TRUE(issued.exposure_id);
    ASSERT_FALSE(issued.candidates.empty());
    const auto commit = CommitRequest(issued, 0, "pending-" + std::to_string(saved), {0});
    ASSERT_TRUE(SendCommit(commit, &configured_dispatcher));
    const auto changed = UpdateConfig(blocked);
    ASSERT_TRUE(changed && changed->ok);
    EXPECT_FALSE(QueryWithSettings().exposure_id);
    EXPECT_FALSE(SendCommit(CommitRequest(issued, 0, "blocked-" + std::to_string(saved), {0}),
                            &configured_dispatcher));
    ASSERT_TRUE(trace.Flush());
    EXPECT_EQ(trace.Stats().records, saved);

    const auto recovered = UpdateConfig(kEnabled);
    ASSERT_TRUE(recovered && recovered->ok);
    ASSERT_TRUE(trace.Flush());
    ++saved;
    EXPECT_EQ(trace.Stats().records, saved);
  }
}

TEST_F(DispatcherExposureTest, SafeModeTransitionAndRestoreStopIssuingAndPauseTrace) {
  using azookey::host::HealthEvent;
  using azookey::host::HealthState;
  trace_engine.SetExposureTracePolicy(true, true);
  size_t saved = 0;
  for (bool restore : {false, true}) {
    SCOPED_TRACE(restore);
    const auto issued = Query();
    ASSERT_TRUE(issued.exposure_id);
    ASSERT_FALSE(issued.candidates.empty());
    ASSERT_TRUE(SendCommit(CommitRequest(issued, 0, "pre-safe-" + std::to_string(saved), {0})));
    if (restore) {
      trace_engine.RestoreHealthState(HealthState::SafeMode);
    } else {
      ASSERT_TRUE(trace_engine.ApplyHealthEvent(HealthEvent::CrashLoopDetected));
    }
    ASSERT_EQ(trace_engine.health_state(), HealthState::SafeMode);
    EXPECT_FALSE(Query().exposure_id);
    ASSERT_TRUE(trace.Flush());
    EXPECT_EQ(trace.Stats().records, saved);

    ASSERT_TRUE(trace_engine.ApplyHealthEvent(HealthEvent::SafeModeCleared));
    ASSERT_TRUE(SendCommit(CommitRequest(issued, 0, "stale-safe-" + std::to_string(saved), {0})));
    EXPECT_TRUE(Query().exposure_id);
    ASSERT_TRUE(trace.Flush());
    ++saved;
    EXPECT_EQ(trace.Stats().records, saved);
  }
}

TEST_F(DispatcherExposureTest, UsesTheForwardBatchAndKeepsOnlyDisplayedRowsWithFeatures) {
  using namespace std::chrono;
  const auto now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
  ASSERT_TRUE(
      trace_engine.CommitObservation("こうほ", "候補0", static_cast<uint64_t>(now) - 30 * 86400));
  // A row that names an app, which a store may already hold though the engine writes none.
  for (int i = 0; i < 2; ++i)
    trace_learning.ObserveEvent(
        {"こうほ", "候補0", "app.exe", azookey::learning::LearningEventType::Commit, ""},
        trace_engine.config().learning_alpha, static_cast<uint64_t>(now));
  auto config = trace_engine.config();
  config.exposure_trace_enabled = true;
  config.tiny_reranker.enabled = true;
  const auto model = temp_directory.path() / "tiny.onnx";
  std::ofstream(model).put('x');
  config.tiny_reranker.model_path = azookey::core::PathToUtf8(model);
  trace_engine.ApplyConfig(config);
  auto forward = std::make_shared<std::vector<std::array<float, 12>>>();
  trace_engine.SetTinyRerankerRuntimeFactoryForTests(
      [forward](const auto&) {
        return std::make_shared<azookey::reranker::test::MockTinyRerankerRuntime>(
            [forward](auto rows, const auto&) {
              forward->assign(rows.begin(), rows.end());
              return std::vector<float>(rows.size(), 1.0f);
            });
      },
      seconds(2));
  ASSERT_TRUE(trace_engine.WaitForTinyRerankerLoad(seconds(10)));
  const auto query = Query();
  ASSERT_TRUE(query.exposure_id);
  ASSERT_EQ(query.candidates.size(), 32u);
  ASSERT_EQ(forward->size(), 30u);
  const double expected_frequency = std::log(2.0) + std::log(3.0);
  EXPECT_FLOAT_EQ((*forward)[0][2], static_cast<float>(expected_frequency));
  EXPECT_NEAR((*forward)[0][3], (0.5 * std::log(2.0) + std::log(3.0)) / expected_frequency, 1e-5);
  const auto first = Position(query, "候補0");
  const auto second = Position(query, "候補1");
  const auto unscored = Position(query, "候補31");
  ASSERT_LT(first, query.candidates.size());
  ASSERT_LT(second, query.candidates.size());
  ASSERT_LT(unscored, query.candidates.size());
  const auto commit = CommitRequest(query, first, "commit", {second, unscored, first});
  ASSERT_TRUE(SendCommit(commit));
  ASSERT_TRUE(SendCommit(commit));
  ASSERT_TRUE(SendCommit(CommitRequest(query, unscored, "unscored", {first, unscored})));
  ASSERT_TRUE(trace.Flush());
  const auto records = ReadTrace();
  ASSERT_EQ(records.size(), 1u);
  const auto& record = records.front();
  EXPECT_EQ(record.GetString("left_context_hash"), azookey::learning::ContextHash(kContext));
  EXPECT_EQ(record.GetString("chosen_surface"), "候補0");
  const auto* shown = record.GetArray("shown_surfaces");
  const auto* features = record.GetArray("features");
  ASSERT_NE(shown, nullptr);
  ASSERT_NE(features, nullptr);
  ASSERT_EQ(shown->size(), 2u);
  ASSERT_EQ(features->size(), shown->size());
  EXPECT_EQ((*shown)[0].AsString(), "候補1");
  EXPECT_EQ((*shown)[1].AsString(), "候補0");
  for (size_t row = 0; row < features->size(); ++row) {
    const auto& values = (*features)[row].AsArray();
    ASSERT_EQ(values.size(), 12u);
    for (size_t col = 0; col < values.size(); ++col)
      EXPECT_FLOAT_EQ(static_cast<float>(values[col].AsNumber()), (*forward)[1 - row][col]);
  }
}

TEST_F(DispatcherExposureTest, DeniesIneligibleResponsesAndKeepsLegacyLearning) {
  EXPECT_FALSE(Query().exposure_id);
  trace_engine.SetExposureTracePolicy(true, true);
  EXPECT_FALSE(Query(true, true).exposure_id);
  EXPECT_FALSE(Query(false, false).exposure_id);
  const auto response = Query();
  ASSERT_TRUE(response.exposure_id);
  ASSERT_FALSE(response.candidates.empty());
  EXPECT_TRUE(SendCommit(CommitRequest(response, 0, "bad-index",
                                       {0, static_cast<uint32_t>(response.candidates.size())})));
  EXPECT_TRUE(SendCommit(CommitRequest(response, 0, "", {0})));
  capture_time += std::chrono::minutes(6);
  EXPECT_TRUE(SendCommit(CommitRequest(response, 0, "expired", {0})));
  const auto newer = Query();
  ASSERT_TRUE(newer.exposure_id);
  auto legacy = CommitRequest(newer, 0, "legacy", {});
  legacy.exposure_id.reset();
  legacy.shown_candidate_indices.reset();
  legacy.shown_at_ms.reset();
  EXPECT_TRUE(SendCommit(legacy));
  EXPECT_TRUE(SendCommit(legacy));
  const auto* rows = trace_learning.Rows("こうほ", legacy.chosen.surface);
  ASSERT_NE(rows, nullptr);
  EXPECT_EQ(rows->at("").commit_count, 4u);
  ASSERT_TRUE(trace.Flush());
  EXPECT_EQ(trace.Stats().records, 0u);
  std::string logs;
  for (const auto& entry : std::filesystem::directory_iterator(LogOptions().logs_directory)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path(), std::ios::binary);
    logs.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(logs.find("reranker_trace_skipped"), std::string::npos);
  EXPECT_NE(logs.find("response_unavailable"), std::string::npos);
  EXPECT_EQ(logs.find("opt_in_disabled"), std::string::npos);
  for (const auto text :
       {kContext, std::string_view("こうほ"), std::string_view(legacy.chosen.surface)})
    EXPECT_EQ(logs.find(text), std::string::npos);
}

TEST_F(DispatcherExposureTest, DictionaryCategorySelectsTheLearningHalfLife) {
  using namespace std::chrono;
  const auto now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
  ASSERT_TRUE(trace_engine.LoadDictionaryLayer(
      azookey::learning::LayerId::TechnicalTerms,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "profile" / "technical_terms.azdic", true));
  ASSERT_TRUE(trace_engine.CommitObservation("てんそるあーるてぃー", "TensorRT",
                                             static_cast<uint64_t>(now) - 120 * 86400));
  trace_engine.SetExposureTracePolicy(true, true);
  const auto query = Query(false, true, "てんそるあーるてぃー");
  ASSERT_TRUE(query.exposure_id);
  const auto chosen = Position(query, "TensorRT");
  ASSERT_LT(chosen, query.candidates.size());
  ASSERT_TRUE(SendCommit(CommitRequest(query, chosen, "technical", {chosen})));
  ASSERT_TRUE(trace.Flush());
  const auto records = ReadTrace();
  ASSERT_EQ(records.size(), 1u);
  const auto* features = records.front().GetArray("features");
  ASSERT_NE(features, nullptr);
  ASSERT_EQ(features->size(), 1u);
  const auto& values = (*features)[0].AsArray();
  ASSERT_EQ(values.size(), 12u);
  EXPECT_NEAR(values[2].AsNumber(), std::log(2.0), 1e-6);
  EXPECT_NEAR(values[3].AsNumber(), 0.5, 1e-5);
}

TEST_F(DispatcherExposureTest, CorrectionsFindPendingAndSavedCommitsById) {
  trace_engine.SetExposureTracePolicy(true, true);
  const auto query = Query();
  ASSERT_TRUE(query.exposure_id);
  ASSERT_GE(query.candidates.size(), 2u);
  ASSERT_TRUE(SendCommit(CommitRequest(query, 0, "pending", {0})));
  const auto correction = [&](std::string id, std::string target_id,
                              std::optional<std::string> accepted = {}) {
    ipc::CommitCorrectionRequest request;
    request.kind = accepted ? "reconvert" : "undo";
    request.reading = "こうほ";
    request.rejected_surface = query.candidates[0].surface;
    request.observation_id = std::move(id);
    request.target_observation_id = std::move(target_id);
    request.selected_surface = std::move(accepted);
    request.timestamp_ms = kCommitMs + 400;
    request.secure = false;
    request.learning_allowed = true;
    return Observe(ipc::MessageType::CommitCorrection, ipc::BuildCommitCorrectionRequest(request));
  };
  EXPECT_TRUE(correction("undo-pending", "pending"));
  EXPECT_TRUE(correction("no-match", "different-id"));
  EXPECT_TRUE(correction("", "pending"));
  EXPECT_TRUE(correction("no-target", ""));
  ASSERT_TRUE(trace.Flush());
  EXPECT_TRUE(correction("replace-saved", "pending", query.candidates[1].surface));
  ASSERT_TRUE(trace.Flush());
  const auto records = ReadTrace();
  ASSERT_EQ(records.size(), 3u);
  EXPECT_EQ(records[1].GetString("event_type"), "correction_reject");
  EXPECT_EQ(records[2].GetString("event_type"), "correction_accept");
  EXPECT_EQ(records[2].GetString("target_observation_id"), "pending");
  EXPECT_EQ(records[2].GetString("rejected_surface"), query.candidates[0].surface);
  EXPECT_EQ(records[2].GetString("accepted_surface"), query.candidates[1].surface);
}

TEST_F(DispatcherExposureTest, OptOutAndFullResetInvalidateResponseIdsAndPendingRows) {
  trace_engine.SetExposureTracePolicy(true, true);
  const auto old = Query();
  ASSERT_TRUE(old.exposure_id);
  ASSERT_TRUE(SendCommit(CommitRequest(old, 0, "saved", {0})));
  ASSERT_TRUE(trace.Flush());
  ASSERT_TRUE(SendCommit(CommitRequest(old, 0, "discard-pending", {0})));
  trace_engine.SetExposureTracePolicy(false, true);
  ASSERT_TRUE(trace.Flush());
  EXPECT_EQ(trace.Stats().records, 1u);
  trace_engine.SetExposureTracePolicy(true, true);
  EXPECT_TRUE(SendCommit(CommitRequest(old, 0, "discard-old-response", {0})));
  const auto next = Query();
  ASSERT_TRUE(next.exposure_id);
  EXPECT_TRUE(SendCommit(CommitRequest(next, 0, "discard-on-reset", {0})));
  EXPECT_EQ(trace_engine.ResetLearningStore(azookey::host::LearningDataStore::Learning),
            azookey::host::InferenceEngine::ResetOutcome::Reset);
  EXPECT_TRUE(SendCommit(CommitRequest(next, 0, "discard-reset-response", {0})));
  ASSERT_TRUE(trace.Flush());
  EXPECT_EQ(trace.Stats().records, 0u);
  EXPECT_FALSE(std::filesystem::exists(trace_path));
}

TEST_F(DispatcherExposureTest, LearningSummaryIsIndependentOfSearchAndForgetRemovesTrace) {
  trace_engine.SetExposureTracePolicy(true, true);
  const auto query = Query();
  ASSERT_TRUE(query.exposure_id);
  const auto commit = CommitRequest(query, 0, "summary", {0});
  ASSERT_TRUE(SendCommit(commit));
  ASSERT_TRUE(trace.Flush());
  const auto summary = [&](std::string_view store_name) {
    ipc::ListLearningEntriesRequest request;
    request.store = store_name;
    request.query = "no-matching-entries";
    request.offset = 100;
    request.limit = 1;
    const auto response =
        target.Dispatch(MakeReq(++request_id, ipc::MessageType::ListLearningEntries,
                                ipc::BuildListLearningEntriesRequest(request)));
    return response ? ipc::ParseListLearningEntriesResponse(response->payload_json) : std::nullopt;
  };
  const auto list = summary("learning");
  ASSERT_TRUE(list && list->exposure_trace);
  EXPECT_TRUE(list->entries.empty());
  EXPECT_EQ(list->exposure_trace->records, 1u);
  EXPECT_EQ(list->exposure_trace->size_bytes, std::filesystem::file_size(trace_path));
  EXPECT_EQ(list->exposure_trace->retention_days, 30u);
  const auto dictionary = summary("user_dict");
  ASSERT_TRUE(dictionary);
  EXPECT_FALSE(dictionary->exposure_trace);
  const auto page =
      trace_engine.ListLearningEntries(azookey::host::LearningDataStore::Learning, "", 0, 10);
  ASSERT_EQ(page.entries.size(), 1u);
  EXPECT_EQ(trace_engine.ForgetLearningEntry(azookey::host::LearningDataStore::Learning,
                                             page.entries.front().id),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  EXPECT_EQ(trace.Stats().records, 0u);

  const auto second = Query();
  ASSERT_TRUE(second.exposure_id);
  const auto chosen = Position(second, commit.chosen.surface);
  ASSERT_LT(chosen, second.candidates.size());
  ASSERT_TRUE(SendCommit(CommitRequest(second, chosen, "forget-pair", {chosen})));
  ASSERT_TRUE(trace.Flush());
  EXPECT_EQ(trace.Stats().records, 1u);
  EXPECT_EQ(trace_engine.ForgetLearningPair(commit.reading, commit.chosen.surface),
            azookey::host::InferenceEngine::ForgetOutcome::Forgotten);
  EXPECT_EQ(trace.Stats().records, 0u);
}

TEST_F(DispatcherExposureTest, LearningSummaryIsAbsentUntilTraceSnapshotLoads) {
  using namespace std::chrono_literals;
  trace_engine.SetExposureTracePolicy(true, true);
  const auto issued = Query();
  ASSERT_TRUE(issued.exposure_id);
  ASSERT_FALSE(issued.candidates.empty());
  ASSERT_TRUE(SendCommit(CommitRequest(issued, 0, "summary-before-restart", {0})));
  ASSERT_TRUE(trace.Flush());
  const auto startup_path = temp_directory.path() / "startup-trace.jsonl.enc";
  ASSERT_TRUE(std::filesystem::copy_file(trace_path, startup_path));

  std::promise<void> started;
  auto initial_read = started.get_future();
  std::promise<void> release;
  auto may_read = release.get_future();
  std::atomic<bool> first_read{true};
  ExposureTestCrypto startup_crypto([&] {
    if (!first_read.exchange(false)) return;
    started.set_value();
    EXPECT_EQ(may_read.wait_for(5s), std::future_status::ready);
  });
  azookey::learning::RerankerTraceStore startup_trace(startup_path, startup_crypto, TraceOptions());
  azookey::host::InferenceEngine startup_engine(std::make_unique<ExposureTestConverter>(), nullptr,
                                                EngineSettings());
  startup_engine.SetRerankerTraceStore(&startup_trace);
  azookey::host::Dispatcher startup_dispatcher(&startup_engine, &scheduler, &user_dict,
                                               DefaultDispatcherConfig());
  const auto list = [&]() {
    ipc::ListLearningEntriesRequest request;
    request.store = "learning";
    const auto response =
        startup_dispatcher.Dispatch(MakeReq(++request_id, ipc::MessageType::ListLearningEntries,
                                            ipc::BuildListLearningEntriesRequest(request)));
    return response ? ipc::ParseListLearningEntriesResponse(response->payload_json) : std::nullopt;
  };

  EXPECT_EQ(initial_read.wait_for(5s), std::future_status::ready);
  const auto loading = list();
  release.set_value();
  ASSERT_TRUE(loading && loading->ok);
  EXPECT_FALSE(loading->exposure_trace);
  startup_trace.WaitForPublication();
  const auto loaded = list();
  ASSERT_TRUE(loaded && loaded->ok && loaded->exposure_trace);
  EXPECT_EQ(loaded->exposure_trace->records, 1u);
  EXPECT_EQ(loaded->exposure_trace->size_bytes, std::filesystem::file_size(startup_path));
}

TEST_F(DispatcherExposureTest, TraceForgetRecoversAfterTheLearningEntryIdDisappears) {
  trace_engine.SetExposureTracePolicy(true, true);
  const auto issued = Query();
  ASSERT_TRUE(issued.exposure_id);
  ASSERT_GE(issued.candidates.size(), 2u);
  const auto forgotten = CommitRequest(issued, 0, "forget-by-id", {0});
  ASSERT_TRUE(SendCommit(forgotten));
  ASSERT_TRUE(SendCommit(CommitRequest(issued, 1, "retain", {1})));
  ASSERT_TRUE(trace.Flush());
  ASSERT_EQ(trace.Stats().records, 2u);

  using azookey::host::LearningDataStore;
  const auto page = trace_engine.ListLearningEntries(LearningDataStore::Learning,
                                                     forgotten.chosen.surface, 0, 10);
  ASSERT_EQ(page.entries.size(), 1u);
  ipc::ForgetLearningEntryRequest request;
  request.store = "learning";
  request.id = page.entries.front().id;
  trace_crypto.reject_encryption.store(true);
  const auto response = target.Dispatch(MakeReq(++request_id, ipc::MessageType::ForgetLearningEntry,
                                                ipc::BuildForgetLearningEntryRequest(request)));
  // A second failed rewrite still leaves the last valid snapshot in place.
  EXPECT_FALSE(trace.Flush());
  EXPECT_TRUE(std::filesystem::exists(trace_path));
  trace_crypto.reject_encryption.store(false);
  ASSERT_TRUE(response);
  const auto failure = ipc::ParseForgetLearningEntryResponse(response->payload_json);
  ASSERT_TRUE(failure);
  EXPECT_FALSE(failure->ok);
  EXPECT_EQ(failure->error, ipc::kLearningDataErrorSaveFailed);
  EXPECT_TRUE(
      trace_engine.ListLearningEntries(LearningDataStore::Learning, forgotten.chosen.surface, 0, 10)
          .entries.empty());
  EXPECT_EQ(trace.Stats().records, 2u);

  ASSERT_TRUE(trace.Flush());
  const auto rows = ReadTrace();
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0].GetString("observation_id"), "retain");
}

TEST_F(DispatcherExposureTest, FailedTraceDeletionRollsBackLearningButInvalidatesPending) {
  trace_engine.SetExposureTracePolicy(true, true);
  const auto query = Query();
  ASSERT_TRUE(query.exposure_id);
  ASSERT_GE(query.candidates.size(), 2u);
  const auto first = CommitRequest(query, 0, "saved", {0});
  ASSERT_TRUE(SendCommit(first));
  ASSERT_TRUE(trace.Flush());
  ASSERT_TRUE(SendCommit(CommitRequest(query, 1, "pending", {1})));
  auto blocked_sidecar = trace_path;
  blocked_sidecar += ".corrupt-1";
  ASSERT_TRUE(std::filesystem::create_directory(blocked_sidecar));
  EXPECT_EQ(trace_engine.ResetLearningStore(azookey::host::LearningDataStore::Learning),
            azookey::host::InferenceEngine::ResetOutcome::SaveFailed);
  const auto page =
      trace_engine.ListLearningEntries(azookey::host::LearningDataStore::Learning, "", 0, 10);
  EXPECT_EQ(page.total, 2u);
  EXPECT_TRUE(SendCommit(CommitRequest(query, 0, "old-response", {0})));
  ASSERT_TRUE(trace.Flush());
  const auto records = ReadTrace();
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records[0].GetString("observation_id"), "saved");
}

}  // namespace

TEST_F(DispatcherTest, CommitCorrectionIsDeniedWithoutEventPrivacyOrWithAMismatchedKind) {
  ipc::CommitCorrectionRequest request;
  request.kind = std::string(ipc::kCorrectionKindUndo);
  request.reading = "かんじ";
  request.rejected_surface = "幹事";
  request.secure = false;
  request.learning_allowed = true;
  const auto ok_of = [&](uint64_t id, const std::string& payload) {
    const auto response =
        dispatcher.Dispatch(MakeReq(id, ipc::MessageType::CommitCorrection, payload));
    EXPECT_TRUE(response.has_value());
    const auto parsed =
        response ? ipc::ParseCommitObservationResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed && parsed->ok;
  };

  // No secure_flag capability in the handshake: learning is refused outright.
  EXPECT_FALSE(ok_of(54, ipc::BuildCommitCorrectionRequest(request)));

  EnableEventPrivacy(dispatcher);
  auto secure = request;
  secure.secure = true;
  EXPECT_FALSE(ok_of(55, ipc::BuildCommitCorrectionRequest(secure)));
  auto not_allowed = request;
  not_allowed.learning_allowed = false;
  EXPECT_FALSE(ok_of(56, ipc::BuildCommitCorrectionRequest(not_allowed)));
  // An undo that names a selected surface would record an accept it did not mean.
  auto mismatched = request;
  mismatched.selected_surface = "漢字";
  EXPECT_FALSE(ok_of(57, ipc::BuildCommitCorrectionRequest(mismatched)));
  EXPECT_EQ(store.size(), 0u);
}

TEST_F(DispatcherTest, CommitSegmentsSkipsAutomaticPunctuationAndDeduplicates) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitSegmentsObservationRequest request;
  request.secure = false;
  request.learning_allowed = true;
  request.observation_id = "segments-test";
  ipc::CandidateField candidate;
  candidate.reading = "にほん";
  candidate.surface = "日本";
  request.segments.push_back({candidate.reading, candidate, {}, false});
  candidate.reading.clear();
  candidate.surface = "。";
  request.segments.push_back({"", candidate, {}, true});
  const auto before = store.size();
  for (uint64_t id : {800u, 801u}) {
    const auto response =
        dispatcher.Dispatch(MakeReq(id, ipc::MessageType::CommitSegmentsObservation,
                                    ipc::BuildCommitSegmentsObservationRequest(request)));
    ASSERT_TRUE(response);
    const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->ok);
  }
  EXPECT_EQ(store.size(), before + 1);
}

TEST_F(DispatcherTest, AddRemoveUserWord) {
  ipc::AddUserWordRequest add;
  add.word = "azooKey";
  add.ruby = "あずきい";
  add.value = -3.0;
  auto env = MakeReq(60, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseAddUserWordResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->ok);

  // Confirm user dict observably contains the entry.
  auto hits = user_dict.Lookup("あずきい");
  EXPECT_EQ(hits.size(), 1u);

  // Now query: the user word should be present in candidates.
  ipc::QueryCandidatesRequest q;
  q.reading = "あずきい";
  q.max_candidates = 5;
  auto qenv = MakeReq(61, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q));
  auto qresp = dispatcher.Dispatch(qenv);
  ASSERT_TRUE(qresp.has_value());
  auto qparsed = ipc::ParseQueryCandidatesResponse(qresp->payload_json);
  ASSERT_TRUE(qparsed.has_value());
  bool found = false;
  for (const auto& c : qparsed->candidates) {
    if (c.surface == "azooKey") found = true;
  }
  EXPECT_TRUE(found);

  // Now remove it.
  ipc::RemoveUserWordRequest rm;
  rm.word = "azooKey";
  rm.ruby = "あずきい";
  auto renv = MakeReq(62, ipc::MessageType::RemoveUserWord, ipc::BuildRemoveUserWordRequest(rm));
  auto rresp = dispatcher.Dispatch(renv);
  ASSERT_TRUE(rresp.has_value());
  auto rparsed = ipc::ParseRemoveUserWordResponse(rresp->payload_json);
  ASSERT_TRUE(rparsed.has_value());
  EXPECT_TRUE(rparsed->ok);
  EXPECT_FALSE(rparsed->error);
  EXPECT_TRUE(user_dict.Lookup("あずきい").empty());

  // DEV-1581: removing it again names the reason.
  auto again = dispatcher.Dispatch(
      MakeReq(63, ipc::MessageType::RemoveUserWord, ipc::BuildRemoveUserWordRequest(rm)));
  ASSERT_TRUE(again.has_value());
  auto again_parsed = ipc::ParseRemoveUserWordResponse(again->payload_json);
  ASSERT_TRUE(again_parsed.has_value());
  EXPECT_FALSE(again_parsed->ok);
  EXPECT_EQ(again_parsed->error, "not_found");

  auto malformed =
      dispatcher.Dispatch(MakeReq(64, ipc::MessageType::AddUserWord, R"({"word":"azooKey"})"));
  ASSERT_TRUE(malformed.has_value());
  auto malformed_parsed = ipc::ParseAddUserWordResponse(malformed->payload_json);
  ASSERT_TRUE(malformed_parsed.has_value());
  EXPECT_FALSE(malformed_parsed->ok);
  EXPECT_EQ(malformed_parsed->error, "invalid_request");
}

// user-dictionary-pos-spec 7.1 and 7.3 (DEV-2135): AddUserWord keeps a part of
// speech that fits the word, refuses one that does not, and the list shows it.
TEST_F(DispatcherTest, AddUserWordCarriesPosAndRejectsInvalidPos) {
  const auto add_word = [&](uint64_t id, const std::string& payload) {
    auto response = dispatcher.Dispatch(MakeReq(id, ipc::MessageType::AddUserWord, payload));
    EXPECT_TRUE(response.has_value());
    return response ? ipc::ParseAddUserWordResponse(response->payload_json) : std::nullopt;
  };
  ipc::AddUserWordRequest add;
  add.word = "ググる";
  add.ruby = "ぐぐる";
  add.pos = "verb_godan_ra";
  auto added = add_word(68, ipc::BuildAddUserWordRequest(add));
  ASSERT_TRUE(added.has_value());
  EXPECT_TRUE(added->ok);
  auto hits = user_dict.Lookup("ぐぐる");
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits.front().pos, std::optional<std::string>("verb_godan_ra"));

  ipc::ListLearningEntriesRequest list;
  list.store = "user_dict";
  auto listed_response = dispatcher.Dispatch(MakeReq(69, ipc::MessageType::ListLearningEntries,
                                                     ipc::BuildListLearningEntriesRequest(list)));
  ASSERT_TRUE(listed_response.has_value());
  auto listed = ipc::ParseListLearningEntriesResponse(listed_response->payload_json);
  ASSERT_TRUE(listed && listed->ok);
  ASSERT_EQ(listed->entries.size(), 1u);
  EXPECT_EQ(listed->entries.front().metadata.at("pos"), "verb_godan_ra");

  // An id outside the table, and one the word does not end like, save nothing.
  for (const auto& [word, pos] : {std::pair<std::string, std::string>{"ググる", "noun"},
                                  {"Google", "verb_godan_ra"},
                                  {"ググる", "verb_godan_ka"}}) {
    SCOPED_TRACE(word + " / " + pos);
    ipc::AddUserWordRequest invalid;
    invalid.word = word;
    invalid.ruby = "ぐぐる";
    invalid.pos = pos;
    auto rejected = add_word(70, ipc::BuildAddUserWordRequest(invalid));
    ASSERT_TRUE(rejected.has_value());
    EXPECT_FALSE(rejected->ok);
    EXPECT_EQ(rejected->error, "invalid_pos");
    hits = user_dict.Lookup("ぐぐる");
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits.front().word, "ググる");
    EXPECT_EQ(hits.front().pos, std::optional<std::string>("verb_godan_ra"));
  }

  // A pos that is not a string is no request.
  auto not_string = add_word(71, R"({"word":"ググる","ruby":"ぐぐる","pos":7})");
  ASSERT_TRUE(not_string.has_value());
  EXPECT_FALSE(not_string->ok);
  EXPECT_EQ(not_string->error, "invalid_request");

  // Section 3.4: adding the word again without a part of speech drops it.
  add.pos.reset();
  added = add_word(72, ipc::BuildAddUserWordRequest(add));
  ASSERT_TRUE(added && added->ok);
  hits = user_dict.Lookup("ぐぐる");
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_FALSE(hits.front().pos.has_value());
}

// DEV-1581: a Dispatcher without a user dictionary says so.
TEST_F(DispatcherTest, UserWordEditsWithoutUserDictionaryReportUnavailable) {
  azookey::host::Dispatcher no_dict_dispatcher(&engine, &scheduler, nullptr,
                                               DefaultDispatcherConfig());
  ipc::AddUserWordRequest add;
  add.word = "azooKey";
  add.ruby = "あずきい";
  auto add_resp = no_dict_dispatcher.Dispatch(
      MakeReq(66, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(add_resp.has_value());
  auto add_parsed = ipc::ParseAddUserWordResponse(add_resp->payload_json);
  ASSERT_TRUE(add_parsed.has_value());
  EXPECT_FALSE(add_parsed->ok);
  EXPECT_EQ(add_parsed->error, "unavailable");

  ipc::RemoveUserWordRequest rm;
  rm.word = "azooKey";
  rm.ruby = "あずきい";
  auto rm_resp = no_dict_dispatcher.Dispatch(
      MakeReq(67, ipc::MessageType::RemoveUserWord, ipc::BuildRemoveUserWordRequest(rm)));
  ASSERT_TRUE(rm_resp.has_value());
  auto rm_parsed = ipc::ParseRemoveUserWordResponse(rm_resp->payload_json);
  ASSERT_TRUE(rm_parsed.has_value());
  EXPECT_FALSE(rm_parsed->ok);
  EXPECT_EQ(rm_parsed->error, "unavailable");
}

// DEV-1572: each user dictionary edit leaves one record with its stages and
// its trace id, and never the word.
TEST_F(DispatcherTest, UserWordEditsAreLoggedWithStagesAndWithoutTheWord) {
  const auto log_dir = std::filesystem::path(temp_directory.File("azookey_user_dict_edit_log"));
  RemovePathNoThrow(log_dir);
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = log_dir;
  azookey::logging::RuntimeLogger logger(options);
  azookey::host::Dispatcher logging_dispatcher(
      &engine, &scheduler, &user_dict, DefaultDispatcherConfig(), nullptr, nullptr, &logger);

  ipc::AddUserWordRequest add;
  add.word = "ログ確認語";
  add.ruby = "ろぐかくにんご";
  auto request = MakeReq(64, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add));
  request.trace_id = "018fd2c2-2a3e-7c9a-b8e1-7f3a92d4c5e3";
  ASSERT_TRUE(logging_dispatcher.Dispatch(request));
  ipc::RemoveUserWordRequest rm;
  rm.word = "存在しない語";
  rm.ruby = "そんざいしないご";
  ASSERT_TRUE(logging_dispatcher.Dispatch(
      MakeReq(65, ipc::MessageType::RemoveUserWord, ipc::BuildRemoveUserWordRequest(rm))));

  std::vector<std::string> results;
  ASSERT_TRUE(std::filesystem::exists(log_dir));
  for (const auto& file : std::filesystem::directory_iterator(log_dir)) {
    if (file.path().extension() != ".jsonl") continue;
    std::ifstream stream(file.path());
    for (std::string line; std::getline(stream, line);) {
      const auto record = ipc::json::Parse(line);
      ASSERT_TRUE(record);
      if (record->GetString("event") != "persistent_edit") continue;
      EXPECT_EQ(line.find(add.word), std::string::npos);
      EXPECT_EQ(line.find(add.ruby), std::string::npos);
      EXPECT_EQ(line.find(rm.word), std::string::npos);
      for (const char* key : {"writer_wait_ms", "lock_wait_ms", "load_ms", "save_ms", "total_ms"}) {
        ASSERT_TRUE(record->GetNumber(key)) << key;
        EXPECT_GE(*record->GetNumber(key), 0.0) << key;
      }
      ASSERT_TRUE(record->GetString("op"));
      ASSERT_TRUE(record->GetString("result"));
      if (record->GetString("op") == "user_dict_add") {
        EXPECT_EQ(record->GetString("trace_id"), request.trace_id);
        EXPECT_EQ(record->GetUInt("request_id"), 64u);
      }
      results.push_back(*record->GetString("op") + ":" + *record->GetString("result"));
    }
  }
  EXPECT_EQ(results, (std::vector<std::string>{"user_dict_add:ok", "user_dict_remove:not_found"}));
  RemovePathNoThrow(log_dir);
}

TEST_F(DispatcherTest, AddUserWordSaveFailureReturnsFalseAndRollsBack) {
  const auto blocking_parent =
      std::filesystem::path(temp_directory.File("azookey_dispatcher_user_dict_blocker_add"));
  RemovePathNoThrow(blocking_parent);
  {
    std::ofstream blocker(blocking_parent, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(blocker.is_open());
    blocker << "not a directory";
  }

  const auto bad_dict_path = (blocking_parent / "user.json").string();
  azookey::learning::UserDictionary bad_dict(bad_dict_path, &azookey::learning::test::Crypto());
  engine.SetUserDictionary(&bad_dict);
  azookey::host::Dispatcher bad_dispatcher(&engine, &scheduler, &bad_dict,
                                           DefaultDispatcherConfig());

  ipc::AddUserWordRequest add;
  add.word = "azooKey";
  add.ruby = "あずきい";
  add.value = -3.0;
  auto resp = bad_dispatcher.Dispatch(
      MakeReq(63, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));

  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseAddUserWordResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->ok);
  EXPECT_EQ(parsed->error, "save_failed");
  EXPECT_TRUE(bad_dict.Lookup("あずきい").empty());
  ASSERT_TRUE(engine.last_error().has_value());
  EXPECT_EQ(*engine.last_error(), "failed to save user dictionary");

  engine.SetUserDictionary(&user_dict);
  RemovePathNoThrow(blocking_parent);
}

TEST_F(DispatcherTest, RemoveUserWordSaveFailureReturnsFalseAndRollsBack) {
  const auto blocking_parent =
      std::filesystem::path(temp_directory.File("azookey_dispatcher_user_dict_blocker_remove"));
  RemovePathNoThrow(blocking_parent);
  {
    std::ofstream blocker(blocking_parent, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(blocker.is_open());
    blocker << "not a directory";
  }

  const auto bad_dict_path = (blocking_parent / "user.json").string();
  azookey::learning::UserDictionary bad_dict(bad_dict_path, &azookey::learning::test::Crypto());
  azookey::learning::UserWord existing;
  existing.word = "azooKey";
  existing.ruby = "あずきい";
  existing.value = -3.0;
  bad_dict.Add(existing);
  engine.SetUserDictionary(&bad_dict);
  azookey::host::Dispatcher bad_dispatcher(&engine, &scheduler, &bad_dict,
                                           DefaultDispatcherConfig());

  ipc::RemoveUserWordRequest rm;
  rm.word = "azooKey";
  rm.ruby = "あずきい";
  auto resp = bad_dispatcher.Dispatch(
      MakeReq(64, ipc::MessageType::RemoveUserWord, ipc::BuildRemoveUserWordRequest(rm)));

  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseRemoveUserWordResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->ok);
  EXPECT_EQ(parsed->error, "save_failed");
  auto hits = bad_dict.Lookup("あずきい");
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits.front(), existing);
  ASSERT_TRUE(engine.last_error().has_value());
  EXPECT_EQ(*engine.last_error(), "failed to save user dictionary");

  engine.SetUserDictionary(&user_dict);
  RemovePathNoThrow(blocking_parent);
}

TEST_F(DispatcherTest, LoadModelAppliesRequestOptions) {
  ipc::LoadModelRequest req;
  req.path = temp_directory.File("private-candidate-prompt.gguf");
  req.backend = "cuda";
  req.n_gpu_layers = 24;

  auto env = MakeReq(65, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(req));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseLoadModelResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->ok);
  EXPECT_TRUE(parsed->error.has_value());
  EXPECT_EQ(*parsed->error, "model file probe failed");
  EXPECT_EQ(resp->payload_json.find("private-candidate-prompt"), std::string::npos);
  EXPECT_EQ(engine.backend(), azookey::host::BackendKind::Cuda);
  EXPECT_EQ(engine.config().model_path, req.path);
  ASSERT_TRUE(engine.config().n_gpu_layers.has_value());
  EXPECT_EQ(engine.config().n_gpu_layers.value(), 24);

  auto health_env = MakeReq(66, ipc::MessageType::Health, "{}");
  auto health_resp = dispatcher.Dispatch(health_env);
  ASSERT_TRUE(health_resp.has_value());
  auto health = ipc::ParseHealth(health_resp->payload_json);
  ASSERT_TRUE(health.has_value());
  EXPECT_EQ(health->status, "degraded");
  EXPECT_EQ(health->backend, "cuda");
  EXPECT_FALSE(health->model_loaded);
  EXPECT_TRUE(health->last_error.has_value());
  EXPECT_EQ(*health->last_error, "model file probe failed");
  EXPECT_EQ(health_resp->payload_json.find("private-candidate-prompt"), std::string::npos);
  const auto diagnostics =
      dispatcher.Dispatch(MakeReq(67, ipc::MessageType::QueryDiagnostics, "{}"));
  ASSERT_TRUE(diagnostics);
  EXPECT_EQ(diagnostics->payload_json.find("private-candidate-prompt"), std::string::npos);
}

TEST_F(DispatcherTest, LoadModelVulkanFallbackReportsDegradedCpu) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture only exercises the mock control path.";
  }
  const auto model_path = temp_directory.File("azookey_dispatcher_vulkan_fallback.gguf");
  WriteMinimalGguf(model_path);
  ipc::LoadModelRequest req;
  req.path = model_path;
  req.backend = "vulkan";
  auto response = dispatcher.Dispatch(
      MakeReq(65, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(req)));
  ASSERT_TRUE(response);
  auto loaded = ipc::ParseLoadModelResponse(response->payload_json);
  ASSERT_TRUE(loaded);
  EXPECT_TRUE(loaded->ok);
  EXPECT_TRUE(loaded->error);
  auto health_response = dispatcher.Dispatch(MakeReq(66, ipc::MessageType::Health, "{}"));
  ASSERT_TRUE(health_response);
  auto health = ipc::ParseHealth(health_response->payload_json);
  ASSERT_TRUE(health);
  EXPECT_EQ(health->backend, "cpu");
  EXPECT_EQ(health->status, "degraded");
  EXPECT_TRUE(health->model_loaded);
  EXPECT_EQ(health->last_error, loaded->error);
  std::remove(model_path.c_str());
}

TEST_F(DispatcherTest, LoadModelRejectsUnsupportedBackend) {
  ipc::LoadModelRequest req;
  req.path = "zenzai.gguf";
  req.backend = "directml";

  auto env = MakeReq(67, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(req));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseLoadModelResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->ok);
  EXPECT_TRUE(parsed->error.has_value());
  EXPECT_EQ(engine.backend(), azookey::host::BackendKind::Cpu);
}

TEST_F(DispatcherTest, LoadModelValidGgufUpdatesHealthAndHandshake) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path = temp_directory.File("azookey_dispatcher_valid_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  ipc::LoadModelRequest req;
  req.path = model_path;
  req.backend = "cpu";

  auto env = MakeReq(68, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(req));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseLoadModelResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->ok);
  EXPECT_FALSE(parsed->error.has_value());

  auto health_env = MakeReq(69, ipc::MessageType::Health, "{}");
  auto health_resp = dispatcher.Dispatch(health_env);
  ASSERT_TRUE(health_resp.has_value());
  auto health = ipc::ParseHealth(health_resp->payload_json);
  ASSERT_TRUE(health.has_value());
  EXPECT_EQ(health->status, "ok");
  EXPECT_EQ(health->backend, "cpu");
  EXPECT_TRUE(health->model_loaded);

  auto diagnostics_resp =
      dispatcher.Dispatch(MakeReq(691, ipc::MessageType::QueryDiagnostics, "{}"));
  ASSERT_TRUE(diagnostics_resp.has_value());
  auto diagnostics = ipc::ParseQueryDiagnostics(diagnostics_resp->payload_json);
  ASSERT_TRUE(diagnostics.has_value());
  EXPECT_EQ(diagnostics->engine, "mock");
  EXPECT_FALSE(diagnostics->model_loaded);
  EXPECT_FALSE(diagnostics->loaded_model_path.has_value());
  EXPECT_EQ(diagnostics->fallback_state, "healthy");

  ipc::HandshakeRequest hreq;
  hreq.tip_version = "0.1.0";
  hreq.protocol_version = kProtocolVersion;
  auto henv = MakeReq(70, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(hreq));
  auto hresp = dispatcher.Dispatch(henv);
  ASSERT_TRUE(hresp.has_value());
  auto handshake = ipc::ParseHandshakeResponse(hresp->payload_json);
  ASSERT_TRUE(handshake.has_value());
  EXPECT_TRUE(handshake->model_loaded);

  std::remove(model_path.c_str());
}

TEST_F(DispatcherTest, NoLlamaZenzaiRuntimeStaysFallbackOnly) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path = temp_directory.File("azookey_dispatcher_degraded_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  ipc::LoadModelRequest req;
  req.path = model_path;
  req.backend = "cpu";
  auto env = MakeReq(71, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(req));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  ASSERT_TRUE(ipc::ParseLoadModelResponse(resp->payload_json)->ok);

  ipc::QueryCandidatesRequest fallback_query;
  fallback_query.reading = "にほんご";
  auto fallback_env = MakeReq(72, ipc::MessageType::QueryCandidates,
                              ipc::BuildQueryCandidatesRequest(fallback_query));
  auto fallback_resp = dispatcher.Dispatch(fallback_env);
  ASSERT_TRUE(fallback_resp.has_value());
  auto fallback_candidates = ipc::ParseQueryCandidatesResponse(fallback_resp->payload_json);
  ASSERT_TRUE(fallback_candidates.has_value());
  ASSERT_FALSE(fallback_candidates->candidates.empty());
  EXPECT_EQ(fallback_candidates->candidates.front().surface, "にほんご");

  auto degraded_health_resp = dispatcher.Dispatch(MakeReq(73, ipc::MessageType::Health, "{}"));
  ASSERT_TRUE(degraded_health_resp.has_value());
  auto degraded_health = ipc::ParseHealth(degraded_health_resp->payload_json);
  ASSERT_TRUE(degraded_health.has_value());
  EXPECT_EQ(degraded_health->status, "degraded");
  ASSERT_TRUE(degraded_health->last_error.has_value());
  EXPECT_NE(degraded_health->last_error->find("empty-generation"), std::string::npos);

  std::remove(model_path.c_str());
}

// DEV-1700: a conversion cut off before its first beam step answers with fallback candidates
// and leaves Health ok, as any other deadline cut-off does (spec 8.2).
TEST_F(DispatcherTest, DeadlineBeforeFirstBeamStepKeepsHealthOk) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path = temp_directory.File("azookey_dispatcher_deadline_no_beam.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine.LoadModelWithResult(options).ok);

  ipc::QueryCandidatesRequest query;
  query.reading = "じかんぎれ";
  auto query_resp = dispatcher.Dispatch(
      MakeReq(79, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query)));
  ASSERT_TRUE(query_resp.has_value());
  auto parsed = ipc::ParseQueryCandidatesResponse(query_resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_FALSE(parsed->candidates.empty());
  EXPECT_EQ(parsed->candidates.front().surface, "じかんぎれ");

  auto health_resp = dispatcher.Dispatch(MakeReq(80, ipc::MessageType::Health, "{}"));
  ASSERT_TRUE(health_resp.has_value());
  auto health = ipc::ParseHealth(health_resp->payload_json);
  ASSERT_TRUE(health.has_value());
  EXPECT_EQ(health->status, "ok");
  EXPECT_FALSE(health->last_error.has_value());

  std::remove(model_path.c_str());
}

TEST_F(DispatcherTest, QueryCandidatesSerializesStableModelSource) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path = temp_directory.File("azookey_dispatcher_model_source_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine.LoadModelWithResult(options).ok);

  ipc::QueryCandidatesRequest query;
  query.reading = "にほんご";
  query.max_candidates = 10;
  auto query_env =
      MakeReq(74, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query));
  auto query_resp = dispatcher.Dispatch(query_env);
  ASSERT_TRUE(query_resp.has_value());
  auto parsed = ipc::ParseQueryCandidatesResponse(query_resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_FALSE(parsed->candidates.empty());
  EXPECT_EQ(parsed->candidates.front().surface, "日本語");
  EXPECT_EQ(parsed->candidates.front().source, "model");

  std::remove(model_path.c_str());
}

TEST_F(DispatcherTest, NoLlamaZenzaiFallbackResponseIsParseable) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path = temp_directory.File("azookey_dispatcher_invalid_utf8_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  ipc::LoadModelRequest req;
  req.path = model_path;
  req.backend = "cpu";
  auto load_env = MakeReq(76, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(req));
  auto load_resp = dispatcher.Dispatch(load_env);
  ASSERT_TRUE(load_resp.has_value());
  ASSERT_TRUE(ipc::ParseLoadModelResponse(load_resp->payload_json)->ok);

  ipc::QueryCandidatesRequest query;
  query.reading = "むこう";
  auto query_env =
      MakeReq(77, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query));
  auto query_resp = dispatcher.Dispatch(query_env);
  ASSERT_TRUE(query_resp.has_value());
  auto parsed = ipc::ParseQueryCandidatesResponse(query_resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_FALSE(parsed->candidates.empty());
  EXPECT_EQ(parsed->candidates.front().surface, "むこう");

  auto health_resp = dispatcher.Dispatch(MakeReq(78, ipc::MessageType::Health, "{}"));
  ASSERT_TRUE(health_resp.has_value());
  auto health = ipc::ParseHealth(health_resp->payload_json);
  ASSERT_TRUE(health.has_value());
  EXPECT_EQ(health->status, "degraded");
  ASSERT_TRUE(health->last_error.has_value());
  EXPECT_NE(health->last_error->find("empty-generation"), std::string::npos);

  std::remove(model_path.c_str());
}

TEST_F(DispatcherTest, LoadModelCudaFallbackKeepsHealthOk) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const std::string model_path =
      temp_directory.File("azookey_dispatcher_cuda_fallback_zenzai.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  ipc::LoadModelRequest req;
  req.path = model_path;
  req.backend = "cuda";

  auto env = MakeReq(71, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(req));
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseLoadModelResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->ok);
  EXPECT_TRUE(parsed->error.has_value());

  auto health_env = MakeReq(72, ipc::MessageType::Health, "{}");
  auto health_resp = dispatcher.Dispatch(health_env);
  ASSERT_TRUE(health_resp.has_value());
  auto health = ipc::ParseHealth(health_resp->payload_json);
  ASSERT_TRUE(health.has_value());
  EXPECT_EQ(health->status, "ok");
  EXPECT_EQ(health->backend, "cpu");
  EXPECT_TRUE(health->model_loaded);
  EXPECT_FALSE(health->last_error.has_value());

  std::remove(model_path.c_str());
}

TEST_F(DispatcherTest, Health) {
  auto env = MakeReq(70, ipc::MessageType::Health, "{}");
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseHealth(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->status, "ok");
  EXPECT_TRUE(parsed->backend == "cpu" || parsed->backend == "cuda");
}

TEST_F(DispatcherTest, QueryDiagnosticsReportsRuntimeAndFallbackState) {
  auto env = MakeReq(701, ipc::MessageType::QueryDiagnostics, "{}");
  auto resp = dispatcher.Dispatch(env);
  ASSERT_TRUE(resp.has_value());
  EXPECT_EQ(resp->type, ipc::MessageType::QueryDiagnostics);

  auto parsed = ipc::ParseQueryDiagnostics(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->engine, "mock");
  EXPECT_FALSE(parsed->model_loaded);
  EXPECT_FALSE(parsed->loaded_model_path.has_value());
  EXPECT_TRUE(parsed->backend == "cpu" || parsed->backend == "cuda");
  EXPECT_EQ(parsed->learning_entries, 0u);
  EXPECT_EQ(parsed->user_dict_entries, 0u);
  EXPECT_EQ(parsed->fallback_state, "healthy");
  // No layer state was injected, so the field is left out.
  EXPECT_FALSE(parsed->neologd_layer.has_value());
  EXPECT_FALSE(parsed->backend_selection.has_value());
}

TEST_F(DispatcherTest, QueryDiagnosticsReportsPromptFormatOnlyForLoadedZenzaiModel) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  auto config = DefaultDispatcherConfig();
  config.runtime_tier = "llama_cpp";
  azookey::host::Dispatcher llama_dispatcher(&engine, &scheduler, &user_dict, config);
  const auto query = [&] {
    const auto response =
        llama_dispatcher.Dispatch(MakeReq(703, ipc::MessageType::QueryDiagnostics, "{}"));
    EXPECT_TRUE(response.has_value());
    return ipc::ParseQueryDiagnostics(response->payload_json);
  };

  // No model is loaded yet.
  auto before = query();
  ASSERT_TRUE(before.has_value());
  EXPECT_FALSE(before->prompt_format.has_value());

  const std::string model_path = temp_directory.File("azookey_dispatcher_prompt_format.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  options.prompt_format = azookey::host::ZenzaiPromptFormat::KanakanjiEdgeV1;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine.LoadModelWithResult(options).ok);

  auto after = query();
  ASSERT_TRUE(after.has_value());
  EXPECT_TRUE(after->model_loaded);
  EXPECT_EQ(after->prompt_format, "kanakanji-edge-v1");
}

TEST_F(DispatcherTest, QueryDiagnosticsOmitsPromptFormatWhenRuntimeIsMock) {
  const auto response = dispatcher.Dispatch(MakeReq(704, ipc::MessageType::QueryDiagnostics, "{}"));
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseQueryDiagnostics(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->prompt_format.has_value());
  EXPECT_EQ(response->payload_json.find("prompt_format"), std::string::npos);
}

TEST_F(DispatcherTest, QueryDiagnosticsPreservesStartupBackendSelectionAcrossConnections) {
  auto config = DefaultDispatcherConfig();
  config.backend_selection = ipc::BackendSelectionDiagnostics{
      "cli", "vulkan", "vulkan_candidate", true, 1, 2, true, false, 26100, true, false};
  auto current_auto = azookey::host::BackendKind::Vulkan;
  config.auto_backend = [&current_auto] { return current_auto; };
  azookey::host::Dispatcher first(&engine, &scheduler, &user_dict, config);
  azookey::host::Dispatcher second(&engine, &scheduler, &user_dict, config);
  // Changing the live auto backend must not rewrite the startup explanation.
  current_auto = azookey::host::BackendKind::Cpu;
  for (auto* connection : {&first, &second}) {
    const auto response =
        connection->Dispatch(MakeReq(702, ipc::MessageType::QueryDiagnostics, "{}"));
    ASSERT_TRUE(response);
    const auto parsed = ipc::ParseQueryDiagnostics(response->payload_json);
    ASSERT_TRUE(parsed && parsed->backend_selection);
    EXPECT_EQ(parsed->backend, "cpu");
    EXPECT_EQ(parsed->fallback_state, "healthy");
    EXPECT_EQ(parsed->backend_selection->source, "cli");
    EXPECT_EQ(parsed->backend_selection->auto_backend, "vulkan");
    EXPECT_EQ(parsed->backend_selection->reason, "vulkan_candidate");
    EXPECT_EQ(parsed->backend_selection->hw_gpu_count, 1u);
    EXPECT_EQ(parsed->backend_selection->hw_ml_only_count, 2u);
    EXPECT_EQ(parsed->backend_selection->os_build, 26100u);
    const auto health = connection->Dispatch(MakeReq(703, ipc::MessageType::Health, "{}"));
    ASSERT_TRUE(health);
    const auto parsed_health = ipc::ParseHealth(health->payload_json);
    ASSERT_TRUE(parsed_health);
    EXPECT_EQ(parsed_health->status, "ok");
    EXPECT_EQ(parsed_health->backend, "cpu");
    EXPECT_EQ(health->payload_json.find("backend_selection"), std::string::npos);
  }
}

TEST_F(DispatcherTest, QueryDiagnosticsReportsAutoVulkanBeforeModelLoad) {
  // Supply hardware facts without probing or requiring an actual GPU/loader.
  azookey::host::BackendSystemFacts facts;
  facts.adapters = std::vector<azookey::host::GraphicsAdapterInfo>{{true, true, true}};
  facts.vulkan_loader_present = true;
  facts.os_build = 26100;
  const auto selection =
      azookey::host::SelectAutoBackend(facts, azookey::host::CompiledBackends{false, true});
  ASSERT_EQ(selection.backend, azookey::host::BackendKind::Vulkan);

  azookey::host::RuntimeSettings settings;
  settings.model.enabled = false;
  const auto engine_config = azookey::host::ApplyRuntimeSettingsToEngineConfig(
      azookey::host::EngineConfig{}, settings, selection.backend);
  // Startup constructs the engine with the resolved config. ApplyConfig does
  // not replace the backend of an existing engine.
  azookey::host::InferenceEngine gpu_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                            nullptr, engine_config);
  auto config = DefaultDispatcherConfig();
  config.backend_selection =
      ipc::BackendSelectionDiagnostics{"auto",
                                       azookey::host::BackendName(selection.backend),
                                       azookey::host::BackendSelectionReasonName(selection.reason),
                                       true,
                                       static_cast<uint64_t>(selection.hardware_gpu_count),
                                       static_cast<uint64_t>(selection.hardware_ml_only_count),
                                       true,
                                       false,
                                       26100,
                                       selection.winml_os_eligible,
                                       false};
  azookey::host::Dispatcher gpu_dispatcher(&gpu_engine, &scheduler, &user_dict, config);
  const auto response =
      gpu_dispatcher.Dispatch(MakeReq(704, ipc::MessageType::QueryDiagnostics, "{}"));
  ASSERT_TRUE(response);
  const auto parsed = ipc::ParseQueryDiagnostics(response->payload_json);
  ASSERT_TRUE(parsed && parsed->backend_selection);
  EXPECT_FALSE(parsed->model_loaded);
  EXPECT_EQ(parsed->backend, "vulkan");
  EXPECT_EQ(parsed->backend, parsed->backend_selection->auto_backend);
  EXPECT_EQ(parsed->backend_selection->reason, "vulkan_candidate");
  EXPECT_EQ(parsed->backend_selection->hw_gpu_count, 1u);
}

TEST_F(DispatcherTest, QueryDiagnosticsReportsTheNeologdLayerState) {
  auto config = DefaultDispatcherConfig();
  config.neologd_layer = std::make_shared<azookey::host::NeologdLayerState>();
  azookey::host::Dispatcher layer_dispatcher(&engine, &scheduler, &user_dict, config);
  const auto layer_of = [&](uint64_t id) {
    const auto response =
        layer_dispatcher.Dispatch(MakeReq(id, ipc::MessageType::QueryDiagnostics, "{}"));
    EXPECT_TRUE(response.has_value());
    const auto parsed =
        response ? ipc::ParseQueryDiagnostics(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->neologd_layer : std::nullopt;
  };

  auto layer = layer_of(702);
  ASSERT_TRUE(layer.has_value());
  EXPECT_EQ(layer->state, ipc::kNeologdLayerNotRequested);
  EXPECT_FALSE(layer->reason.has_value());

  config.neologd_layer->Set(ipc::kNeologdLayerError, std::string("pack download failed"));
  layer = layer_of(703);
  ASSERT_TRUE(layer.has_value());
  EXPECT_EQ(layer->state, ipc::kNeologdLayerError);
  EXPECT_EQ(layer->reason, std::optional<std::string>("pack download failed"));

  config.neologd_layer->Set(ipc::kNeologdLayerReady);
  layer = layer_of(704);
  ASSERT_TRUE(layer.has_value());
  EXPECT_EQ(layer->state, ipc::kNeologdLayerReady);
  EXPECT_FALSE(layer->reason.has_value());
}

TEST_F(DispatcherTest, QueryDiagnosticsReportsModelFailureAndDisabledModelWithoutChangingState) {
  const auto missing_path = temp_directory.File("azookey_dispatcher_diagnostics_missing.gguf");
  std::remove(missing_path.c_str());
  azookey::host::ModelLoadOptions options;
  options.path = missing_path;
  ASSERT_FALSE(engine.LoadModelWithResult(options).ok);
  ASSERT_EQ(engine.health_state(), azookey::host::HealthState::DegradedModel);

  const auto settings_path = temp_directory.File("azookey_dispatcher_diagnostics_settings.json");
  std::remove(settings_path.c_str());
  {
    std::ofstream out(settings_path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out << R"({"model":{"enabled":true}})";
  }
  azookey::host::SettingsStore settings_store(settings_path);
  settings_store.Load();
  azookey::host::Dispatcher config_dispatcher(&engine, &scheduler, &user_dict,
                                              DefaultDispatcherConfig(), &settings_store);
  const auto fallback_state = [&](uint64_t id) {
    const auto response =
        config_dispatcher.Dispatch(MakeReq(id, ipc::MessageType::QueryDiagnostics, "{}"));
    EXPECT_TRUE(response.has_value());
    const auto parsed =
        response ? ipc::ParseQueryDiagnostics(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->fallback_state : std::string();
  };
  EXPECT_EQ(fallback_state(702), "degraded_model");

  {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << R"({"model":{"enabled":false}})";
  }
  const auto update =
      config_dispatcher.Dispatch(MakeReq(703, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(update.has_value());
  EXPECT_EQ(engine.health_state(), azookey::host::HealthState::DegradedModel);
  EXPECT_EQ(fallback_state(704), "healthy");
  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, UpdateConfigWithoutSettingsStoreReturnsError) {
  auto resp = dispatcher.Dispatch(MakeReq(73, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(resp.has_value());
  EXPECT_EQ(resp->type, ipc::MessageType::UpdateConfig);
  auto parsed = ipc::ParseUpdateConfigResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->ok);
  ASSERT_TRUE(parsed->error.has_value());
  EXPECT_EQ(*parsed->error, "settings store not configured");
}

TEST_F(DispatcherTest, DispatcherConfigCopiesShareUpdateConfigMutex) {
  azookey::host::DispatcherConfig config;
  const auto shared_mutex = config.update_config_mutex;
  azookey::host::DispatcherConfig copy = config;

  ASSERT_TRUE(shared_mutex);
  EXPECT_EQ(copy.update_config_mutex, shared_mutex);
  EXPECT_NE(azookey::host::DispatcherConfig{}.update_config_mutex, shared_mutex);
}

TEST_F(DispatcherTest, UpdateConfigReloadsSettingsAndAppliesEngineConfig) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_settings.json");
  std::remove(settings_path.c_str());

  {
    std::ofstream out(settings_path, std::ios::binary);
    out << R"({"liveConversion":false,"backendPreference":"cuda"})";
  }
  azookey::host::SettingsStore settings_store(settings_path);
  azookey::host::Dispatcher config_dispatcher(&engine, &scheduler, &user_dict,
                                              DefaultDispatcherConfig(), &settings_store);

  auto resp = config_dispatcher.Dispatch(MakeReq(74, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseUpdateConfigResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->ok);
  EXPECT_FALSE(engine.config().enable_live_conversion);
  EXPECT_EQ(engine.backend(), azookey::host::BackendKind::Cuda);

  {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << R"({"liveConversion":true,"backendPreference":"auto"})";
  }

  auto second = config_dispatcher.Dispatch(MakeReq(75, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(second.has_value());
  auto second_payload = ipc::ParseUpdateConfigResponse(second->payload_json);
  ASSERT_TRUE(second_payload.has_value());
  EXPECT_TRUE(second_payload->ok);
  EXPECT_TRUE(engine.config().enable_live_conversion);
  EXPECT_EQ(engine.backend(), azookey::host::BackendKind::Cpu);

  std::remove(settings_path.c_str());
}

// M25: the Host moves `auto` with the power source, and UpdateConfig resolves
// `auto` to the value at the time of the reload, not the one from startup.
TEST_F(DispatcherTest, UpdateConfigResolvesAutoToTheCurrentAutoBackend) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_auto_backend_settings.json");
  std::remove(settings_path.c_str());
  {
    std::ofstream out(settings_path, std::ios::binary);
    out << R"({"backendPreference":"auto"})";
  }
  azookey::host::SettingsStore settings_store(settings_path);
  auto config = DefaultDispatcherConfig();
  config.default_backend = azookey::host::BackendKind::Cpu;
  auto current = azookey::host::BackendKind::Vulkan;
  config.auto_backend = [&current] { return current; };
  azookey::host::Dispatcher config_dispatcher(&engine, &scheduler, &user_dict, config,
                                              &settings_store);

  auto on_ac = config_dispatcher.Dispatch(MakeReq(77, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(on_ac.has_value());
  EXPECT_EQ(engine.config().backend, azookey::host::BackendKind::Vulkan);

  current = azookey::host::BackendKind::Cpu;  // the power source moved to battery
  auto on_battery = config_dispatcher.Dispatch(MakeReq(78, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(on_battery.has_value());
  EXPECT_EQ(engine.config().backend, azookey::host::BackendKind::Cpu);

  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, UpdateConfigInvalidSettingsPreservesRuntimeConfig) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const auto settings_path = temp_directory.File("azookey_dispatcher_invalid_reload_settings.json");
  const auto model_path = temp_directory.File("azookey_dispatcher_invalid_reload_zenzai.gguf");
  const auto model_json_path = std::filesystem::path(model_path).generic_string();
  std::remove(settings_path.c_str());
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);

  {
    std::ofstream out(settings_path, std::ios::binary);
    out << R"({"model":{"selectedPath":")" << model_json_path << R"("}})";
  }
  azookey::host::SettingsStore settings_store(settings_path);
  azookey::host::Dispatcher config_dispatcher(&engine, &scheduler, &user_dict,
                                              DefaultDispatcherConfig(), &settings_store);

  auto resp = config_dispatcher.Dispatch(MakeReq(76, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseUpdateConfigResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  ASSERT_TRUE(parsed->ok);
  ASSERT_TRUE(engine.model_loaded());
  EXPECT_EQ(engine.config().model_path, model_json_path);

  {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << "{ invalid json";
  }

  auto invalid = config_dispatcher.Dispatch(MakeReq(77, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(invalid.has_value());
  auto invalid_payload = ipc::ParseUpdateConfigResponse(invalid->payload_json);
  ASSERT_TRUE(invalid_payload.has_value());
  EXPECT_FALSE(invalid_payload->ok);
  ASSERT_TRUE(invalid_payload->error.has_value());
  EXPECT_TRUE(engine.model_loaded());
  EXPECT_EQ(engine.config().model_path, model_json_path);

  std::remove(settings_path.c_str());
  std::remove(model_path.c_str());
}

TEST_F(DispatcherTest, UpdateConfigNotifiesTrendingSettingsAndSafeModeButNotInvalidReload) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_trending_callback.json");
  struct SettingsCleanup {
    std::string path;
    ~SettingsCleanup() { std::remove(path.c_str()); }
  } cleanup{settings_path};
  const auto write_settings = [&](const std::string& json) {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(out.is_open());
    out << json;
  };
  azookey::host::SettingsStore settings_store(settings_path);
  std::vector<azookey::host::EngineConfig> applied_configs;
  auto config = DefaultDispatcherConfig();
  config.on_config_applied = [&](const azookey::host::EngineConfig& applied) {
    // Publication must happen before the callback can notify its worker.
    EXPECT_EQ(engine.config().auto_word_trending_enabled, applied.auto_word_trending_enabled);
    EXPECT_EQ(engine.config().auto_word_trending_interval_hours,
              applied.auto_word_trending_interval_hours);
    applied_configs.push_back(applied);
  };
  std::vector<bool> network_policies;
  config.on_network_policy_applied = [&](bool network_allowed) {
    // Follows the trending notification of the same reload.
    EXPECT_EQ(network_policies.size() + 1, applied_configs.size());
    network_policies.push_back(network_allowed);
  };
  azookey::host::Dispatcher first(&engine, &scheduler, &user_dict, config, &settings_store);
  azookey::host::Dispatcher second(&engine, &scheduler, &user_dict, config, &settings_store);

  write_settings(R"({"autoUpdate":{"enabled":true},"autoWordRegistration":{"trendingEnabled":true,
                    "trendingIntervalHours":6,"registrationMode":"auto"}})");
  const auto enabled = first.Dispatch(MakeReq(740, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(enabled);
  const auto enabled_payload = ipc::ParseUpdateConfigResponse(enabled->payload_json);
  ASSERT_TRUE(enabled_payload);
  ASSERT_TRUE(enabled_payload->ok);
  ASSERT_EQ(applied_configs.size(), 1u);
  EXPECT_TRUE(applied_configs.back().auto_word_trending_enabled);
  EXPECT_EQ(applied_configs.back().auto_word_trending_interval_hours, 6u);
  EXPECT_TRUE(applied_configs.back().auto_word_auto_register);
  // DEV-1934: the opted-in update check is on under normal mode.
  EXPECT_TRUE(applied_configs.back().auto_update_enabled);

  write_settings(R"({"privacy":{"mode":"offline"},"autoUpdate":{"enabled":true},
                    "autoWordRegistration":{
                    "trendingEnabled":true,"trendingIntervalHours":6,"registrationMode":"auto"}})");
  const auto offline = second.Dispatch(MakeReq(743, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(offline);
  const auto offline_payload = ipc::ParseUpdateConfigResponse(offline->payload_json);
  ASSERT_TRUE(offline_payload);
  ASSERT_TRUE(offline_payload->ok);
  ASSERT_EQ(applied_configs.size(), 2u);
  EXPECT_FALSE(applied_configs.back().auto_word_trending_enabled);
  EXPECT_EQ(applied_configs.back().auto_word_trending_interval_hours, 6u);
  EXPECT_TRUE(applied_configs.back().auto_word_auto_register);
  EXPECT_TRUE(settings_store.settings().auto_word.trending_enabled);
  // ...and off under offline, so the checker stops its network work.
  EXPECT_FALSE(applied_configs.back().auto_update_enabled);
  EXPECT_TRUE(settings_store.settings().auto_update.enabled);
  EXPECT_EQ(network_policies, (std::vector<bool>{true, false}));

  write_settings("{ invalid json");
  const auto invalid_offline = first.Dispatch(MakeReq(744, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(invalid_offline);
  const auto invalid_offline_payload =
      ipc::ParseUpdateConfigResponse(invalid_offline->payload_json);
  ASSERT_TRUE(invalid_offline_payload);
  EXPECT_FALSE(invalid_offline_payload->ok);
  EXPECT_EQ(applied_configs.size(), 2u);
  EXPECT_EQ(network_policies.size(), 2u);
  EXPECT_FALSE(engine.config().auto_word_trending_enabled);

  write_settings(R"({"privacy":{"mode":"normal"},"autoWordRegistration":{
                    "trendingEnabled":true,"trendingIntervalHours":6,"registrationMode":"auto"}})");
  const auto resumed = first.Dispatch(MakeReq(745, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(resumed);
  const auto resumed_payload = ipc::ParseUpdateConfigResponse(resumed->payload_json);
  ASSERT_TRUE(resumed_payload);
  ASSERT_TRUE(resumed_payload->ok);
  ASSERT_EQ(applied_configs.size(), 3u);
  EXPECT_TRUE(applied_configs.back().auto_word_trending_enabled);
  EXPECT_TRUE(settings_store.settings().auto_word.trending_enabled);
  EXPECT_EQ(network_policies, (std::vector<bool>{true, false, true}));

  write_settings(R"({"safeMode":{"enabled":true},"autoWordRegistration":{
                    "trendingEnabled":true,"trendingIntervalHours":12}})");
  const auto safe = second.Dispatch(MakeReq(741, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(safe);
  const auto safe_payload = ipc::ParseUpdateConfigResponse(safe->payload_json);
  ASSERT_TRUE(safe_payload);
  ASSERT_TRUE(safe_payload->ok);
  ASSERT_EQ(applied_configs.size(), 4u);
  EXPECT_FALSE(applied_configs.back().auto_word_trending_enabled);
  EXPECT_EQ(applied_configs.back().auto_word_trending_interval_hours, 12u);
  EXPECT_FALSE(applied_configs.back().auto_word_auto_register);
  EXPECT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);

  write_settings("{ invalid json");
  const auto invalid = first.Dispatch(MakeReq(742, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(invalid);
  const auto invalid_payload = ipc::ParseUpdateConfigResponse(invalid->payload_json);
  ASSERT_TRUE(invalid_payload);
  EXPECT_FALSE(invalid_payload->ok);
  EXPECT_EQ(applied_configs.size(), 4u);
  EXPECT_FALSE(engine.config().auto_word_trending_enabled);
  EXPECT_EQ(engine.config().auto_word_trending_interval_hours, 12u);
}

TEST_F(DispatcherTest, UpdateConfigPreservesCliBackendAndModelOverrides) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }

  const auto settings_path = temp_directory.File("azookey_dispatcher_override_settings.json");
  const auto cli_model_path = temp_directory.File("azookey_dispatcher_override_zenzai.gguf");
  std::remove(settings_path.c_str());
  std::remove(cli_model_path.c_str());
  WriteMinimalGguf(cli_model_path);

  {
    std::ofstream out(settings_path, std::ios::binary);
    out << R"({
      "backendPreference": "cuda",
      "model": {
        "selectedPath": "C:/models/settings-selected.gguf"
      }
    })";
  }

  azookey::host::SettingsStore settings_store(settings_path);
  azookey::host::DispatcherConfig config;
  config.host_version = "0.1.0";
  config.protocol_version = kProtocolVersion;
  config.override_backend = azookey::host::BackendKind::Cpu;
  config.override_model_path = cli_model_path;
  azookey::host::Dispatcher config_dispatcher(&engine, &scheduler, &user_dict, config,
                                              &settings_store);

  auto resp = config_dispatcher.Dispatch(MakeReq(76, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(resp.has_value());
  auto parsed = ipc::ParseUpdateConfigResponse(resp->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->ok);
  EXPECT_EQ(engine.backend(), azookey::host::BackendKind::Cpu);
  EXPECT_EQ(engine.config().model_path, cli_model_path);

  std::remove(settings_path.c_str());
  std::remove(cli_model_path.c_str());
}

// Verify that a token-configured Dispatcher isolates auth state per instance.
// Connection A authenticates; a separate Dispatcher (simulating connection B)
// must NOT inherit A's authenticated state.
TEST_F(DispatcherTest, CrossClientAuthIsolation) {
  azookey::host::DispatcherConfig config;
  config.host_version = "0.1.0";
  config.protocol_version = kProtocolVersion;
  config.handshake_token = "secret";

  azookey::host::Dispatcher conn_a(&engine, &scheduler, &user_dict, config);
  azookey::host::Dispatcher conn_b(&engine, &scheduler, &user_dict, config);

  // Connection A authenticates successfully.
  ipc::HandshakeRequest req;
  req.tip_version = "0.1.0";
  req.protocol_version = kProtocolVersion;
  req.handshake_token = "secret";
  auto resp_a =
      conn_a.Dispatch(MakeReq(1, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
  ASSERT_TRUE(resp_a.has_value());
  EXPECT_TRUE(ipc::ParseHandshakeResponse(resp_a->payload_json)->accepted);

  // Connection B has NOT performed a handshake; AddUserWord must be rejected
  // (returns ok=false rather than nullopt so the client does not hang).
  ipc::AddUserWordRequest add;
  add.word = "test";
  add.ruby = "てすと";
  auto resp_b =
      conn_b.Dispatch(MakeReq(2, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(resp_b.has_value());
  EXPECT_FALSE(ipc::ParseAddUserWordResponse(resp_b->payload_json)->ok);
  EXPECT_TRUE(user_dict.Lookup("てすと").empty());

  // A failed handshake on B must not de-authenticate A.
  ipc::HandshakeRequest bad_req = req;
  bad_req.handshake_token = "wrong";
  conn_b.Dispatch(MakeReq(3, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(bad_req)));
  auto resp_a2 =
      conn_a.Dispatch(MakeReq(4, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(resp_a2.has_value());
  EXPECT_TRUE(ipc::ParseAddUserWordResponse(resp_a2->payload_json)->ok);
}

TEST_F(DispatcherTest, CrossClientCancelUsesHandshakeClientIdNamespace) {
  azookey::host::Dispatcher primary_a(&engine, &scheduler, &user_dict, DefaultDispatcherConfig());
  azookey::host::Dispatcher cancel_a(&engine, &scheduler, &user_dict, DefaultDispatcherConfig());
  azookey::host::Dispatcher primary_b(&engine, &scheduler, &user_dict, DefaultDispatcherConfig());

  auto handshake = [this](azookey::host::Dispatcher& connection, const std::string& client_id,
                          uint64_t request_id) {
    ipc::HandshakeRequest req;
    req.tip_version = "0.1.0";
    req.protocol_version = kProtocolVersion;
    req.client_id = client_id;
    auto response = connection.Dispatch(
        MakeReq(request_id, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
    return response && ipc::ParseHandshakeResponse(response->payload_json)->accepted;
  };

  ASSERT_TRUE(handshake(primary_a, "client-a", 1));
  ASSERT_TRUE(handshake(cancel_a, "client-a", 2));
  ASSERT_TRUE(handshake(primary_b, "client-b", 3));

  ipc::CancelPayload cancel;
  cancel.target_request_id = 81;
  EXPECT_FALSE(cancel_a.Dispatch(MakeReq(4, ipc::MessageType::Cancel, ipc::BuildCancel(cancel)))
                   .has_value());

  ipc::QueryCandidatesRequest query;
  query.reading = "わたし";
  const auto query_payload = ipc::BuildQueryCandidatesRequest(query);

  auto response_b =
      primary_b.Dispatch(MakeReq(81, ipc::MessageType::QueryCandidates, query_payload));
  ASSERT_TRUE(response_b.has_value());

  auto response_a =
      primary_a.Dispatch(MakeReq(81, ipc::MessageType::QueryCandidates, query_payload));
  EXPECT_FALSE(response_a.has_value());
}

TEST_F(DispatcherTest, RepeatedHandshakeDoesNotRetainClientStateAfterDisconnect) {
  auto handshake = [this](azookey::host::Dispatcher& connection, uint64_t request_id) {
    ipc::HandshakeRequest req;
    req.tip_version = "0.1.0";
    req.protocol_version = kProtocolVersion;
    req.client_id = "client-a";
    auto response = connection.Dispatch(
        MakeReq(request_id, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
    return response && ipc::ParseHandshakeResponse(response->payload_json)->accepted;
  };

  {
    azookey::host::Dispatcher connection(&engine, &scheduler, &user_dict,
                                         DefaultDispatcherConfig());
    ASSERT_TRUE(handshake(connection, 1));
    ASSERT_TRUE(handshake(connection, 2));

    ipc::CancelPayload cancel;
    cancel.target_request_id = 81;
    EXPECT_FALSE(connection.Dispatch(MakeReq(3, ipc::MessageType::Cancel, ipc::BuildCancel(cancel)))
                     .has_value());
  }

  azookey::host::Dispatcher replacement(&engine, &scheduler, &user_dict, DefaultDispatcherConfig());
  ASSERT_TRUE(handshake(replacement, 4));
  ipc::QueryCandidatesRequest query;
  query.reading = "わたし";
  EXPECT_TRUE(replacement
                  .Dispatch(MakeReq(81, ipc::MessageType::QueryCandidates,
                                    ipc::BuildQueryCandidatesRequest(query)))
                  .has_value());
}

// ---- M35 / M36-A ----

TEST_F(DispatcherTest, ObserveTypoIsFireAndForgetAndUpdatesTheStore) {
  EnableEventPrivacy(dispatcher);
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);

  ipc::ObserveTypoRequest request;
  request.secure = false;
  request.learning_allowed = true;
  request.wrong_reading = "こんちには";
  request.correct_reading = "こんにちは";
  request.timestamp_ms = 1'700'000'000'000ULL;

  const auto response = dispatcher.Dispatch(
      MakeReq(51, ipc::MessageType::ObserveTypo, ipc::BuildObserveTypoRequest(request)));
  // Spec section 7: no reply at all, so a blocking client must not wait on one.
  EXPECT_FALSE(response.has_value());
  EXPECT_EQ(typo.ReadingPairs().size(), 1u);

  // A malformed payload is dropped just as silently.
  EXPECT_FALSE(dispatcher.Dispatch(MakeReq(52, ipc::MessageType::ObserveTypo, "{}")).has_value());
  EXPECT_EQ(typo.ReadingPairs().size(), 1u);

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

TEST_F(DispatcherTest, QueryCandidatesReportsTheCorrectedReadingUnderAutoReplace) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_auto.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  auto config = engine.config();
  config.typo_correction_mode = "auto_replace";
  config.typo_min_count = 2;
  engine.ApplyConfig(config);

  // The dispatcher stamps the query with the wall clock, and Lookup ignores
  // records older than 180 days, so the observation has to be recent.
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);

  ipc::QueryCandidatesRequest query;
  query.reading = "こんちには";
  query.secure = false;
  const auto response = dispatcher.Dispatch(
      MakeReq(53, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query)));
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseQueryCandidatesResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->corrected_reading, "こんにちは");

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

// M66 (segment-editing-spec section 5.3): a first segment's request, one with
// remaining_reading, is converted as given under every Host mode: no
// corrected_reading, and no suggested candidate of another reading.
TEST_F(DispatcherTest, FirstSegmentRequestIsNeverCorrected) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_first_segment.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);

  uint64_t id = 7100;
  const auto query = [&](const std::string& remaining) {
    ipc::QueryCandidatesRequest request;
    request.reading = "こんちには";
    request.secure = false;
    request.learning_allowed = true;
    request.remaining_reading = remaining;
    const auto response = dispatcher.Dispatch(MakeReq(++id, ipc::MessageType::QueryCandidates,
                                                      ipc::BuildQueryCandidatesRequest(request)));
    EXPECT_TRUE(response.has_value());
    auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed.value_or(ipc::QueryCandidatesResponse{});
  };
  const auto has_corrected_candidate = [](const ipc::QueryCandidatesResponse& response) {
    return std::any_of(response.candidates.begin(), response.candidates.end(),
                       [](const ipc::CandidateField& c) { return c.reading == "こんにちは"; });
  };
  for (const std::string host_mode : {"suggest", "auto_replace"}) {
    SCOPED_TRACE(host_mode);
    auto config = engine.config();
    config.typo_correction_mode = host_mode;
    config.typo_min_count = 2;
    engine.ApplyConfig(config);
    // Without the field the Host corrects, so the store does apply here.
    const auto whole = query("");
    ASSERT_FALSE(whole.candidates.empty());
    EXPECT_EQ(whole.corrected_reading, host_mode == "auto_replace" ? "こんにちは" : "");
    EXPECT_TRUE(has_corrected_candidate(whole));

    const auto first = query("です");
    ASSERT_FALSE(first.candidates.empty());
    EXPECT_TRUE(first.corrected_reading.empty());
    EXPECT_FALSE(has_corrected_candidate(first));
  }

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

// Without a typo store there is nothing to correct, and the field leaves the
// candidates as they are: this engine loads no lattice_core, the only reader of
// the remaining reading (TheRemainingReadingReachesTheEngine below has one).
TEST_F(DispatcherTest, FirstSegmentRequestWithoutATypoStoreConvertsLikeAnyOther) {
  uint64_t id = 7200;
  const auto surfaces = [&](const std::string& remaining) {
    ipc::QueryCandidatesRequest request;
    request.reading = "きょう";
    request.remaining_reading = remaining;
    const auto response = dispatcher.Dispatch(MakeReq(++id, ipc::MessageType::QueryCandidates,
                                                      ipc::BuildQueryCandidatesRequest(request)));
    EXPECT_TRUE(response.has_value());
    const auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    std::vector<std::string> result;
    if (parsed)
      for (const auto& candidate : parsed->candidates) result.push_back(candidate.surface);
    return result;
  };
  const auto whole = surfaces("");
  EXPECT_FALSE(whole.empty());
  EXPECT_EQ(surfaces("は"), whole);
}

// M66 (segment-editing-spec section 10): the remaining reading reaches the engine, whose lattice
// (lattice fixture, no model) costs the first segment's paths with it: お京 trails お今日 by
// 4000 instead of 3000 (C = 10000), so its score falls from 0.7 to 0.6.
TEST(FirstSegmentDispatchTest, TheRemainingReadingReachesTheEngine) {
  azookey::host::EngineConfig config;
  config.max_candidates = 0;
  config.lattice.enabled = true;
  azookey::host::InferenceEngine engine(std::make_unique<azookey::core::SimpleConverter>(), nullptr,
                                        config);
  const auto loaded =
      engine.LoadBundledDictionaryLayers(std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "lattice");
  ASSERT_FALSE(loaded.empty());
  ASSERT_TRUE(loaded.back().loaded) << loaded.back().error;
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());

  uint64_t id = 7300;
  const auto score = [&](const std::string& remaining) {
    ipc::QueryCandidatesRequest request;
    request.reading = "おきょう";
    request.remaining_reading = remaining;
    ipc::Envelope env;
    env.version = 1;
    env.request_id = ++id;
    env.type = ipc::MessageType::QueryCandidates;
    env.payload_json = ipc::BuildQueryCandidatesRequest(request);
    const auto response = dispatcher.Dispatch(env);
    EXPECT_TRUE(response.has_value());
    const auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    if (parsed)
      for (const auto& candidate : parsed->candidates)
        if (candidate.surface == "お京") {
          EXPECT_EQ(candidate.reading, "おきょう");
          return candidate.score;
        }
    return -1.0;
  };
  EXPECT_DOUBLE_EQ(score(""), 0.7);
  EXPECT_DOUBLE_EQ(score("はいいてんきです"), 0.6);
}

// M55 (typo-correction-learning-spec section 12.13): a requested
// typo_correction_mode and raw_keys leave the conversion to the mode the Host
// settings resolve to (SafeMode resolves to off), secure or not, so a request
// can never raise it.
TEST_F(DispatcherTest, RequestedTypoModeLeavesTheHostModeAsItIs) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_requested_mode.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);

  uint64_t id = 7000;
  const auto query = [&](bool secure, const std::string& mode) {
    ipc::QueryCandidatesRequest request;
    request.reading = "こんちには";
    request.secure = secure;
    request.learning_allowed = !secure;
    request.typo_correction_mode = mode;
    request.raw_keys = "konntiniha";
    const auto response = dispatcher.Dispatch(MakeReq(++id, ipc::MessageType::QueryCandidates,
                                                      ipc::BuildQueryCandidatesRequest(request)));
    EXPECT_TRUE(response.has_value());
    auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed.value_or(ipc::QueryCandidatesResponse{});
  };
  const auto surfaces = [](const ipc::QueryCandidatesResponse& response) {
    std::vector<std::string> result;
    for (const auto& candidate : response.candidates) result.push_back(candidate.surface);
    return result;
  };
  for (const std::string host_mode : {"off", "suggest", "auto_replace"}) {
    SCOPED_TRACE(host_mode);
    auto config = engine.config();
    config.typo_correction_mode = host_mode;
    config.typo_min_count = 2;
    engine.ApplyConfig(config);
    for (const bool secure : {false, true}) {
      SCOPED_TRACE(secure);
      const auto unspecified = query(secure, "");
      ASSERT_FALSE(unspecified.candidates.empty());
      // A secure request is never corrected (section 12.12.2).
      EXPECT_EQ(unspecified.corrected_reading,
                !secure && host_mode == "auto_replace" ? "こんにちは" : "");
      for (const std::string mode : {"off", "suggest", "rank", "aggressive"}) {
        SCOPED_TRACE(mode);
        const auto requested = query(secure, mode);
        EXPECT_EQ(requested.corrected_reading, unspecified.corrected_reading);
        EXPECT_EQ(surfaces(requested), surfaces(unspecified));
      }
    }
  }

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

// M55 section 12.14: typoCorrection.learnPersonalPatterns false stops ObserveTypo
// from accumulating pairs, and a settings reload that turns it on resumes it.
TEST_F(DispatcherTest, ObserveTypoFollowsLearnPersonalPatterns) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_typo_learning.json");
  const auto write_settings = [&](const char* text) {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  write_settings(
      R"({"privacy":{"mode":"normal"},"typoCorrection":{"learnPersonalPatterns":false}})");
  azookey::host::SettingsStore settings_store(settings_path);
  ASSERT_EQ(settings_store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::Dispatcher learning(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                     &settings_store);
  EnableEventPrivacy(learning);
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_learning.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);

  ipc::ObserveTypoRequest request;
  request.secure = false;
  request.learning_allowed = true;
  request.wrong_reading = "こんちには";
  request.correct_reading = "こんにちは";
  request.timestamp_ms = 1'700'000'000'000ULL;
  const auto observe = [&](uint64_t id) {
    EXPECT_FALSE(learning
                     .Dispatch(MakeReq(id, ipc::MessageType::ObserveTypo,
                                       ipc::BuildObserveTypoRequest(request)))
                     .has_value());
  };
  observe(7101);
  EXPECT_EQ(typo.ReadingPairs().size(), 0u);

  // Typo correction off stops it as well, through the same reload, before the
  // engine config (still suggest here) follows.
  uint64_t id = 7102;
  for (const char* off : {R"({"privacy":{"mode":"normal"},"typoCorrection":{"enabled":false}})",
                          R"({"privacy":{"mode":"normal"},"typoCorrection":{"mode":"off"}})",
                          R"({"privacy":{"mode":"normal"},"typoCorrectionMode":"off"})"}) {
    SCOPED_TRACE(off);
    write_settings(off);
    ASSERT_EQ(settings_store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
    ASSERT_EQ(engine.config().typo_correction_mode, "suggest");
    observe(id++);
    EXPECT_EQ(typo.ReadingPairs().size(), 0u);
  }

  write_settings(R"({"privacy":{"mode":"normal"}})");
  ASSERT_EQ(settings_store.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  observe(id++);
  EXPECT_EQ(typo.ReadingPairs().size(), 1u);

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
  std::remove(settings_path.c_str());
}

// typo-correction-learning-spec section 12.12.2: every UpdateConfig carries
// the published privacy_mode_secure to the typo store, including the secure an
// unreadable settings.json publishes (fail closed).
TEST_F(DispatcherTest, UpdateConfigSuspendsTypoLearningWhilePrivacyIsSecure) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_typo_secure.json");
  const auto write_settings = [&](const char* text) {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  write_settings(R"({"privacy":{"mode":"normal"}})");
  azookey::host::SettingsStore settings_store(settings_path);
  ASSERT_EQ(settings_store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_secure.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  azookey::host::EngineConfig engine_config;
  engine_config.learning_flush_every_n = 100;
  engine_config.learning_flush_interval_sec = 3600;
  azookey::learning::LearningStore target_store(temp_directory.File("typo_secure_learning.tsv"),
                                                &azookey::learning::test::Crypto());
  azookey::host::InferenceEngine target_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                               &target_store, engine_config);
  target_engine.SetTypoStore(&typo);
  azookey::host::Dispatcher target(&target_engine, &scheduler, &user_dict,
                                   DefaultDispatcherConfig(), &settings_store);
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  ASSERT_TRUE(target_engine.ObserveTypo("こんちには", "こんにちは", now));
  ASSERT_TRUE(target_engine.ObserveTypo("ありがおう", "ありがとう", now));
  azookey::learning::TypoLearningStore reloaded(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(reloaded.Load(now).mode, azookey::learning::TypoLearningMode::V2);
  ASSERT_EQ(reloaded.ReadingPairs().size(), 1u);
  uint64_t id = 7201;
  const auto update = [&](const char* text) {
    write_settings(text);
    EXPECT_TRUE(target.Dispatch(MakeReq(id++, ipc::MessageType::UpdateConfig, "{}")).has_value());
  };

  update(R"({"privacy":{"mode":"secure"}})");
  EXPECT_TRUE(typo.writes_suspended());
  EXPECT_FALSE(target_engine.ObserveTypo("おはよお", "おはよう", now));
  EXPECT_TRUE(target_engine.FlushLearningStore());
  ASSERT_EQ(reloaded.Load(now).mode, azookey::learning::TypoLearningMode::V2);
  EXPECT_EQ(reloaded.ReadingPairs().size(), 2u);
  update(R"({"privacy":{"mode":"normal"}})");
  EXPECT_FALSE(typo.writes_suspended());
  update("{ not json");
  EXPECT_TRUE(typo.writes_suspended());
  update(R"({"privacy":{"mode":"normal"}})");
  EXPECT_FALSE(typo.writes_suspended());
}

// D-010 (typo-correction-learning-spec section 12.8): the Host reports a typo
// store its start rebuilt from a corrupt file, and leaves the field out
// otherwise.
TEST_F(DispatcherTest, QueryDiagnosticsReportsARebuiltTypoStore) {
  const auto plain = dispatcher.Dispatch(MakeReq(7210, ipc::MessageType::QueryDiagnostics, "{}"));
  ASSERT_TRUE(plain.has_value());
  EXPECT_EQ(plain->payload_json.find("typo_store_rebuilt"), std::string::npos);
  const auto plain_parsed = ipc::ParseQueryDiagnostics(plain->payload_json);
  ASSERT_TRUE(plain_parsed.has_value());
  EXPECT_FALSE(plain_parsed->typo_store_rebuilt);

  auto config = DefaultDispatcherConfig();
  config.typo_store_rebuilt = true;
  azookey::host::Dispatcher rebuilt(&engine, &scheduler, &user_dict, config);
  const auto response = rebuilt.Dispatch(MakeReq(7211, ipc::MessageType::QueryDiagnostics, "{}"));
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseQueryDiagnostics(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->typo_store_rebuilt);
}

// typo-correction-learning-spec section 12.12.2 (DEV-2149, replacing the
// DEV-1956 rule that left it to the TIP): a secure request, per-key or for the
// window, gets no correction in any mode, and neither does any request while
// the published privacy_mode_secure is on.
TEST_F(DispatcherTest, SecureRequestsAndSecurePrivacyAreNeverCorrected) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_typo_secure_apply.json");
  const auto write_settings = [&](const char* text) {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  write_settings(R"({"privacy":{"mode":"normal"}})");
  azookey::host::SettingsStore settings_store(settings_path);
  ASSERT_EQ(settings_store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings_store);
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_secure_apply.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);

  uint64_t id = 7220;
  const auto query = [&](bool secure, bool live) {
    ipc::QueryCandidatesRequest request;
    request.reading = "こんちには";
    request.secure = secure;
    request.learning_allowed = !secure;
    request.live = live;
    const auto response = target.Dispatch(MakeReq(++id, ipc::MessageType::QueryCandidates,
                                                  ipc::BuildQueryCandidatesRequest(request)));
    EXPECT_TRUE(response.has_value());
    auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed.value_or(ipc::QueryCandidatesResponse{});
  };
  const auto has_corrected_candidate = [](const ipc::QueryCandidatesResponse& response) {
    return std::any_of(response.candidates.begin(), response.candidates.end(),
                       [](const ipc::CandidateField& c) { return c.reading == "こんにちは"; });
  };
  const auto update = [&](const char* text) {
    write_settings(text);
    ASSERT_TRUE(target.Dispatch(MakeReq(++id, ipc::MessageType::UpdateConfig, "{}")).has_value());
  };
  for (const char* host_mode : {"suggest", "aggressive"}) {
    SCOPED_TRACE(host_mode);
    const std::string settings = std::string(R"({"privacy":{"mode":"normal"},"typoMinCount":2,)") +
                                 R"("typoCorrection":{"mode":")" + host_mode + R"("}})";
    update(settings.c_str());
    ASSERT_EQ(engine.config().typo_correction_mode, host_mode);
    const bool replaces = std::string(host_mode) == "aggressive";
    const auto open = query(false, false);
    EXPECT_EQ(open.corrected_reading, replaces ? "こんにちは" : "");
    EXPECT_TRUE(has_corrected_candidate(open));
    EXPECT_EQ(query(false, true).corrected_reading, replaces ? "こんにちは" : "");
    for (const bool live : {false, true}) {
      SCOPED_TRACE(live);
      const auto secure = query(true, live);
      ASSERT_FALSE(secure.candidates.empty());
      EXPECT_TRUE(secure.corrected_reading.empty());
      EXPECT_FALSE(has_corrected_candidate(secure));
    }

    const std::string secure_settings =
        std::string(R"({"privacy":{"mode":"secure"},"typoMinCount":2,)") +
        R"("typoCorrection":{"mode":")" + host_mode + R"("}})";
    update(secure_settings.c_str());
    ASSERT_EQ(engine.config().typo_correction_mode, host_mode);
    for (const bool live : {false, true}) {
      SCOPED_TRACE(live);
      const auto held = query(false, live);
      ASSERT_FALSE(held.candidates.empty());
      EXPECT_TRUE(held.corrected_reading.empty());
      EXPECT_FALSE(has_corrected_candidate(held));
    }
  }

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
  std::remove(settings_path.c_str());
}

// Section 12.13 (DEV-2149): QueryCandidates hands an open request's raw_keys to the rank
// hypotheses, which keep to typoCorrection.maxReadingHypotheses and the section 12.16 key limit,
// and a secure request, whose raw_keys the decode drops, gets none.
TEST_F(DispatcherTest, RankHypothesesFollowTheRequestsRawKeysAndSettings) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_typo_rank_apply.json");
  const auto write_settings = [&](const char* text) {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  write_settings(
      R"({"privacy":{"mode":"normal"},"typoCorrection":{"mode":"rank","maxReadingHypotheses":1}})");
  azookey::host::SettingsStore settings_store(settings_path);
  ASSERT_EQ(settings_store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings_store);
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_rank_apply.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  for (const auto& [word, ruby] : {std::pair{"電気", "でんき"}, std::pair{"転義", "てんぎ"}}) {
    azookey::learning::UserWord user_word;
    user_word.word = word;
    user_word.ruby = ruby;
    ASSERT_TRUE(engine.AddUserWord(user_word));
  }

  uint64_t id = 7240;
  const auto suggestions = [&](const std::string& raw_keys, bool secure) {
    ipc::QueryCandidatesRequest request;
    request.reading = "てんき";
    request.raw_keys = raw_keys;
    request.secure = secure;
    request.learning_allowed = !secure;
    const auto response = target.Dispatch(MakeReq(++id, ipc::MessageType::QueryCandidates,
                                                  ipc::BuildQueryCandidatesRequest(request)));
    EXPECT_TRUE(response.has_value());
    auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    size_t count = 0;
    if (parsed)
      for (const auto& c : parsed->candidates)
        if (c.description.rfind("もしかして: ", 0) == 0) ++count;
    return count;
  };
  ASSERT_TRUE(target.Dispatch(MakeReq(++id, ipc::MessageType::UpdateConfig, "{}")).has_value());
  ASSERT_EQ(engine.config().typo_correction_mode, "rank");
  ASSERT_EQ(engine.config().typo_max_reading_hypotheses, 1u);
  EXPECT_EQ(suggestions("tenki", false), 1u);
  EXPECT_EQ(suggestions("tenki", true), 0u);
  EXPECT_EQ(suggestions(std::string(21, 'k'), false), 0u);

  write_settings(
      R"({"privacy":{"mode":"normal"},"typoCorrection":{"mode":"rank","maxReadingHypotheses":3}})");
  ASSERT_TRUE(target.Dispatch(MakeReq(++id, ipc::MessageType::UpdateConfig, "{}")).has_value());
  ASSERT_EQ(engine.config().typo_max_reading_hypotheses, 3u);
  EXPECT_EQ(suggestions("tenki", false), 2u);
  EXPECT_EQ(suggestions("tenki", true), 0u);

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, CodeProfileKeepsStrongTypoHypothesesInTheSuggestionFrame) {
  azookey::learning::TypoLearningStore typo(temp_directory.File("code_profile_typo.tsv"),
                                            &azookey::learning::test::Crypto());
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  ASSERT_EQ(typo.Load(now).mode, azookey::learning::TypoLearningMode::V2);
  const auto hypotheses = azookey::correction::GenerateReadingHypotheses({"てんき", ""});
  const auto hypothesis = std::find_if(hypotheses.begin(), hypotheses.end(), [](const auto& h) {
    return h.reading == "でんき" && h.typo_type.has_value();
  });
  ASSERT_NE(hypothesis, hypotheses.end());
  const auto patterns = azookey::host::AbstractCorrectionEdits(hypothesis->edits);
  ASSERT_TRUE(patterns);
  azookey::learning::TypoPatternEvent event;
  event.observed_pattern = patterns->observed;
  event.intended_pattern = patterns->intended;
  event.typo_type = azookey::correction::TypoTypeName(*hypothesis->typo_type);
  event.observed_reading = "てんき";
  event.corrected_reading = "でんき";
  event.selected_surface = "電気";
  event.now_epoch_sec = now;
  for (int i = 0; i < 8; ++i) ASSERT_TRUE(typo.RecordPatternEvent(event));

  // でんき converts to 電気, so an aggressive lead's reconversion (section 12.16) keeps it.
  auto profile_converter = std::make_unique<azookey::core::SimpleConverter>();
  profile_converter->Learn(event.selected_surface, event.corrected_reading);
  azookey::host::InferenceEngine profile_engine(std::move(profile_converter), nullptr, {});
  profile_engine.SetTypoStore(&typo);
  profile_engine.SetUserDictionary(&user_dict);
  azookey::learning::UserWord word;
  word.word = event.selected_surface;
  word.ruby = event.corrected_reading;
  ASSERT_TRUE(profile_engine.AddUserWord(word));

  const auto settings_path = temp_directory.File("code_profile_typo.json");
  azookey::host::SettingsStore profile_settings(settings_path);
  azookey::host::Dispatcher target(&profile_engine, &scheduler, &user_dict,
                                   DefaultDispatcherConfig(), &profile_settings);
  uint64_t id = 0;
  for (const std::string_view mode : {"rank", "aggressive", "suggest"}) {
    SCOPED_TRACE(mode);
    std::ofstream(settings_path, std::ios::binary | std::ios::trunc)
        << R"({"privacy":{"mode":"normal"},"typoCorrection":{"mode":")" << mode
        << R"("},"profilesByApp":{"a.exe":{"profileName":"Code"},"b.exe":{"profileName":"code"},)"
           R"("c.exe":{"profileName":"CODE"},"d.exe":{"profileName":"Coder"},)"
           R"("e.exe":{"profileName":"Default"}}})";
    const auto updated = target.Dispatch(MakeReq(++id, ipc::MessageType::UpdateConfig, "{}"));
    ASSERT_TRUE(updated);
    ASSERT_EQ(profile_engine.config().typo_correction_mode, mode);
    for (const auto& [app, code] : {std::pair{"a.exe", true},
                                    {"b.exe", true},
                                    {"c.exe", true},
                                    {"d.exe", false},
                                    {"e.exe", false}}) {
      SCOPED_TRACE(app);
      ipc::QueryCandidatesRequest request;
      request.reading = event.observed_reading;
      request.secure = false;
      request.learning_allowed = true;
      request.app = ipc::AppIdentity{app, ""};
      const auto query = [&] {
        const auto response = target.Dispatch(MakeReq(++id, ipc::MessageType::QueryCandidates,
                                                      ipc::BuildQueryCandidatesRequest(request)));
        return response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
      };
      const auto parsed = query();
      ASSERT_TRUE(parsed);
      ASSERT_FALSE(parsed->candidates.empty());
      EXPECT_TRUE(parsed->corrected_reading.empty());
      const auto& candidates = parsed->candidates;
      const auto word_at = std::find_if(candidates.begin(), candidates.end(), [&](const auto& c) {
        return c.surface == event.selected_surface && c.reading == event.corrected_reading;
      });
      if (mode == "suggest") {
        EXPECT_EQ(word_at, candidates.end());
        continue;
      }
      ASSERT_NE(word_at, candidates.end());
      EXPECT_EQ(word_at == candidates.begin(), mode == "aggressive" && !code);
      EXPECT_EQ(word_at->description, code ? "もしかして: でんき" : "");

      // DEV-2635: the profile of a learning-denied request is not read, so no app is "code".
      request.learning_allowed = false;
      const auto denied = query();
      ASSERT_TRUE(denied);
      const auto denied_at =
          std::find_if(denied->candidates.begin(), denied->candidates.end(), [&](const auto& c) {
            return c.surface == event.selected_surface && c.reading == event.corrected_reading;
          });
      ASSERT_NE(denied_at, denied->candidates.end());
      EXPECT_EQ(denied_at == denied->candidates.begin(), mode == "aggressive");
      EXPECT_EQ(denied_at->description, "");
    }
  }
}

// neural-reranker-nll-spec section B13 (DEV-2308): the ordering is on by default and a
// QueryCandidates request asks for it, so it gets past the "disabled" gate. Without Zenzai it
// stops at the next gates and keeps the typo_score order.
TEST_F(DispatcherTest, AQueryCandidatesRequestAsksForTheTypoHypothesisNllOrder) {
  const azookey::host::EngineConfig defaults;
  EXPECT_TRUE(defaults.typo_hypothesis_nll.enabled);
  EXPECT_EQ(defaults.typo_hypothesis_nll.top_n, 3u);
  EXPECT_EQ(defaults.typo_hypothesis_nll.budget_ms, 30);
  EXPECT_EQ(defaults.typo_hypothesis_nll.prompt,
            azookey::host::TypoHypothesisNllPrompt::TypedReading);

  azookey::learning::TypoLearningStore typo(temp_directory.File("hyp_nll_typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  azookey::host::InferenceEngine typo_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                             nullptr, {});
  typo_engine.SetTypoStore(&typo);
  typo_engine.SetUserDictionary(&user_dict);
  // The typed reading has no word of its own, so the correction activates (section 12.5).
  azookey::learning::UserWord word;
  word.word = "電気";
  word.ruby = "でんき";
  ASSERT_TRUE(typo_engine.AddUserWord(word));
  std::vector<std::string> reasons;
  typo_engine.SetTypoHypothesisNllObserverForBench(
      [&reasons](const azookey::host::TypoHypothesisNllObservation& observed) {
        reasons.push_back(observed.reason);
      });
  const auto settings_path = temp_directory.File("hyp_nll_typo.json");
  azookey::host::SettingsStore hyp_settings(settings_path);
  azookey::host::Dispatcher target(&typo_engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &hyp_settings);
  std::ofstream(settings_path, std::ios::binary | std::ios::trunc)
      << R"({"privacy":{"mode":"normal"},"typoCorrection":{"mode":"rank"}})";
  ASSERT_TRUE(target.Dispatch(MakeReq(1, ipc::MessageType::UpdateConfig, "{}")));
  ASSERT_EQ(typo_engine.config().typo_correction_mode, "rank");

  ipc::QueryCandidatesRequest request;
  request.reading = "てんき";
  request.secure = false;
  const auto response = target.Dispatch(
      MakeReq(2, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(request)));
  ASSERT_TRUE(response);
  ASSERT_FALSE(reasons.empty());
  for (const auto& reason : reasons) EXPECT_NE(reason, "disabled");

  // A QueryBatchConversion chunk keeps the typo_score order: it does not ask.
  reasons.clear();
  ipc::QueryBatchConversionRequest batch;
  batch.reading = "てんき";
  batch.secure = false;
  const auto batched = target.Dispatch(MakeReq(3, ipc::MessageType::QueryBatchConversion,
                                               ipc::BuildQueryBatchConversionRequest(batch)));
  ASSERT_TRUE(batched);
  ASSERT_FALSE(reasons.empty());
  for (const auto& reason : reasons) EXPECT_EQ(reason, "disabled");
}

class DispatcherTypoLearningTest : public DispatcherTest {
 protected:
  static constexpr const char* kTyped = "てんき";
  static constexpr const char* kCorrected = "でんき";
  static constexpr const char* kWord = "電気";
  static constexpr const char* kApp = "sample.exe";

  void SetUp() override {
    ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
    host_engine.SetTypoStore(&typo);
    host_engine.SetUserDictionary(&user_dict);
    azookey::learning::UserWord word;
    word.word = kWord;
    word.ruby = kCorrected;
    ASSERT_TRUE(host_engine.AddUserWord(word));
    EnableEventPrivacy(target);
    SetPolicy("rank");
  }

  void SetPolicy(const char* mode, bool learn_patterns = true, const char* privacy = "normal",
                 bool record_app_name = false) {
    {
      std::ofstream output(settings_path, std::ios::binary | std::ios::trunc);
      output << R"({"privacy":{"mode":")" << privacy << R"("},"typoCorrection":{"mode":")" << mode
             << R"(","learnPersonalPatterns":)" << (learn_patterns ? "true" : "false")
             << R"(,"recordAppName":)" << (record_app_name ? "true" : "false") << "}}";
    }
    const auto response = Send(ipc::MessageType::UpdateConfig, "{}");
    ASSERT_TRUE(response);
    const auto result = ipc::ParseUpdateConfigResponse(response->payload_json);
    ASSERT_TRUE(result && result->ok);
  }

  std::optional<ipc::Envelope> Send(ipc::MessageType type, const std::string& payload) {
    return target.Dispatch(MakeReq(++request_id, type, payload));
  }

  std::vector<ipc::CandidateField> Query(bool secure = false, bool learning_allowed = true,
                                         bool live = false) {
    ipc::QueryCandidatesRequest request;
    request.reading = kTyped;
    request.secure = secure;
    request.learning_allowed = learning_allowed;
    request.live = live;
    const auto response =
        Send(ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(request));
    EXPECT_TRUE(response);
    const auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed);
    return parsed ? parsed->candidates : std::vector<ipc::CandidateField>{};
  }

  std::optional<ipc::CandidateField> CorrectionIn(
      const std::vector<ipc::CandidateField>& candidates) {
    const auto at = std::find_if(candidates.begin(), candidates.end(), [](const auto& row) {
      return row.reading == kCorrected && row.surface == kWord;
    });
    if (at == candidates.end()) return std::nullopt;
    return *at;
  }

  bool Commit(const ipc::CandidateField& chosen, std::string id = "chosen",
              const std::vector<ipc::CandidateField>& shown = {}, bool secure = false,
              bool learning_allowed = true) {
    return CommitOn(target, chosen, std::move(id), shown, secure, learning_allowed);
  }

  bool CommitOn(azookey::host::Dispatcher& receiver, const ipc::CandidateField& chosen,
                std::string id, const std::vector<ipc::CandidateField>& shown = {},
                bool secure = false, bool learning_allowed = true) {
    ipc::CommitObservationRequest request;
    request.reading = kTyped;
    request.chosen = chosen;
    request.shown = shown;
    request.observation_id = std::move(id);
    request.app = ipc::AppIdentity{app, ""};
    request.secure = secure;
    request.learning_allowed = learning_allowed;
    return IsOk(receiver.Dispatch(MakeReq(++request_id, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(request))));
  }

  bool Correct(std::string id, std::optional<std::string> selected = {},
               std::optional<std::string> target_id = {}) {
    ipc::CommitCorrectionRequest request;
    request.kind = selected ? "reconvert" : "undo";
    request.reading = kTyped;
    request.rejected_surface = kWord;
    request.selected_surface = std::move(selected);
    request.observation_id = std::move(id);
    request.target_observation_id = std::move(target_id);
    request.app = ipc::AppIdentity{app, ""};
    request.secure = false;
    request.learning_allowed = true;
    return IsOk(
        Send(ipc::MessageType::CommitCorrection, ipc::BuildCommitCorrectionRequest(request)));
  }

  bool Forget() {
    ipc::ForgetLearningEntryRequest request;
    request.store = "learning";
    request.reading = kTyped;
    request.surface = kWord;
    const auto response =
        Send(ipc::MessageType::ForgetLearningEntry, ipc::BuildForgetLearningEntryRequest(request));
    const auto parsed =
        response ? ipc::ParseForgetLearningEntryResponse(response->payload_json) : std::nullopt;
    return parsed && parsed->ok && parsed->removed;
  }

  const azookey::learning::LearningRecord* Row(const std::string& reading) const {
    const auto* rows = store.Rows(reading, kWord);
    if (!rows) return nullptr;
    const auto it = rows->find("");
    return it == rows->end() ? nullptr : &it->second;
  }

  bool HasConverterHistory(const std::string& reading) {
    const auto candidates = converter->Convert(reading, {});
    return std::any_of(candidates.begin(), candidates.end(),
                       [](const auto& row) { return row.surface == kWord; });
  }

  bool HasPublishedLearning(const std::string& reading) {
    const auto entries =
        host_engine.ListLearningEntries(azookey::host::LearningDataStore::Learning, kWord, 0, 20);
    return std::any_of(entries.entries.begin(), entries.entries.end(), [&](const auto& row) {
      return row.reading == reading && row.surface == kWord;
    });
  }

  std::vector<azookey::learning::TypoPatternRecord> Patterns() {
    // Drain pending pattern writes under the engine's lock before reading the
    // store directly. The flush worker cannot have a dirty snapshot afterwards.
    EXPECT_TRUE(host_engine.FlushLearningStore());
    return typo.Patterns();
  }

  // app_name of the saved typo_events rows of one event_type, oldest first;
  // nullopt is NULL.
  std::vector<std::optional<std::string>> EventApps(const char* event_type) {
    std::vector<std::optional<std::string>> apps;
    EXPECT_TRUE(host_engine.FlushLearningStore());
    std::string bytes;
    EXPECT_EQ(azookey::learning::ReadProtectedText(typo.paths().v2_store,
                                                   azookey::learning::test::Crypto(), bytes),
              azookey::learning::ProtectedFileSource::Encrypted);
    sqlite3* handle = nullptr;
    const auto opened = sqlite3_open(":memory:", &handle);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(handle, sqlite3_close);
    const auto size = static_cast<sqlite3_int64>(bytes.size());
    if (opened != SQLITE_OK ||
        sqlite3_deserialize(db.get(), "main", reinterpret_cast<unsigned char*>(bytes.data()), size,
                            size, SQLITE_DESERIALIZE_READONLY) != SQLITE_OK) {
      ADD_FAILURE() << "the saved typo store did not open";
      return apps;
    }
    sqlite3_stmt* raw = nullptr;
    const auto prepared = sqlite3_prepare_v2(
        db.get(), "SELECT app_name FROM typo_events WHERE event_type = ?1 ORDER BY id", -1, &raw,
        nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw,
                                                                               sqlite3_finalize);
    if (prepared != SQLITE_OK ||
        sqlite3_bind_text(statement.get(), 1, event_type, -1, SQLITE_STATIC) != SQLITE_OK) {
      ADD_FAILURE() << "the typo_events query did not prepare";
      return apps;
    }
    while (sqlite3_step(statement.get()) == SQLITE_ROW) {
      if (sqlite3_column_type(statement.get(), 0) == SQLITE_NULL) {
        apps.emplace_back(std::nullopt);
      } else {
        apps.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 0)));
      }
    }
    return apps;
  }

  // Records `accepts` accepts of てんき's pattern to でんき under the reading pair given (the pair
  // an aggressive lead reads, section 12.11) and switches to aggressive. でんき converts to
  // `reconverted`, the surface the lead's reconversion (section 12.16) writes.
  void SeedAggressiveLead(int accepts = 8, const char* observed_reading = kTyped,
                          const char* corrected_reading = kCorrected,
                          const char* reconverted = kWord) {
    // Use the same kana hypothesis as a batch query without raw keys.
    host_engine.SetTypoStore(nullptr);
    const auto hypotheses = azookey::correction::GenerateReadingHypotheses({kTyped, ""});
    const auto hypothesis = std::find_if(hypotheses.begin(), hypotheses.end(), [](const auto& h) {
      return h.reading == kCorrected && h.typo_type;
    });
    ASSERT_NE(hypothesis, hypotheses.end());
    const auto pattern = azookey::host::AbstractCorrectionEdits(hypothesis->edits);
    ASSERT_TRUE(pattern);
    azookey::learning::TypoPatternEvent event;
    event.observed_pattern = pattern->observed;
    event.intended_pattern = pattern->intended;
    event.typo_type = azookey::correction::TypoTypeName(*hypothesis->typo_type);
    event.observed_reading = observed_reading;
    event.corrected_reading = corrected_reading;
    event.selected_surface = kWord;
    event.now_epoch_sec =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count());
    for (int i = 0; i < accepts; ++i) ASSERT_TRUE(typo.RecordPatternEvent(event));
    // By default でんき converts to 電気, so the lead's reconversion keeps it.
    converter->Learn(reconverted, kCorrected);
    host_engine.SetTypoStore(&typo);
    SetPolicy("aggressive");
  }

  static bool IsOk(const std::optional<ipc::Envelope>& response) {
    const auto parsed =
        response ? ipc::ParseCommitObservationResponse(response->payload_json) : std::nullopt;
    return parsed && parsed->ok;
  }

  std::unique_ptr<azookey::core::SimpleConverter> MakeConverter() {
    auto result = std::make_unique<azookey::core::SimpleConverter>();
    converter = result.get();
    return result;
  }

  static azookey::host::EngineConfig EngineSettings() {
    azookey::host::EngineConfig config;
    config.learning_min_weight = 0.0;
    config.learning_flush_interval_sec = 0;
    return config;
  }

  azookey::logging::RuntimeLoggerOptions LogOptions() const {
    azookey::logging::RuntimeLoggerOptions options;
    options.enabled = true;
    options.component = "host";
    options.logs_directory = log_dir;
    return options;
  }

  const std::filesystem::path log_dir = temp_directory.path() / "typo-logs";
  azookey::logging::RuntimeLogger logger{LogOptions()};
  azookey::learning::TypoLearningStore typo{temp_directory.File("outcomes.tsv"),
                                            &azookey::learning::test::Crypto()};
  azookey::core::SimpleConverter* converter{};
  azookey::host::InferenceEngine host_engine{MakeConverter(), &store, EngineSettings(), &logger};
  const std::string settings_path = temp_directory.File("typo-outcomes.json");
  azookey::host::SettingsStore settings{settings_path};
  azookey::host::Dispatcher target{&host_engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings};
  uint64_t request_id = 0;
  // The process name CommitOn and Correct send.
  std::string app = kApp;
};

TEST_F(DispatcherTypoLearningTest, AConfirmedCorrectionWordRecordsOneAccept) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  ASSERT_TRUE(Commit(*chosen));  // The same observation_id is a resend.
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 1u);
  EXPECT_EQ(patterns.front().reject_count, 0u);

  std::string bytes;
  ASSERT_EQ(azookey::learning::ReadProtectedText(typo.paths().v2_store,
                                                 azookey::learning::test::Crypto(), bytes),
            azookey::learning::ProtectedFileSource::Encrypted);
  sqlite3* handle = nullptr;
  const auto opened = sqlite3_open(":memory:", &handle);
  const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(handle, sqlite3_close);
  ASSERT_EQ(opened, SQLITE_OK);
  const auto size = static_cast<sqlite3_int64>(bytes.size());
  ASSERT_EQ(sqlite3_deserialize(db.get(), "main", reinterpret_cast<unsigned char*>(bytes.data()),
                                size, size, SQLITE_DESERIALIZE_READONLY),
            SQLITE_OK);
  sqlite3_stmt* raw = nullptr;
  const auto prepared = sqlite3_prepare_v2(
      db.get(), "SELECT app_name FROM typo_events WHERE event_type = 'typo_accept'", -1, &raw,
      nullptr);
  const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
  ASSERT_EQ(prepared, SQLITE_OK);
  ASSERT_EQ(sqlite3_step(statement.get()), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_type(statement.get(), 0), SQLITE_NULL);
  EXPECT_EQ(sqlite3_step(statement.get()), SQLITE_DONE);
}

// DEV-2399, section 12.12: with typoCorrection.recordAppName the accept keeps
// the app of the commit and the R2 reject the app of the undo, normalized.
TEST_F(DispatcherTypoLearningTest, RecordAppNameKeepsTheNormalizedAppOfEachEvent) {
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "normal", true));
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  app = "C:\\Apps\\Sample.EXE";
  ASSERT_TRUE(Commit(*chosen));
  app = "Editor.exe";
  ASSERT_TRUE(Correct("undo", {}, "chosen"));
  using Apps = std::vector<std::optional<std::string>>;
  EXPECT_EQ(EventApps("typo_accept"), (Apps{"sample.exe"}));
  EXPECT_EQ(EventApps("typo_reject"), (Apps{"editor.exe"}));
}

// DEV-2425, section 12.9: with typoCorrection.recordAppName the app of a QueryCandidates request
// orders the frame by where each correction was accepted. Off, it does not, though the names stay
// in the store.
TEST_F(DispatcherTypoLearningTest, TheAppOfAQueryOrdersTheCorrectionsAcceptedInIt) {
  azookey::learning::UserWord other;
  other.word = "転義";
  other.ruby = "てんぎ";
  ASSERT_TRUE(host_engine.AddUserWord(other));
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "normal", true));
  const auto corrections = [&](const std::string& process, bool secure = false,
                               bool learning_allowed = true) {
    ipc::QueryCandidatesRequest request;
    request.reading = kTyped;
    request.secure = secure;
    request.learning_allowed = learning_allowed;
    if (!process.empty()) request.app = ipc::AppIdentity{process, ""};
    const auto response =
        Send(ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(request));
    const auto parsed =
        response ? ipc::ParseQueryCandidatesResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed);
    std::vector<ipc::CandidateField> words;
    for (const auto& c : parsed ? parsed->candidates : std::vector<ipc::CandidateField>{})
      if ((c.surface == kWord && c.reading == kCorrected) ||
          (c.surface == other.word && c.reading == other.ruby))
        words.push_back(c);
    return words;
  };
  const auto surfaces = [&](const std::string& process, bool secure = false,
                            bool learning_allowed = true) {
    std::vector<std::string> out;
    for (const auto& c : corrections(process, secure, learning_allowed)) out.push_back(c.surface);
    return out;
  };
  const auto offered = corrections("");
  ASSERT_EQ(offered.size(), 2u);
  for (int i = 0; i < 3; ++i)
    for (const auto& word : offered) {
      app = word.surface == kWord ? "Denki.exe" : "Tengi.exe";
      ASSERT_TRUE(Commit(word, word.surface + std::to_string(i)));
    }
  using Surfaces = std::vector<std::string>;
  const auto plain = surfaces("");
  ASSERT_EQ(plain.size(), 2u);
  EXPECT_EQ(surfaces("C:\\Apps\\denki.exe"), (Surfaces{kWord, other.word}));
  EXPECT_EQ(surfaces("tengi.exe"), (Surfaces{other.word, kWord}));
  EXPECT_EQ(surfaces("third.exe"), plain);
  EXPECT_TRUE(surfaces("denki.exe", true).empty());
  // DEV-2635: a learning-denied request orders the frame as one without an app.
  EXPECT_EQ(surfaces("denki.exe", false, false), plain);
  EXPECT_EQ(surfaces("tengi.exe", false, false), plain);

  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank"));
  EXPECT_EQ(surfaces("denki.exe"), plain);
  EXPECT_EQ(surfaces("tengi.exe"), plain);
}

// DEV-2635, user-learning-enhancement-spec section 4.4: the TIP names the app in every commit and
// correction. The learning rows never keep it, and the typo store only while recordAppName is on.
TEST_F(DispatcherTypoLearningTest, TheAppOfACommitStaysOutOfTheLearningRowsAndNeedsRecordAppName) {
  const auto learning_names_no_app = [&] {
    const auto text = store.SerializeText();
    EXPECT_EQ(text.find("sample"), std::string::npos);
    size_t rows_seen = 0;
    for (const char* reading : {kTyped, kCorrected}) {
      for (const char* surface : {kWord, "天気", "転機"}) {
        const auto* rows = store.Rows(reading, surface);
        if (!rows) continue;
        for (const auto& row : *rows) {
          EXPECT_EQ(row.first, "") << reading << " " << surface;
          ++rows_seen;
        }
      }
    }
    return rows_seen;
  };
  const auto typo_bytes = [&] {
    EXPECT_TRUE(host_engine.FlushLearningStore());
    std::string bytes;
    EXPECT_EQ(azookey::learning::ReadProtectedText(typo.paths().v2_store,
                                                   azookey::learning::test::Crypto(), bytes),
              azookey::learning::ProtectedFileSource::Encrypted);
    return bytes;
  };
  // A commit of a correction, its undo, an ordinary commit, a reconversion and a batch commit.
  const auto commit_all = [&](const std::string& prefix) {
    const auto chosen = CorrectionIn(Query());
    ASSERT_TRUE(chosen);
    ASSERT_TRUE(Commit(*chosen, prefix + "accept"));
    ASSERT_TRUE(Correct(prefix + "undo", {}, prefix + "accept"));
    ipc::CandidateField plain;
    plain.reading = kTyped;
    plain.surface = "天気";
    plain.source = "dictionary";
    ASSERT_TRUE(Commit(plain, prefix + "plain"));
    ASSERT_TRUE(Correct(prefix + "reconvert", "転機"));
    ipc::CommitSegmentsObservationRequest segments;
    segments.observation_id = prefix + "segments";
    segments.app = ipc::AppIdentity{app, ""};
    segments.secure = false;
    segments.learning_allowed = true;
    segments.segments.push_back({kTyped, plain, {plain}, false});
    ASSERT_TRUE(IsOk(Send(ipc::MessageType::CommitSegmentsObservation,
                          ipc::BuildCommitSegmentsObservationRequest(segments))));
  };
  using Apps = std::vector<std::optional<std::string>>;

  ASSERT_NO_FATAL_FAILURE(commit_all("off-"));
  EXPECT_GE(learning_names_no_app(), 3u);
  EXPECT_EQ(EventApps("typo_accept"), (Apps{std::nullopt}));
  EXPECT_EQ(EventApps("typo_reject"), (Apps{std::nullopt}));
  EXPECT_EQ(typo_bytes().find("sample"), std::string::npos);

  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "normal", true));
  ASSERT_NO_FATAL_FAILURE(commit_all("on-"));
  EXPECT_GE(learning_names_no_app(), 3u);
  EXPECT_EQ(EventApps("typo_accept"), (Apps{std::nullopt, kApp}));
  EXPECT_EQ(EventApps("typo_reject"), (Apps{std::nullopt, kApp}));

  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank"));
  ASSERT_NO_FATAL_FAILURE(commit_all("off-again-"));
  EXPECT_GE(learning_names_no_app(), 3u);
  EXPECT_EQ(EventApps("typo_accept"), (Apps{std::nullopt, kApp, std::nullopt}));
  EXPECT_EQ(EventApps("typo_reject"), (Apps{std::nullopt, kApp, std::nullopt}));
}

// DEV-2399, section 12.12: turning recordAppName off keeps the apps already
// recorded, and later events get NULL.
TEST_F(DispatcherTypoLearningTest, TurningRecordAppNameOffKeepsEarlierAppsAndRecordsNull) {
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "normal", true));
  auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen, "on"));
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank"));
  chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen, "off"));
  using Apps = std::vector<std::optional<std::string>>;
  EXPECT_EQ(EventApps("typo_accept"), (Apps{"sample.exe", std::nullopt}));
}

// DEV-2399, section 12.12: a name the typo store refuses (over 260 bytes, or
// with a control character) and a missing app leave app_name NULL, and the
// accept is still recorded. A name of 260 bytes is kept.
TEST_F(DispatcherTypoLearningTest, AnAppNameTheStoreWouldRefuseIsRecordedAsNull) {
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "normal", true));
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  const auto longest = std::string(256, 'a') + ".exe";
  int commits = 0;
  for (const auto& name :
       {longest, std::string(257, 'a') + ".exe", std::string("bad\x01.exe"), std::string()}) {
    SCOPED_TRACE(name.size());
    app = name;
    ASSERT_TRUE(Commit(*chosen, "commit-" + std::to_string(++commits)));
  }
  using Apps = std::vector<std::optional<std::string>>;
  EXPECT_EQ(EventApps("typo_accept"), (Apps{longest, std::nullopt, std::nullopt, std::nullopt}));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 4u);
}

// DEV-2399: recordAppName adds no recording of its own. A secure or
// learning-denied commit still records nothing (section 12.9.1).
TEST_F(DispatcherTypoLearningTest, RecordAppNameRecordsNothingForASecureOrDeniedCommit) {
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "normal", true));
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  EXPECT_FALSE(Commit(*chosen, "secure", {}, true));
  EXPECT_FALSE(Commit(*chosen, "denied", {}, false, false));
  EXPECT_TRUE(Patterns().empty());
}

// DEV-2399, section 12.12: R1 keeps the app of the commit that passed over the
// aggressive top correction.
TEST_F(DispatcherTypoLearningTest, RecordAppNameKeepsTheAppOfAPassedOverCorrection) {
  ASSERT_NO_FATAL_FAILURE(SeedAggressiveLead());
  ASSERT_NO_FATAL_FAILURE(SetPolicy("aggressive", true, "normal", true));
  const auto shown = Query();
  ASSERT_FALSE(shown.empty());
  ASSERT_EQ(shown.front().surface, kWord);
  app = "Other.EXE";
  ASSERT_TRUE(Commit({kTyped, kTyped, 1.0, "heuristic"}, "ordinary", shown));
  using Apps = std::vector<std::optional<std::string>>;
  EXPECT_EQ(EventApps("typo_reject"), (Apps{"other.exe"}));
}

// DEV-2399, section 12.12: a segments commit keeps its app on the accept.
TEST_F(DispatcherTypoLearningTest, RecordAppNameKeepsTheAppOfASegmentsCommit) {
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "normal", true));
  ipc::QueryBatchConversionRequest query;
  query.reading = kTyped;
  query.secure = false;
  const auto response =
      Send(ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(query));
  ASSERT_TRUE(response);
  const auto batch = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(batch);
  ASSERT_EQ(batch->segments.size(), 1u);
  const auto chosen = CorrectionIn(batch->segments.front().candidates);
  ASSERT_TRUE(chosen);
  ipc::CommitSegmentsObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.observation_id = "segments";
  commit.app = ipc::AppIdentity{"Segments.EXE", ""};
  commit.segments.push_back({"わたし", {"私", "わたし", 1.0, "model"}, {}, false});
  commit.segments.push_back({kTyped, *chosen, {}, false});
  ASSERT_TRUE(IsOk(Send(ipc::MessageType::CommitSegmentsObservation,
                        ipc::BuildCommitSegmentsObservationRequest(commit))));
  using Apps = std::vector<std::optional<std::string>>;
  EXPECT_EQ(EventApps("typo_accept"), (Apps{"segments.exe"}));
}

// learning-data-management-spec section 11.1 (DEV-2888): the new word of a corrected segment is
// saved without the locks of the Host too. The word has to leave the dictionary after the query
// that offered it, since a known word is not mined.
TEST_F(DispatcherTypoLearningTest, ACorrectedSegmentSavesItsNewWordWithoutTheLocks) {
  azookey::learning::test::HeldSaveCrypto crypto;
  azookey::learning::AutoWordStore auto_words(temp_directory.File("segment_words.tsv"), &crypto);
  host_engine.SetAutoWordStore(&auto_words);
  // The engine outlives the store of this test, also when an assertion leaves.
  const auto detach = [](azookey::host::InferenceEngine* used) { used->SetAutoWordStore(nullptr); };
  const std::unique_ptr<azookey::host::InferenceEngine, decltype(detach)> attached(&host_engine,
                                                                                   detach);
  ipc::QueryBatchConversionRequest query;
  query.reading = kTyped;
  query.secure = false;
  const auto response =
      Send(ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(query));
  ASSERT_TRUE(response);
  const auto batch = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(batch);
  ASSERT_EQ(batch->segments.size(), 1u);
  const auto chosen = CorrectionIn(batch->segments.front().candidates);
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(host_engine.RemoveUserWord(kWord, kCorrected));
  (void)host_engine.QueryCandidates("き", "",
                                    1'700'000'000);  // Brings the dictionary index up to date.

  ipc::CommitSegmentsObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.observation_id = "segments";
  commit.segments.push_back({kTyped, *chosen, {}, false});
  crypto.HoldNext();
  std::future<bool> saving;
  std::future<bool> other;
  {
    const azookey::learning::test::ReleaseOnExit release{crypto};
    saving = std::async(std::launch::async, [&] {
      return IsOk(Send(ipc::MessageType::CommitSegmentsObservation,
                       ipc::BuildCommitSegmentsObservationRequest(commit)));
    });
    ASSERT_TRUE(crypto.WaitUntilHeld());
    other = std::async(std::launch::async,
                       [&] { return host_engine.CommitObservation("き", "木", 1'700'000'000); });
    EXPECT_EQ(other.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(saving.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  }
  EXPECT_TRUE(saving.get());
  EXPECT_TRUE(other.get());
  EXPECT_FALSE(auto_words.dirty());
  EXPECT_EQ(auto_words.Size(), 1u);
}

TEST_F(DispatcherTypoLearningTest, ACorrectionWordShownButNotChosenRecordsNothing) {
  const auto shown = Query();
  ASSERT_TRUE(CorrectionIn(shown));
  ASSERT_TRUE(Commit({kTyped, kTyped, 1.0, "heuristic"}, "ordinary", shown));
  EXPECT_TRUE(Patterns().empty());
  ASSERT_TRUE(Commit(*CorrectionIn(shown)));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 1u);
  EXPECT_EQ(patterns.front().reject_count, 0u);
}

TEST_F(DispatcherTypoLearningTest, PassingOverAnAggressiveTopCorrectionRecordsAReject) {
  ASSERT_NO_FATAL_FAILURE(SeedAggressiveLead());
  const auto shown = Query();
  ASSERT_FALSE(shown.empty());
  ASSERT_EQ(shown.front().surface, kWord);
  ASSERT_TRUE(Commit({kTyped, kTyped, 1.0, "heuristic"}, "ordinary", shown));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().reject_count, 1u);
  EXPECT_FALSE(Row(kCorrected));
}

TEST_F(DispatcherTypoLearningTest, AnAcceptedCorrectionIsLearnedUnderTheCorrectedReading) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  const auto* row = Row(kCorrected);
  ASSERT_NE(row, nullptr);
  EXPECT_EQ(row->last_event, azookey::learning::LearningEventType::TypoAccept);
  EXPECT_EQ(row->weight, 0.25);
  EXPECT_EQ(row->accept_count, 1u);
  EXPECT_FALSE(Row(kTyped));
  EXPECT_TRUE(HasConverterHistory(kCorrected));
  EXPECT_FALSE(HasConverterHistory(kTyped));
}

TEST_F(DispatcherTypoLearningTest, UndoingAnAcceptedCorrectionRecordsOneReject) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  ASSERT_TRUE(Correct("undo", {}, "chosen"));
  ASSERT_TRUE(Correct("undo", {}, "chosen"));  // Same correction, replayed.
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().reject_count, 1u);
  const auto* row = Row(kCorrected);
  ASSERT_NE(row, nullptr);
  EXPECT_EQ(row->last_event, azookey::learning::LearningEventType::CorrectionReject);
  EXPECT_EQ(row->reject_count, 1u);
  EXPECT_EQ(row->weight, 0.0);
  EXPECT_FALSE(Row(kTyped));
  ASSERT_TRUE(Correct("another-undo", {}, "chosen"));
  ASSERT_NE(Row(kCorrected), nullptr);
  EXPECT_EQ(Row(kCorrected)->reject_count, 1u);
  const auto after = Patterns();
  ASSERT_EQ(after.size(), 1u);
  EXPECT_EQ(after.front().reject_count, 1u);
}

TEST_F(DispatcherTypoLearningTest, ReselectingAfterUndoRecordsOnlyOneReject) {
  ASSERT_NO_FATAL_FAILURE(SeedAggressiveLead());
  auto shown = Query();
  const auto chosen = CorrectionIn(shown);
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen, "initial", shown));
  shown = Query();
  ASSERT_FALSE(shown.empty());
  ASSERT_EQ(shown.front().surface, kWord);
  ASSERT_TRUE(Commit({kTyped, kTyped, 1.0, "heuristic"}, "reselection", shown));
  ASSERT_TRUE(Correct("undo", {}, "initial"));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 9u);
  EXPECT_EQ(patterns.front().reject_count, 1u);
  ASSERT_NE(Row(kCorrected), nullptr);
  EXPECT_EQ(Row(kCorrected)->reject_count, 1u);
  EXPECT_FALSE(Row(kTyped));
}

// Section 12.11 (DEV-2406): a commit records the reading pair that the aggressive lead reads,
// and the next query reads it. The pattern's accepts under another pair do not let 電気 lead;
// accepting 電気 for てんき does; passing over the lead more often than it was accepted takes the
// lead away again. 16 accepts keep the pattern confident through the two rejects.
TEST_F(DispatcherTypoLearningTest, ACommitRecordsTheReadingPairTheAggressiveLeadReads) {
  ASSERT_NO_FATAL_FAILURE(SeedAggressiveLead(16, "とうき", "どうき"));
  auto shown = Query();
  ASSERT_FALSE(shown.empty());
  EXPECT_NE(shown.front().surface, kWord);
  const auto chosen = CorrectionIn(shown);
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen, "accepted", shown));

  shown = Query();
  ASSERT_FALSE(shown.empty());
  EXPECT_EQ(shown.front().surface, kWord);
  ASSERT_TRUE(Commit({kTyped, kTyped, 1.0, "heuristic"}, "passed-over-1", shown));
  // One accept and one reject: the lead stays.
  shown = Query();
  ASSERT_FALSE(shown.empty());
  EXPECT_EQ(shown.front().surface, kWord);
  ASSERT_TRUE(Commit({kTyped, kTyped, 1.0, "heuristic"}, "passed-over-2", shown));

  shown = Query();
  ASSERT_FALSE(shown.empty());
  EXPECT_NE(shown.front().surface, kWord);
  EXPECT_TRUE(CorrectionIn(shown));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 17u);
  EXPECT_EQ(patterns.front().reject_count, 2u);
}

// Sections 12.9.1 and 12.16 (DEV-2406): the lead's reconversion writes 電機, another surface of
// でんき, so 電機 leads and 電気 follows the conversion's first candidate. Passing over both
// records R1's reject against the reconverted lead.
TEST_F(DispatcherTypoLearningTest, PassingOverAReconvertedLeadRecordsAReject) {
  ASSERT_NO_FATAL_FAILURE(SeedAggressiveLead(8, kTyped, kCorrected, "電機"));
  const auto shown = Query();
  ASSERT_GE(shown.size(), 3u);
  ASSERT_EQ(shown[0].surface, "電機");
  EXPECT_EQ(shown[0].reading, kCorrected);
  EXPECT_EQ(shown[2].surface, kWord);
  ASSERT_TRUE(Commit({kTyped, kTyped, 1.0, "heuristic"}, "ordinary", shown));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 8u);
  EXPECT_EQ(patterns.front().reject_count, 1u);
}

// Section 12.16 (DEV-2406): committing the reconverted lead accepts the pattern.
TEST_F(DispatcherTypoLearningTest, CommittingAReconvertedLeadRecordsAnAccept) {
  ASSERT_NO_FATAL_FAILURE(SeedAggressiveLead(8, kTyped, kCorrected, "電機"));
  const auto shown = Query();
  ASSERT_FALSE(shown.empty());
  ASSERT_EQ(shown.front().surface, "電機");
  ASSERT_TRUE(Commit(shown.front(), "reconverted", shown));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 9u);
  EXPECT_EQ(patterns.front().reject_count, 0u);
}

// Sections 12.9.1 and 12.16 (DEV-2406): committing 電気 under the reconverted lead 電機 takes the
// correction to でんき that the lead made, so it records the accept and no R1 reject.
TEST_F(DispatcherTypoLearningTest,
       CommittingTheDictionaryWordUnderAReconvertedLeadRecordsNoReject) {
  ASSERT_NO_FATAL_FAILURE(SeedAggressiveLead(8, kTyped, kCorrected, "電機"));
  const auto shown = Query();
  ASSERT_FALSE(shown.empty());
  ASSERT_EQ(shown.front().surface, "電機");
  const auto chosen = CorrectionIn(shown);
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen, "dictionary-word", shown));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 9u);
  EXPECT_EQ(patterns.front().reject_count, 0u);
}

TEST_F(DispatcherTypoLearningTest, ReconvertWithoutTargetIdDoesNotMatchTheRecord) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  ASSERT_TRUE(Correct("unmatched", "天気"));
  ASSERT_NE(Row(kTyped), nullptr);
  EXPECT_EQ(Row(kTyped)->reject_count, 1u);
  ASSERT_NE(Row(kCorrected), nullptr);
  EXPECT_EQ(Row(kCorrected)->reject_count, 0u);
  ASSERT_TRUE(Correct("matched", "天気", "chosen"));
  EXPECT_EQ(Row(kCorrected)->reject_count, 1u);
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().reject_count, 1u);
}

TEST_F(DispatcherTypoLearningTest, ForgettingTheTypedPairForgetsTheCorrectedReadingRow) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  ASSERT_TRUE(Forget());
  EXPECT_FALSE(Row(kTyped));
  EXPECT_FALSE(HasPublishedLearning(kCorrected));
  EXPECT_FALSE(HasConverterHistory(kCorrected));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 1u);
}

TEST_F(DispatcherTypoLearningTest, ForgettingAfterAnImmediateBackspaceUsesTheCorrectedReading) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  ASSERT_TRUE(Correct("undo"));
  ASSERT_TRUE(HasConverterHistory(kCorrected));
  ASSERT_TRUE(Forget());
  EXPECT_FALSE(HasPublishedLearning(kCorrected));
  EXPECT_FALSE(Row(kTyped));
  EXPECT_FALSE(HasConverterHistory(kCorrected));
}

TEST_F(DispatcherTypoLearningTest, ASegmentsCommitMatchesTheCorrectionCachePerSegment) {
  ipc::QueryBatchConversionRequest query;
  query.reading = kTyped;
  query.secure = false;
  const auto response =
      Send(ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(query));
  ASSERT_TRUE(response);
  const auto batch = ipc::ParseQueryBatchConversionResponse(response->payload_json);
  ASSERT_TRUE(batch);
  ASSERT_EQ(batch->segments.size(), 1u);
  const auto chosen = CorrectionIn(batch->segments.front().candidates);
  ASSERT_TRUE(chosen);
  ipc::CommitSegmentsObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.observation_id = "segments";
  commit.app = ipc::AppIdentity{kApp, ""};
  commit.segments.push_back({"わたし", {"私", "わたし", 1.0, "model"}, {}, false});
  commit.segments.push_back({kTyped, *chosen, {}, false});
  ASSERT_TRUE(IsOk(Send(ipc::MessageType::CommitSegmentsObservation,
                        ipc::BuildCommitSegmentsObservationRequest(commit))));
  ASSERT_TRUE(store.Rows("わたし", "私"));
  ASSERT_NE(Row(kCorrected), nullptr);
  EXPECT_EQ(Row(kCorrected)->last_event, azookey::learning::LearningEventType::TypoAccept);
  EXPECT_FALSE(Row(kTyped));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 1u);
}

TEST_F(DispatcherTypoLearningTest, NoPatternEventIsRecordedWithoutLearnPersonalPatterns) {
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", false));
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  EXPECT_TRUE(Patterns().empty());
  ASSERT_NE(Row(kCorrected), nullptr);
  EXPECT_EQ(Row(kCorrected)->last_event, azookey::learning::LearningEventType::TypoAccept);
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank"));
  ASSERT_TRUE(Commit(*chosen, "learned"));
  ASSERT_EQ(Patterns().size(), 1u);
}

TEST_F(DispatcherTypoLearningTest, CommitObservationRecordsNoTypoEventForASecureRequest) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  EXPECT_FALSE(Commit(*chosen, "secure", {}, true));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_FALSE(Row(kCorrected));
  ASSERT_TRUE(Commit(*chosen, "learned"));
  EXPECT_FALSE(CorrectionIn(Query(true)));
  ASSERT_TRUE(Commit(*chosen, "after-clear"));
  EXPECT_TRUE(Row(kTyped));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 1u);
}

TEST_F(DispatcherTypoLearningTest, CommitObservationRecordsNoTypoEventWhenLearningIsDenied) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  EXPECT_FALSE(Commit(*chosen, "denied", {}, false, false));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_FALSE(Row(kCorrected));
  ASSERT_TRUE(Commit(*chosen, "learned"));
  ASSERT_TRUE(CorrectionIn(Query(false, false)));
  ASSERT_TRUE(Commit(*chosen, "after-clear"));
  EXPECT_TRUE(Row(kTyped));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 1u);
}

TEST_F(DispatcherTypoLearningTest, TheCorrectionCacheIsDroppedWhenPrivacyTurnsSecure) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank", true, "secure"));
  EXPECT_FALSE(Commit(*chosen, "secure"));
  ASSERT_NO_FATAL_FAILURE(SetPolicy("rank"));
  ASSERT_TRUE(Commit(*chosen));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_FALSE(Row(kCorrected));
  EXPECT_TRUE(Row(kTyped));
}

TEST_F(DispatcherTypoLearningTest, BatchAndFollowUpFinishWithoutAKanaStore) {
  class RetrySignallingCrypto final : public azookey::learning::ByteCrypto {
   public:
    bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
      std::lock_guard lock(mutex_);
      if (fail_next_) {
        fail_next_ = false;
        failed_ = true;
        return false;
      }
      if (!crypto_.Encrypt(plain, cipher)) return false;
      if (failed_) {
        retried_ = true;
        changed_.notify_one();
      }
      return true;
    }

    bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
      return crypto_.Decrypt(cipher, plain);
    }

    void FailNextSave() {
      std::lock_guard lock(mutex_);
      fail_next_ = true;
    }

    bool WaitForRetry() const {
      std::unique_lock lock(mutex_);
      return changed_.wait_for(lock, std::chrono::seconds(8), [&] { return retried_; });
    }

   private:
    azookey::learning::test::TestByteCrypto crypto_;
    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    mutable bool fail_next_{};
    mutable bool failed_{};
    mutable bool retried_{};
  };

  const auto started = std::chrono::steady_clock::now();
  {
    RetrySignallingCrypto crypto;
    azookey::learning::TypoLearningStore local_typo(temp_directory.File("without-kana.tsv"),
                                                    &crypto);
    ASSERT_EQ(local_typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
    auto config = EngineSettings();
    config.typo_correction_mode = "rank";
    config.learning_flush_interval_sec = 1;
    azookey::host::InferenceEngine local_engine(std::make_unique<azookey::core::SimpleConverter>(),
                                                nullptr, config);
    local_engine.SetTypoStore(&local_typo);
    local_engine.SetUserDictionary(&user_dict);
    azookey::host::RequestScheduler local_scheduler;
    azookey::host::Dispatcher connection(&local_engine, &local_scheduler, &user_dict,
                                         DefaultDispatcherConfig());

    // Leave a retry pending before the batch starts the worker. The retry
    // shows that the worker entered its loop and got past persona scheduling.
    crypto.FailNextSave();
    ASSERT_TRUE(local_engine.ObserveTypo("こんちには", "こんにちは", 1));
    ipc::QueryBatchConversionRequest batch;
    batch.reading = kTyped;
    batch.secure = false;
    const auto response =
        connection.Dispatch(MakeReq(++request_id, ipc::MessageType::QueryBatchConversion,
                                    ipc::BuildQueryBatchConversionRequest(batch)));
    ASSERT_TRUE(response);
    const auto parsed = ipc::ParseQueryBatchConversionResponse(response->payload_json);
    ASSERT_TRUE(parsed && !parsed->canceled && !parsed->segments.empty());
    ASSERT_TRUE(CorrectionIn(parsed->segments.front().candidates));

    ASSERT_TRUE(crypto.WaitForRetry());
    ASSERT_TRUE(connection.Dispatch(MakeReq(++request_id, ipc::MessageType::Health, "{}")));
  }
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(12));
}

TEST_F(DispatcherTypoLearningTest, EnteringSafeModeClearsTheCorrectionCache) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  host_engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
  ASSERT_TRUE(host_engine.ApplyHealthEvent(azookey::host::HealthEvent::SafeModeCleared));

  ASSERT_TRUE(Commit(*chosen));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_TRUE(Row(kTyped));
  EXPECT_FALSE(Row(kCorrected));
}

TEST_F(DispatcherTypoLearningTest, ChangingClientIdClearsTheCorrectionCache) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ipc::HandshakeRequest handshake;
  handshake.tip_version = "test";
  handshake.client_id = "replacement-client";
  handshake.capabilities = {"secure_flag"};
  const auto reply = Send(ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(handshake));
  ASSERT_TRUE(reply);
  const auto parsed = ipc::ParseHandshakeResponse(reply->payload_json);
  ASSERT_TRUE(parsed && parsed->accepted);

  ASSERT_TRUE(Commit(*chosen));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_TRUE(Row(kTyped));
  EXPECT_FALSE(Row(kCorrected));
}

TEST_F(DispatcherTypoLearningTest, ReplacingTheTypoStoreClearsTheCorrectionCache) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  host_engine.SetTypoStore(nullptr);
  host_engine.SetTypoStore(&typo);

  ASSERT_TRUE(Commit(*chosen));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_TRUE(Row(kTyped));
  EXPECT_FALSE(Row(kCorrected));
}

TEST_F(DispatcherTypoLearningTest, ResettingLearningClearsTheCorrectionCache) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  const auto reply = Send(ipc::MessageType::ResetLearningStore, R"({"store":"learning"})");
  ASSERT_TRUE(reply);
  const auto parsed = ipc::ParseResetLearningStoreResponse(reply->payload_json);
  ASSERT_TRUE(parsed && parsed->ok);

  ASSERT_TRUE(Commit(*chosen));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_TRUE(Row(kTyped));
  EXPECT_FALSE(Row(kCorrected));
}

TEST_F(DispatcherTypoLearningTest, SecureBatchClearsTheCorrectionCache) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ipc::QueryBatchConversionRequest request;
  request.reading = kTyped;
  request.secure = true;
  const auto reply =
      Send(ipc::MessageType::QueryBatchConversion, ipc::BuildQueryBatchConversionRequest(request));
  ASSERT_TRUE(reply);
  const auto parsed = ipc::ParseQueryBatchConversionResponse(reply->payload_json);
  ASSERT_TRUE(parsed && !parsed->canceled && !parsed->segments.empty());

  ASSERT_TRUE(Commit(*chosen));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_TRUE(Row(kTyped));
  EXPECT_FALSE(Row(kCorrected));
}

TEST_F(DispatcherTypoLearningTest,
       CorrectionCachesAreIsolatedAcrossConnectionsWithTheSameClientId) {
  azookey::host::Dispatcher other(&host_engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                  &settings);
  EnableEventPrivacy(other);
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);

  ASSERT_TRUE(CommitOn(other, *chosen, "other-connection"));
  EXPECT_TRUE(Patterns().empty());
  EXPECT_TRUE(Row(kTyped));
  EXPECT_FALSE(Row(kCorrected));

  ASSERT_TRUE(Commit(*chosen));
  const auto patterns = Patterns();
  ASSERT_EQ(patterns.size(), 1u);
  EXPECT_EQ(patterns.front().accept_count, 1u);
  EXPECT_TRUE(Row(kCorrected));
}

TEST_F(DispatcherTypoLearningTest, TypoEventLogsContainOnlyKindAndCount) {
  const auto chosen = CorrectionIn(Query());
  ASSERT_TRUE(chosen);
  ASSERT_TRUE(Commit(*chosen));
  ASSERT_TRUE(Correct("undo"));
  std::string logs;
  for (const auto& file : std::filesystem::directory_iterator(log_dir)) {
    if (file.path().extension() != ".jsonl") continue;
    std::ifstream input(file.path(), std::ios::binary);
    logs.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(logs.find("\"event\":\"typo_pattern_event\""), std::string::npos);
  EXPECT_NE(logs.find("\"event_type\":\"typo_accept\""), std::string::npos);
  EXPECT_NE(logs.find("\"event_type\":\"typo_reject\""), std::string::npos);
  EXPECT_NE(logs.find("\"count\":1"), std::string::npos);
  for (const auto* text : {kTyped, kCorrected, kWord, kApp})
    EXPECT_EQ(logs.find(text), std::string::npos);
}

// Section 12.12.2 (DEV-2149): QueryLiveConversion and QueryBatchConversion follow the same rule as
// QueryCandidates: a secure request, and any request while privacy_mode_secure is on, is converted
// as typed.
TEST_F(DispatcherTest, SecureLiveAndBatchRequestsAreNeverCorrected) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_typo_secure_live.json");
  const auto write_settings = [&](const char* text) {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  write_settings(R"({"privacy":{"mode":"normal"}})");
  azookey::host::SettingsStore settings_store(settings_path);
  ASSERT_EQ(settings_store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings_store);
  const auto typo_path = temp_directory.File("azookey_dispatcher_typo_secure_live.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  const auto as_typed = [&](const std::string& reading) {
    azookey::host::MixedConversionOptions options;
    options.typo_correction = false;
    const auto candidate =
        engine.QueryLiveConversion(reading, "", now_epoch_sec, nullptr, nullptr, &options);
    return candidate ? candidate->surface : std::string();
  };

  uint64_t id = 7260;
  const auto live = [&](bool secure) {
    ipc::QueryLiveConversionRequest request;
    request.kana = "こんちには";
    request.secure = secure;
    const auto response = target.Dispatch(MakeReq(++id, ipc::MessageType::QueryLiveConversion,
                                                  ipc::BuildQueryLiveConversionRequest(request)));
    EXPECT_TRUE(response.has_value());
    auto parsed =
        response ? ipc::ParseQueryLiveConversionResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->surface : std::string();
  };
  const auto batch_corrected = [&](bool secure) {
    ipc::QueryBatchConversionRequest request;
    request.reading = "こんちには";
    request.secure = secure;
    const auto response = target.Dispatch(MakeReq(++id, ipc::MessageType::QueryBatchConversion,
                                                  ipc::BuildQueryBatchConversionRequest(request)));
    EXPECT_TRUE(response.has_value());
    auto parsed =
        response ? ipc::ParseQueryBatchConversionResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed && !parsed->segments.empty() && !parsed->segments[0].candidates.empty());
    bool corrected = false;
    if (parsed)
      for (const auto& segment : parsed->segments)
        for (const auto& c : segment.candidates) corrected |= c.reading == "こんにちは";
    return corrected;
  };
  const auto update = [&](const std::string& text) {
    write_settings(text.c_str());
    ASSERT_TRUE(target.Dispatch(MakeReq(++id, ipc::MessageType::UpdateConfig, "{}")).has_value());
  };
  const auto typed = as_typed("こんちには");
  const auto corrected = as_typed("こんにちは");
  ASSERT_FALSE(typed.empty());
  ASSERT_NE(typed, corrected);
  for (const char* host_mode : {"suggest", "aggressive"}) {
    SCOPED_TRACE(host_mode);
    const std::string tail =
        std::string(R"(,"typoMinCount":2,"typoCorrection":{"mode":")") + host_mode + R"("}})";
    update(R"({"privacy":{"mode":"normal"})" + tail);
    ASSERT_EQ(engine.config().typo_correction_mode, host_mode);
    const bool replaces = std::string(host_mode) == "aggressive";
    EXPECT_EQ(live(false), replaces ? corrected : typed);
    EXPECT_TRUE(batch_corrected(false));
    EXPECT_EQ(live(true), typed);
    EXPECT_FALSE(batch_corrected(true));

    update(R"({"privacy":{"mode":"secure"})" + tail);
    ASSERT_EQ(engine.config().typo_correction_mode, host_mode);
    EXPECT_EQ(live(false), typed);
    EXPECT_FALSE(batch_corrected(false));
  }

  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
  std::remove(settings_path.c_str());
}

// legacy-parity-spec section 2.2 (DEV-2723): an answer converted from another reading than the
// requested one names it in one segment, so the TIP does not learn the surface for the typed
// reading. Every other answer keeps its form.
TEST_F(DispatcherTest, LiveAnswerFromAnotherReadingNamesItInOneSegment) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_live_reading.json");
  const auto write_settings = [&](const std::string& text) {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  write_settings("{}");
  azookey::host::SettingsStore settings_store(settings_path);
  ASSERT_EQ(settings_store.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings_store);
  azookey::learning::TypoLearningStore typo(
      temp_directory.File("azookey_dispatcher_live_reading.tsv"),
      &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  const auto now_epoch_sec =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count());
  // 𠮷 is two UTF-16 units, so the segment's end is neither bytes nor characters.
  engine.CommitObservation("こんにちは", "𠮷日は", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);
  typo.ObserveReadingPair("こんちには", "こんにちは", now_epoch_sec);

  uint64_t id = 7300;
  const auto live = [&](const std::string& kana, bool secure, bool marks) {
    ipc::QueryLiveConversionRequest request;
    request.kana = kana;
    request.secure = secure;
    request.auto_punctuation = marks;
    const auto response = target.Dispatch(MakeReq(++id, ipc::MessageType::QueryLiveConversion,
                                                  ipc::BuildQueryLiveConversionRequest(request)));
    EXPECT_TRUE(response.has_value());
    return response ? response->payload_json : std::string();
  };
  const auto update = [&](const std::string& settings) {
    write_settings(settings);
    ASSERT_TRUE(target.Dispatch(MakeReq(++id, ipc::MessageType::UpdateConfig, "{}")).has_value());
  };
  const auto expect_named = [&](const std::string& payload) {
    const auto parsed = ipc::ParseQueryLiveConversionResponse(payload);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->surface, "𠮷日は");
    ASSERT_EQ(parsed->segments.size(), 1u);
    const auto& segment = parsed->segments[0];
    EXPECT_EQ(segment.start_char, 0u);
    EXPECT_EQ(segment.end_char, 4u);
    EXPECT_EQ(segment.surface, "𠮷日は");
    EXPECT_EQ(segment.reading, "こんにちは");
    EXPECT_FALSE(segment.auto_punctuation);
    EXPECT_EQ(segment.tag, 0u);
  };

  const std::string typo_settings = R"("typoMinCount":2,"typoCorrection":{"mode":")";
  for (const char* mode : {"off", "suggest", "aggressive"}) {
    SCOPED_TRACE(mode);
    update("{" + typo_settings + mode + R"("}})");
    ASSERT_EQ(engine.config().typo_correction_mode, mode);
    // The marks are off in the settings, so a request for them changes nothing.
    for (const bool marks : {false, true}) {
      SCOPED_TRACE(marks);
      if (std::string(mode) == "aggressive")
        expect_named(live("こんちには", false, marks));
      else
        EXPECT_EQ(live("こんちには", false, marks).find("segments"), std::string::npos);
      // The converter's words that start with the reading (its prefix fallback).
      expect_named(live("こんに", false, marks));
      const auto exact = live("こんにちは", false, marks);
      EXPECT_NE(exact.find("𠮷日は"), std::string::npos);
      EXPECT_EQ(exact.find("segments"), std::string::npos);
      EXPECT_EQ(live("あい", false, marks).find("segments"), std::string::npos);
    }
    EXPECT_EQ(live("こんちには", true, false).find("segments"), std::string::npos);
    const auto secure_prefix = live("こんに", true, false);
    EXPECT_NE(secure_prefix.find("𠮷日は"), std::string::npos);
    EXPECT_EQ(secure_prefix.find("segments"), std::string::npos);
  }

  // With the marks on, the punctuated answer keeps its own segments.
  update("{" + typo_settings + R"(aggressive"},"liveConversion":true,"dynamicPunctuation":true})");
  const auto punctuated = ipc::ParseQueryLiveConversionResponse(live("こんちには", false, true));
  ASSERT_TRUE(punctuated.has_value());
  ASSERT_FALSE(punctuated->segments.empty());
  EXPECT_EQ(punctuated->segments[0].reading, "こんにちは");
  EXPECT_EQ(std::count_if(punctuated->segments.begin(), punctuated->segments.end(),
                          [](const auto& segment) { return !segment.auto_punctuation; }),
            1);
  expect_named(live("こんちには", false, false));

  engine.SetTypoStore(nullptr);
}

TEST_F(DispatcherTest, ListAndResolveNewWordDriveTheApprovalFlow) {
  const auto auto_word_path = temp_directory.File("azookey_dispatcher_auto_words.tsv");
  std::remove(auto_word_path.c_str());
  azookey::learning::AutoWordStore auto_words(auto_word_path, &azookey::learning::test::Crypto());
  auto_words.Observe("azooKey", "あずきー", 1'700'000'000ULL, 3, false);
  auto_words.Observe("azooKey社", "あずきーしゃ", 1'700'000'100ULL, 3, false);

  azookey::host::Dispatcher approval(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                     nullptr, &auto_words);

  ipc::ListNewWordCandidatesRequest list;
  list.state_filter = "pending";
  auto response = approval.Dispatch(MakeReq(60, ipc::MessageType::ListNewWordCandidates,
                                            ipc::BuildListNewWordCandidatesRequest(list)));
  ASSERT_TRUE(response.has_value());
  auto listed = ipc::ParseListNewWordCandidatesResponse(response->payload_json);
  ASSERT_TRUE(listed);
  EXPECT_TRUE(listed->ok);
  ASSERT_EQ(listed->items.size(), 2u);
  // Most recently seen first.
  EXPECT_EQ(listed->items[0].surface, "azooKey社");
  EXPECT_EQ(listed->items[0].state, "pending");
  EXPECT_EQ(listed->items[0].source, "mining");

  // max_items pages the response.
  list.max_items = 1;
  response = approval.Dispatch(MakeReq(61, ipc::MessageType::ListNewWordCandidates,
                                       ipc::BuildListNewWordCandidatesRequest(list)));
  ASSERT_TRUE(response.has_value());
  listed = ipc::ParseListNewWordCandidatesResponse(response->payload_json);
  ASSERT_TRUE(listed);
  EXPECT_EQ(listed->items.size(), 1u);

  ipc::ResolveNewWordRequest resolve;
  resolve.surface = "azooKey";
  resolve.reading = "あずきー";
  resolve.action = "confirm";
  response = approval.Dispatch(
      MakeReq(62, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(response.has_value());
  auto resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_TRUE(resolved->ok);
  EXPECT_TRUE(resolved->changed);
  EXPECT_EQ(auto_words.LookupConfirmed("あずきー").size(), 1u);

  // Confirming it again is a success that changes nothing, not a failure the
  // UI would have to explain.
  response = approval.Dispatch(
      MakeReq(65, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(response.has_value());
  resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_TRUE(resolved->ok);
  EXPECT_FALSE(resolved->changed);
  EXPECT_FALSE(resolved->error);

  resolve.surface = "azooKey社";
  resolve.reading = "あずきーしゃ";
  resolve.action = "reject";
  response = approval.Dispatch(
      MakeReq(63, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(response.has_value());
  resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_TRUE(resolved->ok);
  EXPECT_EQ(auto_words.ListByState(azookey::learning::AutoWordState::Rejected).size(), 1u);

  // The decision reached disk, so it survives a restart.
  azookey::learning::AutoWordStore reloaded(auto_word_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.LookupConfirmed("あずきー").size(), 1u);
  EXPECT_EQ(reloaded.ListByState(azookey::learning::AutoWordState::Rejected).size(), 1u);

  // An unknown key resolves to nothing rather than reporting success.
  resolve.surface = "しらないご";
  resolve.reading = "しらないご";
  resolve.action = "confirm";
  response = approval.Dispatch(
      MakeReq(64, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(response.has_value());
  resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_FALSE(resolved->ok);
  EXPECT_EQ(resolved->error, "not_found");

  // A malformed request is reported as such, on both messages.
  response = approval.Dispatch(MakeReq(66, ipc::MessageType::ResolveNewWord, R"({"action":"x"})"));
  ASSERT_TRUE(response.has_value());
  resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_FALSE(resolved->ok);
  EXPECT_EQ(resolved->error, "invalid_request");
  response = approval.Dispatch(
      MakeReq(67, ipc::MessageType::ListNewWordCandidates, R"({"state_filter":"all"})"));
  ASSERT_TRUE(response.has_value());
  listed = ipc::ParseListNewWordCandidatesResponse(response->payload_json);
  ASSERT_TRUE(listed);
  EXPECT_FALSE(listed->ok);
  EXPECT_EQ(listed->error, "invalid_request");

  // Both words are resolved, so pending is genuinely empty: that is ok=true.
  list.state_filter = "pending";
  list.max_items = 50;
  response = approval.Dispatch(MakeReq(68, ipc::MessageType::ListNewWordCandidates,
                                       ipc::BuildListNewWordCandidatesRequest(list)));
  ASSERT_TRUE(response.has_value());
  listed = ipc::ParseListNewWordCandidatesResponse(response->payload_json);
  ASSERT_TRUE(listed);
  EXPECT_TRUE(listed->ok);
  EXPECT_TRUE(listed->items.empty());

  std::remove(auto_word_path.c_str());
}

TEST_F(DispatcherTest, ResolveNewWordRollsBackWhenSaveFails) {
  // The store's parent "directory" is a regular file, so every Save() fails.
  const auto blocker =
      std::filesystem::path(temp_directory.File("azookey_dispatcher_save_blocker"));
  std::filesystem::remove_all(blocker);
  // The temporary stream closes the file at the end of the statement.
  std::ofstream(blocker) << "not a directory";
  azookey::learning::AutoWordStore auto_words(blocker / "auto_words.tsv",
                                              &azookey::learning::test::Crypto());
  auto_words.Observe("azooKey", "あずきー", 1'700'000'000ULL, 3, false);
  azookey::host::Dispatcher approval(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                     nullptr, &auto_words);

  ipc::ResolveNewWordRequest resolve;
  resolve.surface = "azooKey";
  resolve.reading = "あずきー";
  resolve.action = "confirm";
  auto response = approval.Dispatch(
      MakeReq(69, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(response.has_value());
  const auto resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_FALSE(resolved->ok);
  EXPECT_FALSE(resolved->changed);
  EXPECT_EQ(resolved->error, "save_failed");
  // Memory still matches the file: the word is pending and is not injected.
  EXPECT_TRUE(auto_words.LookupConfirmed("あずきー").empty());
  EXPECT_EQ(auto_words.ListByState(azookey::learning::AutoWordState::Pending).size(), 1u);

  std::filesystem::remove_all(blocker);
}

TEST_F(DispatcherTest, ConfirmedNewWordIsInjectedOnlyAfterApproval) {
  const auto auto_word_path = temp_directory.File("azookey_dispatcher_auto_words_inject.tsv");
  std::remove(auto_word_path.c_str());
  azookey::learning::AutoWordStore auto_words(auto_word_path, &azookey::learning::test::Crypto());
  // registrationMode=confirm: the threshold is reached but auto_promote is off.
  for (uint64_t i = 0; i < 3; ++i) {
    auto_words.Observe("阿頭季", "あずき", 1'700'000'000ULL + i, 3, false);
  }
  engine.SetAutoWordStore(&auto_words);
  azookey::host::Dispatcher approval(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                     nullptr, &auto_words);

  const auto has_auto_word = [&]() {
    const auto candidates = engine.QueryCandidates("あずき", "", 1'700'000'100ULL);
    return std::any_of(candidates.begin(), candidates.end(), [](const auto& c) {
      return c.surface == "阿頭季" && c.debug_info.find("auto-word") != std::string::npos;
    });
  };
  EXPECT_FALSE(has_auto_word());

  ipc::ResolveNewWordRequest resolve;
  resolve.surface = "阿頭季";
  resolve.reading = "あずき";
  resolve.action = "confirm";
  auto response = approval.Dispatch(
      MakeReq(73, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(response.has_value());
  const auto resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_TRUE(resolved->ok);
  EXPECT_TRUE(has_auto_word());

  engine.SetAutoWordStore(nullptr);
  std::remove(auto_word_path.c_str());
}

TEST_F(DispatcherTest, ApprovalMessagesWithoutAStoreAnswerInsteadOfCrashing) {
  // The default fixture dispatcher has no AutoWordStore.
  auto response = dispatcher.Dispatch(MakeReq(70, ipc::MessageType::ListNewWordCandidates, "{}"));
  ASSERT_TRUE(response.has_value());
  const auto listed = ipc::ParseListNewWordCandidatesResponse(response->payload_json);
  ASSERT_TRUE(listed);
  EXPECT_TRUE(listed->items.empty());
  // Distinguishable from a store that genuinely has no pending words.
  EXPECT_FALSE(listed->ok);
  EXPECT_EQ(listed->error, "store_unavailable");

  ipc::ResolveNewWordRequest resolve;
  resolve.surface = "azooKey";
  resolve.reading = "あずきー";
  resolve.action = "confirm";
  response = dispatcher.Dispatch(
      MakeReq(71, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(resolve)));
  ASSERT_TRUE(response.has_value());
  const auto resolved = ipc::ParseResolveNewWordResponse(response->payload_json);
  ASSERT_TRUE(resolved);
  EXPECT_FALSE(resolved->ok);
  EXPECT_EQ(resolved->error, "store_unavailable");

  // ObserveTypo stays fire-and-forget with no store behind it.
  EXPECT_FALSE(
      dispatcher
          .Dispatch(MakeReq(72, ipc::MessageType::ObserveTypo,
                            R"({"wrong_reading":"こんちには","correct_reading":"こんにちは"})"))
          .has_value());
}

TEST_F(DispatcherTest, LearningEventsDenyUnknownAndDoNotConsumeObservationIds) {
  EnableEventPrivacy(dispatcher);
  const auto typo_path = temp_directory.File("azookey_event_privacy_typo.tsv");
  std::remove(typo_path.c_str());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetTypoStore(&typo);
  ipc::QueryCandidatesRequest query;
  query.reading = "normal";
  query.secure = false;
  query.learning_allowed = true;
  dispatcher.Dispatch(
      MakeReq(9100, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query)));
  for (auto type : {ipc::MessageType::CommitObservation,
                    ipc::MessageType::CommitSegmentsObservation, ipc::MessageType::ObserveTypo}) {
    SCOPED_TRACE(static_cast<int>(type));
    const std::string id = "privacy-denied-" + std::to_string(static_cast<int>(type));
    const std::string reading = "privacy" + id;
    std::string base;
    if (type == ipc::MessageType::CommitObservation)
      base =
          R"({"reading":")" + reading +
          R"(","chosen":{"surface":"word","reading":"kana","score":1,"source":"static"},"observation_id":")" +
          id + "\"";
    else if (type == ipc::MessageType::CommitSegmentsObservation)
      base =
          R"({"segments":[{"reading":")" + reading +
          R"(","chosen":{"surface":"word","reading":"kana","score":1,"source":"static"}}],"observation_id":")" +
          id + "\"";
    else
      base = R"({"wrong_reading":"こんちには","correct_reading":"こんにちは")";
    const auto before = store.size();
    for (const auto* flags :
         {"", R"(,"secure":false)", R"(,"learning_allowed":true)",
          R"(,"secure":true,"learning_allowed":true)", R"(,"secure":true,"learning_allowed":false)",
          R"(,"secure":false,"learning_allowed":false)",
          R"(,"secure":null,"learning_allowed":"true")"}) {
      const auto response = dispatcher.Dispatch(MakeReq(9101, type, base + flags + "}"));
      if (type == ipc::MessageType::ObserveTypo) {
        EXPECT_FALSE(response);
      } else {
        ASSERT_TRUE(response);
        const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
        ASSERT_TRUE(parsed);
        EXPECT_FALSE(parsed->ok);
      }
      EXPECT_EQ(store.size(), before);
      EXPECT_EQ(typo.ReadingPairs().size(), 0u);
    }
    const auto allowed = dispatcher.Dispatch(
        MakeReq(9102, type, base + R"(,"secure":false,"learning_allowed":true})"));
    if (type == ipc::MessageType::ObserveTypo) {
      EXPECT_FALSE(allowed);
      EXPECT_EQ(typo.ReadingPairs().size(), 1u);
    } else {
      ASSERT_TRUE(allowed);
      EXPECT_TRUE(ipc::ParseCommitObservationResponse(allowed->payload_json)->ok);
      EXPECT_EQ(store.size(), before + 1);
    }
  }
  engine.SetTypoStore(nullptr);
  std::remove(typo_path.c_str());
}

TEST_F(DispatcherTest, SecureFlagCapabilityIsConnectionLocalAndResetOnEveryHandshake) {
  ipc::CommitObservationRequest commit;
  commit.reading = "かな";
  commit.chosen = {"仮名", "かな", 1.0, "static"};
  commit.secure = false;
  commit.learning_allowed = true;
  auto allowed = [&](azookey::host::Dispatcher& target) {
    auto response = target.Dispatch(MakeReq(9200, ipc::MessageType::CommitObservation,
                                            ipc::BuildCommitObservationRequest(commit)));
    EXPECT_TRUE(response);
    return response && ipc::ParseCommitObservationResponse(response->payload_json)->ok;
  };
  EXPECT_FALSE(allowed(dispatcher));
  EnableEventPrivacy(dispatcher);
  EXPECT_TRUE(allowed(dispatcher));
  azookey::host::Dispatcher other(&engine, &scheduler, &user_dict, DefaultDispatcherConfig());
  EXPECT_FALSE(allowed(other));
  ipc::HandshakeRequest refresh;
  refresh.tip_version = "test";
  refresh.client_id = "privacy-test";
  dispatcher.Dispatch(
      MakeReq(9201, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(refresh)));
  EXPECT_FALSE(allowed(dispatcher));
  EnableEventPrivacy(dispatcher);
  dispatcher.Dispatch(MakeReq(9202, ipc::MessageType::Handshake, "{}"));
  EXPECT_FALSE(allowed(dispatcher));
  EnableEventPrivacy(dispatcher);
  refresh.capabilities = {"secure_flag"};
  refresh.protocol_version = 999;
  dispatcher.Dispatch(
      MakeReq(9203, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(refresh)));
  EXPECT_FALSE(allowed(dispatcher));
  EnableEventPrivacy(dispatcher);
  EXPECT_TRUE(allowed(dispatcher));
}

TEST_F(DispatcherTest, HostPrivacySettingsRejectAllLearningAndMining) {
  const auto settings_path = temp_directory.File("azookey_learning_privacy_settings.json");
  const auto mining_path = temp_directory.File("azookey_learning_privacy_mining.tsv");
  const auto typo_path = temp_directory.File("azookey_learning_privacy_typo.tsv");
  for (const auto* policy : {
           R"({"privacy":{"mode":"secure"}})",
           R"({"privacy":{"mode":"private"}})",
           R"({"privacy":{"mode":"custom"}})",
           R"({"privacy":{"mode":"custom","custom":{"learning":false}}})",
           R"({"privacy":{"mode":"custom","custom":{"learning":"true"}}})",
       }) {
    SCOPED_TRACE(policy);
    std::remove(mining_path.c_str());
    std::remove(typo_path.c_str());
    {
      std::ofstream out(settings_path);
      out << policy;
    }
    azookey::host::SettingsStore settings(settings_path);
    settings.Load();
    azookey::learning::AutoWordStore mining(mining_path, &azookey::learning::test::Crypto());
    azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
    ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
    engine.SetAutoWordStore(&mining);
    engine.SetTypoStore(&typo);
    azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                     &settings, &mining);
    EnableEventPrivacy(target);
    ipc::CommitObservationRequest commit;
    commit.reading = "あずきーしゃ";
    commit.chosen = {"azooKey社", commit.reading, 1.0, "static"};
    commit.secure = false;
    commit.learning_allowed = true;
    ipc::CommitSegmentsObservationRequest segments;
    segments.segments.push_back({commit.reading, commit.chosen, {}, false});
    segments.secure = false;
    segments.learning_allowed = true;
    ipc::ObserveTypoRequest observation;
    observation.wrong_reading = "こんちには";
    observation.correct_reading = "こんにちは";
    observation.secure = false;
    observation.learning_allowed = true;
    const auto before = store.size();
    ipc::CommitCorrectionRequest correction;
    correction.kind = std::string(ipc::kCorrectionKindReconvert);
    correction.reading = commit.reading;
    correction.rejected_surface = "あずきー社";
    correction.selected_surface = commit.chosen.surface;
    correction.secure = false;
    correction.learning_allowed = true;
    for (auto type :
         {ipc::MessageType::CommitObservation, ipc::MessageType::CommitSegmentsObservation,
          ipc::MessageType::CommitCorrection}) {
      const auto payload = type == ipc::MessageType::CommitObservation
                               ? ipc::BuildCommitObservationRequest(commit)
                           : type == ipc::MessageType::CommitCorrection
                               ? ipc::BuildCommitCorrectionRequest(correction)
                               : ipc::BuildCommitSegmentsObservationRequest(segments);
      const auto response = target.Dispatch(MakeReq(9300, type, payload));
      ASSERT_TRUE(response);
      const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
      ASSERT_TRUE(parsed);
      EXPECT_FALSE(parsed->ok);
    }
    EXPECT_FALSE(target.Dispatch(
        MakeReq(9301, ipc::MessageType::ObserveTypo, ipc::BuildObserveTypoRequest(observation))));
    EXPECT_EQ(store.size(), before);
    EXPECT_TRUE(mining.ListByState(azookey::learning::AutoWordState::Pending).empty());
    EXPECT_EQ(typo.ReadingPairs().size(), 0u);
    EXPECT_FALSE(std::filesystem::exists(mining_path));
    EXPECT_FALSE(
        std::filesystem::exists(azookey::learning::EncryptedPathFor(typo.paths().v2_store)));
    engine.SetAutoWordStore(nullptr);
    engine.SetTypoStore(nullptr);
    std::remove(settings_path.c_str());
  }
}

TEST_F(DispatcherTest, HostCustomLearningOptInRestoresObservations) {
  const auto settings_path = temp_directory.File("azookey_custom_learning_settings.json");
  {
    std::ofstream out(settings_path);
    out << R"({"privacy":{"mode":"custom","custom":{"learning":true}}})";
  }
  azookey::host::SettingsStore settings(settings_path);
  settings.Load();
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings);
  EnableEventPrivacy(target);
  ipc::CommitObservationRequest commit;
  commit.reading = "かな";
  commit.chosen = {"仮名", "かな", 1.0, "static"};
  commit.secure = false;
  commit.learning_allowed = true;
  const auto before = store.size();
  const auto response = target.Dispatch(MakeReq(9350, ipc::MessageType::CommitObservation,
                                                ipc::BuildCommitObservationRequest(commit)));
  ASSERT_TRUE(response);
  const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
  ASSERT_TRUE(parsed);
  EXPECT_TRUE(parsed->ok);
  EXPECT_GT(store.size(), before);
  std::remove(settings_path.c_str());
}

// DEV-2091 (host-availability-spec section 8.5.3): the engine's SafeMode stops
// every learning write even when the settings carry no SafeMode override, as
// after a startup entry whose reload lost the flag.
TEST_F(DispatcherTest, EngineSafeModeStopsLearningWithoutTheSettingsOverride) {
  const auto settings_path = temp_directory.File("azookey_learning_safe_mode_settings.json");
  const auto mining_path = temp_directory.File("azookey_learning_safe_mode_mining.tsv");
  const auto typo_path = temp_directory.File("azookey_learning_safe_mode_typo.tsv");
  std::remove(mining_path.c_str());
  std::remove(typo_path.c_str());
  {
    std::ofstream out(settings_path);
    out << R"({"privacy":{"mode":"normal"}})";
  }
  azookey::host::SettingsStore settings(settings_path);
  ASSERT_EQ(settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::learning::AutoWordStore mining(mining_path, &azookey::learning::test::Crypto());
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  engine.SetAutoWordStore(&mining);
  engine.SetTypoStore(&typo);
  // Detach the stores even when an ASSERT below returns early, before they go.
  struct DetachStores {
    azookey::host::InferenceEngine& engine;
    ~DetachStores() {
      engine.SetAutoWordStore(nullptr);
      engine.SetTypoStore(nullptr);
    }
  } detach_stores{engine};
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings, &mining);
  EnableEventPrivacy(target);
  ipc::CommitObservationRequest commit;
  commit.reading = "あずきーしゃ";
  commit.chosen = {"azooKey社", commit.reading, 1.0, "static"};
  commit.secure = false;
  commit.learning_allowed = true;
  ipc::CommitSegmentsObservationRequest segments;
  segments.segments.push_back({commit.reading, commit.chosen, {}, false});
  segments.secure = false;
  segments.learning_allowed = true;
  ipc::CommitCorrectionRequest correction;
  correction.kind = std::string(ipc::kCorrectionKindReconvert);
  correction.reading = commit.reading;
  correction.rejected_surface = "あずきー社";
  correction.selected_surface = commit.chosen.surface;
  correction.secure = false;
  correction.learning_allowed = true;
  ipc::ObserveTypoRequest observation;
  observation.wrong_reading = "こんちには";
  observation.correct_reading = "こんにちは";
  observation.secure = false;
  observation.learning_allowed = true;
  uint64_t id = 9360;
  const auto commit_all = [&](bool expected_ok) {
    for (auto type :
         {ipc::MessageType::CommitObservation, ipc::MessageType::CommitSegmentsObservation,
          ipc::MessageType::CommitCorrection}) {
      const auto payload = type == ipc::MessageType::CommitObservation
                               ? ipc::BuildCommitObservationRequest(commit)
                           : type == ipc::MessageType::CommitCorrection
                               ? ipc::BuildCommitCorrectionRequest(correction)
                               : ipc::BuildCommitSegmentsObservationRequest(segments);
      const auto response = target.Dispatch(MakeReq(id++, type, payload));
      ASSERT_TRUE(response);
      const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
      ASSERT_TRUE(parsed);
      EXPECT_EQ(parsed->ok, expected_ok) << static_cast<int>(type);
    }
    EXPECT_FALSE(target.Dispatch(
        MakeReq(id++, ipc::MessageType::ObserveTypo, ipc::BuildObserveTypoRequest(observation))));
  };

  engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
  ASSERT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);
  {
    // No SafeMode override in the settings: only the engine is in SafeMode.
    const auto privacy = settings.LockPrivacyPolicy();
    ASSERT_FALSE(privacy.policy.secure);
    ASSERT_TRUE(privacy.policy.learning_allowed);
  }
  const auto before = store.size();
  commit_all(false);
  EXPECT_EQ(store.size(), before);
  EXPECT_TRUE(mining.ListByState(azookey::learning::AutoWordState::Pending).empty());
  EXPECT_EQ(typo.ReadingPairs().size(), 0u);
  EXPECT_FALSE(std::filesystem::exists(mining_path));
  EXPECT_FALSE(std::filesystem::exists(azookey::learning::EncryptedPathFor(typo.paths().v2_store)));

  // The same requests write once SafeMode ends, so the stop above is SafeMode's.
  (void)engine.ApplyHealthEvent(azookey::host::HealthEvent::SafeModeCleared);
  ASSERT_NE(engine.health_state(), azookey::host::HealthState::SafeMode);
  commit_all(true);
  EXPECT_GT(store.size(), before);
  EXPECT_FALSE(mining.ListByState(azookey::learning::AutoWordState::Pending).empty());
  EXPECT_EQ(typo.ReadingPairs().size(), 1u);

  std::remove(mining_path.c_str());
  std::remove(typo_path.c_str());
  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, LearningPrivacyDoesNotWaitForUpdateConfigModelLoad) {
  using namespace std::chrono_literals;
  const auto path = temp_directory.File("azookey_privacy_model_reload.json");
  for (bool secure : {false, true}) {
    SCOPED_TRACE(secure);
    // Start with the opposite policy so publication is observable without
    // reading the non-thread-safe general settings object.
    {
      std::ofstream out(path);
      out << (secure ? R"({"privacy":{"mode":"normal"}})" : R"({"privacy":{"mode":"secure"}})");
    }
    azookey::host::SettingsStore settings(path);
    settings.Load();
    const auto config = DefaultDispatcherConfig();
    azookey::host::Dispatcher updater(&engine, &scheduler, &user_dict, config, &settings);
    azookey::host::Dispatcher observer(&engine, &scheduler, &user_dict, config, &settings);
    EnableEventPrivacy(observer);
    {
      std::ofstream out(path);
      out << (secure ? R"({"privacy":{"mode":"secure"}})" : R"({"privacy":{"mode":"normal"}})");
    }
    std::promise<void> loading;
    std::promise<void> release;
    auto entered = loading.get_future();
    auto released = release.get_future().share();
    azookey::host::ModelLoadOptions options;
    options.path = temp_directory.File("missing-privacy-test-model.gguf");
    options.before_probe_for_tests = [&] {
      loading.set_value();
      released.wait();
    };
    auto model =
        std::async(std::launch::async, [&] { return engine.LoadModelWithResult(options); });
    if (entered.wait_for(2s) != std::future_status::ready) {
      release.set_value();
      model.get();
      FAIL() << "model load did not reach the test barrier";
    }
    auto update = std::async(std::launch::async, [&] {
      return updater.Dispatch(MakeReq(9400, ipc::MessageType::UpdateConfig, "{}"));
    });
    bool published = false;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
      {
        const auto privacy = settings.LockPrivacyPolicy();
        published = privacy.policy.secure == secure;
      }
      if (published) break;
      std::this_thread::yield();
    }
    auto learning = std::async(std::launch::async, [&] {
      ipc::CommitObservationRequest commit;
      commit.reading = "かな";
      commit.chosen = {"仮名", "かな", 1.0, "static"};
      commit.secure = false;
      commit.learning_allowed = true;
      ipc::CommitSegmentsObservationRequest segments;
      segments.segments.push_back({commit.reading, commit.chosen, {}, false});
      segments.secure = false;
      segments.learning_allowed = true;
      for (const auto type :
           {ipc::MessageType::CommitObservation, ipc::MessageType::CommitSegmentsObservation}) {
        const auto response =
            observer.Dispatch(MakeReq(9401, type,
                                      type == ipc::MessageType::CommitObservation
                                          ? ipc::BuildCommitObservationRequest(commit)
                                          : ipc::BuildCommitSegmentsObservationRequest(segments)));
        if (!response) return false;
        const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
        if (!parsed || parsed->ok == secure) return false;
      }
      ipc::ObserveTypoRequest typo;
      typo.wrong_reading = "こんちには";
      typo.correct_reading = "こんにちは";
      typo.secure = false;
      typo.learning_allowed = true;
      return !observer
                  .Dispatch(MakeReq(9402, ipc::MessageType::ObserveTypo,
                                    ipc::BuildObserveTypoRequest(typo)))
                  .has_value();
    });
    const bool completed = learning.wait_for(1s) == std::future_status::ready;
    const bool update_waiting = update.wait_for(0s) == std::future_status::timeout;
    // Always unblock both async tasks before any fatal test assertion.
    release.set_value();
    model.get();
    update.get();
    const bool correct = learning.get();
    EXPECT_TRUE(published);
    EXPECT_TRUE(update_waiting);
    EXPECT_TRUE(completed) << "learning waited behind model loading";
    EXPECT_TRUE(correct);
  }
  std::remove(path.c_str());
}

namespace {

// Blocks inside Convert until the request's cancel flag is raised, the way a
// long Zenzai decode polls its abort callback.
class CancelObservingConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    entered_.store(true);
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < give_up) {
      if (context.cancel && context.cancel->load()) {
        saw_cancel_.store(true);
        return {};
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return {azookey::core::Candidate{kana, kana, 1.0, azookey::core::CandidateSource::Heuristic,
                                     "not-canceled"}};
  }

  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  std::vector<azookey::core::Candidate> Correct(
      const std::string& kana, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }

  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

  const std::atomic<bool>& entered() const { return entered_; }
  const std::atomic<bool>& saw_cancel() const { return saw_cancel_; }

 private:
  std::atomic<bool> entered_{false};
  std::atomic<bool> saw_cancel_{false};
};

class BlockingPredictionConverter final : public azookey::core::IConverter {
 public:
  explicit BlockingPredictionConverter(std::shared_future<void> release)
      : release_(std::move(release)) {}

  std::future<void> Entered() { return entered_.get_future(); }

  std::vector<azookey::core::Candidate> Convert(const std::string&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext&) override {
    entered_.set_value();
    release_.wait();
    return {{kana, kana, 1.0, azookey::core::CandidateSource::Heuristic, "test"}};
  }
  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

 private:
  std::promise<void> entered_;
  std::shared_future<void> release_;
};

// Counts PredictNext, so a test can tell a refused query from an empty result.
class CountingPredictionConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext&) override {
    calls_.fetch_add(1, std::memory_order_relaxed);
    return {{"予測", kana, 1.0, azookey::core::CandidateSource::Heuristic, "test"}};
  }
  std::vector<azookey::core::Candidate> Correct(const std::string&,
                                                const azookey::core::CorrectionHint&,
                                                const azookey::core::ConversionContext&) override {
    return {};
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}

  int calls() const { return calls_.load(std::memory_order_relaxed); }

 private:
  std::atomic<int> calls_{0};
};

}  // namespace

TEST_F(DispatcherTest, QueryPredictionsDropsStaleResultAfterNewerRequest) {
  std::promise<void> release;
  auto converter = std::make_unique<BlockingPredictionConverter>(release.get_future().share());
  auto entered = converter->Entered();
  azookey::host::InferenceEngine local_engine(std::move(converter), &store, {});
  azookey::host::RequestScheduler local_scheduler;
  azookey::host::Dispatcher local_dispatcher(&local_engine, &local_scheduler, &user_dict,
                                             DefaultDispatcherConfig());
  const auto request =
      MakeReq(300, ipc::MessageType::QueryPredictions,
              ipc::BuildQueryPredictionsRequest({"にほん", "", "word", std::nullopt, false}));
  auto pending = std::async(std::launch::async, [&] { return local_dispatcher.Dispatch(request); });
  const bool started = entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  if (started) local_scheduler.MarkLatest(301);
  release.set_value();
  const auto response = pending.get();
  ASSERT_TRUE(started);
  EXPECT_FALSE(response);
  EXPECT_FALSE(local_scheduler.IsCanceled(300));
}

// DEV-1829: a secure or unmarked query gets an empty ok reply and never reaches
// the converter.
TEST_F(DispatcherTest, QueryPredictionsAnswersSecureOrUnmarkedQueryWithNoPredictions) {
  auto converter = std::make_unique<CountingPredictionConverter>();
  const auto* counted = converter.get();
  azookey::host::InferenceEngine local_engine(std::move(converter), &store, {});
  azookey::host::RequestScheduler local_scheduler;
  azookey::host::Dispatcher local_dispatcher(&local_engine, &local_scheduler, &user_dict,
                                             DefaultDispatcherConfig());
  for (const auto& payload : {
           ipc::BuildQueryPredictionsRequest({"にほん", "私は", "word"}),
           std::string(R"({"kana":"にほん","leftSideContext":"私は","mode":"word"})"),
           std::string(R"({"kana":"にほん","leftSideContext":"私は","mode":"word","secure":"no"})"),
       }) {
    SCOPED_TRACE(payload);
    const auto response =
        local_dispatcher.Dispatch(MakeReq(29, ipc::MessageType::QueryPredictions, payload));
    ASSERT_TRUE(response);
    const auto parsed = ipc::ParseQueryPredictionsResponse(response->payload_json);
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->ok);
    EXPECT_FALSE(parsed->error);
    EXPECT_TRUE(parsed->predictions.empty());
  }
  EXPECT_EQ(counted->calls(), 0);
  const auto open = local_dispatcher.Dispatch(
      MakeReq(31, ipc::MessageType::QueryPredictions,
              ipc::BuildQueryPredictionsRequest({"にほん", "私は", "word", std::nullopt, false})));
  ASSERT_TRUE(open);
  const auto parsed_open = ipc::ParseQueryPredictionsResponse(open->payload_json);
  ASSERT_TRUE(parsed_open);
  EXPECT_FALSE(parsed_open->predictions.empty());
  EXPECT_EQ(counted->calls(), 1);
}

// DEV-1829: a secure privacy setting, or one that cannot be trusted, refuses a
// query the TIP marked non-secure. SafeMode stops learning but keeps predictions
// (dev-infrastructure-spec section 8.5.3).
TEST_F(DispatcherTest, QueryPredictionsFollowsThePrivacySettingButNotSafeMode) {
  const auto settings_path = temp_directory.File("azookey_prediction_privacy_settings.json");
  for (const auto& [policy, expect_predictions] : {
           std::pair{R"({"privacy":{"mode":"secure"}})", false},
           std::pair{R"({"privacy":{"mode":"unknown"}})", false},
           std::pair{"{ invalid json", false},
           std::pair{R"({"privacy":{"mode":"secure"},"safeMode":{"enabled":true}})", false},
           std::pair{R"({"privacy":{"mode":"normal"},"safeMode":{"enabled":true}})", true},
           std::pair{R"({"privacy":{"mode":"normal"}})", true},
       }) {
    SCOPED_TRACE(policy);
    {
      std::ofstream out(settings_path);
      out << policy;
    }
    azookey::host::SettingsStore settings(settings_path);
    settings.Load();
    auto converter = std::make_unique<CountingPredictionConverter>();
    const auto* counted = converter.get();
    azookey::host::InferenceEngine local_engine(std::move(converter), &store, {});
    azookey::host::RequestScheduler local_scheduler;
    azookey::host::Dispatcher target(&local_engine, &local_scheduler, &user_dict,
                                     DefaultDispatcherConfig(), &settings);
    const auto response = target.Dispatch(MakeReq(
        30, ipc::MessageType::QueryPredictions,
        ipc::BuildQueryPredictionsRequest({"にほん", "私は", "word", std::nullopt, false})));
    ASSERT_TRUE(response);
    const auto parsed = ipc::ParseQueryPredictionsResponse(response->payload_json);
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->ok);
    EXPECT_EQ(parsed->predictions.empty(), !expect_predictions);
    EXPECT_EQ(counted->calls(), expect_predictions ? 1 : 0);
  }
}

// M47 section 8.5.2: an out-of-band Cancel stops the conversion itself, not
// only the reply, so a converter that runs past the TIP's deadline does not
// hold the next request back.
TEST_F(DispatcherTest, OutOfBandCancelReachesTheRunningConverter) {
  const std::string path = temp_directory.File("azookey_dispatcher_cancel_reaches_converter.tsv");
  std::remove(path.c_str());
  azookey::learning::LearningStore cancel_store(path, &azookey::learning::test::Crypto());
  auto converter = std::make_unique<CancelObservingConverter>();
  auto* observed = converter.get();
  azookey::host::InferenceEngine cancel_engine(std::move(converter), &cancel_store, {});
  azookey::host::RequestScheduler cancel_scheduler;
  azookey::host::Dispatcher primary(&cancel_engine, &cancel_scheduler, nullptr,
                                    DefaultDispatcherConfig());
  azookey::host::Dispatcher control(&cancel_engine, &cancel_scheduler, nullptr,
                                    DefaultDispatcherConfig());
  auto handshake = [this](azookey::host::Dispatcher& connection, uint64_t request_id) {
    ipc::HandshakeRequest req;
    req.tip_version = "0.1.0";
    req.protocol_version = kProtocolVersion;
    req.client_id = "cancel-client";
    auto response = connection.Dispatch(
        MakeReq(request_id, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
    return response && ipc::ParseHandshakeResponse(response->payload_json)->accepted;
  };
  ASSERT_TRUE(handshake(primary, 1));
  ASSERT_TRUE(handshake(control, 2));

  ipc::QueryCandidatesRequest query;
  query.reading = "わたし";
  auto pending = std::async(std::launch::async, [&] {
    return primary.Dispatch(
        MakeReq(90, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(query)));
  });
  const auto entered_by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!observed->entered().load() && std::chrono::steady_clock::now() < entered_by) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(observed->entered().load());

  const auto canceled_at = std::chrono::steady_clock::now();
  ipc::CancelPayload cancel;
  cancel.target_request_id = 90;
  EXPECT_FALSE(
      control.Dispatch(MakeReq(3, ipc::MessageType::Cancel, ipc::BuildCancel(cancel))).has_value());
  ASSERT_EQ(pending.wait_for(std::chrono::seconds(3)), std::future_status::ready);
  EXPECT_LT(std::chrono::steady_clock::now() - canceled_at, std::chrono::seconds(3));
  EXPECT_FALSE(pending.get().has_value());
  EXPECT_TRUE(observed->saw_cancel().load());

  cancel_engine.FlushLearningStore();
  std::remove(path.c_str());
}

TEST_F(DispatcherTest, OutOfBandCancelReachesPredictionConverter) {
  const auto log_dir = std::filesystem::path(temp_directory.File("prediction_cancel_logs"));
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = log_dir;
  azookey::logging::RuntimeLogger logger(options);
  auto converter = std::make_unique<CancelObservingConverter>();
  auto* observed = converter.get();
  azookey::host::InferenceEngine local_engine(std::move(converter), &store, {}, &logger);
  azookey::host::RequestScheduler local_scheduler;
  azookey::host::Dispatcher primary(&local_engine, &local_scheduler, &user_dict,
                                    DefaultDispatcherConfig(), nullptr, nullptr, &logger);
  azookey::host::Dispatcher control(&local_engine, &local_scheduler, &user_dict,
                                    DefaultDispatcherConfig());
  auto handshake = [this](azookey::host::Dispatcher& connection, uint64_t request_id) {
    ipc::HandshakeRequest req;
    req.tip_version = "0.1.0";
    req.protocol_version = kProtocolVersion;
    req.client_id = "prediction-cancel-client";
    const auto response = connection.Dispatch(
        MakeReq(request_id, ipc::MessageType::Handshake, ipc::BuildHandshakeRequest(req)));
    return response && ipc::ParseHandshakeResponse(response->payload_json)->accepted;
  };
  ASSERT_TRUE(handshake(primary, 1));
  ASSERT_TRUE(handshake(control, 2));

  auto prediction =
      MakeReq(91, ipc::MessageType::QueryPredictions,
              ipc::BuildQueryPredictionsRequest({"わたし", "", "word", std::nullopt, false}));
  prediction.trace_id = "018fd2c2-2a3e-7c9a-b8e1-7f3a92d4c5e2";
  auto pending = std::async(std::launch::async, [&] { return primary.Dispatch(prediction); });
  const auto entered_by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!observed->entered().load() && std::chrono::steady_clock::now() < entered_by) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_TRUE(observed->entered().load());
  ipc::CancelPayload cancel;
  cancel.target_request_id = 91;
  EXPECT_FALSE(
      control.Dispatch(MakeReq(3, ipc::MessageType::Cancel, ipc::BuildCancel(cancel))).has_value());
  EXPECT_EQ(pending.wait_for(std::chrono::seconds(3)), std::future_status::ready);
  EXPECT_FALSE(pending.get().has_value());
  EXPECT_TRUE(observed->saw_cancel().load());
  bool canceled_inference_phase = false;
  ASSERT_TRUE(std::filesystem::exists(log_dir));
  for (const auto& file : std::filesystem::directory_iterator(log_dir)) {
    if (file.path().extension() != ".jsonl") continue;
    std::ifstream stream(file.path());
    for (std::string line; std::getline(stream, line);) {
      const auto record = ipc::json::Parse(line);
      if (!record || record->GetString("event") != "trace_phase") continue;
      canceled_inference_phase |= record->GetString("trace_id") == prediction.trace_id &&
                                  record->GetString("phase") == "model_inference" &&
                                  record->GetString("result") == "cancelled";
    }
  }
  EXPECT_TRUE(canceled_inference_phase);
  RemovePathNoThrow(log_dir);
}

// M47 section 8.5.3 / 12.6: SafeMode is reported first, refuses model loads,
// and ends when the user turns the flag off.
TEST_F(DispatcherTest, SafeModeIsReportedRefusesModelLoadsAndClearsOnUpdateConfig) {
  const auto settings_path = temp_directory.File("azookey_dispatcher_safe_mode_settings.json");
  std::remove(settings_path.c_str());
  {
    std::ofstream out(settings_path, std::ios::binary);
    out << R"({"model":{"enabled":false},"safeMode":{"enabled":true,"lastCrashCount":3}})";
  }
  azookey::host::SettingsStore settings_store(settings_path);
  azookey::host::Dispatcher config_dispatcher(&engine, &scheduler, &user_dict,
                                              DefaultDispatcherConfig(), &settings_store);
  auto update = config_dispatcher.Dispatch(MakeReq(80, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(update.has_value());
  EXPECT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);

  const auto fallback_state = [&](uint64_t id) {
    auto response =
        config_dispatcher.Dispatch(MakeReq(id, ipc::MessageType::QueryDiagnostics, "{}"));
    EXPECT_TRUE(response.has_value());
    const auto parsed = ipc::ParseQueryDiagnostics(response->payload_json);
    EXPECT_TRUE(parsed.has_value());
    return parsed ? parsed->fallback_state : std::string();
  };
  // model.enabled=false would otherwise read as healthy (D-009).
  EXPECT_EQ(fallback_state(81), "safe_mode");

  const auto model_path = temp_directory.File("azookey_dispatcher_safe_mode_model.gguf");
  WriteMinimalGguf(model_path);
  ipc::LoadModelRequest load;
  load.path = model_path;
  load.backend = "cpu";
  auto loaded = config_dispatcher.Dispatch(
      MakeReq(82, ipc::MessageType::LoadModel, ipc::BuildLoadModelRequest(load)));
  ASSERT_TRUE(loaded.has_value());
  const auto load_result = ipc::ParseLoadModelResponse(loaded->payload_json);
  ASSERT_TRUE(load_result.has_value());
  EXPECT_FALSE(load_result->ok);
  EXPECT_EQ(load_result->error, "safe_mode");
  EXPECT_FALSE(engine.model_loaded());

  {
    std::ofstream out(settings_path, std::ios::binary | std::ios::trunc);
    out << R"({"model":{"enabled":false},"safeMode":{"enabled":false,"lastCrashCount":3}})";
  }
  update = config_dispatcher.Dispatch(MakeReq(83, ipc::MessageType::UpdateConfig, "{}"));
  ASSERT_TRUE(update.has_value());
  EXPECT_EQ(engine.health_state(), azookey::host::HealthState::Healthy);
  EXPECT_EQ(fallback_state(84), "healthy");

  std::remove(model_path.c_str());
  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, LearningDataListForgetExportImportRoundTrip) {
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  EnableEventPrivacy(dispatcher);
  azookey::learning::test::TestByteCrypto backup_crypto;
  engine.SetBackupCrypto(&backup_crypto);
  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = "にほん";
  commit.chosen = {"日本", "にほん", 1.0, "model"};
  commit.left_context = "ここは";
  commit.app = ipc::AppIdentity{"Code.exe", "Chrome_WidgetWin_1"};
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(700, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(commit))));
  // The commit names its app, and the row does not (DEV-2635).
  const auto* rows = store.Rows("にほん", "日本");
  ASSERT_NE(rows, nullptr);
  ASSERT_EQ(rows->size(), 1u);
  ASSERT_EQ(rows->count(""), 1u);
  EXPECT_EQ(rows->at("").context_hash, azookey::learning::ContextHash("ここは"));

  ipc::ListLearningEntriesRequest list;
  list.store = "learning";
  auto response = dispatcher.Dispatch(MakeReq(701, ipc::MessageType::ListLearningEntries,
                                              ipc::BuildListLearningEntriesRequest(list)));
  ASSERT_TRUE(response);
  auto listed = ipc::ParseListLearningEntriesResponse(response->payload_json);
  ASSERT_TRUE(listed && listed->ok);
  ASSERT_EQ(listed->total, 1u);
  EXPECT_EQ(listed->entries[0].channel, "kana");
  EXPECT_TRUE(listed->entries[0].tags.empty());

  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_learning_backup"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  ipc::ExportLearningDataRequest export_request;
  export_request.stores = {"learning", "user_dict"};
  export_request.destination_path = azookey::core::PathToUtf8(dir / "backup.zip");
  response = dispatcher.Dispatch(MakeReq(702, ipc::MessageType::ExportLearningData,
                                         ipc::BuildExportLearningDataRequest(export_request)));
  ASSERT_TRUE(response);
  const auto exported = ipc::ParseExportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(exported);
  EXPECT_EQ(exported->status, "success") << exported->error.value_or("");
  EXPECT_GT(exported->file_size_bytes, 0u);

  ipc::ForgetLearningEntryRequest forget;
  forget.store = "learning";
  forget.id = listed->entries[0].id;
  response = dispatcher.Dispatch(MakeReq(703, ipc::MessageType::ForgetLearningEntry,
                                         ipc::BuildForgetLearningEntryRequest(forget)));
  ASSERT_TRUE(response);
  auto forgot = ipc::ParseForgetLearningEntryResponse(response->payload_json);
  ASSERT_TRUE(forgot && forgot->ok);
  EXPECT_TRUE(forgot->removed);
  EXPECT_DOUBLE_EQ(store.Score("にほん", "日本", now), 0.0);

  ipc::ImportLearningDataRequest import_request;
  import_request.source_path = export_request.destination_path;
  import_request.stores = {"learning"};
  response = dispatcher.Dispatch(MakeReq(704, ipc::MessageType::ImportLearningData,
                                         ipc::BuildImportLearningDataRequest(import_request)));
  ASSERT_TRUE(response);
  const auto imported = ipc::ParseImportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(imported);
  EXPECT_EQ(imported->status, "success") << imported->error.value_or("");
  EXPECT_EQ(imported->imported_counts.at("learning"), 1u);
  EXPECT_GT(store.Score("にほん", "日本", now), 0.0);

  // The TIP form names the pair instead of an id.
  forget = {};
  forget.store = "learning";
  forget.reading = "にほん";
  forget.surface = "日本";
  response = dispatcher.Dispatch(MakeReq(705, ipc::MessageType::ForgetLearningEntry,
                                         ipc::BuildForgetLearningEntryRequest(forget)));
  forgot = ipc::ParseForgetLearningEntryResponse(response->payload_json);
  ASSERT_TRUE(forgot && forgot->ok);
  EXPECT_TRUE(forgot->removed);
  std::filesystem::remove_all(dir);
}

// DEV-2143 (learning-data-management-spec section 8): the Host-wide privacy
// policy (secure, or learning not allowed) and SafeMode block export and
// import at their entry, before any file or store is touched.
TEST_F(DispatcherTest, LearningDataExportAndImportAreBlockedBySecureNoLearningAndSafeMode) {
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  azookey::learning::test::TestByteCrypto backup_crypto;
  engine.SetBackupCrypto(&backup_crypto);
  EnableEventPrivacy(dispatcher);
  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = "にほん";
  commit.chosen = {"日本", "にほん", 1.0, "model"};
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(720, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(commit))));
  ASSERT_GT(store.Score("にほん", "日本", now), 0.0);

  const auto settings_path = temp_directory.File("azookey_learning_transfer_blocked.json");
  const auto write_settings = [&](const char* json) {
    std::ofstream file(settings_path, std::ios::trunc);
    file << json;
  };
  write_settings(R"({"privacy":{"mode":"normal"}})");
  azookey::host::SettingsStore settings(settings_path);
  ASSERT_EQ(settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings);
  const auto dir = std::filesystem::path(temp_directory.File("azookey_learning_transfer_blocked"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  uint64_t id = 721;
  ipc::ExportLearningDataRequest export_request;
  export_request.stores = {"learning"};
  const auto export_to = [&](const std::filesystem::path& path) {
    export_request.destination_path = azookey::core::PathToUtf8(path);
    const auto response =
        target.Dispatch(MakeReq(id++, ipc::MessageType::ExportLearningData,
                                ipc::BuildExportLearningDataRequest(export_request)));
    EXPECT_TRUE(response);
    return response ? ipc::ParseExportLearningDataResponse(response->payload_json) : std::nullopt;
  };
  ipc::ImportLearningDataRequest import_request;
  import_request.source_path = azookey::core::PathToUtf8(dir / "backup.zip");
  import_request.stores = {"learning"};
  const auto import_backup = [&]() {
    const auto response =
        target.Dispatch(MakeReq(id++, ipc::MessageType::ImportLearningData,
                                ipc::BuildImportLearningDataRequest(import_request)));
    EXPECT_TRUE(response);
    return response ? ipc::ParseImportLearningDataResponse(response->payload_json) : std::nullopt;
  };
  // Allowed under the normal policy: the backup the blocked imports below name.
  const auto exported = export_to(dir / "backup.zip");
  ASSERT_TRUE(exported);
  ASSERT_EQ(exported->status, "success") << exported->error.value_or("");
  ipc::ForgetLearningEntryRequest forget;
  forget.store = "learning";
  forget.reading = "にほん";
  forget.surface = "日本";
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(id++, ipc::MessageType::ForgetLearningEntry,
                                          ipc::BuildForgetLearningEntryRequest(forget))));
  ASSERT_DOUBLE_EQ(store.Score("にほん", "日本", now), 0.0);

  struct Case {
    const char* name;
    const char* settings;
    bool safe_mode;
  };
  for (const auto& blocked : {
           Case{"secure", R"({"privacy":{"mode":"secure"}})", false},
           Case{"no_learning", R"({"privacy":{"mode":"custom","custom":{"learning":false}}})",
                false},
           Case{"safe_mode", R"({"privacy":{"mode":"normal"}})", true},
       }) {
    SCOPED_TRACE(blocked.name);
    write_settings(blocked.settings);
    ASSERT_EQ(settings.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
    if (blocked.safe_mode) {
      engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
      ASSERT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);
    }
    const auto destination = dir / (std::string(blocked.name) + ".zip");
    const auto refused_export = export_to(destination);
    ASSERT_TRUE(refused_export);
    EXPECT_EQ(refused_export->status, "error");
    EXPECT_EQ(refused_export->error, std::optional<std::string>("blocked"));
    EXPECT_FALSE(std::filesystem::exists(destination));
    const auto refused_import = import_backup();
    ASSERT_TRUE(refused_import);
    EXPECT_EQ(refused_import->status, "error");
    EXPECT_EQ(refused_import->error, std::optional<std::string>("blocked"));
    EXPECT_DOUBLE_EQ(store.Score("にほん", "日本", now), 0.0);
    if (blocked.safe_mode) {
      (void)engine.ApplyHealthEvent(azookey::host::HealthEvent::SafeModeCleared);
      ASSERT_NE(engine.health_state(), azookey::host::HealthState::SafeMode);
    }
  }

  // The same import goes through once nothing blocks it.
  write_settings(R"({"privacy":{"mode":"normal"}})");
  ASSERT_EQ(settings.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  const auto imported = import_backup();
  ASSERT_TRUE(imported);
  EXPECT_EQ(imported->status, "success") << imported->error.value_or("");
  EXPECT_GT(store.Score("にほん", "日本", now), 0.0);
  std::filesystem::remove_all(dir);
  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, LearningDataRequestsRejectBadInput) {
  ipc::ListLearningEntriesRequest list;
  list.store = "everything";
  auto response = dispatcher.Dispatch(MakeReq(710, ipc::MessageType::ListLearningEntries,
                                              ipc::BuildListLearningEntriesRequest(list)));
  auto listed = ipc::ParseListLearningEntriesResponse(response->payload_json);
  ASSERT_TRUE(listed);
  EXPECT_FALSE(listed->ok);
  EXPECT_EQ(listed->error, "invalid_request");

  ipc::ExportLearningDataRequest export_request;
  export_request.stores = {"learning"};
  export_request.destination_path = "relative.zip";
  response = dispatcher.Dispatch(MakeReq(711, ipc::MessageType::ExportLearningData,
                                         ipc::BuildExportLearningDataRequest(export_request)));
  auto exported = ipc::ParseExportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(exported);
  EXPECT_EQ(exported->status, "error");
  EXPECT_EQ(exported->error, "invalid_path");

  export_request.include_settings = true;
  response = dispatcher.Dispatch(MakeReq(712, ipc::MessageType::ExportLearningData,
                                         ipc::BuildExportLearningDataRequest(export_request)));
  exported = ipc::ParseExportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(exported);
  EXPECT_EQ(exported->error, "unsupported");

  ipc::ForgetLearningEntryRequest forget;
  forget.store = "learning";
  forget.id = "0000000000000000";
  response = dispatcher.Dispatch(MakeReq(713, ipc::MessageType::ForgetLearningEntry,
                                         ipc::BuildForgetLearningEntryRequest(forget)));
  auto forgot = ipc::ParseForgetLearningEntryResponse(response->payload_json);
  ASSERT_TRUE(forgot && forgot->ok);
  EXPECT_FALSE(forgot->removed);
}

TEST_F(DispatcherTest, LearningDataRequestsNeedAnAuthenticatedSession) {
  auto config = DefaultDispatcherConfig();
  config.handshake_token = "expected-token";
  azookey::host::Dispatcher token_dispatcher(&engine, &scheduler, &user_dict, config);
  const auto list = token_dispatcher.Dispatch(
      MakeReq(720, ipc::MessageType::ListLearningEntries, R"({"store":"learning"})"));
  ASSERT_TRUE(list);
  const auto listed = ipc::ParseListLearningEntriesResponse(list->payload_json);
  ASSERT_TRUE(listed);
  EXPECT_FALSE(listed->ok);
  EXPECT_EQ(listed->error, "not_authenticated");
  for (const auto type :
       {ipc::MessageType::ForgetLearningEntry, ipc::MessageType::ExportLearningData,
        ipc::MessageType::ImportLearningData, ipc::MessageType::ResetLearningStore,
        ipc::MessageType::QueryPersona, ipc::MessageType::DetectAnomalies}) {
    const auto reply = token_dispatcher.Dispatch(MakeReq(721, type, "{}"));
    ASSERT_TRUE(reply);
    EXPECT_NE(reply->payload_json.find("not_authenticated"), std::string::npos);
  }
}

// learning-data-management-spec section 4.6: the reset empties the store on
// disk, so a fresh load finds nothing, and an unknown store is refused.
TEST_F(DispatcherTest, ResetLearningStoreEmptiesTheStoreAndItsFile) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = "にほん";
  commit.chosen = {"日本", "にほん", 1.0, "model"};
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(730, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(commit))));
  ASSERT_TRUE(engine.FlushLearningStore());
  ASSERT_EQ(store.size(), 1u);

  const auto reset_of = [&](uint64_t id, const std::string& name) {
    ipc::ResetLearningStoreRequest request;
    request.store = name;
    const auto response = dispatcher.Dispatch(MakeReq(
        id, ipc::MessageType::ResetLearningStore, ipc::BuildResetLearningStoreRequest(request)));
    EXPECT_TRUE(response.has_value());
    return response ? ipc::ParseResetLearningStoreResponse(response->payload_json) : std::nullopt;
  };
  const auto reset = reset_of(731, "learning");
  ASSERT_TRUE(reset.has_value());
  EXPECT_TRUE(reset->ok);
  EXPECT_FALSE(reset->error.has_value());
  EXPECT_EQ(store.size(), 0u);
  azookey::learning::LearningStore reloaded(learning_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.size(), 0u);

  ipc::AddUserWordRequest add;
  add.word = "azooKey";
  add.ruby = "あずきー";
  ASSERT_TRUE(dispatcher.Dispatch(
      MakeReq(732, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add))));
  ASSERT_FALSE(user_dict.Lookup("あずきー").empty());
  const auto user_dict_reset = reset_of(733, "user_dict");
  ASSERT_TRUE(user_dict_reset.has_value());
  EXPECT_TRUE(user_dict_reset->ok);
  EXPECT_TRUE(user_dict.Lookup("あずきー").empty());

  // The fixture engine has no typo store.
  const auto typo_reset = reset_of(734, "typo");
  ASSERT_TRUE(typo_reset.has_value());
  EXPECT_FALSE(typo_reset->ok);
  EXPECT_EQ(typo_reset->error, std::optional<std::string>("store_unavailable"));

  const auto unknown = reset_of(735, "everything");
  ASSERT_TRUE(unknown.has_value());
  EXPECT_FALSE(unknown->ok);
  EXPECT_EQ(unknown->error, std::optional<std::string>("invalid_request"));
}

// learning-data-management-spec §15: QueryPersona returns the cached ratios, and only
// the ratios.
TEST_F(DispatcherTest, QueryPersonaReturnsTheRatiosOfTheLearningStore) {
  EnableEventPrivacy(dispatcher);
  for (const auto& [reading, surface] :
       {std::pair{"します", "します"}, std::pair{"だよ", "だよ"}, std::pair{"ゆーざー", "user_id"},
        std::pair{"にほん", "日本"}}) {
    ipc::CommitObservationRequest commit;
    commit.secure = false;
    commit.learning_allowed = true;
    commit.reading = reading;
    commit.chosen = {surface, reading, 1.0, "model"};
    ASSERT_TRUE(dispatcher.Dispatch(MakeReq(740, ipc::MessageType::CommitObservation,
                                            ipc::BuildCommitObservationRequest(commit))));
  }
  engine.RefreshPersona();

  const auto response = dispatcher.Dispatch(MakeReq(741, ipc::MessageType::QueryPersona, "{}"));
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(response->type, ipc::MessageType::QueryPersona);
  const auto persona = ipc::ParseQueryPersonaResponse(response->payload_json);
  ASSERT_TRUE(persona.has_value());
  EXPECT_TRUE(persona->ok);
  EXPECT_EQ(persona->sample_count, 4u);
  EXPECT_DOUBLE_EQ(persona->polite_ratio, 0.25);
  EXPECT_DOUBLE_EQ(persona->casual_ratio, 0.25);
  EXPECT_DOUBLE_EQ(persona->technical_ratio, 0.25);
  EXPECT_DOUBLE_EQ(persona->kaomoji_ratio, 0.0);
  EXPECT_GT(persona->computed_at_epoch_sec, 0u);
  EXPECT_EQ(response->payload_json.find("user_id"), std::string::npos);

  // The cache is what the 24-hour worker refreshes; a reset refreshes it too.
  ipc::ResetLearningStoreRequest reset;
  reset.store = "learning";
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(742, ipc::MessageType::ResetLearningStore,
                                          ipc::BuildResetLearningStoreRequest(reset))));
  const auto after = dispatcher.Dispatch(MakeReq(743, ipc::MessageType::QueryPersona, "{}"));
  ASSERT_TRUE(after.has_value());
  const auto emptied = ipc::ParseQueryPersonaResponse(after->payload_json);
  ASSERT_TRUE(emptied.has_value());
  EXPECT_EQ(emptied->sample_count, 0u);
}

namespace {
std::optional<ipc::Envelope> SendLearningData(azookey::host::Dispatcher& target, uint64_t id,
                                              ipc::MessageType type, const std::string& payload) {
  ipc::Envelope env;
  env.version = 1;
  env.request_id = id;
  env.trace_id = "trace-" + std::to_string(id);
  env.type = type;
  env.payload_json = payload;
  return target.Dispatch(env);
}

std::filesystem::path FreshBackupDirectory(const ScopedTempDirectory& temp_directory,
                                           const char* name) {
  const auto dir = std::filesystem::path(temp_directory.File(name));
  std::filesystem::create_directories(dir);
  return dir;
}

void RemoveLearningFiles(const std::filesystem::path& path) {
  std::error_code ec;
  for (const auto& base : {path, azookey::learning::LearningStoreV2PathFor(path)}) {
    std::filesystem::remove(base, ec);
    std::filesystem::remove(azookey::learning::EncryptedPathFor(base), ec);
    auto backup = base;
    backup += ".bak";
    std::filesystem::remove(backup, ec);
  }
}

std::string ReadAllBytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteAllBytes(const std::filesystem::path& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << bytes;
}

std::filesystem::path WithSuffix(std::filesystem::path path, const char* suffix) {
  path += suffix;
  return path;
}

std::vector<std::filesystem::path> CorruptCopiesOf(const std::filesystem::path& path,
                                                   const char* suffix) {
  const auto prefix = WithSuffix(path.filename(), suffix).native();
  std::vector<std::filesystem::path> copies;
  for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
    if (entry.is_regular_file() && entry.path().filename().native().starts_with(prefix)) {
      copies.push_back(entry.path());
    }
  }
  return copies;
}
}  // namespace

class ResetLearningStoreTest : public DispatcherTest {
 protected:
  class SaveFailureCrypto final : public azookey::learning::ByteCrypto {
   public:
    bool Encrypt(const std::vector<uint8_t>& plain, std::vector<uint8_t>& cipher) const override {
      return !fail && crypto_.Encrypt(plain, cipher);
    }
    bool Decrypt(const std::vector<uint8_t>& cipher, std::vector<uint8_t>& plain) const override {
      return crypto_.Decrypt(cipher, plain);
    }

    bool fail = false;

   private:
    azookey::learning::test::TestByteCrypto crypto_;
  };

  void TearDown() override { engine.SetEnglishLearningStore(nullptr); }

  std::optional<ipc::ResetLearningStoreResponse> ResetStore(const std::string& name) {
    ipc::ResetLearningStoreRequest request;
    request.store = name;
    const auto response = dispatcher.Dispatch(MakeReq(
        750, ipc::MessageType::ResetLearningStore, ipc::BuildResetLearningStoreRequest(request)));
    return response ? ipc::ParseResetLearningStoreResponse(response->payload_json) : std::nullopt;
  }

  SaveFailureCrypto english_crypto;
  const std::filesystem::path kana_v2 = azookey::learning::LearningStoreV2PathFor(learning_path);
  const std::filesystem::path english_path = temp_directory.File("learning_english.tsv");
  const std::filesystem::path english_v2 = azookey::learning::LearningStoreV2PathFor(english_path);
  azookey::learning::LearningStore english_store{english_path, &english_crypto};
};

TEST_F(ResetLearningStoreTest, LearningRemovesCorruptCopiesAndSavesBothChannels) {
  using namespace azookey::learning;
  ASSERT_TRUE(store.LoadText("かな\t仮名\t1 100\n"));
  ASSERT_TRUE(WriteProtectedText(kana_v2, store.SerializeText() + "malformed\n", test::Crypto()));
  const auto malformed_only = std::string(kLearningStoreV2Header) + "\nmalformed\n";
  ASSERT_TRUE(WriteProtectedText(english_v2, malformed_only, english_crypto));
  ASSERT_TRUE(store.Load());
  ASSERT_EQ(store.size(), 1u);
  ASSERT_TRUE(english_store.Load());
  ASSERT_EQ(english_store.size(), 0u);
  ASSERT_FALSE(english_store.dirty());
  engine.SetEnglishLearningStore(&english_store);

  for (const auto& v2 : {kana_v2, english_v2}) {
    WriteAllBytes(WithSuffix(v2, ".corrupt-1"), "plain copy");
    WriteAllBytes(WithSuffix(EncryptedPathFor(v2), ".corrupt-2"), "encrypted copy");
  }
  const auto outside = ScopedTempDirectory{};
  const auto outside_backup = outside.File("learning.v2.tsv.bak");
  const auto other_copy = WithSuffix(user_dict_path, ".corrupt.1");
  const auto other_backup = WithSuffix(user_dict_path, ".bak");
  const auto directory = WithSuffix(kana_v2, ".corrupt-directory");
  ASSERT_TRUE(std::filesystem::create_directory(directory));
  const std::filesystem::path kana_m7 = learning_path;
  for (const auto& path : {kana_v2, english_v2, kana_m7, english_path}) {
    WriteAllBytes(path, "leftover plaintext");
    WriteAllBytes(WithSuffix(path, ".bak"), "backup");
  }
  WriteAllBytes(outside_backup, "outside store");
  WriteAllBytes(other_backup, "other backup");
  WriteAllBytes(other_copy, "other store");

  const auto result = ResetStore("learning");
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->ok);
  for (const auto& v2 : {kana_v2, english_v2}) {
    EXPECT_TRUE(CorruptCopiesOf(v2, ".corrupt-").empty());
    EXPECT_TRUE(CorruptCopiesOf(EncryptedPathFor(v2), ".corrupt-").empty());
  }
  EXPECT_TRUE(std::filesystem::is_directory(directory));
  for (const auto& path : {kana_v2, english_v2, kana_m7, english_path}) {
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_FALSE(std::filesystem::exists(WithSuffix(path, ".bak")));
  }
  EXPECT_EQ(ReadAllBytes(outside_backup), "outside store");
  EXPECT_EQ(ReadAllBytes(other_backup), "other backup");
  EXPECT_EQ(ReadAllBytes(other_copy), "other store");
  EXPECT_EQ(store.size(), 0u);

  std::string text;
  const auto empty = std::string(kLearningStoreV2Header) + "\n";
  ASSERT_EQ(ReadProtectedText(kana_v2, test::Crypto(), text), ProtectedFileSource::Encrypted);
  EXPECT_EQ(text, empty);
  ASSERT_EQ(ReadProtectedText(english_v2, english_crypto, text), ProtectedFileSource::Encrypted);
  EXPECT_EQ(text, empty);
}

TEST_F(ResetLearningStoreTest, LearningClearsRowsFromTheEncryptedEnglishM7File) {
  using namespace azookey::learning;
  const auto path = temp_directory.File("english_learning.tsv");
  // The malformed line keeps verified-save cleanup from deleting the M7 file.
  // ClearLegacyFile must still remove the valid row.
  ASSERT_TRUE(WriteProtectedText(path, "apple\tApple\t1 100\nmalformed\n", english_crypto));
  LearningStore english(path, &english_crypto);
  ASSERT_TRUE(english.Load());
  ASSERT_EQ(english.size(), 1u);
  engine.SetEnglishLearningStore(&english);
  const auto result = ResetStore("learning");
  engine.SetEnglishLearningStore(nullptr);
  ASSERT_TRUE(result && result->ok);

  std::string text;
  ASSERT_EQ(ReadProtectedText(path, english_crypto, text), ProtectedFileSource::Encrypted);
  EXPECT_EQ(text, "malformed\n");
}

TEST_F(ResetLearningStoreTest, ResetAllSucceedsWhenTheM7FileIsOnlyAMigrationBackup) {
  using namespace azookey::learning;
  const auto backup = WithSuffix(learning_path, ".bak");
  WriteAllBytes(learning_path, "にほん\t日本\t2 1999999000\n");
  ASSERT_TRUE(store.Load());
  ASSERT_TRUE(store.Save());
  ASSERT_EQ(store.size(), 1u);
  ASSERT_FALSE(std::filesystem::exists(learning_path));
  ASSERT_FALSE(std::filesystem::exists(EncryptedPathFor(learning_path)));
  ASSERT_TRUE(std::filesystem::exists(backup));

  const auto result = ResetStore("learning");
  ASSERT_TRUE(result && result->ok);
  EXPECT_FALSE(std::filesystem::exists(backup));
  EXPECT_EQ(store.size(), 0u);
}

TEST_F(ResetLearningStoreTest, MigrationCleanupFailureKeepsPublishedLearning) {
  using namespace azookey::learning;
  ASSERT_TRUE(store.LoadText("かな\t仮名\t1 100\n"));
  ASSERT_TRUE(store.Save());
  const auto kana_file = EncryptedPathFor(kana_v2);
  const auto before = ReadAllBytes(kana_file);
  const auto backup = WithSuffix(kana_v2, ".bak");
  ASSERT_TRUE(std::filesystem::create_directory(backup));
  WriteAllBytes(backup / "held", "keep");
  WriteAllBytes(kana_v2, "leftover");

  const auto result = ResetStore("learning");
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->ok);
  EXPECT_EQ(result->error, std::optional<std::string>("save_failed"));
  EXPECT_FALSE(std::filesystem::exists(kana_v2));
  EXPECT_EQ(ReadAllBytes(backup / "held"), "keep");
  EXPECT_EQ(ReadAllBytes(kana_file), before);
  EXPECT_EQ(store.size(), 1u);
}

TEST_F(ResetLearningStoreTest, WithoutCiphertextResetRemovesTheBackupFirst) {
  using namespace azookey::learning;
  ASSERT_TRUE(store.LoadText("かな\t仮名\t1 100\n"));
  ASSERT_TRUE(store.Save());
  ASSERT_FALSE(std::filesystem::exists(EncryptedPathFor(learning_path)));
  ASSERT_TRUE(std::filesystem::create_directory(learning_path));
  const auto backup = WithSuffix(learning_path, ".bak");
  WriteAllBytes(backup, "backup");

  const auto result = ResetStore("learning");
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->ok);
  EXPECT_EQ(result->error, std::optional<std::string>("save_failed"));
  EXPECT_FALSE(std::filesystem::exists(backup));
  EXPECT_TRUE(std::filesystem::is_directory(learning_path));
  EXPECT_EQ(store.size(), 1u);
}

TEST_F(ResetLearningStoreTest, LearningRestoresCorruptCopyOnlyForChannelWhoseSaveFailed) {
  using namespace azookey::learning;
  ASSERT_TRUE(store.LoadText("かな\t仮名\t1 100\n"));
  ASSERT_TRUE(english_store.LoadText("azoo\tazooKey\t1 100\n"));
  const auto kana_before = store.SerializeText();
  const auto english_before = english_store.SerializeText();
  ASSERT_TRUE(WriteProtectedText(kana_v2, kana_before + "malformed\n", test::Crypto()));
  ASSERT_TRUE(WriteProtectedText(english_v2, english_before + "malformed\n", english_crypto));
  ASSERT_TRUE(store.Load());
  ASSERT_TRUE(english_store.Load());
  engine.SetEnglishLearningStore(&english_store);

  english_crypto.fail = true;
  const auto result = ResetStore("learning");
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->ok);
  EXPECT_EQ(result->error, std::optional<std::string>("save_failed"));
  EXPECT_EQ(store.SerializeText(), kana_before);
  EXPECT_EQ(english_store.SerializeText(), english_before);
  EXPECT_TRUE(english_store.dirty());
  const auto kana_file = EncryptedPathFor(kana_v2);
  const auto english_file = EncryptedPathFor(english_v2);
  EXPECT_TRUE(CorruptCopiesOf(kana_file, ".corrupt-").empty());
  const auto copies = CorruptCopiesOf(english_file, ".corrupt-");
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_EQ(ReadAllBytes(copies.front()), ReadAllBytes(english_file));

  std::string text;
  ASSERT_EQ(ReadProtectedText(kana_v2, test::Crypto(), text), ProtectedFileSource::Encrypted);
  EXPECT_EQ(text, kana_before);
  ASSERT_EQ(ReadProtectedText(english_v2, english_crypto, text), ProtectedFileSource::Encrypted);
  EXPECT_EQ(text, english_before + "malformed\n");
}

TEST_F(ResetLearningStoreTest, UserDictionaryRemovesOnlyItsCorruptCopies) {
  ASSERT_TRUE(user_dict.Add({"azooKey", "あずきー"}));
  ASSERT_TRUE(user_dict.Save());
  const auto backup = WithSuffix(user_dict_path, ".bak");
  const auto other_copy = WithSuffix(kana_v2, ".corrupt-1");
  WriteAllBytes(user_dict_path, "leftover plaintext");
  WriteAllBytes(backup, "backup");
  WriteAllBytes(other_copy, "other store");
  for (const char* suffix : {".corrupt.1", ".corrupt.2"}) {
    WriteAllBytes(WithSuffix(user_dict_path, suffix), "quarantined dictionary");
  }

  const auto result = ResetStore("user_dict");
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->ok);
  EXPECT_TRUE(CorruptCopiesOf(user_dict_path, ".corrupt.").empty());
  EXPECT_FALSE(std::filesystem::exists(user_dict_path));
  EXPECT_FALSE(std::filesystem::exists(backup));
  EXPECT_EQ(ReadAllBytes(other_copy), "other store");
  EXPECT_TRUE(user_dict.Lookup("あずきー").empty());
  azookey::learning::UserDictionary reloaded(user_dict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_TRUE(reloaded.Lookup("あずきー").empty());
}

TEST_F(ResetLearningStoreTest, UserDictionaryKeepsCorruptCopiesWhenSavingIsBlocked) {
  const auto copy = WithSuffix(user_dict_path, ".corrupt.1");
  WriteAllBytes(copy, "quarantined dictionary");
  const auto encrypted = user_dict.storage_path();
  const auto backup = WithSuffix(user_dict_path, ".bak");
  WriteAllBytes(user_dict_path, "leftover plaintext");
  WriteAllBytes(backup, "backup");
  WriteAllBytes(encrypted, "not a protected blob");
  ASSERT_FALSE(user_dict.Load());
  ASSERT_TRUE(user_dict.save_blocked());

  const auto result = ResetStore("user_dict");
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->ok);
  EXPECT_EQ(result->error, std::optional<std::string>("save_failed"));
  EXPECT_EQ(ReadAllBytes(copy), "quarantined dictionary");
  EXPECT_EQ(ReadAllBytes(encrypted), "not a protected blob");
  EXPECT_EQ(ReadAllBytes(user_dict_path), "leftover plaintext");
  EXPECT_EQ(ReadAllBytes(backup), "backup");
}

TEST_F(ResetLearningStoreTest, UserDictionaryKeepsNewQuarantineOnReloadFailureUntilRetry) {
  ASSERT_TRUE(user_dict.Add({"azooKey", "あずきー"}));
  ASSERT_TRUE(user_dict.Save());
  ASSERT_TRUE(std::filesystem::remove(user_dict.storage_path()));
  WriteAllBytes(user_dict_path, "not a dictionary");

  const auto failed = ResetStore("user_dict");
  ASSERT_TRUE(failed);
  EXPECT_FALSE(failed->ok);
  EXPECT_EQ(failed->error, std::optional<std::string>("save_failed"));
  EXPECT_FALSE(user_dict.Lookup("あずきー").empty());
  const auto copies = CorruptCopiesOf(user_dict_path, ".corrupt.");
  ASSERT_EQ(copies.size(), 1u);
  EXPECT_EQ(ReadAllBytes(copies.front()), "not a dictionary");

  const auto retried = ResetStore("user_dict");
  ASSERT_TRUE(retried);
  EXPECT_TRUE(retried->ok);
  EXPECT_FALSE(std::filesystem::exists(copies.front()));
  EXPECT_TRUE(user_dict.Lookup("あずきー").empty());
}

#ifdef _WIN32
TEST_F(ResetLearningStoreTest, LockedCorruptCopyMakesResetFailWithoutChangingPublishedContent) {
  using azookey::learning::EncryptedPathFor;
  ASSERT_TRUE(store.LoadText("かな\t仮名\t1 100\n"));
  ASSERT_TRUE(store.Save());
  ASSERT_TRUE(user_dict.Add({"azooKey", "あずきー"}));
  ASSERT_TRUE(user_dict.Save());
  const auto kana_before = store.SerializeText();
  const auto dict_before = user_dict.SerializeText();
  const auto kana_file = EncryptedPathFor(kana_v2);
  const auto kana_bytes = ReadAllBytes(kana_file);
  const auto dict_bytes = ReadAllBytes(user_dict.storage_path());
  for (const auto& [name, copy] :
       {std::pair{"learning", WithSuffix(kana_file, ".corrupt-1")},
        std::pair{"user_dict", WithSuffix(user_dict_path, ".corrupt.1")}}) {
    SCOPED_TRACE(name);
    WriteAllBytes(copy, "locked copy");
    const HANDLE handle = CreateFileW(copy.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    const auto result = ResetStore(name);
    CloseHandle(handle);

    ASSERT_TRUE(result);
    EXPECT_FALSE(result->ok);
    EXPECT_EQ(result->error, std::optional<std::string>("save_failed"));
    EXPECT_EQ(ReadAllBytes(copy), "locked copy");
    EXPECT_EQ(store.SerializeText(), kana_before);
    EXPECT_EQ(user_dict.SerializeText(), dict_before);
    EXPECT_EQ(ReadAllBytes(kana_file), kana_bytes);
    EXPECT_EQ(ReadAllBytes(user_dict.storage_path()), dict_bytes);
  }
}
#endif

// learning-data-management-spec section 4.6 step 1: a store whose file could
// not be read cannot be emptied on disk, so the reset refuses before changing
// anything rather than answering ok over data that would come back.
TEST_F(DispatcherTest, ResetLearningStoreRefusesAStoreWhoseFileCouldNotBeRead) {
  const auto v2_file = azookey::learning::EncryptedPathFor(
      azookey::learning::LearningStoreV2PathFor(std::filesystem::path(learning_path)));
  WriteAllBytes(v2_file, "not a protected blob");
  const auto copy = WithSuffix(v2_file, ".corrupt-1");
  WriteAllBytes(copy, "corrupt copy");
  ASSERT_FALSE(store.Load());
  ASSERT_TRUE(store.save_blocked());

  ipc::ResetLearningStoreRequest request;
  request.store = "learning";
  const auto response = dispatcher.Dispatch(MakeReq(750, ipc::MessageType::ResetLearningStore,
                                                    ipc::BuildResetLearningStoreRequest(request)));
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseResetLearningStoreResponse(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->ok);
  EXPECT_EQ(parsed->error, std::optional<std::string>("save_failed"));
  EXPECT_EQ(ReadAllBytes(v2_file), "not a protected blob");
  EXPECT_EQ(ReadAllBytes(copy), "corrupt copy");
  RemoveLearningFiles(learning_path);
}

// Steps 3 to 5: the v2 file is emptied first; when the M7 file then cannot be
// rewritten, the snapshot goes back into memory and onto the v2 file.
TEST_F(DispatcherTest, ResetLearningStoreRestoresTheStoreWhenTheM7FileCannotBeRewritten) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = "にほん";
  commit.chosen = {"日本", "にほん", 1.0, "model"};
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(751, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(commit))));
  ASSERT_TRUE(engine.FlushLearningStore());
  const auto m7_file = azookey::learning::EncryptedPathFor(std::filesystem::path(learning_path));
  WriteAllBytes(m7_file, "not a protected blob");

  ipc::ResetLearningStoreRequest request;
  request.store = "learning";
  const auto response = dispatcher.Dispatch(MakeReq(752, ipc::MessageType::ResetLearningStore,
                                                    ipc::BuildResetLearningStoreRequest(request)));
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseResetLearningStoreResponse(response->payload_json);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_FALSE(parsed->ok);
  EXPECT_EQ(parsed->error, std::optional<std::string>("save_failed"));
  EXPECT_EQ(store.size(), 1u);
  EXPECT_EQ(ReadAllBytes(m7_file), "not a protected blob");
  azookey::learning::LearningStore reloaded(learning_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.size(), 1u);
  RemoveLearningFiles(learning_path);
}

TEST_F(DispatcherTest, ResetLearningStoreEmptiesTheTypoAndAutoWordStores) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_reset_typo.tsv");
  const auto mining_path = temp_directory.File("azookey_dispatcher_reset_mining.tsv");
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  azookey::learning::AutoWordStore mining(mining_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(typo.ObserveReadingPair("こんちには", "こんにちは", 1700000000));
  mining.Observe("azooKey社", "あずきーしゃ", 1700000000, 3, false);
  ASSERT_TRUE(mining.Save());
  for (const auto& path : {typo_path, mining_path}) {
    WriteAllBytes(path, "leftover plaintext");
    WriteAllBytes(WithSuffix(path, ".bak"), "backup");
  }
  ASSERT_EQ(typo.ReadingPairs().size(), 1u);
  ASSERT_FALSE(mining.All().empty());
  engine.SetTypoStore(&typo);
  engine.SetAutoWordStore(&mining);

  for (const auto* name : {"typo", "auto_word"}) {
    ipc::ResetLearningStoreRequest request;
    request.store = name;
    const auto response = dispatcher.Dispatch(MakeReq(
        753, ipc::MessageType::ResetLearningStore, ipc::BuildResetLearningStoreRequest(request)));
    ASSERT_TRUE(response.has_value()) << name;
    const auto parsed = ipc::ParseResetLearningStoreResponse(response->payload_json);
    ASSERT_TRUE(parsed.has_value()) << name;
    EXPECT_TRUE(parsed->ok) << name;
  }
  EXPECT_EQ(typo.ReadingPairs().size(), 0u);
  EXPECT_TRUE(mining.All().empty());
  for (const auto& path : {typo_path, mining_path}) {
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_FALSE(std::filesystem::exists(WithSuffix(path, ".bak")));
  }
  EXPECT_TRUE(mining.Save());
  azookey::learning::TypoLearningStore typo_reloaded(typo_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo_reloaded.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  EXPECT_TRUE(typo_reloaded.ReadingPairs().empty());

  engine.SetTypoStore(nullptr);
  engine.SetAutoWordStore(nullptr);
  std::error_code ec;
  for (const auto& path : {typo_path, mining_path}) {
    std::filesystem::remove(path, ec);
    std::filesystem::remove(azookey::learning::EncryptedPathFor(path), ec);
  }
}

TEST_F(ResetLearningStoreTest, AutoWordResetAllKeepsTheMigrationLeftoversWhileSavingIsBlocked) {
  using namespace azookey::learning;
  const auto path = temp_directory.File("auto_words.tsv");
  const auto backup = WithSuffix(path, ".bak");
  SaveFailureCrypto crypto;
  AutoWordStore mining(path, &crypto);
  mining.Observe("azooKey社", "あずきーしゃ", 1700000000, 3, false);
  const auto before = mining.SerializeText();
  ASSERT_FALSE(mining.All().empty());
  WriteAllBytes(path, before);
  crypto.fail = true;
  ASSERT_FALSE(mining.Load());
  ASSERT_TRUE(mining.save_blocked());
  ASSERT_EQ(ReadAllBytes(backup), before);
  ASSERT_EQ(mining.SerializeText(), before);

  engine.SetAutoWordStore(&mining);
  const auto result = ResetStore("auto_word");
  engine.SetAutoWordStore(nullptr);
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->ok);
  EXPECT_EQ(result->error, std::optional<std::string>("save_failed"));
  EXPECT_EQ(mining.SerializeText(), before);
  EXPECT_EQ(ReadAllBytes(path), before);
  EXPECT_EQ(ReadAllBytes(backup), before);
}

TEST_F(DispatcherTest, ResetLearningStoreRefusesUnreadableTypoAndAutoWordFiles) {
  const auto typo_path = temp_directory.File("azookey_dispatcher_reset_blocked_typo.tsv");
  const auto mining_path = temp_directory.File("azookey_dispatcher_reset_blocked_mining.tsv");
  for (const auto& path : {typo_path, mining_path}) {
    WriteAllBytes(azookey::learning::EncryptedPathFor(path), "not a protected blob");
  }
  azookey::learning::TypoLearningStore typo(typo_path, &azookey::learning::test::Crypto());
  azookey::learning::AutoWordStore mining(mining_path, &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::Blocked);
  ASSERT_FALSE(mining.Load());
  ASSERT_TRUE(typo.save_blocked());
  ASSERT_TRUE(mining.save_blocked());
  engine.SetTypoStore(&typo);
  engine.SetAutoWordStore(&mining);

  for (const auto* name : {"typo", "auto_word"}) {
    ipc::ResetLearningStoreRequest request;
    request.store = name;
    const auto response = dispatcher.Dispatch(MakeReq(
        754, ipc::MessageType::ResetLearningStore, ipc::BuildResetLearningStoreRequest(request)));
    ASSERT_TRUE(response.has_value()) << name;
    const auto parsed = ipc::ParseResetLearningStoreResponse(response->payload_json);
    ASSERT_TRUE(parsed.has_value()) << name;
    EXPECT_FALSE(parsed->ok) << name;
    EXPECT_EQ(parsed->error, std::optional<std::string>("save_failed")) << name;
  }
  for (const auto& path : {typo_path, mining_path}) {
    EXPECT_EQ(ReadAllBytes(azookey::learning::EncryptedPathFor(path)), "not a protected blob");
  }

  engine.SetTypoStore(nullptr);
  engine.SetAutoWordStore(nullptr);
  std::error_code ec;
  for (const auto& path : {typo_path, mining_path}) {
    std::filesystem::remove(azookey::learning::EncryptedPathFor(path), ec);
  }
}

// The persona follows a forget of the kana channel, as it follows a reset.
TEST_F(DispatcherTest, ForgettingALearningPairRefreshesThePersona) {
  EnableEventPrivacy(dispatcher);
  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = "します";
  commit.chosen = {"します", "します", 1.0, "model"};
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(755, ipc::MessageType::CommitObservation,
                                          ipc::BuildCommitObservationRequest(commit))));
  engine.RefreshPersona();
  ASSERT_EQ(engine.CurrentPersona()->persona.sample_count, 1u);

  ipc::ForgetLearningEntryRequest forget;
  forget.store = "learning";
  forget.reading = "します";
  forget.surface = "します";
  ASSERT_TRUE(dispatcher.Dispatch(MakeReq(756, ipc::MessageType::ForgetLearningEntry,
                                          ipc::BuildForgetLearningEntryRequest(forget))));
  EXPECT_EQ(engine.CurrentPersona()->persona.sample_count, 0u);
  RemoveLearningFiles(learning_path);
}

// Without a settings store there is no AI consent at all.
TEST_F(DispatcherTest, DetectAnomaliesWithoutSettingsSendsNothing) {
  unsigned calls = 0;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string&, const auto*, auto) {
        ++calls;
        return azookey::host::AiHttpResponse{};
      });
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config);
  ipc::DetectAnomaliesRequest request;
  request.text = "今日は晴れでした。";
  request.secure = false;
  request.learning_allowed = true;
  const auto response = handler.Dispatch(
      MakeReq(770, ipc::MessageType::DetectAnomalies, ipc::BuildDetectAnomaliesRequest(request)));
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(ipc::ParseDetectAnomaliesResponse(response->payload_json)->error,
            std::optional<std::string>("unsupported"));
  EXPECT_EQ(calls, 0u);
}

// proofread-view-spec §2 (DEV-1532): the remote AI backend finds the spans,
// the Host places them; privacy and a missing backend are refused explicitly.
TEST_F(DispatcherTest, DetectAnomaliesPlacesTheBackendFindingsAndHonorsPrivacy) {
  const auto settings_path = temp_directory.File("azookey_detect_anomalies_settings.json");
  {
    std::ofstream file(settings_path);
    file
        << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})";
  }
  azookey::host::SettingsStore settings(settings_path);
  settings.Load();
  std::string sent;
  std::string content = R"({"result":"[]"})";
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string& body, const auto*, auto) {
        sent = body;
        ipc::json::Object message{{"content", content}};
        ipc::json::Object choice{{"message", std::move(message)}, {"finish_reason", "stop"}};
        ipc::json::Array choices;
        choices.emplace_back(std::move(choice));
        return azookey::host::AiHttpResponse{
            200, ipc::json::Stringify(ipc::json::Object{{"choices", std::move(choices)}})};
      });
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config, &settings);
  const auto detect = [&](uint64_t id, const ipc::DetectAnomaliesRequest& request) {
    const auto response = handler.Dispatch(
        MakeReq(id, ipc::MessageType::DetectAnomalies, ipc::BuildDetectAnomaliesRequest(request)));
    EXPECT_TRUE(response.has_value());
    return response ? ipc::ParseDetectAnomaliesResponse(response->payload_json) : std::nullopt;
  };
  ipc::DetectAnomaliesRequest request;
  request.text = "今日は晴れでした。";
  request.secure = false;
  request.learning_allowed = true;
  ipc::json::Array findings;
  findings.emplace_back(ipc::json::Object{{"quote", "晴れでした"},
                                          {"reason", "時制が合わない"},
                                          {"suggestions", ipc::json::Array{"晴れです"}},
                                          {"confidence", 0.9}});
  content = ipc::json::Stringify(
      ipc::json::Object{{"result", ipc::json::Stringify(ipc::json::Value(std::move(findings)))}});

  const auto found = detect(760, request);
  ASSERT_TRUE(found.has_value());
  EXPECT_TRUE(found->ok) << found->error.value_or("");
  ASSERT_EQ(found->findings.size(), 1u);
  EXPECT_EQ(found->findings[0].start, 3u);
  EXPECT_EQ(found->findings[0].length, 5u);
  EXPECT_EQ(found->findings[0].suggestions, std::vector<std::string>{"晴れです"});
  EXPECT_NE(sent.find("今日は晴れでした"), std::string::npos);

  // A result that is not a findings array is a backend failure, not "none".
  content = R"({"result":"looks fine"})";
  const auto garbled = detect(761, request);
  ASSERT_TRUE(garbled.has_value());
  EXPECT_FALSE(garbled->ok);
  EXPECT_EQ(garbled->error, std::optional<std::string>("backend_failed"));

  // Text from a secure or learning-disallowed context is never sent.
  sent.clear();
  auto secure = request;
  secure.secure = true;
  const auto blocked = detect(762, secure);
  ASSERT_TRUE(blocked.has_value());
  EXPECT_EQ(blocked->error, std::optional<std::string>("blocked"));
  auto not_allowed = request;
  not_allowed.learning_allowed = false;
  EXPECT_EQ(detect(763, not_allowed)->error, std::optional<std::string>("blocked"));
  EXPECT_TRUE(sent.empty());

  // Without a configured backend the answer is "unsupported".
  {
    std::ofstream file(settings_path, std::ios::trunc);
    file << R"({"aiBackend":"none"})";
  }
  settings.Reload();
  const auto unsupported = detect(764, request);
  ASSERT_TRUE(unsupported.has_value());
  EXPECT_EQ(unsupported->error, std::optional<std::string>("unsupported"));
  EXPECT_TRUE(sent.empty());

  const auto invalid = handler.Dispatch(MakeReq(765, ipc::MessageType::DetectAnomalies, "{}"));
  ASSERT_TRUE(invalid.has_value());
  EXPECT_EQ(ipc::ParseDetectAnomaliesResponse(invalid->payload_json)->error,
            std::optional<std::string>("invalid_request"));

  // An openai backend without an API key is a setting to make, not a failure.
  {
    std::ofstream file(settings_path, std::ios::trunc);
    file << R"({"aiBackend":"openai","privacy":{"externalAiConsent":true}})";
  }
  settings.Reload();
  EXPECT_EQ(detect(766, request)->error, std::optional<std::string>("unsupported"));
  EXPECT_TRUE(sent.empty());

  // The Host's own privacy setting blocks the text before any backend sees it.
  {
    std::ofstream file(settings_path, std::ios::trunc);
    file << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder",)"
            R"("privacy":{"mode":"private"}})";
  }
  settings.Reload();
  EXPECT_EQ(detect(767, request)->error, std::optional<std::string>("blocked"));
  EXPECT_TRUE(sent.empty());

  // Without AI consent (ai off, or external off with openai and a key), nothing
  // is sent and the answer is "unsupported".
  for (
      const auto* privacy :
      {R"("privacy":{"mode":"custom","externalAiConsent":true,"custom":{"learning":true,"aiCandidate":false}})",
       R"("privacy":{"mode":"custom","externalAiConsent":true,"custom":{"learning":true,"aiCandidate":true,"externalAi":false}})"}) {
    {
      std::ofstream file(settings_path, std::ios::trunc);
      file << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder",)" << privacy << "}";
    }
    settings.Reload();
    const auto refused = detect(769, request);
    ASSERT_TRUE(refused.has_value()) << privacy;
    EXPECT_EQ(refused->error, std::optional<std::string>("unsupported")) << privacy;
    EXPECT_TRUE(sent.empty()) << privacy;
  }

  // A request canceled before it runs gets no reply.
  {
    std::ofstream file(settings_path, std::ios::trunc);
    file
        << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})";
  }
  settings.Reload();
  scheduler.Cancel(768);
  EXPECT_FALSE(handler.Dispatch(
      MakeReq(768, ipc::MessageType::DetectAnomalies, ipc::BuildDetectAnomaliesRequest(request))));
  std::remove(settings_path.c_str());
}

// host-availability-spec section 8.5.3 (DEV-2082): SafeMode answers "blocked"
// before any backend, both when its overrides reach the settings and when a
// startup entry whose reload lost the flag leaves only the engine in SafeMode.
TEST_F(DispatcherTest, DetectAnomaliesIsBlockedInSafeMode) {
  const auto settings_path =
      temp_directory.File("azookey_detect_anomalies_safe_mode_settings.json");
  const auto write_settings = [&](const char* json) {
    std::ofstream file(settings_path, std::ios::trunc);
    file << json;
  };
  write_settings(R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder",)"
                 R"("safeMode":{"enabled":true}})");
  azookey::host::SettingsStore settings(settings_path);
  settings.Load();
  unsigned calls = 0;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string&, const auto*, auto) {
        ++calls;
        return azookey::host::AiHttpResponse{
            200, R"({"choices":[{"message":{"content":"{\"result\":\"[]\"}"}}]})"};
      });
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config, &settings);
  ipc::DetectAnomaliesRequest request;
  request.text = "今日は晴れでした。";
  request.secure = false;
  request.learning_allowed = true;
  const auto detect = [&](uint64_t id) {
    const auto response = handler.Dispatch(
        MakeReq(id, ipc::MessageType::DetectAnomalies, ipc::BuildDetectAnomaliesRequest(request)));
    EXPECT_TRUE(response.has_value());
    return response ? ipc::ParseDetectAnomaliesResponse(response->payload_json) : std::nullopt;
  };
  ASSERT_NE(engine.health_state(), azookey::host::HealthState::SafeMode);
  const auto overridden = detect(771);
  ASSERT_TRUE(overridden.has_value());
  EXPECT_EQ(overridden->error, std::optional<std::string>("blocked"));
  EXPECT_EQ(calls, 0u);

  write_settings(
      R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})");
  settings.Reload();
  const auto sent = detect(772);
  ASSERT_TRUE(sent.has_value());
  EXPECT_TRUE(sent->ok) << sent->error.value_or("");
  ASSERT_EQ(calls, 1u);

  engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
  ASSERT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);
  const auto engine_only = detect(773);
  ASSERT_TRUE(engine_only.has_value());
  EXPECT_EQ(engine_only->error, std::optional<std::string>("blocked"));
  EXPECT_EQ(calls, 1u);
  std::remove(settings_path.c_str());
}

// M16 (ai-backend-spec section 4.1, DEV-1963): the Host normalizes the request
// to task=Transform, and the request's flags, the Host's privacy setting and
// its AI settings must all allow the selection out before any backend sees it.
TEST_F(DispatcherTest, TransformSelectedTextGatesPrivacyBeforeAnyBackend) {
  const auto settings_path = temp_directory.File("azookey_transform_selected_text_settings.json");
  const auto write_settings = [&](const char* json) {
    std::ofstream file(settings_path, std::ios::trunc);
    file << json;
  };
  write_settings(
      R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})");
  azookey::host::SettingsStore settings(settings_path);
  settings.Load();
  unsigned calls = 0;
  unsigned status = 200;
  std::string sent;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string& body, const auto*, auto) {
        ++calls;
        sent = body;
        ipc::json::Object message{{"content", R"({"result":"おはようございます。"})"}};
        ipc::json::Object choice{{"message", std::move(message)}, {"finish_reason", "stop"}};
        ipc::json::Array choices;
        choices.emplace_back(std::move(choice));
        return azookey::host::AiHttpResponse{
            status, ipc::json::Stringify(ipc::json::Object{{"choices", std::move(choices)}})};
      });
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config, &settings);
  const auto transform = [&](uint64_t id, const ipc::TransformSelectedTextRequest& request) {
    const auto response =
        handler.Dispatch(MakeReq(id, ipc::MessageType::TransformSelectedText,
                                 ipc::BuildTransformSelectedTextRequest(request)));
    EXPECT_TRUE(response.has_value());
    if (response) EXPECT_EQ(response->type, ipc::MessageType::TransformSelectedText);
    return response ? ipc::ParseTransformSelectedTextResponse(response->payload_json)
                    : std::nullopt;
  };
  ipc::TransformSelectedTextRequest request;
  request.mode = "free";
  request.prompt = "日本語に翻訳";
  request.selection = "Good morning.";
  request.secure = false;
  request.ai_allowed = request.external_ai_allowed = true;

  const auto done = transform(780, request);
  ASSERT_TRUE(done.has_value());
  EXPECT_EQ(done->result, "おはようございます。");
  EXPECT_FALSE(done->error_class.has_value());
  EXPECT_EQ(calls, 1u);
  EXPECT_NE(sent.find("Good morning."), std::string::npos);
  EXPECT_NE(sent.find("日本語に翻訳"), std::string::npos);

  // Each refusal reaches neither backend.
  const auto refused = [&](uint64_t id, const ipc::TransformSelectedTextRequest& refused_request,
                           const char* expected) {
    const auto before = calls;
    const auto response = transform(id, refused_request);
    ASSERT_TRUE(response.has_value()) << expected;
    EXPECT_TRUE(response->result.empty()) << expected;
    EXPECT_EQ(response->error_class, std::optional<std::string>(expected));
    EXPECT_EQ(calls, before) << expected;
  };
  auto secure = request;
  secure.secure = true;
  refused(781, secure, "BlockedBySecure");
  auto no_ai = request;
  no_ai.ai_allowed = no_ai.external_ai_allowed = false;
  refused(782, no_ai, "BlockedBySecure");
  // Without external AI the request falls to the local path, which does not
  // transform a selection.
  auto local = request;
  local.external_ai_allowed = false;
  refused(783, local, "Disabled");
  auto local_backend = request;
  local_backend.ai_backend = "local-zenzai";
  refused(784, local_backend, "Disabled");
  auto none = request;
  none.ai_backend = "none";
  refused(785, none, "Disabled");
  // A request without the flags is secure.
  {
    const auto before = calls;
    const auto response =
        handler.Dispatch(MakeReq(786, ipc::MessageType::TransformSelectedText,
                                 R"({"mode":"free","prompt":"x","selection":"Good morning."})"));
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(ipc::ParseTransformSelectedTextResponse(response->payload_json)->error_class,
              std::optional<std::string>("BlockedBySecure"));
    EXPECT_EQ(calls, before);
  }

  status = 401;
  const auto auth = transform(787, request);
  ASSERT_TRUE(auth.has_value());
  EXPECT_TRUE(auth->result.empty());
  EXPECT_EQ(auth->error_class, std::optional<std::string>("Auth"));
  status = 200;

  // The Host's own secure setting, and settings that refuse external AI.
  for (const auto [json, expected] :
       {std::pair{R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder",)"
                  R"("privacy":{"mode":"secure"}})",
                  "BlockedBySecure"},
        std::pair{R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder",)"
                  R"("privacy":{"mode":"private","externalAiConsent":true}})",
                  "Disabled"}}) {
    write_settings(json);
    settings.Reload();
    const auto before = calls;
    const auto response = transform(788, request);
    ASSERT_TRUE(response.has_value()) << json;
    EXPECT_EQ(response->error_class, std::optional<std::string>(expected)) << json;
    EXPECT_TRUE(response->result.empty()) << json;
    EXPECT_EQ(calls, before) << json;
  }
  // An unreadable settings file keeps the last good AI settings but resolves
  // privacy to secure (privacy-and-secure-input-spec section 5.1): only the
  // Host's own secure check stops the selection here.
  write_settings(
      R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})");
  settings.Reload();
  write_settings("{not json");
  settings.Reload();
  {
    const auto before = calls;
    const auto response = transform(793, request);
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->error_class, std::optional<std::string>("BlockedBySecure"));
    EXPECT_TRUE(response->result.empty());
    EXPECT_EQ(calls, before);
  }
  write_settings(
      R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})");
  settings.Reload();

  const auto invalid =
      handler.Dispatch(MakeReq(789, ipc::MessageType::TransformSelectedText, "{}"));
  ASSERT_TRUE(invalid.has_value());
  EXPECT_EQ(ipc::ParseTransformSelectedTextResponse(invalid->payload_json)->error,
            std::optional<std::string>(ipc::kTransformErrorInvalidRequest));

  // A request canceled before it runs gets no reply.
  const auto before_cancel = calls;
  scheduler.Cancel(790);
  EXPECT_FALSE(handler.Dispatch(MakeReq(790, ipc::MessageType::TransformSelectedText,
                                        ipc::BuildTransformSelectedTextRequest(request))));
  EXPECT_EQ(calls, before_cancel);
  std::remove(settings_path.c_str());
}

// Without a settings store there is no AI consent, and before the handshake
// the selection is refused with a typed reply rather than silence.
TEST_F(DispatcherTest, TransformSelectedTextWithoutSettingsOrHandshakeSendsNothing) {
  unsigned calls = 0;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string&, const auto*, auto) {
        ++calls;
        return azookey::host::AiHttpResponse{};
      });
  ipc::TransformSelectedTextRequest request;
  request.mode = "free";
  request.selection = "Good morning.";
  request.secure = false;
  request.ai_allowed = request.external_ai_allowed = true;
  const auto payload = ipc::BuildTransformSelectedTextRequest(request);
  azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config);
  const auto response =
      handler.Dispatch(MakeReq(791, ipc::MessageType::TransformSelectedText, payload));
  ASSERT_TRUE(response.has_value());
  EXPECT_EQ(ipc::ParseTransformSelectedTextResponse(response->payload_json)->error_class,
            std::optional<std::string>("BlockedBySecure"));

  config.handshake_token = "expected-token";
  azookey::host::Dispatcher token_handler(&engine, &scheduler, &user_dict, config);
  const auto unauthenticated =
      token_handler.Dispatch(MakeReq(792, ipc::MessageType::TransformSelectedText, payload));
  ASSERT_TRUE(unauthenticated.has_value());
  EXPECT_EQ(unauthenticated->type, ipc::MessageType::TransformSelectedText);
  EXPECT_EQ(ipc::ParseTransformSelectedTextResponse(unauthenticated->payload_json)->error,
            std::optional<std::string>(ipc::kTransformErrorNotAuthenticated));
  EXPECT_EQ(calls, 0u);
}

// host-availability-spec section 8.5.3: SafeMode stops AI by the engine's
// state, even when the settings carry no overrides (a save that raced the
// startup reload) and the request names a backend. A refusal before the
// backend is answered even for a canceled request, and logs no text.
TEST_F(DispatcherTest, TransformSelectedTextIsRefusedInSafeMode) {
  const auto directory = std::filesystem::path(temp_directory.File("transform_safe_mode_logs"));
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { RemovePathNoThrow(path); }
  } cleanup{directory};
  const auto settings_path = temp_directory.File("azookey_transform_safe_mode_settings.json");
  {
    std::ofstream file(settings_path);
    file << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder"})";
  }
  azookey::host::SettingsStore settings(settings_path);
  settings.Load();
  unsigned calls = 0;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string&, const auto*, auto) {
        ++calls;
        return azookey::host::AiHttpResponse{
            200, R"({"choices":[{"message":{"content":"{\"result\":\"変換\"}"}}]})"};
      });
  ipc::TransformSelectedTextRequest request;
  request.mode = "free";
  request.prompt = "prompt-marker-text";
  request.selection = "selection-marker-text";
  request.secure = false;
  request.ai_allowed = request.external_ai_allowed = true;
  request.ai_backend = "openai";
  engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
  ASSERT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);
  {
    azookey::logging::RuntimeLoggerOptions options;
    options.enabled = true;
    options.component = "host";
    options.logs_directory = directory;
    azookey::logging::RuntimeLogger logger(options);
    azookey::host::Dispatcher handler(&engine, &scheduler, &user_dict, config, &settings, nullptr,
                                      &logger);
    for (const bool canceled : {false, true}) {
      const uint64_t id = canceled ? 798 : 797;
      if (canceled) scheduler.Cancel(id);
      const auto response =
          handler.Dispatch(MakeReq(id, ipc::MessageType::TransformSelectedText,
                                   ipc::BuildTransformSelectedTextRequest(request)));
      ASSERT_TRUE(response.has_value()) << canceled;
      const auto parsed = ipc::ParseTransformSelectedTextResponse(response->payload_json);
      ASSERT_TRUE(parsed.has_value()) << canceled;
      EXPECT_EQ(parsed->error, std::optional<std::string>(ipc::kTransformErrorSafeMode));
      EXPECT_FALSE(parsed->error_class.has_value());
      EXPECT_TRUE(parsed->result.empty());
    }
  }
  EXPECT_EQ(calls, 0u);
  std::string log_text;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path());
    log_text.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(log_text.find("\"result\":\"safe_mode\""), std::string::npos);
  EXPECT_EQ(log_text.find("selection-marker-text"), std::string::npos);
  EXPECT_EQ(log_text.find("prompt-marker-text"), std::string::npos);
  std::remove(settings_path.c_str());
}

// privacy-and-secure-input-spec section 8: the selection, the instruction and
// the result never reach the runtime log, on the secure stop, on a backend
// failure or on success; the failure line carries only fixed values.
TEST_F(DispatcherTest, TransformSelectedTextNeverLogsTheText) {
  const auto directory = std::filesystem::path(temp_directory.File("transform_logs"));
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { RemovePathNoThrow(path); }
  } cleanup{directory};
  const auto settings_path = temp_directory.File("azookey_transform_log_settings.json");
  {
    std::ofstream file(settings_path);
    file
        << R"({"aiBackend":"openai","openAiApiKey":"test-only-placeholder","privacy":{"externalAiConsent":true}})";
  }
  azookey::host::SettingsStore settings(settings_path);
  settings.Load();
  unsigned status = 401;
  auto config = DefaultDispatcherConfig();
  config.ai_backend = std::make_shared<azookey::host::AiBackend>(
      [&](const auto&, const std::string&, const auto*, auto) {
        ipc::json::Object message{{"content", R"({"result":"result-marker-text"})"}};
        ipc::json::Object choice{{"message", std::move(message)}, {"finish_reason", "stop"}};
        ipc::json::Array choices;
        choices.emplace_back(std::move(choice));
        return azookey::host::AiHttpResponse{
            status, ipc::json::Stringify(ipc::json::Object{{"choices", std::move(choices)}})};
      });
  std::string responses;
  {
    azookey::logging::RuntimeLoggerOptions options;
    options.enabled = true;
    options.component = "host";
    options.logs_directory = directory;
    azookey::logging::RuntimeLogger logger(options);
    azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, config, &settings, nullptr,
                                     &logger);
    ipc::TransformSelectedTextRequest request;
    request.mode = "free";
    request.prompt = "prompt-marker-text";
    request.selection = "selection-marker-text";
    request.context = "context-marker-text";
    request.ai_allowed = request.external_ai_allowed = true;
    // secure (the default), then a backend failure, then success.
    uint64_t id = 794;
    for (const bool secure : {true, false, false}) {
      request.secure = secure;
      const auto response =
          target.Dispatch(MakeReq(id++, ipc::MessageType::TransformSelectedText,
                                  ipc::BuildTransformSelectedTextRequest(request)));
      ASSERT_TRUE(response.has_value());
      responses += response->payload_json;
      if (!secure) status = 200;
    }
  }
  EXPECT_NE(responses.find("result-marker-text"), std::string::npos);
  std::string log_text;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream input(entry.path());
    log_text.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  }
  EXPECT_NE(log_text.find("\"event\":\"transform_selected_text_failed\""), std::string::npos);
  EXPECT_NE(log_text.find("\"result\":\"blocked\""), std::string::npos);
  EXPECT_NE(log_text.find("\"result\":\"error\""), std::string::npos);
  for (const char* marker : {"selection-marker-text", "prompt-marker-text", "context-marker-text",
                             "result-marker-text"}) {
    EXPECT_EQ(log_text.find(marker), std::string::npos) << marker;
  }
  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, LearningDataListsAndForgetsTheEnglishChannel) {
  const std::filesystem::path english_path =
      temp_directory.File("azookey_dispatcher_test_english.tsv");
  RemoveLearningFiles(english_path);
  azookey::learning::LearningStore english(english_path, &azookey::learning::test::Crypto());
  english.Observe("apple", "Apple Inc.", 0.8, 1'700'000'000);
  engine.SetEnglishLearningStore(&english);

  ipc::ListLearningEntriesRequest list;
  list.store = "learning";
  auto reply = SendLearningData(dispatcher, 730, ipc::MessageType::ListLearningEntries,
                                ipc::BuildListLearningEntriesRequest(list));
  const auto listed = ipc::ParseListLearningEntriesResponse(reply->payload_json);
  ASSERT_TRUE(listed && listed->ok);
  ASSERT_EQ(listed->total, 1u);
  EXPECT_EQ(listed->entries[0].channel, "english");

  ipc::ForgetLearningEntryRequest forget;
  forget.store = "learning";
  forget.id = listed->entries[0].id;
  reply = SendLearningData(dispatcher, 731, ipc::MessageType::ForgetLearningEntry,
                           ipc::BuildForgetLearningEntryRequest(forget));
  const auto forgot = ipc::ParseForgetLearningEntryResponse(reply->payload_json);
  ASSERT_TRUE(forgot && forgot->ok);
  EXPECT_TRUE(forgot->removed);
  EXPECT_DOUBLE_EQ(english.Score("apple", "Apple Inc.", 1'700'000'000), 0.0);
  engine.SetEnglishLearningStore(nullptr);
  RemoveLearningFiles(english_path);

  // The pair form addresses the kana channel only.
  forget = {};
  forget.store = "typo";
  forget.reading = "あ";
  forget.surface = "亜";
  reply = SendLearningData(dispatcher, 732, ipc::MessageType::ForgetLearningEntry,
                           ipc::BuildForgetLearningEntryRequest(forget));
  const auto rejected = ipc::ParseForgetLearningEntryResponse(reply->payload_json);
  ASSERT_TRUE(rejected);
  EXPECT_FALSE(rejected->ok);
}

TEST_F(DispatcherTest, LearningDataExportImportRestoresContentUnderEachPolicy) {
  azookey::learning::test::TestByteCrypto backup_crypto;
  engine.SetBackupCrypto(&backup_crypto);
  constexpr uint64_t kWhen = 1'700'000'000;
  store.Observe("にほん", "日本", 0.8, kWhen);
  store.Observe("にほん", "日本", 0.8, kWhen);
  const auto original = store.Rows("にほん", "日本")->at("");

  const auto dir = FreshBackupDirectory(temp_directory, "azookey_dispatcher_backup_policies");
  ipc::ExportLearningDataRequest export_request;
  export_request.stores = {"learning"};
  export_request.destination_path = azookey::core::PathToUtf8(dir / "backup.zip");
  auto reply = SendLearningData(dispatcher, 740, ipc::MessageType::ExportLearningData,
                                ipc::BuildExportLearningDataRequest(export_request));
  const auto exported = ipc::ParseExportLearningDataResponse(reply->payload_json);
  ASSERT_TRUE(exported);
  ASSERT_EQ(exported->status, "success") << exported->error.value_or("");

  const auto import_with = [&](const char* policy, uint64_t id) {
    ipc::ImportLearningDataRequest request;
    request.source_path = export_request.destination_path;
    request.stores = {"learning"};
    request.conflict_resolution = policy;
    const auto response = SendLearningData(dispatcher, id, ipc::MessageType::ImportLearningData,
                                           ipc::BuildImportLearningDataRequest(request));
    return ipc::ParseImportLearningDataResponse(response->payload_json);
  };

  // Round trip: forget, import, and every column comes back.
  store.Forget("にほん", "日本");
  auto imported = import_with("merge", 741);
  ASSERT_TRUE(imported);
  ASSERT_EQ(imported->status, "success") << imported->error.value_or("");
  const auto restored = store.Rows("にほん", "日本")->at("");
  EXPECT_DOUBLE_EQ(restored.weight, original.weight);
  EXPECT_EQ(restored.commit_count, original.commit_count);
  EXPECT_EQ(restored.last_updated_epoch_sec, original.last_updated_epoch_sec);

  // merge adds, overwrite replaces, keep_both keeps the local row.
  imported = import_with("merge", 742);
  ASSERT_TRUE(imported);
  EXPECT_EQ(imported->conflict_counts.at("learning"), 1u);
  EXPECT_DOUBLE_EQ(store.Rows("にほん", "日本")->at("").weight, original.weight * 2);
  imported = import_with("overwrite", 743);
  ASSERT_TRUE(imported);
  EXPECT_DOUBLE_EQ(store.Rows("にほん", "日本")->at("").weight, original.weight);
  store.Observe("にほん", "日本", 0.8, kWhen);
  imported = import_with("keep_both", 744);
  ASSERT_TRUE(imported);
  EXPECT_EQ(imported->skipped_counts.at("learning"), 1u);
  EXPECT_DOUBLE_EQ(store.Rows("にほん", "日本")->at("").weight, original.weight + 0.8);
  std::filesystem::remove_all(dir);
}

TEST_F(DispatcherTest, LearningDataImportRejectsBadArchivesWithoutCrashing) {
  const auto dir = FreshBackupDirectory(temp_directory, "azookey_dispatcher_bad_backups");
  const auto import_from = [&](const std::filesystem::path& path, uint64_t id) {
    ipc::ImportLearningDataRequest request;
    request.source_path = azookey::core::PathToUtf8(path);
    request.stores = {"learning"};
    const auto response = SendLearningData(dispatcher, id, ipc::MessageType::ImportLearningData,
                                           ipc::BuildImportLearningDataRequest(request));
    return ipc::ParseImportLearningDataResponse(response->payload_json);
  };
  {
    std::ofstream out(dir / "garbage.zip", std::ios::binary);
    out << "PK not really a zip";
  }
  auto result = import_from(dir / "garbage.zip", 750);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->status, "error");
  EXPECT_EQ(result->error, "not_archive");
  result = import_from(dir / "missing.zip", 751);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, "source_missing");
  result = import_from(dir / ".." / "escape.zip", 752);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->error, "invalid_path");
  EXPECT_EQ(store.size(), 0u);
  std::filesystem::remove_all(dir);
}

TEST_F(DispatcherTest, ForgettingReachesPairsOnlyInTheLegacyFile) {
  RemoveLearningFiles(learning_path);
  // Learned before v2: the pair is only in the M7 file.
  ASSERT_TRUE(azookey::learning::WriteProtectedText(learning_path, "にほん\t日本\t1 100\n",
                                                    azookey::learning::test::Crypto()));
  ipc::ForgetLearningEntryRequest forget;
  forget.store = "learning";
  forget.reading = "にほん";
  forget.surface = "日本";
  auto reply = SendLearningData(dispatcher, 760, ipc::MessageType::ForgetLearningEntry,
                                ipc::BuildForgetLearningEntryRequest(forget));
  auto forgot = ipc::ParseForgetLearningEntryResponse(reply->payload_json);
  ASSERT_TRUE(forgot && forgot->ok);
  EXPECT_TRUE(forgot->removed);
  std::string legacy;
  ASSERT_EQ(azookey::learning::ReadProtectedText(learning_path, azookey::learning::test::Crypto(),
                                                 legacy),
            azookey::learning::ProtectedFileSource::Encrypted);
  EXPECT_EQ(legacy.find("日本"), std::string::npos);

  // An unreadable M7 file fails the forget instead of claiming success.
  {
    std::ofstream out(azookey::learning::EncryptedPathFor(learning_path),
                      std::ios::binary | std::ios::trunc);
    out << "undecipherable";
  }
  ASSERT_TRUE(engine.CommitObservation("にほん", "日本", 1'700'000'000));
  reply = SendLearningData(dispatcher, 761, ipc::MessageType::ForgetLearningEntry,
                           ipc::BuildForgetLearningEntryRequest(forget));
  forgot = ipc::ParseForgetLearningEntryResponse(reply->payload_json);
  ASSERT_TRUE(forgot);
  EXPECT_FALSE(forgot->ok);
  EXPECT_EQ(forgot->error, "save_failed");
  RemoveLearningFiles(learning_path);
}

TEST_F(DispatcherTest, ForgetAfterAPlaintextMigrationPreservesTheMigrationBackup) {
  using namespace azookey::learning;
  const std::string legacy = "にほん\t日本\t2 1999999000\n";
  WriteAllBytes(learning_path, legacy);
  ASSERT_TRUE(store.Load());
  ASSERT_TRUE(store.Save());
  const auto backup = WithSuffix(learning_path, ".bak");
  ASSERT_FALSE(std::filesystem::exists(learning_path));
  ASSERT_FALSE(std::filesystem::exists(EncryptedPathFor(learning_path)));
  ASSERT_EQ(ReadAllBytes(backup), legacy);

  ipc::ForgetLearningEntryRequest forget;
  forget.store = "learning";
  forget.reading = "にほん";
  forget.surface = "日本";
  const auto reply = SendLearningData(dispatcher, 760, ipc::MessageType::ForgetLearningEntry,
                                      ipc::BuildForgetLearningEntryRequest(forget));
  ASSERT_TRUE(reply);
  const auto result = ipc::ParseForgetLearningEntryResponse(reply->payload_json);
  ASSERT_TRUE(result);
  EXPECT_TRUE(result->ok) << result->error.value_or("");
  EXPECT_TRUE(result->removed);
  EXPECT_EQ(ReadAllBytes(backup), legacy);
}

// DEV-1584: confirming an English new word adds it to the English dictionary;
// rejecting one does not, and the reply does not depend on the dictionary.
// DEV-1596: rejecting a confirmed one takes back what its confirmation added.
TEST_F(DispatcherTest, ConfirmedEnglishNewWordJoinsTheEnglishDictionary) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_english_m36"));
  RemovePathNoThrow(dir);
  std::filesystem::create_directories(dir);
  const auto tsv = dir / "english-words.tsv";
  std::ofstream(tsv, std::ios::binary) << "apple\t50\n";
  auto config = engine.config();
  config.english.dictionary_enabled = true;
  config.english.dictionary_path = tsv.string();
  engine.ApplyConfig(config);

  const auto auto_word_path = (dir / "auto_words.tsv").string();
  azookey::learning::AutoWordStore auto_words(auto_word_path, &azookey::learning::test::Crypto());
  auto_words.Observe("Kotlin", "ことりん", 1'700'000'000ULL, 3, false);
  auto_words.Observe("Swift", "すいふと", 1'700'000'000ULL, 3, false);
  azookey::host::Dispatcher approval(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                     nullptr, &auto_words);

  const auto resolve = [&](uint64_t id, const char* surface, const char* reading,
                           const char* action) {
    ipc::ResolveNewWordRequest request;
    request.surface = surface;
    request.reading = reading;
    request.action = action;
    const auto response = approval.Dispatch(
        MakeReq(id, ipc::MessageType::ResolveNewWord, ipc::BuildResolveNewWordRequest(request)));
    EXPECT_TRUE(response.has_value());
    const auto parsed =
        response ? ipc::ParseResolveNewWordResponse(response->payload_json) : std::nullopt;
    EXPECT_TRUE(parsed && parsed->ok && parsed->changed);
  };
  resolve(90, "Kotlin", "ことりん", "confirm");
  resolve(91, "Swift", "すいふと", "reject");

  azookey::host::EnglishDictionaryStore reread(tsv);
  const auto kotlin = reread.Lookup("kotlin");
  ASSERT_EQ(kotlin.size(), 1u);
  EXPECT_EQ(kotlin[0].surface, "Kotlin");
  EXPECT_EQ(kotlin[0].frequency, 1u);
  EXPECT_TRUE(reread.Lookup("swift").empty());

  // DEV-1596: rejecting the confirmed word takes it back out.
  resolve(92, "Kotlin", "ことりん", "reject");
  EXPECT_TRUE(azookey::host::EnglishDictionaryStore(tsv).Lookup("kotlin").empty());
  EXPECT_EQ(azookey::host::EnglishDictionaryStore(tsv).Lookup("apple").size(), 1u);

  config.english.dictionary_enabled = false;
  engine.ApplyConfig(config);
  RemovePathNoThrow(dir);
}

// DEV-1734 (legacy-parity-spec section 5.4): the candidate window weighs the
// other reading of an ambiguous "nn" + vowel.
namespace {

// Model-source candidates whose score depends on the reading, as Zenzai's
// normalized log probability would; the surface names the reading converted.
class ScoredReadingConverter final : public azookey::core::IConverter {
 public:
  std::vector<azookey::core::Candidate> Convert(const std::string& kana,
                                                const azookey::core::ConversionContext&) override {
    static const std::map<std::string, double> kScores = {
        {"ないぶげんにん", 0.60}, {"ないぶげんいん", 0.90}, {"さんにん", 0.80},
        {"さんいん", 0.83},       {"せんねん", 1.23},       {"せんえん", 1.34}};
    const auto found = kScores.find(kana);
    azookey::core::Candidate candidate{"model:" + kana, kana,
                                       found == kScores.end() ? 0.5 : found->second};
    candidate.source = azookey::core::CandidateSource::Model;
    return {candidate};
  }
  std::vector<azookey::core::Candidate> PredictNext(
      const std::string& kana, const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }
  std::vector<azookey::core::Candidate> Correct(
      const std::string& kana, const azookey::core::CorrectionHint&,
      const azookey::core::ConversionContext& context) override {
    return Convert(kana, context);
  }
  void Commit(const azookey::core::Candidate&, const azookey::core::ConversionContext&) override {}
  void Learn(const std::string&, const std::string&) override {}
};

ipc::Envelope AmbiguousQuery(uint64_t id, const std::string& reading,
                             std::vector<std::string> alternatives, bool live = false,
                             bool secure = false) {
  ipc::QueryCandidatesRequest q;
  q.reading = reading;
  q.live = live;
  q.secure = secure;
  q.alt_readings = std::move(alternatives);
  ipc::Envelope env;
  env.version = 1;
  env.request_id = id;
  env.type = ipc::MessageType::QueryCandidates;
  env.payload_json = ipc::BuildQueryCandidatesRequest(q);
  return env;
}

ipc::QueryCandidatesResponse DispatchAmbiguous(azookey::host::Dispatcher& dispatcher,
                                               const ipc::Envelope& env) {
  const auto resp = dispatcher.Dispatch(env);
  EXPECT_TRUE(resp.has_value());
  auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
  EXPECT_TRUE(parsed && !parsed->candidates.empty());
  return parsed.value_or(ipc::QueryCandidatesResponse{});
}

}  // namespace

TEST(AmbiguousReadingDispatchTest, ModelScoresChooseTheReadingTheWindowConverts) {
  azookey::host::InferenceEngine engine(std::make_unique<ScoredReadingConverter>(), nullptr, {});
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());

  // The other reading scores higher by more than the margin: its candidates,
  // and corrected_reading names it.
  auto chosen =
      DispatchAmbiguous(dispatcher, AmbiguousQuery(1, "ないぶげんにん", {"ないぶげんいん"}));
  EXPECT_EQ(chosen.corrected_reading, "ないぶげんいん");
  EXPECT_EQ(chosen.candidates.front().surface, "model:ないぶげんいん");

  // Within the margin the typed reading stays.
  auto near_tie = DispatchAmbiguous(dispatcher, AmbiguousQuery(2, "さんにん", {"さんいん"}));
  EXPECT_TRUE(near_tie.corrected_reading.empty());
  EXPECT_EQ(near_tie.candidates.front().surface, "model:さんにん");

  // Per-key (live) queries and an older TIP without alt_readings convert as typed.
  auto per_key =
      DispatchAmbiguous(dispatcher, AmbiguousQuery(3, "ないぶげんにん", {"ないぶげんいん"}, true));
  EXPECT_TRUE(per_key.corrected_reading.empty());
  EXPECT_EQ(per_key.candidates.front().surface, "model:ないぶげんにん");
  auto older = DispatchAmbiguous(dispatcher, AmbiguousQuery(4, "ないぶげんにん", {}));
  EXPECT_TRUE(older.corrected_reading.empty());
  EXPECT_EQ(older.candidates.front().surface, "model:ないぶげんにん");

  // An alternative longer than the reading is not one of its readings.
  auto longer = DispatchAmbiguous(dispatcher, AmbiguousQuery(5, "げんにん", {"ないぶげんいん"}));
  EXPECT_TRUE(longer.corrected_reading.empty());
}

// M66 (segment-editing-spec section 5.3): a first segment's request converts
// the typed reading even with alt_readings, where the other reading would win.
TEST(AmbiguousReadingDispatchTest, AFirstSegmentRequestKeepsTheTypedReading) {
  azookey::host::InferenceEngine engine(std::make_unique<ScoredReadingConverter>(), nullptr, {});
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());

  // Without the field the other reading wins (ModelScoresChoose... above).
  auto env = AmbiguousQuery(1, "ないぶげんにん", {"ないぶげんいん"});
  ASSERT_EQ(DispatchAmbiguous(dispatcher, env).corrected_reading, "ないぶげんいん");
  env.request_id = 2;
  auto request = ipc::ParseQueryCandidatesRequest(env.payload_json);
  ASSERT_TRUE(request);
  request->remaining_reading = "です";
  env.payload_json = ipc::BuildQueryCandidatesRequest(*request);
  const auto first = DispatchAmbiguous(dispatcher, env);
  EXPECT_TRUE(first.corrected_reading.empty());
  ASSERT_FALSE(first.candidates.empty());
  EXPECT_EQ(first.candidates.front().surface, "model:ないぶげんにん");
  EXPECT_TRUE(
      std::all_of(first.candidates.begin(), first.candidates.end(),
                  [](const ipc::CandidateField& c) { return c.reading == "ないぶげんにん"; }));
}

// A switch the user did not mean (sennenn to せんえん, as the real model does)
// still leaves the typed reading's first candidates in the window, after the
// chosen reading's candidates and with their own reading.
TEST(AmbiguousReadingDispatchTest, ASwitchKeepsTheTypedReadingsDictionaryWords) {
  azookey::host::InferenceEngine engine(std::make_unique<ScoredReadingConverter>(), nullptr, {});
  ASSERT_TRUE(engine.LoadDictionaryLayer(
      azookey::learning::LayerId::Sudachi,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "ambiguous" / "sudachi_lexicon.azdic", true));
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());

  const auto window = DispatchAmbiguous(dispatcher, AmbiguousQuery(1, "せんねん", {"せんえん"}));
  EXPECT_EQ(window.corrected_reading, "せんえん");
  ASSERT_FALSE(window.candidates.empty());
  EXPECT_EQ(window.candidates.front().reading, "せんえん");
  const auto typed_word =
      std::find_if(window.candidates.begin(), window.candidates.end(),
                   [](const ipc::CandidateField& c) { return c.surface == "千年"; });
  ASSERT_NE(typed_word, window.candidates.end());
  EXPECT_EQ(typed_word->reading, "せんねん");
  // Every candidate of the chosen reading comes first.
  EXPECT_TRUE(std::all_of(typed_word, window.candidates.end(),
                          [](const ipc::CandidateField& c) { return c.reading == "せんねん"; }));
  // With a model the typed reading's best words are mostly model candidates.
  EXPECT_TRUE(std::any_of(window.candidates.begin(), window.candidates.end(),
                          [](const ipc::CandidateField& c) {
                            return c.surface == "model:せんねん" && c.reading == "せんねん";
                          }));
  EXPECT_LE(
      std::count_if(window.candidates.begin(), window.candidates.end(),
                    [](const ipc::CandidateField& c) { return c.reading == "せんねん"; }),
      static_cast<std::ptrdiff_t>(azookey::host::InferenceEngine::kAmbiguousReadingTypedKept));
}

// typo-correction-learning-spec section 12.7 (DEV-2149): under rank the typed reading compared
// with another one gets no reading hypothesis, so a switch keeps the typed reading's own words
// and no switch leaves none either. A request without alt_readings still gets them.
TEST(AmbiguousReadingDispatchTest, AComparedTypedReadingGetsNoHypothesisWords) {
  ScopedTempDirectory temp;
  azookey::learning::TypoLearningStore typo(temp.File("typo.tsv"),
                                            &azookey::learning::test::Crypto());
  ASSERT_EQ(typo.Load(0).mode, azookey::learning::TypoLearningMode::V2);
  azookey::learning::UserDictionary dictionary(temp.File("user.json"),
                                               &azookey::learning::test::Crypto());
  ASSERT_TRUE(dictionary.Load());
  azookey::host::EngineConfig cfg;
  cfg.typo_correction_mode = "rank";
  azookey::host::InferenceEngine engine(std::make_unique<ScoredReadingConverter>(), nullptr, cfg);
  engine.SetTypoStore(&typo);
  engine.SetUserDictionary(&dictionary);
  // The words of the dakuten hypotheses of せんねん and さんにん.
  for (const auto& [word, ruby] : {std::pair{"前年", "ぜんねん"}, std::pair{"残忍", "ざんにん"}}) {
    azookey::learning::UserWord user_word;
    user_word.word = word;
    user_word.ruby = ruby;
    ASSERT_TRUE(engine.AddUserWord(user_word));
  }
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());
  const auto has = [](const ipc::QueryCandidatesResponse& window, const std::string& surface) {
    return std::any_of(window.candidates.begin(), window.candidates.end(),
                       [&](const ipc::CandidateField& c) { return c.surface == surface; });
  };

  const auto plain = DispatchAmbiguous(dispatcher, AmbiguousQuery(1, "さんにん", {}));
  ASSERT_TRUE(has(plain, "残忍"));

  const auto switched = DispatchAmbiguous(dispatcher, AmbiguousQuery(2, "せんねん", {"せんえん"}));
  EXPECT_EQ(switched.corrected_reading, "せんえん");
  EXPECT_FALSE(has(switched, "前年"));
  EXPECT_TRUE(std::all_of(switched.candidates.begin(), switched.candidates.end(),
                          [](const ipc::CandidateField& c) {
                            return c.reading == "せんえん" || c.reading == "せんねん";
                          }));

  const auto kept = DispatchAmbiguous(dispatcher, AmbiguousQuery(3, "さんにん", {"さんいん"}));
  EXPECT_TRUE(kept.corrected_reading.empty());
  EXPECT_FALSE(has(kept, "残忍"));
  EXPECT_TRUE(std::all_of(kept.candidates.begin(), kept.candidates.end(),
                          [](const ipc::CandidateField& c) { return c.reading == "さんにん"; }));
}

// A secure request is converted as typed: its TIP drops corrected_reading, so
// the window must not hold another reading's candidates.
TEST(AmbiguousReadingDispatchTest, SecureRequestsAreNotCompared) {
  azookey::host::InferenceEngine engine(std::make_unique<ScoredReadingConverter>(), nullptr, {});
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());
  const auto secure = DispatchAmbiguous(
      dispatcher, AmbiguousQuery(1, "ないぶげんにん", {"ないぶげんいん"}, false, true));
  EXPECT_TRUE(secure.corrected_reading.empty());
  ASSERT_EQ(secure.candidates.size(), 1u);
  EXPECT_EQ(secure.candidates.front().surface, "model:ないぶげんにん");
}

TEST_F(DispatcherTest, HostSecurePrivacySkipsNllForAlternativeReadings) {
  const auto settings_path = temp_directory.File("nll_alternative_privacy.json");
  azookey::host::SettingsStore nll_settings(settings_path);
  const auto load_privacy = [&](const char* settings_json) {
    std::ofstream(settings_path, std::ios::binary | std::ios::trunc) << settings_json;
    ASSERT_EQ(nll_settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  };
  load_privacy(R"({"privacy":{"mode":"normal"}})");

  const auto log_path = temp_directory.File("nll_alternative_privacy.jsonl");
  azookey::logging::RuntimeLoggerOptions log_options;
  log_options.enabled = true;
  log_options.component = "host";
  log_options.output_path = log_path;
  azookey::logging::RuntimeLogger logger(log_options);
  azookey::host::EngineConfig engine_config;
  engine_config.nll.enabled = true;
  azookey::host::InferenceEngine nll_engine(std::make_unique<ScoredReadingConverter>(), nullptr,
                                            engine_config, &logger);
  azookey::host::Dispatcher target(&nll_engine, &scheduler, nullptr, DefaultDispatcherConfig(),
                                   &nll_settings);
  int nll_entries = 0;
  nll_engine.SetNllContextObserverForTests(
      [&](const azookey::core::ConversionContext&) { ++nll_entries; });

  (void)DispatchAmbiguous(target, AmbiguousQuery(1, "げんにん", {"げんいん"}));
  ASSERT_EQ(nll_entries, 2);
  load_privacy(R"({"privacy":{"mode":"secure"}})");
  const auto secure_request = AmbiguousQuery(2, "げんにん", {"げんいん"});
  (void)DispatchAmbiguous(target, secure_request);
  EXPECT_EQ(nll_entries, 2);

  std::ifstream log(log_path);
  ASSERT_TRUE(log.is_open());
  int skips = 0;
  for (std::string line; std::getline(log, line);) {
    const auto record = ipc::json::Parse(line);
    ASSERT_TRUE(record);
    if (record->GetString("event") != "nll_rerank" ||
        record->GetUInt("request_id") != secure_request.request_id)
      continue;
    EXPECT_EQ(record->GetString("reason"), "secure_mode");
    if (record->GetString("reason") == "secure_mode") ++skips;
  }
  EXPECT_EQ(skips, 2);
}

// A typed conversion that ran out of time leaves no time for a second one: the
// other reading is not converted, so its dictionary word never joins.
TEST_F(DispatcherTest, ADeadlineOnTheTypedReadingSkipsTheOtherReading) {
  if (ProbeOnlyGgufUnsupportedWithRealLlama()) {
    GTEST_SKIP() << "The minimal GGUF fixture is probe-only; real llama.cpp "
                    "loads require a full model fixture.";
  }
  ASSERT_TRUE(engine.LoadDictionaryLayer(
      azookey::learning::LayerId::Sudachi,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "ambiguous" / "sudachi_lexicon.azdic", true));
  const std::string model_path = temp_directory.File("azookey_dispatcher_ambiguous_deadline.gguf");
  std::remove(model_path.c_str());
  WriteMinimalGguf(model_path);
  azookey::host::ModelLoadOptions options;
  options.path = model_path;
  EnableMockZenzaiCandidatesForTests(options);
  ASSERT_TRUE(engine.LoadModelWithResult(options).ok);

  // The mock runs out of time on じかんぎれ before its first beam step, which
  // leaves no model candidate; without the skip the window would append 原因.
  const auto window = DispatchAmbiguous(dispatcher, AmbiguousQuery(1, "じかんぎれ", {"げんいん"}));
  EXPECT_TRUE(window.corrected_reading.empty());
  for (const auto& candidate : window.candidates) EXPECT_NE(candidate.surface, "原因");
}

TEST_F(DispatcherTest, WithoutAModelTheWindowAppendsTheOtherReadingsDictionaryCandidates) {
  ASSERT_TRUE(engine.LoadDictionaryLayer(
      azookey::learning::LayerId::Sudachi,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "ambiguous" / "sudachi_lexicon.azdic", true));
  const auto surfaces = [](const ipc::QueryCandidatesResponse& response) {
    std::vector<std::string> out;
    for (const auto& c : response.candidates) out.push_back(c.surface);
    return out;
  };
  const auto typed = DispatchAmbiguous(dispatcher, AmbiguousQuery(1734, "げんにん", {}));
  const auto window = DispatchAmbiguous(dispatcher, AmbiguousQuery(1735, "げんにん", {"げんいん"}));
  // Nothing is chosen: the typed reading's candidates lead, unchanged, and the
  // other reading's dictionary word follows with its own reading.
  EXPECT_TRUE(window.corrected_reading.empty());
  auto expected = surfaces(typed);
  expected.push_back("原因");
  EXPECT_EQ(surfaces(window), expected);
  EXPECT_EQ(window.candidates.back().reading, "げんいん");
  // The other reading's non-dictionary candidates (SimpleConverter's identity)
  // are left out.
  const auto shown = surfaces(window);
  EXPECT_EQ(std::count(shown.begin(), shown.end(), "げんいん"), 0);
}

// M63 section 8.3 for a split of one J segment (DEV-1820): the DEV-1734 window
// stays as it is, the other reading's candidates included, and the readable
// word turned English follows its first candidate.
TEST_F(MixedEnglishDispatchTest, ReadableWordKeepsTheAmbiguousReadingsWindow) {
  // Without a model the window appends the other reading's dictionary words.
  ASSERT_TRUE(user_dict.Add({"来て原因", "きてげんいん"}));
  // Section 10's deadline is wall-clock time; an hour keeps a slow run's
  // conversion in.
  auto config = DefaultDispatcherConfig();
  config.mixed_english_conversion_deadline = std::chrono::hours(1);
  azookey::host::Dispatcher patient(&engine, &scheduler, &user_dict, config);
  const auto query = [&](uint64_t id, bool mixed) {
    auto q = Request("きてげんにん", "kitegennin", mixed);
    q.alt_readings = {"きてげんいん"};
    const auto resp = patient.Dispatch(
        MakeReq(id, ipc::MessageType::QueryCandidates, ipc::BuildQueryCandidatesRequest(q)));
    EXPECT_TRUE(resp.has_value());
    auto parsed = resp ? ipc::ParseQueryCandidatesResponse(resp->payload_json) : std::nullopt;
    return parsed.value_or(ipc::QueryCandidatesResponse{});
  };
  const auto off = query(1491, false);
  const auto on = query(1492, true);
  EXPECT_TRUE(off.corrected_reading.empty());
  EXPECT_TRUE(on.corrected_reading.empty());
  ASSERT_FALSE(off.candidates.empty());
  // The other reading's candidates are in the window of M63 off.
  ASSERT_TRUE(std::any_of(off.candidates.begin(), off.candidates.end(),
                          [](const auto& c) { return c.reading == "きてげんいん"; }));
  ASSERT_GE(on.candidates.size(), off.candidates.size() + 1);
  EXPECT_EQ(on.candidates[0].surface, off.candidates[0].surface);
  EXPECT_TRUE(on.candidates[0].segments.empty());
  ASSERT_EQ(on.candidates[1].segments.size(), 2u);
  EXPECT_EQ(on.candidates[1].segments[0].reading, "kite");
  EXPECT_EQ(on.candidates[1].segments[0].tag, 4);
  // After it, the window of M63 off with its readings.
  std::vector<std::pair<std::string, std::string>> rest;
  for (size_t i = 2; i < on.candidates.size(); ++i)
    rest.emplace_back(on.candidates[i].surface, on.candidates[i].reading);
  std::vector<std::pair<std::string, std::string>> off_rest;
  for (size_t i = 1; i < off.candidates.size(); ++i)
    if (off.candidates[i].surface != on.candidates[1].surface)
      off_rest.emplace_back(off.candidates[i].surface, off.candidates[i].reading);
  EXPECT_EQ(rest, off_rest);
}

namespace {

// Commits `surface` under `reading` as the TIP reports a window pick: the
// candidate's own reading (legacy-parity-spec section 5.4).
void CommitAs(azookey::host::Dispatcher& dispatcher, uint64_t id, const std::string& reading,
              const std::string& surface) {
  ipc::CommitObservationRequest commit;
  commit.secure = false;
  commit.learning_allowed = true;
  commit.reading = reading;
  commit.chosen = {surface, reading, 1.0, "dictionary"};
  commit.timestamp_ms = 1700000000000ULL;
  ipc::Envelope env;
  env.version = 1;
  env.request_id = id;
  env.type = ipc::MessageType::CommitObservation;
  env.payload_json = ipc::BuildCommitObservationRequest(commit);
  const auto response = dispatcher.Dispatch(env);
  ASSERT_TRUE(response.has_value());
  const auto parsed = ipc::ParseCommitObservationResponse(response->payload_json);
  ASSERT_TRUE(parsed && parsed->ok) << reading << " -> " << surface;
}

std::vector<std::string> SurfacesOf(const ipc::QueryCandidatesResponse& response) {
  std::vector<std::string> out;
  for (const auto& c : response.candidates) out.push_back(c.surface);
  return out;
}

}  // namespace

// DEV-1773: without a model nothing is chosen until the user commits the other
// reading's word; then that word leads the window with its own reading, the
// typed reading's words all stay, and a later commit under the typed reading
// gives the window back to it.
TEST_F(DispatcherTest, WithoutAModelALearnedWordOfTheOtherReadingLeadsTheWindow) {
  ASSERT_TRUE(engine.LoadDictionaryLayer(
      azookey::learning::LayerId::Sudachi,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "ambiguous" / "sudachi_lexicon.azdic", true));
  EnableEventPrivacy(dispatcher);
  const auto typed = SurfacesOf(DispatchAmbiguous(dispatcher, AmbiguousQuery(1, "げんにん", {})));
  ASSERT_FALSE(typed.empty());
  ASSERT_NE(typed.front(), "原因");

  CommitAs(dispatcher, 2, "げんいん", "原因");
  const auto learned = DispatchAmbiguous(dispatcher, AmbiguousQuery(3, "げんにん", {"げんいん"}));
  EXPECT_TRUE(learned.corrected_reading.empty());
  ASSERT_FALSE(learned.candidates.empty());
  EXPECT_EQ(learned.candidates.front().surface, "原因");
  EXPECT_EQ(learned.candidates.front().reading, "げんいん");
  auto expected = typed;
  expected.insert(expected.begin(), "原因");
  EXPECT_EQ(SurfacesOf(learned), expected);

  // The typed reading's word committed after it: the typed reading leads again,
  // and the other reading's word goes back behind it.
  CommitAs(dispatcher, 4, "げんにん", "現任");
  const auto back = DispatchAmbiguous(dispatcher, AmbiguousQuery(5, "げんにん", {"げんいん"}));
  EXPECT_TRUE(back.corrected_reading.empty());
  ASSERT_FALSE(back.candidates.empty());
  EXPECT_EQ(back.candidates.front().surface, "現任");
  EXPECT_EQ(back.candidates.back().surface, "原因");
  EXPECT_EQ(back.candidates.back().reading, "げんいん");
}

// DEV-1773: the store keys commits by reading, so 山陰 typed as san'in counts
// for さんいん as a window pick would. With no さんにん commit, sannin then puts
// 山陰 first; one pick of 三人 hands the window back to the typed reading.
TEST_F(DispatcherTest, OnePickOfTheTypedReadingUndoesAnApostropheSpelledCommit) {
  user_dict.Add({"三人", "さんにん"});
  user_dict.Add({"山陰", "さんいん"});
  EnableEventPrivacy(dispatcher);
  const auto before = DispatchAmbiguous(dispatcher, AmbiguousQuery(1, "さんにん", {"さんいん"}));
  ASSERT_FALSE(before.candidates.empty());
  EXPECT_NE(before.candidates.front().surface, "山陰");
  const auto before_surfaces = SurfacesOf(before);
  ASSERT_NE(std::find(before_surfaces.begin(), before_surfaces.end(), "三人"),
            before_surfaces.end());

  CommitAs(dispatcher, 2, "さんいん", "山陰");
  const auto drawn = DispatchAmbiguous(dispatcher, AmbiguousQuery(3, "さんにん", {"さんいん"}));
  ASSERT_FALSE(drawn.candidates.empty());
  EXPECT_EQ(drawn.candidates.front().surface, "山陰");
  const auto drawn_surfaces = SurfacesOf(drawn);
  EXPECT_NE(std::find(drawn_surfaces.begin(), drawn_surfaces.end(), "三人"), drawn_surfaces.end());

  CommitAs(dispatcher, 4, "さんにん", "三人");
  const auto back = DispatchAmbiguous(dispatcher, AmbiguousQuery(5, "さんにん", {"さんいん"}));
  ASSERT_FALSE(back.candidates.empty());
  EXPECT_EQ(back.candidates.front().surface, "三人");
}

// DEV-1773: learning_allowed gates writes only (privacy-and-secure-input-spec
// section 5.1.1), as for the reranker, so a window request from a context that
// may not learn still reads what was learned. A secure request is not compared.
TEST_F(DispatcherTest, TheLearnedReadingChoiceFollowsTheSecureFlagOnly) {
  ASSERT_TRUE(engine.LoadDictionaryLayer(
      azookey::learning::LayerId::Sudachi,
      std::filesystem::path(AZOOKEY_DICT_FIXTURE) / "ambiguous" / "sudachi_lexicon.azdic", true));
  EnableEventPrivacy(dispatcher);
  CommitAs(dispatcher, 1, "げんいん", "原因");

  // AmbiguousQuery leaves learning_allowed false.
  const auto not_learning =
      DispatchAmbiguous(dispatcher, AmbiguousQuery(2, "げんにん", {"げんいん"}));
  ASSERT_FALSE(not_learning.candidates.empty());
  EXPECT_EQ(not_learning.candidates.front().surface, "原因");

  const auto secure =
      DispatchAmbiguous(dispatcher, AmbiguousQuery(3, "げんにん", {"げんいん"}, false, true));
  EXPECT_TRUE(secure.corrected_reading.empty());
  for (const auto& candidate : secure.candidates) EXPECT_NE(candidate.surface, "原因");
}

// DEV-1773: with a model, learning decides before the model scores, both ways;
// the model scores decide only when neither reading has a commit.
TEST(AmbiguousReadingDispatchTest, LearningDecidesBeforeTheModelScores) {
  ScopedTempDirectory temp_directory;
  azookey::learning::LearningStore store(temp_directory.File("learning.tsv"),
                                         &azookey::learning::test::Crypto());
  const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
  const auto learn = [&](const std::string& reading, uint64_t last_updated, double weight = 1.0) {
    azookey::learning::LearningRecord record;
    record.weight = weight;
    record.last_updated_epoch_sec = last_updated;
    record.commit_count = 1;
    record.last_event = azookey::learning::LearningEventType::Commit;
    store.Set(reading, "model:" + reading, record);
  };
  // The engine's flush worker reads the store, so learn before the engine exists.
  learn("ないぶげんにん", now);
  learn("さんいん", now);
  learn("せんえん", now - 60ULL * 24 * 60 * 60, 1.5);
  learn("せんねん", now);
  azookey::host::InferenceEngine engine(std::make_unique<ScoredReadingConverter>(), &store, {});
  azookey::host::RequestScheduler scheduler;
  azookey::host::Dispatcher dispatcher(&engine, &scheduler, nullptr, DefaultDispatcherConfig());

  // The model alone switches ないぶげんにん; a typed-reading commit keeps it.
  const auto kept =
      DispatchAmbiguous(dispatcher, AmbiguousQuery(1, "ないぶげんにん", {"ないぶげんいん"}));
  EXPECT_TRUE(kept.corrected_reading.empty());
  EXPECT_EQ(kept.candidates.front().surface, "model:ないぶげんにん");

  // The model alone keeps さんにん (within the margin); an other-reading commit
  // switches it the way a model switch does.
  const auto switched = DispatchAmbiguous(dispatcher, AmbiguousQuery(2, "さんにん", {"さんいん"}));
  EXPECT_EQ(switched.corrected_reading, "さんいん");
  EXPECT_EQ(switched.candidates.front().surface, "model:さんいん");

  // A heavier but older commit of the other reading loses to a newer one of the
  // typed: 1.5 decays over two 30-day half-lives to 0.375, below 1.0. Without
  // the decay it would win, so this does not pass on a tie.
  const auto newer = DispatchAmbiguous(dispatcher, AmbiguousQuery(3, "せんねん", {"せんえん"}));
  EXPECT_TRUE(newer.corrected_reading.empty());
  EXPECT_EQ(newer.candidates.front().surface, "model:せんねん");
}

// user-dictionary-pos-spec 3.2 (DEV-2135): a user dictionary another version
// rewrote as version 3 serves its words, and no edit, forget, reset, export
// or import changes or writes it.
TEST_F(DispatcherTest, UserDictionaryOfVersion3IsNeverChanged) {
  azookey::learning::test::TestByteCrypto backup_crypto;
  engine.SetBackupCrypto(&backup_crypto);
  EnableEventPrivacy(dispatcher);
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_user_dict_v3"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);

  // A backup made while the dictionary was still version 1.
  ipc::AddUserWordRequest add;
  add.word = "日本語";
  add.ruby = "にほんご";
  auto response = dispatcher.Dispatch(
      MakeReq(760, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(response);
  ASSERT_TRUE(ipc::ParseAddUserWordResponse(response->payload_json)->ok);
  ipc::ExportLearningDataRequest export_request;
  export_request.stores = {"user_dict"};
  export_request.destination_path = azookey::core::PathToUtf8(dir / "backup.zip");
  response = dispatcher.Dispatch(MakeReq(761, ipc::MessageType::ExportLearningData,
                                         ipc::BuildExportLearningDataRequest(export_request)));
  ASSERT_TRUE(response);
  ASSERT_EQ(ipc::ParseExportLearningDataResponse(response->payload_json)->status, "success");

  // Another version rewrites the file.
  ASSERT_TRUE(azookey::learning::WriteProtectedText(
      user_dict_path, R"({"version":3,"entries":[{"word":"ググる","ruby":"ぐぐる"}]})",
      azookey::learning::test::Crypto()));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);
  const auto before = ReadAllBytes(encrypted);

  add.word = "azooKey";
  add.ruby = "あずきい";
  response = dispatcher.Dispatch(
      MakeReq(762, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(response);
  auto added = ipc::ParseAddUserWordResponse(response->payload_json);
  ASSERT_TRUE(added);
  EXPECT_FALSE(added->ok);
  EXPECT_EQ(added->error, "dictionary_too_new");

  ipc::RemoveUserWordRequest remove;
  remove.word = "ググる";
  remove.ruby = "ぐぐる";
  response = dispatcher.Dispatch(
      MakeReq(763, ipc::MessageType::RemoveUserWord, ipc::BuildRemoveUserWordRequest(remove)));
  ASSERT_TRUE(response);
  auto removed = ipc::ParseRemoveUserWordResponse(response->payload_json);
  ASSERT_TRUE(removed);
  EXPECT_FALSE(removed->ok);
  EXPECT_EQ(removed->error, "dictionary_too_new");

  // The refused edit published what it read: the newer words are listed.
  ASSERT_TRUE(user_dict.too_new());
  EXPECT_EQ(user_dict.Lookup("ぐぐる").size(), 1u);
  EXPECT_TRUE(user_dict.Lookup("にほんご").empty());
  ipc::ListLearningEntriesRequest list;
  list.store = "user_dict";
  response = dispatcher.Dispatch(MakeReq(764, ipc::MessageType::ListLearningEntries,
                                         ipc::BuildListLearningEntriesRequest(list)));
  ASSERT_TRUE(response);
  const auto listed = ipc::ParseListLearningEntriesResponse(response->payload_json);
  ASSERT_TRUE(listed && listed->ok);
  ASSERT_EQ(listed->entries.size(), 1u);

  ipc::ForgetLearningEntryRequest forget;
  forget.store = "user_dict";
  forget.id = listed->entries.front().id;
  response = dispatcher.Dispatch(MakeReq(765, ipc::MessageType::ForgetLearningEntry,
                                         ipc::BuildForgetLearningEntryRequest(forget)));
  ASSERT_TRUE(response);
  const auto forgot = ipc::ParseForgetLearningEntryResponse(response->payload_json);
  ASSERT_TRUE(forgot);
  EXPECT_FALSE(forgot->ok);
  EXPECT_FALSE(forgot->removed);
  EXPECT_EQ(forgot->error, "store_unavailable");

  ipc::ResetLearningStoreRequest reset;
  reset.store = "user_dict";
  response = dispatcher.Dispatch(MakeReq(766, ipc::MessageType::ResetLearningStore,
                                         ipc::BuildResetLearningStoreRequest(reset)));
  ASSERT_TRUE(response);
  const auto was_reset = ipc::ParseResetLearningStoreResponse(response->payload_json);
  ASSERT_TRUE(was_reset);
  EXPECT_FALSE(was_reset->ok);
  EXPECT_EQ(was_reset->error, "store_unavailable");

  export_request.destination_path = azookey::core::PathToUtf8(dir / "backup-v3.zip");
  response = dispatcher.Dispatch(MakeReq(767, ipc::MessageType::ExportLearningData,
                                         ipc::BuildExportLearningDataRequest(export_request)));
  ASSERT_TRUE(response);
  const auto exported = ipc::ParseExportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(exported);
  EXPECT_EQ(exported->status, "error");
  EXPECT_EQ(exported->error, "store_unavailable");
  EXPECT_FALSE(std::filesystem::exists(dir / "backup-v3.zip"));

  ipc::ImportLearningDataRequest import_request;
  import_request.source_path = azookey::core::PathToUtf8(dir / "backup.zip");
  import_request.stores = {"user_dict"};
  response = dispatcher.Dispatch(MakeReq(768, ipc::MessageType::ImportLearningData,
                                         ipc::BuildImportLearningDataRequest(import_request)));
  ASSERT_TRUE(response);
  const auto imported = ipc::ParseImportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(imported);
  EXPECT_EQ(imported->status, "error");
  EXPECT_EQ(imported->error, "store_unavailable");

  EXPECT_EQ(ReadAllBytes(encrypted), before);
  EXPECT_EQ(user_dict.Lookup("ぐぐる").size(), 1u);
  std::filesystem::remove_all(dir);
}

// user-dictionary-pos-spec 3.2 (DEV-2135): a backup whose user dictionary item
// is itself version 3 or later fails the whole import, and no store changes.
TEST_F(DispatcherTest, ImportOfAVersion3UserDictionaryItemChangesNothing) {
  azookey::learning::test::TestByteCrypto backup_crypto;
  engine.SetBackupCrypto(&backup_crypto);
  EnableEventPrivacy(dispatcher);
  const auto dir =
      std::filesystem::path(temp_directory.File("azookey_dispatcher_user_dict_v3_item"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  ipc::AddUserWordRequest add;
  add.word = "日本語";
  add.ruby = "にほんご";
  ASSERT_TRUE(dispatcher.Dispatch(
      MakeReq(780, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add))));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);
  const auto before = ReadAllBytes(encrypted);

  azookey::host::BackupManifest meta;
  meta.created_at = "2026-11-19T00:00:00+09:00";
  meta.app_version = "0.1.0";
  meta.host_version = "0.1.0";
  const auto archive = dir / "newer.zip";
  azookey::host::BackupError write_error{};
  ASSERT_TRUE(azookey::host::WriteBackupArchive(
      archive,
      {azookey::host::BackupItem{"user_dictionary", "user_dict.json", 1,
                                 R"({"version":3,"entries":[{"word":"ググる","ruby":"ぐぐる"}]})"}},
      false, backup_crypto, meta, nullptr, nullptr, &write_error));

  ipc::ImportLearningDataRequest import_request;
  import_request.source_path = azookey::core::PathToUtf8(archive);
  import_request.stores = {"user_dict"};
  for (const char* conflict : {"merge", "overwrite"}) {
    SCOPED_TRACE(conflict);
    import_request.conflict_resolution = conflict;
    const auto response =
        dispatcher.Dispatch(MakeReq(781, ipc::MessageType::ImportLearningData,
                                    ipc::BuildImportLearningDataRequest(import_request)));
    ASSERT_TRUE(response);
    const auto imported = ipc::ParseImportLearningDataResponse(response->payload_json);
    ASSERT_TRUE(imported);
    EXPECT_EQ(imported->status, "error");
    EXPECT_EQ(imported->error, "store_unavailable");
  }
  EXPECT_EQ(ReadAllBytes(encrypted), before);
  EXPECT_FALSE(user_dict.too_new());
  EXPECT_TRUE(user_dict.Lookup("ぐぐる").empty());
  EXPECT_EQ(user_dict.Lookup("にほんご").size(), 1u);
  std::filesystem::remove_all(dir);
}

// user-dictionary-pos-spec 6.8 and 7.2 (DEV-2136). Every file is written
// here; no real dictionary of a user is read.
namespace {
void WriteTextFile(const std::filesystem::path& path, std::string_view text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::optional<ipc::ImportUserDictionaryTextResponse> ImportText(
    azookey::host::Dispatcher& target, uint64_t id, const std::filesystem::path& path,
    const char* conflict = "merge", bool dry_run = false, const char* format = "auto") {
  ipc::ImportUserDictionaryTextRequest request;
  request.source_path = azookey::core::PathToUtf8(path);
  request.format = format;
  request.conflict_resolution = conflict;
  request.dry_run = dry_run;
  ipc::Envelope env;
  env.version = 1;
  env.request_id = id;
  env.trace_id = "trace-" + std::to_string(id);
  env.type = ipc::MessageType::ImportUserDictionaryText;
  env.payload_json = ipc::BuildImportUserDictionaryTextRequest(request);
  const auto response = target.Dispatch(env);
  if (!response) return std::nullopt;
  return ipc::ParseImportUserDictionaryTextResponse(response->payload_json);
}

constexpr std::string_view kGoogleDictionary =
    "ぐぐる\tググる\t動詞ラ行五段\t\n"
    "えもい\tエモい\t形容詞\t\n"
    "x\ty\n"
    "さじぇ\tサジェ\tサジェストのみ\t\n";
}  // namespace

TEST_F(DispatcherTest, ImportUserDictionaryTextPreviewsThenMergesOrReplaces) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_import"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto file = dir / "google.txt";
  WriteTextFile(file, kGoogleDictionary);
  ipc::AddUserWordRequest add;
  add.word = "ググる";
  add.ruby = "ぐぐる";
  add.value = -2.0;
  ASSERT_TRUE(dispatcher.Dispatch(
      MakeReq(790, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add))));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);
  const auto before = ReadAllBytes(encrypted);

  const auto expect_counts = [](const ipc::ImportUserDictionaryTextResponse& r, uint64_t added,
                                uint64_t replaced, uint64_t kept) {
    EXPECT_TRUE(r.ok) << r.error.value_or("");
    EXPECT_EQ(r.format, std::optional<std::string>("google"));
    EXPECT_EQ(r.encoding, std::optional<std::string>("utf-8"));
    ASSERT_TRUE(r.counts.has_value());
    EXPECT_EQ(r.counts->added, added);
    EXPECT_EQ(r.counts->replaced, replaced);
    EXPECT_EQ(r.counts->kept, kept);
    EXPECT_EQ(r.counts->malformed, 1u);
    EXPECT_EQ(r.counts->unsupported_pos, 1u);
  };

  // The preview changes nothing.
  auto preview = ImportText(dispatcher, 791, file, "merge", true);
  ASSERT_TRUE(preview);
  expect_counts(*preview, 1, 0, 1);
  EXPECT_EQ(ReadAllBytes(encrypted), before);
  EXPECT_TRUE(user_dict.Lookup("えもい").empty());

  // merge keeps the existing word with its weight.
  auto merged = ImportText(dispatcher, 792, file, "merge");
  ASSERT_TRUE(merged);
  expect_counts(*merged, 1, 0, 1);
  ASSERT_EQ(user_dict.Lookup("えもい").size(), 1u);
  EXPECT_EQ(user_dict.Lookup("えもい").front().pos, std::optional<std::string>("adjective"));
  ASSERT_EQ(user_dict.Lookup("ぐぐる").size(), 1u);
  EXPECT_EQ(user_dict.Lookup("ぐぐる").front().value, std::optional<double>(-2.0));
  EXPECT_FALSE(user_dict.Lookup("ぐぐる").front().pos.has_value());
  // Saved to disk, as the next load shows.
  azookey::learning::UserDictionary reloaded(user_dict_path, &azookey::learning::test::Crypto());
  ASSERT_TRUE(reloaded.Load());
  EXPECT_EQ(reloaded.Size(), 2u);

  // overwrite replaces both, which now clash.
  auto replaced = ImportText(dispatcher, 793, file, "overwrite");
  ASSERT_TRUE(replaced);
  expect_counts(*replaced, 0, 2, 0);
  EXPECT_FALSE(user_dict.Lookup("ぐぐる").front().value.has_value());
  EXPECT_EQ(user_dict.Lookup("ぐぐる").front().pos, std::optional<std::string>("verb_godan_ra"));
  std::filesystem::remove_all(dir);
}

TEST_F(DispatcherTest, ImportUserDictionaryTextRefusesWithoutChangingTheDictionary) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_refuse"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto good = dir / "google.txt";
  WriteTextFile(good, kGoogleDictionary);
  const auto gboard = dir / "gboard.txt";
  WriteTextFile(gboard, "# Gboard Dictionary version:1\nあ\tA\tja-JP\n");
  const auto comments = dir / "comments.txt";
  WriteTextFile(comments, "# only a comment\n");
  ipc::AddUserWordRequest add;
  add.word = "日本語";
  add.ruby = "にほんご";
  ASSERT_TRUE(dispatcher.Dispatch(
      MakeReq(800, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add))));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);
  const auto before = ReadAllBytes(encrypted);

  const auto expect_error = [&](const std::optional<ipc::ImportUserDictionaryTextResponse>& r,
                                const char* error) {
    ASSERT_TRUE(r.has_value());
    EXPECT_FALSE(r->ok);
    EXPECT_EQ(r->error, std::optional<std::string>(error));
    EXPECT_EQ(ReadAllBytes(encrypted), before);
    EXPECT_EQ(user_dict.Size(), 1u);
  };
  expect_error(ImportText(dispatcher, 801, "google.txt"), "invalid_path");
  expect_error(ImportText(dispatcher, 802, dir / "missing.txt"), "source_missing");
  expect_error(ImportText(dispatcher, 803, dir), "invalid_path");
  const auto foreign = ImportText(dispatcher, 804, gboard);
  expect_error(foreign, "unknown_format");
  EXPECT_EQ(foreign->encoding, std::optional<std::string>("utf-8"));
  expect_error(ImportText(dispatcher, 805, comments, "merge", false, "google"), "no_entries");
  expect_error(ImportText(dispatcher, 806, good, "merge", false, "atok"), "invalid_request");

  // A dictionary another version rewrote as version 3.
  ASSERT_TRUE(azookey::learning::WriteProtectedText(
      user_dict_path, R"({"version":3,"entries":[{"word":"日本語","ruby":"にほんご"}]})",
      azookey::learning::test::Crypto()));
  const auto newer = ReadAllBytes(encrypted);
  for (const bool dry_run : {false, true}) {
    SCOPED_TRACE(dry_run);
    const auto refused = ImportText(dispatcher, 807, good, "merge", dry_run);
    ASSERT_TRUE(refused);
    EXPECT_FALSE(refused->ok);
    EXPECT_EQ(refused->error, std::optional<std::string>("dictionary_too_new"));
    EXPECT_EQ(ReadAllBytes(encrypted), newer);
  }

  // SafeMode blocks the import before the file is read.
  engine.RestoreHealthState(azookey::host::HealthState::SafeMode);
  ASSERT_EQ(engine.health_state(), azookey::host::HealthState::SafeMode);
  const auto blocked = ImportText(dispatcher, 808, good);
  ASSERT_TRUE(blocked);
  EXPECT_EQ(blocked->error, std::optional<std::string>("blocked"));
  EXPECT_FALSE(blocked->format.has_value());
  (void)engine.ApplyHealthEvent(azookey::host::HealthEvent::SafeModeCleared);
  std::filesystem::remove_all(dir);
}

// Section 6.8: the privacy policy of the Host blocks the import.
TEST_F(DispatcherTest, ImportUserDictionaryTextIsBlockedBySecureAndNoLearning) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_blocked"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto good = dir / "google.txt";
  WriteTextFile(good, kGoogleDictionary);
  const auto settings_path = temp_directory.File("azookey_text_import_blocked.json");
  const auto write_settings = [&](const char* json) {
    std::ofstream file(settings_path, std::ios::trunc);
    file << json;
  };
  write_settings(R"({"privacy":{"mode":"secure"}})");
  azookey::host::SettingsStore settings(settings_path);
  ASSERT_EQ(settings.Load().status, azookey::host::SettingsLoadStatus::Loaded);
  azookey::host::Dispatcher target(&engine, &scheduler, &user_dict, DefaultDispatcherConfig(),
                                   &settings);
  for (const char* json : {R"({"privacy":{"mode":"secure"}})",
                           R"({"privacy":{"mode":"custom","custom":{"learning":false}}})"}) {
    SCOPED_TRACE(json);
    write_settings(json);
    ASSERT_EQ(settings.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
    const auto blocked = ImportText(target, 810, good);
    ASSERT_TRUE(blocked);
    EXPECT_EQ(blocked->error, std::optional<std::string>("blocked"));
    EXPECT_TRUE(user_dict.Lookup("えもい").empty());
  }
  write_settings(R"({"privacy":{"mode":"normal"}})");
  ASSERT_EQ(settings.Reload().status, azookey::host::SettingsLoadStatus::Loaded);
  const auto allowed = ImportText(target, 811, good);
  ASSERT_TRUE(allowed);
  EXPECT_TRUE(allowed->ok) << allowed->error.value_or("");
  std::filesystem::remove_all(dir);
  std::remove(settings_path.c_str());
}

TEST_F(DispatcherTest, ImportUserDictionaryTextBeforeTheHandshakeIsNotAuthenticated) {
  azookey::host::DispatcherConfig config;
  config.host_version = "0.1.0";
  config.protocol_version = kProtocolVersion;
  config.handshake_token = "expected-token";
  azookey::host::Dispatcher token_dispatcher(&engine, &scheduler, &user_dict, config);
  const auto refused =
      ImportText(token_dispatcher, 815, std::filesystem::temp_directory_path() / "none.txt");
  ASSERT_TRUE(refused);
  EXPECT_FALSE(refused->ok);
  EXPECT_EQ(refused->error, std::optional<std::string>("not_authenticated"));
}

TEST_F(DispatcherTest, ImportUserDictionaryTextSaveFailureChangesNothing) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_save"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto good = dir / "google.txt";
  WriteTextFile(good, kGoogleDictionary);
  const auto blocking_parent = dir / "blocker";
  WriteTextFile(blocking_parent, "not a directory");
  azookey::learning::UserDictionary bad_dict((blocking_parent / "user.json").string(),
                                             &azookey::learning::test::Crypto());
  engine.SetUserDictionary(&bad_dict);
  // The engine gets the fixture's dictionary back however the test ends.
  struct RestoreUserDictionary {
    azookey::host::InferenceEngine& engine;
    azookey::learning::UserDictionary& dictionary;
    ~RestoreUserDictionary() { engine.SetUserDictionary(&dictionary); }
  } restore{engine, user_dict};
  azookey::host::Dispatcher bad_dispatcher(&engine, &scheduler, &bad_dict,
                                           DefaultDispatcherConfig());
  const auto refused = ImportText(bad_dispatcher, 820, good);
  ASSERT_TRUE(refused);
  EXPECT_FALSE(refused->ok);
  EXPECT_EQ(refused->error, std::optional<std::string>("save_failed"));
  EXPECT_EQ(bad_dict.Size(), 0u);
  std::filesystem::remove_all(dir);
}

// Section 6.8, step 4: the wait budget runs from the receipt the caller passes
// (the Dispatcher passes the end of the parse); past it, nothing is saved.
TEST_F(DispatcherTest, ImportUserDictionaryTextWaitBudgetRunsFromTheGivenReceipt) {
  std::vector<azookey::learning::UserWord> words(1);
  words.front().word = "エモい";
  words.front().ruby = "えもい";
  words.front().pos = "adjective";
  azookey::host::UserDictionaryEditReport report;
  azookey::host::UserDictionaryEditOptions late;
  late.received = std::chrono::steady_clock::now() - late.wait_budget - std::chrono::seconds(1);
  late.report = &report;
  azookey::learning::TextImportMergeCounts counts;
  EXPECT_FALSE(engine.ImportUserDictionaryText(
      words, azookey::learning::ImportConflictPolicy::Merge, late, &counts));
  EXPECT_EQ(report.result, azookey::host::UserDictionaryEditResult::Busy);
  EXPECT_TRUE(user_dict.Lookup("えもい").empty());

  azookey::host::UserDictionaryEditOptions on_time;
  on_time.report = &report;
  EXPECT_TRUE(engine.ImportUserDictionaryText(words, azookey::learning::ImportConflictPolicy::Merge,
                                              on_time, &counts));
  EXPECT_EQ(counts.added, 1u);
  EXPECT_EQ(user_dict.Lookup("えもい").size(), 1u);
}

// Section 6.8: one persistent_edit record with the counts, and never a word,
// a reading or the path.
TEST_F(DispatcherTest, ImportUserDictionaryTextIsLoggedWithCountsOnly) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_log"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto good = dir / "secretname.txt";
  WriteTextFile(good, kGoogleDictionary);
  const auto log_dir = dir / "logs";
  azookey::logging::RuntimeLoggerOptions options;
  options.enabled = true;
  options.component = "host";
  options.logs_directory = log_dir;
  azookey::logging::RuntimeLogger logger(options);
  azookey::host::Dispatcher logging_dispatcher(
      &engine, &scheduler, &user_dict, DefaultDispatcherConfig(), nullptr, nullptr, &logger);
  const auto imported = ImportText(logging_dispatcher, 830, good);
  ASSERT_TRUE(imported && imported->ok);

  size_t records = 0;
  ASSERT_TRUE(std::filesystem::exists(log_dir));
  for (const auto& entry : std::filesystem::directory_iterator(log_dir)) {
    if (entry.path().extension() != ".jsonl") continue;
    std::ifstream stream(entry.path());
    for (std::string line; std::getline(stream, line);) {
      for (const char* secret : {"ググる", "ぐぐる", "エモい", "えもい", "secretname"}) {
        EXPECT_EQ(line.find(secret), std::string::npos) << secret;
      }
      const auto record = ipc::json::Parse(line);
      ASSERT_TRUE(record);
      if (record->GetString("event") != "persistent_edit") continue;
      EXPECT_EQ(record->GetString("op"), "user_dict_import");
      EXPECT_EQ(record->GetString("result"), "ok");
      EXPECT_EQ(record->GetUInt("added"), 2u);
      EXPECT_EQ(record->GetUInt("skipped"), 2u);
      ASSERT_TRUE(record->GetNumber("total_ms"));
      ++records;
    }
  }
  EXPECT_EQ(records, 1u);
  std::filesystem::remove_all(dir);
}

// user-dictionary-pos-spec 3.2 (DEV-2135): an export that comes first after
// another version rewrote the dictionary as version 3 reads it again, refuses
// it and publishes what it read.
TEST_F(DispatcherTest, ExportReadsTheUserDictionaryAgainAndRefusesVersion3) {
  azookey::learning::test::TestByteCrypto backup_crypto;
  engine.SetBackupCrypto(&backup_crypto);
  EnableEventPrivacy(dispatcher);
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_export_v3"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  ipc::AddUserWordRequest add;
  add.word = "日本語";
  add.ruby = "にほんご";
  auto response = dispatcher.Dispatch(
      MakeReq(790, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add)));
  ASSERT_TRUE(response);
  ASSERT_TRUE(ipc::ParseAddUserWordResponse(response->payload_json)->ok);

  ASSERT_TRUE(azookey::learning::WriteProtectedText(
      user_dict_path, R"({"version":3,"entries":[{"word":"ググる","ruby":"ぐぐる"}]})",
      azookey::learning::test::Crypto()));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);
  const auto before = ReadAllBytes(encrypted);
  ASSERT_FALSE(user_dict.too_new());

  ipc::ExportLearningDataRequest export_request;
  export_request.stores = {"user_dict"};
  export_request.destination_path = azookey::core::PathToUtf8(dir / "backup.zip");
  response = dispatcher.Dispatch(MakeReq(791, ipc::MessageType::ExportLearningData,
                                         ipc::BuildExportLearningDataRequest(export_request)));
  ASSERT_TRUE(response);
  const auto exported = ipc::ParseExportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(exported);
  EXPECT_EQ(exported->status, "error");
  EXPECT_EQ(exported->error, "store_unavailable");
  EXPECT_FALSE(std::filesystem::exists(dir / "backup.zip"));
  EXPECT_TRUE(user_dict.too_new());
  EXPECT_EQ(user_dict.Lookup("ぐぐる").size(), 1u);
  EXPECT_EQ(ReadAllBytes(encrypted), before);
  std::filesystem::remove_all(dir);
}

// user-dictionary-pos-spec 3.2 (DEV-2135): a backup import that comes first
// after the rewrite refuses it and publishes what it read, as an edit does.
TEST_F(DispatcherTest, ImportReadsTheUserDictionaryAgainAndPublishesVersion3) {
  azookey::learning::test::TestByteCrypto backup_crypto;
  engine.SetBackupCrypto(&backup_crypto);
  EnableEventPrivacy(dispatcher);
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_import_v3"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  ipc::AddUserWordRequest add;
  add.word = "日本語";
  add.ruby = "にほんご";
  ASSERT_TRUE(dispatcher.Dispatch(
      MakeReq(795, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add))));
  ipc::ExportLearningDataRequest export_request;
  export_request.stores = {"user_dict"};
  export_request.destination_path = azookey::core::PathToUtf8(dir / "backup.zip");
  auto response = dispatcher.Dispatch(MakeReq(796, ipc::MessageType::ExportLearningData,
                                              ipc::BuildExportLearningDataRequest(export_request)));
  ASSERT_TRUE(response);
  ASSERT_EQ(ipc::ParseExportLearningDataResponse(response->payload_json)->status, "success");

  ASSERT_TRUE(azookey::learning::WriteProtectedText(
      user_dict_path, R"({"version":3,"entries":[{"word":"ググる","ruby":"ぐぐる"}]})",
      azookey::learning::test::Crypto()));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);
  const auto before = ReadAllBytes(encrypted);
  ipc::ImportLearningDataRequest import_request;
  import_request.source_path = export_request.destination_path;
  import_request.stores = {"user_dict"};
  response = dispatcher.Dispatch(MakeReq(797, ipc::MessageType::ImportLearningData,
                                         ipc::BuildImportLearningDataRequest(import_request)));
  ASSERT_TRUE(response);
  const auto imported = ipc::ParseImportLearningDataResponse(response->payload_json);
  ASSERT_TRUE(imported);
  EXPECT_EQ(imported->status, "error");
  EXPECT_EQ(imported->error, "store_unavailable");
  EXPECT_TRUE(user_dict.too_new());
  EXPECT_EQ(user_dict.Lookup("ぐぐる").size(), 1u);
  EXPECT_EQ(ReadAllBytes(encrypted), before);
  std::filesystem::remove_all(dir);
}

// Section 6.8, step 4 at the Dispatcher: the wait budget runs from the end of
// the parse, not from the receipt, and past it nothing is saved.
TEST_F(DispatcherTest, ImportUserDictionaryTextBudgetStartsAfterTheParse) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_budget"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto good = dir / "google.txt";
  WriteTextFile(good, kGoogleDictionary);
  ipc::AddUserWordRequest add;
  add.word = "日本語";
  add.ruby = "にほんご";
  ASSERT_TRUE(dispatcher.Dispatch(
      MakeReq(840, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add))));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);

  // A parse that takes longer than the whole budget still saves.
  dispatcher.SetTextImportWaitBudgetForTests(std::chrono::milliseconds(3000));
  dispatcher.SetAfterTextImportParseForTests(
      [] { std::this_thread::sleep_for(std::chrono::milliseconds(4000)); });
  const auto slow_parse = ImportText(dispatcher, 841, good);
  ASSERT_TRUE(slow_parse);
  EXPECT_TRUE(slow_parse->ok) << slow_parse->error.value_or("");
  EXPECT_EQ(user_dict.Lookup("えもい").size(), 1u);

  // The file lock held by another writer past the budget: busy, nothing saved.
  dispatcher.SetAfterTextImportParseForTests({});
  dispatcher.SetTextImportWaitBudgetForTests(std::chrono::milliseconds(200));
  const auto before = ReadAllBytes(encrypted);
  const auto size_before = user_dict.Size();
  // Another thread holds the lock, as another writer would.
  std::promise<bool> locked;
  std::promise<void> release;
  std::thread holder([&] {
    azookey::learning::FileLockFailure failure;
    auto lock = azookey::learning::AcquireExclusiveFileLockForPath(user_dict_path, failure);
    locked.set_value(lock.has_value());
    release.get_future().wait();
  });
  const bool held = locked.get_future().get();
  const auto busy = held ? ImportText(dispatcher, 842, good, "overwrite") : std::nullopt;
  release.set_value();
  holder.join();
  ASSERT_TRUE(held);
  ASSERT_TRUE(busy);
  EXPECT_FALSE(busy->ok);
  EXPECT_EQ(busy->error, std::optional<std::string>("busy"));
  EXPECT_EQ(ReadAllBytes(encrypted), before);
  EXPECT_EQ(user_dict.Size(), size_before);
  std::filesystem::remove_all(dir);
}

// Section 6.8, steps 3 and 5: a dictionary that cannot be read again, one that
// blocks saving after a failed load, and one that would grow past the limit
// are refused without a change.
TEST_F(DispatcherTest, ImportUserDictionaryTextRefusesUnreadableBlockedAndOversizedDictionaries) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_states"));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto good = dir / "google.txt";
  WriteTextFile(good, kGoogleDictionary);
  ipc::AddUserWordRequest add;
  add.word = "日本語";
  add.ruby = "にほんご";
  ASSERT_TRUE(dispatcher.Dispatch(
      MakeReq(850, ipc::MessageType::AddUserWord, ipc::BuildAddUserWordRequest(add))));
  const auto encrypted = azookey::learning::EncryptedPathFor(user_dict_path);

  // Past the word limit, in the preview and in the import.
  engine.SetUserDictionaryTextImportWordLimitForTests(2);
  const auto unchanged = ReadAllBytes(encrypted);
  for (const bool dry_run : {true, false}) {
    SCOPED_TRACE(dry_run);
    const auto refused = ImportText(dispatcher, 851, good, "merge", dry_run);
    ASSERT_TRUE(refused);
    EXPECT_FALSE(refused->ok);
    EXPECT_EQ(refused->error, std::optional<std::string>("too_many_words"));
    EXPECT_EQ(ReadAllBytes(encrypted), unchanged);
    EXPECT_EQ(user_dict.Size(), 1u);
  }
  engine.SetUserDictionaryTextImportWordLimitForTests(azookey::learning::kTextImportMaxWords);

  // The file on disk cannot be read again.
  WriteAllBytes(encrypted, "not a dictionary of this test");
  const auto corrupt = ReadAllBytes(encrypted);
  const auto load_failed = ImportText(dispatcher, 852, good);
  ASSERT_TRUE(load_failed);
  EXPECT_EQ(load_failed->error, std::optional<std::string>("load_failed"));
  EXPECT_EQ(ReadAllBytes(encrypted), corrupt);
  EXPECT_EQ(user_dict.Size(), 1u);

  // The served dictionary blocks saving after that failed load.
  EXPECT_FALSE(user_dict.Load());
  ASSERT_TRUE(user_dict.save_blocked());
  const auto blocked = ImportText(dispatcher, 853, good, "merge", true);
  ASSERT_TRUE(blocked);
  EXPECT_EQ(blocked->error, std::optional<std::string>("store_unavailable"));
  EXPECT_EQ(ReadAllBytes(encrypted), corrupt);
  std::filesystem::remove_all(dir);
}

// Section 6.8, steps 1 and 2: the path is checked on the file opened
// (learning-data-management-spec section 5). A junction among the directories
// is followed, a link as the file is refused, and a file over the limit is
// refused before it is read.
TEST_F(DispatcherTest, ImportUserDictionaryTextChecksTheFileItOpens) {
  const auto dir = std::filesystem::path(temp_directory.File("azookey_dispatcher_text_links"));
  std::filesystem::remove_all(dir);
  const auto real = dir / "real";
  std::filesystem::create_directories(real);
  const auto good = real / "google.txt";
  WriteTextFile(good, kGoogleDictionary);
  const auto size_before = user_dict.Size();
  const auto expect_error = [&](const std::optional<ipc::ImportUserDictionaryTextResponse>& r,
                                const char* error) {
    ASSERT_TRUE(r.has_value());
    EXPECT_FALSE(r->ok);
    EXPECT_EQ(r->error, std::optional<std::string>(error));
    EXPECT_FALSE(r->format.has_value());
    EXPECT_EQ(user_dict.Size(), size_before);
  };

  const auto huge = real / "huge.txt";
  WriteTextFile(huge, "");
  std::filesystem::resize_file(huge, azookey::learning::kTextImportMaxBytes + 1);
  expect_error(ImportText(dispatcher, 860, huge), "too_large");
  expect_error(ImportText(dispatcher, 861, dir / "CON" / "google.txt"), "invalid_path");
  // Joined as text: on Windows, operator/ would take "a:b" for a path with the
  // root name "a:" and drop the left side.
  auto stream_parent = dir;
  stream_parent += "/a:b";
  ASSERT_TRUE(stream_parent.is_absolute());
  expect_error(ImportText(dispatcher, 862, stream_parent / "google.txt"), "invalid_path");

  // What could not be set up here is reported as a skip at the end, after the
  // checks that did run.
  std::string not_run;
#ifdef _WIN32
  // A junction (mount point) needs no privilege, unlike a directory symbolic link.
  const auto junction = dir / "junction";
  const std::wstring command =
      L"cmd.exe /c mklink /J \"" + junction.native() + L"\" \"" + real.native() + L"\" >nul 2>&1";
  if (_wsystem(command.c_str()) == 0 && std::filesystem::exists(junction / "google.txt")) {
    const auto through = ImportText(dispatcher, 863, junction / "google.txt", "merge", true);
    ASSERT_TRUE(through);
    EXPECT_TRUE(through->ok) << through->error.value_or("");
    EXPECT_EQ(through->format, std::optional<std::string>("google"));
    EXPECT_EQ(user_dict.Size(), size_before);
    std::filesystem::remove(junction);  // The junction, not its target.
  } else {
    not_run += "could not create a junction here; ";
  }
#endif
  const auto link = dir / "link.txt";
  std::error_code ec;
  std::filesystem::create_symlink(good, link, ec);
  if (!ec) {
    expect_error(ImportText(dispatcher, 864, link), "invalid_path");
  } else {
    not_run += "symbolic links are not available: " + ec.message();
  }
  std::filesystem::remove_all(dir);
  if (!not_run.empty()) GTEST_SKIP() << not_run;
}
