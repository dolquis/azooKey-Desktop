// C++/WinRT requires the precompiled header first.
// clang-format off
#include "pch.h"
#include "LearningPane.h"
// clang-format on

#include <shobjidl_core.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.Windows.Storage.Pickers.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <limits>
#include <numeric>
#include <string>
#include <utility>

#include "LearningPaneModel.h"
#include "ModelPaneModel.h"
#include "SettingsDocument.h"
#include "SettingsIpcClient.h"
#include "UiDispatch.h"

namespace azookey::settings {
namespace {

namespace xaml = winrt::Microsoft::UI::Xaml;
namespace controls = winrt::Microsoft::UI::Xaml::Controls;
using winrt::Microsoft::Windows::ApplicationModel::Resources::ResourceLoader;

// The wire offset is uint32_t. Stop at its last page-aligned offset.
constexpr uint64_t kLastLearningPageOffset =
    (std::numeric_limits<uint32_t>::max)() / kLearningPageSize * kLearningPageSize;

winrt::hstring Str(const ResourceLoader& resources, const std::string& name) {
  return resources.GetString(winrt::to_hstring(name));
}

controls::TextBlock Block(const winrt::hstring& text, bool secondary = false) {
  controls::TextBlock block;
  block.Text(text);
  block.TextWrapping(xaml::TextWrapping::Wrap);
  block.IsTextSelectionEnabled(true);
  if (secondary) {
    block.FontSize(12);
    block.Opacity(0.8);
  }
  return block;
}

void SetId(xaml::DependencyObject const& object, const std::wstring& id) {
  xaml::Automation::AutomationProperties::SetAutomationId(object, id);
}

constexpr double kTableColumnSpacing = 12;
// Reading, surface, last used, tags or part of speech, and the row action.
constexpr double kTableColumnMinWidths[] = {96, 120, 96, 80, 72};
constexpr double kTableMinWidth =
    std::accumulate(std::begin(kTableColumnMinWidths), std::end(kTableColumnMinWidths), 0.0) +
    (std::size(kTableColumnMinWidths) - 1) * kTableColumnSpacing;

// One table row: the cells in the shared column widths, then an optional trailing control.
controls::Grid TableRow(const std::vector<winrt::hstring>& cells, bool header,
                        xaml::UIElement const& action) {
  controls::Grid grid;
  grid.ColumnSpacing(kTableColumnSpacing);
  // Reading, surface, last used, tags (or the part of speech on the user dictionary tab). The
  // weight is an internal number and is not shown.
  static constexpr double kStar[] = {1.2, 1.5, 0.0, 1.0};
  constexpr size_t kColumns = std::size(kStar);
  for (size_t i = 0; i < kColumns; ++i) {
    controls::ColumnDefinition column;
    column.MinWidth(kTableColumnMinWidths[i]);
    column.Width(kStar[i] == 0 ? xaml::GridLengthHelper::FromPixels(kTableColumnMinWidths[i])
                               : xaml::GridLengthHelper::FromValueAndType(
                                     kStar[i], xaml::GridUnitType::Star));
    grid.ColumnDefinitions().Append(column);
  }
  controls::ColumnDefinition action_column;
  action_column.Width(xaml::GridLengthHelper::FromPixels(kTableColumnMinWidths[kColumns]));
  grid.ColumnDefinitions().Append(action_column);
  for (size_t i = 0; i < cells.size() && i < kColumns; ++i) {
    auto cell = Block(cells[i], !header);
    if (header) cell.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    controls::Grid::SetColumn(cell, static_cast<int32_t>(i));
    grid.Children().Append(cell);
  }
  if (action) {
    controls::Grid::SetColumn(action.as<xaml::FrameworkElement>(), static_cast<int32_t>(kColumns));
    grid.Children().Append(action);
  }
  return grid;
}

}  // namespace

void LearningPane::Build(controls::StackPanel panel,
                         winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher, Host host) {
  dispatcher_ = std::move(dispatcher);
  host_ = std::move(host);
  ResourceLoader resources;

  controls::TextBlock title;
  title.Text(resources.GetString(L"Learning_Title"));
  title.FontSize(20);
  title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
  panel.Children().Append(title);
  panel.Children().Append(Block(resources.GetString(L"Learning_Description"), true));

  status_bar_ = controls::InfoBar();
  status_bar_.IsOpen(false);
  status_bar_.IsClosable(true);
  SetId(status_bar_, L"LearningStatusInfoBar");
  panel.Children().Append(status_bar_);

  tabs_ = controls::SelectorBar();
  SetId(tabs_, L"LearningTabs");
  for (size_t index = 0; index < kLearningTabCount; ++index) {
    controls::SelectorBarItem item;
    switch (LearningTabKindAt(index)) {
      case LearningTabKind::Store:
        item.Text(Str(resources, std::string(kLearningStoreTabs[index].resource)));
        SetId(item, L"LearningTab_" +
                        std::wstring(winrt::to_hstring(std::string(kLearningStoreTabs[index].id))));
        break;
      case LearningTabKind::Persona:
        item.Text(resources.GetString(L"Persona_Title"));
        SetId(item, L"LearningTab_persona");
        break;
      case LearningTabKind::Backup:
        item.Text(resources.GetString(L"LearningStore_backup"));
        SetId(item, L"LearningTab_backup");
        break;
    }
    tabs_.Items().Append(item);
    tab_items_.push_back(item);
  }
  tabs_.SelectedItem(tab_items_.front());
  tabs_.SelectionChanged([weak = weak_from_this()](auto const&, auto const&) {
    const auto self = weak.lock();
    if (!self) return;
    const auto selected = self->tabs_.SelectedItem();
    for (size_t index = 0; index < self->tab_items_.size(); ++index) {
      if (self->tab_items_[index] == selected) self->SelectTab(static_cast<int>(index));
    }
  });
  panel.Children().Append(tabs_);

  // Entries of one store.
  entries_section_ = controls::StackPanel();
  entries_section_.Spacing(8);

  exposure_trace_setting_ = controls::StackPanel();
  exposure_trace_toggle_ = controls::ToggleSwitch();
  exposure_trace_toggle_.Header(
      winrt::box_value(resources.GetString(L"Learning_ExposureTraceOptIn")));
  exposure_trace_toggle_.IsEnabled(false);
  SetId(exposure_trace_toggle_, L"LearningExposureTraceToggle");
  exposure_trace_toggle_.Toggled([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock())
      self->SaveExposureTraceOptIn(self->exposure_trace_toggle_.IsOn());
  });
  exposure_trace_setting_.Children().Append(exposure_trace_toggle_);
  exposure_trace_setting_.Children().Append(
      Block(resources.GetString(L"Learning_ExposureTraceOptInDescription"), true));
  entries_section_.Children().Append(exposure_trace_setting_);

