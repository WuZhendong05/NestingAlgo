#pragma once

#include "contour_model.h"

#include <string>

namespace contour {

int run_contour_worker(const DxfAccessDescriptor &descriptor);
int run_contour_worker(const DxfAccessDescriptor &descriptor, std::string *contour_id, std::string *error);
int run_contour_worker(const DxfAccessDescriptor &descriptor, bool debug_mode, std::string *contour_id, std::string *error);
int run_contour_worker(const DxfAccessDescriptor &descriptor, bool debug_mode, const std::string &cache_dir, std::string *contour_id, std::string *error);

}  // namespace contour