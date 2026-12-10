#include "azookey/host/ZenzaiModelConverter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "ModelDiagnostics.h"
#include "azookey/core/PlatformPaths.h"
#include "azookey/core/Utf8.h"

#ifndef AZOOKEY_WITH_LLAMA_CPP
#define AZOOKEY_WITH_LLAMA_CPP 0
#endif

#if AZOOKEY_WITH_LLAMA_CPP
#include <ggml-backend.h>
#include <gguf.h>
#include <llama.h>
#endif

namespace azookey::host {

namespace {

constexpr std::array<char, 4> kGgufMagic{'G', 'G', 'U', 'F'};
constexpr std::string_view kGgufPreTokenizerKey = "tokenizer.ggml.pre";
constexpr std::string_view kGgufEosTokenIdKey = "tokenizer.ggml.eos_token_id";
#if AZOOKEY_WITH_LLAMA_CPP
constexpr std::string_view kGgufTokensKey = "tokenizer.ggml.tokens";
constexpr std::string_view kGgufTokenTypesKey = "tokenizer.ggml.token_type";
#endif
constexpr std::string_view kZenzaiPreTokenizer = "gpt2-small-japanese-char";
constexpr std::string_view kGpt2PreTokenizer = "gpt-2";
constexpr std::string_view kBosTokenPiece = "<s>";
constexpr std::string_view kEosTokenPiece = "</s>";
constexpr double kZenzaiScoreFloor = 0.3;
constexpr double kZenzaiScoreCeil = 1.4;
// Keep aligned with settings/mvp-settings.schema.json maxContextLength.maximum.
constexpr size_t kMaxLeftContextCodepoints = 30;
constexpr int32_t kMaxNewTokens = 64;
constexpr size_t kMaxModelCandidates = 4;

struct GeneratedCandidate {
  std::string surface;
  double total_logprob{};
  int32_t token_count{};
  // Cut off by the deadline or the token limit before end-of-sequence. Such a surface may end
  // inside a UTF-8 sequence and has not paid for end-of-sequence, so it ranks behind every
  // completed candidate.
  bool unfinished{};
};

size_t RequestedCandidateLimit(const core::ConversionContext& context) {
  if (context.live || context.max_candidates == 1) {
    return 1;
  }
  if (context.max_candidates > 0) {
    return std::min<size_t>(context.max_candidates, kMaxModelCandidates);
  }
  return kMaxModelCandidates;
}

uint32_t ReadLe32(const std::array<unsigned char, 4>& bytes) {
  return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
         (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
}

#if AZOOKEY_WITH_LLAMA_CPP
class LlamaLogCapture {
 public:
  LlamaLogCapture() : lock_(CaptureMutex()) {
    std::call_once(LogCallbackOnce(), [] { llama_log_set(&CaptureLog, nullptr); });
    ActiveCapture() = this;
  }

  ~LlamaLogCapture() { ActiveCapture() = nullptr; }

  LlamaLogCapture(const LlamaLogCapture&) = delete;
  LlamaLogCapture& operator=(const LlamaLogCapture&) = delete;

  std::string error() const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    const auto first = error_.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
      return {};
    }
    const auto last = error_.find_last_not_of(" \t\r\n");
    return error_.substr(first, last - first + 1);
  }

 private:
  static constexpr size_t kMaxCapturedErrorBytes = 4096;

  static std::mutex& CaptureMutex() {
    static std::mutex mutex;
    return mutex;
  }

  static std::once_flag& LogCallbackOnce() {
    static std::once_flag flag;
    return flag;
  }

  static LlamaLogCapture*& ActiveCapture() {
    thread_local LlamaLogCapture* capture = nullptr;
    return capture;
  }

  static void CaptureLog(ggml_log_level level, const char* text, void*) {
    if (!text) {
      return;
    }

    detail::WriteModelDiagnostic(text);

    auto* capture = ActiveCapture();
    if (!capture) {
      return;
    }
    std::lock_guard<std::mutex> lock(capture->error_mutex_);
    if (level == GGML_LOG_LEVEL_ERROR) {
      capture->capturing_continuation_ = true;
    } else if (level != GGML_LOG_LEVEL_CONT) {
      capture->capturing_continuation_ = false;
    }
    if (level != GGML_LOG_LEVEL_ERROR &&
        !(level == GGML_LOG_LEVEL_CONT && capture->capturing_continuation_)) {
      return;
    }

    const size_t remaining = kMaxCapturedErrorBytes - capture->error_.size();
    capture->error_.append(text, std::min(remaining, std::char_traits<char>::length(text)));
  }

  std::unique_lock<std::mutex> lock_;
  mutable std::mutex error_mutex_;
  std::string error_;
  bool capturing_continuation_{false};
};

std::optional<ZenzaiTokenizerMetadata> ReadGgufTokenizerMetadata(const std::string& path) {
  const gguf_init_params params{
      /* .no_alloc = */ true,
      /* .ctx = */ nullptr,
  };
  std::unique_ptr<gguf_context, decltype(&gguf_free)> context(
      gguf_init_from_file(path.c_str(), params), &gguf_free);
  if (!context) {
    return std::nullopt;
  }

  ZenzaiTokenizerMetadata metadata;
  const auto pre_tokenizer_key = gguf_find_key(context.get(), kGgufPreTokenizerKey.data());
  if (pre_tokenizer_key >= 0 &&
      gguf_get_kv_type(context.get(), pre_tokenizer_key) == GGUF_TYPE_STRING) {
    const char* value = gguf_get_val_str(context.get(), pre_tokenizer_key);
    if (value) {
      metadata.pre_tokenizer = value;
    }
  }

  const auto eos_token_id_key = gguf_find_key(context.get(), kGgufEosTokenIdKey.data());
  if (eos_token_id_key >= 0 &&
      gguf_get_kv_type(context.get(), eos_token_id_key) == GGUF_TYPE_UINT32) {
    metadata.eos_token_id = gguf_get_val_u32(context.get(), eos_token_id_key);
  }

  const auto tokens_key = gguf_find_key(context.get(), kGgufTokensKey.data());
  if (tokens_key >= 0 && gguf_get_kv_type(context.get(), tokens_key) == GGUF_TYPE_ARRAY &&
      gguf_get_arr_type(context.get(), tokens_key) == GGUF_TYPE_STRING) {
    const auto token_count = gguf_get_arr_n(context.get(), tokens_key);
    metadata.vocabulary.reserve(token_count);
    for (size_t i = 0; i < token_count; ++i) {
      const char* token = gguf_get_arr_str(context.get(), tokens_key, i);
      metadata.vocabulary.emplace_back(token ? token : "");
    }
  }

  const auto token_types_key = gguf_find_key(context.get(), kGgufTokenTypesKey.data());
  if (token_types_key >= 0 && gguf_get_kv_type(context.get(), token_types_key) == GGUF_TYPE_ARRAY &&
      gguf_get_arr_type(context.get(), token_types_key) == GGUF_TYPE_INT32) {
    const auto type_count = gguf_get_arr_n(context.get(), token_types_key);
    const auto* types =
        static_cast<const int32_t*>(gguf_get_arr_data(context.get(), token_types_key));
    if (types) {
      metadata.token_types.assign(types, types + type_count);
    }
  }
  return metadata;
}
#endif

void AppendDebugTag(std::string& debug_info, const std::string& tag) {
  if (debug_info.empty()) {
    debug_info = tag;
    return;
  }
  debug_info += ";" + tag;
}

using core::AppendUtf8;
using core::DecodeNextUtf8;
using core::TakeLastUtf8Codepoints;

bool IsValidUtf8String(const std::string& input) {
  for (size_t offset = 0; offset < input.size();) {
    char32_t codepoint = 0;
    if (!DecodeNextUtf8(input, offset, codepoint)) {
      return false;
    }
  }
  return true;
}

std::optional<size_t> CompleteUtf8PrefixLength(const std::string& input) {
  for (size_t offset = 0; offset < input.size();) {
    const size_t start = offset;
    char32_t codepoint = 0;
    if (DecodeNextUtf8(input, offset, codepoint)) {
      continue;
    }

    const auto first = static_cast<unsigned char>(input[start]);
    size_t width = 0;
    if ((first & 0xE0) == 0xC0) {
      width = 2;
    } else if ((first & 0xF0) == 0xE0) {
      width = 3;
    } else if ((first & 0xF8) == 0xF0) {
      width = 4;
    }
    if (width == 0 || start + width <= input.size()) {
      return std::nullopt;
    }
    for (size_t i = start + 1; i < input.size(); ++i) {
      if ((static_cast<unsigned char>(input[i]) & 0xC0) != 0x80) {
        return std::nullopt;
      }
    }
    return start;
  }
  return input.size();
}

std::optional<std::string> UsableGeneratedSurface(const GeneratedCandidate& candidate) {
  if (candidate.surface.empty()) {
    return std::nullopt;
  }
  if (IsValidUtf8String(candidate.surface)) {
    // A Private Use character is never a conversion result; the prompt's own control markers
    // live there, so a surface holding one is a broken generation.
    if (ContainsPrivateUseCodepoint(candidate.surface)) {
      return std::nullopt;
    }
    return candidate.surface;
  }
  if (!candidate.unfinished) {
    return std::nullopt;
  }
  const auto prefix_length = CompleteUtf8PrefixLength(candidate.surface);
  if (!prefix_length || *prefix_length == 0 || *prefix_length >= candidate.surface.size()) {
    return std::nullopt;
  }
  auto prefix = candidate.surface.substr(0, *prefix_length);
  if (ContainsPrivateUseCodepoint(prefix)) {
    return std::nullopt;
  }
  return prefix;
}

bool IsCanceled(const core::ConversionContext& context) {
  return context.cancel && context.cancel->load(std::memory_order_relaxed);
}

bool DeadlineExpired(const core::ConversionContext& context) {
  return context.deadline && std::chrono::steady_clock::now() >= *context.deadline;
}

std::string Utf8(char32_t codepoint) {
  std::string output;
  AppendUtf8(output, codepoint);
  return output;
}

std::string ToKatakana(const std::string& input) {
  std::string output;
  output.reserve(input.size());
  for (size_t offset = 0; offset < input.size();) {
    char32_t codepoint = 0;
    DecodeNextUtf8(input, offset, codepoint);
    if (codepoint >= U'\u3041' && codepoint <= U'\u3096') {
      codepoint += 0x60;
    }
    AppendUtf8(output, codepoint);
  }
  return output;
}

size_t CountUtf8Codepoints(const std::string& input) {
  size_t count = 0;
  for (size_t offset = 0; offset < input.size();) {
    char32_t ignored = 0;
    DecodeNextUtf8(input, offset, ignored);
    ++count;
  }
  return count;
}

// Drops U+EE00..U+EEFF (UTF-8 EE B8 80 .. EE BB BF), the range the prompt draws its control
// markers from, so user text cannot be read as a marker. Other bytes are kept as they are.
std::string StripZenzaiControlMarkers(const std::string& text) {
  std::string output;
  output.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    if (static_cast<unsigned char>(text[i]) == 0xEE && i + 2 < text.size()) {
      const auto b1 = static_cast<unsigned char>(text[i + 1]);
      const auto b2 = static_cast<unsigned char>(text[i + 2]);
      if (b1 >= 0xB8 && b1 <= 0xBB && b2 >= 0x80 && b2 <= 0xBF) {
        i += 3;
        continue;
      }
    }
    output.push_back(text[i]);
    ++i;
  }
  return output;
}

