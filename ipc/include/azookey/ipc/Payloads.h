#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace azookey::ipc {

inline constexpr int kHandshakeProtocolVersion = 1;

struct HandshakeRequest {
  std::string tip_version;
  int protocol_version{kHandshakeProtocolVersion};
  std::vector<std::string> capabilities;
  std::string client_id;
  std::string handshake_token;
};

struct HandshakeResponse {
  std::string host_version;
  int protocol_version{kHandshakeProtocolVersion};
  bool accepted{false};
  bool model_loaded{false};
  std::string host_generation_id;
  std::vector<std::string> capabilities;
  bool batch_romaji_conversion{false};
  std::string batch_romaji_preview_style{"kana"};
  std::string batch_conversion_mode{"neural"};
  bool batch_auto_punctuation{false};
  bool number_rewriter{false};
  bool katakana_rewriter{false};
  bool date_time_rewriter{false};
  bool calculator_rewriter{false};
  uint32_t max_candidates{9};
  bool symbol_rewriter{false};
  bool emoji_rewriter{false};
  bool emoji_trigger_search{true};
  uint32_t emoji_max_candidates{12};
  uint32_t emoji_trigger_min_query_length{1};
};

struct PingPayload {
  uint64_t nonce{};
  uint64_t t_ms{};
};

struct HealthPayload {
  std::string status;   // "ok" | "degraded" | "error"
  std::string backend;  // "cpu" | "cuda" | "vulkan"
  bool model_loaded{false};
  std::optional<uint32_t> vram_mb;
  std::optional<std::string> last_error;
};

// State of the neologd_lexicon layer in this Host process
// (auto-word-registration-spec section 15.14). The Host handles the pack only
// at startup, so a consent given after startup stays "not_requested" until
// the Host restarts.
inline constexpr std::string_view kNeologdLayerNotRequested = "not_requested";
inline constexpr std::string_view kNeologdLayerLoading = "loading";
inline constexpr std::string_view kNeologdLayerReady = "ready";
inline constexpr std::string_view kNeologdLayerMissingPack = "missing_pack";
inline constexpr std::string_view kNeologdLayerError = "error";

struct NeologdLayerStatus {
  std::string state{kNeologdLayerNotRequested};
  // Fixed failure class from the neologd_pack_load log; never a path or a
  // server response. Present only for "error".
  std::optional<std::string> reason;
};

// Startup BackendSelector snapshot. Only fixed classification names and
// non-identifying facts; never adapter names, paths, or free-form errors.
struct BackendSelectionDiagnostics {
  std::string source;  // "cli" | "settings" | "auto"
  std::string auto_backend;
  std::string reason;
  bool adapters_known{false};
  uint64_t hw_gpu_count{};
  uint64_t hw_ml_only_count{};
  bool vulkan_loader{false};
  bool cuda_runtime{false};
  uint32_t os_build{};  // 0 when unknown (including skipped SafeMode probes).
  bool winml_os_eligible{false};
  bool on_battery{false};
};

struct QueryDiagnosticsPayload {
  bool model_loaded{false};
  std::optional<std::string> loaded_model_path;
  std::string engine;
  std::string backend;
  uint64_t rss_mb{};
  std::optional<std::string> ep;
  std::optional<std::string> ep_state;
  std::optional<std::string> ep_last_error;
  uint64_t learning_entries{};
  uint64_t user_dict_entries{};
  std::string fallback_state;
  std::optional<std::string> last_error;
  // Protocol v1 additive field (DEV-1534). Absent from Hosts that predate it.
  std::optional<NeologdLayerStatus> neologd_layer;
  // Protocol v1 additive field. Absent from Hosts that predate it.
  std::optional<BackendSelectionDiagnostics> backend_selection;
  // Protocol v1 additive field (DEV-1787). "zenz-v3" or "kanakanji-edge-v1", the prompt format
  // of the loaded model (declared or inferred). Absent when no model is loaded and from Hosts
  // that predate it.
  std::optional<std::string> prompt_format;
  // Protocol v1 additive field (DEV-2149). True when this Host start rebuilt the typo v2 store
  // from a corrupt file (D-010). Sent only when true; absent reads as false.
  bool typo_store_rebuilt{false};
};

struct LoadModelRequest {
  std::string path;
  std::string backend;  // "cpu" | "cuda" | "vulkan"
  std::optional<int32_t> n_gpu_layers;
};

struct LoadModelResponse {
  bool ok{false};
  std::optional<std::string> error;
};

// Offsets count UTF-16 code units in the surface the segments belong to
// (candidates[0].surface for QueryCandidatesResponse.segments). Surface and
// reading are carried separately so learning never slices UTF-8 with those
// offsets.
struct LiveSegment {
  uint32_t start_char{};
  uint32_t end_char{};
  double score{};
  bool auto_punctuation{false};
  std::string surface;
  std::string reading;
  uint8_t pos{};
  uint8_t head_pos{};
  uint8_t sem{};
  uint8_t head_sem{};
  // M63 (docs/mixed-english-auto-conversion-spec.md section 9.2): the
  // core::CandidateTag of the segment, English (4) for an English segment whose
  // reading is its raw romaji. Omitted on the wire when 0 (None), as
  // CandidateField.tag is, and independent of auto_punctuation.
  uint8_t tag{0};
};

struct CandidateField {
  std::string surface;
  std::string reading;
  double score{};
  std::string source;
  std::string description;
  // core::CandidateTag value (docs/legacy-parity-spec.md §3.9). Omitted on the
  // wire when 0 (None); unknown values are carried through unchanged.
  uint8_t tag{0};
  // M63 section 9.2: the segments of this candidate, offsets in UTF-16 code
  // units of its own surface. Only M63 candidates carry them; omitted on the
  // wire when empty.
  std::vector<LiveSegment> segments;
};

// Foreground application identity (docs/app-profile-spec.md section 3.1). The
// Host resolves the profile itself; titles are never sent.
struct AppIdentity {
  std::string process_name;
  std::string window_class;
};

