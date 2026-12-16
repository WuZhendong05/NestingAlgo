#pragma once

#include "../common/core/nesting_contract.h"

#include <string>

namespace projection {
using namespace nesting;

struct SheetPreviewSvg {
    std::string front;
    std::string back;
};

SheetPreviewSvg build_sheet_preview_svg_pair(const TaskContext &context, SheetResult &sheet);

}  // namespace projection