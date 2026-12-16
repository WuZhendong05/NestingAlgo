#pragma once

#include "dxf_parser_adapter.h"
#include "contour_model.h"

namespace contour {

ContourDocument build_topology(const std::vector<ParsedContourPath> &paths);

}  // namespace contour
