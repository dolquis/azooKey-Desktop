// Runs the pinned onnxruntime.dll. The models are written here as ONNX protobuf bytes, so each
// test states the one property that it changes.
#include <Windows.h>
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <thread>

#include "azookey/core/PlatformPaths.h"
#include "azookey/reranker/OnnxTinyReranker.h"

namespace azookey::reranker {
namespace {

using namespace std::chrono_literals;
using Outcome = TinyRerankOutcome;
using Row = std::array<float, 12>;

constexpr int64_t kDynamic = -1;

std::string Varint(uint64_t value) {
  std::string out;
  for (; value >= 0x80; value >>= 7) out += static_cast<char>((value & 0x7f) | 0x80);
  return out + static_cast<char>(value);
}
std::string Int(int field, uint64_t value) {
  return Varint(static_cast<uint64_t>(field) << 3) + Varint(value);
}
std::string Bytes(int field, const std::string& value) {
  return Varint((static_cast<uint64_t>(field) << 3) | 2) + Varint(value.size()) + value;
}

// TensorProto.DataType
constexpr int kFloat = 1;
constexpr int kDouble = 11;

// ValueInfoProto of a tensor.
std::string Tensor(const std::string& name, std::initializer_list<int64_t> shape,
                   int type = kFloat) {
  std::string dimensions;
  for (const int64_t size : shape) {
    dimensions += Bytes(1, size == kDynamic ? Bytes(2, "batch") : Int(1, size));
  }
  return Bytes(1, name) + Bytes(2, Bytes(1, Int(1, type) + Bytes(2, dimensions)));
}

// TensorProto of float data.
std::string Weights(const std::string& name, int64_t rows, int64_t columns,
                    const std::vector<float>& values) {
  std::string raw(values.size() * sizeof(float), '\0');
  std::memcpy(raw.data(), values.data(), raw.size());
  return Int(1, rows) + Int(1, columns) + Int(2, 1) + Bytes(8, name) + Bytes(9, raw);
}

std::string Node(const std::string& type, std::initializer_list<std::string> inputs,
                 const std::string& output) {
  std::string node;
  for (const auto& input : inputs) node += Bytes(1, input);
  return node + Bytes(2, output) + Bytes(4, type);
}
// An integer AttributeProto to append to a node.
std::string Attribute(const std::string& name, int value) {
  return Bytes(5, Bytes(1, name) + Int(3, static_cast<uint64_t>(value)) + Int(20, 2));
}
std::string MatMul(const std::string& left, const std::string& right, const std::string& output) {
  return Node("MatMul", {left, right}, output);
}

struct Graph {
  std::string input = Tensor("features_v1", {kDynamic, 12});
  std::string output = Tensor("rerank_score", {kDynamic, 1});
  std::string version = "v1";
  // The score is the third feature plus twice the fourth.
  std::vector<std::string> nodes{MatMul("features_v1", "w", "rerank_score")};
  std::vector<std::string> weights{Weights("w", 12, 1, {0, 0, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0})};

