#include "metrics_collector.h"

#include "../../common/logging.h"

namespace http {

void MetricsCollector::increment(const std::string &name, std::size_t amount) {
    counters_[name] += amount;
    common::log_json(common::logger_or_default("http"), spdlog::level::debug,
        {"msg", common::json_string("metric_incremented")},
        {"name", common::json_string(name)},
        {"amount", common::json_value(amount)},
        {"value", common::json_value(counters_[name])});
}

std::size_t MetricsCollector::value(const std::string &name) const {
    const auto it = counters_.find(name);
    return it == counters_.end() ? 0U : it->second;
}

}  // namespace http