struct QueryCandidatesRequest {
  std::string reading;
  std::string left_context;
  uint32_t max_candidates{10};
  bool live{false};
  bool auto_punctuation{false};
  std::string punctuation_style{"ja"};
  std::string emoji_trigger;
  // Missing or invalid event privacy is denied (protocol v1 additive fields).
  bool secure{true};
  bool learning_allowed{false};
  // Absent from older clients and when the TIP could not identify the app;
  // either way the Host applies the global settings without tag boosts.
  std::optional<AppIdentity> app;
  // M60 (docs/inline-english-candidate-spec.md section 6.2): the romaji as
  // typed, kept apart from reading, and the TIP's inlineEnglishCandidates.
  // Both are omitted on the wire when empty / false.
  std::string raw_romaji;
  bool english_candidates{false};
  // M63 section 9.1: the TIP's mixedEnglishAutoConversion, sent with
  // raw_romaji and english_candidates. Omitted on the wire when false.
  bool mixed_english{false};
  // DEV-1734 (legacy-parity-spec section 5.4): other readings of the same
  // romaji, each "nn" + vowel read as ん + あ行/や行. The candidate window
  // (live = false) may convert one of them instead and return it as
  // corrected_reading. Omitted on the wire when empty; an older Host ignores it
  // and converts `reading`.
  std::vector<std::string> alt_readings;
  // M55 (typo-correction-learning-spec section 12.13): the keys as typed, for
  // typo correction. Omitted on the wire when empty and on a secure request.
  // Decoding keeps it only on a request that says "secure": false, of at most
  // kMaxRawKeysBytes and within the section 12.12.1 alphabet; anything else
  // decodes as empty, so a secure or legacy request never carries it.
  std::string raw_keys;
  // M55 section 12.13: "off", "suggest", "rank" or "aggressive". Any other
  // value, and absence, decode as empty (the Host settings apply). The Host
  // never lets it raise the mode its settings resolve to.
  std::string typo_correction_mode;
  // M66 (segment-editing-spec section 5.1): the reading after the first
  // segment, which `reading` then holds. A non-empty value makes this a first
  // segment's request, which the Host converts as given, without any reading
  // correction or corrected_reading (section 5.3). Omitted on the wire when
  // empty; absence, an empty string and a non-string decode as empty, and an
  // older Host ignores it. The name holds "reading" so the runtime log redacts
  // it like the reading.
  std::string remaining_reading;
};

// M55 section 12.13: raw_keys longer than this many bytes is dropped on decode.
inline constexpr size_t kMaxRawKeysBytes = 256;

struct QueryCandidatesResponse {
  std::vector<CandidateField> candidates;
  std::vector<LiveSegment> segments;
  bool partial{false};
  bool ok{true};
  std::optional<std::string> error;
  // M35 auto_replace: the reading the host substituted for the requested one.
  // Empty means no correction was applied, which is also how an older host that
  // omits the field decodes.
  std::string corrected_reading;
  // M56: identifies this response's original candidates array for the TIP.
  std::optional<std::string> exposure_id;
};

// request_id travels in the Envelope, as with QueryCandidates.
struct QueryLiveConversionRequest {
  std::string kana;
  std::string context;
  // M59 dynamic punctuation (dynamic-punctuation-spec section 7.1). The TIP
  // decides the timing (section 7.1.1); absent fields keep the pre-M59 shape
  // (no punctuation, "ja").
  bool auto_punctuation{false};
  std::string punctuation_style{"ja"};
  // M63 section 9.1: the romaji as typed and the TIP's
  // mixedEnglishAutoConversion. Omitted on the wire when empty / false.
  std::string raw_romaji;
  bool mixed_english{false};
  // M63 section 9.4: the event privacy. Missing is secure, as on
  // QueryCandidatesRequest; only false goes on the wire, so a secure request
  // keeps the pre-M63 shape.
  bool secure{true};
};

// DEV-1734: alt_readings beyond this many are dropped on decode. Three
// ambiguous positions give at most seven other readings; the TIP sends one.
inline constexpr size_t kMaxAltReadings = 7;

struct QueryLiveConversionResponse {
  std::string surface;
  double confidence{};  // Normalized to [0.0, 1.0].
  // The segments of `surface`, with any inserted mark flagged auto_punctuation
  // (section 7.4). Set when punctuation insertion was enabled for this request
  // (section 7.2), when mixed English conversion made the answer (M63), and when
  // it was converted from a reading other than the requested one, which the single
  // segment then names (legacy-parity-spec section 2.2). Omitted from the wire
  // when empty.
  std::vector<LiveSegment> segments;
};

// request_id travels in the Envelope. Phase 5 supports only mode="word".
struct QueryPredictionsRequest {
  std::string kana;
  std::string left_side_context;
  std::string mode{"word"};
  std::optional<AppIdentity> app;  // As QueryCandidatesRequest::app.
  // DEV-1829: the event privacy. Missing is secure, as on
  // QueryLiveConversionRequest; only false goes on the wire. The Host answers a
  // secure query with no predictions.
  bool secure{true};
};

struct QueryPredictionsResponse {
  std::vector<CandidateField> predictions;
  bool ok{true};
  std::optional<std::string> error;
};

struct BatchConversionSegment {
  std::string reading;
  std::vector<CandidateField> candidates;
};

struct QueryBatchConversionRequest {
  std::string reading;
  std::string raw_romaji;
  std::string mode{"neural"};
  bool auto_punctuation{false};
  uint32_t max_candidates{10};
  bool ai_allowed{false};
  bool external_ai_allowed{false};
  std::string ai_backend;  // Empty preserves the host's root setting for older clients.
  // M60 (docs/romaji-batch-conversion-spec.md section 6.1): English candidates
  // for a neural batch that stays one segment. Omitted on the wire when false.
  bool english_candidates{false};
  // M63 section 9.4: the event privacy. Missing is secure, as on
  // QueryCandidatesRequest; only false goes on the wire.
  bool secure{true};
};

