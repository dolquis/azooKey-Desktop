#pragma once

#include <filesystem>
#include <memory>

#include "azookey/reranker/TinyRerankerRuntime.h"

namespace azookey::reranker {

// Loads tiny_reranker.onnx with the onnxruntime.dll beside the running executable
// (docs/neural-reranker-spec.md section 7.3). Empty in a build without ONNX Runtime.
TinyRerankerRuntime::Factory OnnxTinyRerankerFactory();

// The same with an explicit absolute DLL path. Throws TinyRerankerError. The DLL and its
// environment stay loaded until the process ends; only the returned session is freed.
std::shared_ptr<ITinyRerankerRuntime> LoadOnnxTinyReranker(const std::filesystem::path& dll,
                                                           const std::filesystem::path& model);

}  // namespace azookey::reranker
