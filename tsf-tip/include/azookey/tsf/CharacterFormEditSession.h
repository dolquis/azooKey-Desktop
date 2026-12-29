#pragma once

#include <Windows.h>
#include <msctf.h>
#include <wrl/client.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "azookey/core/CharacterFormCycle.h"

namespace azookey::tsf {

// Kept by TextService between consecutive NonConvert keystrokes. It is valid
// only while the selected text still equals cycle.forms[index].
struct CharacterFormCycleState {
  core::CharacterFormCycle cycle;
  size_t index{core::CharacterFormCycle::kHiragana};
};

// A verified, collapsed caret immediately after our last committed surface.
// Range anchors follow document edits, but are revalidated before every write.
struct CharacterFormRecentCommit {
  Microsoft::WRL::ComPtr<ITfContext> context;
  Microsoft::WRL::ComPtr<ITfRange> caret;
  core::CharacterFormCycle cycle;
  std::wstring surface;
  size_t next_index{core::CharacterFormCycle::kHiragana};
  // RecentCommitOver's: no commit, so it goes with what the caret stands for.
  bool from_mark{false};
};

struct CharacterFormCycleResult {
  // True once text was replaced, even if restoring the selection then failed.
  // The caller must consume the key in that case to avoid a second edit.
  bool applied{false};
  // True for the range the TIP selected, replaced or not: the application may
  // hold a composition over it, and its own caret is elsewhere.
  bool consume_key{false};
  HRESULT status{S_FALSE};
  std::optional<CharacterFormCycleState> state;
  // Once the range the TIP selected was replaced: that range over the new text,
  // and the same text as a recent commit. Chromium reports the caret at its end
  // instead of the selection, and the next press goes on from there.
  Microsoft::WRL::ComPtr<ITfRange> tip_selection;
  std::optional<CharacterFormRecentCommit> recent;
};

struct CharacterFormRecentCommitResult {
  // A failed insertion normally restores the original caret and passes the
  // key through. If restoring it also fails, consume the key: host insertion
  // over the temporary selection could otherwise delete the committed text.
  bool consume_key{false};
  bool replaced{false};
  HRESULT status{S_FALSE};
  std::optional<CharacterFormRecentCommit> state;
};

class CharacterFormEditSession {
 public:
  // Read-only preflight for OnTestKeyDown. A missing or unsupported selection
  // leaves the key available to the application.
  static bool CanCycleSelection(ITfContext* context, TfClientId client_id,
                                const std::optional<CharacterFormCycleState>& previous);

  // Call on the TSF owner thread during key handling. No selection, unsupported
  // text, or a refused edit leaves the document untouched and returns !applied.
  // A selection equal to `tip_selection`, the range the TIP last selected by
  // itself, is replaced through a composition in two synchronous sessions, for
  // an application that keeps its own caret elsewhere (proofread-view-spec §2.6).
  static CharacterFormCycleResult CycleSelection(
      ITfContext* context, TfClientId client_id,
      const std::optional<CharacterFormCycleState>& previous, ITfRange* tip_selection = nullptr);

  // Call only after a commit edit session actually completed. The returned
  // anchor is absent unless the caret is collapsed immediately after exactly
  // committed_surface and reading supports the five-form cycle. An F6-F10
  // commit passes the CharacterFormCycle index of the form it committed, and
  // the cycle goes on from the next form.
  static std::optional<CharacterFormRecentCommit> CaptureRecentCommit(
      ITfContext* context, TfClientId client_id, std::string_view reading,
      std::string_view committed_surface, std::optional<size_t> committed_form = std::nullopt);

  // The text of `range`, a caret at its end, as a recent commit: the cycle goes
  // on from the first form a selection of it would take. Call inside a session.
  static std::optional<CharacterFormRecentCommit> RecentCommitOver(ITfContext* context,
                                                                   ITfRange* range,
                                                                   TfEditCookie cookie);

  // Safely rewrites the last committed surface when there is no selection and
  // the caret/context/text still match the captured commit.
  static CharacterFormRecentCommitResult CycleRecentCommit(
      ITfContext* context, TfClientId client_id, const CharacterFormRecentCommit& previous);
};

}  // namespace azookey::tsf