struct QueryBatchConversionResponse {
  std::vector<BatchConversionSegment> segments;
  std::string full_surface;
  bool partial{false};
  bool canceled{false};
  std::optional<std::string> error_class;
};

struct ReverseConvertRequest {
  std::string surface;
};

struct ReverseConvertResponse {
  // Empty reading with confidence 0 means no matching dictionary entry.
  std::string reading;
  double confidence{};
};

// DEV-1974 M32 update download (sideload-packaging-spec section 6.3). FetchUpdate starts the
// download of the version update-status.json records as available; QueryUpdateFetch (empty
// payload) reports it; CancelUpdateFetch stops it. All three answer UpdateFetchResponse at once.
// The Host advertises the "update_fetch" capability.
struct FetchUpdateRequest {
  std::string version;  // Required: MAJOR.MINOR.PATCH, without a leading 'v'.
};

struct CancelUpdateFetchRequest {
  std::string version;  // Required: the download the sender means, never another one.
};

struct UpdateFetchResponse {
  // false when the request itself was refused: "invalid_request", "busy", "not_available",
  // "disabled", "update_unavailable", "not_running" (CancelUpdateFetch) or
  // "not authenticated". The fields below still describe the Host's current download.
  bool ok{true};
  std::optional<std::string> error;
  std::string state{"idle"};  // "idle" | "running" | "ready" | "failed".
  std::string version;
  uint64_t received_bytes{};
  uint64_t total_bytes{};
  std::string sha256;        // When ready: the lowercase hex SHA-256 of the verified file.
  std::string result_error;  // When failed: a fixed category (section 6.3).
  // DEV-2081, when ready and the Vulkan add-on is installed: the lowercase hex SHA-256 of the
  // verified add-on MSI of the same version, or else the fixed category it failed with. Both are
  // left out of the JSON when empty; a Host without them answers neither.
  std::string addon_sha256;
  std::string addon_error;
};

std::string BuildFetchUpdateRequest(const FetchUpdateRequest& p);
std::optional<FetchUpdateRequest> ParseFetchUpdateRequest(const std::string& json);
std::string BuildCancelUpdateFetchRequest(const CancelUpdateFetchRequest& p);
std::optional<CancelUpdateFetchRequest> ParseCancelUpdateFetchRequest(const std::string& json);
std::string BuildUpdateFetchResponse(const UpdateFetchResponse& p);
std::optional<UpdateFetchResponse> ParseUpdateFetchResponse(const std::string& json);

struct CancelPayload {
  uint64_t target_request_id{};
};

struct CommitObservationRequest {
  std::string reading;
  CandidateField chosen;
  std::vector<CandidateField> shown;
  std::string left_context;
  uint64_t timestamp_ms{};
  // Idempotency key for at-least-once delivery (DEV-554). Unique per TIP
  // instance and stable across resends of the same commit, so a Host that
  // already applied the observation can ignore the duplicate. Empty means the
  // sender does not support dedupe; privacy authorization is still required.
  std::string observation_id;
  // Missing or invalid event privacy is denied (protocol v1 additive fields).
  bool secure{true};
  bool learning_allowed{false};
  // The app that took the text (DEV-1184). Only the typo record can keep it;
  // learning rows never name an app (user-learning-enhancement-spec §4.4).
  std::optional<AppIdentity> app;
  // M56: the native display time (Unix epoch milliseconds) and the zero-based
  // positions of rendered rows in the identified QueryCandidates response.
  std::optional<uint64_t> shown_at_ms;
  std::optional<std::string> exposure_id;
  std::optional<std::vector<uint32_t>> shown_candidate_indices;
};

struct CommitObservationResponse {
  bool ok{false};
};

struct ObservedSegment {
  std::string reading;
  CandidateField chosen;
  std::vector<CandidateField> shown;
  bool is_auto_punctuation{false};
};

struct CommitSegmentsObservationRequest {
  std::vector<ObservedSegment> segments;
  std::string left_context;
  uint64_t timestamp_ms{};
  std::string observation_id;
  // Missing or invalid event privacy is denied (protocol v1 additive fields).
  bool secure{true};
  bool learning_allowed{false};
  // The app that took the text (DEV-1184). Only the typo record can keep it;
  // learning rows never name an app (user-learning-enhancement-spec §4.4).
  std::optional<AppIdentity> app;
};

std::string BuildCommitSegmentsObservationRequest(const CommitSegmentsObservationRequest& p);
std::optional<CommitSegmentsObservationRequest> ParseCommitSegmentsObservationRequest(
    const std::string& json);

// Correction of a commit (user-learning-enhancement-spec section 4.1, DEV-1529).
// "undo" is an immediate Backspace right after the commit: the rejected
// surface is penalized and nothing is accepted. "reconvert" replaces the
// rejected surface with selected_surface. Sent only to Hosts that advertise
// the "commit_correction" capability; the answer is CommitObservationResponse.
inline constexpr std::string_view kCorrectionKindUndo = "undo";
inline constexpr std::string_view kCorrectionKindReconvert = "reconvert";

struct CommitCorrectionRequest {
  std::string kind;
  std::string reading;
  std::string rejected_surface;
  // Required for "reconvert" and must differ from rejected_surface; absent
  // for "undo".
  std::optional<std::string> selected_surface;
  std::string left_context;
  uint64_t timestamp_ms{};
  std::string observation_id;
  // Missing or invalid event privacy is denied.
  bool secure{true};
  bool learning_allowed{false};
  std::optional<AppIdentity> app;
  // M56: the original commit's observation_id, distinct from this event's ID.
  std::optional<std::string> target_observation_id;
};

std::string BuildCommitCorrectionRequest(const CommitCorrectionRequest& p);
std::optional<CommitCorrectionRequest> ParseCommitCorrectionRequest(const std::string& json);