std::string CleanLeftContext(const std::string& raw_preceding_text) {
  const auto preceding_text = StripZenzaiControlMarkers(raw_preceding_text);
  const auto last_break = preceding_text.find_last_of("\r\n");
  std::string context =
      last_break == std::string::npos ? preceding_text : preceding_text.substr(last_break + 1);
  while (!context.empty() && std::isspace(static_cast<unsigned char>(context.front())) != 0) {
    context.erase(context.begin());
  }
  return TakeLastUtf8Codepoints(context, kMaxLeftContextCodepoints);
}

int32_t MaxNewTokensForReading(const std::string& kana) {
  const auto count = CountUtf8Codepoints(kana);
  const auto budget = static_cast<int32_t>(std::min<size_t>(kMaxNewTokens, count * 2 + 8));
  return std::max<int32_t>(1, budget);
}

double NormalizeLogprob(double total_logprob, int32_t token_count) {
  if (token_count <= 0 || !std::isfinite(total_logprob)) {
    return kZenzaiScoreFloor;
  }
  const auto avg = std::min(0.0, total_logprob / static_cast<double>(token_count));
  const auto prob_geo = std::clamp(std::exp(avg), 0.0, 1.0);
  return kZenzaiScoreFloor + (kZenzaiScoreCeil - kZenzaiScoreFloor) * prob_geo;
}

std::string FormatDouble(double value) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(4) << value;
  return oss.str();
}

void DedupBySurface(std::vector<core::Candidate>& candidates) {
  std::vector<core::Candidate> deduped;
  deduped.reserve(candidates.size());
  for (auto& candidate : candidates) {
    auto existing = std::find_if(deduped.begin(), deduped.end(), [&](const auto& item) {
      return item.surface == candidate.surface;
    });
    if (existing == deduped.end()) {
      deduped.push_back(std::move(candidate));
    } else if (candidate.score > existing->score) {
      core::PreserveRerankSignals(candidate, *existing);
      *existing = std::move(candidate);
    } else {
      core::PreserveRerankSignals(*existing, candidate);
    }
  }
  candidates = std::move(deduped);
}

void SortAndLimitModelCandidates(std::vector<core::Candidate>& candidates, size_t limit) {
  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const auto& lhs, const auto& rhs) { return lhs.score > rhs.score; });
  if (candidates.size() > limit) {
    candidates.resize(limit);
  }
}

#if AZOOKEY_WITH_LLAMA_CPP
// Best rank score per distinct usable surface.
std::vector<double> SaneUniqueGeneratedScores(const std::vector<GeneratedCandidate>& candidates) {
  std::vector<std::string> seen_surfaces;
  std::vector<double> scores;
  seen_surfaces.reserve(candidates.size());
  scores.reserve(candidates.size());
  for (const auto& candidate : candidates) {
    const auto surface = UsableGeneratedSurface(candidate);
    if (!surface) {
      continue;
    }
    const double score = BeamRankScore(candidate.total_logprob, candidate.token_count);
    const auto seen = std::find(seen_surfaces.begin(), seen_surfaces.end(), *surface);
    if (seen != seen_surfaces.end()) {
      auto& kept = scores[static_cast<size_t>(std::distance(seen_surfaces.begin(), seen))];
      kept = std::max(kept, score);
      continue;
    }
    seen_surfaces.push_back(*surface);
    scores.push_back(score);
  }
  return scores;
}

class LlamaBackendSession {
 public:
  LlamaBackendSession() { llama_backend_init(); }
  ~LlamaBackendSession() { llama_backend_free(); }
};

LlamaBackendSession& LlamaBackend() {
  static LlamaBackendSession session;
  return session;
}

// Tokens the beam never selects: control tokens that do not end generation (spec §5).
std::vector<uint8_t> ExcludedChoiceTokens(const llama_vocab* vocab) {
  const auto vocab_size = llama_vocab_n_tokens(vocab);
  std::vector<uint8_t> excluded(static_cast<size_t>(std::max<int32_t>(0, vocab_size)), 0);
  for (int32_t id = 0; id < vocab_size; ++id) {
    const auto token = static_cast<llama_token>(id);
    excluded[static_cast<size_t>(id)] =
        llama_vocab_is_control(vocab, token) && !llama_vocab_is_eog(vocab, token) ? 1 : 0;
  }
  return excluded;
}

std::string TokenPiece(const llama_vocab* vocab, llama_token token) {
  std::array<char, 256> piece_buffer{};
  int32_t piece_size = llama_token_to_piece(vocab, token, piece_buffer.data(),
                                            static_cast<int32_t>(piece_buffer.size()), 0, false);
  if (piece_size < 0) {
    std::string piece(static_cast<size_t>(-piece_size), '\0');
    piece_size = llama_token_to_piece(vocab, token, piece.data(),
                                      static_cast<int32_t>(piece.size()), 0, false);
    if (piece_size > 0) {
      piece.resize(static_cast<size_t>(piece_size));
      return piece;
    }
    return {};
  }
  if (piece_size <= 0) {
    return {};
  }
  return std::string(piece_buffer.data(), static_cast<size_t>(piece_size));
}

struct LlamaDecodeControl {
  const core::ConversionContext* conversion_context{};

  bool ShouldAbort() const {
    return conversion_context &&
           (IsCanceled(*conversion_context) || DeadlineExpired(*conversion_context));
  }
};

bool LlamaDecodeAbortCallback(void* data) {
  auto* control = static_cast<LlamaDecodeControl*>(data);
  return control && control->ShouldAbort();
}

class LlamaDecodeAbortScope {
 public:
  LlamaDecodeAbortScope(llama_context* context, LlamaDecodeControl* control) : context_(context) {
    llama_set_abort_callback(context_, LlamaDecodeAbortCallback, control);
  }

  ~LlamaDecodeAbortScope() { llama_set_abort_callback(context_, nullptr, nullptr); }

  LlamaDecodeAbortScope(const LlamaDecodeAbortScope&) = delete;
  LlamaDecodeAbortScope& operator=(const LlamaDecodeAbortScope&) = delete;

 private:
  llama_context* context_;
};

bool DecodeTokens(llama_context* context, const std::vector<llama_token>& tokens,
                  LlamaDecodeControl& control, const char* error_message) {
  if (tokens.empty()) {
    return true;
  }
  const auto context_batch = std::max<uint32_t>(1, llama_n_batch(context));
  const int32_t chunk_limit =
      std::max<int32_t>(1, std::min<int32_t>(32, static_cast<int32_t>(context_batch)));
  for (size_t offset = 0; offset < tokens.size();) {
    if (control.ShouldAbort()) {
      return false;
    }
    const auto remaining = tokens.size() - offset;
    const int32_t chunk_size =
        static_cast<int32_t>(std::min<size_t>(remaining, static_cast<size_t>(chunk_limit)));
    // llama_batch_get_one stores this pointer but llama_decode only reads token IDs.
    auto* chunk_tokens = const_cast<llama_token*>(tokens.data() + offset);
    auto batch = llama_batch_get_one(chunk_tokens, chunk_size);
    const int32_t result = llama_decode(context, batch);
    if (result == 2 || control.ShouldAbort()) {
      return false;
    }
    if (result != 0) {
      throw std::runtime_error(error_message);
    }
    offset += static_cast<size_t>(chunk_size);
  }
  return true;
}

struct LlamaBeam {
  std::vector<llama_token> tokens;
  std::string surface;
  double total_logprob{};
  int32_t output_tokens{};
  int32_t sequence_id{};
  int32_t parent_sequence_id{};
};

bool DecodeBeamStep(llama_context* context, const std::vector<LlamaBeam>& beams, llama_pos position,
                    LlamaDecodeControl& control) {
  if (beams.empty()) {
    return true;
  }

  struct BatchGuard {
    llama_batch batch;
    ~BatchGuard() { llama_batch_free(batch); }
  } batch_guard{llama_batch_init(static_cast<int32_t>(beams.size()), 0, 1)};
  auto& batch = batch_guard.batch;
  if (!batch.token || !batch.pos || !batch.n_seq_id || !batch.seq_id || !batch.logits) {
    throw std::bad_alloc();
  }
  batch.n_tokens = static_cast<int32_t>(beams.size());
  for (int32_t i = 0; i < batch.n_tokens; ++i) {
    const auto& beam = beams[static_cast<size_t>(i)];
    batch.token[i] = beam.tokens.back();
    batch.pos[i] = position;
    batch.n_seq_id[i] = 1;
    batch.seq_id[i][0] = beam.sequence_id;
    batch.logits[i] = 1;
  }

  if (control.ShouldAbort()) {
    return false;
  }
  const int32_t result = llama_decode(context, batch);
  if (result == 2 || control.ShouldAbort()) {
    return false;
  }
  if (result != 0) {
    throw std::runtime_error("llama.cpp beam batch decode failed");
  }
  return true;
}

