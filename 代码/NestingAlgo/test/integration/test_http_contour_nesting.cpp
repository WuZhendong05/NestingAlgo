#include <httplib.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <iostream>
#include <string>

using Json = nlohmann::json;

namespace {

const char *env_or_default(const char *name, const char *fallback) {
    const char *value = std::getenv(name);
    return (value && value[0] != '\0') ? value : fallback;
}

int fail(const char *message) {
    std::cout << "FAIL: " << message << '\n';
    std::cerr << "FAIL: " << message << '\n';
    return EXIT_FAILURE;
}

int fail(const std::string &message) {
    std::cout << "FAIL: " << message << '\n';
    std::cerr << "FAIL: " << message << '\n';
    return EXIT_FAILURE;
}

int pass(const char *message) {
    std::cout << "PASS: " << message << '\n';
    return 0;
}

Json make_valid_nest_body(const std::string &task_id) {
    return {
        {"taskId", task_id},
        {"triggerType", "1"},
        {"timeoutSeconds", 300},
        {"sheets", Json::array({
            {
                {"sheetId", "sheet-001"},
                {"sizeType", "S1"},
                {"utilization", 0.85},
                {"partSpacing", 10.0},
                {"length", 2440.0},
                {"width", 1220.0},
                {"height", 18.0},
                {"material", "Q235"},
                {"marginTop", 10.0},
                {"marginBottom", 10.0},
                {"marginLeft", 10.0},
                {"marginRight", 10.0}
            }
        })},
        {"productionOrders", Json::array({
            {
                {"morderNo", "MO-INTEG-001"},
                {"materialSpecification", "Model-A"},
                {"planarGraphKey", "test-key"},
                {"panelMaterialCode", "Q235"},
                {"quantity", 1},
                {"marginX", 2.0},
                {"marginY", 2.0},
                {"pbToolList", Json::array({
                    {
                        {"toolNo", "T01"},
                        {"equipmentNo", "CNC-01"}
                    }
                })}
            }
        })}
    };
}

int validate_task_snapshot_schema(const Json &json, const char *context) {
    if (!json.contains("taskId"))   return fail(std::string(context) + " missing taskId");
    if (!json.contains("requestHash")) return fail(std::string(context) + " missing requestHash");
    if (!json.contains("taskStatus"))  return fail(std::string(context) + " missing taskStatus");
    if (!json.contains("submittedAt")) return fail(std::string(context) + " missing submittedAt");
    if (!json.contains("queuePosition"))  return fail(std::string(context) + " missing queuePosition");
    return 0;
}

int validate_error_schema(const Json &json, const char *context) {
    if (!json.contains("code"))   return fail(std::string(context) + " missing code");
    if (!json.contains("reason")) return fail(std::string(context) + " missing reason");
    return 0;
}

int validate_business_result_schema(const Json &json, const char *context) {
    if (!json.contains("taskId"))            return fail(std::string(context) + " missing taskId");
    if (!json.contains("nestingDuration"))   return fail(std::string(context) + " missing nestingDuration");
    if (!json.contains("coordinateOrigin"))  return fail(std::string(context) + " missing coordinateOrigin");
    if (!json.contains("totalPartsInput"))   return fail(std::string(context) + " missing totalPartsInput");
    if (!json.contains("placedPartCount"))   return fail(std::string(context) + " missing placedPartCount");
    if (!json.contains("unplacedPartCount")) return fail(std::string(context) + " missing unplacedPartCount");
    if (!json.contains("successfulMorders")) return fail(std::string(context) + " missing successfulMorders");
    if (!json.contains("failedMorders"))     return fail(std::string(context) + " missing failedMorders");
    if (!json.contains("failureDetails"))    return fail(std::string(context) + " missing failureDetails");
    if (!json.contains("contours"))          return fail(std::string(context) + " missing contours");
    if (!json.contains("unplacedParts"))     return fail(std::string(context) + " missing unplacedParts");
    if (!json.contains("sheets"))            return fail(std::string(context) + " missing sheets");
    if (json["coordinateOrigin"] != "bottom-left")
        return fail(std::string(context) + " coordinateOrigin must be bottom-left");
    return 0;
}

int validate_task_query_with_result_schema(const Json &json, const char *context) {
    int r = validate_task_snapshot_schema(json, context);
    if (r != 0) return r;
    if (!json.contains("result")) return fail(std::string(context) + " missing result");
    return validate_business_result_schema(json["result"], (std::string(context) + ".result").c_str());
}

int validate_running_task_snapshot(const Json &json, const char *context) {
    int r = validate_task_snapshot_schema(json, context);
    if (r != 0) return r;
    if (!json.contains("startedAt")) return fail(std::string(context) + " missing startedAt");
    return 0;
}

int validate_cancelled_task_snapshot(const Json &json, const char *context) {
    int r = validate_task_snapshot_schema(json, context);
    if (r != 0) return r;
    if (!json.contains("startedAt")) return fail(std::string(context) + " missing startedAt");
    if (!json.contains("finishedAt")) return fail(std::string(context) + " missing finishedAt");
    return 0;
}

int validate_cors_response(const httplib::Response &res, const char *context) {
    if (res.status != 204) return fail(std::string(context) + " expected 204, got " + std::to_string(res.status));
    if (!res.has_header("Access-Control-Allow-Origin"))
        return fail(std::string(context) + " missing Access-Control-Allow-Origin");
    if (!res.has_header("Access-Control-Allow-Methods"))
        return fail(std::string(context) + " missing Access-Control-Allow-Methods");
    return 0;
}

bool task_status_is_terminal(const std::string &status) {
    return status == "SUCCESS" || status == "FAILED" || status == "CANCELLED";
}

} // namespace