struct AddUserWordRequest {
  std::string word;
  std::string ruby;
  std::optional<int32_t> cid;
  std::optional<int32_t> mid;
  std::optional<double> value;
  // A part-of-speech id (docs/user-dictionary-pos-spec.md 7.1); absent for a
  // noun. Sent only to a Host announcing the `user_dict_pos` capability: an
  // older Host drops it silently.
  std::optional<std::string> pos;
};

// Handshake capabilities of the user dictionary (user-dictionary-pos-spec 7.4).
inline constexpr std::string_view kCapabilityUserDictPos = "user_dict_pos";

// Error codes carried in the `error` field of AddUserWordResponse and
// RemoveUserWordResponse (DEV-1581). The first six, and dictionary_too_new,
// are the names of host::UserDictionaryEditResult; the Dispatcher checks that
// they agree.
inline constexpr std::string_view kUserDictErrorBusy = "busy";
inline constexpr std::string_view kUserDictErrorLockFailed = "lock_failed";
inline constexpr std::string_view kUserDictErrorLoadFailed = "load_failed";
inline constexpr std::string_view kUserDictErrorSaveFailed = "save_failed";
inline constexpr std::string_view kUserDictErrorNotFound = "not_found";
inline constexpr std::string_view kUserDictErrorUnavailable = "unavailable";
inline constexpr std::string_view kUserDictErrorInvalidRequest = "invalid_request";
inline constexpr std::string_view kUserDictErrorNotAuthenticated = "not_authenticated";
// The `pos` is not an id of the table, or the word does not meet section 4.4.
inline constexpr std::string_view kUserDictErrorInvalidPos = "invalid_pos";
// The dictionary on disk has version 3 or later and is not changed (section 3.2).
inline constexpr std::string_view kUserDictErrorDictionaryTooNew = "dictionary_too_new";

struct AddUserWordResponse {
  bool ok{false};
  std::optional<std::string> generated_id;
  // One of the kUserDictError* codes when ok=false; an older Host omits it.
  std::optional<std::string> error;
};

struct RemoveUserWordRequest {
  std::string word;
  std::string ruby;
};

struct RemoveUserWordResponse {
  bool ok{false};
  std::optional<std::string> error;
};

struct UpdateConfigResponse {
  bool ok{false};
  std::optional<std::string> error;
};

// M35. Fire-and-forget: the TIP does not wait for a reply, and the response
// exists so the handler has a shape to build when one is ever needed.
struct ObserveTypoRequest {
  std::string wrong_reading;
  std::string correct_reading;
  uint64_t timestamp_ms{};
  // Missing or invalid event privacy is denied (protocol v1 additive fields).
  bool secure{true};
  bool learning_allowed{false};
};

struct ObserveTypoResponse {
  bool ok{false};
};

// M36-A approval flow.
struct ListNewWordCandidatesRequest {
  // One of "pending", "confirmed", "rejected". An unknown value is rejected by
  // the parser rather than silently listing everything.
  std::string state_filter{"pending"};
  uint32_t max_items{50};
};

struct NewWordField {
  std::string surface;
  std::string reading;
  std::string source;
  std::string state;
  uint32_t count{0};
  uint64_t last_seen_epoch{0};
};

// Error codes carried in the `error` field of the two M36-A responses
// (docs/auto-word-registration-spec.md section 7-1).
inline constexpr std::string_view kNewWordErrorInvalidRequest = "invalid_request";
inline constexpr std::string_view kNewWordErrorStoreUnavailable = "store_unavailable";
inline constexpr std::string_view kNewWordErrorNotAuthenticated = "not_authenticated";
inline constexpr std::string_view kNewWordErrorNotFound = "not_found";
inline constexpr std::string_view kNewWordErrorSaveFailed = "save_failed";

struct ListNewWordCandidatesResponse {
  // false with `error` set when the list could not be produced; an empty
  // `items` with ok=true means there really are no words in that state.
  // Absent on the wire means true (protocol v1 additive field).
  bool ok{true};
  std::optional<std::string> error;
  std::vector<NewWordField> items;
};

struct ResolveNewWordRequest {
  std::string surface;
  std::string reading;
  // "confirm" or "reject"; any other value fails the parse.
  std::string action;
};

struct ResolveNewWordResponse {
  // true when the word is in the requested state after the call and that state
  // is on disk. Re-confirming a confirmed word is ok=true, changed=false.
  bool ok{false};
  // true only when this call moved the word to a new state. Absent means false.
  bool changed{false};
  std::optional<std::string> error;
};

// Builders return the JSON payload string (Envelope.payload_json content).
std::string BuildHandshakeRequest(const HandshakeRequest& p);
std::string BuildHandshakeResponse(const HandshakeResponse& p);
std::string BuildPing(const PingPayload& p);
std::string BuildHealth(const HealthPayload& p);
std::string BuildQueryDiagnostics(const QueryDiagnosticsPayload& p);
std::string BuildLoadModelRequest(const LoadModelRequest& p);
std::string BuildLoadModelResponse(const LoadModelResponse& p);
std::string BuildQueryCandidatesRequest(const QueryCandidatesRequest& p);
std::string BuildQueryCandidatesResponse(const QueryCandidatesResponse& p);
std::string BuildQueryLiveConversionRequest(const QueryLiveConversionRequest& p);
std::string BuildQueryLiveConversionResponse(const QueryLiveConversionResponse& p);
std::string BuildQueryPredictionsRequest(const QueryPredictionsRequest& p);
std::string BuildQueryPredictionsResponse(const QueryPredictionsResponse& p);
std::string BuildQueryBatchConversionRequest(const QueryBatchConversionRequest& p);
std::string BuildQueryBatchConversionResponse(const QueryBatchConversionResponse& p);
std::string BuildReverseConvertRequest(const ReverseConvertRequest& p);
std::string BuildReverseConvertResponse(const ReverseConvertResponse& p);
std::string BuildCancel(const CancelPayload& p);
std::string BuildCommitObservationRequest(const CommitObservationRequest& p);
std::string BuildCommitObservationResponse(const CommitObservationResponse& p);
std::string BuildAddUserWordRequest(const AddUserWordRequest& p);
std::string BuildAddUserWordResponse(const AddUserWordResponse& p);
std::string BuildRemoveUserWordRequest(const RemoveUserWordRequest& p);
std::string BuildRemoveUserWordResponse(const RemoveUserWordResponse& p);
std::string BuildUpdateConfigResponse(const UpdateConfigResponse& p);
std::string BuildObserveTypoRequest(const ObserveTypoRequest& p);
std::string BuildObserveTypoResponse(const ObserveTypoResponse& p);
std::string BuildListNewWordCandidatesRequest(const ListNewWordCandidatesRequest& p);
std::string BuildListNewWordCandidatesResponse(const ListNewWordCandidatesResponse& p);
std::string BuildResolveNewWordRequest(const ResolveNewWordRequest& p);
std::string BuildResolveNewWordResponse(const ResolveNewWordResponse& p);

