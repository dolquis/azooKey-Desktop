#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "SettingsFields.h"
#include "azookey/ipc/Json.h"

namespace {

namespace j = azookey::ipc::json;
using azookey::settings::SettingKind;

std::string ReadFile(const char8_t* path) {
  std::ifstream input(std::filesystem::path(std::u8string(path)), std::ios::binary);
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

const j::Value& Schema() {
  static const j::Value schema = *j::Parse(ReadFile(u8"" AZOOKEY_SETTINGS_SCHEMA_PATH));
  return schema;
}

const j::Value* SchemaNode(std::string_view path) {
  const j::Value* node = &Schema();
  while (!path.empty()) {
    const auto dot = path.find('.');
    const auto* properties = node->Find("properties");
    if (!properties) return nullptr;
    node = properties->Find(path.substr(0, dot));
    if (!node) return nullptr;
    path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
  }
  return node;
}

// Leaves are scalars, arrays and map-shaped objects; fixed objects are walked into.
void CollectLeaves(const j::Value& node, const std::string& path, std::set<std::string>* leaves) {
  if (const auto* properties = node.Find("properties"); properties && properties->IsObject()) {
    for (const auto& [key, child] : properties->AsObject()) {
      CollectLeaves(child, path.empty() ? key : path + "." + key, leaves);
    }
    return;
  }
  leaves->insert(path);
}

std::set<std::string> ResourceNames() {
  const auto resw = ReadFile(u8"" AZOOKEY_SETTINGS_RESW_PATH);
  std::set<std::string> names;
  const std::string marker = "<data name=\"";
  for (auto at = resw.find(marker); at != std::string::npos; at = resw.find(marker, at)) {
    at += marker.size();
    names.insert(resw.substr(at, resw.find('"', at) - at));
  }
  return names;
}

}  // namespace

TEST(SettingsFieldsTest, GenericFieldsMatchTheSchema) {
  for (const auto& field : azookey::settings::GenericSettingFields()) {
    SCOPED_TRACE(std::string(field.path));
    const auto* node = SchemaNode(field.path);
    ASSERT_NE(node, nullptr);
    const auto type = node->GetString("type").value_or("");
    const auto* fallback = node->Find("default");
    ASSERT_NE(fallback, nullptr);
    switch (field.kind) {
      case SettingKind::Bool:
        EXPECT_EQ(type, "boolean");
        EXPECT_EQ(std::get<bool>(field.default_value), fallback->AsBool());
        break;
      case SettingKind::Integer:
        EXPECT_EQ(type, "integer");
        EXPECT_EQ(static_cast<double>(std::get<int64_t>(field.default_value)),
                  fallback->AsNumber());
        break;
      case SettingKind::Number:
        EXPECT_EQ(type, "number");
        EXPECT_EQ(std::get<double>(field.default_value), fallback->AsNumber());
        break;
      case SettingKind::Enum: {
        EXPECT_EQ(type, "string");
        EXPECT_EQ(std::get<std::string>(field.default_value), fallback->AsString());
        const auto* options = node->GetArray("enum");
        ASSERT_NE(options, nullptr);
        std::vector<std::string> expected;
        for (const auto& option : *options) expected.push_back(option.AsString());
        EXPECT_EQ(std::vector<std::string>(field.options.begin(), field.options.end()), expected);
        break;
      }
      case SettingKind::String:
        EXPECT_EQ(type, "string");
        EXPECT_EQ(node->Find("enum"), nullptr);
        EXPECT_EQ(std::get<std::string>(field.default_value), fallback->AsString());
        break;
      case SettingKind::StringList:
        EXPECT_EQ(type, "array");
        EXPECT_EQ(node->Find("items")->GetString("type"), "string");
        EXPECT_TRUE(fallback->AsArray().empty());
        break;
    }
    if (field.kind == SettingKind::Integer || field.kind == SettingKind::Number) {
      EXPECT_EQ(field.minimum, node->GetNumber("minimum"));
      // The schema leaves some upper bounds open; the UI then stops at the int32 range.
      EXPECT_EQ(field.maximum, node->GetNumber("maximum").value_or(2147483647.0));
    }
  }
}

TEST(SettingsFieldsTest, EverySchemaKeyIsEditedOrListedAsUnedited) {
  std::set<std::string> leaves;
  CollectLeaves(Schema(), "", &leaves);
  std::multiset<std::string> covered;
  for (const auto& field : azookey::settings::GenericSettingFields()) {
    covered.insert(std::string(field.path));
  }
  for (const auto path : azookey::settings::DedicatedSettingPaths()) {
    covered.insert(std::string(path));
  }
  for (const auto& setting : azookey::settings::UneditedSettings()) {
    EXPECT_FALSE(setting.reason.empty());
    covered.insert(std::string(setting.path));
  }
  for (const auto& leaf : leaves) {
    EXPECT_EQ(covered.count(leaf), 1u) << leaf;
  }
  for (const auto& path : covered) {
    EXPECT_TRUE(leaves.contains(path)) << path << " is not a schema key";
  }
}

TEST(SettingsFieldsTest, EveryGeneratedControlHasItsStrings) {
  const auto names = ResourceNames();
  ASSERT_FALSE(names.empty());
  for (const auto& field : azookey::settings::GenericSettingFields()) {
    EXPECT_TRUE(names.contains(azookey::settings::SettingLabelResource(field.path))) << field.path;
    EXPECT_TRUE(names.contains(azookey::settings::SettingSectionResource(field.section)))
        << field.section;
    if (field.described) {
      EXPECT_TRUE(names.contains(azookey::settings::SettingDescriptionResource(field.path)))
          << field.path;
    }
    for (const auto option : field.options) {
      EXPECT_TRUE(names.contains(azookey::settings::SettingOptionResource(field.path, option)))
          << field.path << " " << option;
    }
  }
}

TEST(SettingsFieldsTest, ConditionsReferToSwitchesAndTheirValues) {
  for (const auto& field : azookey::settings::GenericSettingFields()) {
    if (!field.active_when) continue;
    SCOPED_TRACE(std::string(field.path));
    const auto* condition = azookey::settings::FindSettingField(field.active_when->path);
    ASSERT_NE(condition, nullptr);
    if (condition->kind == SettingKind::Bool) {
      EXPECT_TRUE(field.active_when->equals == "true" || field.active_when->equals == "false");
    } else {
      ASSERT_EQ(condition->kind, SettingKind::Enum);
      EXPECT_NE(std::find(condition->options.begin(), condition->options.end(),
                          field.active_when->equals),
                condition->options.end());
    }
  }
}

// M70 and M75 (docs/input-style-spec.md §2): five input styles, and the custom table's
// path only while the custom style is chosen (settings-app-spec §3.2).
TEST(SettingsFieldsTest, InputStylesOfferFiveStylesAndThePathOnlyForCustom) {
  const auto* style = azookey::settings::FindSettingField("inputStyle");
  ASSERT_NE(style, nullptr);
  EXPECT_EQ(style->options,
            (std::vector<std::string_view>{"default", "azik", "kanaJis", "kanaUs", "custom"}));
  const auto* path = azookey::settings::FindSettingField("customRomajiTablePath");
  ASSERT_NE(path, nullptr);
  azookey::settings::SettingValues values;
  EXPECT_FALSE(azookey::settings::IsSettingFieldActive(*path, values));
  for (const char* other : {"default", "azik", "kanaJis", "kanaUs"}) {
    SCOPED_TRACE(other);
    values["inputStyle"] = std::string(other);
    EXPECT_FALSE(azookey::settings::IsSettingFieldActive(*path, values));
  }
  values["inputStyle"] = std::string("custom");
  EXPECT_TRUE(azookey::settings::IsSettingFieldActive(*path, values));
}

TEST(SettingsFieldsTest, PrivacyAxesAreActiveOnlyInCustomMode) {
  const auto* axis = azookey::settings::FindSettingField("privacy.custom.learning");
  ASSERT_NE(axis, nullptr);
  azookey::settings::SettingValues values;
  EXPECT_FALSE(azookey::settings::IsSettingFieldActive(*axis, values));
  values["privacy.mode"] = std::string("custom");
  EXPECT_TRUE(azookey::settings::IsSettingFieldActive(*axis, values));
  // An invalid stored mode counts as the default.
  values["privacy.mode"] = true;
  EXPECT_FALSE(azookey::settings::IsSettingFieldActive(*axis, values));
}

TEST(SettingsFieldsTest, DetailsFoldUnderTheirParentInTheSameSection) {
  // Folding is layout only; the conditions stay as they are.
  using azookey::settings::DetailsParent;
  const auto& fields = azookey::settings::GenericSettingFields();
  std::set<std::string_view> parents;
  for (size_t index = 0; index < fields.size(); ++index) {
    const auto& field = fields[index];
    const auto parent_path = DetailsParent(field);
    if (parent_path.empty()) continue;
    SCOPED_TRACE(std::string(field.path));
    parents.insert(parent_path);
    const auto parent = std::find_if(fields.begin(), fields.begin() + index,
                                     [&](const auto& other) { return other.path == parent_path; });
    ASSERT_NE(parent, fields.begin() + index) << "the parent comes first";
    EXPECT_EQ(parent->kind,
              parent_path == "typoCorrection.mode" ? SettingKind::Enum : SettingKind::Bool);
    EXPECT_EQ(parent->pane, field.pane);
    EXPECT_EQ(parent->section, field.section);
    EXPECT_TRUE(DetailsParent(*parent).empty()) << "the parent itself stays out";
  }
  EXPECT_EQ(parents, (std::set<std::string_view>{"dynamicPunctuation", "batchRomajiConversion",
                                                 "inlineEnglishCandidates", "bracketPairing",
                                                 "typoCorrection.mode"}));

  const auto under = [](std::string_view path) {
    return DetailsParent(*azookey::settings::FindSettingField(path));
  };
  // Before the switch in its section, and in other sections, a field stays out.
  EXPECT_TRUE(under("punctuationConversion").empty());
  EXPECT_TRUE(under("inputMode").empty());
  EXPECT_TRUE(under("maxCandidates").empty());
  EXPECT_TRUE(under("emojiMaxCandidates").empty());
  EXPECT_TRUE(under("autoUpdate.channel").empty());
  EXPECT_EQ(under("batchAutoPunctuation"), "batchRomajiConversion");
  // All of "英単語候補", including the options without a condition on the switch.
  EXPECT_EQ(under("inlineEnglishCaseVariants"), "inlineEnglishCandidates");
  EXPECT_EQ(under("inlineEnglishDictionaryPath"), "inlineEnglishCandidates");
  EXPECT_FALSE(azookey::settings::FindSettingField("inlineEnglishCaseVariants")->active_when);

  const auto names = ResourceNames();
  EXPECT_TRUE(names.contains(std::string(azookey::settings::kSettingDetailsHeaderResource)));
  EXPECT_TRUE(names.contains(std::string(azookey::settings::kSettingDetailsNameResource)));
}

TEST(SettingsFieldsTest, DictionaryPaneShowsFourTypoModesAndFoldsTheTwoConfidences) {
  using azookey::settings::DetailsParent;
  using azookey::settings::FindSettingField;
  using Pane = azookey::settings::SettingsPane;
  const auto* mode = FindSettingField("typoCorrection.mode");
  const auto* limit = FindSettingField("typoCorrection.maxReadingHypotheses");
  ASSERT_NE(mode, nullptr);
  ASSERT_NE(limit, nullptr);
  EXPECT_EQ(mode->pane, Pane::Dictionary);
  EXPECT_EQ(mode->options, (std::vector<std::string_view>{"off", "suggest", "rank", "aggressive"}));
  EXPECT_TRUE(mode->described);
  EXPECT_EQ(limit->pane, Pane::Dictionary);
  EXPECT_EQ(limit->kind, SettingKind::Integer);
  EXPECT_TRUE(DetailsParent(*limit).empty());
  EXPECT_EQ(FindSettingField("typoCorrectionMode"), nullptr);
  for (const char* path :
       {"typoCorrection.minConfidenceForRanking", "typoCorrection.minConfidenceForTopCandidate"}) {
    SCOPED_TRACE(path);
    const auto* confidence = FindSettingField(path);
    ASSERT_NE(confidence, nullptr);
    EXPECT_EQ(confidence->kind, SettingKind::Number);
    EXPECT_EQ(DetailsParent(*confidence), mode->path);
    EXPECT_FALSE(confidence->active_when);
  }
}

// DEV-2399, typo-correction-learning-spec section 12.14: the app-name switch
// sits right after learnPersonalPatterns, outside the mode's details, and is
// editable only while learnPersonalPatterns is on.
TEST(SettingsFieldsTest, RecordAppNameFollowsLearnPersonalPatterns) {
  const auto* field = azookey::settings::FindSettingField("typoCorrection.recordAppName");
  ASSERT_NE(field, nullptr);
  EXPECT_EQ(field->kind, SettingKind::Bool);
  EXPECT_TRUE(field->described);
  ASSERT_TRUE(field->active_when);
  EXPECT_EQ(field->active_when->path, "typoCorrection.learnPersonalPatterns");
  EXPECT_EQ(field->active_when->equals, "true");
  EXPECT_TRUE(azookey::settings::DetailsParent(*field).empty());
  const auto& fields = azookey::settings::GenericSettingFields();
  const auto learn = std::find_if(fields.begin(), fields.end(), [](const auto& entry) {
    return entry.path == "typoCorrection.learnPersonalPatterns";
  });
  ASSERT_NE(learn, fields.end());
  ASSERT_NE(std::next(learn), fields.end());
  EXPECT_EQ(std::next(learn)->path, field->path);
}

TEST(SettingsFieldsTest, TheApiKeyFollowsTheOpenAiSection) {
  // The key box sits after the generated "OpenAI" section, the last of "AI サービス", and shares
  // its condition (sideload-packaging-spec section 3.2).
  const auto& condition = azookey::settings::OpenAiCondition();
  const azookey::settings::SettingField* last = nullptr;
  for (const auto& field : azookey::settings::GenericSettingFields()) {
    if (field.pane == azookey::settings::SettingsPane::AiService) last = &field;
    // The consent switch stays editable; ExternalAiConsentLeadsTheOpenAiSection covers it.
    if (field.section == "OpenAi" && field.path != "privacy.externalAiConsent") {
      ASSERT_TRUE(field.active_when) << field.path;
      EXPECT_EQ(field.active_when->path, condition.path);
      EXPECT_EQ(field.active_when->equals, condition.equals);
    }
  }
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(last->section, "OpenAi");

  azookey::settings::SettingValues values;
  EXPECT_FALSE(azookey::settings::IsSettingConditionMet(condition, values));  // default "none"
  values["aiBackend"] = std::string("openai");
  EXPECT_TRUE(azookey::settings::IsSettingConditionMet(condition, values));
  values["aiBackend"] = std::string("local-zenzai");
  EXPECT_FALSE(azookey::settings::IsSettingConditionMet(condition, values));
}

TEST(SettingsFieldsTest, ExternalAiConsentLeadsTheOpenAiSection) {
  // ai-backend-spec section 14.2 (DEV-2161): off by default, first in the "OpenAI" section, and
  // editable whatever the global aiBackend, since an app profile can choose openai on its own.
  const azookey::settings::SettingField* first = nullptr;
  for (const auto& field : azookey::settings::GenericSettingFields()) {
    if (field.section == "OpenAi") {
      first = &field;
      break;
    }
  }
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->path, "privacy.externalAiConsent");
  EXPECT_EQ(first->pane, azookey::settings::SettingsPane::AiService);
  EXPECT_EQ(first->kind, azookey::settings::SettingKind::Bool);
  EXPECT_EQ(std::get<bool>(first->default_value), false);
  EXPECT_FALSE(first->active_when);
  EXPECT_TRUE(first->described);
}