  // Adding a word, on the user dictionary tab only. The settings app never opens the dictionary
  // file; the Host adds the word (AddUserWord) and the listing is read again.
  add_section_ = controls::StackPanel();
  add_section_.Spacing(8);
  add_section_.Visibility(xaml::Visibility::Collapsed);
  SetId(add_section_, L"LearningUserDictAddSection");
  controls::StackPanel add_row;
  add_row.Orientation(controls::Orientation::Horizontal);
  add_row.Spacing(8);
  add_reading_box_ = controls::TextBox();
  add_reading_box_.Width(180);
  add_reading_box_.Header(winrt::box_value(resources.GetString(L"Learning_UserDictAddReading")));
  add_reading_box_.PlaceholderText(resources.GetString(L"Learning_UserDictAddReadingPlaceholder"));
  SetId(add_reading_box_, L"LearningUserDictAddReadingBox");
  add_row.Children().Append(add_reading_box_);
  add_word_box_ = controls::TextBox();
  add_word_box_.Width(220);
  add_word_box_.Header(winrt::box_value(resources.GetString(L"Learning_UserDictAddWord")));
  add_word_box_.PlaceholderText(resources.GetString(L"Learning_UserDictAddWordPlaceholder"));
  SetId(add_word_box_, L"LearningUserDictAddWordBox");
  add_word_box_.KeyDown(
      [weak = weak_from_this()](auto const&, xaml::Input::KeyRoutedEventArgs const& args) {
        if (args.Key() != winrt::Windows::System::VirtualKey::Enter) return;
        if (const auto self = weak.lock()) self->AddUserWord();
      });
  add_row.Children().Append(add_word_box_);
  add_pos_combo_ = controls::ComboBox();
  add_pos_combo_.Header(winrt::box_value(resources.GetString(L"Learning_UserDictAddPos")));
  for (const auto& option : kUserDictPosOptions) {
    add_pos_combo_.Items().Append(winrt::box_value(Str(resources, std::string(option.resource))));
  }
  add_pos_combo_.SelectedIndex(0);
  add_pos_combo_.Visibility(xaml::Visibility::Collapsed);
  SetId(add_pos_combo_, L"LearningUserDictAddPosCombo");
  add_row.Children().Append(add_pos_combo_);
  add_button_ = controls::Button();
  add_button_.Content(winrt::box_value(resources.GetString(L"Learning_UserDictAddButton")));
  add_button_.VerticalAlignment(xaml::VerticalAlignment::Bottom);
  SetId(add_button_, L"LearningUserDictAddButton");
  add_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock()) self->AddUserWord();
  });
  add_row.Children().Append(add_button_);
  add_section_.Children().Append(add_row);
  add_section_.Children().Append(Block(resources.GetString(L"Learning_UserDictAddNote"), true));
  // The Host reads the chosen file (ImportUserDictionaryText); the settings app only passes it on.
  user_dict_import_button_ = controls::Button();
  user_dict_import_button_.Content(
      winrt::box_value(resources.GetString(L"Learning_UserDictImportButton")));
  user_dict_import_button_.Visibility(xaml::Visibility::Collapsed);
  SetId(user_dict_import_button_, L"LearningUserDictImportButton");
  user_dict_import_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock()) self->ImportUserDictText();
  });
  add_section_.Children().Append(user_dict_import_button_);
  entries_section_.Children().Append(add_section_);

  controls::StackPanel search_row;
  constexpr double kSearchSpacing = 8;
  constexpr double kSearchBoxWidth = 280;
  constexpr double kSearchRowMinWidth = kSearchBoxWidth + kSearchSpacing + 96;
  search_row.Spacing(kSearchSpacing);
  search_box_ = controls::TextBox();
  search_box_.MaxWidth(kSearchBoxWidth);
  search_box_.HorizontalAlignment(xaml::HorizontalAlignment::Left);
  search_box_.PlaceholderText(resources.GetString(L"Learning_SearchPlaceholder"));
  SetId(search_box_, L"LearningSearchBox");
  search_box_.KeyDown(
      [weak = weak_from_this()](auto const&, xaml::Input::KeyRoutedEventArgs const& args) {
        if (args.Key() != winrt::Windows::System::VirtualKey::Enter) return;
        if (const auto self = weak.lock()) {
          self->query_ = winrt::to_string(self->search_box_.Text());
          self->offset_ = 0;
          self->LoadPage();
        }
      });
  search_row.Children().Append(search_box_);
  search_button_ = controls::Button();
  search_button_.Content(winrt::box_value(resources.GetString(L"Learning_SearchButton")));
  SetId(search_button_, L"LearningSearchButton");
  search_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock()) {
      self->query_ = winrt::to_string(self->search_box_.Text());
      self->offset_ = 0;
      self->LoadPage();
    }
  });
  search_row.Children().Append(search_button_);
  search_row.SizeChanged([box = search_box_](winrt::Windows::Foundation::IInspectable const& sender,
                                             xaml::SizeChangedEventArgs const& args) {
    const bool fits_inline = args.NewSize().Width >= kSearchRowMinWidth;
    sender.as<controls::StackPanel>().Orientation(fits_inline ? controls::Orientation::Horizontal
                                                              : controls::Orientation::Vertical);
    box.Width(fits_inline ? kSearchBoxWidth : std::numeric_limits<double>::quiet_NaN());
  });
  entries_section_.Children().Append(search_row);

  exposure_trace_text_ = Block(L"", true);
  exposure_trace_text_.Visibility(xaml::Visibility::Collapsed);
  SetId(exposure_trace_text_, L"LearningExposureTraceSummary");
  entries_section_.Children().Append(exposure_trace_text_);

  entries_panel_ = controls::StackPanel();
  entries_panel_.Width(kTableMinWidth);
  entries_panel_.Spacing(6);
  entries_panel_.Visibility(xaml::Visibility::Collapsed);
  SetId(entries_panel_, L"LearningEntries");
  controls::ScrollViewer table_scroll;
  table_scroll.HorizontalScrollMode(controls::ScrollMode::Enabled);
  table_scroll.HorizontalScrollBarVisibility(controls::ScrollBarVisibility::Auto);
  table_scroll.VerticalScrollMode(controls::ScrollMode::Disabled);
  table_scroll.VerticalScrollBarVisibility(controls::ScrollBarVisibility::Disabled);
  table_scroll.Content(entries_panel_);
  table_scroll.SizeChanged([table = entries_panel_](auto const&, auto const& args) {
    // Horizontal scrolling measures the content without a width constraint. Give all rows the
    // same finite width so that their star columns align and their text wraps.
    table.Width((std::max)(kTableMinWidth, static_cast<double>(args.NewSize().Width)));
  });
  entries_section_.Children().Append(table_scroll);

  controls::StackPanel pager;
  pager.Orientation(controls::Orientation::Horizontal);
  pager.Spacing(8);
  previous_button_ = controls::Button();
  previous_button_.Content(winrt::box_value(resources.GetString(L"Learning_PreviousPage")));
  SetId(previous_button_, L"LearningPreviousPageButton");
  previous_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    const auto self = weak.lock();
    if (!self || self->offset_ == 0) return;
    self->offset_ = self->offset_ > kLearningPageSize ? self->offset_ - kLearningPageSize : 0;
    self->LoadPage();
  });
  pager.Children().Append(previous_button_);
  next_button_ = controls::Button();
  next_button_.Content(winrt::box_value(resources.GetString(L"Learning_NextPage")));
  SetId(next_button_, L"LearningNextPageButton");
  next_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    const auto self = weak.lock();
    if (!self || self->offset_ >= kLastLearningPageOffset) return;
    self->offset_ += kLearningPageSize;
    self->LoadPage();
  });
  pager.Children().Append(next_button_);
  page_text_ = Block(L"", true);
  page_text_.VerticalAlignment(xaml::VerticalAlignment::Center);
  SetId(page_text_, L"LearningPageText");
  pager.Children().Append(page_text_);
  entries_section_.Children().Append(pager);

  // Deleting a whole store sits apart at the end of the tab, away from the search. It still asks
  // for confirmation first.
  reset_button_ = controls::Button();
  reset_button_.Content(winrt::box_value(resources.GetString(L"Learning_ResetButton")));
  reset_button_.Margin(xaml::ThicknessHelper::FromLengths(0, 24, 0, 0));
  SetId(reset_button_, L"LearningResetButton");
  reset_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock()) self->Reset();
  });
  entries_section_.Children().Append(reset_button_);
  panel.Children().Append(entries_section_);

  // "入力の傾向": PersonaPane builds into this.
  persona_section_ = controls::StackPanel();
  persona_section_.Spacing(16);
  persona_section_.Visibility(xaml::Visibility::Collapsed);
  SetId(persona_section_, L"LearningPersonaSection");
  panel.Children().Append(persona_section_);

  // Backup: export and import.
  backup_section_ = controls::StackPanel();
  backup_section_.Spacing(12);
  backup_section_.Visibility(xaml::Visibility::Collapsed);
  backup_section_.Children().Append(Block(resources.GetString(L"Learning_BackupStores"), true));
  for (const auto& tab : kLearningStoreTabs) {
    controls::CheckBox check;
    check.Content(winrt::box_value(Str(resources, std::string(tab.resource))));
    check.IsChecked(true);
    check.Tag(winrt::box_value(winrt::to_hstring(std::string(tab.id))));
    SetId(check, L"LearningBackupStore_" + std::wstring(winrt::to_hstring(std::string(tab.id))));
    store_checks_.push_back(check);
    backup_section_.Children().Append(check);
  }

  encrypt_toggle_ = controls::ToggleSwitch();
  encrypt_toggle_.Header(winrt::box_value(resources.GetString(L"Learning_EncryptToggle")));
  encrypt_toggle_.IsOn(true);
  SetId(encrypt_toggle_, L"LearningEncryptToggle");
  encrypt_toggle_.Toggled([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock()) self->plaintext_bar_.IsOpen(!self->encrypt_toggle_.IsOn());
  });
  backup_section_.Children().Append(encrypt_toggle_);
  plaintext_bar_ = controls::InfoBar();
  plaintext_bar_.Severity(controls::InfoBarSeverity::Warning);
  plaintext_bar_.IsClosable(false);
  plaintext_bar_.IsOpen(false);
  plaintext_bar_.Title(resources.GetString(L"Learning_PlaintextTitle"));
  plaintext_bar_.Message(resources.GetString(L"Learning_PlaintextMessage"));
  SetId(plaintext_bar_, L"LearningPlaintextInfoBar");
  backup_section_.Children().Append(plaintext_bar_);

  export_button_ = controls::Button();
  export_button_.Content(winrt::box_value(resources.GetString(L"Learning_ExportButton")));
  SetId(export_button_, L"LearningExportButton");
  export_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock()) self->Export();
  });
  backup_section_.Children().Append(export_button_);

  conflict_combo_ = controls::ComboBox();
  conflict_combo_.Header(winrt::box_value(resources.GetString(L"Learning_ConflictHeader")));
  for (const auto option : kConflictResolutions) {
    conflict_combo_.Items().Append(
        winrt::box_value(Str(resources, "LearningConflict_" + std::string(option))));
  }
  conflict_combo_.SelectedIndex(0);
  SetId(conflict_combo_, L"LearningConflictCombo");
  backup_section_.Children().Append(conflict_combo_);
  import_button_ = controls::Button();
  import_button_.Content(winrt::box_value(resources.GetString(L"Learning_ImportButton")));
  SetId(import_button_, L"LearningImportButton");
  import_button_.Click([weak = weak_from_this()](auto const&, auto const&) {
    if (const auto self = weak.lock()) self->Import();
  });
  backup_section_.Children().Append(import_button_);

  backup_result_ = Block(L"", true);
  SetId(backup_result_, L"LearningBackupResult");
  backup_section_.Children().Append(backup_result_);
  panel.Children().Append(backup_section_);

  UpdatePager();
}

