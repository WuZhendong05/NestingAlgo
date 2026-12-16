#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>

namespace http {

class MetricsCollector {
public:
    void increment(const std::string &name, std::size_t amount = 1);
    std::size_t value(const std::string &name) const;

private:
    std::unordered_map<std::string, std::size_t> counters_;
};

}  // namespace http