#include "../../src/common/server_config.hpp"
#include "../../src/http/http/http_server_adapter.h"
#include "../../src/http/http/request_validator.h"
#include "../../src/http/http/tool_enrichment.h"
#include "../../src/http/schedule/task_scheduler.h"
#include "../../src/http/schedule/task_version_repository.h"

#include <chrono>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <system_error>

using namespace http;

namespace {

int fail(const char *message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

int fail(const std::string &message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

std::filesystem::path write_temp_config(const std::string &content) {
    const auto suffix = std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = std::filesystem::temp_directory_path() / ("http_config_" + suffix + ".json");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << content;
    return path;
}

std::filesystem::path write_temp_dxf() {
    const auto suffix = std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = std::filesystem::temp_directory_path() / ("http_test_" + suffix + ".dxf");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << "0\nSECTION\n2\nENTITIES\n0\nENDSEC\n0\nEOF\n";
    return path;
}

std::string build_nest_raw_request(
    const std::string &task_id,
    const std::string &morder_no,
    const std::string &drawing_url,
    const std::string &request_hash = {}) {
    (void)request_hash;
    return std::string("POST /nest HTTP/1.1\r\n") +
        "X-Api-Key: token\r\n" +
        "Content-Type: application/json\r\n" +
        "\r\n" +
    "{\"taskId\":\"" + task_id + "\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
    "\"productionOrders\":[{\"morderNo\":\"" + morder_no + "\",\"materialSpecification\":\"Model-" + morder_no + "\",\"planarGraphKey\":\"" + drawing_url + "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
}

NormalizedTaskSubmission require_submission(
    const HttpRequest &request,
    const HttpServerConfig &config,
    const char *message) {
    NormalizedTaskSubmission submission;
    RequestValidationError error;
    if (!normalize_task_submission_request(request, config, &submission, &error)) {
        throw std::runtime_error(std::string(message) + ": " + error.reason);
    }
    return submission;
}

struct TerminalResponseShapeExpectation {
    const char *name;
    const std::string *response;
    const char *expected_status_line;
    const char *expected_task_status;
    bool expect_request_hash;
    bool expect_result_field;
    bool expect_failure_summary_field;
    bool expect_business_payload;
    const char *required_fragment;
};

int assert_terminal_response_shape(const TerminalResponseShapeExpectation &expectation) {
    const auto &response = *expectation.response;
    auto expect_fragment = [&](const char *fragment, bool expected, const char *description) -> int {
        const bool found = response.find(fragment) != std::string::npos;
        if (found == expected) {
            return EXIT_SUCCESS;
        }
        return fail(
            std::string(expectation.name) + " should " + (expected ? "contain " : "omit ") + description +
            ", actual response: " + response);
    };

    if (response.find(expectation.expected_status_line) != 0) {
        return fail(
            std::string(expectation.name) + " should start with " + expectation.expected_status_line +
            ", actual response: " + response);
    }

    const std::string task_status_fragment = std::string("\"taskStatus\":\"") + expectation.expected_task_status + "\"";
    if (response.find(task_status_fragment) == std::string::npos) {
        return fail(
            std::string(expectation.name) + " should contain taskStatus=" + expectation.expected_task_status +
            ", actual response: " + response);
    }

    int fragment_result = expect_fragment("\"requestHash\":", expectation.expect_request_hash, "requestHash");
    if (fragment_result != EXIT_SUCCESS) {
        return fragment_result;
    }
    fragment_result = expect_fragment("\"result\":", expectation.expect_result_field, "result field");
    if (fragment_result != EXIT_SUCCESS) {
        return fragment_result;
    }
    fragment_result = expect_fragment("\"failureSummary\":", expectation.expect_failure_summary_field, "failureSummary field");
    if (fragment_result != EXIT_SUCCESS) {
        return fragment_result;
    }

    if (expectation.expect_business_payload) {
        if (expectation.required_fragment != nullptr && response.find(expectation.required_fragment) == std::string::npos) {
            return fail(
                std::string(expectation.name) + " should contain business payload fragment, actual response: " + response);
        }
    } else {
        fragment_result = expect_fragment("\"successfulMorders\":", false, "successfulMorders payload");
        if (fragment_result != EXIT_SUCCESS) {
            return fragment_result;
        }
        fragment_result = expect_fragment("\"failedMorders\":", false, "failedMorders payload");
        if (fragment_result != EXIT_SUCCESS) {
            return fragment_result;
        }
        if (expectation.required_fragment != nullptr && response.find(expectation.required_fragment) == std::string::npos) {
            return fail(
                std::string(expectation.name) + " should contain required fragment, actual response: " + response);
        }
    }

    return EXIT_SUCCESS;
}

}  // namespace

int main() {
    const auto cleanup = [](const std::filesystem::path &path) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    };

    const auto temp_dxf_path = write_temp_dxf();
    const auto drawing_url = temp_dxf_path.generic_string();
    const std::string raw =
        "POST /nest HTTP/1.1\r\n"
        "X-Api-Key: token\r\n"
        "Content-Type: application/json\r\n"
        "\r\n"
        "{\"taskId\":\"task-1\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
        "\"productionOrders\":[{\"morderNo\":\"PO-001\",\"materialSpecification\":\"Model-A\",\"planarGraphKey\":\"" + drawing_url + "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";

    const auto normalized = normalize_http_request(raw);
    if (normalized.find('\r') != std::string::npos) {
        return fail("normalizer should remove CR");
    }
    if (normalized.find("\"taskId\"") == std::string::npos || normalized.find("\"taskid\"") != std::string::npos) {
        return fail("normalizer should not rewrite JSON body keys");
    }

    HttpServerConfig secure_config;
    secure_config.security.api_key = "token";

    const auto request = parse_http_request(raw);
    if (!validate_request(request, secure_config)) {
        cleanup(temp_dxf_path);
        return fail("valid request rejected");
    }

    auto missing_auth = request;
    missing_auth.headers.erase("x-api-key");
    std::string validation_error;
    if (validate_request(missing_auth, secure_config, &validation_error) || validation_error != "missing api key") {
        cleanup(temp_dxf_path);
        return fail("missing api key should be rejected");
    }

    const auto temp_config_path = write_temp_config("{\"security\":{\"apiKey\":\"file-token\"}}");
    const auto loaded = load_http_server_config(temp_config_path);
    if (!loaded.error.empty() || loaded.config.security.api_key != "file-token") {
        cleanup(temp_config_path);
        cleanup(temp_dxf_path);
        return fail("config loader should read security.apiKey");
    }

    const auto wildcard_config_path = write_temp_config("{\"security\":{\"apiKey\":\"*\"}}");
    const auto wildcard_loaded = load_http_server_config(wildcard_config_path);
    if (!wildcard_loaded.error.empty() || http_api_key_auth_enabled(wildcard_loaded.config)) {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(temp_dxf_path);
        return fail("wildcard api key should disable auth");
    }

    const auto contour_config_path = write_temp_config("{\"contour\":{\"downloadTimeoutSeconds\":7,\"allowedDxfDomains\":[\"localhost\",\"127.0.0.1\"]}}");
    const auto contour_loaded = load_http_server_config(contour_config_path);
    if (!contour_loaded.error.empty() || contour_loaded.config.contour.download_timeout_seconds != 7 ||
        contour_loaded.config.contour.allowed_dxf_domains.size() != 2 ||
        contour_loaded.config.contour.allowed_dxf_domains[0] != "localhost" ||
        contour_loaded.config.contour.allowed_dxf_domains[1] != "127.0.0.1") {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(temp_dxf_path);
        return fail("contour download timeout should load from config");
    }

    const auto https_config_path = write_temp_config(
        std::string("{\"contour\":{\"downloadHttpsEnabled\":true,\"downloadCaCertPath\":\"") +
        temp_dxf_path.generic_string() + "\"}}");
    const auto https_loaded = load_http_server_config(https_config_path);
    if (!https_loaded.error.empty() || !https_loaded.config.contour.https_download_enabled ||
        https_loaded.config.contour.https_ca_cert_path != temp_dxf_path.string()) {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(temp_dxf_path);
        return fail("https contour config should load");
    }

    const auto invalid_https_config_path = write_temp_config("{\"contour\":{\"downloadHttpsEnabled\":true}}");
    const auto invalid_https_loaded = load_http_server_config(invalid_https_config_path);
    if (invalid_https_loaded.error.empty()) {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(invalid_https_config_path);
        cleanup(temp_dxf_path);
        return fail("https config should require ca cert path");
    }

    const auto server_config_path = write_temp_config("{\"debugMode\":true,\"server\":{\"gzipEnabled\":true}}");
    const auto server_loaded = load_http_server_config(server_config_path);
    if (!server_loaded.error.empty() || !server_loaded.config.gzip_enabled || !server_loaded.config.debug_mode) {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(invalid_https_config_path);
        cleanup(server_config_path);
        cleanup(temp_dxf_path);
        return fail("server gzipEnabled should load from config");
    }

    const auto legacy_server_debug_config_path = write_temp_config("{\"server\":{\"debugMode\":true}}");
    const auto legacy_server_debug_loaded = load_http_server_config(legacy_server_debug_config_path);
    if (legacy_server_debug_loaded.error.empty()) {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(invalid_https_config_path);
        cleanup(server_config_path);
        cleanup(legacy_server_debug_config_path);
        cleanup(temp_dxf_path);
        return fail("server.debugMode should be rejected in favor of top-level debugMode");
    }

    const auto legacy_contour_debug_config_path = write_temp_config("{\"contour\":{\"debugMode\":true}}");
    const auto legacy_contour_debug_loaded = load_http_server_config(legacy_contour_debug_config_path);
    if (legacy_contour_debug_loaded.error.empty()) {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(invalid_https_config_path);
        cleanup(server_config_path);
        cleanup(legacy_server_debug_config_path);
        cleanup(legacy_contour_debug_config_path);
        cleanup(temp_dxf_path);
        return fail("contour.debugMode should be rejected in favor of top-level debugMode");
    }

    const auto upload_config_path = write_temp_config(
        "{\"fileUpload\":{\"fileCommitHost\":\"http://10.14.1.82:9080\",\"url\":\"http://10.14.1.82:9080/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload\",\"fieldName\":\"multipartFiles\",\"responseFileKeyField\":\"0.fileKey\",\"apiKeyHeader\":\"X-File-Key\",\"apiKey\":\"secret\"}}");
    const auto upload_loaded = load_http_server_config(upload_config_path);
    if (!upload_loaded.error.empty() ||
        upload_loaded.config.file_upload.file_commit_host != "http://10.14.1.82:9080" ||
        upload_loaded.config.file_upload.url != "http://10.14.1.82:9080/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload" ||
        upload_loaded.config.file_upload.field_name != "multipartFiles" ||
        upload_loaded.config.file_upload.response_file_key_field != "0.fileKey" ||
        upload_loaded.config.file_upload.api_key_header != "X-File-Key" ||
        upload_loaded.config.file_upload.api_key != "secret") {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(invalid_https_config_path);
        cleanup(server_config_path);
        cleanup(legacy_server_debug_config_path);
        cleanup(legacy_contour_debug_config_path);
        cleanup(upload_config_path);
        cleanup(temp_dxf_path);
        return fail("file upload config should load from config");
    }

    const auto debug_upload_config_path = write_temp_config(
        "{\"debugMode\":true,\"fileUpload\":{\"fileCommitHost\":\"http://10.14.1.82:9080\",\"url\":\"http://10.14.1.82:9080/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload\"}}");
    const auto debug_upload_loaded = load_http_server_config(debug_upload_config_path);
    if (!debug_upload_loaded.error.empty() || !debug_upload_loaded.config.debug_mode ||
        debug_upload_loaded.config.file_upload.file_commit_host != "http://10.14.1.82:9080") {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(invalid_https_config_path);
        cleanup(server_config_path);
        cleanup(legacy_server_debug_config_path);
        cleanup(legacy_contour_debug_config_path);
        cleanup(upload_config_path);
        cleanup(debug_upload_config_path);
        cleanup(temp_dxf_path);
        return fail("debugMode should coexist with file upload config");
    }

    const auto cleanup_all = [&]() {
        cleanup(temp_config_path);
        cleanup(wildcard_config_path);
        cleanup(contour_config_path);
        cleanup(https_config_path);
        cleanup(invalid_https_config_path);
        cleanup(server_config_path);
        cleanup(legacy_server_debug_config_path);
        cleanup(legacy_contour_debug_config_path);
        cleanup(upload_config_path);
        cleanup(debug_upload_config_path);
        cleanup(temp_dxf_path);
    };

    {
        const auto suffix = std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
        const auto resolve_root = std::filesystem::temp_directory_path() / ("http_config_resolve_" + suffix);
        const auto bin_dir = resolve_root / "bin";
        std::filesystem::create_directories(bin_dir);
        {
            std::ofstream root_config(resolve_root / "config.json", std::ios::binary | std::ios::trunc);
            root_config << "{\"debugMode\":false}";
            std::ofstream exe_config(bin_dir / "config.json", std::ios::binary | std::ios::trunc);
            exe_config << "{\"debugMode\":true}";
        }

        const auto old_current_path = std::filesystem::current_path();
        std::filesystem::current_path(resolve_root);
        const auto resolved_config_path = resolve_http_config_path(bin_dir / "http_server.exe");
        std::filesystem::current_path(old_current_path);
        const auto loaded_exe_config = load_http_server_config(resolved_config_path);
        std::error_code remove_error;
        std::filesystem::remove_all(resolve_root, remove_error);
        if (resolved_config_path.lexically_normal() != (bin_dir / "config.json").lexically_normal() ||
            !loaded_exe_config.error.empty() || !loaded_exe_config.config.debug_mode) {
            cleanup_all();
            return fail("http server config path should resolve to the executable directory config.json");
        }
    }

    auto disabled_auth_request = request;
    disabled_auth_request.headers.erase("x-api-key");
    if (!validate_request(disabled_auth_request, wildcard_loaded.config, &validation_error)) {
        cleanup_all();
        return fail("wildcard config should bypass auth checks");
    }

    const std::string missing_local_raw =
        "POST /nest HTTP/1.1\r\n"
        "X-Api-Key: token\r\n"
        "Content-Type: application/json\r\n"
        "\r\n"
        "{\"taskId\":\"task-2\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
        "\"productionOrders\":[{\"morderNo\":\"PO-002\",\"materialSpecification\":\"Model-B\",\"planarGraphKey\":\"F:/definitely/not/exist.dxf\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
    const auto missing_local_request = parse_http_request(missing_local_raw);
    RequestValidationError normalization_error;
    NormalizedTaskSubmission missing_local_submission;
    if (!normalize_task_submission_request(missing_local_request, secure_config, &missing_local_submission, &normalization_error)) {
        cleanup_all();
        return fail(
            "missing local DXF should remain request-valid and fail later per-order: " +
            normalization_error.reason + " field=" + normalization_error.field);
    }

    const std::string blank_length_raw =
        "POST /nest HTTP/1.1\r\n"
        "X-Api-Key: token\r\n"
        "Content-Type: application/json\r\n"
        "\r\n"
        "{\"taskId\":\"task-blank-length\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":\"\",\"width\":600,\"height\":400,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
        "\"productionOrders\":[{\"morderNo\":\"PO-blank-length\",\"materialSpecification\":\"Model-B\",\"planarGraphKey\":\"F:/definitely/not/exist.dxf\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
    const auto blank_length_request = parse_http_request(blank_length_raw);
    normalization_error = {};
    if (normalize_task_submission_request(blank_length_request, secure_config, &missing_local_submission, &normalization_error) ||
        normalization_error.field != "sheets[].length") {
        cleanup_all();
        return fail("blank length should be rejected before legacy fallback");
    }

    const std::string missing_resource_raw =
        "POST /nest HTTP/1.1\r\n"
        "X-Api-Key: token\r\n"
        "Content-Type: application/json\r\n"
        "\r\n"
        "{\"taskId\":\"task-3\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
        "\"productionOrders\":[{\"morderNo\":\"PO-003\",\"materialSpecification\":\"Model-C\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
    const auto missing_resource_request = parse_http_request(missing_resource_raw);
    normalization_error = {};
    if (normalize_task_submission_request(missing_resource_request, secure_config, &missing_local_submission, &normalization_error) ||
        normalization_error.field != "productionOrders[].planarGraphKey") {
        cleanup_all();
        return fail("missing planarGraphKey should be rejected during normalization");
    }

    const std::string missing_url_raw =
        "POST /nest HTTP/1.1\r\n"
        "X-Api-Key: token\r\n"
        "Content-Type: application/json\r\n"
        "\r\n"
        "{\"taskId\":\"task-3\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
        "\"productionOrders\":[{\"morderNo\":\"PO-003\",\"materialSpecification\":\"Model-C\",\"planarGraphKey\":\"https://example.com/missing.dxf\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
    const auto missing_url_request = parse_http_request(missing_url_raw);
    normalization_error = {};
    if (!normalize_task_submission_request(missing_url_request, secure_config, &missing_local_submission, &normalization_error)) {
        cleanup_all();
        return fail("URL DXF should be accepted by normalization");
    }

    if (task_status_to_string(TaskStatus::Superseded) != "SUPERSEDED" ||
        task_status_from_string("cancelled") != TaskStatus::Cancelled) {
        cleanup_all();
        return fail("task status conversion failed");
    }

    // Regression: sheets[].pbTotalToolList merges tools by full identity
    // (toolName + toolHolderModel + overhangLength + effectiveLength + cuttingEdgeLength).
    // Two tools sharing toolNo/toolName but differing in holder or length must both be kept;
    // an identical tool repeated across orders must collapse into a single entry.
    {
        const std::string tool_merge_raw =
            "POST /nest HTTP/1.1\r\n"
            "X-Api-Key: token\r\n"
            "Content-Type: application/json\r\n"
            "\r\n"
            "{\"taskId\":\"task-tool-merge\",\"triggerType\":\"1\",\"timeoutSeconds\":300,"
            "\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
            "\"productionOrders\":["
            "{\"morderNo\":\"PO-A\",\"materialSpecification\":\"Model-A\",\"planarGraphKey\":\"F:/definitely/not/exist.dxf\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":["
            "{\"equipmentNo\":\"CNC-01\",\"toolNo\":\"T15\",\"toolName\":\"Endmill 6mm\",\"toolHolderModel\":\"HSK-63F\",\"overhangLength\":35,\"effectiveLength\":30,\"cuttingEdgeLength\":18},"
            "{\"equipmentNo\":\"CNC-02\",\"toolNo\":\"T15\",\"toolName\":\"Endmill 6mm\",\"toolHolderModel\":\"HSK-64F\",\"overhangLength\":30,\"effectiveLength\":37,\"cuttingEdgeLength\":18}]},"
            "{\"morderNo\":\"PO-B\",\"materialSpecification\":\"Model-B\",\"planarGraphKey\":\"F:/definitely/not/exist.dxf\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":["
            "{\"equipmentNo\":\"CNC-01\",\"toolNo\":\"T15\",\"toolName\":\"Endmill 6mm\",\"toolHolderModel\":\"HSK-63F\",\"overhangLength\":35,\"effectiveLength\":30,\"cuttingEdgeLength\":18}]}"
            "]}";
        NormalizedTaskSubmission tool_merge_submission;
        RequestValidationError tool_merge_error;
        if (!normalize_task_submission_request(parse_http_request(tool_merge_raw), secure_config, &tool_merge_submission, &tool_merge_error)) {
            cleanup_all();
            return fail("tool merge normalization failed: " + tool_merge_error.reason);
        }
        nlohmann::ordered_json business_result = nlohmann::ordered_json::parse(
            R"({"sheets":[{"sheetId":"sheet-001","parts":[{"morderNo":"PO-A"},{"morderNo":"PO-B"}]}]})");
        enrich_tool_lists(tool_merge_submission.normalized_payload, &business_result);
        const auto &merged_tools = business_result["sheets"][0]["pbTotalToolList"];
        if (!merged_tools.is_array() || merged_tools.size() != 2) {
            cleanup_all();
            return fail("pbTotalToolList should keep 2 distinct tools, got: " + merged_tools.dump());
        }
        std::set<std::string> merged_holders;
        for (const auto &tool : merged_tools) {
            merged_holders.insert(tool.at("toolHolderModel").get<std::string>());
        }
        if (merged_holders.count("HSK-63F") != 1 || merged_holders.count("HSK-64F") != 1) {
            cleanup_all();
            return fail("pbTotalToolList should contain both HSK-63F and HSK-64F tools, got: " + merged_tools.dump());
        }
    }

    TaskVersionRepository repository;
    auto first = repository.upsert("task-1", "hash-1", "payload");
    auto duplicate = repository.upsert("task-1", "hash-1", "payload");
    if (first.version != 1 || duplicate.version != 1 || !repository.has_exact("task-1", "hash-1")) {
        cleanup_all();
        return fail("repository versioning failed");
    }

    TaskScheduler scheduler(2, 1);
    auto submit_result = scheduler.submit(require_submission(request, secure_config, "submit normalization failed"));
    if (!submit_result.accepted || submit_result.record.version != 1) {
        cleanup_all();
        return fail("submit should accept");
    }
    if (scheduler.queued_or_running().empty()) {
        cleanup_all();
        return fail("task should be queued or running");
    }
    TaskVersionRecord started_for_tick;
    if (!scheduler.start_next(&started_for_tick) || started_for_tick.status != TaskStatus::Running) {
        cleanup_all();
        return fail("start_next should move queued task to running");
    }
    scheduler.tick();
    const auto latest = scheduler.get_latest("task-1");
    if (!latest.has_value() || latest->status != TaskStatus::Completed) {
        cleanup_all();
        return fail("tick should complete task");
    }

    TaskScheduler constrained_scheduler(1, 0);
    const auto first_submit = constrained_scheduler.submit(require_submission(request, secure_config, "first constrained submit normalization failed"));
    if (!first_submit.accepted || constrained_scheduler.queue_size() != 1) {
        cleanup_all();
        return fail("first constrained submit failed");
    }
    const auto drawing_url_second = temp_dxf_path.generic_string();
    std::ostringstream raw_second;
    raw_second
        << "POST /nest HTTP/1.1\r\n"
        << "X-Api-Key: token\r\n"
        << "Content-Type: application/json\r\n"
        << "\r\n"
        << "{\"taskId\":\"task-2\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
        << "\"productionOrders\":[{\"morderNo\":\"PO-002\",\"materialSpecification\":\"Model-B\",\"planarGraphKey\":\"" << drawing_url_second << "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
    const auto request_second = parse_http_request(raw_second.str());
    const auto second_submit = constrained_scheduler.submit(require_submission(request_second, secure_config, "second constrained submit normalization failed"));
    if (second_submit.accepted || second_submit.message != "queue full") {
        cleanup_all();
        return fail("queue limit should reject second submit");
    }
    if (!constrained_scheduler.cancel_latest("task-1").found) {
        cleanup_all();
        return fail("cancel should remove queued task");
    }
    const auto cancelled = constrained_scheduler.get_latest("task-1");
    if (!cancelled.has_value() || cancelled->status != TaskStatus::Cancelled) {
        cleanup_all();
        return fail("cancelled task should be marked cancelled");
    }

    HttpServerAdapter adapter(secure_config);
    const auto unauthorized = adapter.handle_request(
        "POST /nest HTTP/1.1\r\n"
        "\r\n"
        "payload");
    if (unauthorized.find("401 Unauthorized") != 0) {
        cleanup_all();
        return fail("missing api key should return 401, actual response: " + unauthorized);
    }

    HttpServerAdapter crash_adapter(secure_config);
    crash_adapter.set_task_execution_hook([](const std::string &stage) {
        if (stage == "before_background_job_start") {
            throw std::runtime_error("simulated http dispatch crash");
        }
    });
    const std::string crash_raw =
        "POST /nest HTTP/1.1\r\n"
        "X-Api-Key: token\r\n"
        "Content-Type: application/json\r\n"
        "\r\n"
        "{\"taskId\":\"task-crash\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
        "\"productionOrders\":[{\"morderNo\":\"PO-CRASH\",\"materialSpecification\":\"Model-Crash\",\"planarGraphKey\":\"" + drawing_url + "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
    const auto crash_response = crash_adapter.handle_request(crash_raw);
    if (crash_response.find("202 Accepted") == std::string::npos && crash_response.find("200 OK") == std::string::npos) {
        cleanup_all();
        return fail("crash injection request should still be accepted at the HTTP boundary");
    }
    const auto crashed = crash_adapter.scheduler().get_latest("task-crash");
    if (!crashed.has_value() || crashed->status != TaskStatus::Failed ||
        crashed->result_json.find("HTTP_TASK_DISPATCH_FAILED") == std::string::npos ||
        crashed->result_json.find("simulated http dispatch crash") == std::string::npos) {
        cleanup_all();
        return fail("dispatch exception should be converted into a failed task result");
    }

    const auto response = adapter.handle_request(raw);
    if (response.find("202 Accepted") == std::string::npos && response.find("200 OK") == std::string::npos) {
        cleanup_all();
        return fail("nest response should be accepted");
    }
    if (response.find("\"queuePosition\":null") != std::string::npos &&
        response.find("\"taskStatus\":\"QUEUED\"") != std::string::npos) {
        cleanup_all();
        return fail("accepted nest response should not report QUEUED after the task has already left the queue");
    }
    const auto preflight = adapter.handle_request("OPTIONS /nest HTTP/1.1\r\nOrigin: file://\r\nAccess-Control-Request-Method: POST\r\nAccess-Control-Request-Headers: content-type,x-api-key\r\n\r\n");
    if (preflight.find("204 No Content") == std::string::npos) {
        cleanup_all();
        return fail("preflight should be accepted");
    }
    const auto task_preflight = adapter.handle_request("OPTIONS /tasks/task-1 HTTP/1.1\r\nOrigin: http://127.0.0.1:5510\r\nAccess-Control-Request-Method: GET\r\nAccess-Control-Request-Headers: x-api-key\r\n\r\n");
    if (task_preflight.find("204 No Content") == std::string::npos) {
        cleanup_all();
        return fail("task lookup preflight should be accepted");
    }
    const auto cancel_preflight = adapter.handle_request("OPTIONS /tasks/task-1/cancel HTTP/1.1\r\nOrigin: http://127.0.0.1:5510\r\nAccess-Control-Request-Method: POST\r\nAccess-Control-Request-Headers: x-api-key\r\n\r\n");
    if (cancel_preflight.find("204 No Content") == std::string::npos) {
        cleanup_all();
        return fail("task cancel preflight should be accepted");
    }
    const auto lookup = adapter.handle_request("GET /tasks/task-1 HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");
    if (lookup.find("\"taskId\":\"task-1\"") == std::string::npos) {
        cleanup_all();
        return fail("lookup should expose latest task");
    }
    const auto cancel = adapter.handle_request("POST /tasks/task-1/cancel HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");
    if (cancel.find("200 OK") == std::string::npos && cancel.find("202 Accepted") == std::string::npos) {
        cleanup_all();
        return fail("cancel response malformed");
    }

    HttpServerAdapter cancelling_adapter(secure_config);
    const auto cancelling_raw = build_nest_raw_request("task-cancelling", "PO-CANCELLING", drawing_url, "hash-cancelling");
    const auto cancelling_request = parse_http_request(cancelling_raw);
    const auto cancelling_submit = cancelling_adapter.scheduler().submit(
        require_submission(cancelling_request, secure_config, "cancelling submit normalization failed"));
    if (!cancelling_submit.accepted) {
        cleanup_all();
        return fail("cancelling setup submit should accept");
    }
    TaskVersionRecord cancelling_started;
    if (!cancelling_adapter.scheduler().start_next(&cancelling_started)) {
        cleanup_all();
        return fail("cancelling setup should start task");
    }
    const auto first_cancel_result = cancelling_adapter.scheduler().cancel_latest("task-cancelling");
    if (!first_cancel_result.found || first_cancel_result.record.status != TaskStatus::Cancelling) {
        cleanup_all();
        return fail("first cancel should move running task to cancelling");
    }
    const auto repeated_cancelling_response = cancelling_adapter.handle_request(
        "POST /tasks/task-cancelling/cancel HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");
    if (repeated_cancelling_response.find("202 Accepted") != 0 ||
        repeated_cancelling_response.find("\"taskStatus\":\"CANCELLING\"") == std::string::npos) {
        cleanup_all();
        return fail("repeated cancelling cancel should return 202 with CANCELLING snapshot");
    }
    const auto repeated_cancelling_latest = cancelling_adapter.scheduler().get_latest("task-cancelling");
    if (!repeated_cancelling_latest.has_value() || repeated_cancelling_latest->status != TaskStatus::Cancelling) {
        cleanup_all();
        return fail("repeated cancelling cancel should not finalize task");
    }

    HttpServerAdapter terminal_duplicate_adapter(secure_config);
    const auto terminal_raw = build_nest_raw_request("task-terminal", "PO-TERMINAL", drawing_url, "hash-terminal");
    const auto terminal_request = parse_http_request(terminal_raw);
    const auto terminal_submit = terminal_duplicate_adapter.scheduler().submit(
        require_submission(terminal_request, secure_config, "terminal submit normalization failed"));
    if (!terminal_submit.accepted) {
        cleanup_all();
        return fail("terminal setup submit should accept");
    }
    TaskVersionRecord terminal_started;
    if (!terminal_duplicate_adapter.scheduler().start_next(&terminal_started)) {
        cleanup_all();
        return fail("terminal setup should start task");
    }
    const std::string terminal_result_json =
        "{\"taskId\":\"task-terminal\",\"taskStatus\":\"SUCCESS\",\"grossUtilizationRate\":0.91,\"netUtilizationRate\":0.87,\"nestingDuration\":6.42,\"partGap\":11.0,\"coordinateOrigin\":\"bottom-left\",\"totalPartsInput\":1,\"placedPartCount\":1,\"unplacedPartCount\":0,\"successfulMorders\":[\"PO-TERMINAL\"],\"failedMorders\":[],\"failureDetails\":{},\"contours\":[],\"unplacedParts\":[],\"sheets\":[]}";
    if (!terminal_duplicate_adapter.scheduler().complete("task-terminal", terminal_started.version, terminal_result_json)) {
        cleanup_all();
        return fail("terminal setup should complete task");
    }
    const auto terminal_duplicate_response = terminal_duplicate_adapter.handle_request(terminal_raw);
    const auto terminal_success_cancel_response = terminal_duplicate_adapter.handle_request(
        "POST /tasks/task-terminal/cancel HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");

    HttpServerAdapter terminal_failed_adapter(secure_config);
    const auto terminal_failed_raw = build_nest_raw_request("task-terminal-failed", "PO-FAILED", drawing_url, "hash-terminal-failed");
    const auto terminal_failed_request = parse_http_request(terminal_failed_raw);
    const auto terminal_failed_submit = terminal_failed_adapter.scheduler().submit(
        require_submission(terminal_failed_request, secure_config, "terminal failed submit normalization failed"));
    if (!terminal_failed_submit.accepted) {
        cleanup_all();
        return fail("terminal failed setup submit should accept");
    }
    TaskVersionRecord terminal_failed_started;
    if (!terminal_failed_adapter.scheduler().start_next(&terminal_failed_started)) {
        cleanup_all();
        return fail("terminal failed setup should start task");
    }
    const std::string terminal_failed_result_json =
        "{\"taskId\":\"task-terminal-failed\",\"taskStatus\":\"FAILED\",\"grossUtilizationRate\":0.32,\"netUtilizationRate\":0.21,\"nestingDuration\":4.25,\"partGap\":11.0,\"coordinateOrigin\":\"bottom-left\",\"totalPartsInput\":2,\"placedPartCount\":1,\"unplacedPartCount\":1,\"successfulMorders\":[\"PO-SUCCESS\"],\"failedMorders\":[\"PO-FAILED\"],\"failureDetails\":{\"PO-FAILED\":{\"errorId\":\"TOOL_LIMIT_EXCEEDED\",\"message\":\"union(frontToolList, backToolList) exceeds 24 tools\"}},\"contours\":[],\"unplacedParts\":[],\"sheets\":[]}";
    if (!terminal_failed_adapter.scheduler().fail(
            "task-terminal-failed",
            terminal_failed_started.version,
            "TOOL_LIMIT_EXCEEDED: union(frontToolList, backToolList) exceeds 24 tools",
            terminal_failed_result_json,
            true)) {
        cleanup_all();
        return fail("terminal failed setup should finalize task as business failed");
    }
    const auto terminal_failed_duplicate_response = terminal_failed_adapter.handle_request(terminal_failed_raw);
    const auto terminal_failed_cancel_response = terminal_failed_adapter.handle_request(
        "POST /tasks/task-terminal-failed/cancel HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");

    HttpServerAdapter terminal_system_failed_adapter(secure_config);
    const auto terminal_system_failed_raw = build_nest_raw_request(
        "task-terminal-system-failed",
        "PO-SYSTEM-FAILED",
        drawing_url,
        "hash-terminal-system-failed");
    const auto terminal_system_failed_request = parse_http_request(terminal_system_failed_raw);
    const auto terminal_system_failed_submit = terminal_system_failed_adapter.scheduler().submit(
        require_submission(
            terminal_system_failed_request,
            secure_config,
            "terminal system failed submit normalization failed"));
    if (!terminal_system_failed_submit.accepted) {
        cleanup_all();
        return fail("terminal system failed setup submit should accept");
    }
    TaskVersionRecord terminal_system_failed_started;
    if (!terminal_system_failed_adapter.scheduler().start_next(&terminal_system_failed_started)) {
        cleanup_all();
        return fail("terminal system failed setup should start task");
    }
    const std::string terminal_system_failed_result_json =
        "{\"taskId\":\"task-terminal-system-failed\",\"taskStatus\":\"FAILED\",\"taskFailureDetail\":{\"errorId\":\"NESTING_WORKER_IPC_FAILED\",\"message\":\"worker process failed\"},\"grossUtilizationRate\":0.0,\"netUtilizationRate\":0.0,\"nestingDuration\":0.0,\"partGap\":11.0,\"coordinateOrigin\":\"bottom-left\",\"totalPartsInput\":1,\"placedPartCount\":0,\"unplacedPartCount\":1,\"successfulMorders\":[],\"failedMorders\":[\"PO-SYSTEM-FAILED\"],\"failureDetails\":{\"PO-SYSTEM-FAILED\":{\"errorId\":\"NESTING_WORKER_IPC_FAILED\",\"message\":\"worker process failed\"}},\"contours\":[],\"unplacedParts\":[],\"sheets\":[]}";
    if (!terminal_system_failed_adapter.scheduler().fail(
            "task-terminal-system-failed",
            terminal_system_failed_started.version,
            "NESTING_WORKER_IPC_FAILED: worker process failed",
            terminal_system_failed_result_json,
            false)) {
        cleanup_all();
        return fail("terminal system failed setup should finalize task as system failed");
    }
    const auto terminal_system_failed_duplicate_response = terminal_system_failed_adapter.handle_request(
        terminal_system_failed_raw);
    const auto terminal_system_failed_cancel_response = terminal_system_failed_adapter.handle_request(
        "POST /tasks/task-terminal-system-failed/cancel HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");

    HttpServerAdapter terminal_cancelled_adapter(secure_config);
    const auto terminal_cancelled_raw = build_nest_raw_request(
        "task-terminal-cancelled",
        "PO-CANCELLED",
        drawing_url,
        "hash-terminal-cancelled");
    const auto terminal_cancelled_request = parse_http_request(terminal_cancelled_raw);
    const auto terminal_cancelled_submit = terminal_cancelled_adapter.scheduler().submit(
        require_submission(
            terminal_cancelled_request,
            secure_config,
            "terminal cancelled submit normalization failed"));
    if (!terminal_cancelled_submit.accepted) {
        cleanup_all();
        return fail("terminal cancelled setup submit should accept");
    }
    const auto terminal_cancelled_first_cancel_response = terminal_cancelled_adapter.handle_request(
        "POST /tasks/task-terminal-cancelled/cancel HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");
    if (terminal_cancelled_first_cancel_response.find("200 OK") != 0 ||
        terminal_cancelled_first_cancel_response.find("\"taskStatus\":\"CANCELLED\"") == std::string::npos) {
        cleanup_all();
        return fail("terminal cancelled setup should return CANCELLED snapshot");
    }
    const auto terminal_cancelled_duplicate_response = terminal_cancelled_adapter.handle_request(terminal_cancelled_raw);
    const auto terminal_cancelled_cancel_response = terminal_cancelled_adapter.handle_request(
        "POST /tasks/task-terminal-cancelled/cancel HTTP/1.1\r\nX-Api-Key: token\r\n\r\n");

    const std::array<TerminalResponseShapeExpectation, 8> terminal_shape_expectations{{
        {"terminal success duplicate submit", &terminal_duplicate_response, "200 OK", "SUCCESS", false, false, false, true, "\"successfulMorders\":[\"PO-TERMINAL\"]"},
        {"terminal success duplicate cancel", &terminal_success_cancel_response, "200 OK", "SUCCESS", true, true, true, true, "\"failureSummary\":null"},
        {"terminal business failed duplicate submit", &terminal_failed_duplicate_response, "200 OK", "FAILED", false, false, false, true, "\"failedMorders\":[\"PO-FAILED\"]"},
        {"terminal business failed duplicate cancel", &terminal_failed_cancel_response, "200 OK", "FAILED", true, true, true, true, "\"failureSummary\":\"TOOL_LIMIT_EXCEEDED: union(frontToolList, backToolList) exceeds 24 tools\""},
        {"terminal system failed duplicate submit", &terminal_system_failed_duplicate_response, "200 OK", "FAILED", true, false, true, false, "\"failureSummary\":\"NESTING_WORKER_IPC_FAILED: worker process failed\""},
        {"terminal system failed duplicate cancel", &terminal_system_failed_cancel_response, "200 OK", "FAILED", true, false, true, false, "\"failureSummary\":\"NESTING_WORKER_IPC_FAILED: worker process failed\""},
        {"terminal cancelled duplicate submit", &terminal_cancelled_duplicate_response, "200 OK", "CANCELLED", true, false, true, false, "\"failureSummary\":null"},
        {"terminal cancelled duplicate cancel", &terminal_cancelled_cancel_response, "200 OK", "CANCELLED", true, false, true, false, "\"failureSummary\":null"}}};

    for (const auto &terminal_shape_expectation : terminal_shape_expectations) {
        const int shape_assertion = assert_terminal_response_shape(terminal_shape_expectation);
        if (shape_assertion != EXIT_SUCCESS) {
            cleanup_all();
            return shape_assertion;
        }
    }

    HttpServerAdapter queue_full_adapter(secure_config);
    for (int index = 0; index < 16; ++index) {
        const auto task_id = "task-queue-" + std::to_string(index);
        const auto morder_no = "PO-QUEUE-" + std::to_string(index);
        const auto queued_request = parse_http_request(build_nest_raw_request(task_id, morder_no, drawing_url));
        const auto queued_submit = queue_full_adapter.scheduler().submit(
            require_submission(queued_request, secure_config, "queue fill normalization failed"));
        if (!queued_submit.accepted) {
            cleanup_all();
            return fail("queue fill submit should accept until the limit");
        }
    }
    const auto queue_full_response = queue_full_adapter.handle_request(build_nest_raw_request("task-queue-overflow", "PO-QUEUE-OVERFLOW", drawing_url));
    if (queue_full_response.find("429 Too Many Requests") != 0 ||
        queue_full_response.find("\"code\":\"QUEUE_FULL\"") == std::string::npos ||
        queue_full_response.find("\"maxQueueSize\":16") == std::string::npos ||
        queue_full_response.find("\"currentQueueSize\":16") == std::string::npos) {
        cleanup_all();
        return fail("queue full response should include code and detail counts, actual response: " + queue_full_response);
    }

    cleanup_all();
    return EXIT_SUCCESS;
}