TEST(SettingsFieldsTest, AutoUpdateIsOptInAndItsOptionsFollowTheSwitch) {
  // M32 (DEV-1934): the update check is off by default; channel and interval have no effect
  // until it is on.
  const auto names = ResourceNames();
  const auto* enabled = azookey::settings::FindSettingField("autoUpdate.enabled");
  ASSERT_NE(enabled, nullptr);
  EXPECT_FALSE(std::get<bool>(enabled->default_value));
  EXPECT_TRUE(enabled->described);
  EXPECT_TRUE(names.contains(azookey::settings::SettingDescriptionResource("autoUpdate.enabled")));
  azookey::settings::SettingValues values;
  EXPECT_TRUE(azookey::settings::IsSettingFieldActive(*enabled, values));
  for (const auto path : {"autoUpdate.channel", "autoUpdate.checkIntervalHours"}) {
    SCOPED_TRACE(path);
    const auto* field = azookey::settings::FindSettingField(path);
    ASSERT_NE(field, nullptr);
    values.erase("autoUpdate.enabled");
    EXPECT_FALSE(azookey::settings::IsSettingFieldActive(*field, values));
    values["autoUpdate.enabled"] = true;
    EXPECT_TRUE(azookey::settings::IsSettingFieldActive(*field, values));
    values["autoUpdate.enabled"] = false;
    EXPECT_FALSE(azookey::settings::IsSettingFieldActive(*field, values));
  }
}