// Parsers accept the JSON payload string (Envelope.payload_json content).
std::optional<HandshakeRequest> ParseHandshakeRequest(const std::string& json);
std::optional<HandshakeResponse> ParseHandshakeResponse(const std::string& json);
std::optional<PingPayload> ParsePing(const std::string& json);
std::optional<HealthPayload> ParseHealth(const std::string& json);
std::optional<QueryDiagnosticsPayload> ParseQueryDiagnostics(const std::string& json);
std::optional<LoadModelRequest> ParseLoadModelRequest(const std::string& json);
std::optional<LoadModelResponse> ParseLoadModelResponse(const std::string& json);
std::optional<QueryCandidatesRequest> ParseQueryCandidatesRequest(const std::string& json);
std::optional<QueryCandidatesResponse> ParseQueryCandidatesResponse(const std::string& json);
std::optional<QueryLiveConversionRequest> ParseQueryLiveConversionRequest(const std::string& json);
std::optional<QueryLiveConversionResponse> ParseQueryLiveConversionResponse(
    const std::string& json);
std::optional<QueryPredictionsRequest> ParseQueryPredictionsRequest(const std::string& json);
std::optional<QueryPredictionsResponse> ParseQueryPredictionsResponse(const std::string& json);
std::optional<QueryBatchConversionRequest> ParseQueryBatchConversionRequest(
    const std::string& json);
std::optional<QueryBatchConversionResponse> ParseQueryBatchConversionResponse(
    const std::string& json);
std::optional<ReverseConvertRequest> ParseReverseConvertRequest(const std::string& json);
std::optional<ReverseConvertResponse> ParseReverseConvertResponse(const std::string& json);
std::optional<CancelPayload> ParseCancel(const std::string& json);
// The response count is available only after resolving exposure_id. Without it,
// the decoder can validate the indices' form but not their bounds in that array.
std::optional<CommitObservationRequest> ParseCommitObservationRequest(
    const std::string& json, std::optional<std::size_t> exposure_candidate_count = std::nullopt);
std::optional<CommitObservationResponse> ParseCommitObservationResponse(const std::string& json);
std::optional<AddUserWordRequest> ParseAddUserWordRequest(const std::string& json);
std::optional<AddUserWordResponse> ParseAddUserWordResponse(const std::string& json);
std::optional<RemoveUserWordRequest> ParseRemoveUserWordRequest(const std::string& json);
std::optional<RemoveUserWordResponse> ParseRemoveUserWordResponse(const std::string& json);
std::optional<UpdateConfigResponse> ParseUpdateConfigResponse(const std::string& json);
std::optional<ObserveTypoRequest> ParseObserveTypoRequest(const std::string& json);
std::optional<ObserveTypoResponse> ParseObserveTypoResponse(const std::string& json);
std::optional<ListNewWordCandidatesRequest> ParseListNewWordCandidatesRequest(
    const std::string& json);
std::optional<ListNewWordCandidatesResponse> ParseListNewWordCandidatesResponse(
    const std::string& json);
std::optional<ResolveNewWordRequest> ParseResolveNewWordRequest(const std::string& json);
std::optional<ResolveNewWordResponse> ParseResolveNewWordResponse(const std::string& json);

// ---------------------------------------------------------------------------
// M45 model management: ListModels / BenchmarkModel (DEV-1191,
// docs/model-management-spec.md section 4). Later additions append their own
// section below rather than interleaving with this one.

struct ListModelsRequest {
  // Empty means the Host's models directory. Anything else must resolve inside
  // it; "%LOCALAPPDATA%" at the start is expanded.
  std::string directory;
  bool compute_sha256{false};
  // DEV-1821: also return the entries of the Host's default model catalog. Omitted on the wire
  // when false; a Host without the catalog ignores it and sends no "catalog".
  bool include_catalog{false};
};

struct ListedModelMetadata {
  std::string model_family;  // Empty when unknown; omitted on the wire.
  std::string quantization;  // Empty when unknown; omitted on the wire.
  uint64_t n_params{};       // 0 when unknown; omitted on the wire.
};

struct ListedModel {
  std::string path;       // UTF-8 absolute path; the directory for onnx_genai.
  std::string file_name;  // File or directory name.
  std::string format;     // "gguf" | "onnx_genai".
  uint64_t size_bytes{};  // File size, or the directory total for onnx_genai.
  bool valid{false};      // Wire also carries gguf_valid for gguf entries.
  ListedModelMetadata metadata;
  std::string sha256;            // Lowercase hex, only when computed.
  std::string last_load_status;  // "success" | "failed" | "not_loaded".
  std::string last_error;        // Fixed validation/load category; omitted when empty.
  // The id of the default catalog entry this file is (directly in zenzai\, same name, same
  // SHA-256). Only with include_catalog; omitted when empty.
  std::string catalog_id;
};

