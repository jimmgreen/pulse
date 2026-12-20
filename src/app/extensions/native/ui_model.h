#pragma once
#include "../../../../sdk/native/include/pulse/ui_model.h"
#include "../ui_tree.h"
#include <set>
#include <string>
namespace pulse::extensions::native {
// Nonzero only when an owner-scoped resolver has been installed. A missing
// resolver (preview, detached test host) must not synthesize host context.
struct UiModelCapabilities {
    bool connected = false;
    bool context = false;
    bool directory = false;
    bool operations = false;
};
// Transactional: output and commands are unchanged on rejection.
PulseStatus ConvertUiModel(const PulseUiModelTree *input, UiTree &output, std::set<std::string> &commands,
                           std::string &error, UiModelCapabilities capabilities = {});
} // namespace pulse::extensions::native