void LearningPane::OnShown() {
  const auto kind = LearningTabKindAt(static_cast<size_t>(tab_index_));
  if (kind == LearningTabKind::Persona && host_.persona_shown) host_.persona_shown();
  if (!loaded_once_ && !busy_ && kind == LearningTabKind::Store) LoadPage();
  if (IsUserDictTab()) ProbeUserDictFeatures();
}

void LearningPane::SetExposureTraceSetting(std::optional<std::filesystem::path> path,
                                           bool enabled) {
  exposure_trace_settings_path_ = std::move(path);
  exposure_trace_enabled_ = enabled;
  exposure_trace_toggle_.IsOn(enabled);
  exposure_trace_toggle_.IsEnabled(exposure_trace_settings_path_.has_value());
}

winrt::fire_and_forget LearningPane::SaveExposureTraceOptIn(bool enabled) {
  if (!exposure_trace_settings_path_ || exposure_trace_saving_ ||
      enabled == exposure_trace_enabled_) {
    co_return;
  }
  const auto self = shared_from_this();
  const auto dispatcher = dispatcher_;
  const auto path = *exposure_trace_settings_path_;
  exposure_trace_saving_ = true;
  exposure_trace_toggle_.IsEnabled(false);
  status_bar_.IsOpen(false);
  try {
    co_await winrt::resume_background();
    const auto saved = SaveExposureTraceSetting(path, enabled);
    SettingsIpcResult notified;
    if (saved.ok) {
      try {
        notified = NotifyHostOfSettingsChange(DefaultSettingsIpcOptions());
      } catch (...) {
        // The file still has the chosen setting if the Host is unavailable.
      }
    }
    co_await ResumeForeground(dispatcher);
    if (saved.ok) exposure_trace_enabled_ = enabled;
    exposure_trace_toggle_.IsOn(exposure_trace_enabled_);
    exposure_trace_saving_ = false;
    exposure_trace_toggle_.IsEnabled(true);
    ResourceLoader resources;
    if (!saved.ok) {
      ShowStatus(controls::InfoBarSeverity::Error, resources.GetString(L"SaveFailedTitle"),
                 resources.GetString(saved.quarantined_path ? L"SaveFailedAfterQuarantineMessage"
                                                            : L"SaveFailedMessage"));
    } else if (!notified.ok) {
      ShowStatus(controls::InfoBarSeverity::Warning, resources.GetString(L"SavedHostWarningTitle"),
                 resources.GetString(L"HostUpdateFailedMessage"));
    }
  } catch (...) {
    dispatcher.TryEnqueue([self] {
      self->exposure_trace_toggle_.IsOn(self->exposure_trace_enabled_);
      self->exposure_trace_saving_ = false;
      self->exposure_trace_toggle_.IsEnabled(true);
      ResourceLoader resources;
      self->ShowStatus(controls::InfoBarSeverity::Error, resources.GetString(L"SaveFailedTitle"),
                       resources.GetString(L"Learning_UnexpectedError"));
    });
  }
}

