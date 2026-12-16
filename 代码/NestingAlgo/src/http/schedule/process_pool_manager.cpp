#include "process_pool_manager.h"

#include "../../common/logging.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace http {

namespace {

std::string join_allowed_domains(const std::vector<std::string> &domains) {
    std::string joined;
    for (std::size_t index = 0; index < domains.size(); ++index) {
        if (index != 0) {
            joined.push_back(',');
        }
        joined += domains[index];
    }
    return joined;
}

enum class WorkerType {
    Contour,
    Nesting,
    Projection,
};

std::string worker_type_name(WorkerType type) {
    switch (type) {
        case WorkerType::Contour:
            return "contour";
        case WorkerType::Nesting:
            return "nesting";
        case WorkerType::Projection:
            return "projection";
    }
    return "unknown";
}

std::string trim_copy(const std::string &text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

std::string sanitize_filename_component(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const char ch : value) {
        const bool safe =
            (ch >= '0' && ch <= '9') ||
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') ||
            ch == '-' || ch == '_';
        result.push_back(safe ? ch : '_');
    }
    if (result.empty()) {
        return "task";
    }
    return result;
}

std::filesystem::path current_process_directory() {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size == 0 || size >= buffer.size()) {
        return {};
    }
    buffer.resize(size);
    return std::filesystem::path(buffer).parent_path();
#else
    std::vector<char> buffer(4096, '\0');
    while (true) {
        const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
        if (length < 0) {
            return {};
        }
        if (static_cast<std::size_t>(length) < buffer.size() - 1) {
            buffer[static_cast<std::size_t>(length)] = '\0';
            return std::filesystem::path(buffer.data()).parent_path();
        }
        buffer.resize(buffer.size() * 2, '\0');
    }
#endif
}

std::filesystem::path resolve_worker_path(WorkerType type) {
    const auto base = current_process_directory();
    if (base.empty()) {
        return {};
    }

#ifdef _WIN32
    const auto worker_name = std::filesystem::path(
        type == WorkerType::Contour ? "contour_worker.exe" :
        type == WorkerType::Nesting ? "nesting_worker.exe" :
        "projection_worker.exe");
#else
    const auto worker_name = std::filesystem::path(
        type == WorkerType::Contour ? "contour_worker" :
        type == WorkerType::Nesting ? "nesting_worker" :
        "projection_worker");
#endif
    const std::vector<std::filesystem::path> candidates = {
        base / worker_name,
        base.parent_path() / worker_name,
        base.parent_path() / "src" / "bin" / base.filename() / worker_name,
        base.parent_path().parent_path() / "src" / "bin" / base.filename() / worker_name,
        base.parent_path().parent_path().parent_path() / "src" / "bin" / base.filename() / worker_name,
    };
    for (const auto &candidate : candidates) {
        if (!candidate.empty() && std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    return candidates.front();
}

#ifdef _WIN32
std::wstring quote_windows_argument(const std::wstring &argument) {
    if (argument.empty()) {
        return L"\"\"";
    }

    const bool needsQuotes = argument.find_first_of(L" \t\"") != std::wstring::npos;
    if (!needsQuotes) {
        return argument;
    }

    std::wstring quoted;
    quoted.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        if (backslashes != 0) {
            quoted.append(backslashes, L'\\');
            backslashes = 0;
        }
        quoted.push_back(ch);
    }
    if (backslashes != 0) {
        quoted.append(backslashes * 2, L'\\');
    }
    quoted.push_back(L'"');
    return quoted;
}

bool write_pipe(HANDLE handle, const std::string &text) {
    DWORD written = 0;
    return WriteFile(handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) != FALSE && written == text.size();
}

HANDLE duplicate_handle_for_call(HANDLE handle) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    HANDLE duplicated = nullptr;
    if (!DuplicateHandle(
            GetCurrentProcess(),
            handle,
            GetCurrentProcess(),
            &duplicated,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS)) {
        return nullptr;
    }
    return duplicated;
}

bool read_line_with_timeout(HANDLE process, HANDLE pipe, std::chrono::milliseconds timeout, std::string *line) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::string buffer;
    for (;;) {
        DWORD exit_code = STILL_ACTIVE;
        if (GetExitCodeProcess(process, &exit_code) && exit_code != STILL_ACTIVE) {
            return false;
        }

        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            return false;
        }
        if (available != 0) {
            char ch = 0;
            DWORD read = 0;
            if (!ReadFile(pipe, &ch, 1, &read, nullptr) || read == 0) {
                return false;
            }
            if (ch == '\n') {
                *line = trim_copy(buffer);
                return true;
            }
            if (ch != '\r') {
                buffer.push_back(ch);
            }
            continue;
        }

        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
#endif

#ifndef _WIN32
bool wait_for_posix_process(pid_t pid, std::chrono::milliseconds timeout, int *exit_code, bool *timed_out) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        int status = 0;
        const auto wait_result = ::waitpid(pid, &status, WNOHANG);
        if (wait_result == pid) {
            if (WIFEXITED(status)) {
                *exit_code = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                *exit_code = 128 + WTERMSIG(status);
            } else {
                *exit_code = -1;
            }
            if (timed_out != nullptr) {
                *timed_out = false;
            }
            return true;
        }
        if (wait_result < 0) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            if (timed_out != nullptr) {
                *timed_out = true;
            }
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

