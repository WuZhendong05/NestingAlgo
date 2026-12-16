#pragma once

#include "../../common/core/contour_types.h"
#include "../../common/core/server_config.hpp"

#include <cstddef>
#include <string>

namespace http {

class ProcessPoolManager {
public:
    explicit ProcessPoolManager(const common::HttpServerConfig &config = {});
    ~ProcessPoolManager();

    bool run_contour_task(
        const contour::DxfAccessDescriptor &descriptor,
        std::string *contour_id,
        std::string *error);

    bool run_nesting_task(
        const std::string &task_id,
        int timeout_seconds,
        const std::string &input_text,
        std::string *serialized_result,
        std::string *error);

    bool run_projection_task(
        const std::string &task_id,
        int timeout_seconds,
        const std::string &input_text,
        std::string *serialized_result,
        std::string *error);

    void warm_up();

    void cancel_task(const std::string &task_id);

    std::size_t contour_total_slots() const;
    std::size_t nesting_total_slots() const;
    std::size_t projection_total_slots() const;

private:
    struct Impl;
    Impl *impl_ = nullptr;
};

}  // namespace http