TEST(SettingsFieldsTest, ValuesAreCheckedAgainstTypeRangeAndOptions) {
  using azookey::settings::FindSettingField;
  using azookey::settings::ValidateSettingValue;
  const auto& candidates = *FindSettingField("maxCandidates");
  EXPECT_FALSE(ValidateSettingValue(candidates, int64_t{32}));
  EXPECT_TRUE(ValidateSettingValue(candidates, int64_t{0}));
  EXPECT_TRUE(ValidateSettingValue(candidates, 9.0));
  const auto& confidence = *FindSettingField("segmentBoundaryConfidence");
  EXPECT_FALSE(ValidateSettingValue(confidence, 1.0));
  EXPECT_TRUE(ValidateSettingValue(confidence, 1.5));
  EXPECT_TRUE(ValidateSettingValue(confidence, std::numeric_limits<double>::quiet_NaN()));
  const auto* mode = FindSettingField("typoCorrection.mode");
  ASSERT_NE(mode, nullptr);
  EXPECT_FALSE(ValidateSettingValue(*mode, std::string("aggressive")));
  EXPECT_TRUE(ValidateSettingValue(*mode, std::string("auto_replace")));
  EXPECT_TRUE(ValidateSettingValue(*FindSettingField("privacy.secureApps"), std::string("a")));
}