bool run_posix_process(
    const std::filesystem::path &executable,
    const std::vector<std::string> &arguments,
    const std::filesystem::path &working_directory,
    std::chrono::milliseconds timeout,
    int *exit_code,
    std::string *error) {
    const auto executable_text = executable.string();
    pid_t pid = ::fork();
    if (pid < 0) {
        if (error != nullptr) {
            *error = "failed to fork worker process";
        }
        return false;
    }

    if (pid == 0) {
        if (!working_directory.empty()) {
            const auto working_dir_text = working_directory.string();
            if (::chdir(working_dir_text.c_str()) != 0) {
                _exit(127);
            }
        }

        std::vector<std::string> child_arguments = arguments;
        std::vector<char *> argv;
        argv.reserve(child_arguments.size() + 1);
        for (auto &argument : child_arguments) {
            argv.push_back(argument.data());
        }
        argv.push_back(nullptr);
        ::execv(executable_text.c_str(), argv.data());
        _exit(127);
    }

    bool timed_out = false;
    if (!wait_for_posix_process(pid, timeout, exit_code, &timed_out)) {
        if (timed_out) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
            if (error != nullptr) {
                *error = "worker command timed out";
            }
        } else if (error != nullptr) {
            *error = "failed to wait for worker process";
        }
        return false;
    }
    return true;
}
#endif

}  // namespace

struct ProcessPoolManager::Impl {
    explicit Impl(const common::HttpServerConfig &config) : config(config) {}

    common::HttpServerConfig config;

#ifdef _WIN32
    struct WorkerInstance {
        WorkerType type = WorkerType::Contour;
        int worker_id = 0;
        HANDLE process = nullptr;
        HANDLE thread = nullptr;
        HANDLE stdin_write = nullptr;
        HANDLE stdout_read = nullptr;
        std::string task_id;
        bool busy = false;
        std::uint64_t generation = 0;
    };

    std::vector<std::unique_ptr<WorkerInstance>> contour_workers;
    std::vector<std::unique_ptr<WorkerInstance>> nesting_workers;
    std::vector<std::unique_ptr<WorkerInstance>> projection_workers;
    std::mutex mutex;
    std::condition_variable cv;
    bool shutting_down = false;

    std::vector<std::unique_ptr<WorkerInstance>> &pool_for(WorkerType type) {
        switch (type) {
            case WorkerType::Contour:
                return contour_workers;
            case WorkerType::Nesting:
                return nesting_workers;
            case WorkerType::Projection:
                return projection_workers;
        }
        return contour_workers;
    }

    const std::vector<std::unique_ptr<WorkerInstance>> &pool_for(WorkerType type) const {
        switch (type) {
            case WorkerType::Contour:
                return contour_workers;
            case WorkerType::Nesting:
                return nesting_workers;
            case WorkerType::Projection:
                return projection_workers;
        }
        return contour_workers;
    }

    static std::size_t busy_slots(const std::vector<std::unique_ptr<WorkerInstance>> &pool) {
        return static_cast<std::size_t>(std::count_if(pool.begin(), pool.end(), [](const auto &entry) {
            return entry != nullptr && entry->busy;
        }));
    }

    static bool has_available_slot(const std::vector<std::unique_ptr<WorkerInstance>> &pool) {
        return std::any_of(pool.begin(), pool.end(), [](const auto &entry) {
            return entry != nullptr && !entry->busy;
        });
    }

    void close_worker_handles(WorkerInstance &worker) {
        if (worker.stdin_write != nullptr) {
            CloseHandle(worker.stdin_write);
            worker.stdin_write = nullptr;
        }
        if (worker.stdout_read != nullptr) {
            CloseHandle(worker.stdout_read);
            worker.stdout_read = nullptr;
        }
        if (worker.thread != nullptr) {
            CloseHandle(worker.thread);
            worker.thread = nullptr;
        }
        if (worker.process != nullptr) {
            CloseHandle(worker.process);
            worker.process = nullptr;
        }
    }

    bool start_worker(WorkerInstance &worker, std::string *error, bool initial_busy = false, const std::string &initial_task_id = {}) {
        const auto worker_path = resolve_worker_path(worker.type);
        if (worker_path.empty() || !std::filesystem::exists(worker_path)) {
            if (error != nullptr) {
                *error = worker_type_name(worker.type) + " worker executable not found: " + worker_path.string();
            }
            return false;
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE stdin_read = nullptr;
        HANDLE stdin_write = nullptr;
        HANDLE stdout_read = nullptr;
        HANDLE stdout_write = nullptr;

        if (!CreatePipe(&stdin_read, &stdin_write, &sa, 0) ||
            !SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0) ||
            !CreatePipe(&stdout_read, &stdout_write, &sa, 0) ||
            !SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0)) {
            if (stdin_read != nullptr) CloseHandle(stdin_read);
            if (stdin_write != nullptr) CloseHandle(stdin_write);
            if (stdout_read != nullptr) CloseHandle(stdout_read);
            if (stdout_write != nullptr) CloseHandle(stdout_write);
            if (error != nullptr) {
                *error = "failed to create worker pipes";
            }
            return false;
        }