// One entry of the Host's default model catalog (model-management-spec section 4.1).
struct CatalogModelEntry {
  std::string id;
  std::string display_name;
  std::string file_name;
  bool is_default{false};
  uint64_t size_bytes{};      // 0 for an entry without a source.
  std::string prompt_format;  // "zenz-v3" | "kanakanji-edge-v1".
  bool fetchable{false};      // Has a source; FetchCatalogModel can fetch it.
  std::string state;          // "missing" | "verified" | "mismatch".
  std::string path;           // UTF-8 absolute path in zenzai\, whether or not it exists.
};

struct ListModelsResponse {
  std::vector<ListedModel> models;
  bool ok{true};
  std::optional<std::string> error;
  // Present only when the request asked for it and the Host has the catalog.
  std::optional<std::vector<CatalogModelEntry>> catalog;
};

struct BenchmarkModelRequest {
  std::string path;
  std::string backend{"cpu"};
  std::vector<std::string> cases;  // Readings; empty means the Host's defaults.
  uint32_t iterations{50};
  uint32_t warmup{5};
};

struct BenchmarkModelResponse {
  std::string backend;
  double p50_ms{};
  double p95_ms{};
  double p99_ms{};
  double load_ms{};
  double rss_mb{};
  std::optional<double> vram_mb;  // null when the backend cannot measure it.
  std::string status{"error"};    // "success" | "timeout" | "error".
  uint32_t iterations_completed{};
  std::optional<std::string> error;  // null on success.
};

std::string BuildListModelsRequest(const ListModelsRequest& p);
std::string BuildListModelsResponse(const ListModelsResponse& p);
std::string BuildBenchmarkModelRequest(const BenchmarkModelRequest& p);
std::string BuildBenchmarkModelResponse(const BenchmarkModelResponse& p);
std::optional<ListModelsRequest> ParseListModelsRequest(const std::string& json);
std::optional<ListModelsResponse> ParseListModelsResponse(const std::string& json);
std::optional<BenchmarkModelRequest> ParseBenchmarkModelRequest(const std::string& json);
std::optional<BenchmarkModelResponse> ParseBenchmarkModelResponse(const std::string& json);

// ---------------------------------------------------------------------------
// DEV-1821 catalog model fetch: FetchCatalogModel starts one fetch on the Host
// and returns at once; QueryCatalogFetch (payload {}) reports its progress and
// result. Both answer with CatalogFetchResponse (model-management-spec
// section 4.4). The Host advertises the "fetch_catalog_model" capability.

struct FetchCatalogModelRequest {
  std::string model_id;  // Empty means the catalog's defaultModelId.
};

struct CatalogFetchResponse {
  // false when the request itself was refused: "invalid_request", "busy",
  // "unknown_model_id", "catalog_unavailable", "not_running" (CancelCatalogFetch)
  // or "not authenticated". The fetch fields still describe the Host's current
  // fetch.
  bool ok{true};
  std::optional<std::string> error;
  std::string state{"idle"};  // "idle" | "running" | "done".
  std::string model_id;
  uint64_t received_bytes{};
  uint64_t total_bytes{};
  // When done: "downloaded" | "already_valid" | "offline" | "not_fetchable" | "failed".
  std::string status;
  std::string path;          // When done with downloaded or already_valid.
  std::string result_error;  // When done with failed: a fixed category (section 3.1.2).
};

std::string BuildFetchCatalogModelRequest(const FetchCatalogModelRequest& p);
std::optional<FetchCatalogModelRequest> ParseFetchCatalogModelRequest(const std::string& json);
std::string BuildCatalogFetchResponse(const CatalogFetchResponse& p);
std::optional<CatalogFetchResponse> ParseCatalogFetchResponse(const std::string& json);

// DEV-1840: CancelCatalogFetch stops the running fetch of model_id and answers with
// CatalogFetchResponse at once; the fetch ends as done / failed / "cancelled", which
// QueryCatalogFetch reports. Refused with "not_running" when no fetch of that id runs. The
// Host advertises the "cancel_catalog_fetch" capability.
struct CancelCatalogFetchRequest {
  std::string model_id;  // Required: the fetch the sender means, never another one.
};

std::string BuildCancelCatalogFetchRequest(const CancelCatalogFetchRequest& p);
std::optional<CancelCatalogFetchRequest> ParseCancelCatalogFetchRequest(const std::string& json);

// ---------------------------------------------------------------------------
// M49 learning data management: ListLearningEntries / ForgetLearningEntry /
// ExportLearningData / ImportLearningData (DEV-1190,
// docs/learning-data-management-spec.md section 4).

// Error codes carried in the `error` field of the four responses. Archive
// failures use the BackupErrorCode strings ("invalid_path", "decrypt_failed",
// ...) instead. kLearningDataErrorBlocked is the export and import refusal of
// section 8 (secure input, privacy settings or SafeMode); the name is also the
// one user-dictionary-pos-spec section 6.8 uses.
inline constexpr std::string_view kLearningDataErrorInvalidRequest = "invalid_request";
inline constexpr std::string_view kLearningDataErrorNotAuthenticated = "not_authenticated";
inline constexpr std::string_view kLearningDataErrorStoreUnavailable = "store_unavailable";
inline constexpr std::string_view kLearningDataErrorSaveFailed = "save_failed";
inline constexpr std::string_view kLearningDataErrorUnsupported = "unsupported";
inline constexpr std::string_view kLearningDataErrorBlocked = "blocked";

// Add any new learning data error constant to this list.
inline constexpr std::array kAllLearningDataErrors{
    kLearningDataErrorInvalidRequest,   kLearningDataErrorNotAuthenticated,
    kLearningDataErrorStoreUnavailable, kLearningDataErrorSaveFailed,
    kLearningDataErrorUnsupported,      kLearningDataErrorBlocked,
};

struct ListLearningEntriesRequest {
  // "learning" | "user_dict" | "typo" | "auto_word"; required.
  std::string store;
  std::string query;  // Substring of reading or surface; empty matches all.
  uint32_t limit{100};
  uint32_t offset{0};
};