void PruneBeams(std::vector<LlamaBeam>& beams, size_t max_beams) {
  std::sort(beams.begin(), beams.end(), [](const auto& lhs, const auto& rhs) {
    return BeamRankScore(lhs.total_logprob, lhs.output_tokens) >
           BeamRankScore(rhs.total_logprob, rhs.output_tokens);
  });
  if (beams.size() > max_beams) {
    beams.resize(max_beams);
  }
}

// Keeps a beam cut off by the deadline or the token limit; it has not emitted end-of-sequence.
void AppendUnfinishedBeam(std::vector<GeneratedCandidate>& generated, const LlamaBeam& beam) {
  if (!beam.surface.empty() && beam.output_tokens > 0) {
    generated.push_back(
        GeneratedCandidate{beam.surface, beam.total_logprob, beam.output_tokens, true});
  }
}

void AppendCompletedBeam(std::vector<GeneratedCandidate>& generated, const LlamaBeam& beam,
                         double eos_logprob) {
  if (!beam.surface.empty() && beam.output_tokens > 0) {
    const auto score = CompletedBeamScore(beam.total_logprob, beam.output_tokens, eos_logprob);
    generated.push_back(GeneratedCandidate{beam.surface, score.total_logprob, score.token_count});
  }
}

std::vector<double> ActiveBeamScores(const std::vector<LlamaBeam>& beams) {
  std::vector<double> scores;
  scores.reserve(beams.size());
  for (const auto& beam : beams) {
    scores.push_back(BeamRankScore(beam.total_logprob, beam.output_tokens));
  }
  return scores;
}

#endif

}  // namespace

std::string BuildZenzaiPrompt(const std::string& kana, const core::ConversionContext& context,
                              ZenzaiPromptFormat format) {
  std::string prompt;
  const auto profile = StripZenzaiControlMarkers(context.instruction_profile);
  if (ZenzaiPromptFormatUsesInstructionProfile(format) && !profile.empty()) {
    prompt += Utf8(U'\U0000EE03');
    prompt += profile;
  }
  const auto left_context = CleanLeftContext(context.preceding_text);
  // zenz-v3 drops an empty context segment; kanakanji-edge-v1 was trained with it always present.
  if (!left_context.empty() || format == ZenzaiPromptFormat::KanakanjiEdgeV1) {
    prompt += Utf8(U'\U0000EE02');
    prompt += left_context;
  }
  prompt += Utf8(U'\U0000EE00');
  prompt += ToKatakana(StripZenzaiControlMarkers(kana));
  prompt += Utf8(U'\U0000EE01');
  return prompt;
}

std::vector<ZenzaiTokenChoice> SelectZenzaiTokenChoices(std::span<const float> logits,
                                                        std::span<const uint8_t> excluded,
                                                        size_t max_choices) {
  if (max_choices == 0 || logits.empty()) {
    return {};
  }
  std::vector<ZenzaiTokenChoice> choices;
  choices.reserve(max_choices);
  double max_logit = -std::numeric_limits<double>::infinity();
  for (size_t id = 0; id < logits.size(); ++id) {
    max_logit = std::max(max_logit, static_cast<double>(logits[id]));
    if (id < excluded.size() && excluded[id] != 0) {
      continue;
    }
    if (choices.size() < max_choices || logits[id] > choices.back().logit) {
      choices.push_back(ZenzaiTokenChoice{static_cast<int32_t>(id), logits[id], 0.0});
      std::sort(choices.begin(), choices.end(),
                [](const auto& lhs, const auto& rhs) { return lhs.logit > rhs.logit; });
      if (choices.size() > max_choices) {
        choices.resize(max_choices);
      }
    }
  }
  double denom = 0.0;
  for (const auto logit : logits) {
    denom += std::exp(static_cast<double>(logit) - max_logit);
  }
  const double log_denom = max_logit + std::log(denom);
  for (auto& choice : choices) {
    choice.logprob = static_cast<double>(choice.logit) - log_denom;
  }
  return choices;
}

ZenzaiPromptFormat InferZenzaiPromptFormat(const ZenzaiTokenizerMetadata& metadata) {
  // GGUF token type CONTROL (LLAMA_TOKEN_TYPE_CONTROL in llama.h).
  constexpr int32_t kControlTokenType = 3;
  const auto find_piece = [&](char32_t codepoint) {
    return std::find(metadata.vocabulary.begin(), metadata.vocabulary.end(), Utf8(codepoint));
  };
  const auto is_control_piece = [&](char32_t codepoint) {
    const auto it = find_piece(codepoint);
    if (it == metadata.vocabulary.end()) return false;
    const auto index = static_cast<size_t>(std::distance(metadata.vocabulary.begin(), it));
    return index < metadata.token_types.size() && metadata.token_types[index] == kControlTokenType;
  };
  if (is_control_piece(U'\U0000EE00') && is_control_piece(U'\U0000EE01') &&
      is_control_piece(U'\U0000EE02') && find_piece(U'\U0000EE03') == metadata.vocabulary.end()) {
    return ZenzaiPromptFormat::KanakanjiEdgeV1;
  }
  return ZenzaiPromptFormat::ZenzV3;
}

struct ZenzaiModelRuntime {
  std::optional<ZenzaiDecodeStats> last_decode_stats;
  // Threads the context decodes with; 0 when the load did not choose a count.
  int32_t n_threads{};
  ZenzaiPromptFormat prompt_format{ZenzaiPromptFormat::ZenzV3};
#if AZOOKEY_WITH_LLAMA_CPP
  ~ZenzaiModelRuntime() {
    if (context) {
      llama_free(context);
    }
    if (model) {
      llama_model_free(model);
    }
  }

  ZenzaiModelRuntime() = default;
  ZenzaiModelRuntime(const ZenzaiModelRuntime&) = delete;
  ZenzaiModelRuntime& operator=(const ZenzaiModelRuntime&) = delete;

  static constexpr int32_t kMaxWorkingSequences = 4;
  static constexpr int32_t kMaxNllSequences = 16;

  llama_model* model{nullptr};
  llama_context* context{nullptr};
  // Indexed by token id; non-zero for tokens SelectZenzaiTokenChoices skips.
  std::vector<uint8_t> excluded_choice_tokens;
  std::vector<llama_token> cached_prompt_tokens;
  // Logits of the final cached prompt token. Non-empty only while it describes
  // cached_prompt_tokens as a whole; written and cleared together with the token cache.
  std::vector<float> cached_prompt_logits;