        const std::wstring command = quote_windows_argument(worker_path.wstring()) + L" --persistent";
        std::wstring mutable_command = command;

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdInput = stdin_read;
        startup.hStdOutput = stdout_write;
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);

        PROCESS_INFORMATION process_info{};
        const auto created = CreateProcessW(
            nullptr,
            mutable_command.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW,
            nullptr,
            worker_path.parent_path().wstring().c_str(),
            &startup,
            &process_info);

        CloseHandle(stdin_read);
        CloseHandle(stdout_write);

        if (!created) {
            CloseHandle(stdin_write);
            CloseHandle(stdout_read);
            if (error != nullptr) {
                *error = "failed to start " + worker_type_name(worker.type) + " worker process";
            }
            return false;
        }

        close_worker_handles(worker);
        worker.process = process_info.hProcess;
        worker.thread = process_info.hThread;
        worker.stdin_write = stdin_write;
        worker.stdout_read = stdout_read;
        worker.task_id = initial_busy ? initial_task_id : std::string{};
        worker.busy = initial_busy;
        ++worker.generation;

        common::log_json(common::logger_or_default("http"), spdlog::level::info,
            {"msg", common::json_string("worker_started")},
            {"workerType", common::json_string(worker_type_name(worker.type))},
            {"workerId", common::json_value(worker.worker_id)},
            {"generation", common::json_value(worker.generation)});
        return true;
    }

    void ensure_pool(WorkerType type) {
        auto &pool = pool_for(type);
        if (!pool.empty()) {
            return;
        }

        const std::size_t count = type == WorkerType::Contour
            ? std::max<std::size_t>(config.workers.contour_worker_count, 1)
            : type == WorkerType::Nesting
                ? std::max<std::size_t>(config.workers.nesting_worker_count, 1)
                : std::max<std::size_t>(config.workers.projection_worker_count, 1);
        pool.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            auto worker = std::make_unique<WorkerInstance>();
            worker->type = type;
            worker->worker_id = static_cast<int>(index);
            std::string error;
            if (!start_worker(*worker, &error)) {
                common::log_json(common::logger_or_default("http"), spdlog::level::err,
                    {"msg", common::json_string("worker_start_failed")},
                    {"workerType", common::json_string(worker_type_name(type))},
                    {"workerId", common::json_value(worker->worker_id)},
                    {"reason", common::json_string(error)});
            }
            pool.push_back(std::move(worker));
        }
    }

    WorkerInstance *acquire_worker(WorkerType type, const std::string &task_id, std::chrono::milliseconds max_wait, std::string *error) {
        std::unique_lock<std::mutex> lock(mutex);
        ensure_pool(type);
        auto &pool = pool_for(type);

        const auto wait_start = std::chrono::steady_clock::now();
        const bool waited_for_slot = !has_available_slot(pool);
        const auto wait_timeout_ms = max_wait.count();
        if (waited_for_slot) {
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("worker_pool_wait_started")},
                {"workerType", common::json_string(worker_type_name(type))},
                {"taskId", common::json_string(task_id)},
                {"busySlots", common::json_value(busy_slots(pool))},
                {"totalSlots", common::json_value(pool.size())},
                {"waitTimeoutMs", common::json_value(wait_timeout_ms)});
        }

        const auto ready = [&]() {
            if (shutting_down) {
                return true;
            }
            return has_available_slot(pool);
        };
        if (max_wait.count() > 0) {
            const auto deadline = wait_start + max_wait;
            if (!cv.wait_until(lock, deadline, ready)) {
                const auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - wait_start).count();
                common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                    {"msg", common::json_string("worker_pool_wait_timed_out")},
                    {"workerType", common::json_string(worker_type_name(type))},
                    {"taskId", common::json_string(task_id)},
                    {"waitMs", common::json_value(wait_ms)},
                    {"waitTimeoutMs", common::json_value(wait_timeout_ms)},
                    {"busySlots", common::json_value(busy_slots(pool))},
                    {"totalSlots", common::json_value(pool.size())});
                if (error != nullptr) {
                    *error = "worker slot wait timed out";
                }
                return nullptr;
            }
        } else {
            cv.wait(lock, ready);
        }

        if (shutting_down) {
            if (error != nullptr) {
                *error = "worker pool is shutting down";
            }
            return nullptr;
        }

        for (auto &entry : pool) {
            if (entry == nullptr || entry->busy) {
                continue;
            }
            if (entry->process == nullptr) {
                std::string start_error;
                if (!start_worker(*entry, &start_error)) {
                    if (error != nullptr) {
                        *error = start_error;
                    }
                    return nullptr;
                }
            }
            entry->busy = true;
            entry->task_id = task_id;
            if (waited_for_slot) {
                const auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - wait_start).count();
                common::log_json(common::logger_or_default("http"), spdlog::level::info,
                    {"msg", common::json_string("worker_pool_wait_finished")},
                    {"workerType", common::json_string(worker_type_name(type))},
                    {"taskId", common::json_string(task_id)},
                    {"workerId", common::json_value(entry->worker_id)},
                    {"generation", common::json_value(entry->generation)},
                    {"waitMs", common::json_value(wait_ms)},
                    {"busySlots", common::json_value(busy_slots(pool))},
                    {"totalSlots", common::json_value(pool.size())});
            }
            return entry.get();
        }

        if (error != nullptr) {
            *error = "worker slot unavailable";
        }
        return nullptr;
    }

    void release_worker(WorkerInstance &worker, std::uint64_t expected_generation) {
        std::lock_guard<std::mutex> lock(mutex);
        if (worker.generation != expected_generation) {
            common::log_json(common::logger_or_default("http"), spdlog::level::info,
                {"msg", common::json_string("worker_release_generation_mismatch")},
                {"workerType", common::json_string(worker_type_name(worker.type))},
                {"workerId", common::json_value(worker.worker_id)},
                {"expectedGeneration", common::json_value(expected_generation)},
                {"currentGeneration", common::json_value(worker.generation)},
                {"currentTaskId", common::json_string(worker.task_id)});
            return;
        }
        worker.busy = false;
        worker.task_id.clear();
        cv.notify_all();
    }

    bool recycle_worker(WorkerInstance &worker, std::uint64_t expected_generation, const std::string &reason) {
        if (worker.generation != expected_generation) {
            return false;
        }
        const std::uint64_t previous_generation = worker.generation;
        const bool was_busy = worker.busy;
        const std::string task_id = worker.task_id;
        if (worker.process != nullptr) {
            TerminateProcess(worker.process, 1);
            WaitForSingleObject(worker.process, 5000);
        }
        close_worker_handles(worker);
        std::string error;
        if (!start_worker(worker, &error, was_busy, task_id)) {
            common::log_json(common::logger_or_default("http"), spdlog::level::err,
                {"msg", common::json_string("worker_restart_failed")},
                {"workerType", common::json_string(worker_type_name(worker.type))},
                {"workerId", common::json_value(worker.worker_id)},
                {"taskId", common::json_string(task_id)},
                {"previousGeneration", common::json_value(previous_generation)},
                {"reason", common::json_string(error)});
            return false;
        } else {
            common::log_json(common::logger_or_default("http"), spdlog::level::warn,
                {"msg", common::json_string("worker_restarted")},
                {"workerType", common::json_string(worker_type_name(worker.type))},
                {"workerId", common::json_value(worker.worker_id)},
                {"taskId", common::json_string(task_id)},
                {"previousGeneration", common::json_value(previous_generation)},
                {"generation", common::json_value(worker.generation)},
                {"wasBusy", common::json_value(was_busy)},
                {"reason", common::json_string(reason)});
            return true;
        }
    }

    bool send_block(WorkerInstance &worker, std::uint64_t expected_generation, HANDLE stdin_write, const std::string &block, std::string *error, bool *worker_recycled) {
        if (worker_recycled != nullptr) {
            *worker_recycled = false;
        }
        if (worker.generation != expected_generation) {
            if (error != nullptr) {
                *error = "worker slot was recycled";
            }
            return false;
        }
        if (stdin_write == nullptr || !write_pipe(stdin_write, block)) {
            const bool recycled = recycle_worker(worker, expected_generation, "pipe_write_failed");
            if (worker_recycled != nullptr) {
                *worker_recycled = recycled;
            }
            if (error != nullptr) {
                *error = "failed to write worker command";
            }
            return false;
        }
        return true;
    }

    bool wait_done(WorkerInstance &worker, std::uint64_t expected_generation, HANDLE process, HANDLE stdout_read, std::chrono::milliseconds timeout, int *exit_code, std::string *error, bool *worker_recycled) {
        if (worker_recycled != nullptr) {
            *worker_recycled = false;
        }
        // Skip non-done lines (e.g. log output leaked to stdout) until we find "done=<exit_code>"
        for (;;) {
            std::string response;
            if (!read_line_with_timeout(process, stdout_read, timeout, &response)) {
                const bool recycled = recycle_worker(worker, expected_generation, "response_timeout_or_pipe_closed");
                if (worker_recycled != nullptr) {
                    *worker_recycled = recycled;
                }
                if (error != nullptr) {
                    *error = "worker command timed out";
                }
                return false;
            }
            if (response.rfind("done=", 0) == 0) {
                *exit_code = std::atoi(response.substr(5).c_str());
                return true;
            }
            // Not a done line — likely log noise; skip and keep reading
        }
    }

    void shutdown_all() {
        std::lock_guard<std::mutex> lock(mutex);
        if (shutting_down) {
            return;
        }
        shutting_down = true;
        const auto shutdown_worker = [&](std::unique_ptr<WorkerInstance> &entry) {
            if (entry == nullptr || entry->process == nullptr) {
                return;
            }
            write_pipe(entry->stdin_write, "command=shutdown\n\n");
            WaitForSingleObject(entry->process, 3000);
            close_worker_handles(*entry);
        };
        for (auto &worker : contour_workers) {
            shutdown_worker(worker);
        }
        for (auto &worker : nesting_workers) {
            shutdown_worker(worker);
        }
        for (auto &worker : projection_workers) {
            shutdown_worker(worker);
        }
        cv.notify_all();
    }