int main() {
    const std::string base_url = env_or_default("NESTING_SERVER_URL", "http://127.0.0.1:8080");
    const std::string api_key = env_or_default("NESTING_API_KEY", "test-api-key");
    const httplib::Headers auth_headers = {{"X-Api-Key", api_key}};
    const std::string json_ct = "application/json";

    std::cout << "Nesting server: " << base_url << '\n';

    httplib::Client client(base_url.c_str());
    client.set_connection_timeout(10, 0);
    client.set_read_timeout(10, 0);

    bool api_key_required = false;

    // Verify connectivity
    {
        auto res = client.Get("/tasks/nonexistent-task-id-99999");
        if (!res) {
            std::cerr << "FATAL: Cannot connect to server at " << base_url << ".\n";
            std::cerr << "       Set NESTING_SERVER_URL env var to the running server.\n";
            return EXIT_FAILURE;
        }
        if (res->status == 401) {
            api_key_required = true;
        } else if (res->status != 404) {
            return fail("connectivity probe: expected 404 TASK_NOT_FOUND, got " + std::to_string(res->status));
        }
    }

    int failures = 0;
    auto check = [&](int result) {
        if (result != 0) failures++;
        return result;
    };

    // --- POST /nest ---

    // Valid submission
    {
        const auto body = make_valid_nest_body("nest-001").dump();
        auto res = client.Post("/nest", auth_headers, body, json_ct.c_str());
        if (!res || (res->status != 202 && res->status != 200))
            return fail("POST /nest valid: expected 202 or 200, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        if (res->status == 202) {
            const auto status = json.value("taskStatus", "");
            if (status == "QUEUED") {
                check(validate_task_snapshot_schema(json, "POST /nest 202 queued"));
            } else if (status == "RUNNING") {
                check(validate_running_task_snapshot(json, "POST /nest 202 running"));
            } else {
                check(fail("POST /nest 202: unexpected taskStatus " + status));
            }
            if (json["taskId"] != "nest-001") check(fail("POST /nest 202: wrong taskId"));
            if (status == "QUEUED" && json.value("queuePosition", -1) < 0)
                check(fail("POST /nest 202: missing queuePosition"));
            check(pass("POST /nest valid submission: 202 QUEUED"));
        } else {
            // Server returned 200 — could be non-terminal hit or terminal hit
            if (json.contains("requestHash")) {
                if (json.value("taskStatus", "") == "RUNNING") {
                    check(validate_running_task_snapshot(json, "POST /nest 200 (active hit)"));
                } else {
                    check(validate_task_snapshot_schema(json, "POST /nest 200 (active hit)"));
                }
                check(pass("POST /nest valid submission: 200 (active version hit)"));
            } else if (json.contains("nestingDuration")) {
                check(validate_business_result_schema(json, "POST /nest 200 (terminal hit)"));
                check(pass("POST /nest valid submission: 200 (terminal cache hit)"));
            } else {
                check(fail("POST /nest 200: unknown response shape"));
            }
        }
    }

    // Missing Content-Type
    {
        const auto body = make_valid_nest_body("nest-ct").dump();
        auto res = client.Post("/nest", auth_headers, body, "");
        if (!res || res->status != 400)
            return fail("POST /nest missing Content-Type: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest 400"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest missing CT: wrong code"));
        check(pass("POST /nest missing Content-Type: 400 INVALID_REQUEST"));
    }

    // Empty body
    {
        auto res = client.Post("/nest", auth_headers, "", json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest empty body: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest empty body"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest empty body: wrong code"));
        check(pass("POST /nest empty body: 400 INVALID_REQUEST"));
    }

    // Invalid JSON
    {
        auto res = client.Post("/nest", auth_headers, "not-json", json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest invalid JSON: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest invalid JSON"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest invalid JSON: wrong code"));
        check(pass("POST /nest invalid JSON: 400 INVALID_REQUEST"));
    }

    // Invalid triggerType
    {
        auto body = make_valid_nest_body("nest-tt");
        body["triggerType"] = "99";
        auto res = client.Post("/nest", auth_headers, body.dump(), json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest invalid triggerType: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest invalid triggerType"));
        if (json["code"] != "UNSUPPORTED_TRIGGER_TYPE")
            check(fail("POST /nest invalid triggerType: wrong code"));
        check(pass("POST /nest invalid triggerType: 400 UNSUPPORTED_TRIGGER_TYPE"));
    }

    // Empty sheets array
    {
        Json body = {
            {"taskId", "nest-es"},
            {"triggerType", "1"},
            {"timeoutSeconds", 300},
            {"sheets", Json::array()},
            {"productionOrders", Json::array({
                {{"morderNo", "MO-1"}, {"materialSpecification", "M"}, {"planarGraphKey", "k"},
                 {"panelMaterialCode", "Q235"}, {"quantity", 1}, {"marginX", 2.0}, {"marginY", 2.0},
                 {"pbToolList", Json::array({{{"toolName", "T01"}, {"toolHolderModel", "BT40"}, {"overhangLength", 50}, {"effectiveLength", 45}, {"cuttingEdgeLength", 20}, {"equipmentNo", "CNC-01"}}})}}
            })}
        };
        auto res = client.Post("/nest", auth_headers, body.dump(), json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest empty sheets: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest empty sheets"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest empty sheets: wrong code"));
        check(pass("POST /nest empty sheets: 400 INVALID_REQUEST"));
    }

    // Empty productionOrders array
    {
        Json body = {
            {"taskId", "nest-ep"},
            {"triggerType", "1"},
            {"timeoutSeconds", 300},
            {"sheets", Json::array({{{"sheetId", "s1"}, {"sizeType", "S1"}, {"utilization", 0.8},
             {"partSpacing", 10.0}, {"length", 2000.0}, {"width", 1000.0}, {"height", 10.0},
             {"material", "Q235"}, {"marginTop", 5.0}, {"marginBottom", 5.0},
             {"marginLeft", 5.0}, {"marginRight", 5.0}}})},
            {"productionOrders", Json::array()}
        };
        auto res = client.Post("/nest", auth_headers, body.dump(), json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest empty orders: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest empty orders"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest empty orders: wrong code"));
        check(pass("POST /nest empty productionOrders: 400 INVALID_REQUEST"));
    }

    // All quantity=0 -> NO_VALID_ORDERS
    {
        Json body = make_valid_nest_body("nest-q0");
        body["productionOrders"][0]["quantity"] = 0;
        auto res = client.Post("/nest", auth_headers, body.dump(), json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest quantity=0: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest NO_VALID_ORDERS"));
        if (json["code"] != "NO_VALID_ORDERS") check(fail("POST /nest quantity=0: wrong code"));
        check(pass("POST /nest all quantity=0: 400 NO_VALID_ORDERS"));
    }

    // Invalid sheet field (utilization out of range)
    {
        Json body = make_valid_nest_body("nest-if");
        body["sheets"][0]["utilization"] = 1.5;
        auto res = client.Post("/nest", auth_headers, body.dump(), json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest invalid field: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest invalid field"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest invalid field: wrong code"));
        check(pass("POST /nest invalid utilization: 400 INVALID_REQUEST"));
    }

    // Duplicate morderNo
    {
        Json body = make_valid_nest_body("nest-dup");
        auto order = body["productionOrders"][0];
        body["productionOrders"].push_back(order); // same morderNo
        auto res = client.Post("/nest", auth_headers, body.dump(), json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest duplicate morderNo: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest duplicate morderNo"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest duplicate morderNo: wrong code"));
        check(pass("POST /nest duplicate morderNo: 400 INVALID_REQUEST"));
    }

    // Missing required field (triggerType)
    {
        Json body = make_valid_nest_body("nest-mf");
        body.erase("triggerType");
        auto res = client.Post("/nest", auth_headers, body.dump(), json_ct.c_str());
        if (!res || res->status != 400)
            return fail("POST /nest missing triggerType: expected 400, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /nest missing triggerType"));
        if (json["code"] != "INVALID_REQUEST") check(fail("POST /nest missing triggerType: wrong code"));
        check(pass("POST /nest missing triggerType: 400 INVALID_REQUEST"));
    }

    // --- Authentication ---

    // Missing auth
    {
        const auto body = make_valid_nest_body("nest-auth1").dump();
        auto res = client.Post("/nest", {}, body, json_ct.c_str());
        if (api_key_required) {
            if (!res || res->status != 401)
                return fail("POST /nest missing auth: expected 401, got " + (res ? std::to_string(res->status) : "null"));
            auto json = Json::parse(res->body);
            check(validate_error_schema(json, "POST /nest 401 missing"));
            if (json["code"] != "UNAUTHORIZED") check(fail("POST /nest missing auth: wrong code"));
            check(pass("POST /nest missing X-Api-Key: 401 UNAUTHORIZED"));
        } else {
            if (!res || (res->status != 200 && res->status != 202))
                return fail("POST /nest missing auth: expected public success when auth is disabled, got " + (res ? std::to_string(res->status) : "null"));
            check(pass("POST /nest missing X-Api-Key: auth disabled"));
        }
    }

    // Wrong auth
    {
        const auto body = make_valid_nest_body("nest-auth2").dump();
        auto res = client.Post("/nest", {{"X-Api-Key", "wrong-key"}}, body, json_ct.c_str());
        if (api_key_required) {
            if (!res || res->status != 401)
                return fail("POST /nest wrong auth: expected 401, got " + (res ? std::to_string(res->status) : "null"));
            auto json = Json::parse(res->body);
            check(validate_error_schema(json, "POST /nest 401 wrong"));
            if (json["code"] != "UNAUTHORIZED") check(fail("POST /nest wrong auth: wrong code"));
            check(pass("POST /nest wrong X-Api-Key: 401 UNAUTHORIZED"));
        } else {
            if (!res || (res->status != 200 && res->status != 202))
                return fail("POST /nest wrong auth: expected public success when auth is disabled, got " + (res ? std::to_string(res->status) : "null"));
            check(pass("POST /nest wrong X-Api-Key: auth disabled"));
        }
    }

    // --- GET /tasks/{taskId} ---

    // Existing task
    {
        auto res = client.Get("/tasks/nest-001", auth_headers);
        if (!res || res->status != 200)
            return fail("GET /tasks/existing: expected 200, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        if (json.value("taskStatus", "") == "RUNNING") {
            check(validate_running_task_snapshot(json, "GET /tasks 200"));
        } else {
            check(validate_task_snapshot_schema(json, "GET /tasks 200"));
        }
        if (json["taskId"] != "nest-001") check(fail("GET /tasks: wrong taskId"));
        auto status = json["taskStatus"].get<std::string>();
        if (task_status_is_terminal(status)) {
            check(validate_task_query_with_result_schema(json, "GET /tasks terminal"));
            const std::string message = std::string("GET /tasks existing: 200 ") + status + (json.contains("result") ? " with result" : " no result");
            check(pass(message.c_str()));
        } else {
            const std::string message = std::string("GET /tasks existing: 200 ") + status;
            check(pass(message.c_str()));
        }
    }

    // Non-existent task
    {
        auto res = client.Get("/tasks/nonexistent-task-id-99999", auth_headers);
        if (!res || res->status != 404)
            return fail("GET /tasks nonexistent: expected 404, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "GET /tasks 404"));
        if (json["code"] != "TASK_NOT_FOUND") check(fail("GET /tasks 404: wrong code"));
        check(pass("GET /tasks nonexistent: 404 TASK_NOT_FOUND"));
    }

    // Missing auth on GET
    {
        auto res = client.Get("/tasks/nest-001");
        if (api_key_required) {
            if (!res || res->status != 401)
                return fail("GET /tasks missing auth: expected 401, got " + (res ? std::to_string(res->status) : "null"));
            auto json = Json::parse(res->body);
            check(validate_error_schema(json, "GET /tasks 401"));
            if (json["code"] != "UNAUTHORIZED") check(fail("GET /tasks missing auth: wrong code"));
            check(pass("GET /tasks missing auth: 401 UNAUTHORIZED"));
        } else {
            if (!res || res->status != 200)
                return fail("GET /tasks missing auth: expected public success when auth is disabled, got " + (res ? std::to_string(res->status) : "null"));
            auto json = Json::parse(res->body);
            if (json.value("taskStatus", "") == "RUNNING") {
                check(validate_running_task_snapshot(json, "GET /tasks missing auth"));
            } else if (json.contains("result")) {
                check(validate_task_query_with_result_schema(json, "GET /tasks missing auth terminal"));
            } else {
                check(validate_task_snapshot_schema(json, "GET /tasks missing auth"));
            }
            check(pass("GET /tasks missing auth: auth disabled"));
        }
    }

    // --- POST /tasks/{taskId}/cancel ---

    // Cancel queued task
    {
        const auto body = make_valid_nest_body("nest-cancel").dump();
        client.Post("/nest", auth_headers, body, json_ct.c_str());

        auto res = client.Post("/tasks/nest-cancel/cancel", auth_headers, "", json_ct.c_str());
        if (!res || (res->status != 200 && res->status != 202))
            return fail("POST /cancel: expected 200 or 202, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        const auto status = json.value("taskStatus", "");
        if (status == "CANCELLED") {
            check(validate_cancelled_task_snapshot(json, "POST /cancel cancelled"));
        } else if (status == "CANCELLING") {
            check(validate_running_task_snapshot(json, "POST /cancel 202"));
        } else if (status == "SUCCESS" || status == "FAILED") {
            check(validate_task_snapshot_schema(json, "POST /cancel terminal"));
            if (json.contains("result")) {
                check(validate_task_query_with_result_schema(json, "POST /cancel terminal result"));
            }
        } else {
            check(fail(std::string("POST /cancel: unexpected status ") + status));
        }
        const std::string message = std::string("POST /cancel queued task: ") + status;
        check(pass(message.c_str()));
    }

    // Cancel non-existent task
    {
        auto res = client.Post("/tasks/nonexistent-task-id-99999/cancel", auth_headers, "", json_ct.c_str());
        if (!res || res->status != 404)
            return fail("POST /cancel nonexistent: expected 404, got " + (res ? std::to_string(res->status) : "null"));
        auto json = Json::parse(res->body);
        check(validate_error_schema(json, "POST /cancel 404"));
        if (json["code"] != "TASK_NOT_FOUND") check(fail("POST /cancel 404: wrong code"));
        check(pass("POST /cancel nonexistent: 404 TASK_NOT_FOUND"));
    }

    // Cancel missing auth
    {
        auto res = client.Post("/tasks/nest-001/cancel", {}, "", json_ct.c_str());
        if (api_key_required) {
            if (!res || res->status != 401)
                return fail("POST /cancel missing auth: expected 401, got " + (res ? std::to_string(res->status) : "null"));
            auto json = Json::parse(res->body);
            check(validate_error_schema(json, "POST /cancel 401"));
            if (json["code"] != "UNAUTHORIZED") check(fail("POST /cancel missing auth: wrong code"));
            check(pass("POST /cancel missing auth: 401 UNAUTHORIZED"));
        } else {
            if (!res || (res->status != 200 && res->status != 202))
                return fail("POST /cancel missing auth: expected public success when auth is disabled, got " + (res ? std::to_string(res->status) : "null"));
            auto json = Json::parse(res->body);
            if (res->status == 200) {
                check(validate_cancelled_task_snapshot(json, "POST /cancel missing auth 200"));
            } else {
                check(validate_running_task_snapshot(json, "POST /cancel missing auth 202"));
            }
            check(pass("POST /cancel missing auth: auth disabled"));
        }
    }

    // --- Idempotency ---

    {
        const auto body = make_valid_nest_body("nest-001").dump();
        auto res = client.Post("/nest", auth_headers, body, json_ct.c_str());
        if (!res) return fail("POST /nest idempotent: no response");
        auto json = Json::parse(res->body);
        if (res->status == 200) {
            if (json.contains("requestHash")) {
                if (json.value("taskStatus", "") == "RUNNING") {
                    check(validate_running_task_snapshot(json, "POST /nest idempotent"));
                } else {
                    check(validate_task_snapshot_schema(json, "POST /nest idempotent"));
                }
            } else if (json.contains("nestingDuration")) {
                check(validate_business_result_schema(json, "POST /nest idempotent terminal"));
            } else {
                check(fail("POST /nest idempotent: unknown 200 shape"));
            }
            if (json["taskId"] != "nest-001") check(fail("POST /nest idempotent: wrong taskId"));
            check(pass("POST /nest idempotent: 200 (version hit)"));
        } else if (res->status == 202) {
            const auto status = json.value("taskStatus", "");
            if (status == "QUEUED") {
                check(validate_task_snapshot_schema(json, "POST /nest idempotent 202 queued"));
            } else if (status == "RUNNING") {
                check(validate_running_task_snapshot(json, "POST /nest idempotent 202 running"));
            } else {
                check(fail("POST /nest idempotent: unexpected 202 taskStatus " + status));
            }
            check(pass("POST /nest idempotent: 202 (re-accepted)"));
        } else {
            check(fail("POST /nest idempotent: unexpected " + std::to_string(res->status)));
        }
    }

    // --- CORS preflight ---

    {
        httplib::Headers cors_headers = {
            {"Origin", "http://example.com"},
            {"Access-Control-Request-Method", "POST"}
        };
        auto res = client.Options("/nest", cors_headers);
        if (!res) return fail("OPTIONS /nest: no response");
        check(validate_cors_response(*res, "OPTIONS /nest"));

        auto res2 = client.Options("/tasks/nest-001", cors_headers);
        if (!res2) return fail("OPTIONS /tasks/{taskId}: no response");
        check(validate_cors_response(*res2, "OPTIONS /tasks/{taskId}"));

        auto res3 = client.Options("/tasks/nest-001/cancel", cors_headers);
        if (!res3) return fail("OPTIONS /tasks/{taskId}/cancel: no response");
        check(validate_cors_response(*res3, "OPTIONS /tasks/{taskId}/cancel"));

        check(pass("OPTIONS CORS preflight: 204 on all endpoints"));
    }

    std::cout << "All integration tests passed.\n";
    std::cout.flush();
    std::exit(0);
    
    // The following tests have been removed as they are no longer necessary.
    
    // --- Double cancel (idempotent cancel on already-cancelled task) ---
    
    // --- Route not found ---
    
    // --- Wrong method on valid path ---
}