  // Generation and NLL scoring share the prompt prefix in the KV cache. Both release the beam
  // working sequences, trim sequence 0 to the reusable prefix, and leave the cache describing
  // the prompt they decoded. Any failure or cancel invalidates the cache instead.
  NllEvaluation ScoreNll(const std::string& kana, std::span<const std::string> surfaces,
                         const core::ConversionContext& conversion_context) {
    if (!model || !context) throw std::runtime_error("nll runtime unavailable");
    struct CacheGuard {
      ZenzaiModelRuntime* runtime;
      bool preserve{false};
      ~CacheGuard() {
        if (!preserve) runtime->InvalidatePromptCache();
      }
    } cache_guard{this};
    LlamaDecodeControl control{&conversion_context};
    LlamaDecodeAbortScope abort_scope(context, &control);
    struct Decoder final : NllDecoder {
      ZenzaiModelRuntime& runtime;
      const std::string& kana;
      const core::ConversionContext& input;
      LlamaDecodeControl& control;
      llama_pos prefix_length{};
      size_t reused_tokens{};

      Decoder(ZenzaiModelRuntime& r, const std::string& k, const core::ConversionContext& c,
              LlamaDecodeControl& abort)
          : runtime(r), kana(k), input(c), control(abort) {}

      std::vector<int32_t> TokenizeSurface(std::string_view surface) override {
        if (surface.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
          throw std::runtime_error("nll surface too long");
        const auto* vocab = llama_model_get_vocab(runtime.model);
        // No BOS/EOS and no interpretation of user surface as special prompt tokens.
        const auto length = static_cast<int32_t>(surface.size());
        const int32_t required =
            llama_tokenize(vocab, surface.data(), length, nullptr, 0, false, false);
        if (required >= 0 || required == std::numeric_limits<int32_t>::min())
          throw std::runtime_error("nll surface tokenization failed");
        if (static_cast<uint32_t>(-required) + static_cast<uint32_t>(prefix_length) >
            llama_n_ctx(runtime.context))
          throw std::runtime_error("nll context capacity exceeded");
        std::vector<int32_t> tokens(static_cast<size_t>(-required));
        const auto count =
            llama_tokenize(vocab, surface.data(), length, tokens.data(), -required, false, false);
        if (count != -required) throw std::runtime_error("nll surface tokenization failed");
        for (const auto token : tokens) {
          if (llama_vocab_is_eog(vocab, token)) throw std::runtime_error("nll unexpected EOS");
        }
        return tokens;
      }

      std::vector<std::vector<float>> Decode(std::span<const int32_t> tokens, llama_pos position,
                                             bool all_logits) {
        std::vector<std::vector<float>> rows;
        const auto vocab_size = llama_vocab_n_tokens(llama_model_get_vocab(runtime.model));
        if (vocab_size <= 0) throw std::runtime_error("nll vocabulary unavailable");
        const auto capacity =
            std::max<uint32_t>(1, std::min<uint32_t>(32, llama_n_batch(runtime.context)));
        auto batch = llama_batch_init(static_cast<int32_t>(capacity), 0, 1);
        struct BatchGuard {
          llama_batch& batch;
          ~BatchGuard() { llama_batch_free(batch); }
        } guard{batch};
        for (size_t offset = 0; offset < tokens.size();) {
          if (control.ShouldAbort()) throw std::runtime_error("nll aborted");
          batch.n_tokens = static_cast<int32_t>(std::min<size_t>(capacity, tokens.size() - offset));
          for (int32_t i = 0; i < batch.n_tokens; ++i) {
            const auto index = offset + static_cast<size_t>(i);
            batch.token[i] = tokens[index];
            batch.pos[i] = position + static_cast<llama_pos>(index);
            batch.n_seq_id[i] = 1;
            batch.seq_id[i][0] = 0;
            batch.logits[i] = all_logits || index + 1 == tokens.size();
          }
          if (llama_decode(runtime.context, batch) != 0 || control.ShouldAbort())
            throw std::runtime_error("nll decode failed");
          for (int32_t i = 0; i < batch.n_tokens; ++i) {
            if (!batch.logits[i]) continue;
            const auto* logits = llama_get_logits_ith(runtime.context, i);
            if (!logits) throw std::runtime_error("nll logits unavailable");
            rows.emplace_back(logits, logits + vocab_size);
          }
          offset += static_cast<size_t>(batch.n_tokens);
        }
        return rows;
      }

      std::vector<float> DecodePrefix() override {
        const auto tokens = runtime.TokenizePrompt(kana, input);
        if (tokens.size() >= llama_n_ctx(runtime.context))
          throw std::runtime_error("nll prefix exceeds context capacity");
        prefix_length = static_cast<llama_pos>(tokens.size());
        // Reuse whatever generation (or a previous evaluation) left in the KV cache.
        const auto retained = runtime.PreparePromptPrefix(tokens, true);
        reused_tokens = retained;
        if (retained == tokens.size()) {
          return runtime.cached_prompt_logits;
        }
        auto rows =
            Decode(std::span(tokens).subspan(retained), static_cast<llama_pos>(retained), false);
        if (rows.size() != 1) throw std::runtime_error("nll prefix logits unavailable");
        runtime.cached_prompt_tokens = tokens;
        runtime.cached_prompt_logits = rows.front();
        return std::move(rows.front());
      }
      void DecodeSuffixes(std::span<const std::vector<int32_t>> tokens,
                          const SuffixRow& consume) override {
        const auto vocab_size = llama_vocab_n_tokens(llama_model_get_vocab(runtime.model));
        if (vocab_size <= 0) throw std::runtime_error("nll vocabulary unavailable");
        auto* memory = llama_get_memory(runtime.context);
        // Unified KV stores the shared prefix once. Keep the existing context size;
        // unusually long candidate sets are split into groups that fit its free cells.
        const auto capacity =
            static_cast<size_t>(llama_n_ctx(runtime.context)) - static_cast<size_t>(prefix_length);
        // Preserve the former chunk shape for multi-token suffixes. Larger batches
        // can select different backend arithmetic and change scores even on CPU.
        const auto batch_capacity = std::min<size_t>(32, llama_n_batch(runtime.context));
        if (capacity == 0 || batch_capacity == 0)
          throw std::runtime_error("nll context capacity exceeded");
        for (size_t begin = 0; begin < tokens.size();) {
          if (control.ShouldAbort()) throw std::runtime_error("nll aborted");
          // Batch only consecutive candidates with at most one suffix token; longer
          // candidates retain their original independent 32-token decode chunks.
          size_t max_sequences = 0;
          while (max_sequences < kMaxNllSequences && begin + max_sequences < tokens.size() &&
                 tokens[begin + max_sequences].size() <= 2) {
            ++max_sequences;
          }
          max_sequences = std::max<size_t>(1, max_sequences);
          const auto plan = PlanNllSuffixBatch(tokens.subspan(begin), capacity, max_sequences);
          const auto end = begin + plan.candidates;
          const auto count = plan.tokens;
          // Each group uses fresh working sequences; sequence 0 is never extended.
          for (size_t candidate = begin; candidate < end; ++candidate) {
            if (tokens[candidate].size() == 1) continue;
            llama_memory_seq_cp(memory, 0, static_cast<llama_seq_id>(candidate - begin + 1), 0,
                                prefix_length);
          }
          if (count != 0) {
            const auto chunk_capacity = std::min(count, batch_capacity);
            auto batch = llama_batch_init(static_cast<int32_t>(chunk_capacity), 0, 1);
            struct BatchGuard {
              llama_batch& batch;
              ~BatchGuard() { llama_batch_free(batch); }
            } guard{batch};
            std::vector<std::pair<size_t, size_t>> positions;
            positions.reserve(chunk_capacity);
            batch.n_tokens = 0;
            const auto flush = [&] {
              if (control.ShouldAbort()) throw std::runtime_error("nll aborted");
              if (llama_decode(runtime.context, batch) != 0 || control.ShouldAbort())
                throw std::runtime_error("nll decode failed");
              for (int32_t row = 0; row < batch.n_tokens; ++row) {
                const auto* logits = llama_get_logits_ith(runtime.context, row);
                if (!logits) throw std::runtime_error("nll logits unavailable");
                const auto [candidate, position] = positions[static_cast<size_t>(row)];
                consume(candidate, position, {logits, static_cast<size_t>(vocab_size)});
              }
              batch.n_tokens = 0;
              positions.clear();
            };
            for (size_t candidate = begin; candidate < end; ++candidate) {
              for (size_t position = 0; position + 1 < tokens[candidate].size(); ++position) {
                const auto row = batch.n_tokens++;
                batch.token[row] = tokens[candidate][position];
                batch.pos[row] = prefix_length + static_cast<llama_pos>(position);
                batch.n_seq_id[row] = 1;
                batch.seq_id[row][0] = static_cast<llama_seq_id>(candidate - begin + 1);
                batch.logits[row] = true;
                positions.emplace_back(candidate, position);
                if (static_cast<size_t>(batch.n_tokens) == chunk_capacity) flush();
              }
            }
            if (batch.n_tokens != 0) flush();
          }
          for (size_t candidate = begin; candidate < end; ++candidate) {
            if (!llama_memory_seq_rm(memory, static_cast<llama_seq_id>(candidate - begin + 1), -1,
                                     -1))
              throw std::runtime_error("nll KV rollback failed");
          }
          if (control.ShouldAbort()) throw std::runtime_error("nll aborted");
          begin = end;
        }
      }
    } decoder{*this, kana, conversion_context, control};
    auto evaluation = EvaluateNll(decoder, surfaces, conversion_context);
    // Working sequences have been released; sequence 0 still holds exactly the prompt.
    evaluation.prefix_reused_tokens = static_cast<uint64_t>(decoder.reused_tokens);
    cache_guard.preserve = true;
    return evaluation;
  }

  void InvalidatePromptCache() {
    cached_prompt_tokens.clear();
    cached_prompt_logits.clear();
    if (context) {
      llama_memory_clear(llama_get_memory(context), false);
    }
  }

  // Releases the beam working sequences, trims sequence 0 to the reusable prompt prefix and
  // returns its length. allow_full_reuse lets a caller that can serve the final prompt token's
  // logits from cached_prompt_logits skip decoding altogether, including generation's first step.
  size_t PreparePromptPrefix(const std::vector<llama_token>& prompt_tokens, bool allow_full_reuse) {
    auto* memory = llama_get_memory(context);
    for (int32_t sequence = 1; sequence <= kMaxNllSequences; ++sequence) {
      (void)llama_memory_seq_rm(memory, sequence, -1, -1);
    }
    const size_t retained = RetainedPromptPrefixLength(
        cached_prompt_tokens, prompt_tokens, allow_full_reuse && !cached_prompt_logits.empty());
    if (retained == 0) {
      InvalidatePromptCache();
      return 0;
    }
    if (!llama_memory_seq_rm(memory, 0, static_cast<llama_pos>(retained), -1)) {
      throw std::runtime_error("llama.cpp prompt KV suffix reset failed");
    }
    // Keep the cache describing what sequence 0 now holds; the caller extends it once its own
    // decode succeeds. The logits belong to a prompt that is no longer being decoded.
    cached_prompt_tokens.resize(retained);
    if (retained != prompt_tokens.size()) {
      cached_prompt_logits.clear();
    }
    return retained;
  }

  // Copies the logits of the token decoded last, which is the final prompt token when called
  // straight after the prompt decode. Valid only alongside a complete cached_prompt_tokens.
  void CachePromptLogits() {
    cached_prompt_logits.clear();
    const auto vocab_size = llama_vocab_n_tokens(llama_model_get_vocab(model));
    if (vocab_size <= 0) return;
    const auto* logits = llama_get_logits_ith(context, -1);
    if (!logits) return;
    cached_prompt_logits.assign(logits, logits + vocab_size);
  }

  std::vector<llama_token> TokenizePrompt(const std::string& kana,
                                          const core::ConversionContext& conversion_context) const {
    if (!model) {
      throw std::runtime_error("llama.cpp model is not ready");
    }
    const auto* vocab = llama_model_get_vocab(model);
    if (!vocab) {
      throw std::runtime_error("llama.cpp vocab is not available");
    }

    const auto prompt = BuildZenzaiPrompt(kana, conversion_context, prompt_format);
    const bool add_bos = llama_vocab_get_add_bos(vocab);
    std::vector<llama_token> prompt_tokens(std::max<size_t>(8, prompt.size() + 8));
    int32_t token_count = llama_tokenize(vocab, prompt.c_str(), static_cast<int32_t>(prompt.size()),
                                         prompt_tokens.data(),
                                         static_cast<int32_t>(prompt_tokens.size()), add_bos, true);
    if (token_count < 0) {
      prompt_tokens.resize(static_cast<size_t>(-token_count));
      token_count = llama_tokenize(vocab, prompt.c_str(), static_cast<int32_t>(prompt.size()),
                                   prompt_tokens.data(), static_cast<int32_t>(prompt_tokens.size()),
                                   add_bos, true);
    }
    if (token_count <= 0) {
      throw std::runtime_error("llama.cpp prompt tokenization failed");
    }
    prompt_tokens.resize(static_cast<size_t>(token_count));
    return prompt_tokens;
  }

  std::vector<GeneratedCandidate> Generate(const std::string& kana,
                                           const core::ConversionContext& conversion_context) {
    last_decode_stats.reset();
    if (!model || !context) {
      throw std::runtime_error("llama.cpp runtime is not ready");
    }

    struct PromptCacheGuard {
      ZenzaiModelRuntime* runtime;
      bool preserve{false};
      ~PromptCacheGuard() {
        if (!preserve) {
          runtime->InvalidatePromptCache();
        }
      }
    } prompt_cache_guard{this};

    const auto* vocab = llama_model_get_vocab(model);
    if (!vocab) {
      throw std::runtime_error("llama.cpp vocab is not available");
    }
    if (IsCanceled(conversion_context)) {
      return {};
    }

    auto prompt_tokens = TokenizePrompt(kana, conversion_context);

    const size_t candidate_limit = RequestedCandidateLimit(conversion_context);
    const int32_t vocab_size = llama_vocab_n_tokens(vocab);
    const int32_t max_new = MaxNewTokensForReading(kana);
    LlamaDecodeControl decode_control{&conversion_context};
    LlamaDecodeAbortScope abort_scope(context, &decode_control);
    std::vector<GeneratedCandidate> generated;
    generated.reserve(candidate_limit);
    std::vector<LlamaBeam> beams(1);
    bool completed_quota_reached = false;

    ZenzaiDecodeStats decode_stats;
    // A complete cached prompt includes its own logits snapshot. Reuse both KV and logits
    // so warm generation does not change backend arithmetic by decoding only the last token.
    const size_t retained_prompt_tokens = PreparePromptPrefix(prompt_tokens, true);
    std::vector<llama_token> prompt_suffix(prompt_tokens.begin() + retained_prompt_tokens,
                                           prompt_tokens.end());
    decode_stats.prompt_tokens = static_cast<uint64_t>(prompt_suffix.size());
    decode_stats.prompt_reused_tokens = static_cast<uint64_t>(retained_prompt_tokens);
    const auto prompt_decode_start = std::chrono::steady_clock::now();
    const bool prompt_decoded =
        !decode_control.ShouldAbort() &&
        DecodeTokens(context, prompt_suffix, decode_control, "llama.cpp prompt decode failed");
    decode_stats.prompt_decode_ms = std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - prompt_decode_start)
                                        .count();
    if (!prompt_decoded) {
      if (DeadlineExpired(conversion_context)) {
        decode_stats.deadline_exceeded = true;
        last_decode_stats = decode_stats;
      }
      return {};
    }
    cached_prompt_tokens = prompt_tokens;
    // Step zero and a following NLL evaluation want the same row; copy it before the beams
    // overwrite the output buffer.
    if (!prompt_suffix.empty()) CachePromptLogits();
    if (cached_prompt_logits.empty()) {
      throw std::runtime_error("llama.cpp prompt logits are not available");
    }
    const auto prompt_size = static_cast<llama_pos>(prompt_tokens.size());

    for (int32_t step = 0; step < max_new && !beams.empty(); ++step) {
      if (IsCanceled(conversion_context)) {
        return {};
      }
      if (DeadlineExpired(conversion_context)) {
        decode_stats.deadline_exceeded = true;
        for (const auto& beam : beams) {
          AppendUnfinishedBeam(generated, beam);
        }
        beams.clear();
        break;
      }

      if (step > 0) {
        const auto beam_decode_start = std::chrono::steady_clock::now();
        const bool beam_decoded =
            DecodeBeamStep(context, beams, prompt_size + step - 1, decode_control);
        decode_stats.beam_decode_ms += std::chrono::duration<double, std::milli>(
                                           std::chrono::steady_clock::now() - beam_decode_start)
                                           .count();
        decode_stats.beam_tokens += static_cast<uint64_t>(beams.size());
        ++decode_stats.beam_decode_evaluations;
        if (!beam_decoded) {
          if (IsCanceled(conversion_context)) {
            return {};
          }
          decode_stats.deadline_exceeded = true;
          for (const auto& beam : beams) {
            AppendUnfinishedBeam(generated, beam);
          }
          beams.clear();
          break;
        }
      }

      std::vector<LlamaBeam> next_beams;
      next_beams.reserve(candidate_limit * candidate_limit);
      for (size_t beam_index = 0; beam_index < beams.size(); ++beam_index) {
        const auto& beam = beams[beam_index];
        const float* logits = step == 0
                                  ? cached_prompt_logits.data()
                                  : llama_get_logits_ith(context, static_cast<int32_t>(beam_index));
        if (!logits) {
          throw std::runtime_error("llama.cpp logits are not available");
        }

        auto choices = SelectZenzaiTokenChoices(
            std::span<const float>(logits, static_cast<size_t>(vocab_size)), excluded_choice_tokens,
            candidate_limit);
        if (choices.empty()) {
          throw std::runtime_error("llama.cpp did not select a token");
        }

        for (const auto& choice : choices) {
          if (llama_vocab_is_eog(vocab, choice.token)) {
            AppendCompletedBeam(generated, beam, choice.logprob);
            continue;
          }

          auto next = beam;
          next.parent_sequence_id = beam.sequence_id;
          next.tokens.push_back(choice.token);
          // The model emitted one of the prompt's control markers: it has nothing more to say
          // about the reading, so the beam ends here as it would at end-of-sequence.
          auto extended = ExtendBeamSurface(beam.surface, TokenPiece(vocab, choice.token));
          if (extended.control_marker) {
            auto finished = beam;
            finished.surface = std::move(extended.surface);
            AppendCompletedBeam(generated, finished, choice.logprob);
            continue;
          }
          next.surface = std::move(extended.surface);
          next.total_logprob += choice.logprob;
          ++next.output_tokens;
          if (!next.surface.empty()) {
            next_beams.push_back(std::move(next));
          }
        }
      }

      PruneBeams(next_beams, candidate_limit);
      std::vector<int32_t> parent_sequences;
      parent_sequences.reserve(next_beams.size());
      for (const auto& beam : next_beams) {
        parent_sequences.push_back(beam.parent_sequence_id);
      }
      std::vector<int32_t> active_sequences;
      active_sequences.reserve(beams.size());
      for (const auto& beam : beams) {
        if (beam.sequence_id > 0) {
          active_sequences.push_back(beam.sequence_id);
        }
      }
      const auto sequence_plan =
          PlanBeamSequenceAssignments(parent_sequences, active_sequences, kMaxWorkingSequences);
      for (const int32_t sequence : sequence_plan.releases) {
        (void)llama_memory_seq_rm(llama_get_memory(context), sequence, -1, -1);
      }
      for (const auto& copy : sequence_plan.copies) {
        llama_memory_seq_cp(llama_get_memory(context), copy.source_sequence,
                            copy.destination_sequence, -1, -1);
      }
      for (size_t i = 0; i < next_beams.size(); ++i) {
        next_beams[i].sequence_id = sequence_plan.assignments[i];
      }
      beams = std::move(next_beams);
      // Stopping as soon as the quota fills would drop an active beam that still outranks a
      // completed one, e.g. the full reading one step behind prefixes that ended early.
      if (ShouldStopBeamSearch(SaneUniqueGeneratedScores(generated), ActiveBeamScores(beams),
                               candidate_limit)) {
        completed_quota_reached = true;
        break;
      }
    }

    // Beams still active at the token limit become unfinished candidates; Convert ranks them
    // behind every completed one.
    if (!completed_quota_reached) {
      for (const auto& beam : beams) {
        AppendUnfinishedBeam(generated, beam);
      }
    }
    std::sort(generated.begin(), generated.end(), [](const auto& lhs, const auto& rhs) {
      return BeamRankScore(lhs.total_logprob, lhs.token_count) >
             BeamRankScore(rhs.total_logprob, rhs.token_count);
    });

    last_decode_stats = decode_stats;
    prompt_cache_guard.preserve = true;
    return generated;
  }
#else
  bool mock_candidates_for_tests{false};

