#pragma once

#include "picker_transport.h"

namespace pulse::ipc::picker {
// Synchronous caller-thread bridge. Pumps messages, owns only its child host,
// and never opens a native fallback. Same-thread owners use owned modality.
// Cross-thread/process owners must already be disabled by their caller, be
// accessible and have the same user/session/integrity. They are never enabled
// or synchronously messaged here. A caller presenting over a live native dialog
// can opt in to the recoverable owner lease for its enabled external window.
// Owner HWND/process creation identity and a window property guard cancellation;
// externally re-enabling/destroying it cancels the exchange.
// The optional cancellation event is borrowed and must remain valid until return.
struct PickerClientOutcome {
    Message response;
    // True once delivery was attempted and the host may have started UI.
    bool request_delivered = false;
    // True when the host completed a dialog session (Accepted or Cancelled).
    bool ui_shown = false;

    bool CanRetryNative() const noexcept { return !request_delivered && !ui_shown; }
};

PickerClientOutcome RunPickerClientDetailed(std::wstring executable, Message request,
                                            HWND owner = nullptr, HANDLE cancel = nullptr,
                                            bool lease_enabled_owner = false);
Message RunPickerClient(std::wstring executable, Message request,
                        HWND owner = nullptr, HANDLE cancel = nullptr);
} // namespace pulse::ipc::picker
