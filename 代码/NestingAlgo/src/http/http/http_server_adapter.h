#pragma once

#include "../../common/core/server_config.hpp"
#include "metrics_collector.h"
#include "../schedule/contour_cache_cleaner.h"
#include "../schedule/process_pool_manager.h"
#include "request_validator.h"
#include "../schedule/snapshot_store.h"
#include "../schedule/task_scheduler.h"

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace http {

class HttpServerAdapter {
public:
    explicit HttpServerAdapter(common::HttpServerConfig config = common::load_server_config(common::default_server_config_path()).config);
    ~HttpServerAdapter();

    /// Set the contour cache cleaner for pin/unpin integration.
    /// The adapter does NOT own the cleaner; the caller must keep it alive.
    void set_cache_cleaner(ContourCacheCleaner *cleaner);

    void set_task_execution_hook(std::function<void(const std::string &)> hook);
    std::string handle_request(const std::string &raw_request);
    TaskScheduler &scheduler();
    SnapshotStore &snapshots();
    MetricsCollector &metrics();

private:
    common::HttpServerConfig config_;
    TaskScheduler scheduler_;
    SnapshotStore snapshot_store_;
    MetricsCollector metrics_;
    ProcessPoolManager pool_;
    ContourCacheCleaner *cache_cleaner_ = nullptr;
    std::mutex background_jobs_mutex_;
    std::vector<std::thread> background_jobs_;
    std::mutex task_execution_hook_mutex_;
    std::function<void(const std::string &)> task_execution_hook_;
    void terminate_active_process(const std::string &task_id);

    void invoke_task_execution_hook(const std::string &stage);

    void dispatch_task_execution(const TaskVersionRecord &record);
    void run_task_execution(TaskVersionRecord record);
};

}  // namespace http