  std::vector<GeneratedCandidate> Generate(const std::string& kana,
                                           const core::ConversionContext& conversion_context) {
    last_decode_stats.reset();
    if (IsCanceled(conversion_context)) {
      return {};
    }
    if (!mock_candidates_for_tests) {
      return {};
    }
    if (ToKatakana(kana) == "キャンセル") {
      // Test fixture: simulate scheduler cancellation after Convert has begun.
      if (conversion_context.cancel) {
        const_cast<std::atomic<bool>*>(conversion_context.cancel)
            ->store(true, std::memory_order_relaxed);
      }
      return {};
    }
    if (ToKatakana(kana) == "ニホンゴ") {
      return {GeneratedCandidate{"日本語", -0.42, 2}, GeneratedCandidate{"日本語入力", -1.4, 4},
              GeneratedCandidate{std::string("\xE3\x81", 2), -2.2, 1}};
    }
    if (ToKatakana(kana) == "セイン") {
      return {GeneratedCandidate{std::string("\xE3\x81", 2), -0.1, 1},
              GeneratedCandidate{"正しい", -1.0, 3}};
    }
    // M63-B fixtures (mixed-english-auto-conversion-spec section 7): a reading with
    // English segments, and the kana reading of the same keystrokes.
    if (ToKatakana(kana) == "キョウハGitHubニpushシタ") {
      return {GeneratedCandidate{"今日はGitHubにpushした", -0.2, 6},
              GeneratedCandidate{"今日はGithubにpushした", -0.5, 6}};
    }
    if (ToKatakana(kana) == "キョウハギテュbニpushシタ") {
      return {GeneratedCandidate{"今日は擬態にpushした", -0.25, 6}};
    }
    if (ToKatakana(kana) == "キョウハギテュbニプshシタ") {
      return {GeneratedCandidate{"今日は擬態にプッシュした", -0.3, 6}};
    }
    if (ToKatakana(kana) == "GitHubヲミル") {
      // The best generation changes the case of the English segment.
      return {GeneratedCandidate{"Githubを見る", -0.2, 3},
              GeneratedCandidate{"GitHubを見る", -0.5, 3}};
    }
    if (ToKatakana(kana) == "ギテュbヲミル") {
      return {GeneratedCandidate{"擬態を見る", -0.3, 3}};
    }
    if (ToKatakana(kana) == "GitHubヲヨム") {
      // The decode reached its deadline: a best-so-far beam.
      ZenzaiDecodeStats decode_stats;
      decode_stats.deadline_exceeded = true;
      last_decode_stats = decode_stats;
      return {GeneratedCandidate{"GitHubを読む", -0.2, 3, true}};
    }
    if (ToKatakana(kana) == "ギテュbヲヨム") {
      return {GeneratedCandidate{"擬態を読む", -0.3, 3}};
    }
    if (ToKatakana(kana) == "ジュウフク") {
      return {GeneratedCandidate{"重複", -0.2, 2}, GeneratedCandidate{"重複", -0.4, 2},
              GeneratedCandidate{"別候補", -0.8, 3}};
    }
    if (ToKatakana(kana) == "ムコウ") {
      return {GeneratedCandidate{std::string("\xE3\x81", 2), -0.42, 1}};
    }
    if (ToKatakana(kana) == "ヒユウゲン") {
      return {GeneratedCandidate{"非数", std::numeric_limits<double>::quiet_NaN(), 2},
              GeneratedCandidate{"負の無限大", -std::numeric_limits<double>::infinity(), 5}};
    }
    if (ToKatakana(kana) == "チュウダン") {
      ZenzaiDecodeStats decode_stats;
      decode_stats.deadline_exceeded = true;
      last_decode_stats = decode_stats;
      return {
          GeneratedCandidate{std::string("日本語") + std::string("\xE3\x81", 2), -0.42, 3, true}};
    }
    if (ToKatakana(kana) == "ジカンギレ") {
      // Test fixture: the deadline passed before the first beam step, so no beam has a token.
      ZenzaiDecodeStats decode_stats;
      decode_stats.deadline_exceeded = true;
      last_decode_stats = decode_stats;
      return {};
    }
    if (ToKatakana(kana) == "ウチキリ") {
      // Test fixture: a beam cut off at the deadline outranks the completed one by raw score.
      ZenzaiDecodeStats decode_stats;
      decode_stats.deadline_exceeded = true;
      last_decode_stats = decode_stats;
      return {GeneratedCandidate{"協議す", -0.003, 3, true},
              GeneratedCandidate{"協議する", -0.8, 5}};
    }
    if (ToKatakana(kana) == "フクスウ") {
      // Test fixture: generations that ran on into the prompt's control markers (U+EE01, U+EE08).
      return {GeneratedCandidate{"京\xEE\xB8\x81京", -0.1, 3},
              GeneratedCandidate{"複数", -0.5, 2, true},
              GeneratedCandidate{"狂\xEE\xB8\x88", -0.2, 2, true},
              // The safe prefix of a cut-off surface is itself a Private Use character.
              GeneratedCandidate{"\xEE\xB8\x81\xE3\x81", -0.15, 2, true},
              GeneratedCandidate{"複数形", -1.0, 3}};
    }
    if (ToKatakana(kana) == "アッpェ") {
      // Test fixture: a reading that kept a raw `p`; the model blends kana and Latin letters.
      return {GeneratedCandidate{"あっpエ", -0.1, 3}, GeneratedCandidate{"アッpえ", -0.2, 3},
              GeneratedCandidate{"Apple", -0.3, 2}, GeneratedCandidate{"あっぷる", -0.4, 4}};
    }
    if (ToKatakana(kana) == "ゴジュウ") {
      // Test fixture: the same blend for a reading without ASCII is not this filter's business.
      return {GeneratedCandidate{"あpえ", -0.1, 2}, GeneratedCandidate{"五十", -0.5, 2}};
    }
    if (ToKatakana(kana) == "ナイブムコウ") {
      return {GeneratedCandidate{std::string("日") + std::string("\xE3X", 2), -0.42, 2, true}};
    }
    return {};
  }
#endif
};

