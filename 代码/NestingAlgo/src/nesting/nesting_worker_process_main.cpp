#include "nesting_worker_main.h"
#include "../common/core/business_result_json.h"

#include "../common/logging.h"

#include <algorithm>
#include <cstdlib>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <set>
#include <vector>

namespace {

using Json = nlohmann::ordered_json;

bool write_optional_output(const std::filesystem::path &path, const std::string &text, std::string *error) {
    if (path.empty()) {
        return true;
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        if (error != nullptr) {
            *error = "failed to open output file: " + path.string();
        }
        return false;
    }
    output << text;
    return true;
}

struct WorkerOptions {
    bool emit_json = false;
    std::filesystem::path input_path;
    std::filesystem::path output_path;
    std::filesystem::path error_output_path;
};

struct TestHookOptions {
    int sleep_ms = 0;
    std::filesystem::path marker_path;
};

std::string trim(const std::string &text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

std::vector<std::string> split(const std::string &text, char delimiter) {
    std::vector<std::string> parts;
    std::string current;
    for (const auto ch : text) {
        if (ch == delimiter) {
            parts.push_back(trim(current));
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    parts.push_back(trim(current));
    return parts;
}

std::vector<std::string> split_pipe(const std::string &text) {
    if (text.empty()) {
        return {};
    }
    return split(text, '|');
}

bool parse_double(const std::string &text, double *value) {
    if (text.empty()) {
        return false;
    }
    char *end = nullptr;
    const auto parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    *value = parsed;
    return true;
}

bool parse_int(const std::string &text, int *value) {
    if (text.empty()) {
        return false;
    }
    char *end = nullptr;
    const auto parsed = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') {
        return false;
    }
    *value = static_cast<int>(parsed);
    return true;
}

std::string read_all(std::istream &input) {
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

Json serialize_string_array(const std::vector<std::string> &values) {
    Json array = Json::array();
    for (const auto &value : values) {
        array.push_back(value);
    }
    return array;
}

Json serialize_blank_allowance_json(const nesting::BlankAllowance &blank_allowance) {
    return Json{{"x", blank_allowance.x}, {"y", blank_allowance.y}};
}

Json serialize_sheet_spec_json(const nesting::SheetSpec &sheet) {
    return Json{{"sheetId", sheet.sheetId},
        {"sizeType", sheet.sizeType},
        {"utilization", sheet.utilization},
        {"partSpacing", sheet.partSpacing},
        {"width", sheet.width},
        {"height", sheet.height},
        {"thickness", sheet.thickness},
        {"material", sheet.material},
        {"marginTop", sheet.marginTop},
        {"marginBottom", sheet.marginBottom},
        {"marginLeft", sheet.marginLeft},
        {"marginRight", sheet.marginRight}};
}

Json serialize_placement_json(const nesting::PlacementRuntime &placement) {
    return Json{{"placementId", placement.placementId},
        {"instanceId", placement.instanceId},
        {"morderNo", placement.morder_no},
        {"morder_no", placement.morder_no},
        {"model", placement.model},
        {"contour_id", placement.contour_id},
        {"sheetId", placement.sheetId},
        {"sheetSeqNo", placement.sheetSeqNo},
        {"x", placement.x},
        {"y", placement.y},
        {"rotationDeg", placement.rotationDeg},
        {"rotatedWidth", placement.rotatedWidth},
        {"rotatedHeight", placement.rotatedHeight},
        {"area", placement.area},
        {"netArea", placement.netArea},
        {"placedInsideHole", placement.placedInsideHole},
        {"parentPlacementId", placement.parentPlacementId},
        {"holePath", placement.holePath},
        {"blankAllowance", serialize_blank_allowance_json(placement.blankAllowance)},
        {"frontToolList", serialize_string_array(placement.frontToolList)},
        {"backToolList", serialize_string_array(placement.backToolList)}};
}

Json serialize_unplaced_instance_json(const nesting::PartInstance &instance) {
    return Json{{"instanceId", instance.instanceId},
        {"morderNo", instance.morder_no},
        {"morder_no", instance.morder_no},
        {"model", instance.model},
        {"contour_id", instance.contour_id},
        {"instanceSeq", instance.instanceSeq},
        {"blankAllowance", serialize_blank_allowance_json(instance.blankAllowance)},
        {"frontToolList", serialize_string_array(instance.frontToolList)},
        {"backToolList", serialize_string_array(instance.backToolList)}};
}

Json serialize_sheet_runtime_json(const nesting::SheetRuntime &sheet) {
    Json sheet_json = Json::object();
    sheet_json["sheetId"] = sheet.sheetId;
    sheet_json["seqNo"] = sheet.seqNo;
    sheet_json["sizeType"] = sheet.spec.sizeType;
    sheet_json["spec"] = serialize_sheet_spec_json(sheet.spec);
    Json placements = Json::array();
    for (const auto &placement : sheet.placements) {
        placements.push_back(serialize_placement_json(placement));
    }
    sheet_json["placements"] = std::move(placements);
    Json total_tools = Json::array();
    for (const auto &tool : sheet.totalFrontToolList) {
        total_tools.push_back(tool);
    }
    for (const auto &tool : sheet.totalBackToolList) {
        if (std::find(total_tools.begin(), total_tools.end(), tool) == total_tools.end()) {
            total_tools.push_back(tool);
        }
    }
    sheet_json["pbTotalToolList"] = std::move(total_tools);
    sheet_json["grossAreaUsed"] = sheet.grossAreaUsed;
    sheet_json["netAreaUsed"] = sheet.netAreaUsed;
    return sheet_json;
}

Json serialize_placement_plan_json(const nesting::PlacementPlan &plan) {
    Json json = Json::object();
    Json sheets = Json::array();
    for (const auto &sheet : plan.sheets) {
        sheets.push_back(serialize_sheet_runtime_json(sheet));
    }
    json["sheets"] = std::move(sheets);

    Json unplaced = Json::array();
    for (const auto &instance : plan.unplacedInstances) {
        unplaced.push_back(serialize_unplaced_instance_json(instance));
    }
    json["unplacedInstances"] = std::move(unplaced);
    return json;
}

Json serialize_nesting_plan_wrapper_json(
    const std::string &task_id,
    double nesting_duration_seconds,
    const nesting::PlacementPlan &plan,
    int trimming_applied) {
    Json json = Json::object();
    json["taskId"] = task_id;
    json["status"] = "ok";
    json["taskStatus"] = "SUCCESS";
    json["trimmingApplied"] = trimming_applied;
    json["nestingDuration"] = nesting_duration_seconds;
    json["placementPlan"] = serialize_placement_plan_json(plan);
    return json;
}

bool parse_input(
    std::istream &input,
    nesting::TaskContext *context,
    std::string *error,
    TestHookOptions *test_hook = nullptr) {
    nesting::NormalizedRequest request;
    std::string requestHash;
    std::string contourCacheDir;
    bool enableHoleNesting = false;
    bool enableHoleNestingSpecified = false;
    std::unordered_map<std::string, std::string> orderContourMap;
    std::unordered_map<std::string, nesting::FailureDetail> prefailed;

    const auto text = read_all(input);
    if (text.empty()) {
        if (error != nullptr) {
            *error = "empty worker input";
        }
        return false;
    }

    std::istringstream lines(text);
    std::string rawLine;
    while (std::getline(lines, rawLine)) {
        const auto line = trim(rawLine);
        if (line.empty()) {
            continue;
        }
        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));

        if (key == "task_id") {
            request.taskId = value;
        } else if (key == "request_hash") {
            requestHash = value;
        } else if (key == "trigger_type") {
            request.triggerType = value;
        } else if (key == "timeout_seconds") {
            parse_int(value, &request.timeoutSeconds);
        } else if (key == "trimming") {
            parse_int(value, &request.trimming);
        } else if (key == "trimming_gap") {
            parse_double(value, &request.trimmingGap);
        } else if (key == "trimming_min_width") {
            parse_double(value, &request.trimmingMinWidth);
        } else if (key == "trimming_min_length") {
            parse_double(value, &request.trimmingMinLength);
        } else if (key == "min_utilization_rate") {
            parse_double(value, &request.minUtilizationRate);
        } else if (key == "part_gap") {
            parse_double(value, &request.partGap);
        } else if (key == "sheet") {
            const auto fields = split(value, ',');
            if (fields.size() != 12) {
                continue;
            }
            nesting::SheetSpec spec;
            spec.sheetId = fields[0];
            spec.sizeType = fields[1];
            parse_double(fields[2], &spec.utilization);
            parse_double(fields[3], &spec.partSpacing);
            parse_double(fields[4], &spec.width);
            parse_double(fields[5], &spec.height);
            parse_double(fields[6], &spec.thickness);
            spec.material = fields[7];
            parse_double(fields[8], &spec.marginTop);
            parse_double(fields[9], &spec.marginBottom);
            parse_double(fields[10], &spec.marginLeft);
            parse_double(fields[11], &spec.marginRight);
            request.sheets.push_back(std::move(spec));
        } else if (key == "order") {
            const auto fields = split(value, ',');
            if (fields.size() != 8) {
                continue;
            }
            nesting::ProductionOrderInput order;
            order.morder_no = fields[0];
            order.model = fields[1];
            parse_int(fields[2], &order.quantity);
            parse_double(fields[3], &order.blankAllowance.x);
            parse_double(fields[4], &order.blankAllowance.y);
            order.frontToolList = split_pipe(fields[5]);
            order.backToolList = split_pipe(fields[6]);
            order.contour_id = fields[7];
            request.productionOrders.push_back(order);
            if (!order.contour_id.empty()) {
                orderContourMap[order.morder_no] = order.contour_id;
            }
        } else if (key == "prefailed") {
            const auto fields = split(value, ',');
            if (fields.size() < 3) {
                continue;
            }
            std::string message = fields[2];
            for (std::size_t index = 3; index < fields.size(); ++index) {
                message += ',';
                message += fields[index];
            }
            prefailed[fields[0]] = nesting::FailureDetail{fields[1], std::move(message)};
        } else if (key == "test_hook_sleep_ms") {
            if (test_hook != nullptr) {
                parse_int(value, &test_hook->sleep_ms);
            }
        } else if (key == "test_hook_marker_path") {
            if (test_hook != nullptr) {
                test_hook->marker_path = value;
            }
        } else if (key == "contour_cache_dir") {
            contourCacheDir = value;
        } else if (key == "enable_hole_nesting") {
            enableHoleNestingSpecified = true;
            enableHoleNesting = (value == "1" || value == "true");
        }
    }

    if (request.taskId.empty() || request.sheets.empty()) {
        if (error != nullptr) {
            *error = "missing required worker fields";
        }
        return false;
    }

    *context = nesting::build_task_context(std::move(request), std::move(orderContourMap), std::move(prefailed));
    context->requestHash = std::move(requestHash);
    context->contourCacheDir = std::move(contourCacheDir);
    if (enableHoleNestingSpecified) {
        context->enableHoleNesting = enableHoleNesting;
    }
    return true;
}

WorkerOptions parse_options(int argc, char **argv) {
    WorkerOptions options;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--json") {
            options.emit_json = true;
            continue;
        }
        if (argument == "--output") {
            if (index + 1 < argc) {
                options.output_path = argv[++index];
            }
            continue;
        }
        if (argument == "--error-output") {
            if (index + 1 < argc) {
                options.error_output_path = argv[++index];
            }
            continue;
        }
        options.input_path = argument;
    }
    return options;
}

