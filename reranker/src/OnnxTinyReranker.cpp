#include "azookey/reranker/OnnxTinyReranker.h"

#ifdef AZOOKEY_WITH_ONNXRUNTIME

#include <Windows.h>
#include <onnxruntime_c_api.h>

#include <map>
#include <mutex>
#include <string_view>

namespace azookey::reranker {
namespace {

constexpr char kInputName[] = "features_v1";
constexpr char kOutputName[] = "rerank_score";
constexpr char kModelVersion[] = "v1";
constexpr int64_t kFeatureCount = 12;
constexpr char kSessionError[] = "session_failed";
constexpr char kSchemaError[] = "schema_mismatch";
constexpr char kInferError[] = "infer_error";

struct Ort {
  const OrtApi* api{};
  const OrtEnv* env{};
};

template <typename T>
using OrtPtr = std::unique_ptr<T, void(ORT_API_CALL*)(T*)>;

// ORT messages can quote the model path, so only the fixed code leaves this file.
void Check(const OrtApi& api, OrtStatus* status, const char* code) {
  if (!status) return;
  api.ReleaseStatus(status);
  throw TinyRerankerError(code);
}

// Calls an OrtApi function that creates an object, and returns the object with its deleter.
template <typename T, typename Create>
OrtPtr<T> Make(void(ORT_API_CALL* release)(T*), const char* code, const OrtApi& api,
               Create&& create) {
  T* raw = nullptr;
  Check(api, create(&raw), code);
  return OrtPtr<T>(raw, release);
}

Ort CreateOrt(const std::filesystem::path& dll) {
  std::error_code error;
  if (!dll.is_absolute() || !std::filesystem::is_regular_file(dll, error)) {
    throw TinyRerankerError("dll_not_found");
  }
  // System32 can hold another onnxruntime.dll, so the name alone is never enough.
  const HMODULE module = LoadLibraryExW(
      dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  if (!module) throw TinyRerankerError("dll_load_failed");
  const auto get_api_base =
      reinterpret_cast<decltype(&OrtGetApiBase)>(GetProcAddress(module, "OrtGetApiBase"));
  if (!get_api_base) throw TinyRerankerError("dll_entry_missing");
  const OrtApiBase* base = get_api_base();
  const OrtApi* api = base ? base->GetApi(ORT_API_VERSION) : nullptr;
  if (!api) throw TinyRerankerError("api_version_mismatch");
  auto env = Make<OrtEnv>(api->ReleaseEnv, "env_failed", *api, [&](OrtEnv** out) {
    return api->CreateEnv(ORT_LOGGING_LEVEL_FATAL, "azookey", out);
  });
  // Before any other use of the environment (docs/decisions/2026-12-04-onnx-runtime-telemetry.md).
  Check(*api, api->DisableTelemetryEvents(env.get()), "telemetry_opt_out_failed");
  return {api, env.release()};
}

// The DLL and its environment are never released: unloading or freeing them while a forward still
// runs crashes, including during process exit. A failure is not cached, so a reload retries it.
Ort SharedOrt(const std::filesystem::path& dll) {
  static auto& mutex = *new std::mutex;
  static auto& loaded = *new std::map<std::filesystem::path, Ort>;
  std::lock_guard<std::mutex> lock(mutex);
  const auto found = loaded.find(dll);
  if (found != loaded.end()) return found->second;
  return loaded.emplace(dll, CreateOrt(dll)).first->second;
}

class OnnxTinyReranker final : public ITinyRerankerRuntime {
 public:
  OnnxTinyReranker(Ort ort, const std::filesystem::path& model)
      : api_(*ort.api),
        memory_(Make<OrtMemoryInfo>(api_.ReleaseMemoryInfo, kSessionError, api_,
                                    [&](OrtMemoryInfo** out) {
                                      return api_.CreateCpuMemoryInfo(OrtArenaAllocator,
                                                                      OrtMemTypeDefault, out);
                                    })),
        session_(CreateSession(ort, model)) {
    CheckSchema();
  }

  std::vector<float> Infer(std::span<const std::array<float, 12>> features,
                           const std::atomic<bool>& stop) override {
    auto options =
        Make<OrtRunOptions>(api_.ReleaseRunOptions, kInferError, api_,
                            [&](OrtRunOptions** out) { return api_.CreateRunOptions(out); });
    const std::array<int64_t, 2> shape{static_cast<int64_t>(features.size()), kFeatureCount};
    // ORT does not write to an input tensor; the C API only lacks a const overload.
    auto* data = const_cast<std::array<float, 12>*>(features.data());
    auto input = Make<OrtValue>(api_.ReleaseValue, kInferError, api_, [&](OrtValue** out) {
      return api_.CreateTensorWithDataAsOrtValue(memory_.get(), data, features.size_bytes(),
                                                 shape.data(), shape.size(),
                                                 ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, out);
    });

    const ActiveRun active(*this, options.get());
    // Cancel() before the registration found nothing to stop, but its stop flag is visible here.
    if (stop.load(std::memory_order_relaxed)) throw TinyRerankerError(kInferError);
    const char* const input_names[]{kInputName};
    const char* const output_names[]{kOutputName};
    const OrtValue* const inputs[]{input.get()};
    auto output = Make<OrtValue>(api_.ReleaseValue, kInferError, api_, [&](OrtValue** out) {
      return api_.Run(session_.get(), options.get(), input_names, inputs, 1, output_names, 1, out);
    });

    auto info =
        Make<OrtTensorTypeAndShapeInfo>(api_.ReleaseTensorTypeAndShapeInfo, kInferError, api_,
                                        [&](OrtTensorTypeAndShapeInfo** out) {
                                          return api_.GetTensorTypeAndShape(output.get(), out);
                                        });
    size_t count = 0;
    Check(api_, api_.GetTensorShapeElementCount(info.get(), &count), kInferError);
    if (count != features.size()) throw TinyRerankerError(kInferError);
    void* scores = nullptr;
    Check(api_, api_.GetTensorMutableData(output.get(), &scores), kInferError);
    const auto* first = static_cast<const float*>(scores);
    return {first, first + count};
  }

  void Cancel() noexcept override {
    std::lock_guard<std::mutex> lock(active_mutex_);
    if (!active_) return;
    // ORT checks this between nodes. A failure leaves the forward to finish by itself.
    if (OrtStatus* status = api_.RunOptionsSetTerminate(active_)) api_.ReleaseStatus(status);
  }

 private:
  class ActiveRun {
   public:
    ActiveRun(OnnxTinyReranker& owner, OrtRunOptions* options) : owner_(owner) {
      std::lock_guard<std::mutex> lock(owner_.active_mutex_);
      owner_.active_ = options;
    }
    ~ActiveRun() {
      std::lock_guard<std::mutex> lock(owner_.active_mutex_);
      owner_.active_ = nullptr;
    }
    ActiveRun(const ActiveRun&) = delete;
    ActiveRun& operator=(const ActiveRun&) = delete;

   private:
    OnnxTinyReranker& owner_;
  };

  OrtPtr<OrtSession> CreateSession(Ort ort, const std::filesystem::path& model) const {
    auto options = Make<OrtSessionOptions>(
        api_.ReleaseSessionOptions, kSessionError, api_,
        [&](OrtSessionOptions** out) { return api_.CreateSessionOptions(out); });
    // More threads do not make this small model faster (docs/neural-reranker-spec.md section 7.3).
    Check(api_, api_.SetIntraOpNumThreads(options.get(), 1), kSessionError);
    Check(api_, api_.SetInterOpNumThreads(options.get(), 1), kSessionError);
    Check(api_, api_.SetSessionExecutionMode(options.get(), ORT_SEQUENTIAL), kSessionError);
    return Make<OrtSession>(api_.ReleaseSession, kSessionError, api_, [&](OrtSession** out) {
      return api_.CreateSession(ort.env, model.c_str(), options.get(), out);
    });
  }

  void CheckTensor(const OrtTypeInfo& type, int64_t columns) const {
    const OrtTensorTypeAndShapeInfo* tensor = nullptr;
    Check(api_, api_.CastTypeInfoToTensorInfo(&type, &tensor), kSchemaError);
    if (!tensor) throw TinyRerankerError(kSchemaError);
    auto element = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    Check(api_, api_.GetTensorElementType(tensor, &element), kSchemaError);
    size_t rank = 0;
    Check(api_, api_.GetDimensionsCount(tensor, &rank), kSchemaError);
    std::array<int64_t, 2> dimensions{};
    if (element != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || rank != dimensions.size()) {
      throw TinyRerankerError(kSchemaError);
    }
    Check(api_, api_.GetDimensions(tensor, dimensions.data(), dimensions.size()), kSchemaError);
    // A dynamic batch dimension is reported as -1.
    if (dimensions[0] != -1 || dimensions[1] != columns) {
      throw TinyRerankerError(kSchemaError);
    }
  }

  // The model must be exactly the v1 graph of section 4, because every forward trusts its shape.
  void CheckSchema() const {
    size_t inputs = 0;
    size_t outputs = 0;
    Check(api_, api_.SessionGetInputCount(session_.get(), &inputs), kSchemaError);
    Check(api_, api_.SessionGetOutputCount(session_.get(), &outputs), kSchemaError);
    if (inputs != 1 || outputs != 1) throw TinyRerankerError(kSchemaError);

    OrtAllocator* allocator = nullptr;
    Check(api_, api_.GetAllocatorWithDefaultOptions(&allocator), kSchemaError);
    const auto expect_text = [&](OrtStatus* status, char* text, std::string_view expected) {
      Check(api_, status, kSchemaError);
      const bool matches = text && text == expected;
      if (text) Check(api_, api_.AllocatorFree(allocator, text), kSchemaError);
      if (!matches) throw TinyRerankerError(kSchemaError);
    };
    char* text = nullptr;
    OrtStatus* status = api_.SessionGetInputName(session_.get(), 0, allocator, &text);
    expect_text(status, text, kInputName);
    text = nullptr;
    status = api_.SessionGetOutputName(session_.get(), 0, allocator, &text);
    expect_text(status, text, kOutputName);
    const auto metadata = Make<OrtModelMetadata>(
        api_.ReleaseModelMetadata, kSchemaError, api_,
        [&](OrtModelMetadata** out) { return api_.SessionGetModelMetadata(session_.get(), out); });
    text = nullptr;
    status = api_.ModelMetadataLookupCustomMetadataMap(metadata.get(), allocator, "model_version",
                                                       &text);
    expect_text(status, text, kModelVersion);

    const auto input_type = Make<OrtTypeInfo>(
        api_.ReleaseTypeInfo, kSchemaError, api_,
        [&](OrtTypeInfo** out) { return api_.SessionGetInputTypeInfo(session_.get(), 0, out); });
    CheckTensor(*input_type, kFeatureCount);
    const auto output_type = Make<OrtTypeInfo>(
        api_.ReleaseTypeInfo, kSchemaError, api_,
        [&](OrtTypeInfo** out) { return api_.SessionGetOutputTypeInfo(session_.get(), 0, out); });
    CheckTensor(*output_type, 1);
  }

  const OrtApi& api_;
  OrtPtr<OrtMemoryInfo> memory_;
  OrtPtr<OrtSession> session_;
  std::mutex active_mutex_;
  OrtRunOptions* active_{};
};

std::filesystem::path DllBesideExecutable() {
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD size =
        GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size == 0) throw TinyRerankerError("dll_not_found");
    if (size < buffer.size()) {
      buffer.resize(size);
      return std::filesystem::path(buffer).parent_path() / L"onnxruntime.dll";
    }
    buffer.resize(buffer.size() * 2);
  }
}

}  // namespace

TinyRerankerRuntime::Factory OnnxTinyRerankerFactory() {
  return [](const std::filesystem::path& model) {
    return LoadOnnxTinyReranker(DllBesideExecutable(), model);
  };
}

std::shared_ptr<ITinyRerankerRuntime> LoadOnnxTinyReranker(const std::filesystem::path& dll,
                                                           const std::filesystem::path& model) {
  return std::make_shared<OnnxTinyReranker>(SharedOrt(dll), model);
}

}  // namespace azookey::reranker

#else

namespace azookey::reranker {

TinyRerankerRuntime::Factory OnnxTinyRerankerFactory() { return {}; }

std::shared_ptr<ITinyRerankerRuntime> LoadOnnxTinyReranker(const std::filesystem::path&,
                                                           const std::filesystem::path&) {
  throw TinyRerankerError("runtime_unavailable");
}

}  // namespace azookey::reranker

#endif