#endif
};

ProcessPoolManager::ProcessPoolManager(const common::HttpServerConfig &config)
    : impl_(new Impl(config)) {}

ProcessPoolManager::~ProcessPoolManager() {
    if (impl_ == nullptr) {
        return;
    }
#ifdef _WIN32
    impl_->shutdown_all();
#endif
    delete impl_;
    impl_ = nullptr;
}

void ProcessPoolManager::warm_up() {
    if (impl_ == nullptr) {
        return;
    }
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ensure_pool(WorkerType::Contour);
    impl_->ensure_pool(WorkerType::Nesting);
    impl_->ensure_pool(WorkerType::Projection);
    common::log_json(common::logger_or_default("http"), spdlog::level::info,
        {"msg", common::json_string("worker_pool_warmed")},
        {"contourSlots", common::json_value(impl_->contour_workers.size())},
        {"nestingSlots", common::json_value(impl_->nesting_workers.size())},
        {"projectionSlots", common::json_value(impl_->projection_workers.size())});
#endif
}

bool ProcessPoolManager::run_contour_task(
    const contour::DxfAccessDescriptor &descriptor,
    std::string *contour_id,
    std::string *error) {
#ifndef _WIN32
    const auto worker_path = resolve_worker_path(WorkerType::Contour);
    if (worker_path.empty() || !std::filesystem::exists(worker_path)) {
        if (error != nullptr) {
            *error = "contour worker executable not found: " + worker_path.string();
        }
        return false;
    }

    const auto temp_dir = std::filesystem::temp_directory_path();
    const auto unique_stem = sanitize_filename_component(descriptor.task_id.empty() ? descriptor.morder_no : descriptor.task_id) +
        "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto output_path = temp_dir / ("contour-worker-output-" + unique_stem + ".txt");
    const auto error_path = temp_dir / ("contour-worker-error-" + unique_stem + ".txt");
    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(output_path, ignored);
        std::filesystem::remove(error_path, ignored);
    };

    std::vector<std::string> arguments = {
        worker_path.string(),
        "--output",
        output_path.string(),
        "--error-output",
        error_path.string(),
        std::string("kind=") + (descriptor.kind == contour::SourceKind::Url ? "url" : "local"),
        "location=" + descriptor.location,
        "task_id=" + descriptor.task_id,
        "request_hash=" + descriptor.request_hash,
        "morder_no=" + descriptor.morder_no,
        "max_bytes=" + std::to_string(descriptor.max_bytes),
        "download_timeout_seconds=" + std::to_string(descriptor.download_timeout_seconds),
    };
    if (descriptor.kind == contour::SourceKind::Url && !descriptor.authorized_url.empty()) {
        arguments.push_back("authorized_url=" + descriptor.authorized_url);
    }
    if (descriptor.kind == contour::SourceKind::LocalPath && !descriptor.canonical_path.empty()) {
        arguments.push_back("canonical_path=" + descriptor.canonical_path);
    }
    if (!descriptor.allowed_dxf_domains.empty()) {
        arguments.push_back("allowed_dxf_domains=" + join_allowed_domains(descriptor.allowed_dxf_domains));
    }

    int exit_code = -1;
    const auto timeout = std::chrono::milliseconds(
        static_cast<long long>(std::max<std::size_t>(descriptor.download_timeout_seconds, 1U) * 1000 +
        (descriptor.kind == contour::SourceKind::Url ? 1000ULL : 10000ULL)));
    if (!run_posix_process(worker_path, arguments, worker_path.parent_path(), timeout, &exit_code, error)) {
        cleanup();
        return false;
    }

    std::ifstream output(output_path, std::ios::binary);
    std::ifstream error_input(error_path, std::ios::binary);
    const std::string output_text((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
    const std::string error_text((std::istreambuf_iterator<char>(error_input)), std::istreambuf_iterator<char>());
    cleanup();

    if (exit_code != 0) {
        if (error != nullptr) {
            *error = trim_copy(error_text).empty() ? "contour worker process failed" : trim_copy(error_text);
        }
        return false;
    }

    const auto trimmed_output = trim_copy(output_text);
    if (trimmed_output.empty()) {
        if (error != nullptr) {
            *error = "empty contour worker response";
        }
        return false;
    }
    if (contour_id != nullptr) {
        *contour_id = trimmed_output;
    }
    return true;
#else
    const auto worker_wait_timeout = std::chrono::milliseconds(
        static_cast<long long>(std::max<std::size_t>(descriptor.download_timeout_seconds, 1U) * 1000 +
        (descriptor.kind == contour::SourceKind::Url ? 1000ULL : 10000ULL)));
    auto *worker = impl_->acquire_worker(WorkerType::Contour, descriptor.task_id, worker_wait_timeout, error);
    if (worker == nullptr) {
        return false;
    }
    std::uint64_t worker_generation = worker->generation;
    HANDLE worker_stdin = nullptr;
    HANDLE worker_process = nullptr;
    HANDLE worker_stdout = nullptr;
    auto close_call_handles = [&]() {
        if (worker_stdin != nullptr) {
            CloseHandle(worker_stdin);
            worker_stdin = nullptr;
        }
        if (worker_process != nullptr) {
            CloseHandle(worker_process);
            worker_process = nullptr;
        }
        if (worker_stdout != nullptr) {
            CloseHandle(worker_stdout);
            worker_stdout = nullptr;
        }
    };
    const auto duplicate_call_handles = [&](const char *duplicate_error) {
        close_call_handles();
        worker_stdin = duplicate_handle_for_call(worker->stdin_write);
        worker_process = duplicate_handle_for_call(worker->process);
        worker_stdout = duplicate_handle_for_call(worker->stdout_read);
        if (worker_stdin == nullptr || worker_process == nullptr || worker_stdout == nullptr) {
            close_call_handles();
            if (error != nullptr) {
                *error = duplicate_error;
            }
            return false;
        }
        return true;
    };
    if (!duplicate_call_handles("failed to duplicate contour worker handles")) {
        impl_->release_worker(*worker, worker_generation);
        return false;
    }

    const auto temp_dir = std::filesystem::temp_directory_path();
    const auto unique_stem = sanitize_filename_component(descriptor.task_id.empty() ? descriptor.morder_no : descriptor.task_id) +
        "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto output_path = temp_dir / ("contour-worker-output-" + unique_stem + ".txt");
    const auto error_path = temp_dir / ("contour-worker-error-" + unique_stem + ".txt");
    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(output_path, ignored);
        std::filesystem::remove(error_path, ignored);
    };

    std::ostringstream command;
    command << "command=task\n";
    command << "output_path=" << output_path.string() << "\n";
    command << "error_output_path=" << error_path.string() << "\n";
    command << "kind=" << (descriptor.kind == contour::SourceKind::Url ? "url" : "local") << "\n";
    command << "location=" << descriptor.location << "\n";
    command << "task_id=" << descriptor.task_id << "\n";
    command << "request_hash=" << descriptor.request_hash << "\n";
    command << "morder_no=" << descriptor.morder_no << "\n";
    command << "max_bytes=" << descriptor.max_bytes << "\n";
    command << "download_timeout_seconds=" << descriptor.download_timeout_seconds << "\n";
    if (!descriptor.authorized_url.empty()) {
        command << "authorized_url=" << descriptor.authorized_url << "\n";
    }
    if (!descriptor.canonical_path.empty()) {
        command << "canonical_path=" << descriptor.canonical_path << "\n";
    }
    if (!descriptor.allowed_dxf_domains.empty()) {
        command << "allowed_dxf_domains=" << join_allowed_domains(descriptor.allowed_dxf_domains) << "\n";
    }
    command << "\n";

    bool ok = false;
    do {
        bool send_recycled_worker = false;
        if (!impl_->send_block(*worker, worker_generation, worker_stdin, command.str(), error, &send_recycled_worker)) {
            if (send_recycled_worker && worker->generation != worker_generation) {
                worker_generation = worker->generation;
                bool retry_recycled_worker = false;
                if (!duplicate_call_handles("failed to duplicate contour worker handles") ||
                    !impl_->send_block(*worker, worker_generation, worker_stdin, command.str(), error, &retry_recycled_worker)) {
                    if (retry_recycled_worker && worker->generation != worker_generation) {
                        worker_generation = worker->generation;
                    }
                    break;
                }
            } else {
                break;
            }
        }

        int exit_code = -1;
        const auto timeout = std::chrono::milliseconds(
            static_cast<long long>(std::max<std::size_t>(descriptor.download_timeout_seconds, 1U) * 1000 +
            (descriptor.kind == contour::SourceKind::Url ? 1000ULL : 10000ULL)));
        bool worker_recycled = false;
        if (!impl_->wait_done(*worker, worker_generation, worker_process, worker_stdout, timeout, &exit_code, error, &worker_recycled)) {
            if (worker_recycled) {
                worker_generation = worker->generation;
            }
            break;
        }

        std::ifstream output(output_path, std::ios::binary);
        std::ifstream error_input(error_path, std::ios::binary);
        const std::string output_text((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
        const std::string error_text((std::istreambuf_iterator<char>(error_input)), std::istreambuf_iterator<char>());

        if (exit_code != 0) {
            if (error != nullptr) {
                *error = trim_copy(error_text).empty() ? "contour worker process failed" : trim_copy(error_text);
            }
            break;
        }

        const auto trimmed_output = trim_copy(output_text);
        if (trimmed_output.empty()) {
            if (error != nullptr) {
                *error = "empty contour worker response";
            }
            break;
        }
        if (contour_id != nullptr) {
            *contour_id = trimmed_output;
        }
        ok = true;
    } while (false);

    cleanup();
    close_call_handles();
    impl_->release_worker(*worker, worker_generation);
    return ok;
#endif
}

bool ProcessPoolManager::run_nesting_task(
    const std::string &task_id,
    int timeout_seconds,
    const std::string &input_text,
    std::string *serialized_result,
    std::string *error) {
#ifndef _WIN32
    const auto worker_path = resolve_worker_path(WorkerType::Nesting);
    if (worker_path.empty() || !std::filesystem::exists(worker_path)) {
        if (error != nullptr) {
            *error = "nesting worker executable not found: " + worker_path.string();
        }
        return false;
    }

    const auto temp_dir = std::filesystem::temp_directory_path();
    const auto unique_stem = sanitize_filename_component(task_id) +
        "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto input_path = temp_dir / ("nesting-worker-input-" + unique_stem + ".txt");
    const auto output_path = temp_dir / ("nesting-worker-output-" + unique_stem + ".json");
    const auto error_path = temp_dir / ("nesting-worker-error-" + unique_stem + ".txt");
    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(input_path, ignored);
        std::filesystem::remove(output_path, ignored);
        std::filesystem::remove(error_path, ignored);
    };

    {
        std::ofstream input(input_path, std::ios::binary | std::ios::trunc);
        if (!input) {
            cleanup();
            if (error != nullptr) {
                *error = "unable to create nesting worker input file";
            }
            return false;
        }
        input << input_text;
    }

    const std::vector<std::string> arguments = {
        worker_path.string(),
        "--json",
        "--output",
        output_path.string(),
        "--error-output",
        error_path.string(),
        input_path.string(),
    };

    int exit_code = -1;
    const auto timeout = std::chrono::milliseconds(static_cast<long long>(std::max(timeout_seconds, 1) * 1000 + 5000));
    if (!run_posix_process(worker_path, arguments, worker_path.parent_path(), timeout, &exit_code, error)) {
        cleanup();
        return false;
    }

    std::ifstream output(output_path, std::ios::binary);
    std::ifstream error_input(error_path, std::ios::binary);
    const std::string output_text((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
    const std::string error_text((std::istreambuf_iterator<char>(error_input)), std::istreambuf_iterator<char>());
    const auto trimmed_output = trim_copy(output_text);
    const auto trimmed_error = trim_copy(error_text);
    cleanup();

    if (trimmed_output.empty()) {
        if (error != nullptr) {
            if (!trimmed_error.empty()) {
                *error = trimmed_error;
            } else if (exit_code == 0) {
                *error = "nesting worker produced no result";
            } else {
                *error = "nesting worker process failed";
            }
        }
        return false;
    }

    if (serialized_result != nullptr) {
        *serialized_result = output_text;
    }
    return true;
#else
    const auto worker_wait_timeout = std::chrono::milliseconds(static_cast<long long>(std::max(timeout_seconds, 1) * 1000 + 5000));
    auto *worker = impl_->acquire_worker(WorkerType::Nesting, task_id, worker_wait_timeout, error);
    if (worker == nullptr) {
        return false;
    }
    std::uint64_t worker_generation = worker->generation;
    HANDLE worker_stdin = nullptr;
    HANDLE worker_process = nullptr;
    HANDLE worker_stdout = nullptr;
    auto close_call_handles = [&]() {
        if (worker_stdin != nullptr) {
            CloseHandle(worker_stdin);
            worker_stdin = nullptr;
        }
        if (worker_process != nullptr) {
            CloseHandle(worker_process);
            worker_process = nullptr;
        }
        if (worker_stdout != nullptr) {
            CloseHandle(worker_stdout);
            worker_stdout = nullptr;
        }
    };
    const auto duplicate_call_handles = [&](const char *duplicate_error) {
        close_call_handles();
        worker_stdin = duplicate_handle_for_call(worker->stdin_write);
        worker_process = duplicate_handle_for_call(worker->process);
        worker_stdout = duplicate_handle_for_call(worker->stdout_read);
        if (worker_stdin == nullptr || worker_process == nullptr || worker_stdout == nullptr) {
            close_call_handles();
            if (error != nullptr) {
                *error = duplicate_error;
            }
            return false;
        }
        return true;
    };
    if (!duplicate_call_handles("failed to duplicate nesting worker handles")) {
        impl_->release_worker(*worker, worker_generation);
        return false;
    }

    const auto temp_dir = std::filesystem::temp_directory_path();
    const auto unique_stem = sanitize_filename_component(task_id) +
        "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto input_path = temp_dir / ("nesting-worker-input-" + unique_stem + ".txt");
    const auto output_path = temp_dir / ("nesting-worker-output-" + unique_stem + ".json");
    const auto error_path = temp_dir / ("nesting-worker-error-" + unique_stem + ".txt");
    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(input_path, ignored);
        std::filesystem::remove(output_path, ignored);
        std::filesystem::remove(error_path, ignored);
    };

    {
        std::ofstream input(input_path, std::ios::binary | std::ios::trunc);
        if (!input) {
            cleanup();
            impl_->release_worker(*worker, worker_generation);
            if (error != nullptr) {
                *error = "unable to create nesting worker input file";
            }
            return false;
        }
        input << input_text;
    }

    std::ostringstream command;
    command << "command=task\n";
    command << "input_path=" << input_path.string() << "\n";
    command << "output_path=" << output_path.string() << "\n";
    command << "error_output_path=" << error_path.string() << "\n";
    command << "emit_json=1\n\n";

    bool ok = false;
    do {
        bool send_recycled_worker = false;
        if (!impl_->send_block(*worker, worker_generation, worker_stdin, command.str(), error, &send_recycled_worker)) {
            if (send_recycled_worker && worker->generation != worker_generation) {
                worker_generation = worker->generation;
                bool retry_recycled_worker = false;
                if (!duplicate_call_handles("failed to duplicate nesting worker handles") ||
                    !impl_->send_block(*worker, worker_generation, worker_stdin, command.str(), error, &retry_recycled_worker)) {
                    if (retry_recycled_worker && worker->generation != worker_generation) {
                        worker_generation = worker->generation;
                    }
                    break;
                }
            } else {
                break;
            }
        }

        int exit_code = -1;
        const auto timeout = std::chrono::milliseconds(static_cast<long long>(std::max(timeout_seconds, 1) * 1000 + 5000));
        bool worker_recycled = false;
        if (!impl_->wait_done(*worker, worker_generation, worker_process, worker_stdout, timeout, &exit_code, error, &worker_recycled)) {
            if (worker_recycled) {
                worker_generation = worker->generation;
            }
            break;
        }

        std::ifstream output(output_path, std::ios::binary);
        std::ifstream error_input(error_path, std::ios::binary);
        const std::string output_text((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
        const std::string error_text((std::istreambuf_iterator<char>(error_input)), std::istreambuf_iterator<char>());
        const auto trimmed_output = trim_copy(output_text);
        const auto trimmed_error = trim_copy(error_text);

        if (trimmed_output.empty()) {
            if (error != nullptr) {
                if (!trimmed_error.empty()) {
                    *error = trimmed_error;
                } else if (exit_code == 0) {
                    *error = "nesting worker produced no result";
                } else {
                    *error = "nesting worker process failed";
                }
            }
            break;
        }

        if (serialized_result != nullptr) {
            *serialized_result = output_text;
        }
        ok = true;
    } while (false);

    cleanup();
    close_call_handles();
    impl_->release_worker(*worker, worker_generation);
    return ok;
#endif
}

bool ProcessPoolManager::run_projection_task(
    const std::string &task_id,
    int timeout_seconds,
    const std::string &input_text,
    std::string *serialized_result,
    std::string *error) {
#ifndef _WIN32
    const auto worker_path = resolve_worker_path(WorkerType::Projection);
    if (worker_path.empty() || !std::filesystem::exists(worker_path)) {
        if (error != nullptr) {
            *error = "projection worker executable not found: " + worker_path.string();
        }
        return false;
    }

    const auto temp_dir = std::filesystem::temp_directory_path();
    const auto unique_stem = sanitize_filename_component(task_id) +
        "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto input_path = temp_dir / ("projection-worker-input-" + unique_stem + ".json");
    const auto output_path = temp_dir / ("projection-worker-output-" + unique_stem + ".json");
    const auto error_path = temp_dir / ("projection-worker-error-" + unique_stem + ".txt");
    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(input_path, ignored);
        std::filesystem::remove(output_path, ignored);
        std::filesystem::remove(error_path, ignored);
    };

    {
        std::ofstream input(input_path, std::ios::binary | std::ios::trunc);
        if (!input) {
            cleanup();
            if (error != nullptr) {
                *error = "unable to create projection worker input file";
            }
            return false;
        }
        input << input_text;
    }

    const std::vector<std::string> arguments = {
        worker_path.string(),
        "--json",
        "--output",
        output_path.string(),
        "--error-output",
        error_path.string(),
        input_path.string(),
    };

    int exit_code = -1;
    const auto timeout = std::chrono::milliseconds(static_cast<long long>(std::max(timeout_seconds, 1) * 1000 + 10000));
    if (!run_posix_process(worker_path, arguments, worker_path.parent_path(), timeout, &exit_code, error)) {
        cleanup();
        return false;
    }

    std::ifstream output(output_path, std::ios::binary);
    std::ifstream error_input(error_path, std::ios::binary);
    const std::string output_text((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
    const std::string error_text((std::istreambuf_iterator<char>(error_input)), std::istreambuf_iterator<char>());
    const auto trimmed_output = trim_copy(output_text);
    const auto trimmed_error = trim_copy(error_text);
    cleanup();

    if (trimmed_output.empty()) {
        if (error != nullptr) {
            if (!trimmed_error.empty()) {
                *error = trimmed_error;
            } else if (exit_code == 0) {
                *error = "projection worker produced no result";
            } else {
                *error = "projection worker process failed";
            }
        }
        return false;
    }

    if (serialized_result != nullptr) {
        *serialized_result = output_text;
    }
    return true;
#else
    const auto worker_wait_timeout = std::chrono::milliseconds(static_cast<long long>(std::max(timeout_seconds, 1) * 1000 + 10000));
    auto *worker = impl_->acquire_worker(WorkerType::Projection, task_id, worker_wait_timeout, error);
    if (worker == nullptr) {
        return false;
    }
    std::uint64_t worker_generation = worker->generation;
    HANDLE worker_stdin = nullptr;
    HANDLE worker_process = nullptr;
    HANDLE worker_stdout = nullptr;
    auto close_call_handles = [&]() {
        if (worker_stdin != nullptr) {
            CloseHandle(worker_stdin);
            worker_stdin = nullptr;
        }
        if (worker_process != nullptr) {
            CloseHandle(worker_process);
            worker_process = nullptr;
        }
        if (worker_stdout != nullptr) {
            CloseHandle(worker_stdout);
            worker_stdout = nullptr;
        }
    };
    const auto duplicate_call_handles = [&](const char *duplicate_error) {
        close_call_handles();
        worker_stdin = duplicate_handle_for_call(worker->stdin_write);
        worker_process = duplicate_handle_for_call(worker->process);
        worker_stdout = duplicate_handle_for_call(worker->stdout_read);
        if (worker_stdin == nullptr || worker_process == nullptr || worker_stdout == nullptr) {
            close_call_handles();
            if (error != nullptr) {
                *error = duplicate_error;
            }
            return false;
        }
        return true;
    };
    if (!duplicate_call_handles("failed to duplicate projection worker handles")) {
        impl_->release_worker(*worker, worker_generation);
        return false;
    }

    const auto temp_dir = std::filesystem::temp_directory_path();
    const auto unique_stem = sanitize_filename_component(task_id) +
        "-" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto input_path = temp_dir / ("projection-worker-input-" + unique_stem + ".json");
    const auto output_path = temp_dir / ("projection-worker-output-" + unique_stem + ".json");
    const auto error_path = temp_dir / ("projection-worker-error-" + unique_stem + ".txt");
    auto cleanup = [&]() {
        std::error_code ignored;
        std::filesystem::remove(input_path, ignored);
        std::filesystem::remove(output_path, ignored);
        std::filesystem::remove(error_path, ignored);
    };

    {
        std::ofstream input(input_path, std::ios::binary | std::ios::trunc);
        if (!input) {
            cleanup();
            impl_->release_worker(*worker, worker_generation);
            if (error != nullptr) {
                *error = "unable to create projection worker input file";
            }
            return false;
        }
        input << input_text;
    }

    std::ostringstream command;
    command << "command=task\n";
    command << "input_path=" << input_path.string() << "\n";
    command << "output_path=" << output_path.string() << "\n";
    command << "error_output_path=" << error_path.string() << "\n";
    command << "emit_json=1\n\n";

    bool ok = false;
    do {
        bool send_recycled_worker = false;
        if (!impl_->send_block(*worker, worker_generation, worker_stdin, command.str(), error, &send_recycled_worker)) {
            if (send_recycled_worker && worker->generation != worker_generation) {
                worker_generation = worker->generation;
                bool retry_recycled_worker = false;
                if (!duplicate_call_handles("failed to duplicate projection worker handles") ||
                    !impl_->send_block(*worker, worker_generation, worker_stdin, command.str(), error, &retry_recycled_worker)) {
                    if (retry_recycled_worker && worker->generation != worker_generation) {
                        worker_generation = worker->generation;
                    }
                    break;
                }
            } else {
                break;
            }
        }

        int exit_code = -1;
        bool worker_recycled = false;
        if (!impl_->wait_done(*worker, worker_generation, worker_process, worker_stdout, worker_wait_timeout, &exit_code, error, &worker_recycled)) {
            if (worker_recycled) {
                worker_generation = worker->generation;
            }
            break;
        }

        std::ifstream output(output_path, std::ios::binary);
        std::ifstream error_input(error_path, std::ios::binary);
        const std::string output_text((std::istreambuf_iterator<char>(output)), std::istreambuf_iterator<char>());
        const std::string error_text((std::istreambuf_iterator<char>(error_input)), std::istreambuf_iterator<char>());
        const auto trimmed_output = trim_copy(output_text);
        const auto trimmed_error = trim_copy(error_text);

        if (trimmed_output.empty()) {
            if (error != nullptr) {
                if (!trimmed_error.empty()) {
                    *error = trimmed_error;
                } else if (exit_code == 0) {
                    *error = "projection worker produced no result";
                } else {
                    *error = "projection worker process failed";
                }
            }
            break;
        }

        if (serialized_result != nullptr) {
            *serialized_result = output_text;
        }
        ok = true;
    } while (false);

    cleanup();
    close_call_handles();
    impl_->release_worker(*worker, worker_generation);
    return ok;
#endif
}

void ProcessPoolManager::cancel_task(const std::string &task_id) {
    if (impl_ == nullptr) {
        return;
    }
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto cancel_in_pool = [&](std::vector<std::unique_ptr<Impl::WorkerInstance>> &pool) {
        for (auto &entry : pool) {
            if (entry == nullptr || !entry->busy || entry->task_id != task_id) {
                continue;
            }
            entry->busy = false;
            entry->task_id.clear();
            impl_->recycle_worker(*entry, entry->generation, "task_cancelled");
        }
    };
    cancel_in_pool(impl_->contour_workers);
    cancel_in_pool(impl_->nesting_workers);
    cancel_in_pool(impl_->projection_workers);
    impl_->cv.notify_all();
#else
    (void)task_id;
#endif
}

std::size_t ProcessPoolManager::contour_total_slots() const {
    return impl_ == nullptr ? 0U : std::max<std::size_t>(impl_->config.workers.contour_worker_count, 1U);
}

std::size_t ProcessPoolManager::nesting_total_slots() const {
    return impl_ == nullptr ? 0U : std::max<std::size_t>(impl_->config.workers.nesting_worker_count, 1U);
}

std::size_t ProcessPoolManager::projection_total_slots() const {
    return impl_ == nullptr ? 0U : std::max<std::size_t>(impl_->config.workers.projection_worker_count, 1U);
}

}  // namespace http