bool LearningPane::IsUserDictTab() const {
  return tab_index_ >= 0 && tab_index_ < static_cast<int>(kLearningStoreTabs.size()) &&
         kLearningStoreTabs[static_cast<size_t>(tab_index_)].id == "user_dict";
}

winrt::fire_and_forget LearningPane::ProbeUserDictFeatures() {
  const auto self = shared_from_this();
  // Asked each time the tab is shown, so a Host that was replaced or started since is followed.
  if (user_dict_probe_in_flight_) co_return;
  user_dict_probe_in_flight_ = true;
  const auto dispatcher = dispatcher_;
  try {
    co_await winrt::resume_background();
    const auto result = RequestHostCapabilities(DefaultSettingsIpcOptions());
    co_await ResumeForeground(dispatcher);
    user_dict_probe_in_flight_ = false;
    // A Host that is not running, or did not answer, is asked again on the next showing; the
    // listing beside this reports the failure itself.
    if (result.status != HostCallStatus::Ok) co_return;
    user_dict_features_ = UserDictHostFeaturesFrom(*result.response);
    ApplyUserDictFeatures();
  } catch (...) {
    // Not RecoverFromFailure: that would clear the busy state of the listing running beside this.
    dispatcher.TryEnqueue([self] { self->user_dict_probe_in_flight_ = false; });
  }
}

void LearningPane::ApplyUserDictFeatures() {
  add_pos_combo_.Visibility(user_dict_features_.pos ? xaml::Visibility::Visible
                                                    : xaml::Visibility::Collapsed);
  user_dict_import_button_.Visibility(
      user_dict_features_.text_import ? xaml::Visibility::Visible : xaml::Visibility::Collapsed);
  // The fourth column becomes the part of speech once the Host advertises it.
  if (IsUserDictTab()) RenderEntries();
}

void LearningPane::OpenStoreTab(std::string_view store) {
  const auto index = LearningStoreTabToOpen(store, busy_);
  if (index < tab_items_.size()) tabs_.SelectedItem(tab_items_[index]);
}

void LearningPane::SelectTab(int index) {
  if (index < 0 || index == tab_index_) return;
  tab_index_ = index;
  const auto kind = LearningTabKindAt(static_cast<size_t>(index));
  const auto shown_when = [kind](LearningTabKind tab) {
    return kind == tab ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
  };
  entries_section_.Visibility(shown_when(LearningTabKind::Store));
  persona_section_.Visibility(shown_when(LearningTabKind::Persona));
  backup_section_.Visibility(shown_when(LearningTabKind::Backup));
  const bool learning_tab = kind == LearningTabKind::Store &&
                            kLearningStoreTabs[static_cast<size_t>(index)].id == "learning";
  exposure_trace_setting_.Visibility(learning_tab ? xaml::Visibility::Visible
                                                  : xaml::Visibility::Collapsed);
  ShowExposureTraceSummary(std::nullopt);
  status_bar_.IsOpen(false);
  if (kind != LearningTabKind::Store) {
    if (kind == LearningTabKind::Persona && host_.persona_shown) host_.persona_shown();
    // A listing still in flight is dropped as stale and would never clear the busy state.
    ++generation_;
    SetBusy(false);
    return;
  }
  add_section_.Visibility(kLearningStoreTabs[static_cast<size_t>(index)].id == "user_dict"
                              ? xaml::Visibility::Visible
                              : xaml::Visibility::Collapsed);
  query_.clear();
  search_box_.Text(L"");
  offset_ = 0;
  total_ = 0;
  entries_.clear();
  RenderEntries();
  LoadPage();
  if (IsUserDictTab()) ProbeUserDictFeatures();
}

void LearningPane::RecoverFromFailure() {
  // Reached from catch blocks that may run on a background thread, so the controls are only
  // touched from the UI thread.
  dispatcher_.TryEnqueue([self = shared_from_this()] {
    self->SetBusy(false);
    ResourceLoader resources;
    self->ShowStatus(controls::InfoBarSeverity::Error,
                     resources.GetString(L"Learning_ProblemTitle"),
                     resources.GetString(L"Learning_UnexpectedError"));
  });
}

void LearningPane::SetBusy(bool busy) {
  busy_ = busy;
  // A tab switch while a request is in flight would apply its result to the other tab.
  tabs_.IsEnabled(!busy);
  search_button_.IsEnabled(!busy);
  reset_button_.IsEnabled(!busy);
  add_button_.IsEnabled(!busy);
  user_dict_import_button_.IsEnabled(!busy);
  export_button_.IsEnabled(!busy);
  import_button_.IsEnabled(!busy);
  if (busy) {
    previous_button_.IsEnabled(false);
    next_button_.IsEnabled(false);
  } else {
    UpdatePager();
  }
}

void LearningPane::ShowStatus(controls::InfoBarSeverity severity, const winrt::hstring& title,
                              const winrt::hstring& message) {
  status_bar_.Severity(severity);
  status_bar_.Title(title);
  status_bar_.Message(message);
  status_bar_.IsOpen(true);
}

std::vector<std::string> LearningPane::CheckedStores() const {
  std::vector<std::string> stores;
  for (const auto& check : store_checks_) {
    if (check.IsChecked().Value()) {
      stores.push_back(winrt::to_string(winrt::unbox_value<winrt::hstring>(check.Tag())));
    }
  }
  return stores;
}

