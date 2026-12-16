#pragma once

#include "domain/nesting_model.h"
#include "ports/i_precheck_policy.h"

#include <string>

namespace nesting {

// [L3 Business Rules | PrecheckPolicyPort implementation]
bool precheck_order(TaskContext &context, std::string *error = nullptr);

/// Default adapter: delegates to precheck_order().
/// Include from L1 orchestrator or test harness only.
class DefaultPrecheckPolicyAdapter final : public ports::IPrecheckPolicy {
public:
    bool run(TaskContext &context, std::string *error = nullptr) override {
        return precheck_order(context, error);
    }
};

}  // namespace nesting