struct LearningEntryField {
  std::string id;
  std::string channel;  // Learning channel ("kana" / "english"); omitted when empty.
  std::string reading;
  std::string surface;
  double weight{};
  uint64_t last_updated_epoch_sec{};
  std::vector<std::string> tags;
  std::map<std::string, std::string> metadata;
};

struct ExposureTraceSummary {
  uint64_t records{};
  uint64_t size_bytes{};
  uint64_t retention_days{};
};

struct ListLearningEntriesResponse {
  bool ok{true};
  std::optional<std::string> error;
  uint64_t total{};
  std::vector<LearningEntryField> entries;
  // Whole-store summary for "learning", independent of query and page.
  // Older Hosts omit it.
  std::optional<ExposureTraceSummary> exposure_trace;
};

// Exactly one form: `id` (settings app), or `reading` + `surface` with
// store "learning" (the TIP's Ctrl+Shift+Backspace, legacy-parity-spec 7.2).
struct ForgetLearningEntryRequest {
  std::string store;
  std::string id;
  std::string reading;
  std::string surface;
};

struct ForgetLearningEntryResponse {
  bool ok{true};
  // true when an entry matched and is now forgotten (on disk, for learning).
  bool removed{false};
  std::optional<std::string> error;
};

struct ExportLearningDataRequest {
  std::vector<std::string> stores;
  std::string destination_path;  // UTF-8 absolute path ending in .zip.
  bool encrypt{true};
  bool include_settings{false};  // Not supported yet: true is rejected.
};

struct LearningBackupItemField {
  std::string name;
  std::string file;
  uint64_t count{};
  std::string sha256;
};

struct ExportLearningDataResponse {
  // "success" or "error"; `error` carries the reason.
  std::string status{"error"};
  std::optional<std::string> error;
  uint64_t file_size_bytes{};
  bool encrypted{true};
  std::vector<LearningBackupItemField> items;
};

struct ImportLearningDataRequest {
  std::string source_path;                   // UTF-8 absolute path ending in .zip.
  std::string conflict_resolution{"merge"};  // "merge" | "overwrite" | "keep_both".
  std::vector<std::string> stores;
};

struct ImportLearningDataResponse {
  std::string status{"error"};
  std::optional<std::string> error;
  // Keyed by archive item name ("learning", "user_dictionary", ...).
  std::map<std::string, uint64_t> imported_counts;
  std::map<std::string, uint64_t> skipped_counts;
  std::map<std::string, uint64_t> conflict_counts;
};

std::string BuildListLearningEntriesRequest(const ListLearningEntriesRequest& p);
std::string BuildListLearningEntriesResponse(const ListLearningEntriesResponse& p);
std::string BuildForgetLearningEntryRequest(const ForgetLearningEntryRequest& p);
std::string BuildForgetLearningEntryResponse(const ForgetLearningEntryResponse& p);
std::string BuildExportLearningDataRequest(const ExportLearningDataRequest& p);
std::string BuildExportLearningDataResponse(const ExportLearningDataResponse& p);
std::string BuildImportLearningDataRequest(const ImportLearningDataRequest& p);
std::string BuildImportLearningDataResponse(const ImportLearningDataResponse& p);
std::optional<ListLearningEntriesRequest> ParseListLearningEntriesRequest(const std::string& json);
std::optional<ListLearningEntriesResponse> ParseListLearningEntriesResponse(
    const std::string& json);
std::optional<ForgetLearningEntryRequest> ParseForgetLearningEntryRequest(const std::string& json);
std::optional<ForgetLearningEntryResponse> ParseForgetLearningEntryResponse(
    const std::string& json);
std::optional<ExportLearningDataRequest> ParseExportLearningDataRequest(const std::string& json);
std::optional<ExportLearningDataResponse> ParseExportLearningDataResponse(const std::string& json);
std::optional<ImportLearningDataRequest> ParseImportLearningDataRequest(const std::string& json);
std::optional<ImportLearningDataResponse> ParseImportLearningDataResponse(const std::string& json);

// Text dictionaries of other IMEs (docs/user-dictionary-pos-spec.md section
// 7.2). Capability "user_dict_text_import"; MessageType::ImportUserDictionaryText.
inline constexpr std::string_view kCapabilityUserDictTextImport = "user_dict_text_import";

struct ImportUserDictionaryTextRequest {
  std::string source_path;                   // UTF-8 absolute path; any extension.
  std::string format{"auto"};                // "auto" | "msime" | "google" | "azookey_tsv".
  std::string conflict_resolution{"merge"};  // "merge" | "overwrite" | "keep_both".
  bool dry_run{false};
};

struct UserDictionaryTextImportCounts {
  uint64_t added{};
  uint64_t replaced{};
  uint64_t kept{};
  uint64_t duplicates_in_file{};
  uint64_t malformed{};
  uint64_t too_long{};
  uint64_t unsupported_pos{};
  uint64_t pos_mismatch{};
};

struct ImportUserDictionaryTextResponse {
  bool ok{false};
  // Section 7.2: invalid_request, not_authenticated, blocked, invalid_path,
  // source_missing, too_large, unsupported_encoding, bad_encoding,
  // unknown_format, no_entries, too_many_words, busy, lock_failed,
  // load_failed, store_unavailable, dictionary_too_new, save_failed,
  // unavailable.
  std::optional<std::string> error;
  // Set once the file was parsed, also on a later failure.
  std::optional<std::string> format;
  std::optional<std::string> encoding;
  std::optional<UserDictionaryTextImportCounts> counts;
};

std::string BuildImportUserDictionaryTextRequest(const ImportUserDictionaryTextRequest& p);
std::optional<ImportUserDictionaryTextRequest> ParseImportUserDictionaryTextRequest(
    const std::string& json);
std::string BuildImportUserDictionaryTextResponse(const ImportUserDictionaryTextResponse& p);
std::optional<ImportUserDictionaryTextResponse> ParseImportUserDictionaryTextResponse(
    const std::string& json);