ZenzaiLoadResult::ZenzaiLoadResult() = default;
ZenzaiLoadResult::~ZenzaiLoadResult() = default;
ZenzaiLoadResult::ZenzaiLoadResult(ZenzaiLoadResult&&) noexcept = default;
ZenzaiLoadResult& ZenzaiLoadResult::operator=(ZenzaiLoadResult&&) noexcept = default;

int32_t RecommendedZenzaiThreadCount(uint32_t hardware_threads) {
  constexpr uint32_t kMaximumThreads = 8;
  return static_cast<int32_t>(std::clamp(hardware_threads, 1u, kMaximumThreads));
}

size_t CommonPrefixLength(const std::vector<int32_t>& lhs, const std::vector<int32_t>& rhs) {
  const auto mismatch = std::mismatch(lhs.begin(), lhs.end(), rhs.begin(), rhs.end());
  return static_cast<size_t>(std::distance(lhs.begin(), mismatch.first));
}

size_t RetainedPromptPrefixLength(const std::vector<int32_t>& cached_tokens,
                                  const std::vector<int32_t>& prompt_tokens,
                                  bool cached_logits_available) {
  if (cached_tokens.empty() || prompt_tokens.empty()) {
    return 0;
  }
  const auto common = CommonPrefixLength(cached_tokens, prompt_tokens);
  if (cached_logits_available && common == cached_tokens.size() && common == prompt_tokens.size()) {
    return common;
  }
  return std::min(common, prompt_tokens.size() - 1);
}

BeamSequencePlan PlanBeamSequenceAssignments(const std::vector<int32_t>& parent_sequences,
                                             const std::vector<int32_t>& active_sequences,
                                             int32_t max_working_sequences) {
  if (max_working_sequences <= 0 ||
      parent_sequences.size() > static_cast<size_t>(max_working_sequences)) {
    throw std::invalid_argument("invalid beam sequence capacity");
  }

  std::vector<bool> active(static_cast<size_t>(max_working_sequences) + 1, false);
  for (const int32_t sequence : active_sequences) {
    if (sequence <= 0 || sequence > max_working_sequences || active[sequence]) {
      throw std::invalid_argument("invalid active beam sequence");
    }
    active[sequence] = true;
  }

  BeamSequencePlan plan;
  plan.assignments.assign(parent_sequences.size(), 0);
  std::vector<bool> retained(static_cast<size_t>(max_working_sequences) + 1, false);
  for (size_t i = 0; i < parent_sequences.size(); ++i) {
    const int32_t parent = parent_sequences[i];
    if (parent < 0 || parent > max_working_sequences || (parent > 0 && !active[parent])) {
      throw std::invalid_argument("invalid parent beam sequence");
    }
    if (parent > 0 && !retained[parent]) {
      plan.assignments[i] = parent;
      retained[parent] = true;
    }
  }

  for (int32_t sequence = 1; sequence <= max_working_sequences; ++sequence) {
    if (active[sequence] && !retained[sequence]) {
      plan.releases.push_back(sequence);
    }
  }

  int32_t next_free = 1;
  for (size_t i = 0; i < plan.assignments.size(); ++i) {
    if (plan.assignments[i] != 0) {
      continue;
    }
    while (next_free <= max_working_sequences && retained[next_free]) {
      ++next_free;
    }
    if (next_free > max_working_sequences) {
      throw std::logic_error("beam sequence planner exhausted capacity");
    }
    plan.assignments[i] = next_free;
    retained[next_free] = true;
    plan.copies.push_back(BeamSequenceCopy{parent_sequences[i], next_free});
  }
  return plan;
}

namespace {

bool ContainsCodepointInRange(std::string_view utf8, char32_t first, char32_t last) {
  for (size_t offset = 0; offset < utf8.size();) {
    char32_t codepoint = 0;
    if (!DecodeNextUtf8(utf8, offset, codepoint)) return false;
    if (codepoint >= first && codepoint <= last) return true;
  }
  return false;
}

}  // namespace

bool ContainsPrivateUseCodepoint(std::string_view utf8) {
  return ContainsCodepointInRange(utf8, 0xE000, 0xF8FF);
}

bool ContainsZenzaiControlMarker(std::string_view utf8) {
  return ContainsCodepointInRange(utf8, 0xEE00, 0xEEFF);
}

BeamSurfaceStep ExtendBeamSurface(const std::string& parent, std::string_view piece) {
  BeamSurfaceStep step;
  step.surface = parent;
  step.surface.append(piece);
  if (!ContainsZenzaiControlMarker(step.surface)) {
    return step;
  }
  step.control_marker = true;
  // A marker split across tokens leaves the parent ending inside a character. Only the complete
  // characters before it are a finished candidate.
  const auto complete = CompleteUtf8PrefixLength(parent);
  step.surface = complete ? parent.substr(0, *complete) : parent;
  return step;
}

double BeamRankScore(double total_logprob, int32_t token_count) {
  if (token_count <= 0) {
    return -std::numeric_limits<double>::infinity();
  }
  return total_logprob / static_cast<double>(token_count);
}

BeamScore CompletedBeamScore(double prefix_logprob, int32_t prefix_tokens, double eos_logprob) {
  return BeamScore{prefix_logprob + eos_logprob, prefix_tokens + 1};
}

bool ShouldStopBeamSearch(std::vector<double> completed_scores,
                          const std::vector<double>& active_scores, size_t candidate_limit) {
  if (candidate_limit == 0 || completed_scores.size() < candidate_limit) {
    return false;
  }
  std::nth_element(completed_scores.begin(),
                   completed_scores.begin() + static_cast<std::ptrdiff_t>(candidate_limit - 1),
                   completed_scores.end(), std::greater<>());
  const double weakest_kept = completed_scores[candidate_limit - 1];
  return std::none_of(active_scores.begin(), active_scores.end(),
                      [weakest_kept](double score) { return score > weakest_kept; });
}

std::vector<core::Candidate> RankUnfinishedBehindCompleted(std::vector<core::Candidate> candidates,
                                                           const std::vector<bool>& unfinished) {
  if (unfinished.size() != candidates.size()) {
    throw std::invalid_argument("unfinished flags must match candidates");
  }
  std::optional<double> lowest_completed;
  for (size_t i = 0; i < candidates.size(); ++i) {
    if (!unfinished[i]) {
      lowest_completed =
          lowest_completed ? std::min(*lowest_completed, candidates[i].score) : candidates[i].score;
    }
  }
  std::vector<core::Candidate> ranked;
  ranked.reserve(candidates.size());
  for (size_t i = 0; i < candidates.size(); ++i) {
    if (!unfinished[i]) {
      ranked.push_back(std::move(candidates[i]));
    }
  }
  for (size_t i = 0; i < candidates.size(); ++i) {
    if (unfinished[i]) {
      auto& candidate = candidates[i];
      if (lowest_completed) {
        candidate.score = std::min(candidate.score, *lowest_completed);
      }
      AppendDebugTag(candidate.debug_info, "unfinished");
      ranked.push_back(std::move(candidate));
    }
  }
  return ranked;
}

