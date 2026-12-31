#pragma once

#include <Windows.h>
#include <msctf.h>

#include "azookey/core/BracketSettings.h"

namespace azookey::tsf {
class TextService;

class BracketEditSession {
 public:
  static core::EditContextHint ReadHint(ITfContext* context, TfClientId client_id);
  // Whether the selection was read and is not `range`.
  static bool SelectionLeft(ITfContext* context, TfClientId client_id, ITfRange* range);
  static HRESULT Apply(TextService& service, ITfContext* context, TfClientId client_id,
                       core::BracketPairingAction action, const core::BracketSettings& settings,
                       bool& applied);
  static HRESULT Finish(TextService& service, ITfContext* context, TfClientId client_id,
                        bool cancel);
};
}  // namespace azookey::tsf