TEST(SettingsFieldsTest, OnlyValuesChangedFromWhatWasLoadedAreSaved) {
  azookey::settings::SettingValues loaded{
      {"maxCandidates", int64_t{12}},
      {"privacy.secureApps", std::vector<std::string>{"", " KeePass.exe"}},
  };
  azookey::settings::SettingValues edited{
      {"maxCandidates", int64_t{12}},
      {"privacy.secureApps", std::vector<std::string>{"KeePass.exe"}},
      // Shown at the default because the stored value was invalid for the field.
      {"autoUpdate.checkIntervalHours", int64_t{24}},
      {"inputMode", std::string("alnum_half")},
      {"liveConversion", false},
  };
  const auto changed = azookey::settings::ChangedSettingValues(edited, loaded);
  EXPECT_EQ(changed.size(), 1u);
  EXPECT_EQ(std::get<std::string>(changed.at("inputMode")), "alnum_half");
  // The text box shows the list trimmed; leaving it as shown is not an edit.
  EXPECT_FALSE(changed.contains("privacy.secureApps"));
  EXPECT_FALSE(changed.contains("maxCandidates"));
  EXPECT_FALSE(changed.contains("autoUpdate.checkIntervalHours"));
}

TEST(SettingsFieldsTest, ListTextIsOneTrimmedEntryPerLine) {
  using azookey::settings::FormatSettingList;
  using azookey::settings::ParseSettingList;
  EXPECT_EQ(ParseSettingList(" Code.exe \r\n\r\n\tdevenv.exe\rnotepad.exe\n"),
            (std::vector<std::string>{"Code.exe", "devenv.exe", "notepad.exe"}));
  EXPECT_TRUE(ParseSettingList("").empty());
  EXPECT_TRUE(ParseSettingList(" \r \n").empty());
  EXPECT_EQ(FormatSettingList({"a.exe", "b.exe"}), "a.exe\rb.exe");
  EXPECT_EQ(ParseSettingList(FormatSettingList({"a.exe", "b.exe"})),
            (std::vector<std::string>{"a.exe", "b.exe"}));
}