std::optional<std::string_view> ResolveZenzaiPreTokenizerOverride(std::string_view pre_tokenizer) {
  if (pre_tokenizer == kZenzaiPreTokenizer) {
    return kGpt2PreTokenizer;
  }
  return std::nullopt;
}

std::optional<uint32_t> ResolveZenzaiEosTokenOverride(uint32_t declared_eos_token_id,
                                                      const std::vector<std::string>& vocabulary) {
  if (declared_eos_token_id >= vocabulary.size() ||
      vocabulary[declared_eos_token_id] != kBosTokenPiece) {
    return std::nullopt;
  }

  const auto eos = std::find(vocabulary.begin(), vocabulary.end(), kEosTokenPiece);
  if (eos == vocabulary.end()) {
    return std::nullopt;
  }
  const auto eos_token_id = static_cast<size_t>(std::distance(vocabulary.begin(), eos));
  if (eos_token_id > std::numeric_limits<uint32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(eos_token_id);
}

std::vector<ZenzaiKvOverride> BuildZenzaiKvOverrides(const ZenzaiTokenizerMetadata& metadata) {
  std::vector<ZenzaiKvOverride> overrides;

  const auto pre_tokenizer_override =
      metadata.pre_tokenizer ? ResolveZenzaiPreTokenizerOverride(*metadata.pre_tokenizer)
                             : std::nullopt;
  if (pre_tokenizer_override) {
    ZenzaiKvOverride entry;
    entry.key = kGgufPreTokenizerKey;
    entry.type = ZenzaiKvOverride::Type::String;
    entry.string_value = *pre_tokenizer_override;
    overrides.push_back(std::move(entry));
  }

  const auto eos_token_override =
      metadata.eos_token_id
          ? ResolveZenzaiEosTokenOverride(*metadata.eos_token_id, metadata.vocabulary)
          : std::nullopt;
  if (eos_token_override) {
    ZenzaiKvOverride entry;
    entry.key = kGgufEosTokenIdKey;
    entry.type = ZenzaiKvOverride::Type::Int;
    entry.int_value = *eos_token_override;
    overrides.push_back(std::move(entry));
  }

  return overrides;
}

ZenzaiLoadResult ProbeZenzaiGgufModel(const std::string& path) {
  ZenzaiLoadResult result;
  result.info.path = path;

  // `path` holds UTF-8 bytes. The narrow std::filesystem::path constructor would
  // decode them with the active code page on Windows, so go through Utf8Path.
  const auto fs_path = core::Utf8Path(path);
  std::error_code ec;
  const auto status = std::filesystem::status(fs_path, ec);
  if (ec) {
    result.error = "model file probe failed: " + ec.message();
    return result;
  }
  if (!std::filesystem::exists(status)) {
    result.error = "model file not found";
    return result;
  }
  if (!std::filesystem::is_regular_file(status)) {
    result.error = "model path is not a regular file";
    return result;
  }

  const auto size = std::filesystem::file_size(fs_path, ec);
  if (ec) {
    result.error = "model file size probe failed: " + ec.message();
    return result;
  }
  result.info.file_size_bytes = static_cast<uint64_t>(size);
  if (size < 8) {
    result.error = "model file is too small to be GGUF";
    return result;
  }

  std::ifstream file(fs_path, std::ios::binary);
  if (!file.is_open()) {
    result.error = "model file could not be opened";
    return result;
  }

  std::array<char, 4> magic{};
  file.read(magic.data(), static_cast<std::streamsize>(magic.size()));
  if (!file || magic != kGgufMagic) {
    result.error = "model file is not GGUF";
    return result;
  }

  std::array<unsigned char, 4> version_bytes{};
  file.read(reinterpret_cast<char*>(version_bytes.data()),
            static_cast<std::streamsize>(version_bytes.size()));
  if (!file) {
    result.error = "model file is missing GGUF version";
    return result;
  }

  result.info.gguf_version = ReadLe32(version_bytes);
  if (result.info.gguf_version == 0 || result.info.gguf_version > 3) {
    result.error = "unsupported GGUF version: " + std::to_string(result.info.gguf_version);
    return result;
  }

  result.ok = true;
  return result;
}

ZenzaiLoadResult LoadZenzaiGgufModel(const std::string& path, const ZenzaiRuntimeOptions& options) {
  auto result = ProbeZenzaiGgufModel(path);
  if (!result.ok) {
    result.failure = ZenzaiLoadFailure::ModelInitFailed;
    return result;
  }

#if AZOOKEY_WITH_LLAMA_CPP
  (void)LlamaBackend();
  auto runtime = std::make_unique<ZenzaiModelRuntime>();
  std::optional<LlamaLogCapture> log_capture;
  log_capture.emplace();

  auto model_params = llama_model_default_params();
  std::array<ggml_backend_dev_t, 2> devices{};
  if (options.use_vulkan) {
    const auto registry = ggml_backend_reg_by_name("Vulkan");
    if (!registry || ggml_backend_reg_dev_count(registry) == 0) {
      result.ok = false;
      result.error = "Vulkan backend has no available device";
      result.failure = ZenzaiLoadFailure::NoDevice;
      return result;
    }
    devices[0] = ggml_backend_reg_dev_get(registry, 0);
  }
  model_params.devices = devices.data();
  model_params.n_gpu_layers = options.use_vulkan ? options.n_gpu_layers : 0;
  const auto tokenizer_metadata = ReadGgufTokenizerMetadata(path);
  result.info.prompt_format = options.prompt_format.value_or(
      tokenizer_metadata ? InferZenzaiPromptFormat(*tokenizer_metadata)
                         : ZenzaiPromptFormat::ZenzV3);
  const auto described_overrides = tokenizer_metadata ? BuildZenzaiKvOverrides(*tokenizer_metadata)
                                                      : std::vector<ZenzaiKvOverride>{};
  // llama.cpp reads the array until it hits an entry with an empty key, so keep a zeroed tail.
  std::vector<llama_model_kv_override> kv_overrides(described_overrides.size() + 1);
  for (size_t i = 0; i < described_overrides.size(); ++i) {
    const auto& described = described_overrides[i];
    auto& entry = kv_overrides[i];
    std::snprintf(entry.key, sizeof(entry.key), "%.*s", static_cast<int>(described.key.size()),
                  described.key.data());
    switch (described.type) {
      case ZenzaiKvOverride::Type::String:
        entry.tag = LLAMA_KV_OVERRIDE_TYPE_STR;
        std::snprintf(entry.val_str, sizeof(entry.val_str), "%.*s",
                      static_cast<int>(described.string_value.size()),
                      described.string_value.data());
        break;
      case ZenzaiKvOverride::Type::Int:
        entry.tag = LLAMA_KV_OVERRIDE_TYPE_INT;
        entry.val_i64 = described.int_value;
        break;
    }
  }
  if (!described_overrides.empty()) {
    model_params.kv_overrides = kv_overrides.data();
  }
  struct ModelAttempt {
    bool ok{false};
    llama_model* model{nullptr};
    std::string error;
  };
  bool first_attempt = true;
  const auto attempt = [&](bool use_mmap) {
    // Each attempt reports only its own llama.cpp errors.
    if (!first_attempt) {
      log_capture.reset();
      log_capture.emplace();
    }
    first_attempt = false;
    // AUTO maps the file unless a device cannot use mapped buffers. A read load
    // also turns lazy reading off, since that reads through a mapping as well.
    const auto settings = ModelLoadSettingsFor(use_mmap);
    model_params.load_mode = settings.map_file ? LLAMA_LOAD_MODE_AUTO : LLAMA_LOAD_MODE_NONE;
    model_params.lazy_mode = settings.lazy_load ? LLAMA_LAZY_MODE_AUTO : LLAMA_LAZY_MODE_OFF;
    model_params.use_extra_bufts = settings.repack_weights;
    ModelAttempt out;
    // llama.cpp opens model files through ggml_fopen, which decodes the name as UTF-8
    // on Windows, so the UTF-8 bytes are passed through unchanged.
    out.model = llama_model_load_from_file(path.c_str(), model_params);
    out.ok = out.model != nullptr;
    if (!out.ok) out.error = log_capture->error();
    return out;
  };
  const auto preflight = [&path] {
    try {
      return PreflightModelMapping(core::Utf8Path(path));
    } catch (...) {
      // A path that does not convert is left to llama.cpp, which reports its own error.
      return false;
    }
  };
  const bool preflight_ok = !options.use_mmap || preflight();
  auto model_attempt = LoadWithMmapFallback(options.use_mmap, preflight_ok, attempt, &result.mmap);
  runtime->model = model_attempt.model;
  if (!runtime->model) {
    result.ok = false;
    result.error = "llama.cpp model load failed";
    result.failure = ZenzaiLoadFailure::ModelInitFailed;
    if (!model_attempt.error.empty()) {
      result.error += ": " + model_attempt.error;
    }
    return result;
  }

  auto context_params = llama_context_default_params();
  context_params.offload_kqv = options.use_vulkan;
  context_params.op_offload = options.use_vulkan;
  context_params.n_ctx = 512;
  context_params.n_batch = context_params.n_ctx;
  context_params.n_ubatch = context_params.n_ctx;
  // Serialized generation/NLL reuse working IDs: beam 1..4, NLL 1..16, prompt 0.
  context_params.n_seq_max = ZenzaiModelRuntime::kMaxNllSequences + 1;
  context_params.kv_unified = true;  // beam and NLL sequences share the decoded prompt prefix
  const auto n_threads =
      options.n_threads.value_or(RecommendedZenzaiThreadCount(std::thread::hardware_concurrency()));
  context_params.n_threads = n_threads;
  context_params.n_threads_batch = n_threads;
  runtime->context = llama_init_from_model(runtime->model, context_params);
  if (!runtime->context) {
    result.ok = false;
    result.error = "llama.cpp context creation failed";
    result.failure = ZenzaiLoadFailure::ContextInitFailed;
    const auto detail = log_capture->error();
    if (!detail.empty()) {
      result.error += ": " + detail;
    }
    return result;
  }
  runtime->n_threads = n_threads;
  runtime->prompt_format = result.info.prompt_format;
  runtime->excluded_choice_tokens = ExcludedChoiceTokens(llama_model_get_vocab(runtime->model));

  result.runtime = std::move(runtime);
#else
  if (options.use_vulkan) {
    result.ok = false;
    result.error = "Vulkan backend requires a llama.cpp build with ggml-vulkan";
    result.failure = ZenzaiLoadFailure::NoDevice;
    return result;
  }
  auto runtime = std::make_unique<ZenzaiModelRuntime>();
  runtime->mock_candidates_for_tests = options.mock_candidates_for_tests;
  runtime->n_threads = options.n_threads.value_or(0);
  result.info.prompt_format = options.prompt_format.value_or(ZenzaiPromptFormat::ZenzV3);
  runtime->prompt_format = result.info.prompt_format;
  result.runtime = std::move(runtime);
#endif
  result.ok = true;
  result.error.clear();
  return result;
}

ZenzaiModelConverter::ZenzaiModelConverter(ZenzaiLoadResult&& loaded, core::IConverter* fallback)
    : info_(std::move(loaded.info)), runtime_(std::move(loaded.runtime)), fallback_(fallback) {}

ZenzaiModelConverter::~ZenzaiModelConverter() = default;

std::optional<int32_t> ZenzaiModelConverter::thread_count() const {
  if (!runtime_) return std::nullopt;
  return runtime_->n_threads;
}

void ZenzaiModelConverter::SetThreadCount(int32_t n_threads) {
  if (!runtime_ || n_threads <= 0 || runtime_->n_threads == n_threads) return;
#if AZOOKEY_WITH_LLAMA_CPP
  if (runtime_->context) llama_set_n_threads(runtime_->context, n_threads, n_threads);
#endif
  runtime_->n_threads = n_threads;
}

NllOutcome ZenzaiModelConverter::RerankNll(const std::string& kana,
                                           std::vector<core::Candidate>& candidates,
                                           const core::ConversionContext& context, NllConfig config,
                                           uint64_t config_revision) {
  if (!AZOOKEY_WITH_LLAMA_CPP || !runtime_) return NllOutcome{"model_not_loaded"};
  auto result = RerankWithNll(candidates, config, nll_circuit_, config_revision, context,
                              [&](std::span<const std::string> surfaces,
                                  const core::ConversionContext& bounded) -> NllEvaluation {
                                return EvaluateNllForValidation(kana, surfaces, bounded);
                              });
  if (result.reason == "budget_exceeded" || result.reason == "infer_error")
    last_error_ = "nll-scorer:" + result.reason;
  return result;
}

NllEvaluation ZenzaiModelConverter::EvaluateNllForValidation(
    const std::string& kana, std::span<const std::string> surfaces,
    const core::ConversionContext& context) {
  if (!runtime_) throw std::runtime_error("nll runtime unavailable");
#if AZOOKEY_WITH_LLAMA_CPP
  return runtime_->ScoreNll(kana, surfaces, context);
#else
  (void)kana;
  (void)surfaces;
  (void)context;
  throw std::runtime_error("nll requires llama.cpp");
#endif
}

std::optional<ZenzaiDecodeStats> ZenzaiModelConverter::last_decode_stats() const {
  return runtime_ ? runtime_->last_decode_stats : std::nullopt;
}

std::vector<int32_t> ZenzaiModelConverter::TokenizePromptForValidation(
    const std::string& kana, const core::ConversionContext& context) const {
#if AZOOKEY_WITH_LLAMA_CPP
  if (!runtime_) {
    throw std::runtime_error("llama.cpp runtime is not ready");
  }
  const auto tokens = runtime_->TokenizePrompt(kana, context);
  return {tokens.begin(), tokens.end()};
#else
  (void)kana;
  (void)context;
  throw std::runtime_error("prompt token validation requires llama.cpp");
#endif
}

std::vector<core::Candidate> ZenzaiModelConverter::Convert(const std::string& kana,
                                                           const core::ConversionContext& context) {
  last_error_.reset();
  deadline_fallback_ = false;
  if (IsCanceled(context)) {
    return {};
  }
  if (!context.live &&
      (kana.find("＿") != std::string::npos || kana.find("＠") != std::string::npos)) {
    // The model can replace these symbols and the kana around them.
    if (runtime_) runtime_->last_decode_stats.reset();
    return {{kana, kana, 1.0, core::CandidateSource::Heuristic, "symbol-passthrough"}};
  }
  if (!runtime_) {
    return DegradeToFallback(kana, context, "model-not-ready");
  }

  std::vector<core::Candidate> candidates;
  std::vector<bool> unfinished;
  std::optional<std::string> skipped_reason;
  try {
    const auto generated = runtime_->Generate(kana, context);
    if (IsCanceled(context)) {
      return {};
    }
    candidates.reserve(generated.size());
    unfinished.reserve(generated.size());
    for (const auto& item : generated) {
      const auto surface = UsableGeneratedSurface(item);
      if (!surface) {
        skipped_reason = ContainsPrivateUseCodepoint(item.surface) ? "private-use-surface"
                                                                   : "invalid-utf8-surface";
        continue;
      }
      const bool trimmed_incomplete_utf8_suffix = surface->size() != item.surface.size();
      // Keep the full decoding-path cost. Dropping the partial token's logprob would
      // overstate the probability of the prefix that is safe to display.
      const auto avg =
          item.token_count > 0 ? item.total_logprob / static_cast<double>(item.token_count) : 0.0;
      core::Candidate candidate;
      candidate.surface = *surface;
      candidate.reading = kana;
      candidate.score = NormalizeLogprob(item.total_logprob, item.token_count);
      candidate.source = core::CandidateSource::Model;
      if (item.token_count > 0 && std::isfinite(avg)) {
        candidate.rerank_signals.zenzai_avg_logprob = avg;
      }
      candidate.rerank_signals.candidate_length = core::ComputeCandidateLength(candidate.surface);
      candidate.debug_info =
          "zenzai;lp=" + FormatDouble(item.total_logprob) + ";avg=" + FormatDouble(avg);
      if (trimmed_incomplete_utf8_suffix) {
        AppendDebugTag(candidate.debug_info, "utf8-prefix-trimmed");
      }
      candidates.push_back(std::move(candidate));
      unfinished.push_back(item.unfinished);
    }
    candidates = RankUnfinishedBehindCompleted(std::move(candidates), unfinished);
  } catch (const std::exception& ex) {
    return DegradeToFallback(kana, context, std::string("exception:") + ex.what());
  } catch (...) {
    return DegradeToFallback(kana, context, "exception:unknown");
  }

  DedupBySurface(candidates);
  if (IsCanceled(context)) {
    return {};
  }
  if (candidates.empty() && !skipped_reason && runtime_->last_decode_stats &&
      runtime_->last_decode_stats->deadline_exceeded) {
    // Spec 8.2: the deadline came before the first beam step, so there is no best-so-far beam
    // to return. The fallback answers instead, and the cut-off stays an ordinary result.
    deadline_fallback_ = true;
    if (!fallback_) return {};
    auto fallback = fallback_->Convert(kana, context);
    for (auto& candidate : fallback) {
      AppendDebugTag(candidate.debug_info, "zenzai-deadline-fallback");
    }
    return fallback;
  }
  if (candidates.empty()) {
    return DegradeToFallback(kana, context, skipped_reason.value_or("empty-generation"));
  }
  SortAndLimitModelCandidates(candidates, RequestedCandidateLimit(context));
  return candidates;
}

std::vector<core::Candidate> ZenzaiModelConverter::PredictNext(
    const std::string& kana, const core::ConversionContext& context) {
  if (!fallback_) return {};
  auto candidates = fallback_->PredictNext(kana, context);
  TagFallback(candidates);
  return candidates;
}

std::vector<core::Candidate> ZenzaiModelConverter::Correct(const std::string& kana,
                                                           const core::CorrectionHint& hint,
                                                           const core::ConversionContext& context) {
  if (!fallback_) return {};
  auto candidates = fallback_->Correct(kana, hint, context);
  TagFallback(candidates);
  return candidates;
}

void ZenzaiModelConverter::Commit(const core::Candidate& selected_candidate,
                                  const core::ConversionContext& context) {
  if (!fallback_) return;
  fallback_->Commit(selected_candidate, context);
}

void ZenzaiModelConverter::Learn(const std::string& committed_surface,
                                 const std::string& committed_reading) {
  if (!fallback_) return;
  fallback_->Learn(committed_surface, committed_reading);
}

void ZenzaiModelConverter::Forget(const std::string& reading, const std::string& surface) {
  if (fallback_) fallback_->Forget(reading, surface);
}

void ZenzaiModelConverter::ResetLearned() {
  if (fallback_) fallback_->ResetLearned();
}

bool ZenzaiModelConverter::Contains(const std::string& reading, const std::string& surface) const {
  return fallback_ && fallback_->Contains(reading, surface);
}

std::vector<core::Candidate> ZenzaiModelConverter::DegradeToFallback(
    const std::string& kana, const core::ConversionContext& context, const std::string& reason) {
  last_error_ = "zenzai-degraded:" + reason;
  if (!fallback_) return {};
  auto candidates = fallback_->Convert(kana, context);
  for (auto& candidate : candidates) {
    AppendDebugTag(candidate.debug_info, "zenzai-degraded");
    AppendDebugTag(candidate.debug_info, reason);
  }
  return candidates;
}

void ZenzaiModelConverter::TagFallback(std::vector<core::Candidate>& candidates) const {
  for (auto& candidate : candidates) {
    AppendDebugTag(candidate.debug_info, "zenzai-gguf-loaded");
    AppendDebugTag(candidate.debug_info, "fallback-converter");
  }
}

}  // namespace azookey::host