bool parse_persistent_block(const std::vector<std::string> &lines, WorkerOptions *options, bool *shutdown_requested) {
    *options = WorkerOptions{};
    *shutdown_requested = false;
    for (const auto &raw_line : lines) {
        const auto line = trim(raw_line);
        if (line.empty()) {
            continue;
        }
        const auto separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }
        const auto key = trim(line.substr(0, separator));
        const auto value = trim(line.substr(separator + 1));
        if (key == "command") {
            if (value == "shutdown") {
                *shutdown_requested = true;
                return true;
            }
        } else if (key == "emit_json") {
            options->emit_json = (value == "1" || value == "true");
        } else if (key == "input_path") {
            options->input_path = value;
        } else if (key == "output_path") {
            options->output_path = value;
        } else if (key == "error_output_path") {
            options->error_output_path = value;
        }
    }
    return true;
}

int run_single_task(const WorkerOptions &options) {
    std::string input_path = options.input_path.string();
    try {
        std::string input_text;
        if (!options.input_path.empty()) {
            std::ifstream input(options.input_path, std::ios::binary);
            if (!input) {
                const std::string message = "unable to open worker input file\n";
                std::cerr << message;
                common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                    {"msg", common::json_string("nesting_worker_input_open_failed")},
                    {"inputPath", common::json_string(input_path)},
                    {"path", common::json_string(options.input_path.string())});
                std::string output_error;
                write_optional_output(options.error_output_path, message, &output_error);
                return 1;
            }
            input_text = read_all(input);
        } else {
            input_text = read_all(std::cin);
        }

        std::istringstream input_stream(input_text);
        nesting::TaskContext context;
        TestHookOptions test_hook;
        std::string error;
        if (!parse_input(input_stream, &context, &error, &test_hook)) {
            const std::string message = error + '\n' + "usage: nesting_worker [input_file]\n";
            std::cerr << message;
            common::log_json(common::logger_or_default("nesting"), spdlog::level::err,
                {"msg", common::json_string("nesting_worker_input_parse_failed")},
                {"inputPath", common::json_string(input_path)},
                {"reason", common::json_string(error)});
            std::string output_error;
            write_optional_output(options.error_output_path, message, &output_error);
            return 1;
        }
        context.sourcePath = input_path;

        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("nesting_worker_starting")},
            {"taskId", common::json_string(context.taskId)},
            {"inputPath", common::json_string(context.sourcePath)},
            {"orderCount", common::json_value(context.orderContexts.size())},
            {"sheetCount", common::json_value(context.sheetSpecs.size())});
        if (test_hook.sleep_ms > 0) {
            if (!test_hook.marker_path.empty()) {
                std::string marker_error;
                if (!write_optional_output(test_hook.marker_path, context.taskId + "\n", &marker_error)) {
                    std::cerr << marker_error << '\n';
                    write_optional_output(options.error_output_path, marker_error + '\n', nullptr);
                    return 1;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(test_hook.sleep_ms));
        }
        nesting::PlacementPlan capturedPlan;
        const auto result = nesting::run_nesting_worker(context, &capturedPlan);
        if (options.emit_json) {
            const auto serialized = result.taskStatus == "SUCCESS"
                ? serialize_nesting_plan_wrapper_json(context.taskId, result.nestingDuration, capturedPlan, result.trimmingApplied).dump()
                : nesting::serialize_business_result_json(result, &capturedPlan);
            if (!options.output_path.empty()) {
                std::string output_error;
                if (!write_optional_output(options.output_path, serialized, &output_error)) {
                    std::cerr << output_error << '\n';
                    write_optional_output(options.error_output_path, output_error + '\n', nullptr);
                    return 1;
                }
            } else {
                std::cout << serialized << '\n';
            }
        } else {
            std::ostringstream plain;
            plain << "task_status=" << result.taskStatus << '\n';
            plain << "placed=" << result.placedPartCount << '\n';
            plain << "unplaced=" << result.unplacedPartCount << '\n';
            plain << "sheet_count=" << result.sheets.size() << '\n';
            plain << "gross_utilization=" << result.grossUtilizationRate << '\n';
            if (!options.output_path.empty()) {
                write_optional_output(options.output_path, plain.str(), nullptr);
            } else {
                std::cout << plain.str();
            }
        }
        common::log_json(common::logger_or_default("nesting"), spdlog::level::info,
            {"msg", common::json_string("nesting_worker_finished")},
            {"taskId", common::json_string(result.taskId)},
            {"inputPath", common::json_string(context.sourcePath)},
            {"status", common::json_string(result.taskStatus)},
            {"placed", common::json_value(result.placedPartCount)},
            {"unplaced", common::json_value(result.unplacedPartCount)});
        return 0;
    } catch (const std::exception &ex) {
        const std::string message = std::string("nesting_worker fatal exception: ") + ex.what() + '\n';
        std::cerr << message;
        common::log_json(common::logger_or_default("nesting"), spdlog::level::critical,
            {"msg", common::json_string("nesting_worker_process_exception")},
            {"inputPath", common::json_string(input_path)},
            {"reason", common::json_string(ex.what())});
        write_optional_output(options.error_output_path, message, nullptr);
        return 2;
    } catch (...) {
        const std::string message = "nesting_worker fatal exception: non-std exception\n";
        std::cerr << message;
        common::log_json(common::logger_or_default("nesting"), spdlog::level::critical,
            {"msg", common::json_string("nesting_worker_process_exception")},
            {"inputPath", common::json_string(input_path)},
            {"reason", common::json_string("non-std exception")});
        write_optional_output(options.error_output_path, message, nullptr);
        return 2;
    }
}

