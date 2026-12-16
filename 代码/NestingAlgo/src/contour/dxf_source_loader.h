#pragma once

#include "contour_model.h"

#include <optional>
#include <string>

namespace contour {

std::optional<std::string> load_dxf_source(const DxfAccessDescriptor &descriptor, std::string *error = nullptr);

}  // namespace contour