void LearningPane::UpdatePager() {
  const auto range = ComputeLearningPage(offset_, entries_.size(), total_);
  previous_button_.IsEnabled(!busy_ && range.has_previous);
  next_button_.IsEnabled(!busy_ && range.has_next && offset_ < kLastLearningPageOffset);
  ResourceLoader resources;
  if (entries_.empty()) {
    page_text_.Text(total_ == 0 ? resources.GetString(L"Learning_NoEntries") : winrt::hstring());
    return;
  }
  page_text_.Text(winrt::to_hstring(std::to_string(range.first) + "-" + std::to_string(range.last) +
                                    " / " + std::to_string(total_)));
}

void LearningPane::ShowExposureTraceSummary(
    const std::optional<azookey::ipc::ExposureTraceSummary>& summary) {
  if (!summary) {
    exposure_trace_text_.Visibility(xaml::Visibility::Collapsed);
    return;
  }
  const ResourceLoader resources;
  std::wstring text(resources.GetString(L"Learning_ExposureTraceSummary"));
  const auto replace = [&](std::wstring_view marker, std::wstring_view value) {
    if (const auto at = text.find(marker); at != std::wstring::npos) {
      text.replace(at, marker.size(), value);
    }
  };
  replace(L"{records}", std::to_wstring(summary->records));
  replace(L"{capacity}", std::wstring(winrt::to_hstring(FormatByteSize(summary->size_bytes))));
  replace(L"{days}", std::to_wstring(summary->retention_days));
  exposure_trace_text_.Text(winrt::hstring(text));
  exposure_trace_text_.Visibility(xaml::Visibility::Visible);
}

winrt::fire_and_forget LearningPane::LoadPage(bool keep_status) {
  const auto self = shared_from_this();
  if (tab_index_ >= static_cast<int>(kLearningStoreTabs.size())) co_return;
  const auto generation = ++generation_;
  azookey::ipc::ListLearningEntriesRequest request;
  request.store = std::string(kLearningStoreTabs[static_cast<size_t>(tab_index_)].id);
  request.query = query_;
  request.limit = kLearningPageSize;
  offset_ = (std::min)(offset_, kLastLearningPageOffset);
  request.offset = static_cast<uint32_t>(offset_);
  SetBusy(true);
  if (!keep_status) status_bar_.IsOpen(false);
  const auto dispatcher = dispatcher_;
  try {
    co_await winrt::resume_background();
    const auto result = RequestListLearningEntries(DefaultSettingsIpcOptions(), request);
    co_await ResumeForeground(dispatcher);

    if (generation != generation_) co_return;
    SetBusy(false);
    ResourceLoader resources;
    if (result.status != HostCallStatus::Ok) {
      ShowExposureTraceSummary(std::nullopt);
      ShowStatus(controls::InfoBarSeverity::Error, resources.GetString(L"Learning_ProblemTitle"),
                 Str(resources, HostCallStatusResource(result.status)));
      co_return;
    }
    if (!result.response->ok) {
      ShowExposureTraceSummary(std::nullopt);
      ShowStatus(controls::InfoBarSeverity::Error, resources.GetString(L"Learning_ProblemTitle"),
                 Str(resources, LearningErrorResource(result.response->error.value_or(""))));
      co_return;
    }
    loaded_once_ = true;
    entries_ = result.response->entries;
    total_ = result.response->total;
    if (request.store == "learning") ShowExposureTraceSummary(result.response->exposure_trace);
    RenderEntries();
  } catch (...) {
    RecoverFromFailure();
  }
}

void LearningPane::RenderEntries() {
  ResourceLoader resources;
  entries_panel_.Children().Clear();
  entries_panel_.Visibility(entries_.empty() ? xaml::Visibility::Collapsed
                                             : xaml::Visibility::Visible);
  // User dictionary entries carry no tags; with a Host that lists the part of speech, the fourth
  // column shows it instead (user-dictionary-pos-spec section 8).
  const bool show_pos = IsUserDictTab() && user_dict_features_.pos;
  if (!entries_.empty()) {
    entries_panel_.Children().Append(TableRow(
        {resources.GetString(L"Learning_Col_Reading"), resources.GetString(L"Learning_Col_Surface"),
         resources.GetString(L"Learning_Col_LastUsed"),
         resources.GetString(show_pos ? L"Learning_Col_Pos" : L"Learning_Col_Tags")},
        true, nullptr));
  }
  for (const auto& entry : entries_) {
    controls::Button forget_button;
    forget_button.Content(winrt::box_value(resources.GetString(L"Learning_ForgetButton")));
    SetId(forget_button, L"LearningForgetButton_" + std::wstring(winrt::to_hstring(entry.id)));
    forget_button.Click([weak = weak_from_this(), entry](auto const&, auto const&) {
      if (const auto self = weak.lock()) self->Forget(entry);
    });
    entries_panel_.Children().Append(
        TableRow({winrt::to_hstring(entry.reading), winrt::to_hstring(entry.surface),
                  winrt::to_hstring(FormatLearningDate(entry.last_updated_epoch_sec)),
                  show_pos ? Str(resources, UserDictEntryPosResource(entry))
                           : winrt::to_hstring(JoinLearningTags(entry.tags))},
                 false, forget_button));
  }
  UpdatePager();
}

winrt::Windows::Foundation::IAsyncOperation<bool> LearningPane::Confirm(
    winrt::hstring title, winrt::hstring message, winrt::hstring primary_text) {
  co_return co_await Ask(std::move(title), winrt::box_value(message), std::move(primary_text));
}

winrt::Windows::Foundation::IAsyncOperation<bool> LearningPane::Ask(
    winrt::hstring title, winrt::Windows::Foundation::IInspectable content,
    winrt::hstring primary_text) {
  ResourceLoader resources;
  controls::ContentDialog dialog;
  dialog.XamlRoot(host_.xaml_root());
  dialog.Title(winrt::box_value(title));
  dialog.Content(content);
  dialog.PrimaryButtonText(primary_text);
  dialog.CloseButtonText(resources.GetString(L"Learning_CancelButton"));
  dialog.DefaultButton(controls::ContentDialogButton::Close);
  const auto result = co_await dialog.ShowAsync();
  co_return result == controls::ContentDialogResult::Primary;
}

