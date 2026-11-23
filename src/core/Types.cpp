// SPDX-License-Identifier: MIT
// NotePad-LiteIDE - value type helpers.
#include "core/Types.hpp"

namespace npide {

const char* ToString(Severity severity) {
    switch (severity) {
        case Severity::Error:
            return "error";
        case Severity::Warning:
            return "warning";
        case Severity::Information:
            return "information";
        case Severity::Hint:
            return "hint";
    }
    return "error";
}

}  // namespace npide
