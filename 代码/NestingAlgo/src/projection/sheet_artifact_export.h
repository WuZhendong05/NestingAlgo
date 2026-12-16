#pragma once

#include "../common/core/nesting_contract.h"
#include "svg_preview.h"

#include <string>
#include <vector>

namespace projection {
using namespace nesting;

bool export_sheet_artifacts(
    const TaskContext &context,
    const SheetResult &sheet,
    const SheetPreviewSvg &preview,
    std::vector<SheetArtifactDescriptor> *artifacts,
    std::string *error);

}  // namespace projection