winrt::fire_and_forget LearningPane::Forget(azookey::ipc::LearningEntryField entry) {
  const auto self = shared_from_this();
  if (busy_) co_return;
  const auto dispatcher = dispatcher_;
  try {
    ResourceLoader resources;
    const auto message = resources.GetString(L"Learning_ForgetConfirmMessage") + L"\n" +
                         winrt::to_hstring(entry.reading) + L" / " +
                         winrt::to_hstring(entry.surface);
    if (!co_await Confirm(resources.GetString(L"Learning_ForgetConfirmTitle"), message,
                          resources.GetString(L"Learning_ForgetButton"))) {
      co_return;
    }
    SetBusy(true);
    azookey::ipc::ForgetLearningEntryRequest request;
    request.store = std::string(kLearningStoreTabs[static_cast<size_t>(tab_index_)].id);
    request.id = entry.id;
    co_await winrt::resume_background();
    const auto result = RequestForgetLearningEntry(DefaultSettingsIpcOptions(), request);
    co_await ResumeForeground(dispatcher);

    SetBusy(false);
    ResourceLoader after;
    if (result.status != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, HostCallStatusResource(result.status)));
      co_return;
    }
    if (!result.response->ok) {
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, LearningErrorResource(result.response->error.value_or(""))));
      co_return;
    }
    ShowStatus(controls::InfoBarSeverity::Success, after.GetString(L"Learning_ForgotTitle"),
               after.GetString(result.response->removed ? L"Learning_ForgotMessage"
                                                        : L"Learning_AlreadyForgotMessage"));
    // The page may now be past the end, so step back one page when it was the last entry.
    if (entries_.size() == 1 && offset_ > 0) {
      offset_ = offset_ > kLearningPageSize ? offset_ - kLearningPageSize : 0;
    }
    LoadPage(/*keep_status=*/true);
  } catch (...) {
    RecoverFromFailure();
  }
}

winrt::fire_and_forget LearningPane::AddUserWord() {
  const auto self = shared_from_this();
  if (busy_ || tab_index_ >= static_cast<int>(kLearningStoreTabs.size()) ||
      kLearningStoreTabs[static_cast<size_t>(tab_index_)].id != "user_dict") {
    co_return;
  }
  const auto dispatcher = dispatcher_;
  try {
    ResourceLoader resources;
    const auto input = NormalizeUserWordInput(winrt::to_string(add_reading_box_.Text()),
                                              winrt::to_string(add_word_box_.Text()));
    if (input.error != UserWordInputError::None) {
      ShowStatus(controls::InfoBarSeverity::Warning,
                 resources.GetString(L"Learning_UserDictAddProblemTitle"),
                 resources.GetString(input.error == UserWordInputError::EmptyReading
                                         ? L"Learning_UserDictAddEmptyReading"
                                         : L"Learning_UserDictAddEmptyWord"));
      co_return;
    }
    SetBusy(true);
    status_bar_.IsOpen(false);
    const auto request = MakeAddUserWordRequest(
        input, static_cast<size_t>(add_pos_combo_.SelectedIndex()), user_dict_features_.pos);
    co_await winrt::resume_background();
    const auto result = RequestAddUserWord(DefaultSettingsIpcOptions(), request);
    co_await ResumeForeground(dispatcher);

    SetBusy(false);
    ResourceLoader after;
    if (result.status != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error,
                 after.GetString(L"Learning_UserDictAddProblemTitle"),
                 Str(after, HostCallStatusResource(result.status)));
      co_return;
    }
    if (!result.response->ok) {
      ShowStatus(controls::InfoBarSeverity::Error,
                 after.GetString(L"Learning_UserDictAddProblemTitle"),
                 Str(after, UserDictErrorResource(result.response->error.value_or(""))));
      co_return;
    }
    ShowStatus(controls::InfoBarSeverity::Success, after.GetString(L"Learning_UserDictAddedTitle"),
               winrt::to_hstring(input.reading) + L" / " + winrt::to_hstring(input.word));
    add_reading_box_.Text(L"");
    add_word_box_.Text(L"");
    add_pos_combo_.SelectedIndex(0);
    // Show the word: list what matches its reading from the first page.
    query_ = input.reading;
    search_box_.Text(winrt::to_hstring(input.reading));
    offset_ = 0;
    LoadPage(/*keep_status=*/true);
  } catch (...) {
    RecoverFromFailure();
  }
}

winrt::fire_and_forget LearningPane::Reset() {
  const auto self = shared_from_this();
  if (busy_ || tab_index_ >= static_cast<int>(kLearningStoreTabs.size())) co_return;
  const auto& tab = kLearningStoreTabs[static_cast<size_t>(tab_index_)];
  const auto dispatcher = dispatcher_;
  try {
    // Ask the Host first, so a Host that cannot reset never shows a dialog for it.
    SetBusy(true);
    co_await winrt::resume_background();
    const auto probe = ProbeHostCapability(DefaultSettingsIpcOptions(), kCapabilityLearningReset);
    co_await ResumeForeground(dispatcher);
    SetBusy(false);
    ResourceLoader resources;
    if (probe != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error, resources.GetString(L"Learning_ProblemTitle"),
                 Str(resources, HostCallStatusResource(probe)));
      co_return;
    }
    const auto message =
        resources.GetString(L"Learning_ResetConfirmMessage") + L"\n" +
        resources.GetString(winrt::to_hstring("Learning_ResetNote_" + std::string(tab.id)));
    if (!co_await Confirm(resources.GetString(L"Learning_ResetConfirmTitle") + L" (" +
                              resources.GetString(winrt::to_hstring(std::string(tab.resource))) +
                              L")",
                          message, resources.GetString(L"Learning_ResetButton"))) {
      co_return;
    }
    SetBusy(true);
    azookey::ipc::ResetLearningStoreRequest request;
    request.store = std::string(tab.id);
    co_await winrt::resume_background();
    const auto result = RequestResetLearningStore(DefaultSettingsIpcOptions(), request);
    co_await ResumeForeground(dispatcher);

    SetBusy(false);
    ResourceLoader after;
    if (result.status != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, HostCallStatusResource(result.status)));
      co_return;
    }
    if (!result.response->ok) {
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, LearningErrorResource(result.response->error.value_or(""))));
      co_return;
    }
    ShowStatus(controls::InfoBarSeverity::Success, after.GetString(L"Learning_ResetDoneTitle"),
               after.GetString(L"Learning_ResetDoneMessage"));
    offset_ = 0;
    LoadPage(/*keep_status=*/true);
  } catch (...) {
    RecoverFromFailure();
  }
}