int run_persistent_loop() {
    std::vector<std::string> block_lines;
    std::string raw_line;
    while (std::getline(std::cin, raw_line)) {
        const auto line = trim(raw_line);
        if (line.empty()) {
            if (block_lines.empty()) {
                continue;
            }
            WorkerOptions options;
            bool shutdown_requested = false;
            parse_persistent_block(block_lines, &options, &shutdown_requested);
            block_lines.clear();
            if (shutdown_requested) {
                return 0;
            }
            const int exit_code = run_single_task(options);
            std::cout << "done=" << exit_code << '\n' << std::flush;
            continue;
        }
        block_lines.push_back(raw_line);
    }

    if (!block_lines.empty()) {
        WorkerOptions options;
        bool shutdown_requested = false;
        parse_persistent_block(block_lines, &options, &shutdown_requested);
        if (!shutdown_requested) {
            const int exit_code = run_single_task(options);
            std::cout << "done=" << exit_code << '\n' << std::flush;
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    common::init_process_logger("nesting", "logs/nesting.log", spdlog::level::info, true);
    common::init_logger("nesting_timing", "logs/nesting_timing.log", spdlog::level::info, false);
    for (int index = 1; index < argc; ++index) {
        if (std::string(argv[index]) == "--persistent") {
            return run_persistent_loop();
        }
    }
    return run_single_task(parse_options(argc, argv));
}
