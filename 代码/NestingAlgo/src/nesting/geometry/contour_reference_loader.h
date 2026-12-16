#pragma once

#include "domain/nesting_model.h"
#include "ports/i_contour_repository.h"

#include <string>

namespace nesting {

// [L4 Geometry Asset | ContourRepositoryPort implementation]
bool load_contour_reference(TaskContext &context, std::string *error = nullptr);

/// Default adapter: delegates to load_contour_reference().
/// Include from L1 orchestrator or test harness only.
class ContourReferenceLoaderAdapter final : public ports::IContourRepository {
public:
    bool load(TaskContext &context, std::string *error = nullptr) override {
        return load_contour_reference(context, error);
    }
};

}  // namespace nesting