winrt::fire_and_forget LearningPane::Export() {
  const auto self = shared_from_this();
  if (busy_) co_return;
  const auto dispatcher = dispatcher_;
  try {
    ResourceLoader resources;
    azookey::ipc::ExportLearningDataRequest request;
    request.stores = CheckedStores();
    request.encrypt = encrypt_toggle_.IsOn();
    if (request.stores.empty()) {
      ShowStatus(controls::InfoBarSeverity::Warning, resources.GetString(L"Learning_ProblemTitle"),
                 resources.GetString(L"Learning_NoStoreSelected"));
      co_return;
    }
    if (!request.encrypt && !co_await Confirm(resources.GetString(L"Learning_PlaintextTitle"),
                                              resources.GetString(L"Learning_PlaintextMessage"),
                                              resources.GetString(L"Learning_ExportButton"))) {
      co_return;
    }

    // The Windows App SDK picker only returns the path. The Windows.Storage one creates an empty
    // file there, which the Host refuses as an existing destination, and this app may not be
    // allowed to remove it (Controlled Folder Access can block that in a protected folder).
    // A name that is taken is not offered for replacement: the Host never overwrites a file and
    // reports destination_exists (learning-data-management-spec section 5).
    winrt::Microsoft::Windows::Storage::Pickers::FileSavePicker picker(
        winrt::Microsoft::UI::GetWindowIdFromWindow(host_.window_handle()));
    picker.SuggestedFileName(L"azookey-backup");
    picker.FileTypeChoices().Insert(L"ZIP",
                                    winrt::single_threaded_vector<winrt::hstring>({L".zip"}));
    picker.DefaultFileExtension(L".zip");
    picker.ShowOverwritePrompt(false);
    const auto file = co_await picker.PickSaveFileAsync();
    if (!file) co_return;
    request.destination_path = winrt::to_string(file.Path());
    if (!IsBackupArchivePath(request.destination_path)) {
      ShowStatus(controls::InfoBarSeverity::Error, resources.GetString(L"Learning_ProblemTitle"),
                 resources.GetString(L"Learning_NotZipPath"));
      co_return;
    }

    SetBusy(true);
    co_await winrt::resume_background();
    const auto result = RequestExportLearningData(DefaultSettingsIpcOptions(), request);
    co_await ResumeForeground(dispatcher);

    SetBusy(false);
    ResourceLoader after;
    if (result.status != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, HostCallStatusResource(result.status)));
      co_return;
    }
    const auto& response = *result.response;
    if (response.status != "success") {
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, ExportErrorResource(response.error.value_or(""))));
      co_return;
    }
    std::wstring summary(after.GetString(L"Learning_ExportDone"));
    summary += L"\n" + std::wstring(winrt::to_hstring(request.destination_path)) + L" (" +
               std::wstring(winrt::to_hstring(FormatByteSize(response.file_size_bytes))) + L")";
    for (const auto& item : response.items) {
      summary +=
          L"\n" + std::wstring(winrt::to_hstring(item.name)) + L": " + std::to_wstring(item.count);
    }
    backup_result_.Text(summary);
    ShowStatus(controls::InfoBarSeverity::Success, after.GetString(L"Learning_ExportDoneTitle"),
               after.GetString(L"Learning_ExportDone"));
  } catch (...) {
    RecoverFromFailure();
  }
}

winrt::fire_and_forget LearningPane::Import() {
  const auto self = shared_from_this();
  if (busy_) co_return;
  const auto dispatcher = dispatcher_;
  try {
    ResourceLoader resources;
    azookey::ipc::ImportLearningDataRequest request;
    request.stores = CheckedStores();
    const auto resolution = conflict_combo_.SelectedIndex();
    if (resolution >= 0 && resolution < static_cast<int>(kConflictResolutions.size())) {
      request.conflict_resolution =
          std::string(kConflictResolutions[static_cast<size_t>(resolution)]);
    }
    if (request.stores.empty()) {
      ShowStatus(controls::InfoBarSeverity::Warning, resources.GetString(L"Learning_ProblemTitle"),
                 resources.GetString(L"Learning_NoStoreSelected"));
      co_return;
    }

    winrt::Windows::Storage::Pickers::FileOpenPicker picker;
    winrt::check_hresult(picker.as<IInitializeWithWindow>()->Initialize(host_.window_handle()));
    picker.FileTypeFilter().Append(L".zip");
    const auto file = co_await picker.PickSingleFileAsync();
    if (!file) co_return;
    request.source_path = winrt::to_string(file.Path());

    auto message =
        resources.GetString(L"Learning_ImportConfirmMessage") + L"\n" + file.Path() + L"\n" +
        resources.GetString(winrt::to_hstring("LearningConflict_" + request.conflict_resolution));
    if (request.conflict_resolution == "overwrite") {
      message = message + L"\n" + resources.GetString(L"Learning_ImportOverwriteWarning");
    }
    if (!co_await Confirm(resources.GetString(L"Learning_ImportConfirmTitle"), message,
                          resources.GetString(L"Learning_ImportButton"))) {
      co_return;
    }

    SetBusy(true);
    co_await winrt::resume_background();
    const auto result = RequestImportLearningData(DefaultSettingsIpcOptions(), request);
    co_await ResumeForeground(dispatcher);

    SetBusy(false);
    ResourceLoader after;
    if (result.status != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, HostCallStatusResource(result.status)));
      co_return;
    }
    const auto& response = *result.response;
    if (response.status != "success") {
      // "io" means the merged data is held in memory but not written to disk yet.
      ShowStatus(controls::InfoBarSeverity::Error, after.GetString(L"Learning_ProblemTitle"),
                 Str(after, LearningErrorResource(response.error.value_or(""))));
      co_return;
    }
    std::wstring summary(after.GetString(L"Learning_ImportDone"));
    for (const auto& [name, count] : response.imported_counts) {
      summary += L"\n" + std::wstring(winrt::to_hstring(name)) + L": " +
                 std::wstring(after.GetString(L"Learning_Imported")) + L" " +
                 std::to_wstring(count);
      if (const auto skipped = response.skipped_counts.find(name);
          skipped != response.skipped_counts.end()) {
        summary += L" / " + std::wstring(after.GetString(L"Learning_Skipped")) + L" " +
                   std::to_wstring(skipped->second);
      }
      if (const auto conflict = response.conflict_counts.find(name);
          conflict != response.conflict_counts.end()) {
        summary += L" / " + std::wstring(after.GetString(L"Learning_Conflicts")) + L" " +
                   std::to_wstring(conflict->second);
      }
    }
    backup_result_.Text(summary);
    ShowStatus(controls::InfoBarSeverity::Success, after.GetString(L"Learning_ImportDoneTitle"),
               after.GetString(L"Learning_ImportDone"));
  } catch (...) {
    RecoverFromFailure();
  }
}

namespace {

// "label: count" lines of an import's counts, one per line.
std::wstring CountLinesText(const ResourceLoader& resources,
                            const azookey::ipc::UserDictionaryTextImportCounts& counts,
                            bool preview) {
  std::wstring text;
  for (const auto& line : UserDictImportCountLines(counts, preview)) {
    if (!text.empty()) text += L"\n";
    text += std::wstring(Str(resources, line.resource)) + L": " + std::to_wstring(line.count);
  }
  return text;
}

}  // namespace

