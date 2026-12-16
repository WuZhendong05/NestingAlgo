#pragma once

#include "contour_model.h"

#include <string>
#include <vector>

namespace contour {

std::vector<ParsedContourPath> parse_dxf(const std::string &text, std::string *error = nullptr, bool for_source_export = false);

}  // namespace contour