  std::string Model() const {
    std::string graph;
    for (const auto& node : nodes) graph += Bytes(1, node);
    graph += Bytes(2, "test");
    for (const auto& weight : weights) graph += Bytes(5, weight);
    graph += Bytes(11, input) + Bytes(12, output);
    std::string model = Int(1, 9) + Bytes(7, graph) + Bytes(8, Int(2, 20));
    if (!version.empty()) model += Bytes(14, Bytes(1, "model_version") + Bytes(2, version));
    return model;
  }
};

// Uncanceled, a forward of kSlowRows rows runs for the order of a second.
constexpr size_t kSlowRows = 4096;
Graph SlowGraph() {
  constexpr int kWidth = 256;
  constexpr int kLayers = 200;
  Graph graph;
  graph.weights = {Weights("up", 12, kWidth, std::vector<float>(12 * kWidth, 1.0f)),
                   Weights("w", kWidth, kWidth, std::vector<float>(kWidth * kWidth, 1.0f / kWidth)),
                   Weights("down", kWidth, 1, std::vector<float>(kWidth, 1.0f / kWidth))};
  graph.nodes = {MatMul("features_v1", "up", "x0")};
  for (int layer = 0; layer < kLayers; ++layer) {
    graph.nodes.push_back(
        MatMul("x" + std::to_string(layer), "w", "x" + std::to_string(layer + 1)));
  }
  graph.nodes.push_back(MatMul("x" + std::to_string(kLayers), "down", "rerank_score"));
  return graph;
}

class OnnxTinyRerankerTest : public testing::Test {
 protected:
  void SetUp() override {
    // The child of a death test exits without TearDown(), so it uses its parent's directory.
    wchar_t inherited[MAX_PATH];
    const DWORD length = GetEnvironmentVariableW(kDirectoryVariable, inherited, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
      temp_ = inherited;
      return;
    }
    temp_ = std::filesystem::temp_directory_path() /
            ("azookey_onnx_reranker_" + std::to_string(GetCurrentProcessId()) + "_" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(std::filesystem::create_directory(temp_));
    ASSERT_TRUE(SetEnvironmentVariableW(kDirectoryVariable, temp_.c_str()));
  }
  void TearDown() override {
    SetEnvironmentVariableW(kDirectoryVariable, nullptr);
    std::error_code error;
    std::filesystem::remove_all(temp_, error);
  }

  // A non-ASCII name, because the model path is the user's.
  std::filesystem::path Write(const std::string& bytes) const {
    const auto path = temp_ / core::Utf8Path("モデル.onnx");
    std::ofstream(path, std::ios::binary) << bytes;
    return path;
  }
  std::string LoadError(const std::filesystem::path& dll, const std::filesystem::path& model) {
    try {
      return LoadOnnxTinyReranker(dll, model) ? "loaded" : "null";
    } catch (const TinyRerankerError& error) {
      return error.code();
    }
  }
  std::string LoadError(const Graph& graph) { return LoadError(dll_, Write(graph.Model())); }

  static constexpr wchar_t kDirectoryVariable[] = L"AZOOKEY_ONNX_TINY_RERANKER_TEST_DIR";
  std::filesystem::path temp_;
  const std::filesystem::path dll_ =
      std::filesystem::path(AZOOKEY_ONNXRUNTIME_DLL).make_preferred();
};

TEST_F(OnnxTinyRerankerTest, ScoresEveryRowOfADynamicBatch) {
  const auto runtime = LoadOnnxTinyReranker(dll_, Write(Graph{}.Model()));
  const std::atomic<bool> stop{false};
  for (const size_t count : {size_t{1}, size_t{30}}) {
    std::vector<Row> rows(count);
    for (size_t i = 0; i < count; ++i) {
      rows[i][2] = static_cast<float>(i);
      rows[i][3] = 0.25f;
    }
    const auto scores = runtime->Infer(rows, stop);
    ASSERT_EQ(scores.size(), count);
    for (size_t i = 0; i < count; ++i) EXPECT_FLOAT_EQ(scores[i], static_cast<float>(i) + 0.5f);
  }
}

TEST_F(OnnxTinyRerankerTest, RejectsAModelThatIsNotTheV1Graph) {
  EXPECT_EQ(LoadError(Graph{}), "loaded");
  const auto rejects = [this](const char* what, auto change) {
    SCOPED_TRACE(what);
    Graph graph;
    change(graph);
    EXPECT_EQ(LoadError(graph), "schema_mismatch");
  };
  rejects("feature count", [](Graph& graph) {
    graph.input = Tensor("features_v1", {kDynamic, 13});
    graph.weights = {Weights("w", 13, 1, std::vector<float>(13, 1.0f))};
  });
  rejects("fixed batch", [](Graph& graph) { graph.input = Tensor("features_v1", {30, 12}); });
  rejects("input name", [](Graph& graph) {
    graph.input = Tensor("features_v2", {kDynamic, 12});
    graph.nodes = {MatMul("features_v2", "w", "rerank_score")};
  });
  rejects("output name", [](Graph& graph) {
    graph.output = Tensor("score", {kDynamic, 1});
    graph.nodes = {MatMul("features_v1", "w", "score")};
  });
  rejects("output width", [](Graph& graph) {
    graph.output = Tensor("rerank_score", {kDynamic, 2});
    graph.weights = {Weights("w", 12, 2, std::vector<float>(24, 1.0f))};
  });
  rejects("input type", [](Graph& graph) {
    graph.input = Tensor("features_v1", {kDynamic, 12}, kDouble);
    graph.nodes = {Node("Cast", {"features_v1"}, "x") + Attribute("to", kFloat),
                   MatMul("x", "w", "rerank_score")};
  });
  rejects("output type", [](Graph& graph) {
    graph.output = Tensor("rerank_score", {kDynamic, 1}, kDouble);
    graph.nodes = {MatMul("features_v1", "w", "x"),
                   Node("Cast", {"x"}, "rerank_score") + Attribute("to", kDouble)};
  });
  // Its first two dimensions match, so only the rank tells it apart.
  rejects("rank", [](Graph& graph) {
    graph.input = Tensor("features_v1", {kDynamic, 12, 1});
    graph.nodes = {Node("Flatten", {"features_v1"}, "x"), MatMul("x", "w", "rerank_score")};
  });
  rejects("LightGBM baseline", [](Graph& graph) { graph.version = "v0"; });
  rejects("no version", [](Graph& graph) { graph.version.clear(); });
}

TEST_F(OnnxTinyRerankerTest, RejectsScoresThatDoNotMatchTheRows) {
  Graph graph;
  // Doubles the rows. The declared schema cannot show it, because the batch size is dynamic.
  graph.nodes = {Node("Concat", {"features_v1", "features_v1"}, "x") + Attribute("axis", 0),
                 MatMul("x", "w", "rerank_score")};
  const auto runtime = LoadOnnxTinyReranker(dll_, Write(graph.Model()));
  const std::atomic<bool> stop{false};
  try {
    (void)runtime->Infer(std::vector<Row>(2), stop);
    FAIL() << "four scores for two rows were accepted";
  } catch (const TinyRerankerError& error) {
    EXPECT_STREQ(error.code(), "infer_error");
  }
}

TEST_F(OnnxTinyRerankerTest, NamesTheReasonThatNothingCanBeLoaded) {
  const auto model = Write(Graph{}.Model());
  wchar_t system[MAX_PATH];
  ASSERT_NE(GetSystemDirectoryW(system, MAX_PATH), 0u);
  EXPECT_EQ(LoadError(temp_ / "onnxruntime.dll", model), "dll_not_found");
  EXPECT_EQ(LoadError("onnxruntime.dll", model), "dll_not_found");
  EXPECT_EQ(LoadError(model, model), "dll_load_failed");
  EXPECT_EQ(LoadError(std::filesystem::path(system) / "version.dll", model), "dll_entry_missing");
  // A failure does not stick to the process.
  EXPECT_EQ(LoadError(dll_, model), "loaded");
  EXPECT_EQ(LoadError(dll_, temp_ / "missing.onnx"), "session_failed");
  EXPECT_EQ(LoadError(dll_, Write("not a model")), "session_failed");
}

TEST_F(OnnxTinyRerankerTest, RunsBehindTheWatchdogWithTheDllBesideTheExecutable) {
  TinyRerankerRuntime owner;
  TinyRerankerConfig config;
  config.enabled = true;
  config.model_path = core::PathToUtf8(Write(Graph{}.Model()));
  owner.SetConfig(config);
  // The production factory, with a watchdog that a slow machine does not trip.
  owner.SetFactoryForTests(OnnxTinyRerankerFactory(), 2s);
  ASSERT_TRUE(owner.WaitForLoad(10s)) << owner.load_error();
  std::vector<core::Candidate> candidates{{"先", "", 1.0}, {"後", "", 0.9}};
  const std::array user{UserSignals{0.0, 0.0}, UserSignals{1.0, 0.0}};
  const auto batch = PrepareTinyRerankerBatch(candidates, user);
  ASSERT_EQ(owner.Apply(candidates, false, nullptr, {}, &batch), Outcome::Applied);
  EXPECT_EQ(candidates.front().surface, "後");
  EXPECT_NEAR(candidates.front().score, 1.05, 1e-6);
}

TEST_F(OnnxTinyRerankerTest, CancelInterruptsARunningForward) {
  const auto runtime = LoadOnnxTinyReranker(dll_, Write(SlowGraph().Model()));
  const std::vector<Row> rows(kSlowRows);
  // stop stays false, so only Cancel() can end the forward early.
  const std::atomic<bool> stop{false};
  std::packaged_task<std::vector<float>()> work([&] { return runtime->Infer(rows, stop); });
  auto result = work.get_future();
  std::thread worker(std::move(work));
  do {
    runtime->Cancel();
  } while (result.wait_for(1ms) != std::future_status::ready);
  worker.join();
  EXPECT_THROW(result.get(), TinyRerankerError);

  const std::atomic<bool> stopped{true};
  EXPECT_THROW(runtime->Infer(rows, stopped), TinyRerankerError);
  runtime->Cancel();
  // Neither a canceled forward nor a late Cancel() spoils the session.
  EXPECT_EQ(runtime->Infer(std::vector<Row>(1), stop).size(), 1u);
}

// Each child process ends while another thread, which has already used ONNX Runtime once, calls it
// over and over. The exit therefore always meets a call in progress.
using OnnxTinyRerankerDeathTest = OnnxTinyRerankerTest;

TEST_F(OnnxTinyRerankerDeathTest, ProcessExitsCleanlyDuringAForward) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const auto model = Write(SlowGraph().Model());
  EXPECT_EXIT(
      {
        auto runtime = LoadOnnxTinyReranker(dll_, model);
        // The forward owns the session, as in TinyRerankerRuntime after a reset.
        std::promise<void> entered;
        auto started = entered.get_future();
        std::thread([session = std::move(runtime), &entered] {
          const std::vector<Row> rows(kSlowRows);
          const std::atomic<bool> stop{false};
          (void)session->Infer(std::vector<Row>(1), stop);
          entered.set_value();
          for (;;) (void)session->Infer(rows, stop);
        }).detach();
        started.wait();
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST_F(OnnxTinyRerankerDeathTest, ProcessExitsCleanlyDuringALoad) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const auto model = Write(SlowGraph().Model());
  EXPECT_EXIT(
      {
        TinyRerankerConfig config;
        config.enabled = true;
        config.model_path = core::PathToUtf8(model);
        // Leaked, so that the exit does not wait for the load.
        auto* owner = new TinyRerankerRuntime;
        owner->SetConfig(config);
        std::promise<void> entered;
        auto started = entered.get_future();
        owner->SetFactoryForTests([&](const auto& path) -> std::shared_ptr<ITinyRerankerRuntime> {
          // Kept, because this test is about loads and not about freeing a session.
          auto& loaded = *new std::vector<std::shared_ptr<ITinyRerankerRuntime>>;
          loaded.push_back(LoadOnnxTinyReranker(dll_, path));
          entered.set_value();
          for (;;) loaded.push_back(LoadOnnxTinyReranker(dll_, path));
        });
        (void)owner->WaitForLoad(0ms);
        started.wait();
        std::exit(0);
      },
      testing::ExitedWithCode(0), "");
}

}  // namespace
}  // namespace azookey::reranker