winrt::fire_and_forget LearningPane::ImportUserDictText() {
  const auto self = shared_from_this();
  if (busy_ || user_dict_import_in_flight_ || !IsUserDictTab() || !user_dict_features_.text_import)
    co_return;
  // A second click while the picker or a dialog is open does not start a second import.
  user_dict_import_in_flight_ = true;
  struct ClearInFlight {
    LearningPane* pane;
    ~ClearInFlight() { pane->user_dict_import_in_flight_ = false; }
  } clear_in_flight{this};
  const auto dispatcher = dispatcher_;
  try {
    ResourceLoader resources;
    // 1. The file. Any extension is accepted; the Host decides the format from the content.
    winrt::Windows::Storage::Pickers::FileOpenPicker picker;
    winrt::check_hresult(picker.as<IInitializeWithWindow>()->Initialize(host_.window_handle()));
    picker.FileTypeFilter().Append(L".txt");
    picker.FileTypeFilter().Append(L".tsv");
    picker.FileTypeFilter().Append(L"*");
    const auto file = co_await picker.PickSingleFileAsync();
    if (!file) co_return;
    const auto path = winrt::to_string(file.Path());

    // 2. The format, "自動" by default.
    controls::ComboBox format_combo;
    format_combo.Header(
        winrt::box_value(resources.GetString(L"Learning_UserDictImportFormatHeader")));
    for (const auto format : kUserDictImportFormats) {
      format_combo.Items().Append(
          winrt::box_value(Str(resources, UserDictImportFormatResource(format))));
    }
    format_combo.SelectedIndex(0);
    SetId(format_combo, L"LearningUserDictImportFormatCombo");
    controls::StackPanel format_body;
    format_body.Spacing(8);
    format_body.Children().Append(Block(file.Path(), true));
    format_body.Children().Append(format_combo);
    if (!co_await Ask(resources.GetString(L"Learning_UserDictImportFormatTitle"), format_body,
                      resources.GetString(L"Learning_UserDictImportPreviewButton"))) {
      co_return;
    }
    const auto format_index = static_cast<size_t>(format_combo.SelectedIndex());

    // 3. The preview (dry_run), which changes nothing.
    SetBusy(true);
    status_bar_.IsOpen(false);
    const auto preview_request = MakeUserDictImportRequest(path, format_index, 0, /*dry_run=*/true);
    co_await winrt::resume_background();
    const auto preview =
        RequestImportUserDictionaryText(DefaultSettingsIpcOptions(), preview_request);
    co_await ResumeForeground(dispatcher);

    SetBusy(false);
    ResourceLoader after;
    if (preview.status != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error,
                 after.GetString(L"Learning_UserDictImportProblemTitle"),
                 Str(after, HostCallStatusResource(preview.status)));
      co_return;
    }
    if (!preview.response->ok) {
      ShowStatus(controls::InfoBarSeverity::Error,
                 after.GetString(L"Learning_UserDictImportProblemTitle"),
                 Str(after, UserDictImportErrorResource(preview.response->error.value_or(""))));
      co_return;
    }

    // 4. The counts, and the policy for words that already exist ("既存の語を残す" by default).
    std::wstring summary;
    if (preview.response->format) {
      summary += std::wstring(after.GetString(L"Learning_UserDictImportDetectedFormat")) + L": " +
                 std::wstring(Str(after, UserDictImportFormatResource(*preview.response->format)));
    }
    if (preview.response->encoding) {
      if (!summary.empty()) summary += L"\n";
      summary +=
          std::wstring(after.GetString(L"Learning_UserDictImportDetectedEncoding")) + L": " +
          std::wstring(Str(after, UserDictImportEncodingResource(*preview.response->encoding)));
    }
    if (preview.response->counts) {
      if (!summary.empty()) summary += L"\n";
      summary += CountLinesText(after, *preview.response->counts, /*preview=*/true);
    }
    controls::ComboBox conflict_combo;
    conflict_combo.Header(
        winrt::box_value(after.GetString(L"Learning_UserDictImportConflictHeader")));
    for (const auto option : kUserDictImportConflicts) {
      conflict_combo.Items().Append(
          winrt::box_value(Str(after, "UserDictImportConflict_" + std::string(option))));
    }
    conflict_combo.SelectedIndex(0);
    SetId(conflict_combo, L"LearningUserDictImportConflictCombo");
    controls::StackPanel preview_body;
    preview_body.Spacing(8);
    preview_body.Children().Append(Block(winrt::hstring(summary)));
    preview_body.Children().Append(conflict_combo);
    if (!co_await Ask(after.GetString(L"Learning_UserDictImportPreviewTitle"), preview_body,
                      after.GetString(L"Learning_UserDictImportNextButton"))) {
      co_return;
    }
    // The import reads the file as the preview did: the format it detected, not "auto" again.
    const auto request = MakeUserDictImportRequest(
        path, UserDictImportFormatIndex(preview.response->format, format_index),
        static_cast<size_t>(conflict_combo.SelectedIndex()), /*dry_run=*/false);

    // 5. Confirm, then import.
    auto message = after.GetString(L"Learning_UserDictImportConfirmMessage") + L"\n" + file.Path() +
                   L"\n" + Str(after, "UserDictImportConflict_" + request.conflict_resolution);
    if (request.conflict_resolution == "overwrite") {
      message = message + L"\n" + after.GetString(L"Learning_UserDictImportOverwriteWarning");
    }
    if (!co_await Confirm(after.GetString(L"Learning_UserDictImportConfirmTitle"), message,
                          after.GetString(L"Learning_UserDictImportRunButton"))) {
      co_return;
    }
    SetBusy(true);
    co_await winrt::resume_background();
    const auto result = RequestImportUserDictionaryText(DefaultSettingsIpcOptions(), request);
    co_await ResumeForeground(dispatcher);

    SetBusy(false);
    ResourceLoader done;
    if (UserDictImportMayFinishLater(result.status)) {
      // The request may have reached the Host, which may still finish the import (section 8):
      // say so, and list the dictionary again to show what is there now.
      ShowStatus(controls::InfoBarSeverity::Warning,
                 done.GetString(L"Learning_UserDictImportTimeoutTitle"),
                 done.GetString(L"Learning_UserDictImportTimeoutMessage"));
      query_.clear();
      search_box_.Text(L"");
      offset_ = 0;
      LoadPage(/*keep_status=*/true);
      co_return;
    }
    if (result.status != HostCallStatus::Ok) {
      ShowStatus(controls::InfoBarSeverity::Error,
                 done.GetString(L"Learning_UserDictImportProblemTitle"),
                 Str(done, HostCallStatusResource(result.status)));
      co_return;
    }
    if (!result.response->ok) {
      ShowStatus(controls::InfoBarSeverity::Error,
                 done.GetString(L"Learning_UserDictImportProblemTitle"),
                 Str(done, UserDictImportErrorResource(result.response->error.value_or(""))));
      co_return;
    }
    ShowStatus(
        controls::InfoBarSeverity::Success, done.GetString(L"Learning_UserDictImportDoneTitle"),
        winrt::hstring(CountLinesText(
            done, result.response->counts.value_or(azookey::ipc::UserDictionaryTextImportCounts{}),
            /*preview=*/false)));
    // List the whole dictionary again from the first page.
    query_.clear();
    search_box_.Text(L"");
    offset_ = 0;
    LoadPage(/*keep_status=*/true);
  } catch (...) {
    RecoverFromFailure();
  }
}

}  // namespace azookey::settings