TEST(SettingsFieldsTest, FieldsSitInThePanesOfTheSpecTable) {
  // sideload-packaging-spec section 3.6, "UI ペイン" column.
  using azookey::settings::FindSettingField;
  using Pane = azookey::settings::SettingsPane;
  const std::vector<std::pair<const char*, Pane>> expected = {
      {"convertKeysAction", Pane::Input},
      {"inputScopeSwitching", Pane::Input},
      {"liveConversion", Pane::Input},
      {"punctuationConversion", Pane::Input},
      {"batchRomajiConversion", Pane::Input},
      {"inputMode", Pane::Candidates},
      {"bracketPairing", Pane::Candidates},
      {"inlineEnglishCandidates", Pane::Candidates},
      {"mixedEnglishAutoConversion", Pane::Candidates},
      {"numberRewriter", Pane::Candidates},
      {"dateTimeRewriter", Pane::Candidates},
      {"calculatorRewriter", Pane::Candidates},
      {"emojiRewriter", Pane::Candidates},
      {"homophoneNotes", Pane::Candidates},
      {"maxCandidates", Pane::Candidates},
      {"typoCorrection.mode", Pane::Dictionary},
      {"typoCorrection.learnPersonalPatterns", Pane::Dictionary},
      {"typoCorrection.recordAppName", Pane::Dictionary},
      {"autoWordRegistration.miningEnabled", Pane::Dictionary},
      {"powerProfile", Pane::AiConversion},
      {"inferenceThreads", Pane::AiConversion},
      {"maxContextLength", Pane::AiConversion},
      {"aiBackend", Pane::AiService},
      {"openAiTimeoutMs", Pane::AiService},
      {"privacy.mode", Pane::Privacy},
      {"privacy.secureApps", Pane::Privacy},
      {"contextReselection", Pane::Advanced},
      {"autoUpdate.enabled", Pane::Version},
  };
  for (const auto& [path, pane] : expected) {
    SCOPED_TRACE(path);
    const auto* field = FindSettingField(path);
    ASSERT_NE(field, nullptr);
    EXPECT_EQ(field->pane, pane);
  }
  // inputMode is listed under "カッコ補完" (bracket-pairing-spec section 4.4).
  EXPECT_EQ(FindSettingField("inputMode")->section, "Brackets");
}

TEST(SettingsFieldsTest, TypedNumberIsReadBeforeTheBoxCommitsIt) {
  using azookey::settings::ParseTypedNumber;
  EXPECT_EQ(ParseTypedNumber(L"12"), 12.0);
  EXPECT_EQ(ParseTypedNumber(L" 0.6 "), 0.6);
  EXPECT_EQ(ParseTypedNumber(L"-3"), -3.0);
  // What the number box itself leaves uncommitted is not counted as a number either.
  EXPECT_FALSE(ParseTypedNumber(L"+4").has_value());
  EXPECT_FALSE(ParseTypedNumber(L"1e2").has_value());
  // Full-width digits typed through an IME (U+FF11, U+FF12).
  EXPECT_EQ(ParseTypedNumber(std::wstring{L'\xFF11', L'\xFF12'}), 12.0);
  EXPECT_FALSE(ParseTypedNumber(L"").has_value());
  EXPECT_FALSE(ParseTypedNumber(L"   ").has_value());
  EXPECT_FALSE(ParseTypedNumber(L"1 2").has_value());
  EXPECT_FALSE(ParseTypedNumber(L"12a").has_value());
  EXPECT_FALSE(ParseTypedNumber(L"1e999").has_value());
}
