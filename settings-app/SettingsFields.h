#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace azookey::settings {

// A settings.json value edited through the generic panes (sideload-packaging-spec section 3.6).
using SettingValue = std::variant<bool, int64_t, double, std::string, std::vector<std::string>>;

// Keyed by the dotted path into settings.json, for example "privacy.custom.learning".
using SettingValues = std::map<std::string, SettingValue, std::less<>>;

enum class SettingKind { Bool, Integer, Number, Enum, String, StringList };

// The "設定" panes of sideload-packaging-spec section 3.2, and the footer "バージョン".
enum class SettingsPane {
  Input,
  Candidates,
  Dictionary,
  AiConversion,
  AiService,
  Privacy,
  Advanced,
  Version
};

// The field is editable only while another field holds this value (the feature spec says it
// has no effect otherwise). `equals` is "true"/"false" for a bool or an enum value.
struct SettingCondition {
  std::string_view path;
  std::string_view equals;
};

struct SettingField {
  std::string_view path;
  SettingKind kind;
  SettingsPane pane;
  // Resource name suffix of the sub-heading the field is listed under.
  std::string_view section;
  SettingValue default_value;
  std::optional<double> minimum;
  std::optional<double> maximum;
  std::vector<std::string_view> options;
  std::optional<SettingCondition> active_when;
  // Whether a note (SettingDescriptionResource) is shown under the control.
  bool described{false};
};

// A schema key the settings app does not edit, and why (sideload-packaging-spec section 3.6).
struct UneditedSetting {
  std::string_view path;
  std::string_view reason;
};

// Fields shown by the generic panes, in display order. Defaults, ranges and enum values match
// settings/mvp-settings.schema.json (checked by azookey_settings_persistence_tests).
const std::vector<SettingField>& GenericSettingFields();

// Schema keys edited by dedicated controls (EditableSettings' typed members).
const std::vector<std::string_view>& DedicatedSettingPaths();
inline constexpr std::string_view kExposureTraceEnabledPath = "reranker.exposureTraceEnabled";
inline constexpr std::string_view kTypoModePath = "typoCorrection.mode";
inline constexpr std::string_view kTypoHypothesisLimitPath = "typoCorrection.maxReadingHypotheses";
inline constexpr std::string_view kTypoRankingConfidencePath =
    "typoCorrection.minConfidenceForRanking";
inline constexpr std::string_view kTypoTopConfidencePath =
    "typoCorrection.minConfidenceForTopCandidate";

// Schema keys kept on save without an editing control.
const std::vector<UneditedSetting>& UneditedSettings();

const SettingField* FindSettingField(std::string_view path);

// The stored value if it is valid for the field, otherwise the schema default.
SettingValue SettingValueOrDefault(const SettingField& field, const SettingValues& values);

// Empty when the value has the field's type and lies within its range and options.
std::optional<std::string> ValidateSettingValue(const SettingField& field,
                                                const SettingValue& value);

// False while the field's `active_when` condition does not hold.
bool IsSettingFieldActive(const SettingField& field, const SettingValues& values);
bool IsSettingConditionMet(const SettingCondition& condition, const SettingValues& values);

// The condition of the "OpenAI" section, which the API key box shares (aiBackend is openai).
const SettingCondition& OpenAiCondition();

// The field whose closed Expander holds these details, or empty for an unfolded field.
// Folding only changes the layout; `active_when` still decides whether a field is enabled.
std::string_view DetailsParent(const SettingField& field);

// The entries of `edited` that differ from what was loaded (or the default when nothing valid
// was loaded), so a save leaves untouched keys exactly as they are on disk.
SettingValues ChangedSettingValues(const SettingValues& edited, const SettingValues& loaded);

// The number typed into a number box that has not been committed yet (WinUI updates the value
// only on Enter or when focus leaves). Takes what the box accepts on commit: digits (full-width
// ones too), a point and a leading minus, with blanks around; anything else is nullopt.
std::optional<double> ParseTypedNumber(std::wstring_view text);

// One entry per line; surrounding blanks are trimmed and empty lines dropped.
std::vector<std::string> ParseSettingList(std::string_view text);
std::string FormatSettingList(const std::vector<std::string>& items);

// Resource names in Strings/ja-JP/Resources.resw for generated controls.
std::string SettingLabelResource(std::string_view path);
std::string SettingDescriptionResource(std::string_view path);
std::string SettingOptionResource(std::string_view path, std::string_view option);
std::string SettingSectionResource(std::string_view section);
// The details Expander's header and accessible name ("{0}" is the parent field).
inline constexpr std::string_view kSettingDetailsHeaderResource = "SettingDetails_Header";
inline constexpr std::string_view kSettingDetailsNameResource = "SettingDetails_Name";

}  // namespace azookey::settings
