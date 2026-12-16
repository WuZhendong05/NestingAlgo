#pragma once

#include "contour_model.h"

namespace contour {

Polyline normalize_contour(const Polyline &polyline);
ContourDocument normalize_document(const ContourDocument &document);

}  // namespace contour