// Whole-store reset (learning-data-management-spec section 4.6). Capability
// "learning_reset". Errors are the kLearningDataError* codes.
struct ResetLearningStoreRequest {
  // "learning" | "user_dict" | "typo" | "auto_word"; required.
  std::string store;
};

struct ResetLearningStoreResponse {
  bool ok{true};
  std::optional<std::string> error;
};

std::string BuildResetLearningStoreRequest(const ResetLearningStoreRequest& p);
std::string BuildResetLearningStoreResponse(const ResetLearningStoreResponse& p);
std::optional<ResetLearningStoreRequest> ParseResetLearningStoreRequest(const std::string& json);
std::optional<ResetLearningStoreResponse> ParseResetLearningStoreResponse(const std::string& json);

// Persona ratios (learning-data-management-spec §15). Capability "persona"; the request
// payload is an empty object. Only the four ratios and their basis are sent,
// never a surface. A failure carries kLearningDataErrorNotAuthenticated or
// kLearningDataErrorStoreUnavailable.
struct QueryPersonaResponse {
  bool ok{true};
  std::optional<std::string> error;
  double polite_ratio{};
  double casual_ratio{};
  double technical_ratio{};
  double kaomoji_ratio{};
  // Commits the ratios were computed from; 0 means there is no data yet.
  uint64_t sample_count{};
  uint64_t computed_at_epoch_sec{};
};

std::string BuildQueryPersonaResponse(const QueryPersonaResponse& p);
std::optional<QueryPersonaResponse> ParseQueryPersonaResponse(const std::string& json);

// Batch correction view (proofread-view-spec §2, DEV-1532). Capability
// "detect_anomalies". The settings app sends text the user chose to check;
// text from a secure or learning-disallowed context is never sent, and the
// Host refuses it if it is.
inline constexpr std::string_view kAnomalyErrorBlocked = "blocked";
inline constexpr std::string_view kAnomalyErrorBackendFailed = "backend_failed";

struct DetectAnomaliesRequest {
  std::string text;           // UTF-8, non-empty, at most kMaxAnomalyTextBytes.
  uint32_t max_findings{20};  // Clamped to [1, kMaxAnomalyFindings].
  bool secure{true};
  bool learning_allowed{false};
};

struct AnomalyFindingField {
  // UTF-16 code units into `text`, the unit the WinUI view and ITfRange use.
  uint32_t start{};
  uint32_t length{};
  std::string reason;
  std::vector<std::string> suggestions;
  double confidence{};  // [0, 1]
};

// error: kLearningDataErrorInvalidRequest, kLearningDataErrorNotAuthenticated,
// kLearningDataErrorUnsupported (no usable AI backend or consent),
// kAnomalyErrorBlocked or kAnomalyErrorBackendFailed.
struct DetectAnomaliesResponse {
  bool ok{true};
  std::optional<std::string> error;
  std::vector<AnomalyFindingField> findings;
};

std::string BuildDetectAnomaliesRequest(const DetectAnomaliesRequest& p);
std::string BuildDetectAnomaliesResponse(const DetectAnomaliesResponse& p);
std::optional<DetectAnomaliesRequest> ParseDetectAnomaliesRequest(const std::string& json);
std::optional<DetectAnomaliesResponse> ParseDetectAnomaliesResponse(const std::string& json);

// M16 Magic Conversion (ai-backend-spec section 4.1, DEV-1963). Capability
// "transform_selected_text": the TIP sends it only to a Host that advertises
// it, since an older Host answers an unknown type with type Unknown. Missing
// privacy fields fail closed (secure, no AI, no external AI), and the Host
// ANDs them with its own policy and settings before the AI backend runs.
inline constexpr std::string_view kTransformErrorInvalidRequest = "invalid_request";
inline constexpr std::string_view kTransformErrorNotAuthenticated = "not_authenticated";
// The Host is in SafeMode (host-availability-spec section 8.5.3): no AI runs,
// whatever the request or the settings say. Kept apart from BlockedBySecure so
// the TIP can tell the user which stop it is.
inline constexpr std::string_view kTransformErrorSafeMode = "safe_mode";

struct TransformSelectedTextRequest {
  std::string mode;         // "rewrite" | "translate" | "summarize" | "free"; required.
  std::string prompt;       // The user's instruction, after the app's promptPrefix and a line
                            // break when the TIP has one; at most kMaxTransformPromptBytes.
  std::string selection;    // UTF-8, non-empty, at most kMaxTransformSelectionBytes.
  std::string context;      // Surrounding text; at most kMaxTransformContextBytes.
  uint32_t max_results{1};  // Clamped to [1, kMaxTransformResults].
  // Only false goes on the wire; a request without it is secure.
  bool secure{true};
  bool ai_allowed{false};
  bool external_ai_allowed{false};  // Decoded only together with ai_allowed.
  std::string ai_backend;           // Empty keeps the Host's aiBackend setting.
};

// A request that reached the AI backend and was then found canceled gets no
// response; one refused before it (invalid, unauthenticated, SafeMode, secure,
// at the pending limit) is answered even if canceled. result is non-empty only on success;
// error_class is the AiErrorClass name of a backend failure, error a refusal
// (kTransformErrorInvalidRequest, kTransformErrorNotAuthenticated,
// kTransformErrorSafeMode). A response that carries none of the three, or a
// field of the wrong type, does not parse.
struct TransformSelectedTextResponse {
  std::string result;
  std::optional<std::string> error_class;
  std::optional<std::string> error;
};

std::string BuildTransformSelectedTextRequest(const TransformSelectedTextRequest& p);
std::string BuildTransformSelectedTextResponse(const TransformSelectedTextResponse& p);
std::optional<TransformSelectedTextRequest> ParseTransformSelectedTextRequest(
    const std::string& json);
std::optional<TransformSelectedTextResponse> ParseTransformSelectedTextResponse(
    const std::string& json);

}  // namespace azookey::ipc
