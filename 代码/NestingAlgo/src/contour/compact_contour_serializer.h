#pragma once

#include "contour_model.h"

#include <optional>
#include <string>

namespace contour {

std::string serialize_compact_contour(const ContourDocument &document);
std::optional<ContourDocument> deserialize_compact_contour(const std::string &payload, std::string *error = nullptr);

}  // namespace contour
